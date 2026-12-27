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

#include "common/colorspaces.h"
#include "common/darktable.h"

#define DT_IMAGEIO_HDR_RGB_DEPTH 12
#define DT_IMAGEIO_HEIF_HDR_DEPTH 16

typedef struct dt_imageio_hdr_rgb_t
{
  uint16_t *pixels;
  float max_cll;
  float max_fall;
} dt_imageio_hdr_rgb_t;

static inline int dt_imageio_hdr_depth(const dt_colorspaces_color_profile_type_t type, const int depth)
{
  return depth == 8 && dt_colorspaces_hdr_transfer(type) != DT_HDR_NONE ? 10 : depth;
}

// libavif and libheif take packed RGB with byte strides and native-endian high-bit-depth samples
static inline gboolean dt_imageio_pack_rgb(const float *const restrict rgba,
                                          uint8_t *const restrict rgb,
                                          const size_t stride,
                                          const int width,
                                          const int height,
                                          const int depth)
{
  if(!rgba || !rgb || width <= 0 || height <= 0
     || (depth != 8 && depth != 10 && depth != 12 && depth != DT_IMAGEIO_HEIF_HDR_DEPTH))
    return FALSE;

  const size_t bytes = depth == 8 ? sizeof(uint8_t) : sizeof(uint16_t);
  if((size_t)width > SIZE_MAX / (4 * sizeof(float)) / height
     || stride < 3 * bytes * width || stride > SIZE_MAX / height
     || (uintptr_t)rgb % bytes || stride % bytes)
    return FALSE;

  const float peak = (1u << depth) - 1;
  DT_OMP_FOR()
  for(int y = 0; y < height; y++)
  {
    const float *const in = rgba + (size_t)4 * width * y;
    uint8_t *const row = rgb + stride * y;
    if(depth == 8)
    {
      DT_OMP_SIMD()
      for(size_t x = 0; x < (size_t)width; x++)
        for_three_channels(c)
          row[3 * x + c] = (uint8_t)roundf(fminf(fmaxf(in[4 * x + c], 0.0f), 1.0f) * peak);
    }
    else
    {
      uint16_t *const row16 = (uint16_t *)row;
      DT_OMP_SIMD()
      for(size_t x = 0; x < (size_t)width; x++)
        for_three_channels(c)
          row16[3 * x + c] = (uint16_t)roundf(fminf(fmaxf(in[4 * x + c], 0.0f), 1.0f) * peak);
    }
  }
  return TRUE;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
