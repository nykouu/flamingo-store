/* bz-appimage-update.h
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

/* A newer build of an AppImage: where to fetch it, what it is */
typedef struct
{
  char   *url;      /* the AppImage itself */
  char   *sha1;     /* its SHA-1 (a .zsync file's), lower-case hex */
  char   *sha256;   /* or its SHA-256 (GitHub's), when that is what is told */
  char   *filename; /* its own file name */
  guint64 length;   /* bytes, 0 when not said */
} BzAppImageUpdate;

void bz_appimage_update_free (BzAppImageUpdate *update);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (BzAppImageUpdate, bz_appimage_update_free)

char *bz_appimage_update_info (const char *path);

gboolean bz_appimage_parse_zsync (const char        *header,
                                  gsize              len,
                                  const char        *zsync_url,
                                  BzAppImageUpdate **out);

gboolean bz_appimage_check (SoupSession       *session,
                            const char        *path,
                            BzAppImageUpdate **out,
                            GCancellable      *cancellable,
                            GError           **error);

typedef void (*BzAppImageProgress) (double   fraction,
                                    gpointer user_data);

char *bz_appimage_apply (SoupSession            *session,
                         const char             *path,
                         const BzAppImageUpdate *update,
                         BzAppImageProgress      progress,
                         gpointer                user_data,
                         GCancellable           *cancellable,
                         GError                **error);

G_END_DECLS
