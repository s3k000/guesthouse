// SPDX-License-Identifier: GPL-2.0-or-later
//! USB host device enumeration (IOKit) and QMP `usb-host` hot-plugging.

use crate::{control, store};
use serde::{Deserialize, Serialize};
use serde_json::json;
use std::collections::BTreeSet;
use std::ffi::{CStr, c_char};
use std::path::Path;
use std::time::Duration;

const QEMU_USB_TYPE: &str = "child<usb-host>";
const QEMU_USB_BUS: &str = "xhci.0";
const QMP_SOCKET: &str = "qmp.sock";

#[derive(Debug, Clone, PartialEq, Eq, Serialize)]
pub struct UsbDevice {
    pub id: String,
    pub vendor_id: u16,
    pub product_id: u16,
    pub vendor_hex: String,
    pub product_hex: String,
    pub name: String,
    pub manufacturer: Option<String>,
    pub serial: Option<String>,
    pub location_id: String,
    pub roles: Vec<String>,
    pub attached: bool,
    pub mounted: bool,
}

#[derive(Deserialize)]
struct RegistryDevice {
    session: u64,
    location: u32,
    vendor_id: u16,
    product_id: u16,
    name: String,
    manufacturer: Option<String>,
    serial: Option<String>,
    disk: bool,
    mounted: bool,
}

impl From<RegistryDevice> for UsbDevice {
    fn from(device: RegistryDevice) -> Self {
        let vendor_hex = format!("{:04x}", device.vendor_id);
        let product_hex = format!("{:04x}", device.product_id);
        let location_id = format!("0x{:08x}", device.location);
        let id = format!("usb-{vendor_hex}-{product_hex}-{location_id}-{:x}", device.session);
        let mut roles = infer_roles(&device.name);
        if device.disk && !roles.iter().any(|r| r == "disk") {
            roles.push("disk".into());
        }
        Self {
            id,
            vendor_hex,
            product_hex,
            location_id,
            roles,
            attached: false,
            mounted: device.mounted,
            vendor_id: device.vendor_id,
            product_id: device.product_id,
            name: device.name,
            manufacturer: device.manufacturer,
            serial: device.serial,
        }
    }
}

fn infer_roles(name: &str) -> Vec<String> {
    let lower = name.to_ascii_lowercase();
    let mut roles = Vec::new();
    for (needle, role) in [
        ("keyboard", "keyboard"),
        ("mouse", "mouse"),
        ("trackpad", "mouse"),
        ("audio", "sound"),
        ("headset", "sound"),
        ("microphone", "sound"),
        ("speaker", "sound"),
        ("mass storage", "disk"),
        ("flash drive", "disk"),
        ("card reader", "disk"),
        ("ssd", "disk"),
        ("bluetooth", "wireless"),
        ("wi-fi", "wireless"),
    ] {
        if lower.contains(needle) && !roles.iter().any(|r| r == role) {
            roles.push(role.to_owned());
        }
    }
    roles
}

unsafe extern "C" {
    fn guesthouse_usb_registry_json() -> *mut c_char;
}

pub fn list_host_devices() -> Result<Vec<UsbDevice>, String> {
    // The bridge returns a strdup allocation or null if the registry changed during the scan.
    let raw = unsafe { guesthouse_usb_registry_json() };
    if raw.is_null() {
        return Err("Could not read the Mac USB registry and mount table. Choose Look Again.".into());
    }
    let devices = unsafe { serde_json::from_slice::<Vec<RegistryDevice>>(CStr::from_ptr(raw).to_bytes()) };
    unsafe { libc::free(raw.cast()) };
    devices.map(|v| v.into_iter().map(Into::into).collect()).map_err(|e| e.to_string())
}

/// IDs of `usb-host` devices currently attached to the running VM on `qmp_socket`.
pub fn attached_ids(qmp_socket: &Path) -> Result<BTreeSet<String>, String> {
    let reply = control::call(qmp_socket, "qom-list", Some(json!({ "path": "/machine/peripheral" })))
        .map_err(|e| format!("Could not read the VM's USB attachments: {e}"))?;
    let entries = reply.as_array().ok_or("Unexpected USB attachment list from QEMU.")?;
    Ok(entries
        .iter()
        .filter(|entry| entry["type"].as_str() == Some(QEMU_USB_TYPE))
        .filter_map(|entry| entry["name"].as_str().map(str::to_owned))
        .collect())
}

/// Lists host USB devices and marks any currently attached to machine `id`.
pub fn list_for_machine(machines: &Path, id: &str) -> Result<Vec<UsbDevice>, String> {
    store::find(machines, id)?;
    let qmp = store::run_folder(machines, id).join(QMP_SOCKET);
    let mut devices = list_host_devices()?;
    let attached = if qmp.exists() { attached_ids(&qmp)? } else { BTreeSet::new() };
    let mut missing = BTreeSet::new();
    for id in attached {
        // Darwin may assign a new session during capture. Ask about the handle QEMU
        // actually owns so unplugging and reusing a port cannot label its replacement attached.
        let current = control::call(
            &qmp,
            "qom-get",
            Some(json!({
                "path": format!("/machine/peripheral/{id}"), "property": "current-hostsession"
            })),
        )
        .ok()
        .and_then(|v| v.as_u64());
        let present = devices.iter_mut().find(|dev| {
            let session = dev.id.rsplit_once('-').and_then(|(_, s)| u64::from_str_radix(s, 16).ok());
            dev.id == id || (current.is_some() && current == session)
        });
        if let Some(dev) = present {
            dev.id = id;
            dev.attached = true;
        } else {
            missing.insert(id);
        }
    }
    for id in missing.into_iter().filter(|id| valid_device_id(id)) {
        let mut parts = id.split('-').skip(1);
        let vendor_hex = parts.next().unwrap_or("").to_owned();
        let product_hex = parts.next().unwrap_or("").to_owned();
        let location_id = parts.next().unwrap_or("").to_owned();
        devices.push(UsbDevice {
            vendor_id: u16::from_str_radix(&vendor_hex, 16).unwrap_or_default(),
            product_id: u16::from_str_radix(&product_hex, 16).unwrap_or_default(),
            id,
            vendor_hex,
            product_hex,
            location_id,
            name: "Assigned USB device".into(),
            serial: None,
            manufacturer: None,
            roles: Vec::new(),
            attached: true,
            mounted: false,
        });
    }
    Ok(devices)
}

pub fn valid_device_id(id: &str) -> bool {
    id.starts_with("usb-") && id.len() <= 48 && id.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'-')
}

/// Captures the selected physical USB connection for the running machine.
pub fn attach(
    machines: &Path,
    id: &str,
    vendor_id: u16,
    product_id: u16,
    device_id: &str,
) -> Result<(), String> {
    store::find(machines, id)?;
    if !valid_device_id(device_id) {
        return Err("Invalid USB device identifier.".to_owned());
    }
    let devices = list_host_devices()?;
    let selected = devices
        .iter()
        .find(|d| d.id == device_id && d.vendor_id == vendor_id && d.product_id == product_id)
        .ok_or("The selected USB connection has changed. Choose Look Again.")?;
    attach_selected(&store::run_folder(machines, id).join(QMP_SOCKET), selected)
}

fn attach_selected(qmp: &Path, selected: &UsbDevice) -> Result<(), String> {
    if selected.mounted {
        return Err("Unmount all volumes on this device in macOS before attaching it.".into());
    }
    let session_id = selected
        .id
        .rsplit_once('-')
        .and_then(|(_, s)| u64::from_str_radix(s, 16).ok())
        .filter(|s| *s != 0)
        .ok_or("Missing USB connection identity.")?;
    let mut session = control::Session::open(qmp).map_err(|e| e.to_string())?;
    // IOServiceAuthorize can wait for the user at a macOS permission prompt.
    session.set_reply_timeout(Duration::from_secs(120)).map_err(|e| e.to_string())?;
    session.call("device_add", Some(json!({
        "driver": "usb-host", "id": selected.id, "bus": QEMU_USB_BUS,
        "hostsession": session_id, "vendorid": selected.vendor_id, "productid": selected.product_id,
        "guest-reset": false,
    })))
    .map(|_| ())
    .map_err(|e| {
        let msg = e.to_string();
        if msg.contains("'usb-host' is not a valid device") || msg.contains("Parameter 'driver' expects") {
            "This QEMU build does not have USB passthrough enabled (rebuild qemu/mac/build.sh with libusb-1.0).".to_owned()
        } else if msg.contains("LIBUSB_ERROR_ACCESS") {
            "macOS denied capture. A device owned by a Mac driver requires a QEMU helper provisioned for USB capture and approval of the macOS prompt.".into()
        } else {
            format!("Could not attach USB device: {msg}")
        }
    })
}

/// Detaches USB device `device_id` from running machine `id` over QMP.
pub fn detach(machines: &Path, id: &str, device_id: &str) -> Result<(), String> {
    store::find(machines, id)?;
    if !valid_device_id(device_id) {
        return Err("Invalid USB device identifier.".to_owned());
    }
    let qmp = store::run_folder(machines, id).join(QMP_SOCKET);
    control::call(&qmp, "device_del", Some(json!({ "id": device_id })))
        .map(|_| ())
        .map_err(|e| format!("Could not detach USB device: {e}"))
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::Value;
    use std::fs;
    use std::io::{BufRead, BufReader, Write};
    use std::os::unix::net::UnixListener;
    use std::path::PathBuf;
    use std::sync::atomic::{AtomicU64, Ordering};
    use std::thread;

    struct Scratch(PathBuf);

    impl Drop for Scratch {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    fn scratch() -> Scratch {
        static N: AtomicU64 = AtomicU64::new(0);
        let dir = std::env::temp_dir().join(format!(
            "gh-usb-{}-{}",
            std::process::id(),
            N.fetch_add(1, Ordering::Relaxed)
        ));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        Scratch(dir)
    }

    fn selected() -> UsbDevice {
        RegistryDevice {
            session: 42,
            location: 0x1210000,
            vendor_id: 0x0781,
            product_id: 0x5581,
            name: "External SSD".into(),
            serial: None,
            manufacturer: None,
            disk: true,
            mounted: false,
        }
        .into()
    }

    #[test]
    fn refuses_mounted_storage_before_contacting_qemu() {
        let mut dev = selected();
        dev.mounted = true;
        assert!(attach_selected(Path::new("/no-socket"), &dev).unwrap_err().contains("Unmount"));
    }

    #[test]
    fn qmp_attached_attach_detach_and_missing_libusb_error() {
        let dir = scratch();
        let machines = dir.0.join("Machines");
        let run = store::run_folder(&machines, "win");
        fs::create_dir_all(machines.join("win")).unwrap();
        fs::create_dir_all(&run).unwrap();
        fs::write(
            machines.join("win/machine.json"),
            r#"{"name":"Windows 11","kind":"windows","cores":4,"memory_mb":4096,"disk":"win.img"}"#,
        )
        .unwrap();

        let sock = run.join(QMP_SOCKET);
        let listener = UnixListener::bind(&sock).unwrap();
        let server = thread::spawn(move || {
            for idx in 0..4 {
                let (stream, _) = listener.accept().unwrap();
                let mut writer = stream.try_clone().unwrap();
                let mut reader = BufReader::new(stream);
                writeln!(writer, r#"{{"QMP":{{"version":{{}},"capabilities":[]}}}}"#).unwrap();
                let mut line = String::new();
                reader.read_line(&mut line).unwrap();
                writeln!(writer, r#"{{"return":{{}}}}"#).unwrap();
                line.clear();
                reader.read_line(&mut line).unwrap();
                let req: Value = serde_json::from_str(&line).unwrap();
                match idx {
                    0 => {
                        assert_eq!(req["execute"], "qom-list");
                        writeln!(
                            writer,
                            r#"{{"return":[{{"name":"usb-0781-5581-0x1","type":"child<usb-host>"}}]}}"#
                        )
                        .unwrap();
                    }
                    1 => {
                        assert_eq!(req["execute"], "device_add");
                        assert_eq!(req["arguments"]["driver"], "usb-host");
                        assert_eq!(req["arguments"]["hostsession"], 42);
                        assert_eq!(req["arguments"]["bus"], "xhci.0");
                        writeln!(writer, r#"{{"return":{{}}}}"#).unwrap();
                    }
                    2 => {
                        assert_eq!(req["execute"], "device_del");
                        writeln!(writer, r#"{{"return":{{}}}}"#).unwrap();
                    }
                    _ => {
                        writeln!(
                            writer,
                            r#"{{"error":{{"class":"GenericError","desc":"'usb-host' is not a valid device model name"}}}}"#
                        )
                        .unwrap();
                    }
                }
            }
        });

        assert!(attached_ids(&sock).unwrap().contains("usb-0781-5581-0x1"));
        attach_selected(&sock, &selected()).unwrap();
        detach(&machines, "win", "usb-0781-5581-0x1").unwrap();
        let err = attach_selected(&sock, &selected()).unwrap_err();
        assert!(err.contains("libusb-1.0"), "{err}");
        server.join().unwrap();
    }
}
