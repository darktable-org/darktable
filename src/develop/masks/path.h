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

#include "develop/masks.h"

G_BEGIN_DECLS

// translate both the path and its resize baseline in normalized coordinates
void dt_masks_path_translate(dt_masks_form_t *form, const float dx, const float dy);
struct dt_masks_path_resize_snapshot_t *dt_masks_path_resize_snapshot_ref(
    struct dt_masks_path_resize_snapshot_t *snapshot);
void dt_masks_path_resize_snapshot_unref(struct dt_masks_path_resize_snapshot_t *snapshot);
void dt_masks_path_resize_restore(dt_masks_form_t *form, const dt_masks_form_t *saved);
void dt_masks_path_resize_restore_unchanged(dt_masks_form_t *form,
                                           const dt_masks_form_t *active,
                                           const GPtrArray *versions);

// internal asynchronous resize adapter; the existing form vtable stays
// synchronous. Only compute may run off the GTK thread, on owned snapshots
// prepare and finish hold the live form lock through their caller

typedef struct dt_masks_path_resize_request_t dt_masks_path_resize_request_t;
typedef enum dt_masks_path_resize_result_t
{
  DT_MASKS_PATH_RESIZE_STALE = -1,
  DT_MASKS_PATH_RESIZE_FAILED = 0,
  DT_MASKS_PATH_RESIZE_APPLIED = 1
} dt_masks_path_resize_result_t;

dt_masks_path_resize_request_t *dt_masks_path_resize_prepare(dt_masks_form_t *form,
                                                            int amount, gboolean percent);
void dt_masks_path_resize_compute(dt_masks_path_resize_request_t *request);
dt_masks_path_resize_result_t dt_masks_path_resize_finish(dt_masks_form_t *form,
                                                        dt_masks_path_resize_request_t *request);
void dt_masks_path_resize_free(dt_masks_path_resize_request_t *request);
G_END_DECLS

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
