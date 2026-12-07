#!/bin/sh
# Run U-Boot commands on the chain-loaded mainline U-Boot over fastboot and
# print what each one wrote to the console (needs CONFIG_FASTBOOT_CMD_OEM_CONSOLE).
#   fbrun.sh 'cmd 1' 'cmd 2' ...
fastboot oem console >/dev/null 2>&1    # drain old output
for c in "$@"; do
    printf '=> %s\n' "$c"
    timeout 30 fastboot oem run:"$c" 2>&1 | grep -q OKAY || echo "   (command failed or did not return)"
    timeout 10 fastboot oem console 2>&1 | sed -n 's/^(bootloader) //p'
done
