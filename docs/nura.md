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
GPIOH_6-9 out. Neither reaches the speaker, and **not the headphone jack
either**: the 3.5 mm jack is on the light engine too. Tested 2026-12-07 with
headphones in: a tone with `AIU ACODEC OUT EN` off still played in the
headphones, and the speaker stays silent while they're in (the light engine
mutes it by itself and reports the jack, 0x5038 → SW_HEADPHONE_INSERT). What
the internal DAC drives, if anything, is unknown. The DT models it as a line
output.

## Bluetooth speaker

`nebula-bt-agent` keeps the adapter discoverable and pairable as
"Nebula Capsule II", accepts every pairing (no PIN, like the stock firmware)
and trusts the device. PipeWire's bluez plugin registers the A2DP sink, so a
phone can pair and play. Tested with a Pixel 6a.

Retested on the eMMC install (stage 2, 2026-12-07) with a PC's USB dongle
as the source: paired with no PIN, connected, and PipeWire negotiated
**aptX HD** (AAC, aptX, SBC-XQ and Opus are also offered); the stream ran
into the built-in speaker with PipeWire at ~2 % CPU. The projector also
advertises an A2DP source, so a PC sees only "duplex" profiles.

This is the SoC's own Bluetooth (08:E9:F6:76:89:E5). The light engine has a
second, separate speaker mode with its own Bluetooth chip, "Capsule II",
entered with the remote's IR 0x8B, which powers the SoC off
([oddities.md](oddities.md)): the stock firmware's long-playing speaker mode.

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

H.264 is decoded in hardware (`meson-vdec`, staging, with
`linux-firmware-meson` for `meson/vdec/gxl_h264.bin`). Three driver bugs kept
it from working; kernel patches 0003-0005 fix them (2026-12-07):

| Patch | Symptom | Cause |
| --- | --- | --- |
| 0003 | GStreamer: `poll error 1` right after `Res. changed`; ffmpeg: `POLLERR`, no frame | The ES parser hands OUTPUT buffers back at once, so after the first header both queues are idle and the generic m2m poll reports `EPOLLERR` next to the source change event's `EPOLLPRI`. Both players act on the error first. Now the error is withheld while an event is pending (never otherwise: ffmpeg needs it to go back to feeding input) |
| 0004 | mpv sat for as long as the clip at the end (`Invalid video timestamp: 8.3 -> 0`) | At end of stream the parser can't pad the last start code and the firmware outputs a frame that matches no input; it got timestamp 0. Now it repeats the previous timestamp, flagged as an error |
| 0005 | Only the first decode after loading the module worked; later ones stalled at 3 % CPU | A race: a source change between CAPTURE `REQBUFS` and `STREAMON` cleared `changed_format`, so `STREAMON` didn't resume the decoder, and ffmpeg ignores a source change that keeps the size. Now `STREAMON` resumes when the allocated buffers fit |

One more trap is in userspace: the H.264 firmware asks for `max_refs + 5`
frames (22 for Big Buck Bunny), ffmpeg allocates 20 CAPTURE buffers, and when
CAPTURE is already streaming the only way to ask for more is a source change
event, which ffmpeg ignores (same size). The device package's
`/etc/mpv/mpv.conf` sets `vd-lavc-o=num_capture_buffers=24` (the driver's
maximum) with `hwdec=v4l2m2m-copy` for H.264.

Measured with mpv under cage, 9 s of Big Buck Bunny (`vo=gpu`):

| Clip | Decoding | CPU | Dropped frames |
| --- | --- | --- | --- |
| 720p | hardware (v4l2m2m-copy) | 23 % | 12 (display side) |
| 720p | software | 52 % | 4 |
| 1080p | hardware | 23 % | 23-24 (display side) |
| 1080p | software | 69 % | 127 |

The hardware drops are in the video output, not the decoder: frames are
copied from the V4L2 buffers to the GPU (lima is GLES2 only, so mpv runs
`vo=gpu` in "dumb mode"). Tried and rejected: `video-sync=display-resample`
(no drops, but plays 1.4-1.8x too slow: the compositor's vsync timing is off),
`vd-queue-enable` (hangs), `gpu-next` (needs GL 3), zero-copy
`dmabuf-wayland` (this ffmpeg can't export V4L2 frames as DRM PRIME; the
Raspberry Pi ffmpeg patches would add that). MPEG-2 and VP9 are offered by
the driver but untested; 10-bit H.264 is not supported by the hardware.
GStreamer's `v4l2h264dec` decodes too (720p at 67 fps to a fakesink).

## Wi-Fi

Scan and association work (2.4 and 5 GHz networks seen; associated to a test
access point at 2.4 GHz, -28 dBm, 65/72 Mbit/s link rates, DHCP and internet
through it). There is no RTC that survives power-off, so the clock comes from
NTP (chrony; steps within ~20 s of the network coming up). Until then it
starts from the last shutdown time (OpenRC `swclock`, in place of `hwclock`)
rather than 1970, so TLS certificates aren't "not yet valid" offline-first.
Careful when switching by hand: starting `swclock` on a running system sets
the clock back to the saved file's time.
