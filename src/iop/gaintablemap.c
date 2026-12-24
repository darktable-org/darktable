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

/* Applies the DNG ProfileGainTableMap (DNG 1.6, tag 52525) or
   ProfileGainTableMap2 (DNG 1.7.1, tag 52544): a coarse grid over the image
   where each point holds a table of gains indexed by pixel brightness. Phones
   use it to store their local tone mapping, and their DNGs look dark without
   it.

   This follows RefBaselineProfileGainTableMap() in the DNG SDK
   (dng_reference.cpp) and the call in dng_render.cpp, which apply the map
   after white balance, the camera matrix and the BaselineExposure, and before
   the user's exposure. The table input is a weighted sum of linear ProPhoto
   RGB and its min and max, clamped to [0,1]. The gain is a single factor for
   all three channels, so it can be applied to camera RGB as well. */

#include "common/colorspaces.h"
#include "common/colorspaces_inline_conversions.h"
#include "common/dng_opcode.h"
#include "common/image_cache.h"
#include "common/opencl.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "develop/tiling.h"
#include "gui/gtk.h"
#include "iop/iop_api.h"

DT_MODULE_INTROSPECTION(1, dt_iop_gaintablemap_params_t)

typedef struct dt_iop_gaintablemap_params_t
{
  int dummy;
} dt_iop_gaintablemap_params_t;

typedef struct dt_iop_gaintablemap_data_t
{
  dt_dng_gain_table_map_t *map;  // a copy, so the image cache can drop its own
  dt_colormatrix_t cam_to_prophoto;
  dt_aligned_pixel_t as_shot;    // as shot white balance, normalized as in the DNG SDK
  float exposure_gain;           // 2^BaselineExposure
  float max_gain;                // the largest gain any saturated pixel gets
} dt_iop_gaintablemap_data_t;

typedef struct dt_iop_gaintablemap_global_data_t
{
  int kernel_gaintablemap;
} dt_iop_gaintablemap_global_data_t;

const char *name()
{
  return C_("modulename", "profile gain table map");
}

const char *aliases()
{
  return _("dng|local tone mapping|phone");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description(self, _("apply the local tone mapping that some cameras,\n"
                                        "mostly phones, store in their DNG files"),
                                      _("corrective"),
                                      _("linear, raw, scene-referred"),
                                      _("linear, raw"),
                                      _("linear, raw, scene-referred"));
}

int flags()
{
  return IOP_FLAGS_ALLOW_TILING | IOP_FLAGS_ONE_INSTANCE | IOP_FLAGS_UNSAFE_COPY;
}

int default_group()
{
  return IOP_GROUP_BASIC | IOP_GROUP_TECHNICAL;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

// where the module's input pixels lie in the map's normalized coordinates
typedef struct _map_geometry_t
{
  float u0, v0;     // the center of pixel (0,0)
  float du, dv;     // the step from one pixel to the next
} _map_geometry_t;

static _map_geometry_t _map_geometry(const dt_dev_pixelpipe_iop_t *piece,
                                     const dt_dng_gain_table_map_t *map,
                                     const dt_iop_roi_t *const roi)
{
  const dt_image_t *img = &piece->pipe->image;

  // modules up to this one only crop (rawprepare) and scale, so the full
  // resolution input spans the image's default crop in raw buffer coordinates
  const float raw_per_px_x = (float)img->p_width / MAX(1, piece->buf_in.width) / roi->scale;
  const float raw_per_px_y = (float)img->p_height / MAX(1, piece->buf_in.height) / roi->scale;

  const gboolean has_area = map->area_right > map->area_left && map->area_bottom > map->area_top;
  const float area_left = has_area ? map->area_left : 0.0f;
  const float area_top = has_area ? map->area_top : 0.0f;
  const float area_w = has_area ? map->area_right - map->area_left : img->width;
  const float area_h = has_area ? map->area_bottom - map->area_top : img->height;

  const float x0 = img->crop_x + (roi->x + 0.5f) * raw_per_px_x;
  const float y0 = img->crop_y + (roi->y + 0.5f) * raw_per_px_y;

  return (_map_geometry_t){ .u0 = (x0 - area_left) / area_w,
                            .v0 = (y0 - area_top) / area_h,
                            .du = raw_per_px_x / area_w,
                            .dv = raw_per_px_y / area_h };
}

// what takes the input buffer to as shot white balanced camera RGB
static void _input_factors(const dt_dev_pixelpipe_iop_t *piece,
                           const dt_iop_gaintablemap_data_t *d,
                           dt_aligned_pixel_t factors)
{
  const gboolean balanced = piece->dsc_in.temperature.enabled;
  for_three_channels(c)
  {
    const float applied = balanced ? piece->dsc_in.temperature.coeffs[c] : 1.0f;
    factors[c] = applied > 1e-6f ? d->as_shot[c] / applied : 1.0f;
  }
  factors[3] = 0.0f;
}

static inline float _table_input(const dt_aligned_pixel_t in,
                                 const dt_aligned_pixel_t factors,
                                 const dt_colormatrix_t cam_to_prophoto,
                                 const float weights[5],
                                 const float exposure_gain,
                                 const float gamma)
{
  dt_aligned_pixel_t cam;
  for_three_channels(c)
    cam[c] = CLAMPF(in[c] * factors[c], 0.0f, 1.0f); // the SDK clips at camera white
  cam[3] = 0.0f;

  dt_aligned_pixel_t rgb;
  dt_apply_transposed_color_matrix(cam, cam_to_prophoto, rgb);
  for_three_channels(c)
    rgb[c] = CLAMPF(rgb[c], 0.0f, 1.0f);

  const float lo = fminf(rgb[0], fminf(rgb[1], rgb[2]));
  const float hi = fmaxf(rgb[0], fmaxf(rgb[1], rgb[2]));
  const float w = (weights[0] * rgb[0] + weights[1] * rgb[1] + weights[2] * rgb[2]
                   + weights[3] * lo + weights[4] * hi) * exposure_gain;

  // isfinite also catches NaN, which CLAMPF would pass through
  const float x = dt_isfinite(w) ? CLAMPF(w, 0.0f, 1.0f) : 0.0f;
  return gamma != 1.0f ? powf(x, gamma) : x;
}

static inline float _lookup_gain(const dt_dng_gain_table_map_t *map,
                                 const float u,
                                 const float v,
                                 const float x)
{
  const int pts_h = map->points_h;
  const int pts_v = map->points_v;
  const int n = map->num_table_points;

  const float x_map = CLAMPF((u - map->origin_h) / map->spacing_h, 0.0f, pts_h - 1);
  const float y_map = CLAMPF((v - map->origin_v) / map->spacing_v, 0.0f, pts_v - 1);
  const int x0 = x_map;
  const int y0 = y_map;
  const int x1 = MIN(x0 + 1, pts_h - 1);
  const int y1 = MIN(y0 + 1, pts_v - 1);
  const float xf = x_map - x0;
  const float yf = y_map - y0;

  // the table is indexed by x * n, not x * (n - 1), as in the DNG SDK
  const float ws = x * n;
  const int w0 = CLAMP((int)ws, 0, n - 1);
  const int w1 = MIN(w0 + 1, n - 1);
  const float wf = ws - w0;

  const float *g = map->gains;
#define ENTRY(row, col, w) g[((size_t)(row) * pts_h + (col)) * n + (w)]
#define LERP(a, b, f) ((a) + ((b) - (a)) * (f))
  const float g00 = LERP(ENTRY(y0, x0, w0), ENTRY(y0, x0, w1), wf);
  const float g01 = LERP(ENTRY(y0, x1, w0), ENTRY(y0, x1, w1), wf);
  const float g10 = LERP(ENTRY(y1, x0, w0), ENTRY(y1, x0, w1), wf);
  const float g11 = LERP(ENTRY(y1, x1, w0), ENTRY(y1, x1, w1), wf);
  const float gain = LERP(LERP(g00, g01, xf), LERP(g10, g11, xf), yf);
#undef LERP
#undef ENTRY
  return gain;
}

void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const ivoid,
             void *const ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  if(!dt_iop_have_required_input_format(4, self, piece->colors, ivoid, ovoid, roi_in, roi_out))
    return;

  const dt_iop_gaintablemap_data_t *const d = piece->data;
  const dt_dng_gain_table_map_t *const map = d->map;
  const float *const restrict in = (const float *)ivoid;
  float *const restrict out = (float *)ovoid;
  const int width = roi_out->width;
  const int height = roi_out->height;

  const _map_geometry_t geo = _map_geometry(piece, map, roi_in);
  dt_aligned_pixel_t factors;
  _input_factors(piece, d, factors);

  DT_OMP_FOR()
  for(int row = 0; row < height; row++)
  {
    const float v = geo.v0 + row * geo.dv;
    for(int col = 0; col < width; col++)
    {
      const size_t k = 4 * ((size_t)row * width + col);
      const float x = _table_input(in + k, factors, d->cam_to_prophoto, map->weights,
                                   d->exposure_gain, map->gamma);
      const float gain = _lookup_gain(map, geo.u0 + col * geo.du, v, x);
      for_three_channels(c)
        out[k + c] = in[k + c] * gain;
      out[k + 3] = in[k + 3];
    }
  }

  for_three_channels(c)
    piece->pipe->dsc.processed_maximum[c] *= d->max_gain;
}

#ifdef HAVE_OPENCL
int process_cl(dt_iop_module_t *self,
               dt_dev_pixelpipe_iop_t *piece,
               cl_mem dev_in,
               cl_mem dev_out,
               const dt_iop_roi_t *const roi_in,
               const dt_iop_roi_t *const roi_out)
{
  const dt_iop_gaintablemap_data_t *const d = piece->data;
  const dt_iop_gaintablemap_global_data_t *const gd = self->global_data;
  const dt_dng_gain_table_map_t *const map = d->map;
  const int devid = piece->pipe->devid;
  const int width = roi_out->width;
  const int height = roi_out->height;

  const size_t ngains = (size_t)map->points_v * map->points_h * map->num_table_points;
  cl_mem dev_gains = dt_opencl_copy_host_to_device_constant(devid, ngains * sizeof(float),
                                                            (void *)map->gains);
  if(dev_gains == NULL) return DT_OPENCL_SYSMEM_ALLOCATION;

  // keep these in step with process()
  const _map_geometry_t geo = _map_geometry(piece, map, roi_in);
  dt_aligned_pixel_t factors;
  _input_factors(piece, d, factors);
  const float matrix[9] = { d->cam_to_prophoto[0][0], d->cam_to_prophoto[0][1], d->cam_to_prophoto[0][2],
                            d->cam_to_prophoto[1][0], d->cam_to_prophoto[1][1], d->cam_to_prophoto[1][2],
                            d->cam_to_prophoto[2][0], d->cam_to_prophoto[2][1], d->cam_to_prophoto[2][2] };
  const int pts_h = map->points_h;
  const int pts_v = map->points_v;
  const int n = map->num_table_points;
  const float origin_h = map->origin_h;
  const float origin_v = map->origin_v;
  const float spacing_h = map->spacing_h;
  const float spacing_v = map->spacing_v;

  cl_mem dev_matrix = dt_opencl_copy_host_to_device_constant(devid, sizeof(matrix), (void *)matrix);
  int err = DT_OPENCL_SYSMEM_ALLOCATION;
  if(dev_matrix)
    err = dt_opencl_enqueue_kernel_2d_args
      (devid, gd->kernel_gaintablemap, width, height,
       CLARG(dev_in), CLARG(dev_out), CLARG(width), CLARG(height),
       CLARG(dev_gains), CLARG(pts_h), CLARG(pts_v), CLARG(n),
       CLARG(origin_h), CLARG(origin_v), CLARG(spacing_h), CLARG(spacing_v),
       CLARG(geo.u0), CLARG(geo.v0), CLARG(geo.du), CLARG(geo.dv),
       CLARG(dev_matrix), CLARG(factors[0]), CLARG(factors[1]), CLARG(factors[2]),
       CLARG(map->weights[0]), CLARG(map->weights[1]), CLARG(map->weights[2]),
       CLARG(map->weights[3]), CLARG(map->weights[4]),
       CLARG(d->exposure_gain), CLARG(map->gamma));

  dt_opencl_release_mem_object(dev_matrix);
  dt_opencl_release_mem_object(dev_gains);

  if(err == CL_SUCCESS)
    for_three_channels(c)
      piece->pipe->dsc.processed_maximum[c] *= d->max_gain;
  return err;
}
#endif

void init_global(dt_iop_module_so_t *self)
{
  const int program = 54; // gaintablemap.cl, from programs.conf
  dt_iop_gaintablemap_global_data_t *gd = malloc(sizeof(dt_iop_gaintablemap_global_data_t));
  self->data = gd;
  gd->kernel_gaintablemap = dt_opencl_create_kernel(program, "gaintablemap");
}

void cleanup_global(dt_iop_module_so_t *self)
{
  dt_iop_gaintablemap_global_data_t *gd = self->data;
  dt_opencl_free_kernel(gd->kernel_gaintablemap);
  free(self->data);
  self->data = NULL;
}

// linear sRGB to linear ProPhoto RGB, with Bradford adaptation from D65 to D50
static const float _srgb_to_prophoto[3][3] = {
  { 0.5293420f, 0.3300797f, 0.1405783f },
  { 0.0983730f, 0.8734646f, 0.0281623f },
  { 0.0168846f, 0.1176788f, 0.8654367f },
};

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *params,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  dt_iop_gaintablemap_data_t *d = piece->data;
  const dt_image_t *img = &pipe->image;

  g_free(d->map);
  d->map = NULL;

  const dt_image_t *cimg = dt_image_cache_get(img->id, 'r');
  if(cimg && cimg->dng_gain_table_map && dt_image_is_rawprepare_supported(cimg))
  {
    const size_t size = dt_dng_gain_table_map_size(cimg->dng_gain_table_map);
    d->map = g_malloc(size);
    memcpy(d->map, cimg->dng_gain_table_map, size);
  }
  dt_image_cache_read_release(cimg);

  if(!d->map)
  {
    piece->enabled = FALSE;
    return;
  }

  /* The DNG SDK computes the table input in linear ProPhoto RGB. The camera
     to sRGB matrix is the one demosaic uses for 4Bayer raws; it maps white
     balanced camera RGB to sRGB with (1,1,1) kept neutral. Without a matrix,
     camera RGB is taken as it is: the weights are close to a luminance, so
     the error is small. */
  double cam_to_rgb[3][4];
  float cam_to_srgb[3][3] = { { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } };
  if(dt_colorspaces_conversion_matrices_rgb(img->adobe_XYZ_to_CAM, NULL, cam_to_rgb,
                                            img->d65_color_matrix, NULL))
  {
    for(int i = 0; i < 3; i++)
      for(int j = 0; j < 3; j++)
        cam_to_srgb[i][j] = cam_to_rgb[i][j];
  }
  dt_colormatrix_t cam_to_prophoto = { { 0.0f } };
  for(int i = 0; i < 3; i++)
    for(int j = 0; j < 3; j++)
      for(int k = 0; k < 3; k++)
        cam_to_prophoto[i][j] += _srgb_to_prophoto[i][k] * cam_to_srgb[k][j];
  transpose_3xSSE(cam_to_prophoto, d->cam_to_prophoto);

  /* The SDK's white balance scales the camera neutral to 1 in its largest
     channel, which is dividing the multipliers by the smallest of them. */
  const gboolean as_shot_valid = dt_isnormal(img->wb_coeffs[0])
    && dt_isnormal(img->wb_coeffs[1]) && dt_isnormal(img->wb_coeffs[2])
    && img->wb_coeffs[0] > 0.0f && img->wb_coeffs[1] > 0.0f && img->wb_coeffs[2] > 0.0f;
  const float wb_min = as_shot_valid
    ? fminf(img->wb_coeffs[0], fminf(img->wb_coeffs[1], img->wb_coeffs[2])) : 1.0f;
  for_three_channels(c)
    d->as_shot[c] = as_shot_valid ? img->wb_coeffs[c] / wb_min : 1.0f;
  d->as_shot[3] = 0.0f;

  d->exposure_gain = exp2f(img->dng_baseline_exposure);

  const dt_dng_gain_table_map_t *map = d->map;
  const size_t n = map->num_table_points;
  d->max_gain = 0.0f;
  for(size_t p = 0; p < (size_t)map->points_v * map->points_h; p++)
    d->max_gain = fmaxf(d->max_gain, map->gains[p * n + n - 1]);
  if(d->max_gain <= 0.0f) d->max_gain = 1.0f;
}

void init_pipe(dt_iop_module_t *self,
               dt_dev_pixelpipe_t *pipe,
               dt_dev_pixelpipe_iop_t *piece)
{
  piece->data = calloc(1, sizeof(dt_iop_gaintablemap_data_t));
}

void cleanup_pipe(dt_iop_module_t *self,
                  dt_dev_pixelpipe_t *pipe,
                  dt_dev_pixelpipe_iop_t *piece)
{
  dt_iop_gaintablemap_data_t *d = piece->data;
  g_free(d->map);
  free(piece->data);
  piece->data = NULL;
}

void reload_defaults(dt_iop_module_t *self)
{
  const dt_image_t *img = &self->dev->image_storage;
  self->default_enabled = img->dng_gain_table_map != NULL && dt_image_is_rawprepare_supported(img);
  self->hide_enable_button = !self->default_enabled;

  if(self->widget)
    gtk_stack_set_visible_child_name(GTK_STACK(self->widget),
                                     self->default_enabled ? "map" : "no_map");
}

void gui_init(dt_iop_module_t *self)
{
  self->widget = gtk_stack_new();
  gtk_stack_set_homogeneous(GTK_STACK(self->widget), FALSE);
  gtk_stack_add_named(GTK_STACK(self->widget),
                      dt_ui_label_new(_("this image stores no gain table map")), "no_map");
  gtk_stack_add_named(GTK_STACK(self->widget),
                      dt_ui_label_new(_("applying the gain table map stored in this image")), "map");
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
