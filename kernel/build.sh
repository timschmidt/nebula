#!/bin/sh
# Build the kernel: pmaports' linux-postmarketos-amlogic (same version, patches
# and config) plus kernel/patches, kernel/nebula.config and this port's DT.
#   PMAPORTS=/path/to/pmaports kernel/build.sh [WORKDIR]     (default work/linux)
# Builds on the host with clang/lld (make LLVM=1); no cross gcc needed.
# Output: WORKDIR/linux-$VER/arch/arm64/boot/Image and dts/amlogic/*nebula*.dtb
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
pkg=${PMAPORTS:?set PMAPORTS to a pmaports checkout (v26.06)}/device/testing/linux-postmarketos-amlogic
work=$(realpath -m "${1:-$here/../work/linux}")
ver=$(sed -n 's/^pkgver=//p' "$pkg/APKBUILD")
src=$work/linux-$ver
mkdir -p "$work"
if [ ! -d "$src" ]; then
    curl -sfL "https://cdn.kernel.org/pub/linux/kernel/v${ver%%.*}.x/linux-$ver.tar.xz" | tar xJ -C "$work"
    for p in $(sed -n '/^source="/,/^"/p' "$pkg/APKBUILD" | grep -o '[^[:space:]]*\.patch'); do
        patch -d "$src" -p1 -s < "$pkg/$p"
    done
    for p in "$here"/patches/*.patch; do patch -d "$src" -p1 -s < "$p"; done
    cp "$pkg/config-postmarketos-amlogic.aarch64" "$src/.config"
    echo 'dtb-$(CONFIG_ARCH_MESON) += meson-gxl-s905x-nebula-capsule-ii.dtb' >> "$src/arch/arm64/boot/dts/amlogic/Makefile"
fi
cp "$here/dts/meson-gxl-s905x-nebula-capsule-ii.dts" "$src/arch/arm64/boot/dts/amlogic/"
# Out-of-tree drivers for this board, built as part of the tree.
cp "$here/drivers/nebula-mcu.c" "$src/drivers/misc/"
grep -q NEBULA_MCU "$src/drivers/misc/Makefile" ||
    echo 'obj-$(CONFIG_NEBULA_MCU) += nebula-mcu.o' >> "$src/drivers/misc/Makefile"
grep -q NEBULA_MCU "$src/drivers/misc/Kconfig" || sed -i '$i\
config NEBULA_MCU\
\ttristate "Anker Nebula Capsule II light-engine MCU"\
\tdepends on SERIAL_DEV_BUS && POWER_SUPPLY && INPUT\
\thelp\
\t  Battery, touch keys, focus, keystone and power control through\
\t  the projector MCU on the Anker Nebula Capsule II.\
' "$src/drivers/misc/Kconfig"
cd "$src"
scripts/kconfig/merge_config.sh -m .config "$here/nebula.config" >/dev/null
make ARCH=arm64 LLVM=1 olddefconfig >/dev/null
nice make ARCH=arm64 LLVM=1 -j"$(nproc)" Image modules dtbs
