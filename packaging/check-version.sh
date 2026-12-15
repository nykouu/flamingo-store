#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Check that every file states the same version (and that it matches the
# version given, or the tag in $GITHUB_REF_NAME).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
main=$(./version.sh get-version)
spec=$(sed -n 's/^Version: *//p' packaging/rpm/flamingo-store.spec)
arch=$(sed -n 's/^pkgver=//p' packaging/arch/PKGBUILD)
meta=$(sed -n 's/.*<release version="\([^"]*\)".*/\1/p' data/org.flamingo.Store.metainfo.xml.in | head -n1)
want=${1:-${GITHUB_REF_NAME:-$main}}
want=${want#v}
ok=1
for pair in "version.sh:$main" "flamingo-store.spec:$spec" "PKGBUILD:$arch" "metainfo (newest release):$meta"; do
    if [ "${pair#*:}" != "$want" ]; then
        echo "version mismatch: ${pair%%:*} says ${pair#*:}, expected $want" >&2
        ok=0
    fi
done
[ "$ok" = 1 ] && echo "All files say version $want."
[ "$ok" = 1 ]
