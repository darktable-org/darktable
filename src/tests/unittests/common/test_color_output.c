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

#include "common/color_output.h"
#include "common/color_picker.h"
#include "common/iop_profile.h"
#include "develop/develop.h"

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

// the laws of color_output.h, on patches with negative and bright values

static dt_develop_t dev;
static dt_colorspaces_t registry;
static dt_colorspaces_color_profile_t pq = { .type = DT_COLORSPACE_PQ_REC2020, .out_pos = 0 };
static dt_colorspaces_color_profile_t hlg = { .type = DT_COLORSPACE_HLG_REC2020, .out_pos = 1 };
static dt_colorspaces_color_profile_t linear = { .type = DT_COLORSPACE_LIN_REC2020, .out_pos = 2 };
static dt_colorspaces_color_profile_t srgb = { .type = DT_COLORSPACE_SRGB, .out_pos = 3 };
// a printer on gray paper with the primaries of sRGB
static dt_colorspaces_color_profile_t printer = { .type = DT_COLORSPACE_FILE, .filename = "/out/paper.icc", .out_pos = 4 };
static dt_colorspaces_color_profile_t *const profiles[] = { &pq, &hlg, &linear, &srgb, &printer };

#define WHITE DT_HDR_REFERENCE_WHITE_NITS

static int _setup(void **state)
{
  const cmsCIExyY d65 = { 0.3127, 0.3290, 1.0 };
  const cmsCIExyYTRIPLE rec2020 = {
    { 0.708, 0.292, 1.0 }, { 0.170, 0.797, 1.0 }, { 0.131, 0.046, 1.0 }
  };
  cmsToneCurve *curve = cmsBuildGamma(NULL, 1.0);
  cmsToneCurve *curves[3] = { curve, curve, curve };
  // the profile supplies the primaries. the type supplies PQ and HLG
  pq.profile = hlg.profile = linear.profile = cmsCreateRGBProfile(&d65, &rec2020, curves);
  cmsFreeToneCurve(curve);
  assert_non_null(pq.profile);
  srgb.profile = cmsCreate_sRGBProfile();
  printer.profile = cmsCreate_sRGBProfile();
  cmsSetDeviceClass(printer.profile, cmsSigOutputClass);
  const cmsCIEXYZ white = { .771376, .8, .65992 };
  assert_true(cmsWriteTag(printer.profile, cmsSigMediaWhitePointTag, &white));
  for(size_t k = 0; k < G_N_ELEMENTS(profiles); k++)
    registry.profiles = g_list_append(registry.profiles, profiles[k]);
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
  cmsCloseProfile(printer.profile);
  darktable.color_profiles = NULL;
  return 0;
}

static dt_color_delivery_t _deliver(const dt_color_target_t image, const dt_color_target_t override)
{
  dt_color_delivery_t delivery;
  dt_color_delivery_resolve(&delivery, &image, &override);
  return delivery;
}

static dt_color_encoding_t _encoding(const dt_color_delivery_t *delivery)
{
  return (dt_color_encoding_t){ .type = delivery->target.type, .profile = delivery->profile->profile };
}

// an SDR profile with an HDR range, or the reverse, cannot be made
static void _profile_decides_range(void **state)
{
  const float nits[] = { 0.f, 100.f, WHITE, 400.f, 1000.f, 4000.f, 10000.f, 20000.f };
  for(size_t i = 0; i < G_N_ELEMENTS(nits); i++)
    for(size_t k = 0; k < G_N_ELEMENTS(profiles); k++)
    {
      const dt_colorspaces_color_profile_t *p = profiles[k];
      dt_color_target_t image = { .type = p->type, .peak = nits[i] };
      g_strlcpy(image.filename, p->filename, sizeof(image.filename));
      const dt_color_target_t target = _deliver(image, DT_COLOR_TARGET_NONE).target;
      if(p == &srgb || p == &printer) assert_true(target.peak == WHITE);
      if(p == &pq) assert_true(target.peak > WHITE && target.peak <= 10000.f);
      if(p == &hlg) assert_true(target.peak == 1000.f);
      if(p == &linear) assert_true(target.peak >= WHITE && target.peak <= 10000.f);
      assert_int_equal(dt_color_target_is_hdr(&target), target.peak > WHITE);
    }
  assert_true(dt_color_accept_peak(&pq, 4000.f) == 4000.f);
  assert_true(dt_color_accept_peak(&hlg, 4000.f) == 1000.f);
  assert_true(dt_color_accept_peak(&linear, 0.f) == WHITE);
  assert_true(dt_color_accept_peak(NULL, 4000.f) == WHITE);
}

// an override is the same as setting it in the module, whatever the image has
static void _override_replaces_all(void **state)
{
  const dt_color_target_t image = { .type = pq.type, .intent = DT_INTENT_RELATIVE_COLORIMETRIC, .bpc = TRUE, .peak = 4000.f };
  const dt_color_target_t override = { .type = srgb.type, .intent = DT_INTENT_RELATIVE_COLORIMETRIC, .peak = WHITE };
  const dt_color_delivery_t replaced = _deliver(image, override);
  const dt_color_delivery_t set = _deliver(override, DT_COLOR_TARGET_NONE);
  assert_true(dt_color_target_hash(DT_INITHASH, &replaced.target) == dt_color_target_hash(DT_INITHASH, &set.target));
  assert_ptr_equal(replaced.profile, set.profile);
  const dt_color_delivery_t kept = _deliver(image, DT_COLOR_TARGET_NONE);
  assert_true(dt_color_target_hash(DT_INITHASH, &kept.target) == dt_color_target_hash(DT_INITHASH, &image));
}

// black point compensation belongs to one intent, wherever the target is from
static void _compensation(void **state)
{
  for(int intent = 0; intent < DT_INTENT_LAST; intent++)
  {
    const dt_color_target_t target = { .type = printer.type, .filename = "paper.icc", .intent = intent, .bpc = TRUE };
    const gboolean relative = intent == DT_INTENT_RELATIVE_COLORIMETRIC;
    assert_int_equal(_deliver(target, DT_COLOR_TARGET_NONE).target.bpc, relative);
    assert_int_equal(_deliver((dt_color_target_t){ .type = srgb.type }, target).target.bpc, relative);
    assert_int_equal(dt_color_device_conversion(&srgb, &printer, &target).bpc, relative);
  }
}

static dt_color_fit_t _fit(const float r, const float g, const float b, const float peak, const int transfer)
{
  dt_color_range_t range = { .tolerance = 1e-4f, .black = 1e-6f, .transfer = transfer };
  for(int c = 0; c < 3; c++) range.high[c] = peak;
  const dt_aligned_pixel_t rgb = { r, g, b, 0.f };
  return dt_color_range_fit(rgb, &range);
}

static void _range(void **state)
{
  assert_int_equal(_fit(0.f, 0.f, 0.f, 1.f, DT_HDR_NONE), DT_COLOR_FITS);
  assert_int_equal(_fit(1.f, 1.f, 1.f, 1.f, DT_HDR_NONE), DT_COLOR_FITS);
  assert_int_equal(_fit(1.f, 0.f, 0.f, 1.f, DT_HDR_NONE), DT_COLOR_FITS);
  assert_int_equal(_fit(1.01f, .5f, .5f, 1.f, DT_HDR_NONE), DT_COLOR_TOO_BRIGHT);
  assert_int_equal(_fit(.5f, -.01f, .5f, 1.f, DT_HDR_NONE), DT_COLOR_TOO_SATURATED);
  assert_int_equal(_fit(-.01f, -.01f, -.01f, 1.f, DT_HDR_NONE), DT_COLOR_TOO_DARK);
  assert_int_equal(_fit(4.9f, 4.9f, 4.9f, 1000.f / WHITE, DT_HDR_PQ), DT_COLOR_FITS);
  assert_int_equal(_fit(5.f, 5.f, 5.f, 1000.f / WHITE, DT_HDR_PQ), DT_COLOR_TOO_BRIGHT);
  // HLG's signal ends at scene light 1, 1000 nits for white
  assert_int_equal(_fit(4.9f, 4.9f, 4.9f, 1.f, DT_HDR_HLG_REC2020), DT_COLOR_FITS);
  assert_int_equal(_fit(5.f, 5.f, 5.f, 1.f, DT_HDR_HLG_REC2020), DT_COLOR_TOO_BRIGHT);
}

static void _reproduce(const dt_color_delivery_t *delivery, const dt_color_proof_t *proof,
                       const dt_color_encoding_t *source, cmsHPROFILE view, float *const pixels,
                       const dt_color_readout_t *readout, const size_t count)
{
  dt_color_reproduction_t *r = dt_color_reproduction_new(delivery, proof, source, view, 0.f);
  assert_non_null(r);
  dt_color_reproduction_run(r, pixels, readout, count);
  dt_color_reproduction_free(r);
}

static const dt_aligned_pixel_t patches[] = {
  { 0, 0, 0, 1 }, { .18f, .18f, .18f, 1 }, { 1, 1, 1, 1 }, { .8f, .1f, .05f, 1 }, { .02f, .4f, .9f, 1 }
};
#define PATCHES G_N_ELEMENTS(patches)

// a device that can show it all changes nothing, in any encoding
static void _capable_device(void **state)
{
  const struct { const dt_colorspaces_color_profile_t *image; float scale; } cases[] =
    { { &pq, 4.f }, { &hlg, 4.f }, { &linear, 1.f } };
  for(size_t i = 0; i < G_N_ELEMENTS(cases); i++)
  {
    const dt_color_delivery_t delivery = _deliver((dt_color_target_t){ .type = cases[i].image->type }, DT_COLOR_TARGET_NONE);
    const dt_proof_settings_t settings = { .device = { .type = linear.type, .peak = 1000.f } };
    const dt_color_proof_t proof = dt_color_proof_resolve(&delivery, &settings);
    const dt_color_encoding_t source = _encoding(&delivery);
    dt_aligned_pixel_t pixels[PATCHES], seen[PATCHES];
    int8_t fits[PATCHES] = { 0 };
    for(size_t k = 0; k < PATCHES; k++)
    {
      for(int c = 0; c < 4; c++) pixels[k][c] = patches[k][c] * cases[i].scale;
      dt_hdr_encode(pixels[k], dt_colorspaces_hdr_transfer(source.type));
    }
    const dt_color_readout_t readout = { .seen = seen[0], .fits = fits };
    _reproduce(&delivery, &proof, &source, linear.profile, pixels[0], &readout, PATCHES);
    for(size_t k = 0; k < PATCHES; k++)
    {
      assert_int_equal(fits[k], DT_COLOR_FITS);
      for(int c = 0; c < 3; c++)
      {
        assert_float_equal(pixels[k][c], patches[k][c] * cases[i].scale, .002f);
        assert_float_equal(seen[k][c], pixels[k][c], 1e-6f);
      }
    }
  }
}

static void _weaker_display(void **state)
{
  const dt_color_delivery_t delivery = _deliver((dt_color_target_t){ .type = pq.type }, DT_COLOR_TARGET_NONE);
  dt_proof_settings_t settings = { .device = { .type = linear.type, .peak = 3.f * WHITE }, .paper = TRUE };
  dt_color_proof_t proof = dt_color_proof_resolve(&delivery, &settings);
  // a display has no paper
  assert_false(proof.paper);
  assert_false(proof.medium);
  const dt_color_encoding_t source = _encoding(&delivery);
  dt_aligned_pixel_t rgb[3] = { { 4.f, 2.f, .25f, 1.f }, { .5f, .5f, .5f, 1.f }, { .5f, .5f, .5f, 1.f } };
  for(int k = 0; k < 3; k++) dt_hdr_encode(rgb[k], DT_HDR_PQ);
  // a proof adds to the warnings of the image output, and removes none
  int8_t fits[3] = { DT_COLOR_FITS, DT_COLOR_FITS, DT_COLOR_TOO_DARK };
  const dt_color_readout_t readout = { .fits = fits };
  _reproduce(&delivery, &proof, &source, linear.profile, rgb[0], &readout, 3);
  assert_float_equal(rgb[0][0], 3.f, .001f);
  assert_float_equal(rgb[0][1], 2.f, .001f);
  assert_float_equal(rgb[0][2], .25f, .001f);
  assert_int_equal(fits[0], DT_COLOR_TOO_BRIGHT);
  assert_int_equal(fits[1], DT_COLOR_FITS);
  assert_int_equal(fits[2], DT_COLOR_TOO_DARK);

  // the green of Rec2020 on sRGB: only green is left
  settings.device = (dt_color_target_t){ .type = srgb.type, .peak = WHITE };
  proof = dt_color_proof_resolve(&delivery, &settings);
  dt_aligned_pixel_t green = { 0.f, .5f, 0.f, 1.f };
  dt_hdr_encode(green, DT_HDR_PQ);
  int8_t fit = DT_COLOR_FITS;
  const dt_color_readout_t one = { .fits = &fit };
  _reproduce(&delivery, &proof, &source, srgb.profile, green, &one, 1);
  assert_int_equal(fit, DT_COLOR_TOO_SATURATED);
  assert_float_equal(green[0], 0.f, .001f);
  assert_float_equal(green[2], 0.f, .001f);
}

static cmsInt32Number _sample(const cmsUInt16Number in[], cmsUInt16Number out[], void *transform)
{
  cmsDoTransform(transform, in, out, 1);
  return TRUE;
}

static void _write_table(cmsHPROFILE profile, const cmsTagSignature tag, cmsHTRANSFORM transform)
{
  cmsPipeline *table = cmsPipelineAlloc(NULL, 3, 3);
  cmsStage *stage = cmsStageAllocCLut16bit(NULL, 33, 3, 3, NULL);
  assert_true(cmsStageSampleCLut16bit(stage, _sample, transform, 0));
  assert_true(cmsPipelineInsertStage(table, cmsAT_END, stage));
  assert_true(cmsWriteTag(profile, tag, table));
  cmsPipelineFree(table);
  cmsDeleteTransform(transform);
}

// gamma 2.2 above the light a real black still has
static cmsToneCurve *_curve(const float black)
{
  float values[1024];
  for(size_t k = 0; k < G_N_ELEMENTS(values); k++)
    values[k] = black + (1.f - black) * powf(k / (G_N_ELEMENTS(values) - 1.f), 2.2f);
  return cmsBuildTabulatedToneCurveFloat(NULL, G_N_ELEMENTS(values), values);
}

// P3 measured as a matrix, as tables, or as tables with a wrong matrix,
// which some calibration software writes to expose who reads it
static cmsHPROFILE _monitor(const gboolean matrix, const gboolean tables, const float black)
{
  const cmsCIExyY d65 = { 0.3127, 0.3290, 1.0 };
  const cmsCIExyYTRIPLE p3 = { { 0.680, 0.320, 1.0 }, { 0.265, 0.690, 1.0 }, { 0.150, 0.060, 1.0 } };
  const cmsCIExyYTRIPLE swapped = { p3.Blue, p3.Green, p3.Red };
  // a real black has a tint
  cmsToneCurve *curves[3] = { _curve(black), _curve(black), _curve(.95f * black) };
  cmsHPROFILE shown = cmsCreateRGBProfile(&d65, &p3, curves);
  cmsHPROFILE profile = cmsCreateRGBProfile(&d65, tables ? &swapped : &p3, curves);
  cmsFreeToneCurveTriple(curves);
  if(tables)
  {
    cmsSetPCS(profile, cmsSigLabData);
    cmsSetProfileVersion(profile, 2.1);
    cmsHPROFILE lab = cmsCreateLab2Profile(NULL);
    _write_table(profile, cmsSigAToB0Tag, cmsCreateTransform(shown, TYPE_RGB_16, lab, TYPE_LabV2_16,
                                                             INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE));
    _write_table(profile, cmsSigBToA0Tag, cmsCreateTransform(lab, TYPE_LabV2_16, shown, TYPE_RGB_16,
                                                             INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE));
    cmsCloseProfile(lab);
  }
  if(!matrix)
  {
    const cmsTagSignature tags[] = { cmsSigRedTRCTag, cmsSigGreenTRCTag, cmsSigBlueTRCTag,
                                     cmsSigRedColorantTag, cmsSigGreenColorantTag, cmsSigBlueColorantTag };
    for(size_t k = 0; k < G_N_ELEMENTS(tags); k++) cmsWriteTag(profile, tags[k], NULL);
  }
  cmsCloseProfile(shown);
  return profile;
}

// a monitor is a display however its profile describes it
static void _monitor_profiles(void **state)
{
  const struct { gboolean matrix, tables; } forms[] = { { TRUE, FALSE }, { FALSE, TRUE }, { TRUE, TRUE } };
  dt_colorspaces_color_profile_t monitor = { .type = DT_COLORSPACE_FILE, .filename = "/out/monitor.icc", .out_pos = 5 };
  registry.profiles = g_list_append(registry.profiles, &monitor);
  const dt_color_delivery_t delivery =
    _deliver((dt_color_target_t){ .type = linear.type, .peak = 1000.f }, DT_COLOR_TARGET_NONE);
  const dt_color_encoding_t source = _encoding(&delivery);
  const dt_proof_settings_t settings = { .device = { .type = monitor.type, .filename = "monitor.icc", .peak = 3.f * WHITE,
                                                     .intent = DT_INTENT_PERCEPTUAL, .bpc = TRUE }, .paper = TRUE };
  for(size_t i = 0; i < G_N_ELEMENTS(forms); i++)
  {
    monitor.profile = _monitor(forms[i].matrix, forms[i].tables, 0.f);
    assert_int_equal(dt_color_profile_has_intents(&monitor), forms[i].tables);
    assert_int_equal(dt_color_device_has_peak(&monitor), !forms[i].tables);
    const dt_color_proof_t proof = dt_color_proof_resolve(&delivery, &settings);
    assert_ptr_equal(proof.profile, &monitor);
    assert_false(proof.medium);
    assert_false(proof.paper);
    assert_int_equal(dt_color_proof_channels(&delivery, &proof), 0);
    const float peak = forms[i].tables ? 1.f : 3.f;
    assert_float_equal(proof.headroom, peak, 1e-6f);

    // inside, above white, above any peak here, and outside P3
    dt_aligned_pixel_t pixels[] = { { .4f, .3f, .2f, 1 }, { 2, 2, 2, 1 }, { 4, 4, 4, 1 }, { 0, .5f, 0, 1 } };
    int8_t fits[4] = { 0 };
    const dt_color_readout_t readout = { .fits = fits };
    _reproduce(&delivery, &proof, &source, linear.profile, pixels[0], &readout, 4);
    // the tables are coarse
    assert_float_equal(pixels[0][0], .4f, .01f);
    assert_float_equal(pixels[0][1], .3f, .01f);
    assert_float_equal(pixels[0][2], .2f, .01f);
    assert_float_equal(pixels[1][1], MIN(2.f, peak), .02f);
    assert_float_equal(pixels[2][1], peak, .02f);
    assert_int_equal(fits[0], DT_COLOR_FITS);
    assert_int_equal(fits[1] == DT_COLOR_FITS, !forms[i].tables);
    assert_int_not_equal(fits[2], DT_COLOR_FITS);
    assert_int_equal(fits[3], DT_COLOR_TOO_SATURATED);

    // an image in the profile of the display is on it already
    const dt_color_delivery_t direct = _deliver(settings.device, DT_COLOR_TARGET_NONE);
    if(forms[i].tables) assert_null(dt_color_proof_resolve(&direct, &settings).conversion.profile);
    cmsCloseProfile(monitor.profile);
  }
  registry.profiles = g_list_remove(registry.profiles, &monitor);
}

// colors that every display and paper here can show look the same on all of
// them, whatever black each has
static void _same_look(void **state)
{
  dt_colorspaces_color_profile_t monitor = { .type = DT_COLORSPACE_FILE, .filename = "/out/monitor.icc", .out_pos = 5,
                                             .profile = _monitor(TRUE, TRUE, .01f) };
  dt_colorspaces_color_profile_t faded = { .type = DT_COLORSPACE_FILE, .filename = "/out/faded.icc", .out_pos = 6,
                                           .profile = _monitor(TRUE, TRUE, .01f) };
  cmsSetDeviceClass(faded.profile, cmsSigOutputClass);
  registry.profiles = g_list_append(g_list_append(registry.profiles, &monitor), &faded);
  const dt_colorspaces_color_profile_t *const outputs[] = { &pq, &hlg, &linear, &srgb, &printer, &monitor, &faded };
  const dt_colorspaces_color_profile_t *const devices[] = { NULL, &linear, &srgb, &monitor, &faded };
  const dt_aligned_pixel_t colors[] = {
    { 0, 0, 0, 1 }, { .02f, .02f, .02f, 1 }, { .18f, .18f, .18f, 1 }, { 1, 1, 1, 1 }, { .6f, .32f, .21f, 1 }
  };
  enum { COLORS = G_N_ELEMENTS(colors) };
  cmsHPROFILE lab_profile = cmsCreateLab4Profile(NULL);
  cmsHTRANSFORM to_lab = cmsCreateTransform(linear.profile, TYPE_RGBA_FLT, lab_profile, TYPE_Lab_DBL,
                                            INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE);
  cmsCIELab wanted[COLORS];
  cmsDoTransform(to_lab, colors, wanted, COLORS);
  for(size_t i = 0; i < G_N_ELEMENTS(outputs); i++)
  {
    dt_color_target_t image = { .type = outputs[i]->type };
    g_strlcpy(image.filename, outputs[i]->filename, sizeof(image.filename));
    const dt_color_delivery_t delivery = _deliver(image, DT_COLOR_TARGET_NONE);
    const dt_color_encoding_t source = _encoding(&delivery);
    const int transfer = dt_colorspaces_hdr_transfer(source.type);
    dt_aligned_pixel_t exported[COLORS];
    memcpy(exported, colors, sizeof(exported));
    if(transfer)
      for(size_t k = 0; k < COLORS; k++) dt_hdr_encode(exported[k], transfer);
    else
    {
      cmsHTRANSFORM xform = cmsCreateTransform(linear.profile, TYPE_RGBA_FLT, source.profile, TYPE_RGBA_FLT,
                                               INTENT_RELATIVE_COLORIMETRIC,
                                               cmsFLAGS_NOCACHE | cmsFLAGS_BLACKPOINTCOMPENSATION);
      cmsDoTransform(xform, colors, exported, COLORS);
      cmsDeleteTransform(xform);
      // the darkest sample has the tint, not a neutral black
      for_three_channels(c) exported[0][c] = 0.f;
    }
    for(size_t d = 0; d < G_N_ELEMENTS(devices); d++)
    {
      dt_proof_settings_t settings = DT_PROOF_NONE;
      if(devices[d])
      {
        settings.device = (dt_color_target_t){ .type = devices[d]->type, .intent = DT_INTENT_RELATIVE_COLORIMETRIC,
                                               .bpc = TRUE, .peak = WHITE };
        g_strlcpy(settings.device.filename, devices[d]->filename, sizeof(settings.device.filename));
      }
      const dt_color_proof_t proof = dt_color_proof_resolve(&delivery, &settings);
      // the window's own conversion does not compensate
      if(dt_color_profile_has_intents(outputs[i])) assert_true(dt_color_proof_converts(&delivery, &proof));
      dt_aligned_pixel_t pixels[COLORS], seen[COLORS];
      memcpy(pixels, exported, sizeof(pixels));
      int8_t fits[COLORS] = { 0 };
      const dt_color_readout_t readout = { .seen = seen[0], .fits = fits };
      _reproduce(&delivery, &proof, &source, linear.profile, pixels[0], &readout, COLORS);
      if(devices[d] == &linear || devices[d] == &srgb)
        for(size_t k = 0; k < COLORS; k++) assert_int_equal(fits[k], DT_COLOR_FITS);
      cmsCIELab shown[COLORS], measured;
      cmsDoTransform(to_lab, pixels, shown, COLORS);
      for(size_t k = 0; k < COLORS; k++)
        // two passes through coarse tables
        if(cmsDeltaE(&shown[k], &wanted[k]) > 2.5)
          fail_msg("output %zu on device %zu, color %zu: L* %.1f, not %.1f", i, d, k, shown[k].L, wanted[k].L);
      // the readouts have the black of the last device that has one
      cmsDoTransform(to_lab, seen[0], &measured, 1);
      const dt_colorspaces_color_profile_t *const last = devices[d] ? devices[d] : outputs[i];
      const float black = last == &monitor || last == &faded ? 9.f : 0.f;
      assert_float_equal(measured.L, black, 1.f);
    }
  }
  cmsDeleteTransform(to_lab);
  cmsCloseProfile(lab_profile);
  registry.profiles = g_list_remove(g_list_remove(registry.profiles, &monitor), &faded);
  cmsCloseProfile(monitor.profile);
  cmsCloseProfile(faded.profile);
}

// against a chain of ICC transforms made here
static void _printer(void **state)
{
  const dt_color_delivery_t delivery = _deliver((dt_color_target_t){ .type = linear.type }, DT_COLOR_TARGET_NONE);
  dt_proof_settings_t settings = { .device = { .type = DT_COLORSPACE_FILE, .filename = "paper.icc",
                                               .intent = DT_INTENT_RELATIVE_COLORIMETRIC } };
  dt_color_proof_t proof = dt_color_proof_resolve(&delivery, &settings);
  assert_ptr_equal(proof.profile, &printer);
  assert_true(proof.medium);
  assert_int_equal(dt_color_proof_channels(&delivery, &proof), 3);

  const dt_color_encoding_t source = _encoding(&delivery);
  uint16_t words[3 * PATCHES], codes[3 * PATCHES];
  for(size_t k = 0; k < PATCHES; k++)
    for(int c = 0; c < 3; c++) words[3*k+c] = roundf(patches[k][c] * 65535.f);
  cmsHTRANSFORM print = cmsCreateTransform(linear.profile, TYPE_RGB_16, printer.profile, TYPE_RGB_16,
                                           INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE);
  cmsHTRANSFORM look = cmsCreateTransform(printer.profile, TYPE_RGB_16, linear.profile, TYPE_RGBA_FLT,
                                          INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE);
  dt_aligned_pixel_t expected[PATCHES];
  cmsDoTransform(print, words, codes, PATCHES);
  cmsDoTransform(look, codes, expected, PATCHES);
  cmsDeleteTransform(print);
  cmsDeleteTransform(look);

  for(int paper = 0; paper < 2; paper++)
  {
    settings.paper = paper;
    proof = dt_color_proof_resolve(&delivery, &settings);
    dt_aligned_pixel_t pixels[PATCHES], seen[PATCHES], samples[PATCHES];
    int8_t fits[PATCHES] = { 0 };
    memcpy(pixels, patches, sizeof(pixels));
    const dt_color_readout_t readout = { .seen = seen[0], .samples = samples[0], .fits = fits };
    _reproduce(&delivery, &proof, &source, linear.profile, pixels[0], &readout, PATCHES);
    for(size_t k = 0; k < PATCHES; k++)
      for(int c = 0; c < 3; c++)
      {
        assert_float_equal(samples[k][c], codes[3*k+c] / 65535.f, 3e-5f);
        // paper white is only for the screen, never for the readouts
        assert_float_equal(seen[k][c], expected[k][c], 2e-4f);
      }
    assert_int_equal(fits[1], DT_COLOR_FITS);
    assert_int_equal(fits[3], DT_COLOR_TOO_SATURATED);
    assert_float_equal(pixels[2][1], paper ? .8f : 1.f, .002f);
  }

  // an image in the printer's profile is not converted a second time
  const dt_color_delivery_t direct = _deliver(settings.device, DT_COLOR_TARGET_NONE);
  assert_null(dt_color_proof_resolve(&direct, &settings).conversion.profile);
  assert_null(dt_color_device_conversion(&printer, &printer, &settings.device).profile);
}

static void _nothing_to_reproduce(void **state)
{
  const dt_color_delivery_t delivery = _deliver((dt_color_target_t){ .type = pq.type }, DT_COLOR_TARGET_NONE);
  const dt_color_proof_t proof = dt_color_proof_resolve(&delivery, &DT_PROOF_NONE);
  assert_false(dt_color_proof_converts(&delivery, &proof));
  assert_int_equal(dt_color_proof_channels(&delivery, &proof), 0);
}

static void _printer_gamut(void **state)
{
  assert_false(dt_color_printer_exceeds(&printer, &srgb));
  assert_false(dt_color_printer_exceeds(&printer, &linear));
  dt_colorspaces_color_profile_t wide = linear;
  assert_true(dt_color_printer_exceeds(&wide, &srgb));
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

// Lab does not depend on the scale of the scopes, which can be too narrow
static void _lab_is_fixed(void **state)
{
  const dt_iop_order_iccprofile_info_t *wide =
    dt_ioppr_add_profile_info_to_list(&dev, linear.type, "", INTENT_RELATIVE_COLORIMETRIC);
  const dt_iop_order_iccprofile_info_t *narrow =
    dt_ioppr_add_profile_info_to_list(&dev, srgb.type, "", INTENT_RELATIVE_COLORIMETRIC);
  const dt_iop_roi_t roi = { .width = 1, .height = 1, .scale = 1.f };
  const int box[4] = { 0, 0, 1, 1 };
  const dt_iop_buffer_dsc_t dsc = { .channels = 4 };
  const dt_aligned_pixel_t cyan = { 0.f, .6f, .8f, 1.f };
  dt_colorpicker_sample_t sample = { 0 };
  assert_true(dt_color_picker_rgb_stats(&dsc, cyan, &roi, box, &sample, wide, narrow));

  cmsHPROFILE profile = cmsCreateLab4Profile(NULL);
  cmsHTRANSFORM to_lab = cmsCreateTransform(linear.profile, TYPE_RGBA_FLT, profile, TYPE_LabA_FLT,
                                            INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE);
  dt_aligned_pixel_t expected;
  cmsDoTransform(to_lab, cyan, expected, 1);
  cmsDeleteTransform(to_lab);
  cmsCloseProfile(profile);
  for(int c = 0; c < 3; c++) assert_float_equal(sample.lab[DT_PICK_MEAN][c], expected[c], .05f);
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
    cmocka_unit_test(_profile_decides_range),
    cmocka_unit_test(_override_replaces_all),
    cmocka_unit_test(_compensation),
    cmocka_unit_test(_range),
    cmocka_unit_test(_capable_device),
    cmocka_unit_test(_weaker_display),
    cmocka_unit_test(_monitor_profiles),
    cmocka_unit_test(_same_look),
    cmocka_unit_test(_printer),
    cmocka_unit_test(_nothing_to_reproduce),

    cmocka_unit_test(_printer_gamut),
    cmocka_unit_test(_area_mean),
    cmocka_unit_test(_lab_is_fixed),
    cmocka_unit_test(_profile_identity)
  };
  return cmocka_run_group_tests(tests, _setup, _teardown);
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
