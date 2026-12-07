#!/bin/sh
# Boot the projector with its root filesystem served from this PC over USB.
#   tools/netboot.sh ROOT.EXT4 [EXTRA_CMDLINE]
# Tethered: nothing is written to the eMMC.  Uses the bring-up initramfs
# (tools/bringup) to bring up USB networking, then NBD (qemu-nbd on
# 172.16.42.2:9999, started once the link is up) and switch_root.
# Writes go to ROOT.EXT4 itself.  Ctrl-C stops serving (the projector's root
# then hangs).
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(realpath "$1")
k=$here/../work/linux/linux-6.18.28/arch/arm64/boot
initrd=${INITRD:-$here/../work/bringup-initramfs.cpio.gz}
"$here/tether-boot.sh" "$k/Image" "$k/dts/amlogic/meson-gxl-s905x-nebula-capsule-ii.dtb" "$initrd" \
    "console=ttyAML0,115200 console=tty0 nbdroot=172.16.42.2:9999 ${2:-}"
echo "waiting for the USB link..."
until ip -4 addr | grep -q 'inet 172.16.42.2/'; do sleep 1; done
echo "serving $root"
exec qemu-nbd -f raw -b 172.16.42.2 -p 9999 --persistent --shared=2 "$root"
