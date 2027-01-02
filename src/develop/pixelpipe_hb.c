/*
    This file is part of darktable,
    Copyright (C) 2009-2026 darktable developers.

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

#include "common/color_picker.h"
#include "common/colorspaces.h"
#include "common/histogram.h"
#include "common/opencl.h"
#include "common/iop_order.h"
#include "common/imagebuf.h"
#include "control/control.h"
#include "control/signal.h"
#include "develop/blend.h"
#include "develop/format.h"
#include "develop/frame.h"
#include "develop/imageop_math.h"
#include "develop/develop.h"
#include "develop/tiling.h"
#include "develop/masks.h"
#include "gui/gtk.h"
#include "imageio/imageio_common.h"
#include "libs/colorpicker.h"
#include "libs/lib.h"
#include "gui/color_picker_proxy.h"
#include "imageio/imageio_rawspeed.h" // for dt_rawspeed_crop_dcraw_filters

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

// initial values for pipe->average_delay, these are in ms
#define DT_DEV_AVERAGE_DELAY_START 250
#define DT_DEV_PREVIEW_AVERAGE_DELAY_START 50

/*
  As this test is used in the early phase of a pixelpipe run we don't want to shutdown
  the pipe for changed data or zoom.
*/
static inline gboolean _pipe_has_shutdown(dt_dev_pixelpipe_t *pipe)
{
  const dt_dev_pixelpipe_stopper_t stopper = dt_atomic_get_int(&pipe->shutdown);
  return stopper > DT_DEV_PIXELPIPE_PROCESSING
      && stopper != DT_DEV_PIXELPIPE_STOP_ZOOM
      && stopper != DT_DEV_PIXELPIPE_STOP_DATA;
}

// benchmarking and pfm dumps should happen for these pipes if there is no shutdown request
static inline gboolean _is_debug_pipe(dt_dev_pixelpipe_t *pipe)
{
  return (dt_pipe_is_full(pipe) || dt_pipe_is_export(pipe))
      && (dt_atomic_get_int(&pipe->shutdown) == DT_DEV_PIXELPIPE_PROCESSING);
}

// forward declarations for mask cache helpers
static void _clear_piece_mask_caches(dt_dev_pixelpipe_iop_t *piece);
static void _clear_piece_distortion_caches(dt_dev_pixelpipe_iop_t *piece);
static void _free_distort_bufs(dt_dev_pixelpipe_t *pipe);

typedef enum dt_pixelpipe_flow_t
{
  PIXELPIPE_FLOW_NONE = 0,
  PIXELPIPE_FLOW_HISTOGRAM_NONE = 1 << 0,
  PIXELPIPE_FLOW_HISTOGRAM_ON_CPU = 1 << 1,
  PIXELPIPE_FLOW_HISTOGRAM_ON_GPU = 1 << 2,
  PIXELPIPE_FLOW_PROCESSED_ON_CPU = 1 << 3,
  PIXELPIPE_FLOW_PROCESSED_ON_GPU = 1 << 4,
  PIXELPIPE_FLOW_PROCESSED_WITH_TILING = 1 << 5,
  PIXELPIPE_FLOW_BLENDED_ON_CPU = 1 << 6,
  PIXELPIPE_FLOW_BLENDED_ON_GPU = 1 << 7
} dt_pixelpipe_flow_t;

#include "develop/pixelpipe_cache.c"

const char *dt_dev_pixelpipe_type_to_str(const dt_dev_pixelpipe_type_t pipe_type)
{
  const gboolean fast = pipe_type & DT_DEV_PIXELPIPE_FAST;
  const gboolean dev = pipe_type & DT_DEV_PIXELPIPE_IMAGE;

#define PT_STR(name) fast ? dev ? #name "/fast/dev" \
                                : #name "/fast"     \
                          : dev ? #name "/dev"      \
                                : #name

  switch(pipe_type & DT_DEV_PIXELPIPE_ANY)
  {
    case DT_DEV_PIXELPIPE_PREVIEW:   return PT_STR(preview);
    case DT_DEV_PIXELPIPE_PREVIEW2:  return PT_STR(preview2);
    case DT_DEV_PIXELPIPE_FULL:      return PT_STR(full);
    case DT_DEV_PIXELPIPE_THUMBNAIL: return PT_STR(thumbnail);
    case DT_DEV_PIXELPIPE_EXPORT:    return PT_STR(export);
    default:                         return PT_STR(unknown);
  }

#undef PT_STR
}

const char *dt_dev_pixelpipe_shutdown_to_str(const dt_dev_pixelpipe_stopper_t stopper)
{
  switch(stopper)
  {
  case DT_DEV_PIXELPIPE_STOP_NO:    return "DT_DEV_PIXELPIPE_STOP_NO";
  case DT_DEV_PIXELPIPE_PROCESSING: return "DT_DEV_PIXELPIPE_PROCESSING";
  case DT_DEV_PIXELPIPE_STOP_NODES: return "DT_DEV_PIXELPIPE_STOP_NODES";
  case DT_DEV_PIXELPIPE_STOP_HQ:    return "DT_DEV_PIXELPIPE_STOP_HQ";
  case DT_DEV_PIXELPIPE_STOP_ZOOM:  return "DT_DEV_PIXELPIPE_STOP_ZOOM";
  case DT_DEV_PIXELPIPE_STOP_DATA:  return "DT_DEV_PIXELPIPE_STOP_DATA";
  case DT_DEV_PIXELPIPE_STOP_PIECE: return "DT_DEV_PIXELPIPE_STOP_PIECE";
  default:                          return "DT_DEV_PIXELPIPE_STOP_UNDEFINED";
  }
}

void dt_print_pipe_ext(const char *title,
                       const dt_dev_pixelpipe_t *pipe,
                       const dt_iop_module_t *module,
                       const int device,
                       const dt_iop_roi_t *roi_in,
                       const dt_iop_roi_t *roi_out,
                       const char *msg, ...)
{
  char vtit[128];
  char vmod[128];
  char order[64] = { 0 };
  char dev[32] = { 0 };
  char vbuf[1024] = { 0 };
  char roi[128] = { 0 };
  char roo[128] = { 0 };
  char pname[32] = { 0 };
  char masking[64] = { 0 };
  char area[32];
  char shift[32];

  snprintf(vtit, sizeof(vtit), "%s", title);

  if(module)
  {
    if(module->iop_order == INT_MAX)
      snprintf(order, sizeof(order), "MAX");
    else if(module->iop_order < INT_MAX && module->iop_order >= 0)
      snprintf(order, sizeof(order), "%i", module->iop_order);
    else
      snprintf(order, sizeof(order), "NEG %i", module->iop_order);
  }

  snprintf(vmod, sizeof(vmod), "%s%s",
    module ? module->op : "",
    module ? dt_iop_get_instance_id(module) : "");

  if(device == DT_DEVICE_CPU)
    snprintf(dev, sizeof(dev), "CPU");
  else if(device > DT_DEVICE_CPU)
    snprintf(dev, sizeof(dev), "CL%i", device);
  else if(device != DT_DEVICE_NONE)
    snprintf(dev, sizeof(dev), "??? %i", device);

  const gboolean identical = roi_in && roi_out && (memcmp(roi_in, roi_out, sizeof(dt_iop_roi_t)) == 0);
  const gboolean show_roo = roi_out && !identical;

  if(roi_in)
  {
    snprintf(shift, sizeof(shift), "(%i/%i)", roi_in->x, roi_in->y);
    snprintf(area, sizeof(area), "%ix%i", roi_in->width, roi_in->height);
    snprintf(roi, sizeof(roi), "%11s %10s sc=%.4f%s", shift, area, roi_in->scale, show_roo ? "" : identical ? " same;" : " none;");
  }

  if(show_roo)
  {
    snprintf(shift, sizeof(shift), "(%i/%i)", roi_out->x, roi_out->y);
    snprintf(area, sizeof(area), "%ix%i", roi_out->width, roi_out->height);
    snprintf(roo, sizeof(roo), "%s --> %11s %10s sc=%.4f;", roi_in ? "" : "none", shift, area, roi_out->scale);
  }

  if(pipe)
  {
    snprintf(pname, sizeof(pname), "[%s%s%s]",
      pipe->tiling ? "T" : "",
      dt_dev_pixelpipe_type_to_str(pipe->type),
      dt_pipe_is_canvas(pipe) && darktable.develop->late_scaling.enabled ? " HQ" : "");
    if(pipe->mask_display == DT_DEV_PIXELPIPE_DISPLAY_PASSTHRU)
      snprintf(masking, sizeof(masking), " passthru");
    else if(pipe->mask_display & DT_DEV_PIXELPIPE_DISPLAY_ANY)
      snprintf(masking, sizeof(masking),
               " masking=%#x %s%s", pipe->mask_display,
               pipe->bypass_blendif ? ", bypass blend" : "",
               pipe->mask_display & DT_DEV_PIXELPIPE_DISPLAY_STICKY ? ", sticky" : "");
  }

  va_list ap;
  va_start(ap, msg);
  vsnprintf(vbuf, sizeof(vbuf), msg, ap);
  va_end(ap);

  dt_print_ext("%-25s %-3s %-16s %-22s %4s %s%s%s%s",
               vtit, dev, pname, vmod, order, roi, roo, masking, vbuf);
}

static gboolean _dev_pixelpipe_init_cached(dt_dev_pixelpipe_t *pipe,
                                           const size_t size,
                                           const int32_t entries,
                                           const int32_t fraction,
                                           const uint32_t delay);
gboolean dt_dev_pixelpipe_init_export(dt_dev_pixelpipe_t *pipe,
                                      const int32_t width,
                                      const int32_t height,
                                      const int levels,
                                      const gboolean store_masks)
{
  const gboolean res =
    _dev_pixelpipe_init_cached(pipe, sizeof(float) * 4 * width * height, DT_PIPECACHE_MIN, 0, 1);
  pipe->type = DT_DEV_PIXELPIPE_EXPORT;
  pipe->levels = levels;
  pipe->store_all_raster_masks = store_masks;
  return res;
}

gboolean dt_dev_pixelpipe_init_thumbnail(dt_dev_pixelpipe_t *pipe,
                                         const int32_t width,
                                         const int32_t height)
{
  const gboolean res =
    _dev_pixelpipe_init_cached(pipe, sizeof(float) * 4 * width * height, DT_PIPECACHE_MIN, 0, 1);
  pipe->type = DT_DEV_PIXELPIPE_THUMBNAIL;
  return res;
}

gboolean dt_dev_pixelpipe_init_dummy(dt_dev_pixelpipe_t *pipe,
                                     const int32_t width,
                                     const int32_t height)
{
  const gboolean res =
    _dev_pixelpipe_init_cached(pipe, sizeof(float) * 4 * width * height, 0, 0, DT_DEV_AVERAGE_DELAY_START);
  pipe->type = DT_DEV_PIXELPIPE_THUMBNAIL;
  return res;
}

gboolean dt_dev_pixelpipe_init_preview(dt_dev_pixelpipe_t *pipe)
{
  const gboolean res =
    _dev_pixelpipe_init_cached(pipe, 0, darktable.pipe_cache ? 12 : DT_PIPECACHE_MIN, 32, DT_DEV_PREVIEW_AVERAGE_DELAY_START);
  pipe->type = DT_DEV_PIXELPIPE_PREVIEW;
  return res;
}

gboolean dt_dev_pixelpipe_init_preview2(dt_dev_pixelpipe_t *pipe)
{
  const gboolean res =
    _dev_pixelpipe_init_cached(pipe, 0, darktable.pipe_cache ? 5 : DT_PIPECACHE_MIN, 32, DT_DEV_AVERAGE_DELAY_START);
  pipe->type = DT_DEV_PIXELPIPE_PREVIEW2;
  return res;
}

gboolean dt_dev_pixelpipe_init(dt_dev_pixelpipe_t *pipe)
{
  const gboolean res =
    _dev_pixelpipe_init_cached(pipe, 0, darktable.pipe_cache ? 64 : DT_PIPECACHE_MIN, 8, DT_DEV_AVERAGE_DELAY_START);
  pipe->type = DT_DEV_PIXELPIPE_FULL;
  return res;
}

static gboolean _dev_pixelpipe_init_cached(dt_dev_pixelpipe_t *pipe,
                                           const size_t size,
                                           const int32_t entries,
                                           const int32_t fraction,
                                           const uint32_t delay)
{
  pipe->devid = DT_DEVICE_CPU;
  pipe->loading = FALSE;
  pipe->input_changed = FALSE;
  pipe->changed = DT_DEV_PIPE_UNCHANGED;
  pipe->status = DT_DEV_PIXELPIPE_DIRTY;
  pipe->processed_width = pipe->backbuf_width = pipe->iwidth = pipe->final_width = 0;
  pipe->processed_height = pipe->backbuf_height = pipe->iheight = pipe->final_height = 0;
  pipe->nodes = NULL;
  pipe->cache_obsolete_order = INT_MAX;
  pipe->backbuf = NULL;
  pipe->frame = NULL;
  pipe->output_imgid = NO_IMGID;

  memset(&pipe->scharr, 0, sizeof(dt_dev_detail_mask_t));
  pipe->want_detail_mask = FALSE;

  dt_atomic_set_int(&pipe->shutdown, DT_DEV_PIXELPIPE_STOP_NO);
  pipe->opencl_error = FALSE;
  pipe->tiling = FALSE;
  pipe->mask_display = DT_DEV_PIXELPIPE_DISPLAY_NONE;
  pipe->mask_display_empty = FALSE;
  pipe->bypass_blendif = FALSE;
  pipe->average_delay = 1000 * delay;
  pipe->input_timestamp = 0;
  // a frame is float. exports and thumbnails set what they write
  pipe->levels = IMAGEIO_RGB | IMAGEIO_FLOAT;
  dt_pthread_mutex_init(&pipe->mutex);
  dt_pthread_mutex_init(&pipe->backbuf_mutex);
  dt_pthread_mutex_init(&pipe->busy_mutex);
  pipe->delivery = (dt_color_delivery_t){ 0 };
  pipe->resolved_proof = (dt_color_proof_t){ 0 };
  pipe->proof = DT_PROOF_NONE;
  pipe->gamut_margin = -1.0f;
  pipe->icc = DT_COLOR_TARGET_NONE;
  pipe->iop = NULL;
  pipe->iop_order_list = NULL;
  pipe->forms = NULL;
  pipe->store_all_raster_masks = FALSE;
  pipe->work_profile_info = NULL;
  pipe->input_profile_info = NULL;
  pipe->output_profile_info = NULL;
  pipe->image_profile_info = NULL;
  pipe->image_headroom = 1.0f;
  memset(&pipe->output, 0, sizeof(pipe->output));
  pipe->output.image.type = DT_COLORSPACE_NONE;
  pipe->output.image.headroom = 1.0f;
  pipe->output.device.type = DT_COLORSPACE_NONE;
  pipe->output.device.headroom = 1.0f;
  pipe->window = DT_COLORSPACE_NONE;
  memset(&pipe->colorout_encoding, 0, sizeof(pipe->colorout_encoding));
  pipe->colorout_encoding.type = DT_COLORSPACE_NONE;
  pipe->colorout_request = DT_INITHASH;
  pipe->output_clip = FALSE;
  memset(&pipe->output_encoding, 0, sizeof(pipe->output_encoding));
  pipe->output_encoding.type = DT_COLORSPACE_NONE;
  pipe->runs = 0;
  pipe->bcache_data = NULL;
  pipe->bcache_size = 0;
  pipe->bcache_hash = DT_INVALID_HASH;
  memset(pipe->mask_distort_buf, 0, sizeof(pipe->mask_distort_buf));
  memset(pipe->mask_distort_buf_size, 0, sizeof(pipe->mask_distort_buf_size));
  pipe->mask_cache_size = 0;
  dt_dev_wb_set_neutral(&pipe->wb);
  return dt_dev_pixelpipe_cache_init(pipe, entries, size, fraction);
}

static inline size_t _get_pipe_cache_mem(const dt_dev_pixelpipe_t *pipe)
{
  return  pipe->cache.allmem
        + pipe->scharr.size
        + pipe->bcache_size
        + pipe->mask_distort_buf_size[0]
        + pipe->mask_distort_buf_size[1]
        + pipe->mask_cache_size;
}

static inline size_t _dev_used_cachemem(void)
{
  const dt_develop_t *dev = darktable.develop;
  return  _get_pipe_cache_mem(dev->full.pipe)
        + _get_pipe_cache_mem(dev->preview2.pipe)
        + _get_pipe_cache_mem(dev->preview_pipe);
}

size_t dt_get_available_pipe_mem(const dt_dev_pixelpipe_t *pipe)
{
  const size_t cachemem = _dev_used_cachemem();
  const size_t allmem = dt_get_available_mem();
  const size_t safemem = allmem > cachemem ? allmem - cachemem : 0;
  const size_t granted = MAX(safemem, DT_MEGA * 128);

  const gboolean warn = (cachemem > allmem / 2) || (granted < DT_MEGA * 1024);
  if(warn)
    dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_TILING, "pipemem warning",
      pipe, NULL, DT_DEVICE_NONE, NULL, NULL,
      "allmem=%zuMB, cachemem=%zuMB, granted=%zuMB",
      allmem / DT_MEGA, cachemem / DT_MEGA, granted / DT_MEGA);

  return granted / (dt_pipe_is_thumb(pipe) ? 3 : 1);
}

static void get_output_format(dt_iop_module_t *module,
                              dt_dev_pixelpipe_t *pipe,
                              dt_dev_pixelpipe_iop_t *piece,
                              dt_iop_buffer_dsc_t *dsc)
{
  if(module) return module->output_format(module, pipe, piece, dsc);

  // first input.
  *dsc = pipe->image.buf_dsc;

  if(!(dt_image_is_raw(&pipe->image)))
  {
    // image max is normalized before
    for(int k = 0; k < 4; k++) dsc->processed_maximum[k] = 1.0f;
  }
}

void dt_dev_pixelpipe_set_input(dt_dev_pixelpipe_t *pipe,
                                dt_develop_t *dev,
                                float *input,
                                const int width,
                                const int height,
                                const float iscale)
{
  pipe->iwidth = width;
  pipe->iheight = height;
  pipe->iscale = iscale;
  pipe->input = input;
  pipe->image = dev->image_storage;
  get_output_format(NULL, pipe, NULL, &pipe->dsc);
}

void dt_dev_pixelpipe_set_icc(dt_dev_pixelpipe_t *pipe,
                              const dt_color_target_t *override)
{
  pipe->icc = *override;
}

void dt_dev_pixelpipe_set_shutdown(dt_dev_pixelpipe_t *pipe,
                                   const dt_dev_pixelpipe_stopper_t stopper)
{
  int expected = DT_DEV_PIXELPIPE_PROCESSING;
  const gboolean new = dt_atomic_CAS_int(&pipe->shutdown, &expected, stopper);
  if(new)
    dt_print_pipe(DT_DEBUG_PIPE, "pipe shutdown request",
      pipe, NULL, pipe->devid, NULL, NULL,
      "%s", dt_dev_pixelpipe_shutdown_to_str(stopper));
  else
    dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_VERBOSE, "pipe shutdown request",
      pipe, NULL, pipe->devid, NULL, NULL,
      "to %s %s. was %s",
      dt_dev_pixelpipe_shutdown_to_str(stopper),
      expected == DT_DEV_PIXELPIPE_STOP_NO ? "ignored" : "failed",
      dt_dev_pixelpipe_shutdown_to_str(expected));
}

void dt_dev_pixelpipe_cleanup(dt_dev_pixelpipe_t *pipe)
{
  dt_pthread_mutex_lock(&pipe->backbuf_mutex);
  // blocks while busy and sets shutdown bit:
  dt_dev_pixelpipe_cleanup_nodes(pipe);
  // so now it's safe to clean up cache:
  dt_dev_pixelpipe_cache_cleanup(pipe);
  dt_free_align(pipe->bcache_data);
  pipe->bcache_size = 0;
  _free_distort_bufs(pipe);

  dt_frame_unref(pipe->frame);
  pipe->frame = NULL;
  pipe->backbuf = NULL;
  pipe->backbuf_width = 0;
  pipe->backbuf_height = 0;

  dt_pthread_mutex_unlock(&pipe->backbuf_mutex);
  dt_pthread_mutex_destroy(&pipe->backbuf_mutex);

  pipe->output_imgid = NO_IMGID;

  if(pipe->forms)
  {
    g_list_free_full(pipe->forms, (void (*)(void *))dt_masks_free_form);
    pipe->forms = NULL;
  }
  dt_pthread_mutex_destroy(&pipe->busy_mutex);
  dt_pthread_mutex_destroy(&pipe->mutex);
}

void dt_dev_pixelpipe_cleanup_nodes(dt_dev_pixelpipe_t *pipe)
{
  // tell pipe that it should shut itself down if currently running
  dt_dev_pixelpipe_set_shutdown(pipe, DT_DEV_PIXELPIPE_STOP_NODES);

  // FIXME: either this or all process() -> gdk mutices have to be changed!
  //        (this is a circular dependency on busy_mutex and the gdk mutex)
  // [[does the above still apply?]]
  dt_pthread_mutex_lock(&pipe->busy_mutex); // block until the pipe has shut down

  // destroy all nodes
  for(GList *nodes = pipe->nodes; nodes; nodes = g_list_next(nodes))
  {
    dt_dev_pixelpipe_iop_t *piece = nodes->data;
    // printf("cleanup module `%s'\n", piece->module->name());
    piece->module->cleanup_pipe(piece->module, pipe, piece);
    free(piece->blendop_data);
    piece->blendop_data = NULL;
    dt_free_align(piece->histogram);
    piece->histogram = NULL;
    g_hash_table_destroy(piece->raster_masks);
    piece->raster_masks = NULL;
    _clear_piece_mask_caches(piece);
    dt_masks_refine_bypass_cleanup(&piece->refine_bypass);
    free(piece);
  }
  g_list_free(pipe->nodes);
  pipe->nodes = NULL;

  dt_dev_clear_scharr_mask(pipe);
  pipe->want_detail_mask = FALSE;

  // also cleanup iop here
  if(pipe->iop)
  {
    g_list_free(pipe->iop);
    pipe->iop = NULL;
  }
  // and iop order
  g_list_free_full(pipe->iop_order_list, free);
  pipe->iop_order_list = NULL;
  dt_pthread_mutex_unlock(&pipe->busy_mutex);	// safe for others to mess with the pipe now
}

void dt_dev_pixelpipe_rebuild(dt_develop_t *dev)
{
  dev->full.pipe->changed |= DT_DEV_PIPE_REMOVE;
  dev->preview_pipe->changed |= DT_DEV_PIPE_REMOVE;
  dev->preview2.pipe->changed |= DT_DEV_PIPE_REMOVE;

  dev->full.pipe->cache_obsolete_order = 0;
  dev->preview_pipe->cache_obsolete_order = 0;
  dev->preview2.pipe->cache_obsolete_order = 0;

  // invalidate buffers and force redraw of darkroom
  dt_dev_invalidate_all(dev);
}

void dt_dev_pixelpipe_create_nodes(dt_dev_pixelpipe_t *pipe,
                                   dt_develop_t *dev)
{
  dt_pthread_mutex_lock(&pipe->busy_mutex); // block until pipe is idle
  // clear any pending shutdown request
  dt_atomic_set_int(&pipe->shutdown, DT_DEV_PIXELPIPE_STOP_NO);
  // check that the pipe was actually properly cleaned up after the last run
  g_assert(pipe->nodes == NULL);
  g_assert(pipe->iop == NULL);
  g_assert(pipe->iop_order_list == NULL);
  pipe->iop_order_list = dt_ioppr_iop_order_copy_deep(dev->iop_order_list);
  // for all modules in dev:
  pipe->iop = g_list_copy(dev->iop);

  for(GList *modules = pipe->iop; modules; modules = g_list_next(modules))
  {
    dt_iop_module_t *module = modules->data;
    dt_dev_pixelpipe_iop_t *piece = calloc(1, sizeof(dt_dev_pixelpipe_iop_t));
    piece->enabled = module->enabled;
    piece->request_histogram = DT_REQUEST_ONLY_IN_GUI;
    piece->histogram_params.roi = NULL;
    piece->histogram_params.bins_count = 256;
    piece->histogram_stats.bins_count = 0;
    piece->histogram_stats.pixels = 0;
    piece->colors = module->default_colorspace(module, pipe, NULL) == IOP_CS_RAW ? 1 : 4;
    piece->iscale = pipe->iscale;
    piece->iwidth = pipe->iwidth;
    piece->iheight = pipe->iheight;
    piece->module = module;
    piece->pipe = pipe;
    piece->data = NULL;
    piece->hash = DT_INVALID_HASH;
    piece->process_cl_ready = FALSE;
    piece->process_tiling_ready = FALSE;
    piece->raster_masks = g_hash_table_new_full(g_direct_hash,
                                                g_direct_equal, NULL, dt_free_align_ptr);
    memset(&piece->processed_roi_in, 0, sizeof(piece->processed_roi_in));
    memset(&piece->processed_roi_out, 0, sizeof(piece->processed_roi_out));
    dt_iop_init_pipe(piece->module, pipe, piece);
    pipe->nodes = g_list_append(pipe->nodes, piece);
  }
  dt_pthread_mutex_unlock(&pipe->busy_mutex);
}

static gboolean _wants_details(const dt_masks_point_group_t *pt,
                               const dt_masks_form_t *form,
                               const dt_masks_form_t *owner,
                               void *data)
{
  return pt->refinement.enabled && !feqf(pt->refinement.details, 0.0f, 1e-6);
}

// does a member of the mask refine with a detail threshold? It
// needs the detail buffer even when bp->details is 0
static gboolean _blend_group_wants_details(dt_develop_t *dev,
                                           const dt_mask_id_t mask_id)
{
  if(!dt_is_valid_maskid(mask_id)) return FALSE;
  return dt_masks_group_walk(dev->forms, dt_masks_get_from_id(dev, mask_id), _wants_details,
                             NULL);
}

// helper
/* `replaying` is TRUE only for the dt_dev_pixelpipe_synch_all() replay loop,
   which defers the usedetails flush to a single invalidation once the whole
   history has been committed */
static void _dev_pixelpipe_synch(dt_dev_pixelpipe_t *pipe,
                                 dt_develop_t *dev,
                                 GList *history,
                                 const gboolean replaying)
{
  dt_dev_history_item_t *hist = history->data;
  // find piece in nodes list
  dt_dev_pixelpipe_iop_t *piece = NULL;

  const dt_image_t *img      = &pipe->image;
  const dt_imgid_t imgid     = img->id;
  const gboolean rawprep_img = dt_image_is_rawprepare_supported(img);
  const gboolean raw_img = dt_image_is_raw(img);

  for(GList *nodes = pipe->nodes; nodes; nodes = g_list_next(nodes))
  {
    piece = nodes->data;

    if(piece->module == hist->module)
    {
      const gboolean active = hist->enabled;
      piece->enabled = active;

      // the last crop module in the pixelpipe might handle the exposing if enabled
      if(piece->module->flags() & IOP_FLAGS_CROP_EXPOSER)
        dev->cropping.exposer = active ? piece->module : NULL;

      // Styles, presets or history copy&paste might set history items
      // not appropriate for the image.  Fixing that seemed to be
      // almost impossible after long discussions but at least we can
      // test, correct and add a problem hint here.
      if(dt_iop_module_is(piece->module, "demosaic")
         || dt_iop_module_is(piece->module, "rawprepare"))
      {
        if(rawprep_img && !active)
          piece->enabled = TRUE;
        else if(!rawprep_img && active)
          piece->enabled = FALSE;
      }
      else if((dt_iop_module_is(piece->module, "rawdenoise"))
              || (dt_iop_module_is(piece->module, "hotpixels"))
              || (dt_iop_module_is(piece->module, "cacorrect")))
      {
        if(!rawprep_img && active) piece->enabled = FALSE;
      }

      if(piece->enabled != hist->enabled)
      {
        if(piece->enabled)
          dt_iop_set_module_trouble_message(piece->module,
             _("enabled as required"),
             _("history had module disabled but it is required for"
               " this type of image.\nlikely introduced by applying a preset,"
               " style or history copy&paste"),
             NULL);
        else
          dt_iop_set_module_trouble_message(piece->module,
             _("disabled as not appropriate"),
             _("history had module enabled but it is not allowed for this type"
               " of image.\nlikely introduced by applying a preset, style or"
               " history copy&paste"),
             NULL);

        dt_print_pipe(DT_DEBUG_PIPE, "pipe synch problem",
          pipe, piece->module, DT_DEVICE_NONE, NULL, NULL,
          "piece enabling mismatch for image %i, piece hash=%" PRIx64,
          imgid, piece->hash);
      }

      if(active && hist->iop_order == INT_MAX)
      {
        piece->enabled = FALSE;
        dt_print_pipe(DT_DEBUG_PARAMS | DT_DEBUG_PIPE,
                      "dt_dev_pixelpipe_synch",
                      pipe, piece->module, DT_DEVICE_NONE, NULL, NULL,
                      "enabled module with iop_order of INT_MAX is disabled");
      }

      // disable pieces if included in list
      if(piece->enabled && dev->module_filter_out)
      {
        for(GList *m = dev->module_filter_out; m; m = g_list_next(m))
        {
          char *mod = (char *)(m->data);
          if(dt_iop_module_is(piece->module, mod))
          {
            piece->enabled = FALSE;
            dt_print_pipe(DT_DEBUG_PARAMS | DT_DEBUG_PIPE,
                          "dt_dev_pixelpipe_synch",
                          pipe, piece->module, DT_DEVICE_NONE, NULL, NULL,
                          "module is disabled because it's included in module_filter_out");
          }
        }
      }

      dt_iop_commit_params(hist->module, hist->params, hist->blend_params, pipe, piece);

      dt_print_pipe(DT_DEBUG_PARAMS,
                    "committed",
                    pipe, piece->module, DT_DEVICE_NONE, NULL, NULL,
                    "%s piece hash=%" PRIx64,
                    piece->enabled ? "enabled " : "disabled",
                    piece->hash);

      if(piece->enabled && piece->blendop_data)
      {
        const dt_develop_blend_params_t *const bp = piece->blendop_data;
        // the details threshold applies to a uniform blend too
        // (dt_develop_blend_process); only a disabled mask needs no detail
        // buffer
        const gboolean valid_mask = bp->mask_mode >= DEVELOP_MASK_ENABLED;

        // the detail buffer is needed for the whole mask's threshold, and for
        // an element's or group's, kept in its own refinement. Without it the
        // element's pass fails with "detail mask blending error"
        if(valid_mask
           && pipe->want_detail_mask == FALSE
           && (!feqf(bp->details, 0.0f, 1e-6)
               || _blend_group_wants_details(dev, dt_develop_blend_mask_group_id(piece->module,
                                                                                 bp))))
        {
          // during synch_all replay the flush is deferred to a single
          // presence-gated invalidation at the end (see
          // dt_dev_pixelpipe_synch_all): the scharr buffer is preserved across
          // replay, so flushing per module here is both unnecessary and ruinous
          // for the pipe cache
          if(!replaying)
          {
            dt_iop_module_t *gen = raw_img ? dt_iop_get_module("demosaic") : NULL;
            dt_dev_pixelpipe_cache_invalidate_later(pipe, gen ? gen->iop_order : 0, "usedetails ");
          }
          pipe->want_detail_mask = TRUE;
        }
      }
    }
  }
}

/* does the consumer's mask hold a raster element reading `source`?

   A raster element is a group member, not the module's raster sink: it leaves
   blend_params.raster_mask_* alone, and its mask_mode is flexi, never RASTER.
   Without this test a live consumer would be pruned, and the source would stop
   keeping its mask.

   `mask_id` comes from the consumer's piece->blendop_data, right in every
   pipe, but the forms from dev->forms, not pipe->forms: the pipe's copy is
   refreshed later, in dt_dev_pixelpipe_process(), and is the previous run's
   here. dev->forms is right in the export pipe too, unlike module->enabled and
   module->blend_params, which follow the darkroom and must not be read here */
static gboolean _raster_form_consumes(dt_develop_t *dev,
                                      const dt_mask_id_t mask_id,
                                      const dt_iop_module_t *source)
{
  if(!dev || !dt_is_valid_maskid(mask_id)) return FALSE;
  const dt_masks_form_t *grp = dt_masks_get_from_id(dev, mask_id);
  return dt_masks_group_find_raster_of(dev->forms, grp, source, NO_MASKID, TRUE) != NULL;
}

/** remove stale entries (deleted, disabled or de-synced consumers) from a
    raster mask source's users table, so it doesn't keep
    publishing/invalidating forever */
void dt_dev_pixelpipe_prune_stale_raster_users(dt_dev_pixelpipe_t *pipe,
                                               dt_iop_module_t *module)
{
  GHashTable *users = module->raster_mask.source.users;
  if(!module->dev || !users)
    return;
  dt_iop_raster_users_lock(module);
  if(g_hash_table_size(users) == 0)
  {
    dt_iop_raster_users_unlock(module);
    return;
  }

  /* Phantom users (deleted or de-synced consumers) keep the source republishing
     -- and invalidating downstream -- every run. Judge each consumer from its
     node in THIS pipe, never from module->enabled/blend_params: those track the
     darkroom UI and are stale in the export pipe, where the piece is authoritative
     (dropped a live export consumer's mask, regression 0167-raster-mask). We only
     compare the consumer pointer, so a freed module is never dereferenced. */
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init(&iter, users);
  while(g_hash_table_iter_next(&iter, &key, &value))
  {
    dt_iop_module_t *sink = key;

    // locate the consumer's node in this pipe (pointer-only match)
    dt_dev_pixelpipe_iop_t *sink_piece = NULL;
    for(GList *nodes = pipe->nodes; nodes; nodes = g_list_next(nodes))
    {
      dt_dev_pixelpipe_iop_t *p = nodes->data;
      if(p->module == sink)
      {
        sink_piece = p;
        break;
      }
    }
    if(!sink_piece)
    {
      g_hash_table_iter_remove(&iter);
      dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_MASKS,
                    "prune stale raster user",
                    pipe,
                    module,
                    DT_DEVICE_NONE,
                    NULL,
                    NULL,
                    "dropped deleted consumer");
      continue;
    }

    // a real consumer must still point back at us, have its node enabled in
    // this pipe, and actually have its blending in raster-mask mode. A module
    // that named us as raster source but is then disabled (or switched its mask
    // to drawn/parametric) leaves a phantom entry that would otherwise keep us
    // publishing -- and invalidating every downstream cacheline -- on every run.
    // "points back" is read from the piece too: sink->raster_mask.sink is
    // cleared while another pipe replays history
    const dt_develop_blend_params_t *bp = sink_piece->blendop_data;
    const gboolean points_back = bp && dt_iop_module_is(module, bp->raster_mask_source)
                                 && module->multi_priority == bp->raster_mask_instance;
    // as the module's raster sink, or through a raster element of its mask
    const gboolean consumes =
      sink_piece->enabled && bp
      && ((points_back && (bp->mask_mode & DEVELOP_MASK_RASTER))
          || _raster_form_consumes(module->dev,
                                   dt_develop_blend_mask_group_id(sink_piece->module, bp),
                                   module));
    if(!consumes)
    {
      g_hash_table_iter_remove(&iter);
      dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_MASKS,
                    "prune stale raster user",
                    pipe,
                    module,
                    DT_DEVICE_NONE,
                    NULL,
                    NULL,
                    "dropped '%s%s' (%s)",
                    sink->op,
                    dt_iop_get_instance_id(sink),
                    !points_back                            ? "de-synced"
                    : !sink_piece->enabled                  ? "disabled"
                                                            : "not in raster mode");
    }
  }
  dt_iop_raster_users_unlock(module);
}

void dt_dev_pixelpipe_synch_all(dt_dev_pixelpipe_t *pipe, dt_develop_t *dev)
{
  dt_pthread_mutex_lock(&pipe->busy_mutex);
  if(dt_pipe_is_screen(pipe) && !dt_pipe_is_image(pipe))
  {
    pipe->proof = dt_color_proof_snapshot(darktable.color_profiles);
    // drawn over the main view only
    pipe->gamut_margin = dev->gui_attached && pipe == dev->full.pipe && dev->gamut_warning.enabled
      ? dev->gamut_warning.margin : -1.0f;
  }
  double start = dt_get_debug_wtime();

  dev->cropping.exposer = NULL;

  dt_print_pipe(DT_DEBUG_PARAMS, "synch all module defaults",
    pipe, NULL, DT_DEVICE_NONE, NULL, NULL);

  // call reset_params on all pieces first. This is mandatory to init
  // utility modules that don't have an history stack
  for(GList *nodes = pipe->nodes; nodes; nodes = g_list_next(nodes))
  {
    dt_dev_pixelpipe_iop_t *piece = nodes->data;
    piece->hash = DT_INVALID_HASH;
    piece->enabled = piece->module->default_enabled;
    dt_iop_commit_params(piece->module,
                         piece->module->default_params,
                         piece->module->default_blendop_params,
                         pipe, piece);
  }
  double defaults = dt_get_debug_wtime();

  dt_print_pipe(DT_DEBUG_PARAMS, "synch all module history",
    pipe, NULL, DT_DEVICE_NONE, NULL, NULL);

  /* keep the scharr detail mask across history replay. Its producer (demosaic
     or rawprepare) rewrites it precisely when it reprocesses, i.e. exactly when
     its output, and hence the scharr, would change, and leaves it valid on a
     cache hit. rawprepare writes it WB-independently (rawmode=FALSE, see
     rawprepare.c) and demosaic sits downstream of temperature, so no input the
     scharr depends on can change without its producer reprocessing.

     We suppress that per-module flush during replay and settle the buffer once,
     after the whole history has been committed (see below).

     The per-piece distortion caches are still dropped every synch_all as before
     (hash-guarded and cheap); only the scharr buffer is preserved.

     The drawn-mask cache is NOT dropped here, unlike the two above. It exists
     precisely because refilling it is expensive, and a synch_all runs before
     essentially every interactive render -- every history change, every mask
     edit, every overlay toggle -- so clearing it here meant it could never hit
     in the darkroom and the memoization bought nothing. It does not need the
     blanket clear either: its key (group hash, refine-bypass hash, roi_out,
     mask_mode, scharr hash; blend.c) already covers everything a replay can
     change about the rendered mask. It is still freed with the piece and
     whenever the scharr is dropped. */
  for(GList *n = pipe->nodes; n; n = g_list_next(n))
    _clear_piece_distortion_caches(n->data);

  pipe->want_detail_mask = FALSE;

  GList *history = dev->history;
  for(int k = 0; k < dev->history_end && history; k++)
  {
    _dev_pixelpipe_synch(pipe, dev, history, TRUE);
    history = g_list_next(history);
  }

  // history has been (re)applied, so real raster consumers have re-registered;
  // drop any phantom users left behind by deleted or de-synced consumers
  for(GList *nodes = pipe->nodes; nodes; nodes = g_list_next(nodes))
    dt_dev_pixelpipe_prune_stale_raster_users(pipe,
      ((dt_dev_pixelpipe_iop_t *)nodes->data)->module);

  /* decide from the actual state, not from a cross-synch_all compare of
     want_detail_mask: that flag is unreliable here, as node rebuilds reset it and
     it can flicker mid-drag. The buffer is the ground truth, and it belongs to its
     producer: demosaic and rawprepare clear it at the top of every process() and
     rewrite it iff want_detail_mask, so a buffer that is still around was left
     valid by the last producer run. All synch_all has to do is force that run when
     the buffer is needed but missing, i.e. on the first process or after a node
     rebuild dropped it.

     When it is no longer wanted we free it right away rather than waiting for the
     producer's next run, which may never come while it stays cached: scharr.size
     counts towards _get_pipe_cache_mem(), so holding an unused buffer would shrink
     the budget left for cachelines. No flush is needed for that direction, as
     nothing cached still refers to the buffer. A mere detail-threshold change
     needs no flush either, since it changes the mask hash and the masked module
     invalidates on its own */
  if(pipe->want_detail_mask && pipe->scharr.data == NULL)
    dt_dev_pixelpipe_cache_invalidate_later(pipe, 0, "usedetails build ");
  else if(!pipe->want_detail_mask && pipe->scharr.data != NULL)
    dt_dev_clear_scharr_mask(pipe);

  dt_print_pipe(DT_DEBUG_PARAMS,
           "synch all modules done",
           pipe, NULL, DT_DEVICE_NONE, NULL, NULL,
           "defaults %.4fs, history %.4fs",
           defaults - start, dt_get_wtime() - defaults);
  dt_pthread_mutex_unlock(&pipe->busy_mutex);
}

void dt_dev_pixelpipe_synch_top(dt_dev_pixelpipe_t *pipe, dt_develop_t *dev)
{
  dt_pthread_mutex_lock(&pipe->busy_mutex);
  GList *history = g_list_nth(dev->history, dev->history_end - 1);
  if(history)
  {
    dt_dev_history_item_t *hist = history->data;
    dt_print_pipe(DT_DEBUG_PARAMS, "synch top history module",
      pipe, hist->module, DT_DEVICE_NONE, NULL, NULL);
    _dev_pixelpipe_synch(pipe, dev, history, FALSE);
  }
  else
  {
    dt_print_pipe(DT_DEBUG_PARAMS, "synch top history module missing!",
      pipe, NULL, DT_DEVICE_NONE, NULL, NULL);
  }

  // clear any phantom raster users (deleted/de-synced consumers) so a source
  // doesn't keep republishing its mask and invalidating downstream every run
  for(GList *nodes = pipe->nodes; nodes; nodes = g_list_next(nodes))
    dt_dev_pixelpipe_prune_stale_raster_users(pipe,
      ((dt_dev_pixelpipe_iop_t *)nodes->data)->module);

  dt_pthread_mutex_unlock(&pipe->busy_mutex);
}

void dt_dev_pixelpipe_change(dt_dev_pixelpipe_t *pipe, dt_develop_t *dev)
{
  dt_pthread_mutex_lock(&dev->history_mutex);
  dt_print_pipe(DT_DEBUG_PIPE, "dev_pixelpipe_change",
                pipe, NULL, DT_DEVICE_NONE, NULL, NULL, "%s%s%s%s%s",
                pipe->changed & DT_DEV_PIPE_ZOOMED      ? "zoomed, " : "",
                pipe->changed & DT_DEV_PIPE_TOP_CHANGED ? "top changed, " : "",
                pipe->changed & DT_DEV_PIPE_SYNCH       ? "synch all, " : "",
                pipe->changed & DT_DEV_PIPE_REMOVE      ? "pipe remove" : "",
                pipe->changed == DT_DEV_PIPE_UNCHANGED  ? "dimension" : "");

  if(pipe->changed & (DT_DEV_PIPE_TOP_CHANGED | DT_DEV_PIPE_SYNCH | DT_DEV_PIPE_REMOVE))
  {
    const gboolean sync_all = pipe->changed & (DT_DEV_PIPE_SYNCH | DT_DEV_PIPE_REMOVE);
    const gboolean sync_remove = pipe->changed & DT_DEV_PIPE_REMOVE;

    if((pipe->changed & DT_DEV_PIPE_TOP_CHANGED) && !sync_all)
    {
      // only top history item changed. Not required if we synch_all
      dt_dev_pixelpipe_synch_top(pipe, dev);
    }

    if((pipe->changed & DT_DEV_PIPE_SYNCH) && !sync_remove)
    {
      // pipeline topology remains intact but change all params. Not
      // required if we rebuild all nodes
      dt_dev_pixelpipe_synch_all(pipe, dev);
    }

    if(pipe->changed & DT_DEV_PIPE_REMOVE)
    {
      // modules have been added in between or removed. need to
      // rebuild the whole pipeline.
      dt_dev_pixelpipe_cleanup_nodes(pipe);
      dt_dev_pixelpipe_create_nodes(pipe, dev);
      dt_dev_pixelpipe_synch_all(pipe, dev);
    }
  }
  pipe->changed = DT_DEV_PIPE_UNCHANGED;
  dt_pthread_mutex_unlock(&dev->history_mutex);

  dt_dev_pixelpipe_get_dimensions(pipe, dev,
                                  pipe->iwidth, pipe->iheight,
                                  &pipe->processed_width,
                                  &pipe->processed_height);
}

static void _dump_pipe_pfm_diff(const char *mod,
                                const void *indata,
                                const dt_iop_roi_t *roi_in,
                                const int inbpp,
                                const void *outdata,
                                const dt_iop_roi_t *roi_out,
                                const int outbpp,
                                const char *pipe)
{
  if(!darktable.dump_pfm_pipe) return;
  if(!mod) return;
  if(!dt_str_commasubstring(darktable.dump_pfm_pipe, mod)) return;
  if(inbpp != outbpp) return;
  if(!(inbpp == 16 || inbpp == 4)) return;


  const int fchannels = inbpp / 4;
  float *mixed = dt_alloc_align_float((size_t)fchannels * roi_out->width * roi_out->height);
  if(!mixed) return;

  const float *in = indata;
  const float *out = outdata;

  DT_OMP_FOR(collapse(2))
  for(int row = 0; row < roi_out->height; row++)
  {
    for(int col = 0; col < roi_out->width; col++)
    {
      const size_t ox = fchannels * (row * roi_out->width + col);
      const int irow = row + roi_out->y;
      const int icol = col + roi_out->x;

      for(int c = 0; c < fchannels; c++)
      {
        if((irow < roi_in->height)
           && (icol < roi_in->width)
           && (icol >= 0)
           && (irow >= 0))
        {
          mixed[ox+c] = fabsf(in[fchannels * (irow * roi_in->width + icol)+c] - out[ox+c]);
        }
        else
          mixed[ox+c] = 0.0f;
      }
    }
  }
  dt_dump_pfm_file(pipe, mixed, roi_out->width, roi_out->height,
                   outbpp, mod, "[dt_dump_pipe_pfm]", TRUE, TRUE, TRUE);
  dt_free_align(mixed);
}

// helper to get per module histogram
static void _histogram_collect(dt_dev_pixelpipe_iop_t *piece,
                               const void *pixel,
                               const dt_iop_roi_t *roi,
                               uint32_t **histogram,
                               uint32_t *histogram_max)
{
  dt_dev_histogram_collection_params_t histogram_params = piece->histogram_params;

  dt_histogram_roi_t histogram_roi;

  // if the current module does did not specified its own ROI, use the full ROI
  if(histogram_params.roi == NULL)
  {
    histogram_roi = (dt_histogram_roi_t){
      .width = roi->width,
      .height = roi->height,
      .crop_x = 0,
      .crop_y = 0,
      .crop_right = 0,
      .crop_bottom = 0
    };

    histogram_params.roi = &histogram_roi;
  }

  const dt_iop_colorspace_type_t cst =
    piece->module->input_colorspace(piece->module, piece->pipe, piece);

  dt_histogram_helper(&histogram_params, &piece->histogram_stats, cst,
                      piece->module->histogram_cst,
                      pixel, histogram, histogram_max,
                      piece->module->histogram_middle_grey,
                      dt_ioppr_get_pipe_work_profile_info(piece->pipe));
}

#ifdef HAVE_OPENCL
// helper for copy image to host with local error message
static int _copy_image_to_host_err(const int devid,
                                   void *host,
                                   cl_mem img,
                                   const int wd,
                                   const int ht,
                                   const int bpp,
                                   const char *msg)
{
  const size_t reg[2] = { wd, ht };
  const int err = dt_opencl_read_host_from_image_raw(devid, host, img, CLIMG_ORIGIN, reg, (size_t)wd * bpp, TRUE);
  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_ALWAYS, "[dt_opencl_copy_image_to_host '%s'] devid=%d %dx%d bpp=%d failed: '%s'",
      msg, devid, wd, ht, bpp, cl_errstr(err));
  return err;
}

// helper to get per module histogram for OpenCL
//
// this algorithm is inefficient as hell when it comes to larger
// images. it's only acceptable as long as we work on small image
// sizes like in image preview
static void _histogram_collect_cl(const int devid,
                                  dt_dev_pixelpipe_iop_t *piece,
                                  cl_mem img,
                                  const dt_iop_roi_t *roi,
                                  uint32_t **histogram,
                                  uint32_t *histogram_max,
                                  float *buffer,
                                  const size_t bufsize)
{
  dt_dev_histogram_collection_params_t histogram_params = piece->histogram_params;

  dt_histogram_roi_t histogram_roi;

  // if the current module does did not specified its own ROI, use the full ROI
  if(histogram_params.roi == NULL)
  {
    histogram_roi = (dt_histogram_roi_t){
      .width = roi->width,
      .height = roi->height,
      .crop_x = 0,
      .crop_y = 0,
      .crop_right = 0,
      .crop_bottom = 0
    };

    histogram_params.roi = &histogram_roi;
  }

  const dt_iop_colorspace_type_t cst =
    piece->module->input_colorspace(piece->module, piece->pipe, piece);
  const dt_iop_order_iccprofile_info_t *const profile_info =
    dt_ioppr_get_pipe_work_profile_info(piece->pipe);

  // count on the device, so that only the bins are read back
  if(dt_histogram_helper_cl(devid, &histogram_params, &piece->histogram_stats,
                            cst, piece->module->histogram_cst,
                            img, histogram, histogram_max,
                            piece->module->histogram_middle_grey, profile_info))
    return;

  float *tmpbuf = NULL;
  float *pixel = NULL;

  // if buffer is supplied and if size fits let's use it
  if(buffer && bufsize >= (size_t)roi->width * roi->height * 4 * sizeof(float))
    pixel = buffer;
  else
    pixel = tmpbuf = dt_alloc_align_float((size_t)4 * roi->width * roi->height);

  if(!pixel) return;

  if(_copy_image_to_host_err(devid, pixel, img, roi->width, roi->height, sizeof(float) * 4, "histogramm collect")
    != CL_SUCCESS)
  {
    dt_free_align(tmpbuf);
    return;
  }

  dt_histogram_helper(&histogram_params, &piece->histogram_stats,
                      cst, piece->module->histogram_cst,
                      pixel, histogram, histogram_max,
                      piece->module->histogram_middle_grey,
                      profile_info);

  dt_free_align(tmpbuf);
}
#endif


// color picking for module
// FIXME: make called with: lib_colorpicker_sample_statistics pick
static void _pixelpipe_picker(dt_iop_module_t *module,
                              dt_dev_pixelpipe_iop_t *piece,
                              dt_iop_buffer_dsc_t *dsc,
                              const float *pixel,
                              const dt_iop_roi_t *roi,
                              float *picked_color,
                              float *picked_color_min,
                              float *picked_color_max,
                              const dt_iop_colorspace_type_t image_cst,
                              const dt_pixelpipe_picker_source_t picker_source)
{
  int box[4] = { 0 };
  lib_colorpicker_stats pick;

  const gboolean nobox =
    dt_color_picker_box(module, roi,
                        darktable.lib->proxy.colorpicker.primary_sample,
                        picker_source, box);
  if(!nobox)
  {
    dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_PICKER,
                  picker_source == PIXELPIPE_PICKER_INPUT
                    ? "pixelpipe IN picker"
                    : "pixelpipe OUT picker",
                  piece->pipe, module, DT_DEVICE_CPU, roi, NULL,
                  "%s (%.3f %.3f %.3f) -> %s (%s), %sbox %i/%i -- %i/%i",
                  dt_iop_colorspace_to_name(dsc->cst),
                  dsc->temperature.coeffs[0], dsc->temperature.coeffs[1], dsc->temperature.coeffs[2],
                  dt_iop_colorspace_to_name(image_cst),
                  dt_iop_colorspace_to_name(dt_iop_color_picker_get_active_cst(module)),
                  darktable.lib->proxy.colorpicker.primary_sample->denoise
                    ? "denoised "
                    : "",
                  box[0], box[1], box[2], box[3]);

    dt_color_picker_helper(dsc, pixel, roi, box,
                           darktable.lib->proxy.colorpicker.primary_sample->denoise,
                           pick, image_cst,
                           dt_iop_color_picker_get_active_cst(module),
                           dt_ioppr_get_pipe_current_profile_info(module, piece->pipe));
  }

  for_four_channels(k)
  {
    picked_color_min[k] = nobox ? FLT_MAX  : pick[DT_PICK_MIN][k];
    picked_color_max[k] = nobox ? -FLT_MAX : pick[DT_PICK_MAX][k];
    picked_color[k]     = nobox ? 0.0f     : pick[DT_PICK_MEAN][k];
  }
}


#ifdef HAVE_OPENCL
// helper for OpenCL color picking for module
//
// this algorithm is inefficient as hell when it comes to larger
// images. it's only acceptable as long as we work on small image
// sizes like in image preview an OpenCL picker implementation would
// help
//
// FIXME: make called with: lib_colorpicker_sample_statistics pick
static void _pixelpipe_picker_cl(const int devid,
                                 dt_iop_module_t *module,
                                 dt_dev_pixelpipe_iop_t *piece,
                                 dt_iop_buffer_dsc_t *dsc,
                                 const cl_mem img,
                                 const dt_iop_roi_t *roi,
                                 float *picked_color,
                                 float *picked_color_min,
                                 float *picked_color_max,
                                 float *buffer,
                                 const size_t bufsize,
                                 const dt_iop_colorspace_type_t image_cst,
                                 const dt_pixelpipe_picker_source_t picker_source)
{
  int box[4] = { 0 };

  // make sure we return safe data in case of errors
  for_four_channels(k)
  {
    picked_color_min[k] = FLT_MAX;
    picked_color_max[k] = -FLT_MAX;
    picked_color[k] = 0.0f;
  }

  if(dt_color_picker_box(module, roi,
                         darktable.lib->proxy.colorpicker.primary_sample,
                         picker_source, box))
    return;

  // reduce on the device, so that only the statistics are read back
  lib_colorpicker_stats pick;
  if(dt_color_picker_helper_cl(devid, dsc, img, roi, box,
                               darktable.lib->proxy.colorpicker.primary_sample->denoise,
                               pick, image_cst,
                               dt_iop_color_picker_get_active_cst(module),
                               dt_ioppr_get_pipe_current_profile_info(module, piece->pipe)))
  {
    dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_PICKER,
                  picker_source == PIXELPIPE_PICKER_INPUT
                    ? "pixelpipe IN picker CL"
                    : "pixelpipe OUT picker CL",
                  piece->pipe, module, devid, roi, NULL,
                  "%s -> %s (%s), %sbox %i/%i -- %i/%i on device",
                  dt_iop_colorspace_to_name(dsc->cst),
                  dt_iop_colorspace_to_name(image_cst),
                  dt_iop_colorspace_to_name(dt_iop_color_picker_get_active_cst(module)),
                  darktable.lib->proxy.colorpicker.primary_sample->denoise
                    ? "denoised "
                    : "",
                  box[0], box[1], box[2], box[3]);

    for_four_channels(k)
    {
      picked_color_min[k] = pick[DT_PICK_MIN][k];
      picked_color_max[k] = pick[DT_PICK_MAX][k];
      picked_color[k] = pick[DT_PICK_MEAN][k];
    }
    return;
  }

  const size_t origin[2] = { box[0], box[1] };
  const size_t region[2] = { box[2] - box[0], box[3] - box[1] };

  float *pixel = NULL;
  float *tmpbuf = NULL;

  const size_t size = region[0] * region[1];

  const size_t bpp = dt_iop_buffer_dsc_to_bpp(dsc);

  // if a buffer is supplied and if size fits let's use it
  if(buffer && bufsize >= size * bpp)
    pixel = buffer;
  else
    pixel = tmpbuf = dt_alloc_aligned(size * bpp);

  if(pixel == NULL) return;

  // get the required part of the image from opencl device
  if(dt_opencl_read_host_from_image_raw(devid, pixel, img,
                                         origin, region, region[0] * bpp, TRUE) != CL_SUCCESS)
  {
    dt_print_pipe(DT_DEBUG_PIPE,
                  picker_source == PIXELPIPE_PICKER_INPUT
                  ? "pixelpipe IN picker CL"
                  : "pixelpipe OUT picker CL",
                  piece->pipe, module, devid, roi, NULL, "Couldn't read picker data");
    goto error;
  }

  dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_PICKER,
                picker_source == PIXELPIPE_PICKER_INPUT
                  ? "pixelpipe IN picker CL"
                  : "pixelpipe OUT picker CL",
                piece->pipe, module, devid, roi, NULL,
                "%s (%.3f %.3f %.3f) -> %s (%s), %sbox %i/%i -- %i/%i",
                dt_iop_colorspace_to_name(dsc->cst),
                dsc->temperature.coeffs[0], dsc->temperature.coeffs[1], dsc->temperature.coeffs[2],
                dt_iop_colorspace_to_name(image_cst),
                dt_iop_colorspace_to_name(dt_iop_color_picker_get_active_cst(module)),
                darktable.lib->proxy.colorpicker.primary_sample->denoise
                  ? "denoised "
                  : "",
                box[0], box[1], box[2], box[3]);

  dt_iop_roi_t roi_copy = (dt_iop_roi_t)
    {.x      = roi->x + box[0],
     .y      = roi->y + box[1],
     .width  = region[0],
     .height = region[1] };

  box[0] = 0;
  box[1] = 0;
  box[2] = region[0];
  box[3] = region[1];

  dt_color_picker_helper(dsc, pixel, &roi_copy, box,
                         darktable.lib->proxy.colorpicker.primary_sample->denoise,
                         pick, image_cst,
                         dt_iop_color_picker_get_active_cst(module),
                         dt_ioppr_get_pipe_current_profile_info(module, piece->pipe));

  for_four_channels(k)
  {
    picked_color_min[k] = pick[DT_PICK_MIN][k];
    picked_color_max[k] = pick[DT_PICK_MAX][k];
    picked_color[k] = pick[DT_PICK_MEAN][k];
  }

error:
  dt_free_align(tmpbuf);
}
#endif

static void _pixelpipe_pick_samples(dt_develop_t *dev,
                                    dt_dev_pixelpipe_t *pipe,
                                    dt_iop_module_t *module,
                                    const dt_iop_buffer_dsc_t *dsc,
                                    const float *const input,
                                    const dt_iop_roi_t *roi_in,
                                    const float *const device_values)
{
  // the preview's own run: its encoding, not the frame it published last
  const dt_iop_order_iccprofile_info_t *const histogram_profile =
    dt_ioppr_get_scope_profile_info(dev, &pipe->delivery);
  const dt_iop_order_iccprofile_info_t *const display_profile =
    dt_ioppr_add_profile_info_for_content(dev, pipe->view_encoding.type,
                                          pipe->view_encoding.filename,
                                          pipe->view_encoding.profile,
                                          INTENT_RELATIVE_COLORIMETRIC);
  // the swatches are drawn by GTK, in what untagged values mean in the
  // window: the same profile on cairo, where the conversion is skipped
  const dt_color_encoding_t *device = &pipe->output.device;
  const dt_iop_order_iccprofile_info_t *const gtk_profile =
    dt_ioppr_add_profile_info_for_content(dev, device->type, device->filename,
                                          device->profile, INTENT_RELATIVE_COLORIMETRIC);

  // if we have a primary picker, prepend to the list of any live
  // samples, so that we don't have to differentiate when looping
  // through the pixels
  GSList *samples = darktable.lib->proxy.colorpicker.live_samples;
  GSList primary;
  if(darktable.lib->proxy.colorpicker.picker_proxy)
  {
    primary.data = darktable.lib->proxy.colorpicker.primary_sample;
    primary.next = samples;
    samples = &primary;
  }

  for(; samples; samples = g_slist_next(samples))
  {
    int box[4];
    dt_colorpicker_sample_t *sample = samples->data;
    if(!sample->locked &&
       !dt_color_picker_box(module, roi_in, sample, PIXELPIPE_PICKER_INPUT, box))
    {
      // pixel input is in display profile, hence the sample output will be as well
      dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_PICKER,
                    "pixelpipe pick samples",
                    NULL, module, DT_DEVICE_NONE, roi_in, NULL, " %sbox %i/%i -- %i/%i",
                    darktable.lib->proxy.colorpicker.primary_sample->denoise
                      ? "denoised "
                      : "",
                    box[0], box[1], box[2], box[3]);

      if(!dt_color_picker_rgb_stats(dsc, input, roi_in, box, sample, display_profile, histogram_profile))
        continue;

      sample->device_channels = device_values ? dt_color_proof_channels(&pipe->delivery, &pipe->resolved_proof) : 0;
      if(device_values)
        dt_color_picker_helper(dsc, device_values, roi_in, box, sample->denoise, sample->device,
                               IOP_CS_RGB, IOP_CS_RGB, NULL);
      if(display_profile && gtk_profile && gtk_profile != display_profile)
      {
        lib_colorpicker_stats picked;
        memcpy(picked, sample->display, sizeof(picked));
        dt_ioppr_transform_image_colorspace_rgb(picked[0], sample->display[0], 3, 1,
                                                display_profile, gtk_profile,
                                                "picker swatch");
      }
    }
  }
}

// returns TRUE if blend process need the module default colorspace
static gboolean _transform_for_blend(const dt_iop_module_t *const self,
                                     const dt_dev_pixelpipe_iop_t *const piece)
{
  const dt_develop_blend_params_t *const d = piece->blendop_data;
  return d && (d->mask_mode != DEVELOP_MASK_DISABLED) && (self->flags() & IOP_FLAGS_SUPPORTS_BLENDING);
}

static gboolean _request_color_pick(const dt_dev_pixelpipe_t *pipe,
                                    const dt_develop_t *dev,
                                    const dt_iop_module_t *module)
{
  // Does the current active module need a picker?
  return
    // pick from preview pipe to get pixels outside the viewport
    dev->gui_attached && pipe == dev->preview_pipe
    // there is an active picker widget
    && darktable.lib->proxy.colorpicker.picker_proxy
    // only modules with focus can pick
    && module == dev->gui_module
    // and they are enabled
    && dev->gui_module->enabled
    // and they want to pick ;)
    && module->request_color_pick != DT_REQUEST_COLORPICK_OFF;
}

// Is it worth to use a dt_iop_flags_t for this ?
static inline gboolean _piece_may_tile(const dt_dev_pixelpipe_iop_t *piece)
{
  return piece->process_tiling_ready
        && !(piece->pipe->want_detail_mask
             && piece->module->flags() & IOP_FLAGS_WRITE_DETAILS);
}

static void _collect_histogram_on_CPU(dt_dev_pixelpipe_t *pipe,
                                      dt_develop_t *dev,
                                      const float *input,
                                      const dt_iop_roi_t *roi_in,
                                      dt_iop_module_t *module,
                                      dt_dev_pixelpipe_iop_t *piece,
                                      dt_pixelpipe_flow_t *pixelpipe_flow)
{
  // histogram collect for iop_module
  if((dev->gui_attached || !(piece->request_histogram & DT_REQUEST_ONLY_IN_GUI))
     && (piece->request_histogram & DT_REQUEST_ON))
  {
    _histogram_collect(piece, input, roi_in, &piece->histogram, piece->histogram_max);
    *pixelpipe_flow |= (PIXELPIPE_FLOW_HISTOGRAM_ON_CPU);
    *pixelpipe_flow &= ~(PIXELPIPE_FLOW_HISTOGRAM_NONE | PIXELPIPE_FLOW_HISTOGRAM_ON_GPU);

    if(piece->histogram
       && (module->request_histogram & DT_REQUEST_ON)
       && dt_pipe_is_preview(pipe))
    {
      const size_t buf_size = 4 * piece->histogram_stats.bins_count * sizeof(uint32_t);
      module->histogram = realloc(module->histogram, buf_size);
      memcpy(module->histogram, piece->histogram, buf_size);
      module->histogram_stats = piece->histogram_stats;
      memcpy(module->histogram_max, piece->histogram_max, sizeof(piece->histogram_max));
      if(module->widget)
        dt_control_queue_redraw_widget(module->widget);
    }
  }
}

/* About the module-in-focus blending cache
  Processing a piece in the pixelpipe is basically
    a) call the module->process
    b) possibly blend output of (a) to pipe output
  As (a) can be very demanding and it's output does not change if we only change any
  blending parameter we check for this situation if
    - there is a module in focus and
    - we process any pipe writing to screen.

  The validating hash is almost dt_dev_pixelpipe_cache_hash() except it
  does *not* include the blending paramters for the module in focus.

  As modules might change internal mask visualizing modes not visible via parameters
  we clear the blending cache line whenever we invalidate pixelpipe cache lines.
*/
static inline dt_hash_t _bcache_hash(const dt_dev_pixelpipe_iop_t *piece,
                                     const dt_iop_roi_t *roi,
                                     const int position)
{
  const dt_iop_module_t *module = piece->module;
  dt_hash_t phash = dt_dev_pixelpipe_cache_hash(roi, piece->pipe, position -1);
  phash = dt_hash(phash, roi, sizeof(dt_iop_roi_t));
  phash = dt_hash(phash, &module->so->op, strlen(module->so->op));
  phash = dt_hash(phash, &module->instance, sizeof(module->instance));
  phash = dt_hash(phash, module->params, module->params_size);
  return dt_dev_pixelpipe_output_hash(phash, piece);
}

static inline gboolean _piece_fast_blend(const dt_dev_pixelpipe_iop_t *piece)
{
  const dt_iop_module_t *module = piece->module;
  return dt_pipe_is_canvas(piece->pipe)
         && darktable.pipe_cache
         && dt_iop_has_focus(module)
         // IOP_FLAGS_NO_MASKS modules (retouch, spots) consume their drawn forms
         // inside process(), so the cached output depends on shape geometry that
         // the fast-blend hash ignores. Skip the fast path for them.
         && !(module->flags() & IOP_FLAGS_NO_MASKS)
         && _transform_for_blend(module, piece);
}

static inline float *_get_fast_blendcache(const size_t nfloats,
                                          const dt_hash_t phash,
                                          dt_dev_pixelpipe_t *pipe)
{
  dt_free_align(pipe->bcache_data);
  pipe->bcache_data = phash != DT_INVALID_HASH ? dt_alloc_align_float(nfloats) : NULL;
  pipe->bcache_size = pipe->bcache_data != NULL ? sizeof(float) * nfloats : 0;
  pipe->bcache_hash = pipe->bcache_data != NULL ? phash : DT_INVALID_HASH;
  return pipe->bcache_data;
}

/* use _module_pipe_stop() to test for the just processed module leaving a flag
   to shutdown the pipeline immediately.
   All dt_dev_pixelpipe_stopper_t enums are served here,
   taking care about cacheline invalidations.
*/
static inline dt_dev_pixelpipe_stopper_t _module_pipe_stop(dt_dev_pixelpipe_t *pipe,
                                                           const dt_iop_module_t *module,
                                                           float *outcacheline)
{
  const dt_dev_pixelpipe_stopper_t stopper = dt_atomic_get_int(&pipe->shutdown);

  if(stopper <= DT_DEV_PIXELPIPE_PROCESSING)
    return DT_DEV_PIXELPIPE_STOP_NO;

  /** Ignore some UI shutdown requests
      As every shutdown request is restarting the pipe it's better to ignore them
      by resetting shutdown to DT_DEV_PIXELPIPE_PROCESSING if
      - we do mask visualizing or are in fast pipe mode
      - we are very late in the pipe using "colorout" as reference
      - we received DT_DEV_PIXELPIPE_STOP_DATA very early while pipe processing,
        this happes when dragging a slider on systems without fast OpenCL graphics
  */
  const gboolean simple =
           stopper == DT_DEV_PIXELPIPE_STOP_NODES
        || stopper == DT_DEV_PIXELPIPE_STOP_HQ
        || stopper == DT_DEV_PIXELPIPE_STOP_ZOOM
        || stopper == DT_DEV_PIXELPIPE_STOP_DATA;

  // colorout as a marker for "late in the pipe"
  const gboolean ignore_late = simple
                            && module->iop_order >= dt_ioppr_get_iop_order(module->dev->iop_order_list, "colorout", 0);

  const gboolean ignore_visual = (stopper == DT_DEV_PIXELPIPE_STOP_ZOOM || stopper == DT_DEV_PIXELPIPE_STOP_DATA)
                              && (dt_pipe_mask_display(pipe) || dt_pipe_is_fast(pipe));

  const gboolean ignore_early = stopper == DT_DEV_PIXELPIPE_STOP_DATA
                              && darktable.develop->history_last_module
                              && darktable.develop->history_last_module->iop_order > module->iop_order;

  if(ignore_late || ignore_visual || ignore_early)
  {
    dt_print_pipe(DT_DEBUG_PIPE, "ignore shutdown", pipe, module, pipe->devid, NULL, NULL,"%s because of %s%s%s%s",
        dt_dev_pixelpipe_shutdown_to_str(stopper),
        ignore_early ? "early " : "",
        ignore_late ? "late " : "",
        ignore_visual && dt_pipe_is_fast(pipe) ? "fast pipe " : "",
        ignore_visual && dt_pipe_mask_display(pipe) ? "mask visual" : "");
    dt_atomic_set_int(&pipe->shutdown, DT_DEV_PIXELPIPE_PROCESSING);
    return DT_DEV_PIXELPIPE_STOP_NO;
  }

  dt_print_pipe(DT_DEBUG_PIPE, "module pipe stop",
      pipe, module, pipe->devid, NULL, NULL, "%s",
      dt_dev_pixelpipe_shutdown_to_str(stopper));

  dt_dev_pixelpipe_invalidate_cacheline(pipe, outcacheline, NULL);

  if(simple)
    return stopper;

  if(stopper == DT_DEV_PIXELPIPE_STOP_PIECE)
  {
    dt_dev_pixelpipe_cache_invalidate_later(pipe, module->iop_order, "piece shutdown: ");
    return stopper;
  }

  /** There was no valid shutdown mode, this should never happen and would be a
      definite bug.
      Just in case we fetch this and flush the pipe cache
  */
  dt_dev_pixelpipe_cache_invalidate_later(pipe, 0, "module pipe abort: ");
  return stopper;
}

gboolean dt_dev_piece_shutdown(dt_dev_pixelpipe_iop_t *piece, const gboolean test)
{
  /** If the remaining payload of the testing piece is small, we prefer to continue processing
      and thus return FALSE to possibly avoid the costly DT_DEV_PIXELPIPE_STOP_PIECE shutdown
      mode (invalidating all following cachelines).
  */
  if(!test)
    return FALSE;

  const dt_dev_pixelpipe_stopper_t stopper = dt_atomic_get_int(&piece->pipe->shutdown);
  if(stopper <= DT_DEV_PIXELPIPE_PROCESSING)
    return FALSE;

  /** There is a pending shutdown request while processing a piece with high payload.
      By setting shutdown to DT_DEV_PIXELPIPE_STOP_PIECE we deligate the shutdown to
      _module_pipe_stop() and enforce cacheline invalidations for iop_orders following
      the testing module.
  */
  dt_atomic_set_int(&piece->pipe->shutdown, DT_DEV_PIXELPIPE_STOP_PIECE);
  return TRUE;
}

void dt_dev_prepare_piece_cfa(dt_dev_pixelpipe_iop_t *piece, const dt_iop_roi_t *roi)
{
  dt_iop_module_t *module = piece->module;
  if(module && (module->input_colorspace(module, piece->pipe, piece) == IOP_CS_RAW
              || module->default_colorspace(module, piece->pipe, piece) == IOP_CS_RAW))
  {
    piece->filters = dt_rawspeed_crop_dcraw_filters(piece->pipe->dsc.filters, roi->x, roi->y);
    for(int ii = 0; ii < 6; ++ii)
    {
      for(int jj = 0; jj < 6; ++jj)
      {
        piece->xtrans[jj][ii] = piece->pipe->dsc.xtrans[(jj + roi->y) % 6][(ii + roi->x) % 6];
      }
    }
  }
}

static inline gboolean _piece_wants_blending(const dt_dev_pixelpipe_iop_t *piece)
{
  if(piece->pipe->bypass_blendif && dt_iop_has_focus(piece->module))
    return FALSE;

  if(piece->pipe->mask_display == DT_DEV_PIXELPIPE_DISPLAY_PASSTHRU)
    return FALSE;

  const dt_develop_blend_params_t *const d = piece->blendop_data;
  return d && (d->mask_mode & DEVELOP_MASK_ENABLED);
}

static void _cpu_benchmark(dt_dev_pixelpipe_t *pipe,
                           dt_iop_module_t *module,
                           dt_dev_pixelpipe_iop_t *piece,
                           float *in,
                           float *out,
                           const dt_iop_roi_t *roi_out,
                           const dt_iop_roi_t *roi_in)
{
  dt_times_t start;
  dt_times_t end;
  const int old_muted = darktable.unmuted;
  darktable.unmuted = 0;
  const gboolean full = dt_pipe_is_full(pipe);
  const int counter = full ? 100 : 50;
  const float mpix = (roi_out->width * roi_out->height) / 1.0e6;

  dt_get_times(&start);
  if(module->process_plain)
  {
    for(int i = 0; i < counter; i++)
      module->process_plain(module, piece, in, out, roi_in, roi_out);
  }
  dt_get_times(&end);
  const float clock = (end.clock - start.clock) / (float) counter;
  dt_print(DT_DEBUG_ALWAYS,
      "[bench module %s plain] `%s' takes %8.5fs,%7.2fmpix,%9.3fpix/us",
      full ? "full" : "export", module->op, clock, mpix, mpix/clock);
  darktable.unmuted = old_muted;
}

// the colorspace transform for blending runs in place on `tmp`, which is the
// module's input itself when no input transform was needed. For non-raw images
// (where rawprepare does not run), the first module's input can be pipe->input
// itself (see "pipe data: full"), the source image every later run of the pipe
// starts from again, and invalidating a cacheline does not restore it: each run
// would convert it once more. Raw images always start with rawprepare, which
// cannot blend, so their blending modules never read pipe->input directly.
// A screen pipe therefore transforms a copy only for non-raw images; if
// allocation fails, it reports to the log and falls back to in-place conversion
static float *_blend_transform_buffer(const dt_dev_pixelpipe_t *pipe,
                                      const dt_iop_module_t *module,
                                      float *tmp,
                                      const float *input,
                                      const dt_iop_roi_t *roi,
                                      const int ch)
{
  if(tmp != input || !dt_pipe_is_screen(pipe) || dt_image_is_rawprepare_supported(&pipe->image))
    return tmp;
  float *copy = dt_iop_image_alloc(roi->width, roi->height, ch);
  if(!copy)
  {
    dt_print_pipe(DT_DEBUG_PIPE, "transform colorspace for blend",
                  pipe, module, DT_DEVICE_CPU, roi, NULL,
                  "cannot allocate temporary buffer, in-place transform may corrupt pipe input");
    return tmp;
  }
  dt_iop_image_copy_by_size(copy, input, roi->width, roi->height, ch);
  return copy;
}

/* whether a module has to hand on the gamut warning that colorout wrote to
 * the fourth channel. few would: they clip it, or their blending puts the
 * opacity there. modules that move or scale the picture take it along with
 * the colors, and a mask view replaces it */
static gboolean _carries_marks(const dt_dev_pixelpipe_iop_t *piece,
                               const dt_iop_roi_t *roi_in,
                               const dt_iop_roi_t *roi_out)
{
  const dt_iop_module_t *module = piece->module;
  return piece->pipe->gamut_margin >= 0.0f
    && piece->pipe->mask_display == DT_DEV_PIXELPIPE_DISPLAY_NONE
    && !dt_iop_module_is(module, "gamma")
    && module->iop_order > dt_ioppr_get_iop_order(module->dev->iop_order_list, "colorout", 0)
    && !memcmp(roi_in, roi_out, sizeof(*roi_in));
}

static gboolean _pixelpipe_process_on_CPU(dt_dev_pixelpipe_t *pipe,
                                          dt_develop_t *dev,
                                          float *input,
                                          dt_iop_buffer_dsc_t *input_format,
                                          const dt_iop_roi_t *roi_in,
                                          void **output,
                                          dt_iop_buffer_dsc_t **out_format,
                                          const dt_iop_roi_t *roi_out,
                                          dt_iop_module_t *module,
                                          dt_dev_pixelpipe_iop_t *piece,
                                          dt_develop_tiling_t *tiling,
                                          dt_pixelpipe_flow_t *pixelpipe_flow,
                                          const int position)
{
  /*  The data buffers **must always have** an alignment to DT_CACHELINE_BYTES.
      Any not aligned buffer means there is a major architecture problem within
      the dt_alloc_() variants and requires investigation.
      We can't correct/fix anything here but must avoid any further processing
      so dt won't crash and will be able to write to the log.
  */
  if(!dt_check_aligned(input) || !dt_check_aligned(*output))
  {
    dt_print_pipe(DT_DEBUG_ALWAYS,
                  "fatal process alignment",
                  pipe, module, DT_DEVICE_NONE, roi_in, roi_out,
                  "non-aligned buffers IN=%p OUT=%p",
                  input, *output);

    dt_control_log(_("fatal pixelpipe abort due to non-aligned buffers\n"
                     "in module '%s'\nplease report on GitHub"),
                     module->op);
    return FALSE;
  }

  // Fetch RGB working profile
  // if input is RAW, we can't color convert because RAW is not in a color space
  // so we send NULL to by-pass
  const dt_iop_order_iccprofile_info_t *const work_profile =
    (input_format->cst != IOP_CS_RAW)
      ? dt_ioppr_get_pipe_work_profile_info(pipe)
      : NULL;

  const dt_iop_colorspace_type_t cst_from = input_format->cst;
  const dt_iop_colorspace_type_t cst_to = module->input_colorspace(module, pipe, piece);
  const dt_iop_colorspace_type_t cst_out = module->output_colorspace(module, pipe, piece);

  dt_dev_prepare_piece_cfa(piece, roi_in);

  /* We don't want to modify the input cacheline data via colorspace transforms for less
     required invalidations and thus more cacheline hits for the next pipe run.
     So we use a temporary buffer for transformed content.
     If allocation of that buffer fails, we fallback to invalidation.
  */
  dt_iop_colorspace_type_t cst_tmp = cst_from;
  float *tmp = cst_from != cst_to && dt_pipe_is_screen(pipe)
                  ? dt_iop_image_alloc(roi_in->width, roi_in->height, piece->colors)
                  : input;
  if(tmp == NULL) tmp = input;

  if(cst_from != cst_to)
  {
    dt_print_pipe(DT_DEBUG_PIPE,
                  "transform colorspace",
                  pipe, module, DT_DEVICE_CPU, roi_in, NULL, "%s -> %s `%s'",
                  dt_iop_colorspace_to_name(cst_from),
                  dt_iop_colorspace_to_name(cst_to),
                  work_profile
                    ? dt_colorspaces_get_name(work_profile->type, work_profile->filename)
                    : "no work profile");

    // transform input cacheline to module input colorspace
    dt_ioppr_transform_image_colorspace(module, input, tmp,
                                      roi_in->width, roi_in->height,
                                      cst_tmp, cst_to, &cst_tmp,
                                      work_profile);
    if(tmp == input) // sorry, buffer allocation failed
      dt_dev_pixelpipe_invalidate_cacheline(pipe, input, "inspace transform colorspace, no tmp");
  }
  _collect_histogram_on_CPU(pipe, dev, tmp, roi_in, module, piece, pixelpipe_flow);

  const size_t in_bpp = dt_iop_buffer_dsc_to_bpp(input_format);
  const size_t bpp = dt_iop_buffer_dsc_to_bpp(*out_format);
  const size_t m_bpp = MAX(in_bpp, bpp);
  const size_t m_width = MAX(roi_in->width, roi_out->width);
  const size_t m_height = MAX(roi_in->height, roi_out->height);

  const gboolean fitting = dt_tiling_piece_fits_host_memory(piece, m_width, m_height, m_bpp,
                                                            tiling->factor,
                                                            tiling->overhead);
  /* process module on cpu. use tiling if needed and possible. */

  const gboolean pfm_dump = darktable.dump_pfm_pipe && _is_debug_pipe(pipe);

  if(pfm_dump)
    dt_dump_pipe_pfm(module->op, tmp,
                     roi_in->width, roi_in->height, in_bpp,
                     TRUE, dt_dev_pixelpipe_type_to_str(pipe->type));

  const size_t nfloats = bpp * roi_out->width * roi_out->height / sizeof(float);
  const gboolean want_bcache = _piece_fast_blend(piece);
  const dt_hash_t phash = want_bcache ? _bcache_hash(piece, roi_out, position) : DT_INVALID_HASH;
  const gboolean bcaching = want_bcache
    ? pipe->bcache_data && phash == pipe->bcache_hash && phash != DT_INVALID_HASH
    : FALSE;

  if(!fitting && _piece_may_tile(piece))
  {
    dt_print_pipe(DT_DEBUG_PIPE,
                  bcaching ? "from blend cache tile" : "process tiles",
                  pipe, module, DT_DEVICE_CPU, roi_in, roi_out, "%s%s%s",
                  dt_iop_colorspace_to_name(cst_to),
                  cst_to != cst_out ? " -> " : "",
                  cst_to != cst_out ? dt_iop_colorspace_to_name(cst_out) : "");

    if(bcaching)
    {
      dt_iop_image_copy(*output, pipe->bcache_data, nfloats);
    }
    else
    {
      module->process_tiling(module, piece, tmp, *output, roi_in, roi_out, in_bpp);
      if(want_bcache)
      {
        if(dt_pipe_no_mask_display(pipe))
        {
          float *cache = _get_fast_blendcache(nfloats, phash, pipe);
          if(cache) dt_iop_image_copy(cache, *output, nfloats);
        }
        else
          pipe->bcache_hash = DT_INVALID_HASH;
      }
    }
    *pixelpipe_flow |= (PIXELPIPE_FLOW_PROCESSED_ON_CPU
                        | PIXELPIPE_FLOW_PROCESSED_WITH_TILING);
    *pixelpipe_flow &= ~(PIXELPIPE_FLOW_PROCESSED_ON_GPU);
  }
  else
  {
    dt_print_pipe(DT_DEBUG_PIPE,
       bcaching ? "from blend cache" : "process",
       pipe, module, DT_DEVICE_CPU, roi_in, roi_out, "%s%s%s%s %zuMB",
       dt_iop_colorspace_to_name(cst_to),
       cst_to != cst_out ? " -> " : "",
       cst_to != cst_out ? dt_iop_colorspace_to_name(cst_out) : "",
       (fitting)
       ? ""
       : " Warning: processed without tiling even if memory requirements are not met",
       (size_t)(tiling->factor * (m_width * m_height * m_bpp) + tiling->overhead) / DT_MEGA);

    if(bcaching)
    {
      dt_iop_image_copy(*output, pipe->bcache_data, nfloats);
    }
    else
    {
      if(darktable.bench_module && _is_debug_pipe(pipe) && dt_str_commasubstring(darktable.bench_module, module->op))
        _cpu_benchmark(pipe, module, piece, tmp, *output, roi_out, roi_in);

      module->process(module, piece, tmp, *output, roi_in, roi_out);
      if(want_bcache)
      {
        if(dt_pipe_no_mask_display(pipe))
        {
          float *cache = _get_fast_blendcache(nfloats, phash, pipe);
          if(cache) dt_iop_image_copy(cache, *output, nfloats);
        }
        else
          pipe->bcache_hash = DT_INVALID_HASH;
      }
    }

    *pixelpipe_flow |= (PIXELPIPE_FLOW_PROCESSED_ON_CPU);
    *pixelpipe_flow &= ~(PIXELPIPE_FLOW_PROCESSED_ON_GPU
                         | PIXELPIPE_FLOW_PROCESSED_WITH_TILING);
  }

  if(_module_pipe_stop(pipe, module, *output) != DT_DEV_PIXELPIPE_STOP_NO)
  {
    if(input != tmp)
    {
      dt_free_align(tmp);
      tmp = NULL;
    }
    return TRUE;
  }

  if(pfm_dump)
  {
    dt_dump_pipe_pfm(module->op, *output, roi_out->width, roi_out->height, bpp,
                     FALSE, dt_dev_pixelpipe_type_to_str(pipe->type));
    _dump_pipe_pfm_diff(module->op, tmp, roi_in, in_bpp, *output, roi_out, bpp,
                        dt_dev_pixelpipe_type_to_str(pipe->type));
  }

  // and save the output colorspace
  pipe->dsc.cst = module->output_colorspace(module, pipe, piece);

  dt_iop_colorspace_type_t blend_cst = dt_develop_blend_colorspace(piece, pipe->dsc.cst);
  const gboolean blend_picking = _request_color_pick(pipe, dev, module)
                                && _transform_for_blend(module, piece)
                                && blend_cst != cst_to;
  // color picking for module
  if(_request_color_pick(pipe, dev, module) && !blend_picking)
  {
    _pixelpipe_picker(module, piece, &piece->dsc_in, tmp, roi_in,
                      module->picked_color,
                      module->picked_color_min,
                      module->picked_color_max,
                      cst_tmp, PIXELPIPE_PICKER_INPUT);

    _pixelpipe_picker(module, piece, &pipe->dsc, (float *)(*output), roi_out,
                      module->picked_output_color,
                      module->picked_output_color_min,
                      module->picked_output_color_max,
                      pipe->dsc.cst, PIXELPIPE_PICKER_OUTPUT);

    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_CONTROL_PICKERDATA_READY, module, pipe);
  }

  // blend needs input/output images with default colorspace
  if(_transform_for_blend(module, piece))
  {
    if(cst_tmp != blend_cst)
    {
      tmp = _blend_transform_buffer(pipe, module, tmp, input, roi_in, piece->colors);
      dt_ioppr_transform_image_colorspace(module, tmp, tmp,
                                        roi_in->width, roi_in->height,
                                        cst_tmp, blend_cst, &cst_tmp,
                                        work_profile);
      if(tmp == input) // sorry, buffer allocation failed
        dt_dev_pixelpipe_invalidate_cacheline(pipe, input, "inspace transform colorspace, no tmp");
    }

    dt_ioppr_transform_image_colorspace(module, *output, *output,
                                        roi_out->width, roi_out->height,
                                        pipe->dsc.cst, blend_cst, &pipe->dsc.cst,
                                        work_profile);
    if(blend_picking)
    {
      _pixelpipe_picker(module, piece, &piece->dsc_in, tmp, roi_in,
                        module->picked_color,
                        module->picked_color_min,
                        module->picked_color_max,
                        blend_cst, PIXELPIPE_PICKER_INPUT);

      _pixelpipe_picker(module, piece, &pipe->dsc, (float *)(*output), roi_out,
                        module->picked_output_color,
                        module->picked_output_color_min,
                        module->picked_output_color_max,
                        blend_cst, PIXELPIPE_PICKER_OUTPUT);
      DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_CONTROL_PICKERDATA_READY, module, pipe);
    }
  }

  /* process blending on CPU */
  if(_piece_wants_blending(piece))
  {
    dt_develop_blend_process(module, piece, tmp, *output, roi_in, roi_out);
    *pixelpipe_flow |= PIXELPIPE_FLOW_BLENDED_ON_CPU;
    *pixelpipe_flow &= ~PIXELPIPE_FLOW_BLENDED_ON_GPU;
  }

  if(_carries_marks(piece, roi_in, roi_out))
  {
    float *const out = *output;
    DT_OMP_FOR()
    for(size_t k = 3; k < (size_t)4 * roi_out->width * roi_out->height; k += 4) out[k] = input[k];
  }

  if(tmp != input)
  {
    dt_free_align(tmp);
    tmp = NULL;
  }
  return FALSE;
}

#ifdef HAVE_OPENCL
static inline gboolean _opencl_pipe_isok(const dt_dev_pixelpipe_t *pipe)
{
  return darktable.opencl->inited
         && !darktable.opencl->stopped
         && pipe->opencl_enabled
          && (pipe->devid > DT_DEVICE_CPU);
}

static cl_int _opencl_benchmark(dt_dev_pixelpipe_t *pipe,
                                dt_iop_module_t *module,
                                dt_dev_pixelpipe_iop_t *piece,
                                const cl_mem bin,
                                const dt_iop_roi_t *roi_out,
                                const dt_iop_roi_t *roi_in,
                                const size_t bpp)
{
  dt_times_t bench;
  dt_times_t end;
  cl_mem bout = dt_opencl_alloc_device(pipe->devid, roi_out->width, roi_out->height, bpp);
  if(bout == NULL) return CL_MEM_OBJECT_ALLOCATION_FAILURE;

  const int old_muted = darktable.unmuted;
  darktable.unmuted = 0;
  const gboolean full = dt_pipe_is_full(pipe);
  const float mpix = (roi_out->width * roi_out->height) / 1.0e6;
  const int counter = full ? 100 : 50;
  cl_int err = CL_SUCCESS;
  dt_get_times(&bench);
  for(int i = 0; i < counter && bout != NULL && err == CL_SUCCESS; i++)
    err = module->process_cl(module, piece, bin, bout, roi_in, roi_out);
  dt_get_times(&end);
  const float clock = (end.clock - bench.clock) / (float)counter;
  dt_print(DT_DEBUG_ALWAYS,
      "[bench module %s GPU]%s `%s' takes %8.5fs,%7.2fmpix,%9.3fpix/us",
      full ? "full" : "export",
      err == CL_SUCCESS ? "" : " error",
      module->op, clock, mpix, mpix/clock);
  dt_opencl_release_mem_object(bout);
  darktable.unmuted = old_muted;
  return err;
}

static void _diff_statistics(const dt_iop_module_t *self,
                             const dt_iop_roi_t *roi,
                             const float *const dat_a,  // output CPU
                             float *const dat_b,  // output OpenCL
                             const int ch,
                             const int devid,
                             const gboolean visualize,
                             const float scale)
{
  const int width = roi->width;
  const int height = roi->height;
  const size_t npix = (size_t)width * height;

  double sum = 0.0;
  double sum2 = 0.0;
  double max_abs = 0.0;
  double lev = 0.0f;

  DT_OMP_FOR(reduction(+ : sum, sum2, lev) reduction(max : max_abs))
  for(size_t i = 0; i < npix * ch; i+=ch)
  {
    // We don't calculate per RGB channel but define a RGB pixel as average of three
    const double a = ch == 1 ? dat_a[i] : (dat_a[i] + dat_a[i+1] + dat_a[i+2]) / 3.0;
    const double b = ch == 1 ? dat_b[i] : (dat_b[i] + dat_b[i+1] + dat_b[i+2]) / 3.0;
    const double d = a - b;
    const double ad = fabs(d);

    lev += (double)max3f(&dat_b[i]) + b;
    sum += d;
    sum2 += d * d;
    if(ad > max_abs)
      max_abs = ad;
  }

  const double mean = sum / (double)npix;
  const double var = fmax(sum2 / (double)npix - mean * mean, 0.0);
  const float stddev = (float)sqrt(var);
  const float ilevel = 0.1f / (float)(lev / (double)npix);

  int outrange_2 = 0;
  int outrange_4 = 0;
  int outliers = 0;
  int critical = 0;

  const size_t per32 = DT_CACHELINE_BYTES / 4;
  int32_t *errpos = dt_calloc_aligned(dt_get_num_threads() * DT_CACHELINE_BYTES);
  float *errlevel = dt_calloc_aligned(dt_get_num_threads() * DT_CACHELINE_BYTES);

  DT_OMP_FOR(reduction(+ : outrange_2, outrange_4, outliers, critical))
  for(size_t i = 0; i < npix * ch; i+=ch)
  {
    const float a = ch == 1 ? dat_a[i] : (dat_a[i] + dat_a[i+1] + dat_a[i+2]) / 3.0f;
    const float b = ch == 1 ? dat_b[i] : (dat_b[i] + dat_b[i+1] + dat_b[i+2]) / 3.0f;
    const float ad = fabsf(a - b);
    const int idx = dt_get_thread_num() * per32;
    if(ad > errlevel[idx])
    {
      errlevel[idx] = ad;
      errpos[idx] = (int)(i / ch);
    }

    outrange_2 += ad > 2.0f * stddev ? 1 : 0;
    outrange_4 += ad > 4.0f * stddev ? 1 : 0;
    outliers += ad > 8.0f * stddev ? 1 : 0;
    critical += ad > 1e-4f * scale ? 1 : 0;
    if(visualize)
    {
      /** We are interested in locations with an error > 2S having a signal above "black".
          As we bypass the data through the pipe we nomalize the dark background.
      */
      const gboolean relevant = stddev / scale > 1e-10f && ad > 2.0f * stddev && b > 1e-8f * scale;
      const float sigerror = relevant ? MAX(0.0f, ad / stddev - 2.0f)  : 0.0f;
      const float viserror = relevant ? 0.2f * sqrf(0.5f * sigerror) : 0.0f;
      for(int c = 0; c < MIN(ch, 3); c++)
      {
        dat_b[i+c] = fminf(0.2f, dat_b[i+c] * ilevel);
        dat_b[i+c] += viserror;
      }
    }
  }

  int maxpnt = 0;
  for(int i = per32; i < dt_get_num_threads() * per32; i += per32)
    if(errlevel[i] > errlevel[maxpnt]) maxpnt = i;

  char position[64] = { 0 };
  if(errlevel[maxpnt] > 1e-8)
    snprintf(position, sizeof(position), "%d/%d", errpos[maxpnt] % width, errpos[maxpnt] / width);

  char criticals[256] = { 0 };
  if(critical > 0)
    snprintf(criticals, sizeof(criticals), "  critical: %d %3.1f%%", critical, 100.0f * (float)critical / (float)npix);

  dt_free_align(errpos);
  dt_free_align(errlevel);
  dt_print_pipe(DT_DEBUG_ALWAYS, "OpenCL diff stats", NULL, self, devid, NULL, NULL,
           "(%4dx%4d) max=%.5e %10s  std=%.5e  mean=%+.5e  S2:%7d %4.1f%%   S4:%7d %4.1f%%   S8:%6d %3.1f%%%s",
           width, height, max_abs / scale, position, stddev / scale, mean / scale,
           outrange_2, 100.0f * (float)outrange_2 / (float)npix,
           outrange_4, 100.0f * (float)outrange_4 / (float)npix,
           outliers, 100.0f * (float)outliers / (float)npix,
           criticals);
}

static gboolean _want_diff_against_cpu(const dt_iop_module_t *module,
                                      const int ch,
                                      const int cho,
                                      gboolean *do_diffstat,
                                      gboolean *do_dumpfile)
{
  *do_diffstat = darktable.cldiff_stats && (cho == 1 || cho == 4);
  *do_dumpfile = (ch == 4 || ch == 16 || ch == 2) // input supports 1/4 channel floats and 1ch uint16
              && (cho == 1 || cho == 4)           // output for 1/4 channel floats
              && (dt_str_commasubstring(darktable.dump_diff_pipe, module->op)
                || dt_str_commasubstring(darktable.dump_diff_pipe, "complete"));
  return *do_diffstat || *do_dumpfile;
}

// runs the module's CPU process() on the input and pipe dsc the OpenCL code
// got and compares the result with clout, which holds the error image
// afterwards if visualize is set. ch is the input's bytes per pixel, cho the
// output's floats per pixel
static void _diff_against_cpu(dt_dev_pixelpipe_t *pipe,
                              dt_iop_module_t *module,
                              dt_dev_pixelpipe_iop_t *piece,
                              const dt_iop_buffer_dsc_t *dsc_in,
                              const void *clin,
                              float *clout,
                              const dt_iop_roi_t *roi_out,
                              const dt_iop_roi_t *roi_in,
                              const int ch,
                              const int cho,
                              const int cst,
                              const gboolean visualize)
{
  gboolean do_diffstat, do_dumpfile;
  if(!_want_diff_against_cpu(module, ch, cho, &do_diffstat, &do_dumpfile))
    return;

  const int ow = roi_out->width;
  const int oh = roi_out->height;
  float *cpudata = dt_alloc_align_float((size_t)ow * oh * cho);
  if(!cpudata) return;

  /** Processing the module again on CPU needs some extra care:
      1.  Modules like exposure update pipe->dsc in process_cl() and again in
          process(), so the CPU code has to start from what the OpenCL code got.
      2.  The pipe devid should be set to CPU while processing that single module
          for a correctly reported devid.
  */
  pipe->dsc = *dsc_in;
  const int old_devid = pipe->devid;
  pipe->devid = DT_DEVICE_CPU;
  module->process(module, piece, clin, cpudata, roi_in, roi_out);
  pipe->devid = old_devid;

  if(cst == IOP_CS_LAB)
  {
    for(size_t k = 0; k < (size_t)ow * oh * cho; k+=cho)
    {
      dt_aligned_pixel_t XYZ;
      dt_Lab_to_XYZ(cpudata + k, XYZ);
      dt_XYZ_to_linearRGB(XYZ, cpudata + k);
      dt_Lab_to_XYZ(clout + k, XYZ);
      dt_XYZ_to_linearRGB(XYZ, clout + k);
    }
  }
  if(do_diffstat)
    _diff_statistics(module, roi_out, cpudata, clout, cho, pipe->devid, visualize, dt_iop_get_processed_maximum(piece));
  if(do_dumpfile)
    dt_dump_pipe_diff_pfm(module->op, clout, cpudata, ow, oh, cho,
                                    dt_dev_pixelpipe_type_to_str(pipe->type));
  if(do_diffstat && visualize && cst == IOP_CS_LAB)
  {
    for(size_t k = 0; k < (size_t)ow * oh * cho; k+=cho)
    {
      dt_aligned_pixel_t XYZ;
      dt_linearRGB_to_XYZ(clout + k, XYZ);
      dt_XYZ_to_Lab(XYZ, clout + k);
    }
  }
  dt_free_align(cpudata);
}

static float *_opencl_dump_diff_pipe_pfm(dt_dev_pixelpipe_t *pipe,
                                       dt_iop_module_t *module,
                                       dt_dev_pixelpipe_iop_t *piece,
                                       const dt_iop_buffer_dsc_t *dsc_in,
                                       cl_mem in,
                                       cl_mem out,
                                       const dt_iop_roi_t *roi_out,
                                       const dt_iop_roi_t *roi_in,
                                       const int cst,
                                       const gboolean visualize)
{
  const int ch = dt_opencl_get_image_element_size(in);
  const int cho = dt_opencl_get_image_element_size(out) / sizeof(float);

  gboolean do_diffstat, do_dumpfile;
  float *clout = NULL;
  if(_want_diff_against_cpu(module, ch, cho, &do_diffstat, &do_dumpfile))
  {
    const int ow = roi_out->width;
    const int oh = roi_out->height;
    const int iw = roi_in->width;
    const int ih = roi_in->height;
    float *clin = dt_alloc_aligned((size_t)iw * ih * ch);
    clout = dt_alloc_align_float((size_t)ow * oh * cho);
    if(clin && clout
       && dt_opencl_copy_image_to_host(pipe->devid, clout, out, ow, oh, cho * sizeof(float)) == CL_SUCCESS
       && dt_opencl_copy_image_to_host(pipe->devid, clin, in, iw, ih, ch) == CL_SUCCESS)
      _diff_against_cpu(pipe, module, piece, dsc_in, clin, clout, roi_out, roi_in, ch, cho, cst, visualize);
    dt_free_align(clin);
  }
  return clout;
}

static inline gboolean _avoid_cl_module(const dt_dev_pixelpipe_iop_t *piece)
{
  const dt_opencl_device_t *cldid = &darktable.opencl->dev[piece->pipe->devid];
  return cldid->avoid && dt_str_commasubstring(cldid->avoid, piece->module->op);
}

#endif

static inline gboolean _skip_piece_on_tags(const dt_dev_pixelpipe_iop_t *piece)
{
  if(!piece->enabled || piece->module->iop_order == INT_MAX)
    return TRUE;

  return dt_iop_module_is_skipped(piece->module->dev, piece->module)
          && dt_pipe_is_basic(piece->pipe);
}

static inline gboolean _dev_pixelpipe_early_exit(const dt_develop_t *dev,
                                                 const dt_dev_pixelpipe_t *pipe)
{
  // sched_yield() doesn't make sense on current multicore systems any longer
  return (dev && dev->gui_leaving)
      || (dt_pipe_is_full(pipe) && pipe->changed == DT_DEV_PIPE_ZOOMED)
      || (dt_pipe_is_preview2(pipe) && pipe->changed == DT_DEV_PIPE_ZOOMED)
      || (dt_pipe_is_full(pipe) && dev->image_force_reload)
      || (dt_pipe_is_preview(pipe) && pipe->loading)
      || (dt_pipe_is_preview2(pipe) && pipe->loading)
      || (pipe->changed != DT_DEV_PIPE_UNCHANGED && pipe->changed != DT_DEV_PIPE_ZOOMED);
}

// from the exported image to the screen. gamma is the last module and has
// clipped the output. everything is measured on the way, before the paper
// and the warnings, which only the screen gets
static gboolean _show_output(dt_dev_pixelpipe_t *pipe,
                             dt_develop_t *dev,
                             dt_iop_module_t *module,
                             const float *const picture,
                             float *const output,
                             const dt_iop_roi_t *const roi,
                             const dt_iop_buffer_dsc_t *const dsc)
{
  const gboolean measure = dev->gui_attached && !dev->gui_leaving && pipe == dev->preview_pipe;
  const gboolean pick = measure && (darktable.lib->proxy.colorpicker.picker_proxy
                                    || darktable.lib->proxy.colorpicker.live_samples);
  const gboolean masked = pipe->mask_display != DT_DEV_PIXELPIPE_DISPLAY_NONE;
  const gboolean converts = dt_color_proof_converts(&pipe->delivery, &pipe->resolved_proof);
  const gboolean warn = pipe->gamut_margin >= 0.0f && !masked;
  if(!measure && !warn && (masked || !converts)) return FALSE;

  const size_t npixels = (size_t)roi->width * roi->height;
  float *exported = NULL, *seen = NULL, *samples = NULL;
  int8_t *fits = NULL;
  gboolean failed = TRUE;

  // a mask view replaces the image on the screen, not in the readouts
  float *pixels = output;
  if(masked)
  {
    if(!(pixels = exported = dt_alloc_align_float(4 * npixels))) goto done;
    if(pipe->output_clip)
      dt_dev_pixelpipe_clip_output(pixels, picture, npixels);
    else
      memcpy(pixels, picture, 4 * npixels * sizeof(float));
  }
  if(warn)
  {
    if(!(fits = dt_alloc_aligned(npixels))) goto done;
    // colorout's, for the image output
    DT_OMP_FOR()
    for(size_t k = 0; k < npixels; k++) fits[k] = dt_color_fit_read(picture[4*k+3]);
  }
  if(converts)
  {
    if(measure && !(seen = dt_alloc_align_float(4 * npixels))) goto done;
    if(pick && (pipe->delivery.separation.profile || pipe->resolved_proof.medium)
       && !(samples = dt_alloc_align_float(4 * npixels))) goto done;
    dt_color_reproduction_t *reproduction =
      dt_color_reproduction_new(&pipe->delivery, &pipe->resolved_proof, &pipe->output_encoding,
                                pipe->view_encoding.profile, warn ? pipe->gamut_margin : -1.0f);
    if(!reproduction)
    {
      dt_control_log(_("cannot apply the softproof profile"));
      goto done;
    }
    dt_color_reproduction_run(reproduction, pixels,
                              &(dt_color_readout_t){ .seen = seen, .samples = samples, .fits = fits }, npixels);
    dt_color_reproduction_free(reproduction);
  }
  if(measure)
  {
    const float *const measured = seen ? seen : pixels;
    if(pick) _pixelpipe_pick_samples(dev, pipe, module, dsc, measured, roi, samples);
    // Since histogram is being treated as the second-to-last link
    // in the pixelpipe and has a "process" call, why not treat it
    // as an iop? Granted, other views such as tether may also
    // benefit via a histogram.
    const dt_color_encoding_t *const encoding = &pipe->view_encoding;
    darktable.lib->proxy.histogram.process
      (darktable.lib->proxy.histogram.module, measured, roi->width, roi->height,
       dt_ioppr_add_profile_info_for_content(dev, encoding->type, encoding->filename,
                                             encoding->profile, DT_INTENT_RELATIVE_COLORIMETRIC),
       dt_ioppr_get_scope_profile_info(dev, &pipe->delivery), pipe->delivery.target.peak);
  }
  if(warn)
  {
    // too bright, too dark, too saturated. UI tones, authored as device
    // values of the window
    static const float schemes[][3][4] = {
      { { 0.0f, 0.0f, 0.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f }, { 0.5f, 0.5f, 0.5f, 1.0f } },
      { { 1.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f, 1.0f }, { 0.0f, 1.0f, 1.0f, 1.0f } },
      { { 0.371f, 0.434f, 0.934f, 1.0f }, { 0.512f, 0.934f, 0.371f, 1.0f }, { 0.934f, 0.700f, 0.371f, 1.0f } } };
    float DT_ALIGNED_ARRAY colors[3][4];
    memcpy(colors, schemes[dev->gamut_warning.colorscheme], sizeof(colors));
    dt_ioppr_device_to_view(dev, pipe, colors[0], 3, 1);
    DT_OMP_FOR()
    for(size_t k = 0; k < npixels; k++)
      if(fits[k] != DT_COLOR_FITS) copy_pixel(output + 4*k, colors[-fits[k] - 1]);
  }
  failed = FALSE;

done:
  dt_free_align(exported);
  dt_free_align(seen);
  dt_free_align(samples);
  dt_free_align(fits);
  return failed;
}

// recursive helper for process, returns TRUE in case of unfinished work or error
static gboolean _dev_pixelpipe_process_rec(dt_dev_pixelpipe_t *pipe,
                                           dt_develop_t *dev,
                                           void **output,
                                           void **cl_mem_output,
                                           dt_iop_buffer_dsc_t **out_format,
                                           const dt_iop_roi_t *roi_out,
                                           GList *modules,
                                           GList *pieces,
                                           const int pos)
{
  dt_iop_roi_t roi_in = *roi_out;

  char module_name[256] = { 0 };
  void *input = NULL;
  void *cl_mem_input = NULL;
  *cl_mem_output = NULL;
  dt_iop_module_t *module = NULL;
  dt_dev_pixelpipe_iop_t *piece = NULL;

  const dt_iop_module_t *gui_module = dt_dev_gui_module();
  // if a module is active, check if this module allow a fast pipe run
  if(gui_module
     && gui_module->flags() & IOP_FLAGS_ALLOW_FAST_PIPE
     && dt_pipe_is_basic(pipe)
     && dt_dev_modulegroups_test_activated(darktable.develop))
  {
    pipe->type |= DT_DEV_PIXELPIPE_FAST;
  }
  else
    pipe->type &= ~DT_DEV_PIXELPIPE_FAST;

  // recursively calling myself skipping the modules list
  if(modules)
  {
    module = modules->data;
    piece = pieces->data;
    // skip this module?
    if(_skip_piece_on_tags(piece))
    {
      return _dev_pixelpipe_process_rec(pipe, dev, output, cl_mem_output, out_format,
                                        &roi_in,
                                        g_list_previous(modules),
                                        g_list_previous(pieces), pos - 1);
    }
  }

  if(module)
    g_strlcpy(module_name, module->op, MIN(sizeof(module_name), sizeof(module->op)));

  // also handles the last run with no module provided
  get_output_format(module, pipe, piece, *out_format);
  const size_t bpp = dt_iop_buffer_dsc_to_bpp(*out_format);
  const size_t bufsize = (size_t)bpp * roi_out->width * roi_out->height;

  // 1) if cached buffer is still available, return data
  dt_hash_t hash = dt_dev_pixelpipe_cache_hash(roi_out, pipe, pos);

  // we do not want data from the preview pixelpipe cache
  // for gamma so we can compute the final scope
  const gboolean gamma_preview =
    dt_pipe_is_preview(pipe)
    && module
    && dt_iop_module_is_gamma(module);

  // we also never want any cached data if in masking mode or nocache is active
  // otherwise we check for a valid cacheline
  const gboolean cache_available =
      !gamma_preview
      && dt_pipe_no_mask_display(pipe)
      && !pipe->nocache
      && dt_dev_pixelpipe_cache_available(pipe, hash, bufsize);

  if(cache_available)
  {
    dt_dev_pixelpipe_cache_get(pipe, hash, bufsize,
                               output, out_format, module, TRUE);
    dt_print_pipe(DT_DEBUG_PIPE,
                  "pipe data: cache HIT",
                  pipe, module, DT_DEVICE_NONE, &roi_in, NULL);
    // we're done! as colorpicker/scopes only work on gamma iop
    // input -- which is unavailable via cache -- there's no need to
    // run these
    return FALSE;
  }

  // if history changed, zoomed ... stop pipe processing, reasons will be handled in dt_dev_process_image_job()
  if(_dev_pixelpipe_early_exit(dev, pipe))
    return TRUE;

  /* The modules list is empty now after the list of unskipped modules has been traversed
     and we did not get input from the pipe cache so we need pipe input
  */
  if(!modules)
  {
    // import input array with given scale and roi
    dt_times_t start;
    dt_get_perf_times(&start);

    const gboolean aligned_input = dt_check_aligned(pipe->input);

    // we're looking for the full buffer
    if(roi_out->scale == 1.0f
       && roi_out->x == 0 && roi_out->y == 0
       && pipe->iwidth == roi_out->width
       && pipe->iheight == roi_out->height
       && aligned_input)
    {
      *output = pipe->input;
      dt_print_pipe(DT_DEBUG_PIPE,
                    "pipe data: full",
                    pipe, module, DT_DEVICE_NONE, &roi_in, roi_out);
    }
    else if(dt_dev_pixelpipe_cache_get(pipe, hash, bufsize,
                                       output, out_format, NULL, FALSE))
    {
      if(roi_in.scale == 1.0f)
      {
        /*  fast branch for 1:1 pixel copies. Supports all type of files via bpp.
            We make sure that we
            - don't have negative roi_in shifts
            - don't take data from input if not provided to avoid out of bounds
            - fill all data not available from input by zeros
        */
        const int in_x = MAX(roi_in.x, 0);
        const int in_y = MAX(roi_in.y, 0);
        const gboolean wd_fit = roi_out->width <= (pipe->iwidth - in_x);
        const gboolean ht_fit = roi_out->height <= (pipe->iheight - in_y);

        const size_t cp_width = bpp * MAX(0, MIN(roi_out->width, pipe->iwidth - in_x));
        const size_t o_width = bpp * roi_out->width;

        // provide this for correct log reporting
        dt_iop_roi_t roi = roi_in;
        roi.width = pipe->iwidth;
        roi.height = pipe->iheight;
        dt_print_pipe(DT_DEBUG_PIPE,
                      "pixelpipe data 1:1 copy",
                      pipe, module, DT_DEVICE_NONE, &roi, roi_out, "%s%s%sbpp=%lu",
                      wd_fit ? "" : "expand line, ",
                      ht_fit ? "" : "expand row, ",
                      aligned_input ? "" : "non-aligned input ", bpp);
        DT_OMP_FOR()
        for(int row = 0; row < roi_out->height; row++)
        {
          uint8_t *out = (uint8_t*)*output + bpp * row * roi_out->width;
          if((row + in_y) < pipe->iheight)
          {
            memcpy(out, ((uint8_t*)pipe->input) + bpp * (in_x + (in_y + row) * pipe->iwidth), cp_width);
            if(!wd_fit) // fill up remaining data in this line with zero
              memset(out + cp_width, 0, o_width - cp_width);
          }
          else // we don't have data for this line so fill with zero
            memset(out, 0, o_width);
        }
      }
      else
      {
        roi_in.x /= roi_out->scale;
        roi_in.y /= roi_out->scale;
        roi_in.width = pipe->iwidth;
        roi_in.height = pipe->iheight;
        roi_in.scale = 1.0f;
        const gboolean valid_bpp = (bpp == 4 * sizeof(float));
        const gboolean gamma = dev->image_storage.colorspace != DT_IMAGE_COLORSPACE_NONE;
#ifdef HAVE_OPENCL
        const size_t in_size = bpp * roi_in.width * roi_in.height * (gamma ? 3 : 2);
        const size_t out_size = bpp * roi_out->width * roi_out->height * (gamma ? 2 : 1);
        const gboolean cl_scale_possible = ((in_size + out_size) < dt_opencl_get_device_available(pipe->devid))
                                            && roi_out->width < roi_in.width
                                            && roi_out->height < roi_in.height;
#else
        const gboolean cl_scale_possible = FALSE;
#endif
        dt_print_pipe(DT_DEBUG_PIPE,
                      "pipe data: clip&zoom",
                      pipe, module, pipe->devid, &roi_in, roi_out, "%s%s%s%s",
                      valid_bpp ? "" : "requires 4 floats data ",
                      aligned_input ? "" : "non-aligned input buffer ",
                      cl_scale_possible ? "OpenCL scaling " : "",
                      gamma ? "gamma corrected" : "");

        if(valid_bpp && aligned_input)
        {
#ifdef HAVE_OPENCL
          gboolean done = FALSE;
          if(cl_scale_possible)
          {
            cl_mem clin = dt_opencl_copy_host_to_image(pipe->devid, pipe->input, roi_in.width, roi_in.height, bpp);
            cl_mem clout = dt_opencl_alloc_device(pipe->devid, roi_out->width, roi_out->height, bpp);
            cl_mem cltin = gamma ? dt_opencl_alloc_device(pipe->devid, roi_in.width, roi_in.height, bpp) : clin;
            cl_mem cltout = gamma ? dt_opencl_alloc_device(pipe->devid, roi_out->width, roi_out->height, bpp) : clout;
            if(clin && clout && cltin && cltout)
            {
              cl_int err = CL_SUCCESS;
              if(gamma)
                err = dt_opencl_enqueue_kernel_2d_args(pipe->devid, darktable.opencl->colorspaces->kernel_colorspaces_gamma, roi_in.width, roi_in.height,
                        CLARG(clin), CLARG(cltin), CLARG(roi_in.width), CLARG(roi_in.height), CLARGFLOAT(2.4f));
              if(err == CL_SUCCESS)
                err = dt_iop_clip_and_zoom_cl(pipe->devid, gamma ? cltout : clout, gamma ? cltin : clin, roi_out, &roi_in);

              if(err == CL_SUCCESS && gamma)
                err = dt_opencl_enqueue_kernel_2d_args(pipe->devid, darktable.opencl->colorspaces->kernel_colorspaces_gamma, roi_out->width, roi_out->height,
                    CLARG(cltout), CLARG(clout), CLARG(roi_out->width), CLARG(roi_out->height), CLARGFLOAT(0.41666666666666666667f));

              if(err == CL_SUCCESS)
                err = _copy_image_to_host_err(pipe->devid, *output, clout, roi_out->width, roi_out->height, bpp, "copy back gamma corrected");
              if(err == CL_SUCCESS)
                done = TRUE;
              else
                dt_print(DT_DEBUG_PIPE | DT_DEBUG_OPENCL, "OpenCL pipe data: clip&zoom failed");
            }
            if(clin != cltin) dt_opencl_release_mem_object(cltin);
            if(clout != cltout) dt_opencl_release_mem_object(cltout);
            dt_opencl_release_mem_object(clin);
            dt_opencl_release_mem_object(clout);
          }

          if(!done)
            dt_iop_clip_and_zoom(*output, pipe->input, roi_out, &roi_in, gamma);
#else
         dt_iop_clip_and_zoom(*output, pipe->input, roi_out, &roi_in, gamma);
#endif
        }
        else
        {
          memset(*output, 0, (size_t)roi_out->width * roi_out->height * bpp);
          if(!aligned_input)
          {
            dt_print_pipe(DT_DEBUG_ALWAYS,
                          "fatal input misalignment",
                          pipe, NULL, DT_DEVICE_NONE, &roi_in, roi_out,
                          "non-aligned IN=%p", pipe->input);
            dt_control_log(_("fatal input misalignment, please report on GitHub\n"));
          }
          if(!valid_bpp)
            dt_print_pipe(DT_DEBUG_ALWAYS,
                          "invalid input bpp",
                          pipe, NULL, DT_DEVICE_NONE, &roi_in, roi_out,
                          "bpp=%d", (int)bpp);
        }
      }
    }

    dt_show_times_f(&start, "[dev_pixelpipe]",
                    "initing base buffer [%s]", dt_dev_pixelpipe_type_to_str(pipe->type));

    return FALSE;
  }

  // 3b) still recurse from end of list to first, obtain output array in &input

  // get region of interest which is needed in input
  module->modify_roi_in(module, piece, roi_out, &roi_in);
  if((darktable.unmuted & DT_DEBUG_PIPE) && dt_iop_module_modifies_roi_in(module))
  {
    const gboolean modified = memcmp(roi_out, &roi_in, sizeof(dt_iop_roi_t));
    dt_print_pipe(DT_DEBUG_PIPE,
                  modified ? "modified roi IN" : "identical roi IN",
                  pipe, module, DT_DEVICE_NONE, roi_out, &roi_in, "ID=%i",
                  pipe->image.id);
  }

  // recurse to get actual data of input buffer

  dt_iop_buffer_dsc_t _input_format = { 0 };
  dt_iop_buffer_dsc_t *input_format = &_input_format;

  piece = pieces->data;

  piece->processed_roi_in = roi_in;
  piece->processed_roi_out = *roi_out;

  if(_dev_pixelpipe_process_rec(pipe, dev, &input, &cl_mem_input, &input_format, &roi_in,
                                g_list_previous(modules),
                                g_list_previous(pieces), pos - 1))
    return TRUE;

  /*  finally we don't recurse any longer but process modules in correct iop_order.

      Before actually processing a module we can use a simplified test for a
      shutdown request ensuring input cl_mem is released.
  */
  if(_pipe_has_shutdown(pipe))
  {
    dt_print_pipe(DT_DEBUG_PIPE, "pipe has shutdown",
      pipe, module, pipe->devid, &roi_in, roi_out, "%s",
      dt_dev_pixelpipe_shutdown_to_str(dt_atomic_get_int(&pipe->shutdown)));
#ifdef HAVE_OPENCL
      dt_opencl_release_mem_object(cl_mem_input);
      cl_mem_input = NULL;
#endif
    return TRUE;
  }

  const size_t in_bpp = dt_iop_buffer_dsc_to_bpp(input_format);
  piece->dsc_out = piece->dsc_in = *input_format;
  module->output_format(module, pipe, piece, &piece->dsc_out);

  **out_format = pipe->dsc = piece->dsc_out;
  const size_t out_bpp = dt_iop_buffer_dsc_to_bpp(*out_format);

  const gboolean important_out = dt_pipe_is_screen(pipe) && (module->flags() & IOP_FLAGS_WRITE_PIPECACHE);
  /* special case: user requests to see channel data in the parametric
      mask of a module or the blending mask - only in full pipe.
      In that case we skip all modules manipulating pixel content and only
      process image distorting modules.
      Finally "gamma" is responsible for displaying channel/mask data accordingly.
    Note: As pipe->mask_display is intentionally not included in the piece hash
      ensuring pixelpipe cacheline integrity, gamma is responsible to invalidate
      it's input data.
    FIXME: cpu bound bypassing is costly, just pointer handling?
  */
  const gboolean visualize_mask = dt_pipe_is_full(pipe)
                                && dt_pipe_mask_display(pipe)
                                && !(module->operation_tags() & IOP_TAG_DISTORT)
                                && (in_bpp == out_bpp)
                                && !dt_iop_module_is_gamma(module)
                                && !memcmp(&roi_in, roi_out, sizeof(struct dt_iop_roi_t));

  // reserve new cache line for output
  dt_dev_pixelpipe_cache_get(pipe, hash, bufsize,
                             output, out_format, module, important_out && !visualize_mask);

  dt_times_t start;
  dt_get_perf_times(&start);

  dt_pixelpipe_flow_t pixelpipe_flow =
    (PIXELPIPE_FLOW_NONE | PIXELPIPE_FLOW_HISTOGRAM_NONE);

  if(visualize_mask)
  {
    dt_print_pipe(DT_DEBUG_PIPE,
                    "pipe bypass", pipe, module, DT_DEVICE_NONE, &roi_in, roi_out);
    // since we're not actually running the module, the output format
    // is the same as the input format
    **out_format = pipe->dsc = piece->dsc_out = piece->dsc_in;

#ifdef HAVE_OPENCL
    if(_opencl_pipe_isok(pipe) && (cl_mem_input != NULL))
      *cl_mem_output = cl_mem_input;
    else
#endif

    dt_iop_image_copy_by_size(*output, input,
                              roi_out->width, roi_out->height, bpp / sizeof(float));

    return FALSE;
  }


  /* get tiling requirement of module */
  dt_develop_tiling_t tiling = { 0 };
  // set sentinel value to detect whether callback set sizes
  tiling.factor_cl = tiling.maxbuf_cl = -1.0f;
  module->tiling_callback(module, piece, &roi_in, roi_out, &tiling);
  // default to CPU size if callback didn't set GPU
  if(tiling.factor_cl < 0.0f) tiling.factor_cl = tiling.factor;
  if(tiling.maxbuf_cl < 0.0f) tiling.maxbuf_cl = tiling.maxbuf;

  /* does this module involve blending? */
  if(piece->blendop_data
     && ((dt_develop_blend_params_t *)piece->blendop_data)->mask_mode != DEVELOP_MASK_DISABLED)
  {
    /* get specific memory requirement for blending */
    dt_develop_tiling_t tiling_blendop = { 0 };
    tiling_callback_blendop(module, piece, &roi_in, roi_out, &tiling_blendop);

    /* aggregate in structure tiling */
    tiling.factor = MAX(tiling.factor, tiling_blendop.factor);
    tiling.factor_cl = MAX(tiling.factor_cl, tiling_blendop.factor_cl);
    tiling.maxbuf = MAX(tiling.maxbuf, tiling_blendop.maxbuf);
    tiling.maxbuf_cl = MAX(tiling.maxbuf_cl, tiling_blendop.maxbuf_cl);
    tiling.overhead = MAX(tiling.overhead, tiling_blendop.overhead);
    tiling.overlap = MAX(tiling.overlap, tiling_blendop.overlap);
  }

  /* remark: we do not do tiling for blendop step, neither in opencl
     nor on cpu. if overall tiling requirements (maximum of module and
     blendop) require tiling for opencl path, then following blend
     step is anyhow done on cpu. we assume that blending itself will
     never require tiling in cpu path, because memory requirements
     will still be low enough. */

  assert(tiling.factor > 0.0f);
  assert(tiling.factor_cl > 0.0f);

  piece->module->position = pos;

  /* For a good UI responsiveness we try to keep "important" data with a higher
      priority in the pixelpipe cache.
      For CPU bound module processing we simply call dt_dev_pixelpipe_important_cacheline()
      for the cacheline.
      As the gpu memory is more limited we currently use host memory for the iop cache
      too but have to make sure cl_mem bound data are backcopied to host. As this is an
      expensive operation we only do that if of importance for a resonsive UI:
      a) for the currently focused module, as that is most likely to change again
      b) if there is a hint for changed parameters in history via the flag
      c) modules having the IOP_FLAGS_WRITE_PIPECACHE_IN

  */
  const gboolean has_focus = module == dt_dev_gui_module() && module->enabled;
  const gboolean last_history = darktable.develop->history_last_module == module;
  const gboolean iop_wanting = module->flags() & IOP_FLAGS_WRITE_PIPECACHE_IN;
  const gboolean important_input =
          dt_pipe_no_mask_display(pipe)
            && dt_pipe_is_screen(pipe)
            && !dt_pipe_is_fast(pipe)
            && dev->gui_attached
            && (has_focus || last_history || iop_wanting);

#ifdef HAVE_OPENCL

  // Fetch RGB working profile
  // if input is RAW, we can't color convert because RAW is not in a color space
  // so we send NULL to by-pass
  const dt_iop_order_iccprofile_info_t *const work_profile =
    (input_format->cst != IOP_CS_RAW)
    ? dt_ioppr_get_pipe_work_profile_info(pipe)
    : NULL;
  const dt_opencl_t *cl = darktable.opencl;

  /* do we have opencl at all? did user tell us to use it? did we get a resource? */
  if(_opencl_pipe_isok(pipe))
  {
    gboolean success_opencl = TRUE;
    dt_iop_colorspace_type_t input_cst_cl = input_format->cst;

    /* if input is on gpu memory only, remember this fact to later take appropriate action */
    gboolean valid_input_on_gpu_only = (cl_mem_input != NULL);

    /* general remark: in case of opencl errors within modules or
       out-of-memory on GPU, we transparently fall back to the
       respective cpu module and continue in pixelpipe. If we
       encounter errors we set pipe->opencl_error=TRUE, return this
       function with value 1, and leave appropriate action to the
       calling function, which normally would restart pixelpipe
       without opencl.  Late errors are sometimes detected when trying
       to get back data from device into host memory and are treated
       in the same manner. */

    /* test for a possible opencl path after checking some module
       specific pre-requisites */
    gboolean possible_cl =
        module->process_cl
        && piece->process_cl_ready
        && !(dt_pipe_is_preview(pipe) && (module->flags() & IOP_FLAGS_PREVIEW_NON_OPENCL))
        && !_avoid_cl_module(piece)
        // only _pixelpipe_process_on_CPU() keeps them
        && !_carries_marks(piece, &roi_in, roi_out);

    const gboolean out_fits = roi_out->width <= cl->dev[pipe->devid].max_image_width
                           && roi_out->height <= cl->dev[pipe->devid].max_image_height
                           && out_bpp * roi_out->width * roi_out->height <= cl->dev[pipe->devid].used_available;
    const gboolean in_fits = roi_in.width <= cl->dev[pipe->devid].max_image_width
                           && roi_in.height <= cl->dev[pipe->devid].max_image_height
                           && in_bpp * roi_in.width * roi_in.height <= cl->dev[pipe->devid].used_available;

    /** OpenCL can't work if any of the out- or input cl_images doesn't fit.
        This early check avoids late kernel processing errors due to impossible allocation
        of cl_mem buffers/images.
        Note: OpenCL does "lazy" allocation if not used with migrate option so a check for != NULL
        while allocating is not safe.
    */
    possible_cl = possible_cl && in_fits && out_fits;

    /* At 100% zoom and above demosaicscale only cuts the visible window out of the
       full demosaiced image. If that image comes from the host cache, the device
       path would upload all of it for a crop, which costs far more than cropping
       on the host and uploading the small result for the next module. */
    if(possible_cl
       && cl_mem_input == NULL
       && roi_out->scale >= 1.0f
       && dt_iop_module_is(module, "demosaicscale"))
      possible_cl = FALSE;

    /* A colorspace conversion of the input is done before the module runs into a second
       image that replaces the original.
       So one extra full-size buffer is live while it happens.
       Reserve it in the untiled decision only: if the module has to tile, the conversion
       is done on the host instead and no device buffer is needed.
    */
    const gboolean converting_cl = input_cst_cl != module->input_colorspace(module, pipe, piece);

    // respect extra live image when checking for OpenCL tiled fitting
    const float untiled_factor_cl = tiling.factor_cl + (converting_cl ? 1.0f : 0.0f);

    const dt_opencl_tilemode_t fitter =
      dt_opencl_image_fits_device(pipe->devid, roi_in.width, roi_in.height,
                                 in_bpp, bpp, untiled_factor_cl, tiling.factor, tiling.overhead, tiling.overlap);
    const gboolean may_tile = _piece_may_tile(piece);
    const gboolean no_tiling = fitter == DT_OPENCL_NO_TILING;

    /** The possible_cl flag is keeping track if this module can be processed on the
        OpenCL device or if a fallback to CPU is necessary.
        'fitter' tested if all can be done on the device.
        If we can't do it without tiling we must do a fallback to CPU and hope it
        works there.
    */
    if(!no_tiling && !may_tile)
    {
      dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_OPENCL,
        "No CL tiling", pipe, module, pipe->devid, &roi_in, roi_out, "%sfitting, may %stile",
        no_tiling ? "" : "NOT ",
        may_tile ? "" : "NOT ");
      possible_cl = FALSE;
    }

    if(fitter == DT_OPENCL_FALLBACK)
    {
      dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_OPENCL,
        "No CL tiling", pipe, module, pipe->devid, &roi_in, roi_out, "overtiling detected");
      possible_cl = FALSE;
    }

    const gboolean fast_tiling = fitter == DT_OPENCL_FAST_TILING
        && !memcmp(&roi_in, roi_out, sizeof(roi_in))
        && !(module->flags() & (IOP_FLAGS_WRITE_RASTER | IOP_FLAGS_WRITE_DETAILS | IOP_FLAGS_TILING_FULL_ROI))
        && may_tile; // fast tiling is not allowed if the piece doesn't support tiling
    const gboolean fits_on_device = no_tiling || fast_tiling;

    if(possible_cl && !fits_on_device && !may_tile)
    {
      dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_OPENCL,
        "No CL fast tiling", pipe, module, pipe->devid, &roi_in, roi_out);
      possible_cl = FALSE;
    }

    /** possible_cl is TRUE either for direct or tiled OpenCL processing as the fitter result
        can be one of the tile modes DT_OPENCL_FAST_TILING or DT_OPENCL_TILING.
        FIXME: check for OpenCL overtiling via
          - CPU vs OpenCL payload?
          - OpenCL tile ratio?
        and do an early fallback to CPU processing via possible_cl = FALSE ?
    */
    if(possible_cl)
    {
      dt_develop_blend_params_t *const bd = piece->blendop_data;
      if(bd)
      {
        if(bd->blend_cst == DEVELOP_BLEND_CS_RGB_SCENE
          && bd->mask_mode & DEVELOP_MASK_ENABLED)
        {
          const dt_iop_order_iccprofile_info_t *profile = dt_ioppr_get_pipe_current_profile_info(module, pipe);
          if(profile && !dt_is_valid_colormatrix(profile->matrix_in[0][0]))
            possible_cl = FALSE;
        }
      }
    }

    if(*cl_mem_output) // release stale cl_mem image as soon as possible for less mem pressure
    {
      dt_opencl_release_mem_object(*cl_mem_output);
      *cl_mem_output = NULL;
    }

    if(possible_cl && cl_mem_input == NULL && fits_on_device)
    {
      cl_mem_input = dt_opencl_copy_host_to_image(pipe->devid, input, roi_in.width, roi_in.height, in_bpp);
      if(cl_mem_input == NULL)
      {
        // This should not happen at all as fitting test was ok
        dt_print(DT_DEBUG_OPENCL | DT_DEBUG_PIPE, "requested host to device %d failed", pipe->devid);
        possible_cl = FALSE;
      }
    }

    if(possible_cl)
    {
      const dt_iop_colorspace_type_t cst_from = input_cst_cl;
      const dt_iop_colorspace_type_t cst_to = module->input_colorspace(module, pipe, piece);
      const dt_iop_colorspace_type_t cst_out = module->output_colorspace(module, pipe, piece);
      const gboolean convert = cst_from != cst_to;
      dt_iop_colorspace_type_t cst_tmp = cst_from;  // keep track on converted colorspace

      const gboolean want_bcache = _piece_fast_blend(piece);
      const dt_hash_t phash = want_bcache ? _bcache_hash(piece, roi_out, pos) : DT_INVALID_HASH;
      const gboolean bcaching = want_bcache && pipe->bcache_data && phash == pipe->bcache_hash && phash != DT_INVALID_HASH;

      /* if we are valid_input_on_gpu_only we want to copy back to host and update input_format->cst
          - if input is marked as important
          - if we later have to tile as cl_mem_input won't be used.
      */
      if((important_input || !fits_on_device) && valid_input_on_gpu_only)
      {
        if(_copy_image_to_host_err(pipe->devid, input, cl_mem_input, roi_in.width, roi_in.height, in_bpp, "input cacheline")
            == CL_SUCCESS)
        {
          input_format->cst = input_cst_cl;
          valid_input_on_gpu_only = FALSE;
          if(!fits_on_device) // we have to opencl tile so won't need it
          {
            dt_opencl_release_mem_object(cl_mem_input);
            cl_mem_input = NULL;
          }
        }
        else
        {
          if(!fits_on_device)
          {
            /*  we couldn't copy to host - very likely a severe driver/cl_device problem -
                so we can't do host bound tiling later on and will leave this for
                final caretaking code to disable opencl for severe problems
            */
            success_opencl = FALSE;
          }
          dt_dev_pixelpipe_invalidate_cacheline(pipe, input, "backcopy to host failed");
        }
      }

      // make sure colorspace transforms happen on a temporary buffer
      float *tmp = convert && cl_mem_input == NULL && dt_pipe_is_screen(pipe)
                  ? dt_iop_image_alloc(roi_in.width, roi_in.height, piece->colors)
                  : input;
      if(tmp == NULL) tmp = input;

      if(convert)
      {
        dt_print_pipe(DT_DEBUG_PIPE, "transform colorspace", pipe, module, pipe->devid, &roi_in, NULL, "%s. %s -> %s `%s'",
                          cl_mem_input ? "cl_mem" : "host",
                          dt_iop_colorspace_to_name(cst_from),
                          dt_iop_colorspace_to_name(cst_to),
                          work_profile ? dt_colorspaces_get_name(work_profile->type, work_profile->filename) : "no work profile");

        if(cl_mem_input)
        {
          /* The conversion hands back a different buffer holding the converted contents,
             so the original is released for us and cl_mem_input has to follow it. On
             failure it is left pointing at the untouched original. */
          cl_mem converted = cl_mem_input;
          success_opencl = dt_ioppr_transform_image_colorspace_replace_cl(module, pipe->devid,
                                                                &converted, roi_in.width, roi_in.height,
                                                                cst_from, cst_to, &cst_tmp, work_profile);
          cl_mem_input = converted;
        }
        else // data for tiling have already been written to host so we transform but have to invalidate
        {
          dt_ioppr_transform_image_colorspace(module, input, tmp, roi_in.width, roi_in.height,
                                              cst_from, cst_to, &cst_tmp, work_profile);
          if(input == tmp)
          {
            /* input now holds the converted data; a CPU fallback must not
               convert it a second time */
            input_format->cst = cst_tmp;
            dt_dev_pixelpipe_invalidate_cacheline(pipe, input, "**inspace** transform colorspace after copy to host");
          }
        }
      }

      dt_print_pipe(DT_DEBUG_PIPE,
          bcaching ? "from blend cache" : no_tiling ? "process" : fast_tiling ? "process fast tiled" : "process tiled",
                        pipe, module, pipe->devid, &roi_in, roi_out, "%s%s%s %zuMB avail=%zuMB",
                        dt_iop_colorspace_to_name(cst_to),
                        cst_to != cst_out ? " -> " : "",
                        cst_to != cst_out ? dt_iop_colorspace_to_name(cst_out) : "",
                        (size_t)(sizeof(float) * 4 * roi_in.width * roi_in.height * tiling.factor_cl + tiling.overhead) / DT_MEGA,
                        (size_t)dt_opencl_get_device_available(pipe->devid) / DT_MEGA);

      if(fits_on_device)
      {
        // histogram collection for module
        if(success_opencl
           && (dev->gui_attached
               || !(piece->request_histogram & DT_REQUEST_ONLY_IN_GUI))
           && (piece->request_histogram & DT_REQUEST_ON))
        {
          const size_t outbufsize = bpp * roi_out->width * roi_out->height;

          _histogram_collect_cl(pipe->devid, piece, cl_mem_input,
                                &roi_in, &piece->histogram,
                                piece->histogram_max, *output, outbufsize);
          pixelpipe_flow |= (PIXELPIPE_FLOW_HISTOGRAM_ON_GPU);
          pixelpipe_flow &= ~(PIXELPIPE_FLOW_HISTOGRAM_NONE
                              | PIXELPIPE_FLOW_HISTOGRAM_ON_CPU);

          if(piece->histogram
             && (module->request_histogram & DT_REQUEST_ON)
             && dt_pipe_is_preview(pipe))
          {
            const size_t buf_size =
              sizeof(uint32_t) * 4 * piece->histogram_stats.bins_count;
            module->histogram = realloc(module->histogram, buf_size);
            memcpy(module->histogram, piece->histogram, buf_size);
            module->histogram_stats = piece->histogram_stats;
            memcpy(module->histogram_max, piece->histogram_max,
                   sizeof(piece->histogram_max));

            if(module->widget) dt_control_queue_redraw_widget(module->widget);
          }
        }

        dt_dev_prepare_piece_cfa(piece, &roi_in);

        /* now call process_cl of module; module should emit
           meaningful messages in case of error */
        if(success_opencl)
        {
          if(_is_debug_pipe(pipe) && no_tiling)
          {
            if(darktable.bench_module && dt_str_commasubstring(darktable.bench_module, module->op))
              _opencl_benchmark(pipe, module, piece, cl_mem_input, roi_out, &roi_in, bpp);

            if(darktable.dump_pfm_pipe && dt_str_commasubstring(darktable.dump_pfm_pipe, module->op))
              dt_opencl_dump_pipe_pfm(module->op, pipe->devid, cl_mem_input, TRUE, dt_dev_pixelpipe_type_to_str(pipe->type));
          }

          cl_int err = CL_SUCCESS;

          // keep track of status before processing OpenCL code as it might have to be reverted
          // if we process also on CPU for debugging
          const dt_iop_buffer_dsc_t was_dsc = pipe->dsc;
          if(bcaching)
          {
            *cl_mem_output = dt_opencl_copy_host_to_image(pipe->devid, pipe->bcache_data, roi_out->width, roi_out->height, out_bpp);
            if(*cl_mem_output == NULL)
            {
              // for some reason reading from bcache failed so let's clear/invalidate it now and leave the error condition
              dt_free_align(pipe->bcache_data);
              pipe->bcache_data = NULL;
              pipe->bcache_size = 0;
              pipe->bcache_hash = DT_INVALID_HASH;
              err = CL_MEM_OBJECT_ALLOCATION_FAILURE;
            }
          }
          else
          {
            *cl_mem_output = dt_opencl_alloc_device(pipe->devid, roi_out->width, roi_out->height, bpp);
            if(*cl_mem_output && no_tiling)
              err = module->process_cl(module, piece, cl_mem_input, *cl_mem_output, &roi_in, roi_out);
            else if(*cl_mem_output && fast_tiling)
              err = process_tiling_cl_fast(piece, cl_mem_input, *cl_mem_output, &roi_in, in_bpp, bpp, &tiling);
            else
              err = CL_MEM_OBJECT_ALLOCATION_FAILURE;

            if(want_bcache && (err == CL_SUCCESS))
            {
              // processing was good
              if(dt_pipe_no_mask_display(pipe))
              {
                float *cache = _get_fast_blendcache(out_bpp * roi_out->width * roi_out->height / sizeof(float), phash, pipe);
                if(cache)
                {
                  err = _copy_image_to_host_err(pipe->devid, cache, *cl_mem_output, roi_out->width, roi_out->height, out_bpp, "fast blendcache");
                  if(err != CL_SUCCESS)
                  {
                    // for some reason writing to bcache failed so let's clear/invalidate it now and leave the error condition
                    dt_free_align(cache);
                    pipe->bcache_data = NULL;
                    pipe->bcache_size = 0;
                    pipe->bcache_hash = DT_INVALID_HASH;
                  }
                }
              }
              else
                pipe->bcache_hash = DT_INVALID_HASH;
            }
          }

          success_opencl = (err == CL_SUCCESS);

          if(!success_opencl)
            dt_print_pipe(DT_DEBUG_OPENCL,
                          "Error: process",
                          pipe, module, pipe->devid, &roi_in, roi_out,
                          "device=%i (%s), %s",
                          pipe->devid, darktable.opencl->dev[pipe->devid].cname,
                          cl_errstr(err));
          else if(_is_debug_pipe(pipe)
              && !((module->flags() & IOP_FLAGS_HIDDEN) && (darktable.unmuted & DT_DEBUG_VERBOSE) == 0)
              && piece->pipe->mask_display == DT_DEV_PIXELPIPE_DISPLAY_NONE)
          {
            if(darktable.dump_pfm_pipe)
              dt_opencl_dump_pipe_pfm(module->op, pipe->devid, *cl_mem_output,
                                    FALSE, dt_dev_pixelpipe_type_to_str(pipe->type));

            if(darktable.dump_diff_pipe || darktable.cldiff_stats)
            {
              const gboolean visualize = darktable.cldiff_stats
                                    && dt_pipe_is_full(pipe)
                                    && dt_iop_has_focus(module);
              float *clout = _opencl_dump_diff_pipe_pfm(pipe, module, piece, &was_dsc, cl_mem_input, *cl_mem_output, roi_out, &roi_in, cst_out, visualize);
              if(visualize)
              {
                cl_mem dev_clout = *cl_mem_output;
                dt_opencl_write_host_to_image(pipe->devid, clout, dev_clout, roi_out->width, roi_out->height, dt_opencl_get_image_element_size(dev_clout));
                dt_dev_pixelpipe_invalidate_cacheline(pipe, *output, NULL);
                piece->pipe->mask_display = DT_DEV_PIXELPIPE_DISPLAY_PASSTHRU;
              }
              dt_free_align(clout);
            }
          }

          pixelpipe_flow |= (PIXELPIPE_FLOW_PROCESSED_ON_GPU);
          pixelpipe_flow &= ~(PIXELPIPE_FLOW_PROCESSED_ON_CPU
                              | PIXELPIPE_FLOW_PROCESSED_WITH_TILING);

          // and save the output colorspace
          pipe->dsc.cst = module->output_colorspace(module, pipe, piece);
        }

        const dt_dev_pixelpipe_stopper_t cl_stopper = _module_pipe_stop(pipe, module, *output);
        if(cl_stopper != DT_DEV_PIXELPIPE_STOP_NO)
        {
          /*  In case of a DT_DEV_PIXELPIPE_STOP_DATA or DT_DEV_PIXELPIPE_STOP_PIECE shutdown
              we try to make input cacheline valid for next pipe run.
          */
          if(valid_input_on_gpu_only
              && (cl_stopper == DT_DEV_PIXELPIPE_STOP_DATA || cl_stopper == DT_DEV_PIXELPIPE_STOP_PIECE)
              && !convert
              && _copy_image_to_host_err(pipe->devid, input, cl_mem_input, roi_in.width, roi_in.height, in_bpp, "input cacheline")
                    == CL_SUCCESS)
          {
            input_format->cst = input_cst_cl;
            valid_input_on_gpu_only = FALSE;
          }

          if(valid_input_on_gpu_only)
             dt_dev_pixelpipe_invalidate_cacheline(pipe, input, "shutdown for GPU only");

          dt_opencl_release_mem_object(*cl_mem_output);
          *cl_mem_output = NULL;
          dt_opencl_release_mem_object(cl_mem_input);
          cl_mem_input = NULL;
          return TRUE;
        }

        const dt_iop_colorspace_type_t blend_cst = dt_develop_blend_colorspace(piece, pipe->dsc.cst);
        const gboolean blend_picking = _request_color_pick(pipe, dev, module)
                                    && _transform_for_blend(module, piece)
                                    && blend_cst != cst_tmp;
        const size_t outbufsize = bpp * roi_out->width * roi_out->height;

        // color picking for module
        if(success_opencl
           && !blend_picking
           && _request_color_pick(pipe, dev, module))
        {
          // we abuse the empty output buffer on host for intermediate storage of data in
          // pixelpipe_picker_cl()
          _pixelpipe_picker_cl(pipe->devid, module, piece, &piece->dsc_in,
                               cl_mem_input, &roi_in,
                               module->picked_color, module->picked_color_min,
                               module->picked_color_max,
                               *output, outbufsize, cst_tmp,
                               PIXELPIPE_PICKER_INPUT);
          _pixelpipe_picker_cl(pipe->devid, module, piece, &pipe->dsc,
                               *cl_mem_output, roi_out,
                               module->picked_output_color,
                               module->picked_output_color_min,
                               module->picked_output_color_max,
                               *output, outbufsize, pipe->dsc.cst,
                               PIXELPIPE_PICKER_OUTPUT);
          DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_CONTROL_PICKERDATA_READY, module, pipe);
        }

        // blend needs input/output images with default colorspace
        if(success_opencl
           && _transform_for_blend(module, piece))
        {

          cl_mem blend_in = cl_mem_input;
          cl_mem blend_out = *cl_mem_output;

          success_opencl = dt_ioppr_transform_image_colorspace_replace_cl(module, pipe->devid,
                                                                  &blend_in,
                                                                  roi_in.width, roi_in.height,
                                                                  cst_tmp, blend_cst, &cst_tmp,
                                                                  work_profile);

          success_opencl &= dt_ioppr_transform_image_colorspace_replace_cl(module, pipe->devid,
                                                                   &blend_out,
                                                                   roi_out->width, roi_out->height,
                                                                   pipe->dsc.cst, blend_cst, &pipe->dsc.cst,
                                                                   work_profile);

          /* Each conversion that succeeded replaced its buffer; the ones that did not
             left theirs alone. Either way these now hold the buffers to carry on with. */
          cl_mem_input = blend_in;
          *cl_mem_output = blend_out;
          if(success_opencl && blend_picking)
          {
            _pixelpipe_picker_cl(pipe->devid, module, piece, &piece->dsc_in,
                               cl_mem_input, &roi_in,
                               module->picked_color, module->picked_color_min,
                               module->picked_color_max,
                               *output, outbufsize, blend_cst,
                               PIXELPIPE_PICKER_INPUT);
            _pixelpipe_picker_cl(pipe->devid, module, piece, &pipe->dsc,
                               *cl_mem_output, roi_out,
                               module->picked_output_color,
                               module->picked_output_color_min,
                               module->picked_output_color_max,
                               *output, outbufsize, blend_cst,
                               PIXELPIPE_PICKER_OUTPUT);
            DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_CONTROL_PICKERDATA_READY, module, pipe);
          }
        }

        /* process blending */
        if(success_opencl && _piece_wants_blending(piece))
        {
          success_opencl = dt_develop_blend_process_cl(module, piece, cl_mem_input,
                                                       *cl_mem_output, &roi_in, roi_out);
          pixelpipe_flow |= PIXELPIPE_FLOW_BLENDED_ON_GPU;
          pixelpipe_flow &= ~PIXELPIPE_FLOW_BLENDED_ON_CPU;
        }

        /* synchronization point for opencl pipe */
        if(success_opencl)
          success_opencl = dt_opencl_finish_sync_pipe(pipe->devid, pipe->type);
      }
      else if(piece->process_tiling_ready && success_opencl)
      {
        /* Image is too big for direct opencl processing -> try to process image via tiling.
           Original cl_mem data has already been written to host cacheline.
           If an input colorspace transform was required, the transformed data are in tmp
           buffer and colorspace is cst_tst.
        */
        dt_opencl_release_mem_object(cl_mem_input);
        cl_mem_input = NULL;

        // histogram collection for module
        if(success_opencl)
        {
          _collect_histogram_on_CPU(pipe, dev, tmp, &roi_in, module, piece, &pixelpipe_flow);
        }

        /* now call process_tiling_cl of module; module should emit
           meaningful messages in case of error */
        if(success_opencl)
        {
          cl_int err = CL_SUCCESS;

          const size_t nfloats = out_bpp * roi_out->width * roi_out->height / sizeof(float);
          const dt_iop_buffer_dsc_t was_dsc = pipe->dsc;
          if(bcaching)
          {
            dt_iop_image_copy(*output, pipe->bcache_data, nfloats);
          }
          else
          {
            err = module->process_tiling_cl(module, piece, tmp,
                                            *output, &roi_in, roi_out, in_bpp);
            if(want_bcache && (err == CL_SUCCESS))
            {
              if(dt_pipe_no_mask_display(pipe))
              {
                float *cache = _get_fast_blendcache(nfloats, phash, pipe);
                if(cache) dt_iop_image_copy(cache, *output, nfloats);
              }
              else
                pipe->bcache_hash = DT_INVALID_HASH;
            }
          }
          success_opencl = (err == CL_SUCCESS);

          if(!success_opencl)
            dt_print_pipe(DT_DEBUG_OPENCL,
                          "Error: process_tiling",
                          pipe, module, pipe->devid, &roi_in, roi_out,
                          "device=%i (%s), %s",
                          pipe->devid, darktable.opencl->dev[pipe->devid].cname,
                          cl_errstr(err));
          else if((darktable.dump_diff_pipe || darktable.cldiff_stats)
              && _is_debug_pipe(pipe)
              && !((module->flags() & IOP_FLAGS_HIDDEN) && (darktable.unmuted & DT_DEBUG_VERBOSE) == 0)
              && piece->pipe->mask_display == DT_DEV_PIXELPIPE_DISPLAY_NONE)
          {
            // the tiles leave input and output on the host, so the CPU code
            // can be compared on the whole image
            const gboolean visualize = darktable.cldiff_stats
                                  && dt_pipe_is_full(pipe)
                                  && dt_iop_has_focus(module);
            gboolean do_diffstat, do_dumpfile;
            float *clout = _want_diff_against_cpu(module, in_bpp, out_bpp / sizeof(float), &do_diffstat, &do_dumpfile)
                           ? dt_alloc_align_float(nfloats) : NULL;
            if(clout)
            {
              dt_iop_image_copy(clout, *output, nfloats);
              _diff_against_cpu(pipe, module, piece, &was_dsc, tmp, clout, roi_out, &roi_in,
                                in_bpp, out_bpp / sizeof(float), cst_out, visualize);
              if(visualize)
              {
                dt_iop_image_copy(*output, clout, nfloats);
                dt_dev_pixelpipe_invalidate_cacheline(pipe, *output, NULL);
                piece->pipe->mask_display = DT_DEV_PIXELPIPE_DISPLAY_PASSTHRU;
              }
              dt_free_align(clout);
            }
          }

          pixelpipe_flow |= (PIXELPIPE_FLOW_PROCESSED_ON_GPU
                             | PIXELPIPE_FLOW_PROCESSED_WITH_TILING);
          pixelpipe_flow &= ~(PIXELPIPE_FLOW_PROCESSED_ON_CPU);

          // and save the output colorspace
          pipe->dsc.cst = module->output_colorspace(module, pipe, piece);
        }

        if(_module_pipe_stop(pipe, module, *output) != DT_DEV_PIXELPIPE_STOP_NO)
        {
          if(input != tmp)
          {
            dt_free_align(tmp);
            tmp = NULL;
          }
          return TRUE;
        }

        dt_iop_colorspace_type_t blend_cst = dt_develop_blend_colorspace(piece, pipe->dsc.cst);
        const gboolean blend_picking = _request_color_pick(pipe, dev, module)
                                    && _transform_for_blend(module, piece)
                                    && blend_cst != cst_to;
        // color picking for module
        if(success_opencl && !blend_picking && _request_color_pick(pipe, dev, module))
        {
          _pixelpipe_picker(module, piece, &piece->dsc_in, tmp,
                            &roi_in, module->picked_color,
                            module->picked_color_min,
                            module->picked_color_max,
                            cst_tmp,
                            PIXELPIPE_PICKER_INPUT);
          _pixelpipe_picker(module, piece, &pipe->dsc, (float *)(*output),
                            roi_out, module->picked_output_color,
                            module->picked_output_color_min,
                            module->picked_output_color_max,
                            pipe->dsc.cst,
                            PIXELPIPE_PICKER_OUTPUT);
          DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_CONTROL_PICKERDATA_READY, module, pipe);
        }

        // blend needs input/output images with default colorspace
        if(success_opencl && _transform_for_blend(module, piece))
        {
          if(cst_tmp != blend_cst)
          {
            tmp = _blend_transform_buffer(pipe, module, tmp, input, &roi_in, piece->colors);
            dt_ioppr_transform_image_colorspace(module, tmp, tmp,
                                              roi_in.width, roi_in.height,
                                              cst_tmp, blend_cst, &cst_tmp,
                                              work_profile);
            if(tmp == input)
              dt_dev_pixelpipe_invalidate_cacheline(pipe, input, "inplace colorspace transform for blend");
          }

          dt_ioppr_transform_image_colorspace(module, *output, *output,
                                              roi_out->width, roi_out->height,
                                              pipe->dsc.cst, blend_cst, &pipe->dsc.cst,
                                              work_profile);
          if(blend_picking)
          {
            _pixelpipe_picker(module, piece, &piece->dsc_in, tmp,
                              &roi_in, module->picked_color,
                              module->picked_color_min,
                              module->picked_color_max,
                              blend_cst,
                              PIXELPIPE_PICKER_INPUT);
            _pixelpipe_picker(module, piece, &pipe->dsc, (float *)(*output),
                              roi_out, module->picked_output_color,
                              module->picked_output_color_min,
                              module->picked_output_color_max,
                              blend_cst,
                              PIXELPIPE_PICKER_OUTPUT);
            DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_CONTROL_PICKERDATA_READY, module, pipe);
          }
        }

        /* do process blending on cpu (this is anyhow fast enough) */
        if(success_opencl && _piece_wants_blending(piece))
        {
          dt_develop_blend_process(module, piece, tmp, *output, &roi_in, roi_out);
          pixelpipe_flow |= PIXELPIPE_FLOW_BLENDED_ON_CPU;
          pixelpipe_flow &= ~PIXELPIPE_FLOW_BLENDED_ON_GPU;
        }
        if(tmp != input)
        {
          dt_free_align(tmp);
          tmp = NULL;
        }

        /* synchronization point for opencl pipe */
        if(success_opencl)
          success_opencl = dt_opencl_finish_sync_pipe(pipe->devid, pipe->type);
      }
      else
      {
        /* image is too big for direct opencl and tiling is not
         * allowed -> no opencl processing for this module */
        success_opencl = FALSE;
      }

      /* finally check if we were successful processing this module either in tiled mode or not */
      if(success_opencl)
      {
        /* Nice, everything went fine, we can now release cl_mem_input.
           For opencl tiling this has been done before but dt_release is safe.
        */
        dt_opencl_release_mem_object(cl_mem_input);
        cl_mem_input = NULL;
        // we speculate on the next module to possibly copy back
        // cl_mem_output to output, so we're not just yet invalidating
        // the (empty) output cache line.
      }
      else
      {
        /* Bad luck, opencl failed. Let's clean up and fall back to cpu process module */
        dt_print_pipe(DT_DEBUG_OPENCL | DT_DEBUG_PIPE,
           "process failure", pipe, module, pipe->devid, &roi_in, roi_out, "%s",
                "couldn't run module on GPU, falling back to CPU");

        /* we might need to free unused output buffer */
        dt_opencl_release_mem_object(*cl_mem_output);
        *cl_mem_output = NULL;

        /* check where our input buffer is located */
        if(cl_mem_input != NULL)
        {
          /* copy back input to host memory, then clean no longer needed opencl buffer.
             Important info: in order to make this possible, opencl modules must
             not spoil their input buffer, even in case of errors.

             The input_cl_mem might have some colorspace transforms applied before processing
             or while blending so if we are valid_input_on_gpu_only we write transformed cl_mem
             data to be written for later CPU processing.
             As RGB->LAB->RGB transforms might introduce diffs we invalidate the cacheline
          */
          if(valid_input_on_gpu_only)
          {
            if(_copy_image_to_host_err(pipe->devid, input, cl_mem_input, roi_in.width, roi_in.height, in_bpp, "opencl failed so write back to host")
              != CL_SUCCESS)
            {
              dt_opencl_release_mem_object(cl_mem_input);
              cl_mem_input = NULL;
              pipe->opencl_error = TRUE;
              return TRUE;
            }
            else
            {
              input_format->cst = cst_tmp;
            }

            // safe to use for this CPU process but not for next pixelpipe run.
            if(cst_tmp != cst_from)
              dt_dev_pixelpipe_invalidate_cacheline(pipe, input, "converted GPU to CPU fallback");
          }

          /* this is a good place to release event handles as we move from gpu to cpu here */
          dt_opencl_finish(pipe->devid);
          dt_opencl_release_mem_object(cl_mem_input);
          cl_mem_input = NULL;
          valid_input_on_gpu_only = FALSE;
        }

        if(input != tmp)
        {
          dt_free_align(tmp);
          tmp = NULL;
        }

        if(_pixelpipe_process_on_CPU(pipe, dev, input, input_format, &roi_in, output,
                                     out_format,
                                     roi_out, module, piece, &tiling, &pixelpipe_flow, pos))
          return TRUE;
      }
    }
    else // OpenCL path had been detected as impossible
    {
      *cl_mem_output = NULL;

      /* cleanup unneeded opencl input buffer, and copy back to CPU */
      if(cl_mem_input != NULL)
      {
        if(valid_input_on_gpu_only)
        {
          if(_copy_image_to_host_err(pipe->devid, input, cl_mem_input, roi_in.width, roi_in.height, in_bpp, "opencl not allowed")
            != CL_SUCCESS)
          {
            dt_opencl_release_mem_object(cl_mem_input);
            cl_mem_input = NULL;
            pipe->opencl_error = TRUE;
            return TRUE;
          }
          else
          {
            // Note: this copy to host bound input cacheline is safe as there was no colorspace transform.
            input_format->cst = input_cst_cl;
            dt_opencl_release_mem_object(cl_mem_input);
            cl_mem_input = NULL;
            valid_input_on_gpu_only = FALSE;
          }
        }

        /* this is a good place to release event handles as we anyhow move from gpu to cpu here */
        dt_opencl_finish(pipe->devid);
      }

      if(_pixelpipe_process_on_CPU(pipe, dev, input, input_format, &roi_in,
                                   output, out_format, roi_out,
                                   module, piece, &tiling, &pixelpipe_flow, pos))
        return TRUE;
    }

    if(valid_input_on_gpu_only)
      dt_dev_pixelpipe_clear_cacheline(pipe, input, "input=valid_input_on_gpu_only");
  }
  else
#endif // HAVE_OPENCL
  {
    /* opencl is not included, not inited, not enabled or we got no resource/device -> everything runs on cpu */
    if(_pixelpipe_process_on_CPU(pipe, dev, input, input_format, &roi_in,
                                 output, out_format, roi_out,
                                 module, piece, &tiling, &pixelpipe_flow, pos))
      return TRUE;
  }

  if(important_input && input)
  {
    dt_print_pipe(DT_DEBUG_PIPE,
                "importance hint", pipe, module, pipe->devid, &roi_in, NULL, "%s%s%s",
                last_history ? "last_history " : "",
                has_focus ? "focus " : "",
                iop_wanting ? "iop_flags " : "");

    dt_dev_pixelpipe_important_cacheline(pipe, input, roi_in.width * roi_in.height * in_bpp);
  }

  if(dt_pipe_mask_display(pipe))
    dt_dev_pixelpipe_invalidate_cacheline(pipe, *output, "pipe mask display");

  char histogram_log[32] = "";
  if(!(pixelpipe_flow & PIXELPIPE_FLOW_HISTOGRAM_NONE))
  {
    snprintf(histogram_log, sizeof(histogram_log), ", collected histogram on %s",
             (pixelpipe_flow & PIXELPIPE_FLOW_HISTOGRAM_ON_GPU
                  ? "GPU"
                  : pixelpipe_flow & PIXELPIPE_FLOW_HISTOGRAM_ON_CPU ? "CPU" : ""));
  }

  dt_show_times_f(&start, "[dev_pixelpipe]", "[%s] processed `%s%s' on %s%s%s%s%s",
     dt_dev_pixelpipe_type_to_str(pipe->type), module->op, dt_iop_get_instance_id(module),
     pixelpipe_flow & PIXELPIPE_FLOW_PROCESSED_ON_GPU
          ? "GPU"
          : pixelpipe_flow & PIXELPIPE_FLOW_PROCESSED_ON_CPU ? "CPU" : "",
     pixelpipe_flow & PIXELPIPE_FLOW_PROCESSED_WITH_TILING ? " with tiling" : "",
     (!(pixelpipe_flow & PIXELPIPE_FLOW_HISTOGRAM_NONE) && (piece->request_histogram & DT_REQUEST_ON))
          ? histogram_log
          : "",
     _piece_wants_blending(piece) ? ", blended on " : "",
     pixelpipe_flow & PIXELPIPE_FLOW_BLENDED_ON_GPU
          ? "GPU"
          : pixelpipe_flow & PIXELPIPE_FLOW_BLENDED_ON_CPU ? "CPU" : "");

  // in case we get this buffer from the cache in the future, cache some stuff:
  **out_format = piece->dsc_out = pipe->dsc;

  // special cases for active modules with available gui
  if(module
      && darktable.develop->gui_attached
      && module->enabled
      && module->expanded
      && dt_pipe_is_preview(pipe)
      && (module->request_histogram & DT_REQUEST_EXPANDED))
  {
    pipe->nocache = TRUE;
    dt_dev_pixelpipe_invalidate_cacheline(pipe, *output, "internal histogram");
  }

  // warn on NaN or infinity
  if((darktable.unmuted & DT_DEBUG_NAN)
      && !dt_iop_module_is_gamma(module)
      && ((*out_format)->datatype == TYPE_FLOAT)
      && (bpp == sizeof(float) || bpp == 4*sizeof(float)))
  {
    gboolean valid_output = TRUE;
    float *analyse = (float *)*output;
    const int ch = (*out_format)->channels;

#ifdef HAVE_OPENCL
    if(*cl_mem_output != NULL)
    {
      analyse = dt_alloc_align_float((size_t)roi_out->width * roi_out->height * ch);
      valid_output = _copy_image_to_host_err(pipe->devid, analyse, *cl_mem_output, roi_out->width, roi_out->height, bpp, "NaN analysis")
        == CL_SUCCESS;
      if(!valid_output)
        dt_print_pipe(DT_DEBUG_ALWAYS, "invalid NaN analysis", pipe, module, pipe->devid, &roi_in, roi_out);
    }
#endif

    if(valid_output)
    {
      const int m = ch - 1;

      int hasinf = 0;
      int hasnan = 0;
      int ch3 = 0;
      dt_aligned_pixel_t vmin = { FLT_MAX, FLT_MAX, FLT_MAX };
      dt_aligned_pixel_t vmax = { -FLT_MAX, -FLT_MAX, -FLT_MAX };

      DT_OMP_FOR(reduction(+ : hasinf,hasnan,ch3) reduction(max : vmax[0:4]) reduction(min : vmin[0:4]) )
      for(int k = 0; k < ch * roi_out->width * roi_out->height; k++)
      {
        const float f = analyse[k];
        if((k & m) < 3)
        {
          if(dt_isnan(f))
            hasnan = hasnan +1;
          else if(dt_isinf(f))
            hasinf = hasinf +1;
          else
          {
            vmin[k & m] = fminf(f, vmin[k & m]);
            vmax[k & m] = fmaxf(f, vmax[k & m]);
          }
        }
        else if((k & m) == 3)
        {
          if(dt_isnan(f) || dt_isinf(f))
            ch3 = ch3 +1;
        }
      }

      if(ch == 4)
        dt_print_pipe(DT_DEBUG_ALWAYS, hasinf > 0 || hasnan > 0 ? "NaN/INFINITE" : "out range",
          pipe, module, pipe->devid, &roi_in, roi_out,
          "NaNs=%d Infinites=%d ch3=%d min: (%.4f; %.4f; %.4f) max: (%.4f; %.4f; %.4f)",
          hasnan, hasinf, ch3, vmin[0], vmin[1], vmin[2], vmax[0], vmax[1], vmax[2]);
      else
        dt_print_pipe(DT_DEBUG_ALWAYS, hasinf > 0 || hasnan > 0 ? "NaN/INFINITE" : "out range",
          pipe, module, pipe->devid, &roi_in, roi_out,
          "NaNs=%d Infinites=%d min: (%.4f) max: (%.4f)",
          hasnan, hasinf, vmin[0], vmax[0]);
    }
    if(analyse != *output)
      dt_free_align(analyse);
  }

  return dt_iop_module_is_gamma(module)
    && _show_output(pipe, dev, module, input, *output, &roi_in, *out_format);
}


gboolean dt_dev_pixelpipe_process_no_gamma(dt_dev_pixelpipe_t *pipe,
                                           dt_develop_t *dev,
                                           const int x,
                                           const int y,
                                           const int width,
                                           const int height,
                                           const float scale)
{
  // temporarily disable gamma mapping.
  GList *gammap = g_list_last(pipe->nodes);
  dt_dev_pixelpipe_iop_t *gamma = gammap->data;

  while(!dt_iop_module_is_gamma(gamma->module))
  {
    gamma = NULL;
    gammap = g_list_previous(gammap);
    if(!gammap) break;
    gamma = (dt_dev_pixelpipe_iop_t *)gammap->data;
  }

  if(gamma) gamma->enabled = FALSE;
  const gboolean ret = dt_dev_pixelpipe_process(pipe, dev, x, y,
                                                width, height, scale, DT_DEVICE_NONE);
  if(gamma) gamma->enabled = TRUE;
  return ret;
}

void dt_dev_pixelpipe_disable_after(dt_dev_pixelpipe_t *pipe, const char *op)
{
  GList *nodes = g_list_last(pipe->nodes);
  dt_dev_pixelpipe_iop_t *piece = nodes->data;
  while(!dt_iop_module_is(piece->module, op))
  {
    piece->enabled = FALSE;
    piece = NULL;
    nodes = g_list_previous(nodes);
    if(!nodes) break;
    piece = (dt_dev_pixelpipe_iop_t *)nodes->data;
  }
}

void dt_dev_pixelpipe_disable_before(dt_dev_pixelpipe_t *pipe, const char *op)
{
  GList *nodes = pipe->nodes;
  dt_dev_pixelpipe_iop_t *piece = nodes->data;
  while(!dt_iop_module_is(piece->module, op))
  {
    piece->enabled = FALSE;
    piece = NULL;
    nodes = g_list_next(nodes);
    if(!nodes) break;
    piece = nodes->data;
  }
}

// returns TRUE in case of error or early exit
static gboolean _dev_pixelpipe_process_rec_and_backcopy(dt_dev_pixelpipe_t *pipe,
                                                        dt_develop_t *dev,
                                                        void **output,
                                                        void **cl_mem_output,
                                                        dt_iop_buffer_dsc_t **out_format,
                                                        const dt_iop_roi_t *roi_out,
                                                        GList *modules,
                                                        GList *pieces,
                                                        const int pos)
{
  dt_pthread_mutex_lock(&pipe->busy_mutex);
  gboolean ret = _dev_pixelpipe_process_rec(pipe, dev, output,
                                            cl_mem_output, out_format, roi_out,
                                            modules, pieces, pos);
#ifdef HAVE_OPENCL
  // copy back final opencl buffer (if any) to CPU
  if(ret)
  {
    dt_opencl_release_mem_object(*cl_mem_output);
    *cl_mem_output = NULL;
  }
  else
  {
    if(*cl_mem_output != NULL)
    {
      cl_int err = _copy_image_to_host_err(pipe->devid, *output, *cl_mem_output,
                    roi_out->width, roi_out->height, dt_iop_buffer_dsc_to_bpp(*out_format), "final backcopy");
      dt_opencl_release_mem_object(*cl_mem_output);
      *cl_mem_output = NULL;

      if(err != CL_SUCCESS)
      {
        /* this indicates a opencl problem earlier in the pipeline */
        dt_print_pipe(DT_DEBUG_OPENCL,
                      "process",
                      pipe, NULL, pipe->devid, NULL, roi_out,
                      "late opencl error detected while copying output back to host:%s",
                      cl_errstr(err));
        pipe->opencl_error = TRUE;
        ret = TRUE;
      }
    }
  }
#endif
  dt_pthread_mutex_unlock(&pipe->busy_mutex);
  return ret;
}

// what the pipe's output values mean, from the nodes this run processes.
// without colorout the values stay in the working RGB, as for
// dt_dev_image() with no output. colorout cannot record that profile
// itself: history replay can commit colorin after it
static void _resolve_output_encoding(dt_dev_pixelpipe_t *pipe,
                                     dt_develop_t *dev)
{
  // synchronization writes these under it, and GUI readers take it
  dt_pthread_mutex_lock(&pipe->busy_mutex);
  gboolean colorout = FALSE;
  for(GList *n = pipe->nodes; n && !colorout; n = g_list_next(n))
  {
    const dt_dev_pixelpipe_iop_t *piece = n->data;
    colorout = piece->enabled && dt_iop_module_is(piece->module, "colorout");
  }
  const dt_iop_order_iccprofile_info_t *const work = dt_ioppr_get_pipe_work_profile_info(pipe);
  dt_color_encoding_t *const encoding = &pipe->output_encoding;
  if(colorout)
    *encoding = pipe->colorout_encoding;
  else if(work)
  {
    // for the modules after colorout
    dt_ioppr_set_pipe_output_profile_info(dev, pipe, work->type, work->filename,
                                          work->profile, work->intent);
    // filtering out the conversion leaves the edit's tone mapping intact
    pipe->output_clip = FALSE;
    memset(encoding, 0, sizeof(*encoding));
    encoding->type = work->type;
    g_strlcpy(encoding->filename, work->filename, sizeof(encoding->filename));
    encoding->profile = work->profile;
    encoding->intent = work->intent;
    encoding->headroom = pipe->image_headroom;
  }
  else
  {
    memset(encoding, 0, sizeof(*encoding));
    encoding->type = DT_COLORSPACE_NONE;
  }
  pipe->view_encoding = *encoding;
  if(!colorout)
  {
    pipe->delivery = (dt_color_delivery_t){ .target = DT_COLOR_TARGET_NONE };
    pipe->resolved_proof = (dt_color_proof_t){ 0 };
  }
  else if(dt_pipe_is_screen(pipe) && dt_color_proof_converts(&pipe->delivery, &pipe->resolved_proof))
    pipe->view_encoding = (dt_color_encoding_t){
      .type = DT_COLORSPACE_LIN_REC2020, .intent = DT_INTENT_RELATIVE_COLORIMETRIC,
      .profile = dt_colorspaces_get_profile(DT_COLORSPACE_LIN_REC2020, "", DT_PROFILE_DIRECTION_OUT)->profile,
      .headroom = pipe->resolved_proof.medium ? 1.0f
        : pipe->resolved_proof.profile ? pipe->resolved_proof.headroom : pipe->image_headroom };
  dt_pthread_mutex_unlock(&pipe->busy_mutex);
}

gboolean dt_dev_pixelpipe_process(dt_dev_pixelpipe_t *pipe,
                                  dt_develop_t *dev,
                                  const int x,
                                  const int y,
                                  const int width,
                                  const int height,
                                  const float scale,
                                  const int devid)
{
  /* If there was a recent unserved DT_DEV_PIXELPIPE_STOP_NODES shutdown request
     we should respect that for an early pipe exit,
     otherwise we mark the pipe as processing
  */
  if(dt_atomic_get_int(&pipe->shutdown) !=  DT_DEV_PIXELPIPE_STOP_NODES)
    dt_atomic_set_int(&pipe->shutdown, DT_DEV_PIXELPIPE_PROCESSING);
  pipe->nocache = dt_pipe_is_image(pipe);
  pipe->runs++;
  pipe->opencl_enabled = dt_opencl_running();

  // if devid is a valid CL device we don't lock it as the caller has done so already
  const gboolean claimed = devid > DT_DEVICE_CPU;
  pipe->devid = pipe->opencl_enabled
    ? (claimed ? devid : dt_opencl_lock_device(pipe->type))
    : DT_DEVICE_CPU;

  if(!claimed)  // don't free cachelines as the caller is using them
    dt_dev_pixelpipe_cache_checkmem(pipe, FALSE);

  if(pipe->devid > DT_DEVICE_CPU) dt_opencl_events_reset(pipe->devid);

  dt_iop_roi_t roi = (dt_iop_roi_t){ x, y, width, height, scale };
  pipe->final_width = width;
  pipe->final_height = height;

  float zx = (x + 0.5f * width) / scale, zy = (y + 0.5f * height) / scale;
  dt_dev_zoom_pos_t pts = { zx, zy, zx + 1000.f, zy, zx, zy + 1000.f };
  dt_dev_distort_backtransform_plus(dev, pipe, 0, DT_DEV_TRANSFORM_DIR_ALL_GEOMETRY, pts, 3);

  // get a snapshot of mask list. Serialized against GUI-thread mutation of
  // dev->forms/form->points (mask editing) via the same history_mutex used
  // there, since g_list_copy_deep would otherwise walk a list that the GUI
  // thread can concurrently free and replace (e.g. path grow/shrink).
  dt_pthread_mutex_lock(&dev->history_mutex);
  if(pipe->forms) g_list_free_full(pipe->forms, (void (*)(void *))dt_masks_free_form);
  pipe->forms = dt_masks_dup_forms_deep(dev->forms, NULL);
  dt_pthread_mutex_unlock(&dev->history_mutex);

  //  go through list of modules from the end:
  const guint pos = g_list_length(pipe->iop);
  GList *modules = g_list_last(pipe->iop);
  GList *pieces = g_list_last(pipe->nodes);

// re-entry point: in case of late opencl errors we start all over
// again with opencl-support disabled
restart:

  // after every resync, the OpenCL restart's too, and the export filters'
  // disabling, before the cache keys hash output_profile_info
  _resolve_output_encoding(pipe, dev);

  // check if we should obsolete caches
  if(pipe->cache_obsolete_order != INT_MAX)
    dt_dev_pixelpipe_cache_invalidate_later(pipe, pipe->cache_obsolete_order, "pre pixelpipe run");
  pipe->cache_obsolete_order = INT_MAX;

  // mask display off as a starting point
  pipe->mask_display = DT_DEV_PIXELPIPE_DISPLAY_NONE;
  // and blendif active
  pipe->bypass_blendif = FALSE;

  void *buf = NULL;
  void *cl_mem_out = NULL;

  dt_iop_buffer_dsc_t _out_format = { 0 };
  dt_iop_buffer_dsc_t *out_format = &_out_format;

  const size_t avail_mem =
  #ifdef HAVE_OPENCL
    pipe->devid > DT_DEVICE_CPU ? dt_opencl_get_device_available(pipe->devid) : dt_get_available_mem();
  #else
    dt_get_available_mem();
  #endif
  dt_print_pipe(DT_DEBUG_PIPE, "pipe starting",
                  pipe, NULL, pipe->devid, NULL, &roi, "'%s' ID=%i using %luMB",
                  pipe->image.filename, pipe->image.id, avail_mem / DT_MEGA);
  dt_print_mem_usage("before pixelpipe process");

  // run pixelpipe recursively and get error status
  const gboolean err = _dev_pixelpipe_process_rec_and_backcopy(pipe, dev, &buf,
                                                               &cl_mem_out, &out_format,
                                                               &roi,
                                                               modules, pieces, pos);
  // get status summary of opencl queue by checking the eventlist
  const gboolean oclerr = (pipe->devid > DT_DEVICE_CPU)
                          ? (dt_opencl_events_flush(pipe->devid, TRUE) != CL_SUCCESS)
                          : FALSE;

  // Check if we had opencl errors, those can come in two ways:
  //   processed pipe->opencl_error checked via 'err'
  //   OpenCL events so oclerr is TRUE
  const int old_devid = pipe->devid;
  if(oclerr || (err && pipe->opencl_error))
  {
    // Well, there were errors -> we might need to free an invalid opencl memory object
    dt_opencl_release_mem_object(cl_mem_out);

    if(!claimed) // only unlock if locked above
      dt_opencl_unlock_device(pipe->devid); // release opencl resource

    dt_pthread_mutex_lock(&pipe->busy_mutex);
    pipe->opencl_enabled = FALSE; // disable opencl for this pipe
    pipe->opencl_error = FALSE;   // reset error status
    pipe->devid = DT_DEVICE_CPU;
    dt_pthread_mutex_unlock(&pipe->busy_mutex);

    darktable.opencl->error_count++; // increase error count
    if(darktable.opencl->error_count == DT_OPENCL_MAX_ERRORS)
    {
      // too frequent opencl errors encountered: this is a clear sign
      // of a broken setup. give up on opencl during this session.
      darktable.opencl->stopped = TRUE;
      dt_print(DT_DEBUG_OPENCL,
               "[opencl] frequent opencl errors encountered; disabling"
               " opencl for this session!\n");
      dt_control_log
        (_("OpenCL errors encountered; disabling OpenCL for this session!"
           " some possible causes:\n"
           "  - OpenCL out of resources due to preference settings. please try with defaults,\n"
           "  - buggy driver for some device. please run darktable with `-d opencl' to identify,\n"
           "  - some drivers don't support needed number of events,\n"
           "  - too small headroom settings while using 'use all device memory'."));
      // also remove "opencl" from capabilities so that the preference entry is greyed out
      dt_capabilities_remove("opencl");
    }

    dt_dev_pixelpipe_cache_flush(pipe);
    dt_dev_pixelpipe_change(pipe, dev);

    dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_OPENCL,
      "pipe restarting on CPU", pipe, NULL, old_devid, NULL, &roi, "ID=%i",
      pipe->image.id);

    goto restart; // try again (this time without opencl)
  }

  // release resources:
  if(pipe->forms)
  {
    g_list_free_full(pipe->forms, (void (*)(void *))dt_masks_free_form);
    pipe->forms = NULL;
  }

  if(pipe->devid > DT_DEVICE_CPU)
  {
    if(!claimed) // only unlock if locked above
      dt_opencl_unlock_device(pipe->devid);
    pipe->devid = DT_DEVICE_CPU;
  }

  // ... and in case of other errors ...
  if(err)
    return TRUE;

  // terminate. a screen pipe publishes a frame, a copy: the cache line it
  // comes from is not pinned and changes with the next run
  dt_frame_t *frame = NULL;
  if(dt_pipe_is_screen(pipe))
  {
    dt_frame_geometry_t geometry = { .width = width, .height = height, .scale = scale };
    for(int i = 0; i < 6; i++) geometry.zoom_pos[i] = pts[i] * pipe->iscale;
    const dt_frame_output_t output = { .headroom = pipe->image_headroom,
                                       .device = pipe->resolved_proof.profile,
                                       .device_headroom = pipe->resolved_proof.headroom };
    frame = dt_frame_new(buf, &geometry, pipe->mask_display ? &pipe->output_encoding : &pipe->view_encoding,
                         pipe->output.serial, &output);
    // the renditions the GUI draws, made here rather than in its draw: the
    // output's, and GTK's for navigation, the filmstrip and focus peaking
    if(frame)
    {
      if(pipe->output.format == DT_FRAME_RGB24)
        dt_frame_surface(frame, &pipe->output.image);
      else
        dt_frame_float(frame, &pipe->output.image);
    }
    if(frame && !dt_pipe_is_image(pipe)
       && (dt_pipe_is_preview(pipe)
           || (darktable.gui && g_atomic_int_get(&darktable.gui->show_focus_peaking))))
      dt_frame_surface(frame, &pipe->output.device);
  }

  dt_pthread_mutex_lock(&pipe->backbuf_mutex);
  pipe->backbuf_hash = dt_dev_pixelpipe_cache_hash(&roi, pipe, pos);
  if(frame)
  {
    dt_frame_t *old = pipe->frame;
    pipe->frame = frame;
    frame = old;
    pipe->output_imgid = pipe->image.id;
  }
  else if(!dt_pipe_is_screen(pipe))
    pipe->backbuf = buf;
  pipe->backbuf_width = width;
  pipe->backbuf_height = height;
  dt_pthread_mutex_unlock(&pipe->backbuf_mutex);
  // the frame it replaced, still shown by whoever holds it
  dt_frame_unref(frame);

  if(!claimed)
    dt_dev_pixelpipe_cache_report(pipe);

  dt_print_pipe(DT_DEBUG_PIPE, "pipe finished",
                pipe, NULL, old_devid, &roi, NULL, "'%s' ID=%i",
                pipe->image.filename, pipe->image.id);
  dt_print_mem_usage("after pixelpipe process");

  return FALSE;
}

void dt_dev_pixelpipe_clip_output(float *const out,
                                  const float *const in,
                                  const size_t npixels)
{
  DT_OMP_FOR()
  for(size_t k = 0; k < 4 * npixels; k++)
    out[k] = (k & 3) == 3 ? in[k] : CLIP(in[k]);
}

dt_frame_t *dt_dev_pixelpipe_frame(dt_dev_pixelpipe_t *pipe)
{
  dt_pthread_mutex_lock(&pipe->backbuf_mutex);
  dt_frame_t *frame = dt_frame_ref(pipe->frame);
  dt_pthread_mutex_unlock(&pipe->backbuf_mutex);
  return frame;
}

void dt_dev_pixelpipe_get_dimensions(dt_dev_pixelpipe_t *pipe,
                                     dt_develop_t *dev,
                                     const int width_in,
                                     const int height_in,
                                     int *width,
                                     int *height)
{
  dt_pthread_mutex_lock(&pipe->busy_mutex);
  dt_iop_roi_t roi_in = (dt_iop_roi_t){ 0, 0, width_in, height_in, 1.0f };
  dt_print_pipe(DT_DEBUG_PIPE,
                "get dimensions",
                pipe, NULL, DT_DEVICE_NONE, &roi_in, NULL, "ID=%i", pipe->image.id);
  dt_iop_roi_t roi_out = roi_in;
  GList *modules = pipe->iop;
  GList *pieces = pipe->nodes;
  while(modules)
  {
    dt_iop_module_t *module = modules->data;
    dt_dev_pixelpipe_iop_t *piece = pieces->data;

    piece->buf_in = roi_in;

    // skip this module?
    if(!_skip_piece_on_tags(piece))
    {
      module->modify_roi_out(module, piece, &roi_out, &roi_in);
      if((darktable.unmuted & DT_DEBUG_PIPE)
          && dt_iop_module_modifies_roi_out(module))
      {
        const gboolean modified = memcmp(&roi_out, &roi_in, sizeof(dt_iop_roi_t));
        dt_print_pipe(DT_DEBUG_PIPE,
                      modified ? "modified roi OUT" : "identical roi OUT",
                      pipe, module, DT_DEVICE_NONE, &roi_in, &roi_out);
      }
    }
    else
    {
      // pass through regions of interest for gui post expose events
      roi_out = roi_in;
    }

    piece->buf_out = roi_out;
    roi_in = roi_out;

    modules = g_list_next(modules);
    pieces = g_list_next(pieces);
  }
  *width = roi_out.width;
  *height = roi_out.height;
  dt_pthread_mutex_unlock(&pipe->busy_mutex);
}

// ensure ping-pong buffer [idx] can hold at least 'num_floats' floats.
// returns pointer or NULL on OOM.
static float *_ensure_distort_buf(dt_dev_pixelpipe_t *pipe, const int idx, const size_t num_floats)
{
  const size_t needed = num_floats * sizeof(float);
  if(pipe->mask_distort_buf_size[idx] >= needed)
    return pipe->mask_distort_buf[idx];

  dt_free_align(pipe->mask_distort_buf[idx]);
  pipe->mask_distort_buf[idx] = dt_alloc_align_float(num_floats);
  pipe->mask_distort_buf_size[idx] = pipe->mask_distort_buf[idx] ? needed : 0;
  return pipe->mask_distort_buf[idx];
}

static void _free_distort_bufs(dt_dev_pixelpipe_t *pipe)
{
  for(int i = 0; i < 2; i++)
  {
    dt_free_align(pipe->mask_distort_buf[i]);
    pipe->mask_distort_buf[i] = NULL;
    pipe->mask_distort_buf_size[i] = 0;
  }
}

// compute a hash for a cached detail mask at a given piece's output.
// incorporates the scharr source hash and the cumulative pipe hash up to this piece.
static dt_hash_t _detail_mask_cache_hash(dt_dev_pixelpipe_iop_t *piece)
{
  dt_hash_t hash = piece->pipe->scharr.hash;
  if(hash == DT_INVALID_HASH)
    return DT_INVALID_HASH;

  const dt_hash_t piece_hash = dt_dev_pixelpipe_piece_hash(piece, &piece->processed_roi_out, TRUE);
  hash = dt_hash(hash, &piece_hash, sizeof(piece_hash));
  return hash;
}

// compute a hash for a cached raster mask at a given piece's output.
static dt_hash_t _raster_mask_cache_hash(dt_dev_pixelpipe_iop_t *piece,
                                         dt_dev_pixelpipe_iop_t *source_piece,
                                         const dt_mask_id_t raster_mask_id)
{
  dt_hash_t hash = DT_INITHASH;
  hash = dt_hash(hash, &raster_mask_id, sizeof(raster_mask_id));
  hash = dt_hash(hash, &source_piece->hash, sizeof(source_piece->hash));
  const dt_hash_t piece_hash = dt_dev_pixelpipe_piece_hash(piece, &piece->processed_roi_out, TRUE);
  hash = dt_hash(hash, &piece_hash, sizeof(piece_hash));
  return hash;
}

/* The per-piece distorted mask caches are a pure performance optimization, without
   them we simply distort from the source module for every request.
   As one cacheline takes a full float mask at the pieces roi_out we don't want them
   to compete with the pixelpipe cache and tiling on low-mem systems, we use the same
   threshold as the pixelpipe cache trimming code here.
*/
static inline gboolean _use_mask_cache(void)
{
  return dt_get_available_mem() >= DT_MEGA * 6000;
}

// release a cached mask and account for the freed memory
void dt_dev_pixelpipe_clear_mask_cache(dt_dev_pixelpipe_t *pipe,
                                       dt_dev_distorted_mask_cache_t *c)
{
  dt_free_align(c->data);
  if(pipe)
    pipe->mask_cache_size -= MIN(pipe->mask_cache_size, c->size);
  memset(c, 0, sizeof(dt_dev_distorted_mask_cache_t));
}

/* make sure the cacheline can hold num_floats, reallocating as required.
   returns FALSE if we can't or don't want to cache, in that case any
   possibly available data have been released.
*/
gboolean dt_dev_pixelpipe_prepare_mask_cache(dt_dev_pixelpipe_iop_t *piece,
                                            dt_dev_distorted_mask_cache_t *c,
                                            const size_t num_floats)
{
  dt_dev_pixelpipe_t *pipe = piece->pipe;
  const size_t needed = num_floats * sizeof(float);

  // also releases data kept from before the user lowered the resource level
  if(!_use_mask_cache() || num_floats == 0)
  {
    dt_dev_pixelpipe_clear_mask_cache(pipe, c);
    return FALSE;
  }

  // realloc only if size changed
  if(c->data && c->size != needed)
    dt_dev_pixelpipe_clear_mask_cache(pipe, c);

  if(!c->data)
  {
    c->data = dt_alloc_align_float(num_floats);
    if(!c->data) return FALSE;
    c->size = needed;
    pipe->mask_cache_size += needed;
  }
  return TRUE;
}

// update the detail mask cache on a geometric piece after distortion.
static void
_update_detail_mask_cache(dt_dev_pixelpipe_iop_t *piece, const float *data,
                          const dt_iop_roi_t *roi, const dt_hash_t src_hash)
{
  dt_dev_distorted_mask_cache_t *c = &piece->detail_mask_cache;
  const size_t num_floats = (size_t)roi->width * roi->height;

  if(dt_dev_pixelpipe_prepare_mask_cache(piece, c, num_floats))
  {
    dt_iop_image_copy(c->data, data, num_floats);
    c->roi = *roi;
    c->hash = _detail_mask_cache_hash(piece);
    c->src_hash = src_hash;
  }
}

// update the raster mask cache on a geometric piece after distortion.
static void _update_raster_mask_cache(dt_dev_pixelpipe_iop_t *piece,
                                      const float *data,
                                      const dt_iop_roi_t *roi,
                                      dt_dev_pixelpipe_iop_t *source_piece,
                                      const dt_mask_id_t raster_mask_id)
{
  dt_dev_distorted_mask_cache_t *c = &piece->raster_mask_cache;
  const size_t num_floats = (size_t)roi->width * roi->height;

  if(dt_dev_pixelpipe_prepare_mask_cache(piece, c, num_floats))
  {
    dt_iop_image_copy(c->data, data, num_floats);
    c->roi = *roi;
    c->hash = _raster_mask_cache_hash(piece, source_piece, raster_mask_id);
  }
}

// the distortion caches only: what a history replay may safely drop, because
// refilling them is cheap. Kept apart from the drawn-mask cache, which is
// expensive to refill and carries a key that already covers everything a
// replay can change -- see dt_dev_pixelpipe_synch_all().
static void _clear_piece_distortion_caches(dt_dev_pixelpipe_iop_t *piece)
{
  dt_dev_pixelpipe_clear_mask_cache(piece->pipe, &piece->detail_mask_cache);
  dt_dev_pixelpipe_clear_mask_cache(piece->pipe, &piece->raster_mask_cache);
}

static void _clear_piece_mask_caches(dt_dev_pixelpipe_iop_t *piece)
{
  _clear_piece_distortion_caches(piece);
  dt_dev_pixelpipe_clear_mask_cache(piece->pipe, &piece->drawn_mask_cache);
}

static inline gboolean _distort_piece_roi(const dt_dev_pixelpipe_iop_t *piece)
{
  const gboolean missing =
    (piece->module->distort_mask == NULL)
      && memcmp(&piece->processed_roi_in, &piece->processed_roi_out, sizeof(dt_iop_roi_t));

  if(missing)
    dt_print_pipe(DT_DEBUG_ALWAYS,
      "distort mask request",
      piece->pipe, piece->module, DT_DEVICE_NONE,
      &piece->processed_roi_in, &piece->processed_roi_out,
      "misses distort_mask() function");
  return missing;
}

static inline gboolean _empty_finalscale(const dt_dev_pixelpipe_iop_t *piece)
{
  return dt_iop_module_is_finalscale(piece->module)
      && piece->processed_roi_in.width == 0
      && piece->processed_roi_in.height == 0;

}
/* this looks for a raster mask (mask output) generated by raster_mask_source, the size of
   the mask must now be equal to the roi_out of the requesting (target_module) module.

   As the raster mask was generated with roi_out size of the source module we always have
   to check for a necessary transformation by all modules between in the pixelpipe.

   The functions returns a pointer the the mask data or NULL if none was available.
   Also the boolean at free_mask is set to TRUE if mask has been somehow transformed,
   all callers must check this flag and de-allocate after usage (dt_free_align).
*/

float *dt_dev_get_raster_mask(dt_dev_pixelpipe_iop_t *piece,
                              const dt_iop_module_t *raster_mask_source,
                              const dt_mask_id_t raster_mask_id,
                              const dt_iop_module_t *target_module,
                              gboolean *free_mask)
{
  *free_mask = FALSE;

  if(!raster_mask_source)
  {
    dt_print(DT_DEBUG_PIPE, "[dt_dev_get_raster_mask] no raster mask source provided");
    return NULL;
  }

  dt_dev_pixelpipe_iop_t *source_piece = NULL;
  GList *source_iter;
  for(source_iter = piece->pipe->nodes;
      source_iter;
      source_iter = g_list_next(source_iter))
  {
    dt_dev_pixelpipe_iop_t *candidate = source_iter->data;

    if(target_module
       && ((candidate->module == target_module)
           || (candidate->module->iop_order >= target_module->iop_order)))
    {
      dt_control_log
        (_("module '%s' can't get raster mask from module\n"
           "'%s' as that is processed later in the pixel pipe.\n"
           "raster mask is ignored."),
         target_module->name(), raster_mask_source->name());

      dt_print(DT_DEBUG_ALWAYS,
               "module `%s%s' can't get raster mask id=%i from module `%s%s'"
               " as that is processed later in the pixel pipe",
               target_module->op, dt_iop_get_instance_id(target_module),
               raster_mask_id,
               raster_mask_source->op, dt_iop_get_instance_id(raster_mask_source));
      return NULL;
    }

    if(candidate->module == raster_mask_source)
    {
      source_piece = candidate;
      break;
    }
  }

  if(!source_piece)
  {
    dt_print(DT_DEBUG_PIPE, "[dt_dev_get_raster_mask] no raster mask source '%s%s' found",
      raster_mask_source->op, dt_iop_get_instance_id(raster_mask_source));
    return NULL;
  }
  // we found the raster_mask source piece and can proceed further

  float *raster_mask = NULL;
  dt_iop_roi_t *final_roi = &piece->processed_roi_out;

  // judge the source by its piece: the module's blend params are rewritten
  // with the defaults while another pipe replays history, and a source read
  // as not writing loses its stored mask here
  const dt_develop_blend_params_t *const sbp = source_piece->blendop_data;
  const dt_develop_mask_mode_t maskmode =
    source_piece->enabled && sbp ? sbp->mask_mode : DEVELOP_MASK_DISABLED;
  const gboolean source_writing = (maskmode > DEVELOP_MASK_ENABLED)
                                || (source_piece->module->flags() & IOP_FLAGS_WRITE_RASTER);
  /* there might be stale masks from disabled modules or modules that don't write masks.
     don't use those but delete them to avoid mem leaks.
  */
  if(!source_piece->enabled || !source_writing)
  {
    const gboolean deleted = g_hash_table_remove(source_piece->raster_masks, GINT_TO_POINTER(BLEND_RASTER_ID));
    dt_print_pipe(DT_DEBUG_PIPE,
                    "no raster mask",
                    piece->pipe, piece->module, DT_DEVICE_NONE, NULL, NULL,
                    "as source module `%s%s' %s%s",
                    raster_mask_source->op, dt_iop_get_instance_id(raster_mask_source),
                    !source_piece->enabled ? "is disabled" : "does not write raster masks",
                    deleted ? ", stale mask deleted" : "");
    return NULL;
  }
  else
  {
    raster_mask = g_hash_table_lookup(source_piece->raster_masks, GINT_TO_POINTER(raster_mask_id));
    if(!raster_mask)
    {
      dt_print_pipe(DT_DEBUG_PIPE,
                      "no raster mask found",
                      piece->pipe, piece->module, DT_DEVICE_NONE, NULL, NULL,
                      "raster mask seems to be lost in module `%s%s'",
                      raster_mask_source->op, dt_iop_get_instance_id(raster_mask_source));
      return NULL;
    }
    else
    {
      dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_MASKS | DT_DEBUG_VERBOSE,
                    "source raster mask",
                    piece->pipe,
                    source_piece->module,
                    DT_DEVICE_NONE,
                    &source_piece->processed_roi_in,
                    &source_piece->processed_roi_out);

      // search backward from target for a valid cached raster mask
      GList *start_iter = NULL;
      const float *start_data = NULL;
      // the length of start_data, for the final copy to check against rather
      // than trust final_roi. 0 while start_data is the source mask, which is
      // never copied out
      size_t start_floats = 0;

      // find target position so we can walk backward
      GList *target_iter = NULL;
      for(GList *iter = g_list_next(source_iter); iter; iter = g_list_next(iter))
      {
        dt_dev_pixelpipe_iop_t *it_piece = iter->data;
        if(target_module && it_piece->module == target_module)
        {
          target_iter = iter;
          break;
        }
      }

      if(target_iter && _use_mask_cache())
      {
        for(GList *iter = g_list_previous(target_iter); iter != source_iter;
            iter = g_list_previous(iter))
        {
          dt_dev_pixelpipe_iop_t *it_piece = iter->data;
          if(it_piece->module->distort_mask && it_piece->raster_mask_cache.data &&
             !_skip_piece_on_tags(it_piece))
          {
            const dt_hash_t expected =
              _raster_mask_cache_hash(it_piece, source_piece, raster_mask_id);
            if(expected != DT_INVALID_HASH && it_piece->raster_mask_cache.hash == expected)
            {
              start_iter = g_list_next(iter);
              start_data = it_piece->raster_mask_cache.data;
              start_floats = it_piece->raster_mask_cache.size / sizeof(float);
              final_roi = &it_piece->raster_mask_cache.roi;
              dt_print_pipe(DT_DEBUG_MASKS | DT_DEBUG_PIPE | DT_DEBUG_VERBOSE,
                            "raster mask cache hit",
                            piece->pipe,
                            it_piece->module,
                            DT_DEVICE_NONE,
                            NULL,
                            NULL,
                            "");
              break;
            }
          }
        }
      }

      // if no cache hit, start from the source
      if(!start_iter)
      {
        start_iter = g_list_next(source_iter);
        start_data = raster_mask;
        start_floats = 0;
      }

      // walk forward using ping-pong buffers
      int buf_idx = 0;
      const float *inmask = start_data;
      size_t inmask_floats = start_floats;

      for(GList *iter = start_iter; iter; iter = g_list_next(iter))
      {
        dt_dev_pixelpipe_iop_t *it_piece = iter->data;
        if(!_skip_piece_on_tags(it_piece))
        {
          if(it_piece->module->distort_mask && !_empty_finalscale(it_piece))
          {
            dt_iop_roi_t *roi = &it_piece->processed_roi_in;
            dt_iop_roi_t *roo = &it_piece->processed_roi_out;
            const size_t num_floats = (size_t)roo->width * roo->height;

            float *out = _ensure_distort_buf(piece->pipe, buf_idx, num_floats);
            if(!out)
            {
              dt_print_pipe(DT_DEBUG_ALWAYS,
                            "no distort raster mask",
                            piece->pipe,
                            it_piece->module,
                            DT_DEVICE_NONE,
                            roi,
                            roo,
                            "skipped transforming mask due to lack of memory");
              goto failure;
            }

            dt_print_pipe(DT_DEBUG_MASKS | DT_DEBUG_PIPE | DT_DEBUG_VERBOSE,
                          "distort raster mask",
                          piece->pipe,
                          it_piece->module,
                          DT_DEVICE_NONE,
                          roi,
                          roo);

            it_piece->module->distort_mask(it_piece->module, it_piece, inmask, out, roi, roo);

            // cache at this geometric boundary
            _update_raster_mask_cache(it_piece, out, roo, source_piece, raster_mask_id);

            inmask = out;
            inmask_floats = piece->pipe->mask_distort_buf_size[buf_idx] / sizeof(float);
            final_roi = roo;
            buf_idx = 1 - buf_idx;
          }
          else if(_distort_piece_roi(it_piece)) goto failure;
        }

        if(target_module && it_piece->module == target_module)
          break;
      }

      // Any data that does not come from the source module's raster_masks
      // table (ping-pong buffers and cached intermediate masks) has its
      // lifetime managed by the pixelpipe, so we must not hand it out
      // directly. Allocate our own copy and flag it via free_mask so the
      // caller knows to free it.
      if(inmask != raster_mask)
      {
        const size_t num_floats = (size_t)final_roi->width * final_roi->height;

        /* final_roi and inmask are set together above, so this should hold.
           Check it anyway rather than read past the end of the buffer, and log
           both sizes if it ever fails
        */
        if(num_floats > inmask_floats)
        {
          dt_print_pipe(DT_DEBUG_ALWAYS,
                        "RASTER BUFFER TOO SMALL",
                        piece->pipe, target_module, DT_DEVICE_NONE, NULL, final_roi,
                        "from module `%s%s', mask holds %zu floats, roi wants %zu",
                        raster_mask_source->op, dt_iop_get_instance_id(raster_mask_source),
                        inmask_floats, num_floats);
          goto failure;
        }

        float *result = dt_iop_image_alloc(final_roi->width, final_roi->height, 1);
        if(result)
        {
          dt_iop_image_copy(result, inmask, num_floats);
          raster_mask = result;
          *free_mask = TRUE;
        }
        else
          goto failure;
      }
    }
  }

  const gboolean correct = (target_module == NULL)
                        || (piece->processed_roi_out.width == final_roi->width
                             && piece->processed_roi_out.height == final_roi->height);

  dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_MASKS,
                correct ? "got raster mask" : "RASTER SIZE MISMATCH",
                piece->pipe, target_module, DT_DEVICE_NONE, NULL, NULL,
                "from module `%s%s'%s %ix%i",
                raster_mask_source->op, dt_iop_get_instance_id(raster_mask_source),
                *free_mask ? ", distorted to" : "",
                final_roi->width, final_roi->height);

  if(correct)
    return raster_mask;

failure:
  if(*free_mask)
  {
    dt_free_align(raster_mask);
    *free_mask = FALSE;
  }
  return NULL;
}

void dt_dev_clear_scharr_mask(dt_dev_pixelpipe_t *pipe)
{
  if(pipe->scharr.data) dt_free_align(pipe->scharr.data);
  memset(&pipe->scharr, 0, sizeof(dt_dev_detail_mask_t));

  // invalidate all per-piece mask caches since the source data is gone
  for(GList *iter = pipe->nodes; iter; iter = g_list_next(iter))
  {
    dt_dev_pixelpipe_iop_t *piece = iter->data;
    _clear_piece_mask_caches(piece);
  }
}

gboolean dt_dev_write_scharr_mask(dt_dev_pixelpipe_iop_t *piece,
                                  float *const restrict src,
                                  const dt_iop_roi_t *const roi,
                                  const gboolean rawmode)
{
  dt_dev_pixelpipe_t *p = piece->pipe;
  dt_dev_clear_scharr_mask(p);
  if(p->tiling) goto error;

  float *mask = dt_masks_calc_scharr_mask(p, src, roi->width, roi->height, rawmode);
  if(!mask) goto error;

  p->scharr.data = mask;
  p->scharr.size = sizeof(float) * roi->width * roi->height;
  memcpy(&p->scharr.roi, roi, sizeof(dt_iop_roi_t));

  p->scharr.hash = dt_hash(DT_INITHASH, &p->scharr.roi, sizeof(dt_iop_roi_t));

  dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_VERBOSE, "write scharr mask CPU",
                p, NULL, DT_DEVICE_CPU, roi, NULL);
  return FALSE;

 error:
  dt_print_pipe(DT_DEBUG_ALWAYS,
                "couldn't write scharr mask CPU",
                p, NULL, DT_DEVICE_CPU, roi, NULL);
  return TRUE;
}

#ifdef HAVE_OPENCL
int dt_dev_write_scharr_mask_cl(dt_dev_pixelpipe_iop_t *piece,
                                const cl_mem in,
                                const dt_iop_roi_t *const roi,
                                const gboolean rawmode)
{
  dt_dev_pixelpipe_t *p = piece->pipe;
  dt_dev_clear_scharr_mask(p);

  if(p->tiling)
    return DT_OPENCL_PROCESS_CL;

  const int width = roi->width;
  const int height = roi->height;
  const int devid = p->devid;

  cl_mem out = NULL;
  cl_mem tmp = NULL;
  float *mask = NULL;

  cl_int err = DT_OPENCL_SYSMEM_ALLOCATION;
  mask = dt_alloc_align_float((size_t)width * height);
  out = dt_opencl_alloc_device_buffer(devid, sizeof(float) * width * height);
  tmp = dt_opencl_alloc_device_buffer(devid, sizeof(float) * width * height);
  if((mask == NULL) || (tmp == NULL) || (out == NULL)) goto error;

  const gboolean wboff = !p->dsc.temperature.enabled || !rawmode;

  const dt_aligned_pixel_t wb =
      { wboff ? 1.0f : 1.0f / p->dsc.temperature.coeffs[0],
        wboff ? 1.0f : 1.0f / p->dsc.temperature.coeffs[1],
        wboff ? 1.0f : 1.0f / p->dsc.temperature.coeffs[2], 1.0f };

  err = dt_opencl_enqueue_kernel_2d_args(devid, darktable.opencl->blendop->kernel_calc_Y0_mask, width, height,
     CLARG(tmp), CLARG(in), CLARG(width), CLARG(height), CLARG(wb));
  if(err != CL_SUCCESS) goto error;

  err = dt_opencl_enqueue_kernel_2d_args(devid,
     darktable.opencl->blendop->kernel_calc_scharr_mask, width, height,
     CLARG(tmp), CLARG(out), CLARG(width), CLARG(height));
  if(err != CL_SUCCESS) goto error;

  err = dt_opencl_read_buffer_from_device(devid, mask, out,
                                          0, sizeof(float) * width * height, TRUE);
  if(err != CL_SUCCESS) goto error;

  p->scharr.data = mask;
  p->scharr.size = sizeof(float) * width * height;
  memcpy(&p->scharr.roi, roi, sizeof(dt_iop_roi_t));

  p->scharr.hash = dt_hash(DT_INITHASH, &p->scharr.roi, sizeof(dt_iop_roi_t));

  dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_VERBOSE, "write scharr mask CL",
                p, NULL, devid, roi, NULL);

  error:
  if(err != CL_SUCCESS)
  {
    dt_print_pipe(DT_DEBUG_ALWAYS,
                  "couldn't write scharr mask CL", p, NULL, devid, roi, NULL,
                  "%s", cl_errstr(err));
    dt_dev_clear_scharr_mask(p);
  }
  dt_opencl_release_mem_object(out);
  dt_opencl_release_mem_object(tmp);
  return err;
}
#endif

// this expects a mask prepared by rawprepare or demosaic and distorts it
// through all pipeline modules until target
float *dt_dev_distort_detail_mask(dt_dev_pixelpipe_iop_t *piece,
                                  const float *src,
                                  const dt_iop_module_t *target_module,
                                  const dt_hash_t src_hash)
{
  if(!src) return NULL;

  dt_dev_pixelpipe_t *pipe = piece->pipe;
  const gboolean raw_img = dt_image_is_raw(&pipe->image) || dt_image_is_mono_sraw(&pipe->image);

  // find the source module (demosaic or rawprepare)
  GList *source_iter = NULL;
  for(GList *iter = pipe->nodes; iter; iter = g_list_next(iter))
  {
    const dt_dev_pixelpipe_iop_t *candidate = iter->data;

    if(dt_iop_module_is(candidate->module, "demosaic")
       && candidate->enabled
       && raw_img)
    {
      source_iter = iter;
      break;
    }
    if(dt_iop_module_is(candidate->module, "rawprepare")
       && candidate->enabled
       && !raw_img)
    {
      source_iter = iter;
      break;
    }
  }
  if(!source_iter)
    return NULL;

  // search backward from target for the nearest valid cached detail mask.
  // this avoids re-distorting from the source when an intermediate result is available.
  GList *start_iter = NULL;
  const float *start_data = NULL;
  dt_iop_roi_t *start_roi = NULL;

  // first, find the target piece's position in the list so we can walk backward
  GList *target_iter = NULL;
  for(GList *iter = g_list_next(source_iter); iter; iter = g_list_next(iter))
  {
    dt_dev_pixelpipe_iop_t *it_piece = iter->data;
    if(it_piece->module == target_module)
    {
      target_iter = iter;
      break;
    }
  }

  if(target_iter && _use_mask_cache())
  {
    for(GList *iter = g_list_previous(target_iter); iter != source_iter;
        iter = g_list_previous(iter))
    {
      dt_dev_pixelpipe_iop_t *it_piece = iter->data;
      if(it_piece->module->distort_mask && it_piece->detail_mask_cache.data &&
         !_skip_piece_on_tags(it_piece))
      {
        const dt_hash_t expected = _detail_mask_cache_hash(it_piece);
        if(expected != DT_INVALID_HASH && it_piece->detail_mask_cache.hash == expected
           && it_piece->detail_mask_cache.src_hash == src_hash)
        {
          start_iter = g_list_next(iter);
          start_data = it_piece->detail_mask_cache.data;
          start_roi = &it_piece->detail_mask_cache.roi;
          dt_print_pipe(DT_DEBUG_MASKS | DT_DEBUG_PIPE | DT_DEBUG_VERBOSE,
                        "detail mask cache hit",
                        pipe,
                        it_piece->module,
                        DT_DEVICE_NONE,
                        NULL,
                        NULL,
                        "");
          break;
        }
      }
    }
  }

  // if no cache hit, start from the source (scharr data)
  if(!start_iter)
  {
    start_iter = source_iter;
    start_data = src;
    start_roi = &pipe->scharr.roi;
  }

  // walk forward using ping-pong buffers
  int buf_idx = 0;
  const float *inmask = start_data;
  dt_iop_roi_t *final_roi = start_roi;
  for(GList *iter = start_iter; iter; iter = g_list_next(iter))
  {
    dt_dev_pixelpipe_iop_t *it_piece = iter->data;
    if(!_skip_piece_on_tags(it_piece))
    {
      if(it_piece->module->distort_mask && !_empty_finalscale(it_piece))
      {
        dt_iop_roi_t *roi = &it_piece->processed_roi_in;
        dt_iop_roi_t *roo = &it_piece->processed_roi_out;
        const size_t num_floats = (size_t)roo->width * roo->height;

        float *out = _ensure_distort_buf(pipe, buf_idx, num_floats);
        if(!out)
          goto failure;

        dt_print_pipe(DT_DEBUG_MASKS | DT_DEBUG_PIPE | DT_DEBUG_VERBOSE,
                      "distort detail mask",
                      pipe,
                      it_piece->module,
                      DT_DEVICE_NONE,
                      roi,
                      roo);

        it_piece->module->distort_mask(it_piece->module, it_piece, inmask, out, roi, roo);

        // cache this intermediate result at the geometric boundary
        _update_detail_mask_cache(it_piece, out, roo, src_hash);

        inmask = out;
        final_roi = roo;
        buf_idx = 1 - buf_idx;
      }
      else
      {
        _distort_piece_roi(it_piece);
      }

      if(it_piece->module == target_module)
        break;
    }
  }

  const gboolean correct = piece->processed_roi_out.width == final_roi->width &&
                           piece->processed_roi_out.height == final_roi->height;

  dt_print_pipe(DT_DEBUG_MASKS | DT_DEBUG_PIPE,
                correct ? "got detail mask" : "DETAIL SIZE MISMATCH",
                pipe, target_module, DT_DEVICE_NONE, NULL, NULL,
                "from (%ix%i) distorted to (%ix%i)",
                pipe->scharr.roi.width, pipe->scharr.roi.height,
                final_roi->width, final_roi->height);

  if(!correct)
    goto failure;

  // return a freshly allocated copy — caller owns it, ping-pong bufs are reused
  {
    const size_t num_floats = (size_t)final_roi->width * final_roi->height;
    float *result = dt_iop_image_alloc(final_roi->width, final_roi->height, 1);
    if(result)
      dt_iop_image_copy(result, inmask, num_floats);
    return result;
  }

failure:
  return NULL;
}

dt_hash_t dt_dev_pixelpipe_piece_hash(dt_dev_pixelpipe_iop_t *piece,
                                      const dt_iop_roi_t *roi,
                                      const gboolean include)
{
  return dt_dev_pixelpipe_cache_hash(roi, piece->pipe, piece->module->position - (include ? 0 : 1));
}


// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
