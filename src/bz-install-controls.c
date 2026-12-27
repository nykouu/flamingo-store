/* bz-install-controls.c
 *
 * Copyright 2026 Alexander Vanhee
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

#include "config.h"

#include <glib/gi18n.h>

#include <bge.h>

#include "bz-distrobox.h"
#include "bz-flatpak-entry.h"
#include "bz-github-apps.h"
#include "bz-install-controls.h"
#include "bz-pacman-entry.h"
#include "bz-entry-selection-row.h"
#include "bz-repository.h"
#include "bz-state-info.h"
#include "template-callbacks.h"
#include "util.h"
#include "progress-bar-designs/common.h"

struct _BzInstallControls
{
  GtkBox parent_instance;

  BzEntryGroup              *group;
  BzStateInfo               *state;
  GSettings                 *settings;
  gboolean                   wide;
  BzTransactionEntryTracker *tracker;

  GListModel *all_trackers;

  GtkWidget *install_button;
  char      *install_btn_class;
  char      *pride_class;

  /* the sources the group can be installed from, and the one chosen
   * (Flamingo Store) */
  GListStore *sources;
  DexFuture  *sources_future;
  GtkWidget  *install_label;

  /* Template widgets */
  GtkWidget *open_button;
  GtkWidget *update_button;
  GtkWidget *animated_button;
  GtkWidget *source_button;
  GtkWidget *source_popover;
  GtkWidget *source_list;
  GtkWidget *installed_label;
};

G_DEFINE_FINAL_TYPE (BzInstallControls, bz_install_controls, GTK_TYPE_BOX)

enum
{
  PROP_0,
  PROP_WIDE,
  PROP_ENTRY_GROUP,
  PROP_STATE,
  PROP_SETTINGS,
  PROP_TRACKER,
  LAST_PROP
};
static GParamSpec *props[LAST_PROP] = { 0 };

enum
{
  SIGNAL_UPDATE,
  LAST_SIGNAL,
};
static guint signals[LAST_SIGNAL];

static void
pride_flag_changed (BzInstallControls *self,
                    const char        *key,
                    GSettings         *settings);

static void
ensure_draw_css (BzInstallControls *self);

static void update_install_label (BzInstallControls *self);
static void group_installed_changed (BzInstallControls *self);
#define tracker_active_changed update_install_label

static void
update_tracker (BzInstallControls *self)
{
  BzTransactionManager *manager               = NULL;
  g_autoptr (GListModel) all                  = NULL;
  const char *group_id                        = NULL;
  g_autoptr (BzTransactionEntryTracker) found = NULL;

  if (self->state != NULL)
    manager = bz_state_info_get_transaction_manager (self->state);
  if (manager != NULL)
    g_object_get (manager, "all-trackers", &all, NULL);
  if (self->group != NULL)
    group_id = bz_entry_group_get_id (self->group);

  if (all != NULL && group_id != NULL)
    {
      for (guint i = 0; i < g_list_model_get_n_items (all); i++)
        {
          g_autoptr (BzTransactionEntryTracker) tracker = NULL;
          BzEntry *entry                                = NULL;

          tracker = g_list_model_get_item (all, i);
          entry   = bz_transaction_entry_tracker_get_entry (tracker);

          if (g_strcmp0 (entry != NULL ? bz_entry_get_id (entry) : NULL, group_id) == 0)
            {
              found = g_steal_pointer (&tracker);
              break;
            }
        }
    }

  if (self->tracker != found && self->tracker != NULL)
    g_signal_handlers_disconnect_by_func (self->tracker, tracker_active_changed, self);
  if (g_set_object (&self->tracker, found))
    {
      if (self->tracker != NULL)
        {
          g_signal_connect_swapped (self->tracker, "notify::active",
                                    G_CALLBACK (update_install_label), self);
          g_signal_connect_swapped (self->tracker, "notify::pending",
                                    G_CALLBACK (update_install_label), self);
          g_signal_connect_swapped (self->tracker, "notify::status",
                                    G_CALLBACK (update_install_label), self);
        }
      g_object_notify_by_pspec (G_OBJECT (self), props[PROP_TRACKER]);
    }
  update_install_label (self);
}

static void
on_all_trackers_changed (GListModel        *model,
                         guint              position,
                         guint              removed,
                         guint              added,
                         BzInstallControls *self)
{
  update_tracker (self);
}

/* The key on an entry group of the unique ID of the source chosen for it,
 * which the install dialog installs from (bz-transaction-dialog.c) */
#define SOURCE_KEY "flamingo-store-source"

static gboolean
source_is_installable (BzEntry *entry)
{
  return bz_entry_is_reinstallable (entry) &&
         !bz_entry_is_installed (entry) &&
         !bz_entry_is_holding (entry);
}

/* The source chosen, or else the first the dialog would have chosen */
static BzEntry *
chosen_source (BzInstallControls *self)
{
  const char *chosen = NULL;
  BzEntry    *first  = NULL;

  if (self->group == NULL || self->sources == NULL)
    return NULL;

  chosen = g_object_get_data (G_OBJECT (self->group), SOURCE_KEY);
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (self->sources)); i++)
    {
      g_autoptr (BzEntry) entry = g_list_model_get_item (G_LIST_MODEL (self->sources), i);

      if (chosen != NULL && g_strcmp0 (bz_entry_get_unique_id (entry), chosen) == 0)
        return entry;
      if (first == NULL)
        first = entry;
    }
  return first;
}

static char *
source_title (BzInstallControls *self,
              BzEntry           *entry)
{
  GListModel *repositories      = NULL;
  g_autoptr (BzRepository) repo = NULL;

  repositories = self->state != NULL ? bz_state_info_get_repositories (self->state) : NULL;
  if (repositories != NULL)
    repo = bz_entry_get_repository (entry, repositories);
  if (repo != NULL && bz_repository_get_title (repo) != NULL)
    return g_strdup (bz_repository_get_title (repo));
  return g_strdup (bz_entry_get_remote_repo_name (entry));
}

/* "Install", and under it where from */
static void
update_install_label (BzInstallControls *self)
{
  BzEntry         *entry = chosen_source (self);
  g_autofree char *title = NULL;
  g_autofree char *from  = NULL;
  g_autofree char *via   = NULL;

  /* the renderer makes its widgets when it first lays them out */
  if (self->install_label == NULL)
    self->install_label = bge_wdgt_renderer_lookup_object (
        BGE_WDGT_RENDERER (self->animated_button), "lbl-install");
  if (self->install_label == NULL)
    return;

  if (entry != NULL)
    title = source_title (self, entry);
  if (title != NULL)
    {
      /* Translators: under "Install", where it installs from: "Via Flathub" */
      from = g_strdup_printf (_ ("Via %s"), title);
      via  = g_markup_printf_escaped ("%s\n<span size=\"small\" weight=\"normal\">%s</span>",
                                      C_ ("Install Controls", "Install"), from);
      gtk_label_set_use_markup (GTK_LABEL (self->install_label), TRUE);
      gtk_label_set_justify (GTK_LABEL (self->install_label), GTK_JUSTIFY_CENTER);
      gtk_label_set_markup (GTK_LABEL (self->install_label), via);
    }
  else
    gtk_label_set_text (GTK_LABEL (self->install_label), C_ ("Install Controls", "Install"));

  {
    /* (not while it is a Cancel button) */
    gboolean busy    = FALSE;
    gboolean several = FALSE;

    /* (waiting in the queue is a Cancel button too) */
    if (self->tracker != NULL)
      {
        BzTransactionEntryStatus status = bz_transaction_entry_tracker_get_status (self->tracker);

        busy = (bz_transaction_entry_tracker_get_active (self->tracker) ||
                bz_transaction_entry_tracker_get_pending (self->tracker) ||
                status == BZ_TRANSACTION_ENTRY_STATUS_QUEUED) &&
               status != BZ_TRANSACTION_ENTRY_STATUS_DONE;
      }
    several = !busy && self->sources != NULL &&
              g_list_model_get_n_items (G_LIST_MODEL (self->sources)) > 1;

    /* (the button's right side meets the arrow's only with an arrow) */
    gtk_widget_set_visible (self->source_button, several);
    if (several)
      gtk_widget_add_css_class (gtk_widget_get_parent (self->source_button), "has-sources");
    else
      gtk_widget_remove_css_class (gtk_widget_get_parent (self->source_button), "has-sources");
  }
}

static void
source_toggled (GtkCheckButton    *radio,
                BzInstallControls *self)
{
  BzEntry *entry = g_object_get_data (G_OBJECT (radio), "entry");

  if (!gtk_check_button_get_active (radio) || entry == NULL || self->group == NULL)
    return;

  g_object_set_data_full (G_OBJECT (self->group), SOURCE_KEY,
                          g_strdup (bz_entry_get_unique_id (entry)), g_free);
  update_install_label (self);
  gtk_popover_popdown (GTK_POPOVER (self->source_popover));
}

static void
fill_source_list (BzInstallControls *self)
{
  BzEntry        *chosen = chosen_source (self);
  GtkCheckButton *group  = NULL;

  gtk_list_box_remove_all (GTK_LIST_BOX (self->source_list));
  for (guint i = 0; self->sources != NULL && i < g_list_model_get_n_items (G_LIST_MODEL (self->sources)); i++)
    {
      g_autoptr (BzEntry) entry     = g_list_model_get_item (G_LIST_MODEL (self->sources), i);
      g_autoptr (BzRepository) repo = NULL;
      GListModel          *repos    = self->state != NULL ? bz_state_info_get_repositories (self->state) : NULL;
      BzEntrySelectionRow *row      = NULL;
      GtkCheckButton      *radio    = NULL;

      if (repos != NULL)
        repo = bz_entry_get_repository (entry, repos);
      row   = bz_entry_selection_row_new (entry, repo);
      radio = bz_entry_selection_row_get_radio (row);
      if (group == NULL)
        group = radio;
      else
        gtk_check_button_set_group (radio, group);
      gtk_check_button_set_active (radio, entry == chosen);
      g_object_set_data_full (G_OBJECT (radio), "entry", g_object_ref (entry), g_object_unref);
      g_signal_connect (radio, "toggled", G_CALLBACK (source_toggled), self);
      gtk_list_box_append (GTK_LIST_BOX (self->source_list), GTK_WIDGET (row));
    }
}

/* What an installed entry is installed as: "Flatpak from Flathub",
 * "AUR Package", "AppImage from GitHub"… */
static char *
installed_as (BzInstallControls *self,
              BzEntry           *entry)
{
  g_autofree char *from = source_title (self, entry);

  if (BZ_IS_FLATPAK_ENTRY (entry))
    {
      if (bz_flatpak_entry_is_bundle (BZ_FLATPAK_ENTRY (entry)) || from == NULL)
        return g_strdup (_ ("Flatpak"));
      /* Translators: what an app is installed as: "Flatpak from Flathub" */
      return g_strdup_printf (_ ("Flatpak from %s"), from);
    }
  if (BZ_IS_PACMAN_ENTRY (entry))
    {
      BzPacmanEntry *p = BZ_PACMAN_ENTRY (entry);

      if (bz_pacman_entry_is_github (p))
        {
          g_autoptr (BzGithubApp) app = bz_github_apps_find (bz_pacman_entry_get_name (p));

          if (app == NULL)
            return g_strdup (_ ("From GitHub"));
          /* (another system's package: in its container) */
          if (app->kind == BZ_GITHUB_KIND_BOX && bz_distrobox_label (bz_distrobox_from_name (app->box)) != NULL)
            {
              const char *system = bz_distrobox_label (bz_distrobox_from_name (app->box));

              /* Translators: "Debian Package in a Container, from a File" */
              if (bz_github_app_is_local (app))
                return g_strdup_printf (_ ("%s Package in a Container, from a File"), system);
              /* Translators: "Debian Package in a Container, from GitHub" */
              return g_strdup_printf (_ ("%s Package in a Container, from GitHub"), system);
            }
          if (bz_github_app_is_local (app))
            {
              if (app->kind == BZ_GITHUB_KIND_WINDOWS)
                return g_strdup (g_strcmp0 (app->wine, "wine") == 0 ? _ ("Windows Application in Wine, from a File")
                                                                    : _ ("Windows Application in Bottles, from a File"));
              /* Translators: "AppImage, from a File" */
              return g_strdup_printf (_ ("%s, from a File"), bz_github_kind_label (app->kind));
            }
          /* (a Windows program: in Bottles, or in a Wine container) */
          if (app->kind == BZ_GITHUB_KIND_WINDOWS)
            return g_strdup (g_strcmp0 (app->wine, "wine") == 0 ? _ ("Windows Application in Wine, from GitHub")
                                                                : _ ("Windows Application in Bottles, from GitHub"));
          /* Translators: "AppImage from GitHub" */
          return g_strdup_printf (_ ("%s from GitHub"), bz_github_kind_label (app->kind));
        }
      if (bz_pacman_entry_is_appimage (p))
        return g_strdup (_ ("AppImage"));
      if (bz_pacman_entry_is_snap (p))
        return g_strdup (_ ("Snap from the Snap Store"));
      if (bz_pacman_entry_is_desktop (p))
        return g_strdup (_ ("Installed by Hand"));
      if (bz_pacman_entry_is_local (p))
        return g_strdup (_ ("Package, from a File"));
      if (bz_pacman_entry_is_aur (p))
        {
          const char *variant = bz_pacman_variant_label (bz_pacman_entry_get_name (p));

          /* Translators: an AUR package of a kind: "AUR Package, Git" */
          return variant != NULL ? g_strdup_printf (_ ("AUR Package, %s"), variant) : g_strdup (_ ("AUR Package"));
        }
      /* Translators: a package of the system's own repositories: "System Package from extra" */
      return from != NULL ? g_strdup_printf (_ ("System Package from %s"), from) : g_strdup (_ ("System Package"));
    }
  return NULL;
}

static void
update_installed_label (BzInstallControls *self,
                        GListModel        *all)
{
  g_autoptr (GString) text = g_string_new (NULL);

  for (guint i = 0; all != NULL && i < g_list_model_get_n_items (all); i++)
    {
      g_autoptr (BzEntry) entry = g_list_model_get_item (all, i);
      g_autofree char *as       = NULL;

      if (!bz_entry_is_installed (entry))
        continue;
      as = installed_as (self, entry);
      if (as == NULL || strstr (text->str, as) != NULL)
        continue;
      if (text->len > 0)
        g_string_append (text, "\n");
      g_string_append (text, as);
    }
  gtk_label_set_text (GTK_LABEL (self->installed_label), text->str);
  gtk_widget_set_visible (self->installed_label, text->len > 0);
}

static int
cmp_sources (BzEntry *a,
             BzEntry *b)
{
  return bz_source_rank (a) - bz_source_rank (b);
}

static DexFuture *
sources_loaded (DexFuture *future,
                GWeakRef  *wr)
{
  g_autoptr (BzInstallControls) self = NULL;
  GListStore   *all                  = NULL;
  const GValue *value                = NULL;

  bz_weak_get_or_return_reject (self, wr);

  value = dex_future_get_value (future, NULL);
  if (value == NULL || !G_VALUE_HOLDS_OBJECT (value))
    return NULL;
  all = g_value_get_object (value);
  update_installed_label (self, G_LIST_MODEL (all));

  g_clear_object (&self->sources);
  self->sources = g_list_store_new (BZ_TYPE_ENTRY);
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (all)); i++)
    {
      g_autoptr (BzEntry) entry = g_list_model_get_item (G_LIST_MODEL (all), i);

      if (source_is_installable (entry))
        g_list_store_append (self->sources, entry);
    }

  /* the AUR's builds in the order most will want: a ready binary, the
   * release built here, an AppImage, others, the development version */
  {
    guint n = g_list_model_get_n_items (G_LIST_MODEL (self->sources));

    if (n > 1)
      {
        g_autoptr (GPtrArray) sorted = g_ptr_array_new_with_free_func (g_object_unref);

        for (guint i = 0; i < n; i++)
          g_ptr_array_add (sorted, g_list_model_get_item (G_LIST_MODEL (self->sources), i));
        g_ptr_array_sort_values (sorted, (GCompareFunc) cmp_sources);
        g_list_store_splice (self->sources, 0, n, sorted->pdata, sorted->len);
      }
  }

  update_install_label (self);
  fill_source_list (self);
  return NULL;
}

static void
load_sources (BzInstallControls *self)
{
  dex_clear (&self->sources_future);
  g_clear_object (&self->sources);
  update_install_label (self);
  if (self->group == NULL)
    {
      gtk_widget_set_visible (self->installed_label, FALSE);
      return;
    }

  self->sources_future = dex_future_then (
      bz_entry_group_dup_all_into_store (self->group),
      (DexFutureCallback) sources_loaded,
      bz_track_weak (self), bz_weak_release);
}

static void
install_cancel_cb (BzInstallControls *self,
                   GtkButton         *button)
{
  const char *state = NULL;

  if (self->group == NULL)
    return;

  state = bge_wdgt_renderer_get_state (BGE_WDGT_RENDERER (self->animated_button));
  if (state == NULL)
    return;

  if (g_strcmp0 (state, "inactive") == 0)
    {
      BzEntry *source = chosen_source (self);

      /* (the source the button says: the dialog asks for no other) */
      if (source != NULL)
        g_object_set_data_full (G_OBJECT (self->group), SOURCE_KEY,
                                g_strdup (bz_entry_get_unique_id (source)), g_free);
      gtk_widget_activate_action (GTK_WIDGET (self), "window.install-group", "(sb)",
                                  bz_entry_group_get_id (self->group), TRUE);
    }
  else
    gtk_widget_activate_action (GTK_WIDGET (self), "window.cancel-group", "s",
                                bz_entry_group_get_id (self->group));
}

static void
remove_cb (BzInstallControls *self,
           GtkButton         *button)
{
  if (self->group == NULL)
    return;

  gtk_widget_activate_action (GTK_WIDGET (self), "window.remove-group", "(sb)",
                              bz_entry_group_get_id (self->group), TRUE);
}

static void
run_cb (BzInstallControls *self,
        GtkButton         *button)
{
  if (self->group == NULL)
    return;

  gtk_widget_activate_action (GTK_WIDGET (self), "window.launch-group", "s",
                              bz_entry_group_get_id (self->group));
}

static GListStore *
find_matching_updates (BzInstallControls *self,
                       GListModel        *available_updates)
{
  const char *group_id = NULL;
  guint       n_items  = 0;
  GListStore *store    = NULL;

  if (self->group == NULL || available_updates == NULL)
    return NULL;

  group_id = bz_entry_group_get_id (self->group);
  n_items  = g_list_model_get_n_items (available_updates);
  store    = g_list_store_new (BZ_TYPE_ENTRY);

  for (guint i = 0; i < n_items; i++)
    {
      g_autoptr (BzEntry) entry = NULL;
      const char *id            = NULL;

      entry = g_list_model_get_item (available_updates, i);
      id    = bz_entry_get_id (entry);

      if (g_strcmp0 (id, group_id) == 0)
        g_list_store_append (store, entry);
    }

  if (g_list_model_get_n_items (G_LIST_MODEL (store)) == 0)
    g_clear_object (&store);

  return store;
}

static void
update_cb (BzInstallControls *self,
           GtkButton         *button)
{
  GListModel *available_updates = NULL;
  g_autoptr (GListStore) store  = NULL;

  if (self->state == NULL)
    return;

  available_updates = bz_state_info_get_available_updates (self->state);
  store             = find_matching_updates (self, available_updates);

  if (store != NULL)
    g_signal_emit (self, signals[SIGNAL_UPDATE], 0, G_LIST_MODEL (store));
}

static gboolean
is_not_empty_page (gpointer    object,
                   const char *page_name)
{
  if (page_name == NULL)
    return FALSE;

  return g_strcmp0 (page_name, "empty") != 0;
}

static char *
get_visible_page (gpointer    object,
                  int         installable,
                  int         removable,
                  GListModel *available_updates,
                  gboolean    active)
{
  BzInstallControls *self      = BZ_INSTALL_CONTROLS (object);
  g_autoptr (GListStore) store = NULL;

  if (active)
    return g_strdup ("install");

  if (removable > 0)
    {
      if (g_signal_has_handler_pending (self, signals[SIGNAL_UPDATE], 0, FALSE))
        store = find_matching_updates (self, available_updates);
      return g_strdup (store != NULL ? "update" : "open");
    }
  else if (installable > 0)
    return g_strdup ("install");
  else
    return g_strdup ("empty");
}

static void
set_install_btn_class (BzInstallControls *self,
                       const char        *class)
{
  if (self->install_button == NULL)
    return;

  if (self->install_btn_class != NULL &&
      g_strcmp0 (class, self->install_btn_class) == 0)
    return;

  if (self->install_btn_class != NULL)
    gtk_widget_remove_css_class (self->install_button, self->install_btn_class);
  g_clear_pointer (&self->install_btn_class, g_free);

  if (class != NULL)
    {
      gtk_widget_add_css_class (self->install_button, class);
      self->install_btn_class = g_strdup (class);
    }
}

static char *
get_install_btn_state (BzInstallControls       *self,
                       BzTransactionEntryStatus status,
                       gboolean                 active,
                       gboolean                 pending,
                       double                   progress)
{
  g_autofree char *state = NULL;
  const char      *class = NULL;

  if ((active || pending) && status == BZ_TRANSACTION_ENTRY_STATUS_CANCELLED)
    {
      state = g_strdup ("cancelling");
      class = NULL;
    }
  else if (pending || status == BZ_TRANSACTION_ENTRY_STATUS_QUEUED)
    {
      state = g_strdup ("pending");
      class = NULL;
    }
  else if (!active || status == BZ_TRANSACTION_ENTRY_STATUS_DONE)
    {
      state = g_strdup ("inactive");
      class = "suggested-action";
    }
  else
    {
      state = g_strdup ("fraction");
      class = NULL;
    }

  set_install_btn_class (self, class);
  return g_steal_pointer (&state);
}

static char *
install_btn_state_fallback (BzInstallControls *self)
{
  set_install_btn_class (self, "suggested-action");
  return g_strdup ("inactive");
}

static gboolean
is_blocked (gpointer      object,
            GListModel   *parental_blocked,
            BzEntryGroup *group)
{
  const char *id = NULL;

  if (parental_blocked == NULL || group == NULL)
    return FALSE;

  id = bz_entry_group_get_id (group);
  if (id == NULL)
    return FALSE;

  for (guint i = 0; i < g_list_model_get_n_items (parental_blocked); i++)
    {
      g_autoptr (GtkStringObject) obj = g_list_model_get_item (parental_blocked, i);
      if (strstr (gtk_string_object_get_string (obj), id) != NULL)
        return TRUE;
    }

  return FALSE;
}

static gboolean
idle_grab_focus (GWeakRef *wr)
{
  g_autoptr (BzInstallControls) self = NULL;

  self = g_weak_ref_get (wr);
  if (self == NULL)
    goto done;

  if (gtk_widget_is_visible (GTK_WIDGET (self)))
    {
      GtkWidget *target = self->install_button;

      if (self->group != NULL && bz_entry_group_get_removable (self->group) > 0)
        target = find_matching_updates (self, bz_state_info_get_available_updates (self->state)) != NULL
                     ? self->update_button
                     : self->open_button;

      gtk_widget_grab_focus (target);
    }

done:
  return G_SOURCE_REMOVE;
}

static void
bz_install_controls_dispose (GObject *object)
{
  BzInstallControls *self = BZ_INSTALL_CONTROLS (object);

  if (self->settings != NULL)
    g_signal_handlers_disconnect_by_func (
        self->settings,
        pride_flag_changed,
        self);

  if (self->all_trackers != NULL)
    g_signal_handlers_disconnect_by_func (
        self->all_trackers,
        on_all_trackers_changed,
        self);

  if (self->group != NULL)
    g_signal_handlers_disconnect_by_func (self->group, group_installed_changed, self);
  g_clear_object (&self->group);
  g_clear_object (&self->state);
  g_clear_object (&self->settings);
  if (self->tracker != NULL)
    g_signal_handlers_disconnect_by_func (self->tracker, tracker_active_changed, self);
  g_clear_object (&self->tracker);
  g_clear_object (&self->install_button);
  g_clear_pointer (&self->install_btn_class, g_free);
  dex_clear (&self->sources_future);
  g_clear_object (&self->sources);
  g_clear_object (&self->install_label);
  g_clear_pointer (&self->pride_class, g_free);
  g_clear_object (&self->all_trackers);

  G_OBJECT_CLASS (bz_install_controls_parent_class)->dispose (object);
}

static void
bz_install_controls_get_property (GObject    *object,
                                  guint       prop_id,
                                  GValue     *value,
                                  GParamSpec *pspec)
{
  BzInstallControls *self = BZ_INSTALL_CONTROLS (object);

  switch (prop_id)
    {
    case PROP_WIDE:
      g_value_set_boolean (value, self->wide);
      break;
    case PROP_ENTRY_GROUP:
      g_value_set_object (value, self->group);
      break;
    case PROP_STATE:
      g_value_set_object (value, self->state);
      break;
    case PROP_TRACKER:
      g_value_set_object (value, self->tracker);
      break;
    case PROP_SETTINGS:
      g_value_set_object (value, self->settings);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
bz_install_controls_set_property (GObject      *object,
                                  guint         prop_id,
                                  const GValue *value,
                                  GParamSpec   *pspec)
{
  BzInstallControls *self = BZ_INSTALL_CONTROLS (object);

  switch (prop_id)
    {
    case PROP_WIDE:
      bz_install_controls_set_wide (self, g_value_get_boolean (value));
      break;
    case PROP_ENTRY_GROUP:
      bz_install_controls_set_entry_group (self, g_value_get_object (value));
      break;
    case PROP_STATE:
      bz_install_controls_set_state (self, g_value_get_object (value));
      break;
    case PROP_SETTINGS:
      {
        if (self->settings != NULL)
          g_signal_handlers_disconnect_by_func (
              self->settings,
              pride_flag_changed,
              self);
        g_clear_object (&self->settings);
        self->settings = g_value_dup_object (value);

        if (self->settings != NULL)
          {
            g_signal_connect_swapped (
                self->settings,
                "changed::global-progress-bar-theme",
                G_CALLBACK (pride_flag_changed),
                self);
          }
        ensure_draw_css (self);
      }
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
bz_install_controls_class_init (BzInstallControlsClass *klass)
{
  GObjectClass   *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->dispose      = bz_install_controls_dispose;
  object_class->get_property = bz_install_controls_get_property;
  object_class->set_property = bz_install_controls_set_property;

  props[PROP_WIDE] =
      g_param_spec_boolean (
          "wide",
          NULL, NULL,
          TRUE,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  props[PROP_ENTRY_GROUP] =
      g_param_spec_object (
          "entry-group",
          NULL, NULL,
          BZ_TYPE_ENTRY_GROUP,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  props[PROP_STATE] =
      g_param_spec_object (
          "state",
          NULL, NULL,
          BZ_TYPE_STATE_INFO,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  props[PROP_SETTINGS] =
      g_param_spec_object (
          "settings",
          NULL, NULL,
          G_TYPE_SETTINGS,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  props[PROP_TRACKER] =
      g_param_spec_object (
          "tracker",
          NULL, NULL,
          BZ_TYPE_TRANSACTION_ENTRY_TRACKER,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, LAST_PROP, props);

  signals[SIGNAL_UPDATE] =
      g_signal_new (
          "update",
          G_OBJECT_CLASS_TYPE (klass),
          G_SIGNAL_RUN_FIRST,
          0,
          NULL, NULL,
          g_cclosure_marshal_VOID__OBJECT,
          G_TYPE_NONE, 1,
          G_TYPE_LIST_MODEL);
  g_signal_set_va_marshaller (
      signals[SIGNAL_UPDATE],
      G_TYPE_FROM_CLASS (klass),
      g_cclosure_marshal_VOID__OBJECTv);

  g_type_ensure (BZ_TYPE_ENTRY_GROUP);
  g_type_ensure (BZ_TYPE_STATE_INFO);

  gtk_widget_class_set_template_from_resource (widget_class, "/org/flamingo/Store/bz-install-controls.ui");
  bz_widget_class_bind_all_util_callbacks (widget_class);

  gtk_widget_class_bind_template_child (widget_class, BzInstallControls, open_button);
  gtk_widget_class_bind_template_child (widget_class, BzInstallControls, installed_label);
  gtk_widget_class_bind_template_child (widget_class, BzInstallControls, update_button);
  gtk_widget_class_bind_template_child (widget_class, BzInstallControls, animated_button);
  gtk_widget_class_bind_template_child (widget_class, BzInstallControls, source_button);
  gtk_widget_class_bind_template_child (widget_class, BzInstallControls, source_popover);
  gtk_widget_class_bind_template_child (widget_class, BzInstallControls, source_list);

  gtk_widget_class_bind_template_callback (widget_class, install_cancel_cb);
  gtk_widget_class_bind_template_callback (widget_class, remove_cb);
  gtk_widget_class_bind_template_callback (widget_class, run_cb);
  gtk_widget_class_bind_template_callback (widget_class, update_cb);
  gtk_widget_class_bind_template_callback (widget_class, is_not_empty_page);
  gtk_widget_class_bind_template_callback (widget_class, get_visible_page);
  gtk_widget_class_bind_template_callback (widget_class, get_install_btn_state);
  gtk_widget_class_bind_template_callback (widget_class, install_btn_state_fallback);
  gtk_widget_class_bind_template_callback (widget_class, is_blocked);
}

static void
bz_install_controls_init (BzInstallControls *self)
{
  self->wide = TRUE;

  gtk_widget_init_template (GTK_WIDGET (self));

  /* the arrow's own button, so the stylesheet can round only its right side */
  {
    GtkWidget *inner = gtk_widget_get_first_child (self->source_button);

    if (inner != NULL)
      {
        gtk_widget_add_css_class (inner, "install-split-arrow-button");
        gtk_widget_add_css_class (inner, "suggested-action");
      }
  }

  self->install_button = bge_wdgt_renderer_lookup_object (
      BGE_WDGT_RENDERER (self->animated_button), "btn");
  gtk_widget_add_css_class (self->install_button, "pill");
  g_signal_connect_swapped (
      self->install_button, "clicked",
      G_CALLBACK (install_cancel_cb), self);

  gtk_widget_add_css_class (self->install_button, "suggested-action");
  self->install_btn_class = g_strdup ("suggested-action");

  self->install_label = bge_wdgt_renderer_lookup_object (
      BGE_WDGT_RENDERER (self->animated_button), "lbl-install");
}

static void
group_installed_changed (BzInstallControls *self)
{
  load_sources (self);
}

GtkWidget *
bz_install_controls_new (void)
{
  return g_object_new (BZ_TYPE_INSTALL_CONTROLS, NULL);
}

gboolean
bz_install_controls_get_wide (BzInstallControls *self)
{
  g_return_val_if_fail (BZ_IS_INSTALL_CONTROLS (self), FALSE);
  return self->wide;
}

void
bz_install_controls_set_wide (BzInstallControls *self,
                              gboolean           wide)
{
  g_return_if_fail (BZ_IS_INSTALL_CONTROLS (self));

  wide = !!wide;
  if (self->wide == wide)
    return;

  self->wide = wide;
  g_object_notify_by_pspec (G_OBJECT (self), props[PROP_WIDE]);
}

BzEntryGroup *
bz_install_controls_get_entry_group (BzInstallControls *self)
{
  g_return_val_if_fail (BZ_IS_INSTALL_CONTROLS (self), NULL);
  return self->group;
}

void
bz_install_controls_set_entry_group (BzInstallControls *self,
                                     BzEntryGroup      *group)
{
  const char *title     = NULL;
  const char *developer = NULL;

  g_return_if_fail (BZ_IS_INSTALL_CONTROLS (self));
  if (self->group == group)
    return;

  if (self->group != NULL)
    g_signal_handlers_disconnect_by_func (self->group, group_installed_changed, self);
  g_clear_object (&self->group);
  if (group != NULL)
    {
      self->group = g_object_ref (group);
      /* (installed or removed here: what it is installed as, again) */
      g_signal_connect_swapped (group, "notify::removable", G_CALLBACK (group_installed_changed), self);
    }

  g_object_notify_by_pspec (G_OBJECT (self), props[PROP_ENTRY_GROUP]);

  if (group != NULL)
    {
      title     = bz_entry_group_get_title (group);
      developer = bz_entry_group_get_developer (group);
    }

  if (self->install_button != NULL)
    {
      g_autofree char *label = NULL;
      if (title != NULL && developer != NULL)
        label = g_strdup_printf (_("Install %s from %s"), title, developer);
      else if (title != NULL)
        label = g_strdup_printf (_("Install %s"), title);

      if (label != NULL)
        gtk_accessible_update_property (
            GTK_ACCESSIBLE (self->install_button),
            GTK_ACCESSIBLE_PROPERTY_LABEL,
            label,
            -1);
    }

  if (group != NULL)
    g_idle_add_full (
        G_PRIORITY_DEFAULT_IDLE,
        (GSourceFunc) idle_grab_focus,
        bz_track_weak (self), bz_weak_release);

  update_tracker (self);
  load_sources (self);
}

BzStateInfo *
bz_install_controls_get_state (BzInstallControls *self)
{
  g_return_val_if_fail (BZ_IS_INSTALL_CONTROLS (self), NULL);
  return self->state;
}

void
bz_install_controls_set_state (BzInstallControls *self,
                               BzStateInfo       *state)
{
  g_return_if_fail (BZ_IS_INSTALL_CONTROLS (self));

  if (self->all_trackers != NULL)
    {
      g_signal_handlers_disconnect_by_func (self->all_trackers, on_all_trackers_changed, self);
      g_clear_object (&self->all_trackers);
    }

  g_set_object (&self->state, state);

  if (state != NULL)
    {
      BzTransactionManager *mgr = NULL;

      mgr = bz_state_info_get_transaction_manager (state);
      if (mgr != NULL)
        g_object_get (mgr, "all-trackers", &self->all_trackers, NULL);
      if (self->all_trackers != NULL)
        g_signal_connect (self->all_trackers, "items-changed",
                          G_CALLBACK (on_all_trackers_changed), self);
    }

  g_object_notify_by_pspec (G_OBJECT (self), props[PROP_STATE]);
  update_tracker (self);
}

static void
pride_flag_changed (BzInstallControls *self,
                    const char        *key,
                    GSettings         *settings)
{
  ensure_draw_css (self);
}

static void
ensure_draw_css (BzInstallControls *self)
{
  if (self->settings != NULL)
    {
      g_autofree char *id       = NULL;
      g_autofree char *final_id = NULL;
      g_autofree char *class    = NULL;

      id = g_settings_get_string (self->settings, "global-progress-bar-theme");

      if (g_strcmp0 (id, "accent-color") != 0)
        final_id = g_strdup_printf ("%s-horizontal", id);
      else
        final_id = g_strdup (id);

      class = bz_dup_css_class_for_pride_id (final_id);

      if (self->pride_class != NULL &&
          g_strcmp0 (self->pride_class, class) == 0)
        return;

      if (self->pride_class != NULL)
        gtk_widget_remove_css_class (self->animated_button, self->pride_class);
      g_clear_pointer (&self->pride_class, g_free);
      gtk_widget_add_css_class (self->animated_button, class);
      self->pride_class = g_steal_pointer (&class);
    }
  else
    {
      if (self->pride_class != NULL)
        gtk_widget_remove_css_class (self->animated_button, self->pride_class);
      g_clear_pointer (&self->pride_class, g_free);
    }
}
