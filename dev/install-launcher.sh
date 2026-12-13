#!/bin/sh
# Puts "Flamingo Store (Dev)" in the app menu: it builds this copy if
# anything changed and opens it (dev/run.sh). Nothing is installed outside
# ~/.local/share/applications; delete org.flamingo.Store.desktop there to
# take it away again.
set -eu
cd "$(dirname "$(readlink -f "$0")")/.."
dir="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
mkdir -p "$dir"
cat > "$dir/org.flamingo.Store.desktop" << EOF
[Desktop Entry]
Name=Flamingo Store (Dev)
GenericName=App Store
Comment=This copy of Flamingo Store, built from $PWD
Exec=sh $PWD/dev/run.sh %U
Icon=$PWD/data/icons/hicolor/scalable/apps/org.flamingo.Store.svg
Terminal=false
Type=Application
Categories=GTK;Utility;
Keywords=System;Package;Manager;Discover;Flatpak;Software;App;Store;AUR;Pacman;
StartupNotify=true
StartupWMClass=org.flamingo.Store
MimeType=x-scheme-handler/appstream;
EOF
command -v update-desktop-database > /dev/null && update-desktop-database "$dir" 2> /dev/null || true
echo "$dir/org.flamingo.Store.desktop"
