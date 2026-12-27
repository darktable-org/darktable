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

#include "common/darktable.h"
#include "common/hdr-transfer.h"
#include "common/iop_profile.h"
#include "control/control.h"
#include "imageio/format/jpeg.h"
#include "imageio/imageio_common.h"

#include <ultrahdr_api.h>

gboolean dt_imageio_write_ultrahdr(const dt_imageio_jpeg_params_t *params,
                                  const char *filename,
                                  const char *base_filename,
                                  const float *const restrict rgba,
                                  const dt_colorspaces_color_profile_type_t sdr_type,
                                  const dt_colorspaces_color_profile_type_t hdr_type)
{
  const size_t width = params->global.width;
  const size_t height = params->global.height;
  const size_t pixels = width * height;
  const int scales[] = { 1, 2, 4 };
  const int scale = scales[CLAMP(params->gainmap_downscale, 0, (int)G_N_ELEMENTS(scales) - 1)];
  gboolean success = FALSE;
  GError *error = NULL;
  GMappedFile *base = g_mapped_file_new(base_filename, FALSE, &error);
  uhdr_codec_private_t *enc = uhdr_create_encoder();
  uint32_t *packed = dt_alloc_align_type(uint32_t, pixels);
  if(!base || !enc || !packed) goto out;

  DT_OMP_FOR_SIMD()
  for(size_t k = 0; k < pixels; k++)
  {
    const float *const restrict in_pixel = &rgba[4 * k];

    // fminf/fmaxf map NaN to 0 and keep the loop vectorizable
    const uint32_t r = (uint32_t)(fminf(fmaxf(in_pixel[0], 0.0f), 1.0f) * 1023.0f + 0.5f);
    const uint32_t g = (uint32_t)(fminf(fmaxf(in_pixel[1], 0.0f), 1.0f) * 1023.0f + 0.5f);
    const uint32_t b = (uint32_t)(fminf(fmaxf(in_pixel[2], 0.0f), 1.0f) * 1023.0f + 0.5f);

    packed[k] = r | (g << 10) | (b << 20) | (0x3u << 30);
  }

  uhdr_raw_image_t hdr = {
    .fmt = UHDR_IMG_FMT_32bppRGBA1010102,
    .cg = hdr_type == DT_COLORSPACE_PQ_P3 ? UHDR_CG_DISPLAY_P3 : UHDR_CG_BT_2100,
    .ct = UHDR_CT_PQ,
    .range = UHDR_CR_FULL_RANGE,
    .w = width,
    .h = height
  };
  hdr.planes[UHDR_PLANE_PACKED] = packed;
  hdr.stride[UHDR_PLANE_PACKED] = width;

  // the compressed SDR input is reused as the primary JPEG without re-encoding
  uhdr_compressed_image_t sdr = {
    .data = g_mapped_file_get_contents(base),
    .data_sz = g_mapped_file_get_length(base),
    .capacity = g_mapped_file_get_length(base),
    .cg = sdr_type == DT_COLORSPACE_DISPLAY_P3 ? UHDR_CG_DISPLAY_P3 : UHDR_CG_BT_709,
    .ct = UHDR_CT_SRGB,
    .range = UHDR_CR_FULL_RANGE
  };

  float max_cll = 0.0f, max_fall = 0.0f;
  dt_imageio_pq_light_level(rgba, pixels, &max_cll, &max_fall);
  const float peak = CLAMP(max_cll, DT_HDR_REFERENCE_WHITE_NITS, DT_HDR_PQ_PEAK_NITS);

  uhdr_error_info_t status = uhdr_enc_set_raw_image(enc, &hdr, UHDR_HDR_IMG);
  if(status.error_code == UHDR_CODEC_OK)
    status = uhdr_enc_set_compressed_image(enc, &sdr, UHDR_SDR_IMG);
  if(status.error_code == UHDR_CODEC_OK)
    status = uhdr_enc_set_quality(enc, params->gainmap_quality, UHDR_GAIN_MAP_IMG);
  if(status.error_code == UHDR_CODEC_OK)
    status = uhdr_enc_set_gainmap_scale_factor(enc, scale);
  if(status.error_code == UHDR_CODEC_OK)
    status = uhdr_enc_set_target_display_peak_brightness(enc, peak);
  if(status.error_code == UHDR_CODEC_OK && peak > DT_HDR_REFERENCE_WHITE_NITS)
  {
    // near-black outliers can consume most of the 8-bit gain map and cause banding in gradients
    const float boost = fmaxf(dt_ioppr_profile_headroom(hdr_type), peak / DT_HDR_REFERENCE_WHITE_NITS);
    status = uhdr_enc_set_min_max_content_boost(enc, 1.0f / boost, boost);
  }
  if(status.error_code == UHDR_CODEC_OK)
    status = uhdr_enc_set_output_format(enc, UHDR_CODEC_JPG);
  if(status.error_code == UHDR_CODEC_OK)
    status = uhdr_encode(enc);
  if(status.error_code != UHDR_CODEC_OK)
  {
    dt_print(DT_DEBUG_IMAGEIO, "[ultrahdr] encoder error %d: %s", status.error_code,
             status.has_detail ? status.detail : "unknown error");
    goto out;
  }

  const uhdr_compressed_image_t *out = uhdr_get_encoded_stream(enc);
  if(out && out->data && out->data_sz)
    success = g_file_set_contents(filename, out->data, out->data_sz, &error);

out:
  if(error)
  {
    dt_print(DT_DEBUG_IMAGEIO, "[ultrahdr] %s", error->message);
    g_error_free(error);
  }
  if(enc) uhdr_release_encoder(enc);
  dt_free_align(packed);
  if(base) g_mapped_file_unref(base);
  return success;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
