<div align="center">

<img src="data/icons/hicolor/scalable/apps/org.flamingo.Store.svg" width="128" alt="Flamingo Store icon">

# Flamingo Store

**The app store of the [Flamingo](https://github.com/nykouu/flamingo) desktop.**<br>
A fork of [Bazaar](https://github.com/bazaar-org/bazaar): Flatpak apps from
Flathub and other remotes, and the apps your system's own repositories
package: pacman's and the AUR on Arch Linux, APT's on Debian and Ubuntu,
DNF's on Fedora and Zypper's on openSUSE; and, if you turn them on,
snaps from the Snap Store.

</div>

---

## Install

```sh
curl -fsSL https://raw.githubusercontent.com/nykouu/flamingo-store/flamingo/get.sh | sh
```

It picks the package for your system (Arch, Ubuntu 26.04+, Fedora 44+ or
openSUSE Tumbleweed), checks it against the release's checksums and installs
it with your package manager. Older systems (Debian 13, Ubuntu 24.04,
Fedora 43…) get the Flatpak, installed just for you. Add `--dry-run` (as
`… | sh -s -- --dry-run`) to see what it would do, or `--flatpak` to take the
Flatpak anyway. Every package is also on the
[releases page](https://github.com/nykouu/flamingo-store/releases).

## What it changes, and building it

[`dev/README.md`](dev/README.md) lists what is different from Bazaar and how
to try a change; [`packaging/README.md`](packaging/README.md) has the
packages, how they are built and how to release. Bazaar's own
documentation is in [`docs/`](docs/).

## Credits and licence

Flamingo Store is Bazaar by its authors, with the Flamingo desktop's
changes, under the GNU General Public License, version 3 or later
([`COPYING`](COPYING)). Bazaar now lives at
[gitlab.gnome.org/World/bazaar](https://gitlab.gnome.org/World/bazaar).
