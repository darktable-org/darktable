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
static dt_colorspaces_color_profile_t srgb = { .type = DT_COLORSPACE_SRGB };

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
  srgb.profile = cmsCreate_sRGBProfile();
  registry.profiles = g_list_append(registry.profiles, &srgb);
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
  cmsCloseProfile(srgb.profile);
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

static void _device_proof(void **state)
{
  // an RGB lab profile needs a second transform even with RGB delivery
  const dt_color_device_t device = { .profile = srgb.profile, .bits = 16,
                                     .intent = DT_INTENT_RELATIVE_COLORIMETRIC };
  dt_aligned_pixel_t patches[3] = { { 0, 0, 0, 1 }, { .18f, .18f, .18f, 1 }, { 1, 1, 1, 1 } };
  assert_true(dt_color_device_proof(&device, linear.profile, linear.profile, patches[0], NULL, 3));
  for(int c = 0; c < 3; c++)
  {
    assert_float_equal(patches[0][c], 0.f, .0001f);
    assert_float_equal(patches[1][c], .18f, .0001f);
    assert_float_equal(patches[2][c], 1.f, .0001f);
  }
}

static void _lab_simulation(void **state)
{
  dt_colorspaces_color_profile_t paper = {
    .type = DT_COLORSPACE_FILE, .filename = "/out/paper.icc", .profile = linear.profile
  };
  registry.profiles = g_list_append(registry.profiles, &paper);
  const dt_color_target_t image = { .type = pq.type, .headroom = 5.f };
  const dt_proof_settings_t settings = {
    .output = { .type = srgb.type, .intent = DT_INTENT_RELATIVE_COLORIMETRIC },
    .simulation = { .type = DT_COLORSPACE_FILE, .filename = "paper.icc",
                    .intent = DT_INTENT_PERCEPTUAL, .bpc = TRUE },
    .bits = 8
  };
  dt_color_delivery_t delivery;
  dt_color_delivery_resolve(&delivery, &image, &settings.output);
  const dt_color_proof_t proof = dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_GAMUTCHECK);
  assert_ptr_equal(proof.simulation, &paper);
  assert_ptr_equal(proof.device.profile, paper.profile);
  assert_int_equal(proof.device.intent, DT_INTENT_PERCEPTUAL);
  assert_true(proof.device.bpc);
  assert_true(proof.device.alarm);
  assert_ptr_equal(delivery.profile, &srgb);
  assert_int_equal(delivery.target.intent, DT_INTENT_RELATIVE_COLORIMETRIC);
  assert_false(delivery.target.bpc);
  assert_null(delivery.separation.profile);
  assert_null(dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_NORMAL).device.profile);

  // the printer simulation expects SDR RGB
  dt_color_delivery_resolve(&delivery, &image, &DT_COLOR_TARGET_KEEP);
  assert_null(dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_SOFTPROOF).simulation);
  registry.profiles = g_list_remove(registry.profiles, &paper);
}

static void _separation_proof(void **state)
{
  dt_colorspaces_color_profile_t press = {
    .type = DT_COLORSPACE_FILE, .filename = "/out/press.icc", .profile = cmsCreateProfilePlaceholder(NULL)
  };
  cmsSetColorSpace(press.profile, cmsSigCmykData);
  registry.profiles = g_list_append(registry.profiles, &press);
  const dt_color_target_t image = { .type = srgb.type };
  const dt_proof_settings_t settings = {
    .output = { .type = DT_COLORSPACE_FILE, .filename = "press.icc",
                .intent = DT_INTENT_RELATIVE_COLORIMETRIC, .bpc = TRUE },
    .simulation = { .type = DT_COLORSPACE_FILE, .filename = "press.icc" },
    .bits = 8
  };
  dt_color_delivery_t delivery;
  dt_color_delivery_resolve(&delivery, &image, &settings.output);
  const dt_color_proof_t proof = dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_SOFTPROOF);
  assert_null(proof.simulation);
  assert_ptr_equal(proof.device.profile, press.profile);
  assert_int_equal(proof.device.intent, DT_INTENT_RELATIVE_COLORIMETRIC);
  assert_true(proof.device.bpc);
  assert_int_equal(proof.device.bits, 8);
  registry.profiles = g_list_remove(registry.profiles, &press);
  cmsCloseProfile(press.profile);
}

static void _delivery(void **state)
{
  const dt_color_target_t image = { .type = pq.type, .intent = DT_INTENT_PERCEPTUAL, .headroom = 5.f };
  const dt_color_target_t options = { .type = DT_COLORSPACE_NONE, .intent = DT_INTENT_LAST, .bpc = TRUE };
  dt_color_delivery_t delivery;
  dt_color_delivery_resolve(&delivery, &image, &options);
  assert_ptr_equal(delivery.profile, &pq);
  assert_true(delivery.target.bpc);
  assert_float_equal(delivery.target.headroom, 5.f, .0001f);
  const dt_color_target_t base = dt_color_sdr_base(&delivery.target);
  assert_int_equal(base.type, DT_COLORSPACE_SRGB_TRC_REC2020);
  assert_true(base.bpc);
  assert_float_equal(base.headroom, 1.f, .0001f);
  assert_false(image.bpc);
}

static void _profile_identity(void **state)
{
  dt_colorspaces_color_profile_t input = {
    .type = DT_COLORSPACE_FILE, .filename = "in/test.icc", .profile = linear.profile,
    .out_pos = -1, .work_pos = -1
  };
  registry.profiles = g_list_prepend(registry.profiles, &input);
  const dt_iop_order_iccprofile_info_t *info = dt_ioppr_add_profile_info_for_content(
    &dev, DT_COLORSPACE_FILE, "out/test.icc", srgb.profile, DT_INTENT_RELATIVE_COLORIMETRIC);
  assert_non_null(info);
  assert_ptr_equal(info->profile, srgb.profile);
  registry.profiles = g_list_remove(registry.profiles, &input);
}

int main(int argc, char *argv[])
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(_area_mean),
    cmocka_unit_test(_pq_saturation),
    cmocka_unit_test(_device_proof),
    cmocka_unit_test(_lab_simulation),
    cmocka_unit_test(_separation_proof),
    cmocka_unit_test(_profile_identity),
    cmocka_unit_test(_delivery)
  };
  return cmocka_run_group_tests(tests, _setup, _teardown);
}
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
