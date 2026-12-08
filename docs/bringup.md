# Booting mainline Linux

How this port runs a mainline kernel on the Capsule II without writing to the
eMMC, and what was learned getting there.

## The tethered boot path

```
Android ──adb reboot update──▶ vendor U-Boot, burning mode (USB 1b8e:c003)
        ──amlburn.py chain──▶  mainline U-Boot v2026.10 in DRAM (fastboot, 18d1:4ee0)
        ──fastboot stage + continue──▶ Linux (bootm of an Android boot image)
```

One command does all of it, from Android with ADB authorised or from either
U-Boot:

    tools/tether-boot.sh Image meson-gxl-s905x-nebula-capsule-ii.dtb initramfs.cpio.gz ["cmdline"]

Everything runs from RAM, and a power cycle returns to stock Android.

### Pieces

| Piece | Source | Build |
| --- | --- | --- |
| Mainline U-Boot | v2026.10, `p212_defconfig` + [`uboot/nebula-capsule-ii.config`](../uboot/nebula-capsule-ii.config), this port's DT | `uboot/build.sh` (rootless podman, Alpine `gcc-aarch64-none-elf`) |
| Kernel | Mainline 7.3.8 (6.18.28 at bring-up) with pmaports `linux-postmarketos-amlogic`'s patches and config, LibreELEC's amvdec decoder ([`kernel/patches-libreelec`](../kernel/patches-libreelec)) + [`kernel/nebula.config`](../kernel/nebula.config) | `PMAPORTS=... kernel/build.sh` (host clang/lld) |
| Device tree | [`kernel/dts/meson-gxl-s905x-nebula-capsule-ii.dts`](../kernel/dts/meson-gxl-s905x-nebula-capsule-ii.dts) | built by both of the above |
| Bring-up initramfs | [`tools/bringup/`](../tools/bringup/) | `tools/bringup/build-initramfs.sh BUSYBOX KERNEL_TREE OUT` |

The bring-up initramfs mounts nothing from the eMMC. It brings up a USB gadget
on the USB-A port (NCM network plus ACM serial): the PC gets 172.16.42.2 by
DHCP. The projector at 172.16.42.1 offers telnet on port 23 (a person's shell)
and a plain `/bin/sh` on TCP 2323 for scripts (`tools/nsh 'command'`). It logs
to the projection. Pressing any key, the side power button or the IR remote,
runs `reboot -f`, which lands back in Android.

The mainline U-Boot keeps no environment (`ENV_IS_NOWHERE`). Its bootcmd is
`fastboot usb 0; abootimg addr 0x20000000; bootm 0x20000000; fastboot usb 0`.
`tools/fbrun.sh 'cmd' ...` runs U-Boot commands over fastboot (`oem run`) and
prints their console output (`oem console`, from `CONSOLE_RECORD`). That is
the only way to see U-Boot's output: there is no UART access without opening
the case. `fastboot reboot` returns to Android.

### Memory map used

| Range | What |
| --- | --- |
| 0x00000000-0x01000000 | ROM/firmware (reserved) |
| 0x01000000 | Mainline U-Boot, loaded by the vendor U-Boot (it relocates itself to the top of RAM) |
| 0x01200000 | Kernel Image (2 MiB aligned, text_offset 0) |
| 0x05000000-0x05300000 | BL31 (secure monitor) |
| 0x05300000-0x07300000 | BL32, the secure OS. **Firewalled: a non-secure write resets the SoC** |
| 0x07400000 | ramoops (same place as the stock kernel) |
| 0x0B000000 | initramfs |
| 0x0F000000 | DTB |
| 0x10000000-0x10200000 | BL31 (second region) |
| 0x20000000-0x40000000 | Fastboot buffer |

## Bring-up log

### 2026-12-07: first boot

1. **The vendor `booti` resets the board.** Loading Image, DTB and initramfs into
   DRAM over burning mode works, and readback matched byte for byte. Running
   `booti` drops USB at once, and Android re-enumerates 20 s later, which is a
   cold boot. The likely cause is the vendor U-Boot's secure-boot image check;
   the kernel never runs. The vendor `go` has no such check. So mainline U-Boot
   is chain-loaded with `go 0x1000000`, the same trick pmaports'
   `s905_autoscript` uses on TV boxes, and the vendor U-Boot never boots Linux
   itself.
2. **Mainline U-Boot needed `abootimg addr`.** With `CMD_ABOOTIMG` enabled,
   `bootm` takes an Android image from the `abootimg addr` setting, not from
   its argument. Unset, every `bootm` failed with "Incorrect boot image
   header", and the fastboot `boot` command then calls `do_reset()`. That looked
   like a kernel crash until a stub "kernel" (an Image header plus a loop)
   reset the board the same way. The fix: stage the image, set `abootimg addr`,
   then run `bootm` outside the fastboot handler.
3. **Secure memory at 0x05300000-0x07300000.** BL31 reports a 32 MiB BL32 there
   (`AO_SEC_GP_CFG3/4`; the stock kernel's DT calls it `linux,secos`). An
   earlier burning-mode download of the initramfs to 0x06000000 killed the
   vendor U-Boot. Mainline U-Boot adds this region to the kernel's DT
   reserved-memory by itself; the port's DT reserves it too.
4. **Linux boots, with fbcon on the projection.** The mainline display driver
   drives the HDMI link to the light engine with no further changes. The
   picture is shifted: the left few columns are lost to the light engine's
   overscan.
5. **USB gadget.** On GXL, the OTG glue (`dwc3-meson-g12a`, `dr_mode = "otg"`)
   starts in host mode. dwc2 probes first and fails
   (`dwc2_core_reset: HANG! Soft Reset timeout GRSTCTL_CSFTRST`), because it has
   no PHY clock until the port is routed to it. The initramfs sets the role
   switch to `device` and then binds dwc2 again. After that, NCM and ACM
   enumerate on the PC.
6. Still open from the first boot log: the Wi-Fi SDIO power sequence is
   deferred (`wifi32k` and a reset control not ready); `PWM_MESON` is now
   built in. There are no sound cards yet (their drivers are modules).

7. **Later the same day**: all modules go into the bring-up
   initramfs and load by modalias. With the vendor firmware
   (`tools/collect-firmware.sh`), Wi-Fi (BCM43456) and Bluetooth (BCM4345C5)
   come up. brcmfmac needs `/proc/sys/kernel/modprobe` to point at busybox,
   because it request_module()s `brcmfmac-wcc`. The MCU answers on
   `/dev/ttyAML2`. It **retransmits an event back to back until it is ACKed**,
   and a GET battery (0x501C) returns 100 %.
8. **Overscan, measured.** `tools/calib/overscan-pattern.py` was drawn on
   `/dev/fb0` with the inset off (`meson_drm.overscan=1,1,1,1`). The light
   engine loses about 20 px left, 18-20 px right, and 10 px top and bottom.
   The DT now sets margins of 22/12/22/12, and the yellow edge line shows on
   all four sides.

9. **MCU driver** ([`kernel/drivers/nebula-mcu.c`](../kernel/drivers/nebula-mcu.c),
   `CONFIG_NEBULA_MCU`, copied into `drivers/misc` by `kernel/build.sh`). It
   binds to the `mcu` child of `&uart_AO_B` and ACKs every event. It reports
   firmware `V0.0.28_20240203`. It provides:
   - `nebula-battery` and `nebula-ac` power supplies; plugged-in, full and
     discharging (-1.5 A at 97 %) were all reported correctly;
   - the "Nebula touch keys" input device; all eight keys were checked;
   - sysfs controls on `/sys/bus/serial/devices/serial1-0/`;
   - a power-off handler. **`poweroff` now really powers off.** Without
     0x501F the board restarts, as the oowow port saw.

   Module parameter `nebula_mcu.trace=1` logs every received frame.

How each stage was observed: U-Boot through `oem console`. The kernel through
the projected console: the user photographed it. A watchdog-arming stub (see
below) gives an unattended reset after a hang.

### Tools for blind debugging

- `tools/fbrun.sh`: U-Boot console over fastboot.
- A stub Image that arms the SoC watchdog and spins. Its register writes:
  TCNT `0xc11098d8` = timeout in ms, RESET `0xc11098dc` = 0, then CTRL
  `0xc11098d0` |= bit 18 (enable) | bit 25 (clock divider enable; U-Boot
  leaves it off, and without it the counter never ticks). Run through a boot
  path, it tells "the code was reached" (reset after the timeout) apart from
  "reset before it ran" (immediate).
