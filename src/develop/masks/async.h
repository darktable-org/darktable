/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    darktable is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with darktable.  If not, see <http://www.gnu.org/licenses/>.
*/

#pragma once

#include <glib.h>

G_BEGIN_DECLS

// internal mask-operation queue: all calls and apply callbacks belong to the
// creating main context; run sees only its owned request on a worker thread
// submit takes ownership, retaining only one running and one pending request
// cancel invalidates delivery without waiting; free also detaches the owner
// neither function frees input still in use by a worker
// destroy may run on either thread and must not access the owner or GTK

typedef struct dt_masks_async_t dt_masks_async_t;
typedef void (*dt_masks_async_run_t)(gpointer request);
typedef void (*dt_masks_async_apply_t)(gpointer request, gpointer owner);

dt_masks_async_t *dt_masks_async_new(gpointer owner,
                                    dt_masks_async_run_t run,
                                    dt_masks_async_apply_t apply,
                                    GDestroyNotify destroy);
void dt_masks_async_submit(dt_masks_async_t *queue, gpointer request);
void dt_masks_async_cancel(dt_masks_async_t *queue);
void dt_masks_async_free(dt_masks_async_t *queue);
G_END_DECLS

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
