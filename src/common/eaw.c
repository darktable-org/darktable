/*
    This file is part of darktable,
    Copyright (C) 2017-2024 darktable developers.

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

#include "common/eaw.h"
#include "common/math.h"
#include "control/control.h"     // needed by dwt.h
#include "common/dwt.h"          // for dwt_interleave_rows

static inline void accumulate(dt_aligned_pixel_t accum,
                              const dt_aligned_pixel_t detail,
                              const dt_aligned_pixel_t thresh,
                              const dt_aligned_pixel_t boostval)
{
  // decrease the absolute magnitude of the detail by the threshold,
  // then add the result to the accumulator; copysignf does not
  // vectorize, but it turns out that just adding up two clamped
  // alternatives gives exactly the same result and DOES vectorize
  //    const float absamt = fmaxf(0.0f, (fabsf(detail[k + c]) - threshold[c]));
  //    const float amount = copysignf(absamt, detail[k + c]);
  // the below code is the vectorization of
  //   amount = MAX(detail - thresh, 0.0f) + MIN(detail + thresh, 0.0f);
  static const dt_aligned_pixel_t zero = { 0.0f, 0.0f, 0.0f, 0.0f };
  dt_aligned_pixel_t sum, diff;
  for_four_channels(c, aligned(sum, diff, detail, thresh))
  {
    sum[c] = detail[c] + thresh[c];
    diff[c] = detail[c] - thresh[c];
  }
  dt_vector_min(sum, sum, zero);
  dt_vector_max(diff, diff, zero);
  dt_aligned_pixel_t amount;
  for_four_channels(c, aligned(amount, sum, diff))
    amount[c] = sum[c] + diff[c];

  for_four_channels(c,aligned(accum,detail,thresh,boostval))
  {
    accum[c] += (boostval[c] * amount[c]);
  }
}

// 2^x for -126 <= x <= 0, within 4e-6 relative error and exactly 1 at
// 0. It works on a whole array so that the loop vectorizes; clamping
// the input in the same loop keeps GCC from vectorizing it on SSE4 and
// later
static inline void _exp2_nonpositive(float *const restrict x,
                                     const size_t n)
{
  DT_OMP_SIMD(aligned(x:64))
  for(size_t k = 0; k < n; k++)
  {
    const float y = x[k];
    const float ipart = (float)(int)y; // truncates, so fpart is in ]-1, 0]
    const float fpart = y - ipart;
    union { float f; int32_t i; } scale = { .i = ((int)ipart + 127) << 23 };
    x[k] = scale.f * (1.0f + fpart * (0.69306009f + fpart * (0.23943884f
                                  + fpart * (0.053195773f + fpart * 0.0068184413f))));
  }
}

#define EAW_BLOCK 64

// copy row y into four planes of `stride' floats, one per channel, with
// `pad' copies of the edge pixels on either side: the taps of all pixels
// can then be read without boundary checks, and contiguously
static inline void _deinterleave_row(float *const restrict planes,
                                     const float *const restrict in,
                                     const size_t y,
                                     const size_t width,
                                     const size_t pad,
                                     const size_t stride)
{
  const float *const restrict row = in + 4 * y * width;
  for(size_t c = 0; c < 4; c++)
  {
    float *const restrict p = planes + c * stride;
    for(size_t x = 0; x < pad; x++)
    {
      p[x] = row[c];
      p[pad + width + x] = row[4 * (width - 1) + c];
    }
    for(size_t x = 0; x < width; x++)
      p[pad + x] = row[4 * x + c];
  }
}

// filter n pixels of one row from the planes of the five tap rows into
// coarse. Each loop runs over the pixels, so it vectorizes with every
// lane in use. The filter sums to exactly 1, so the fourth channel and,
// without edge sharpness, all of them need no normalization
static inline void _filter_block(const float *const rows[5],
                                 const size_t stride,
                                 const size_t x0,
                                 const size_t n,
                                 const int mult,
                                 const float filter[25],
                                 const float sharpen,
                                 float coarse[4][EAW_BLOCK])
{
  // wl = exp(-sharpen * SQR(c1[0] - c2[0])) in el,
  // wc = exp(-sharpen * (SQR(c1[1] - c2[1]) + SQR(c1[2] - c2[2]))) in ec
  float el[EAW_BLOCK] DT_ALIGNED_ARRAY;
  float ec[EAW_BLOCK] DT_ALIGNED_ARRAY;
  float wl_sum[EAW_BLOCK] DT_ALIGNED_ARRAY;
  float wc_sum[EAW_BLOCK] DT_ALIGNED_ARRAY;
  const gboolean flat = sharpen == 0.0f;
  const float s = -sharpen * 1.44269504f; // exp(x) = 2^(x / ln(2))
  const float *const restrict c1 = rows[2] + 2 * mult + x0;

  for(size_t c = 0; c < 4; c++)
    for(size_t b = 0; b < n; b++) coarse[c][b] = 0.0f;
  for(size_t b = 0; b < n; b++) wl_sum[b] = wc_sum[b] = 0.0f;

  for(int k = 0; k < 25; k++)
  {
    const float f = filter[k];
    const float *const restrict q0 = rows[k / 5] + x0 + mult * (k % 5);
    const float *const restrict q1 = q0 + stride;
    const float *const restrict q2 = q0 + 2 * stride;
    const float *const restrict q3 = q0 + 3 * stride;
    if(flat || k == 12)
    {
      // every weight is exp(0) = 1: without edge sharpness, and for the
      // center tap
      if(!flat)
        for(size_t b = 0; b < n; b++)
        {
          wl_sum[b] += f;
          wc_sum[b] += f;
        }
      for(size_t b = 0; b < n; b++)
      {
        coarse[0][b] += f * q0[b];
        coarse[1][b] += f * q1[b];
        coarse[2][b] += f * q2[b];
        coarse[3][b] += f * q3[b];
      }
      continue;
    }
    for(size_t b = 0; b < n; b++)
    {
      const float dl = c1[b] - q0[b];
      const float da = c1[stride + b] - q1[b];
      const float db = c1[2 * stride + b] - q2[b];
      const float xl = s * dl * dl;
      const float xc = s * (da * da + db * db);
      el[b] = xl > -126.0f ? xl : -126.0f;
      ec[b] = xc > -126.0f ? xc : -126.0f;
    }
    _exp2_nonpositive(el, n);
    _exp2_nonpositive(ec, n);
    for(size_t b = 0; b < n; b++)
    {
      const float wl = f * el[b];
      const float wc = f * ec[b];
      wl_sum[b] += wl;
      wc_sum[b] += wc;
      coarse[0][b] += wl * q0[b];
      coarse[1][b] += wc * q1[b];
      coarse[2][b] += wc * q2[b];
      coarse[3][b] += f * q3[b];
    }
  }
  if(!flat)
    for(size_t b = 0; b < n; b++)
    {
      coarse[0][b] /= wl_sum[b];
      coarse[1][b] /= wc_sum[b];
      coarse[2][b] /= wc_sum[b];
    }
}

gboolean eaw_decompose_and_synthesize(float *const restrict out,
                                      const float *const restrict in,
                                      float *const restrict accum,
                                      const int scale,
                                      const float sharpen,
                                      const dt_aligned_pixel_t threshold,
                                      const dt_aligned_pixel_t boost,
                                      const ssize_t width,
                                      const ssize_t height)
{
  const int mult = 1 << scale;
  static const float filter[25] =
    {
      1.0f / 256.0f,  4.0f / 256.0f,  6.0f / 256.0f,  4.0f / 256.0f, 1.0f / 256.0f,
      4.0f / 256.0f, 16.0f / 256.0f, 24.0f / 256.0f, 16.0f / 256.0f, 4.0f / 256.0f,
      6.0f / 256.0f, 24.0f / 256.0f, 36.0f / 256.0f, 24.0f / 256.0f, 6.0f / 256.0f,
      4.0f / 256.0f, 16.0f / 256.0f, 24.0f / 256.0f, 16.0f / 256.0f, 4.0f / 256.0f,
      1.0f / 256.0f,  4.0f / 256.0f,  6.0f / 256.0f,  4.0f / 256.0f, 1.0f / 256.0f
    };
  const size_t pad = 2 * mult;
  const size_t stride = width + 2 * pad;
  size_t padded_size;
  float *const restrict planebuf = dt_alloc_perthread_float(5 * 4 * stride, &padded_size);
  if(!planebuf) return FALSE;

  // the rows are visited in the order of dwt_interleave_rows(), where the
  // next row is mostly `mult' below the last one and shares four rows of
  // taps with it, so each task works on a contiguous range of them and
  // keeps the deinterleaved tap rows that it can reuse
  const size_t ntasks = MIN(4 * dt_get_num_threads(), (size_t)height);
  DT_OMP_FOR()
  for(size_t t = 0; t < ntasks; t++)
  {
    float *const restrict planes = dt_get_perthread(planebuf, padded_size);
    ssize_t slot_y[5] = { -1, -1, -1, -1, -1 };
    const size_t first = height * t / ntasks;
    const size_t last = height * (t + 1) / ntasks;
    for(size_t rowid = first; rowid < last; rowid++)
    {
      const size_t j = dwt_interleave_rows(rowid, height, mult);
      const float *const restrict px = in + (size_t)4 * j * width;
      float *const restrict pdetail = accum + (size_t)4 * j * width;
      float *const restrict pcoarse = out + (size_t)4 * j * width;

      ssize_t need[5];
      const float *rows[5] = { NULL, NULL, NULL, NULL, NULL };
      gboolean used[5] = { FALSE, FALSE, FALSE, FALSE, FALSE };
      for(int r = 0; r < 5; r++)
      {
        need[r] = CLAMP((ssize_t)j + mult * (r - 2), 0, height - 1);
        for(int sl = 0; sl < 5; sl++)
          if(slot_y[sl] == need[r])
          {
            rows[r] = planes + sl * 4 * stride;
            used[sl] = TRUE;
          }
      }
      for(int r = 0; r < 5; r++)
      {
        if(rows[r]) continue;
        int sl = 0;
        while(used[sl]) sl++;
        _deinterleave_row(planes + sl * 4 * stride, in, need[r], width, pad, stride);
        slot_y[sl] = need[r];
        used[sl] = TRUE;
        rows[r] = planes + sl * 4 * stride;
        // a clamped row can be needed twice
        for(int r2 = r + 1; r2 < 5; r2++)
          if(need[r2] == need[r]) rows[r2] = rows[r];
      }

      float coarse[4][EAW_BLOCK] DT_ALIGNED_ARRAY;
      for(size_t x0 = 0; x0 < width; x0 += EAW_BLOCK)
      {
        const size_t n = MIN(EAW_BLOCK, width - x0);
        _filter_block(rows, stride, x0, n, mult, filter, sharpen, coarse);
        for(size_t b = 0; b < n; b++)
        {
          const size_t i = x0 + b;
          const dt_aligned_pixel_t c = { coarse[0][b], coarse[1][b], coarse[2][b], coarse[3][b] };
          dt_aligned_pixel_t det;
          for_each_channel(ch)
            det[ch] = px[4*i+ch] - c[ch];
          copy_pixel_nontemporal(pcoarse + 4*i, c);
          accumulate(pdetail + 4*i, det, threshold, boost);
        }
      }
    }
  }
  dt_free_align(planebuf);
  return TRUE;
}

void eaw_synthesize(float *const out, const float *const in, const float *const restrict detail,
                    const float *const restrict threshold, const float *const restrict boost,
                    const int32_t width, const int32_t height)
{
  const dt_aligned_pixel_t thresh = { threshold[0], threshold[1], threshold[2], threshold[3] };
  const dt_aligned_pixel_t boostval = { boost[0], boost[1], boost[2], boost[3] };
  const size_t npixels = (size_t)width * height;

  DT_OMP_FOR()
  for(size_t k = 0; k < npixels; k++)
  {
    accumulate(out + 4*k, detail + 4*k, thresh, boostval);
  }
  dt_omploop_sfence();
}

// =====================================================================================
// begin wavelet code from denoiseprofile.c
// =====================================================================================

static inline float dn_weight(const float *c1, const float *c2, const float inv_sigma2)
{
  // 3d distance based on color
  dt_aligned_pixel_t sqr;
  for_each_channel(c)
  {
    const float diff = c1[c] - c2[c];
    sqr[c] = diff * diff;
  }
  const float dot = sum3f(sqr) * inv_sigma2;
  const float var
      = 0.02f; // FIXME: this should ideally depend on the image before noise stabilizing transforms!
  const float off2 = 9.0f; // (3 sigma)^2
  return fast_mexp2f(MAX(0, dot * var - off2));
}

#define SUM_PIXEL_PROLOGUE                                                                                   \
  dt_aligned_pixel_t sum = { 0.0f, 0.0f, 0.0f, 0.0f };                                                       \
  dt_aligned_pixel_t wgt = { 0.0f, 0.0f, 0.0f, 0.0f };							     \
  size_t filter_idx = 0;

#define SUM_PIXEL_CONTRIBUTION	 		                                                             \
  do                                                                                                         \
  {                                                                                                          \
    const float f = filter[filter_idx++];                                                                    \
    const float wp = dn_weight(px, px2, inv_sigma2);                                                         \
    const float w = f * wp;                                                                                  \
    for_each_channel(c,aligned(px2))                                                                         \
    {                                                                                                        \
      wgt[c] += w;                                                                                           \
      sum[c] += w * px2[c];                                                                                  \
    }                                                                                                        \
  } while(0)

#define SUM_PIXEL_EPILOGUE                                                                                   \
  dt_aligned_pixel_t det;									             \
  for_each_channel(c)      										     \
  {													     \
    sum[c] /= wgt[c];                                                   				     \
    pcoarse[c] = sum[c];                                                                                     \
    det[c] = (px[c] - sum[c]);									             \
    sum_sq[c] += (det[c]*det[c]);					                                     \
  }                                                                       				     \
  copy_pixel_nontemporal(pdetail, det);                                                                      \
  px += 4;                                                                                                   \
  pdetail += 4;                                                                                              \
  pcoarse += 4;

void eaw_dn_decompose(float *const restrict out, const float *const restrict in, float *const restrict detail,
                      dt_aligned_pixel_t sum_squared, const int scale, const float inv_sigma2,
                      const int32_t width, const int32_t height)
{
  const int mult = 1u << scale;
  static const float filter[25] =
    {
      1.0f / 256.0f,  4.0f / 256.0f,  6.0f / 256.0f,  4.0f / 256.0f, 1.0f / 256.0f,
      4.0f / 256.0f, 16.0f / 256.0f, 24.0f / 256.0f, 16.0f / 256.0f, 4.0f / 256.0f,
      6.0f / 256.0f, 24.0f / 256.0f, 36.0f / 256.0f, 24.0f / 256.0f, 6.0f / 256.0f,
      4.0f / 256.0f, 16.0f / 256.0f, 24.0f / 256.0f, 16.0f / 256.0f, 4.0f / 256.0f,
      1.0f / 256.0f,  4.0f / 256.0f,  6.0f / 256.0f,  4.0f / 256.0f, 1.0f / 256.0f
    };
  const int boundary = 2 * mult;

  // accumulated in double: the reduction adds the threads' partial sums
  // in the order they finish, and in float that order changed the
  // denoising thresholds, and so the output, from run to run
  double sum_sq[4] = { 0.0, 0.0, 0.0, 0.0 };

#if !(defined(__apple_build_version__) && __apple_build_version__ < 11030000) //makes Xcode 11.3.1 compiler crash
  DT_OMP_FOR(reduction(+: sum_sq[0:4]))
#endif
  for(int rowid = 0; rowid < height; rowid++)
  {
    const size_t j = dwt_interleave_rows(rowid, height, mult);
    const float *px = ((float *)in) + (size_t)4 * j * width;
    const float *px2;
    float *pdetail = detail + (size_t)4 * j * width;
    float *pcoarse = out + (size_t)4 * j * width;

    // for the first and last 'boundary' rows, we have to perform boundary tests for the entire row;
    //   for the central bulk, we only need to use those slower versions on the leftmost and rightmost pixels
    const int lbound = (j < boundary || j >= height - boundary) ? width-boundary : boundary;

    /* The first "2*mult" pixels need a boundary check because we might try to access past the left edge,
     * which requires nearest pixel interpolation */
    int i;
    for(i = 0; i < lbound; i++)
    {
      SUM_PIXEL_PROLOGUE;
      for(int jj = 0; jj < 5; jj++)
      {
        const int y = j + mult * (jj-2);
        const int clamp_y = CLAMP(y,0,height-1);
        for(int ii = 0; ii < 5; ii++)
        {
          int x = i + mult * ((ii)-2);
          if(x < 0) x = 0;			// we might be looking past the left edge
          px2 = ((float *)in) + 4 * x + (size_t)4 * clamp_y * width;
          SUM_PIXEL_CONTRIBUTION;
        }
      }
      SUM_PIXEL_EPILOGUE;
    }

    /* For pixels [2*mult, width-2*mult], we don't need to do any boundary checks */
    for( ; i < width - boundary; i++)
    {
      SUM_PIXEL_PROLOGUE;
      px2 = ((float *)in) + (size_t)4 * (i - 2 * mult + (size_t)(j - 2 * mult) * width);
      for(int jj = 0; jj < 5; jj++)
      {
        for(int ii = 0; ii < 5; ii++)
        {
          SUM_PIXEL_CONTRIBUTION;
          px2 += (size_t)4 * mult;
        }
        px2 += (size_t)4 * (width - 5) * mult;
      }
      SUM_PIXEL_EPILOGUE;
    }

    /* Last 2*mult pixels in the row require the boundary check again */
    for( ; i < width; i++)
    {
      SUM_PIXEL_PROLOGUE;
      for(int jj = 0; jj < 5; jj++)
      {
        const int y = j + mult * (jj-2);
        const int clamp_y = CLAMP(y,0,height-1);
        for(int ii = 0; ii < 5; ii++)
        {
          const int x = i + mult * ((ii)-2);
          // ensure that we don't look past either edge (left edge is possible at higher scales on small images)
          const int clamp_x = CLAMP(x, 0, width-1);
          px2 = ((float *)in) + 4 * clamp_x + (size_t)4 * clamp_y * width;
          SUM_PIXEL_CONTRIBUTION;
        }
      }
      SUM_PIXEL_EPILOGUE;
    }
  }
  for_each_channel(c)
    sum_squared[c] = sum_sq[c];
}

#undef SUM_PIXEL_CONTRIBUTION
#undef SUM_PIXEL_PROLOGUE
#undef SUM_PIXEL_EPILOGUE

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on

