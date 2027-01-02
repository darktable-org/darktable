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
/*
 * cmocka unit test for the gamut boundary table of darktable UCS
 * (common/darktable_ucs_22_helpers.h): dt_UCS_22_build_gamut_LUT() and
 * lookup_gamut() must agree on the hue each table element stands for
 */

#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <math.h>

#include <cmocka.h>

#include "common/iop_profile.h"
#include "common/darktable_ucs_22_helpers.h"

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

#define STEPS 1000

// linear Rec. 2020 RGB to XYZ D65
static dt_colormatrix_t rec2020 = { { 0.636958f, 0.144617f, 0.168881f, 0.f },
                                    { 0.262700f, 0.677998f, 0.059302f, 0.f },
                                    { 0.000000f, 0.028073f, 1.060985f, 0.f } };

// walk along the three edges of the gamut: the table has to give back the
// squared colorfulness of each color at the hue of that color
static void test_lookup_matches_boundary(void **state)
{
  float DT_ALIGNED_ARRAY gamut_LUT[LUT_ELEM];
  dt_UCS_22_build_gamut_LUT(rec2020, gamut_LUT);

  double error = 0.0;
  float worst = 0.f;
  for(int edge = 0; edge < 3; edge++)
    for(int i = 0; i < STEPS; i++)
    {
      dt_aligned_pixel_t RGB = { 0.f };
      RGB[edge] = 1.f - (float)i / STEPS;
      RGB[(edge + 1) % 3] = (float)i / STEPS;

      dt_aligned_pixel_t XYZ, xyY;
      dot_product(RGB, rec2020, XYZ);
      dt_D65_XYZ_to_xyY(XYZ, xyY);
      float UV[2];
      xyY_to_dt_UCS_UV(xyY, UV);

      const float expected = UV[0] * UV[0] + UV[1] * UV[1];
      const float found = lookup_gamut(gamut_LUT, atan2f(UV[1], UV[0]));
      const float diff = fabsf(found / expected - 1.f);
      error += diff;
      worst = fmaxf(worst, diff);
    }

  // the mean relative error is about 1% when the two disagree by one element
  // over the whole circle
  assert_true(error / (3 * STEPS) < 0.002);
  // the smoothing of the table rounds off the corners of the gamut by less than 5%
  assert_true(worst < 0.05f);
}

int main(int argc, char *argv[])
{
  darktable.num_openmp_threads = 2;

  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_lookup_matches_boundary),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
