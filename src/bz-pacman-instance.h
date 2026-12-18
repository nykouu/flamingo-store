/* bz-pacman-instance.h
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

#include "bz-backend.h"

G_BEGIN_DECLS

#define BZ_TYPE_PACMAN_INSTANCE (bz_pacman_instance_get_type ())
G_DECLARE_FINAL_TYPE (BzPacmanInstance, bz_pacman_instance, BZ, PACMAN_INSTANCE, GObject)

gboolean
bz_pacman_instance_is_available (void);

/* Whether the system's packages are pacman's, so there is the AUR */
gboolean
bz_pacman_instance_has_aur (void);

BzPacmanInstance *
bz_pacman_instance_new (void);

void
bz_pacman_instance_add_notification_channel (BzPacmanInstance *self,
                                             DexChannel       *channel);

DexFuture *
bz_pacman_instance_search_aur (BzPacmanInstance  *self,
                               const char *const *terms);

/* The AUR's packages that are no app with a window, by name (a set the
 * caller unrefs), or NULL before the AUR's list is fetched */
GHashTable *
bz_pacman_aur_dup_non_apps (void);

G_END_DECLS

/* End of bz-pacman-instance.h */
