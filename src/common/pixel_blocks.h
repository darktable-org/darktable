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

#include "common/math.h"

// The pixels are processed in blocks, one step after the other, each step
// in a loop over the pixels which the compiler can vectorize
#define DT_BLOCK 64
#define DT_BLOCK_STEP static inline __attribute__((always_inline))

// 2^x, within 2e-7 relative error
DT_BLOCK_STEP float dt_block_exp2(const float x)
{
  // two steps: nested MIN() and MAX() repeat a condition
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

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
