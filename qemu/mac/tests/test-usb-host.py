#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Usage: test-usb-host.py Guesthouse.app libusb-1.0.30.tar.bz2"""
import hashlib
import json
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path


class GuestBus:
    bar = 0x11000000
    command_ring, event_ring = 0x40101000, 0x40102000
    dcbaa, erst, context = 0x40106000, 0x40107000, 0x40108000
    ep0, bulk_out, bulk_in = 0x4010a000, 0x40110000, 0x40112000
    data = 0x40200000

    def __init__(self, path, proc):
        for name in ("qmp", "qtest"):
            sock = socket.socket(socket.AF_UNIX)
            sock.settimeout(4)
            deadline = time.monotonic() + 4
            while True:
                assert proc.poll() is None, "QEMU failed to start"
                try:
                    sock.connect(str(path / name))
                    break
                except (ConnectionRefusedError, FileNotFoundError):
                    if time.monotonic() > deadline:
                        raise
                    time.sleep(.01)
            setattr(self, name, sock.makefile("rwb", buffering=0))
        assert "QMP" in json.loads(self.qmp.readline())
        self.monitor("qmp_capabilities")
        self.command_index = self.event_index = 0

    def monitor(self, command, **args):
        self.qmp.write(json.dumps({"execute": command, "arguments": args}).encode() + b"\n")
        while True:
            result = json.loads(self.qmp.readline())
            if "return" in result:
                return result["return"]
            if "error" in result:
                raise ValueError(result["error"]["desc"])

    def qt(self, request):
        self.qtest.write(request.encode() + b"\n")
        while True:
            fields = self.qtest.readline().split()
            if fields and fields[0] == b"OK":
                return fields[1] if len(fields) > 1 else None
            assert fields and fields[0] == b"IRQ", (request, fields)

    def word(self, addr):
        return int(self.qt(f"readl {addr:#x}"), 0)

    def put(self, addr, value):
        self.qt(f"writel {addr:#x} {value:#x}")

    def write(self, addr, data):
        self.qt(f"write {addr:#x} {len(data)} 0x{data.hex()}")

    def read(self, addr, size):
        return bytes.fromhex(self.qt(f"read {addr:#x} {size}")[2:].decode())

    def words(self, addr, *values):
        self.write(addr, struct.pack("<" + "I" * len(values), *values))

    def reg(self, offset, value):
        self.put(self.bar + offset, value)

    def trb(self, addr, ptr, length, flags):
        self.write(addr, struct.pack("<QII", ptr, length, flags | 1))

    def event(self, expected):
        for _ in range(500):
            addr = self.event_ring + 16 * self.event_index
            ptr, status, flags = struct.unpack("<QII", self.read(addr, 16))
            if flags & 1:
                self.event_index += 1
                self.reg(self.runtime + 0x38, (addr + 16) | 8)
                kind = (flags >> 10) & 63
                if kind == 34:  # asynchronous port status change
                    continue
                assert kind == expected and status >> 24 == 1, (kind, hex(status), expected)
                return ptr, flags
            self.qt("clock_step 100000")
        raise AssertionError(f"missing xHCI event {expected}")

    def command(self, kind, ptr, slot=0):
        self.trb(self.command_ring + 16*self.command_index, ptr, 0, (kind << 10) | (slot << 24))
        self.command_index += 1
        self.reg(self.doorbell, 0)
        return self.event(33)[1] >> 24

    def configure(self):
        ecam = 0x3f000000 + (3 << 15)
        assert self.word(ecam) not in (0, 0xffffffff)
        self.put(ecam + 0x10, self.bar)
        self.qt(f"writew {ecam+4:#x} 6")
        oper = self.word(self.bar) & 255
        self.runtime = self.word(self.bar + 0x18) & ~31
        self.doorbell = self.word(self.bar + 0x14) & ~3
        self.reg(oper, 2)
        self.reg(oper + 0x38, 1)
        self.reg(oper + 0x30, self.dcbaa)
        self.words(self.erst, self.event_ring, 0, 256, 0)
        self.reg(self.runtime + 0x28, 1)
        self.reg(self.runtime + 0x30, self.erst)
        self.reg(self.runtime + 0x34, 0)
        self.reg(self.runtime + 0x38, self.event_ring)
        self.reg(oper + 0x18, self.command_ring | 1)
        self.reg(oper + 0x1c, 0)
        self.reg(oper, 1)
        ports = self.word(self.bar + 4) >> 24
        port = next(p for p in range(ports) if self.word(self.bar + oper + 0x400 + 16*p) & 1)
        port_reg = oper + 0x400 + 16*port
        assert (self.word(self.bar + port_reg) >> 10) & 15 == 4, "expected SuperSpeed"
        self.reg(port_reg, (1 << 9) | (1 << 4))
        self.slot = self.command(9, 0)
        self.put(self.dcbaa + 8*self.slot, 0x40109000)
        self.put(self.context + 4, 3)
        self.words(self.context + 0x20, 1 << 27, (port+1) << 16)
        self.words(self.context + 0x44, (512 << 16) | (4 << 3), self.ep0 | 1)
        self.command(11, self.context, self.slot)

        get_desc = int.from_bytes(struct.pack("<BBHHH", 0x80, 6, 0x100, 0, 18), "little")
        self.trb(self.ep0, get_desc, 8, (2 << 10) | (1 << 6) | (3 << 16))
        self.trb(self.ep0 + 16, self.data, 18, (3 << 10) | (1 << 16))
        self.trb(self.ep0 + 32, 0, 0, (4 << 10) | (1 << 5))
        self.reg(self.doorbell + 4*self.slot, 1)
        assert self.event(32)[0] == self.ep0 + 32
        assert struct.unpack_from("<HH", self.read(self.data, 18), 8) == (0xfada, 0xab01)
        setup = int.from_bytes(struct.pack("<BBHHH", 0, 9, 1, 0, 0), "little")
        self.trb(self.ep0 + 48, setup, 8, (2 << 10) | (1 << 6))
        self.trb(self.ep0 + 64, 0, 0, (4 << 10) | (1 << 16) | (1 << 5))
        self.reg(self.doorbell + 4*self.slot, 1)
        assert self.event(32)[0] == self.ep0 + 64
        self.put(self.context + 4, 13)  # slot, bulk OUT DCI 2, bulk IN DCI 3
        self.put(self.context + 0x20, 3 << 27)
        self.words(self.context + 0x64, (1024 << 16) | (2 << 3), self.bulk_out | 1)
        self.words(self.context + 0x84, (1024 << 16) | (6 << 3), self.bulk_in | 1)
        self.command(12, self.context, self.slot)

    def configure_uas(self):
        # SET_INTERFACE selects the drive's UAS alternate setting.
        setup = int.from_bytes(struct.pack("<BBHHH", 1, 11, 1, 0, 0), "little")
        self.trb(self.ep0 + 80, setup, 8, (2 << 10) | (1 << 6))
        self.trb(self.ep0 + 96, 0, 0, (4 << 10) | (1 << 16) | (1 << 5))
        self.reg(self.doorbell + 4*self.slot, 1)
        assert self.event(32)[0] == self.ep0 + 96
        self.put(self.context, 12)  # drop BOT endpoints
        self.put(self.context + 4, 157)  # add DCIs 2, 3, 4 and 7
        self.put(self.context + 0x20, 7 << 27)
        for dci, ring in [(2, 0x40120000), (3, 0x40121000), (7, 0x40122000)]:
            array = 0x40130000 + 256*dci
            self.words(array + 16, ring | 3, 0)  # stream 1, primary TR, DCS 1
            self.words(self.context + 32*(dci+1), (1 << 15) | (1 << 10),
                       (1024 << 16) | ((2 if dci == 2 else 6) << 3), array, 0)
        self.words(self.context + 32*5, 0, (1024 << 16) | (2 << 3), 0x40123001, 0)
        self.command(12, self.context, self.slot)

    def bulk(self, dci, trb, size, stream=0):
        self.trb(trb, self.data, size, (1 << 10) | (1 << 5))
        self.reg(self.doorbell + 4*self.slot, dci | stream << 16)
        assert self.event(32)[0] == trb


def check(bus):
    def attach(session):
        bus.monitor("device_add", driver="usb-host", bus="xhci.0", id="selected",
                    hostsession=session, vendorid=0xfada, productid=0xab01, **{"guest-reset": False})

    for session, error in [(99, "NO_DEVICE"), (43, "ACCESS")]:
        try:
            attach(session)
        except ValueError as exc:
            assert error in str(exc), exc
        else:
            raise AssertionError(f"session {session} unexpectedly attached")
        assert all(obj["name"] != "selected" for obj in bus.monitor("qom-list", path="/machine/peripheral"))

    attach(41)
    assert bus.monitor("qom-get", path="/machine/peripheral/selected", property="current-hostsession") == 41
    bus.monitor("device_del", id="selected")
    attach(42)
    assert bus.monitor("qom-get", path="/machine/peripheral/selected", property="current-hostsession") == 142
    bus.configure()
    tag = 0x31415926
    cdb = struct.pack(">BBIBHB", 0x28, 0, 7, 0, 1, 0).ljust(16, b"\0")
    cbw = struct.pack("<4sIIBBB", b"USBC", tag, 512, 0x80, 0, 10) + cdb
    bus.write(bus.data, cbw)
    bus.bulk(2, bus.bulk_out, len(cbw))
    bus.bulk(3, bus.bulk_in, 512)
    assert bus.read(bus.data, 512) == bytes((i + 42) & 255 for i in range(512))
    bus.bulk(3, bus.bulk_in + 16, 13)
    assert bus.read(bus.data, 13) == struct.pack("<4sIIB", b"USBS", tag, 0, 0)
    bus.configure_uas()
    bus.write(bus.data, b"\x01\0\0\x01" + bytes(12) + cdb)
    bus.bulk(4, 0x40123000, 32)
    bus.bulk(3, 0x40121000, 512, stream=1)
    assert bus.read(bus.data, 512) == bytes((i + 42) & 255 for i in range(512))
    bus.bulk(7, 0x40122000, 16, stream=1)
    assert bus.read(bus.data, 16) == b"\x03\0\0\x01" + bytes(12)
    bus.monitor("device_del", id="selected")
    assert all(obj["name"] != "selected" for obj in bus.monitor("qom-list", path="/machine/peripheral"))
    print("PASS exact connection, permission denial, unclaimed interfaces, SuperSpeed xHCI GET_DESCRIPTOR, "
          "SCSI READ(10) LBA 7, 512 bytes, successful BOT CSW, UAS stream 1 and GOOD status IU, detach")


def main():
    app, archive = map(Path, sys.argv[1:])
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    if digest != "fea36f34f9156400209595e300840767ab1a385ede1dc7ee893015aea9c6dbaf":
        raise ValueError("This test requires the libusb 1.0.30 release tarball")
    with tempfile.TemporaryDirectory(prefix="gh-usb-") as tmp:
        path = Path(tmp)
        contents = path / "Contents"
        (contents / "Helpers").mkdir(parents=True)
        executable = contents / "Helpers/qemu-system-aarch64"
        shutil.copy2(app / "Contents/Helpers/qemu-system-aarch64", executable)
        shutil.copytree(app / "Contents/Frameworks", contents / "Frameworks")
        dylib = contents / "Frameworks/libusb-1.0.0.dylib"
        subprocess.run(["/usr/bin/tar", "-xjf", archive.resolve(), "-C", path], check=True)
        usb = path / "libusb-1.0.30"
        shutil.copy2(Path(__file__).with_name("usb-fixture.c"), usb / "libusb/os/darwin_usb.c")
        subprocess.run(["./configure", "--disable-static"], cwd=usb, check=True, stdout=subprocess.DEVNULL)
        subprocess.run(["make", "-j2"], cwd=usb, check=True, stdout=subprocess.DEVNULL)
        shutil.copy2(usb / "libusb/.libs/libusb-1.0.0.dylib", dylib)
        subprocess.run(["install_name_tool", "-id", "@rpath/libusb-1.0.0.dylib", dylib], check=True)
        # Exercise the shipped helper against a libusb with no Darwin device API.
        assert "_darwin_open" not in subprocess.check_output(["nm", dylib], text=True)
        subprocess.run(["codesign", "--force", "--options", "runtime", "-s", "-", dylib], check=True)
        args = [executable, "-machine", "virt,highmem=off", "-accel", "qtest", "-cpu", "cortex-a57",
                "-m", "128", "-nodefaults", "-display", "none", "-device", "qemu-xhci,id=xhci,addr=03.0",
                "-qmp", f"unix:{path}/qmp,server=on,wait=off", "-qtest", f"unix:{path}/qtest,server=on,wait=off",
                "-qtest-log", "/dev/null"]
        proc = subprocess.Popen(args, stderr=subprocess.PIPE, text=True)
        try:
            bus = GuestBus(path, proc)
            check(bus)
            bus.monitor("quit")
        finally:
            if proc.poll() is None:
                proc.terminate()
            _, log = proc.communicate(timeout=5)
            print(log)
        assert log.count("fixture capture 42") == 1 and log.count("fixture release 42") == 1


if __name__ == "__main__":
    main()
