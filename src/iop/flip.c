/*
    This file is part of darktable,
    Copyright (C) 2011-2026 darktable developers.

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

#include <gdk/gdkkeysyms.h>
#include <gtk/gtk.h>
#include <inttypes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "common/debug.h"
#include "common/image.h"
#include "common/opencl.h"
#include "control/conf.h"
#include "control/control.h"
#include "develop/develop.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "dtgtk/resetlabel.h"
#include "gui/accelerators.h"
#include "gui/draw.h"
#include "gui/gtk.h"
#include "gui/presets.h"
#include "imageio/imageio_common.h"
#include "iop/iop_api.h"

DT_MODULE_INTROSPECTION(2, dt_iop_flip_params_t)

typedef struct dt_iop_flip_params_t
{
  dt_image_orientation_t orientation;
} dt_iop_flip_params_t;

typedef struct dt_iop_flip_params_t dt_iop_flip_data_t;

typedef struct dt_iop_flip_global_data_t
{
  int kernel_flip;
} dt_iop_flip_global_data_t;

const char *name()
{
  return _("orientation");
}

const char *aliases()
{
  return _("rotation|flip|mirror");
}

int default_group()
{
  return IOP_GROUP_BASIC | IOP_GROUP_TECHNICAL;
}

int operation_tags()
{
  return IOP_TAG_DISTORT;
}

int flags()
{
  return IOP_FLAGS_ALLOW_TILING | IOP_FLAGS_TILING_FULL_ROI
    | IOP_FLAGS_ONE_INSTANCE | IOP_FLAGS_UNSAFE_COPY | IOP_FLAGS_GUIDES_WIDGET;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description
    (self,
     _("flip or rotate image by step of 90 degrees"), _("corrective"),
     _("linear, RGB, scene-referred"), _("geometric, RGB"),
     _("linear, RGB, scene-referred"));
}

static dt_image_orientation_t
merge_two_orientations(dt_image_orientation_t raw_orientation,
                       dt_image_orientation_t user_orientation)
{
  dt_image_orientation_t raw_orientation_corrected = raw_orientation;
  /*
   * if user-specified orientation has ORIENTATION_SWAP_XY set, then we need
   * to swap ORIENTATION_FLIP_Y and ORIENTATION_FLIP_X bits
   * in raw orientation
   */
  if((user_orientation & ORIENTATION_SWAP_XY) == ORIENTATION_SWAP_XY)
  {
    if((raw_orientation & ORIENTATION_FLIP_Y) == ORIENTATION_FLIP_Y)
      raw_orientation_corrected |= ORIENTATION_FLIP_X;
    else
      raw_orientation_corrected &= ~ORIENTATION_FLIP_X;

    if((raw_orientation & ORIENTATION_FLIP_X) == ORIENTATION_FLIP_X)
      raw_orientation_corrected |= ORIENTATION_FLIP_Y;
    else
      raw_orientation_corrected &= ~ORIENTATION_FLIP_Y;

    if((raw_orientation & ORIENTATION_SWAP_XY) == ORIENTATION_SWAP_XY)
      raw_orientation_corrected |= ORIENTATION_SWAP_XY;
  }

  // and now we can automagically compute new flip
  return raw_orientation_corrected ^ user_orientation;
}

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  typedef struct dt_iop_flip_params_v2_t
  {
    dt_image_orientation_t orientation;
  } dt_iop_flip_params_v2_t;

  if(old_version == 1)
  {
    typedef struct dt_iop_flip_params_v1_t
    {
      int32_t orientation;
    } dt_iop_flip_params_v1_t;

    const dt_iop_flip_params_v1_t *o = (dt_iop_flip_params_v1_t *)old_params;
    dt_iop_flip_params_v2_t *n = malloc(sizeof(dt_iop_flip_params_v2_t));

    // we might be called from presets update infrastructure => there is no image
    dt_image_orientation_t image_orientation = ORIENTATION_NONE;

    if(self->dev)
      image_orientation = dt_image_orientation(&self->dev->image_storage);

    n->orientation = merge_two_orientations
      (image_orientation,
       (dt_image_orientation_t)(o->orientation));

    *new_params = n;
    *new_params_size = sizeof(dt_iop_flip_params_v2_t);
    *new_version = 2;
    return 0;
  }
  return 1;
}

// flip copies pixels, so at a reduced scale it can only mirror about whole
// pixels of the scaled buffer, while the ideal axis, the last pixel of the
// full resolution image, is at full * scale - 1. that is either w - 1 or w
// with w the truncated size; pick the closer one. everything below (roi,
// process, masks, points) uses this one axis. pixels read past the image
// edge are replicated.
static inline int _size(const float full, const float scale)
{
  // The size the scaled image is guaranteed to have, so that we never request
  // pixels beyond what the pipe can deliver. The pipe derives its sizes from
  // floor(scale * full), the scale being n / full for a wanted size n. Such an
  // exactly matching scale is taken as n, otherwise we use the floor of a
  // product reduced by the float rounding error.
  const int n = (int)roundf(full * scale);
  if(n > 0 && fabsf((float)n / full - scale) <= scale * FLT_EPSILON)
    return n;
  return MAX(1, (int)(full * scale * (1.0f - 2.0f * FLT_EPSILON)));
}

static inline int _mirror_axis(const float full, const float scale)
{
  const int w = _size(full, scale);
  return CLAMP((int)roundf(full * scale - 1.0f), w - 1, w);
}

// how one axis of the input is read: output pixel t along the output axis
// that feeds it reads input pixel b + s * t, counted from position 0 of the
// image. [lo, hi] is the input range read, clamped to the image.
typedef struct _flip_axis_t
{
  int b, s, lo, hi, len, w;
} _flip_axis_t;

static void _axis(const dt_dev_pixelpipe_iop_t *const piece,
                  const dt_image_orientation_t orientation,
                  const dt_iop_roi_t *const roi_out,
                  const gboolean is_x,
                  _flip_axis_t *a)
{
  const gboolean swap = (orientation & ORIENTATION_SWAP_XY) != 0;
  const gboolean mirrored =
    (orientation & (is_x ? ORIENTATION_FLIP_X : ORIENTATION_FLIP_Y)) != 0;
  const float full = is_x ? piece->buf_in.width : piece->buf_in.height;
  // the output axis this input axis comes out on
  const int o = (is_x != swap) ? roi_out->x : roi_out->y;
  a->len = (is_x != swap) ? roi_out->width : roi_out->height;
  a->w = _size(full, roi_out->scale);
  a->s = mirrored ? -1 : 1;
  a->b = mirrored ? _mirror_axis(full, roi_out->scale) - o : o;
  const int e = a->b + a->s * (a->len - 1);
  a->lo = CLAMP(MIN(a->b, e), 0, a->w - 1);
  a->hi = CLAMP(MAX(a->b, e), 0, a->w - 1);
}

// the mirror axes in points, see distort_transform()
static inline void _mirror(const dt_dev_pixelpipe_iop_t *const piece, float *mx, float *my)
{
  // a piece outside any pipe, as the v1 mask migration in masks.c uses for
  // points normalized to a 1x1 image, mirrors about the image edge
  if(piece->iscale <= 0.0f)
  {
    *mx = piece->buf_in.width;
    *my = piece->buf_in.height;
    return;
  }
  // the darkroom draws shapes through the preview pipe, whose input is downscaled
  // by iscale, over the full pipe's image. mirroring there about the last pixel
  // of the full resolution image keeps them on it. The preview size is truncated
  // independently per dimension, so the exact full size is taken from the full
  // pipe's piece if available, buf_in * iscale is only the fallback.
  if(piece->iscale > 1.0f)
  {
    float fw = piece->buf_in.width * piece->iscale;
    float fh = piece->buf_in.height * piece->iscale;
    dt_develop_t *dev = piece->module->dev;
    const dt_dev_pixelpipe_iop_t *fpiece
        = dev && dev->full.pipe ? dt_dev_distort_get_iop_pipe(dev, dev->full.pipe, piece->module) : NULL;
    // use it only if it belongs to the full pipe and agrees with the preview within
    // a preview pixel, the full pipe might be stale or being rebuilt
    if(fpiece && fpiece->iscale == 1.0f
       && fabsf(fpiece->buf_in.width / piece->iscale - piece->buf_in.width) <= 1.0f
       && fabsf(fpiece->buf_in.height / piece->iscale - piece->buf_in.height) <= 1.0f)
    {
      fw = fpiece->buf_in.width;
      fh = fpiece->buf_in.height;
    }
    *mx = (fw - 1.0f) / piece->iscale;
    *my = (fh - 1.0f) / piece->iscale;
    return;
  }
  const float scale = piece->processed_roi_out.scale > 0.0f ? piece->processed_roi_out.scale : 1.0f;
  *mx = _mirror_axis(piece->buf_in.width, scale) / scale;
  *my = _mirror_axis(piece->buf_in.height, scale) / scale;
}

// out(i, j) from in through the axes, ch channels per pixel (4 in the pipe, 1 for masks)
static void _gather(float *const restrict out,
                    const float *const restrict in,
                    const int ch,
                    const dt_iop_roi_t *const roi_in,
                    const dt_iop_roi_t *const roi_out,
                    const gboolean swap,
                    const _flip_axis_t *const ax,
                    const _flip_axis_t *const ay)
{
  const int ow = roi_out->width;
  const int oh = roi_out->height;
  const int iw = roi_in->width;
  const int ih = roi_in->height;
  DT_OMP_FOR()
  for(int j = 0; j < oh; j++)
    for(int i = 0; i < ow; i++)
    {
      const int x = CLAMP(ax->b - roi_in->x + ax->s * (swap ? j : i), 0, iw - 1);
      const int y = CLAMP(ay->b - roi_in->y + ay->s * (swap ? i : j), 0, ih - 1);
      if(ch == 4)
        copy_pixel_nontemporal(out + 4 * ((size_t)j * ow + i), in + 4 * ((size_t)y * iw + x));
      else
        for(int c = 0; c < ch; c++)
          out[(size_t)ch * ((size_t)j * ow + i) + c] = in[(size_t)ch * ((size_t)y * iw + x) + c];
    }
  if(ch == 4) dt_omploop_sfence(); // nontemporal writes must complete before the output is read
}

gboolean distort_transform(dt_iop_module_t *self,
                           dt_dev_pixelpipe_iop_t *piece,
                           float *const restrict points,
                           const size_t points_count)
{
  const dt_iop_flip_data_t *d = piece->data;

  // nothing to be done if parameters are set to neutral values (no flip or swap)
  if(d->orientation == 0) return TRUE;

  float mx, my;
  _mirror(piece, &mx, &my);

  DT_OMP_FOR(if(points_count > 500))
  for(size_t i = 0; i < points_count * 2; i += 2)
  {
    float x = points[i];
    float y = points[i + 1];

    if(d->orientation & ORIENTATION_FLIP_X)
      x = mx - points[i];

    if(d->orientation & ORIENTATION_FLIP_Y)
      y = my - points[i + 1];

    if(d->orientation & ORIENTATION_SWAP_XY)
    {
      const float yy = y;
      y = x;
      x = yy;
    }
    points[i] = x;
    points[i + 1] = y;
  }

  return TRUE;
}

gboolean distort_backtransform(dt_iop_module_t *self,
                               dt_dev_pixelpipe_iop_t *piece,
                               float *const restrict points,
                               const size_t points_count)
{
  const dt_iop_flip_data_t *d = piece->data;

  // nothing to be done if parameters are set to neutral values (no flip or swap)
  if(d->orientation == 0) return TRUE;

  float mx, my;
  _mirror(piece, &mx, &my);

  DT_OMP_FOR(if(points_count > 500))
  for(size_t i = 0; i < points_count * 2; i += 2)
  {
    float x, y;
    if(d->orientation & ORIENTATION_SWAP_XY)
    {
      y = points[i];
      x = points[i + 1];
    }
    else
    {
      x = points[i];
      y = points[i + 1];
    }
    if(d->orientation & ORIENTATION_FLIP_X) x = mx - x;
    if(d->orientation & ORIENTATION_FLIP_Y) y = my - y;

    points[i] = x;
    points[i + 1] = y;
  }

  return TRUE;
}

void distort_mask(dt_iop_module_t *self,
                  dt_dev_pixelpipe_iop_t *piece,
                  const float *const in,
                  float *const out,
                  const dt_iop_roi_t *const roi_in,
                  const dt_iop_roi_t *const roi_out)
{
  const dt_iop_flip_data_t *d = piece->data;

  _flip_axis_t ax, ay;
  _axis(piece, d->orientation, roi_out, TRUE, &ax);
  _axis(piece, d->orientation, roi_out, FALSE, &ay);

  _gather(out, in, 1, roi_in, roi_out,
          (d->orientation & ORIENTATION_SWAP_XY) != 0, &ax, &ay);
}

void modify_roi_out(dt_iop_module_t *self,
                    dt_dev_pixelpipe_iop_t *piece,
                    dt_iop_roi_t *roi_out,
                    const dt_iop_roi_t *roi_in)
{
  const dt_iop_flip_data_t *d = piece->data;
  *roi_out = *roi_in;

  // transform whole buffer roi
  if(d->orientation & ORIENTATION_SWAP_XY)
  {
    roi_out->width = roi_in->height;
    roi_out->height = roi_in->width;
  }
}

void modify_roi_in(dt_iop_module_t *self,
                   dt_dev_pixelpipe_iop_t *piece,
                   const dt_iop_roi_t *roi_out,
                   dt_iop_roi_t *roi_in)
{
  const dt_iop_flip_data_t *d = piece->data;
  *roi_in = *roi_out;

  _flip_axis_t ax, ay;
  _axis(piece, d->orientation, roi_out, TRUE, &ax);
  _axis(piece, d->orientation, roi_out, FALSE, &ay);

  roi_in->x = ax.lo;
  roi_in->y = ay.lo;
  roi_in->width = ax.hi - ax.lo + 1;
  roi_in->height = ay.hi - ay.lo + 1;
}

// 3rd (final) pass: you get this input region (may be different from
// what was requested above), do your best to fill the output region!
void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const ivoid,
             void *const ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  const dt_iop_flip_data_t *d = piece->data;

  _flip_axis_t ax, ay;
  _axis(piece, d->orientation, roi_out, TRUE, &ax);
  _axis(piece, d->orientation, roi_out, FALSE, &ay);

  _gather((float *)ovoid, (const float *)ivoid, piece->colors, roi_in, roi_out,
          (d->orientation & ORIENTATION_SWAP_XY) != 0, &ax, &ay);
}

#ifdef HAVE_OPENCL
int process_cl(dt_iop_module_t *self,
               dt_dev_pixelpipe_iop_t *piece,
               cl_mem dev_in,
               cl_mem dev_out,
               const dt_iop_roi_t *const roi_in,
               const dt_iop_roi_t *const roi_out)
{
  const dt_iop_flip_data_t *data = piece->data;
  const dt_iop_flip_global_data_t *gd = self->global_data;

  const int devid = piece->pipe->devid;
  const int width = roi_in->width;
  const int height = roi_in->height;

  _flip_axis_t ax, ay;
  _axis(piece, data->orientation, roi_out, TRUE, &ax);
  _axis(piece, data->orientation, roi_out, FALSE, &ay);

  const int swap = (data->orientation & ORIENTATION_SWAP_XY) != 0;
  const int bx = ax.b - roi_in->x;
  const int by = ay.b - roi_in->y;
  return dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_flip,
    roi_out->width, roi_out->height,
    CLARG(dev_in), CLARG(dev_out),
    CLARG(roi_out->width), CLARG(roi_out->height), CLARG(width), CLARG(height),
    CLARG(swap), CLARG(bx), CLARG(ax.s), CLARG(by), CLARG(ay.s));
}
#endif

void init_global(dt_iop_module_so_t *self)
{
  const int program = 2; // basic.cl, from programs.conf
  dt_iop_flip_global_data_t *gd = malloc(sizeof(dt_iop_flip_global_data_t));
  self->data = gd;
  gd->kernel_flip = dt_opencl_create_kernel(program, "flip");
}

void cleanup_global(dt_iop_module_so_t *self)
{
  const dt_iop_flip_global_data_t *gd = self->data;
  dt_opencl_free_kernel(gd->kernel_flip);
  free(self->data);
  self->data = NULL;
}

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  const dt_iop_flip_params_t *p = (dt_iop_flip_params_t *)p1;
  dt_iop_flip_data_t *d = piece->data;

  if(p->orientation == ORIENTATION_NULL)
    d->orientation = dt_image_orientation(&self->dev->image_storage);
  else
    d->orientation = p->orientation;

  if(d->orientation == ORIENTATION_NONE)
    piece->enabled = FALSE;
}

void init_pipe(dt_iop_module_t *self,
               dt_dev_pixelpipe_t *pipe,
               dt_dev_pixelpipe_iop_t *piece)
{
  piece->data = malloc(sizeof(dt_iop_flip_data_t));
}

void cleanup_pipe(dt_iop_module_t *self,
                  dt_dev_pixelpipe_t *pipe,
                  dt_dev_pixelpipe_iop_t *piece)
{
  free(piece->data);
  piece->data = NULL;
}

void init_presets(dt_iop_module_so_t *self)
{
  dt_iop_flip_params_t p = (dt_iop_flip_params_t){ ORIENTATION_NONE };
  dt_database_start_transaction(darktable.db);

  p.orientation = ORIENTATION_NULL;
  dt_gui_presets_add_generic(_("auto"), self->op,
                             self->version(), &p, sizeof(p), TRUE, DEVELOP_BLEND_CS_NONE);
  dt_gui_presets_update_autoapply(BUILTIN_PRESET("auto"), self->op, self->version(), TRUE);

  p.orientation = ORIENTATION_NONE;
  dt_gui_presets_add_generic(_("no rotation"), self->op,
                             self->version(), &p, sizeof(p), TRUE, DEVELOP_BLEND_CS_NONE);

  p.orientation = ORIENTATION_FLIP_HORIZONTALLY;
  dt_gui_presets_add_generic(_("flip horizontally"), self->op,
                             self->version(), &p, sizeof(p), TRUE, DEVELOP_BLEND_CS_NONE);

  p.orientation = ORIENTATION_FLIP_VERTICALLY;
  dt_gui_presets_add_generic(_("flip vertically"), self->op,
                             self->version(), &p, sizeof(p), TRUE, DEVELOP_BLEND_CS_NONE);

  p.orientation = ORIENTATION_ROTATE_CW_90_DEG;
  dt_gui_presets_add_generic(_("rotate by -90 degrees"), self->op,
                             self->version(), &p, sizeof(p), TRUE, DEVELOP_BLEND_CS_NONE);

  p.orientation = ORIENTATION_ROTATE_CCW_90_DEG;
  dt_gui_presets_add_generic(_("rotate by  90 degrees"), self->op,
                             self->version(), &p, sizeof(p), TRUE, DEVELOP_BLEND_CS_NONE);

  p.orientation = ORIENTATION_ROTATE_180_DEG;
  dt_gui_presets_add_generic(_("rotate by 180 degrees"), self->op,
                             self->version(), &p, sizeof(p), TRUE, DEVELOP_BLEND_CS_NONE);

  dt_database_release_transaction(darktable.db);
}

void reload_defaults(dt_iop_module_t *self)
{
  dt_iop_flip_params_t *d = self->default_params;

  d->orientation = ORIENTATION_NULL;

  self->default_enabled = TRUE;

  if(self->dev->image_storage.legacy_flip.user_flip != 0
     && self->dev->image_storage.legacy_flip.user_flip != 0xff)
  {
    sqlite3_stmt *stmt;
    DT_DEBUG_SQLITE3_PREPARE_V2
      (dt_database_get(darktable.db),
       "SELECT imgid"
       " FROM main.history"
       " WHERE imgid = ?1 AND operation = 'flip'",
       -1, &stmt,
       NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, self->dev->image_storage.id);

    if(sqlite3_step(stmt) != SQLITE_ROW)
    {
      // convert the old legacy flip bits to a proper parameter set:
      d->orientation = merge_two_orientations
        (dt_image_orientation(&self->dev->image_storage),
         (dt_image_orientation_t)(self->dev->image_storage.legacy_flip.user_flip));
    }
    sqlite3_finalize(stmt);
  }
}

static void _crop_callback(dt_iop_module_t *self,
                           const dt_image_orientation_t mode)
{
  dt_develop_t *dev = darktable.develop;
  dt_iop_module_t *cropper = dev->cropping.flip_handler;

  // FIXME: can we "compress" history here by checking for a flip/crop pair on top of history
  // and a) drop the crop on top of history and b) compress flip in one step

  dt_dev_add_history_item(dev, self, TRUE);
  if(cropper && dev->cropping.flip_callback)
    dev->cropping.flip_callback(cropper, mode);
}

static void do_rotate(dt_iop_module_t *self, uint32_t cw)
{
  dt_iop_flip_params_t *p = self->params;
  dt_image_orientation_t orientation = p->orientation;

  if(orientation == ORIENTATION_NULL)
    orientation = dt_image_orientation(&self->dev->image_storage);

  if(cw == 0)
  {
    if(orientation & ORIENTATION_SWAP_XY)
      orientation ^= ORIENTATION_FLIP_Y;
    else
      orientation ^= ORIENTATION_FLIP_X;
  }
  else
  {
    if(orientation & ORIENTATION_SWAP_XY)
      orientation ^= ORIENTATION_FLIP_X;
    else
      orientation ^= ORIENTATION_FLIP_Y;
  }
  orientation ^= ORIENTATION_SWAP_XY;

  p->orientation = orientation;
  _crop_callback(self, cw ? ORIENTATION_ROTATE_CW_90_DEG : ORIENTATION_ROTATE_CCW_90_DEG);
}

static void rotate_cw(GtkWidget *widget, dt_iop_module_t *self)
{
  do_rotate(self, 1);
}

static void rotate_ccw(GtkWidget *widget, dt_iop_module_t *self)
{
  do_rotate(self, 0);
}

static void _flip_h(GtkWidget *widget, dt_iop_module_t *self)
{
  dt_iop_flip_params_t *p = self->params;
  dt_image_orientation_t orientation = p->orientation;

  if(orientation == ORIENTATION_NULL)
    orientation = dt_image_orientation(&self->dev->image_storage);

  if(orientation & ORIENTATION_SWAP_XY)
    p->orientation = orientation ^ ORIENTATION_FLIP_VERTICALLY;
  else
    p->orientation = orientation ^ ORIENTATION_FLIP_HORIZONTALLY;

  _crop_callback(self, ORIENTATION_FLIP_HORIZONTALLY);
}

static void _flip_v(GtkWidget *widget, dt_iop_module_t *self)
{
  dt_iop_flip_params_t *p = self->params;

  dt_image_orientation_t orientation = p->orientation;

  if(orientation == ORIENTATION_NULL)
    orientation = dt_image_orientation(&self->dev->image_storage);

  if(orientation & ORIENTATION_SWAP_XY)
    p->orientation = orientation ^ ORIENTATION_FLIP_HORIZONTALLY;
  else
    p->orientation = orientation ^ ORIENTATION_FLIP_VERTICALLY;

  _crop_callback(self, ORIENTATION_FLIP_VERTICALLY);
}

void gui_init(dt_iop_module_t *self)
{
  self->gui_data = NULL;
  dt_iop_flip_params_t *p = self->params;

  GtkWidget *label = dtgtk_reset_label_new(_("transform"),
                                           self, &p->orientation, sizeof(int32_t));
  self->widget = dt_gui_hbox(label);

  dt_iop_button_new(self, N_("rotate 90 degrees CCW"),
                    G_CALLBACK(rotate_ccw), FALSE, GDK_KEY_bracketleft, 0,
                    dtgtk_cairo_paint_refresh, 0, self->widget);

  dt_iop_button_new(self, N_("rotate 90 degrees CW"),
                    G_CALLBACK(rotate_cw), FALSE, GDK_KEY_bracketright, 0,
                    dtgtk_cairo_paint_refresh, 1, self->widget);

  dt_iop_button_new(self, N_("flip horizontally"),
                    G_CALLBACK(_flip_h), FALSE, 0, 0, dtgtk_cairo_paint_flip, 1,
                    self->widget);

  dt_iop_button_new(self, N_("flip vertically"),
                    G_CALLBACK(_flip_v), FALSE, 0, 0, dtgtk_cairo_paint_flip, 0,
                    self->widget);
}

void gui_cleanup(dt_iop_module_t *self)
{
  self->gui_data = NULL;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
