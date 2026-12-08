#!/bin/sh
# Cross-compile couchfin for the projector on an x86_64 PC, in a few minutes
# instead of the ~55 of the emulated package build: for trying a change on the
# device (scp the binary over /usr/bin/couchfin).  Packages still come from
# build-packages.sh.
#   tools/cross-couchfin.sh [COUCHFIN_CHECKOUT]
# Needs clang, lld, rustup's aarch64-unknown-linux-musl target and podman (for
# the Alpine arm64 sysroot, made once in work/sysroot-arm64).
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
src=$(realpath "${1:-$here/../../couchfin}")
R=$here/../work/sysroot-arm64
if [ ! -d "$R/usr/lib/gcc" ]; then
	mkdir -p "$R"
	podman run --rm --platform linux/arm64 -v "$R:/out:Z" docker.io/arm64v8/alpine:3.24 sh -c \
		'apk add -q musl-dev gcc fontconfig-dev freetype-dev libxkbcommon-dev alsa-lib-dev wayland-dev mesa-dev
		 tar -C / -cf - usr/lib usr/include lib | tar -C /out -xf -'
	# absolute symlinks would point into the host
	(cd "$R" && find . -type l -lname '/*' | while read -r l; do
		ln -sf "$(realpath -m --relative-to="$(dirname "$l")" ".$(readlink "$l")")" "$l"
	done)
fi
R=$(realpath "$R")
t=--target=aarch64-alpine-linux-musl
export CC_aarch64_unknown_linux_musl="clang $t --sysroot=$R"
export CXX_aarch64_unknown_linux_musl="clang++ $t --sysroot=$R"
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER=clang
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_RUSTFLAGS="-C target-feature=-crt-static,+crc,+aes,+sha2 -C target-cpu=cortex-a53 -C link-arg=$t -C link-arg=--sysroot=$R -C link-arg=-fuse-ld=lld"
export PKG_CONFIG_SYSROOT_DIR=$R PKG_CONFIG_LIBDIR=$R/usr/lib/pkgconfig:$R/usr/share/pkgconfig PKG_CONFIG_ALLOW_CROSS=1
export CARGO_TARGET_DIR=$here/../work/couchfin-cross
cd "$src"
cargo build --release --target aarch64-unknown-linux-musl --bins
ls -la "$CARGO_TARGET_DIR/aarch64-unknown-linux-musl/release/couchfin"
