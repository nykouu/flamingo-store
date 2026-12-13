/* bz-upstream-metainfo.h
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

#include "bz-entry-cache-manager.h"
#include "bz-entry-group.h"
#include "bz-pacman-entry.h"

G_BEGIN_DECLS

/* For a package of no app the catalogues know: looks for the AppStream
 * metainfo its project keeps in its GitHub repository and, when there is
 * one, fills @entry from it (name, summary, description, screenshots,
 * releases…). Once per entry; in the background; does nothing for other
 * packages. */
/* @group (may be NULL) takes the project's name; @cache (may be NULL)
 * keeps what was found with the entry */
void
bz_upstream_metainfo_fill (BzPacmanEntry       *entry,
                           BzEntryGroup        *group,
                           BzEntryCacheManager *cache);

G_END_DECLS

/* End of bz-upstream-metainfo.h */
