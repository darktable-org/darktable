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

#include "common/color_output.h"
#include "common/colorspaces_inline_conversions.h"
#include "common/debug.h"
#include "common/file_location.h"
#include "common/iop_profile.h"
#include "control/conf.h"

// pixels per block, whose buffers are on the stack
#define BLOCK 256

// what a color may differ by after a round trip through an ICC profile,
// whose two tables are never exact inverses. littlecms' own gamut check
// takes the same (ERR_THRESHOLD in cmsgmt.c)
#define ROUND_TRIP_DELTA_E 5.0f

dt_hash_t dt_color_target_hash(dt_hash_t hash, const dt_color_target_t *target)
{
  hash = dt_hash(hash, &target->type, sizeof(target->type));
  hash = dt_hash(hash, target->filename, strlen(target->filename));
  hash = dt_hash(hash, &target->intent, sizeof(target->intent));
  hash = dt_hash(hash, &target->bpc, sizeof(target->bpc));
  return dt_hash(hash, &target->peak, sizeof(target->peak));
}

dt_color_peaks_t dt_color_accepted_peaks(const dt_colorspaces_color_profile_t *profile)
{
  const float white = DT_HDR_REFERENCE_WHITE_NITS;
  const int transfer = profile ? dt_colorspaces_hdr_transfer(profile->type) : DT_HDR_NONE;
  // the peak of an HDR output is above white: at white it would be SDR
  if(transfer == DT_HDR_PQ)
    return (dt_color_peaks_t){ white + 1.0f, DT_HDR_PQ_PEAK_NITS, DT_HDR_DEFAULT_PEAK_NITS };
  if(transfer)
    return (dt_color_peaks_t){ DT_HDR_HLG_PEAK_NITS, DT_HDR_HLG_PEAK_NITS, DT_HDR_HLG_PEAK_NITS };
  if(dt_color_profile_is_linear_rgb(profile))
    return (dt_color_peaks_t){ white, DT_HDR_PQ_PEAK_NITS, white };
  return (dt_color_peaks_t){ white, white, white };
}

float dt_color_accept_peak(const dt_colorspaces_color_profile_t *profile, const float nits)
{
  const dt_color_peaks_t peaks = dt_color_accepted_peaks(profile);
  return nits >= peaks.min && nits <= peaks.max ? nits : peaks.preset;
}

gboolean dt_color_target_is_hdr(const dt_color_target_t *target)
{
  return target->peak > DT_HDR_REFERENCE_WHITE_NITS;
}

static gboolean _is_rgb(const dt_colorspaces_color_profile_t *profile)
{
  return profile && cmsGetColorSpace(profile->profile) == cmsSigRgbData;
}

static gboolean _is_cmyk(const dt_colorspaces_color_profile_t *profile)
{
  return profile && cmsGetColorSpace(profile->profile) == cmsSigCmykData;
}

static gboolean _is_matrix_rgb(const dt_colorspaces_color_profile_t *profile)
{
  return _is_rgb(profile)
         && dt_colorspaces_is_matrix_profile(profile->profile, LCMS_USED_AS_INPUT)
         && dt_colorspaces_is_matrix_profile(profile->profile, LCMS_USED_AS_OUTPUT);
}

gboolean dt_color_profile_is_linear_rgb(const dt_colorspaces_color_profile_t *profile)
{
  if(!_is_matrix_rgb(profile) || dt_colorspaces_hdr_transfer(profile->type)) return FALSE;
  const cmsHPROFILE icc = profile->profile;
  return cmsIsToneCurveLinear(cmsReadTag(icc, cmsSigRedTRCTag))
         && cmsIsToneCurveLinear(cmsReadTag(icc, cmsSigGreenTRCTag))
         && cmsIsToneCurveLinear(cmsReadTag(icc, cmsSigBlueTRCTag));
}

gboolean dt_color_profile_is_print(const dt_colorspaces_color_profile_t *profile)
{
  return _is_cmyk(profile)
         || (_is_rgb(profile) && cmsGetDeviceClass(profile->profile) == cmsSigOutputClass);
}

gboolean dt_color_profile_has_intents(const dt_colorspaces_color_profile_t *profile)
{
  return _is_cmyk(profile) || (_is_rgb(profile) && !_is_matrix_rgb(profile));
}

dt_color_target_t dt_color_export_target(void)
{
  dt_color_target_t target = {
    .type = dt_conf_get_int("plugins/lighttable/export/icctype"),
    .intent = CLAMP(dt_conf_get_int("plugins/lighttable/export/iccintent"), 0, DT_INTENT_LAST - 1),
    .bpc = dt_conf_get_bool("plugins/lighttable/export/black_point_compensation")
  };
  g_strlcpy(target.filename, dt_conf_get_string_const("plugins/lighttable/export/iccprofile"),
            sizeof(target.filename));
  target.peak = dt_color_accept_peak(
    dt_colorspaces_get_profile(target.type, target.filename, DT_PROFILE_DIRECTION_OUT),
    dt_conf_get_int("plugins/lighttable/export/target_peak_nits"));
  return target;
}

// other intents define their own black
static gboolean _compensates(const dt_color_target_t *target)
{
  return target->bpc && target->intent == DT_INTENT_RELATIVE_COLORIMETRIC;
}

void dt_color_delivery_resolve(dt_color_delivery_t *delivery,
                               const dt_color_target_t *image,
                               const dt_color_target_t *override)
{
  *delivery = (dt_color_delivery_t){ .target = override->type == DT_COLORSPACE_NONE ? *image : *override };
  dt_color_target_t *target = &delivery->target;
  delivery->profile = dt_colorspaces_get_profile(target->type, target->filename,
    DT_PROFILE_DIRECTION_OUT | DT_PROFILE_DIRECTION_DISPLAY | DT_PROFILE_DIRECTION_DISPLAY2);
  target->peak = dt_color_accept_peak(delivery->profile, target->peak);
  target->bpc = _compensates(target);
  if(_is_cmyk(delivery->profile))
    delivery->separation = (dt_color_conversion_t){ .profile = delivery->profile->profile,
                                                    .intent = target->intent, .bpc = target->bpc, .bits = 16 };
}

static cmsUInt32Number _conversion_format(const dt_color_conversion_t *conversion)
{
  return conversion->bits ? cmsFormatterForColorspaceOfProfile(conversion->profile, conversion->bits / 8, FALSE)
                          : TYPE_RGBA_FLT;
}

cmsHTRANSFORM dt_color_conversion_transform(cmsHPROFILE source,
                                            const cmsUInt32Number input_format,
                                            const dt_color_conversion_t *conversion)
{
  return cmsCreateTransform(source, input_format, conversion->profile, _conversion_format(conversion),
                            conversion->intent,
                            cmsFLAGS_NOCACHE | (conversion->bpc ? cmsFLAGS_BLACKPOINTCOMPENSATION : 0));
}

struct dt_color_gamut_t
{
  cmsHTRANSFORM to_device, to_lab;
  float scale;
};

dt_color_gamut_t *dt_color_gamut_new(cmsHPROFILE profile, const float margin)
{
  const dt_color_conversion_t device = { .profile = profile, .intent = DT_INTENT_RELATIVE_COLORIMETRIC, .bits = 16 };
  cmsHPROFILE lab = cmsCreateLab4Profile(NULL);
  dt_color_gamut_t *gamut = g_malloc0(sizeof(*gamut));
  gamut->to_device = dt_color_conversion_transform(lab, TYPE_LabA_FLT, &device);
  gamut->to_lab = cmsCreateTransform(profile, _conversion_format(&device), lab, TYPE_LabA_FLT,
                                     INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE);
  // a color fits a smaller volume where the volume holds the color moved
  // outwards from mid gray
  gamut->scale = 1.0f / (1.0f - 2.0f * margin);
  cmsCloseProfile(lab);
  if(gamut->to_device && gamut->to_lab) return gamut;
  dt_color_gamut_free(gamut);
  return NULL;
}

void dt_color_gamut_free(dt_color_gamut_t *gamut)
{
  if(!gamut) return;
  if(gamut->to_device) cmsDeleteTransform(gamut->to_device);
  if(gamut->to_lab) cmsDeleteTransform(gamut->to_lab);
  g_free(gamut);
}

void dt_color_gamut_check(const dt_color_gamut_t *gamut,
                          const float *const lab,
                          int8_t *const fits,
                          const size_t count)
{
  for(size_t start = 0; start < count; start += BLOCK)
  {
    const size_t n = MIN(count - start, BLOCK);
    float DT_ALIGNED_ARRAY wanted[4 * BLOCK], made[4 * BLOCK];
    uint16_t samples[4 * BLOCK];
    for(size_t k = 0; k < n; k++)
    {
      const float *const in = lab + 4 * (start + k);
      wanted[4*k] = 50.0f + (in[0] - 50.0f) * gamut->scale;
      wanted[4*k+1] = in[1] * gamut->scale;
      wanted[4*k+2] = in[2] * gamut->scale;
      wanted[4*k+3] = 0.0f;
    }
    cmsDoTransform(gamut->to_device, wanted, samples, n);
    cmsDoTransform(gamut->to_lab, samples, made, n);
    for(size_t k = 0; k < n; k++)
    {
      float delta = 0.0f;
      for(int c = 0; c < 3; c++) delta += sqf(wanted[4*k+c] - made[4*k+c]);
      if(!(delta <= sqf(ROUND_TRIP_DELTA_E))) fits[start + k] = DT_COLOR_TOO_SATURATED;
    }
  }
}

gboolean dt_color_printer_exceeds(const dt_colorspaces_color_profile_t *printer,
                                  const dt_colorspaces_color_profile_t *image)
{
  if(printer == image || !_is_rgb(printer) || !_is_rgb(image)) return FALSE;

  enum { STEPS = 9, COUNT = STEPS * STEPS * STEPS };
  uint16_t codes[4 * COUNT];
  for(int k = 0; k < COUNT; k++)
  {
    codes[4*k] = (k % STEPS) * 65535 / (STEPS - 1);
    codes[4*k+1] = (k / STEPS % STEPS) * 65535 / (STEPS - 1);
    codes[4*k+2] = (k / STEPS / STEPS) * 65535 / (STEPS - 1);
    codes[4*k+3] = 0;
  }
  dt_color_gamut_t *gamut = dt_color_gamut_new(image->profile, 0.0f);
  cmsHPROFILE lab_profile = cmsCreateLab4Profile(NULL);
  cmsHTRANSFORM to_lab = cmsCreateTransform(printer->profile, TYPE_RGBA_16, lab_profile, TYPE_LabA_FLT,
                                            INTENT_RELATIVE_COLORIMETRIC, 0);
  cmsCloseProfile(lab_profile);
  int outside = 0;
  if(gamut && to_lab)
  {
    float DT_ALIGNED_ARRAY lab[4 * COUNT];
    int8_t fits[COUNT] = { 0 };
    cmsDoTransform(to_lab, codes, lab, COUNT);
    dt_color_gamut_check(gamut, lab, fits, COUNT);
    for(int k = 0; k < COUNT; k++) outside += fits[k] != DT_COLOR_FITS;
  }
  if(to_lab) cmsDeleteTransform(to_lab);
  dt_color_gamut_free(gamut);
  // the corners of a volume alone do not matter to a picture
  return outside > COUNT / 20;
}

gboolean dt_color_device_available(const dt_colorspaces_color_profile_t *profile)
{
  if(!profile || profile->out_pos < 0) return FALSE;
  switch(profile->type)
  {
    // one entry for each set of primaries: a display's transfer function
    // does not change what it can show
    case DT_COLORSPACE_SRGB:
    case DT_COLORSPACE_ADOBERGB:
    case DT_COLORSPACE_DISPLAY_P3:
    case DT_COLORSPACE_LIN_REC2020:
      return TRUE;
    case DT_COLORSPACE_FILE:
      return _is_cmyk(profile) || _is_rgb(profile);
    default:
      return FALSE;
  }
}

gboolean dt_color_device_has_peak(const dt_colorspaces_color_profile_t *profile)
{
  return _is_matrix_rgb(profile) && !dt_color_profile_is_print(profile);
}

dt_color_conversion_t dt_color_device_conversion(const dt_colorspaces_color_profile_t *image,
                                                 const dt_colorspaces_color_profile_t *device,
                                                 const dt_color_target_t *target)
{
  if(image == device) return (dt_color_conversion_t){ 0 };
  return (dt_color_conversion_t){ .profile = device->profile, .intent = target->intent,
                              .bpc = _compensates(target), .bits = 16 };
}

dt_color_proof_t dt_color_proof_resolve(const dt_color_delivery_t *delivery,
                                        const dt_proof_settings_t *settings)
{
  dt_color_proof_t proof = { .medium = dt_color_profile_is_print(delivery->profile) };
  const dt_color_target_t *const device = &settings->device;
  if(device->type == DT_COLORSPACE_NONE || !delivery->profile) return proof;
  const dt_colorspaces_color_profile_t *const profile =
    dt_colorspaces_get_profile(device->type, device->filename, DT_PROFILE_DIRECTION_OUT);
  if(!dt_color_device_available(profile)) return proof;

  proof.profile = profile;
  proof.medium = dt_color_profile_is_print(profile);
  proof.paper = proof.medium && settings->paper;
  if(proof.medium)
    proof.conversion = dt_color_device_conversion(delivery->profile, profile, device);
  else if(dt_color_device_has_peak(profile))
    proof.headroom = device->peak / DT_HDR_REFERENCE_WHITE_NITS;
  else
  {
    const dt_color_target_t shown = { .intent = DT_INTENT_RELATIVE_COLORIMETRIC, .bpc = TRUE };
    proof.conversion = dt_color_device_conversion(delivery->profile, profile, &shown);
    proof.headroom = 1.0f;
  }
  return proof;
}

gboolean dt_color_proof_converts(const dt_color_delivery_t *delivery,
                                 const dt_color_proof_t *proof)
{
  return proof->profile || proof->medium || dt_color_profile_has_intents(delivery->profile);
}

int dt_color_proof_channels(const dt_color_delivery_t *delivery,
                            const dt_color_proof_t *proof)
{
  const cmsHPROFILE medium = proof->medium && proof->conversion.profile ? proof->conversion.profile
    : delivery->separation.profile ? delivery->separation.profile
    : proof->medium                ? delivery->profile->profile
                                   : NULL;
  return medium ? cmsChannelsOfColorSpace(cmsGetColorSpace(medium)) : 0;
}

static float _srgb_light(const float signal)
{
  return signal <= 0.04045f ? signal / 12.92f : powf((signal + 0.055f) / 1.055f, 2.4f);
}

// the primaries of ICC profiles are rounded to 2^-16
static dt_color_range_t _display_range(const float headroom, const float margin)
{
  dt_color_range_t range = { .tolerance = 8.0f / 65536.0f, .black = 1e-6f };
  for_three_channels(c)
  {
    range.low[c] = _srgb_light(margin);
    range.high[c] = headroom * _srgb_light(1.0f - margin);
  }
  return range;
}

typedef union _samples_t
{
  float DT_ALIGNED_ARRAY rgb[4 * BLOCK];
  uint16_t words[4 * BLOCK];
} _samples_t;

static inline uint16_t _word(const float value)
{
  return roundf(CLAMP(value, 0.0f, 1.0f) * 65535.0f);
}

struct dt_color_reproduction_t
{
  int transfer; // of the source, decoded before the first conversion
  // the steps in their order. the last one is to_view for the screen, and
  // to_seen for the readouts
  cmsHTRANSFORM to_ink, to_lab, to_device, to_light, to_screen, to_seen, to_view;
  dt_color_gamut_t *gamut; // of the device, for to_lab
  dt_color_range_t range;  // of the display, for to_light
  float headroom;
  int channels; // of the samples a press or a printer gets
  gboolean medium;
};

void dt_color_reproduction_free(dt_color_reproduction_t *r)
{
  if(!r) return;
  cmsHTRANSFORM steps[] = { r->to_ink, r->to_lab, r->to_device, r->to_light, r->to_screen, r->to_seen, r->to_view };
  for(size_t k = 0; k < G_N_ELEMENTS(steps); k++)
    if(steps[k]) cmsDeleteTransform(steps[k]);
  dt_color_gamut_free(r->gamut);
  free(r);
}

dt_color_reproduction_t *dt_color_reproduction_new(const dt_color_delivery_t *delivery,
                                                   const dt_color_proof_t *proof,
                                                   const dt_color_encoding_t *source,
                                                   cmsHPROFILE view,
                                                   const float margin)
{
  const gboolean separate = delivery->separation.profile != NULL;
  const gboolean convert = proof->conversion.profile != NULL;
  const gboolean display = dt_color_device_has_peak(proof->profile);
  dt_color_reproduction_t *r = calloc(1, sizeof(*r));
  r->transfer = dt_colorspaces_hdr_transfer(source->type);
  r->headroom = proof->headroom;
  r->channels = dt_color_proof_channels(delivery, proof);
  r->medium = proof->medium;
  // littlecms copies what it needs of a profile into a transform
  cmsHPROFILE light = r->transfer ? dt_colorspaces_linearize_profile(source->profile) : NULL;
  cmsHPROFILE screen = display ? dt_colorspaces_linearize_profile(proof->profile->profile) : NULL;
  gboolean ok = FALSE;
  if((r->transfer && !light) || (display && !screen)) goto done;

  // the profile and the format of the samples after each step
  cmsHPROFILE last = r->transfer ? light : source->profile;
  // the image output can be XYZ or Lab
  cmsUInt32Number format = cmsFormatterForColorspaceOfProfile(last, sizeof(float), TRUE) | EXTRA_SH(1);
  if(separate)
  {
    if(!(r->to_ink = dt_color_conversion_transform(last, format, &delivery->separation))) goto done;
    last = delivery->separation.profile;
    format = _conversion_format(&delivery->separation);
  }
  if(convert)
  {
    if(margin >= 0.0f)
    {
      cmsHPROFILE lab = cmsCreateLab4Profile(NULL);
      r->to_lab = cmsCreateTransform(last, format, lab, TYPE_LabA_FLT, INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE);
      cmsCloseProfile(lab);
      r->gamut = dt_color_gamut_new(proof->conversion.profile, margin);
      if(!r->to_lab || !r->gamut) goto done;
    }
    // a device gets integers
    if(!(r->to_device = dt_color_conversion_transform(last, separate ? format : TYPE_RGB_16, &proof->conversion))) goto done;
    last = proof->conversion.profile;
    format = _conversion_format(&proof->conversion);
  }
  else if(display)
  {
    // the real black of ink fits any display. compensated, a tinted one is
    // below zero in a channel
    if(margin >= 0.0f
       && !(r->to_light = cmsCreateTransform(last, format, screen, TYPE_RGBA_FLT,
                                             INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE))) goto done;
    if(!(r->to_screen = cmsCreateTransform(last, format, screen, TYPE_RGBA_FLT,
                                           INTENT_RELATIVE_COLORIMETRIC,
                                           cmsFLAGS_NOCACHE | cmsFLAGS_BLACKPOINTCOMPENSATION))) goto done;
    r->range = _display_range(proof->headroom, MAX(margin, 0.0f));
    last = screen;
    format = TYPE_RGBA_FLT;
  }
  // colorimetric: white is 100%, and black stays at its real level
  r->to_seen = cmsCreateTransform(last, format, view, TYPE_RGBA_FLT, INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE);
  // the screen's white and black stand for the device's, or show paper as it is
  r->to_view = cmsCreateTransform(last, format, view, TYPE_RGBA_FLT,
    proof->paper ? INTENT_ABSOLUTE_COLORIMETRIC : INTENT_RELATIVE_COLORIMETRIC,
    cmsFLAGS_NOCACHE | (proof->paper ? 0 : cmsFLAGS_BLACKPOINTCOMPENSATION));
  ok = r->to_seen && r->to_view;

done:
  dt_colorspaces_cleanup_profile(light);
  dt_colorspaces_cleanup_profile(screen);
  if(ok) return r;
  dt_color_reproduction_free(r);
  return NULL;
}

// into the view, with nothing left in the fourth channel
static void _to_view(cmsHTRANSFORM transform, const void *const samples, float *const rgba, const size_t n)
{
  cmsDoTransform(transform, samples, rgba, n);
  for(size_t k = 0; k < n; k++) rgba[4*k+3] = 1.0f;
}

static void _reproduce_block(const dt_color_reproduction_t *const r,
                             float *const pixels,
                             float *const seen,
                             float *const sent,
                             int8_t *const fits,
                             const size_t n)
{
  if(r->transfer)
    for(size_t k = 0; k < n; k++) dt_hdr_decode(pixels + 4*k, r->transfer);

  _samples_t inks, device;
  const void *samples = pixels;
  if(r->to_ink)
  {
    cmsDoTransform(r->to_ink, samples, inks.words, n);
    samples = inks.words;
  }
  if(fits && r->to_lab)
  {
    float DT_ALIGNED_ARRAY exported[4 * BLOCK];
    cmsDoTransform(r->to_lab, samples, exported, n);
    dt_color_gamut_check(r->gamut, exported, fits, n);
  }
  if(r->to_device)
  {
    uint16_t words[3 * BLOCK];
    if(!r->to_ink)
    {
      for(size_t k = 0; k < n; k++)
        for_three_channels(c) words[3*k+c] = _word(pixels[4*k+c]);
      samples = words;
    }
    cmsDoTransform(r->to_device, samples, device.words, n);
    samples = device.words;
  }

  // ink on paper, before a display shows it
  if(sent && r->channels)
  {
    // without a medium, the device is a display after a press
    const uint16_t *const words = r->to_device && r->medium ? device.words : inks.words;
    for(size_t k = 0; k < n; k++)
      for(int c = 0; c < 4; c++)
        sent[4*k+c] = c >= r->channels ? 0.0f
          : r->to_ink || r->to_device ? words[r->channels*k+c] / 65535.0f : pixels[4*k+c];
  }

  if(fits && r->to_light)
  {
    float DT_ALIGNED_ARRAY light[4 * BLOCK];
    cmsDoTransform(r->to_light, samples, light, n);
    for(size_t k = 0; k < n; k++)
    {
      const dt_color_fit_t fit = dt_color_range_fit(light + 4*k, &r->range);
      if(fit != DT_COLOR_FITS) fits[k] = fit;
    }
  }
  if(r->to_screen)
  {
    cmsDoTransform(r->to_screen, samples, device.rgb, n);
    for(size_t k = 0; k < n; k++)
      for_three_channels(c) device.rgb[4*k+c] = CLAMP(device.rgb[4*k+c], 0.0f, r->headroom);
    samples = device.rgb;
  }

  // the source of the last conversion can be pixels itself
  float DT_ALIGNED_ARRAY shown[4 * BLOCK];
  if(seen) _to_view(r->to_seen, samples, seen, n);
  _to_view(r->to_view, samples, shown, n);
  memcpy(pixels, shown, 4 * n * sizeof(float));
}

void dt_color_reproduction_run(const dt_color_reproduction_t *reproduction,
                               float *const rgba,
                               const dt_color_readout_t *readout,
                               const size_t count)
{
  DT_OMP_FOR()
  for(size_t start = 0; start < count; start += BLOCK)
    _reproduce_block(reproduction, rgba + 4 * start,
                     readout->seen ? readout->seen + 4 * start : NULL,
                     readout->samples ? readout->samples + 4 * start : NULL,
                     readout->fits ? readout->fits + start : NULL,
                     MIN(count - start, BLOCK));
}

// one line of the settings file for each device
static char *_device_key(const dt_colorspaces_color_profile_t *profile)
{
  char *key = profile->type == DT_COLORSPACE_FILE
    ? g_strdup_printf("ui_last/color/proof/%s", profile->filename)
    : g_strdup_printf("ui_last/color/proof/%d", profile->type);
  return g_strdelimit(key, "=\n\r", '_');
}

dt_color_target_t dt_color_proof_recall(const dt_colorspaces_color_profile_t *profile)
{
  dt_color_target_t device = { .type = profile->type, .intent = DT_INTENT_RELATIVE_COLORIMETRIC,
                               .bpc = TRUE, .peak = DT_HDR_REFERENCE_WHITE_NITS };
  g_strlcpy(device.filename, profile->filename, sizeof(device.filename));
  g_autofree char *key = _device_key(profile);
  int intent, bpc, nits;
  if(dt_conf_key_exists(key)
     && sscanf(dt_conf_get_string_const(key), "%d %d %d", &intent, &bpc, &nits) == 3
     && intent >= 0 && intent < DT_INTENT_LAST)
  {
    device.intent = intent;
    device.bpc = bpc != 0;
    device.peak = CLAMP(nits, DT_HDR_REFERENCE_WHITE_NITS, DT_HDR_PQ_PEAK_NITS);
  }
  return device;
}

void dt_color_proof_init(dt_colorspaces_t *cp)
{
  g_mutex_init(&cp->proof_mutex);
  dt_proof_settings_t *const proof = cp->proof = g_malloc0(sizeof(*proof));
  proof->device = DT_COLOR_TARGET_NONE;
  cp->proofing = FALSE;
  const int type = dt_conf_get_int("ui_last/color/proof_device_type");
  const char *filename = dt_conf_get_string_const("ui_last/color/proof_device_filename");
  for(const GList *l = cp->profiles; l && type != DT_COLORSPACE_NONE; l = g_list_next(l))
  {
    const dt_colorspaces_color_profile_t *p = l->data;
    if(p->type == type && (type != DT_COLORSPACE_FILE || !strcmp(p->filename, filename))
       && dt_color_device_available(p))
    {
      proof->device = dt_color_proof_recall(p);
      break;
    }
  }
}

void dt_color_proof_cleanup(dt_colorspaces_t *cp)
{
  g_free(cp->proof);
  g_mutex_clear(&cp->proof_mutex);
}

dt_proof_settings_t dt_color_proof_selected(dt_colorspaces_t *cp)
{
  g_mutex_lock(&cp->proof_mutex);
  const dt_proof_settings_t settings = *cp->proof;
  g_mutex_unlock(&cp->proof_mutex);
  return settings;
}

gboolean dt_color_proof_enabled(dt_colorspaces_t *cp)
{
  g_mutex_lock(&cp->proof_mutex);
  const gboolean enabled = cp->proofing;
  g_mutex_unlock(&cp->proof_mutex);
  return enabled;
}

dt_proof_settings_t dt_color_proof_snapshot(dt_colorspaces_t *cp)
{
  g_mutex_lock(&cp->proof_mutex);
  const dt_proof_settings_t settings = cp->proofing ? *cp->proof : DT_PROOF_NONE;
  g_mutex_unlock(&cp->proof_mutex);
  return settings;
}

void dt_color_proof_select(dt_colorspaces_t *cp,
                           const dt_proof_settings_t *settings,
                           const gboolean enabled)
{
  const dt_color_target_t *const device = &settings->device;
  g_mutex_lock(&cp->proof_mutex);
  *cp->proof = *settings;
  cp->proofing = enabled && device->type != DT_COLORSPACE_NONE;
  g_mutex_unlock(&cp->proof_mutex);

  const dt_colorspaces_color_profile_t *const profile = device->type == DT_COLORSPACE_NONE ? NULL
    : dt_colorspaces_get_profile(device->type, device->filename, DT_PROFILE_DIRECTION_OUT);
  if(!profile) return;
  dt_conf_set_int("ui_last/color/proof_device_type", device->type);
  dt_conf_set_string("ui_last/color/proof_device_filename", device->filename);
  g_autofree char *key = _device_key(profile);
  g_autofree char *value = g_strdup_printf("%d %d %d", device->intent, device->bpc, (int)roundf(device->peak));
  dt_conf_set_string(key, value);
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
