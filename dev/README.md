# Flamingo Store

Flamingo Store is the app store of the Flamingo desktop, built on
[Bazaar](https://github.com/bazaar-org/bazaar) (GPL-3.0-or-later). The
upstream project stays the `upstream` remote; this copy's work is on the
`flamingo` branch.

## What it changes

- **Name and ID**: Flamingo Store, `org.flamingo.Store` (resource paths
  `/org/flamingo/Store`), the programs `flamingo-store`,
  `flamingo-store-daemon` and `flamingo-store-dl-worker`, the gettext domain
  `flamingo-store`. It installs and runs beside Bazaar, with settings and
  caches of its own. The About dialog credits Bazaar's authors.
- **No donation prompt**: the menu's "Donate to Bazaar" item, the "new
  version" banner and the donation dialog it opened are gone. Apps' own
  donation links stay.
- **pacman and the AUR** beside Flatpak (`src/bz-multi-backend.c`,
  `src/bz-pacman-instance.c`, `src/bz-pacman-entry.c`), where the system has
  pacman and pkexec:
  - the apps of pacman's repositories (each app of the distribution's
    AppStream catalogue whose package `pacman -Sl` lists, so a
    distribution's own repositories count);
  - the AUR's packages of those apps and of Flathub's, matched by name
    (with the suffixes of a build, `-bin`, `-git`…, dropped), from the
    AUR's list of every package, fetched once a day; and the system's
    packages from the AUR (`pacman -Qm`).

  Each takes its app's AppStream ID, so Bazaar's entry group of the app
  holds its Flatpaks and packages, and the install dialog lists each as a
  source ("Pacman (extra)", "AUR" with the package's name and version).
  Installing and removing run pacman through pkexec; updating a
  repository's package upgrades the system (`pacman -Syu`), as Arch
  supports no partial upgrade. **Not yet:** building from the AUR, which
  waits for the review of its PKGBUILD (it is refused with a message), and
  searching the AUR's packages of no app the catalogues know.
- **APT, DNF and Zypper** the same way on Debian and Ubuntu, Fedora and
  openSUSE (the same files: `package_manager()` picks the one the system
  has). Their repositories' packages from `apt list`, `dnf repoquery` and
  `zypper search`, from the metadata the system already has (nothing
  fetched again); installed ones from dpkg and rpm; updates from what each
  says is upgradable. Installing, updating and removing run `apt-get`
  (debconf asking nothing, changed configuration files kept), `dnf` or
  `zypper` through pkexec, their progress read from what they print
  (APT's status lines). Unlike pacman, updating a package updates only it,
  and the AUR and its builds are Arch's alone. The repository's name shows
  as "APT (noble-updates)", "DNF (fedora)", "Zypper (Main Repository)".
- **Snaps**, opt-in: Preferences › Snap Support (`snap-support`, off by
  default; it can only be turned on where snapd is installed and running),
  in `src/bz-snap.c` and the pacman backend's `snap` repository. A search
  also asks the Snap Store's public API (`/v2/snaps/find`, as `snap find`
  does) and makes its programs entries: name, summary and description,
  publisher, licence, icon and screenshots. A snap that gives an AppStream
  ID (`common-ids`) joins that app's listing, so the install dialog offers
  it beside the Flatpak and the packages; the others come after the
  results whose name matches, as the AUR's do. The installed snaps (their
  programs: not bases, snapd or themes) are in the Library, with snapd's
  updates. Installing, updating and removing go through snapd's REST API on
  `/run/snapd.socket`, which asks polkit for the password itself, and the
  progress is snapd's own (its change's tasks). Classic snaps are
  installed as classic, as the store says they are.
  `FLAMINGO_SNAPD_SOCKET` and `FLAMINGO_SNAP_STORE` point it at a test's
  stand-ins.
- **Automatic updates of packages** (Preferences › App Updates ›
  Automatic, off by default: Manual). Turning it on writes, through pkexec
  (asking for the password once), a polkit rule that lets the user run the
  update helper `data/flamingo-store-update` (installed in
  `libexecdir/flamingo-store/`) without a password, and only it: updating
  packages already installed, from the system's repositories. Turning it
  off removes the rule. With the rule written, the Store installs package
  updates as it finds them (Flatpaks stay the update worker's), and Update
  All asks for no password. **Update AUR Packages Automatically** (Arch,
  off by default) adds the AUR's updates: their build files are taken as
  reviewed (`bz_aur_review_accept_unseen`) and the packages built are
  installed through the helper without a password. The helper refuses to
  write a rule for a copy of itself anyone but root can change, and installs
  only packages owned by the user in the Store's own build folder; still,
  with the AUR part on, any program running as the user could get a package
  of its own installed, which the setting's text says.
- Still Bazaar's: the app icon and the release notes.

## Trying it

`dev/run.sh` builds this copy into `install/` inside the folder and opens
it; `dev/install-launcher.sh` puts it in the app menu as "Flamingo Store
(Dev)" (its desktop file is `~/.local/share/applications/org.flamingo.Store.desktop`). `dev/look.sh OUT.png [SECONDS] [options]` takes a picture of it
off-screen, in a screenless pleamar-wm.

Building needs Bazaar's libraries plus `blueprint-compiler` and
`webkitgtk-6.0` (on Arch: `pacman -S blueprint-compiler webkitgtk-6.0`);
meson fetches libdex itself. Without `python-babel`, a copy of babel in
`.build-deps/` (outside git) does for the build.

## System updates and Flamingo

The Library's updates list every package of the system's that can be
updated: the apps by name, the rest in one "System Updates" row. On Arch
the list is made from a copy of pacman's sync databases of the Store's own
(`~/.cache/org.flamingo.Store/pacman-db`), brought up to date without root
at most every half hour as pacman-contrib's `checkupdates` does
(`fakeroot pacman -Sy --dbpath …`; its `local` is a link to the system's).
Without fakeroot the system's own databases are read, as new as the last
`pacman -Sy`.

On a Flamingo desktop (a git checkout in
`~/.config/pleamar/shells/flamingo` and the `flamingo` command) Flamingo
itself is listed when its branch is behind the one it follows (fetched at
most hourly; a checkout with changes of its own is not listed), and its
Update runs `flamingo update` as the user, after the packages. With no
terminal its sudo asks for nothing: what needs a password is left for
`flamingo update` in a terminal. Its output is kept in
`~/.cache/org.flamingo.Store/flamingo-update.log`. Automatic updates leave
Flamingo to Flamingo Settings' own Install Updates Daily.
