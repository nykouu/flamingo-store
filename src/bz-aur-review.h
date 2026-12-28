/* bz-aur-review.h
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

#include <gtk/gtk.h>
#include <libdex.h>

#include "bz-pacman-entry.h"

G_BEGIN_DECLS

/* Downloads @entry's build files from the AUR and shows them, with what
 * they need, for the user to read before building. Resolves to TRUE when
 * the user chose to build it: the backend then builds the files shown,
 * which bz_aur_review_take() hands over. */
DexFuture *
bz_aur_review_show (GtkWidget     *parent,
                    BzPacmanEntry *entry);

/* The build files reviewed for @unique_id, taken once: the folder holding
 * the PKGBUILD, the repositories' packages to install first (NULL when
 * none), the installed packages it replaces (NULL when none), the
 * folders of the AUR packages it needs, in the order they are built, with
 * the SHA-256 of each one's PKGBUILD shown (NULL when none), and the
 * SHA-256 of the PKGBUILD shown. FALSE when it was not
 * reviewed. */
DexFuture *
bz_aur_review_accept_unseen (BzPacmanEntry *entry);

gboolean
bz_aur_review_take (const char *unique_id,
                    char      **out_dir,
                    char     ***out_repo_deps,
                    char     ***out_replaces,
                    char     ***out_aur_dirs,
                    char     ***out_aur_shas,
                    char      **out_pkgbuild_sha256);

G_END_DECLS

/* End of bz-aur-review.h */
