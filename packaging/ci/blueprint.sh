#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Make sure blueprint-compiler 0.20 or newer is on PATH (root). Ubuntu 26.04
# ships an older one; this installs the release from GNOME's git into
# /usr/local, where meson finds it first. It is pure Python: it needs
# python3, meson and git, which the build needs anyway.
set -eu
MIN=0.20
TAG=v0.20.4
have=$(blueprint-compiler --version 2>/dev/null || true)
if [ -n "$have" ] && [ "$(printf '%s\n%s\n' "$MIN" "$have" | sort -V | head -n1)" = "$MIN" ]; then
    echo "blueprint-compiler $have"
    exit 0
fi
echo "blueprint-compiler ${have:-missing}; installing $TAG"
tmp=$(mktemp -d)
git clone -q --depth 1 --branch "$TAG" https://gitlab.gnome.org/GNOME/blueprint-compiler.git "$tmp/src"
meson setup "$tmp/build" "$tmp/src" --prefix=/usr/local -Ddocs=false
meson install -C "$tmp/build"
rm -rf "$tmp"
blueprint-compiler --version
