/*
    This file is part of darktable,
    copyright (c) 2026 darktable developers.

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
#include "common.h"

/* DNG ProfileGainTableMap, see gaintablemap.c. Keep in step with
   _table_input() and _lookup_gain() there. matrix is the transposed camera
   to ProPhoto matrix, as dt_apply_transposed_color_matrix() takes it. */
__kernel void
gaintablemap(read_only image2d_t in,
             write_only image2d_t out,
             const int width,
             const int height,
             global const float *gains,
             const int pts_h,
             const int pts_v,
             const int n,
             const float origin_h,
             const float origin_v,
             const float spacing_h,
             const float spacing_v,
             const float u0,
             const float v0,
             const float du,
             const float dv,
             global const float *matrix,
             const float factor_r,
             const float factor_g,
             const float factor_b,
             const float w_r,
             const float w_g,
             const float w_b,
             const float w_min,
             const float w_max,
             const float exposure_gain,
             const float gamma)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= width || y >= height) return;

  float4 pixel = Areadpixel(in, x, y);

  const float cr = clamp(pixel.x * factor_r, 0.0f, 1.0f);
  const float cg = clamp(pixel.y * factor_g, 0.0f, 1.0f);
  const float cb = clamp(pixel.z * factor_b, 0.0f, 1.0f);
  const float r = clamp(matrix[0] * cr + matrix[3] * cg + matrix[6] * cb, 0.0f, 1.0f);
  const float g = clamp(matrix[1] * cr + matrix[4] * cg + matrix[7] * cb, 0.0f, 1.0f);
  const float b = clamp(matrix[2] * cr + matrix[5] * cg + matrix[8] * cb, 0.0f, 1.0f);

  const float lo = fmin(r, fmin(g, b));
  const float hi = fmax(r, fmax(g, b));
  const float w = (w_r * r + w_g * g + w_b * b + w_min * lo + w_max * hi) * exposure_gain;
  float t = isfinite(w) ? clamp(w, 0.0f, 1.0f) : 0.0f;
  if(gamma != 1.0f) t = native_powr(t, gamma);

  const float u = u0 + x * du;
  const float v = v0 + y * dv;
  const float x_map = clamp((u - origin_h) / spacing_h, 0.0f, (float)(pts_h - 1));
  const float y_map = clamp((v - origin_v) / spacing_v, 0.0f, (float)(pts_v - 1));
  const int x0 = (int)x_map;
  const int y0 = (int)y_map;
  const int x1 = min(x0 + 1, pts_h - 1);
  const int y1 = min(y0 + 1, pts_v - 1);
  const float xf = x_map - x0;
  const float yf = y_map - y0;

  const float ws = t * n;
  const int w0 = clamp((int)ws, 0, n - 1);
  const int w1 = min(w0 + 1, n - 1);
  const float wf = ws - w0;

  const int i00 = (y0 * pts_h + x0) * n;
  const int i01 = (y0 * pts_h + x1) * n;
  const int i10 = (y1 * pts_h + x0) * n;
  const int i11 = (y1 * pts_h + x1) * n;
  const float g00 = mix(gains[i00 + w0], gains[i00 + w1], wf);
  const float g01 = mix(gains[i01 + w0], gains[i01 + w1], wf);
  const float g10 = mix(gains[i10 + w0], gains[i10 + w1], wf);
  const float g11 = mix(gains[i11 + w0], gains[i11 + w1], wf);
  const float gain = mix(mix(g00, g01, xf), mix(g10, g11, xf), yf);

  pixel.xyz *= gain;
  write_imagef(out, (int2)(x, y), pixel);
}
