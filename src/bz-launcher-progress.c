/* bz-launcher-progress.c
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

/*
 * Installs, updates and removals on the Store's icon in a dock or a taskbar
 * (Flamingo draws it in place of the running indicator, KDE's task manager
 * over the icon), as Flamingo Files does: com.canonical.Unity.LauncherEntry's
 * Update signal, "progress" 0 to 1 and "progress-visible", from the
 * transaction manager's current-progress while it is active. Said at most
 * every 150 ms and when it has moved by half a percent; hidden again when
 * the last transaction ends.
 */

#include "config.h"

#include <gio/gio.h>

#include "bz-launcher-progress.h"

#define URI   "application://" APPLICATION_ID ".desktop"
#define PATH  "/org/flamingo/Store/LauncherEntry"
#define EVERY (150 * G_TIME_SPAN_MILLISECOND)

typedef struct
{
  gboolean said_shown;
  double   said;
  gint64   at;
  guint    later;
} State;

static void say (GObject *manager, gboolean now);

static void
send (gboolean shown, double progress)
{
  /* (kept: a connection let go of at once can close before the signal is out) */
  static GDBusConnection *bus = NULL;
  GVariantBuilder         props;

  if (bus == NULL)
    bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
  if (bus == NULL)
    return;
  g_variant_builder_init (&props, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&props, "{sv}", "progress", g_variant_new_double (shown ? progress : 0.0));
  g_variant_builder_add (&props, "{sv}", "progress-visible", g_variant_new_boolean (shown));
  g_dbus_connection_emit_signal (bus, NULL, PATH, "com.canonical.Unity.LauncherEntry", "Update",
                                 g_variant_new ("(sa{sv})", URI, &props), NULL);
}

static gboolean
later_cb (gpointer data)
{
  GObject *manager = data;
  State   *st      = g_object_get_data (manager, "bz-launcher-progress");

  if (st != NULL)
    st->later = 0;
  say (manager, TRUE);
  return G_SOURCE_REMOVE;
}

/* What there is now: at once when @now, or when it shows or hides; else no
 * sooner than EVERY after the last time */
static void
say (GObject *manager, gboolean now)
{
  State   *st       = g_object_get_data (manager, "bz-launcher-progress");
  gboolean active   = FALSE;
  double   progress = 0.0;

  if (st == NULL)
    return;
  g_object_get (manager, "active", &active, "current-progress", &progress, NULL);
  progress = CLAMP (progress, 0.0, 1.0);
  if (active == st->said_shown && (!active || (!now && ABS (progress - st->said) < 0.005)))
    return;
  if (!now && active == st->said_shown && g_get_monotonic_time () - st->at < EVERY)
    {
      if (st->later == 0)
        st->later = g_timeout_add ((guint) ((EVERY - (g_get_monotonic_time () - st->at)) / 1000) + 1, later_cb, manager);
      return;
    }
  st->said_shown = active;
  st->said       = progress;
  st->at         = g_get_monotonic_time ();
  send (active, progress);
}

static void
changed (GObject    *manager,
         GParamSpec *pspec,
         gpointer    user_data)
{
  say (manager, g_strcmp0 (g_param_spec_get_name (pspec), "active") == 0);
}

static void
state_free (gpointer data)
{
  State *st = data;

  if (st->later != 0)
    g_source_remove (st->later);
  if (st->said_shown)
    send (FALSE, 0.0);
  g_free (st);
}

void
bz_launcher_progress_watch (GObject *manager)
{
  g_return_if_fail (G_IS_OBJECT (manager));

  g_object_set_data_full (manager, "bz-launcher-progress", g_new0 (State, 1), state_free);
  g_signal_connect (manager, "notify::active", G_CALLBACK (changed), NULL);
  g_signal_connect (manager, "notify::current-progress", G_CALLBACK (changed), NULL);
}
