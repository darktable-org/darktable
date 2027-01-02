/*
    This file is part of darktable,
    Copyright (C) 2019-2026 darktable developers.

    Copyright (c) 2019      Andreas Schneider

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

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#include "bauhaus/bauhaus.h"
#include "common/colorspaces.h"
#include "common/darktable.h"
#include "common/exif.h"
#include "control/conf.h"
#include "control/control.h"
#include "imageio/imageio_common.h"
#include "imageio/imageio_module.h"
#include "imageio/format/avif.h"
#include "imageio/format/imageio_format_api.h"

#include <avif/avif.h>

#define AVIF_MIN_TILE_SIZE 512
#define AVIF_MAX_TILE_SIZE 3072
#define AVIF_DEFAULT_TILE_SIZE (AVIF_MIN_TILE_SIZE * 2)

DT_MODULE(3)

enum avif_compression_type_e
{
  AVIF_COMP_LOSSLESS = 0,
  AVIF_COMP_LOSSY = 1,
};

enum avif_tiling_e
{
  AVIF_TILING_ON = 0,
  AVIF_TILING_OFF
};

enum avif_subsample_e
{
  AVIF_SUBSAMPLE_AUTO = 0,
  AVIF_SUBSAMPLE_444,
  AVIF_SUBSAMPLE_422,
  AVIF_SUBSAMPLE_420
};

enum avif_color_mode_e
{
  AVIF_COLOR_MODE_RGB = 0,
  AVIF_COLOR_MODE_GRAYSCALE,
};

typedef struct dt_imageio_avif_gui_t
{
  GtkWidget *bit_depth;
  GtkWidget *color_mode;
  GtkWidget *compression_type;
  GtkWidget *quality;
  GtkWidget *tiling;
  GtkWidget *subsample;
#ifdef HAVE_AVIF_GAIN_MAP
  GtkWidget *gainmap;
#endif
} dt_imageio_avif_gui_t;

static const struct
{
  char     *name;
  uint32_t bit_depth;
} avif_bit_depth[] = {
  {
    .name = N_("8 bit"),
    .bit_depth  = 8
  },
  {
    .name = N_("10 bit"),
    .bit_depth  = 10
  },
  {
    .name = N_("12 bit"),
    .bit_depth  = 12
  },
  {
    .name = NULL,
  }
};

static const char *avif_get_compression_string(enum avif_compression_type_e comp)
{
  switch(comp)
  {
    case AVIF_COMP_LOSSLESS:
      return N_("lossless");
    case AVIF_COMP_LOSSY:
      return N_("lossy");
    default:
      return N_("unknown");
  }
}

/* Lookup table for tiling choices */
static int floor_log2(int i)
{
  static const int floor_log2_table[] =
    /* 0   1,  2,  3,  4,  5,  6,  7,  8,  9 */
    {  0,  0,  2,  2,  4,  4,  4,  4,  8,  8,
       8,  8,  8,  8,  8,  8, 16, 16, 16, 16,
      16, 16, 16, 16, 16, 16, 16, 16, 16, 16,
      16, 16, 32, 32, 32, 32, 32, 32, 32, 32,
      32, 32, 32, 32, 32, 32, 32, 32, 32, 32,
      32, 32, 32, 32, 32, 32, 32, 32, 32, 32,
      32, 32, 32, 32 };
    /* 0   1,  2,  3,  4,  5,  6,  7,  8,  9 */

  if(i >= 64)
  {
    return 64;
  }

  return floor_log2_table[i];
}

void init(dt_imageio_module_format_t *self)
{
  const char *codecName = avifCodecName(AVIF_CODEC_CHOICE_AUTO,
                                        AVIF_CODEC_FLAG_CAN_ENCODE);
  if(codecName == NULL)
  {
    dt_print(DT_DEBUG_IMAGEIO,
             "libavif doesn't offer encoding support!");
    self->ready = FALSE;
    return;
  }

#ifdef USE_LUA
  /* bit depth */
  dt_lua_register_module_member(darktable.lua_state.state,
                                self,
                                dt_imageio_avif_t,
                                bit_depth,
                                int);

  /* color mode */
  luaA_enum(darktable.lua_state.state,
            enum avif_color_mode_e);
  luaA_enum_value(darktable.lua_state.state,
                  enum avif_color_mode_e,
                  AVIF_COLOR_MODE_RGB);
  luaA_enum_value(darktable.lua_state.state,
                  enum avif_color_mode_e,
                  AVIF_COLOR_MODE_GRAYSCALE);

  dt_lua_register_module_member(darktable.lua_state.state,
                                self,
                                dt_imageio_avif_t,
                                color_mode,
                                enum avif_color_mode_e);

  /* tiling */
  luaA_enum(darktable.lua_state.state,
            enum avif_tiling_e);
  luaA_enum_value(darktable.lua_state.state,
                  enum avif_tiling_e,
                  AVIF_TILING_ON);
  luaA_enum_value(darktable.lua_state.state,
                  enum avif_tiling_e,
                  AVIF_TILING_OFF);

  dt_lua_register_module_member(darktable.lua_state.state,
                                self,
                                dt_imageio_avif_t,
                                tiling,
                                enum avif_tiling_e);

  /* compression type */
  luaA_enum(darktable.lua_state.state,
            enum avif_compression_type_e);
  luaA_enum_value(darktable.lua_state.state,
                  enum avif_compression_type_e,
                  AVIF_COMP_LOSSLESS);
  luaA_enum_value(darktable.lua_state.state,
                  enum avif_compression_type_e,
                  AVIF_COMP_LOSSY);

  dt_lua_register_module_member(darktable.lua_state.state,
                                self,
                                dt_imageio_avif_t,
                                compression_type,
                                enum avif_compression_type_e);

  /* quality */
  dt_lua_register_module_member(darktable.lua_state.state,
                                self,
                                dt_imageio_avif_t,
                                quality,
                                int);

  /* subsample */
  luaA_enum(darktable.lua_state.state,
            enum avif_subsample_e);
  luaA_enum_value(darktable.lua_state.state,
                  enum avif_subsample_e,
                  AVIF_SUBSAMPLE_AUTO);
  luaA_enum_value(darktable.lua_state.state,
                  enum avif_subsample_e,
                  AVIF_SUBSAMPLE_444);
  luaA_enum_value(darktable.lua_state.state,
                  enum avif_subsample_e,
                  AVIF_SUBSAMPLE_422);
  luaA_enum_value(darktable.lua_state.state,
                  enum avif_subsample_e,
                  AVIF_SUBSAMPLE_420);

  dt_lua_register_module_member(darktable.lua_state.state,
                                self,
                                dt_imageio_avif_t,
                                subsample,
                                enum avif_subsample_e);
#ifdef HAVE_AVIF_GAIN_MAP
  dt_lua_register_module_member(darktable.lua_state.state, self, dt_imageio_avif_t, gainmap, bool);
#endif
#endif
}

void cleanup(dt_imageio_module_format_t *self)
{
}

#if AVIF_VERSION >= 1000000
static avifContentLightLevelInformationBox _clli(const float max_cll, const float max_fall)
{
  return (avifContentLightLevelInformationBox){
    .maxCLL = (uint16_t)CLAMP(roundf(max_cll), 0.0f, UINT16_MAX),
    .maxPALL = (uint16_t)CLAMP(roundf(max_fall), 0.0f, UINT16_MAX)
  };
}
#endif

#ifdef HAVE_AVIF_GAIN_MAP
static avifResult _add_gain_map(avifImage *image,
                                const avifRGBImage *base,
                                const dt_imageio_hdr_rgb_t *hdr)
{
  if(!hdr || !hdr->pixels || base->width > UINT32_MAX / (3 * sizeof(uint16_t)))
    return AVIF_RESULT_INVALID_ARGUMENT;

  avifRGBImage alt = *base;
  alt.depth = DT_IMAGEIO_HDR_RGB_DEPTH;
  alt.pixels = (uint8_t *)hdr->pixels;
  alt.rowBytes = alt.width * 3 * sizeof(uint16_t);

  // the base image owns the gain map and its image, including error paths
  image->gainMap = avifGainMapCreate();
  avifGainMap *const map = image->gainMap;
  if(!map) return AVIF_RESULT_OUT_OF_MEMORY;

  const gboolean gray = image->yuvFormat == AVIF_PIXEL_FORMAT_YUV400;
  // keep libavif's YUV conversion. identity gain maps produce blown highlights in macOS ImageIO
  map->image = avifImageCreate(base->width, base->height, alt.depth,
                               gray ? AVIF_PIXEL_FORMAT_YUV400 : AVIF_PIXEL_FORMAT_YUV444);
  if(!map->image) return AVIF_RESULT_OUT_OF_MEMORY;

  map->altColorPrimaries = AVIF_COLOR_PRIMARIES_BT2020;
  map->altTransferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SMPTE2084;
  map->altMatrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT2020_NCL;
  map->altYUVRange = AVIF_RANGE_FULL;
  map->altDepth = alt.depth;
  map->altPlaneCount = gray ? 1 : 3;
  map->altCLLI = _clli(hdr->max_cll, hdr->max_fall);

  avifDiagnostics diag = { 0 };
  const avifResult result =
    avifRGBImageComputeGainMap(base, image->colorPrimaries, image->transferCharacteristics,
                               &alt, map->altColorPrimaries, map->altTransferCharacteristics,
                               map, &diag);
  if(result != AVIF_RESULT_OK)
    dt_print(DT_DEBUG_IMAGEIO, "[avif] gain map computation failed: %s", diag.error);
  return result;
}
#else
static int _gainmap_unavailable(void)
{
  const char *message = _("exporting AVIF gain maps requires libavif 1.2 or newer");
  dt_print(DT_DEBUG_ALWAYS, "[avif export] %s", message);
  dt_control_log("%s", message);
  return 1;
}
#endif

int write_image(struct dt_imageio_module_data_t *data,
                const char *filename,
                const void *in,
                dt_colorspaces_color_profile_type_t over_type,
                const char *over_filename,
                void *exif,
                int exif_len,
                dt_imgid_t imgid,
                int num,
                int total,
                struct dt_dev_pixelpipe_t *pipe,
                const gboolean export_masks)
{
  dt_imageio_avif_t *d = (dt_imageio_avif_t *)data;
#ifndef HAVE_AVIF_GAIN_MAP
  if(d->gainmap) return _gainmap_unavailable();
#endif

  avifPixelFormat format = AVIF_PIXEL_FORMAT_NONE;
  avifImage *image = NULL;
  avifRGBImage rgb = { .format = AVIF_RGB_FORMAT_RGB, };
  avifEncoder *encoder = NULL;
  uint8_t *icc_profile_data = NULL;
  avifResult result = AVIF_RESULT_OK;
  avifRWData output = AVIF_DATA_EMPTY;
  int rc;

  const size_t width = d->global.width;
  const size_t height = d->global.height;
  const dt_colorspaces_color_profile_t *cp =
    dt_colorspaces_get_output_profile(imgid, over_type, over_filename);
  if(!cp || d->global.width <= 0 || d->global.height <= 0) return 1;
  const size_t bit_depth = dt_imageio_hdr_depth(cp->type, d->bit_depth);
  if(bit_depth != 8 && bit_depth != 10 && bit_depth != 12) return 1;

  switch(d->color_mode)
  {
    case AVIF_COLOR_MODE_RGB:
      switch(d->compression_type)
      {
        case AVIF_COMP_LOSSLESS:
          format = AVIF_PIXEL_FORMAT_YUV444;
          break;
        case AVIF_COMP_LOSSY:
          // Determine pixel format based on subsample setting
          switch(d->subsample)
          {
            case AVIF_SUBSAMPLE_AUTO:
              // Auto mode: use quality thresholds
              if(d->quality > 90)
              {
                format = AVIF_PIXEL_FORMAT_YUV444;
              }
              else if(d->quality > 80)
              {
                format = AVIF_PIXEL_FORMAT_YUV422;
              }
              else
              {
                format = AVIF_PIXEL_FORMAT_YUV420;
              }
              break;
            case AVIF_SUBSAMPLE_444:
              format = AVIF_PIXEL_FORMAT_YUV444;
              break;
            case AVIF_SUBSAMPLE_422:
              format = AVIF_PIXEL_FORMAT_YUV422;
              break;
            case AVIF_SUBSAMPLE_420:
              format = AVIF_PIXEL_FORMAT_YUV420;
              break;
          }
          break;
      }

      break;
    case AVIF_COLOR_MODE_GRAYSCALE:
      format = AVIF_PIXEL_FORMAT_YUV400;
      break;
  }

  image = avifImageCreate(width, height, bit_depth, format);
  if(image == NULL)
  {
    rc = 1;
    goto out;
  }

  dt_print(DT_DEBUG_IMAGEIO,
           "Exporting AVIF image [%s] "
           "[width: %zu, height: %zu, bit depth: %zu, comp: %s, quality: %u]",
           filename,
           width,
           height,
           bit_depth,
           avif_get_compression_string(d->compression_type),
           d->quality);

  /*
   * Set these in advance so any upcoming RGB -> YUV use the proper
   * coefficients.
   *
   * If possible, we want libavif to save the color encoding in its own format,
   * rather than embedding the ICC profile, which is possible.
   * If we are unable to find the required color encoding data we will just
   * fallback to providing an ICC blob (and hope we can at least do that!).
   */
  gboolean have_nclx = TRUE;
  switch(cp->type)
  {
    case DT_COLORSPACE_SRGB:
      image->colorPrimaries = AVIF_COLOR_PRIMARIES_BT709;
      image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SRGB;
      image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT601;
      break;
    case DT_COLORSPACE_REC709:
      image->colorPrimaries = AVIF_COLOR_PRIMARIES_BT709;
      image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_BT709;
      image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT709;
      break;
    case DT_COLORSPACE_LIN_REC709:
      image->colorPrimaries = AVIF_COLOR_PRIMARIES_BT709;
      image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_LINEAR;
      image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT709;
      break;
    case DT_COLORSPACE_LIN_REC2020:
      image->colorPrimaries = AVIF_COLOR_PRIMARIES_BT2020;
      image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_LINEAR;
      image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT2020_NCL;
      break;
    case DT_COLORSPACE_PQ_REC2020:
      image->colorPrimaries = AVIF_COLOR_PRIMARIES_BT2020;
      image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SMPTE2084;
      image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT2020_NCL;
      break;
    case DT_COLORSPACE_HLG_REC2020:
      image->colorPrimaries = AVIF_COLOR_PRIMARIES_BT2020;
      image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_HLG;
      image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT2020_NCL;
      break;
    case DT_COLORSPACE_PQ_P3:
      image->colorPrimaries = AVIF_COLOR_PRIMARIES_SMPTE432;
      image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SMPTE2084;
      image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_CHROMA_DERIVED_NCL;
      break;
    case DT_COLORSPACE_HLG_P3:
      image->colorPrimaries = AVIF_COLOR_PRIMARIES_SMPTE432;
      image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_HLG;
      image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_CHROMA_DERIVED_NCL;
      break;
    case DT_COLORSPACE_DISPLAY_P3:
      image->colorPrimaries = AVIF_COLOR_PRIMARIES_SMPTE432;
      image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SRGB;
      image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_CHROMA_DERIVED_NCL;
      break;
    default:
      have_nclx = FALSE;
      break;
  }

  if(format == AVIF_PIXEL_FORMAT_YUV444 && d->compression_type == AVIF_COMP_LOSSLESS)
    image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_IDENTITY;

  dt_print(DT_DEBUG_IMAGEIO, "[avif colorprofile profile: %s]", dt_colorspaces_get_name(cp->type, filename));

#if AVIF_VERSION >= 1000000
  /*
   * HDR10 content light level (clli) metadata.
   *
   * For PQ (SMPTE ST 2084) output the float samples are absolute-luminance
   * encoded, so we can derive the real content light levels from the pixels:
   *   - MaxCLL  = the brightest single sample (max RGB component) in nits,
   *   - MaxFALL = the brightest picture's average light level; for a still this
   *               is the mean over all samples of that per-sample peak.
   * Players and HDR displays use these to tone-map appropriately. We only write
   * them for PQ; HLG is relative and has no fixed nit scale.
   */
  if(have_nclx
     && image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_SMPTE2084)
  {
    float max_cll = 0.0f, max_fall = 0.0f;
    dt_imageio_pq_light_level((const float *)in, (size_t)width * height, &max_cll, &max_fall);

    image->clli = _clli(max_cll, max_fall);

    dt_print(DT_DEBUG_IMAGEIO, "[avif HDR10 clli: MaxCLL=%u nits, MaxFALL=%u nits]",
             image->clli.maxCLL, image->clli.maxPALL);
  }

#endif

  if(!have_nclx)
  {
    uint32_t icc_profile_len = 0;
    if(!cmsSaveProfileToMem(cp->profile, NULL, &icc_profile_len) || !icc_profile_len)
    {
      dt_print(DT_DEBUG_IMAGEIO, "[avif] invalid ICC profile");
      rc = 1;
      goto out;
    }
    icc_profile_data = malloc(icc_profile_len);
    if(!icc_profile_data || !cmsSaveProfileToMem(cp->profile, icc_profile_data, &icc_profile_len))
    {
      dt_print(DT_DEBUG_IMAGEIO, "[avif] failed to write ICC profile");
      rc = 1;
      goto out;
    }
#if AVIF_VERSION > 110100
    result = avifImageSetProfileICC(image, icc_profile_data, icc_profile_len);
    if(result != AVIF_RESULT_OK)
    {
      rc = 1;
      goto out;
    }
#else
    avifImageSetProfileICC(image, icc_profile_data, icc_profile_len);
#endif
  }

  /*
   * Set the YUV range before conversion.
   *
   * Limited range (aka "studio range", "studio swing", etc) is simply when you
   * cut off the ends of the actual range you have to avoid the actual minimum
   * and maximum of the signal. For example, instead of having full range 8bpc
   * ([0-255]) in each channel, you'd only use [16-235]. Anything 16 or below
   * is treated as a 0.0 signal, and anything 235 or higher is treated as a 1.0
   * signal.
   *
   * The *reason* this exists, is largely vestigial from the analog era.
   *
   * For picture we always want the full range.
   */
  image->yuvRange = AVIF_RANGE_FULL;

  avifRGBImageSetDefaults(&rgb, image);
  rgb.format = AVIF_RGB_FORMAT_RGB;

#if AVIF_VERSION > 110100
  result = avifRGBImageAllocatePixels(&rgb);
  if(result != AVIF_RESULT_OK)
  {
    dt_print(DT_DEBUG_IMAGEIO, "avifRGBImageAllocatePixels failed");
    rc = 1;
    goto out;
  }
#else
  avifRGBImageAllocatePixels(&rgb);
  if(!rgb.pixels)
  {
    dt_print(DT_DEBUG_IMAGEIO, "avifRGBImageAllocatePixels failed");
    rc = 1;
    goto out;
  }
#endif

  if(!dt_imageio_pack_rgb(in, rgb.pixels, rgb.rowBytes, width, height, bit_depth))
  {
    result = AVIF_RESULT_UNSUPPORTED_DEPTH;
    rc = 1;
    goto out;
  }

#ifdef HAVE_AVIF_GAIN_MAP
  if(d->gainmap)
  {
    result = _add_gain_map(image, &rgb, d->hdr);
    if(result != AVIF_RESULT_OK)
    {
      rc = 1;
      goto out;
    }
  }
#endif

  result = avifImageRGBToYUV(image, &rgb);
  avifRGBImageFreePixels(&rgb);
  if(result != AVIF_RESULT_OK)
  {
    dt_print(DT_DEBUG_IMAGEIO, "avifImageRGBToYUV failed");
    rc = 1;
    goto out;
  }


  // the export pipeline only supplies EXIF when all metadata was requested
  if(exif && exif_len > 0)
  {
#if AVIF_VERSION > 110100
    result = avifImageSetMetadataExif(image, exif, exif_len);
    if(result != AVIF_RESULT_OK)
    {
      rc = 1;
      goto out;
    }
#else
    avifImageSetMetadataExif(image, exif, exif_len);
#endif

    char *xmp_string = dt_exif_xmp_read_string(imgid);
    const size_t xmp_len = xmp_string ? strlen(xmp_string) : 0;
    if(xmp_len)
    {
#if AVIF_VERSION > 110100
      result = avifImageSetMetadataXMP(image, (const uint8_t *)xmp_string, xmp_len);
#else
      avifImageSetMetadataXMP(image, (const uint8_t *)xmp_string, xmp_len);
#endif
    }
    g_free(xmp_string);
    if(result != AVIF_RESULT_OK)
    {
      rc = 1;
      goto out;
    }
  }

  encoder = avifEncoderCreate();
  if(encoder == NULL)
  {
    dt_print(DT_DEBUG_IMAGEIO, "avifEncoderCreate failed");
    result = AVIF_RESULT_UNKNOWN_ERROR;
    rc = 1;
    goto out;
  }

  switch(d->compression_type)
  {
    case AVIF_COMP_LOSSLESS:
      // See https://github.com/darktable-org/darktable/issues/17921
      // Other reasonably good speed values ​​are 6 and 7, they create slightly
      // smaller files, but at the cost of a noticable increase in export time.
      encoder->speed = 8;

#if AVIF_VERSION >= 1000000
      encoder->quality = AVIF_QUALITY_LOSSLESS;
#else
      encoder->minQuantizer = AVIF_QUANTIZER_LOSSLESS;
      encoder->maxQuantizer = AVIF_QUANTIZER_LOSSLESS;
#endif
      break;

    case AVIF_COMP_LOSSY:
      // See https://github.com/darktable-org/darktable/issues/17921
      encoder->speed = AVIF_SPEED_FASTEST;

#if AVIF_VERSION >= 1000000
      encoder->quality = d->quality;
#else
      {
        const int quantizer = ((100 - d->quality) * AVIF_QUANTIZER_WORST_QUALITY + 50) / 100;
        encoder->minQuantizer = CLAMP(quantizer - 5, AVIF_QUANTIZER_BEST_QUALITY, AVIF_QUANTIZER_WORST_QUALITY);
        encoder->maxQuantizer = CLAMP(quantizer + 5, AVIF_QUANTIZER_BEST_QUALITY, AVIF_QUANTIZER_WORST_QUALITY);
      }
#endif
      break;
  }

  /*
   * Tiling reduces the image quality but it has a negligible impact on
   * still images.
   *
   * The minimum size for a tile is 512x512. We use a default tile size of
   * 1024x1024.
   */
  switch(d->tiling)
  {
    case AVIF_TILING_ON:
    {
      size_t width_tile_size  = AVIF_DEFAULT_TILE_SIZE;
      size_t height_tile_size = AVIF_DEFAULT_TILE_SIZE;
      size_t max_threads;

      if(width >= 8192)
      {
        width_tile_size = AVIF_MAX_TILE_SIZE;
      }
      else if(width >= 6144) {
        width_tile_size = AVIF_MIN_TILE_SIZE * 4;
      }
      if(height >= 8192)
      {
        height_tile_size = AVIF_MAX_TILE_SIZE;
      }
      else if(height >= 6144) {
        height_tile_size = AVIF_MIN_TILE_SIZE * 4;
      }

      encoder->tileColsLog2 = floor_log2(width / width_tile_size) / 2;
      encoder->tileRowsLog2 = floor_log2(height / height_tile_size) / 2;

      /*
       * This should be set to the final number of tiles, based on
       * encoder->tileColsLog2 and encoder->tileRowsLog2.
       */
      max_threads = (1 << encoder->tileRowsLog2) * (1 << encoder->tileColsLog2);

      encoder->maxThreads = MIN(max_threads, dt_get_num_threads());
    }
    case AVIF_TILING_OFF:
      break;
  }

  dt_print(DT_DEBUG_IMAGEIO,
           "[avif quality: %u => maxQuantizer: %i, minQuantizer: %i, "
           "tileColsLog2: %i, tileRowsLog2: %i, threads: %i]",
           d->quality,
           encoder->maxQuantizer,
           encoder->minQuantizer,
           encoder->tileColsLog2,
           encoder->tileRowsLog2,
           encoder->maxThreads);

#ifdef HAVE_AVIF_GAIN_MAP
  if(image->gainMap) encoder->qualityGainMap = encoder->quality;
#endif

  result = avifEncoderWrite(encoder, image, &output);
  if(result != AVIF_RESULT_OK)
  {
    dt_print(DT_DEBUG_IMAGEIO, "avifEncoderWrite failed");
    rc = 1;
    goto out;
  }

  if(output.size == 0 || output.data == NULL)
  {
    dt_print(DT_DEBUG_IMAGEIO, "avifEncoderWrite returned empty data");
    result = AVIF_RESULT_UNKNOWN_ERROR;
    rc = 1;
    goto out;
  }

  /*
   * Write image to disk
   */
  FILE *f = NULL;
  size_t cnt = 0;

  f = g_fopen(filename, "wb");
  if(f == NULL)
  {
    rc = 1;
    goto out;
  }

  cnt = fwrite(output.data, 1, output.size, f);
  if(fclose(f) != 0 || cnt != output.size)
  {
    g_unlink(filename);
    rc = 1;
    goto out;
  }

  rc = 0; /* success */
out:

  if(result || rc)
    dt_print(DT_DEBUG_IMAGEIO, "%s `%s'%s%s",
        image     ? "Write AVIF image error"
                  : "Failed to create AVIF image",
        filename,
        result    ? " error: " : "",
        result    ? avifResultToString(result) : "");

  if(rgb.pixels) avifRGBImageFreePixels(&rgb);
  if(image) avifImageDestroy(image);
  if(encoder) avifEncoderDestroy(encoder);
  avifRWDataFree(&output);
  free(icc_profile_data);

  return rc;
}


size_t params_size(dt_imageio_module_format_t *self)
{
  return offsetof(dt_imageio_avif_t, hdr);
}

void *legacy_params(dt_imageio_module_format_t *self,
                    const void *const old_params,
                    const size_t old_params_size,
                    const int old_version,
                    int *new_version,
                    size_t *new_size)
{
  if(!old_params || (old_version != 1 && old_version != 2)) return NULL;
  const size_t size = old_version == 1 ? offsetof(dt_imageio_avif_t, subsample)
                                       : offsetof(dt_imageio_avif_t, gainmap);
  if(old_params_size != size) return NULL;

  dt_imageio_avif_t *n = calloc(1, sizeof(*n));
  if(!n) return NULL;
  memcpy(n, old_params, size);
  if(old_version == 1) n->subsample = AVIF_SUBSAMPLE_AUTO;

  *new_version = 3;
  *new_size = params_size(self);
  return n;
}

void *get_params(dt_imageio_module_format_t *self)
{
  dt_imageio_avif_t *d = calloc(1, sizeof(dt_imageio_avif_t));

  if(d == NULL)
  {
    return NULL;
  }

  d->bit_depth = dt_conf_get_int("plugins/imageio/format/avif/bpp");
  if(d->bit_depth != 10 && d->bit_depth != 12)
    d->bit_depth = 8;

  d->color_mode = dt_conf_get_bool("plugins/imageio/format/avif/color_mode");
  d->compression_type = dt_conf_get_int("plugins/imageio/format/avif/compression_type");

  switch(d->compression_type)
  {
    case AVIF_COMP_LOSSLESS:
      d->quality = 100;
      break;
    case AVIF_COMP_LOSSY:
      d->quality = dt_conf_get_int("plugins/imageio/format/avif/quality");
      break;
  }

  d->tiling = !dt_conf_get_bool("plugins/imageio/format/avif/tiling");
  d->subsample = dt_conf_get_int("plugins/imageio/format/avif/subsample");
  d->gainmap = dt_conf_get_bool("plugins/imageio/format/avif/gainmap");

  return d;
}

int set_params(dt_imageio_module_format_t *self,
               const void *params,
               const int size)
{
  if(!params || size < 0 || (size_t)size != self->params_size(self)) return 1;
  const dt_imageio_avif_t *d = (dt_imageio_avif_t *)params;
#ifndef HAVE_AVIF_GAIN_MAP
  if(d->gainmap) return _gainmap_unavailable();
#endif

  dt_imageio_avif_gui_t *g = self->gui_data;
  dt_bauhaus_combobox_set_from_value(g->bit_depth, d->bit_depth);
  dt_bauhaus_combobox_set(g->color_mode, d->color_mode);
  dt_bauhaus_combobox_set(g->tiling, d->tiling);
  dt_bauhaus_combobox_set(g->compression_type, d->compression_type);
  dt_bauhaus_slider_set(g->quality, d->quality);
  dt_bauhaus_combobox_set(g->subsample, d->subsample);
#ifdef HAVE_AVIF_GAIN_MAP
  dt_bauhaus_toggle_set(g->gainmap, d->gainmap);
#endif

  return 0;
}

void free_params(dt_imageio_module_format_t *self,
                 dt_imageio_module_data_t *params)
{
  free(params);
}


int bpp(struct dt_imageio_module_data_t *data)
{
  return 32; /* always request float */
}

int levels(struct dt_imageio_module_data_t *data)
{
  const dt_imageio_avif_t *d = (dt_imageio_avif_t *)data;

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
  return "image/avif";
}

const char *extension(dt_imageio_module_data_t *data)
{
  return "avif";
}

const char *name()
{
  return _("AVIF");
}

int flags(struct dt_imageio_module_data_t *data)
{
  /*
   * As of exiv2 0.27.5 there is no write support for the AVIF format, so
   * we do not return the XMP supported flag currently.
   * Once exiv2 write support is there, the flag can be returned, and the
   * direct XMP embedding workaround using avifImageSetMetadataXMP() above
   * can be removed.
   */
  return 0; /* FORMAT_FLAGS_SUPPORT_XMP; */
}

static void bit_depth_changed(GtkWidget *widget, gpointer user_data)
{
  const uint32_t idx = dt_bauhaus_combobox_get(widget);

  dt_conf_set_int("plugins/imageio/format/avif/bpp", avif_bit_depth[idx].bit_depth);
}

static void color_mode_changed(GtkWidget *widget, gpointer user_data)
{
  const enum avif_color_mode_e color_mode = dt_bauhaus_combobox_get(widget);

  dt_conf_set_bool("plugins/imageio/format/avif/color_mode", color_mode);
}

static void tiling_changed(GtkWidget *widget, gpointer user_data)
{
  const enum avif_tiling_e tiling = dt_bauhaus_combobox_get(widget);

  dt_conf_set_bool("plugins/imageio/format/avif/tiling", !tiling);
}

static void compression_type_changed(GtkWidget *widget, gpointer user_data)
{
  const enum avif_compression_type_e compression_type = dt_bauhaus_combobox_get(widget);
  dt_imageio_module_format_t *module = (dt_imageio_module_format_t *)user_data;
  dt_imageio_avif_gui_t *gui = module->gui_data;

  dt_conf_set_int("plugins/imageio/format/avif/compression_type", compression_type);

  gtk_widget_set_visible(gui->quality, compression_type != AVIF_COMP_LOSSLESS);
  gtk_widget_set_visible(gui->subsample, compression_type != AVIF_COMP_LOSSLESS);
}

static void quality_changed(GtkWidget *slider, gpointer user_data)
{
  const uint32_t quality = (int)dt_bauhaus_slider_get(slider);
  dt_conf_set_int("plugins/imageio/format/avif/quality", quality);
}

static void subsample_changed(GtkWidget *widget, gpointer user_data)
{
  const enum avif_subsample_e subsample = dt_bauhaus_combobox_get(widget);
  dt_conf_set_int("plugins/imageio/format/avif/subsample", subsample);
}

#ifdef HAVE_AVIF_GAIN_MAP
static void _gainmap_changed(GtkWidget *widget, gpointer user_data)
{
  dt_conf_set_bool("plugins/imageio/format/avif/gainmap", dt_bauhaus_toggle_get(widget));
}
#endif

void gui_init(dt_imageio_module_format_t *self)
{
  dt_imageio_avif_gui_t *gui = malloc(sizeof(dt_imageio_avif_gui_t));
  const uint32_t bit_depth = dt_conf_get_int("plugins/imageio/format/avif/bpp");
  const enum avif_color_mode_e color_mode = dt_conf_get_bool("plugins/imageio/format/avif/color_mode");
  const enum avif_tiling_e tiling = !dt_conf_get_bool("plugins/imageio/format/avif/tiling");
  const enum avif_compression_type_e compression_type = dt_conf_get_int("plugins/imageio/format/avif/compression_type");
  const uint32_t quality = dt_conf_get_int("plugins/imageio/format/avif/quality");

  self->gui_data = (void *)gui;

  /*
   * Bit depth combo box
   */
  gui->bit_depth = dt_bauhaus_combobox_new_action(DT_ACTION(self));

  dt_bauhaus_widget_set_label(gui->bit_depth, NULL, N_("bit depth"));
  size_t idx = 0;
  for(size_t i = 0; avif_bit_depth[i].name != NULL; i++)
  {
    dt_bauhaus_combobox_add_full(gui->bit_depth,
                                 _(avif_bit_depth[i].name),
                                 DT_BAUHAUS_COMBOBOX_ALIGN_RIGHT,
                                 GINT_TO_POINTER(avif_bit_depth[i].bit_depth),
                                 NULL,
                                 TRUE); 

    if(avif_bit_depth[i].bit_depth == bit_depth)
      idx = i;
  }
  dt_bauhaus_combobox_set(gui->bit_depth, idx);

  gtk_widget_set_tooltip_text(gui->bit_depth,
          _("color information stored in an image, higher is better.\n"
            "PQ and HLG output use at least 10 bits"));

  /*
   * Color mode combo box
   */
  DT_BAUHAUS_COMBOBOX_NEW_FULL(gui->color_mode, self, NULL, N_("B&W as grayscale"),
                               _("saving as grayscale will reduce the size for black & white images"), color_mode,
                               color_mode_changed, self, N_("no"), N_("yes"));

  dt_bauhaus_combobox_set_default(gui->color_mode,
                                  dt_confgen_get_bool("plugins/imageio/format/avif/color_mode", DT_DEFAULT));

  /*
   * Tiling combo box
   */
  DT_BAUHAUS_COMBOBOX_NEW_FULL(gui->tiling, self, NULL, N_("tiling"),
                               _("tile an image into segments.\n\n"
                                 "makes encoding faster, but increases the file size. "
                                 "the loss of image quality is negligible."),
                               tiling, tiling_changed, self,
                               N_("on"), N_("off"));

  /*
   * Compression type combo box
   */
  gui->compression_type = dt_bauhaus_combobox_new_action(DT_ACTION(self));
  dt_bauhaus_widget_set_label(gui->compression_type,
                              NULL,
                              N_("compression"));
  dt_bauhaus_combobox_add(gui->compression_type,
                          _(avif_get_compression_string(AVIF_COMP_LOSSLESS)));
  dt_bauhaus_combobox_add(gui->compression_type,
                          _(avif_get_compression_string(AVIF_COMP_LOSSY)));
  dt_bauhaus_combobox_set(gui->compression_type, compression_type);

  gtk_widget_set_tooltip_text(gui->compression_type,
          _("the compression for the image"));

  dt_bauhaus_combobox_set_default(gui->compression_type,
                                  dt_confgen_get_int("plugins/imageio/format/avif/compression_type", DT_DEFAULT));

  /*
   * Quality combo box
   */
  gui->quality = dt_bauhaus_slider_new_with_range((dt_iop_module_t*)self,
                                                  dt_confgen_get_int("plugins/imageio/format/avif/quality", DT_MIN), /* min */
                                                  dt_confgen_get_int("plugins/imageio/format/avif/quality", DT_MAX), /* max */
                                                  1, /* step */
                                                  dt_confgen_get_int("plugins/imageio/format/avif/quality", DT_DEFAULT), /* default */
                                                  0); /* digits */
  dt_bauhaus_widget_set_label(gui->quality,  NULL, N_("quality"));

  gtk_widget_set_tooltip_text(gui->quality,
          _("the quality of an image, less quality means fewer details"));

  dt_bauhaus_slider_set(gui->quality, quality);

  gtk_widget_set_visible(gui->quality, compression_type != AVIF_COMP_LOSSLESS);
  gtk_widget_set_no_show_all(gui->quality, TRUE);

  /*
   * Chroma subsampling combo box
   */
  const enum avif_subsample_e subsample = dt_conf_get_int("plugins/imageio/format/avif/subsample");

  DT_BAUHAUS_COMBOBOX_NEW_FULL(gui->subsample, self, NULL, N_("chroma subsampling"),
                               _("chroma subsampling setting for AVIF encoder.\n"
                                 "auto - use subsampling determined by the quality value\n"
                                 "      (5-80: YUV420, 81-90: YUV422, 91-100: YUV444)\n"
                                 "4:4:4 - no chroma subsampling\n"
                                 "4:2:2 - color sampling rate halved horizontally\n"
                                 "4:2:0 - color sampling rate halved horizontally and vertically"),
                               subsample, subsample_changed, self,
                               N_("auto"), N_("4:4:4"), N_("4:2:2"), N_("4:2:0"));

  dt_bauhaus_combobox_set_default(gui->subsample,
                                  dt_confgen_get_int("plugins/imageio/format/avif/subsample", DT_DEFAULT));

  gtk_widget_set_visible(gui->subsample, compression_type != AVIF_COMP_LOSSLESS);
  gtk_widget_set_no_show_all(gui->subsample, TRUE);

  g_signal_connect(G_OBJECT(gui->bit_depth),
                   "value-changed",
                   G_CALLBACK(bit_depth_changed),
                   NULL);
  g_signal_connect(G_OBJECT(gui->compression_type),
                   "value-changed",
                   G_CALLBACK(compression_type_changed),
                   (gpointer)self);
  g_signal_connect(G_OBJECT(gui->quality),
                   "value-changed",
                   G_CALLBACK(quality_changed),
                   NULL);

  self->widget = dt_gui_vbox(gui->bit_depth, gui->color_mode, gui->tiling,
                             gui->compression_type, gui->quality, gui->subsample);
#ifdef HAVE_AVIF_GAIN_MAP
  gui->gainmap = dt_bauhaus_toggle_new((dt_iop_module_t *)self);
  dt_bauhaus_widget_set_label(gui->gainmap, NULL, N_("add HDR gain map"));
  gtk_widget_set_tooltip_text(gui->gainmap,
                              _("render the same edit for SDR and HDR in one AVIF.\n"
                                "choose sRGB or Display P3 for SDR. a PQ profile selects sRGB for SDR.\n"
                                "the HDR render uses PQ Rec2020"));
  dt_bauhaus_toggle_set_default(gui->gainmap,
                               dt_confgen_get_bool("plugins/imageio/format/avif/gainmap", DT_DEFAULT));
  dt_bauhaus_toggle_set(gui->gainmap, dt_conf_get_bool("plugins/imageio/format/avif/gainmap"));
  g_object_set_data(G_OBJECT(self->widget), "dt-hdr-gainmap", gui->gainmap);
  dt_gui_box_add(self->widget, gui->gainmap);
  g_signal_connect(G_OBJECT(gui->gainmap), "value-changed", G_CALLBACK(_gainmap_changed), NULL);
#endif
}

void gui_cleanup(dt_imageio_module_format_t *self)
{
  free(self->gui_data);
}

void gui_reset(dt_imageio_module_format_t *self)
{
  dt_imageio_avif_gui_t *gui = self->gui_data;

  const uint32_t bit_depth = dt_confgen_get_int("plugins/imageio/format/avif/bpp", DT_DEFAULT);
  const enum avif_color_mode_e color_mode = dt_confgen_get_bool("plugins/imageio/format/avif/color_mode", DT_DEFAULT);
  const enum avif_tiling_e tiling = !dt_confgen_get_bool("plugins/imageio/format/avif/tiling", DT_DEFAULT);
  const enum avif_compression_type_e compression_type = dt_confgen_get_int("plugins/imageio/format/avif/compression_type", DT_DEFAULT);
  const uint32_t quality = dt_confgen_get_int("plugins/imageio/format/avif/quality", DT_DEFAULT);
  const enum avif_subsample_e subsample = dt_confgen_get_int("plugins/imageio/format/avif/subsample", DT_DEFAULT);

  size_t idx = 0;
  for(size_t i = 0; avif_bit_depth[i].name != NULL; ++i)
  {
    if(avif_bit_depth[i].bit_depth == bit_depth)
    {
      idx = i;
      break;
    }
  }
  dt_bauhaus_combobox_set(gui->bit_depth, idx);
  dt_bauhaus_combobox_set(gui->color_mode, color_mode);
  dt_bauhaus_combobox_set(gui->tiling, tiling);
  dt_bauhaus_combobox_set(gui->compression_type, compression_type);
  dt_bauhaus_slider_set(gui->quality, quality);
  dt_bauhaus_combobox_set(gui->subsample, subsample);
#ifdef HAVE_AVIF_GAIN_MAP
  dt_bauhaus_widget_reset(gui->gainmap);
#endif
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
