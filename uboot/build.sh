#!/bin/sh
# Build the mainline U-Boot that the vendor U-Boot chain-loads (docs/bringup.md).
#   [VARIANT=emmc] uboot/build.sh [WORKDIR]      (default work/uboot)
#     -> WORKDIR/u-boot-$VER/u-boot.bin, copied to WORKDIR/u-boot-tether.bin
#        or WORKDIR/u-boot-emmc.bin
# tether (default): waits in fastboot for tools/tether-boot.sh.
# emmc: boots the installed system (nebula-capsule-ii-emmc.config).
# Builds rootless in an x86_64 Alpine container with the aarch64-none-elf
# cross compiler.  The board device tree is this port's kernel DT.
set -eu
VER=${UBOOT_VER:-2026.10}
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
top=$(dirname "$here")
work=$(realpath -m "${1:-$top/work/uboot}")
src=$work/u-boot-$VER
mkdir -p "$work"
[ -d "$src" ] || curl -sfL "https://github.com/u-boot/u-boot/archive/refs/tags/v$VER.tar.gz" | tar xz -C "$work"
cp "$top/kernel/dts/meson-gxl-s905x-nebula-capsule-ii.dts" "$src/dts/upstream/src/arm64/amlogic/"
printf '#include "meson-gxl-u-boot.dtsi"\n' > "$src/arch/arm/dts/meson-gxl-s905x-nebula-capsule-ii-u-boot.dtsi"
rm -f "$src/.config"
variant=${VARIANT:-tether}
podman run --rm -e variant="$variant" -v "$src:/src:Z" -v "$here:/cfg:ro,Z" docker.io/library/alpine:3.22 sh -euc '
apk add -q make gcc musl-dev gcc-aarch64-none-elf binutils-aarch64-none-elf bison flex dtc \
    python3 py3-setuptools py3-elftools py3-libfdt swig openssl-dev gnutls-dev util-linux-dev \
    bc linux-headers perl bash
cd /src
export CROSS_COMPILE=aarch64-none-elf-
make -s p212_defconfig
scripts/kconfig/merge_config.sh -m .config /cfg/nebula-capsule-ii.config >/dev/null
[ "$variant" = tether ] || scripts/kconfig/merge_config.sh -m .config /cfg/nebula-capsule-ii-$variant.config >/dev/null
echo CONFIG_DEFAULT_DEVICE_TREE=\"amlogic/meson-gxl-s905x-nebula-capsule-ii\" >> .config
make -s olddefconfig
make -s -j$(nproc)
'
cp "$src/u-boot.bin" "$work/u-boot-$variant.bin"
ls -l "$work/u-boot-$variant.bin"
