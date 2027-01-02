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

#include "bauhaus/bauhaus.h"
#include "common/darktable.h"
#include "common/exif.h"
#include "control/conf.h"
#include "control/control.h"
#include "imageio/imageio_common.h"
#include "imageio/imageio_module.h"
#include "imageio/format/heif.h"
#ifdef HAVE_HEIF_GAIN_MAP
#include "imageio/format/heif_apple.h"
#endif
#include "imageio/format/imageio_format_api.h"

#include <glib/gstdio.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include <libheif/heif.h>

DT_MODULE(2)

typedef enum
{
  HEIF_LOSSLESS = 0,
  HEIF_LOSSY = 1
} compression_type_t;

typedef enum dt_imageio_heif_subsample_t
{
  DT_SUBSAMPLE_AUTO,
  DT_SUBSAMPLE_444,
  DT_SUBSAMPLE_422,
  DT_SUBSAMPLE_420
} dt_imageio_heif_subsample_t;

typedef struct dt_imageio_heif_gui_t
{
  GtkWidget *bit_depth;
  GtkWidget *quality;
  GtkWidget *compression_type;
  GtkWidget *subsample;
#ifdef HAVE_HEIF_GAIN_MAP
  GtkWidget *gainmap;
#endif
} dt_imageio_heif_gui_t;

void init(dt_imageio_module_format_t *self)
{
  // Let's check if we can get the job done. First, we check whether
  // libheif supports any encoding, and if it does, whether the HEVC
  // is supported. While the latter check alone would suffice, we do
  // both to indicate the exact cause of the failure in the log.
  // If libheif doesn't give us the support we need, we will disable
  // the export module for this format, rather than lazily handling
  // errors during the actual export process.

  // The user might not have intended to export to HEIF at all, so let's
  // avoid spamming the log every time the export module is initialized;
  // we should only report the issue when debugging information is
  // requested via the DT_DEBUG_IMAGEIO channel.

#if LIBHEIF_HAVE_VERSION(1, 15, 0)
  int num_encoders =
    heif_get_encoder_descriptors(heif_compression_undefined,
                                 NULL,
                                 NULL,
                                 0);
#else
  int num_encoders =
    heif_context_get_encoder_descriptors(NULL,
                                         heif_compression_undefined,
                                         NULL,
                                         NULL,
                                         0);
#endif
  if(num_encoders == 0)
  {
    dt_print(DT_DEBUG_IMAGEIO,
             "[heif_export] libheif doesn't support encoding. "
             "You might need to install separate codec packages for libheif.");
    self->ready = FALSE;
    return;
  }

  // If we add support for the AV1 codec (thereby enabling export to the AVIF
  // format via libheif), we can relax the strict requirement for the HEVC.
  // If only AV1 is available, we could simply change the label in the export
  // module's format field to, for example, "AVIF via libheif".
#if LIBHEIF_HAVE_VERSION(1, 15, 0)
  num_encoders =
    heif_get_encoder_descriptors(heif_compression_HEVC,
                                 NULL,
                                 NULL,
                                 0);
#else
  num_encoders =
    heif_context_get_encoder_descriptors(NULL,
                                         heif_compression_HEVC,
                                         NULL,
                                         NULL,
                                         0);
#endif
  if(num_encoders == 0)
  {
    dt_print(DT_DEBUG_IMAGEIO,
             "[heif_export] libheif doesn't support H.265/HEVC encoding. "
             "You might need to install additional package with this codec "
             "or enable third-party repository if your distro refuses to "
             "support this encoding.");
    self->ready = FALSE;
    return;
  }

#ifdef USE_LUA
  luaA_struct(darktable.lua_state.state, dt_imageio_heif_t);

  dt_lua_register_module_member(darktable.lua_state.state,
                                self,
                                dt_imageio_heif_t,
                                bit_depth,
                                int);

  dt_lua_register_module_member(darktable.lua_state.state,
                                self,
                                dt_imageio_heif_t,
                                quality,
                                int);

  dt_lua_register_module_member(darktable.lua_state.state,
                                self,
                                dt_imageio_heif_t,
                                compression_type,
                                int);

  // subsample
  luaA_enum(darktable.lua_state.state, enum dt_imageio_heif_subsample_t);
  luaA_enum_value(darktable.lua_state.state,
                  enum dt_imageio_heif_subsample_t,
                  DT_SUBSAMPLE_AUTO);
  luaA_enum_value(darktable.lua_state.state,
                  enum dt_imageio_heif_subsample_t,
                  DT_SUBSAMPLE_444);
  luaA_enum_value(darktable.lua_state.state,
                  enum dt_imageio_heif_subsample_t,
                  DT_SUBSAMPLE_422);
  luaA_enum_value(darktable.lua_state.state,
                  enum dt_imageio_heif_subsample_t,
                  DT_SUBSAMPLE_420);
  dt_lua_register_module_member(darktable.lua_state.state,
                                self,
                                dt_imageio_heif_t,
                                subsample,
                                enum dt_imageio_heif_subsample_t);
#ifdef HAVE_HEIF_GAIN_MAP
  dt_lua_register_module_member(darktable.lua_state.state, self, dt_imageio_heif_t, gainmap, bool);
#endif
#endif
}

void cleanup(dt_imageio_module_format_t *self)
{
}

static gboolean _set_nclx_profile(struct heif_color_profile_nclx *nclx_profile,
                                  const dt_colorspaces_color_profile_type_t type)
{
  switch(type)
  {
  case DT_COLORSPACE_SRGB:
    nclx_profile->color_primaries = heif_color_primaries_ITU_R_BT_709_5; // 1
    nclx_profile->transfer_characteristics = heif_transfer_characteristic_IEC_61966_2_1; // 13
    nclx_profile->matrix_coefficients = heif_matrix_coefficients_ITU_R_BT_709_5; // 1
    break;
  case DT_COLORSPACE_REC709:
    nclx_profile->color_primaries = heif_color_primaries_ITU_R_BT_709_5; // 1
    nclx_profile->transfer_characteristics = heif_transfer_characteristic_ITU_R_BT_709_5; // 1
    nclx_profile->matrix_coefficients = heif_matrix_coefficients_ITU_R_BT_709_5; // 1
    break;
  case DT_COLORSPACE_LIN_REC709:
    nclx_profile->color_primaries = heif_color_primaries_ITU_R_BT_709_5; // 1
    nclx_profile->transfer_characteristics = heif_transfer_characteristic_linear; // 8
    nclx_profile->matrix_coefficients = heif_matrix_coefficients_ITU_R_BT_709_5; // 1
    break;
  case DT_COLORSPACE_LIN_REC2020:
    nclx_profile->color_primaries = heif_color_primaries_ITU_R_BT_2020_2_and_2100_0; // 9
    nclx_profile->transfer_characteristics = heif_transfer_characteristic_linear; // 8
    nclx_profile->matrix_coefficients = heif_matrix_coefficients_ITU_R_BT_2020_2_non_constant_luminance; // 9
    break;
  case DT_COLORSPACE_PQ_REC2020:
    nclx_profile->color_primaries = heif_color_primaries_ITU_R_BT_2020_2_and_2100_0; // 9
    nclx_profile->transfer_characteristics = heif_transfer_characteristic_ITU_R_BT_2100_0_PQ; // 16
    nclx_profile->matrix_coefficients = heif_matrix_coefficients_ITU_R_BT_2020_2_non_constant_luminance; // 9
    break;
  case DT_COLORSPACE_HLG_REC2020:
    nclx_profile->color_primaries = heif_color_primaries_ITU_R_BT_2020_2_and_2100_0; // 9
    nclx_profile->transfer_characteristics = heif_transfer_characteristic_ITU_R_BT_2100_0_HLG; // 18
    nclx_profile->matrix_coefficients = heif_matrix_coefficients_ITU_R_BT_2020_2_non_constant_luminance; // 9
    break;
  case DT_COLORSPACE_PQ_P3:
    nclx_profile->color_primaries = heif_color_primaries_SMPTE_EG_432_1; // 12
    nclx_profile->transfer_characteristics = heif_transfer_characteristic_ITU_R_BT_2100_0_PQ; // 16
    nclx_profile->matrix_coefficients = heif_matrix_coefficients_ITU_R_BT_2020_2_non_constant_luminance; // 9
    break;
  case DT_COLORSPACE_HLG_P3:
    nclx_profile->color_primaries = heif_color_primaries_SMPTE_EG_432_1; // 12
    nclx_profile->transfer_characteristics = heif_transfer_characteristic_ITU_R_BT_2100_0_HLG; // 18
    nclx_profile->matrix_coefficients = heif_matrix_coefficients_ITU_R_BT_601_6; // 6
    break;
  case DT_COLORSPACE_DISPLAY_P3:
    nclx_profile->color_primaries = heif_color_primaries_SMPTE_EG_432_1; // 12
    nclx_profile->transfer_characteristics = heif_transfer_characteristic_IEC_61966_2_1; // 13
    nclx_profile->matrix_coefficients = heif_matrix_coefficients_chromaticity_derived_non_constant_luminance; // 12
    break;
  default:
    return FALSE;
  }
  return TRUE;
}

static struct heif_error _configure_encoder(struct heif_encoder *encoder,
                                            const dt_imageio_heif_t *d)
{
  const gboolean lossless = d->compression_type == HEIF_LOSSLESS;
  struct heif_error err = heif_encoder_set_lossless(encoder, lossless);
  if(err.code != heif_error_Ok) return err;

  if(!lossless)
  {
    err = heif_encoder_set_lossy_quality(encoder, d->quality);
    if(err.code != heif_error_Ok) return err;
  }

  // lossless RGB needs all three channels at full resolution
  const char *chroma = "444";
  switch(lossless ? DT_SUBSAMPLE_444 : d->subsample)
  {
    case DT_SUBSAMPLE_AUTO:
      // ImageIO on macOS decodes 12-bit 4:2:2 and 4:4:4 HEIC to black
      chroma = d->bit_depth == 12 ? "420" : d->quality > 90 ? "444" : d->quality > 80 ? "422" : "420";
      break;
    case DT_SUBSAMPLE_444:
      break;
    case DT_SUBSAMPLE_422:
      chroma = "422";
      break;
    case DT_SUBSAMPLE_420:
      chroma = "420";
      break;
  }
  return heif_encoder_set_parameter_string(encoder, "chroma", chroma);
}

static int _gainmap_error(const char *message)
{
  dt_print(DT_DEBUG_ALWAYS, "[heif export] %s", message);
  dt_control_log("%s", message);
  return 1;
}

static const char *_gainmap_unavailable(const int compression_type, const int bit_depth)
{
#ifdef HAVE_HEIF_GAIN_MAP
  if(dt_heif_gainmap_supported())
  {
    if(compression_type == HEIF_LOSSY && (bit_depth == 8 || bit_depth == 10))
      return NULL;
    return _("choose lossy compression and 8 or 10 bits for an HEIC gain map");
  }
#endif
  return _("this system cannot export HEIC with a gain map");
}

int write_image(dt_imageio_module_data_t *data,
                const char *filename,
                const void *in_tmp, // ptr to input image buf
                dt_colorspaces_color_profile_type_t icc_type,
                const char *icc_filename,
                void *exif,
                int exif_len,
                dt_imgid_t imgid,
                int num,
                int total,
                struct dt_dev_pixelpipe_t *pipe,
                const gboolean export_masks)
{
  const dt_imageio_heif_t *d = (const dt_imageio_heif_t *)data;
  const int width = d->global.width;
  const int height = d->global.height;
  const dt_colorspaces_color_profile_t *cp =
    dt_colorspaces_get_output_profile(imgid, icc_type, icc_filename);
  if(!cp || width <= 0 || height <= 0) return 1;
  if(d->gainmap)
  {
    const char *reason = _gainmap_unavailable(d->compression_type, d->bit_depth);
    if(reason) return _gainmap_error(reason);
#ifdef HAVE_HEIF_GAIN_MAP
    if(cp->type != DT_COLORSPACE_SRGB && cp->type != DT_COLORSPACE_DISPLAY_P3)
      return _gainmap_error(_("choose sRGB or Display P3 for the gain map base image"));
    if(!in_tmp || !d->hdr || !d->hdr->pixels)
      return _gainmap_error(_("missing image data for the HEIC gain map"));

    const gboolean metadata = exif && exif_len > 0;
    char *xmp = metadata ? dt_exif_xmp_read_string(imgid) : NULL;
    const float headroom = fmaxf(1.0f, d->hdr->max_cll / DT_HDR_REFERENCE_WHITE_NITS);
    const bool written = dt_heif_write_gainmap(filename, in_tmp, d->hdr->pixels, headroom,
                                               width, height, d->bit_depth, d->quality,
                                               cp->type == DT_COLORSPACE_DISPLAY_P3,
                                               metadata ? exif : NULL, metadata ? exif_len : 0, xmp);
    g_free(xmp);
    return written ? 0 : _gainmap_error(_("could not write the HEIC gain map"));
#endif
  }
  if(d->bit_depth != 8 && d->bit_depth != 10 && d->bit_depth != 12)
  {
    dt_print(DT_DEBUG_ALWAYS, "[heif export] unsupported bit depth: %d", d->bit_depth);
    return 1;
  }
  const int bit_depth = dt_imageio_hdr_depth(cp->type, d->bit_depth);
  dt_print(DT_DEBUG_IMAGEIO, "[heif export] %s, %d bit",
           dt_colorspaces_get_name(cp->type, icc_filename), bit_depth);

  int rc = 1;
  struct heif_context *context = NULL;
  struct heif_encoder *encoder = NULL;
  struct heif_image *image = NULL;
  struct heif_color_profile_nclx *nclx_profile = NULL;
  struct heif_encoding_options *options = NULL;
  struct heif_image_handle *handle = NULL;
  uint8_t *icc_profile_data = NULL;

  const enum heif_chroma chroma = bit_depth == 8 ? heif_chroma_interleaved_RGB
    : G_BYTE_ORDER == G_LITTLE_ENDIAN ? heif_chroma_interleaved_RRGGBB_LE
                                      : heif_chroma_interleaved_RRGGBB_BE;
  struct heif_error err = heif_image_create(width, height, heif_colorspace_RGB, chroma, &image);
  if(err.code != heif_error_Ok) goto cleanup;

  err = heif_image_add_plane(image, heif_channel_interleaved, width, height, bit_depth);
  if(err.code != heif_error_Ok) goto cleanup;

  int stride = 0;
  uint8_t *pixels = heif_image_get_plane(image, heif_channel_interleaved, &stride);
  if(stride <= 0 || !dt_imageio_pack_rgb(in_tmp, pixels, stride, width, height, bit_depth))
  {
    dt_print(DT_DEBUG_ALWAYS, "[heif export] invalid RGB buffer for %s", filename);
    goto cleanup;
  }

  nclx_profile = heif_nclx_color_profile_alloc();
  if(!nclx_profile) goto allocation_failed;

  const gboolean need_to_embed_icc = !_set_nclx_profile(nclx_profile, cp->type);
  if(need_to_embed_icc)
  {
    uint32_t icc_profile_len = 0;
    if(!cmsSaveProfileToMem(cp->profile, NULL, &icc_profile_len) || !icc_profile_len)
    {
      dt_print(DT_DEBUG_ALWAYS, "[heif export] invalid ICC profile");
      goto cleanup;
    }
    icc_profile_data = malloc(icc_profile_len);
    if(!icc_profile_data) goto allocation_failed;
    if(!cmsSaveProfileToMem(cp->profile, icc_profile_data, &icc_profile_len))
    {
      dt_print(DT_DEBUG_ALWAYS, "[heif export] failed to write ICC profile");
      goto cleanup;
    }
    err = heif_image_set_raw_color_profile(image, "prof", icc_profile_data, icc_profile_len);
    if(err.code != heif_error_Ok) goto cleanup;
  }

  // keep RGB samples unchanged in lossless mode, including with a custom ICC profile
  if(d->compression_type == HEIF_LOSSLESS)
    nclx_profile->matrix_coefficients = heif_matrix_coefficients_RGB_GBR;
  if(!need_to_embed_icc || d->compression_type == HEIF_LOSSLESS)
  {
    err = heif_image_set_nclx_color_profile(image, nclx_profile);
    if(err.code != heif_error_Ok) goto cleanup;
  }

#if LIBHEIF_HAVE_VERSION(1, 15, 0)
  /*
   * HDR10 content light level (clli) metadata.
   *
   * For PQ (SMPTE ST 2084) output the float samples are absolute-luminance
   * encoded, so we can derive the real content light levels from the pixels:
   *   - MaxCLL  = the brightest single sample (max RGB component) in nits,
   *   - MaxFALL = the mean over all samples of that per-sample peak.
   * Players and HDR displays use these to tone-map appropriately. We only write
   * them for PQ; HLG is relative and has no fixed nit scale.
   */
  if(!need_to_embed_icc
     && nclx_profile->transfer_characteristics == heif_transfer_characteristic_ITU_R_BT_2100_0_PQ)
  {
    float max_cll = 0.0f, max_fall = 0.0f;
    dt_imageio_pq_light_level(in_tmp, (size_t)width * height, &max_cll, &max_fall);

    const struct heif_content_light_level cll = {
      .max_content_light_level     = (uint16_t)CLAMP(roundf(max_cll),  0.0f, 65535.0f),
      .max_pic_average_light_level = (uint16_t)CLAMP(roundf(max_fall), 0.0f, 65535.0f),
    };
    heif_image_set_content_light_level(image, &cll);

    dt_print(DT_DEBUG_IMAGEIO, "[heif HDR10 clli: MaxCLL=%u nits, MaxFALL=%u nits]",
             cll.max_content_light_level, cll.max_pic_average_light_level);
  }
#endif

  context = heif_context_alloc();
  if(!context) goto allocation_failed;
  err = heif_context_get_encoder_for_format(context, heif_compression_HEVC, &encoder);
  if(err.code != heif_error_Ok) goto cleanup;

  err = _configure_encoder(encoder, d);
  if(err.code != heif_error_Ok) goto cleanup;
  heif_encoder_set_logging_level(encoder, 0);

  options = heif_encoding_options_alloc();
  if(!options) goto allocation_failed;
  // older libheif versions omit the color profile by default, losing PQ and HLG signaling
  if(!need_to_embed_icc)
    options->macOS_compatibility_workaround_no_nclx_profile = FALSE;

#if defined(HAVE_LIBSHARPYUV) && LIBHEIF_HAVE_VERSION(1, 16, 0)
  options->color_conversion_options.preferred_chroma_downsampling_algorithm = heif_chroma_downsampling_sharp_yuv;
  options->color_conversion_options.only_use_preferred_chroma_algorithm = FALSE;
#endif

  err = heif_context_encode_image(context, image, encoder, options, &handle);
  if(err.code != heif_error_Ok) goto cleanup;

  // use libheif until exiv2 supports writing metadata to HEIF
  if(exif && exif_len > 0)
  {
    err = heif_context_add_exif_metadata(context, handle, exif, exif_len);
    if(err.code != heif_error_Ok) goto cleanup;

    char *xmp_string = dt_exif_xmp_read_string(imgid);
    const size_t xmp_len = xmp_string ? strlen(xmp_string) : 0;
    if(xmp_len > INT_MAX)
    {
      g_free(xmp_string);
      dt_print(DT_DEBUG_ALWAYS, "[heif export] XMP metadata too large");
      goto cleanup;
    }
    if(xmp_len)
      err = heif_context_add_XMP_metadata(context, handle, xmp_string, xmp_len);
    g_free(xmp_string);
    if(err.code != heif_error_Ok) goto cleanup;
  }

  err = heif_context_write_to_file(context, filename);
  if(err.code == heif_error_Ok) rc = 0;
  goto cleanup;

allocation_failed:
  dt_print(DT_DEBUG_ALWAYS, "[heif export] allocation failed for %s", filename);
cleanup:
  if(err.code != heif_error_Ok)
    dt_print(DT_DEBUG_ALWAYS, "[heif export] %s: %s (%d, %d)",
             filename, err.message, err.code, err.subcode);
  if(handle) heif_image_handle_release(handle);
  if(options) heif_encoding_options_free(options);
  if(encoder) heif_encoder_release(encoder);
  if(context) heif_context_free(context);
  if(image) heif_image_release(image);
  if(nclx_profile) heif_nclx_color_profile_free(nclx_profile);
  free(icc_profile_data);
  return rc;
}

size_t params_size(dt_imageio_module_format_t *self)
{
  return offsetof(dt_imageio_heif_t, hdr);
}

void *legacy_params(dt_imageio_module_format_t *self,
                    const void *const old_params,
                    const size_t old_params_size,
                    const int old_version,
                    int *new_version,
                    size_t *new_size)
{
  if(!old_params || old_version != 1 || old_params_size != offsetof(dt_imageio_heif_t, gainmap))
    return NULL;

  dt_imageio_heif_t *n = calloc(1, sizeof(*n));
  if(!n) return NULL;
  memcpy(n, old_params, old_params_size);
  *new_version = 2;
  *new_size = params_size(self);
  return n;
}

void *get_params(dt_imageio_module_format_t *self)
{
  dt_imageio_heif_t *d = calloc(1, sizeof(dt_imageio_heif_t));
  if(d == NULL)
    return NULL;

  d->compression_type = dt_conf_get_int("plugins/imageio/format/heif/compression_type");
  d->bit_depth = dt_conf_get_int("plugins/imageio/format/heif/bitdepth");
  d->subsample = dt_conf_get_int("plugins/imageio/format/heif/subsample");
  d->gainmap = dt_conf_get_bool("plugins/imageio/format/heif/gainmap");

  switch(d->compression_type)
  {
    case HEIF_LOSSLESS:
      d->quality = 100;
      break;
    case HEIF_LOSSY:
      d->quality = dt_conf_get_int("plugins/imageio/format/heif/quality");
      break;
  }

  return d;
}

void free_params(dt_imageio_module_format_t *self, dt_imageio_module_data_t *params)
{
  free(params);
}

static const int _bit_depths[] = { 8, 10, 12 };

static int _bit_depth_to_pos(const int bit_depth)
{
  for(size_t i = 0; i < G_N_ELEMENTS(_bit_depths); i++)
    if(_bit_depths[i] == bit_depth) return i;
  return 0;
}

static int _bit_depth(GtkWidget *widget)
{
  const size_t pos = dt_bauhaus_combobox_get(widget);
  return _bit_depths[pos < G_N_ELEMENTS(_bit_depths) ? pos : 0];
}

static void _update_controls(dt_imageio_heif_gui_t *gui)
{
  const int compression_type = dt_bauhaus_combobox_get(gui->compression_type);
  const gboolean lossy = compression_type == HEIF_LOSSY;
  gboolean gainmap = FALSE;
#ifdef HAVE_HEIF_GAIN_MAP
  const char *reason = _gainmap_unavailable(compression_type, _bit_depth(gui->bit_depth));
  gtk_widget_set_sensitive(gui->gainmap, !reason);
  gtk_widget_set_tooltip_text(gui->gainmap, reason ? reason :
    _("render the same edit for SDR and HDR in one HEIC.\n"
      "choose sRGB or Display P3 for SDR. a PQ profile selects sRGB for SDR.\n"
      "the HDR render uses PQ Rec2020.\n"
      "requires lossy compression at 8 or 10 bits. macOS selects chroma subsampling.\n"
      "XMP history and maker notes may be omitted"));
  if(reason) dt_bauhaus_toggle_set(gui->gainmap, FALSE);
  gainmap = dt_bauhaus_toggle_get(gui->gainmap);
#endif
  gtk_widget_set_visible(gui->quality, lossy);
  gtk_widget_set_visible(gui->subsample, lossy && !gainmap);
}

int set_params(dt_imageio_module_format_t *self, const void *params, const int size)
{
  if(!params || size < 0 || (size_t)size != self->params_size(self)) return 1;

  const dt_imageio_heif_t *d = (dt_imageio_heif_t *)params;
  dt_imageio_heif_gui_t *g = self->gui_data;
  if(d->gainmap)
  {
    const char *reason = _gainmap_unavailable(d->compression_type, d->bit_depth);
    if(reason) return _gainmap_error(reason);
  }
  dt_bauhaus_combobox_set(g->bit_depth, _bit_depth_to_pos(d->bit_depth));
  dt_bauhaus_combobox_set(g->compression_type, d->compression_type);
  dt_bauhaus_slider_set(g->quality, d->quality);
  dt_bauhaus_combobox_set(g->subsample, d->subsample);
#ifdef HAVE_HEIF_GAIN_MAP
  dt_bauhaus_toggle_set(g->gainmap, d->gainmap);
#endif
  _update_controls(g);
  return 0;
}

int bpp(dt_imageio_module_data_t *p)
{
  // 32 means we always request untranslated internal darktable pixel format
  // of 4 floats (RGB + padding to 16 bytes) and will change pixel format to
  // what encoder expects as input.
  // Another option is to return a value that corresponds to the user's choice
  // for encoding. Then we will have a buffer in the input format already
  // prepared for encoding. For example, if we return 8 here, the input pixel
  // buffer will be in the format of 8-bit integer values.
  return 32;
}

int levels(dt_imageio_module_data_t *p)
{
  const dt_imageio_heif_t *d = (dt_imageio_heif_t *)p;
  int ret = IMAGEIO_RGB;

  if(d->bit_depth == 8)
    ret |= IMAGEIO_INT8;
  else if(d->bit_depth == 10)
    ret |= IMAGEIO_INT10;
  else
    ret |= IMAGEIO_INT12;

  return ret;
}

const char *mime(dt_imageio_module_data_t *data)
{
  return "image/heif";
}

const char *extension(dt_imageio_module_data_t *data)
{
  // "heif" indicates the content may have been encoded by any codec.
  // "heic" indicates the content was encoded using the HEVC codec.
  // If we are not going to use other codecs, we can choose "heic" for
  // better compatibility with Apple devices.
  // If we add the ability to select the AV1 codec in this module, it would
  // actually mean the ability to export to AVIF format (which uses the same
  // container but the AV1 codec), then we would need to choose the extension
  // here depending on the codec selected by the user.
  // For AV1, the extension should be "avif".
  return "heic";
}

const char *name()
{
  return _("HEIF");
}

static void bit_depth_changed(GtkWidget *widget, gpointer user_data)
{
  dt_imageio_module_format_t *self = user_data;
  dt_conf_set_int("plugins/imageio/format/heif/bitdepth", _bit_depth(widget));
  _update_controls(self->gui_data);
}

static void quality_changed(GtkWidget *slider, gpointer user_data)
{
  const int quality = (int)dt_bauhaus_slider_get(slider);
  dt_conf_set_int("plugins/imageio/format/heif/quality", quality);
}

static void compression_type_changed(GtkWidget *widget, gpointer user_data)
{
  const int compression_type = dt_bauhaus_combobox_get(widget);
  dt_imageio_module_format_t *module = (dt_imageio_module_format_t *)user_data;
  dt_imageio_heif_gui_t *gui = module->gui_data;

  dt_conf_set_int("plugins/imageio/format/heif/compression_type", compression_type);

  _update_controls(gui);
}

#ifdef HAVE_HEIF_GAIN_MAP
static void _gainmap_changed(GtkWidget *widget, gpointer user_data)
{
  dt_imageio_module_format_t *self = user_data;
  dt_conf_set_bool("plugins/imageio/format/heif/gainmap", dt_bauhaus_toggle_get(widget));
  _update_controls(self->gui_data);
}
#endif

static void subsample_combobox_changed(GtkWidget *widget,
                                       gpointer user_data)
{
  const dt_imageio_heif_subsample_t subsample = dt_bauhaus_combobox_get(widget);
  dt_conf_set_int("plugins/imageio/format/heif/subsample", subsample);
}

void gui_init(dt_imageio_module_format_t *self)
{
  dt_imageio_heif_gui_t *gui = malloc(sizeof(dt_imageio_heif_gui_t));

  const int quality =
    dt_conf_get_int("plugins/imageio/format/heif/quality");

  const int compression_type =
    dt_conf_get_int("plugins/imageio/format/heif/compression_type");

  const int bit_depth =
    dt_conf_get_int("plugins/imageio/format/heif/bitdepth");

  const int bit_depth_pos = _bit_depth_to_pos(bit_depth);

  const dt_imageio_heif_subsample_t subsample =
    dt_conf_get_int("plugins/imageio/format/heif/subsample");

  self->gui_data = (void *)gui;

  DT_BAUHAUS_COMBOBOX_NEW_FULL(gui->bit_depth, self, NULL, N_("bit depth"),
                               _("bit depth per channel. PQ and HLG use at least 10 bits"),
                               bit_depth_pos, bit_depth_changed, self,
                               N_("8 bit"), N_("10 bit"), N_("12 bit"));

  DT_BAUHAUS_COMBOBOX_NEW_FULL(gui->compression_type, self, NULL, N_("compression"), NULL,
                               compression_type, compression_type_changed, self,
                               N_("lossless"), N_("lossy"));


  // Quality slider
  gui->quality =
    dt_bauhaus_slider_new_with_range
      ((dt_iop_module_t*)self,
       dt_confgen_get_int("plugins/imageio/format/heif/quality", DT_MIN), // min
       dt_confgen_get_int("plugins/imageio/format/heif/quality", DT_MAX), // max
       1,  // step
       dt_confgen_get_int("plugins/imageio/format/heif/quality", DT_DEFAULT), // default
       0); // digits

  dt_bauhaus_widget_set_label(gui->quality,  NULL, N_("quality"));

  gtk_widget_set_tooltip_text(gui->quality,
          _("the quality of an image, less quality means fewer details"));

  dt_bauhaus_slider_set(gui->quality, quality);

  g_signal_connect(G_OBJECT(gui->quality),
                   "value-changed",
                   G_CALLBACK(quality_changed),
                   NULL);

  DT_BAUHAUS_COMBOBOX_NEW_FULL
    (gui->subsample,
     self,
     NULL,
     N_("chroma subsampling"),
     _("chroma subsampling setting for HEIF encoder.\n"
       "auto - follow quality, using 4:2:0 at 12 bits for compatibility\n"
       "4:4:4 - no chroma subsampling\n"
       "4:2:2 - color sampling rate halved horizontally\n"
       "4:2:0 - color sampling rate halved horizontally and vertically"),
     subsample,
     subsample_combobox_changed,
     self,
     N_("auto"), N_("4:4:4"), N_("4:2:2"), N_("4:2:0"));

  gtk_widget_set_no_show_all(gui->quality, TRUE);
  gtk_widget_set_no_show_all(gui->subsample, TRUE);

  self->widget = dt_gui_vbox(gui->bit_depth,
                             gui->compression_type,
                             gui->quality,
                             gui->subsample);
#ifdef HAVE_HEIF_GAIN_MAP
  gui->gainmap = dt_bauhaus_toggle_new((dt_iop_module_t *)self);
  dt_bauhaus_widget_set_label(gui->gainmap, NULL, N_("add HDR gain map"));
  dt_bauhaus_toggle_set_default(gui->gainmap,
                               dt_confgen_get_bool("plugins/imageio/format/heif/gainmap", DT_DEFAULT));
  dt_bauhaus_toggle_set(gui->gainmap, dt_conf_get_bool("plugins/imageio/format/heif/gainmap"));
  g_object_set_data(G_OBJECT(self->widget), "dt-hdr-gainmap", gui->gainmap);
  dt_gui_box_add(self->widget, gui->gainmap);
  g_signal_connect(G_OBJECT(gui->gainmap), "value-changed", G_CALLBACK(_gainmap_changed), self);
#endif
  _update_controls(gui);
}

void gui_cleanup(dt_imageio_module_format_t *self)
{
  free(self->gui_data);
}

void gui_reset(dt_imageio_module_format_t *self)
{
  dt_imageio_heif_gui_t *gui = self->gui_data;

  const int bit_depth =
    dt_confgen_get_int("plugins/imageio/format/heif/bitdepth", DT_DEFAULT);
  const int quality =
    dt_confgen_get_int("plugins/imageio/format/heif/quality", DT_DEFAULT);
  const int compression_type =
    dt_confgen_get_int("plugins/imageio/format/heif/compression_type", DT_DEFAULT);
  const int subsample =
    dt_confgen_get_int("plugins/imageio/format/heif/subsample", DT_DEFAULT);

  dt_bauhaus_slider_set(gui->quality, quality);
  dt_bauhaus_combobox_set(gui->compression_type, compression_type);
  dt_bauhaus_combobox_set(gui->bit_depth, _bit_depth_to_pos(bit_depth));
  dt_bauhaus_combobox_set(gui->subsample, subsample);
#ifdef HAVE_HEIF_GAIN_MAP
  dt_bauhaus_widget_reset(gui->gainmap);
#endif
  _update_controls(gui);
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
