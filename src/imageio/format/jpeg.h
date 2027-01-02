/*
    This file is part of darktable,
    Copyright (C) 2010-2026 darktable developers.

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

#include "imageio/imageio_module.h"
#include <stdbool.h>

#define DT_ULTRAHDR_MAX_DIMENSION 8192

typedef enum dt_imageio_jpeg_subsample_t
{
  DT_SUBSAMPLE_AUTO,
  DT_SUBSAMPLE_444,
  DT_SUBSAMPLE_440,
  DT_SUBSAMPLE_422,
  DT_SUBSAMPLE_420
} dt_imageio_jpeg_subsample_t;

typedef struct dt_imageio_jpeg_params_t
{
  dt_imageio_module_data_t global;
  int quality;
  dt_imageio_jpeg_subsample_t subsample;
  bool ultrahdr;
  int gainmap_quality;
  int gainmap_downscale;
} dt_imageio_jpeg_params_t;

#ifdef HAVE_LIBUHDR
gboolean dt_imageio_write_ultrahdr(const dt_imageio_jpeg_params_t *params,
                                  const char *filename,
                                  const char *base_filename,
                                  const float *rgba,
                                  const dt_colorspaces_color_profile_type_t sdr_type,
                                  const dt_colorspaces_color_profile_type_t hdr_type);
#endif

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
