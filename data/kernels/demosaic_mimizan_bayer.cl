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

// The Mimizan Bayer separation of mimizan_bayer.c; the passes follow the CPU code.

#include "common.h"

// the mosaic and the mosaic times (-1)^x
kernel void
mimizan_bayer_load(read_only image2d_t in, global float *m, global float *mx, const int width, const int height)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= width || y >= height) return;
  const float v = Areadsingle(in, x, y);
  m[y * width + x] = v;
  mx[y * width + x] = (x & 1) ? -v : v;
}

// rows of src convolved with k, reflect-101 borders
kernel void
mimizan_bayer_rows(global const float *src, global float *out, const int width, const int height,
                   constant float *k, const int n)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= width || y >= height) return;
  global const float *in = src + y * width;
  const int r = n / 2;
  float sum = 0.0f;
  for(int t = 0; t < n; t++) sum += k[t] * in[fold_mirror(x + t - r, width - 1)];
  out[y * width + x] = sum;
}

// columns of src convolved with k, every source row scaled by gain and, with
// alternate, by (-1)^row; reflect-101 borders
kernel void
mimizan_bayer_cols(global const float *src, global float *out, const int width, const int height,
                   constant float *k, const int n, const float gain, const int alternate)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= width || y >= height) return;
  const int r = n / 2;
  float sum = 0.0f;
  for(int t = 0; t < n; t++)
  {
    const int sr = fold_mirror(y + t - r, height - 1);
    const float kv = k[t] * gain * (alternate && (sr & 1) ? -1.0f : 1.0f);
    sum += kv * src[sr * width + x];
  }
  out[y * width + x] = sum;
}

// p := p^2
kernel void
mimizan_bayer_square(global float *p, const int n)
{
  const int k = get_global_id(0);
  if(k >= n) return;
  p[k] *= p[k];
}

// squared second differences of the baseband along x and y
kernel void
mimizan_bayer_tensor(global const float *b, global float *ra, global float *rb, const int width, const int height)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= width || y >= height) return;
  global const float *r0 = b + y * width;
  global const float *rm = b + max(y - 1, 0) * width;
  global const float *rp = b + min(y + 1, height - 1) * width;
  const float gx = r0[min(x + 1, width - 1)] - 2.0f * r0[x] + r0[max(x - 1, 0)];
  const float gy = rp[x] - 2.0f * r0[x] + rm[x];
  ra[y * width + x] = gx * gx;
  rb[y * width + x] = gy * gy;
}

// share of vertical second differences, 0.5 where flat
kernel void
mimizan_bayer_orientation(global const float *ra, global const float *rb, global float *ori, const int n)
{
  const int k = get_global_id(0);
  if(k >= n) return;
  const float s = ra[k] + rb[k];
  ori[k] = s > FLT_MIN ? fp32_div(rb[k], s) : 0.5f;
}

// weight of copy a: the energy share of copy b, times the orientation
kernel void
mimizan_bayer_weight(global float *wa, global const float *eb, global const float *ori, const float power,
                     const int n)
{
  const int k = get_global_id(0);
  if(k >= n) return;
  const float ea = wa[k] * dtcl_pow(1.0f - ori[k], power);
  const float b = eb[k] * dtcl_pow(ori[k], power);
  const float s = ea + b;
  wa[k] = s > FLT_MIN ? fp32_div(b, s) : 0.5f;
}

// the rings between the narrow and the wide bands, and their product
kernel void
mimizan_bayer_ring(global const float *aw, global const float *bw, global float *ra, global float *rb,
                   global float *kap, const int n)
{
  const int k = get_global_id(0);
  if(k >= n) return;
  const float a = aw[k] - ra[k];
  const float b = bw[k] - rb[k];
  ra[k] = a;
  rb[k] = b;
  kap[k] = a * b;
}

// each copy opened towards the wide band by its gain, the copies blended
kernel void
mimizan_bayer_blend(global float *c2, global const float *c2b, global const float *aw, global const float *bw,
                    global const float *ra, global const float *rb, global float *kap, global const float *wa,
                    global const float *ori, const float ring_power, const float ring_tensor, const int n)
{
  const int k = get_global_id(0);
  if(k >= n) return;
  const float d = sqrt_refined(ra[k] * rb[k]);
  const float kappa = d > FLT_MIN ? dtcl_pow(clipf(fp32_div(kap[k], d)), ring_power) : 0.0f;
  const float c = fmin(1.0f, ring_tensor * fabs(2.0f * ori[k] - 1.0f));
  const float w = wa[k];
  const float ga = kappa + (1.0f - kappa) * c * w;
  const float gb = kappa + (1.0f - kappa) * c * (1.0f - w);
  const float a = c2[k] + ga * (aw[k] - c2[k]);
  const float b = c2b[k] + gb * (bw[k] - c2b[k]);
  c2[k] = w * a + (1.0f - w) * b;
  kap[k] = w * ga + (1.0f - w) * gb;
}

// L, C1 and C2 to rgb; a channel below zero takes all three the same share
// towards L
kernel void
mimizan_bayer_output(global const float *m, global const float *c1, global const float *c1v,
                     global const float *c1w, global const float *c2, global const float *kap,
                     global const float *wa, write_only image2d_t out, const int width, const int height,
                     const float eps, const float ca, const float cb)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= width || y >= height) return;
  const int k = y * width + x;
  const float sx = (x & 1) ? -1.0f : 1.0f;
  const float sy = (y & 1) ? -1.0f : 1.0f;
  const float w = wa[k];
  const float b1 = w * c1[k] + (1.0f - w) * c1v[k];
  const float C1 = b1 + kap[k] * (c1w[k] - b1);
  const float C2 = c2[k];
  const float L = m[k] - eps * sx * sy * C1 - (ca * sx + cb * sy) * C2;
  const float p[3] = { L - C1 + 2.0f * C2, L + C1, L - C1 - 2.0f * C2 };
  float s = 1.0f;
  for(int c = 0; c < 3; c++)
    if(p[c] < 0.0f) s = fmin(s, L > 0.0f ? fp32_div(L, L - p[c]) : 0.0f);
  float4 o = (float4)(p[0], p[1], p[2], 0.0f);
  if(s < 1.0f)
    o = (float4)(fmax(0.0f, L + s * (p[0] - L)), fmax(0.0f, L + s * (p[1] - L)), fmax(0.0f, L + s * (p[2] - L)),
                 0.0f);
  write_imagef(out, (int2)(x, y), o);
}
