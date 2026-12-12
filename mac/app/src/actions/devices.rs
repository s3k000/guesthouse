// SPDX-License-Identifier: GPL-2.0-or-later
//! Hardware & Advanced actions: CPU/RAM, Sound, USB, vTPM/Secure Boot, Guest Tools, Startup, Delete.

use std::thread;

use guesthouse_core::protocol::Op;
use guesthouse_core::usb::UsbDevice;
use guesthouse_core::{create, lean, scan_exclusions, security, sound, startup, usb};
use guesthouse_ui::areas::devices::{DevicesAction, DevicesStepper, DevicesSwitch};

use crate::app::App;
use crate::app::message::AppMsg;
use crate::view_model::devices::host_limits;

#[derive(Default)]
pub struct DevicesState {
    pub explained: Option<String>,
    pub usb_devices: Vec<UsbDevice>,
    pub usb_machine: Option<String>,
    pub usb_pending: bool,
    pub confirm_remove: Option<String>,
}

pub fn act(app: &mut App, action: DevicesAction) {
    let Some(entry) = app.current().cloned() else {
        return;
    };
    let id = entry.machine.id.clone();
    let dir = app.machines_dir();
    let off = !entry.is_busy();
    let running = entry.is_running();

    match action {
        DevicesAction::Explain(row) => {
            app.areas.devices.explained =
                if app.areas.devices.explained.as_deref() == Some(&row) { None } else { Some(row) };
        }
        DevicesAction::Step(stepper, by) if off => {
            let (host_cores, host_mem_mb) = host_limits(app);
            let (mut cores, mut mem_mb) = (entry.machine.cores, entry.machine.memory_mb);
            match stepper {
                DevicesStepper::Cores => {
                    cores = cores.saturating_add_signed(by).clamp(1, host_cores.max(2));
                }
                DevicesStepper::Ram => {
                    let gb = ((mem_mb / 1024) as i64 + i64::from(by))
                        .clamp(1, (host_mem_mb / 1024).saturating_sub(2).max(2) as i64)
                        as u64;
                    mem_mb = gb * 1024;
                }
                DevicesStepper::Vram => return,
            }
            match create::set_hardware(&dir, &id, cores, mem_mb, host_cores, host_mem_mb) {
                Ok(()) => app.reload_machines(),
                Err(errs) => app.set_toast(errs.join("; "), true),
            }
        }
        DevicesAction::Toggle(sw) => match sw {
            DevicesSwitch::Sound if off => match sound::set_enabled(&dir, &id, !entry.machine.sound) {
                Ok(()) => app.reload_machines(),
                Err(e) => app.set_toast(e, true),
            },
            DevicesSwitch::StartWithPc => {
                match startup::set_start_with_pc(&dir, &id, !entry.machine.start_with_pc) {
                    Ok(()) => app.reload_machines(),
                    Err(e) => app.set_toast(e, true),
                }
            }
            DevicesSwitch::Tpm if off => {
                match security::set_security(&dir, &id, !entry.machine.tpm, entry.machine.secure_boot) {
                    Ok(()) => app.reload_machines(),
                    Err(e) => app.set_toast(e, true),
                }
            }
            DevicesSwitch::SecureBoot if off => {
                match security::set_security(&dir, &id, entry.machine.tpm, !entry.machine.secure_boot) {
                    Ok(()) => app.reload_machines(),
                    Err(e) => app.set_toast(e, true),
                }
            }
            _ => {}
        },
        DevicesAction::LookAtUsb | DevicesAction::AttachUsb(_) | DevicesAction::DetachUsb(_) => {
            if app.areas.devices.usb_pending {
                return;
            }
            let selected = match &action {
                DevicesAction::AttachUsb(key) if running => {
                    app.areas.devices.usb_devices.iter().find(|d| d.id == *key).cloned()
                }
                _ => None,
            };
            let tx = app.tx.clone();
            app.areas.devices.usb_pending = true;
            thread::spawn(move || {
                let operation = match action {
                    DevicesAction::LookAtUsb => Ok(None),
                    DevicesAction::AttachUsb(_) if let Some(dev) = selected => {
                        usb::attach(&dir, &id, dev.vendor_id, dev.product_id, &dev.id)
                            .map(|()| Some(format!("Attached {}", dev.name)))
                    }
                    DevicesAction::DetachUsb(key) if running => {
                        usb::detach(&dir, &id, &key).map(|()| Some("Detached USB device".into()))
                    }
                    _ => Err("Select a USB device on a running machine.".into()),
                };
                let list = usb::list_for_machine(&dir, &id);
                let _ = tx.send(AppMsg::UsbFinished { machine: id, operation, list });
            });
        }
        DevicesAction::RunLeanAgain if running => {
            let tx = app.tx.clone();
            thread::Builder::new()
                .name("lean-apply".into())
                .spawn(move || {
                    let res = lean::apply_now(&dir, &id).map(|s| s.outcome_text);
                    let _ = tx.send(AppMsg::JobFinished {
                        label: "Lean Windows".into(),
                        machine: None,
                        install_info: None,
                        result: res,
                    });
                })
                .ok();
        }
        DevicesAction::ScanAgain if running => {
            let tx = app.tx.clone();
            thread::Builder::new()
                .name("defender-excl".into())
                .spawn(move || {
                    let res = scan_exclusions::read(&dir, &id)
                        .and_then(|s| scan_exclusions::set(&dir, &id, s.folders))
                        .map(Some);
                    let _ = tx.send(AppMsg::JobFinished {
                        label: "Defender Exclusions".into(),
                        machine: None,
                        install_info: None,
                        result: res,
                    });
                })
                .ok();
        }
        DevicesAction::ShowInFinder => {
            app.shell.show_in_finder(&entry.machine.folder);
        }
        DevicesAction::StartOver if off => {
            let use_pvg = entry.machine.graphics != "qemu";
            let qemu = if use_pvg {
                app.resolved_tool(guesthouse_core::tools::Tool::PvgQemu).or_else(|| app.resolved_qemu())
            } else {
                app.resolved_qemu()
            };
            let pvg_host =
                use_pvg.then(|| app.resolved_tool(guesthouse_core::tools::Tool::PvgHost)).flatten();
            app.agent.send(Op::StartOver {
                machine: id,
                guest: Some(entry.machine.kind.clone()),
                file: None,
                qemu,
                pvg_host,
                driver_dir: None,
                cores: Some(entry.machine.cores),
                memory_mb: Some(entry.machine.memory_mb),
                disk_gb: None,
                desktop: None,
                account: None,
                password: None,
                remote_desktop: entry.machine.remote_desktop,
                ssh: entry.machine.ssh,
                lean: None,
            });
        }
        DevicesAction::Remove if off => {
            app.areas.devices.confirm_remove = Some(id);
        }
        DevicesAction::Answer(yes) => {
            let target = app.areas.devices.confirm_remove.take();
            if yes
                && let Some(mid) = target
                && let Some(e) = app.entry(&mid).cloned()
            {
                if app.shell.move_to_trash(&e.machine.folder) {
                    app.set_toast(format!("Moved '{}' to Trash", e.machine.name), false);
                    app.selected = None;
                    app.reload_machines();
                } else {
                    app.set_toast("Failed to move machine to Trash", true);
                }
            }
        }
        _ => {}
    }
}
