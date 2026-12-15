#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the .deb (Debian, Ubuntu) from this checkout:
#   packaging/deb/build.sh deps     install what the build needs (root)
#   packaging/deb/build.sh [DIR]    build into DIR (default: ./out)
# Puts packaging/deb/debian at the top of the tree for apt and
# dpkg-buildpackage, with a changelog entry for the version in version.sh,
# and takes it away again.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
[ ! -e debian ] || { echo "a debian/ folder is already there" >&2; exit 1; }
V=$(./version.sh get-version)
cp -r packaging/deb/debian debian
trap 'rm -rf "$ROOT/debian"' EXIT
cat > debian/changelog <<CL
flamingo-store ($V-1) unstable; urgency=medium

  * Release $V

 -- nykouu <nykouu@users.noreply.github.com>  $(LC_ALL=C date -R)
CL
if [ "${1:-}" = deps ]; then
    export DEBIAN_FRONTEND=noninteractive
    apt-get update
    apt-get install -y --no-install-recommends dpkg-dev
    apt-get build-dep -y ./
    # Ubuntu 26.04's blueprint-compiler is older than the 0.20 the build needs.
    packaging/ci/blueprint.sh
    exit 0
fi
OUT=$(realpath -m "${1:-$ROOT/out}")
dpkg-buildpackage -us -uc -b
mkdir -p "$OUT"
mv ../flamingo-store_"$V"-1_*.deb "$OUT"/
rm -f ../flamingo-store_"$V"-1_*.buildinfo ../flamingo-store_"$V"-1_*.changes ../flamingo-store-dbgsym_"$V"-1_*
ls "$OUT"
