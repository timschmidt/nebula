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


# Regions that "upload store" refuses or cannot name, read with "mmc read"
# into DRAM and then uploaded from DRAM:  name -> (hwpart, first block, blocks).
# Amlogic's eMMC layout: bootloader 0-4 MiB, a 32 MiB gap, reserved at 36 MiB
# (partition table, keys), then cache, then env.  hwpart 1/2 = boot0/boot1.
RAW = {
    "raw-head": (0, 0, 0x12000),              # 0..36 MiB: bootloader + gap
    "reserved": (0, 0x12000, 0x20000),        # 36 MiB, 64 MiB
    "boot0": (1, 0, 0x2000),                  # 4 MiB
    "boot1": (2, 0, 0x2000),
}
RAW_BUF = 0x08000000
RAW_STEP = 0x10000                            # 32 MiB per mmc read


def mmc_cmd(b, cmd):
    # Storage commands may never send their status; drain and move on.
    try:
        return b.bulkcmd(cmd, 120000)
    except amlburn.usb.core.USBError as e:
        return f"no reply ({e})"


def dump_raw(b, name, path):
    hwpart, start, count = RAW[name]
    print(name, mmc_cmd(b, f"mmc dev 1 {hwpart}"))
    h = hashlib.sha256()
    with open(path, "wb") as f:
        for blk in range(start, start + count, RAW_STEP):
            n = min(RAW_STEP, start + count - blk)
            print(" ", mmc_cmd(b, f"mmc read {RAW_BUF:#x} {blk:#x} {n:#x}"))
            class Tee:
                def write(self, d):
                    h.update(d)
                    f.write(d)
            b.upload(f"{RAW_BUF:#x}", n * 512, Tee(), media="mem")
    mmc_cmd(b, "mmc dev 1 0")
    return h.hexdigest()


def main():
    out = sys.argv[1]
    only = set(sys.argv[2:])
    if only & set(RAW):
        b = amlburn.Burn(120)
        with open(os.path.join(out, "SHA256SUMS"), "a") as s:
            for name in sorted(only & set(RAW)):
                s.write(f"{dump_raw(b, name, os.path.join(out, name + '.img'))}  {name}.img\n")
        return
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
