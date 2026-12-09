# Nura on the Anker Nebula Capsule II

Sources, tools and notes for running Nura (postmarketOS v26.06) on the Anker
Nebula Capsule II pocket projector, model D2421.

| | |
| --- | --- |
| SoC | Amlogic S905X (GXL), 4x Cortex-A53, Mali-450 MP3 |
| RAM / storage | 2 GiB DDR3, 8 GB eMMC |
| Main board | SDMC "ampere" (DM8261), a derivative of Amlogic's P212 reference |
| Stock OS | Android TV 9, 32-bit userspace on a 32-bit 4.9.113 kernel, firmware 9.5.60 (2022-04-07) |
| Display | DLP light engine (720p) fed by the SoC's HDMI output; it has its own MCU |
| Light-engine MCU | Focus motor, keystone, battery and charger, HDMI-input switch, top touch keys; UART at 115200 8N1 ([protocol](docs/mcu-protocol.md)) |

## Documents

| Document | Contents |
| --- | --- |
| [docs/backup.md](docs/backup.md) | Factory backup over USB and how to restore it |
| [docs/hardware.md](docs/hardware.md) | What is on the board and how each part is reached |
| [docs/mcu-protocol.md](docs/mcu-protocol.md) | The light engine's MCU protocol, from the vendor service |
| [docs/bringup.md](docs/bringup.md) | Booting mainline Linux without touching the eMMC, and the bring-up log |
| [docs/install.md](docs/install.md) | Installing Nura on the eMMC: layout, boot chain, getting back in |
| [docs/nura.md](docs/nura.md) | Nura packages, images, booting them over USB, audio, Bluetooth speaker, keys |
| [docs/oddities.md](docs/oddities.md) | Everything out of the ordinary found on this device |

## Layout

| Path | Contents |
| --- | --- |
| `kernel/` | Device tree, config fragment and `build.sh` for the kernel |
| `uboot/` | Config fragment and `build.sh` for the chain-loaded mainline U-Boot |
| `tools/amlburn.py` | Client for Amlogic U-Boot's USB burning mode: commands, partition reads, DRAM loads, tethered boot |
| `tools/backup-emmc.py` | Back up every eMMC partition |
| `tools/nebula-mcu.py` | Talk to the light engine's MCU |
| `tools/tether-boot.sh` | Boot a kernel from RAM: Android → burning mode → mainline U-Boot → Linux |
| `tools/mkbootimg.py`, `tools/fbrun.sh` | Boot image builder; U-Boot commands and console over fastboot |
| `tools/nsh` | Run a command on the bring-up initramfs over USB |
| `tools/bringup/` | A minimal initramfs with a shell over USB; watchdog stub |
| `tools/udev/` | udev rule for burning mode |
| `stock-inventory/` | What the stock firmware contains: properties, packages, services, device tree |

## Status

Nura (postmarketOS, mainline Linux 7.3) is installed on the full eMMC and
boots unattended through the signed vendor bootloader, SSH about 13 s after
reset ([install](docs/install.md)). Working: display through the light
engine, couchfin with a Projector settings page (focus, keystone,
orientation, picture, HDMI input), automatic keystone and autofocus, sound
(speaker over HDMI, the headphone jack), Bluetooth speaker (aptX HD), the
light engine's own Bluetooth speaker mode (IR 0x8B), Wi-Fi, the IR remote and
touch keys, battery reporting with a clean shutdown at 3 %, hardware video
decoding (H.264, HEVC and VP9 up to 10-bit and 4K, MPEG-2, VC-1/WMV3;
zero-copy to the compositor), screen mirroring over Miracast (tested from GNOME; Windows and Android
speak the same protocol but are untested), a
WireGuard VPN that can come up before Jellyfin, and a kaleidoscopic boot
animation in place of the console ([nura.md](docs/nura.md)). HDMI input works one way: coming
back restarts the projector, as on the stock firmware
([oddities](docs/oddities.md)). Standby is the light engine's own (the power
button or remote), and pauses a playing video; Wi-Fi can be chosen in
couchfin's Settings. Battery: about 2.5 h of video, Anker's rating: the
projector switches the light engine to its battery image mode while
unplugged, which stock Android left to the user (1 h 40 min in the default
mode; [power](docs/nura.md#power)). Joining Wi-Fi from couchfin is tested end to
end. The stock remote has no Input key (its keymap,
`/vendor/etc/remote.tab1`, has none; HDMI was picked on screen, as in
couchfin's settings). In the light engine's standby the SoC
suspends to idle and wakes on the side button, the remote, the touch keys
and the MCU's power requests ([power](docs/nura.md#power)). Android can be restored
from the [backup](docs/backup.md).

Backups and large build products live under `backup/` and `work/`, which git
ignores.
