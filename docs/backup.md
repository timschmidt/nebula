# Factory backup and restore

A full image of the eMMC was taken on 2026-12-07 from firmware 9.5.60, before
anything was written to the device. It lives outside git in `backup/` (5.8 GB,
zstd). Nothing in this port has written to the eMMC so far.

## What is in the backup

`backup/emmc/` holds one zstd image per partition, read by name through
U-Boot's burning mode (`tools/backup-emmc.py`). `SHA256SUMS` covers the raw
(uncompressed) images and `SHA256SUMS.zst` the compressed files. Sizes are in
`partitions.txt`.

| Image | What | How it was read |
| --- | --- | --- |
| `bootloader` ... `product`, `data`, `_aml_dtb` | Every named partition from the stock partition table | `upload store <name>` |
| `env` | U-Boot environment (8 MiB) | `upload store env` is refused; read as `amlmmc read env 0x8000000 0 0x800000`, then `upload mem` |
| `raw-head` | First 36 MiB of the user area: the bootloader at offset 512, then an empty gap | `mmc read` + `upload mem` |
| `boot0`, `boot1` | The eMMC boot hardware partitions (4 MiB each; both hold the bootloader) | `mmc dev 1 1`/`2`, `mmc read`, `upload mem` |

`backup/fs/` holds tar archives of `/system`, `/vendor`, `/odm` and `/product`
taken over ADB, and `backup/logcat-boot.txt` a log of a stock boot.

### Not in the backup: `reserved`

The 64 MiB `reserved` partition at 36 MiB holds Amlogic's partition table
(MPT) and the device keys (`unifykey`: serial, MAC, HDCP, ...). It is
read-protected from the vendor U-Boot: `upload store reserved` is refused and
`mmc read` returns zeros there. Mainline Linux reads it normally, so
`reserved.img.zst` was taken later from the netbooted Nura system:

    ssh root@172.16.42.1 'dd if=/dev/mmcblk1 bs=1M skip=36 count=64' > reserved.img

Only MiB 0 (the MPT), 3, 4, 6 and 7 hold data. It is never written by
anything in this port and must never be erased or overwritten. Writing the
copy back would only be a last resort; the keys are tied to this unit.

## Verifying

Checked 2026-12-07, after the stage-2 install: every `.img.zst` passes
`sha256sum -c SHA256SUMS.zst` (`reserved` added to it). On the device, the
first 4 MiB of the user area and of `mmcblk1boot0`/`boot1` still match
`raw-head`, `boot0` and `boot1`, and MiB 36-100 still match `reserved`: the
bootloader and the keys were never touched. (`bootloader.img`, from
`upload store bootloader`, is the vendor U-Boot's own view of that partition
and doesn't compare byte for byte with the raw sectors; use `raw-head` to
check.) `env` changed on purpose ([install.md](install.md)).


    cd backup/emmc
    for f in *.img.zst; do zstd -dc "$f" | sha256sum | sed "s/-$/${f%.zst}/"; done | diff - SHA256SUMS

## Restoring

Restore works partition by partition over burning mode, so it does not depend
on any of this port's software being on the device.

1. Put the projector in burning mode: from Android, `adb reboot update`. If
   Android no longer boots, hold the remote's HOME key (or the U-Boot
   `upgrade_key`, GPIOAO_2) while powering on; the stock `preboot` runs
   `update` on either.
2. For each partition to restore:

       zstd -d backup/emmc/<part>.img.zst -o /tmp/<part>.img
       work/venv/bin/python tools/amlburn.py download <part> /tmp/<part>.img store

   `download ... store` needs storage initialised in that burning session; if
   it answers `failed:`, run `amlburn.py cmd "disk_initial 0"` first (no
   erase; the reply may never arrive, give it a minute).
3. `boot`, `vbmeta`, `system`, `vendor`, `odm`, `product`, `dtbo`, `logo`,
   `recovery` are enough to get the stock system back. `data` and `cache` are
   only needed to restore user state. Leave `bootloader` alone unless it was
   actually changed: it is signed for this SoC, and a bad bootloader write is
   the one way to need Amlogic's USB recovery (the S905X ROM's own USB boot,
   which the shorted-eMMC-clock trick reaches).
4. The env can be restored with `amlmmc write`, from DRAM:

       amlburn.py download 0x8000000 env.img            # media mem
       amlburn.py cmd "amlmmc write env 0x8000000 0 0x800000"

Tested so far: reading every image, and DRAM downloads. Writing back has not
been needed and has not been tried; try it on a small partition (`logo`)
first.
