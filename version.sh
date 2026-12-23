#!/bin/sh

INSTR="$1"

VERSION=0.9.10
# 9: a package the Store installed from GitHub or a file not listed twice; 8: packages installed from a file listed; Flatpaks no catalogue describes named by their menu entry (Flamingo Store 0.9.9); 7: listings say whether they have a thumbnail; 6: AUR builds of another forge project no longer joined by name (darkly), titles spelled as described; 5: listings named as the Flatpak's (no .desktop; the distribution's other names joined to it); 4: AUR builds matched to apps by name, provides and address; 3: the AUR's -bin, -git… builds share one listing (Flamingo Store)
CACHE_VERSION=9

case "$INSTR" in
    get-version)
        echo "${VERSION}"
        ;;
    get-vcs)
        VCS_VERSION="$(git -C "$MESON_SOURCE_ROOT" describe --always --dirty)"
        if [ -n "$VCS_VERSION" ]; then
            echo "${VERSION} (vcs=${VCS_VERSION})"
        else
            echo "${VERSION}"
        fi
        ;;
    get-gh-release)
        TAG="v${VERSION}"
        echo "https://github.com/nykouu/flamingo-store/releases/tag/${TAG}"
        ;;
    get-cache)
        echo "${CACHE_VERSION}"
        ;;
    *)
        echo invalid arguments 1>&2
        exit 1
        ;;
esac
