# Hardware

What is on the Capsule II's main board and how each part is reached. Sources:
the stock device tree (`stock-inventory/dt/ampere-stock.dts`, read from the
`_aml_dtb` area over burning mode), the vendor init scripts and apps, and
tests on the device. GPIO names follow mainline's
`include/dt-bindings/gpio/meson-gxl-gpio.h`, whose numbering the vendor 4.9
kernel shares.

Status: **S** = from the stock firmware only, **T** = tested under mainline.

## SoC side

| Part | Connection | Mainline driver | Status |
| --- | --- | --- | --- |
| eMMC 8 GB | SD_EMMC_C, 8 bit, HS200, reset BOOT_9 | meson-gx-mmc | S |
| Wi-Fi | AP6256 module: BCM43456 (SDIO 02d0:a9bf, brcmfmac "BCM4345/9") on SD_EMMC_A; power GPIOX_6, IRQ GPIOX_7, 32 kHz from PWM_E | brcmfmac + vendor firmware 7.45.96.150 and `nvram_ap6256.txt` (`tools/collect-firmware.sh`) | T (driver up; scan not yet tried) |
| Bluetooth | BCM4345C5 (btbcm chip id 130, "Ampak_CL1", BT 5.2) on UART A with RTS/CTS; reset GPIOX_17 | hci_uart bcm + vendor `BCM4345C5.hcd` | T (patch loads, hci0 up) |
| Debug console | AO UART A (GPIOAO_0/1), 115200; not brought out, so unused | meson_uart | S |
| CPU | 4x A53, 100 MHz-1.512 GHz | SCPI cpufreq, schedutil | T |
| Light-engine MCU | AO UART B, GPIOAO_4/5 (`/dev/ttyAML2` under mainline), 115200 8N1 | `nebula-mcu` serdev driver (`kernel/drivers/`, [protocol](mcu-protocol.md)) | T (battery, AC, touch keys, focus, keystone, power-off all verified) |
| Picture | HDMI TX to the light engine; EDID prefers 1280x720 | meson-drm + dw-hdmi, with the overscan patch (`kernel/patches/`) | T |
| Speaker | Internal DAC (T9015 "acodec") line out to an amplifier enabled by GPIOH_5 | snd-soc-meson-gx + t9015 + simple-amplifier | Not used: the speaker plays HDMI audio through the light engine ([nura.md](nura.md#audio)) |
| Power key | GPIOAO_6, active low (stock `gpio_keypad`) | gpio-keys-polled (no IRQ mapping for GX GPIOs in mainline) | T (input device registers) |
| IR receiver | AO remote input, NEC, custom code 0xf708 | meson-ir | T (key events) |
| USB | USB-A socket on the OTG controller (dwc2); USB-C is charging only. Something full-speed sits on the host controller's second port (`usb 1-2`) but never finishes enumerating | dwc2 + dwc3-meson-g12a glue, role switch | T (gadget mode, after a dwc2 rebind) |
| Status LED | GPIODV_24 (stock `sys_led`, `/sys/class/sdmc/sys_led`) | gpio-leds | S |
| GPU | Mali-450 MP3 | lima; devfreq 125-744 MHz | T (probes) |
| Video decode | Amlogic VDEC | meson-vdec (staging, V4L2 M2M) + kernel patches 0003-0005 | T (H.264 to 1080p, mpv and GStreamer; [nura.md](nura.md#video)) |

## Behind the MCU

The MCU owns everything specific to a projector. Commands and events are in
[mcu-protocol.md](mcu-protocol.md).

Under Linux these go through `nebula-mcu`. Its attributes live in
`/sys/bus/serial/devices/serial1-0/`.

| Feature | MCU | Linux interface | Status |
| --- | --- | --- | --- |
| Focus | Steps 0x5027 (+) / 0x5028 (-), position 0x5029, autofocus 0x501A/0x5022, thermal compensation 0x502A/B | `focus_step` (signed), `focus_position`, `autofocus`, `thermal_focus` | T (motor moves, counter tracks; autofocus refocuses by itself after the projector is moved, e.g. position 55 → 15) |
| Keystone | Manual 0x5003/0x5004 (-40..40), auto 0x5016/0x5021, event 0x5032 | `keystone`, `auto_keystone` (poll()able) | T (auto keystone corrects the picture as the projector is tilted, -7..37 seen; events decoded) |
| Battery and charger | 0x501C, 0x501D, 0x5020, event 0x5034 | power supplies `nebula-battery`, `nebula-ac` | T |
| Power | Request event 0x5030; power off 0x501F; "light" 0x5026 | `poweroff` cuts power; KEY_SLEEP on a sleep request; `light` | T (power off). 0x5026 `[0]` alone leaves the picture on: the LED goes dark only without an HDMI signal ([nura.md](nura.md#power)) |
| HDMI input | 0x500F | `hdmi_input` (write 1) | T: switches; back by a power cycle or IR 0x8B twice ([oddities.md](oddities.md)) |
| Touch keys on top | Event 0x5036 | input "Nebula touch keys" | T (all 8) |
| Headset | 0x501E, event 0x5038 | SW_HEADPHONE_INSERT | T (plug and unplug events; the 3.5 mm jack is on the light engine, like the speaker: it plays the HDMI audio and the light engine mutes the speaker by itself) |
| Orientation, colour temperature, image mode | 0x5009, 0x500B, 0x5018 | `projection`, `color_temp`, `image_mode` | T (read) |
