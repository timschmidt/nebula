# Nura on the Capsule II: packages, images and the session

Nura here is postmarketOS v26.06 (Alpine 3.24) with this port's packages. It
is built without pmbootstrap, in rootless podman containers (emulated arm64),
the same way as the Jelly Star port.

## Packages (`pmaports/`)

| Package | Contents |
| --- | --- |
| `linux-anker-nebula-capsule-ii` | The kernel from `kernel/build.sh` (Image, DTB, modules), staged by `kernel/stage-packages.sh` |
| `firmware-anker-nebula-capsule-ii` | AP6256 Wi-Fi/BT firmware from the stock vendor partition (`tools/collect-firmware.sh`). Not redistributable: built locally, never committed |
| `device-anker-nebula-capsule-ii` | deviceinfo, initramfs modules, IR remote keymap (from the stock `remote.conf`), ALSA mixer state, NetworkManager leaves `usb0` alone |
| `nebula-utils` | `nebula-session` (greetd autologin → PipeWire → cage → couchfin), `nebula-bt-agent` (Bluetooth speaker mode), `nebula-keyd` (power/volume keys), elogind and udev configuration |
| `couchfin` | The Jellyfin client from the fork <https://github.com/timschmidt/couchfin> |

Build:

    PMAPORTS=~/path/to/pmaports kernel/build.sh
    kernel/stage-packages.sh
    PMAPORTS=... ./build-packages.sh                          # kernel, firmware, device
    PMAPORTS=... ./build-packages.sh nebula-utils couchfin
    PMAPORTS=... ./build-rootfs.sh ~/.ssh/id_ed25519.pub work/rootfs

`build-rootfs.sh` writes `boot.ext4` (pmOS_boot) and `root.ext4`
(pmOS_root, with a copy of /boot). The user `nura` has no password; SSH keys
for `nura` and `root` come from the key given.

Two details of building in a container: boot-deploy checks free space with
`df`, which fails in a chroot that isn't a mount point (so the root is
bind-mounted onto itself); `/boot` is a tmpfs of its own during the install.

## Booting it without touching the eMMC

    tools/netboot.sh work/rootfs/root.ext4

From Android (ADB) or either U-Boot this runs the tethered boot
([bringup.md](bringup.md)) with the bring-up initramfs and `nbdroot=`. The
initramfs brings up USB networking, connects `/dev/nbd0` to `qemu-nbd` on the
PC (172.16.42.2:9999) and `switch_root`s into the image. Writes go into
`root.ext4`. Then `ssh root@172.16.42.1`. The projector's logs survive in the
image: `/var/log/logbookd.db` (SQLite) can be read with `debugfs` and
`sqlite3` after a crash.

Three traps found on the way:

- **dwc2 needs the ACM port open.** If the PC writes to the gadget's serial
  port (ModemManager probes it) while nothing on the projector has
  `/dev/ttyGS0` open, dwc2's shared receive FIFO blocks and the network
  function starves: the PC logs `NETDEV WATCHDOG ... transmit queue timed
  out`. The initramfs starts a getty on ttyGS0 before anything else uses the
  link, and leaves it running after switch_root.
- **Debian's busybox `nbd-client` stays in the foreground** (it runs the
  NBD_DO_IT ioctl itself) and must be backgrounded; the initramfs waits for
  `/sys/block/nbd0/size` instead.
- **Don't connect before the PC has its address**: a SYN sent then is lost
  and `connect()` hangs for two minutes. The initramfs pings first.

## Audio

The built-in speaker is **driven by the light engine from HDMI audio**, not by
the SoC's DAC: with HDMI audio off nothing comes out of the speaker; with the
internal DAC off it still plays. The light engine's amplifier gain is the MCU
volume (0x5010/0x5011), which reads **100** from the factory; at that gain
full-scale audio clips into a loud crackle (Bluetooth music became
unintelligible). 75 was clean; `nebula-mcu` sets 70 at probe (module
parameter `volume`, sysfs `volume`). Stock Android never sends 0x5010.

The stock sound card also routes the internal DAC to an amplifier whose mute
pin is GPIOH_5 (on when low: `mute_inv`) and muxes the I2S output pins
GPIOH_6-9 out. Neither reaches the speaker; it is probably the headphone
jack. The DT models it as a line output.

## Bluetooth speaker

`nebula-bt-agent` keeps the adapter discoverable and pairable as
"Nebula Capsule II", accepts every pairing (no PIN, like the stock firmware)
and trusts the device. PipeWire's bluez plugin registers the A2DP sink, so a
phone can pair and play. Tested with a Pixel 6a.

## Keys

| Key | Source | Action |
| --- | --- | --- |
| Power, short | side button, IR remote | standby: light engine off, everything else (Bluetooth speaker) running; again to wake |
| Power, held 2 s | side button, IR remote | power off (the MCU cuts power, see nebula-mcu) |
| Power | HDMI-CEC (light engine) | logged only |
| Any power key at ≤ 5 % battery, not charging | any | power off |
| Volume up/down, mute | touch keys, remote | PipeWire default sink ±5 % |
| Arrows, OK, Back | touch keys, remote | the UI |

elogind's own power-key handling is off: a spurious KEY_POWER (most likely
HDMI-CEC from the light engine, possibly the MCU on a low battery) powered
the projector off once while nobody touched it.

## Video

Couchfin and cage render on the Mali-450 through lima (`/dev/dri/renderD128`);
the UI idles at ~3 % CPU, 51 °C.

Hardware decoding is **not working yet**. `meson-vdec` (staging) needs
`linux-firmware-meson` (`meson/vdec/gxl_h264.bin`, now a dependency), then
accepts the stream (the ES parser interrupt fires hundreds of times) but the
decoder interrupt fires three times and no frame ever comes back. mpv and
plain `ffmpeg -c:v h264_v4l2m2m` both wait forever (ffmpeg logs
`output POLLERR` on every packet). Software decoding of 720p H.264 takes
about 56 % of the four cores. Open item.

Lead: LibreELEC plays and seeks H.264 with this same driver on GXBB (S905),
the S905X's sibling, using ffmpeg with the Raspberry Pi v4l2_m2m patches
(reported on LKML in July 2026, in the thread of a 19-patch meson-vdec
stability series that, by the same report, makes seeking *worse*). So the
kernel side can work, and stock ffmpeg's stateful-decoder wrapper is the
suspect. Next test: GStreamer's `v4l2h264dec`, which the driver was
developed against; if it decodes, fix or replace the ffmpeg side.

## Wi-Fi

Scan and association work (2.4 and 5 GHz networks seen; associated to a test
access point at 2.4 GHz, -28 dBm, 65/72 Mbit/s link rates, DHCP and internet
through it). There is no RTC that survives power-off, so the clock comes from
NTP (chrony).
