#!/bin/sh
# Refresh sha512sums in an APKBUILD from the files next to it.
#   tools/update-checksums.sh pmaports/device/testing/PACKAGE
set -eu
cd "$1"
files=$(srcdir=. startdir=. pkgdir=. . ./APKBUILD; for s in $source; do case $s in *://*) ;; *) echo "${s##*/}";; esac; done)
sums=$(sha512sum $files)
python3 - "$sums" <<'PY'
import re, sys
s = open("APKBUILD").read()
s = re.sub(r'sha512sums="[^"]*"', 'sha512sums="\n' + sys.argv[1] + '\n"', s)
open("APKBUILD", "w").write(s)
PY
