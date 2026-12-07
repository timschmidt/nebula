#!/usr/bin/env python3
"""Change the vendor U-Boot's environment from USB burning mode (docs/install.md).

    work/venv/bin/python3 tools/vendor-env.py [--save] [--wait SECONDS] VAR=VALUE ...

Waits for the projector in burning mode (start this first, then trigger it:
reboot_mode=update from Nura, or HOME on the remote at power-on), exports the
RAM environment to work/env-TIME-before.txt, sets each VAR, exports again and
checks that only those variables changed.  With --save it runs saveenv, reads
the env partition back to check the new values are stored, and resets.
Without --save it resets without saving: a dry run.

The env partition is only ever written by the vendor's own saveenv.  saveenv
stores the whole RAM environment, including what the vendor preboot set at
runtime (bootargs, serial, MAC, reboot_mode=update, which get_rebootmode
overwrites on every boot); the before/after files show it.
"""
import io
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import amlburn  # noqa: E402

ENV_ADDR = '0x8000000'


def main():
    args = sys.argv[1:]
    save = '--save' in args
    args = [a for a in args if a != '--save']
    wait = 300
    if args[:1] == ['--wait']:
        wait, args = int(args[1]), args[2:]
    changes = dict(a.split('=', 1) for a in args)
    if not changes or any(not k or ' ' in k for k in changes):
        sys.exit(__doc__)
    stamp = time.strftime('%Y%m%d-%H%M%S')

    print(f'waiting up to {wait} s for burning mode', flush=True)
    b = amlburn.Burn(wait)
    print('identified', flush=True)

    def cmd(c, t=60000):
        try:
            r = b.bulkcmd(c, t)
        except Exception as e:  # report, the caller checks the result
            r = f'exception {e}'
        print(f'{c[:90]} -> {r}', flush=True)
        return r

    def export(tag):
        cmd(f'env export -t {ENV_ADDR}')
        buf = io.BytesIO()
        b.upload(ENV_ADDR, 0x10000, buf, media='mem', progress=False)
        text = buf.getvalue().split(b'\0')[0].decode(errors='replace')
        with open(f'work/env-{stamp}-{tag}.txt', 'w') as f:
            f.write(text)
        return dict(l.split('=', 1) for l in text.splitlines() if '=' in l)

    cmd('echo hello')   # the first command of a burning session answers "failed:"
    before = export('before')
    if 'bootcmd' not in before:
        sys.exit('could not read the environment; nothing changed')
    for k, v in changes.items():
        cmd(f'setenv {k} "{v}"')
    after = export('after')
    # env export sets filesize to the size of what it exported
    changed = {k for k in set(before) | set(after)
               if before.get(k) != after.get(k) and k != 'filesize'}
    ok = changed <= set(changes) and all(after.get(k) == v for k, v in changes.items())
    for k in sorted(changed | set(changes)):
        print(f'{k}:\n  was {before.get(k)!r}\n  now {after.get(k)!r}')
    if not ok:
        print('unexpected result: NOT saving')
    elif save:
        cmd('saveenv')
        cmd('mmcinfo')
        cmd(f'amlmmc read env {ENV_ADDR} 0 0x10000', 120000)
        buf = io.BytesIO()
        b.upload(ENV_ADDR, 0x10000, buf, media='mem', progress=False)
        stored = buf.getvalue()
        for k, v in changes.items():
            print(f'stored {k}: {f"{k}={v}".encode() in stored}')
    else:
        print('dry run: not saved')
    cmd('reset', 5000)
    print('reset sent', flush=True)


if __name__ == '__main__':
    main()
