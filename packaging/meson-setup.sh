#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The meson options every package of Flamingo Store is built with, so the
# Arch, Debian, Fedora and openSUSE packages are the same program:
#   packaging/meson-setup.sh BUILDDIR [more meson options…]
# libdex is always built from its wrap (subprojects/libdex.wrap, the release
# Bazaar pins) and linked in statically: distributions ship versions from 1.0
# to 1.2, and the store needs 1.2. Install with
# `meson install --skip-subprojects` so none of libdex's files are packaged.
set -eu
[ $# -ge 1 ] || { echo "usage: $0 BUILDDIR [meson options]" >&2; exit 1; }
B=$1; shift
ROOT=$(cd "$(dirname "$0")/.." && pwd)
exec meson setup "$B" "$ROOT" \
    --buildtype=plain \
    --wrap-mode=default \
    --force-fallback-for=libdex \
    -Dlibdex:default_library=static \
    -Dlibdex:introspection=disabled \
    -Dlibdex:vapi=false \
    -Dlibdex:docs=false \
    -Dlibdex:examples=false \
    -Dlibdex:tests=false \
    -Dlibdex:pygobject=false \
    -Dlibdex:liburing=disabled \
    -Dflathub_login=enabled \
    "$@"
