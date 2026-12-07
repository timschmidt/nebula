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
| Wi-Fi | SDIO on SD_EMMC_A; power GPIOX_6, IRQ GPIOX_7, 32 kHz from PWM_E | brcmfmac (vendor uses Broadcom `dhd`; exact chip unknown, read SDIO IDs under Linux) | S |
| Bluetooth | UART A with RTS/CTS (vendor ttyS1); reset GPIOX_17 | hci_uart bcm | S |
| Debug console | AO UART A (GPIOAO_0/1), 115200 | meson_uart | S |
| Light-engine MCU | AO UART B (vendor ttyS4, stock pinmux `uart_tx/rx_ao_b_0`, which should be GPIOAO_4/5), 115200 8N1 | meson_uart + userspace ([protocol](mcu-protocol.md)) | S |
| Picture | HDMI TX to the light engine | meson-drm + dw-hdmi | S |
| Speaker | Internal DAC (T9015 "acodec") line out to an amplifier enabled by GPIOH_5 | snd-soc-meson-gx + t9015 + simple-amplifier | S |
| Power key | GPIOAO_6, active low (stock `gpio_keypad`) | gpio-keys-polled | S |
| IR receiver | AO remote input, NEC, custom code 0xf708 | meson-ir | S |
| USB | USB-A socket on the OTG controller (dwc2); USB-C is charging only | dwc2 + dwc3-meson-g12a glue, role switch | S |
| Status LED | GPIODV_24 (stock `sys_led`, `/sys/class/sdmc/sys_led`) | gpio-leds | S |
| GPU | Mali-450 MP3 | lima | S |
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
