/*
    This file is part of darktable,
    Copyright (C) 2022-2026 darktable developers.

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

/*
  eucledian distance transform for darktable Hanno Schwalm (hanno@schwalm-bremen.de) 2021/09
   - adopted to C
   - omp support
   - reduced alloc/free using dt_alloc_align variants for better debug support
   - tuned for performance in collaboration with Ingo Weyrich (heckflosse67@gmx.de) from rawtherapee

  The original code is from:

  *** Original copyright note ***
  Implementation of the distance transform algorithm described in:

  Distance Transforms of Sampled Functions
  Pedro F. Felzenszwalb and Daniel P. Huttenlocher
  Cornell Computing and Information Science TR2004-1963
  Copyright (C) 2006 Pedro Felzenszwalb

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation; either version 2 of the License, or
  (at your option) any later version.
*/

/* Howto
  float dt_image_distance_transform(const float *const restrict src, float *const restrict out, const size_t width, const size_t height,
       const float clip, const dt_distance_transform_t mode)
    writes data to an 1-ch image at 'out' with dimensions given. 'out' must be aligned as by dt_alloc_align_float.
    You may either
      - prepare the 'out' image before calling the distance transform, in this case use DT_DISTANCE_TRANSFORM_NONE as mode.
        you should have filled 'out' with either 0.0f or DT_DISTANCE_TRANSFORM_MAX marking the positions as on/off
      - use DT_DISTANCE_TRANSFORM_MASK, in this case data found in src is checked vs clip, dt_image_distance_transform
        will fill in the zeros / DT_DISTANCE_TRANSFORM_MAX
   The returned float of this function is the maximum calculated distance
*/

#include <math.h>
#include "common/math.h"
#include "common/distance_transform.h"
#include "common/imagebuf.h"

static void _image_distance_transform(const float *f,
                                      float *z,
                                      float *d,
                                      int *v,
                                      const int n)
{
  int k = 0;
  v[0] = 0;
  z[0] = -DT_DISTANCE_TRANSFORM_MAX;
  z[1] = DT_DISTANCE_TRANSFORM_MAX;
  for(int q = 1; q <= n-1; q++)
  {
    float s = (f[q] + sqrf((float)q)) - (f[v[k]] + sqrf((float)v[k]));
    while(s <= z[k] * (float)(2*q - 2*v[k]))
    {
      k--;
      s = (f[q] + sqrf((float)q)) - (f[v[k]] + sqrf((float)v[k]));
    }
    s /= (float)(2*q - 2*v[k]);
    k++;
    v[k] = q;
    z[k] = s;
    z[k+1] = DT_DISTANCE_TRANSFORM_MAX;
  }

  k = 0;
  for(int q = 0; q <= n-1; q++)
  {
    while(z[k+1] < (float)q)
      k++;
    d[q] = sqrf((float)(q-v[k])) + f[v[k]];
  }
}

float dt_image_distance_transform(const float *const src,
                                  float *const out,
                                  const size_t width,
                                  const size_t height,
                                  const float clip,
                                  const dt_distance_transform_t mode)
{
  if(mode != DT_DISTANCE_TRANSFORM_NONE && mode != DT_DISTANCE_TRANSFORM_MASK)
  {
    dt_iop_image_fill(out, 0.0f, width, height, 1);
    dt_print(DT_DEBUG_ALWAYS,
             "[dt_image_distance_transform] called with unsupported mode %i", mode);
    return 0.0f;
  }
  if(!width || !height) return 0.0f;

  const size_t maxdim = MAX(width, height);
  const size_t nthreads = MIN(dt_get_num_threads(), MIN(width, height));
  const size_t scratch_stride = dt_round_size((3 * maxdim + 1) * sizeof(float),
                                              DT_CACHELINE_BYTES) / sizeof(float);
  const size_t index_stride = dt_round_size(maxdim * sizeof(int),
                                            DT_CACHELINE_BYTES) / sizeof(int);
  float *scratch = dt_alloc_align_float(scratch_stride * nthreads);
  int *indices = dt_alloc_align_int(index_stride * nthreads);
  if(!scratch || !indices)
  {
    dt_free_align(scratch);
    dt_free_align(indices);
    return -1.0f;
  }

  if(mode == DT_DISTANCE_TRANSFORM_MASK)
  {
    DT_OMP_FOR()
    for(size_t i = 0; i < width * height; i++)
      out[i] = (src[i] < clip) ? 0.0f : DT_DISTANCE_TRANSFORM_MAX;
  }

  float max_distance = 0.0f;
  DT_OMP_PRAGMA(parallel num_threads(nthreads) reduction(max : max_distance)
                dt_omp_firstprivate(out, maxdim, width, height))
  {
    const size_t thread = (size_t)dt_get_thread_num();
    float *f = scratch + thread * scratch_stride;
    float *z = f + maxdim;
    float *d = z + maxdim + 1;
    int *v = indices + thread * index_stride;

    // transform along columns
    DT_OMP_PRAGMA(for schedule (static))
    for(size_t x = 0; x < width; x++)
    {
      for(size_t y = 0; y < height; y++)
        f[y] = out[y*width + x];
      _image_distance_transform(f, z, d, v, height);
      for(size_t y = 0; y < height; y++)
        out[y*width + x] = d[y];
    }
    // implicit barrier :-)
    // transform along rows
    DT_OMP_PRAGMA(for schedule (static) nowait)
    for(size_t y = 0; y < height; y++)
    {
      _image_distance_transform(&out[y*width], z, d, v, width);
      for(size_t x = 0; x < width; x++)
      {
        const float val = sqrtf(d[x]);
        out[y*width + x] = val;
        max_distance = fmaxf(max_distance, val);
      }
    }
  }
  dt_free_align(scratch);
  dt_free_align(indices);
  return max_distance;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
