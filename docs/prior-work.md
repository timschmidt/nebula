# Prior work

Searched 2026-12-07 (web and GitHub). Claims below are the sources' own;
"checked" marks what this port has confirmed on the device.

## nuu987/oowow-d2421

<https://github.com/nuu987/oowow-d2421>, created 2026-11-29, three commits; its
README says the build was "done & tested ONLY by Gemini". The only Linux work
found for this model. It boots Khadas's OOWOW (a mainline-based rescue system
for the VIM1) from a USB stick, using the Khadas VIM device tree with only the
model renamed. Its claims:

| Claim | Status here |
| --- | --- |
| Board is DM8261, S905X, `gxl_p212_2g` | Checked: stock DT `amlogic-dt-id` |
| USB stick boot through `reboot update` over ADB, or holding HOME on the remote at power-on | Consistent with the stock env: `update` runs `recovery_from_udisk`, which runs `aml_autoscript` from FAT on USB, unsigned. HOME is the remote's update key (`irremote_update`) |
| Wi-Fi works; module called AP6255 (BCM43455) | Not yet checked |
| IR remote works with meson-ir, NEC | Stock DT agrees (custom code 0xf708) |
| Picture cropped by the light engine; they scale to 1224x688 at +28,+16 with `video=HDMI-A-1:1280x720@60e` | Stock U-Boot env sets `hdmimode=720p60hz` and a window `720p_w=1242 720p_h=700 720p_x=19 720p_y=10` |
| Light engine controller "DLPC3435" | Doubtful: the DLPC3435 takes parallel RGB, not HDMI, and drives an 854x480 DMD. Unverified |
| USB-C is charge only | Checked |
| Power-off reboots instead ("not fixed from mcu") | Expected: Android sends MCU command 0x501F before powering off ([protocol](mcu-protocol.md)) |
| "Secure boot with AVB, no way to unlock" | Unverified. U-Boot's `lock=10001000` env and its unsigned `aml_autoscript` and burning mode make the lock moot for booting Linux |

## Platform siblings

androidtv-guide lists only two Anker S905X models: the Capsule II (D2421) and
the Prizm II Pro (D2241). Nothing published ties others to SDMC. D4111 is the
original Capsule (not Amlogic).

## Not found

No root method, UART pinout, teardown chip list (FCC ID 2AOKB-D2421 has
internal photos, not fetched), USB Burning Tool image, full OTA package, GPL
source release, or anything on SDMC's "microcast" protocol or `MERGE.bin`.

## Mainline notes that apply

- Wi-Fi/BT on P212-style boards: `brcm,bcm4329-fmac` on `sd_emmc_a` and BT on
  `uart_A` are in the P212 dtsi. BCM43455 needs `brcmfmac43455-sdio.txt` NVRAM
  and `BCM4345C0.hcd` (both in the stock vendor partition, `nvram_ap6255.txt`
  and `/vendor/etc/bluetooth/BCM4345C0.hcd`).
- Suspend: upstream TF-A for GXL has no system suspend; the vendor BL31 uses a
  non-standard CPU_SUSPEND argument that was rejected upstream. Mainline
  suspend-to-RAM on GXL with the vendor BL31 is not expected to work; idle
  power has to come from s2idle, runtime PM and turning the light engine off.
- lima supports Mali-450 since 5.2.
- meson vdec (staging): MPEG-1/2, H.264 and VP9 on GXL; HEVC patches exist
  outside mainline (LibreELEC).
