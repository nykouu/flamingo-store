# SPDX-License-Identifier: GPL-3.0-or-later
# Fedora and openSUSE Tumbleweed. BuildRequires use pkgconfig(...) names,
# which both provide. libdex is built from its wrap (git, so the build needs
# the network) and linked in statically: see packaging/meson-setup.sh.
Name:           flamingo-store
Version:        0.9.13
Release:        1%{?dist}
Summary:        App store for Flatpak and the system's packages
License:        GPL-3.0-or-later
URL:            https://github.com/nykouu/flamingo-store
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  gcc
BuildRequires:  meson
BuildRequires:  git
BuildRequires:  gettext
BuildRequires:  blueprint-compiler
BuildRequires:  python3-gobject
%if 0%{?suse_version}
BuildRequires:  python3-Babel
%else
BuildRequires:  python3-babel
# Parental controls; openSUSE has no libmalcontent, so it builds without them
BuildRequires:  pkgconfig(malcontent-0)
%endif
BuildRequires:  desktop-file-utils
BuildRequires:  /usr/bin/xmllint
BuildRequires:  /usr/bin/appstreamcli
BuildRequires:  pkgconfig(gtk4) >= 4.22.1
BuildRequires:  pkgconfig(libadwaita-1) >= 1.8
BuildRequires:  pkgconfig(flatpak)
BuildRequires:  pkgconfig(appstream)
BuildRequires:  pkgconfig(xmlb)
BuildRequires:  pkgconfig(yaml-0.1)
BuildRequires:  pkgconfig(libsoup-3.0)
BuildRequires:  pkgconfig(json-glib-1.0)
BuildRequires:  pkgconfig(glycin-2)
BuildRequires:  pkgconfig(glycin-gtk4-2)
BuildRequires:  pkgconfig(libsecret-1)
BuildRequires:  pkgconfig(libproxy-1.0)
BuildRequires:  pkgconfig(gtksourceview-5)
BuildRequires:  pkgconfig(libsystemd)
BuildRequires:  pkgconfig(md4c)
BuildRequires:  pkgconfig(webkitgtk-6.0)

Requires:       flatpak
Requires:       hicolor-icon-theme
Recommends:     polkit
%if 0%{?fedora}
# (the catalogue that tells which of DNF's packages are apps)
Recommends:     appstream-data
%endif

%description
Flamingo Store is the app store of the Flamingo desktop, a fork of Bazaar:
it browses and installs Flatpak apps from Flathub and other remotes, and
the apps of the system's own repositories (DNF's on Fedora, Zypper's on
openSUSE; pacman's and the AUR on Arch Linux, APT's on Debian and Ubuntu).

%prep
%autosetup -n %{name}-%{version}

%build
export CFLAGS="%{optflags}"
export LDFLAGS="%{?build_ldflags}"
packaging/meson-setup.sh build --prefix=%{_prefix} --libdir=%{_libdir} --libexecdir=%{_libexecdir} \
    --sysconfdir=%{_sysconfdir} --datadir=%{_datadir}
meson compile -C build

%install
meson install -C build --no-rebuild --skip-subprojects --destdir %{buildroot}
# libbge is the store's own library: its headers, .pc and .so link are for nobody else.
rm -rf %{buildroot}%{_includedir} %{buildroot}%{_libdir}/pkgconfig %{buildroot}%{_libdir}/libbge.so
# and bge-demo is its demo program.
rm -f %{buildroot}%{_bindir}/bge-demo
%find_lang %{name}

%check
meson test -C build --no-rebuild --print-errorlogs
LD_LIBRARY_PATH=%{buildroot}%{_libdir} %{buildroot}%{_bindir}/flamingo-store --version

%files -f %{name}.lang
%license COPYING
%doc README.md
%{_bindir}/flamingo-store
%{_bindir}/flamingo-store-daemon
%{_bindir}/flamingo-store-dl-worker
%{_libdir}/libbge.so.*
%dir %{_libexecdir}/flamingo-store
%{_libexecdir}/flamingo-store/flamingo-store-update
%{_datadir}/applications/org.flamingo.Store.desktop
%{_datadir}/metainfo/org.flamingo.Store.metainfo.xml
%{_datadir}/glib-2.0/schemas/org.flamingo.Store.gschema.xml
%{_datadir}/dbus-1/services/org.flamingo.Store.SearchProvider.service
%dir %{_datadir}/gnome-shell
%dir %{_datadir}/gnome-shell/search-providers
%{_datadir}/gnome-shell/search-providers/org.flamingo.Store.search-provider.ini
%{_datadir}/icons/hicolor/scalable/apps/org.flamingo.Store.svg
%{_datadir}/icons/hicolor/symbolic/apps/org.flamingo.Store-symbolic.svg
%{_prefix}/lib/systemd/user/org.flamingo.Store.service
%{_sysconfdir}/xdg/autostart/org.flamingo.Store.Autostart.desktop

%changelog
* Fri Jan 01 2027 nykouu <nykouu@users.noreply.github.com> - 0.9.13-1
- The library lists programs installed by hand and AUR apps no catalogue knows, and the store no longer opens at login

* Mon Dec 28 2026 nykouu <nykouu@users.noreply.github.com> - 0.9.12-1
- Fedora and openSUSE packages again (0.9.11's could not be built); build images from whichever registry answers

* Mon Dec 28 2026 nykouu <nykouu@users.noreply.github.com> - 0.9.11-1
- System updates and Flamingo updates; automatic updates through a polkit rule with AUR as its own setting; search filters by kind and source; opt-in Snap support; the Library lists apps from unknown repositories and installed by hand; translations

* Wed Dec 23 2026 nykouu <nykouu@users.noreply.github.com> - 0.9.10-1
- Updates looked for in the background, Distrobox for the AUR and other systems' packages, a package installed from GitHub or a file listed once

* Mon Dec 21 2026 nykouu <nykouu@users.noreply.github.com> - 0.9.9-1
- Install Local, Windows applications in Wine or Bottles, packages installed from a file, Flatpaks named by their own menu entry

* Sun Dec 20 2026 nykouu <nykouu@users.noreply.github.com> - 0.9.8-1
- Install from Repository: apps from GitHub releases, kept up to date; AppImages' updates

* Thu Dec 17 2026 nykouu <nykouu@users.noreply.github.com> - 0.9.7-1
- Native packages on Debian, Ubuntu, Fedora and openSUSE

* Wed Dec 16 2026 nykouu <nykouu@users.noreply.github.com> - 0.9.6-1
- Screenshots show on every system: they are asked for as WebP

* Tue Dec 15 2026 nykouu <nykouu@users.noreply.github.com> - 0.9.5-1
- The first Flamingo Store release: packages for Arch, Fedora, openSUSE, Debian and Ubuntu, and a Flatpak

* Mon Dec 14 2026 nykouu <nykouu@users.noreply.github.com> - 0.9.5-1
- Packages for Fedora and openSUSE
