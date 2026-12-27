/* bz-entry-group.h
 *
 * Copyright 2025 Adam Masciola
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

#include "bz-application-map-factory.h"
#include "bz-entry.h"
#include "bz-result.h"

G_BEGIN_DECLS

#define BZ_TYPE_ENTRY_GROUP (bz_entry_group_get_type ())
G_DECLARE_FINAL_TYPE (BzEntryGroup, bz_entry_group, BZ, ENTRY_GROUP, GObject)

BzEntryGroup *
bz_entry_group_new (BzApplicationMapFactory *factory);

BzEntryGroup *
bz_entry_group_new_for_single_entry (BzEntry *entry);

BzEntryGroup *
bz_entry_group_new_manual (const char *id,
                           const char *title,
                           const char *subtitle);

/* Only necessary if reading props from another thread, writing is always
   prohibited */
GMutexLocker *
bz_entry_group_lock (BzEntryGroup *self);

GListModel *
bz_entry_group_get_model (BzEntryGroup *self);

GListModel *
bz_entry_group_get_installed_versions (BzEntryGroup *self);

const char *
bz_entry_group_get_id (BzEntryGroup *self);

const char *
bz_entry_group_get_title (BzEntryGroup *self);

const char *
bz_entry_group_get_developer (BzEntryGroup *self);

const char *
bz_entry_group_get_description (BzEntryGroup *self);

GIcon *
bz_entry_group_get_mini_icon (BzEntryGroup *self);

gboolean
bz_entry_group_get_is_floss (BzEntryGroup *self);

const char *
bz_entry_group_get_light_accent_color (BzEntryGroup *self);

const char *
bz_entry_group_get_dark_accent_color (BzEntryGroup *self);

gboolean
bz_entry_group_get_is_flathub (BzEntryGroup *self);

gboolean
bz_entry_group_get_is_verified (BzEntryGroup *self);

gboolean
bz_entry_group_get_is_mobile_friendly (BzEntryGroup *self);

const char *
bz_entry_group_get_search_tokens (BzEntryGroup *self);

const char *
bz_entry_group_get_eol (BzEntryGroup *self);

guint64
bz_entry_group_get_installed_size (BzEntryGroup *self);

GListModel *
bz_entry_group_get_addon_group_ids (BzEntryGroup *self);

void
bz_entry_group_append_addon_group_id (BzEntryGroup *self,
                                      const char   *id);

int
bz_entry_group_get_n_addons (BzEntryGroup *self);

const char *
bz_entry_group_get_donation_url (BzEntryGroup *self);

gboolean
bz_entry_group_has_category (BzEntryGroup *self,
                             const char   *name);

BzCategoryFlags
bz_entry_group_get_categories (BzEntryGroup *self);

int
bz_entry_group_get_content_age_rating (BzEntryGroup *self);

BzResult *
bz_entry_group_dup_ui_entry (BzEntryGroup *self);

char *
bz_entry_group_dup_ui_entry_id (BzEntryGroup *self);

int
bz_entry_group_get_installable (BzEntryGroup *self);

int
bz_entry_group_get_updatable (BzEntryGroup *self);

int
bz_entry_group_get_removable (BzEntryGroup *self);

int
bz_entry_group_get_installable_and_available (BzEntryGroup *self);

int
bz_entry_group_get_updatable_and_available (BzEntryGroup *self);

int
bz_entry_group_get_removable_and_available (BzEntryGroup *self);

gboolean
bz_entry_group_is_searchable (BzEntryGroup *self);

gboolean
bz_entry_group_is_addon (BzEntryGroup *self);

guint64
bz_entry_group_get_user_data_size (BzEntryGroup *self);

guint64
bz_entry_group_get_cache_size (BzEntryGroup *self);

DexFuture *
bz_entry_group_reap_user_data (BzEntryGroup *self);

DexFuture *
bz_entry_group_reap_user_cache (BzEntryGroup *self);

void
bz_entry_group_add (BzEntryGroup *self,
                    BzEntry      *entry,
                    BzEntry      *runtime,
                    gboolean      ignore_eol);

void
bz_entry_group_connect_living (BzEntryGroup *self,
                               BzEntry      *entry);

DexFuture *
bz_entry_group_dup_all_into_store (BzEntryGroup *self);

gboolean
bz_entry_group_is_aur_only (BzEntryGroup *self);

gboolean
bz_entry_group_is_aur_only_locked (BzEntryGroup *self);

gboolean
bz_entry_group_is_snap_only_locked (BzEntryGroup *self);

/* Where a listing's entries come from, for the search's Sources filter
 * (Flamingo Store) */
typedef enum
{
  BZ_SOURCE_NONE          = 0,
  BZ_SOURCE_FLATHUB       = 1 << 0,
  BZ_SOURCE_FLATPAK_OTHER = 1 << 1,
  BZ_SOURCE_SYSTEM        = 1 << 2,
  BZ_SOURCE_AUR           = 1 << 3,
  BZ_SOURCE_APPIMAGE      = 1 << 4,
  BZ_SOURCE_SNAP          = 1 << 5,
} BzSourceFlags;

BzSourceFlags
bz_entry_group_get_sources (BzEntryGroup *self);

gboolean
bz_entry_group_is_graphical (BzEntryGroup *self);

gboolean
bz_entry_group_has_flatpak_remote (BzEntryGroup *self,
                                   GHashTable   *remotes);

/* whether an AUR package's project gave a name, icon or metainfo */
gboolean
bz_entry_group_get_has_metadata (BzEntryGroup *self);

/* Whether one of its sources has a thumbnail (a screenshot): search shows
 * those first (Flamingo Store) */
gboolean
bz_entry_group_get_has_thumbnail (BzEntryGroup *self);

void
bz_entry_group_set_has_thumbnail (BzEntryGroup *self,
                                  gboolean      has_thumbnail);

void
bz_entry_group_set_has_metadata (BzEntryGroup *self,
                                 gboolean      has_metadata);

void
bz_entry_group_set_title (BzEntryGroup *self,
                          const char   *title);

void
bz_entry_group_serialize (BzEntryGroup    *self,
                          GVariantBuilder *builder);

gboolean
bz_entry_group_deserialize (BzEntryGroup *self,
                            GVariant     *import);

gboolean
bz_entry_group_reconcile_with_installed_set (BzEntryGroup *self,
                                             GHashTable   *installed_set);

G_END_DECLS
