# Installing Nura on the eMMC

## Constraints

- **The bootloader can't be replaced.** The SoC's secure-boot fuses are
  blown and the stock bootloader is encrypted and signed; the boot ROM runs
  nothing else. It stays at offset 512 of the user area (and in both boot
  hardware partitions), and the vendor U-Boot keeps running on every boot.
- **No partition table.** Sector 0 belongs to the bootloader (the boot ROM
  reads it from offset 512), so there is no room for a GPT, and an MBR would
  sit inside the signed image. Amlogic's own partition table (MPT) lives in
  `reserved`, which the vendor U-Boot reads and nothing else understands.
  Linux gets its partitions on the command line (`blkdevparts=`,
  `CONFIG_CMDLINE_PARTITION`) and mainline U-Boot maps pmOS_boot with
  `blkmap`.
- **Never written:** `bootloader` (0-4 MiB), `reserved` (36-100 MiB, the MPT
  and the device keys), `env` (1236-1244 MiB, the vendor U-Boot's
  environment, changed only through `setenv`/`saveenv`).

## Boot chain

```
boot ROM → signed vendor BL2/BL31/U-Boot (unchanged)
         → env bootcmd: amlmmc read cache 0x1000000 0 0x100000; go 0x1000000
         → mainline U-Boot (u-boot-emmc.bin, at 108 MiB)
             power key held → fastboot (tools/tether-boot.sh)
             else blkmap pmOS_boot → sysboot extlinux.conf
         → Linux + postmarketOS initramfs → pmOS_root
```

## Layout

Offsets in MiB, inside the regions of the stock MPT so the vendor U-Boot's
view of `env` and `reserved` stays valid.

| Region | Stock | Nura |
| --- | --- | --- |
| 0-4 | bootloader | unchanged |
| 36-100 | reserved | unchanged |
| 108-116 | cache | `nura-uboot` (mainline U-Boot, read-only in Linux) |
| 116-372 | cache | `pmOS_boot`, 256 MiB |
| 372-1228 | cache | `cache` layout: `pmOS_root` (856 MiB). `full` layout: unused |
| 1236-1244 | env | unchanged |
| 1252-7456 | logo ... data | `full` layout: `pmOS_root` (6204 MiB) |

`tools/install-emmc.sh LAYOUT --cmdline` prints the `blkdevparts=` for a
layout. The device package's deviceinfo carries the `full` one. Every kernel
or device package upgrade rebuilds `extlinux.conf` from deviceinfo
(boot-deploy), so `install-emmc.sh` pins any other layout in the installed
`/etc/deviceinfo`, which boot-deploy reads last; for `full` it removes the
pin. Without it, the first kernel upgrade on a `cache` install would point
the root at Android's old partitions.

## Procedure

Stage 1, the `cache` layout, writes only inside Android's old cache
partition. **Android stops booting after that** (it hangs at the boot
animation, before ADB starts): `/cache` is no longer a filesystem. Before
stage 1, make sure the way back in works without Android: `reboot_mode` from
a netbooted Nura, or HOME on the remote at power-on. To make Android boot
again, restore `cache.img` from [backup.md](backup.md) (or reformat it from
Android recovery).

1. Netboot Nura with the layout's partitions:

       tools/netboot.sh work/rootfs-new/root.ext4 "$(tools/install-emmc.sh cache --cmdline)"

2. Write and verify U-Boot, pmOS_boot and pmOS_root (from a separate,
   never-booted image):

       tools/install-emmc.sh cache work/rootfs-emmc

3. Test the chain without saving anything: enter burning mode
   (`reboot_mode=update`), then

       mmcinfo
       amlmmc read cache 0x1000000 0 0x100000
       go 0x1000000

   all in one burning session (`amlburn.Burn`, then `bulkcmd` each; a second
   process can't reopen the device). In burning mode the eMMC isn't
   initialised until `mmcinfo`; without it `amlmmc read` answers `failed:`
   and the device stops responding. A normal vendor boot has already
   initialised it when bootcmd runs.

4. Make it permanent, from burning mode:

       amlburn.py cmd 'setenv bootcmd "amlmmc read cache 0x1000000 0 0x100000; go 0x1000000; run storeboot"'
       amlburn.py cmd saveenv

   If the read or the jump fails, `run storeboot` still boots Android.

Stage 2, the `full` layout, repeats steps 1 and 2 with `full`, then
replaces the vendor `preboot` with only the parts that don't read the old
Android partitions, from burning mode:

    work/venv/bin/python3 tools/vendor-env.py --save \
        'preboot=run upgrade_check;run upgrade_key;run recovery_key;run irremote_update;run switch_bootmode;'

(start it first, then send the projector into burning mode). Dropped:
`bcb_cmd` and `bcb uboot-command` (read `misc`, and the latter *executes*
the command it finds there), `factory_reupgrade` (checks partition 11),
`init_display` (draws the boot logo from `logo`; the screen now stays dark
until Linux), `factory_reset_poweroff_protect` and `storeargs` (Android
only). Kept: every way back into burning mode (`irremote_update`,
`switch_bootmode` for `reboot_mode=update`, `upgrade_key`, `recovery_key`,
`upgrade_check`). `bootcmd` is unchanged.

## Status

- 2026-12-07: stage 1 installed. U-Boot, pmOS_boot and pmOS_root written and
  verified; the vendor `bootcmd` saved as
  `if amlmmc read cache 0x1000000 0 0x100000; then go 0x1000000; fi; run storeboot`
  (the `if` keeps a failed read from jumping into garbage). The projector
  boots Nura unattended, about 24 s from reset to SSH.
- The first test from burning mode needed the IR remote's HOME at power-on to
  get back in, because Android no longer booted. The remote was missing; a
  phone's IR blaster (Tarot's Remote app, which now lists the Capsule II) did
  it on the first try.
- `saveenv` from burning mode stores the whole RAM environment, including
  values the vendor preboot sets at runtime (bootargs, MAC, serial, display
  size) and `reboot_mode=update`, which `get_rebootmode` overwrites on every
  boot. Diff it first: `env export -t ADDR` + `upload mem` (the first command
  of a burning session fails; issue it twice).

- 2026-12-07: stage 2 installed: root 6204 MiB at 1252 MiB (written at
  8.5 MB/s and verified), the shorter `preboot` saved and read back. Boots
  unattended, SSH about 13 s after reset; 5.9 GB root, 10 % used.
- `tools/vendor-env.py` refuses to save if any variable other than the
  requested ones changed. `env export` itself sets `filesize`, which is
  ignored; the first attempt stopped on it, harmlessly.
- With a phone on USB as well (it also takes 172.16.42.1), whichever
  interface came up first owns the route. Reach each by its IPv6 link-local
  address (`ssh root@fe80::...%IFACE`); the projector's changes on every boot
  (random USB MAC), so look it up with `ip -6 neigh show dev IFACE` after
  `ping -6 ff02::1%IFACE`. `ssh -o BindInterface` is silently ignored
  without privileges, and reaches the other device.

## Getting back in

| Way | When |
| --- | --- |
| `echo update > /sys/bus/serial/devices/serial1-0/reboot_mode; reboot` | From a running Nura: USB burning mode; `tools/tether-boot.sh` does it over SSH |
| Hold the power button while powering on | Mainline U-Boot stays in fastboot |
| Hold HOME on the remote while powering on | The vendor U-Boot's `irremote_update` enters burning mode (NEC address 0x08, command 0x0c; it compares the frame with 0xf30cf708). Any IR blaster sending that frame repeatedly works; tested with a phone |
| `adb reboot update` | While Android is still installed |

From burning mode, [backup.md](backup.md) restores every stock partition,
and `setenv bootcmd "run storeboot"; saveenv` restores the stock boot.
