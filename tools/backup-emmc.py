#!/usr/bin/env python3
"""Back up every eMMC partition of the Nebula Capsule II over USB burning mode.

Usage:  backup-emmc.py OUTDIR [PART ...]

Start it, then put the projector into burning mode (`adb reboot update`).
Writes OUTDIR/<part>.img, OUTDIR/SHA256SUMS and OUTDIR/partitions.txt.
Sizes come from the stock device tree (stock-inventory/dt/ampere-stock.dts);
the last partition, data, has no fixed size, so its size is found by asking
U-Boot to arm uploads of growing size until it refuses.

See docs/backup.md for the quirks of this U-Boot and for restoring.
"""
import hashlib
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import amlburn  # noqa: E402

MiB = 1 << 20
# name -> size in bytes, in on-disk order (Android's /dev/block minor order)
PARTS = [
    ("bootloader", 4 * MiB), ("reserved", 64 * MiB), ("cache", 0x46000000),
    ("env", 8 * MiB), ("logo", 8 * MiB), ("recovery", 24 * MiB), ("misc", 8 * MiB),
    ("dtbo", 8 * MiB), ("cri_data", 8 * MiB), ("param", 16 * MiB), ("boot", 16 * MiB),
    ("rsv", 16 * MiB), ("metadata", 16 * MiB), ("vbmeta", 2 * MiB), ("tee", 32 * MiB),
    ("vendor", 256 * MiB), ("odm", 16 * MiB), ("system", 0x50000000),
    ("product", 16 * MiB), ("data", None), ("_aml_dtb", 0x40000),
]


def armed(b, part, size):
    return b.bulkcmd(f"upload store {part} normal {size:#x}", 30000).startswith("success")


def find_size(b, part):
    lo, hi = 0, 1 * MiB
    while armed(b, part, hi):
        lo, hi = hi, hi * 2
    while hi - lo > MiB:
        mid = (lo + hi) // 2 // MiB * MiB
        if armed(b, part, mid):
            lo = mid
        else:
            hi = mid
    while hi - lo > 512:
        mid = (lo + hi) // 2 // 512 * 512
        if armed(b, part, mid):
            lo = mid
        else:
            hi = mid
    return lo


def main():
    out = sys.argv[1]
    only = set(sys.argv[2:])
    os.makedirs(out, exist_ok=True)
    b = amlburn.Burn(120)
    print("identify", b.identify())
    print("disk_initial 0 (no erase; its status reply never arrives on this U-Boot)...")
    try:
        print(b.bulkcmd("disk_initial 0", 180000))
    except amlburn.usb.core.USBError as e:
        print("  no reply:", e)
    sums = []
    with open(os.path.join(out, "partitions.txt"), "a") as pt:
        for name, size in PARTS:
            if only and name not in only:
                continue
            if size is None:
                size = find_size(b, name)
                print(f"{name}: size {size:#x} ({size / MiB:.1f} MiB)")
            path = os.path.join(out, f"{name}.img")
            h = hashlib.sha256()
            t0 = time.time()
            try:
                with open(path, "wb") as f:
                    class Tee:
                        def write(self, d):
                            h.update(d)
                            f.write(d)
                    b.upload(name, size, Tee())
            except Exception as e:  # keep going; report at the end
                print(f"{name}: FAILED {e}")
                pt.write(f"{name} {size:#x} FAILED {e}\n")
                os.unlink(path)
                continue
            print(f"{name}: {size / MiB:.1f} MiB in {time.time() - t0:.0f}s")
            pt.write(f"{name} {size:#x}\n")
            sums.append(f"{h.hexdigest()}  {name}.img\n")
    with open(os.path.join(out, "SHA256SUMS"), "a") as s:
        s.writelines(sums)


if __name__ == "__main__":
    main()
