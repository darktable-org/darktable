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

#include "common/colorspaces_inline_conversions.h"
#include "common/math.h"

// The pixels are processed in blocks, one step after the other, each step
// in a loop over the pixels which the compiler can vectorize
#define DT_BLOCK 64
// avoids divisions by zero. A condition would do too, but the compiler
// does not vectorize a loop once it has split it on a repeated condition
#define DT_BLOCK_TINY 1e-9f
#define DT_FOR_BLOCK(i) DT_OMP_SIMD() for(size_t i = 0; i < DT_BLOCK; i++)
#define DT_BLOCK_STEP static inline __attribute__((always_inline))
typedef float DT_ALIGNED_ARRAY dt_block_t[DT_BLOCK];
typedef struct dt_block_color_t { dt_block_t c[3]; } dt_block_color_t;

// 2^x, within 2e-7 relative error
DT_BLOCK_STEP float dt_block_exp2(const float x)
{
  // two steps, see DT_BLOCK_TINY: nested MIN() and MAX() repeat a condition
  const float low = MAX(x, -126.999f);
  const float v = MIN(low, 127.999f);
  const int biased = (int)(v + 127.f); // never negative, so this rounds down
  // subtract as integer: GCC turns (float)(int) into a truncation, which it
  // does not vectorize behind the bounds above
  const float f = v - (float)(biased - 127);
  union float_int scale;
  scale.k = biased << 23;
  return scale.f * (((((1.866663374e-3f * f + 9.018208068e-3f) * f + 5.579887342e-2f)
                      * f + 2.401648214e-1f) * f + 6.931512684e-1f) * f + 1.f);
}

// log2(x) for x >= 0
DT_BLOCK_STEP float dt_block_log2(const float x)
{
  union float_int v, m;
  v.f = x;
  // split into 2^exponent * m, with m from sqrt(1/2) to sqrt(2)
  const int k = v.k - 0x3F3504F3;
  m.k = (k & 0x007FFFFF) + 0x3F3504F3;
  const float t = m.f - 1.f;
  const float p = ((((((-1.457576682e-1f * t + 2.368826096e-1f) * t - 2.500611940e-1f)
                      * t + 2.867085240e-1f) * t - 3.600881177e-1f) * t + 4.809393925e-1f)
                   * t - 7.213571215e-1f) * t + 1.442694773f;
  return p * t + (float)(k >> 23);
}

// x^y for x >= 0 and y >= 0
DT_BLOCK_STEP float dt_block_pow(const float x, const float y)
{
  // dt_block_log2(0) is -127, not enough to reach 0 for a small y
  const float result = dt_block_exp2(y * dt_block_log2(x));
  return x > 0.f ? result : 0.f;
}

// atan2(y, x) within 1e-5
DT_BLOCK_STEP float dt_block_atan2(const float y, const float x)
{
  const float ax = fabsf(x), ay = fabsf(y);
  const float hi = MAX(ax, ay);
  const float a = MIN(ax, ay) / (hi > 0.f ? hi : 1.f);
  const float s = a * a;
  const float r = a * (0.99997726f + s * (-0.33262347f + s * (0.19354346f
                  + s * (-0.11643287f + s * (0.05265332f - s * 0.01172120f)))));
  const float q = ay > ax ? M_PI_2f - r : r;
  const float h = x < 0.f ? M_PI_F - q : q;
  return y < 0.f ? -h : h;
}

DT_BLOCK_STEP float dt_block_soft_clip(const float x, const float soft, const float hard)
{
  const float norm = hard - soft;
  const float e = dt_block_exp2(-(x - soft) / (norm > 0.f ? norm : 1.f) * 1.44269504f);
  return x > soft ? soft + (1.f - e) * norm : x;
}

// v = M . v
DT_BLOCK_STEP void dt_block_apply_matrix(dt_block_color_t *const restrict v, const dt_colormatrix_t M)
{
  DT_FOR_BLOCK(i)
  {
    const float a = v->c[0][i], b = v->c[1][i], c = v->c[2][i];
    v->c[0][i] = M[0][0] * a + M[0][1] * b + M[0][2] * c;
    v->c[1][i] = M[1][0] * a + M[1][1] * b + M[1][2] * c;
    v->c[2][i] = M[2][0] * a + M[2][1] * b + M[2][2] * c;
  }
}

// cosine and sine, for x above -5 pi
DT_BLOCK_STEP void dt_block_sincos(const dt_block_t x, dt_block_t cos_x, dt_block_t sin_x)
{
  DT_FOR_BLOCK(i)
  {
    // go to [-pi; pi], then use the Taylor series at half the angle
    const int turns = (int)(x[i] / DT_2PI_F + 2.5f) - 2;
    const float t = 0.5f * (x[i] - DT_2PI_F * (float)turns);
    const float t2 = t * t;
    const float s = t * (1.f + t2 * (-1.f / 6.f + t2 * (1.f / 120.f + t2 * (-1.f / 5040.f
                    + t2 * (1.f / 362880.f - t2 / 39916800.f)))));
    const float c = 1.f + t2 * (-0.5f + t2 * (1.f / 24.f + t2 * (-1.f / 720.f
                    + t2 * (1.f / 40320.f + t2 * (-1.f / 3628800.f + t2 / 479001600.f)))));
    cos_x[i] = 1.f - 2.f * s * s;
    sin_x[i] = 2.f * s * c;
  }
}

// exponents of darktable UCS, see dt_UCS_LUV_to_JCH(), dt_UCS_JCH_to_HCB()
#define DT_UCS_L_POWER 0.6523997524738018f
#define DT_UCS_M2_POWER 0.6007557017508491f
#define DT_UCS_C_POWER 1.33654221029386f
#define DT_UCS_C_SCALE 15.932993652962535f

// dt_D65_XYZ_to_xyY(), xyY_to_dt_UCS_UV() and Y_to_dt_UCS_L_star()
DT_BLOCK_STEP void dt_block_XYZ_to_dt_UCS_LUV(const dt_block_color_t *const restrict XYZ,
                                              dt_block_t L, dt_block_t U, dt_block_t V)
{
  // gives black the chromaticity of D65, too small to change other pixels
  const float black = 1e-20f;
  DT_FOR_BLOCK(i)
  {
    const float X0 = XYZ->c[0][i], Y0 = XYZ->c[1][i], Z0 = XYZ->c[2][i];
    const float X = MAX(X0, 0.f), Y = MAX(Y0, 0.f), Z = MAX(Z0, 0.f);
    const float inv = 1.f / (X + Y + Z + black);
    const float x = (X + black * (float)D65xyY.x) * inv;
    const float y = (Y + black * (float)D65xyY.y) * inv;
    const float D = 0.318707282433486f * x + 2.16743692732158f * y + 0.291320554395942f;
    const float u = (-0.783941002840055f * x + 0.277512987809202f * y + 0.153836578598858f) / D;
    const float v = (0.745273540913283f * x - 0.205375866083878f * y - 0.165478376301988f) / D;
    const float us = 1.39656225667f * u / (fabsf(u) + 1.49217352929f);
    const float vs = 1.4513954287f * v / (fabsf(v) + 1.52488637914f);
    U[i] = -1.124983854323892f * us - 0.980483721769325f * vs;
    V[i] = 1.86323315098672f * us + 1.971853092390862f * vs;
    const float Y_hat = dt_block_pow(Y, 0.631651345306265f);
    L[i] = DT_UCS_L_STAR_RANGE * Y_hat / (Y_hat + 1.12426773749357f);
  }
}

// lookup_gamut(), for a hue above -3 pi
DT_BLOCK_STEP void dt_block_lookup_hue(const float *const restrict lut, const dt_block_t hue, dt_block_t out)
{
  for(size_t i = 0; i < DT_BLOCK; i++)
  {
    const float x = (float)LUT_ELEM * ((hue[i] + M_PI_F) / DT_2PI_F + 1.f);
    const int k = (int)x;
    out[i] = mixf(lut[k & (LUT_ELEM - 1)], lut[(k + 1) & (LUT_ELEM - 1)], x - (float)k);
  }
}

/* map the chroma C and the brightness B to the gamut, by clipping the
 * saturation at constant brightness as gamut_map_HSB() does. max_M2 is the
 * largest colorfulness at this hue. Gives the chroma and the lightness L */
DT_BLOCK_STEP void dt_block_dt_UCS_gamut_map(dt_block_t C, const dt_block_t B, const dt_block_t max_M2,
                                             const float L_white, dt_block_t L)
{
  const float C_scale = DT_UCS_C_SCALE / L_white;
  DT_FOR_BLOCK(i)
  {
    const float J = B[i] / (dt_block_pow(C[i], DT_UCS_C_POWER) + 1.f);
    const float max_C = C_scale * dt_block_pow(J * L_white, DT_UCS_L_POWER)
                        * dt_block_pow(max_M2[i], DT_UCS_M2_POWER);
    const float max_B = J * (dt_block_pow(max_C, DT_UCS_C_POWER) + 1.f);
    const float max_S = max_C / MAX(max_B, DT_BLOCK_TINY);
    const float S = C[i] / MAX(B[i], DT_BLOCK_TINY);
    C[i] = B[i] * dt_block_soft_clip(S, 0.8f * max_S, max_S);
    const float new_L = B[i] / (dt_block_pow(C[i], DT_UCS_C_POWER) + 1.f) * L_white;
    L[i] = MIN(new_L, DT_UCS_L_STAR_UPPER_LIMIT);
  }
}

// dt_UCS_JCH_to_xyY() and dt_xyY_to_XYZ(), with the hue as cosine and sine
DT_BLOCK_STEP void dt_block_dt_UCS_LCH_to_XYZ(const dt_block_t L, const dt_block_t C,
                                              const dt_block_t cos_h, const dt_block_t sin_h,
                                              const float L_white, dt_block_color_t *const restrict XYZ)
{
  const float C_scale = DT_UCS_C_SCALE / L_white;
  DT_FOR_BLOCK(i)
  {
    const float M = dt_block_pow(C[i] / (C_scale * dt_block_pow(MAX(L[i], DT_BLOCK_TINY), DT_UCS_L_POWER)),
                                 0.8322850678616855f);
    const float up = M * cos_h[i], vp = M * sin_h[i];
    const float us = -5.037522385190711f * up - 2.504856328185843f * vp;
    const float vs = 4.760029407436461f * up + 2.874012963239247f * vp;
    const float u = -1.49217352929f * us / (fabsf(us) - 1.39656225667f);
    const float v = -1.52488637914f * vs / (fabsf(vs) - 1.4513954287f);
    // the denominator of x and y cancels out when going to XYZ
    const float x = 0.167171472114775f * u + 0.141299802443708f * v - 0.00801531300850582f;
    const float y = -0.150959086409163f * u - 0.155185060382272f * v - 0.00843312433578007f;
    const float D = 0.940254742367256f * u + v - 0.0256325967652889f;
    const float Y = dt_block_pow(1.12426773749357f * L[i] / (DT_UCS_L_STAR_RANGE - L[i]), 1.5831518565279648f);
    const float scale = y != 0.f ? Y / y : 0.f;
    XYZ->c[0][i] = x * scale;
    XYZ->c[1][i] = y * scale;
    XYZ->c[2][i] = (D - x - y) * scale;
  }
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
