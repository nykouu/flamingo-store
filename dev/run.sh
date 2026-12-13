#!/bin/sh
# Flamingo Store, this copy: builds what changed, installs it into ./install
# and opens it.
#
#   dev/run.sh [flamingo-store options]
#
# From the app menu's launcher (dev/install-launcher.sh), a failed build
# says so in a notification, with the log in
# $XDG_RUNTIME_DIR/flamingo-store-build.log.
set -u
cd "$(dirname "$(readlink -f "$0")")/.." || exit 1
. dev/env.sh
log="${XDG_RUNTIME_DIR:-/tmp}/flamingo-store-build.log"
if [ -t 1 ]; then
    fstore_build || exit 1
elif ! fstore_build > "$log" 2>&1; then
    command -v notify-send > /dev/null &&
        notify-send -a "Flamingo Store" -i dialog-error "Flamingo Store did not build" "The log is in $log"
    exit 1
fi
fstore_env
exec install/bin/flamingo-store "$@"
