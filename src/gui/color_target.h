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

#include "common/color_output.h"
#include <gtk/gtk.h>

G_BEGIN_DECLS

/* the controls that belong to a chosen output or device profile, wherever
 * one is chosen. each may be NULL */
typedef struct dt_gui_color_target_t
{
  GtkWidget *peak, *intent, *bpc;
} dt_gui_color_target_t;

// whether the intent has an effect with profile, and is shown
gboolean dt_gui_color_target_has_intents(const dt_colorspaces_color_profile_t *profile);

// shows what has an effect with profile and intent, and sets the range of
// the peak. set its value after this, which clips it to the range
void dt_gui_color_target_update(const dt_gui_color_target_t *widgets,
                                const dt_colorspaces_color_profile_t *profile,
                                dt_iop_color_intent_t intent);

G_END_DECLS


// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
