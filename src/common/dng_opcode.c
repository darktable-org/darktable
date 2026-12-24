/*
    This file is part of darktable,
    Copyright (C) 2011-2023 darktable developers.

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

#include <glib.h>
#include <stdio.h>

#include "debug.h"
#include "dng_opcode.h"
#include "common/math.h"
#include "develop/imageop.h"

#define OPCODE_ID_GAINMAP (9)
#define OPCODE_ID_WARP_RECTILINEAR (1)
#define OPCODE_ID_VIGNETTE_RADIAL (3)

/* Sizes of the fixed-width values serialized in DNG opcode data. */
#define DNG_UINT32_SIZE (4)
#define DNG_FLOAT_SIZE (4)
#define DNG_DOUBLE_SIZE (8)

/* DNG opcode lists start with an opcode count. Each opcode then has a header
 * containing four uint32 values: ID, version, flags, and parameter byte count. */
#define OPCODE_LIST_HEADER_SIZE (DNG_UINT32_SIZE)
#define OPCODE_HEADER_SIZE (4 * DNG_UINT32_SIZE)

/* A GainMap payload has eleven 32-bit fields and four 64-bit floating-point
 * fields before its variable-length array of gain values. */
#define GAIN_MAP_HEADER_SIZE (11 * DNG_UINT32_SIZE + 4 * DNG_DOUBLE_SIZE)

/* WarpRectilinear has six coefficients per plane and a two-value center.
 * VignetteRadial has five coefficients and the same two-value center. */
#define WARP_COEFFICIENTS_PER_PLANE (6)
#define VIGNETTE_COEFFICIENTS (5)
#define OPCODE_CENTER_VALUES (2)
#define WARP_RECTILINEAR_SIZE(planes) \
  (DNG_UINT32_SIZE + DNG_DOUBLE_SIZE * ((planes) * WARP_COEFFICIENTS_PER_PLANE \
                                        + OPCODE_CENTER_VALUES))
#define VIGNETTE_RADIAL_SIZE \
  (DNG_DOUBLE_SIZE * (VIGNETTE_COEFFICIENTS + OPCODE_CENTER_VALUES))

static double _get_double(uint8_t *ptr)
{
  guint64 in;
  union {
    guint64 out;
    double v;
  } u;
  memcpy(&in, ptr, sizeof(in));
  u.out = GUINT64_FROM_BE(in);
  return u.v;
}

static float _get_float(uint8_t *ptr)
{
  guint32 in;
  union {
    guint32 out;
    float v;
  } u;
  memcpy(&in, ptr, sizeof(in));
  u.out = GUINT32_FROM_BE(in);
  return u.v;
}

static uint32_t _get_long(uint8_t *ptr)
{
  uint32_t in;
  memcpy(&in, ptr, sizeof(in));
  return GUINT32_FROM_BE(in);
}

/* Shared by OpcodeList2 and OpcodeList3. Returns FALSE on a malformed map, in
   which case the caller abandons the rest of the list, as before. */
static gboolean _parse_and_append_gain_map(uint8_t *param,
                                           const uint32_t param_size,
                                           GList **dng_gain_maps,
                                           const char *source)
{
  if(param_size < GAIN_MAP_HEADER_SIZE
     || (param_size - GAIN_MAP_HEADER_SIZE) % DNG_FLOAT_SIZE)
  {
    dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] Invalid GainMap size in %s", source);
    return FALSE;
  }

  const uint32_t gain_count = (param_size - GAIN_MAP_HEADER_SIZE) / DNG_FLOAT_SIZE;
#if SIZE_MAX < UINT64_MAX
  if(gain_count > (SIZE_MAX - sizeof(dt_dng_gain_map_t)) / sizeof(float))
  {
    dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] GainMap is too large in %s", source);
    return FALSE;
  }
#endif

  dt_dng_gain_map_t *gm =
    g_try_malloc(sizeof(dt_dng_gain_map_t) + gain_count * sizeof(float));
  if(!gm)
  {
    dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] Failed to allocate GainMap in %s", source);
    return FALSE;
  }
  gm->top           = _get_long(&param[0]);
  gm->left          = _get_long(&param[4]);
  gm->bottom        = _get_long(&param[8]);
  gm->right         = _get_long(&param[12]);
  gm->plane         = _get_long(&param[16]);
  gm->planes        = _get_long(&param[20]);
  gm->row_pitch     = _get_long(&param[24]);
  gm->col_pitch     = _get_long(&param[28]);
  gm->map_points_v  = _get_long(&param[32]);
  gm->map_points_h  = _get_long(&param[36]);
  gm->map_spacing_v = _get_double(&param[40]);
  gm->map_spacing_h = _get_double(&param[48]);
  gm->map_origin_v  = _get_double(&param[56]);
  gm->map_origin_h  = _get_double(&param[64]);
  gm->map_planes    = _get_long(&param[72]);

  const uint64_t map_points = (uint64_t)gm->map_points_v * gm->map_points_h;
  if(gm->map_planes && map_points > UINT64_MAX / gm->map_planes)
  {
    dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] Invalid GainMap dimensions in %s", source);
    g_free(gm);
    return FALSE;
  }

  const uint64_t expected_gain_count = map_points * gm->map_planes;
  if(expected_gain_count != gain_count)
  {
    dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] Invalid GainMap data length in %s", source);
    g_free(gm);
    return FALSE;
  }

  for(uint32_t i = 0; i < gain_count; i++)
    gm->map_gain[i] = _get_float(&param[GAIN_MAP_HEADER_SIZE + DNG_FLOAT_SIZE * i]);

  *dng_gain_maps = g_list_append(*dng_gain_maps, gm);
  dt_print(DT_DEBUG_IMAGEIO,
    "[dng_opcode] %s GainMap parsed: top=%u left=%u bottom=%u right=%u "
    "plane=%u planes=%u row_pitch=%u col_pitch=%u "
    "map_points_v=%u map_points_h=%u map_planes=%u gain_count=%u",
    source, gm->top, gm->left, gm->bottom, gm->right,
    gm->plane, gm->planes, gm->row_pitch, gm->col_pitch,
    gm->map_points_v, gm->map_points_h, gm->map_planes, gain_count);
  return TRUE;
}

void dt_dng_opcode_process_opcode_list_2(uint8_t *buf, uint32_t buf_size, dt_image_t *img)
{
  g_list_free_full(img->dng_gain_maps, g_free);
  img->dng_gain_maps = NULL;

  if(buf_size < OPCODE_LIST_HEADER_SIZE)
  {
    dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] Invalid OpcodeList2 header");
    return;
  }

  uint32_t count = _get_long(&buf[0]);
  uint32_t offset = OPCODE_LIST_HEADER_SIZE;
  while(count > 0)
  {
    if(offset > buf_size || buf_size - offset < OPCODE_HEADER_SIZE)
    {
      dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] Invalid opcode header in OpcodeList2");
      return;
    }

    uint32_t opcode_id = _get_long(&buf[offset]);
    uint32_t flags = _get_long(&buf[offset + 8]);
    uint32_t param_size = _get_long(&buf[offset + 12]);
    uint8_t *param = &buf[offset + OPCODE_HEADER_SIZE];

    if(param_size > buf_size - offset - OPCODE_HEADER_SIZE)
    {
      dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] Invalid opcode size in OpcodeList2");
      return;
    }

    if(opcode_id == OPCODE_ID_GAINMAP)
    {
      if(!_parse_and_append_gain_map(param, param_size, &(img->dng_gain_maps), "OpcodeList2"))
        return;
    }
    else
    {
      dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] OpcodeList2 has unsupported %s opcode %d",
        flags & 1 ? "optional" : "mandatory", opcode_id);
    }

    offset += OPCODE_HEADER_SIZE + param_size;
    count--;
  }
}

void dt_dng_opcode_process_opcode_list_3(uint8_t *buf, uint32_t buf_size, dt_image_t *img)
{
  g_list_free_full(img->dng_gain_maps_opcode3, g_free);
  img->dng_gain_maps_opcode3 = NULL;

  dt_image_correction_data_t *cd = &img->exif_correction_data;
  cd->dng.has_warp = FALSE;
  cd->dng.has_vignette = FALSE;
  cd->dng.has_gainmap = FALSE;

  if(buf_size < OPCODE_LIST_HEADER_SIZE)
  {
    dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] Invalid OpcodeList3 header");
    return;
  }

  uint32_t count = _get_long(&buf[0]);
  uint32_t offset = OPCODE_LIST_HEADER_SIZE;
  while(count > 0)
  {
    if(offset > buf_size || buf_size - offset < OPCODE_HEADER_SIZE)
    {
      dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] Invalid opcode header in OpcodeList3");
      return;
    }

    uint32_t opcode_id = _get_long(&buf[offset]);
    uint32_t flags = _get_long(&buf[offset + 8]);
    uint32_t param_size = _get_long(&buf[offset + 12]);
    uint8_t *param = &buf[offset + OPCODE_HEADER_SIZE];

    if(param_size > buf_size - offset - OPCODE_HEADER_SIZE)
    {
      dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] Invalid opcode size in OpcodeList3");
      return;
    }

    if(opcode_id == OPCODE_ID_WARP_RECTILINEAR)
    {
      if(param_size < DNG_UINT32_SIZE)
      {
        dt_print(DT_DEBUG_IMAGEIO, "[OPCODE_ID_WARP_RECTILINEAR] Invalid opcode size");
        return;
      }

      const int planes = _get_long(&param[0]);
      if((planes != 1) && (planes != 3))
      {
        dt_print(DT_DEBUG_IMAGEIO, "[OPCODE_ID_WARP_RECTILINEAR] Invalid number of planes %i", planes);
        return;
      }

      const uint32_t required_size = WARP_RECTILINEAR_SIZE(planes);
      if(param_size < required_size)
      {
        dt_print(DT_DEBUG_IMAGEIO, "[OPCODE_ID_WARP_RECTILINEAR] Invalid opcode size");
        return;
      }

      cd->dng.planes = planes;
      for(int p = 0; p < planes; p++)
      {
        for(int i = 0; i < WARP_COEFFICIENTS_PER_PLANE; i++)
          cd->dng.cwarp[p][i] =
            _get_double(&param[DNG_UINT32_SIZE
                               + DNG_DOUBLE_SIZE * (i + p * WARP_COEFFICIENTS_PER_PLANE)]);
      }

      for(int i = 0; i < OPCODE_CENTER_VALUES; i++)
        cd->dng.centre_warp[i] =
          _get_double(&param[DNG_UINT32_SIZE
                             + DNG_DOUBLE_SIZE * (i + planes * WARP_COEFFICIENTS_PER_PLANE)]);

      img->exif_correction_type = CORRECTION_TYPE_DNG;
      cd->dng.has_warp = TRUE;
    }

    else if(opcode_id == OPCODE_ID_VIGNETTE_RADIAL)
    {
      if(param_size < VIGNETTE_RADIAL_SIZE)
      {
        dt_print(DT_DEBUG_IMAGEIO, "[OPCODE_ID_VIGNETTE_RADIAL] Invalid opcode size");
        return;
      }

      for(int i = 0; i < VIGNETTE_COEFFICIENTS; i++)
        cd->dng.cvig[i] = _get_double(&param[DNG_DOUBLE_SIZE * i]);
      for(int i = 0; i < OPCODE_CENTER_VALUES; i++)
        cd->dng.centre_vig[i] =
          _get_double(&param[DNG_DOUBLE_SIZE * (VIGNETTE_COEFFICIENTS + i)]);

      cd->dng.has_vignette = TRUE;
      img->exif_correction_type = CORRECTION_TYPE_DNG;
    }

    else if(opcode_id == OPCODE_ID_GAINMAP)
    {
      if(!_parse_and_append_gain_map(param, param_size, &(img->dng_gain_maps_opcode3), "OpcodeList3"))
        return;
      // unlike WarpRectilinear and VignetteRadial this does not set
      // exif_correction_type: the GainMap is applied by demosaic or rawprepare, not
      // by lens, so a file whose only OpcodeList3 entry is a GainMap must not be
      // pushed into the lens embedded metadata method
      cd->dng.has_gainmap = TRUE;
    }

    else
    {
      dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] OpcodeList3 has unsupported %s opcode %d",
        flags & 1 ? "optional" : "mandatory", opcode_id);
    }

    offset += OPCODE_HEADER_SIZE + param_size;
    count--;
  }
}

/* ProfileGainTableMap. The header is MapPointsV/H (uint32), MapSpacingV/H and
   MapOriginV/H (double), MapPointsN (uint32) and five float MapInputWeights;
   ProfileGainTableMap2 adds DataType (uint32), Gamma, GainMin and GainMax
   (float). The limits are the DNG SDK's (dng_sdk_limits.h). */
#define GAIN_TABLE_MAP_HEADER_SIZE (64)
#define GAIN_TABLE_MAP2_HEADER_SIZE (80)
#define GAIN_TABLE_MAP_MIN_GAMMA (0.125f)
#define GAIN_TABLE_MAP_MAX_GAMMA (8.0f)
#define GAIN_TABLE_MAP_MIN_GAIN (1.0f / 4096.0f)
#define GAIN_TABLE_MAP_MAX_GAIN (4096.0f)

static uint32_t _get_u32_order(const uint8_t *ptr, const gboolean big_endian)
{
  uint32_t in;
  memcpy(&in, ptr, sizeof(in));
  return big_endian ? GUINT32_FROM_BE(in) : GUINT32_FROM_LE(in);
}

static uint16_t _get_u16_order(const uint8_t *ptr, const gboolean big_endian)
{
  uint16_t in;
  memcpy(&in, ptr, sizeof(in));
  return big_endian ? GUINT16_FROM_BE(in) : GUINT16_FROM_LE(in);
}

static float _get_float_order(const uint8_t *ptr, const gboolean big_endian)
{
  union {
    uint32_t i;
    float f;
  } u;
  u.i = _get_u32_order(ptr, big_endian);
  return u.f;
}

static double _get_double_order(const uint8_t *ptr, const gboolean big_endian)
{
  guint64 in;
  union {
    guint64 i;
    double d;
  } u;
  memcpy(&in, ptr, sizeof(in));
  u.i = big_endian ? GUINT64_FROM_BE(in) : GUINT64_FROM_LE(in);
  return u.d;
}

static float _half_to_float(const uint16_t h)
{
  const int sign = h >> 15;
  const int exponent = (h >> 10) & 0x1f;
  const int mantissa = h & 0x3ff;
  float v;
  if(exponent == 0)
    v = ldexpf((float)mantissa, -24);
  else if(exponent == 31)
    v = mantissa ? NAN : INFINITY;
  else
    v = ldexpf((float)(mantissa | 0x400), exponent - 25);
  return sign ? -v : v;
}

dt_dng_gain_table_map_t *dt_dng_gain_table_map_parse(const uint8_t *buf,
                                                      const size_t size,
                                                      const gboolean big_endian,
                                                      const gboolean version2)
{
  const char *tag = version2 ? "ProfileGainTableMap2" : "ProfileGainTableMap";
  const size_t header_size = version2 ? GAIN_TABLE_MAP2_HEADER_SIZE : GAIN_TABLE_MAP_HEADER_SIZE;
  if(size < header_size)
  {
    dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] %s is truncated", tag);
    return NULL;
  }

  const uint32_t points_v = _get_u32_order(&buf[0], big_endian);
  const uint32_t points_h = _get_u32_order(&buf[4], big_endian);
  double spacing_v = _get_double_order(&buf[8], big_endian);
  double spacing_h = _get_double_order(&buf[16], big_endian);
  double origin_v = _get_double_order(&buf[24], big_endian);
  double origin_h = _get_double_order(&buf[32], big_endian);
  const uint32_t num_table_points = _get_u32_order(&buf[40], big_endian);
  float weights[5];
  for(int i = 0; i < 5; i++)
    weights[i] = _get_float_order(&buf[44 + 4 * i], big_endian);

  uint32_t data_type = 3; // 32-bit float, the only type version 1 has
  float gamma = 1.0f;
  float gain_min = 1.0f;
  float gain_max = 1.0f;
  if(version2)
  {
    data_type = _get_u32_order(&buf[64], big_endian);
    gamma = _get_float_order(&buf[68], big_endian);
    gain_min = _get_float_order(&buf[72], big_endian);
    gain_max = _get_float_order(&buf[76], big_endian);
  }

  // a single row or column ignores its spacing and origin, as in the DNG SDK
  if(points_v == 1)
  {
    spacing_v = 1.0;
    origin_v = 0.0;
  }
  if(points_h == 1)
  {
    spacing_h = 1.0;
    origin_h = 0.0;
  }

  /* written as !(x >= lo && x <= hi) so that a NaN from a malformed file is
     rejected too; spacings are checked after narrowing to float because that
     is how they are used */
  gboolean valid = points_v >= 1 && points_h >= 1 && num_table_points >= 1
    && data_type <= 3
    && (float)spacing_v > 0.0f && (float)spacing_h > 0.0f
    && dt_isfinite((float)spacing_v) && dt_isfinite((float)spacing_h)
    && dt_isfinite((float)origin_v) && dt_isfinite((float)origin_h)
    && gamma >= GAIN_TABLE_MAP_MIN_GAMMA && gamma <= GAIN_TABLE_MAP_MAX_GAMMA
    && gain_min >= GAIN_TABLE_MAP_MIN_GAIN && gain_max <= GAIN_TABLE_MAP_MAX_GAIN;
  for(int i = 0; i < 5; i++)
    valid = valid && dt_isfinite(weights[i]);
  if(!valid)
  {
    dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] %s has invalid parameters", tag);
    return NULL;
  }

  const size_t entry_size = data_type == 0 ? 1 : (data_type == 3 ? 4 : 2);
  const uint64_t map_points = (uint64_t)points_v * points_h;
  // the first test keeps the product below from overflowing
  const uint64_t count = map_points <= size ? map_points * num_table_points : UINT64_MAX;
  if(count > (size - header_size) / entry_size
     || count > (SIZE_MAX - sizeof(dt_dng_gain_table_map_t)) / sizeof(float))
  {
    dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] %s table data is truncated", tag);
    return NULL;
  }

  dt_dng_gain_table_map_t *map =
    g_try_malloc0(sizeof(dt_dng_gain_table_map_t) + count * sizeof(float));
  if(!map)
  {
    dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] failed to allocate %s", tag);
    return NULL;
  }

  map->points_v = points_v;
  map->points_h = points_h;
  map->spacing_v = spacing_v;
  map->spacing_h = spacing_h;
  map->origin_v = origin_v;
  map->origin_h = origin_h;
  map->num_table_points = num_table_points;
  memcpy(map->weights, weights, sizeof(weights));
  map->gamma = gamma;

  const uint8_t *data = &buf[header_size];
  for(uint64_t i = 0; i < count; i++)
  {
    float g;
    switch(data_type)
    {
      case 0:
        g = gain_min + (data[i] / 255.0f) * (gain_max - gain_min);
        break;
      case 1:
        g = gain_min + (_get_u16_order(&data[2 * i], big_endian) / 65535.0f) * (gain_max - gain_min);
        break;
      case 2:
        g = _half_to_float(_get_u16_order(&data[2 * i], big_endian));
        break;
      default:
        g = _get_float_order(&data[4 * i], big_endian);
        break;
    }
    if(!dt_isfinite(g) || g < 0.0f)
    {
      dt_print(DT_DEBUG_IMAGEIO, "[dng_opcode] %s has an invalid gain", tag);
      g_free(map);
      return NULL;
    }
    map->gains[i] = g;
  }

  dt_print(DT_DEBUG_IMAGEIO,
           "[dng_opcode] %s: %ux%u points, %u table entries, weights %.3f %.3f %.3f %.3f %.3f, gamma %.3f",
           tag, map->points_h, map->points_v, map->num_table_points,
           map->weights[0], map->weights[1], map->weights[2], map->weights[3], map->weights[4],
           map->gamma);
  return map;
}

size_t dt_dng_gain_table_map_size(const dt_dng_gain_table_map_t *map)
{
  return sizeof(dt_dng_gain_table_map_t)
    + sizeof(float) * (size_t)map->points_v * map->points_h * map->num_table_points;
}

/* GainMap application, shared by demosaic (CFA raws) and rawprepare (linear DNGs).
   Both see the data as three colour planes, which is the stage OpcodeList3 is
   defined for, so neither needs any CFA logic. */

const dt_dng_gain_map_t *dt_dng_gain_map_opcode3(const dt_image_t *img)
{
  if(g_list_length(img->dng_gain_maps_opcode3) != 1)
  {
    // an empty list is the normal case and not worth reporting
    if(img->dng_gain_maps_opcode3)
      dt_print(DT_DEBUG_IMAGEIO,
        "[dng_opcode] GainMap rejected: found %u maps, need exactly 1",
        g_list_length(img->dng_gain_maps_opcode3));
    return NULL;
  }

  const dt_dng_gain_map_t *g =
    (const dt_dng_gain_map_t *)g_list_nth_data(img->dng_gain_maps_opcode3, 0);

  /* DNG 1.7.1 p.115 leaves MapPlanes free and says "If Planes > MapPlanes, the
     last gain map plane is used for any remaining planes being modified", so a
     one plane map covering all three channels is legal and is what a pure
     falloff correction looks like. Only 1 and 3 are meaningful for three plane
     data, so anything else is rejected rather than guessed at.

     The map itself need not cover the whole frame -- outside its bounds the
     spec replicates the edge values, which is what the clamp in the sampler
     does -- but Top/Left/Bottom/Right bound the *area modified*, and the spec
     does not say whether MapOrigin and MapSpacing are then relative to that
     rectangle or to the whole image. Requiring the full frame makes the two
     readings identical, so that ambiguity cannot bite us.

     "The whole image" here is the active area, not the raw buffer, which is
     why this compares against p_width/p_height rather than width/height.
     OpcodeList3 runs after demosaic, by which point rawprepare has cropped
     the masked borders away, so the rectangle the file describes is the
     cropped one. Whether a sensor reads out padding depends on the capture
     mode rather than the camera: an FC8482 in its default binned mode
     writes a 4096x2268 buffer around a 4032x2268 active area, while the
     same drone in 48MP mode writes 8064x6048 with no padding. Comparing
     against width silently rejected a perfectly good map in the first
     case and worked by luck in the second. */
  if(g == NULL
     || g->plane != 0
     || g->planes != 3
     || (g->map_planes != 1 && g->map_planes != 3)
     || g->row_pitch != 1
     || g->col_pitch != 1
     || g->map_points_v < 2
     || g->map_points_h < 2
     /* The spacings are reciprocated below, so reject anything that will not
        survive it. Written as !(x > 0.0) rather than x <= 0.0 so that a NaN
        read from a malformed file is rejected too, and the reciprocal is
        checked because a positive but denormal spacing overflows to infinity
        once it is narrowed to float. */
     || !(g->map_spacing_v > 0.0)
     || !(g->map_spacing_h > 0.0)
     || !dt_isfinite((float)g->map_spacing_v)
     || !dt_isfinite((float)g->map_spacing_h)
     || !dt_isfinite((float)(1.0 / g->map_spacing_v))
     || !dt_isfinite((float)(1.0 / g->map_spacing_h))
     || !dt_isfinite((float)g->map_origin_v)
     || !dt_isfinite((float)g->map_origin_h)
     || g->top != 0
     || g->left != 0
     || g->bottom != (uint32_t)img->p_height
     || g->right != (uint32_t)img->p_width)
  {
    dt_print(DT_DEBUG_IMAGEIO,
      "[dng_opcode] GainMap rejected: plane=%u planes=%u map_planes=%u "
      "row_pitch=%u col_pitch=%u map_points_v=%u map_points_h=%u "
      "top=%u left=%u bottom=%u right=%u (image %dx%d)",
      g ? g->plane : 0, g ? g->planes : 0, g ? g->map_planes : 0,
      g ? g->row_pitch : 0, g ? g->col_pitch : 0,
      g ? g->map_points_v : 0, g ? g->map_points_h : 0,
      g ? g->top : 0, g ? g->left : 0, g ? g->bottom : 0, g ? g->right : 0,
      img->p_width, img->p_height);
    return NULL;
  }

  return g;
}

void dt_dng_gain_map_apply(const dt_dng_gain_map_t *gm,
                           const dt_image_t *img,
                           const float *const in,
                           float *const out,
                           const int width,
                           const int height,
                           const float x0,
                           const float y0,
                           const float step)
{
  const int map_w = gm->map_points_h;
  const int map_h = gm->map_points_v;
  const int nplanes = gm->map_planes;

  /* The GainMap is defined over the full raw frame, so normalise the raw
     coordinates the caller gave us against the raw dimensions. The half pixel
     offset is the pixel-centred convention the spec spells out for these
     fields (DNG 1.7.1 p.72). */
  const float raw_w = (float)img->width;
  const float raw_h = (float)img->height;

  const float rel_to_map_x = 1.0f / gm->map_spacing_h;
  const float rel_to_map_y = 1.0f / gm->map_spacing_v;
  const float map_origin_h = gm->map_origin_h;
  const float map_origin_v = gm->map_origin_v;

  DT_OMP_FOR()
  for(int row = 0; row < height; row++)
  {
    const float rel_y = (y0 + ((float)row + 0.5f) * step) / raw_h;
    const float y_map = CLAMPF((rel_y - map_origin_v) * rel_to_map_y, 0.0f, (float)(map_h - 1));
    const int y_i0 = MIN((int)y_map, map_h - 1);
    const int y_i1 = MIN(y_i0 + 1, map_h - 1);
    const float y_frac = y_map - y_i0;

    for(int col = 0; col < width; col++)
    {
      const size_t idx = 4 * (size_t)(row * width + col);
      const float rel_x = (x0 + ((float)col + 0.5f) * step) / raw_w;
      const float x_map = CLAMPF((rel_x - map_origin_h) * rel_to_map_x, 0.0f, (float)(map_w - 1));
      const int x_i0 = MIN((int)x_map, map_w - 1);
      const int x_i1 = MIN(x_i0 + 1, map_w - 1);
      const float x_frac = x_map - x_i0;

      for_three_channels(c)
      {
        // "the last gain map plane is used for any remaining planes being modified"
        const int p = MIN(c, nplanes - 1);
        const float g00 = gm->map_gain[(y_i0 * map_w + x_i0) * nplanes + p];
        const float g01 = gm->map_gain[(y_i0 * map_w + x_i1) * nplanes + p];
        const float g10 = gm->map_gain[(y_i1 * map_w + x_i0) * nplanes + p];
        const float g11 = gm->map_gain[(y_i1 * map_w + x_i1) * nplanes + p];

        const float gain_top    = (1.0f - x_frac) * g00 + x_frac * g01;
        const float gain_bottom = (1.0f - x_frac) * g10 + x_frac * g11;

        out[idx + c] = in[idx + c] * ((1.0f - y_frac) * gain_top + y_frac * gain_bottom);
      }

      out[idx + 3] = in[idx + 3];
    }
  }
}

#ifdef HAVE_OPENCL
dt_dng_gain_map_cl_global_t *dt_dng_gain_map_init_cl_global(void)
{
  dt_dng_gain_map_cl_global_t *g = malloc(sizeof(dt_dng_gain_map_cl_global_t));

  const int program = 53; // dng_opcode.cl, from programs.conf
  g->kernel_dng_gain_map = dt_opencl_create_kernel(program, "dng_gain_map");
  return g;
}

void dt_dng_gain_map_free_cl_global(dt_dng_gain_map_cl_global_t *g)
{
  if(!g) return;
  dt_opencl_free_kernel(g->kernel_dng_gain_map);
  free(g);
}

int dt_dng_gain_map_apply_cl(const int devid,
                             const dt_dng_gain_map_t *gm,
                             const dt_image_t *img,
                             cl_mem dev_in,
                             cl_mem dev_out,
                             const int width,
                             const int height,
                             const float x0,
                             const float y0,
                             const float step)
{
  const int map_w = gm->map_points_h;
  const int map_h = gm->map_points_v;
  const int nplanes = gm->map_planes;
  const size_t ngains = (size_t)map_w * map_h * nplanes;

  cl_mem dev_map = dt_opencl_copy_host_to_device_constant
    (devid, ngains * sizeof(float), (void *)gm->map_gain);
  if(dev_map == NULL) return DT_OPENCL_SYSMEM_ALLOCATION;

  // keep these in step with dt_dng_gain_map_apply()
  const float raw_w = (float)img->width;
  const float raw_h = (float)img->height;
  const float rel_to_map_x = 1.0f / gm->map_spacing_h;
  const float rel_to_map_y = 1.0f / gm->map_spacing_v;
  const float map_origin_h = gm->map_origin_h;
  const float map_origin_v = gm->map_origin_v;

  const int err = dt_opencl_enqueue_kernel_2d_args
    (devid, darktable.opencl->dng_gain_map->kernel_dng_gain_map, width, height,
     CLARG(dev_in), CLARG(dev_out), CLARG(dev_map),
     CLARG(width), CLARG(height),
     CLARG(map_w), CLARG(map_h), CLARG(nplanes),
     CLARG(x0), CLARG(y0), CLARG(step),
     CLARG(raw_w), CLARG(raw_h),
     CLARG(rel_to_map_x), CLARG(rel_to_map_y),
     CLARG(map_origin_h), CLARG(map_origin_v));

  dt_opencl_release_mem_object(dev_map);
  return err;
}
#endif
