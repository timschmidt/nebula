#!/usr/bin/env python3
"""Make an Android boot image (header v2) for the chain-loaded U-Boot.

  mkbootimg.py IMAGE INITRAMFS DTB OUT [CMDLINE]

Load addresses keep clear of 0x05000000-0x07300000 (BL31 and the secure OS;
the memory firewall resets the SoC on a non-secure write there).
"""
import struct
import sys

KERNEL, RAMDISK, TAGS, DTB = 0x01200000, 0x0B000000, 0x0E000000, 0x0F000000
PAGE = 2048


def pad(b):
    return b + b"\0" * (-len(b) % PAGE)


def main():
    kernel, ramdisk, dtb = (open(p, "rb").read() for p in sys.argv[1:4])
    cmdline = (sys.argv[5] if len(sys.argv) > 5 else "").encode()
    hdr = b"ANDROID!" + struct.pack("<10I", len(kernel), KERNEL, len(ramdisk), RAMDISK,
                                    0, 0, TAGS, PAGE, 2, 0)
    hdr += b"\0" * 16 + cmdline[:512].ljust(512, b"\0") + b"\0" * 32
    hdr += cmdline[512:].ljust(1024, b"\0")
    hdr += struct.pack("<IQI", 0, 0, 1660) + struct.pack("<IQ", len(dtb), DTB)
    assert len(hdr) == 1660
    with open(sys.argv[4], "wb") as f:
        f.write(pad(hdr) + pad(kernel) + pad(ramdisk) + pad(dtb))


if __name__ == "__main__":
    main()
