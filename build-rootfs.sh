#!/bin/sh
# Build the Nura root and boot filesystems for the Nebula Capsule II.
#   ./build-rootfs.sh SSH_PUBLIC_KEY NEW_OUTPUT_DIRECTORY [PACKAGE_DIRECTORY...]
#
# From packages.txt plus this port's packages (work/packages/repo, made by
# build-packages.sh) and any further directories of .apk files.  Writes
# boot.ext4 (pmOS_boot) and root.ext4 (pmOS_root).  The root filesystem also
# holds a copy of /boot, so it can be booted on its own over NBD
# (tools/netboot.sh).  Everything runs as root in one container, so owners,
# modes and setuid bits reach the filesystems.  The account "nura" has no
# password; log in with the key.
set -eu
[ "$#" -ge 2 ] || { sed -n '3s/^# //p' "$0" >&2; exit 2; }
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
pmaports=$(realpath "${PMAPORTS:?set PMAPORTS to a pmaports checkout (v26.06)}")
key=$(realpath "$1")
mkdir "$2"
output=$(realpath "$2")
shift 2
mkdir "$output/packages"
for directory in "$root/work/packages/repo" "$@"; do
    cp "$directory"/*.apk "$output/packages/"
done

podman run --rm --platform linux/arm64 --security-opt label=disable \
    --cap-add SYS_ADMIN,MKNOD --tmpfs /work:size=12g,dev,suid,exec \
    -v "$root:/port:ro" -v "$pmaports:/pmaports:ro" -v "$key:/key.pub:ro" -v "$output:/output" \
    docker.io/arm64v8/alpine:3.24 sh -euc '
        apk add -q coreutils e2fsprogs e2fsprogs-extra
        cd /work
        nura=/work/nura
        local=/work/repository/aarch64
        mkdir -p "$nura/etc/apk/keys" "$local"
        cp /output/packages/*.apk "$local/"
        ln -s aarch64 "${local%/*}/noarch"
        (cd "$local" && apk index -q --allow-untrusted -o APKINDEX.tar.gz ./*.apk)
        cp /etc/apk/keys/* /pmaports/main/postmarketos-keys/*.pub "$nura/etc/apk/keys/"
        cat > "$nura/etc/apk/repositories" <<REPOSITORIES
https://dl-cdn.alpinelinux.org/alpine/v3.24/main
https://dl-cdn.alpinelinux.org/alpine/v3.24/community
https://mirror.nura.eco/postmarketos/v26.06/postmarketos
REPOSITORIES
        mkdir -p "$nura/dev" "$nura/proc" "$nura/sys" "$nura/usr/bin" "$nura/usr/lib" "$nura/usr/sbin"
        ln -s usr/bin usr/lib usr/sbin "$nura/"
        # A mount point of its own, so df works inside the chroot (boot-deploy).
        mount --bind "$nura" "$nura"
        mount -t proc proc "$nura/proc"
        mount --bind /dev "$nura/dev"
        # /boot is a partition of its own, and boot-deploy checks its free space.
        mkdir "$nura/boot"
        mount -t tmpfs -o size=128m boot "$nura/boot"
        add() {
            apk --root "$nura" --arch aarch64 --allow-untrusted \
                --repository /work/repository add "$@"
        }
        add --initdb alpine-baselayout busybox
        add $(sed "s/#.*//" /port/packages.txt)

        chroot "$nura" adduser -D -s /bin/ash nura
        for group in audio input video netdev seat plugdev wheel; do
            chroot "$nura" addgroup nura "$group" 2>/dev/null || true
        done
        install -d -m 700 -o 1000 -g 1000 "$nura/home/nura/.ssh"
        install -m 600 -o 1000 -g 1000 /key.pub "$nura/home/nura/.ssh/authorized_keys"
        install -d -m 700 "$nura/root/.ssh"
        install -m 600 /key.pub "$nura/root/.ssh/authorized_keys"
        for service in alsa chronyd bluetooth dbus elogind greetd nebula-bt-agent networkmanager sshd; do
            chroot "$nura" rc-update -q add "$service" default
        done
        # No RTC survives power-off: start from the last shutdown time, not 1970,
        # until chrony has the network time.
        chroot "$nura" rc-update -q del hwclock boot 2>/dev/null || true
        chroot "$nura" rc-update -q add swclock boot
        echo nebula > "$nura/etc/hostname"
        cp -a "$nura/boot" /work/boot.files
        umount "$nura/dev" "$nura/proc" "$nura/boot"
        cp -a /work/boot.files/. "$nura/boot/"
        find "$nura/var/cache/apk" -type f ! -name "APKINDEX.*" -delete
        rm -rf "$nura/var/cache/mkinitfs"
        test -s "$nura/boot/initramfs"
        test -s "$nura/boot/extlinux/extlinux.conf"
        cat "$nura/boot/extlinux/extlinux.conf"

        size=$(($(du -sm "$nura" | cut -f1) * 5 / 4 + 256))
        truncate -s 128M /output/boot.ext4
        truncate -s "${size}M" /output/root.ext4
        mkfs.ext4 -Fq -L pmOS_boot -d /work/boot.files /output/boot.ext4
        mkfs.ext4 -Fq -L pmOS_root -d "$nura" /output/root.ext4
        e2fsck -fn /output/boot.ext4 && e2fsck -fn /output/root.ext4
        apk --root "$nura" info -v | sort > /output/installed.txt
    '
rm -r "$output/packages"
ls -l "$output"
