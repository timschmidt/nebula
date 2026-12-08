#!/usr/bin/env python3
"""One suspend-to-idle test on the projector, safe to run unattended.

    suspend-test.py LEVEL [HEARTBEATS]

LEVEL is a /sys/power/pm_test level (freezer, devices, platform: the kernel
undoes the suspend by itself after 5 s at that step; the deeper levels don't
apply to suspend-to-idle) or "none" for a real suspend. HEARTBEATS N makes a
real suspend end on the light-engine MCU's Nth heartbeat (~30 s apart;
nebula-mcu's wake_heartbeats), so it needs nobody at the projector.
Without it, a remote key, a touch key or the end of the light engine's
standby wakes it.

Needs the debug kernel (CONFIG_PM_DEBUG, pstore console, and
kernel/patches/0006 for meson_gxbb_wdt.keep_in_suspend). For a pm_test level
or HEARTBEATS 1, which should be back within 5 s or 30 s, it opens
/dev/watchdog with a 60 s timeout and keeps the watchdog running through the
suspend, so a projector that never comes back is reset by the SoC watchdog
instead of needing a power cut; the kernel's messages up to the hang are
then in /sys/fs/pstore/console-ramoops-0 after the reboot. Every
precondition is checked before anything is changed: on any doubt it exits
without suspending. Results go to /root/suspend-test.log and the kernel log.
"""
import fcntl
import os
import struct
import sys
import time

WDIOC_SETTIMEOUT = 0xC0045706  # _IOWR('W', 6, int)
KEEP = "/sys/module/meson_gxbb_wdt/parameters/keep_in_suspend"
PM_TEST = "/sys/power/pm_test"
HEARTBEATS = "/sys/module/nebula_mcu/parameters/wake_heartbeats"
LOG = "/root/suspend-test.log"
LEVELS = ("freezer", "devices", "platform", "none")


def read(p):
    with open(p) as f:
        return f.read().strip()


def write(p, v):
    with open(p, "w") as f:
        f.write(v)


def log(msg):
    line = f"{time.strftime('%T')} suspend-test: {msg}"
    with open(LOG, "a") as f:
        f.write(line + "\n")
    try:
        write("/dev/kmsg", "<4>" + line + "\n")
    except OSError:
        pass
    print(line, flush=True)
    os.sync()


def main():
    if len(sys.argv) not in (2, 3) or sys.argv[1] not in LEVELS:
        sys.exit(__doc__)
    level = sys.argv[1]
    beats = sys.argv[2] if len(sys.argv) == 3 else "0"
    if not beats.isdigit():
        sys.exit("HEARTBEATS must be a number")
    beats = int(beats)
    guard = level != "none" or beats == 1  # back within 60 s, or reset

    # Preconditions, before anything changes.
    for p in (KEEP, PM_TEST, "/sys/power/pm_print_times", "/dev/watchdog"):
        if not os.path.exists(p):
            sys.exit(f"missing {p}: not the debug kernel? nothing done")
    if "[s2idle]" not in read("/sys/power/mem_sleep"):
        sys.exit("mem_sleep isn't s2idle: nothing done")
    if "freeze" not in read("/sys/power/state").split():
        sys.exit("no freeze in /sys/power/state: nothing done")
    if beats and not os.path.exists(HEARTBEATS):
        sys.exit(f"missing {HEARTBEATS}: nothing done")

    write(PM_TEST, level)
    if f"[{level}]" not in read(PM_TEST):
        sys.exit(f"pm_test didn't take {level}: {read(PM_TEST)}")
    write(KEEP, "Y" if guard else "N")
    if read(KEEP) != ("Y" if guard else "N"):
        write(PM_TEST, "none")
        sys.exit("keep_in_suspend didn't take: nothing done")
    write("/sys/module/printk/parameters/console_suspend", "N")
    write("/proc/sys/kernel/printk", "8")  # every message reaches the pstore console
    write("/sys/power/pm_print_times", "1")
    if os.path.exists("/sys/power/pm_debug_messages"):
        write("/sys/power/pm_debug_messages", "1")
    if beats:
        write(HEARTBEATS, str(beats))

    if guard:
        wd = os.open("/dev/watchdog", os.O_WRONLY)
        fcntl.ioctl(wd, WDIOC_SETTIMEOUT, struct.pack("i", 60))
    log(f"suspending: pm_test={level} heartbeats={beats or '-'} "
        f"watchdog={'60 s' if guard else 'off'} "
        f"success={read('/sys/power/suspend_stats/success')}")
    t = time.monotonic()
    try:
        write("/sys/power/state", "freeze")
        rc = "ok"
    except OSError as e:
        rc = f"error {e}"
    took = time.monotonic() - t
    if guard:
        os.write(wd, b"V")  # magic close: stop the watchdog
        os.close(wd)
    write(PM_TEST, "none")
    write(KEEP, "N")
    if beats:
        write(HEARTBEATS, "0")
    stats = {f: read(f"/sys/power/suspend_stats/{f}")
             for f in ("success", "fail", "last_failed_dev", "last_failed_step")
             if os.path.exists(f"/sys/power/suspend_stats/{f}")}
    log(f"back after {took:.1f} s: {rc} {stats}")


if __name__ == "__main__":
    main()
