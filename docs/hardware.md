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
| Light-engine MCU | AO UART B, GPIOAO_4/5 (`/dev/ttyAML2` under mainline), 115200 8N1 | meson_uart ([protocol](mcu-protocol.md)) | T (events received, ACK and battery query work) |
| Picture | HDMI TX to the light engine; EDID prefers 1280x720 | meson-drm + dw-hdmi, with the overscan patch (`kernel/patches/`) | T |
| Speaker | Internal DAC (T9015 "acodec") line out to an amplifier enabled by GPIOH_5 | snd-soc-meson-gx + t9015 + simple-amplifier | T (card registers; playback not yet tried) |
| Power key | GPIOAO_6, active low (stock `gpio_keypad`) | gpio-keys-polled (no IRQ mapping for GX GPIOs in mainline) | T (input device registers) |
| IR receiver | AO remote input, NEC, custom code 0xf708 | meson-ir | T (key events) |
| USB | USB-A socket on the OTG controller (dwc2); USB-C is charging only. Something full-speed sits on the host controller's second port (`usb 1-2`) but never finishes enumerating | dwc2 + dwc3-meson-g12a glue, role switch | T (gadget mode, after a dwc2 rebind) |
| Status LED | GPIODV_24 (stock `sys_led`, `/sys/class/sdmc/sys_led`) | gpio-leds | S |
| GPU | Mali-450 MP3 | lima; devfreq 125-744 MHz | T (probes) |
| Video decode | Amlogic VDEC | meson-vdec (staging, V4L2 M2M) | S |

## Behind the MCU

The MCU owns everything specific to a projector. Commands and events are in
[mcu-protocol.md](mcu-protocol.md).

| Feature | How |
| --- | --- |
| Focus | Motor steps 0x5027/0x5028, position 0x5029, autofocus on/off 0x501A |
| Keystone | Manual 0x5003/0x5004 (-40..40), auto 0x5016/0x5021, event 0x5032 |
| Battery and charger | Percent 0x501C, charging 0x501D, details 0x5020, event 0x5034 |
| Power | Sleep/off/reboot request event 0x5030; light on/off 0x5026 (inferred) |
| HDMI input | 0x500F switches the light engine to the HDMI input |
| Touch keys on top | Event 0x5036 |
| Projection orientation, colour temperature, image mode | 0x5009, 0x500B, 0x5018 |
