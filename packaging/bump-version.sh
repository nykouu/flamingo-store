#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Set the release version everywhere it's written down:
#   packaging/bump-version.sh 1.0.0 "One-line summary of the release"
# Updates version.sh, the RPM spec, the PKGBUILD and the AppStream release
# list (the Debian changelog is written at build time). Then commit, tag
# v1.0.0 and push the tag: the release workflow builds the packages and
# publishes them.
set -eu
[ $# -ge 1 ] || { echo "usage: $0 VERSION [SUMMARY]" >&2; exit 1; }
V=$1
SUMMARY=${2:-"Release $V"}
case "$V" in *[!0-9.]*|"") echo "version must look like 1.2.3" >&2; exit 1 ;; esac
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
DATE=$(date +%Y-%m-%d)
SPECDATE=$(LC_ALL=C date "+%a %b %d %Y")
META=data/org.flamingo.Store.metainfo.xml.in

sed -i "s/^VERSION=.*/VERSION=$V/" version.sh
sed -i "s/^Version: .*/Version:        $V/; s/^Release: .*/Release:        1%{?dist}/" packaging/rpm/flamingo-store.spec
sed -i "/^%changelog/a * $SPECDATE nykouu <nykouu@users.noreply.github.com> - $V-1\\n- $SUMMARY\\n" packaging/rpm/flamingo-store.spec
sed -i "s/^pkgver=.*/pkgver=$V/; s/^pkgrel=.*/pkgrel=1/" packaging/arch/PKGBUILD
if ! grep -q "<release version=\"$V\"" "$META"; then
    sed -i "s|  <releases>|  <releases>\n    <release version=\"$V\" date=\"$DATE\">\n      <url type=\"details\">https://github.com/nykouu/flamingo-store/releases/tag/v$V</url>\n      <description translate=\"no\">\n        <p>$SUMMARY</p>\n      </description>\n    </release>|" "$META"
fi
"$ROOT/packaging/check-version.sh" "$V"
echo "Now: git commit -am \"Release $V\" && git tag v$V && git push && git push origin v$V"
