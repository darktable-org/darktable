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
#include "control/signal.h"
#include "develop/pixelpipe_hb.h"
#include "imageio/imageio_common.h"
#include "imageio/imageio_module.h"
#include "imageio/format/imageio_format_api.h"

#include <glib/gstdio.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include <libheif/heif.h>

DT_MODULE(1)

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


typedef struct dt_imageio_heif_t
{
  dt_imageio_module_data_t global;
  int bit_depth;
  int quality;
  int compression_type;
  dt_imageio_heif_subsample_t subsample;
} dt_imageio_heif_t;

typedef struct dt_imageio_heif_gui_t
{
  GtkWidget *bit_depth;
  GtkWidget *quality;
  GtkWidget *compression_type;
  GtkWidget *subsample;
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
#endif
}

void cleanup(dt_imageio_module_format_t *self)
{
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
  dt_imageio_heif_t *d = (dt_imageio_heif_t *)data;

  const size_t width = d->global.width;
  const size_t height = d->global.height;
  const int bit_depth = d->bit_depth;
  const int subsample = d->subsample;

  char* subsample_string = "";

  struct heif_image* image = NULL;
  struct heif_error err;
  uint8_t *icc_profile_data = NULL;


  switch(bit_depth)
  {
    case 8:
      err = heif_image_create(width, height,
                              heif_colorspace_RGB,
                              heif_chroma_interleaved_RGB,
                              &image);
      break;
    case 10:
    case 12:
      err = heif_image_create(width, height,
                              heif_colorspace_RGB,
                              heif_chroma_interleaved_RRGGBB_LE,
                              &image);
      break;
    default:
      dt_print(DT_DEBUG_ALWAYS,
               "[heif export] Unsupported bit depth: %d",
               bit_depth);
      return 1; // failure

  } // end switch

  if(err.code != heif_error_Ok)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[heif export] Failed in heif_image_create for %s",
             filename);
    return 1; // failure
  }

  err = heif_image_add_plane(image, heif_channel_interleaved, width, height, bit_depth);
  if(err.code != heif_error_Ok)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[heif export] Failed in heif_image_add_plane for %s",
             filename);
    heif_image_release(image);
    return 1; // failure
  }

  int rowbytes;

  // Get a pointer to the actual pixel data.
  // The function may return NULL in certain cases, but this is not related to
  // memory allocation. If we give valid arguments, the function will not
  // return NULL and therefore we do not check for it.
  uint8_t* pixels = heif_image_get_plane(image, heif_channel_interleaved, &rowbytes);

  const float max_channel_f = (float)((1 << bit_depth) - 1);
  const float *const restrict in_data = (const float *)in_tmp;
  uint8_t *const restrict out = (uint8_t *)pixels;

  switch(bit_depth)
  {
    case 8:
    DT_OMP_FOR(collapse(2))
      for(size_t row = 0; row < height; row++)
      {
        for(size_t x = 0; x < width; x++)
        {
            const float *in_pixel = &in_data[(size_t)4 * ((row * width) + x)];
            uint8_t *out_pixel = (uint8_t *)&out[(row * rowbytes) + (3 * sizeof(uint8_t) * x)];

            out_pixel[0] = (uint8_t)roundf(CLAMP(in_pixel[0] * max_channel_f, 0, max_channel_f));
            out_pixel[1] = (uint8_t)roundf(CLAMP(in_pixel[1] * max_channel_f, 0, max_channel_f));
            out_pixel[2] = (uint8_t)roundf(CLAMP(in_pixel[2] * max_channel_f, 0, max_channel_f));
        }
      }
      break;
    case 10:
    case 12:
    DT_OMP_FOR(collapse(2))
      for(size_t row = 0; row < height; row++)
      {
        for(size_t x = 0; x < width; x++)
        {
            const float *in_pixel = &in_data[(size_t)4 * ((row * width) + x)];
            uint16_t *out_pixel = (uint16_t *)&out[(row * rowbytes) + (3 * sizeof(uint16_t) * x)];

            out_pixel[0] = (uint16_t)roundf(CLAMP(in_pixel[0] * max_channel_f, 0, max_channel_f));
            out_pixel[1] = (uint16_t)roundf(CLAMP(in_pixel[1] * max_channel_f, 0, max_channel_f));
            out_pixel[2] = (uint16_t)roundf(CLAMP(in_pixel[2] * max_channel_f, 0, max_channel_f));
        }
      }
  }


  // Determine the actual color profile used
  const dt_colorspaces_color_profile_t *cp = pipe->delivery.profile;
  dt_print(DT_DEBUG_IMAGEIO,
           "[heif colorprofile profile: %s]",
           dt_colorspaces_get_name(cp->type, filename));

  struct heif_color_profile_nclx* nclx_profile = heif_nclx_color_profile_alloc();
  if(!nclx_profile)
  {
    heif_image_release(image);
    return 1; // failure
  }

  // !! Matrix coefficient may be overriden later if we save lossless (so as RGB, not YUV)
  gboolean need_to_embed_icc = FALSE;
  switch(cp->type)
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
    need_to_embed_icc = TRUE;
    break;
  }

  if(!need_to_embed_icc)
    heif_image_set_nclx_color_profile(image, nclx_profile);

  if(need_to_embed_icc)
  {
    uint32_t icc_profile_len;
    cmsSaveProfileToMem(cp->profile, NULL, &icc_profile_len);
    if(icc_profile_len > 0)
    {
      icc_profile_data = malloc(icc_profile_len);
      if(icc_profile_data == NULL)
      {
        dt_print(DT_DEBUG_ALWAYS,
                 "[heif export] failed to allocate ICC profile");
        heif_image_release(image);
        heif_nclx_color_profile_free(nclx_profile);
        return 1; // failure
      }
      cmsSaveProfileToMem(cp->profile, icc_profile_data, &icc_profile_len);
      heif_image_set_raw_color_profile(image, "prof", icc_profile_data, icc_profile_len);
      free(icc_profile_data);
    }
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
    dt_imageio_pq_light_level(in_data, (size_t)width * height, &max_cll, &max_fall);

    const struct heif_content_light_level cll = {
      .max_content_light_level     = (uint16_t)CLAMP(roundf(max_cll),  0.0f, 65535.0f),
      .max_pic_average_light_level = (uint16_t)CLAMP(roundf(max_fall), 0.0f, 65535.0f),
    };
    heif_image_set_content_light_level(image, &cll);

    dt_print(DT_DEBUG_IMAGEIO, "[heif HDR10 clli: MaxCLL=%u nits, MaxFALL=%u nits]",
             cll.max_content_light_level, cll.max_pic_average_light_level);
  }
#endif

  struct heif_context* context = heif_context_alloc();
  if(!context)
  {
    dt_print(DT_DEBUG_ALWAYS, "[heif export] failed to allocate context");
    heif_image_release(image);
    heif_nclx_color_profile_free(nclx_profile);
    return 1; // failure
  }

  struct heif_encoder* encoder;
  // we will use HEVC compression as the most commonly supported
  err = heif_context_get_encoder_for_format(context, heif_compression_HEVC, &encoder);
  if (err.code != heif_error_Ok)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[heif export] error getting HEVC encoder: %s (%d)",
             err.message, err.code);
    heif_context_free(context);
    heif_image_release(image);
    heif_nclx_color_profile_free(nclx_profile);
    return 1; // failure
  }

  switch(subsample)
  {
    case DT_SUBSAMPLE_AUTO:
      if(d->quality > 90)
        subsample_string = "444";
      else if(d->quality > 80)
        subsample_string = "422";
      else
        subsample_string = "420";
      break;
    case DT_SUBSAMPLE_444:
      subsample_string = "444";
      break;
    case DT_SUBSAMPLE_422:
      subsample_string = "422";
      break;
    case DT_SUBSAMPLE_420:
      subsample_string = "420";
      break;
  }
  err = heif_encoder_set_parameter_string(encoder, "chroma", subsample_string);

  if (err.code != heif_error_Ok)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[heif export] failed to set chrome subsampling %s: %s",
             subsample_string, err.message);
    heif_encoder_release(encoder);
    heif_context_free(context);
    heif_image_release(image);
    heif_nclx_color_profile_free(nclx_profile);
    return 1; // failure
  }

  if(d->compression_type == HEIF_LOSSLESS)
  {
    // When choosing lossless, the user's intention is obviously to preserve
    // all image information as much as the format allows.
    // In the case of HEIF, it is not enough to simply switch the encoder to
    // lossless mode. It is also necessary to disable color subsampling and
    // ensure RGB recording so that information is not lost during
    // the conversion to YCbCr.
    heif_encoder_set_lossless(encoder, TRUE);
    nclx_profile->matrix_coefficients = heif_matrix_coefficients_RGB_GBR;
    nclx_profile->version = 1;
    heif_image_set_nclx_color_profile(image, nclx_profile);
    heif_encoder_set_parameter_string(encoder, "chroma", "444");
  }
  else
  {
    heif_encoder_set_lossless(encoder, FALSE);
    heif_encoder_set_lossy_quality(encoder, d->quality);
  }

  heif_encoder_set_logging_level(encoder, 0);

  struct heif_encoding_options* options = heif_encoding_options_alloc();
  if(!options)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[heif export] Failed in heif_encoding_options_alloc for %s",
             filename);
    heif_encoder_release(encoder);
    heif_context_free(context);
    heif_image_release(image);
    heif_nclx_color_profile_free(nclx_profile);
    return 1; // failure
  }

#if defined(HAVE_LIBSHARPYUV) && LIBHEIF_HAVE_VERSION(1, 16, 0)
  options->color_conversion_options.preferred_chroma_downsampling_algorithm = heif_chroma_downsampling_sharp_yuv;
  options->color_conversion_options.only_use_preferred_chroma_algorithm = FALSE;
#endif

  struct heif_image_handle* handle;
  err = heif_context_encode_image(context,
                                  image,
                                  encoder,
                                  options,    // options
                                  &handle);

  if (err.code != heif_error_Ok)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[heif export] error encoding image: %s (%d)",
             err.message, err.code);
    heif_encoder_release(encoder);
    heif_context_free(context);
    heif_image_release(image);
    heif_encoding_options_free(options);
    heif_nclx_color_profile_free(nclx_profile);
    return 1; // failure
  }

  // Workaround; remove when exiv2 implements HEIF write support and use dt_exif_write_blob() at the end
  if(exif && exif_len > 0)
  {
    err = heif_context_add_exif_metadata(context, handle, exif, exif_len);
    if(err.code != heif_error_Ok)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[heif export] failed to save EXIF metadata: %s (%d)",
               err.message, err.code);
      heif_image_handle_release(handle);
      heif_context_free(context);
      heif_image_release(image);
      heif_encoder_release(encoder);
      heif_encoding_options_free(options);
      heif_nclx_color_profile_free(nclx_profile);
      return 1; // failure
    }
  }

  if(exif && exif_len > 0)
  {
    char *xmp_string = dt_exif_xmp_read_string(imgid);
    size_t xmp_len;
    if(xmp_string && (xmp_len = strlen(xmp_string)) > 0)
    {
      err = heif_context_add_XMP_metadata(context, handle, xmp_string, xmp_len);
      g_free(xmp_string);
      if(err.code != heif_error_Ok)
      {
        dt_print(DT_DEBUG_ALWAYS,
                 "[heif export] failed to save XMP metadata: %s (%d)",
                 err.message, err.code);
        heif_image_handle_release(handle);
        heif_context_free(context);
        heif_image_release(image);
        heif_encoder_release(encoder);
        heif_encoding_options_free(options);
        heif_nclx_color_profile_free(nclx_profile);
        return 1; // failure
      }
    }
  }

  heif_image_handle_release(handle);

  err = heif_context_write_to_file(context, filename);
  if (err.code != heif_error_Ok)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[heif export] error writing image to file: %s (%d)",
             err.message, err.code);
    heif_encoder_release(encoder);
    heif_context_free(context);
    heif_image_release(image);
    heif_encoding_options_free(options);
    heif_nclx_color_profile_free(nclx_profile);
    return 1; // failure
  }

  heif_context_free(context);
  heif_image_release(image);
  heif_encoder_release(encoder);
  heif_encoding_options_free(options);
  heif_nclx_color_profile_free(nclx_profile);

  return 0; // success
}

size_t params_size(dt_imageio_module_format_t *self)
{
  return sizeof(dt_imageio_heif_t);
}

void *get_params(dt_imageio_module_format_t *self)
{
  dt_imageio_heif_t *d = calloc(1, sizeof(dt_imageio_heif_t));
  if(d == NULL)
    return NULL;

  d->compression_type = dt_conf_get_int("plugins/imageio/format/heif/compression_type");
  d->bit_depth = dt_conf_get_int("plugins/imageio/format/heif/bitdepth");
  d->subsample = dt_conf_get_int("plugins/imageio/format/heif/subsample");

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

int set_params(dt_imageio_module_format_t *self, const void *params, const int size)
{
  if(size != self->params_size(self)) return 1;

  const dt_imageio_heif_t *d = (dt_imageio_heif_t *)params;
  dt_imageio_heif_gui_t *g = self->gui_data;
  dt_bauhaus_combobox_set_from_value(g->bit_depth, d->bit_depth);
  dt_bauhaus_combobox_set(g->compression_type, d->compression_type);
  dt_bauhaus_slider_set(g->quality, d->quality);
  dt_bauhaus_combobox_set(g->subsample, d->subsample);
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

static inline int _bit_depth_to_pos(int bit_depth)
{
  switch(bit_depth)
  {
    case 12:
      return 2;
    case 10:
      return 1;
    case 8:
      return 0;
    default:
      break;
  }
  return 0; // 8 bpc
}

static void bit_depth_changed(GtkWidget *widget, gpointer user_data)
{
  const int bit_depth_pos = (int)dt_bauhaus_combobox_get(widget);
  int bit_depth;
  switch(bit_depth_pos)
  {
    case 0:
      bit_depth = 8;
      break;
    case 1:
      bit_depth = 10;
      break;
    case 2:
      bit_depth = 12;
      break;
    default:
      bit_depth = 8;
      break;
  }
  dt_conf_set_int("plugins/imageio/format/heif/bitdepth", bit_depth);
  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_CONTROL_PROFILE_USER_CHANGED, DT_COLORSPACES_PROFILE_TYPE_EXPORT);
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

  // lossless mode is incompatible with reduced encoding quality or data loss
  // due to subsampling, so we hide these controls
  gtk_widget_set_visible(gui->quality, compression_type != HEIF_LOSSLESS);
  gtk_widget_set_visible(gui->subsample, compression_type != HEIF_LOSSLESS);
}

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
                               NULL, bit_depth_pos, bit_depth_changed, self,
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
       "auto - use subsampling determined by the quality value\n"
       "4:4:4 - no chroma subsampling\n"
       "4:2:2 - color sampling rate halved horizontally\n"
       "4:2:0 - color sampling rate halved horizontally and vertically"),
     subsample,
     subsample_combobox_changed,
     self,
     N_("auto"), N_("4:4:4"), N_("4:2:2"), N_("4:2:0"));

  // control conditional visibility
  gtk_widget_set_visible(gui->quality, compression_type != HEIF_LOSSLESS);
  gtk_widget_set_visible(gui->subsample, compression_type != HEIF_LOSSLESS);
  gtk_widget_set_no_show_all(gui->quality, TRUE);
  gtk_widget_set_no_show_all(gui->subsample, TRUE);

  self->widget = dt_gui_vbox(gui->bit_depth,
                             gui->compression_type,
                             gui->quality,
                             gui->subsample);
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
}

int flags(dt_imageio_module_data_t *data)
{
  return FORMAT_FLAGS_HDR_SIGNAL;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
