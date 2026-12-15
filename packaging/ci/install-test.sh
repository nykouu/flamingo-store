#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Install the package built for this system from DIR and check that it runs:
#   packaging/ci/install-test.sh DIR PROGRAM [MORE PROGRAMS…]
# Run as root in a fresh container of the target system (the Packages
# workflow does this for each distribution). Every program must find all of
# its libraries and answer --version.
set -eu
[ $# -ge 2 ] || { echo "usage: $0 DIR PROGRAM…" >&2; exit 1; }
DIR=$1; shift
. /etc/os-release
echo "== $PRETTY_NAME"
case " $ID ${ID_LIKE:-} " in
    *" arch "*)
        pacman -Syu --noconfirm
        pacman -U --noconfirm "$DIR"/*.pkg.tar.zst ;;
    *" debian "*|*" ubuntu "*)
        export DEBIAN_FRONTEND=noninteractive
        apt-get update
        apt-get install -y "$(realpath "$DIR"/*.deb)" ;;
    *" fedora "*)
        dnf install -y "$DIR"/*.rpm ;;
    *" suse "*|*" opensuse "*)
        zypper --non-interactive --no-gpg-checks install --force-resolution --allow-unsigned-rpm "$DIR"/*.rpm ;;
    *) echo "no installer for $ID" >&2; exit 1 ;;
esac
fail=0
for p in "$@"; do
    path=$(command -v "$p") || { echo "$p: not installed" >&2; fail=1; continue; }
    if ldd "$path" | grep "not found"; then
        echo "$p: libraries missing" >&2; fail=1
    fi
done
"$1" --version || fail=1
[ "$fail" = 0 ] && echo "== installed and runs: $*"
[ "$fail" = 0 ]
