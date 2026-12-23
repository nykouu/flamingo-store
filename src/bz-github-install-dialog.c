/* bz-github-install-dialog.c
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
 * Install: from a repository (a GitHub repository's address, its newest
 * release's files that run here by kind, one picked and installed by
 * bz-github-apps.c, then followed for updates; a repository already
 * followed shows what is installed, and its prerelease switch), or from a
 * file of this computer (Install Local: chosen, or dropped on the window;
 * installed as a release's file would be, never updated).
 */

#include "config.h"

#include <glib/gi18n.h>
#include <string.h>

#include "bz-github-apps.h"
#include "bz-github-install-dialog.h"
#include "bz-pacman-instance.h"
#include "bz-transaction-manager.h"
#include "bz-transaction.h"

struct _BzGithubInstallDialog
{
  AdwDialog parent_instance;

  BzStateInfo  *state;
  GCancellable *cancellable;

  AdwNavigationView *nav;
  AdwEntryRow       *address;
  AdwSwitchRow      *prerelease;
  GtkButton         *look_up;
  GtkLabel          *problem;
  AdwSpinner        *spinner;
  GtkLabel          *local_problem;

  AdwNavigationPage   *pick_page;
  AdwToolbarView      *pick_view;
  AdwNavigationPage   *wine_page; /* a Windows program's: a program or a game */
  AdwPreferencesGroup *wine_where;
  AdwPreferencesPage  *pick;
  GtkButton           *install;
  GtkCheckButton      *first_check;
  BzGithubRelease     *release;
  BzGithubAsset       *chosen;
  gboolean             pre_asked;
};

G_DEFINE_FINAL_TYPE (BzGithubInstallDialog, bz_github_install_dialog, ADW_TYPE_DIALOG)

/* (the kinds in the order offered: the self-contained first) */
static const BzGithubKind kind_order[] = {
  BZ_GITHUB_KIND_APPIMAGE,
  BZ_GITHUB_KIND_FLATPAK,
  BZ_GITHUB_KIND_NATIVE,
  BZ_GITHUB_KIND_ARCHIVE,
  BZ_GITHUB_KIND_BOX,
  BZ_GITHUB_KIND_WINDOWS,
};

static const char *
kind_description (BzGithubKind kind)
{
  switch (kind)
    {
    case BZ_GITHUB_KIND_APPIMAGE:
      return _ ("One file in your Applications folder, with a menu entry");
    case BZ_GITHUB_KIND_FLATPAK:
      return _ ("Installed for you as a Flatpak app");
    case BZ_GITHUB_KIND_NATIVE:
      return _ ("Installed with your system’s other packages: asks for your password");
    case BZ_GITHUB_KIND_ARCHIVE:
      return _ ("Unpacked into a folder in your Applications folder, with a menu entry");
    case BZ_GITHUB_KIND_BOX:
      return _ ("Another system’s package, installed in a Distrobox container of that system, with a menu entry; "
                "the container is made the first time, which takes a few minutes");
    case BZ_GITHUB_KIND_WINDOWS:
      {
        const char *wine = bz_github_wine_runtime ();

        if (wine == NULL)
          return _ ("Needs Bottles or Wine: install one of them first");
        if (g_strcmp0 (wine, "wine") == 0)
          return _ ("Runs with Wine in a container of its own, with a menu entry");
        return _ ("Runs in a bottle of its own in Bottles, with a menu entry");
      }
    case BZ_GITHUB_KIND_NONE:
    default:
      return NULL;
    }
}

static void
bz_github_install_dialog_dispose (GObject *object)
{
  BzGithubInstallDialog *self = BZ_GITHUB_INSTALL_DIALOG (object);

  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
  g_clear_object (&self->state);
  g_clear_pointer (&self->release, bz_github_release_free);
  g_clear_object (&self->pick_page);
  g_clear_object (&self->wine_page);
  G_OBJECT_CLASS (bz_github_install_dialog_parent_class)->dispose (object);
}

static void
bz_github_install_dialog_class_init (BzGithubInstallDialogClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = bz_github_install_dialog_dispose;
}

/* ------------------------------------------------------------------ */
/* looking the repository up */

typedef struct
{
  char    *owner;
  char    *repo;
  gboolean prerelease;
} LookUp;

static void
look_up_free (LookUp *l)
{
  g_free (l->owner);
  g_free (l->repo);
  g_free (l);
}

static void
look_up_thread (GTask        *task,
                gpointer      source,
                gpointer      task_data,
                GCancellable *cancellable)
{
  LookUp *l                       = task_data;
  g_autoptr (SoupSession) session = soup_session_new ();
  g_autoptr (GError) local_error  = NULL;
  BzGithubRelease *release        = NULL;

  soup_session_set_user_agent (session, "Flamingo-Store");
  release = bz_github_fetch (session, l->owner, l->repo, l->prerelease,
                             bz_pacman_instance_native_format (), cancellable, &local_error);
  if (release == NULL)
    g_task_return_error (task, g_steal_pointer (&local_error));
  else
    g_task_return_pointer (task, release, (GDestroyNotify) bz_github_release_free);
}

static void
set_busy (BzGithubInstallDialog *self,
          gboolean               busy)
{
  gtk_widget_set_visible (GTK_WIDGET (self->spinner), busy);
  gtk_widget_set_sensitive (GTK_WIDGET (self->look_up), !busy);
  gtk_widget_set_sensitive (GTK_WIDGET (self->address), !busy);
}

static void
show_problem (BzGithubInstallDialog *self,
              const char            *text)
{
  gtk_label_set_text (self->problem, text != NULL ? text : "");
  gtk_widget_set_visible (GTK_WIDGET (self->problem), text != NULL);
}

static void
chosen_toggled (GtkCheckButton        *check,
                BzGithubInstallDialog *self)
{
  if (gtk_check_button_get_active (check))
    self->chosen = g_object_get_data (G_OBJECT (check), "asset");
  gtk_widget_set_sensitive (GTK_WIDGET (self->install), self->chosen != NULL);
}

static void
follow_prereleases (AdwSwitchRow          *row,
                    GParamSpec            *pspec,
                    BzGithubInstallDialog *self)
{
  BzGithubApp *app = g_object_get_data (G_OBJECT (row), "app");

  if (app == NULL)
    return;
  app->prerelease = adw_switch_row_get_active (row);
  bz_github_apps_put (app, NULL);
}

/* The release's files, by kind: one to pick */
static void
fill_pick (BzGithubInstallDialog *self)
{
  g_autofree char *key        = g_strdup_printf ("%s/%s", self->release->owner, self->release->repo);
  g_autoptr (BzGithubApp) was = bz_github_apps_find (key);
  AdwPreferencesGroup *head   = NULL;
  g_autofree char *about      = NULL;

  /* (a new page each time: the old one's rows go with it) */
  self->pick        = ADW_PREFERENCES_PAGE (adw_preferences_page_new ());
  self->first_check = NULL;
  self->chosen      = NULL;
  adw_navigation_page_set_title (self->pick_page, self->release->repo);

  head  = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  about = self->release->prerelease
              ? g_strdup_printf (_ ("%s, a prerelease"), self->release->name)
              : g_strdup (self->release->name);
  adw_preferences_group_set_title (head, about);
  if (self->release->description != NULL)
    adw_preferences_group_set_description (head, self->release->description);
  adw_preferences_page_add (self->pick, head);

  /* (followed already: what is installed, and whether it follows
   * prereleases; a local file's follows nothing) */
  if (was != NULL && !bz_github_app_is_local (was))
    {
      AdwActionRow    *row      = ADW_ACTION_ROW (adw_action_row_new ());
      AdwSwitchRow    *pre      = ADW_SWITCH_ROW (adw_switch_row_new ());
      g_autofree char *subtitle = g_strdup_printf (_ ("%s, %s"), bz_github_kind_label (was->kind),
                                                   was->tag != NULL ? was->tag : _ ("unknown version"));

      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), _ ("Installed"));
      adw_action_row_set_subtitle (row, subtitle);
      adw_preferences_group_add (head, GTK_WIDGET (row));
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (pre), _ ("Follow Prereleases"));
      adw_action_row_set_subtitle (ADW_ACTION_ROW (pre), _ ("Updates to betas and release candidates too"));
      adw_switch_row_set_active (pre, was->prerelease);
      g_object_set_data_full (G_OBJECT (pre), "app", bz_github_app_copy (was), (GDestroyNotify) bz_github_app_free);
      g_signal_connect (pre, "notify::active", G_CALLBACK (follow_prereleases), self);
      adw_preferences_group_add (head, GTK_WIDGET (pre));
    }

  for (guint k = 0; k < G_N_ELEMENTS (kind_order); k++)
    {
      AdwPreferencesGroup *group = NULL;

      for (guint i = 0; i < self->release->assets->len; i++)
        {
          BzGithubAsset  *asset = g_ptr_array_index (self->release->assets, i);
          AdwActionRow   *row   = NULL;
          GtkWidget      *check = NULL;
          g_autofree char *size = NULL;

          if (asset->kind != kind_order[k])
            continue;
          if (group == NULL)
            {
              group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
              adw_preferences_group_set_title (group, bz_github_kind_label (asset->kind));
              adw_preferences_group_set_description (group, kind_description (asset->kind));
              adw_preferences_page_add (self->pick, group);
            }
          row   = ADW_ACTION_ROW (adw_action_row_new ());
          check = gtk_check_button_new ();
          /* (nothing here runs Windows programs: not to be picked) */
          if (asset->kind == BZ_GITHUB_KIND_WINDOWS && bz_github_wine_runtime () == NULL)
            gtk_widget_set_sensitive (GTK_WIDGET (row), FALSE);
          gtk_widget_set_valign (check, GTK_ALIGN_CENTER);
          /* (one that can't be picked stays out of the group) */
          if (!gtk_widget_get_sensitive (GTK_WIDGET (row)))
            ;
          else if (self->first_check == NULL)
            self->first_check = GTK_CHECK_BUTTON (check);
          else
            gtk_check_button_set_group (GTK_CHECK_BUTTON (check), self->first_check);
          g_object_set_data (G_OBJECT (check), "asset", asset);
          g_signal_connect (check, "toggled", G_CALLBACK (chosen_toggled), self);
          adw_action_row_add_prefix (row, check);
          adw_action_row_set_activatable_widget (row, check);
          adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), asset->name);
          adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
          if (asset->size > 0)
            {
              size = g_format_size (asset->size);
              adw_action_row_set_subtitle (row, size);
            }
          adw_preferences_group_add (group, GTK_WIDGET (row));
        }
    }

  /* (a repository followed already: nothing to pick, the switch is what it
   * is for; a local file installed before: installed again in its place) */
  {
    gboolean followed = was != NULL && !bz_github_app_is_local (was);

    gtk_button_set_label (self->install, followed ? _ ("Installed") : was != NULL ? _ ("Reinstall") : _ ("Install"));
    gtk_widget_set_sensitive (GTK_WIDGET (self->install), FALSE);
    if (!followed && self->first_check != NULL)
      gtk_check_button_set_active (self->first_check, TRUE);
  }
  adw_toolbar_view_set_content (self->pick_view, GTK_WIDGET (self->pick));
}

static void install_clicked (GtkButton             *button,
                             BzGithubInstallDialog *self);

static void
looked_up (GObject      *source,
           GAsyncResult *result,
           gpointer      user_data)
{
  BzGithubInstallDialog *self    = user_data;
  g_autoptr (GError) local_error = NULL;
  BzGithubRelease *release       = g_task_propagate_pointer (G_TASK (result), &local_error);

  if (g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
      g_object_unref (self);
      return;
    }
  set_busy (self, FALSE);
  if (release == NULL)
    {
      show_problem (self, local_error->message);
      g_object_unref (self);
      return;
    }
  g_clear_pointer (&self->release, bz_github_release_free);
  self->release   = release;
  self->pre_asked = adw_switch_row_get_active (self->prerelease);
  fill_pick (self);
  adw_navigation_view_push (self->nav, self->pick_page);
  g_object_unref (self);
}

static void
look_up (BzGithubInstallDialog *self)
{
  g_autoptr (GTask) task = NULL;
  LookUp *l              = g_new0 (LookUp, 1);

  show_problem (self, NULL);
  if (!bz_github_parse_repo (gtk_editable_get_text (GTK_EDITABLE (self->address)), &l->owner, &l->repo))
    {
      look_up_free (l);
      show_problem (self, _ ("That is not a GitHub repository’s address: it looks like github.com/owner/name"));
      return;
    }
  l->prerelease = adw_switch_row_get_active (self->prerelease);
  set_busy (self, TRUE);
  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
  self->cancellable = g_cancellable_new ();
  task              = g_task_new (NULL, self->cancellable, looked_up, g_object_ref (self));
  g_task_set_task_data (task, l, (GDestroyNotify) look_up_free);
  g_task_run_in_thread (task, look_up_thread);
}

static void
look_up_clicked (GtkButton             *button,
                 BzGithubInstallDialog *self)
{
  look_up (self);
}

static void
address_activated (AdwEntryRow           *row,
                   BzGithubInstallDialog *self)
{
  look_up (self);
}

/* ------------------------------------------------------------------ */
/* a file of this computer */

static void
open_local (BzGithubInstallDialog *self,
            GFile                 *file)
{
  g_autofree char *path          = g_file_get_path (file);
  g_autoptr (GError) local_error = NULL;
  BzGithubRelease *release       = NULL;

  gtk_widget_set_visible (GTK_WIDGET (self->local_problem), FALSE);
  if (path == NULL)
    {
      gtk_label_set_text (self->local_problem, _ ("That file is not on this computer"));
      gtk_widget_set_visible (GTK_WIDGET (self->local_problem), TRUE);
      return;
    }
  release = bz_github_local_release (path, bz_pacman_instance_native_format (), &local_error);
  if (release == NULL)
    {
      gtk_label_set_text (self->local_problem, local_error->message);
      gtk_widget_set_visible (GTK_WIDGET (self->local_problem), TRUE);
      return;
    }
  g_clear_pointer (&self->release, bz_github_release_free);
  self->release   = release;
  self->pre_asked = FALSE;
  fill_pick (self);
  /* (one file: it is the one picked) */
  if (self->first_check != NULL)
    gtk_check_button_set_active (self->first_check, TRUE);
  adw_navigation_view_pop_to_page (self->nav, adw_navigation_view_find_page (self->nav, "ask"));
  adw_navigation_view_push (self->nav, self->pick_page);
}

static void
file_chosen (GObject      *source,
             GAsyncResult *result,
             gpointer      user_data)
{
  BzGithubInstallDialog *self = user_data;
  g_autoptr (GFile) file      = gtk_file_dialog_open_finish (GTK_FILE_DIALOG (source), result, NULL);

  if (file != NULL)
    open_local (self, file);
  g_object_unref (self);
}

static void
choose_file_clicked (GtkButton             *button,
                     BzGithubInstallDialog *self)
{
  /* (what Install Local takes: what a release's file may be) */
  static const char *patterns[] = { "*.AppImage", "*.appimage", "*.pkg.tar.zst", "*.pkg.tar.xz", "*.deb", "*.rpm",
                                    "*.tar.gz", "*.tgz", "*.tar.xz", "*.txz", "*.tar.bz2", "*.tar.zst", "*.zip",
                                    "*.7z", "*.exe", "*.msi", NULL };
  g_autoptr (GtkFileDialog) dialog = gtk_file_dialog_new ();
  g_autoptr (GtkFileFilter) apps   = gtk_file_filter_new ();
  g_autoptr (GtkFileFilter) all    = gtk_file_filter_new ();
  g_autoptr (GListStore) filters   = g_list_store_new (GTK_TYPE_FILE_FILTER);

  gtk_file_filter_set_name (apps, _ ("Apps and Packages"));
  for (guint i = 0; patterns[i] != NULL; i++)
    gtk_file_filter_add_pattern (apps, patterns[i]);
  gtk_file_filter_set_name (all, _ ("All Files"));
  gtk_file_filter_add_pattern (all, "*");
  g_list_store_append (filters, apps);
  g_list_store_append (filters, all);
  gtk_file_dialog_set_title (dialog, _ ("Choose a File to Install"));
  gtk_file_dialog_set_filters (dialog, G_LIST_MODEL (filters));
  gtk_file_dialog_set_default_filter (dialog, apps);
  gtk_file_dialog_open (dialog, GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self))), NULL, file_chosen, g_object_ref (self));
}

void
bz_github_install_dialog_open_file (BzGithubInstallDialog *self,
                                    GFile                 *file)
{
  g_return_if_fail (BZ_IS_GITHUB_INSTALL_DIALOG (self));
  open_local (self, file);
}

void
bz_github_install_dialog_look_up (BzGithubInstallDialog *self,
                                  const char            *address)
{
  g_return_if_fail (BZ_IS_GITHUB_INSTALL_DIALOG (self));
  gtk_editable_set_text (GTK_EDITABLE (self->address), address);
  look_up (self);
}

/* ------------------------------------------------------------------ */
/* installing */

static void
start_install (BzGithubInstallDialog *self,
               gboolean               game)
{
  g_autoptr (BzEntry) entry             = NULL;
  g_autoptr (BzTransaction) transaction = NULL;
  BzTransactionManager *manager         = NULL;

  if (self->release == NULL || self->chosen == NULL || self->state == NULL)
    return;
  entry = bz_pacman_instance_github_entry_new (self->release, self->chosen, self->pre_asked, game);
  if (entry == NULL)
    return;
  transaction = bz_transaction_new_full (&entry, 1, NULL, 0, NULL, 0);
  manager     = bz_state_info_get_transaction_manager (self->state);
  if (manager != NULL)
    dex_future_disown (bz_transaction_manager_add (manager, transaction));
  adw_dialog_close (ADW_DIALOG (self));
}

/* A Windows program: asked first whether it is a program or a game (its
 * container is set up for either), on a page of its own */
static void
install_clicked (GtkButton             *button,
                 BzGithubInstallDialog *self)
{
  if (self->chosen != NULL && self->chosen->kind == BZ_GITHUB_KIND_WINDOWS)
    {
      const char *wine = bz_github_wine_runtime ();

      adw_preferences_group_set_description (
          self->wine_where,
          g_strcmp0 (wine, "wine") == 0
              ? _ ("It gets a Wine container of its own, in Flamingo Store’s folder, and a menu entry. "
                   "If it has an installer, go through it as on Windows: Flamingo Store waits for it to finish")
              : _ ("It gets a bottle of its own in Bottles, and a menu entry. "
                   "If it has an installer, go through it as on Windows: Flamingo Store waits for it to finish"));
      adw_navigation_view_push (self->nav, self->wine_page);
      return;
    }
  start_install (self, FALSE);
}

static void
program_chosen (AdwActionRow          *row,
                BzGithubInstallDialog *self)
{
  start_install (self, FALSE);
}

static void
game_chosen (AdwActionRow          *row,
             BzGithubInstallDialog *self)
{
  start_install (self, TRUE);
}

/* The page that asks: two rows, each installs */
static AdwNavigationPage *
make_wine_page (BzGithubInstallDialog *self)
{
  GtkWidget           *view   = adw_toolbar_view_new ();
  AdwPreferencesPage  *page   = ADW_PREFERENCES_PAGE (adw_preferences_page_new ());
  AdwPreferencesGroup *group  = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  const struct
  {
    const char *title;
    const char *subtitle;
    const char *icon;
    GCallback   chosen;
  } rows[] = {
    { N_ ("Program"), N_ ("An app or a tool"), "applications-utilities-symbolic", G_CALLBACK (program_chosen) },
    { N_ ("Game"), N_ ("Set up for games: DirectX through Vulkan (DXVK and VKD3D), and GameMode where it is"),
      "input-gaming-symbolic", G_CALLBACK (game_chosen) },
  };

  adw_preferences_group_set_title (group, _ ("Is It a Program or a Game?"));
  for (guint i = 0; i < G_N_ELEMENTS (rows); i++)
    {
      AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());

      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), _ (rows[i].title));
      adw_action_row_set_subtitle (row, _ (rows[i].subtitle));
      adw_action_row_add_prefix (row, gtk_image_new_from_icon_name (rows[i].icon));
      adw_action_row_add_suffix (row, gtk_image_new_from_icon_name ("go-next-symbolic"));
      gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
      g_signal_connect (row, "activated", rows[i].chosen, self);
      adw_preferences_group_add (group, GTK_WIDGET (row));
    }
  adw_preferences_page_add (page, group);
  self->wine_where = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_page_add (page, self->wine_where);

  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (view), adw_header_bar_new ());
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (view), GTK_WIDGET (page));
  return g_object_ref_sink (adw_navigation_page_new (view, _ ("Windows Application")));
}

/* What is dropped on the dialog itself: a file opens as Install Local's,
 * a repository's address is looked up. (The window's own drop target did
 * not hear what was dropped on an open dialog: the owner's report,
 * 2026-12-23.) In the capture phase, before the address row's text field
 * takes a dropped file's address as text. */
static gboolean
dialog_drop_cb (GtkDropTarget         *target,
                const GValue          *value,
                double                 x,
                double                 y,
                BzGithubInstallDialog *self)
{
  g_autoptr (GFile) file = NULL;

  if (G_VALUE_HOLDS (value, GDK_TYPE_FILE_LIST))
    {
      GSList *files = gdk_file_list_get_files (g_value_get_boxed (value));

      if (files != NULL)
        file = g_object_ref (G_FILE (files->data));
      g_slist_free (files);
    }
  else if (G_VALUE_HOLDS (value, G_TYPE_FILE))
    file = g_object_ref (G_FILE (g_value_get_object (value)));
  else if (G_VALUE_HOLDS_STRING (value))
    {
      g_autofree char *text  = g_strstrip (g_strdup (g_value_get_string (value)));
      g_autofree char *owner = NULL;
      g_autofree char *repo  = NULL;
      char            *nl    = strchr (text, '\n');

      if (nl != NULL)
        *nl = '\0';
      g_strstrip (text);
      if (g_str_has_prefix (text, "file://"))
        file = g_file_new_for_uri (text);
      else if (bz_github_parse_repo (text, &owner, &repo))
        {
          g_autofree char *address = g_strdup_printf ("github.com/%s/%s", owner, repo);

          bz_github_install_dialog_look_up (self, address);
          return TRUE;
        }
    }
  g_debug ("a drop on the Install dialog: %s", file != NULL ? "a file" : "nothing it takes");
  if (file == NULL)
    return FALSE;
  open_local (self, file);
  return TRUE;
}

/* ------------------------------------------------------------------ */

static void
bz_github_install_dialog_init (BzGithubInstallDialog *self)
{
  GtkWidget           *ask_view = adw_toolbar_view_new ();
  GtkWidget           *pick_view = adw_toolbar_view_new ();
  AdwNavigationPage   *ask_page = NULL;
  AdwPreferencesPage  *page     = ADW_PREFERENCES_PAGE (adw_preferences_page_new ());
  AdwPreferencesGroup *group    = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  AdwPreferencesGroup *actions  = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  GtkWidget           *box      = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);

  self->cancellable = g_cancellable_new ();
  {
    GtkDropTarget *drop = gtk_drop_target_new (G_TYPE_INVALID, GDK_ACTION_COPY);

    gtk_drop_target_set_gtypes (drop, (GType[]) { GDK_TYPE_FILE_LIST, G_TYPE_FILE, G_TYPE_STRING }, 3);
    gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (drop), GTK_PHASE_CAPTURE);
    g_signal_connect (drop, "drop", G_CALLBACK (dialog_drop_cb), self);
    gtk_widget_add_controller (GTK_WIDGET (self), GTK_EVENT_CONTROLLER (drop));
  }
  adw_dialog_set_title (ADW_DIALOG (self), _ ("Install"));
  adw_dialog_set_content_width (ADW_DIALOG (self), 520);
  adw_dialog_set_content_height (ADW_DIALOG (self), 600);

  adw_preferences_group_set_title (group, _ ("Install from Repository"));
  adw_preferences_group_set_description (group,
                                         _ ("An app from a GitHub repository’s releases, kept up to date from them"));
  self->address = ADW_ENTRY_ROW (adw_entry_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->address), _ ("Repository"));
  adw_entry_row_set_show_apply_button (self->address, FALSE);
  gtk_editable_set_text (GTK_EDITABLE (self->address), "");
  g_signal_connect (self->address, "entry-activated", G_CALLBACK (address_activated), self);
  adw_preferences_group_add (group, GTK_WIDGET (self->address));
  self->prerelease = ADW_SWITCH_ROW (adw_switch_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->prerelease), _ ("Follow Prereleases"));
  adw_action_row_set_subtitle (ADW_ACTION_ROW (self->prerelease), _ ("Updates to betas and release candidates too"));
  adw_preferences_group_add (group, GTK_WIDGET (self->prerelease));
  adw_preferences_page_add (page, group);

  self->look_up = GTK_BUTTON (gtk_button_new_with_label (_ ("Look Up")));
  gtk_widget_add_css_class (GTK_WIDGET (self->look_up), "pill");
  gtk_widget_add_css_class (GTK_WIDGET (self->look_up), "suggested-action");
  gtk_widget_set_halign (GTK_WIDGET (self->look_up), GTK_ALIGN_CENTER);
  g_signal_connect (self->look_up, "clicked", G_CALLBACK (look_up_clicked), self);
  self->spinner = ADW_SPINNER (adw_spinner_new ());
  gtk_widget_set_visible (GTK_WIDGET (self->spinner), FALSE);
  self->problem = GTK_LABEL (gtk_label_new (NULL));
  gtk_label_set_wrap (self->problem, TRUE);
  gtk_label_set_justify (self->problem, GTK_JUSTIFY_CENTER);
  gtk_widget_add_css_class (GTK_WIDGET (self->problem), "error");
  gtk_widget_set_visible (GTK_WIDGET (self->problem), FALSE);
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (self->look_up));
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (self->spinner));
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (self->problem));
  adw_preferences_group_add (actions, box);
  adw_preferences_page_add (page, actions);

  /* Install Local: a file of this computer (or one dropped on the window) */
  {
    AdwPreferencesGroup *local  = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
    GtkWidget           *lbox   = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
    GtkWidget           *choose = gtk_button_new ();
    GtkWidget           *inner  = adw_button_content_new ();

    adw_preferences_group_set_title (local, _ ("Install Local"));
    adw_preferences_group_set_description (local,
                                           _ ("An AppImage, a package, an archive or a Windows program on this computer. "
                                              "You can also drop one on the window"));
    adw_button_content_set_icon_name (ADW_BUTTON_CONTENT (inner), "document-send-symbolic");
    adw_button_content_set_label (ADW_BUTTON_CONTENT (inner), _ ("Choose File…"));
    gtk_button_set_child (GTK_BUTTON (choose), inner);
    gtk_widget_add_css_class (choose, "pill");
    gtk_widget_set_halign (choose, GTK_ALIGN_CENTER);
    g_signal_connect (choose, "clicked", G_CALLBACK (choose_file_clicked), self);
    self->local_problem = GTK_LABEL (gtk_label_new (NULL));
    gtk_label_set_wrap (self->local_problem, TRUE);
    gtk_label_set_justify (self->local_problem, GTK_JUSTIFY_CENTER);
    gtk_widget_add_css_class (GTK_WIDGET (self->local_problem), "error");
    gtk_widget_set_visible (GTK_WIDGET (self->local_problem), FALSE);
    gtk_box_append (GTK_BOX (lbox), choose);
    gtk_box_append (GTK_BOX (lbox), GTK_WIDGET (self->local_problem));
    adw_preferences_group_add (local, lbox);
    adw_preferences_page_add (page, local);
  }

  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (ask_view), adw_header_bar_new ());
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (ask_view), GTK_WIDGET (page));
  ask_page = adw_navigation_page_new_with_tag (ask_view, _ ("Install"), "ask");

  /* (its content set when filled) */
  self->pick_view = ADW_TOOLBAR_VIEW (pick_view);
  adw_toolbar_view_add_top_bar (self->pick_view, adw_header_bar_new ());
  {
    GtkWidget *bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);

    self->install = GTK_BUTTON (gtk_button_new_with_label (_ ("Install")));
    gtk_widget_add_css_class (GTK_WIDGET (self->install), "pill");
    gtk_widget_add_css_class (GTK_WIDGET (self->install), "suggested-action");
    gtk_widget_set_hexpand (GTK_WIDGET (self->install), TRUE);
    gtk_widget_set_halign (GTK_WIDGET (self->install), GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top (bar, 12);
    gtk_widget_set_margin_bottom (bar, 12);
    g_signal_connect (self->install, "clicked", G_CALLBACK (install_clicked), self);
    gtk_box_append (GTK_BOX (bar), GTK_WIDGET (self->install));
    adw_toolbar_view_add_bottom_bar (self->pick_view, bar);
  }
  self->pick_page = adw_navigation_page_new (pick_view, "");
  g_object_ref_sink (self->pick_page);
  self->wine_page = make_wine_page (self);

  self->nav = ADW_NAVIGATION_VIEW (adw_navigation_view_new ());
  adw_navigation_view_add (self->nav, ask_page);
  adw_dialog_set_child (ADW_DIALOG (self), GTK_WIDGET (self->nav));
  adw_dialog_set_focus (ADW_DIALOG (self), GTK_WIDGET (self->address));
}

AdwDialog *
bz_github_install_dialog_new (BzStateInfo *state)
{
  BzGithubInstallDialog *self = g_object_new (BZ_TYPE_GITHUB_INSTALL_DIALOG, NULL);

  g_set_object (&self->state, state);
  return ADW_DIALOG (self);
}
