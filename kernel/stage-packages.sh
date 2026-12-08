#!/bin/sh
# Stage the built kernel and the vendor firmware as abuild sources for
# pmaports/device/testing/{linux,firmware}-anker-nebula-capsule-ii, and update
# those packages' checksums.  Run after kernel/build.sh and
# tools/collect-firmware.sh.  The tarballs stay out of git.
#   kernel/stage-packages.sh [KERNEL_TREE] [FIRMWARE_DIR]
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$here/..
# Default: the newest built tree under work/linux.
newest=$(ls -d "$root"/work/linux/linux-*/arch/arm64/boot/Image | sort -V | tail -1)
tree=$(realpath "${1:-${newest%/arch/arm64/boot/Image}}")
fw=$(realpath "${2:-$root/work/firmware}")
pk=$root/pmaports/device/testing
ver=$(make -s -C "$tree" ARCH=arm64 LLVM=1 kernelrelease)
stage=$(mktemp -d "$root/work/stage.XXXXXX")
trap 'rm -rf "$stage"' EXIT

make -s -C "$tree" ARCH=arm64 LLVM=1 INSTALL_MOD_PATH="$stage/k" INSTALL_MOD_STRIP=1 modules_install
rm -f "$stage/k/lib/modules/$ver/build" "$stage/k/lib/modules/$ver/source"
install -Dm644 "$tree/arch/arm64/boot/Image" "$stage/k/boot/vmlinuz"
install -Dm644 "$tree/arch/arm64/boot/dts/amlogic/meson-gxl-s905x-nebula-capsule-ii.dtb" \
    "$stage/k/boot/dtbs/amlogic/meson-gxl-s905x-nebula-capsule-ii.dtb"
install -Dm644 "$tree/.config" "$stage/k/usr/share/kernel/anker-nebula-capsule-ii/config"
echo "$ver" > "$stage/k/usr/share/kernel/anker-nebula-capsule-ii/kernel.release"
kpkg=$pk/linux-anker-nebula-capsule-ii
rm -f "$kpkg"/*.tar.zst
tar -C "$stage/k" --owner=0 --group=0 -cf - boot lib usr | zstd -q -19 -T0 -o "$kpkg/nebula-kernel.tar.zst"

mkdir -p "$stage/f/lib/firmware/brcm"
cp -a "$fw"/brcm/* "$stage/f/lib/firmware/brcm/"
ln -sf brcmfmac43456-sdio.bin "$stage/f/lib/firmware/brcm/brcmfmac43456-sdio.anker,nebula-capsule-ii.bin"
fpkg=$pk/firmware-anker-nebula-capsule-ii
rm -f "$fpkg"/*.tar.zst
tar -C "$stage/f" --owner=0 --group=0 -cf - lib | zstd -q -19 -T0 -o "$fpkg/nebula-firmware.tar.zst"

# Version and checksums into the APKBUILDs.
sed -i "s/^pkgver=.*/pkgver=$(echo "$ver" | sed 's/[^0-9.].*//')/" "$kpkg/APKBUILD"
for p in "$kpkg" "$fpkg"; do
    f=$(ls "$p"/*.tar.zst)
    sum=$(sha512sum "$f" | cut -d' ' -f1)
    sed -i "/^sha512sums=\"/,/^\"/c\\sha512sums=\"\\n$sum  $(basename "$f")\\n\"" "$p/APKBUILD"
done
ls -l "$kpkg"/*.tar.zst "$fpkg"/*.tar.zst
