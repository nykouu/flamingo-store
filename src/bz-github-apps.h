/* bz-github-apps.h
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

#include <gio/gio.h>
#include <libsoup/soup.h>

G_BEGIN_DECLS

/* Apps installed from a GitHub repository's releases and kept up to date
 * from them (the Library's Install from Repository, as Obtainium does) */

#define BZ_PACMAN_GITHUB_REPO "github"

/* An app installed from a file on this computer (Install Local): tracked
 * as the others are, under this owner, and never updated */
#define BZ_GITHUB_LOCAL_OWNER "local"

typedef enum
{
  BZ_GITHUB_KIND_NONE = 0,
  BZ_GITHUB_KIND_APPIMAGE,
  BZ_GITHUB_KIND_FLATPAK,
  BZ_GITHUB_KIND_NATIVE,
  BZ_GITHUB_KIND_ARCHIVE,
  /* a Windows program (.exe, .msi, or a .zip for Windows), run with Wine
   * in a container of its own: a bottle of Bottles when it is installed */
  BZ_GITHUB_KIND_WINDOWS,
  /* another system's package (a .deb on Arch Linux, an Arch package on
   * Fedora…), installed in a Distrobox container of that system, its apps
   * put in the menu (bz-distrobox.c) */
  BZ_GITHUB_KIND_BOX,
} BzGithubKind;

const char  *bz_github_kind_to_string (BzGithubKind kind);
BzGithubKind bz_github_kind_from_string (const char *kind);
const char  *bz_github_kind_label (BzGithubKind kind);

/* A file of a release */
typedef struct
{
  char        *name;
  char        *url;
  char        *sha256; /* lower-case hex, when GitHub says it */
  guint64      size;
  BzGithubKind kind;
} BzGithubAsset;

/* A release: its tag and the files this computer can use */
typedef struct
{
  char      *owner;
  char      *repo;
  char      *tag;
  char      *name;
  gboolean   prerelease;
  GPtrArray *assets; /* BzGithubAsset */
  /* the repository's own words: its description, page and owner's picture */
  char      *description;
  char      *html_url;
  char      *avatar_url;
} BzGithubRelease;

void bz_github_asset_free (BzGithubAsset *asset);
void bz_github_release_free (BzGithubRelease *release);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (BzGithubAsset, bz_github_asset_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (BzGithubRelease, bz_github_release_free)

gboolean bz_github_parse_repo (const char *input,
                               char      **owner,
                               char      **repo);

BzGithubKind bz_github_classify (const char *name,
                                 const char *native,
                                 const char *machine);

char *bz_github_pattern (const char *name,
                         const char *tag);

BzGithubRelease *bz_github_fetch (SoupSession  *session,
                                  const char   *owner,
                                  const char   *repo,
                                  gboolean      prerelease,
                                  const char   *native,
                                  GCancellable *cancellable,
                                  GError      **error);

/* A file on this computer as a release of one file (its kind as a
 * release's would be), to install as a repository's; NULL and @error when
 * it is no kind this can install */
BzGithubRelease *bz_github_local_release (const char *path,
                                          const char *native,
                                          GError    **error);

BzGithubRelease *bz_github_release_from_json (const char *repo_json,
                                              const char *releases_json,
                                              const char *owner,
                                              const char *repo,
                                              gboolean    prerelease,
                                              const char *native,
                                              const char *machine,
                                              GError    **error);

/* A tracked app (the file of them: $XDG_DATA_HOME/flamingo-store/github-apps.json) */
typedef struct
{
  char        *owner;
  char        *repo;
  BzGithubKind kind;
  char        *pattern;   /* the file's name with its version a '*' */
  gboolean     prerelease;
  char        *tag;       /* installed */
  char        *title;
  char        *description;
  char        *html_url;
  char        *icon;      /* a file, or NULL */
  char        *installed; /* the AppImage's path, the package's name, the Flatpak's ID, the folder;
                           * a Windows program's container (the bottle's or Wine prefix's folder) */
  char        *menu;      /* the menu entry made, or NULL */
  /* a Windows program's: what runs it ("bottles", "bottles-flatpak" or
   * "wine"), its bottle's name, what it opens (the program's name in
   * Bottles, or the shortcut or .exe in the prefix), and whether it was set
   * up as a game */
  char        *wine;
  char        *bottle;
  char        *program;
  gboolean     game;
  /* another system's package: the container it is in ("flamingo-debian"…) */
  char        *box;
} BzGithubApp;

void bz_github_app_free (BzGithubApp *app);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (BzGithubApp, bz_github_app_free)

BzGithubApp *bz_github_app_copy (const BzGithubApp *app);
gboolean     bz_github_app_is_local (const BzGithubApp *app);
char        *bz_github_app_key (const BzGithubApp *app);

GPtrArray *bz_github_apps_load (void);
gboolean   bz_github_apps_save (GPtrArray *apps,
                                GError   **error);
gboolean   bz_github_apps_put (const BzGithubApp *app,
                               GError           **error);
gboolean   bz_github_apps_drop (const char *key,
                                GError    **error);
BzGithubApp *bz_github_apps_find (const char *key);

BzGithubAsset *bz_github_release_match (const BzGithubRelease *release,
                                        const BzGithubApp     *app);

/* the installing; @progress is told 0 to 1 and what is being done */
typedef void (*BzGithubProgress) (double      fraction,
                                  const char *status,
                                  gpointer    user_data);

/* What would run a Windows program here: "bottles-flatpak", "bottles",
 * "wine", or NULL for nothing */
const char *bz_github_wine_runtime (void);

/* @game: a Windows program set up as a game (a new one's; an update keeps
 * what it was) */
BzGithubApp *bz_github_install (SoupSession           *session,
                                const BzGithubRelease *release,
                                const BzGithubAsset   *asset,
                                const BzGithubApp     *was,
                                gboolean               prerelease,
                                gboolean               game,
                                const char            *native,
                                BzGithubProgress       progress,
                                gpointer               user_data,
                                GCancellable          *cancellable,
                                GError               **error);

/* Opens what the tracked app installed (its menu entry, its Flatpak) */
gboolean bz_github_launch (const BzGithubApp *app,
                           GError           **error);

gboolean bz_github_remove (const BzGithubApp *app,
                           const char        *native,
                           GCancellable      *cancellable,
                           GError           **error);

G_END_DECLS
