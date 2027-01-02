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

#include "common/colorspaces.h"
#include "common/dttypes.h"
#include "common/hdr-transfer.h"

/* how the colors of a finished picture reach a file, a device and the screen.
 * light is relative to reference white, 1.0. nits, 203 at reference white,
 * are for parameters and the interface */

// a profile and all that is chosen with it: the image output of an edit, the
// one that replaces it for an export, or the device of a soft proof. it is
// passed on as a whole, never merged with another one
typedef struct dt_color_target_t
{
  dt_colorspaces_color_profile_type_t type; // DT_COLORSPACE_NONE: no target
  char filename[DT_IOP_COLOR_ICC_LEN];
  dt_iop_color_intent_t intent;
  gboolean bpc;
  float peak; // nits
} dt_color_target_t;

#define DT_COLOR_TARGET_NONE ((dt_color_target_t){ .type = DT_COLORSPACE_NONE })

dt_hash_t dt_color_target_hash(dt_hash_t hash, const dt_color_target_t *target);

// the target peaks a profile can have. min is max where the profile alone
// decides it
typedef struct dt_color_peaks_t
{
  float min, max, preset; // nits
} dt_color_peaks_t;

dt_color_peaks_t dt_color_accepted_peaks(const dt_colorspaces_color_profile_t *profile);
// nits if the profile accepts it, else its preset. no target is made
// without this, so its peak and its profile always agree
float dt_color_accept_peak(const dt_colorspaces_color_profile_t *profile, float nits);

gboolean dt_color_target_is_hdr(const dt_color_target_t *target);

gboolean dt_color_profile_is_linear_rgb(const dt_colorspaces_color_profile_t *profile);
// the profile describes paper, or ink on it
gboolean dt_color_profile_is_print(const dt_colorspaces_color_profile_t *profile);
// the conversion to the profile depends on the intent
gboolean dt_color_profile_has_intents(const dt_colorspaces_color_profile_t *profile);

// the conversion to a device or a CMYK output. CMYK samples are ink
// amounts, never RGBA, even though both take four words per pixel
typedef struct dt_color_conversion_t
{
  cmsHPROFILE profile;
  dt_iop_color_intent_t intent;
  gboolean bpc;
  int bits; // integer codes, or zero for float RGB
} dt_color_conversion_t;

cmsHTRANSFORM dt_color_conversion_transform(cmsHPROFILE source,
                                            cmsUInt32Number input_format,
                                            const dt_color_conversion_t *conversion);

// what the export panel replaces the image output by
dt_color_target_t dt_color_export_target(void);

// the output a pipe works for
typedef struct dt_color_delivery_t
{
  dt_color_target_t target;
  const dt_colorspaces_color_profile_t *profile; // NULL if it is missing
  // the last step to a CMYK output, after the modules that compose in RGB
  dt_color_conversion_t separation;
} dt_color_delivery_t;

// override replaces image unless its type is DT_COLORSPACE_NONE
void dt_color_delivery_resolve(dt_color_delivery_t *delivery,
                               const dt_color_target_t *image,
                               const dt_color_target_t *override);

/* the volume of an RGB encoding, for colors in its linear light. low and
 * high are the light of the lowest and the highest signal it holds. a margin
 * moves both signals inwards */
typedef struct dt_color_range_t
{
  dt_aligned_pixel_t low, high;
  // rounding of the primaries in an ICC profile, relative to the color, and
  // of black in float Lab
  float tolerance, black;
  int transfer; // HLG's range is in scene light
} dt_color_range_t;

// negative, so that a pixel's fourth channel can carry it from colorout to
// the end of the pipe: masks are not. see _carries_marks() in pixelpipe_hb.c
typedef enum dt_color_fit_t
{
  DT_COLOR_FITS = 0,
  DT_COLOR_TOO_BRIGHT = -1,
  DT_COLOR_TOO_DARK = -2,
  DT_COLOR_TOO_SATURATED = -3, // or not in an ICC volume, whatever the reason
} dt_color_fit_t;

// from the fourth channel. scaling after colorout filters it, so that a
// mark overshoots, or changes its kind at an edge
static inline dt_color_fit_t dt_color_fit_read(const float carried)
{
  return (dt_color_fit_t)roundf(CLAMP(carried, (float)DT_COLOR_TOO_SATURATED, (float)DT_COLOR_FITS));
}

// keep in sync with color_range_fit() in data/kernels/basic.cl
static inline dt_color_fit_t dt_color_range_fit(const float *const rgb,
                                                const dt_color_range_t *const range)
{
  float scale = 1.0f;
  if(range->transfer == DT_HDR_HLG_REC2020 || range->transfer == DT_HDR_HLG_P3)
  {
    const float positive[3] = { MAX(rgb[0], 0.0f), MAX(rgb[1], 0.0f), MAX(rgb[2], 0.0f) };
    const float luminance = dt_hdr_hlg_luminance(positive, range->transfer);
    if(luminance > 0.0f) scale = dt_hdr_hlg_scene_scale(luminance);
  }
  const float slack = range->tolerance * MAX(MAX(MAX(rgb[0], rgb[1]), rgb[2]), 0.0f) + range->black;
  int low = 0;
  for(int c = 0; c < 3; c++)
  {
    if(rgb[c] * scale > range->high[c] * (1.0f + range->tolerance)) return DT_COLOR_TOO_BRIGHT;
    low += rgb[c] * scale < range->low[c] - slack;
  }
  return low == 3 ? DT_COLOR_TOO_DARK : low ? DT_COLOR_TOO_SATURATED : DT_COLOR_FITS;
}

// a printer makes many colors that an image in another RGB profile cannot hold
gboolean dt_color_printer_exceeds(const dt_colorspaces_color_profile_t *printer,
                                  const dt_colorspaces_color_profile_t *image);

/* the volume of an ICC profile, known only by a colorimetric round trip */
typedef struct dt_color_gamut_t dt_color_gamut_t;

dt_color_gamut_t *dt_color_gamut_new(cmsHPROFILE profile, float margin);
void dt_color_gamut_free(dt_color_gamut_t *gamut);
// fits takes DT_COLOR_TOO_SATURATED for each Lab color outside, and keeps
// what it has for the others
void dt_color_gamut_check(const dt_color_gamut_t *gamut,
                          const float *lab,
                          int8_t *fits,
                          size_t count);

// what a soft proof is set to
typedef struct dt_proof_settings_t
{
  dt_color_target_t device; // DT_COLORSPACE_NONE: no proof
  gboolean paper;           // show paper white and black as they are
} dt_proof_settings_t;

#define DT_PROOF_NONE ((dt_proof_settings_t){ .device = DT_COLOR_TARGET_NONE })

// a proof can show the profile as a display or a printer
gboolean dt_color_device_available(const dt_colorspaces_color_profile_t *profile);
// a display that can have any peak. tables describe it up to white only
gboolean dt_color_device_has_peak(const dt_colorspaces_color_profile_t *profile);
// the conversion from an image to a device, for the print and its proof
// alike. none for an image in the device's own profile: a second pass
// through its tables changes the codes
dt_color_conversion_t dt_color_device_conversion(const dt_colorspaces_color_profile_t *image,
                                                 const dt_colorspaces_color_profile_t *device,
                                                 const dt_color_target_t *target);

/* from the exported image to the screen, resolved for one pipe */
typedef struct dt_color_proof_t
{
  const dt_colorspaces_color_profile_t *profile; // the device, NULL without a proof
  dt_color_conversion_t conversion;              // to a printer or through a display's tables, if any
  float headroom;                                // a display's peak, zero for a printer
  gboolean medium;                               // the last samples are for paper
  gboolean paper;
} dt_color_proof_t;

dt_color_proof_t dt_color_proof_resolve(const dt_color_delivery_t *delivery,
                                        const dt_proof_settings_t *settings);
// the screen shows other values than the output encoding's own
gboolean dt_color_proof_converts(const dt_color_delivery_t *delivery,
                                 const dt_color_proof_t *proof);
// of the values a printer or a press gets, zero without either
int dt_color_proof_channels(const dt_color_delivery_t *delivery,
                            const dt_color_proof_t *proof);

/* the conversion of the exported image to what the device shows of it, in
 * the profile view. source is what the pixels are in. margin is that of the
 * gamut warning, negative without one. NULL if a profile cannot be used */
typedef struct dt_color_reproduction_t dt_color_reproduction_t;

dt_color_reproduction_t *dt_color_reproduction_new(const dt_color_delivery_t *delivery,
                                                   const dt_color_proof_t *proof,
                                                   const dt_color_encoding_t *source,
                                                   cmsHPROFILE view,
                                                   float margin);
void dt_color_reproduction_free(dt_color_reproduction_t *reproduction);

// what else to take from the way to the screen, each NULL if not needed
typedef struct dt_color_readout_t
{
  float *seen;    // what the device makes, in the view profile, to measure
  float *samples; // the values sent to the medium, four floats per pixel
  int8_t *fits;   // adds the dt_color_fit_t of the device. needs a margin
} dt_color_readout_t;

void dt_color_reproduction_run(const dt_color_reproduction_t *reproduction,
                               float *rgba,
                               const dt_color_readout_t *readout,
                               size_t count);

// the proof of the darkroom. the interface sets it, pipes take a snapshot
void dt_color_proof_init(dt_colorspaces_t *cp);
void dt_color_proof_cleanup(dt_colorspaces_t *cp);
// what is selected, whether or not it is on
dt_proof_settings_t dt_color_proof_selected(dt_colorspaces_t *cp);
gboolean dt_color_proof_enabled(dt_colorspaces_t *cp);
dt_proof_settings_t dt_color_proof_snapshot(dt_colorspaces_t *cp);
// remembers the settings of the device
void dt_color_proof_select(dt_colorspaces_t *cp,
                           const dt_proof_settings_t *settings,
                           gboolean enabled);
// a device with the settings it had last
dt_color_target_t dt_color_proof_recall(const dt_colorspaces_color_profile_t *profile);

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
