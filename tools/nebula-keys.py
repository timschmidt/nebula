#!/usr/bin/env python3
"""Press keys in the projector's session from a virtual keyboard (/dev/uinput),
for tests without anyone at the remote. Run on the projector as root:

    nebula-keys.py right right enter      (names: KEY_* without the prefix)

Each key is pressed and released, 0.3 s apart.
"""
import fcntl, os, struct, sys, time

KEYS = {"esc": 1, "enter": 28, "backspace": 14, "up": 103, "left": 105, "right": 106,
        "down": 108, "home": 102, "back": 158, "menu": 139, "space": 57}
UI_SET_EVBIT, UI_SET_KEYBIT, UI_DEV_CREATE, UI_DEV_DESTROY = 0x40045564, 0x40045565, 0x5501, 0x5502
EV_SYN, EV_KEY = 0, 1


def event(fd, typ, code, val):
    os.write(fd, struct.pack("llHHi", 0, 0, typ, code, val))


def main():
    names = sys.argv[1:]
    bad = [n for n in names if n.lower() not in KEYS]
    if not names or bad:
        sys.exit(__doc__ + f"\nknown: {' '.join(KEYS)}")
    fd = os.open("/dev/uinput", os.O_WRONLY | os.O_NONBLOCK)
    fcntl.ioctl(fd, UI_SET_EVBIT, EV_KEY)
    for code in KEYS.values():
        fcntl.ioctl(fd, UI_SET_KEYBIT, code)
    # legacy uinput_user_dev: name[80], id (4 x u16), ff_effects_max, abs arrays
    os.write(fd, struct.pack("80sHHHHi", b"nebula-keys", 3, 1, 1, 1, 0) + bytes(4 * 64 * 4))
    fcntl.ioctl(fd, UI_DEV_CREATE)
    time.sleep(1)  # the compositor picks the new keyboard up
    for n in names:
        code = KEYS[n.lower()]
        event(fd, EV_KEY, code, 1); event(fd, EV_SYN, 0, 0)
        time.sleep(0.05)
        event(fd, EV_KEY, code, 0); event(fd, EV_SYN, 0, 0)
        time.sleep(0.3)
    time.sleep(0.3)
    fcntl.ioctl(fd, UI_DEV_DESTROY)
    os.close(fd)


if __name__ == "__main__":
    main()
