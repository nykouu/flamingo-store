# Packaging Flamingo Store

Flamingo Store needs **GTK ≥ 4.22.1** and **libadwaita ≥ 1.8** at run time
(the versions of GNOME 50). Every system the Flamingo desktop supports gets
a native package where its GTK is new enough, and the Flatpak where it is
not:

| System | Package | Built on, tested on |
|---|---|---|
| Arch Linux and derivatives | `.pkg.tar.zst` | Arch; Arch |
| Ubuntu 26.04+, Debian testing | `.deb` | Ubuntu 26.04; 26.04 and the newest Ubuntu |
| Fedora 44+ | `.fc44.rpm` | Fedora 44; Fedora 44 and the newest Fedora |
| openSUSE Tumbleweed | `.suse.rpm` (without parental controls: openSUSE has no libmalcontent) | Tumbleweed; Tumbleweed |
| Debian 13, Ubuntu 24.04, Fedora 43, anything else with Flatpak | `.flatpak` (x86_64, and aarch64 while the repository is public) | GNOME 50 runtime |

The system's packages need its package manager and pkexec: pacman (and
the AUR) on Arch, APT on Debian and Ubuntu, DNF on Fedora, Zypper on
openSUSE. In the Flatpak, which sees none of them, the store is a Flatpak
store. Matching packages to apps needs the distribution's AppStream
catalogue: `archlinux-appstream-data`, Debian's and Ubuntu's `appstream`
(its APT hook fetches the catalogue), Fedora's `appstream-data`;
openSUSE's repositories carry theirs.

Every native package is built with the same meson options
(`packaging/meson-setup.sh`): the Flathub sign-in (WebKitGTK) on, and libdex
built from its wrap and linked in statically, since distributions ship
libdex 1.0 to 1.2 and the store needs 1.2. That build fetches libdex with
git, so a package build needs the network. `meson install
--skip-subprojects` keeps libdex's own files out, and libbge, the store's
own library, is packaged without its headers.

Flamingo Files' `packaging/` is laid out the same way, with the same scripts
and the same workflow jobs, so a change to one is easy to copy to the other.

## Releasing

```bash
packaging/bump-version.sh 1.0.0 "One-line summary"
git commit -am "Release 1.0.0" && git tag v1.0.0 && git push && git push origin v1.0.0
```

`bump-version.sh` writes the version into `version.sh`, the RPM spec (with a
changelog entry), the PKGBUILD and the AppStream release list; the Debian
changelog is written at build time. Pushing the tag runs
`.github/workflows/release.yml`: it checks the versions agree, runs
`packages.yml` (every package, each built in a container of its system,
then each installed on a fresh copy of the oldest and newest system it is
for and run), writes `SHA256SUMS`, and publishes a GitHub release with all of
them.

The tags `v0.9.x` belong to Bazaar (the `upstream` remote): pick versions of
the store's own, or a release could share a tag with one of Bazaar's.

To try a packaging change without releasing, run **Packages** from the
Actions tab, or push a change under `packaging/`: the packages are then left
on the run's page.

## Building one package by hand

Each format has a `build.sh` that takes `deps` (install what the build needs,
as root, on that system) or an output folder:

```bash
packaging/arch/build.sh deps && packaging/arch/build.sh out    # Arch
packaging/deb/build.sh deps && packaging/deb/build.sh out      # Ubuntu, Debian
packaging/rpm/build.sh deps && packaging/rpm/build.sh out      # Fedora, openSUSE
flatpak-builder --user --install-deps-from=flathub --force-clean build-flatpak \
    build-aux/flatpak/org.flamingo.Store.json                  # Flatpak
packaging/ci/install-test.sh out flamingo-store                # install it here and run it (root)
```

## Each format

### Arch: `packaging/arch/PKGBUILD`

`makepkg -si` in `packaging/arch/` builds the release tag's source tarball;
`packaging/arch/build.sh` builds the checkout instead (as the user `builder`
when run as root, since makepkg refuses root). For the AUR, replace
`sha256sums=('SKIP')` with the tarball's real checksum.

### Debian / Ubuntu: `packaging/deb/debian`

debhelper with meson. `build.sh` puts the folder at the top of the tree with
a changelog entry for the version in `version.sh`, runs
`dpkg-buildpackage`, and takes it away again. Dependencies come from the
libraries the programs link to (`${shlibs:Depends}`) plus `flatpak`.

### Fedora / openSUSE: `packaging/rpm/flamingo-store.spec`

BuildRequires use `pkgconfig(...)` names, which both provide.
`packaging/rpm/build.sh` makes the source tarball (`make-sources.sh`) and
builds the binary packages; openSUSE's are named `….suse.….rpm` (openSUSE has
no `%dist`).

### Flatpak: `build-aux/flatpak/org.flamingo.Store.json`

Bazaar's manifest: GNOME 50 runtime, with libdex, md4c, malcontent and a
sandboxed libflatpak (and its helpers) built in. It reads a distribution's
Bazaar settings from `/run/host/etc/bazaar` as Bazaar does.
