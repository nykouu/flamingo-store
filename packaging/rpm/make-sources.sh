#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Make the tarball flamingo-store.spec builds from, in DIR (default: ~/rpmbuild/SOURCES):
#   flamingo-store-VERSION.tar.gz   the source tree at HEAD (git archive)
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-$HOME/rpmbuild/SOURCES}
VERSION=$(sed -n 's/^Version: *//p' "$ROOT/packaging/rpm/flamingo-store.spec")
mkdir -p "$OUT"
cd "$ROOT"
git archive --format=tar.gz --prefix="flamingo-store-$VERSION/" -o "$OUT/flamingo-store-$VERSION.tar.gz" HEAD
echo "Wrote $OUT/flamingo-store-$VERSION.tar.gz"
