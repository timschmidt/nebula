#!/bin/sh
# Write Nura to the projector's eMMC (docs/install.md).
#   tools/install-emmc.sh LAYOUT IMAGEDIR      LAYOUT: cache | full
# IMAGEDIR holds boot.ext4 and root.ext4 from build-rootfs.sh; U-Boot comes
# from work/uboot/u-boot-emmc.bin (VARIANT=emmc uboot/build.sh).
#
# The projector must be running Nura netbooted (tools/netboot.sh) with the
# same layout on its command line, so the writes go through bounded
# partitions, never the whole disk:
#   tools/netboot.sh ROOT.EXT4 "$(tools/install-emmc.sh LAYOUT --cmdline)"
#
# Layouts (offsets in MiB; Android's MPT regions, docs/install.md):
#   cache: everything inside Android's old "cache" (108-1228); Android stays
#          intact, for a first test.  Root 856 MiB.
#   full:  root over logo..data (1252-7456), 6204 MiB.  Android is gone.
# Never touched: bootloader (0-4), reserved (36-100), env (1236-1244).
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
top=$(dirname "$here")
case "${1:-}" in
    cache) root_part=856M@372M ;;
    full)  root_part=6204M@1252M ;;
    *) echo "usage: $0 cache|full IMAGEDIR | $0 cache|full --cmdline" >&2; exit 1 ;;
esac
parts="mmcblk1:8M@108M(nura-uboot)ro,256M@116M(pmOS_boot),$root_part(pmOS_root)"
if [ "${2:-}" = --cmdline ]; then
    echo "blkdevparts=$parts"
    exit 0
fi
src=$(realpath "$2")
uboot=$top/work/uboot/u-boot-emmc.bin
out=$top/work/install
O="-o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR"
nsh() { ssh $O root@172.16.42.1 "$@"; }

# Expected partitions: name start(sectors) size(sectors)
mib() { echo $(( ${1%M} * 2048 )); }
root_size=${root_part%@*}; root_start=${root_part#*@}
expect="1 $(mib 108M) $(mib 8M)
2 $(mib 116M) $(mib 256M)
3 $(mib $root_start) $(mib $root_size)"

echo "== checking the projector's partitions"
nsh 'grep -o "blkdevparts=[^ ]*" /proc/cmdline'
echo "$expect" | while read -r n start size; do
    got=$(nsh "cat /sys/block/mmcblk1/mmcblk1p$n/start /sys/block/mmcblk1/mmcblk1p$n/size" | tr '\n' ' ')
    [ "$got" = "$start $size " ] || { echo "mmcblk1p$n is '$got', expected '$start $size'"; exit 1; }
done
nsh 'grep -q "/dev/mmcblk1" /proc/mounts' && { echo "something on mmcblk1 is mounted"; exit 1; }

echo "== preparing images in $out"
mkdir -p "$out"
cp "$uboot" "$out/u-boot-emmc.bin"
cp --sparse=always "$src/boot.ext4" "$out/boot.ext4"
cp --sparse=always "$src/root.ext4" "$out/root.ext4"
e2fsck -fy "$out/boot.ext4" >/dev/null
resize2fs "$out/boot.ext4" 256M >/dev/null 2>&1
# The kernel finds the partitions through the extlinux command line.
debugfs -R 'cat /extlinux/extlinux.conf' "$out/boot.ext4" 2>/dev/null |
    sed "s|blkdevparts=[^ ]*|blkdevparts=$parts|" > "$out/extlinux.conf"
grep -q "blkdevparts=$parts" "$out/extlinux.conf"
debugfs -w -R 'rm /extlinux/extlinux.conf' "$out/boot.ext4" >/dev/null 2>&1
debugfs -w -R "write $out/extlinux.conf /extlinux/extlinux.conf" "$out/boot.ext4" >/dev/null 2>&1
debugfs -R 'cat /extlinux/extlinux.conf' "$out/boot.ext4" 2>/dev/null | grep append
e2fsck -fy "$out/root.ext4" >/dev/null || true
# boot-deploy rebuilds extlinux.conf from deviceinfo on every kernel upgrade.
# The device package carries the full layout; any other layout is pinned in
# /etc/deviceinfo, read after it.
debugfs -R 'cat /etc/deviceinfo' "$out/root.ext4" 2>/dev/null |
    sed '/eMMC layout (docs\/install.md)/d;/^deviceinfo_kernel_cmdline=/d' > "$out/deviceinfo"
if [ "$1" != full ]; then
    # /usr/share/deviceinfo/deviceinfo is a symlink; debugfs doesn't follow it
    di=$(debugfs -R 'stat /usr/share/deviceinfo/deviceinfo' "$out/root.ext4" 2>/dev/null |
        sed -n 's/.*link dest: "\(.*\)"/\1/p')
    cmdline=$(debugfs -R "cat /usr/share/deviceinfo/${di:-deviceinfo}" "$out/root.ext4" 2>/dev/null |
        sed -n 's/^deviceinfo_kernel_cmdline="\(.*\)"$/\1/p' | sed "s|blkdevparts=[^ ]*|blkdevparts=$parts|")
    [ -n "$cmdline" ] || { echo "no deviceinfo_kernel_cmdline in root.ext4"; exit 1; }
    printf '# eMMC layout (docs/install.md); tools/install-emmc.sh sets this\ndeviceinfo_kernel_cmdline="%s"\n' "$cmdline" >> "$out/deviceinfo"
fi
debugfs -w -R 'rm /etc/deviceinfo' "$out/root.ext4" >/dev/null 2>&1
debugfs -w -R "write $out/deviceinfo /etc/deviceinfo" "$out/root.ext4" >/dev/null 2>&1
debugfs -w -R 'sif /etc/deviceinfo mode 0100644' "$out/root.ext4" >/dev/null 2>&1
debugfs -R 'cat /etc/deviceinfo' "$out/root.ext4" 2>/dev/null | grep -c blkdevparts || true
# -f: resize2fs's minimum estimate is conservative; e2fsck checks the result
resize2fs -f "$out/root.ext4" "$root_size" >/dev/null 2>&1 || { echo "root.ext4 does not fit $root_size"; exit 1; }
e2fsck -fn "$out/root.ext4" >/dev/null

write() {   # FILE PARTITION
    size=$(stat -c %s "$1")
    echo "== $(basename "$1") ($((size >> 20)) MiB) -> /dev/$2"
    nsh "blockdev --setrw /dev/$2"
    gzip -1 -c "$1" | nsh "gunzip -c | dd of=/dev/$2 bs=4M iflag=fullblock conv=fsync 2>&1 | tail -1"
    want=$(sha256sum < "$1" | cut -d' ' -f1)
    got=$(nsh "head -c $size /dev/$2 | sha256sum" | cut -d' ' -f1)
    [ "$want" = "$got" ] || { echo "verify FAILED on /dev/$2"; exit 1; }
    echo "   verified"
}

write "$out/u-boot-emmc.bin" mmcblk1p1
write "$out/boot.ext4" mmcblk1p2
write "$out/root.ext4" mmcblk1p3
nsh 'blockdev --setro /dev/mmcblk1p1; sync'
echo "== done.  Test without changing the vendor environment: docs/install.md"
