/* bz-github-install-dialog.h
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

#include <adwaita.h>

#include "bz-state-info.h"

G_BEGIN_DECLS

#define BZ_TYPE_GITHUB_INSTALL_DIALOG (bz_github_install_dialog_get_type ())
G_DECLARE_FINAL_TYPE (BzGithubInstallDialog, bz_github_install_dialog, BZ, GITHUB_INSTALL_DIALOG, AdwDialog)

AdwDialog *
bz_github_install_dialog_new (BzStateInfo *state);

/* The dialog with a file of this computer chosen (Install Local), as when
 * one is dropped on the window */
void bz_github_install_dialog_open_file (BzGithubInstallDialog *self,
                                         GFile                 *file);

/* The dialog with a repository's address written and looked up, as when one
 * is dropped on the window */
void bz_github_install_dialog_look_up (BzGithubInstallDialog *self,
                                       const char            *address);

G_END_DECLS
