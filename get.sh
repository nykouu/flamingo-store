#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Install the latest Flamingo Store release:
#
#   curl -fsSL https://raw.githubusercontent.com/nykouu/flamingo-store/flamingo/get.sh | sh
#
# Picks the package for your system (Arch package, .deb, Fedora or openSUSE
# .rpm), checks it against the release's SHA256SUMS, and installs it with
# your package manager (asks for your password through sudo). Where no
# package fits (an older Ubuntu, Debian or Fedora, or another system), it
# installs the Flatpak just for you, without sudo.
#
# Options (after `sh -s --` when piping):
#   --flatpak    use the Flatpak even if a package fits your system
#   --dry-run    show what would be downloaded and installed, then stop
#
# The same script installs Flamingo Files and Flamingo Store; only the
# settings below differ.
set -eu

NAME="Flamingo Store"
REPO=nykouu/flamingo-store
APP_ID=org.flamingo.Store
BIN=flamingo-store
HAS_APPIMAGE=no
# FLAMINGO_RELEASE_API and FLAMINGO_OS_RELEASE are for testing this script.
API="${FLAMINGO_RELEASE_API:-https://api.github.com/repos/$REPO/releases/latest}"
OS_RELEASE="${FLAMINGO_OS_RELEASE:-/etc/os-release}"
FORCE=""
DRY_RUN=0

for a in "$@"; do
    case "$a" in
        --flatpak) FORCE=flatpak ;;
        --appimage) FORCE=appimage ;;
        --dry-run) DRY_RUN=1 ;;
        -h|--help) sed -n '3,15p' "$0" 2>/dev/null | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "get.sh: unknown option $a" >&2; exit 1 ;;
    esac
done

say() { printf '%s\n' "$*"; }
die() { printf '%s installer: %s\n' "$NAME" "$*" >&2; exit 1; }

if command -v curl >/dev/null 2>&1; then
    fetch() { curl -fsSL -o "$2" "$1"; }
    fetch_text() { curl -fsSL -H "Accept: application/vnd.github+json" "$1"; }
elif command -v wget >/dev/null 2>&1; then
    fetch() { wget -q -O "$2" "$1"; }
    fetch_text() { wget -q -O - --header="Accept: application/vnd.github+json" "$1"; }
else
    die "needs curl or wget."
fi
command -v sha256sum >/dev/null 2>&1 || die "needs sha256sum (coreutils)."
[ "$FORCE" = appimage ] && [ "$HAS_APPIMAGE" != yes ] && die "there is no AppImage of $NAME; try --flatpak."

# ---------------------------------------------------------- this system
case "$(uname -m)" in
    x86_64|amd64) ARCH_WORDS="x86_64 amd64" ;;
    aarch64|arm64) ARCH_WORDS="aarch64 arm64" ;;
    *) die "there's no $NAME build for $(uname -m) yet." ;;
esac

FAMILY=other
OS_ID=""
OS_VERSION=""
if [ -r "$OS_RELEASE" ]; then
    # shellcheck disable=SC1090
    OS_ID=$(. "$OS_RELEASE" && printf '%s' "${ID:-}")
    # shellcheck disable=SC1090
    OS_VERSION=$(. "$OS_RELEASE" && printf '%s' "${VERSION_ID:-}")
    # shellcheck disable=SC1090
    ids=$(. "$OS_RELEASE" && printf '%s %s' "${ID:-}" "${ID_LIKE:-}")
    for id in $ids; do
        case "$id" in
            arch) FAMILY=arch; break ;;
            debian|ubuntu) FAMILY=debian; break ;;
            fedora) FAMILY=fedora; break ;;
            suse|opensuse*) FAMILY=suse; break ;;
        esac
    done
fi

# -------------------------------------------------------- the release
say "Looking up the latest $NAME release…"
JSON=$(fetch_text "$API") || die "couldn't get the latest release from GitHub (none published yet, or no internet connection)."
TAG=$(printf '%s' "$JSON" | sed -n 's/.*"tag_name": *"\([^"]*\)".*/\1/p' | head -n1)
[ -n "$TAG" ] || die "no release has been published yet."
URLS=$(printf '%s' "$JSON" | sed -n 's/.*"browser_download_url": *"\([^"]*\)".*/\1/p')

pick() { # pick PATTERN: the first asset matching it and this CPU (or no CPU in its name)
    for u in $URLS; do
        n=$(basename "$u")
        printf '%s' "$n" | grep -Eq "$1" || continue
        printf '%s' "$n" | grep -q '\.src\.rpm$' && continue
        printf '%s' "$n" | grep -Eq -- '-debug(info|source|sym)?[-_]' && continue
        mine=0; anyarch=0
        for w in $ARCH_WORDS; do printf '%s' "$n" | grep -q "$w" && mine=1; done
        for w in x86_64 amd64 aarch64 arm64 i686 i386 armhf; do printf '%s' "$n" | grep -q "$w" && anyarch=1; done
        if [ "$mine" = 1 ] || [ "$anyarch" = 0 ]; then printf '%s' "$u"; return 0; fi
    done
    return 1
}

# The native package, if the release has one this system can take.
native() {
    case "$FAMILY" in
        arch) pick '\.pkg\.tar\.(zst|xz)$' ;;
        debian) pick '\.deb$' ;;
        fedora)
            u=$(pick '\.fc[0-9]+\.[^.]+\.rpm$') || return 1
            # Built on Fedora N: it installs on N and newer.
            n=$(basename "$u" | sed -n 's/.*\.fc\([0-9]*\)\..*/\1/p')
            [ -n "$OS_VERSION" ] && [ "${OS_VERSION%%.*}" -ge "${n:-0}" ] 2>/dev/null || { say "The .rpm is for Fedora ${n} and newer; this is Fedora $OS_VERSION." >&2; return 1; }
            printf '%s' "$u" ;;
        suse)
            case "$OS_ID" in
                opensuse-tumbleweed|opensuse-slowroll) pick '\.suse\.[^.]+\.rpm$' ;;
                *) say "The .rpm is for openSUSE Tumbleweed; this is $OS_ID $OS_VERSION." >&2; return 1 ;;
            esac ;;
        *) return 1 ;;
    esac
}

KIND=""
URL=""
fallback() { # the first of FORCE, or else of the fallbacks, that the release has
    for k in $FORCE flatpak; do
        case "$k" in
            appimage) [ "$HAS_APPIMAGE" = yes ] && URL=$(pick '\.AppImage$') && { KIND=appimage; return 0; } ;;
            flatpak) URL=$(pick '\.flatpak$') && { KIND=flatpak; return 0; } ;;
        esac
        [ -n "$FORCE" ] && die "$TAG has no $FORCE for $(uname -m)."
    done
    die "$TAG has nothing for this system ($(uname -m))."
}
if [ -z "$FORCE" ] && URL=$(native); then
    KIND=$FAMILY
else
    fallback
fi
SUMS_URL=$(for u in $URLS; do case "$u" in */SHA256SUMS) printf '%s' "$u" ;; esac; done)
flatpak_check() {
    [ "$KIND" != flatpak ] || command -v flatpak >/dev/null 2>&1 || \
        die "no package of $NAME fits this system, and the Flatpak needs Flatpak: install it (https://flathub.org/setup) and run this again."
}
flatpak_check
FILE=$(basename "$URL")

say "$NAME $TAG: $FILE"
if [ "$DRY_RUN" = 1 ]; then
    say "Would download: $URL"
    if [ -n "$SUMS_URL" ]; then say "Would verify against: $SUMS_URL"; else say "This release has no SHA256SUMS; the download would not be verified."; fi
    case "$KIND" in
        arch) say "Would run: sudo pacman -U ./$FILE" ;;
        debian) say "Would run: sudo apt-get install ./$FILE" ;;
        fedora) say "Would run: sudo dnf install ./$FILE" ;;
        suse) say "Would run: sudo zypper install --allow-unsigned-rpm ./$FILE" ;;
        flatpak) say "Would run: flatpak install --user ./$FILE (with Flathub added for its runtime)" ;;
        appimage) say "Would install to ~/Applications/$(printf '%s' "$NAME" | tr ' ' '-').AppImage and add $NAME to your app menu" ;;
    esac
    exit 0
fi

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT INT TERM
download() { # $URL to $TMP/$FILE, checked against SHA256SUMS
    say "Downloading…"
    fetch "$URL" "$TMP/$FILE" || die "the download failed."
    if [ -n "$SUMS_URL" ]; then
        [ -s "$TMP/SHA256SUMS" ] || fetch "$SUMS_URL" "$TMP/SHA256SUMS" || die "couldn't download SHA256SUMS."
        grep " \*\{0,1\}$FILE\$" "$TMP/SHA256SUMS" > "$TMP/expected" || die "SHA256SUMS doesn't list $FILE."
        (cd "$TMP" && sha256sum -c --quiet expected) || die "the download doesn't match its checksum. Nothing was installed."
        say "Checksum verified."
    else
        say "Warning: this release has no SHA256SUMS, so the download can't be verified."
    fi
}
download
# A .deb is built on one Debian or Ubuntu; an older one may lack its
# libraries. apt can tell without installing anything.
if [ "$KIND" = debian ] && ! apt-get install -s "$TMP/$FILE" >/dev/null 2>&1; then
    say "This system's libraries are too old for the .deb."
    fallback
    flatpak_check
    FILE=$(basename "$URL")
    say "$NAME $TAG: $FILE"
    download
fi

# ------------------------------------------------------------- install
SUDO=""
case "$KIND" in arch|debian|fedora|suse)
    if [ "$(id -u)" != 0 ]; then
        command -v sudo >/dev/null 2>&1 || die "needs sudo to install $FILE (or run as root)."
        SUDO=sudo
    fi ;;
esac

case "$KIND" in
    arch) $SUDO pacman -U --noconfirm "$TMP/$FILE" ;;
    debian) $SUDO apt-get install -y "$TMP/$FILE" ;;
    fedora) $SUDO dnf install -y "$TMP/$FILE" ;;
    suse) $SUDO zypper --non-interactive install --allow-unsigned-rpm "$TMP/$FILE" ;;
    flatpak)
        flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
        flatpak install --user -y --noninteractive "$TMP/$FILE" ;;
    appimage)
        APPS="$HOME/Applications"
        DATA="${XDG_DATA_HOME:-$HOME/.local/share}"
        IMAGE="$APPS/$(printf '%s' "$NAME" | tr ' ' '-').AppImage"
        mkdir -p "$APPS" "$DATA/applications" "$DATA/icons/hicolor/scalable/apps"
        install -m 0755 "$TMP/$FILE" "$IMAGE"
        fetch "https://raw.githubusercontent.com/$REPO/$TAG/data/icons/hicolor/scalable/apps/org.flamingo.Store.svg" \
            "$DATA/icons/hicolor/scalable/apps/$APP_ID.svg" || true
        cat > "$DATA/applications/$APP_ID.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=$NAME
Exec="$IMAGE" %U
Icon=$APP_ID
Terminal=false
Categories=GTK;System;PackageManager;
EOF
        command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database -q "$DATA/applications" 2>/dev/null || true
        say "Installed to $IMAGE." ;;
esac

case "$KIND" in
    flatpak) say "Done. Open $NAME from your app menu, or run: flatpak run $APP_ID" ;;
    appimage) say "Done. Open $NAME from your app menu." ;;
    *) say "Done. Open $NAME from your app menu, or run: $BIN" ;;
esac
