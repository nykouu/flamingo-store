/* bz-snap.h
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/* A snap: one the Snap Store's search found, or one installed */
typedef struct
{
  char      *name;
  char      *title;
  char      *summary;
  char      *description;
  char      *version;
  char      *publisher;
  gboolean   verified;    /* (its publisher, by the Snap Store) */
  char      *license;
  char      *website;
  char      *store_url;
  char      *confinement; /* "strict", "classic", "devmode" */
  char      *common_id;   /* (nullable) its AppStream ID, when it gives one */
  char      *icon;        /* (nullable) an address, or a file of the installed one */
  GPtrArray *screenshots; /* addresses */
  guint64    size;        /* download size, or installed size */
  gboolean   gui;         /* (installed: it put an app in the menu) */
} BzSnap;

void
bz_snap_free (BzSnap *snap);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (BzSnap, bz_snap_free)

gboolean
bz_snapd_present (void);

gboolean
bz_snap_wanted (void);

GPtrArray *
bz_snap_store_find (const char *const *terms,
                    GCancellable      *cancellable,
                    GError           **error);

GPtrArray *
bz_snap_list_installed (GCancellable *cancellable,
                        GError      **error);

GHashTable *
bz_snap_list_refreshable (GCancellable *cancellable,
                          GError      **error);

typedef void (*BzSnapProgress) (double      fraction,
                                const char *status,
                                gpointer    user_data);

gboolean
bz_snap_change (const char    *name,
                const char    *action,
                BzSnapProgress progress,
                gpointer       user_data,
                GCancellable  *cancellable,
                GError       **error);

char *
bz_snap_installed_version (const char *name);

char *
bz_snap_desktop_file (const char *name);

char *
bz_snap_description_markup (const char *text);

G_END_DECLS
