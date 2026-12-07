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
  download TARGET FILE [MEDIA]  write FILE to DRAM at address TARGET
                                (MEDIA=mem, default) or to partition TARGET
                                (MEDIA=store; restores, see docs/backup.md)
  chain U-BOOT.BIN              load a U-Boot built for 0x1000000 and `go` to it
                                (how this port boots Linux, docs/bringup.md)
  boot IMAGE DTB [INITRD] [CMDLINE]
                                load Image, DTB, initramfs and booti them.
                                On this device the vendor booti resets the
                                board instead (unsigned image); kept for
                                other Amlogic boxes.  Use chain.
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
REQ_DOWNLOAD = 0x32
REQ_UPLOAD = 0x33
REQ_BULKCMD = 0x34

# DRAM layout for tethered boots.  Mainline reserves 0x05000000+3M (hwrom)
# and 0x10000000+2M (secmon) on GXL; keep clear of both.
# U-Boot 2015.01's booti moves the Image to DRAM start + text_offset.  Since
# Linux 5.8 text_offset is 0, which would put the kernel at 0x0 (reserved
# hwrom area on GXL) and crash.  So the header's text_offset is rewritten to
# the 2 MiB-aligned load address and booti leaves the Image in place.
CHAIN_ADDR = 0x01000000           # mainline U-Boot TEXT_BASE on Amlogic GX
KERNEL_ADDR = 0x01000000
DTB_ADDR = 0x0F000000
INITRD_ADDR = 0x13000000          # 0x06000000 crashed U-Boot (its own buffers?)
UPLOAD_MAGIC = 0xEFE8
CHUNK = 0x10000                 # U-Boot's transfer unit: every chunk but the last
ADDSUM = 0x00EF                 # WRITE_MEDIA_CKC_ALG_ADDSUM
ACK_LEN = 64


def uimage_ramdisk(data, name=b"initramfs"):
    """Wrap DATA in a legacy U-Boot uImage header (arm64 Linux ramdisk,
    uncompressed), which every U-Boot accepts as a ramdisk."""
    import zlib
    hdr = struct.pack(">IIIIIIIBBBB32s", 0x27051956, 0, int(time.time()), len(data),
                      0, 0, zlib.crc32(data) & 0xFFFFFFFF, 5, 22, 3, 0, name)
    hcrc = zlib.crc32(hdr) & 0xFFFFFFFF
    return hdr[:4] + struct.pack(">I", hcrc) + hdr[8:] + data


def addsum(data):
    """Amlogic's 32-bit little-endian word sum (tail bytes zero-padded)."""
    pad = data + b"\0" * (-len(data) % 4)
    return sum(memoryview(pad).cast("I")) & 0xFFFFFFFF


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
        self.ep_out = usb.util.find_descriptor(
            intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_OUT)
        # U-Boot leaves burning mode after ~1 s unless a host identifies.
        self.identify()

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
        while True:  # long commands send "Continue:34" until they finish
            reply = bytes(self.ep_in.read(512, timeout_ms))
            reply = reply.split(b"\0", 1)[0].decode(errors="replace").strip()
            if not reply.startswith("Continue"):
                return reply

    def download(self, data, part, media="mem", progress=True):
        """Write DATA to DRAM (media mem, part = address) or to a partition."""
        if media == "mem" and len(data) % 512:
            # A final short chunk that is not a whole USB packet stalls the
            # endpoint; zero padding is harmless for DTBs and initramfs.
            data = data + b"\0" * (-len(data) % 512)
        r = self.bulkcmd(f"download {media} {part} normal {len(data):#x}")
        if not r.startswith("success"):
            raise RuntimeError(f"download {part}: {r!r}")
        t0 = time.time()
        for seq, off in enumerate(range(0, len(data), CHUNK), 1):
            chunk = data[off:off + CHUNK]
            ctl = struct.pack("<IIIIHH", 0, len(chunk), seq, addsum(chunk), ADDSUM, ACK_LEN)
            ctl += b"\0" * (0x20 - len(ctl))
            self.dev.ctrl_transfer(0x40, REQ_DOWNLOAD, CHUNK if len(chunk) == CHUNK else len(chunk), 0xFFFF, ctl)
            self.ep_out.write(chunk, 30000)
            while True:
                ack = bytes(self.ep_in.read(ACK_LEN, 30000)).split(b"\0", 1)[0].decode(errors="replace")
                if not ack.startswith("Continue"):
                    break
            if not ack.startswith("OK!!"):
                raise RuntimeError(f"download {part} chunk {seq}: {ack!r}")
            if progress:
                done = off + len(chunk)
                print(f"\r  {part}: {done >> 10}/{len(data) >> 10} KiB {done / max(time.time() - t0, 1e-3) / 1e6:.1f} MB/s",
                      end="", file=sys.stderr, flush=True)
        if progress:
            print(file=sys.stderr)
        return self.bulkcmd("download get_status")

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
    elif op == "download":
        # download ADDR|PART FILE [mem|store]
        target, path = sys.argv[2], sys.argv[3]
        media = sys.argv[4] if len(sys.argv) > 4 else "mem"
        print(b.download(open(path, "rb").read(), target, media))
    elif op == "boot":
        # boot IMAGE DTB [INITRD] [CMDLINE]: load into DRAM and booti
        image, dtb = bytearray(open(sys.argv[2], "rb").read()), open(sys.argv[3], "rb").read()
        if image[56:60] != b"ARMd":
            raise SystemExit("not an arm64 Image")
        struct.pack_into("<Q", image, 8, KERNEL_ADDR)   # text_offset
        image = bytes(image)
        initrd = open(sys.argv[4], "rb").read() if len(sys.argv) > 4 and sys.argv[4] else None
        if initrd and initrd[:4] != b"\x27\x05\x19\x56":
            initrd = uimage_ramdisk(initrd)
        cmdline = sys.argv[5] if len(sys.argv) > 5 else "console=ttyAML0,115200 console=tty0"
        # Resynchronise replies first: a late status from an earlier command
        # would otherwise be taken as the first download's answer.
        print("sync:", b.bulkcmd("echo sync", 20000))
        print(b.download(image, f"{KERNEL_ADDR:#x}"))
        print(b.download(dtb, f"{DTB_ADDR:#x}"))
        if initrd:
            print(b.download(initrd, f"{INITRD_ADDR:#x}"))
        print(b.bulkcmd(f"setenv bootargs {cmdline}"))
        rd = f"{INITRD_ADDR:#x}" if initrd else "-"
        b.dev.ctrl_transfer(0x40, REQ_BULKCMD, 0, 2, f"booti {KERNEL_ADDR:#x} {rd} {DTB_ADDR:#x}".encode() + b"\0")
        print("booti sent")
    elif op == "chain":
        # chain U-BOOT_BIN: run another U-Boot (built for TEXT_BASE 0x1000000).
        # The vendor U-Boot's bootm/booti verify signatures (secure boot) and
        # reset on failure; "go" does not.
        print("sync:", b.bulkcmd("echo sync", 20000))
        print(b.download(open(sys.argv[2], "rb").read(), f"{CHAIN_ADDR:#x}"))
        b.dev.ctrl_transfer(0x40, REQ_BULKCMD, 0, 2, f"go {CHAIN_ADDR:#x}".encode() + b"\0")
        print("go sent")
    elif op == "reset-usb":
        b.dev.reset()
    else:
        print(__doc__)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
