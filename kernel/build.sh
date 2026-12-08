#!/bin/sh
# Build the kernel: Linux $KVER from kernel.org with, in this order,
#   - the patches of pmaports' linux-postmarketos-amlogic that matter on this
#     board (pm_patches below; the others add or fix other boards),
#   - kernel/patches-libreelec: LibreELEC's stateless video decoder (amvdec)
#     and the fixes it needs (see its README),
#   - kernel/patches: this port's own patches,
# then pmaports' config and fragments, kernel/nebula.config, this port's DT
# and the out-of-tree nebula-mcu driver.
#   PMAPORTS=/path/to/pmaports [KVER=7.3.8] kernel/build.sh [WORKDIR]
# WORKDIR defaults to work/linux.  The tree is unpacked and patched once, into
# WORKDIR/linux-$KVER (a failed patch leaves WORKDIR/linux-$KVER.new behind);
# later runs only refresh the DT, the driver and nebula.config and rebuild.
# Builds on the host with clang/lld (make LLVM=1); no cross gcc needed.
# Output: WORKDIR/linux-$KVER/arch/arm64/boot/Image and dts/amlogic/*nebula*.dtb
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
pkg=${PMAPORTS:?set PMAPORTS to a pmaports checkout (v26.06)}/device/testing/linux-postmarketos-amlogic
ver=${KVER:-7.3.8}
pm_patches="
	0016-LOCAL-ALSA-Assign-internal-PCM-chmap-ELD-IEC958-kctl.patch
	0017-HACK-of-partial-revert-of-fdt.c-changes.patch
"
work=$(realpath -m "${1:-$here/../work/linux}")
src=$work/linux-$ver
if [ ! -d "$src" ]; then
    new=$src.new
    rm -rf "$new"
    mkdir -p "$new"
    curl -sfL "https://cdn.kernel.org/pub/linux/kernel/v${ver%%.*}.x/linux-$ver.tar.xz" |
        tar xJ -C "$new" --strip-components=1
    for p in $pm_patches; do
        echo "pmaports: $p"
        patch -d "$new" -p1 -s --no-backup-if-mismatch < "$pkg/$p"
    done
    for p in "$here"/patches-libreelec/*.patch "$here"/patches/*.patch; do
        echo "${p#"$here"/}"
        patch -d "$new" -p1 -s --no-backup-if-mismatch < "$p"
    done
    cp "$pkg/config-postmarketos-amlogic.aarch64" "$new/.config"
    (cd "$new" && scripts/kconfig/merge_config.sh -m .config \
        "$pkg/amlogic.config" "$pkg/misc.config" "$pkg/pmos.config" >/dev/null)
    echo 'dtb-$(CONFIG_ARCH_MESON) += meson-gxl-s905x-nebula-capsule-ii.dtb' >> "$new/arch/arm64/boot/dts/amlogic/Makefile"
    mv "$new" "$src"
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
# Every symbol nebula.config sets must have survived olddefconfig.
sed -n 's/^\(CONFIG_[A-Z0-9_]*\)=\(.*\)/\1=\2/p; s/^# \(CONFIG_[A-Z0-9_]*\) is not set/\1/p' "$here/nebula.config" |
while read -r want; do
    case $want in
    *=*) grep -qxF "$want" .config || echo "warning: nebula.config: $want did not stick" >&2 ;;
    *) ! grep -q "^$want=" .config || echo "warning: nebula.config: $want is set" >&2 ;;
    esac
done
nice make ARCH=arm64 LLVM=1 -j"$(nproc)" Image modules dtbs
