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
#include "common/colorspaces.h"
#include "common/hdr-transfer.h"
#include "control/conf.h"
#include "control/control.h"
#include "imageio/imageio_common.h"
#include "imageio/format/imageio_format_api.h"

#include <glib/gstdio.h>
#include <fcntl.h>
#include <ultrahdr_api.h>

DT_MODULE(1)

typedef struct dt_imageio_ultrahdr_t
{
  dt_imageio_module_data_t global;
  int quality;
} dt_imageio_ultrahdr_t;

#define QUALITY_KEY "plugins/imageio/format/ultrahdr/quality"

static gboolean _codec_ok(const uhdr_error_info_t status)
{
  if(status.error_code == UHDR_CODEC_OK) return TRUE;
  dt_print(DT_DEBUG_ALWAYS, "[ultra HDR JPEG] %s", status.detail);
  dt_control_log(_("could not export Ultra HDR JPEG: %s"), status.detail);
  return FALSE;
}

// the primary's length and the gain map's offset change when Exiv2 writes photo metadata.
// MP Index offsets are relative to the TIFF header inside the MPF APP2 marker (CIPA DC-007)
static guint32 _read_uint(const uint8_t *p, const size_t bytes, const gboolean big)
{
  guint32 v = 0;
  for(size_t i = 0; i < bytes; i++)
    v = (v << 8) | p[big ? i : bytes - 1 - i];
  return v;
}

static gboolean _update_mp_index(uint8_t *jpeg, const size_t size)
{
  if(size > UINT32_MAX) return FALSE;
  for(size_t pos = 2; pos + 4 <= size && jpeg[pos] == 0xff; )
  {
    const int marker = jpeg[pos + 1];
    const size_t len = _read_uint(jpeg + pos + 2, 2, TRUE);
    if(marker == 0xda || len < 2 || len > size - pos - 2) break;
    if(marker == 0xe2 && len >= 14 && !memcmp(jpeg + pos + 4, "MPF", 4))
    {
      uint8_t *tiff = jpeg + pos + 8;
      const size_t length = len - 6;
      const gboolean big = tiff[0] == 'M';
      const size_t ifd = _read_uint(tiff + 4, 4, big);
      if(ifd > length - 2) return FALSE;
      const size_t count = _read_uint(tiff + ifd, 2, big);
      if(count > (length - ifd - 2) / 12) return FALSE;
      for(size_t i = 0; i < count; i++)
      {
        const uint8_t *tag = tiff + ifd + 2 + i * 12;
        if(_read_uint(tag, 2, big) != 0xb002) continue;
        const size_t entries = _read_uint(tag + 8, 4, big);
        if(length < 32 || entries > length - 32 || _read_uint(tag + 4, 4, big) != 32)
          return FALSE;
        const uint32_t primary = (uint32_t)size;
        const uint32_t offset = (uint32_t)(size - pos - 8);
        const uint32_t primary_encoded = big ? GUINT32_TO_BE(primary) : GUINT32_TO_LE(primary);
        const uint32_t offset_encoded = big ? GUINT32_TO_BE(offset) : GUINT32_TO_LE(offset);
        memcpy(tiff + entries + 4, &primary_encoded, 4);
        memcpy(tiff + entries + 24, &offset_encoded, 4);
        return TRUE;
      }
      return FALSE;
    }
    pos += len + 2;
  }
  return FALSE;
}

static gboolean _write_container(const char *filename, uhdr_compressed_image_t *encoded,
                                 dt_imageio_rendition_context_t *context)
{
  uhdr_codec_private_t *dec = uhdr_create_decoder();
  if(!dec) return FALSE;
  gboolean ok = FALSE;
  gchar *dir = g_path_get_dirname(filename);
  gchar *tmp = g_build_filename(dir, ".darktable-uhdr-XXXXXX", NULL);
  g_free(dir);
  gint fd = -1;
  if(!_codec_ok(uhdr_dec_set_image(dec, encoded)) || !_codec_ok(uhdr_dec_probe(dec))) goto end;
  const uhdr_mem_block_t *base = uhdr_dec_get_base_image(dec);
  const uhdr_mem_block_t *map = uhdr_dec_get_gainmap_image(dec);
  fd = g_mkstemp_full(tmp, O_RDWR | O_BINARY, 0666);
  if(fd < 0) goto end;
  if(!g_close(fd, NULL)) goto end;
  if(!g_file_set_contents(tmp, base->data, base->data_sz, NULL)
     || dt_imageio_rendition_metadata(context, tmp)) goto end;

  gchar *primary = NULL;
  gsize length = 0;
  if(!g_file_get_contents(tmp, &primary, &length, NULL)) goto end;
  if(_update_mp_index((uint8_t *)primary, length))
  {
    FILE *f = g_fopen(tmp, "wb");
    if(f)
    {
      ok = fwrite(primary, 1, length, f) == length
        && fwrite(map->data, 1, map->data_sz, f) == map->data_sz;
      if(fclose(f)) ok = FALSE;
      if(ok) ok = !g_rename(tmp, filename);
    }
  }
  g_free(primary);
end:
  if(fd >= 0 && !ok) g_unlink(tmp);
  g_free(tmp);
  uhdr_release_decoder(dec);
  return ok;
}

int write_renditions(dt_imageio_module_data_t *data, const char *filename, const float *pixels,
                     const dt_color_encoding_t *encoding, dt_imageio_rendition_context_t *context)
{
  const dt_imageio_ultrahdr_t *p = (const dt_imageio_ultrahdr_t *)data;
  const int transfer = dt_colorspaces_hdr_transfer(encoding->type);
  const gboolean p3 = encoding->type == DT_COLORSPACE_PQ_P3 || encoding->type == DT_COLORSPACE_HLG_P3;
  const size_t count = (size_t)data->width * data->height;
  uhdr_codec_private_t *enc = uhdr_create_encoder();
  uint32_t *packed = dt_alloc_align_type(uint32_t, count);
  gboolean ok = FALSE;
  if(!enc || !packed) goto end;

  // HLG needs colorout's gamut-dependent OOTF to recover absolute display light
  float peak_signal = 0.0f;
  DT_OMP_FOR(reduction(max:peak_signal))
  for(size_t i = 0; i < count; i++)
  {
    dt_aligned_pixel_t rgb;
    copy_pixel(rgb, pixels + 4*i);
    if(transfer != DT_HDR_PQ)
    {
      dt_hdr_decode(rgb, transfer);
      dt_hdr_encode(rgb, DT_HDR_PQ);
    }
    peak_signal = fmaxf(peak_signal, fmaxf(rgb[0], fmaxf(rgb[1], rgb[2])));
    uint32_t pixel = 3u << 30;
    for(int c = 0; c < 3; c++)
      pixel |= (uint32_t)(CLIP(rgb[c]) * 1023.0f + 0.5f) << (10*c);
    packed[i] = pixel;
  }
  uhdr_raw_image_t raw = {
    .fmt = UHDR_IMG_FMT_32bppRGBA1010102,
    .cg = p3 ? UHDR_CG_DISPLAY_P3 : UHDR_CG_BT_2100, .ct = UHDR_CT_PQ, .range = UHDR_CR_FULL_RANGE,
    .w = data->width, .h = data->height, .planes = { packed }, .stride = { data->width }
  };
  if(!_codec_ok(uhdr_enc_set_raw_image(enc, &raw, UHDR_HDR_IMG))) goto end;

  const float *base = dt_imageio_render_next(context);
  if(!base) goto end;
  DT_OMP_FOR()
  for(size_t i = 0; i < count; i++)
  {
    uint32_t pixel = 0xff000000u;
    for(int c = 0; c < 3; c++)
      pixel |= (uint32_t)dt_display_to_8bit(base[4*i+c]) << (8*c);
    packed[i] = pixel;
  }
  raw.fmt = UHDR_IMG_FMT_32bppRGBA8888;
  raw.ct = UHDR_CT_SRGB;
  // the gain map requires a nonempty display interval even for a dark image
  const float peak = CLAMP(ceilf(DT_HDR_REFERENCE_WHITE_NITS * dt_hdr_pq_decode(peak_signal)),
                           DT_HDR_REFERENCE_WHITE_NITS + 1.0f, DT_HDR_PQ_PEAK_NITS);
  if(!_codec_ok(uhdr_enc_set_raw_image(enc, &raw, UHDR_SDR_IMG))
     || !_codec_ok(uhdr_enc_set_target_display_peak_brightness(enc, peak))
     || !_codec_ok(uhdr_enc_set_using_multi_channel_gainmap(enc, 1))
     || !_codec_ok(uhdr_enc_set_preset(enc, UHDR_USAGE_BEST_QUALITY))
     || !_codec_ok(uhdr_enc_set_quality(enc, p->quality, UHDR_BASE_IMG))
     || !_codec_ok(uhdr_enc_set_quality(enc, p->quality, UHDR_GAIN_MAP_IMG))
     || !_codec_ok(uhdr_encode(enc))) goto end;
  ok = _write_container(filename, uhdr_get_encoded_stream(enc), context);
end:
  dt_free_align(packed);
  if(enc) uhdr_release_encoder(enc);
  return !ok;
}

size_t params_size(dt_imageio_module_format_t *self)
{
  return sizeof(dt_imageio_ultrahdr_t);
}

void *get_params(dt_imageio_module_format_t *self)
{
  dt_imageio_ultrahdr_t *p = calloc(1, sizeof(*p));
  p->quality = dt_conf_get_int(QUALITY_KEY);
  return p;
}

void free_params(dt_imageio_module_format_t *self, dt_imageio_module_data_t *p)
{
  free(p);
}

int set_params(dt_imageio_module_format_t *self, const void *params, const int size)
{
  if(size != sizeof(dt_imageio_ultrahdr_t)) return 1;
  const dt_imageio_ultrahdr_t *p = params;
  dt_bauhaus_slider_set(self->widget, p->quality);
  return 0;
}

const char *name(void)
{
  return _("JPEG (Ultra HDR)");
}

const char *mime(dt_imageio_module_data_t *p)
{
  return "image/jpeg";
}

const char *extension(dt_imageio_module_data_t *p)
{
  return "jpg";
}

int flags(dt_imageio_module_data_t *data)
{
  return FORMAT_FLAGS_GAIN_MAP;
}

int bpp(dt_imageio_module_data_t *p)
{
  return 32;
}

int levels(dt_imageio_module_data_t *p)
{
  return IMAGEIO_RGB | IMAGEIO_INT10;
}

void init(dt_imageio_module_format_t *self)
{
}

void cleanup(dt_imageio_module_format_t *self)
{
}

static void _quality_changed(GtkWidget *slider, gpointer user_data)
{
  dt_conf_set_int(QUALITY_KEY, dt_bauhaus_slider_get(slider));
}

void gui_init(dt_imageio_module_format_t *self)
{
  self->widget = dt_bauhaus_slider_new_with_range((dt_iop_module_t *)self,
    dt_confgen_get_int(QUALITY_KEY, DT_MIN), dt_confgen_get_int(QUALITY_KEY, DT_MAX), 1,
    dt_confgen_get_int(QUALITY_KEY, DT_DEFAULT), 0);
  dt_bauhaus_widget_set_label(self->widget, NULL, N_("quality"));
  dt_bauhaus_slider_set(self->widget, dt_conf_get_int(QUALITY_KEY));
  gtk_widget_set_tooltip_text(self->widget,
    _("select a PQ or HLG output profile; both renditions use its color primaries"));
  g_signal_connect(self->widget, "value-changed", G_CALLBACK(_quality_changed), NULL);
}

void gui_reset(dt_imageio_module_format_t *self)
{
  dt_bauhaus_slider_set(self->widget, dt_confgen_get_int(QUALITY_KEY, DT_DEFAULT));
}

void gui_cleanup(dt_imageio_module_format_t *self)
{
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
