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

#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <cmocka.h>

#include "common/color_picker.h"
#include "iop/overexposed.c"

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

static dt_develop_t dev;
static dt_colorspaces_t registry;
static dt_colorspaces_color_profile_t pq = { .type = DT_COLORSPACE_PQ_REC2020 };
static dt_colorspaces_color_profile_t linear = { .type = DT_COLORSPACE_LIN_REC2020 };

static int _setup(void **state)
{
  const cmsCIExyY d65 = { 0.3127, 0.3290, 1.0 };
  const cmsCIExyYTRIPLE rec2020 = {
    { 0.708, 0.292, 1.0 }, { 0.170, 0.797, 1.0 }, { 0.131, 0.046, 1.0 }
  };
  cmsToneCurve *curve = cmsBuildGamma(NULL, 1.0);
  cmsToneCurve *curves[3] = { curve, curve, curve };
  // the profile supplies the primaries. the encoding type supplies PQ
  pq.profile = linear.profile = cmsCreateRGBProfile(&d65, &rec2020, curves);
  cmsFreeToneCurve(curve);
  assert_non_null(pq.profile);
  registry.profiles = g_list_append(registry.profiles, &pq);
  registry.profiles = g_list_append(registry.profiles, &linear);
  darktable.color_profiles = &registry;
  darktable.num_openmp_threads = 1;
  return 0;
}

static int _teardown(void **state)
{
  for(GList *l = dev.allprofile_info; l; l = l->next)
    dt_ioppr_free_profile_info(l->data);
  g_list_free(dev.allprofile_info);
  g_list_free(registry.profiles);
  cmsCloseProfile(pq.profile);
  darktable.color_profiles = NULL;
  return 0;
}

static void _area_mean(void **state)
{
  const dt_iop_order_iccprofile_info_t *from =
    dt_ioppr_add_profile_info_to_list(&dev, pq.type, "", INTENT_RELATIVE_COLORIMETRIC);
  const dt_iop_order_iccprofile_info_t *to =
    dt_ioppr_add_profile_info_to_list(&dev, linear.type, "", INTENT_RELATIVE_COLORIMETRIC);
  const dt_iop_roi_t roi = { .width = 4, .height = 1, .scale = 1.f };
  const int box[4] = { 1, 0, 3, 1 };
  const dt_iop_buffer_dsc_t dsc = { .channels = 4 };
  dt_aligned_pixel_t pixels[4] = { { 0 }, { 0 }, { 1.f, 1.f, 1.f, 1.f }, { 0 } };
  dt_hdr_encode(pixels[2], DT_HDR_PQ);
  dt_colorpicker_sample_t sample = { 0 };
  // black and reference white average to L* 50, even with a PQ scope
  assert_true(dt_color_picker_rgb_stats(&dsc, pixels[0], &roi, box, &sample, from, from));
  assert_float_equal(sample.lab[DT_PICK_MEAN][0], 50.f, .01f);
  assert_true(dt_color_picker_rgb_stats(&dsc, pixels[0], &roi, box, &sample, from, to));
  assert_float_equal(sample.lab[DT_PICK_MEAN][0], 50.f, .01f);
  for(int c = 0; c < 3; c++)
  {
    assert_float_equal(sample.scope[DT_PICK_MEAN][c], 0.5f, 1e-4f);
    assert_float_equal(sample.scope[DT_PICK_MIN][c], 0.f, 1e-5f);
    assert_float_equal(sample.scope[DT_PICK_MAX][c], 1.f, 1e-4f);
    assert_float_equal(sample.light[DT_PICK_MEAN][c], 0.5f, 1e-4f);
  }
}

static void _pq_saturation(void **state)
{
  const dt_color_encoding_t encoding = { .type = pq.type, .profile = pq.profile };
  dt_dev_pixelpipe_t pipe = { .output_encoding = encoding, .output.device = encoding,
                              .output_headroom = 1000.f / DT_HDR_REFERENCE_WHITE_NITS };
  dt_iop_module_t module = { .dev = &dev };
  dt_dev_pixelpipe_iop_t piece = { .pipe = &pipe, .module = &module, .colors = 4 };
  const dt_iop_roi_t roi = { .width = 2, .height = 1, .scale = 1.f };
  const float gray = 1.f / DT_HDR_REFERENCE_WHITE_NITS;
  dt_aligned_pixel_t pixels[2] DT_ALIGNED_ARRAY = { { gray, gray, gray, 1.f }, { 0.f, gray, 0.f, 1.f } };
  dt_aligned_pixel_t out[2] DT_ALIGNED_ARRAY;
  for(int k = 0; k < 2; k++) dt_hdr_encode(pixels[k], DT_HDR_PQ);
  dev.overexposed.colorscheme = DT_IOP_OVEREXPOSED_REDBLUE;
  dev.overexposed.lower = -12.69f;
  dev.overexposed.upper = 95.f;
  const dt_clipping_preview_mode_t modes[] =
    { DT_CLIPPING_PREVIEW_SATURATION, DT_CLIPPING_PREVIEW_GAMUT };
  for(size_t i = 0; i < G_N_ELEMENTS(modes); i++)
  {
    dev.overexposed.mode = modes[i];
    process(&module, &piece, pixels, out, &roi, &roi);
    assert_memory_equal(out[0], pixels[0], sizeof(out[0]));
    assert_memory_equal(out[1], dt_iop_overexposed_colors[DT_IOP_OVEREXPOSED_REDBLUE][0],
                        sizeof(out[1]));
  }

  // 800 nits is below 95% of 1000 nits but above 95% of its PQ code
  for(int c = 0; c < 3; c++)
  {
    pixels[0][c] = dt_hdr_pq_encode(800.f / DT_HDR_REFERENCE_WHITE_NITS);
    pixels[1][c] = dt_hdr_pq_encode(exp2f(-14.f));
  }
  dev.overexposed.mode = DT_CLIPPING_PREVIEW_ANYRGB;
  process(&module, &piece, pixels, out, &roi, &roi);
  assert_memory_equal(out[0], pixels[0], sizeof(out[0]));
  assert_memory_equal(out[1], dt_iop_overexposed_colors[DT_IOP_OVEREXPOSED_REDBLUE][1],
                      sizeof(out[1]));
}

int main(int argc, char *argv[])
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(_area_mean),
    cmocka_unit_test(_pq_saturation)
  };
  return cmocka_run_group_tests(tests, _setup, _teardown);
}
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
