#!/bin/sh
# Build the bring-up initramfs (see init).
# Usage: build-initramfs.sh BUSYBOX_STATIC KERNEL_BUILD_DIR OUTPUT.cpio.gz [FIRMWARE_DIR]
# BUSYBOX_STATIC must include udhcpd and telnetd (Debian's busybox-static
# does; Alpine's moves them to busybox-extras).  All kernel modules go in,
# decompressed (busybox modprobe reads plain .ko), and init loads them by
# modalias.  FIRMWARE_DIR, if given, becomes /lib/firmware.
set -eu
busybox=$1 kbuild=$(realpath "$2") out=$(realpath -m "$3") fw=${4:-}
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
mkdir -p "$root/bin" "$root/lib/firmware" "$root/dev" "$root/etc"
cp "$busybox" "$root/bin/busybox"
cp "$here/init" "$root/init"
make -s -C "$kbuild" ARCH=arm64 LLVM=1 modules_install INSTALL_MOD_PATH="$root" INSTALL_MOD_STRIP=1 >/dev/null
find "$root/lib/modules" -name '*.ko.zst' -exec zstd -q -d --rm {} +
find "$root/lib/modules" -name '*.ko.xz' -exec xz -d {} +
kver=$(ls "$root/lib/modules")
rm -f "$root/lib/modules/$kver/build" "$root/lib/modules/$kver/source"
depmod -b "$root" "$kver"
[ -n "$fw" ] && cp -r "$fw"/. "$root/lib/firmware/"
(cd "$root" && find . | cpio -o -H newc --quiet | gzip -6) > "$out"
ls -la "$out"
