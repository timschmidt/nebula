#!/bin/sh
# Build the bring-up initramfs (see init).
# BUSYBOX_STATIC must include udhcpd and telnetd (Debian's busybox-static
# does; Alpine's moves them to busybox-extras).
# Usage: build-initramfs.sh BUSYBOX_STATIC KERNEL_BUILD_DIR OUTPUT.cpio.gz
set -eu
busybox=$1 kbuild=$2 out=$(realpath -m "$3")
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
mkdir -p "$root/bin" "$root/lib/modules" "$root/dev"
cp "$busybox" "$root/bin/busybox"
cp "$here/init" "$root/init"
# Gadget stack, in load order (module name = file name).
# pwm-meson provides the Wi-Fi module's 32 kHz clock (wifi32k).
mods="pwm-meson libcomposite u_ether usb_f_ncm u_serial usb_f_acm"
: > "$root/modules"
for m in $mods; do
    f=$(find "$kbuild" -name "$m.ko" | head -1)
    [ -n "$f" ] || { echo "skip $m (built in?)"; continue; }
    cp "$f" "$root/lib/modules/"
    echo "$m" >> "$root/modules"
done
(cd "$root" && find . | cpio -o -H newc --quiet | gzip -9) > "$out"
ls -la "$out"
