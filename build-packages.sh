#!/bin/sh
# Build this port's packages in an emulated arm64 Alpine container.
#   PMAPORTS=/path/to/pmaports ./build-packages.sh [PACKAGE...]
# Default: kernel, firmware and device.  Run kernel/build.sh and
# kernel/stage-packages.sh first.  PMAPORTS (postmarketOS v26.06) supplies
# devicepkg-dev.  Results and the local signing key go to work/packages.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
pmaports=$(realpath "${PMAPORTS:?set PMAPORTS to a pmaports checkout (v26.06)}")
output=$root/work/packages
[ "$#" -gt 0 ] || set -- linux-anker-nebula-capsule-ii firmware-anker-nebula-capsule-ii device-anker-nebula-capsule-ii
mkdir -p "$output/keys" "$output/repo" "$root/work/cargo-cache"

podman run --rm --platform linux/arm64 --security-opt label=disable \
    -v "$root/pmaports:/overlay:ro" -v "$pmaports:/pmaports:ro" -v "$output:/output" \
    -v "$root/work/cargo-cache:/cargo" \
    docker.io/arm64v8/alpine:3.24 sh -euc '
        apk add -q alpine-sdk zstd
        for helper in devicepkg_build devicepkg_package; do
            install -Dm755 "/pmaports/main/devicepkg-dev/$helper.sh" "/usr/bin/$helper"
        done
        adduser -D builder && addgroup builder abuild
        install -d -o builder -g builder /home/builder/.abuild /home/builder/work
        if ! ls /output/keys/*.rsa >/dev/null 2>&1; then
            su builder -c "PACKAGER=nebula abuild-keygen -an"
            cp /home/builder/.abuild/*.rsa* /output/keys/
        fi
        cp /output/keys/* /home/builder/.abuild/ && cp /output/keys/*.pub /etc/apk/keys/
        key=$(ls /home/builder/.abuild/*.rsa)
        echo "PACKAGER_PRIVKEY=\"$key\"" > /home/builder/.abuild/abuild.conf
        chown -R builder:builder /home/builder /cargo
        for package do
            for source in /overlay/device/testing /overlay/main /pmaports/main; do
                [ ! -d "$source/$package" ] || break
            done
            cp -r "$source/$package" /home/builder/work/
            chown -R builder:builder "/home/builder/work/$package"
            (
                cd "/home/builder/work/$package"
                depends=$(set +u; . ./APKBUILD && echo "$makedepends" | tr -s "[:space:]" "\n" | grep -v "^devicepkg-dev$" | tr "\n" " ")
                [ -z "$depends" ] || apk add -q $depends
                su builder -c "CARGO_HOME=/cargo REPODEST=/home/builder/repo abuild -d -P /home/builder/repo"
            )
            rm -rf "/home/builder/work/$package"
        done
        cp /home/builder/repo/*/aarch64/*.apk /output/repo/
    ' build "$@"
ls -l "$output/repo"
