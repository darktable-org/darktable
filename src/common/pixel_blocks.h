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

// 2^x, with the polynomial of dt_vector_exp2()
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
  return scale.f * ((((1.3534167e-2f * f + 5.2011464e-2f) * f + 2.4144275e-1f)
                     * f + 6.9300383e-1f) * f + 1.0000026f);
}

// log2(x) for x >= 0, with the polynomial of dt_vector_log2()
DT_BLOCK_STEP float dt_block_log2(const float x)
{
  union float_int v, m;
  v.f = x;
  m.k = (v.k & 0x007FFFFF) | 0x3F800000;
  const float exponent = (float)((v.k & 0x7F800000) >> 23) - 127.f;
  const float p = ((((0.0596515482674574969533f * m.f - 0.465725644288844778798f) * m.f
                     + 1.48116647521213171641f) * m.f - 2.52074962577807006663f) * m.f
                   + 2.8882704548164776201f);
  return p * (m.f - 1.f) + exponent;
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
