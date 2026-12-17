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
  const dt_color_proof_t proof = { .device = { .profile = srgb.profile, .bits = 16,
                                               .intent = DT_INTENT_RELATIVE_COLORIMETRIC } };
  const dt_color_encoding_t input = { .type = linear.type, .profile = linear.profile };
  dt_aligned_pixel_t patches[3] = { { 0, 0, 0, 1 }, { .18f, .18f, .18f, 1 }, { 1, 1, 1, 1 } };
  assert_true(dt_color_proof_apply(&proof, &input, linear.profile, patches[0], NULL, 3));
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
    .type = DT_COLORSPACE_FILE, .filename = "/out/paper.icc", .profile = cmsCreate_sRGBProfile()
  };
  cmsSetDeviceClass(paper.profile, cmsSigOutputClass);
  const cmsCIEXYZ white = { .771376, .8, .65992 };
  assert_true(cmsWriteTag(paper.profile, cmsSigMediaWhitePointTag, &white));
  registry.profiles = g_list_append(registry.profiles, &paper);
  const dt_color_target_t image = { .type = pq.type, .headroom = 5.f };
  const dt_proof_settings_t settings = {
    .output = { .type = srgb.type, .intent = DT_INTENT_RELATIVE_COLORIMETRIC },
    .simulation = { .type = DT_COLORSPACE_FILE, .filename = "paper.icc",
                    .intent = DT_INTENT_PERCEPTUAL, .bpc = TRUE },
    .paper = TRUE
  };
  dt_color_delivery_t delivery;
  dt_color_delivery_resolve(&delivery, &image, &settings.output);
  const dt_color_proof_t proof = dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_GAMUTCHECK);
  assert_ptr_equal(proof.simulation, &paper);
  assert_ptr_equal(proof.device.profile, paper.profile);
  assert_int_equal(proof.device.intent, DT_INTENT_PERCEPTUAL);
  assert_true(proof.device.bpc);
  assert_true(proof.alarm);
  assert_true(proof.paper);
  assert_ptr_equal(delivery.profile, &srgb);
  assert_int_equal(delivery.target.intent, DT_INTENT_RELATIVE_COLORIMETRIC);
  assert_false(delivery.target.bpc);
  assert_null(delivery.separation.profile);
  assert_null(dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_NORMAL).device.profile);

  // the printer simulation expects SDR RGB
  dt_color_delivery_resolve(&delivery, &image, &DT_COLOR_TARGET_KEEP);
  assert_null(dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_SOFTPROOF).simulation);
  // targeting the RGB device directly must not convert its codes twice
  dt_color_delivery_resolve(&delivery, &image, &settings.simulation);
  const dt_color_proof_t direct = dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_SOFTPROOF);
  assert_true(direct.direct_rgb);
  assert_true(direct.paper);
  assert_null(direct.simulation);
  const dt_color_encoding_t input = { .type = paper.type, .profile = paper.profile };
  dt_aligned_pixel_t white_pixel = { 1, 1, 1, 1 };
  assert_true(dt_color_proof_apply(&direct, &input, linear.profile, white_pixel, NULL, 1));
  assert_float_equal(white_pixel[1], .8f, .001f);
  dt_proof_settings_t normal = settings;
  normal.paper = FALSE;
  const dt_color_proof_t adapted = dt_color_proof_resolve(&delivery, &normal, DT_PROFILE_SOFTPROOF);
  dt_aligned_pixel_t adapted_pixel = { 1, 1, 1, 1 };
  assert_true(dt_color_proof_apply(&adapted, &input, linear.profile, adapted_pixel, NULL, 1));
  assert_float_equal(adapted_pixel[1], 1.f, .001f);
  registry.profiles = g_list_remove(registry.profiles, &paper);
  cmsCloseProfile(paper.profile);
}

static void _separation_proof(void **state)
{
  dt_colorspaces_color_profile_t press = {
    .type = DT_COLORSPACE_FILE, .filename = "/out/press.icc", .profile = cmsCreateProfilePlaceholder(NULL)
  };
  cmsSetColorSpace(press.profile, cmsSigCmykData);
  cmsSetDeviceClass(press.profile, cmsSigOutputClass);
  cmsSetPCS(press.profile, cmsSigLabData);
  cmsPipeline *lut = cmsPipelineAlloc(NULL, 3, 4);
  assert_true(cmsWriteTag(press.profile, cmsSigBToA1Tag, lut));
  cmsPipelineFree(lut);
  registry.profiles = g_list_append(registry.profiles, &press);
  const dt_color_target_t image = { .type = srgb.type };
  const dt_proof_settings_t settings = {
    .output = { .type = DT_COLORSPACE_FILE, .filename = "press.icc",
                .intent = DT_INTENT_RELATIVE_COLORIMETRIC, .bpc = TRUE },
    .simulation = { .type = DT_COLORSPACE_FILE, .filename = "press.icc" },
    .follow_format = TRUE, .format_flags = FORMAT_FLAGS_CMYK, .levels = IMAGEIO_RGB | IMAGEIO_INT8
  };
  dt_color_delivery_t delivery;
  dt_color_delivery_resolve(&delivery, &image, &settings.output);
  const dt_color_proof_t proof = dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_SOFTPROOF);
  assert_null(proof.simulation);
  assert_ptr_equal(proof.device.profile, press.profile);
  assert_int_equal(proof.device.intent, DT_INTENT_RELATIVE_COLORIMETRIC);
  assert_true(proof.device.bpc);
  assert_null(proof.problem);
  assert_int_equal(proof.device.bits, 8);
  registry.profiles = g_list_remove(registry.profiles, &press);
  cmsCloseProfile(press.profile);
}

static void _display_proof(void **state)
{
  const dt_color_target_t image = { .type = pq.type, .headroom = 5.f };
  const dt_color_encoding_t input = { .type = pq.type, .profile = pq.profile };
  dt_proof_settings_t settings = { .simulation = { .type = pq.type, .headroom = 3.f }, .paper = TRUE };
  dt_color_delivery_t delivery;
  dt_color_delivery_resolve(&delivery, &image, &DT_COLOR_TARGET_KEEP);
  dt_color_proof_t proof = dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_SOFTPROOF);
  assert_false(proof.paper);
  assert_ptr_equal(proof.simulation, &pq);
  assert_float_equal(delivery.target.headroom, 5.f, .0001f);
  dt_aligned_pixel_t rgb = { 4.f, 2.f, .25f, 1.f };
  dt_hdr_encode(rgb, DT_HDR_PQ);
  assert_true(dt_color_proof_apply(&proof, &input, linear.profile, rgb, NULL, 1));
  assert_float_equal(rgb[0], 3.f, .001f);
  assert_float_equal(rgb[1], 2.f, .001f);
  assert_float_equal(rgb[2], .25f, .001f);

  settings.simulation.type = srgb.type;
  proof = dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_GAMUTCHECK);
  assert_ptr_equal(proof.simulation, &srgb);
  dt_hdr_encode(rgb, DT_HDR_PQ);
  assert_true(dt_color_proof_apply(&proof, &input, linear.profile, rgb, NULL, 1));
  assert_float_equal(rgb[0], 0.f, .0001f);
  assert_float_equal(rgb[1], 1.f, .0001f);
  assert_float_equal(rgb[2], 1.f, .0001f);
}

static void _export_proof(void **state)
{
  const dt_color_target_t image = { .type = pq.type, .headroom = 5.f };
  dt_proof_settings_t settings = { .simulation = DT_COLOR_TARGET_KEEP, .sdr_base = TRUE,
                                   .follow_format = TRUE, .format_flags = FORMAT_FLAGS_GAIN_MAP,
                                   .levels = IMAGEIO_RGB | IMAGEIO_INT10 };
  dt_colorspaces_color_profile_t base = { .type = DT_COLORSPACE_SRGB_TRC_REC2020, .profile = srgb.profile };
  registry.profiles = g_list_append(registry.profiles, &base);
  dt_color_delivery_t delivery;
  dt_color_delivery_resolve(&delivery, &image, &DT_COLOR_TARGET_KEEP);
  dt_imageio_export_plan_t plan;
  assert_null(dt_imageio_plan_export(&plan, &delivery, settings.format_flags, settings.levels));
  dt_color_proof_t proof = dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_SOFTPROOF);
  assert_true(proof.sdr_base);
  assert_int_equal(delivery.target.type, plan.base.target.type);
  assert_ptr_equal(delivery.profile, &base);
  assert_int_equal(proof.rgb_bits, 8);
  dt_aligned_pixel_t rgb = { .5f, 1.1f, -.1f, .3f };
  const dt_color_encoding_t input = { .type = delivery.target.type, .profile = base.profile };
  assert_true(dt_color_proof_apply(&proof, &input, NULL, rgb, NULL, 1));
  assert_float_equal(rgb[0], 128.f / 255.f, 1e-6f);
  assert_float_equal(rgb[1], 1.f, 1e-6f);
  assert_float_equal(rgb[2], 0.f, 1e-6f);
  assert_float_equal(rgb[3], .3f, 1e-6f);

  dt_color_delivery_resolve(&delivery, &(dt_color_target_t){ .type = srgb.type }, &DT_COLOR_TARGET_KEEP);
  proof = dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_SOFTPROOF);
  assert_string_equal(proof.problem, dt_imageio_plan_export(&plan, &delivery, settings.format_flags, settings.levels));
  settings.format_flags = 0;
  settings.levels = IMAGEIO_RGB | IMAGEIO_FLOAT;
  proof = dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_SOFTPROOF);
  assert_true(proof.unbounded);
  assert_false(proof.sdr_base);
  registry.profiles = g_list_remove(registry.profiles, &base);
}

static void _gain_map_primary(void **state)
{
  dt_colorspaces_color_profile_t hlg = { .type = DT_COLORSPACE_HLG_REC2020, .profile = linear.profile };
  registry.profiles = g_list_append(registry.profiles, &hlg);
  const dt_color_target_t image = { .type = hlg.type };
  const dt_proof_settings_t settings = { .simulation = DT_COLOR_TARGET_KEEP,
    .follow_format = TRUE, .format_flags = FORMAT_FLAGS_GAIN_MAP, .levels = IMAGEIO_RGB | IMAGEIO_INT10 };
  dt_color_delivery_t delivery;
  dt_color_delivery_resolve(&delivery, &image, &DT_COLOR_TARGET_KEEP);
  const dt_color_proof_t proof = dt_color_proof_resolve(&delivery, &settings, DT_PROFILE_SOFTPROOF);
  assert_true(proof.gain_map);
  assert_int_equal(proof.rgb_bits, 10);
  const dt_color_encoding_t input = { .type = hlg.type, .profile = hlg.profile };
  dt_aligned_pixel_t pixel = { .25f, 1.f, 2.f, 1.f };
  dt_hdr_encode(pixel, DT_HDR_HLG_REC2020);
  assert_true(dt_color_proof_apply(&proof, &input, NULL, pixel, NULL, 1));
  dt_hdr_decode(pixel, DT_HDR_HLG_REC2020);
  const float expected = dt_hdr_pq_decode(roundf(dt_hdr_pq_encode(1.f) * 1023.f) / 1023.f);
  assert_float_equal(pixel[1], expected, .0001f);
  registry.profiles = g_list_remove(registry.profiles, &hlg);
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
    cmocka_unit_test(_display_proof),
    cmocka_unit_test(_export_proof),
    cmocka_unit_test(_gain_map_primary),
    cmocka_unit_test(_delivery)
  };
  return cmocka_run_group_tests(tests, _setup, _teardown);
}
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
