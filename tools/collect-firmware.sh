#!/bin/sh
# Collect the Wi-Fi/Bluetooth firmware this board needs from the stock vendor
# partition (backup/fs/vendor.tar), renamed for the mainline drivers.
#   tools/collect-firmware.sh [VENDOR_TAR] [OUTDIR]     -> OUTDIR/brcm/...
# The blobs are Broadcom's and are not redistributed in this repository.
#   Wi-Fi: AP6256 module, BCM43456 (SDIO 02d0:a9bf, brcmfmac "BCM4345/9")
#   BT:    BCM4345C5 on UART A (btbcm chip id 130)
set -eu
tar=${1:-backup/fs/vendor.tar} out=${2:-work/firmware}
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
tar -xf "$tar" -C "$tmp" --wildcards '*etc/wifi/buildin/fw_bcm43456c5_ag.bin' \
    '*etc/wifi/buildin/nvram_ap6256.txt' '*etc/bluetooth/BCM4345C5.hcd'
mkdir -p "$out/brcm"
b=brcm/brcmfmac43456-sdio
cp "$(find "$tmp" -name fw_bcm43456c5_ag.bin)" "$out/$b.bin"
cp "$(find "$tmp" -name nvram_ap6256.txt)" "$out/$b.txt"
ln -sf brcmfmac43456-sdio.txt "$out/$b.anker,nebula-capsule-ii.txt"
cp "$(find "$tmp" -name BCM4345C5.hcd)" "$out/brcm/BCM4345C5.hcd"
ls -l "$out/brcm"
