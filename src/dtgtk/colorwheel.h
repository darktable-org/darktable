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

#include "gui/accelerators.h"
#include <gtk/gtk.h>

G_BEGIN_DECLS

#define DTGTK_TYPE_COLOR_WHEEL dtgtk_color_wheel_get_type()
G_DECLARE_FINAL_TYPE(GtkDarktableColorWheel, dtgtk_color_wheel,
                     DTGTK, COLOR_WHEEL, GtkDrawingArea)

GtkWidget *dtgtk_color_wheel_new(void);
// hue uses degrees in [0, 360]; chroma is nonnegative; luminance may be NULL
// the color-changed handler updates both bound sliders in one history operation
void dtgtk_color_wheel_bind(GtkWidget *widget,
                            GtkWidget *hue,
                            GtkWidget *chroma,
                            GtkWidget *luminance);
// colors span a full turn, including the repeated endpoint
void dtgtk_color_wheel_set_colors(GtkWidget *widget,
                                  const GdkRGBA *colors,
                                  const guint count);
void dtgtk_color_wheel_update(GtkWidget *widget);

extern const dt_action_def_t dt_action_def_color_wheel;

G_END_DECLS
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
