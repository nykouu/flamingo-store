/* bz-pacman-entry.h
 *
 * Copyright 2026 nykouu
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include "bz-entry.h"

G_BEGIN_DECLS

/* The scope of a pacman entry's unique ID: PACMAN::REPOSITORY::PACKAGE,
 * REPOSITORY being "aur" for the Arch User Repository */
#define BZ_PACMAN_UNIQUE_ID_SCOPE "PACMAN"
#define BZ_PACMAN_AUR_REPO        "aur"
/* An AppImage in ~/Applications (Flamingo Files installs them there): its
 * file's name is the entry's; removing it deletes the file */
#define BZ_PACMAN_APPIMAGE_REPO   "appimage"
/* An app in the menu that no package manager the Store knows installed (a
 * program built and installed by hand into ~/.local or /usr/local): its
 * .desktop file's name, without ".desktop", is the entry's. The Store opens
 * it; updating and removing it are for whatever installed it */
#define BZ_PACMAN_DESKTOP_REPO    "desktop"
/* a snap of the Snap Store's, with Snap Support on (bz-snap.c) */
#define BZ_PACMAN_SNAP_REPO       "snap"

#define BZ_TYPE_PACMAN_ENTRY (bz_pacman_entry_get_type ())
G_DECLARE_FINAL_TYPE (BzPacmanEntry, bz_pacman_entry, BZ, PACMAN_ENTRY, BzEntry)

char *
bz_pacman_format_unique (const char *repo,
                         const char *name);

BzPacmanEntry *
bz_pacman_entry_new (const char *repo,
                     const char *name,
                     const char *base,
                     const char *version);

const char *
bz_pacman_entry_get_name (BzPacmanEntry *self);

const char *
bz_pacman_entry_get_base (BzPacmanEntry *self);

const char *
bz_pacman_entry_get_repo (BzPacmanEntry *self);

const char *
bz_pacman_entry_get_version (BzPacmanEntry *self);

gboolean
bz_pacman_entry_is_aur (BzPacmanEntry *self);

gboolean
bz_pacman_entry_is_appimage (BzPacmanEntry *self);

gboolean
bz_pacman_entry_is_github (BzPacmanEntry *self);

gboolean
bz_pacman_entry_is_desktop (BzPacmanEntry *self);

gboolean
bz_pacman_entry_is_snap (BzPacmanEntry *self);

/* ~/Applications, where the AppImages are */
char *
bz_appimage_dir (void);

/* Whether it is an app with a window: always for the catalogues' apps; for
 * a package of the AUR no catalogue knows, what its dependencies say */
gboolean
bz_pacman_entry_is_gui (BzPacmanEntry *self);

#define BZ_PACMAN_OTHER_UPDATE_PREFIX "PACMAN-OTHER::"
#define BZ_PACMAN_OTHER_UPDATE_KEY    "flamingo-store-other-update"

BzEntry *
bz_pacman_entry_new_other_update (const char *encoded);

gboolean
bz_pacman_entry_is_other_update (BzEntry *entry);

/* Flamingo itself (a Flamingo desktop's git checkout, which `flamingo
 * update` brings up to date): "FLAMINGO-UPDATE::COUNT::FROM::TO" */
#define BZ_PACMAN_FLAMINGO_UPDATE_PREFIX "FLAMINGO-UPDATE::"
#define BZ_PACMAN_FLAMINGO_UPDATE_KEY    "flamingo-store-flamingo-update"

BzEntry *
bz_pacman_entry_new_flamingo_update (const char *encoded);

gboolean
bz_pacman_entry_is_flamingo_update (BzEntry *entry);

/* "Git", "Binary"… for an AUR package name with such a suffix, or NULL */
const char *
bz_pacman_variant_label (const char *name);

/* Where a source of an app comes among its others: lower first. The
 * Flatpak first when "prefer-flatpak" is on, else after the
 * distribution's packages; the AUR's ready binary (-bin) before the
 * release built here, an AppImage, others, the development version. */
int
bz_source_rank (BzEntry *entry);

/* The name without the AUR's variant suffixes: deadlock-modmanager for
 * deadlock-modmanager-git; the ID its variants share */
char *
bz_pacman_strip_variant (const char *name);

/* A readable name for a package no catalogue names: "Deadlock Mod Manager"
 * for deadlock-modmanager-git, spelled as @description spells it when it
 * does (OBS for obs-…) */
char *
bz_pacman_clean_title (const char *name,
                       const char *url,
                       const char *description);

/* @title as @text spells it, when @text has it with capitals of its own
 * (ALCOM for Alcom); else NULL. The same letters and digits, whatever
 * stands between them. */
char *
bz_pacman_spelled_as (const char *title,
                      const char *text);

void
bz_pacman_entry_set_gui (BzPacmanEntry *self,
                         gboolean       gui);

/* A package installed from a file, which no repository and not the AUR
 * has (its listing comes from the app description it installed) */
gboolean
bz_pacman_entry_is_local (BzPacmanEntry *self);

void
bz_pacman_entry_set_local (BzPacmanEntry *self,
                           gboolean       local);

gboolean
bz_pacman_entry_launch (BzPacmanEntry *self,
                        GError       **error);

G_END_DECLS

/* End of bz-pacman-entry.h */
