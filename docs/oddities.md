# Out of the ordinary

Things about this projector that differ from what one would expect, in the
order they were found. Each says how it was found and whether it is certain.

## Connectors and access

- **The USB-C port carries no data.** With USB debugging on, nothing enumerated
  on the PC from the USB-C (charging) port. The SoC's only USB device port
  (`dwc2_a`, Android's `sys.usb.controller=c9100000.dwc2_a`) is wired to the
  **USB-A** port, the one meant for flash drives. With an A-to-C cable to a PC,
  Android enumerates as ADB/MTP (18d1:4e12) on it.
- **ADB listens on TCP 5555 out of the box.** The build sets
  `service.adb.tcp.port=5555`, so turning on USB debugging opens network ADB
  too, although Android TV's settings have no "network debugging" switch.
  `adb connect <ip>:5555` asks for the usual authorization on the projection.
- **A 64-bit SoC with a 32-bit system.** The S905X is ARMv8, but Android runs a
  32-bit 4.9.113 kernel (`uname -m` = armv7l) with armeabi-v7a userspace only.
- **Two fingerprints.** `ro.build.fingerprint` is
  `NEBULA/DM8261_NEBULA/DM8261:9/PI/20191230`, while the boot image and product
  partition say `Amlogic/ampere/ampere:9/PI/20220407`. The vendor partition's
  UTC date (1716541129, May 2024) is later than its text date (April 2022).
  Firmware version: `ro.sdmc.firmware.ver=9.5.60`.
- **SELinux hides almost everything from the shell user**: `/proc/cmdline`,
  `/proc/partitions`, block-device sizes in sysfs, device-tree properties (the
  node *names* are listable), `/vendor/app`. Yet `tar` over `adb exec-out`
  could read `/vendor/app/SDMCMicrocastService/*.apk`, which `adb pull` could
  not stat.

## The stock device tree

- It is Amlogic's generic `gxl_p212_2g` tree with SDMC additions. It enables an
  Ethernet MAC with internal PHY and a microSD slot, neither of which the
  projector has, and lists tuner/LNB GPIOs (`gpioctrl`) from a set-top box.
- Every I2C controller node is empty. The projector's peripherals (DLP
  controller, focus motor, G-sensor, charger, HDMI-input switch, touch keys)
  are all behind the light engine's MCU, reached over AO UART B (`ttyS4`).
- `dummy-battery` and `ro.boot.fake_battery=42`: Android's battery is fake; the
  real state comes from the MCU through SDMCMicrocastService.

## The light engine (光机)

- It has its own firmware (`MERGE.bin`), updated by Android over OTA. For the
  update, the projector puts the file in `/mnt/rsv/` and **turns itself into a
  USB mass-storage device**; the light engine reads the file from it
  ([protocol](mcu-protocol.md), commands 0x5015/0x5013). So the light engine
  has a USB host that reaches the SoC's OTG controller. How that shares the
  OTG port with the USB-A socket is not known yet.
- The vendor service logs every UART frame in hex to logcat (tag
  `MicrocastService`), which made checking the protocol possible without
  opening the case.
- **The HDMI input is a one-way switch.** 0x500F hands the picture to the
  light engine's own HDMI port; nothing the SoC sends brings its picture back,
  not even a reboot (the light engine stays powered). Only power off, power on
  does. Stock Android had no way back either. Couchfin asks before switching.
- **The light engine reads the IR remote itself** (it shares the receiver
  with the SoC) and has its own **Bluetooth speaker**. Found 2026-12-07 by
  sending every NEC command at the remote's address 0x08 from a phone's IR
  blaster while the light engine showed its HDMI input (log:
  `work/irsearch*.log`; the user watched the projector):

  | Command | What the light engine did |
  | --- | --- |
  | 0x8B | **Bluetooth speaker mode**: powers the SoC off and turns on a separate Bluetooth audio chip, "Capsule II", 50:E6:66:09:A6:F8 (A2DP sink, AVRCP; the SoC's own adapter is 08:E9:F6:76:89:E5). 0x8B again powers the SoC back on, showing the SoC's picture (Nura up in ~25 s) |
  | 0x9F-0xA1 | also ended in speaker mode (twice; exact code not pinned down). Once, 0x8B from there powered off instead |
  | 0x2F-0x34 | moved the focus (exact code not pinned down) |
  | 0x58 / 0x5D | volume up / down (the stock remote's volume keys) |
  | 0x9B-0x9E | dimmed the picture for a moment |

  No command at address 0x08 switches back from the HDMI input, and the
  stock remote has no Input key to look for: Android's keymap for it
  (`/vendor/etc/remote.tab1`, custom code 0xf708) maps no input or source
  key, and the Flipper IRDB file lists none. HDMI was chosen on screen.
  **0x8B twice does return**: into speaker mode and out again, which
  reboots the SoC onto its own input, as the owner expects stock did
  (on Android the boot animation hides it).
  0x0A (power) was not sent.
- **A phone's IR blaster arrives smeared.** Each mark reaches the receiver
  ~1.5 ms too long (gaps between marks nearly vanish), the same with
  Tarot's Remote app and with a raw LIRC sender, near or far. Mark-start to
  mark-start timing is intact, so the vendor U-Boot and the light engine
  decode it; Linux's NEC decoder, which times marks and spaces separately,
  doesn't.
- **The power key is a standby indicator, not a button.** The side button
  and the remote's power key go to the MCU, which does standby itself and
  holds the SoC's power-key line down for as long as the picture is dark;
  a long hold cuts the power with no warning. Treating the line as a button
  (2 s hold → power off) shut the projector down every time standby was
  used ([nura.md](nura.md#power)).
- **Switching to HDMI input holds the power button down.** The light engine
  pulls the SoC's power-key line (gpio-keys reports KEY_POWER pressed, no
  release) at the moment it switches. nebula-keyd took that for the button
  held 2 s and powered off cleanly (2026-12-07, logged by elogind as "Power
  key pressed short", then e-poweroff). keyd now ignores a press during
  which the SoC's HDMI link went down. With no HDMI cable plugged in, nothing
  else could have sent it.

## U-Boot burning mode

`adb reboot update` (no root needed) makes U-Boot wait about one second for
Amlogic's USB burning tool on the OTG port (1b8e:c003). It answers the
"optimus" protocol, version 0.7.0.16. Found by testing against U-Boot's GPL
source (khadas/u-boot `drivers/usb/gadget/v2_burning`):

- `bulkcmd` (request 0x34) runs any U-Boot command, unknown ones through
  `run_command`. This gives full U-Boot command access with the bootloader
  locked, and lets mainline Linux be loaded into DRAM and started without
  writing anything ([bring-up](bringup.md)).
- Raw memory reads (requests 0x02 and 0x12) are not served; they leave the
  endpoint stuck until a USB port reset.
- Storage commands (`mmc dev 1`, `store init`, `disk_initial 0`) take minutes
  the first time and their status reply never arrives in time; a late reply
  then answers the next command. The client drains stale replies before each
  command and treats `Continue:34` as "still busy".
- `upload store <part>` reads partitions by name at about 10.6 MB/s, except
  `reserved` and `env`, which it refuses.
- The environment partition (`env`) is refused by name too, but `amlmmc read
  env` into DRAM and `upload mem` reads it. `reserved` (partition table and
  keys) reads as zeros by every route: it is protected, and there is no copy
  of it ([backup](backup.md)).
- A command still running answers `Continue:34` (or `Continue:32` to a
  download) before its real status.
- `download mem` works in a fresh session without `disk_initial`; an earlier
  `failed:` was a late status reply from another command.
- Left alone, burning mode gives up after about four minutes and boots
  Android. A USB port reset sometimes ends it at once, sometimes not.
- **`adb reboot bootloader` hangs on the logo.** U-Boot's fastboot mode does
  not enumerate on USB here; only a power cycle (hold power 10 s) gets out.
- **The vendor U-Boot will not boot an unsigned kernel**: `booti`/`bootm`
  reset the board. `go` runs anything, which is how mainline U-Boot is
  started ([bring-up](bringup.md)).

## Memory and boot

- BL31 runs a 32 MiB secure OS at 0x05300000 (the `tee` partition), behind the
  memory firewall: a non-secure write there resets the SoC at once. The stock
  kernel's DT reserves it as `linux,secos`; mainline's GXL DT does not, but
  mainline U-Boot adds it from `AO_SEC_GP_CFG3/4`.
- U-Boot leaves the SoC watchdog's clock divider off (CTRL bit 25), so setting
  only the enable bit arms a watchdog that never fires.

## Under mainline Linux

- The OTG glue starts in host mode, so dwc2 fails its soft reset when it
  probes; the gadget needs the role switched to device and dwc2 bound again
  ([bring-up](bringup.md)).
- The light engine crops the left edge of the picture (overscan), as it does
  with the stock U-Boot's 720p output, where the env scales the picture into
  a 1242x700 window at 19,10.

- **The first touch on the top panel is swallowed.** After a few seconds idle,
  the first touch arrives as key index 9 ("none"), not as the key touched. It
  only wakes the panel. Stock Android ignores index 9, and so does the driver.
- **Shutdown needs the MCU.** PSCI SYSTEM_OFF alone restarts the board. Power
  stays off only if the SoC sends 0x501F (SET_POWER_OFF) first, which the
  `nebula-mcu` power-off handler does.

## Suspend under mainline Linux

Suspend-to-idle works since linux r10 (2026-12-08). Before that it went down and
never came back, and finding out why took these steps:

- **No log survives a power cut, and the board has no console.** The debug
  kernel keeps its console in the stock ramoops region (`ramoops@7400000`,
  `CONFIG_PSTORE_CONSOLE`). That RAM survives a reset but not a power cut.
  So kernel/patches/0006 adds `meson_gxbb_wdt.keep_in_suspend`, which keeps
  the SoC watchdog running through a suspend: a suspend that never resumes
  ends in a watchdog reset 60 s later. The kernel's last words are then in
  `/sys/fs/pstore/console-ramoops-0`, and nobody has to pull the power.
  `tools/suspend-test.py` drives this, together with
  `/sys/power/pm_test`.
- **Every driver suspends and resumes fine.** `pm_test` at `freezer`,
  `devices` and `platform` all came back. The pstore log of a real suspend
  ended at `PM: suspend-to-idle`: the SoC was asleep and nothing woke it.
- **The MCU's UART never armed its interrupt.** The serial core enables
  wakeup only through the port's tty device, and a serdev-owned port has
  none, so `power/wakeup` on the serdev controller does nothing. Waking on
  every byte would be wrong anyway: the MCU sends a heartbeat every ~30 s.
  kernel/patches/0007 instead keeps the UART's interrupt live through
  suspend (`IRQF_NO_SUSPEND`, from `wakeup-source` in the DT). nebula-mcu
  wakes the system with `pm_wakeup_hard_event()` only on keys and power
  requests; the heartbeat goes back to sleep. Its `wake_heartbeats=N`
  parameter wakes on every Nth heartbeat, for testing with nobody there.
- **meson-ir switched its decoder off for suspend** (kernel/patches/0008:
  with `wakeup-source` it stays on, as a wake interrupt).
- **The GXL GPIO interrupt controller had no `irq_set_wake`.**
  `enable_irq_wake()` on the standby line (GPIOAO_6, through `gpio_intc`)
  failed with `-ENXIO`, so the line was disabled for suspend. Its edge was
  only replayed after a key had woken the SoC. kernel/patches/0009 forwards
  the call to the GIC. The controller can't trigger on both edges, so only
  the rising edge (picture coming back) is a wake interrupt.
- **If the SoC wakes late, the light engine shows "Loading...".** In the
  first standby test the standby line couldn't wake the SoC yet. The light
  engine came out of standby and waited on its own "Loading..." screen, and
  didn't pick up the HDMI signal when a key woke the SoC two minutes
  later. Writing `off` and then `detect` to the HDMI connector's `status`
  brought the picture back. With the line waking the SoC at once, the
  picture is back about 2 s after the tap.

## The bootloader is signed and encrypted

The `bootloader` image (and its copies in `boot0`/`boot1`) has an Amlogic
`@AML` header at offset 0x10. Past the first 64 KiB it does not compress at
all (zlib ratio 1.00), and no U-Boot strings appear in it. So BL30, BL31, BL32
and the vendor U-Boot are encrypted with the device's AES key, besides being
RSA-signed. Only the BL2 header area is in clear (it holds strings like
"BL2: rpmb set key"). A vendor encrypts only when the SoC's secure-boot
eFuses are blown. The S905X boot ROM would then refuse any bootloader not
signed with SDMC/Anker's key, and a mainline U-Boot/TF-A bootloader in place of
the stock one would leave the board unbootable (USB ROM recovery would refuse
it too). This port therefore keeps the first 4 MiB and `reserved` as they are.
It starts mainline U-Boot from the vendor U-Boot (`go`) and owns everything
after that.

- **Suspending with the picture on can leave the light engine dark.** After
  a `pm_test=platform` suspend with the picture on (kernel 7.3.8), the wall
  stayed dark while the standby line said "on" and DRM said the HDMI link
  was active; neither a mode-set nor the lamp-on command helped, and the
  light engine later went into standby by itself (which nebula-keyd then
  answered with a real suspend). Standby → tap brings it back. Normal use
  never suspends with the picture on.

## Audio and keys under Linux

- **The speaker is on HDMI.** The light engine plays the HDMI audio stream;
  the SoC's analog DAC and the amplifier on GPIOH_5 do not reach the speaker.
- **The light engine's amplifier gain comes out of the factory at 100 %**, and
  full-scale audio clips into a crackle at that gain. Stock Android never sets
  it (0x5010), so the stock audio path must leave enough headroom. The port
  sets 70.
- **An unrequested KEY_POWER** reached elogind once, with nobody touching the
  projector, and it shut down. Candidates: HDMI-CEC from the light engine
  (meson_ao_cec maps CEC power to KEY_POWER), or the MCU on a draining
  battery (the projector had been unplugged). nebula-keyd now logs the source
  of every power-key event.
- The bring-up initramfs's reboot-on-any-key handler explains the reboot when
  the top touch keys were first tested: it watched every input device.

## Boot and reboot

- **The reboot reason register is secure-only.** AO_SEC_SD_CFG15 (0xc810023c)
  reads back from the non-secure world, but writes are ignored. Amlogic's
  BL31 takes the reason as the first argument of PSCI SYSTEM_RESET
  (`smc 0x84000009, 3` = update, i.e. USB burning mode). Mainline PSCI passes
  none, so `nebula-mcu` has a restart handler and a `reboot_mode` attribute.
  busybox's `reboot update` drops the argument.
- **Burning mode waits about one second for a host**, then runs the rest of
  the vendor `update` script (SD card, USB stick, recovery). Untended, it
  ended at a frozen boot logo, needing a long press of the power button.
- **The USB-A port has no ID pin**, so the mainline OTG glue picked host mode
  and the device controller (dwc2) failed to probe. Patched to honour
  `role-switch-default-mode` (kernel/patches/0002).
- **`reserved` can't be read from the vendor U-Boot** (zeros or refusal) but
  reads normally from mainline Linux.
- **Android hangs without its cache partition.** Overwriting `cache` (the
  first Nura stage) left stock Android at the boot animation, before ADB, so
  `adb reboot update` was gone too. The remaining ways into burning mode
  without opening the case: HOME on the IR remote at power-on, or a running
  Linux that sets the reboot reason.
- **Burning mode won't run `amlmmc read` before `mmcinfo`**, and then stops
  answering USB altogether.
- **Two postmarketOS devices on one PC share 172.16.42.1.** With the Jelly
  Star phone plugged in as well, `172.16.42.1` is whichever USB network came
  up last. Check `ip -br addr` and the device on the interface (`lsusb -t`)
  before running `tools/*.sh` or `install-emmc.sh`; they assume the Nebula.
- **A mouse pointer in the middle of the picture.** cage 0.3 draws its
  default arrow when the session starts, even with no pointer device: the IR
  receiver and HDMI-CEC advertise mouse axes (rc-core's IR-mouse emulation),
  but marking them not-a-mouse in udev didn't hide it. An mpv window hides it
  until the next session, which made it look intermittent. nebula-session
  now points `XCURSOR_PATH` at an invisible cursor theme (nebula-utils r12).
- **`rc-service greetd restart` leaves the old session's D-Bus daemon
  running** (and its socket in `/tmp`, which is on the root filesystem, not
  tmpfs): greetd terminates `dbus-run-session`, which then can't stop its
  daemon. A session that ends by itself (couchfin or cage exiting) cleans
  up, and shutdown ends them all, so only repeated restarts during
  development pile them up; `ps | grep 'dbus-daemon.*--session'` shows them.

## Video and screen mirroring under Linux

- **NetworkManager deletes Wi-Fi Direct groups it didn't make.** NM 1.52
  reacts to wpa_supplicant's `GroupStarted` by wrapping the new interface;
  nothing holds on to the wrapper, and disposing it calls
  `RemoveInterface`, so any group formed outside NM is gone about a second
  later. Marking `p2p-*` unmanaged isn't enough on its own. nebula-utils r19
  denies that one D-Bus method with a mandatory policy. Also: a plain
  `unmanaged-devices=` in a later NM snippet replaces earlier ones (the
  device package's usb0); `+=` adds.
- **brcmfmac reorders received packets.** The AP6256 delivers bursts up to
  20 places out of order and 100-250 ms late, especially a key frame's
  ~200 packets, while losing none. TCP doesn't care, but RTP video turns
  into smears. The Miracast daemon carries a reorder buffer.
- **`iw dev p2p-… del` can hang the Wi-Fi chip's SDIO link** (Wi-Fi gone
  until a reboot); removing a group through wpa_supplicant is safe.
- **Zero-copy video in mpv's GL output is red on lima.** The CbCr plane of
  a hardware frame imported as an EGL image reads with Cr pegged at 1.0
  under `vo=gpu` (GLES2 "dumb mode"); copied back, or shown through the
  compositor (`vo=dmabuf-wayland`), the colours are right.
- **Zero-copy video was BT.601 in the compositor.** wlroots' GLES renderer
  imports YCbCr dmabufs with no matrix hint and Mesa defaults to BT.601, so
  HD video through `dmabuf-wayland` had dark reds and greenish yellows (only
  wlroots' Vulkan renderer reads the colour-representation state). The
  port's wlroots0.20 r10 guesses by size, as players do.
- **`hwdec=auto-safe` doesn't include the V4L2 request decoders,** so a
  player asking for "safe" hardware decoding gets software decoding here.
- **musl's 128 KiB thread stacks are too small for ffmpeg's MPEG-TS probe;**
  nebula-mpv links with a 2 MiB default.
- **mpv hangs on SIGTERM while reading an idle UDP stream** (ffmpeg's UDP
  receive thread blocks until the next packet); couchfin kills it with
  SIGKILL.
- **GNOME Network Displays' sound track starts deselected in mpv** (it is
  announced before audio arrives), and without sound mpv times video by a
  clock that starts after its probe: half a second of extra delay.
  couchfin selects the track explicitly.
- **After a suspend the Wi-Fi Direct device stays stopped.** Without
  WoWLAN cfg80211 stops every wireless interface on suspend; wlan0 is
  brought up again, the netdev-less P2P device isn't, and wpa_supplicant
  doesn't notice (its listens fail with `Network is down`; `P2P_LISTEN`,
  toggling P2P, and cycling wlan0 don't help). `iw wdev <id> p2p start`
  does; nebula-miracast r22 runs it after each resume. The id changes every
  time wpa_supplicant starts (0x2, then 0x61, ...).
- **Wi-Fi Direct pairing: answer, don't call back.** Answering a source's
  negotiation request with a negotiation of one's own took ~31 s against a
  PC (each side calling on the other's listen channel), and an extra
  `P2P_LISTEN` after authorizing made the projector miss the source's last
  frame 4 times in 10. Authorize and stay put: 18 of 20 in a median 2 s.
- **Testing mirroring from a Fedora PC:** firewalld's `nm-shared` zone
  (the Wi-Fi Direct group, when the PC is the client) rejects the source's
  RTSP port 7236; GNOME Network Displays opens it itself, scripts don't.
