/*
    This file is part of darktable,
    Copyright (C) 2014-2026 darktable developers.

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

#include "common/printprof.h"
#include "common/colorspaces.h"
#include "lcms2.h"

#include <glib.h>
#include <unistd.h>

int dt_apply_printer_profile(void **in, uint32_t width, uint32_t height, int bpp, cmsHPROFILE hInProfile,
                             cmsHPROFILE hOutProfile, int intent, gboolean black_point_compensation)
{
  if(!hOutProfile || !hInProfile || cmsGetColorSpace(hOutProfile) != cmsSigRgbData
     || cmsGetColorSpace(hInProfile) != cmsSigRgbData) return 1;
  const dt_color_device_t printer = dt_print_profile_conversion(hInProfile, hOutProfile, intent,
                                                               black_point_compensation, bpp);
  if(!printer.profile) return 0;
  cmsHTRANSFORM hTransform = dt_color_device_transform(hInProfile, bpp == 8 ? TYPE_RGB_8 : TYPE_RGB_16,
                                                      &printer);
  if(!hTransform)
  {
    dt_print(DT_DEBUG_ALWAYS, "error printer profile may be corrupted");
    return 1;
  }

  const size_t stride = (size_t)width * 3 * (bpp / 8);
  uint8_t *out = g_try_malloc_n(height, stride);
  if(!out)
  {
    cmsDeleteTransform(hTransform);
    dt_print(DT_DEBUG_ALWAYS, "unable to allocate buffer for printer-proofed image");
    return 1;
  }

  DT_OMP_FOR(shared(hTransform))
  for(uint32_t y = 0; y < height; y++)
    cmsDoTransform(hTransform, (const uint8_t *)*in + y * stride, out + y * stride, width);

  cmsDeleteTransform(hTransform);

  g_free(*in);
  *in = out;

  return 0;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
