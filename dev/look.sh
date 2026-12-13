#!/bin/sh
# Flamingo Store, this copy: built, opened off-screen and pictured, without
# touching the desktop.
#
#   dev/look.sh OUT.png [SECONDS] [flamingo-store options]
#
# The picture is the whole (screenless) screen SECONDS after the start
# (default 30: the first start reads Flathub's catalogue). Its caches go to
# a scratch folder, and it has a D-Bus session of its own, so a Flamingo
# Store open on the desktop is not handed the options; its settings are
# yours.
set -u
cd "$(dirname "$(readlink -f "$0")")/.." || exit 1
out=$(readlink -f "${1:?usage: dev/look.sh OUT.png [SECONDS] [options]}")
secs=${2:-30}
[ $# -ge 2 ] && shift 2 || shift $#
. dev/env.sh
fstore_build > "${XDG_RUNTIME_DIR:-/tmp}/flamingo-store-build.log" 2>&1 || { echo "look: the build failed"; tail -20 "${XDG_RUNTIME_DIR:-/tmp}/flamingo-store-build.log"; exit 1; }
fstore_env
rm -f "$out"
scratch=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/flamingo-store-look.XXXXXX")
mkdir -p "$scratch/cache" "$scratch/pleamar"
echo "env XDG_CACHE_HOME='$scratch/cache' dbus-run-session -- $PWD/install/bin/flamingo-store $* > '$scratch/app.log' 2>&1" > "$scratch/autostart"
PLEAMAR_CONFIG="$scratch/pleamar" PLEAMAR_WM_AUTOSTART="$scratch/autostart" \
    PLEAMAR_HEADLESS_AT="$secs" PLEAMAR_HEADLESS_PNG="$out" \
    timeout $((secs + 60)) pleamar-wm headless --seconds $((secs + 3)) > "$scratch/wm.log" 2>&1
if [ -s "$out" ]; then
    echo "$out"
    rm -rf "$scratch"
else
    echo "look: no picture (pleamar-wm's log: $scratch/wm.log, the app's: $scratch/app.log)"
    tail -5 "$scratch/app.log"
    exit 1
fi
