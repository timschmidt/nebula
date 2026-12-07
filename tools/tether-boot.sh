#!/bin/sh
# Boot a kernel on the projector from RAM, without writing to the eMMC.
#   tether-boot.sh IMAGE DTB INITRAMFS [CMDLINE]
# Path: Android (adb reboot update) or Nura (ssh reboot update) --> vendor U-Boot burning mode --(go)-->
# mainline U-Boot (fastboot) --(stage + continue, bootm)--> Linux.  The vendor U-Boot's
# own bootm/booti cannot be used: they reset the board on unsigned images.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
py=${PYTHON:-$here/../work/venv/bin/python}
uboot=${UBOOT:-$here/../work/uboot/u-boot-tether.bin}   # uboot/build.sh
cmdline=${4:-"console=ttyAML0,115200 console=tty0 loglevel=7"}

if ! fastboot devices | grep -qi fastboot; then
    if lsusb -d 1b8e:c003 >/dev/null 2>&1; then
        :
    elif ssh -o BatchMode=yes -o ConnectTimeout=3 -o StrictHostKeyChecking=no \
            -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR root@172.16.42.1 true 2>/dev/null; then
        # A running Nura: reboot with nebula-mcu's reboot_mode=update enters burning mode
        echo "rebooting Nura into burning mode"
        (sleep 2; ssh -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
            -o LogLevel=ERROR root@172.16.42.1 'echo update > /sys/bus/serial/devices/serial1-0/reboot_mode; sync; reboot' >/dev/null 2>&1) &
    else
        echo "waiting for Android ADB"
        timeout 180 adb wait-for-usb-device
        (sleep 2; adb -d reboot update) &
    fi
    "$py" -I "$here/amlburn.py" chain "$uboot" | grep -v 'MB/s'
    for i in $(seq 1 30); do fastboot devices | grep -qi fastboot && break; sleep 1; done
fi
img=$(mktemp --suffix=.img)
trap 'rm -f "$img"' EXIT
"$here/mkbootimg.py" "$1" "$3" "$2" "$img" "$cmdline"
# U-Boot's bootcmd is "fastboot usb 0; bootm 0x20000000; fastboot usb 0":
# stage the image in the fastboot buffer, then leave fastboot to boot it.
fastboot stage "$img"
fastboot continue
