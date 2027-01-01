/* bz-multi-backend.h
 *
 * Copyright 2026 nykouu
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include "bz-backend.h"
#include "bz-flatpak-instance.h"

G_BEGIN_DECLS

#define BZ_TYPE_MULTI_BACKEND (bz_multi_backend_get_type ())
G_DECLARE_FINAL_TYPE (BzMultiBackend, bz_multi_backend, BZ, MULTI_BACKEND, GObject)

BzMultiBackend *
bz_multi_backend_new (BzFlatpakInstance *flatpak);

BzFlatpakInstance *
bz_multi_backend_get_flatpak (BzMultiBackend *self);

void
bz_multi_backend_watch_desktop_apps (BzMultiBackend *self);

DexFuture *
bz_multi_backend_search_aur (BzMultiBackend    *self,
                             const char *const *terms);

G_END_DECLS

/* End of bz-multi-backend.h */
