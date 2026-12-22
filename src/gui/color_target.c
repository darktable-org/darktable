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
#include "gui/color_target.h"
#include "bauhaus/bauhaus.h"
#include "control/conf.h"

gboolean dt_gui_color_target_has_intents(const dt_colorspaces_color_profile_t *profile)
{
  return dt_color_profile_has_intents(profile)
    || (profile && dt_conf_get_bool("plugins/lighttable/export/force_lcms2"));
}

void dt_gui_color_target_update(const dt_gui_color_target_t *widgets,
                                const dt_colorspaces_color_profile_t *profile,
                                const dt_iop_color_intent_t intent)
{
  const dt_color_peaks_t peaks = dt_color_accepted_peaks(profile);
  const gboolean adjustable = peaks.min < peaks.max;
  if(widgets->peak)
  {
    if(adjustable)
    {
      dt_bauhaus_slider_set_hard_min(widgets->peak, peaks.min);
      dt_bauhaus_slider_set_hard_max(widgets->peak, peaks.max);
      dt_bauhaus_slider_set_soft_range(widgets->peak, peaks.min, peaks.max);
      dt_bauhaus_slider_set_default(widgets->peak, peaks.preset);
    }
    gtk_widget_set_visible(widgets->peak, adjustable);
  }
  const gboolean intents = dt_gui_color_target_has_intents(profile);
  if(widgets->intent) gtk_widget_set_visible(widgets->intent, intents);
  if(widgets->bpc)
    gtk_widget_set_visible(widgets->bpc, intents && intent == DT_INTENT_RELATIVE_COLORIMETRIC);
}


// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
