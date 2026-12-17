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

#include "common/colorspaces.h"
#include "common/darktable.h"
#include "common/exif.h"
#include "common/image.h"
#include "common/mipmap_cache.h"
#include "develop/imageop.h"
#include "imageio/imageio_common.h"
#include "imageio/imageio_ultrahdr.h"

#include <ultrahdr_api.h>

#ifdef HAVE_IMATH
#include "Imath/half.h"
#else
typedef union fp32_t
{
  uint32_t u;
  float f;
} fp32_t;

// fallback if the Imath implementation with intrinsics is not available,
// from https://gist.github.com/rygorous/2156668
static inline float _half_to_float(const uint16_t h)
{
  static const fp32_t magic = { 113 << 23 };
  static const uint32_t shifted_exp = 0x7c00 << 13; // exponent mask after shift
  fp32_t o;

  o.u = (h & 0x7fff) << 13;           // exponent/mantissa bits
  const uint32_t exp = shifted_exp & o.u;
  o.u += (127 - 15) << 23;            // exponent adjust

  if(exp == shifted_exp)              // Inf/NaN
    o.u += (128 - 16) << 23;
  else if(exp == 0)                   // zero/denormal
  {
    o.u += 1 << 23;
    o.f -= magic.f;
  }

  o.u |= (h & 0x8000) << 16;          // sign bit
  return o.f;
}
#define imath_half_to_float _half_to_float
#endif

static int _cicp_primaries(const uhdr_color_gamut_t cg)
{
  switch(cg)
  {
    case UHDR_CG_DISPLAY_P3:
      return DT_CICP_COLOR_PRIMARIES_P3;
    case UHDR_CG_BT_2100:
      return DT_CICP_COLOR_PRIMARIES_REC2020;
    default:
      // libultrahdr treats an unspecified gamut as BT.709 too
      return DT_CICP_COLOR_PRIMARIES_REC709;
  }
}

dt_imageio_retval_t dt_imageio_open_ultrahdr(dt_image_t *img,
                                             const char *filename,
                                             dt_mipmap_buffer_t *mbuf)
{
  gchar *data = NULL;
  gsize size = 0;
  if(!g_file_get_contents(filename, &data, &size, NULL))
    return DT_IMAGEIO_FILE_NOT_FOUND;

  // plain JPEGs, and JPEGs whose gain map cannot be parsed or applied,
  // are left to the JPEG loader, which loads the SDR base image
  if(size > G_MAXINT || !is_uhdr_image(data, (int)size))
  {
    g_free(data);
    return DT_IMAGEIO_UNSUPPORTED_FORMAT;
  }

  dt_imageio_retval_t ret = DT_IMAGEIO_UNSUPPORTED_FORMAT;
  uhdr_codec_private_t *dec = uhdr_create_decoder();
  if(!dec)
  {
    g_free(data);
    return DT_IMAGEIO_UNSUPPORTED_FORMAT;
  }

  uhdr_compressed_image_t compressed =
  {
    .data = data,
    .data_sz = size,
    .capacity = size,
    .cg = UHDR_CG_UNSPECIFIED,
    .ct = UHDR_CT_UNSPECIFIED,
    .range = UHDR_CR_UNSPECIFIED
  };

  // linear half float is the only output that keeps the full HDR
  // rendition unclipped: 1.0 is SDR white, highlights go up to the
  // gain map's maximum boost. no display boost is set, so the gain map
  // is applied at full weight
  uhdr_error_info_t err = uhdr_dec_set_image(dec, &compressed);
  if(err.error_code == UHDR_CODEC_OK)
    err = uhdr_dec_set_out_img_format(dec, UHDR_IMG_FMT_64bppRGBAHalfFloat);
  if(err.error_code == UHDR_CODEC_OK)
    err = uhdr_dec_set_out_color_transfer(dec, UHDR_CT_LINEAR);
  if(err.error_code == UHDR_CODEC_OK)
    err = uhdr_decode(dec);

  uhdr_raw_image_t *raw = err.error_code == UHDR_CODEC_OK ? uhdr_get_decoded_image(dec) : NULL;
  if(!raw)
  {
    dt_print(DT_DEBUG_IMAGEIO,
             "[ultrahdr_open] cannot apply the gain map of '%s', loading the base image: %s",
             filename, err.has_detail ? err.detail : "unknown error");
    ret = DT_IMAGEIO_UNSUPPORTED_FORMAT;
    goto out;
  }

  if(!img->exif_inited)
    (void)dt_exif_read(img, filename);

  const size_t width = raw->w;
  const size_t height = raw->h;
  const size_t stride = raw->stride[UHDR_PLANE_PACKED];

  img->width = width;
  img->height = height;
  img->buf_dsc.channels = 4;
  img->buf_dsc.datatype = TYPE_FLOAT;
  img->buf_dsc.cst = IOP_CS_RGB;
  img->buf_dsc.filters = 0u;

  float *mipbuf = (float *)dt_mipmap_cache_alloc(mbuf, img);
  if(!mipbuf)
  {
    ret = DT_IMAGEIO_CACHE_FULL;
    goto out;
  }

  const uint16_t *const restrict in = (const uint16_t *)raw->planes[UHDR_PLANE_PACKED];
  DT_OMP_FOR(collapse(2))
  for(size_t y = 0; y < height; y++)
    for(size_t x = 0; x < width; x++)
    {
      const uint16_t *pixel = in + 4 * (y * stride + x);
      float *out = mipbuf + 4 * (y * width + x);
      out[0] = imath_half_to_float(pixel[0]);
      out[1] = imath_half_to_float(pixel[1]);
      out[2] = imath_half_to_float(pixel[2]);
      out[3] = 0.0f;
    }

  // the base image's ICC profile describes the SDR rendition only:
  // colorin takes the decoded linear primaries from this matrix instead
  dt_imageio_set_cicp_primaries_matrix(img, _cicp_primaries(raw->cg));

  img->flags &= ~(DT_IMAGE_RAW | DT_IMAGE_S_RAW | DT_IMAGE_LDR);
  img->flags |= DT_IMAGE_HDR;
  img->loader = LOADER_JPEG;
  ret = DT_IMAGEIO_OK;

out:
  uhdr_release_decoder(dec);
  g_free(data);
  return ret;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
