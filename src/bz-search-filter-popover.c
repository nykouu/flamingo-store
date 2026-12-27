/* bz-search-filter-popover.c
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

#include "bz-application.h"
#include "bz-category-flags.h"
#include "bz-flathub-category.h"
#include "bz-flathub-state.h"
#include "bz-repository.h"
#include "bz-search-filter-popover.h"
#include "bz-snap.h"
#include "bz-state-info.h"

struct _BzSearchFilterPopover
{
  GtkPopover parent_instance;

  BzCategoryFlags selected_categories;
  gboolean        only_verified;
  gboolean        only_free;
  gboolean        only_non_eol;
  gboolean        only_mobile;
  /* Type: 0 any, 1 apps with a window, 2 programs without one; Sources:
   * any of these (none: all) (Flamingo Store) */
  int             kind;
  BzSourceFlags   sources;
  /* Flatpak remotes other than Flathub, each its own button: their names */
  GHashTable     *remotes;
  gboolean        has_active_filters;
  gboolean        state_forced_verified;
  gboolean        state_forced_free;
  gboolean        state_forced_non_eol;

  AdwWrapBox *wrap_box;
  GtkWidget  *verified_button;
  GtkWidget  *free_button;
  GtkWidget  *non_eol_button;
  GtkWidget  *mobile_button;
  GtkWidget  *apps_button;
  GtkWidget  *cli_button;
  AdwWrapBox *sources_box;
  GtkWidget  *flathub_button;
  GPtrArray  *remote_buttons;
  GtkWidget  *aur_button;
  GtkWidget  *snap_button;
};

G_DEFINE_FINAL_TYPE (BzSearchFilterPopover, bz_search_filter_popover, GTK_TYPE_POPOVER)

enum
{
  PROP_0,
  PROP_SELECTED_CATEGORIES,
  PROP_ONLY_VERIFIED,
  PROP_ONLY_FREE,
  PROP_ONLY_NON_EOL,
  PROP_ONLY_MOBILE,
  PROP_KIND,
  PROP_SOURCES,
  PROP_REMOTES,
  PROP_HAS_ACTIVE_FILTERS,
  LAST_PROP
};
static GParamSpec *props[LAST_PROP] = { 0 };

static void update_has_active_filters (BzSearchFilterPopover *self);
static void apply_filter_button (BzSearchFilterPopover *self,
                                 guint                  prop,
                                 gboolean               value,
                                 gboolean               from_state);
static void sync_from_state (BzSearchFilterPopover *self,
                             const char            *property);
static void on_state_setting_changed (BzSearchFilterPopover *self,
                                      GParamSpec            *pspec,
                                      BzStateInfo           *state);
static void on_state_flathub_changed (BzSearchFilterPopover *self,
                                      GParamSpec            *pspec,
                                      BzStateInfo           *state);
static void on_category_button_clicked (GtkButton *button,
                                        gpointer   user_data);
static void rebuild_category_buttons (BzSearchFilterPopover *self);
static void on_filter_button_clicked (GtkButton *button,
                                      gpointer   user_data);
static void on_kind_button_clicked (GtkButton *button,
                                    gpointer   user_data);
static void on_source_button_clicked (GtkButton *button,
                                      gpointer   user_data);
static void sync_sources_shown (BzSearchFilterPopover *self);

static void
bz_search_filter_popover_dispose (GObject *object)
{
  BzSearchFilterPopover *self  = BZ_SEARCH_FILTER_POPOVER (object);
  BzStateInfo           *state = NULL;

  state = bz_state_info_get_default ();

  if (state != NULL)
    g_signal_handlers_disconnect_by_data (state, self);

  gtk_widget_dispose_template (GTK_WIDGET (object), BZ_TYPE_SEARCH_FILTER_POPOVER);
  g_clear_pointer (&self->remotes, g_hash_table_unref);
  g_clear_pointer (&self->remote_buttons, g_ptr_array_unref);

  G_OBJECT_CLASS (bz_search_filter_popover_parent_class)->dispose (object);
}

static void
bz_search_filter_popover_get_property (GObject    *object,
                                       guint       prop_id,
                                       GValue     *value,
                                       GParamSpec *pspec)
{
  BzSearchFilterPopover *self = BZ_SEARCH_FILTER_POPOVER (object);

  switch (prop_id)
    {
    case PROP_SELECTED_CATEGORIES:
      g_value_set_flags (value, self->selected_categories);
      break;
    case PROP_ONLY_VERIFIED:
      g_value_set_boolean (value, self->only_verified);
      break;
    case PROP_ONLY_FREE:
      g_value_set_boolean (value, self->only_free);
      break;
    case PROP_ONLY_NON_EOL:
      g_value_set_boolean (value, self->only_non_eol);
      break;
    case PROP_ONLY_MOBILE:
      g_value_set_boolean (value, self->only_mobile);
      break;
    case PROP_KIND:
      g_value_set_int (value, self->kind);
      break;
    case PROP_SOURCES:
      g_value_set_uint (value, self->sources);
      break;
    case PROP_REMOTES:
      g_value_set_uint (value, g_hash_table_size (self->remotes));
      break;
    case PROP_HAS_ACTIVE_FILTERS:
      g_value_set_boolean (value, self->has_active_filters);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
bz_search_filter_popover_class_init (BzSearchFilterPopoverClass *klass)
{
  GObjectClass   *object_class = NULL;
  GtkWidgetClass *widget_class = NULL;

  object_class = G_OBJECT_CLASS (klass);
  widget_class = GTK_WIDGET_CLASS (klass);

  object_class->dispose      = bz_search_filter_popover_dispose;
  object_class->get_property = bz_search_filter_popover_get_property;

  props[PROP_SELECTED_CATEGORIES] =
      g_param_spec_flags (
          "selected-categories",
          NULL, NULL,
          BZ_TYPE_CATEGORY_FLAGS,
          BZ_CATEGORY_FLAGS_NONE,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  props[PROP_ONLY_VERIFIED] =
      g_param_spec_boolean (
          "only-verified",
          NULL, NULL,
          FALSE,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  props[PROP_ONLY_FREE] =
      g_param_spec_boolean (
          "only-free",
          NULL, NULL,
          FALSE,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  props[PROP_ONLY_NON_EOL] =
      g_param_spec_boolean (
          "only-non-eol",
          NULL, NULL,
          FALSE,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  props[PROP_ONLY_MOBILE] =
      g_param_spec_boolean (
          "only-mobile",
          NULL, NULL,
          FALSE,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  props[PROP_KIND] =
      g_param_spec_int (
          "kind",
          NULL, NULL,
          0, 2, 0,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  props[PROP_SOURCES] =
      g_param_spec_uint (
          "sources",
          NULL, NULL,
          0, G_MAXUINT, 0,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  /* (how many are chosen: notified when they change) */
  props[PROP_REMOTES] =
      g_param_spec_uint (
          "remotes",
          NULL, NULL,
          0, G_MAXUINT, 0,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  props[PROP_HAS_ACTIVE_FILTERS] =
      g_param_spec_boolean (
          "has-active-filters",
          NULL, NULL,
          FALSE,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

  g_object_class_install_properties (object_class, LAST_PROP, props);

  gtk_widget_class_set_template_from_resource (widget_class, "/org/flamingo/Store/bz-search-filter-popover.ui");
  gtk_widget_class_bind_template_child (widget_class, BzSearchFilterPopover, wrap_box);
  gtk_widget_class_bind_template_child (widget_class, BzSearchFilterPopover, verified_button);
  gtk_widget_class_bind_template_child (widget_class, BzSearchFilterPopover, free_button);
  gtk_widget_class_bind_template_child (widget_class, BzSearchFilterPopover, non_eol_button);
  gtk_widget_class_bind_template_child (widget_class, BzSearchFilterPopover, mobile_button);
  gtk_widget_class_bind_template_child (widget_class, BzSearchFilterPopover, apps_button);
  gtk_widget_class_bind_template_child (widget_class, BzSearchFilterPopover, cli_button);
  gtk_widget_class_bind_template_child (widget_class, BzSearchFilterPopover, sources_box);
  gtk_widget_class_bind_template_child (widget_class, BzSearchFilterPopover, aur_button);
  gtk_widget_class_bind_template_child (widget_class, BzSearchFilterPopover, flathub_button);
  gtk_widget_class_bind_template_child (widget_class, BzSearchFilterPopover, snap_button);
  gtk_widget_class_bind_template_callback (widget_class, on_filter_button_clicked);
  gtk_widget_class_bind_template_callback (widget_class, on_kind_button_clicked);
  gtk_widget_class_bind_template_callback (widget_class, on_source_button_clicked);
}

static void
bz_search_filter_popover_init (BzSearchFilterPopover *self)
{
  BzStateInfo *state = NULL;

  gtk_widget_init_template (GTK_WIDGET (self));
  self->remotes        = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->remote_buttons = g_ptr_array_new ();

  state = bz_state_info_get_default ();
  g_signal_connect_swapped (state, "notify::show-only-verified",
                            G_CALLBACK (on_state_setting_changed), self);
  g_signal_connect_swapped (state, "notify::show-only-foss",
                            G_CALLBACK (on_state_setting_changed), self);
  g_signal_connect_swapped (state, "notify::hide-eol",
                            G_CALLBACK (on_state_setting_changed), self);
  g_signal_connect_swapped (state, "notify::flathub",
                            G_CALLBACK (on_state_flathub_changed), self);
  sync_from_state (self, NULL);

  rebuild_category_buttons (self);

  /* (the sources this system has, each time it opens: Snap Support may
   * have been turned on) */
  sync_sources_shown (self);
  g_signal_connect (self, "show", G_CALLBACK (sync_sources_shown), NULL);
}

GtkWidget *
bz_search_filter_popover_new (void)
{
  return g_object_new (BZ_TYPE_SEARCH_FILTER_POPOVER, NULL);
}

BzCategoryFlags
bz_search_filter_popover_get_selected_categories (BzSearchFilterPopover *self)
{
  g_return_val_if_fail (BZ_IS_SEARCH_FILTER_POPOVER (self), BZ_CATEGORY_FLAGS_NONE);
  return self->selected_categories;
}

gboolean
bz_search_filter_popover_get_only_verified (BzSearchFilterPopover *self)
{
  g_return_val_if_fail (BZ_IS_SEARCH_FILTER_POPOVER (self), FALSE);
  return self->only_verified;
}

gboolean
bz_search_filter_popover_get_only_free (BzSearchFilterPopover *self)
{
  g_return_val_if_fail (BZ_IS_SEARCH_FILTER_POPOVER (self), FALSE);
  return self->only_free;
}

gboolean
bz_search_filter_popover_get_only_non_eol (BzSearchFilterPopover *self)
{
  g_return_val_if_fail (BZ_IS_SEARCH_FILTER_POPOVER (self), FALSE);
  return self->only_non_eol;
}

int
bz_search_filter_popover_get_kind (BzSearchFilterPopover *self)
{
  g_return_val_if_fail (BZ_IS_SEARCH_FILTER_POPOVER (self), 0);
  return self->kind;
}

BzSourceFlags
bz_search_filter_popover_get_sources (BzSearchFilterPopover *self)
{
  g_return_val_if_fail (BZ_IS_SEARCH_FILTER_POPOVER (self), BZ_SOURCE_NONE);
  return self->sources;
}

/* The Flatpak remotes chosen (other than Flathub's), by name */
GHashTable *
bz_search_filter_popover_get_remotes (BzSearchFilterPopover *self)
{
  g_return_val_if_fail (BZ_IS_SEARCH_FILTER_POPOVER (self), NULL);
  return self->remotes;
}

gboolean
bz_search_filter_popover_get_only_mobile (BzSearchFilterPopover *self)
{
  g_return_val_if_fail (BZ_IS_SEARCH_FILTER_POPOVER (self), FALSE);
  return self->only_mobile;
}

void
bz_search_filter_popover_clear (BzSearchFilterPopover *self)
{
  GtkWidget *child = NULL;

  g_return_if_fail (BZ_IS_SEARCH_FILTER_POPOVER (self));

  if (!self->state_forced_verified)
    apply_filter_button (self, PROP_ONLY_VERIFIED, FALSE, FALSE);
  if (!self->state_forced_free)
    apply_filter_button (self, PROP_ONLY_FREE, FALSE, FALSE);
  if (!self->state_forced_non_eol)
    apply_filter_button (self, PROP_ONLY_NON_EOL, FALSE, FALSE);
  apply_filter_button (self, PROP_ONLY_MOBILE, FALSE, FALSE);

  if (self->kind != 0)
    {
      self->kind = 0;
      gtk_widget_remove_css_class (self->apps_button, "accent");
      gtk_widget_remove_css_class (self->cli_button, "accent");
      g_object_notify_by_pspec (G_OBJECT (self), props[PROP_KIND]);
    }
  if (self->sources != BZ_SOURCE_NONE)
    {
      self->sources = BZ_SOURCE_NONE;
      for (child = gtk_widget_get_first_child (GTK_WIDGET (self->sources_box));
           child != NULL;
           child = gtk_widget_get_next_sibling (child))
        gtk_widget_remove_css_class (child, "accent");
      g_object_notify_by_pspec (G_OBJECT (self), props[PROP_SOURCES]);
    }
  if (g_hash_table_size (self->remotes) > 0)
    {
      g_hash_table_remove_all (self->remotes);
      for (guint i = 0; i < self->remote_buttons->len; i++)
        gtk_widget_remove_css_class (g_ptr_array_index (self->remote_buttons, i), "accent");
      g_object_notify_by_pspec (G_OBJECT (self), props[PROP_REMOTES]);
    }

  for (child = gtk_widget_get_first_child (GTK_WIDGET (self->wrap_box));
       child != NULL;
       child = gtk_widget_get_next_sibling (child))
    gtk_widget_remove_css_class (child, "accent");

  if (self->selected_categories != BZ_CATEGORY_FLAGS_NONE)
    {
      self->selected_categories = BZ_CATEGORY_FLAGS_NONE;
      g_object_notify_by_pspec (G_OBJECT (self), props[PROP_SELECTED_CATEGORIES]);
      update_has_active_filters (self);
    }
}

static void
update_has_active_filters (BzSearchFilterPopover *self)
{
  gboolean active = FALSE;

  active = (self->only_verified && !self->state_forced_verified) ||
           (self->only_free && !self->state_forced_free) ||
           (self->only_non_eol && !self->state_forced_non_eol) ||
           self->only_mobile ||
           self->kind != 0 ||
           self->sources != BZ_SOURCE_NONE ||
           g_hash_table_size (self->remotes) > 0 ||
           self->selected_categories != BZ_CATEGORY_FLAGS_NONE;

  if (self->has_active_filters == active)
    return;

  self->has_active_filters = active;
  g_object_notify_by_pspec (G_OBJECT (self), props[PROP_HAS_ACTIVE_FILTERS]);
}

static void
apply_filter_button (BzSearchFilterPopover *self,
                     guint                  prop,
                     gboolean               value,
                     gboolean               from_state)
{
  struct
  {
    guint       prop;
    gboolean   *field;
    GtkWidget **button;
  } map[] = {
    { PROP_ONLY_VERIFIED, &self->only_verified, &self->verified_button },
    {     PROP_ONLY_FREE,     &self->only_free,     &self->free_button },
    {  PROP_ONLY_NON_EOL,  &self->only_non_eol,  &self->non_eol_button },
    {   PROP_ONLY_MOBILE,   &self->only_mobile,   &self->mobile_button },
  };

  for (guint i = 0; i < G_N_ELEMENTS (map); i++)
    {
      if (map[i].prop != prop)
        continue;

      if (*map[i].field != value)
        {
          *map[i].field = value;
          g_object_notify_by_pspec (G_OBJECT (self), props[prop]);
        }

      if (value)
        gtk_widget_add_css_class (*map[i].button, "accent");
      else
        gtk_widget_remove_css_class (*map[i].button, "accent");

      if (from_state)
        gtk_widget_set_sensitive (*map[i].button, !value);

      return;
    }
}

static void
sync_from_state (BzSearchFilterPopover *self,
                 const char            *property)
{
  BzStateInfo *state = NULL;

  state = bz_state_info_get_default ();
  if (state == NULL)
    return;

  if (property == NULL || g_strcmp0 (property, "show-only-verified") == 0)
    {
      g_object_get (state, "show-only-verified", &self->state_forced_verified, NULL);
      apply_filter_button (self, PROP_ONLY_VERIFIED, self->state_forced_verified, TRUE);
    }
  if (property == NULL || g_strcmp0 (property, "show-only-foss") == 0)
    {
      g_object_get (state, "show-only-foss", &self->state_forced_free, NULL);
      apply_filter_button (self, PROP_ONLY_FREE, self->state_forced_free, TRUE);
    }
  if (property == NULL || g_strcmp0 (property, "hide-eol") == 0)
    {
      g_object_get (state, "hide-eol", &self->state_forced_non_eol, NULL);
      apply_filter_button (self, PROP_ONLY_NON_EOL, self->state_forced_non_eol, TRUE);
    }

  update_has_active_filters (self);
}

static void
on_state_setting_changed (BzSearchFilterPopover *self,
                          GParamSpec            *pspec,
                          BzStateInfo           *state)
{
  sync_from_state (self, pspec->name);
}

static void
on_state_flathub_changed (BzSearchFilterPopover *self,
                          GParamSpec            *pspec,
                          BzStateInfo           *state)
{
  rebuild_category_buttons (self);
}

static void
on_filter_button_clicked (GtkButton *button,
                          gpointer   user_data)
{
  BzSearchFilterPopover *self = BZ_SEARCH_FILTER_POPOVER (user_data);
  const char            *name = NULL;

  name = gtk_widget_get_name (GTK_WIDGET (button));

  if (g_str_equal (name, "verified"))
    apply_filter_button (self, PROP_ONLY_VERIFIED, !self->only_verified, FALSE);
  else if (g_str_equal (name, "free"))
    apply_filter_button (self, PROP_ONLY_FREE, !self->only_free, FALSE);
  else if (g_str_equal (name, "non-eol"))
    apply_filter_button (self, PROP_ONLY_NON_EOL, !self->only_non_eol, FALSE);
  else if (g_str_equal (name, "mobile"))
    apply_filter_button (self, PROP_ONLY_MOBILE, !self->only_mobile, FALSE);

  update_has_active_filters (self);
}

/* Type: one of the two at most, clicked again to show both */
static void
on_kind_button_clicked (GtkButton *button,
                        gpointer   user_data)
{
  BzSearchFilterPopover *self = BZ_SEARCH_FILTER_POPOVER (user_data);
  int                    kind = g_str_equal (gtk_widget_get_name (GTK_WIDGET (button)), "gui") ? 1 : 2;

  self->kind = self->kind == kind ? 0 : kind;
  if (self->kind == 1)
    gtk_widget_add_css_class (self->apps_button, "accent");
  else
    gtk_widget_remove_css_class (self->apps_button, "accent");
  if (self->kind == 2)
    gtk_widget_add_css_class (self->cli_button, "accent");
  else
    gtk_widget_remove_css_class (self->cli_button, "accent");
  g_object_notify_by_pspec (G_OBJECT (self), props[PROP_KIND]);
  update_has_active_filters (self);
}

static BzSourceFlags
source_of_name (const char *name)
{
  const struct
  {
    const char   *name;
    BzSourceFlags flag;
  } map[] = {
    { "flathub", BZ_SOURCE_FLATHUB },
    { "flatpak", BZ_SOURCE_FLATPAK_OTHER },
    { "system", BZ_SOURCE_SYSTEM },
    { "aur", BZ_SOURCE_AUR },
    { "appimage", BZ_SOURCE_APPIMAGE },
    { "snap", BZ_SOURCE_SNAP },
  };

  for (guint i = 0; i < G_N_ELEMENTS (map); i++)
    if (g_strcmp0 (name, map[i].name) == 0)
      return map[i].flag;
  return BZ_SOURCE_NONE;
}

/* Sources: any number of them, a listing shown when one of its entries is
 * from one */
static void
on_source_button_clicked (GtkButton *button,
                          gpointer   user_data)
{
  BzSearchFilterPopover *self = BZ_SEARCH_FILTER_POPOVER (user_data);
  BzSourceFlags          flag = source_of_name (gtk_widget_get_name (GTK_WIDGET (button)));

  self->sources ^= flag;
  if (self->sources & flag)
    gtk_widget_add_css_class (GTK_WIDGET (button), "accent");
  else
    gtk_widget_remove_css_class (GTK_WIDGET (button), "accent");
  g_object_notify_by_pspec (G_OBJECT (self), props[PROP_SOURCES]);
  update_has_active_filters (self);
}

/* A Flatpak remote's button: chosen or not */
static void
on_remote_button_clicked (GtkButton *button,
                          gpointer   user_data)
{
  BzSearchFilterPopover *self = BZ_SEARCH_FILTER_POPOVER (user_data);
  const char            *name = g_object_get_data (G_OBJECT (button), "remote");

  if (g_hash_table_contains (self->remotes, name))
    {
      g_hash_table_remove (self->remotes, name);
      gtk_widget_remove_css_class (GTK_WIDGET (button), "accent");
    }
  else
    {
      g_hash_table_add (self->remotes, g_strdup (name));
      gtk_widget_add_css_class (GTK_WIDGET (button), "accent");
    }
  g_object_notify_by_pspec (G_OBJECT (self), props[PROP_REMOTES]);
  update_has_active_filters (self);
}

/* A button for each Flatpak remote other than Flathub's (once by name,
 * the system's and the user's alike), after Flathub's */
static void
rebuild_remote_buttons (BzSearchFilterPopover *self)
{
  BzStateInfo *state                = bz_state_info_get_default ();
  GListModel  *repos                = NULL;
  g_autoptr (GHashTable) seen       = g_hash_table_new (g_str_hash, g_str_equal);
  GtkWidget   *after                = self->flathub_button;

  for (guint i = 0; i < self->remote_buttons->len; i++)
    adw_wrap_box_remove (self->sources_box, g_ptr_array_index (self->remote_buttons, i));
  g_ptr_array_set_size (self->remote_buttons, 0);

  repos = state != NULL ? bz_state_info_get_repositories (state) : NULL;
  for (guint i = 0; repos != NULL && i < g_list_model_get_n_items (repos); i++)
    {
      g_autoptr (BzRepository) repo = g_list_model_get_item (repos, i);
      const char *name               = bz_repository_get_name (repo);
      const char *title              = bz_repository_get_title (repo);
      GtkWidget  *button             = NULL;

      if (!bz_repository_get_is_flatpak (repo) || !bz_repository_get_is_listed (repo) || name == NULL ||
          g_str_has_prefix (name, "flathub") || g_hash_table_contains (seen, name))
        continue;
      g_hash_table_add (seen, (gpointer) name);

      button = gtk_button_new_with_label (title != NULL && *title != '\0' ? title : name);
      g_object_set_data_full (G_OBJECT (button), "remote", g_strdup (name), g_free);
      gtk_widget_set_tooltip_text (button, name);
      if (g_hash_table_contains (self->remotes, name))
        gtk_widget_add_css_class (button, "accent");
      g_signal_connect (button, "clicked", G_CALLBACK (on_remote_button_clicked), self);
      adw_wrap_box_insert_child_after (self->sources_box, button, after);
      g_ptr_array_add (self->remote_buttons, button);
      after = button;
    }
}

/* The AUR is Arch's alone; the Snap Store only with Snap Support on */
static void
sync_sources_shown (BzSearchFilterPopover *self)
{
  g_autofree char *pacman = g_find_program_in_path ("pacman");

  rebuild_remote_buttons (self);

  gtk_widget_set_visible (self->aur_button, pacman != NULL || (self->sources & BZ_SOURCE_AUR));
  gtk_widget_set_visible (self->snap_button, bz_snap_wanted () || (self->sources & BZ_SOURCE_SNAP));
}

static void
on_category_button_clicked (GtkButton *button,
                            gpointer   user_data)
{
  BzSearchFilterPopover *self = BZ_SEARCH_FILTER_POPOVER (user_data);
  BzCategoryFlags        flag = BZ_CATEGORY_FLAGS_NONE;

  flag = (BzCategoryFlags) GPOINTER_TO_SIZE (
      g_object_get_data (G_OBJECT (button), "category-flag"));

  self->selected_categories ^= flag;

  if (self->selected_categories & flag)
    gtk_widget_add_css_class (GTK_WIDGET (button), "accent");
  else
    gtk_widget_remove_css_class (GTK_WIDGET (button), "accent");

  g_object_notify_by_pspec (G_OBJECT (self), props[PROP_SELECTED_CATEGORIES]);
  update_has_active_filters (self);
}

static void
rebuild_category_buttons (BzSearchFilterPopover *self)
{
  g_autoptr (BzFlathubState) flathub = NULL;
  g_autoptr (GListModel) categories  = NULL;
  BzStateInfo *state                 = NULL;
  GtkWidget   *child                 = NULL;

  while ((child = gtk_widget_get_first_child (GTK_WIDGET (self->wrap_box))) != NULL)
    adw_wrap_box_remove (self->wrap_box, child);

  state = bz_state_info_get_default ();
  if (state == NULL)
    return;

  g_object_get (state, "flathub", &flathub, NULL);
  if (flathub == NULL)
    return;

  g_object_get (flathub, "categories", &categories, NULL);
  if (categories == NULL)
    return;

  for (guint i = 0; i < g_list_model_get_n_items (categories); i++)
    {
      g_autoptr (BzFlathubCategory) category = NULL;
      const char     *name                   = NULL;
      const char     *label                  = NULL;
      const char     *icon                   = NULL;
      GtkWidget      *button                 = NULL;
      GtkWidget      *content                = NULL;
      BzCategoryFlags flag                   = BZ_CATEGORY_FLAGS_NONE;

      category = g_list_model_get_item (categories, i);

      if (!bz_flathub_category_get_is_xdg (category))
        continue;

      name  = bz_flathub_category_get_name (category);
      label = bz_flathub_category_get_short_name (category);
      icon  = bz_flathub_category_get_symbolic_icon_name (category);
      flag  = bz_category_flags_from_name (name);

      content = g_object_new (ADW_TYPE_BUTTON_CONTENT,
                              "label", label,
                              "icon-name", icon ? icon : "",
                              NULL);

      button = gtk_button_new ();
      gtk_button_set_child (GTK_BUTTON (button), content);
      gtk_accessible_update_property (GTK_ACCESSIBLE (button),
                                      GTK_ACCESSIBLE_PROPERTY_LABEL, label,
                                      -1);

      g_object_set_data (G_OBJECT (button), "category-flag",
                         GSIZE_TO_POINTER ((gsize) flag));

      if (self->selected_categories & flag)
        gtk_widget_add_css_class (button, "accent");

      g_signal_connect (button, "clicked",
                        G_CALLBACK (on_category_button_clicked), self);

      adw_wrap_box_append (self->wrap_box, button);
    }
}
