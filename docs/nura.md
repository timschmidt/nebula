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
| `nebula-mpv` | mpv 0.41 linked statically against LibreELEC's ffmpeg with the V4L2 request hwaccels, in `/usr/lib/nebula-mpv` (Video) |
| `nebula-vdec-firmware` | The amvdec decoder programs linux-firmware lacks, downloaded from LibreELEC's meson-firmware at build time |
| `wlroots0.20` | Alpine's wlroots 0.20.2 with one patch: the YCbCr matrix for zero-copy video (Video) |

Build:

    PMAPORTS=~/path/to/pmaports kernel/build.sh
    kernel/stage-packages.sh
    PMAPORTS=... ./build-packages.sh                          # kernel, firmware, device
    PMAPORTS=... ./build-packages.sh nebula-utils couchfin nebula-mpv nebula-vdec-firmware wlroots0.20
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
| Power, short | side button, IR remote | standby, done by the light engine itself (the picture goes dark); again to wake. The SoC sees it as KEY_POWER held while dark: logged, disks synced, a playing video paused, and 5 s later the SoC suspends (suspend-to-idle) until the picture comes back, a remote key or a touch key |
| Power, held 2-4 s | side button | the MCU cuts the power, with no warning to the SoC (no shutdown) |
| Power | HDMI-CEC (light engine) | logged only |
| Any power key at ≤ 5 % battery, not charging | any | power off |
| Volume up/down, mute | touch keys, remote | PipeWire default sink ±5 % |
| Arrows, OK, Back | touch keys, remote | the UI |

elogind's own power-key handling is off: a spurious KEY_POWER (most likely
HDMI-CEC from the light engine, possibly the MCU on a low battery) powered
the projector off once while nobody touched it.

## Power

Measured 2026-12-07 on battery (charger out), from the MCU's battery
percentage, which falls steadily; its current reading comes in 256 mA steps
and reads about half what the percentage implies, so it is not used:

| State | Battery | Notes |
| --- | --- | --- |
| Picture on, couchfin idle, brightness "automatic" (the stock default) | 85 % → 60 % in 26 min, about 1 %/min: **~1 h 50 min** from full | about 20 W if the pack is 9700 mAh at 3.7 V; SoC 49-51 °C |
| 1080p H.264 playing (hardware decode) | same rate within the gauge's resolution | CPU 72-76 % idle, SoC 70 °C |
| HDMI output off | 58 % held for 6 min; voltage recovered 7.49 → 7.62 V | the LED goes dark, the fan keeps running |
| 720p test pattern looping, image mode **battery** (2026-12-08) | 100 % → 80 % in 30 min, 0.67 %/min: **~2.5 h** from full; current reading ≈1.46 A on average | no visible difference from auto on battery (the owner watched a switch both ways) |
| same video, image mode **auto**, straight after | 77 % → 57 % in 20 min, 1.0 %/min: ~1 h 40 min; ≈1.80 A | |

Anker rates the Capsule II at about 2.5 h of video, which is what the light
engine's **battery** image mode (0x5018 `[2]`) gives; the stock default,
auto, draws about a fifth more current on battery for no visible gain. Stock
Android never switched modes by itself (its charger handler only passes
the status on to apps), so it ran out after ~1 h 40 min unless the user
picked Battery in the settings. nebula-keyd (nebula-utils r13) switches auto
to battery when the charger goes out and back when it returns, within a
minute; a mode the user chose is left alone (a marker file,
`~/.local/state/nebula-keyd-eco`, records that the switch was keyd's).
Couchfin's Settings → Projector shows "Battery" while it's in effect.

**Standby belongs to the light engine.** A tap on the side button, or the
remote's power key (IR 0x0A), goes to the MCU, which darkens the picture by
itself and shows it on the SoC's power-button line as a *level*: pressed
while dark, released when the picture comes back (recorded 2026-12-07: a tap
at 22:59:13 pressed it, the next tap at 23:04:05 released it). The line
behaves the same way while the light engine shows its own HDMI input, and
about 13 s after the SoC's HDMI signal stops (then for ~14 s). Holding the
side button pulses the line for a second, and 2-4 s into the hold the MCU
cuts the power: no 0x5030 request, no time to shut down; that boot's
unsynced logs were lost. So nebula-keyd (nebula-utils r10) never acts on
the power key any more; it logs it, calls `sync()` on every press, and
pauses a playing video (couchfin's mpv IPC socket) when the picture goes
dark, as Android paused apps on screen-off (nebula-utils r11).
Earlier versions treated the level as a held button and powered the
projector off 2 s into standby.

**The MCU's sleep request** (0x5030 `[0]`) made stock Android call
`PowerManager.goToSleep()`: picture off, apps paused (`[1]` shut down, `[2]`
rebooted; nebula-mcu does those as `orderly_poweroff`/`orderly_reboot`).
nebula-keyd (nebula-utils r14) gets it as KEY_SLEEP and does the same:
pauses the video and turns the HDMI output off, which darkens the light
engine; any key from the remote, the touch keys or CEC brings the picture
back. The power-button line can't wake it, since the light engine presses
it by itself ~13 s after the signal stops (seen in the test: pressed and
released, ignored, still asleep). Tested with a simulated KEY_SLEEP from a
uinput device on 2026-12-08: dark, stayed dark for 40 s, back on an arrow
key. What makes the MCU send it is unknown (never seen in any trace; low
battery or an engine timer are guesses). This is screen-off; standby
suspends the SoC (below).

The MCU's 0x5026 `[0]` ("light off" in stock Android's sequence) changes
nothing visible. With the SoC's HDMI output forced off
(`/sys/class/drm/card0-HDMI-A-1/status`), the LED goes dark too, which is
how the HDMI-off row above was measured. The speaker plays HDMI audio, so in
the light engine's standby the SoC's Bluetooth music has nowhere to go; the
long-playing speaker mode is the light engine's own (the remote's Bluetooth
key, IR 0x8B), which powers the SoC off, as on the stock firmware.

The CPUs only use WFI when idle: the stock device tree's one PSCI idle state
has entry and exit latencies of ~1000 s, so no governor ever picks it, on
Android either. cpufreq (schedutil) spends most of its time at 100 MHz.

**The SoC suspends in standby** (suspend-to-idle, linux r11 with
kernel/patches/0006-0009, nebula-utils r15). Suspend-to-RAM through the
vendor BL31 is non-standard ([prior-work.md](prior-work.md)), but
suspend-to-idle needs no firmware (`/sys/power/mem_sleep` is `[s2idle]`).
How it was made to work (it first went down and never came back) is in
[oddities.md](oddities.md#suspend-under-mainline-linux). nebula-keyd
calls `loginctl suspend` once the light engine has held its standby level
on the power-button line for 5 s, after a `sync()`. Wake sources:

| Source | Wakes it | How |
| --- | --- | --- |
| Side button tap or remote power key (picture back) | yes, ~2 s to picture | the standby line's rising edge (GPIOAO_6 through `gpio_intc`, patch 0009) |
| Remote (any key) | yes | meson-ir as a wake interrupt (patch 0008) |
| Touch keys, MCU power requests | yes | nebula-mcu calls `pm_wakeup_hard_event()` (the UART's interrupt stays live, patch 0007) |
| MCU heartbeat (~30 s) | no | it reaches nebula-mcu, which lets the system go back to sleep; `wake_heartbeats=N` wakes on every Nth, for tests |

After a wake that isn't the picture coming back (a remote key during
standby, say), nebula-keyd suspends again 15 s later if the line still
says standby. Checked on 2026-12-08 with the owner at the projector:
standby, suspend, tap, normal picture within about 2 s.

Re-checked on kernel 7.3.8 (2026-12-08, owner at the projector): the
`pm_test` levels freezer, devices and platform all come back; standby by
the side button, suspend 5 s later, one tap: woken by the standby line
(IRQ 40), resume in 2.5 s, picture back. One trap: a suspend while the
picture is **on** (only tests do that: nothing else suspends, and elogind
has no idle action) can leave the light engine dark after resume, with
the standby line still reading "on" and the SoC's HDMI side reporting
connected and active; a fresh mode-set and the lamp-on command (0x5026 [1])
didn't bring it back. Two out of three times the light engine then dropped
into its own standby ~10 s later, nebula-keyd took that for the owner's
standby and suspended, and the picture only returned after a few more taps
on the side button. Test suspends belong in standby, or with nebula-keyd
stopped and someone at the projector.

Battery in suspend, 2026-12-08: 94 % → 93 % in 20 minutes (the gauge has
1 % steps), so roughly 3 %/h or less; awake with the picture on is about
40-60 %/h (above). A second suspend lasted about an hour and ended in a
power cut rather than a wake (empty pstore: no watchdog reset, no
panic), with no reading at its end, so the planned comparison with
"awake and dark" was not made. Whether the light engine cuts the power
after a long standby by itself, as it does on a held button, is open.

## Video

Couchfin and cage render on the Mali-450 through lima (`/dev/dri/renderD128`);
the UI idles at ~3 % CPU, 51 °C.

### Kernel 7.3: the stateless decoder (current)

Since kernel 7.3.8 the decoder is LibreELEC's `meson-amvdec` (vendored in
`kernel/patches-libreelec`), a stateless V4L2 request API driver for H.264,
HEVC (8 and 10-bit), VP9, MPEG-2 and VC-1. `nebula-vdec-firmware` packages
the decoder programs linux-firmware lacks; the CMA pool is 384 MB.

Only nebula-mpv drives it: mpv linked statically against chewitt's ffmpeg
(9.0.2) with the V4L2 request hwaccels, installed as
`/usr/lib/nebula-mpv/mpv` (the system mpv decodes in software). Its threads
get a 2 MiB stack (`-Wl,-z,stack-size`): musl's default 128 KiB overflowed in
ffmpeg's MPEG-TS probe (a ~70 KiB frame) and every `.ts` file or stream
crashed (nebula-mpv r1; found with qemu-user's gdb stub).

**Colours: zero-copy needs the compositor.** mpv's own GL output (`vo=gpu`,
"dumb mode" on lima) shows zero-copy frames (`hwdec=v4l2request`) with a red
cast: test bars come out with the red channel pegged, blue right, i.e. the
Cr half of the imported CbCr plane reads as 1.0. Copied back
(`v4l2request-copy`) the colours are right, and so they are zero-copy through
the compositor (`vo=dmabuf-wayland`: cage imports the NV12 dmabuf whole).
`dmabuf-wayland` shows only hardware frames (a software-decoded stream stays
black), so couchfin uses it only for what the session announces
(`nebula-session`: `COUCHFIN_ZEROCOPY=v4l2request`,
`COUCHFIN_ZEROCOPY_CODECS=h264:8,hevc:10,vp9:10,mpeg2video:8,vc1:8,wmv3:8`,
nebula-utils r20); everything else
gets `/etc/mpv/mpv.conf`'s `hwdec=v4l2request-copy` (hardware when it can,
software otherwise, shown either way). Before couchfin r8 it passed
`--hwdec=auto-safe`, which doesn't include the request decoders: Jellyfin
playback was software.

Measured 2026-12-08, 8 s of each clip under cage, mpv's own CPU time
(the compositor's is on the GPU):

| Clip | `dmabuf-wayland` + `v4l2request` | `gpu` + `v4l2request-copy` | `gpu` + `v4l2request` |
| --- | --- | --- | --- |
| H.264 1080p | 38 % of a core | 80 % | 55 % (red) |
| HEVC 1080p | | 76 % | 58 % (red) |
| HEVC 10-bit 1080p | | 73 % | 59 % (red) |
| HEVC 2160p | 48 % | 173 % | 68 % (red) |
| MPEG-2 1080p | | 75 % | 59 % (red) |
| VP9 1080p (bars) | 37 % | 83 % | |
| VP9 10-bit 1080p (bars) | 37 % | | |
| VP9 2160p | 48 % | 192 % | |
| VC-1 Advanced 720p60 | 58 % (3 drops) | 97 % (14 drops) | |
| VC-1 Advanced 1080i (interlaced) | 62 % | | |
| VC-1 Advanced 1440x576 | 37 % | | |
| WMV3 (VC-1 Main) 320x200 | 39 % | | |

All of them report "Using hardware decoding". The VP9, VC-1 and WMV3 rows
(added 2026-12-08 after the 7.3 packages were installed) are CPU over the
first 5 s, with test bars or FFmpeg's public samples (`samples.ffmpeg.org`
`V-codecs/WVC1`, `asf-wmv`); the colours of zero-copy and copied-back
frames agree pixel for pixel on the bars (after the wlroots fix below). WMV3 and MPEG-1 need
`hwdec-codecs=all` (mpv's default list leaves them out); MPEG-1 still ends
up in software (this ffmpeg has no request hwaccel for it), which costs
little. 10-bit H.264 is beyond the hardware (software). mpv's OSD draws over `dmabuf-wayland` (checked with OSD
text on screen); couchfin's controls and subtitles in Jellyfin playback have
not been looked at on it yet.

The decoder's input buffer is what ffmpeg asks for (width × height × 1.5,
3 MB at 1080p); a frame larger than that is cut short and the hardware stops
with `unexpected status=0x12` ("decoding session aborted"). Only synthetic
streams get there. A frame damaged in transit (a lost packet) does the same
(`status=0x21`), after which the hardware decoder fails until mpv gives up on
it, which is why the mirroring path goes to some lengths to deliver whole key
frames (below).

**Zero-copy colours: the compositor's matrix.** cage composites the video
on the GPU (the frame never reaches a display plane: the S905X's primary
plane takes RGB only, `/sys/kernel/debug/dri/0/state` shows XR24 during
playback). wlroots' GLES renderer imports the NV12 dmabuf without
`EGL_YUV_COLOR_SPACE_HINT_EXT`, so Mesa converts with BT.601, while nearly
all HD video is BT.709: on a BT.709-tagged clip of test bars, red came out
231 instead of 252, yellow (250, 255, 8). wlroots knows the matrix
(color-representation protocol), but only its Vulkan renderer uses it, cage
0.3 doesn't offer the protocol, and lima has no Vulkan. The port's
`wlroots0.20` (Alpine's 0.20.2 r0 plus one patch, pkgrel 10) passes the hint
with the guess video players make for untagged video: BT.709 from 1280
wide or above 576 lines, BT.601 below. Checked 2026-12-08: HD bars now
(252, 0, 0) and SD (720x576, BT.601) bars correct, both identical to mpv's
own conversion; RGB windows are untouched. Wrong only for video that
breaks the convention (4K BT.2020, which without tone mapping is off
anyway, or mis-tagged files). Upstream MR !5067 proposes BT.709 always.

### Kernel 6.18: the stateful staging driver (history)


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
the clock back to the saved file's time. Stopping it by hand saves the time once and leaves
it stopped, so the next shutdown saves nothing.

The time is only saved at an orderly shutdown, and the light engine's
Bluetooth speaker mode (IR 0x8B) or a power cut skips that: the stage-2
install kept coming back at the same minute and was half a year behind by
the evening. nebula-utils (r7) therefore saves it every 15 minutes
(`/etc/periodic/15min/swclock-save`, busy-box crond, enabled by the
package's install script).

Joining a network from the projector: couchfin's Settings → Wi-Fi, or its
Wi-Fi button on the sign-in screen, through `nmcli`. The session user is in
`netdev`, which the device package's polkit rule lets manage
NetworkManager. Checked on the projector's screen (2026-12-08, screenshots
with `grim` and keys from a uinput keyboard): with no network the first
start offers Wi-Fi rather than a server address (couchfin r4); the list
shows the networks in range strongest first, a secured one asks for its
password, Back cancels without saving anything. Joined end to end on
2026-12-08: a WPA2 test network on the development dongle (NetworkManager
shared mode on the PC), picked from the list, its password typed on a
virtual keyboard, Connect: connected within seconds, NetworkManager
connectivity "full", the network saved; couchfin went back to sign-in,
searched the new network for servers, and Settings → Wi-Fi then showed it
ticked as connected. The test network was deleted afterwards.

## Screen mirroring (Miracast)

Couchfin's Home → Apps → Screen mirroring (also on the sign-in screen, next
to Wi-Fi) asks `nebula-miracast` (nebula-utils, OpenRC service, socket
`/run/nebula-miracast.sock`) to wait for a source. The daemon makes the
projector a Wi-Fi Direct display through wpa_supplicant's control socket
(device info `000600111c440032`: primary sink, session available, RTSP port
7236), answers the WFD RTSP exchange (offering H.264 Constrained High at
level 4.2 in the CEA modes up to 1920x1080p60, native 1280x720p60, and AAC
48 kHz stereo), unwraps RTP and hands MPEG-TS to couchfin's mpv on
`udp://127.0.0.1`. From Windows: Win+K; Android: Cast or Smart View; GNOME:
GNOME Network Displays (the host firewall must allow the source's RTSP port;
GND opens it itself). Only GNOME has been tried; Windows and Android
sources speak the same Wi-Fi Display protocol but are untested.

Checked 2026-12-08 with GNOME Network Displays 0.97 on a Fedora 43 desktop
(Intel Wireless-AC 3168, an ultrawide desktop squeezed into 1080p): listed within seconds,
paired in about 2 s, correct colours, no smearing; arrival to screen 0.29 s
median, 0.37 s at most over 40 s of desktop use, no dropped frames. What
remains of the delay the viewer sees is on the source's side (capturing,
scaling and encoding the desktop) and in the air. Still noticeable for
mouse movement, but usable. Wi-Fi Direct occasionally fails to pair
("Pairing failed" or "Pairing timed out"); selecting the projector again
works.

Pairing, 20 scripted pairings per variant (NetworkManager on the same PC,
which stays on its home network's channel; `p2p-loop`: find the projector,
connect, wait for the group, disconnect; failure = no group within NM's
45 s):

| On the source's negotiation request the daemon... | Paired | Median |
| --- | --- | --- |
| calls the source back at once (`P2P_CONNECT pbc`, r20; 7 tries) | 6 of 7 | 31 s |
| authorizes it (`P2P_CONNECT pbc auth`), then `P2P_LISTEN` | 14 of 20 | 2 s |
| authorizes, listens; alternates 5 s waiting / 6 s calling | 12 of 20 | 4 s |
| as above, but calling ends with a plain listen | 12 of 20 | 2 s |
| **authorizes only; calls once after 8 s if the source doesn't ask again (r21)** | **18 of 20** | **2 s** |

Calling back put both sides on the other's listen channel at once (the PC
listens on its home channel, the projector on 11) until one of them
gave up and listened. The extra `P2P_LISTEN` restarted the listen just as
the source sent its final confirmation: the PC formed its group as owner
and waited 15 s for a client that never heard (`GROUP-FORMATION-FAILURE`
on the PC, nothing on the projector).

After a suspend the projector couldn't be found at all until
wpa_supplicant restarted: the Wi-Fi chip can't wake the SoC (no WoWLAN), so
cfg80211 stops every interface on suspend, the P2P device included, and
nothing starts it again (wpa_supplicant's listens fail with
`Network is down`). r22's daemon watches the kernel's suspend count
(`/sys/power/suspend_stats/success`) and runs `iw wdev <id> p2p start`
after each resume: found 5 of 5 times within 7 s after a test suspend,
0 of 5 before. Checked in the real flow too (side-button standby, 16 s
suspended, tap to wake): found in 9 s, then 3 of 3 pairings within 2.2 s.

What it took, in the order found:

| Problem | Seen as | Fix |
| --- | --- | --- |
| NetworkManager 1.52 removes Wi-Fi Direct groups it didn't create: on `GroupStarted` it wraps the group interface, nothing keeps the wrapper, and disposing it calls wpa_supplicant's `RemoveInterface` | The group vanishes ~1 s after forming; the source says "Connection error" | A mandatory D-Bus policy denies `fi.w1.wpa_supplicant1.RemoveInterface` (`/usr/share/dbus-1/system.d/nebula-miracast.conf`; Alpine has no `/etc/dbus-1/system.d`), and `p2p-*` is unmanaged (`60-nebula-miracast.conf`, with `+=` so the device package's `50-` usb0 rule stays) |
| brcmfmac hands up received packets out of order: 20 places, in key-frame bursts 100-250 ms late, but none lost (the source counts no failed sends) | Smeared, blocky pictures that clear up only at the next key frame; garbled sound | The daemon puts RTP back in order (1024 slots); a hole waits 300 ms, more (up to 600 ms) if late packets have been seen; a hole that never fills is a loss, and asks for a key frame (at most every 2 s) |
| A player joining mid-stream decodes from a P-frame, and mpv's hardware decoder fails on the damage | Grey or broken picture for seconds, then software decoding | The daemon sends nothing until a key frame with its SPS (then PAT, PMT and that frame), and starts over if mpv isn't listening yet (the send is refused) while asking for a key frame every second |
| Power saving on the group interface (brcmfmac's default): packets wait for the radio's next wake | A laggier, jerkier picture | `iw dev <group> set power_save off` |
| `iw dev <group> del` on a stale group | The chip's SDIO link hung (Wi-Fi gone until reboot) | Stale groups are removed through wpa_supplicant (`P2P_GROUP_REMOVE`) only |
| Without a CLM (regulatory) blob the firmware's 5 GHz channels are passive | A source couldn't join a group the projector owned on 5 GHz | `p2p_no_go_freq 4900-5900`: as group owner, 2.4 GHz (as a client it can still be on 5 GHz) |
| mpv's GL output shows zero-copy frames with a red cast (see Video) | Red picture until mpv fell back to software | `--vo=dmabuf-wayland`, zero-copy through the compositor |
| mpv left GNOME Network Displays' sound track off (`aid` false: the track is announced before any audio arrives) and then timed the picture by the system clock from the start of a long probe | No sound; 0.4-0.5 s behind, up to 1.8 s after a stall | couchfin r8: `--aid=1`, `analyzeduration=0.05`, `probesize=32768`, and catch-up |
| A Wi-Fi stall starves the sound; mpv's clock waits for it and never makes the delay up | Lag that only grows | couchfin watches the backlog over mpv's IPC socket and plays at 1.15x (1.25x past 0.8 s, pitch kept) until it is under 0.2 s |

Latency, arrival on the loopback port to the frame shown (mpv's
`time-pos` against the packet's arrival, over USB with
`tools/miracast-fake-source.py --clock`, 1080p30 with interleaved AAC like
GNOME's):

| mpv options | Median |
| --- | --- |
| `analyzeduration=0.5`, `probesize=1M` (couchfin r7) | 0.25 s |
| `analyzeduration=0.05`, `probesize=32768`, `aid=1` (r8) | 0.19 s |
| same, `audio-buffer=0.05` | 0.21 s (no gain) |
| `audio-buffer=0` | 2.7 s (underruns stretch the clock) |
| no audio | 0.10 s |

A steady stream keeps 0.10-0.14 s of backlog (decoding and the sound
buffer). GNOME Network Displays on the test laptop sent silence (it couldn't
query the laptop's sound output); the track still drives the clock.

`tools/miracast-fake-source.py` plays the source's side for tests: over USB
(`NEBULA_MIRACAST_SOURCE=172.16.42.2:17236` makes the daemon connect there
instead of waiting for Wi-Fi Direct), or as a real peer (`--dest peer`), with
a test pattern, a replayed capture (`--file`), or a timestamp burned into the
picture (`--clock`).

## VPN (WireGuard)

Couchfin's Settings → VPN lists NetworkManager's WireGuard connections; OK
turns one on or off, and "Connect before Jellyfin" brings it up when
couchfin starts, before the server is contacted. "Add a configuration"
serves a one-page form on the local network (random token in the address,
shown with a QR code) to paste a `.conf` into from a phone or computer; it is
imported with `nmcli connection import` and not started by itself. WireGuard
is a kernel module (`CONFIG_WIREGUARD=m`).

Checked on the projector (2026-12-08, kernel 7.3.8): a test `.conf`
imported and activated as the session user `nura` (polkit, `netdev`), then
deactivated and deleted. The couchfin screens themselves have been checked
on a PC only.

## Boot animation

Instead of kernel messages the projector shows a liquid light show through
a kaleidoscope (`nebula-splash`, nebula-utils): oil and coloured water
between glass plates, folded into six mirrored wedges. An initramfs hook
starts it as soon as `/dev/dri/card0` exists; it is one static binary that
talks to DRM directly (dumb buffers, page flips), computed at half resolution
by two low-priority threads and scaled up. It survives `switch_root` and
keeps the display until the `nebula-splash` service (before greetd) sends
SIGTERM: it fades to black and lets go of the display. The kernel command
line has `quiet loglevel=3 vt.global_cursor_default=0` and no
`console=tty0` (device r8); for a console on the picture again, add
`console=tty0` and drop `quiet`. The serial console (`ttyAML0`) is unchanged.

The service finds the animation by executable, not by name: OpenRC runs the
service script as `nebula-splash` too, and `pkill -x` killed the script,
left the animation holding the display, and cage then failed (r16; fixed in
r17).

## Built for the Cortex-A53

The S905X is four Cortex-A53 cores (ARMv8.0-A with the CRC and crypto
extensions; no ARMv8.1 atomics, no dot product, no SVE). Everything built
here is tuned for it:

| What | Flags |
| --- | --- |
| nebula-utils (C) | `-mcpu=cortex-a53+crc+crypto` |
| nebula-mpv (static ffmpeg and mpv) | `-mcpu=cortex-a53+crc+crypto` (through ffmpeg's `--cpu`: an `--extra-cflags -mcpu` is overridden by the one configure appends); ffmpeg's NEON code is on (NEON is baseline on ARMv8) |
| couchfin (Rust) | `-C target-cpu=cortex-a53 -C target-feature=+crc,+aes,+sha2` |
| kernel | The Cortex-A53 errata workarounds (819472, 824069, 826319, 827319, 843419, 845719), kernel-mode NEON, AES and GHASH on the crypto extensions |

Alpine's own packages are built for generic ARMv8-A (`aarch64`), which the
A53 runs as is; rebuilding them would gain little but scheduling.
