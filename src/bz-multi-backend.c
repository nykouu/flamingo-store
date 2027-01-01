/* bz-multi-backend.c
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

/* Flatpak's backend and pacman's (where the system has pacman) as one: the
 * entries, installed and updatable packages and repositories of both, and
 * each transaction's entries handed to the backend they are of. pacman's
 * failing to answer leaves Flatpak's answer whole. */

#define G_LOG_DOMAIN "FLAMINGO-STORE::MULTI-BACKEND"

#include "config.h"

#include "bz-flatpak-entry.h"
#include "bz-multi-backend.h"
#include "bz-pacman-entry.h"
#include "bz-pacman-instance.h"
#include "bz-repository.h"
#include "env.h"
#include "util.h"

struct _BzMultiBackend
{
  GObject parent_instance;

  BzFlatpakInstance *flatpak;
  BzPacmanInstance  *pacman; /* (nullable) */
};

static void backend_iface_init (BzBackendInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE (
    BzMultiBackend,
    bz_multi_backend,
    G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE (BZ_TYPE_BACKEND, backend_iface_init))

BZ_DEFINE_DATA (
    multi,
    Multi,
    {
      BzMultiBackend *self;
      GCancellable   *cancellable;
      GPtrArray      *flatpak_installs;
      GPtrArray      *flatpak_updates;
      GPtrArray      *flatpak_removals;
      GPtrArray      *pacman_installs;
      GPtrArray      *pacman_updates;
      GPtrArray      *pacman_removals;
      DexChannel     *channel;
    },
    BZ_RELEASE_DATA (self, g_object_unref);
    BZ_RELEASE_DATA (cancellable, g_object_unref);
    BZ_RELEASE_DATA (flatpak_installs, g_ptr_array_unref);
    BZ_RELEASE_DATA (flatpak_updates, g_ptr_array_unref);
    BZ_RELEASE_DATA (flatpak_removals, g_ptr_array_unref);
    BZ_RELEASE_DATA (pacman_installs, g_ptr_array_unref);
    BZ_RELEASE_DATA (pacman_updates, g_ptr_array_unref);
    BZ_RELEASE_DATA (pacman_removals, g_ptr_array_unref);
    BZ_RELEASE_DATA (channel, dex_unref))

/* @future's value, or NULL with pacman's error logged */
static gpointer
await_pacman_boxed (DexFuture *future)
{
  g_autoptr (GError) local_error = NULL;
  gpointer value                 = dex_await_boxed (future, &local_error);

  if (value == NULL)
    g_warning ("pacman: %s", local_error->message);
  return value;
}

static DexChannel *
bz_multi_backend_create_notification_channel (BzBackend *backend)
{
  BzMultiBackend *self           = BZ_MULTI_BACKEND (backend);
  g_autoptr (DexChannel) channel = dex_channel_new (0);

  bz_flatpak_instance_add_notification_channel (self->flatpak, channel);
  if (self->pacman != NULL)
    bz_pacman_instance_add_notification_channel (self->pacman, channel);
  return g_steal_pointer (&channel);
}

static DexFuture *
bz_multi_backend_load_local_package (BzBackend    *backend,
                                     GFile        *file,
                                     GCancellable *cancellable)
{
  BzMultiBackend *self = BZ_MULTI_BACKEND (backend);

  return bz_backend_load_local_package (BZ_BACKEND (self->flatpak), file, cancellable);
}

static DexFuture *
retrieve_remote_entries_fiber (MultiData *data)
{
  BzMultiBackend *self           = data->self;
  g_autoptr (DexFuture) flatpak  = NULL;
  g_autoptr (GError) local_error = NULL;

  flatpak = bz_backend_retrieve_remote_entries (BZ_BACKEND (self->flatpak), data->cancellable);
  if (self->pacman != NULL &&
      !dex_await (bz_backend_retrieve_remote_entries (BZ_BACKEND (self->pacman), data->cancellable), &local_error))
    {
      g_warning ("pacman: %s", local_error->message);
      g_clear_error (&local_error);
    }
  if (!dex_await (g_steal_pointer (&flatpak), &local_error))
    return dex_future_new_for_error (g_steal_pointer (&local_error));
  return dex_future_new_true ();
}

static DexFuture *
retrieve_install_ids_fiber (MultiData *data)
{
  BzMultiBackend *self           = data->self;
  g_autoptr (GError) local_error = NULL;
  g_autoptr (GHashTable) ids     = NULL;
  g_autoptr (GHashTable) pacman  = NULL;

  ids = dex_await_boxed (bz_backend_retrieve_install_ids (BZ_BACKEND (self->flatpak), data->cancellable), &local_error);
  if (ids == NULL)
    return dex_future_new_for_error (g_steal_pointer (&local_error));
  if (self->pacman != NULL)
    pacman = await_pacman_boxed (bz_backend_retrieve_install_ids (BZ_BACKEND (self->pacman), data->cancellable));
  if (pacman != NULL)
    {
      GHashTableIter iter;
      gpointer       key   = NULL;
      gpointer       value = NULL;

      g_hash_table_iter_init (&iter, pacman);
      while (g_hash_table_iter_next (&iter, &key, &value))
        {
          g_hash_table_iter_steal (&iter);
          g_hash_table_replace (ids, key, value);
        }
    }
  return dex_future_new_take_boxed (G_TYPE_HASH_TABLE, g_steal_pointer (&ids));
}

static DexFuture *
retrieve_update_ids_fiber (MultiData *data)
{
  BzMultiBackend *self           = data->self;
  g_autoptr (GError) local_error = NULL;
  g_autoptr (GPtrArray) ids      = NULL;
  g_autoptr (GPtrArray) pacman   = NULL;

  ids = dex_await_boxed (bz_backend_retrieve_update_ids (BZ_BACKEND (self->flatpak), data->cancellable), &local_error);
  if (ids == NULL)
    return dex_future_new_for_error (g_steal_pointer (&local_error));
  if (self->pacman != NULL)
    pacman = await_pacman_boxed (bz_backend_retrieve_update_ids (BZ_BACKEND (self->pacman), data->cancellable));
  for (guint i = 0; pacman != NULL && i < pacman->len; i++)
    g_ptr_array_add (ids, g_strdup (g_ptr_array_index (pacman, i)));
  return dex_future_new_take_boxed (G_TYPE_PTR_ARRAY, g_steal_pointer (&ids));
}

static DexFuture *
list_repositories_fiber (MultiData *data)
{
  BzMultiBackend *self           = data->self;
  g_autoptr (GError) local_error = NULL;
  g_autoptr (GListModel) repos   = NULL;
  g_autoptr (GListModel) pacman  = NULL;
  g_autoptr (GListStore) all     = NULL;

  repos = dex_await_object (bz_backend_list_repositories (BZ_BACKEND (self->flatpak), data->cancellable), &local_error);
  if (repos == NULL)
    return dex_future_new_for_error (g_steal_pointer (&local_error));
  if (self->pacman != NULL)
    {
      pacman = dex_await_object (bz_backend_list_repositories (BZ_BACKEND (self->pacman), data->cancellable), &local_error);
      if (pacman == NULL)
        g_warning ("pacman: %s", local_error->message);
    }

  all = g_list_store_new (BZ_TYPE_REPOSITORY);
  for (guint i = 0; i < g_list_model_get_n_items (repos); i++)
    {
      g_autoptr (GObject) repo = g_list_model_get_item (repos, i);
      g_list_store_append (all, repo);
    }
  for (guint i = 0; pacman != NULL && i < g_list_model_get_n_items (pacman); i++)
    {
      g_autoptr (GObject) repo = g_list_model_get_item (pacman, i);
      g_list_store_append (all, repo);
    }
  return dex_future_new_take_object (g_steal_pointer (&all));
}

static DexFuture *
spawn (BzMultiBackend *self,
       GCancellable   *cancellable,
       DexFiberFunc    func,
       MultiData      *data)
{
  data->self        = g_object_ref (self);
  data->cancellable = bz_object_maybe_ref (cancellable);

  return dex_scheduler_spawn (dex_scheduler_get_default (), bz_get_dex_stack_size (),
                              func, data, multi_data_unref);
}

static DexFuture *
bz_multi_backend_retrieve_remote_entries (BzBackend    *backend,
                                          GCancellable *cancellable)
{
  return spawn (BZ_MULTI_BACKEND (backend), cancellable,
                (DexFiberFunc) retrieve_remote_entries_fiber, multi_data_new ());
}

static DexFuture *
bz_multi_backend_retrieve_install_ids (BzBackend    *backend,
                                       GCancellable *cancellable)
{
  return spawn (BZ_MULTI_BACKEND (backend), cancellable,
                (DexFiberFunc) retrieve_install_ids_fiber, multi_data_new ());
}

static DexFuture *
bz_multi_backend_retrieve_update_ids (BzBackend    *backend,
                                      GCancellable *cancellable)
{
  return spawn (BZ_MULTI_BACKEND (backend), cancellable,
                (DexFiberFunc) retrieve_update_ids_fiber, multi_data_new ());
}

static DexFuture *
bz_multi_backend_list_repositories (BzBackend    *backend,
                                    GCancellable *cancellable)
{
  return spawn (BZ_MULTI_BACKEND (backend), cancellable,
                (DexFiberFunc) list_repositories_fiber, multi_data_new ());
}

/* pacman's part first, on the same channel, then Flatpak's, which closes
 * it (or it is closed here, when there is no Flatpak part) */
static DexFuture *
transaction_fiber (MultiData *data)
{
  BzMultiBackend *self            = data->self;
  g_autoptr (GError) local_error  = NULL;
  g_autoptr (GHashTable) errored  = NULL;
  g_autoptr (GHashTable) pacman   = NULL;
  gboolean has_flatpak            = FALSE;

  has_flatpak = data->flatpak_installs->len + data->flatpak_updates->len + data->flatpak_removals->len > 0;

  if (self->pacman != NULL &&
      data->pacman_installs->len + data->pacman_updates->len + data->pacman_removals->len > 0)
    {
      pacman = dex_await_boxed (
          bz_backend_schedule_transaction (
              BZ_BACKEND (self->pacman),
              (BzEntry **) data->pacman_installs->pdata, data->pacman_installs->len,
              (BzEntry **) data->pacman_updates->pdata, data->pacman_updates->len,
              (BzEntry **) data->pacman_removals->pdata, data->pacman_removals->len,
              data->channel, data->cancellable),
          &local_error);
      if (pacman == NULL)
        {
          if (data->channel != NULL && !has_flatpak)
            dex_channel_close_send (data->channel);
          return dex_future_new_for_error (g_steal_pointer (&local_error));
        }
    }

  if (has_flatpak)
    {
      errored = dex_await_boxed (
          bz_backend_schedule_transaction (
              BZ_BACKEND (self->flatpak),
              (BzEntry **) data->flatpak_installs->pdata, data->flatpak_installs->len,
              (BzEntry **) data->flatpak_updates->pdata, data->flatpak_updates->len,
              (BzEntry **) data->flatpak_removals->pdata, data->flatpak_removals->len,
              data->channel, data->cancellable),
          &local_error);
      if (errored == NULL)
        return dex_future_new_for_error (g_steal_pointer (&local_error));
    }
  else
    {
      errored = g_hash_table_new_full (g_direct_hash, g_direct_equal,
                                       g_object_unref, (GDestroyNotify) g_error_free);
      if (data->channel != NULL)
        dex_channel_close_send (data->channel);
    }

  if (pacman != NULL)
    {
      GHashTableIter iter;
      gpointer       key   = NULL;
      gpointer       value = NULL;

      g_hash_table_iter_init (&iter, pacman);
      while (g_hash_table_iter_next (&iter, &key, &value))
        {
          g_hash_table_iter_steal (&iter);
          g_hash_table_replace (errored, key, value);
        }
    }
  return dex_future_new_take_boxed (G_TYPE_HASH_TABLE, g_steal_pointer (&errored));
}

static void
split_entries (BzEntry  **entries,
               guint      n_entries,
               GPtrArray *flatpak,
               GPtrArray *pacman)
{
  for (guint i = 0; i < n_entries; i++)
    g_ptr_array_add (BZ_IS_PACMAN_ENTRY (entries[i]) ? pacman : flatpak,
                     g_object_ref (entries[i]));
}

static DexFuture *
bz_multi_backend_schedule_transaction (BzBackend    *backend,
                                       BzEntry     **installs,
                                       guint         n_installs,
                                       BzEntry     **updates,
                                       guint         n_updates,
                                       BzEntry     **removals,
                                       guint         n_removals,
                                       DexChannel   *channel,
                                       GCancellable *cancellable)
{
  MultiData *data = multi_data_new ();

  data->flatpak_installs = g_ptr_array_new_with_free_func (g_object_unref);
  data->flatpak_updates  = g_ptr_array_new_with_free_func (g_object_unref);
  data->flatpak_removals = g_ptr_array_new_with_free_func (g_object_unref);
  data->pacman_installs  = g_ptr_array_new_with_free_func (g_object_unref);
  data->pacman_updates   = g_ptr_array_new_with_free_func (g_object_unref);
  data->pacman_removals  = g_ptr_array_new_with_free_func (g_object_unref);
  data->channel          = bz_dex_maybe_ref (channel);
  split_entries (installs, n_installs, data->flatpak_installs, data->pacman_installs);
  split_entries (updates, n_updates, data->flatpak_updates, data->pacman_updates);
  split_entries (removals, n_removals, data->flatpak_removals, data->pacman_removals);

  return spawn (BZ_MULTI_BACKEND (backend), cancellable,
                (DexFiberFunc) transaction_fiber, data);
}

static gboolean
bz_multi_backend_cancel_task_for_entry (BzBackend *backend,
                                        BzEntry   *entry)
{
  BzMultiBackend *self = BZ_MULTI_BACKEND (backend);

  if (BZ_IS_PACMAN_ENTRY (entry))
    return self->pacman != NULL && bz_backend_cancel_task_for_entry (BZ_BACKEND (self->pacman), entry);
  return bz_backend_cancel_task_for_entry (BZ_BACKEND (self->flatpak), entry);
}

static void
backend_iface_init (BzBackendInterface *iface)
{
  iface->create_notification_channel = bz_multi_backend_create_notification_channel;
  iface->load_local_package          = bz_multi_backend_load_local_package;
  iface->retrieve_remote_entries     = bz_multi_backend_retrieve_remote_entries;
  iface->retrieve_install_ids        = bz_multi_backend_retrieve_install_ids;
  iface->retrieve_update_ids         = bz_multi_backend_retrieve_update_ids;
  iface->list_repositories           = bz_multi_backend_list_repositories;
  iface->schedule_transaction        = bz_multi_backend_schedule_transaction;
  iface->cancel_task_for_entry       = bz_multi_backend_cancel_task_for_entry;
}

static void
bz_multi_backend_dispose (GObject *object)
{
  BzMultiBackend *self = BZ_MULTI_BACKEND (object);

  g_clear_object (&self->flatpak);
  g_clear_object (&self->pacman);

  G_OBJECT_CLASS (bz_multi_backend_parent_class)->dispose (object);
}

static void
bz_multi_backend_class_init (BzMultiBackendClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = bz_multi_backend_dispose;
}

static void
bz_multi_backend_init (BzMultiBackend *self)
{
}

BzMultiBackend *
bz_multi_backend_new (BzFlatpakInstance *flatpak)
{
  BzMultiBackend *self = NULL;

  g_return_val_if_fail (BZ_IS_FLATPAK_INSTANCE (flatpak), NULL);

  self          = g_object_new (BZ_TYPE_MULTI_BACKEND, NULL);
  self->flatpak = g_object_ref (flatpak);
  if (bz_pacman_instance_is_available ())
    self->pacman = bz_pacman_instance_new ();
  return self;
}

BzFlatpakInstance *
bz_multi_backend_get_flatpak (BzMultiBackend *self)
{
  g_return_val_if_fail (BZ_IS_MULTI_BACKEND (self), NULL);
  return self->flatpak;
}

/* The AUR's packages of no app the catalogues know which a search finds,
 * made into entries and sent (bz_pacman_instance_search_aur()): resolves to
 * how many, 0 without pacman */
DexFuture *
bz_multi_backend_search_aur (BzMultiBackend    *self,
                             const char *const *terms)
{
  dex_return_error_if_fail (BZ_IS_MULTI_BACKEND (self));

  if (self->pacman == NULL)
    return dex_future_new_for_int (0);
  return bz_pacman_instance_search_aur (self->pacman, terms);
}

/* The apps installed by hand: looked for now, and when a menu entry comes or
 * goes (once the store listens to the notifications) */
void
bz_multi_backend_watch_desktop_apps (BzMultiBackend *self)
{
  g_return_if_fail (BZ_IS_MULTI_BACKEND (self));

  if (self->pacman != NULL)
    bz_pacman_instance_watch_desktop_apps (self->pacman);
}

/* End of bz-multi-backend.c */
