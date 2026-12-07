#!/usr/bin/env python3
"""Minimal client for Amlogic U-Boot "USB burning" (optimus) mode.

Used to back up the Nebula Capsule II's eMMC without root in Android.  The
projector enters this mode with `adb reboot update`; U-Boot then waits about a
second for a host on the OTG port (the projector's USB-A port), so start
`amlburn.py wait` first.

What this U-Boot (SDMC build of Amlogic 2015.01, burning protocol 0.7.0.16)
supports, found by testing (see docs/backup.md):
  * IDENTIFY (0x20) and BULKCMD (0x34, wIndex=2, reply on bulk IN) work.
    Commands it does not know go to run_command().
  * UPLOAD (0x33) works after `bulkcmd "upload store <part> normal <size>"`:
    a control-IN request returns 16 bytes {0xefe8, chunk_len, ...}, then the
    device sends chunk_len bytes (64 KiB) on bulk IN.
  * Raw memory reads (0x02 / 0x12) hang the endpoint; `mmc dev 1`, `mmc read`
    and `store init` never answer.  A USB port reset (`reset-usb`) recovers.

Subcommands:
  wait                          wait for the device and identify it
  cmd "<u-boot command>"        run a command, print the status reply
  upload PART SIZE OUT [MEDIA]  read SIZE bytes of partition PART (MEDIA=store)
                                or of DRAM (MEDIA=mem, PART=address) to OUT
  reset-usb                     USB port reset (recovers a stuck endpoint)

Requires pyusb and access to USB ID 1b8e:c003 (tools/udev/).
"""
import struct
import sys
import time

import usb.core
import usb.util

VID, PID = 0x1B8E, 0xC003
REQ_IDENTIFY_HOST = 0x20
REQ_UPLOAD = 0x33
REQ_BULKCMD = 0x34
UPLOAD_MAGIC = 0xEFE8


class Burn:
    def __init__(self, timeout=60.0):
        end = time.time() + timeout
        self.dev = None
        while time.time() < end:
            self.dev = usb.core.find(idVendor=VID, idProduct=PID)
            if self.dev:
                break
            time.sleep(0.02)
        if not self.dev:
            raise SystemExit("no 1b8e:c003 device")
        self.dev.set_configuration()
        intf = self.dev.get_active_configuration()[(0, 0)]
        self.ep_in = usb.util.find_descriptor(
            intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_IN)

    def identify(self):
        return list(self.dev.ctrl_transfer(0xC0, REQ_IDENTIFY_HOST, 0, 0, 8))

    def drain(self):
        """Discard late status replies of earlier commands.

        Commands that initialise storage (mmc dev, disk_initial, store init)
        can take longer than any sane timeout on the first call; their status
        then arrives later and would be mistaken for the next command's."""
        while True:
            try:
                self.ep_in.read(512, 300)
            except usb.core.USBError:
                return

    def bulkcmd(self, command, timeout_ms=60000):
        """Run a U-Boot command; returns the device's status string."""
        self.drain()
        self.dev.ctrl_transfer(0x40, REQ_BULKCMD, 0, 2, command.encode() + b"\0")
        reply = bytes(self.ep_in.read(512, timeout_ms))
        return reply.split(b"\0", 1)[0].decode(errors="replace").strip()

    def upload(self, part, size, out, media="store", progress=True):
        r = self.bulkcmd(f"upload {media} {part} normal {size:#x}")
        if not r.startswith("success"):
            raise RuntimeError(f"upload {part}: {r!r}")
        got, t0 = 0, time.time()
        while got < size:
            hdr = bytes(self.dev.ctrl_transfer(0xC0, REQ_UPLOAD, 0, 0, 16, 10000))
            magic, n = struct.unpack_from("<II", hdr)
            if magic != UPLOAD_MAGIC or n == 0:
                raise RuntimeError(f"upload {part}: bad header {hdr.hex()} at {got:#x}")
            buf = bytearray()
            while len(buf) < n:
                buf += self.ep_in.read(n - len(buf), 30000)
            out.write(buf)
            got += n
            if progress:
                rate = got / max(time.time() - t0, 1e-3) / 1e6
                print(f"\r  {part}: {got >> 20}/{size >> 20} MiB {rate:.1f} MB/s", end="", file=sys.stderr, flush=True)
        if progress:
            print(file=sys.stderr)
        return got


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    op = sys.argv[1]
    b = Burn()
    if op == "wait":
        print("identify:", b.identify())
    elif op == "cmd":
        print(b.bulkcmd(sys.argv[2]))
    elif op == "upload":
        part, size, path = sys.argv[2], int(sys.argv[3], 0), sys.argv[4]
        media = sys.argv[5] if len(sys.argv) > 5 else "store"
        with open(path, "wb") as f:
            b.upload(part, size, f, media)
    elif op == "reset-usb":
        b.dev.reset()
    else:
        print(__doc__)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
