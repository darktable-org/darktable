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

#include "common/gdk_event_utils.h"

#include "develop/imageop.h"
#include "bauhaus/bauhaus.h"
#include "common/collection.h"
#include "common/debug.h"
#include "common/dtpthread.h"
#include "common/exif.h"
#include "common/history.h"
#include "common/imagebuf.h"
#include "common/interpolation.h"
#include "common/iop_group.h"
#include "common/module.h"
#include "common/opencl.h"
#include "common/presets.h"
#include "common/usermanual_url.h"
#include "control/control.h"
#include "develop/blend.h"
#include "develop/develop.h"
#include "develop/format.h"
#include "develop/masks.h"
#include "develop/tiling.h"
#include "dtgtk/button.h"
#include "dtgtk/expander.h"
#include "dtgtk/gradientslider.h"
#include "dtgtk/icon.h"
#include "gui/accelerators.h"
#include "gui/color_picker_proxy.h"
#include "gui/drag_and_drop.h"
#include "gui/gtk.h"
#include "gui/guides.h"
#include "gui/presets.h"
#include "gui/splash.h"
#include "imageio/imageio_rawspeed.h"
#include "libs/modulegroups.h"

#include <glib-2.0/gio/gio.h>
#include <gtk/gtk.h>

#ifdef GDK_WINDOWING_QUARTZ
#include "osx/osx.h"
#endif

#include <assert.h>
#include <gmodule.h>
#include <math.h>
#include <complex.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

typedef struct dt_iop_gui_simple_callback_t
{
  dt_iop_module_t *self;
  int index;
} dt_iop_gui_simple_callback_t;

typedef struct dt_iop_gui_multi_show_t
{
  gboolean close, up, down, new;
} dt_iop_gui_multi_show_t;

static void _gui_copy_callback(GSimpleAction *action, GVariant *parameter, gpointer user_data);
static void _gui_duplicate_callback(GSimpleAction *action, GVariant *parameter, gpointer user_data);
static void _gui_moveup_callback(GSimpleAction *action, GVariant *parameter, gpointer user_data);
static void _gui_movedown_callback(GSimpleAction *action, GVariant *parameter, gpointer user_data);
static void _gui_delete_callback(GSimpleAction *action, GVariant *parameter, gpointer user_data);
static void _gui_rename_callback(GSimpleAction *action, GVariant *parameter, gpointer user_data);

// action entries for the instance menu items
static GActionEntry _instance_action_entries[] = {
  { "new",          _gui_copy_callback,      NULL, NULL },
  { "duplicate",    _gui_duplicate_callback, NULL, NULL },
  { "moveup",       _gui_moveup_callback,    NULL, NULL },
  { "movedown",     _gui_movedown_callback,  NULL, NULL },
  { "delete",       _gui_delete_callback,    NULL, NULL },
  { "rename",       _gui_rename_callback,    NULL, NULL },
};

void dt_iop_load_default_params(dt_iop_module_t *module)
{
  memcpy(module->params, module->default_params, module->params_size);
  dt_develop_blend_colorspace_t cst =
    dt_develop_blend_default_module_blend_colorspace(module);
  dt_develop_blend_init_blend_parameters(module->default_blendop_params, cst);
  dt_iop_commit_blend_params(module, module->default_blendop_params, NULL);
}

static void _iop_modify_roi_in(dt_iop_module_t *self,
                               dt_dev_pixelpipe_iop_t *piece,
                               const dt_iop_roi_t *roi_out,
                               dt_iop_roi_t *roi_in)
{
  *roi_in = *roi_out;
}

static void _iop_modify_roi_out(dt_iop_module_t *self,
                                dt_dev_pixelpipe_iop_t *piece,
                                dt_iop_roi_t *roi_out,
                                const dt_iop_roi_t *roi_in)
{
  *roi_out = *roi_in;
}

/* default group for modules which do not implement the
 * default_group() function */
static int default_default_group(void)
{
  return IOP_GROUP_BASIC;
}

/* default flags for modules which does not implement the flags()
 * function */
static int default_flags(void)
{
  return 0;
}

/* default operation tags for modules which does not implement the
 * flags() function */
static int default_operation_tags(void)
{
  return 0;
}

/* default operation tags filter for modules which does not implement
 * the flags() function */
static int default_operation_tags_filter(void)
{
  return 0;
}

static const char **default_description(dt_iop_module_t *self)
{
  return NULL;
}

static const char *default_aliases(void)
{
  return "";
}

static const char *default_deprecated_msg(void)
{
  return NULL;
}

static void default_commit_params(dt_iop_module_t *self,
                                  dt_iop_params_t *params,
                                  dt_dev_pixelpipe_t *pipe,
                                  dt_dev_pixelpipe_iop_t *piece)
{
  memcpy(piece->data, params, self->params_size);
}

static void default_init_pipe(dt_iop_module_t *self,
                              dt_dev_pixelpipe_t *pipe,
                              dt_dev_pixelpipe_iop_t *piece)
{
  piece->data = calloc(1,self->params_size);
}

static void default_cleanup_pipe(dt_iop_module_t *self,
                                 dt_dev_pixelpipe_t *pipe,
                                 dt_dev_pixelpipe_iop_t *piece)
{
  free(piece->data);
}

static void default_cleanup(dt_iop_module_t *module)
{
  g_free(module->params);
  module->params = NULL;
  free(module->default_params);
  module->default_params = NULL;
}

static void default_process(dt_iop_module_t *self,
                            dt_dev_pixelpipe_iop_t *piece,
                            const void *const i,
                            void *const o,
                            const dt_iop_roi_t *const roi_in,
                            const dt_iop_roi_t *const roi_out)
{
  if(roi_in->width <= 1
     || roi_in->height <= 1
     || roi_out->width <= 1
     || roi_out->height <= 1)
    return;

  if(self->process_plain)
    self->process_plain(self, piece, i, o, roi_in, roi_out);
  else
    dt_unreachable_codepath_with_desc(self->op);
}

static dt_introspection_field_t *default_get_introspection_linear(void)
{
  return NULL;
}
static dt_introspection_t *default_get_introspection(void)
{
  return NULL;
}
static void *default_get_p(const void *param, const char *name)
{
  return NULL;
}
static dt_introspection_field_t *default_get_f(const char *name)
{
  return NULL;
}

void dt_iop_default_cleanup(dt_iop_module_t *module)
{
  default_cleanup(module);
}

void dt_iop_default_init(dt_iop_module_t *module)
{
  size_t param_size = module->so->get_introspection()->size;
  module->params_size = param_size;
  module->params = calloc(1, param_size);
  module->default_params = calloc(1, param_size);

  module->default_enabled = FALSE;
  module->has_trouble = FALSE;
  module->gui_data = NULL;
  module->data = NULL;

  dt_introspection_field_t *i = module->so->get_introspection_linear();

  while(i->header.type != DT_INTROSPECTION_TYPE_NONE)
  {
    switch(i->header.type)
    {
    case DT_INTROSPECTION_TYPE_FLOATCOMPLEX:
      *(float complex*)((uint8_t *)module->default_params + i->header.offset) =
        i->FloatComplex.Default;
      break;
    case DT_INTROSPECTION_TYPE_FLOAT:
      *(float*)((uint8_t *)module->default_params + i->header.offset) = i->Float.Default;
      break;
    case DT_INTROSPECTION_TYPE_INT:
      *(int*)((uint8_t *)module->default_params + i->header.offset) = i->Int.Default;
      break;
    case DT_INTROSPECTION_TYPE_UINT:
      *(unsigned int*)((uint8_t *)module->default_params + i->header.offset) =
        i->UInt.Default;
      break;
    case DT_INTROSPECTION_TYPE_USHORT:
      *(unsigned short*)((uint8_t *)module->default_params + i->header.offset) =
        i->UShort.Default;
      break;
    case DT_INTROSPECTION_TYPE_INT8:
      *(int8_t*)((uint8_t *)module->default_params + i->header.offset) = i->Int8.Default;
      break;
    case DT_INTROSPECTION_TYPE_ENUM:
      *(int*)((uint8_t *)module->default_params + i->header.offset) = i->Enum.Default;
      break;
    case DT_INTROSPECTION_TYPE_BOOL:
      *(gboolean*)((uint8_t *)module->default_params + i->header.offset) = i->Bool.Default;
      break;
    case DT_INTROSPECTION_TYPE_CHAR:
      *(char*)((uint8_t *)module->default_params + i->header.offset) = i->Char.Default;
      break;
    case DT_INTROSPECTION_TYPE_OPAQUE:
      memset((uint8_t *)module->default_params + i->header.offset, 0, i->header.size);
      break;
    case DT_INTROSPECTION_TYPE_ARRAY:
      {
        if(i->Array.type == DT_INTROSPECTION_TYPE_CHAR) break;

        size_t element_size = i->Array.field->header.size;
        if(element_size % sizeof(int))
        {
          int8_t *p = (int8_t *)module->default_params + i->header.offset;
          for(size_t c = element_size; c < i->header.size; c++, p++)
            p[element_size] = *p;
        }
        else
        {
          element_size /= sizeof(int);
          const size_t num_ints = i->header.size / sizeof(int);

          int *p = (int *)((uint8_t *)module->default_params + i->header.offset);
          for(size_t c = element_size; c < num_ints; c++, p++)
            p[element_size] = *p;
        }
      }
      break;
    case DT_INTROSPECTION_TYPE_STRUCT:
      // ignore STRUCT; nothing to do
      break;
    default:
      dt_print(DT_DEBUG_PARAMS,
               "[dt_iop_default_init] in `%s' unsupported introspection"
               " type \"%s\" encountered"
               " in (field %s)",
               module->op, i->header.type_name, i->header.field_name);
      break;
    }

    i++;
  }
}

int dt_iop_load_module_so(void *m, const char *libname, const char *module_name)
{
  dt_iop_module_so_t *module = (dt_iop_module_so_t *)m;
  g_strlcpy(module->op, module_name, sizeof(module->op));

#define INCLUDE_API_FROM_MODULE_LOAD "iop_load_module"
#include "iop/iop_api.h"

  if(!module->init)
    module->init = dt_iop_default_init;
  if(!module->modify_roi_in)
    module->modify_roi_in = _iop_modify_roi_in;
  if(!module->modify_roi_out)
    module->modify_roi_out = _iop_modify_roi_out;

  module->process_plain = module->process;
  module->process = default_process;

  module->data = NULL;

  // the introspection api
  module->have_introspection = FALSE;
  if(module->introspection_init)
  {
    if(!module->introspection_init(module, DT_INTROSPECTION_VERSION))
    {
      // set the introspection related fields in module
      module->have_introspection = TRUE;

      if(module->get_p == default_get_p
         || module->get_f == default_get_f
         || module->get_introspection_linear == default_get_introspection_linear
         || module->get_introspection == default_get_introspection)
        goto api_h_error;
    }
    else
      dt_print(DT_DEBUG_ALWAYS,
               "[iop_load_module] failed to initialize introspection for operation `%s'",
               module_name);
  }

  if(module->init_global)
    module->init_global(module);
  return 0;
}

gboolean dt_iop_load_module_by_so(dt_iop_module_t *module,
                                  dt_iop_module_so_t *so,
                                  dt_develop_t *dev)
{
  module->actions = DT_ACTION_TYPE_IOP_INSTANCE;
  module->dev = dev;
  module->widget = NULL;
  module->header = NULL;
  module->off = NULL;
  module->hide_enable_button = FALSE;
  module->has_trouble = FALSE;
  module->request_color_pick = DT_REQUEST_COLORPICK_OFF;
  module->request_histogram = DT_REQUEST_ONLY_IN_GUI;
  module->histogram_stats.bins_count = 0;
  module->histogram_stats.pixels = 0;
  module->multi_priority = 0;
  module->multi_name_hand_edited = FALSE;
  module->iop_order = 0;
  for(int k = 0; k < 3; k++)
  {
    module->picked_color[k] = module->picked_output_color[k] = 0.0f;
    module->picked_color_min[k] = module->picked_output_color_min[k] = 666.0f;
    module->picked_color_max[k] = module->picked_output_color_max[k] = -666.0f;
  }
  module->histogram_cst = IOP_CS_NONE;
  module->histogram = NULL;
  module->histogram_max[0] = module->histogram_max[1] =
    module->histogram_max[2] = module->histogram_max[3] = 0;
  module->histogram_middle_grey = FALSE;
  module->request_mask_display = DT_DEV_PIXELPIPE_DISPLAY_NONE;
  module->suppress_mask = FALSE;
  module->enabled = module->default_enabled = FALSE; // all modules disabled by default.
  g_strlcpy(module->op, so->op, sizeof(module->op));
  module->raster_mask.source.users = g_hash_table_new(NULL, NULL);
  // recursive: the GUI asks whether a source's mask is used while holding its lock
  dt_pthread_recursive_mutex_init(&module->raster_mask.source.users_lock);
  module->raster_mask.source.masks =
    g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
  module->raster_mask.sink.source = NULL;
  module->raster_mask.sink.id = INVALID_MASKID;

  // only reference cached results of dlopen:
  module->module = so->module;
  module->so = so;

#define INCLUDE_API_FROM_MODULE_LOAD_BY_SO
#include "iop/iop_api.h"

  module->version = so->version;
  module->process_plain = so->process_plain;
  module->have_introspection = so->have_introspection;

  module->reset_button = NULL;
  module->presets_button = NULL;
  module->fusion_slider = NULL;

  if(module->dev && module->dev->gui_attached)
  {
    /* set button state */
    char option[1024];
    snprintf(option, sizeof(option), "plugins/darkroom/%s/visible", module->op);
    dt_iop_module_state_t state = IOP_STATE_HIDDEN;
    if(dt_conf_get_bool(option))
    {
      state = IOP_STATE_ACTIVE;
      snprintf(option, sizeof(option), "plugins/darkroom/%s/favorite", module->op);
      if(dt_conf_get_bool(option)) state = IOP_STATE_FAVORITE;
    }
    dt_iop_gui_set_state(module, state);
  }

  module->global_data = so->data;

  // now init the instance:
  module->init(module);

  /* initialize blendop params and default values */
  module->blend_params = calloc(1, sizeof(dt_develop_blend_params_t));
  module->default_blendop_params = calloc(1, sizeof(dt_develop_blend_params_t));
  dt_develop_blend_colorspace_t cst =
    dt_develop_blend_default_module_blend_colorspace(module);
  dt_develop_blend_init_blend_parameters(module->default_blendop_params, cst);
  dt_iop_commit_blend_params(module, module->default_blendop_params, NULL);

  if(module->params_size == 0)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[iop_load_module] `%s' needs to have a params size > 0!", so->op);
    return TRUE; // empty params hurt us in many places, just add a dummy value
  }
  module->enabled = module->default_enabled; // apply (possibly new) default.
  return FALSE;
}

void dt_iop_init_pipe(dt_iop_module_t *module,
                      dt_dev_pixelpipe_t *pipe,
                      dt_dev_pixelpipe_iop_t *piece)
{
  module->init_pipe(module, pipe, piece);
  piece->blendop_data = calloc(1, sizeof(dt_develop_blend_params_t));
}

#if !GTK_CHECK_VERSION(4, 0, 0)
static gboolean _pointer_in_module(const dt_iop_module_t *module)
{
  GdkDevice *const device =
    gdk_seat_get_pointer(gdk_display_get_default_seat(gdk_display_get_default()));
  gint x, y;

  /* gdk_window_get_device_position() returns the window under the device, not
   * a within-bounds test (over the label's event box it returns that window,
   * over the plain header background it returns NULL).  Compare the returned
   * coordinates against the window size instead.
   * GTK3-only: on the GTK4 switch this becomes gdk_surface_get_device_position(). */
  GtkWidget *const header_evb =
    dtgtk_expander_get_header_event_box(DTGTK_EXPANDER(module->expander));
  if(gtk_widget_get_realized(header_evb))
  {
    GdkWindow *const win = gtk_widget_get_window(header_evb);
    gdk_window_get_device_position(win, device, &x, &y, NULL);
    if(x >= 0 && y >= 0
       && x < gdk_window_get_width(win) && y < gdk_window_get_height(win))
      return TRUE;
  }
  GtkWidget *const body_evb =
    dtgtk_expander_get_body_event_box(DTGTK_EXPANDER(module->expander));
  if(gtk_widget_get_realized(body_evb))
  {
    GdkWindow *const win = gtk_widget_get_window(body_evb);
    gdk_window_get_device_position(win, device, &x, &y, NULL);
    if(x >= 0 && y >= 0
       && x < gdk_window_get_width(win) && y < gdk_window_get_height(win))
      return TRUE;
  }
  return FALSE;
}
#endif

// alt or ctrl held over a header arms the rename its click would make (see
// _iop_plugin_header_released), shown by the pointer. GTK sends nothing when a
// modifier alone changes, so a timer watches it, but only while the pointer is
// over the header
static GtkWidget *_rename_cursor_header = NULL; // weak
static guint _rename_cursor_timer = 0;
static gboolean _rename_cursor_inside = FALSE;
static gboolean _rename_cursor_armed = FALSE;

// the clicks that rename a header: alt, and ctrl as its alias
static gboolean _header_rename_click(const GdkModifierType state)
{
  return dt_modifier_is(state, GDK_MOD1_MASK) || dt_modifier_is(state, GDK_CONTROL_MASK);
}

static void _rename_cursor_apply(GtkWidget *header_evb, const gboolean on)
{
#if GTK_CHECK_VERSION(4, 0, 0)
  dt_gui_cursor_set(header_evb, on ? "text" : NULL, "iop/rename");
#else
  dt_gui_cursor_apply(header_evb, on ? dt_gui_cursor_rename(header_evb) : NULL);
#endif
}

static gboolean _rename_cursor_poll(gpointer data)
{
  GtkWidget *evb = _rename_cursor_header;
  const gboolean want = evb && _rename_cursor_inside
                        && _header_rename_click(dt_key_modifier_state());
  if(evb && want != _rename_cursor_armed)
  {
    _rename_cursor_apply(evb, want);
    _rename_cursor_armed = want;
  }
  if(evb && _rename_cursor_inside) return G_SOURCE_CONTINUE;

  if(evb) g_object_remove_weak_pointer(G_OBJECT(evb), (gpointer *)&_rename_cursor_header);
  _rename_cursor_header = NULL;
  _rename_cursor_armed = FALSE;
  _rename_cursor_timer = 0;
  return G_SOURCE_REMOVE;
}

static void _header_rename_cursor_enter(GtkEventControllerMotion *controller,
                                        gdouble x,
                                        gdouble y,
                                        dt_iop_module_t *module)
{
  GtkWidget *evb = dt_gui_get_widget(controller);
  _rename_cursor_inside = TRUE;
  if(_rename_cursor_header != evb)
  {
    // another header: the old one's timer, if it has not ended yet, serves this one
    if(_rename_cursor_header)
    {
      if(_rename_cursor_armed) _rename_cursor_apply(_rename_cursor_header, FALSE);
      g_object_remove_weak_pointer(G_OBJECT(_rename_cursor_header), (gpointer *)&_rename_cursor_header);
    }
    _rename_cursor_armed = FALSE;
    _rename_cursor_header = evb;
    g_object_add_weak_pointer(G_OBJECT(evb), (gpointer *)&_rename_cursor_header);
  }
  if(!_rename_cursor_timer) _rename_cursor_timer = g_timeout_add(80, _rename_cursor_poll, NULL);
}

static void _header_rename_cursor_leave(GtkEventControllerMotion *controller,
                                        dt_iop_module_t *module)
{
#if !GTK_CHECK_VERSION(4, 0, 0)
  // a crossing to a child of the header (a button, the label) is not leaving it
  GtkWidget *evb = dt_gui_get_widget(controller);
  GdkDevice *const device =
    gdk_seat_get_pointer(gdk_display_get_default_seat(gdk_display_get_default()));
  GdkWindow *const win = gtk_widget_get_realized(evb) ? gtk_widget_get_window(evb) : NULL;
  gint x, y;
  if(win)
  {
    gdk_window_get_device_position(win, device, &x, &y, NULL);
    if(x >= 0 && y >= 0 && x < gdk_window_get_width(win) && y < gdk_window_get_height(win))
      return;
  }
#endif
  _rename_cursor_inside = FALSE;
}

static void _header_enter_notify_callback(GtkEventControllerMotion *controller,
                                          gdouble x,
                                          gdouble y,
                                          gpointer user_data)
{
  darktable.control->element = GPOINTER_TO_INT(user_data);
}

static void _header_motion_notify_show_callback(GtkEventControllerMotion *controller,
                                                gdouble x,
                                                gdouble y,
                                                dt_iop_module_t *module)
{
  darktable.control->element = DT_ACTION_ELEMENT_SHOW;

  /* entering another module's header generates no usable leave for the
   * previous one: the leave crossing's position is still within the old
   * module's bounds, so the position check in the hide callback cannot hide
   * it.  Hide the previously shown buttons here instead. */
  if(darktable.develop->header_buttons_module && darktable.develop->header_buttons_module != module
     && g_list_find(darktable.develop->iop, darktable.develop->header_buttons_module))
    dt_iop_show_hide_header_buttons(darktable.develop->header_buttons_module, NULL, FALSE, FALSE);
  darktable.develop->header_buttons_module = module;

  dt_iop_show_hide_header_buttons(module, NULL, TRUE, FALSE);
}

static void _header_motion_notify_hide_callback(GtkEventControllerMotion *controller,
                                                dt_iop_module_t *module)
{
#if !GTK_CHECK_VERSION(4, 0, 0)
  /* GTK3-only: the motion controller fires leave for every crossing,
   * including inferior ones (pointer moving to a child button) and the
   * synthetic ones a menu popup/close generates.  Only hide when the pointer
   * has really left the module.
   * GTK4: compiled out -- GtkEventControllerMotion only emits leave for real
   * widget crossings there. */
  if(_pointer_in_module(module)) return;
#endif
  dt_iop_show_hide_header_buttons(module, NULL, FALSE, FALSE);
}

static void _gui_delete_callback(GSimpleAction *action,
                                 GVariant *parameter,
                                 gpointer user_data)
{
  dt_iop_module_t *module = (dt_iop_module_t *)user_data;
  dt_develop_t *dev = module->dev;

  // we search another module with the same base
  // we want the next module if any or the previous one
  GList *modules = module->dev->iop;
  dt_iop_module_t *next = NULL;
  gboolean find = FALSE;
  while(modules)
  {
    dt_iop_module_t *mod = modules->data;
if(mod == module)
    {
      find = TRUE;
      if(next) break;
    }
    else if(mod->instance == module->instance)
    {
      next = mod;
      if(find) break;
    }
    modules = g_list_next(modules);
  }
  if(!next) return; // what happened ???

  if(dev->gui_attached)
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_HISTORY_WILL_CHANGE);

  // we must pay attention if priority is 0
  const gboolean is_zero = (module->multi_priority == 0);

  // we set the focus to the other instance
  dt_iop_gui_set_expanded(next, TRUE, FALSE);
  dt_iop_request_focus(next);

  DT_ENTER_GUI_UPDATE();

  // GUI teardown destroys data and a mutex that commit_params()/process()
  // may use. Stop every screen pipe and keep them locked until the module is
  // removed from develop state and all pipe topologies are marked for rebuild.
  dt_dev_pixelpipe_stop_and_lock_all(dev);

  // we remove the plugin effectively
  if(!dt_iop_is_hidden(module))
  {
    gtk_widget_grab_focus(dt_ui_center(darktable.gui->ui));
    dt_iop_gui_cleanup_module(module);
  }

  // we remove all references in the history stack and dev->iop
  // this will inform that a module has been removed from history
  // we do it here so we have the multi_priorities to reconstruct
  // de deleted module if the user undo it
  dt_dev_module_remove(dev, module);

  // if module was priority 0, then we set next to priority 0
  if(is_zero)
  {
    // we want the first one in history
    dt_iop_module_t *first = NULL;
    GList *history = dev->history;
    while(history)
    {
      dt_dev_history_item_t *hist = history->data;
      if(hist->module->instance == module->instance && hist->module != module)
      {
        first = hist->module;
        break;
      }
      history = g_list_next(history);
    }
    if(first == NULL) first = next;

    // we set priority of first to 0
    dt_iop_update_multi_priority(first, 0);

    // we change this in the history stack too
    for(history = dev->history; history; history = g_list_next(history))
    {
      dt_dev_history_item_t *hist = history->data;
      if(hist->module == first) hist->multi_priority = 0;
    }
  }

  // we save the current state of history (with the new multi_priorities)
  if(dev->gui_attached)
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_HISTORY_CHANGE);

  // rebuild the accelerators (to point to an extant module)
  dt_iop_connect_accels_multi(module->so);

  dt_action_cleanup_instance_iop(module);

  // don't delete the module, a pipe may still need it
  dev->alliop = g_list_append(dev->alliop, module);

  dt_dev_pixelpipe_rebuild(dev);

  dt_dev_pixelpipe_unlock_all(dev);

  /* redraw */
  dt_control_queue_redraw_center();

  DT_LEAVE_GUI_UPDATE();
}dt_iop_module_t *dt_iop_gui_get_previous_visible_module(const dt_iop_module_t *module)
{
  dt_iop_module_t *prev = NULL;

  for(GList *modules = module->dev->iop;
      modules;
      modules = g_list_next(modules))
  {
    dt_iop_module_t *mod = modules->data;
    if(mod == module)
    {
      break;
    }
    else
    {
      // only for visible modules
      GtkWidget *expander = mod->expander;
      if(expander && gtk_widget_is_visible(expander))
      {
        prev = mod;
      }
    }
  }
  return prev;
}

dt_iop_module_t *dt_iop_gui_get_next_visible_module(const dt_iop_module_t *module)
{
  dt_iop_module_t *next = NULL;

  for(const GList *modules = g_list_last(module->dev->iop);
      modules;
      modules = g_list_previous(modules))
  {
    dt_iop_module_t *mod = modules->data;
    if(mod == module)
    {
      break;
    }
    else
    {
      // only for visible modules
      GtkWidget *expander = mod->expander;
      if(expander && gtk_widget_is_visible(expander))
      {
        next = mod;
      }
    }
  }
  return next;
}

static void _gui_movedown_callback(GSimpleAction *action,
                                   GVariant *parameter,
                                   gpointer user_data)
{
  dt_iop_module_t *module = (dt_iop_module_t *)user_data;
  dt_ioppr_check_iop_order(module->dev, 0, "dt_iop_gui_movedown_callback begin");

  // we need to place this module right before the previous
  dt_iop_module_t *prev = dt_iop_gui_get_previous_visible_module(module);
  if(!prev) return;

  const int moved = dt_ioppr_move_iop_before(module->dev, module, prev);
  if(!moved) return;

  // we move the headers
  GValue gv = { 0, { { 0 } } };
  g_value_init(&gv, G_TYPE_INT);
  gtk_container_child_get_property(
      GTK_CONTAINER(dt_ui_get_container(darktable.gui->ui,
                                        DT_UI_CONTAINER_PANEL_RIGHT_CENTER)),
      prev->expander,
      "position", &gv);
  gtk_box_reorder_child(dt_ui_get_container(darktable.gui->ui,
                                            DT_UI_CONTAINER_PANEL_RIGHT_CENTER),
                        module->expander, g_value_get_int(&gv));

  dt_dev_add_history_item(prev->dev, module, TRUE);

  dt_ioppr_check_iop_order(module->dev, 0, "dt_iop_gui_movedown_callback end");

  // rebuild the accelerators
  dt_iop_connect_accels_multi(module->so);

  dt_dev_pixelpipe_rebuild(module->dev);

  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MODULE_MOVED);
}

static void _gui_moveup_callback(GSimpleAction *action,
                                 GVariant *parameter,
                                 gpointer user_data)
{
  dt_iop_module_t *module = (dt_iop_module_t *)user_data;
  dt_ioppr_check_iop_order(module->dev, 0, "dt_iop_gui_moveup_callback begin");

  // we need to place this module right after the next one
  dt_iop_module_t *next = dt_iop_gui_get_next_visible_module(module);
  if(!next) return;

  const int moved = dt_ioppr_move_iop_after(module->dev, module, next);
  if(!moved) return;

  // we move the headers
  GValue gv = { 0, { { 0 } } };
  g_value_init(&gv, G_TYPE_INT);
  gtk_container_child_get_property(
      GTK_CONTAINER(dt_ui_get_container(darktable.gui->ui,
                                        DT_UI_CONTAINER_PANEL_RIGHT_CENTER)),
      next->expander,
      "position", &gv);

  gtk_box_reorder_child(dt_ui_get_container(darktable.gui->ui,
                                            DT_UI_CONTAINER_PANEL_RIGHT_CENTER),
                        module->expander, g_value_get_int(&gv));

  dt_dev_add_history_item(next->dev, module, TRUE);

  dt_ioppr_check_iop_order(module->dev, 0, "dt_iop_gui_moveup_callback end");

  // rebuild the accelerators
  dt_iop_connect_accels_multi(module->so);

  dt_dev_pixelpipe_rebuild(next->dev);

  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MODULE_MOVED);
}

dt_iop_module_t *dt_iop_gui_duplicate(dt_iop_module_t *base,
                                      const gboolean copy_params)
{
  // make sure the duplicated module appears in the history
  dt_dev_add_history_item(base->dev, base, FALSE);

  // first we create the new module
  DT_ENTER_GUI_UPDATE();
  dt_iop_module_t *module = dt_dev_module_duplicate(base->dev, base);
  DT_LEAVE_GUI_UPDATE();
  if(!module) return NULL;

  // what is the position of the module in the pipe ?
  GList *modules = module->dev->iop;
  int pos_module = 0;
  int pos_base = 0;
  int pos = 0;

  while(modules)
  {
    dt_iop_module_t *mod = modules->data;
    if(mod == module)
      pos_module = pos;
    else if(mod == base)
      pos_base = pos;
    modules = g_list_next(modules);
    pos++;
  }

  // we set the gui part of it
  /* initialize gui if iop have one defined */
  if(!dt_iop_is_hidden(module))
  {
    // make sure gui_init and reload defaults is called safely
    dt_iop_gui_init(module);

    /* add module to right panel */
    dt_iop_gui_set_expander(module);
    GValue gv = { 0, { { 0 } } };
    g_value_init(&gv, G_TYPE_INT);
    gtk_container_child_get_property(
        GTK_CONTAINER(dt_ui_get_container(darktable.gui->ui,
                                          DT_UI_CONTAINER_PANEL_RIGHT_CENTER)),
        base->expander, "position", &gv);
    gtk_box_reorder_child(dt_ui_get_container(darktable.gui->ui,
                                              DT_UI_CONTAINER_PANEL_RIGHT_CENTER),
                          module->expander,
                          g_value_get_int(&gv) + pos_base - pos_module + 1);
    dt_iop_gui_set_expanded(module, TRUE, FALSE);

    dt_iop_reload_defaults(module); // some modules like profiled
                                    // denoise update the gui in
                                    // reload_defaults

    if(copy_params)
    {
      memcpy(module->params, base->params, module->params_size);
      if(module->flags() & IOP_FLAGS_SUPPORTS_BLENDING)
      {
        dt_iop_commit_blend_params(module, base->blend_params, NULL);
        if(dt_is_valid_maskid(base->blend_params->mask_id)
           || dt_is_valid_maskid(base->blend_params->blend_mask_id))
        {
          module->blend_params->mask_id = NO_MASKID;
          module->blend_params->blend_mask_id = NO_MASKID;
          dt_masks_iop_use_same_as(module, base);
        }
      }
    }

    // we save the new instance creation
    dt_dev_add_history_item(module->dev, module, TRUE);

    dt_iop_gui_update_blending(module);
  }

  if(dt_conf_get_bool("darkroom/ui/single_module"))
  {
    dt_iop_gui_set_expanded(base, FALSE, TRUE);
    dt_iop_gui_set_expanded(module, TRUE, TRUE);
  }

  // and we refresh the pipe
  dt_iop_request_focus(module);

  if(module->dev->gui_attached)
  {
    dt_dev_pixelpipe_rebuild(module->dev);
  }

  /* update ui to new parameters */
  dt_iop_gui_update(module);

  dt_dev_modulegroups_update_visibility(darktable.develop);

  return module;
}

void dt_iop_gui_delete(dt_iop_module_t *module)
{
  _gui_delete_callback(NULL, NULL, module);
}

static void _gui_copy_callback(GSimpleAction *action,
                               GVariant *parameter,
                               gpointer user_data)
{
  dt_iop_module_t *base = (dt_iop_module_t *) user_data;
  dt_iop_module_t *module = dt_iop_gui_duplicate(base, FALSE);

  /* setup key accelerators */
  dt_iop_connect_accels_multi(base->so);

  if(dt_conf_get_bool("darkroom/ui/rename_new_instance"))
    dt_iop_gui_rename_module(module);
}

static void _gui_duplicate_callback(GSimpleAction *action,
                                    GVariant *parameter,
                                    gpointer user_data)
{
  dt_iop_module_t *base = (dt_iop_module_t *)user_data;
  dt_iop_module_t *module = dt_iop_gui_duplicate(base, TRUE);

  /* setup key accelerators */
  dt_iop_connect_accels_multi(base->so);

  if(dt_conf_get_bool("darkroom/ui/rename_new_instance"))
    dt_iop_gui_rename_module(module);
}

static gboolean _rename_module_key_pressed(GtkEventControllerKey *controller,
                                           guint keyval,
                                           guint keycode,
                                           GdkModifierType state,
                                           dt_iop_module_t *module);

// enter and escape end the rename themselves (_rename_module_key_pressed),
// and destroying the entry then takes the focus away from it as well
static void _rename_module_focus_out(GtkEventController *controller,
                                     dt_iop_module_t *module)
{
  GtkWidget *entry = dt_gui_get_widget(controller);
  if(g_object_get_data(G_OBJECT(entry), "done")) return;
  g_object_set_data(G_OBJECT(entry), "done", GINT_TO_POINTER(TRUE));

  if(gtk_entry_get_text_length(GTK_ENTRY(entry)) > 0)
  {
    // name is not empty, set new multi_name only if changed
    // ensure we keep the built-in as-is

    const gchar *name = gtk_entry_get_text(GTK_ENTRY(entry));
    gchar *current_name = dt_util_localize_segmented_name(module->multi_name, FALSE);

    if(g_strcmp0(current_name, name) != 0)
    {
      dt_iop_update_multi_name(module, name, TRUE, TRUE, TRUE);
    }
    g_free(current_name);
  }
  else
  {
    dt_iop_update_multi_name(module, "", FALSE, FALSE, TRUE);
  }

  // make sure we write history & xmp to ensure that the new module name
  // gets recorded into the XMP and won't be lost in case of crash.
  dt_dev_write_history(darktable.develop);
  dt_image_synch_xmp(darktable.develop->image_storage.id);

  gtk_widget_show(module->instance_name);
  gtk_widget_destroy(entry);
  dt_iop_show_hide_header_buttons(module, NULL, TRUE, FALSE); // after removing entry
  dt_iop_gui_update_header(module);
  dt_masks_group_update_name(module);
}

static void _rename_module_resize(GtkWidget *entry,
                                  gpointer user)
{
  int width = 0;
  GtkBorder padding;

  pango_layout_get_pixel_size(gtk_entry_get_layout(GTK_ENTRY(entry)), &width, NULL);
  gtk_style_context_get_padding(gtk_widget_get_style_context (entry),
                                gtk_widget_get_state_flags (entry),
                                &padding);
  gtk_widget_set_size_request(entry, width + padding.left + padding.right + 1, -1);
}

void dt_iop_gui_rename_module(dt_iop_module_t *module)
{
  GtkWidget *focused = gtk_container_get_focus_child(GTK_CONTAINER(module->header));
  if(focused && GTK_IS_ENTRY(focused)) return;

  GtkWidget *entry = gtk_entry_new();

  gtk_widget_set_name(entry, "iop-panel-label");
  gtk_entry_set_width_chars(GTK_ENTRY(entry), 0);
  gtk_entry_set_max_length(GTK_ENTRY(entry), sizeof(module->multi_name) - 1);

  gchar *name = dt_util_localize_segmented_name(module->multi_name, FALSE);
  gtk_entry_set_text(GTK_ENTRY(entry),
                     strcmp(module->multi_name, "0")
                     || module->multi_priority > 0
                     || module->multi_name_hand_edited
                       ? name
                       : "");
  g_free(name);

  //  hide module instance name as we need the space for the entry
  gtk_widget_hide(module->instance_name);

  gtk_widget_add_events(entry, GDK_FOCUS_CHANGE_MASK);
  dt_gui_connect_key(entry, _rename_module_key_pressed, module);
  dt_gui_connect_focus(entry, NULL, _rename_module_focus_out, module);
  g_signal_connect(entry, "style-updated",
                   G_CALLBACK(_rename_module_resize), module);
  g_signal_connect(entry, "changed",
                   G_CALLBACK(_rename_module_resize), module);
  dt_gui_connect_motion(entry, NULL, _header_enter_notify_callback, NULL,
                        GINT_TO_POINTER(DT_ACTION_ELEMENT_SHOW));

  dt_iop_show_hide_header_buttons(module, NULL, FALSE, TRUE); // before adding entry
  gtk_box_pack_start(GTK_BOX(module->header), entry, TRUE, TRUE, 0);
  gtk_widget_show(entry);
  gtk_widget_grab_focus(entry);
}

static void _gui_rename_callback(GSimpleAction *action,
                                 GVariant *parameter,
                                 gpointer user_data)
{
  dt_iop_module_t *module = (dt_iop_module_t *)user_data;
  dt_iop_gui_rename_module(module);
}

static void _get_multi_show(dt_iop_module_t *module,
                            dt_iop_gui_multi_show_t *multi_show)
{
  dt_develop_t *dev = darktable.develop;

  // We count the number of other instances
  int nb_instances = 0;
  for(GList *modules = dev->iop; modules; modules = g_list_next(modules))
  {
    dt_iop_module_t *mod = modules->data;

    if(mod->instance == module->instance) nb_instances++;
  }

  dt_iop_module_t *mod_prev = dt_iop_gui_get_previous_visible_module(module);
  dt_iop_module_t *mod_next = dt_iop_gui_get_next_visible_module(module);

  const gboolean move_next =
    (mod_next && mod_next->iop_order != INT_MAX)
    ? dt_ioppr_check_can_move_after_iop(dev->iop, module, mod_next)
    : -1.0;
  const gboolean move_prev =
    (mod_prev && mod_prev->iop_order != INT_MAX)
    ? dt_ioppr_check_can_move_before_iop(dev->iop, module, mod_prev)
    : -1.0;

  multi_show->new = !(module->flags() & IOP_FLAGS_ONE_INSTANCE);
  multi_show->close = (nb_instances > 1);
  if(mod_next)
    multi_show->up = move_next;
  else
    multi_show->up = 0;
  if(mod_prev)
    multi_show->down = move_prev;
  else
    multi_show->down = 0;
}

static void _gui_multiinstance_callback(GtkButton *button,
                                        dt_iop_module_t *module)
{
  dt_iop_gui_multi_show_t multi_show;
  _get_multi_show(module, &multi_show);

  GMenu *menu = g_menu_new();

  g_menu_append(menu, _("new instance"), "instances.new");
  g_menu_append(menu, _("duplicate instance"), "instances.duplicate");
  g_menu_append(menu, _("move up"), "instances.moveup");
  g_menu_append(menu, _("move down"), "instances.movedown");
  g_menu_append(menu, _("delete this instance"), "instances.delete");

  GMenu *section = g_menu_new();
  g_menu_append(section, _("rename"), "instances.rename");
  g_menu_append_section(menu, NULL, G_MENU_MODEL(section));
  g_object_unref(section);
  
  GActionGroup *action_group = gtk_widget_get_action_group(GTK_WIDGET(button), "instances");
  GAction *action;

  action = g_action_map_lookup_action (G_ACTION_MAP(action_group), "new");
  g_simple_action_set_enabled(G_SIMPLE_ACTION(action), multi_show.new);

  action = g_action_map_lookup_action (G_ACTION_MAP(action_group), "duplicate");
  g_simple_action_set_enabled(G_SIMPLE_ACTION(action), multi_show.new);

  action = g_action_map_lookup_action (G_ACTION_MAP(action_group), "moveup");
  g_simple_action_set_enabled(G_SIMPLE_ACTION(action), multi_show.up);

  action = g_action_map_lookup_action (G_ACTION_MAP(action_group), "movedown");
  g_simple_action_set_enabled(G_SIMPLE_ACTION(action), multi_show.down);

  action = g_action_map_lookup_action (G_ACTION_MAP(action_group), "delete");
  g_simple_action_set_enabled(G_SIMPLE_ACTION(action), multi_show.close);

  // popup the menu
  GtkWidget *popover_menu = dt_gui_popover_menu_from_model(GTK_WIDGET(button), menu);
  g_object_unref(menu);
  gtk_popover_popup(GTK_POPOVER(popover_menu));

  // make sure the button is deactivated now that the menu is opened
  if(button)
    dtgtk_button_set_active(DTGTK_BUTTON(button), FALSE);
}

static void _gui_off_button_clicked(GtkGestureSingle *gesture,
                                    gint n_press,
                                    gdouble x,
                                    gdouble y,
                                    dt_iop_module_t *module)
{
  if(module->operation_tags() & IOP_TAG_DISTORT)
  {
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_DISTORT);
  }

  if(!DT_IN_GUI_UPDATE() && (dt_key_modifier_state() & GDK_CONTROL_MASK))
  {
    dt_iop_request_focus(dt_dev_gui_module() == module ? NULL : module);
  }
}

static void _gui_multiinstance_clicked(GtkGestureSingle *gesture,
                                       gint n_press,
                                       gdouble x,
                                       gdouble y,
                                       dt_iop_module_t *module)
{
  // restore the per-button behaviour of the old button-press-event handler:
  // secondary-click creates a new instance, middle-click does nothing,
  // anything else opens the multi-instance popup.
  // gtk_gesture_single_get_current_button() is unchanged in GTK4.
  const guint button = gtk_gesture_single_get_current_button(gesture);
  if(button == GDK_BUTTON_SECONDARY)
  {
    if(!(module->flags() & IOP_FLAGS_ONE_INSTANCE))
      _gui_copy_callback(NULL, NULL, module);
    return;
  }
  if(button == GDK_BUTTON_MIDDLE)
    return;

  _gui_multiinstance_callback(GTK_BUTTON(dt_gui_get_widget(gesture)), module);
}

static gboolean _rename_module_key_pressed(GtkEventControllerKey *controller,
                                           guint keyval,
                                           guint keycode,
                                           GdkModifierType state,
                                           dt_iop_module_t *module)
{
  GtkWidget *entry = dt_gui_get_widget(controller);
  gboolean ended = FALSE;

  if(keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter)
  {
    if(gtk_entry_get_text_length(GTK_ENTRY(entry)) > 0)
    {
      const gchar *name = gtk_entry_get_text(GTK_ENTRY(entry));
      gchar *current_name = dt_util_localize_segmented_name(module->multi_name, FALSE);
      if(g_strcmp0(current_name, name) != 0)
      {
        dt_iop_update_multi_name(module, name, TRUE, TRUE, TRUE);
      }
      g_free(current_name);
    }
    else
    {
      dt_iop_update_multi_name(module, "", FALSE, FALSE, TRUE);
    }

    dt_dev_write_history(darktable.develop);
    dt_image_synch_xmp(darktable.develop->image_storage.id);
    ended = TRUE;
  }
  else if(keyval == GDK_KEY_Escape)
  {
    ended = TRUE;
  }

  if(ended)
  {
    gtk_widget_show(module->instance_name);
    g_object_set_data(G_OBJECT(entry), "done", GINT_TO_POINTER(TRUE));
    gtk_widget_destroy(entry);
    dt_iop_show_hide_header_buttons(module, NULL, TRUE, FALSE);
    dt_iop_gui_update_header(module);
    dt_masks_group_update_name(module);
    return TRUE;
  }

  return FALSE;
}

static void _update_module_active_class(dt_iop_module_t *module)
{
  if(!module->expander) return;

  GtkWidget *header_evb =
    dtgtk_expander_get_header_event_box(DTGTK_EXPANDER(module->expander));

  if(module->enabled)
  {
    dt_gui_add_class(module->expander, "dt_module_active");
    dt_gui_add_class(header_evb, "dt_module_active");
    dt_gui_add_class(module->header, "dt_module_active");
  }
  else
  {
    dt_gui_remove_class(module->expander, "dt_module_active");
    dt_gui_remove_class(header_evb, "dt_module_active");
    dt_gui_remove_class(module->header, "dt_module_active");
  }
}

static void _gui_off_callback(GtkToggleButton *togglebutton,
                              dt_iop_module_t *module)
{
  /* Always-on modules can still emit toggled during synchronization; only
   * user-toggleable modules may change processing state or history. */
  const gboolean user_toggleable = !module->hide_enable_button;

  if(user_toggleable && !DT_IN_GUI_UPDATE())
  {
    const gboolean basics =
      (dt_dev_modulegroups_get_activated(module->dev) == DT_MODULEGROUP_BASICS);
    const gboolean special = module->flags() & IOP_FLAGS_GUIDES_SPECIAL_DRAW;

    /* modules with IOP_FLAGS_GUIDES_SPECIAL_DRAW flag like crop & ashift need special care.
        If in expanded state we request focus to let it's gui_focus() callback
        handle this gracefully.
       Otherwise respect the "darkroom/ui/activate_expand" conf to expand or collapse
    */
    const gboolean activate_expand = dt_conf_get_bool("darkroom/ui/activate_expand");
    if(gtk_toggle_button_get_active(togglebutton))
    {
      module->enabled = TRUE;
      if(!basics)
      {
        if(activate_expand && !module->expanded)
          dt_iop_gui_set_expanded(module, TRUE,
                                dt_conf_get_bool("darkroom/ui/single_module"));
        else if(special && module->expanded)
        {
          // we want to unfocus / refocus to ensure valid data in all cases
          // as dt_iop_request_focus() does not handle this case.
          if(module->dev->gui_module == module)
            dt_iop_request_focus(NULL);
          dt_iop_request_focus(module);
        }
      }
    }
    else
    {
      module->enabled = FALSE;
      // an off module is not rendered: its mask overlay and its compare
      // (the eye) have nothing to show, and stand down in both headers
      if(module->blend_data) dt_iop_gui_blend_mask_view_off(module);
      if(!basics && module->expanded)
      {
        if(activate_expand)
          dt_iop_gui_set_expanded(module, FALSE, FALSE);
        else if(special)
          dt_iop_request_focus(NULL);
      }
    }

    dt_dev_add_history_item(module->dev, module, FALSE);

    if(!gtk_widget_is_visible(module->header))
      dt_dev_modulegroups_update_visibility(darktable.develop);
  }

  char tooltip[512];
  gchar *module_label = dt_history_item_get_name(module);
  snprintf(tooltip, sizeof(tooltip),
           module->enabled ? _("'%s' is switched on") : _("'%s' is switched off"),
           module_label);
  g_free(module_label);
  gtk_widget_set_tooltip_text(GTK_WIDGET(togglebutton), tooltip);
  gtk_widget_queue_draw(GTK_WIDGET(togglebutton));

  _update_module_active_class(module);

  // rebuild the accelerators
  dt_iop_connect_accels_multi(module->so);

  // sync the focused module's masks panel with the new power state (header
  // button sensitivity, and unfolding when a disabled masked module is turned
  // on) without relying on _dev_auto_module_label() refreshing the header
  if(darktable.develop && darktable.develop->gui_module == module)
    dt_iop_gui_blend_masks_panel_relocate(module);
}

gboolean dt_iop_so_is_hidden(const dt_iop_module_so_t *module)
{
  gboolean is_hidden = TRUE;
  if(!(module->flags() & IOP_FLAGS_HIDDEN))
  {
    if(!module->gui_init)
      dt_print(DT_DEBUG_ALWAYS,
               "Module '%s' is not hidden and lacks implementation of gui_init()...",
               module->op);
    else
      is_hidden = FALSE;
  }
  return is_hidden;
}

gboolean dt_iop_is_hidden(const dt_iop_module_t *module)
{
  return !module || !module->so || dt_iop_so_is_hidden(module->so);
}

gboolean dt_iop_shown_in_group(dt_iop_module_t *module, const uint32_t group)
{
  if(group == DT_MODULEGROUP_NONE) return TRUE;

  return dt_dev_modulegroups_test(module->dev, group, module);
}

static void _iop_panel_name(dt_iop_module_t *module)
{
  // IOP instance name if any

  if(!module->instance_name)
    return;

  GtkLabel *iname = GTK_LABEL(module->instance_name);
  gchar *new_label = NULL;
  gchar *multi_name = NULL;

  if(module->has_trouble && module->enabled)
  {
    new_label = g_strdup("⚠");
    multi_name = g_strdup("⚠");
    gtk_widget_set_name(GTK_WIDGET(iname), "iop-module-name-error");
  }
  else
  {
    if(!module->multi_name[0] || strcmp(module->multi_name, "0") == 0)
    {
      new_label = g_strdup("");
      multi_name = g_strdup("");
      gtk_widget_set_name(GTK_WIDGET(iname), "");
    }
    else
    {
      if(module->multi_name_hand_edited)
        new_label = g_strdup_printf("• %s", module->multi_name);
      else
      {
        char *loc = dt_util_localize_segmented_name(module->multi_name, FALSE);
        new_label = g_strdup_printf("• %s", loc);
        g_free(loc);
      }
      gtk_widget_set_name(GTK_WIDGET(iname), "iop-module-name");
    }
  }

  gtk_label_set_text(iname, new_label);

  g_free(multi_name);
  g_free(new_label);
}

void dt_iop_gui_update_header(dt_iop_module_t *module)
{
  if(!module->header) /* some modules such as overexposed don't actually have a header */
    return;

  /* Updating the toggle state is an internal synchronisation, not a user
   * action.  Keep it from generating a history item. */
  DT_ENTER_GUI_UPDATE();

  // set panel name to display correct multi-instance
  _iop_panel_name(module);
  dt_iop_gui_set_enable_button(module);
  // only the focused module's masks panel is placed anywhere, and its title
  // carries the instance name. Every header is updated several times while an
  // image or its history loads: relocating each would be hundreds of calls for
  // the one that matters
  if(module == darktable.develop->gui_module)
    dt_iop_gui_blend_masks_panel_relocate(module);

  DT_LEAVE_GUI_UPDATE();
}

void dt_iop_gui_set_enable_button_icon(GtkWidget *w, dt_iop_module_t *module)
{
  // set on/off icon
  if(module->default_enabled && module->hide_enable_button)
  {
    dtgtk_togglebutton_set_paint(DTGTK_TOGGLEBUTTON(w),
                                 dtgtk_cairo_paint_switch_on, 0, module);
  }
  else if(!module->default_enabled && module->hide_enable_button)
  {
    dtgtk_togglebutton_set_paint(DTGTK_TOGGLEBUTTON(w),
                                 dtgtk_cairo_paint_switch_off, 0, module);
  }
  else
  {
    dtgtk_togglebutton_set_paint(DTGTK_TOGGLEBUTTON(w),
                                 dtgtk_cairo_paint_switch, 0, module);
  }
}

void dt_iop_gui_set_enable_button(dt_iop_module_t *module)
{
  if(module->off)
  {
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(module->off), module->enabled);
    if(module->hide_enable_button)
      gtk_widget_set_sensitive(GTK_WIDGET(module->off), FALSE);
    else
      gtk_widget_set_sensitive(GTK_WIDGET(module->off), TRUE);

    dt_iop_gui_set_enable_button_icon(GTK_WIDGET(module->off), module);
  }

  _update_module_active_class(module);
}

void dt_iop_set_module_trouble_message(dt_iop_module_t *const module,
                                       const char* const trouble_msg,
                                       const char* const trouble_tooltip,
                                       const char *const stderr_message)
{
  //  first stderr message if any
  if(stderr_message || trouble_msg)
  {
    const dt_image_t *img = module ? &module->dev->image_storage : NULL;
    const char *name = module ? module->name() : "?";

    dt_print(DT_DEBUG_ALWAYS, "Trouble: [%s] '%s' (%s %d)",
             name,
             stderr_message ? stderr_message : trouble_msg,
             img ? img->filename : "?",
             img ? img->id : -1);
  }

  if(!dt_iop_is_hidden(module)
     && module->gui_data
     && dt_conf_get_bool("plugins/darkroom/show_warnings"))
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_TROUBLE_MESSAGE,
                            module, trouble_msg, trouble_tooltip);
}

void dt_iop_clear_module_trouble_message(dt_iop_module_t *const module)
{
  dt_iop_set_module_trouble_message(module, NULL, NULL, NULL);
}

void dt_iop_gui_init(dt_iop_module_t *module)
{
  DT_ENTER_GUI_UPDATE();
  --darktable.bauhaus->skip_accel;

  dt_pthread_recursive_mutex_init(&module->gui_lock);

  if(module->gui_init) module->gui_init(module);
  ++darktable.bauhaus->skip_accel;
  DT_LEAVE_GUI_UPDATE();
}

void dt_iop_reload_defaults(dt_iop_module_t *module)
{
  if(darktable.gui)
    DT_ENTER_GUI_UPDATE();

  if(module->reload_defaults)
  {
    // report if reload_defaults was called unnecessarily => this
    // should be considered a bug the whole point of reload_defaults
    // is to update defaults _based on current image_ any required
    // initialisation should go in init (and not be performed
    // repeatedly here)
    if(module->dev)
    {
      module->reload_defaults(module);
      dt_print(DT_DEBUG_PARAMS,
               "[dt_iop_reload_defaults] defaults reloaded for %s", module->op);
    }
    else
      dt_print(DT_DEBUG_PARAMS,
               "[dt_iop_reload_defaults] should not be called without image.");
  }

  dt_iop_load_default_params(module);

  if(darktable.gui)
    DT_LEAVE_GUI_UPDATE();

  /* This helper owns its GUI-update scope because it is also called
   * independently from other header synchronization paths. */
  dt_iop_gui_update_header(module);
}

void dt_iop_cleanup_histogram(gpointer data, gpointer user_data)
{
  dt_iop_module_t *module = data;

  free(module->histogram);
  module->histogram = NULL;
  module->histogram_stats.bins_count = 0;
  module->histogram_stats.pixels = 0;
}

int dt_iop_legacy_params(dt_iop_module_t *module,
                         const void *const old_params,
                         const int32_t old_params_size,
                         const int old_version,
                         void **new_params,
                         int new_version)
{
  int ret = 0;
  gboolean auto_init = FALSE;

  if(module->legacy_params)
  {
    int cversion = old_version;
    void *oparams = malloc(old_params_size);
    memcpy(oparams, old_params, old_params_size);
    void *params = NULL;
    int version = new_version;
    int32_t params_size = 0;

    while(cversion < new_version)
    {
      params = NULL;
      ret = module->legacy_params(module, oparams, cversion,
                                  &params, &params_size, &version);

      if(ret == 1)
      {
        free(oparams);
        return ret;
      }
      if(ret == -1)
        auto_init = TRUE;

      cversion = version;
      free(oparams);
      oparams = params;
    }

    if(params)
    {
      memcpy(*new_params, params, params_size);
      free(params);
    }
  }
  else
  {
    ret = 1;
  }

  return auto_init ? -1 : ret;
}

static void _init_presets(dt_iop_module_so_t *module_so)
{
  if(module_so->init_presets)
    module_so->init_presets(module_so);

  // this seems like a reasonable place to check for and update legacy
  // presets.

  const int32_t module_version = module_so->version();

  // read before updating them: the loop rewrites the rows it reads
  GList *presets = dt_presets_list_stored(module_so->op);

  for(const GList *l = presets; l; l = g_list_next(l))
  {
    const dt_presets_params_t *preset = l->data;
    const char *name = preset->name;
    int32_t old_params_version = preset->op_version;
    const void *old_params = preset->op_params;
    const int32_t old_params_size = preset->op_params_size;
    const int32_t old_blend_params_version = preset->blendop_version;
    const void *old_blend_params = preset->blendop_params;
    const int32_t old_blend_params_size = preset->blendop_params_size;

    if(old_params_version == 0)
    {
      // this preset doesn't have a version.  go digging through the database
      // to find a history entry that matches the preset params, and get
      // the module version from that.

      sqlite3_stmt *stmt2;
      DT_DEBUG_SQLITE3_PREPARE_V2
        (dt_database_get(darktable.db),
         "SELECT module"
         " FROM main.history"
         " WHERE operation = ?1 AND op_params = ?2", -1,
         &stmt2, NULL);
      DT_DEBUG_SQLITE3_BIND_TEXT(stmt2, 1, module_so->op, -1, SQLITE_TRANSIENT);
      DT_DEBUG_SQLITE3_BIND_BLOB(stmt2, 2, old_params, old_params_size, SQLITE_TRANSIENT);

      if(sqlite3_step(stmt2) == SQLITE_ROW)
      {
        old_params_version = sqlite3_column_int(stmt2, 0);
      }
      else
      {
        dt_print
          (DT_DEBUG_ALWAYS,
           "[imageop_init_presets] WARNING: Could not find versioning information for '%s' "
           "preset '%s'\nUntil some is found, the preset will be unavailable.\n(To make it "
           "return, please load an image that uses the preset.)",
           module_so->op, name);
        sqlite3_finalize(stmt2);
        continue;
      }

      sqlite3_finalize(stmt2);

      // we found an old params version.  Update the database with it.

      dt_print(DT_DEBUG_PARAMS,
               "[imageop_init_presets] found version %d for '%s' preset '%s'",
               old_params_version, module_so->op, name);

      dt_presets_set_op_version(module_so->op, name, old_params_version);
    }

    if(module_version > old_params_version
       && module_so->legacy_params != NULL)
    {
      // we need a dt_iop_module_t for legacy_params()
      dt_iop_module_t *module;
      module = calloc(1, sizeof(dt_iop_module_t));
      if(dt_iop_load_module_by_so(module, module_so, NULL))
      {
        free(module);
        continue;
      }

      const int32_t new_params_size = module->params_size;
      void *new_params = calloc(1, new_params_size);

      gboolean auto_init = FALSE;

      if(old_params_size > 0)
      {
        // convert the old params to new
        const int legacy_ret =
          dt_iop_legacy_params(module, old_params, old_params_size, old_params_version,
                               &new_params, module_version);

        if(legacy_ret == 1)
        {
          // failed
          free(new_params);
          dt_iop_cleanup_module(module);
          free(module);
          continue;
        }
        else if(legacy_ret == -1)
          auto_init = TRUE;
      }
      else
        auto_init = TRUE;

      dt_print(DT_DEBUG_ALWAYS,
               "[imageop_init_presets] updating '%s' preset '%s'"
               " from version %d to version %d\nto:'%s'",
               module_so->op, name, old_params_version, module_version,
               dt_exif_xmp_encode(new_params, new_params_size, NULL));

      // and write the new params back to the database;
      // legacy_ret == -1 means that this is to convert to an auto-init module
      dt_presets_set_op_params(module->op, name, module->version(),
                               auto_init ? NULL : new_params,
                               auto_init ?    0 : new_params_size);

      free(new_params);
      dt_iop_cleanup_module(module);
      free(module);
    }
    else if(module_version > old_params_version)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[imageop_init_presets] Can't upgrade '%s' preset '%s' "
               "from version %d to %d, no legacy_params() implemented ",
               module_so->op, name, old_params_version, module_version);
    }

    // a version 15 preset may carry its mask forms after the params, which the
    // conversion below would drop: the whole blob is rewritten in the current
    // layout instead
    if(old_blend_params && old_blend_params_version == 15
       && dt_masks_blend_blob_has_tail(old_blend_params_size))
    {
      int new_size = 0;
      void *upgraded = dt_develop_blend_blob_from_v15(old_blend_params, old_blend_params_size,
                                                      &new_size);
      dt_print(DT_DEBUG_ALWAYS,
               "[imageop_init_presets] updating '%s' preset '%s' from blendop"
               " version 15 to version %d",
               module_so->op, name, dt_develop_blend_version());
      dt_presets_set_blendop_params(module_so->op, name, dt_develop_blend_version(),
                                    upgraded, new_size);
      g_free(upgraded);
      continue;
    }

    if(!old_blend_params || dt_develop_blend_version() > old_blend_params_version)
    {
      // we need a dt_iop_module_t for dt_develop_blend_legacy_params()
      // using dt_develop_blend_legacy_params_by_so won't help as we need "module" anyway
      dt_iop_module_t *module;
      module = calloc(1, sizeof(dt_iop_module_t));
      if(dt_iop_load_module_by_so(module, module_so, NULL))
      {
        free(module);
        continue;
      }

      if(module->params_size == 0)
      {
        dt_iop_cleanup_module(module);
        free(module);
        continue;
      }
      void *new_blend_params = malloc(sizeof(dt_develop_blend_params_t));

      // convert the old blend params to new
      if(old_blend_params
         && dt_develop_blend_legacy_params(module, old_blend_params, old_blend_params_version,
                                           new_blend_params, dt_develop_blend_version(),
                                           old_blend_params_size) == FALSE)
      {
        // do nothing
      }
      else
      {
        memcpy(new_blend_params, module->default_blendop_params,
               sizeof(dt_develop_blend_params_t));
      }

      // a classic mask needs an image to create its flexi forms in, and this
      // module has none (dt_masks_migrate_classic_to_flexi()). Stored as
      // current, it would never be migrated: the preset stays as it is, for
      // preset apply and auto-apply to convert with the image they have
      if(dt_develop_blend_mask_is_classic(new_blend_params))
      {
        dt_print(DT_DEBUG_PARAMS,
                 "[imageop_init_presets] keeping '%s' preset '%s' at blendop"
                 " version %d: its mask is converted when it is applied",
                 module_so->op, name, old_blend_params_version);
        free(new_blend_params);
        dt_iop_cleanup_module(module);
        free(module);
        continue;
      }

      dt_print(DT_DEBUG_ALWAYS,
               "[imageop_init_presets] updating '%s' preset '%s' from blendop"
               " version %d to version %d",
               module_so->op, name, old_blend_params_version, dt_develop_blend_version());

      // and write the new blend params back to the database
      dt_presets_set_blendop_params(module->op, name, dt_develop_blend_version(),
                                    new_blend_params, sizeof(dt_develop_blend_params_t));

      free(new_blend_params);
      dt_iop_cleanup_module(module);
      free(module);
    }
  }
  g_list_free_full(presets, dt_presets_params_free);
}

static void _iop_preferences_changed(gpointer instance, gpointer self)
{
  // reload presets if they are based on the actual workflow which
  // could have been changed after editing the preferences.

  GList *iop = (GList *)self;

  while(iop)
  {
    dt_iop_module_so_t *mod = iop->data;

    if(mod->pref_based_presets)
    {
      // first delete auto built-in presets for this module
      dt_presets_delete_builtin(mod->op);

      // and reload whatever new presets are needed for the new workflow
      _init_presets(mod);
    }

    iop = g_list_next(iop);
  }
}

static void _init_presets_actions(dt_iop_module_so_t *module)
{
  /** load shortcuts for presets **/
  GList *names = dt_presets_names_by_rowid(module->op);
  for(const GList *l = names; l; l = g_list_next(l))
    dt_action_define_preset(&module->actions, l->data);
  g_list_free_full(names, g_free);
}

static void _init_module_so(void *m)
{
  dt_iop_module_so_t *module = (dt_iop_module_so_t *)m;

  _init_presets(module);

  // do not init accelerators if there is no gui
  if(darktable.gui)
  {
    module->actions = (dt_action_t){ DT_ACTION_TYPE_IOP, module->op, module->name() };
    dt_action_insert_sorted(&darktable.control->actions_iops, &module->actions);

    // Calling the accelerator initialization callback, if present
    _init_presets_actions(module);

    // create a gui and have the widgets register their accelerators
    dt_iop_module_t *module_instance = calloc(1, sizeof(dt_iop_module_t));

    if(module->gui_init
       && !dt_iop_load_module_by_so(module_instance, module, NULL))
    {
      dt_print(DT_DEBUG_PIPE | DT_DEBUG_PARAMS | DT_DEBUG_VERBOSE,
               "loading processing module : %s",
               module_instance->op);
      char *msg = g_strdup_printf(_("%s: %s"),
                                  _("loading processing modules"),
                                  module_instance->name());
      dt_splash_screen_set_progress(msg);
      g_free(msg);
      dt_iop_gui_init(module_instance);

      static gboolean blending_accels_initialized = FALSE;
      if(!blending_accels_initialized)
      {
        dt_iop_colorspace_type_t cst = module->blend_colorspace(module_instance, NULL, NULL);

        if((module->flags() & IOP_FLAGS_SUPPORTS_BLENDING) &&
           !(module->flags() & IOP_FLAGS_NO_MASKS) &&
           (cst == IOP_CS_LAB || cst == IOP_CS_RGB))
        {
          GtkWidget *iopw = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
          dt_iop_gui_init_blending(iopw, module_instance);
          dt_iop_gui_cleanup_blending(module_instance);
          gtk_widget_destroy(iopw);

          blending_accels_initialized = TRUE;
        }
      }

      dt_iop_gui_cleanup_module(module_instance);
      dt_iop_cleanup_module(module_instance);
    }

    free(module_instance);
  }
}

// to be called before issuing any query based on memory.darktable_iop_names
static void _iop_set_darktable_iop_table()
{
  // the iop list must have been set, so after dt_iop_load_modules_so()
  assert(darktable.iop && g_list_length(darktable.iop) > 0);

  sqlite3_stmt *stmt;
  gchar *module_list = NULL;
  for(GList *iop = darktable.iop; iop; iop = g_list_next(iop))
  {
    dt_iop_module_so_t *module = iop->data;
    dt_util_str_cat(&module_list, "(\"%s\",\"%s\"),",
                                  module->op, module->name());
  }

  if(module_list)
  {
    module_list[strlen(module_list) - 1] = '\0';
    gchar *query =
      g_strdup_printf("INSERT INTO memory.darktable_iop_names (operation, name)"
                      " VALUES %s", module_list);
    DT_DEBUG_SQLITE3_PREPARE_V2(dt_database_get(darktable.db), query, -1, &stmt, NULL);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    g_free(query);
    g_free(module_list);
  }
}

void dt_iop_load_modules_so(void)
{
  darktable.iop = dt_module_load_modules
    ("/plugins", sizeof(dt_iop_module_so_t),
     dt_iop_load_module_so, _init_module_so, NULL);

  DT_CONTROL_SIGNAL_CONNECT(DT_SIGNAL_PREFERENCES_CHANGE,
                            _iop_preferences_changed, darktable.iop);

  // set up memory.darktable_iop_names table
  _iop_set_darktable_iop_table();

  // after loading the iop table we want to refresh the collection if it uses
  // the module name as part of the query as we have just setup the iop name
  // table.

  if(dt_collection_has_property(DT_COLLECTION_PROP_MODULE))
    dt_collection_update_query(darktable.collection, DT_COLLECTION_CHANGE_NEW_QUERY,
                               DT_COLLECTION_PROP_UNDEF, NULL);
}

gboolean dt_iop_load_module(dt_iop_module_t *module,
                            dt_iop_module_so_t *module_so,
                            dt_develop_t *dev)
{
  memset(module, 0, sizeof(dt_iop_module_t));
  if(dt_iop_load_module_by_so(module, module_so, dev))
  {
    free(module);
    return TRUE;
  }
  return FALSE;
}

GList *dt_iop_load_modules_ext(dt_develop_t *dev, const gboolean no_image)
{
  GList *res = NULL;
  dt_iop_module_t *module;
  dt_iop_module_so_t *module_so;
  dev->iop_instance = 0;
  GList *iop = darktable.iop;
  while(iop)
  {
    module_so = iop->data;
    module = calloc(1, sizeof(dt_iop_module_t));
    if(dt_iop_load_module_by_so(module, module_so, dev))
    {
      free(module);
      continue;
    }
    res = g_list_insert_sorted(res, module, dt_sort_iop_by_order);
    module->global_data = module_so->data;
    module->so = module_so;
    iop = g_list_next(iop);
  }

  GList *it = res;
  while(it)
  {
    module = it->data;
    module->instance = dev->iop_instance++;
    module->multi_name[0] = '\0';
    it = g_list_next(it);
  }
  return res;
}

GList *dt_iop_load_modules(dt_develop_t *dev)
{
  return dt_iop_load_modules_ext(dev, FALSE);
}

void dt_iop_cleanup_module(dt_iop_module_t *module)
{
  dt_masks_forget_module(module);

  module->cleanup(module);

  free(module->blend_params);
  module->blend_params = NULL;
  free(module->default_blendop_params);
  module->default_blendop_params = NULL;

  // don't have a picker pointing to a disappeared module
  if(darktable.lib
     && darktable.lib->proxy.colorpicker.picker_proxy
     && darktable.lib->proxy.colorpicker.picker_proxy->module == module)
    darktable.lib->proxy.colorpicker.picker_proxy = NULL;

  // nor the chroma cache: dt_dev_reset_chroma dereferences both pointers, and
  // try_enter (darkroom.c) calls it on every darkroom entry
  if(module->dev)
  {
    if(module->dev->chroma.temperature == module) module->dev->chroma.temperature = NULL;
    if(module->dev->chroma.adaptation == module)  module->dev->chroma.adaptation = NULL;
  }

  free(module->histogram);
  module->histogram = NULL;
  g_hash_table_destroy(module->raster_mask.source.users);
  dt_pthread_mutex_destroy(&module->raster_mask.source.users_lock);
  g_hash_table_destroy(module->raster_mask.source.masks);
  module->raster_mask.source.users = NULL;
  module->raster_mask.source.masks = NULL;
}

void dt_iop_unload_modules_so()
{
  DT_CONTROL_SIGNAL_DISCONNECT(_iop_preferences_changed, darktable.iop);

  while(darktable.iop)
  {
    dt_iop_module_so_t *module = darktable.iop->data;
    if(module->cleanup_global)
      module->cleanup_global(module);
    if(module->module)
      g_module_close(module->module);
    free(darktable.iop->data);
    darktable.iop = g_list_delete_link(darktable.iop, darktable.iop);
  }
}

void dt_iop_advertise_rastermask(dt_iop_module_t *module, const int mask_mode)
{
  static const int key = BLEND_RASTER_ID;
  // we don't advertise raster masks but should use the original source instead
  if((mask_mode & DEVELOP_MASK_ENABLED && !(mask_mode & DEVELOP_MASK_RASTER))
    || (module->flags() & IOP_FLAGS_WRITE_RASTER))
  {
    gchar *modulename = dt_history_item_get_name(module);
    if(g_hash_table_insert(module->raster_mask.source.masks, GINT_TO_POINTER(key), modulename))
    {
      dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_MASKS | DT_DEBUG_VERBOSE,
        "raster mask advertised", NULL, module, DT_DEVICE_NONE, NULL, NULL);
    }
  }
  else
  {
    if(g_hash_table_remove(module->raster_mask.source.masks, GINT_TO_POINTER(key)))
    {
      dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_MASKS | DT_DEBUG_VERBOSE,
        "NO raster mask support", NULL, module, DT_DEVICE_NONE, NULL, NULL);
    }
  }
}

/* make `source` re-run in this pipe when its piece has not stored the raster
   mask `id` a consumer needs. Registering a user does not change the source's
   params, so its cache line would be served without storing the mask. Decide
   by the pipe's own state, not by whether the registration is new: GUI code
   and history replay register consumers in the shared users table before any
   pipe commits, so the registration is never new by then */
static void _invalidate_raster_source_if_missing(dt_dev_pixelpipe_t *pipe,
                                                 dt_iop_module_t *source,
                                                 const dt_mask_id_t id)
{
  if(!pipe) return;

  dt_dev_pixelpipe_iop_t *source_piece = NULL;
  for(GList *n = pipe->nodes; n; n = g_list_next(n))
  {
    dt_dev_pixelpipe_iop_t *p = n->data;
    if(p->module == source)
    {
      source_piece = p;
      break;
    }
  }

  if(!source_piece
     || !g_hash_table_lookup(source_piece->raster_masks, GINT_TO_POINTER(id)))
    dt_dev_pixelpipe_cache_invalidate_later(pipe, source->iop_order, "blend new raster: ");
}

/* register this module as a user of the source of every raster element of its
   mask, and unregister it from the others, so that each source keeps its mask.
   A module can hold several raster elements, each reading another source. The
   raster sink of classic raster mode (blend_params.raster_mask_*) is left to
   dt_iop_commit_blend_params. Runs at commit, so a reload needs no GUI.

   raster_mask.source.users maps a consumer to one mask id, so a consumer can
   read several sources but not two masks of one source (every element reads
   BLEND_RASTER_ID). With `pipe`, a source that has not stored its mask in that
   pipe is made to re-run (_invalidate_raster_source_if_missing) */
static void _reconcile_raster_form_users(dt_iop_module_t *module,
                                         const dt_develop_blend_params_t *bp,
                                         dt_dev_pixelpipe_t *pipe)
{
  if(!module->dev) return;
  dt_masks_form_t *grp =
    dt_masks_get_from_id(module->dev, dt_develop_blend_mask_group_id(module, bp));

  for(GList *iter = module->dev->iop; iter; iter = g_list_next(iter))
  {
    dt_iop_module_t *cand = iter->data;
    if(cand == module) continue;
    // leave the raster sink of classic raster mode alone
    if((bp->mask_mode & DEVELOP_MASK_RASTER)
       && dt_iop_module_is(cand, bp->raster_mask_source)
       && cand->multi_priority == bp->raster_mask_instance)
      continue;

    // does a raster element of this module's mask read `cand`?
    dt_mask_id_t want = INVALID_MASKID;
    if(grp)
    {
      const dt_masks_point_raster_t *rp =
        dt_masks_group_find_raster_of(module->dev->forms, grp, cand, NO_MASKID, TRUE);
      if(rp) want = rp->id;
    }

    // `want` is a raster mask id, BLEND_RASTER_ID (0), not a form id: do not
    // test it with dt_is_valid_maskid(), which rejects 0
    if(want != INVALID_MASKID)
    {
      dt_iop_raster_users_lock(cand);
      g_hash_table_insert(cand->raster_mask.source.users, module, GINT_TO_POINTER(want));
      dt_iop_raster_users_unlock(cand);
      _invalidate_raster_source_if_missing(pipe, cand, want);
    }
    else
    {
      dt_iop_raster_users_lock(cand);
      const gboolean removed = g_hash_table_remove(cand->raster_mask.source.users, module);
      dt_iop_raster_users_unlock(cand);
      if(removed)
        dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_MASKS | DT_DEBUG_VERBOSE,
                      "raster form unregister",
                      NULL, module, DT_DEVICE_NONE, NULL, NULL,
                      "from '%s%s' (grp=%s)",
                      cand->op, dt_iop_get_instance_id(cand),
                      grp ? "present" : "NULL");
    }
  }
}

/* make sure that blend_params are in sync with the iop struct
   1. Handling of raster mask users must only be done if we don't use module's default
      blending parameters.
   2. Also watch out for a raster mask source module: gaining a user doesn't change
      the source's own params, so its cacheline hash is unchanged and it could be
      served from cache without ever writing the raster mask its consumer needs.
      When `pipe` is given, check that pipe's own source piece: if it has never
      stored a mask for this id, invalidate the source's cachelines onward so it
      re-runs and writes one. This is deliberately per-pipe state, not the
      module-global "is this registration new" flag from the users hash table:
      GUI code and history replay register a consumer in that shared table before
      any pipe commits, so a global flag is already consumed by the time a real
      per-pipe commit happens and would never fire.
*/
void dt_iop_commit_blend_params(dt_iop_module_t *module,
                                const dt_develop_blend_params_t *blendop_params,
                                dt_dev_pixelpipe_t *pipe)
{
  // log a commit that replaces the module's mask_id or mask_mode: the panel
  // loses the mask when a valid flexi mask_id is overwritten by mistake
  if(module->blend_params
     && dt_is_valid_maskid(module->blend_params->mask_id)
     && (blendop_params->mask_id != module->blend_params->mask_id
         || blendop_params->mask_mode != module->blend_params->mask_mode))
  {
    dt_print(DT_DEBUG_MASKS,
             "[masks] dt_iop_commit_blend_params '%s': mask_id %d->%d mask_mode 0x%x->0x%x"
             " (src=%s)",
             module->op, module->blend_params->mask_id, blendop_params->mask_id,
             module->blend_params->mask_mode, blendop_params->mask_mode,
             blendop_params == module->default_blendop_params ? "default_blendop_params"
                                                               : "other");
  }
  memcpy(module->blend_params, blendop_params, sizeof(dt_develop_blend_params_t));
  if(blendop_params->blend_cst == DEVELOP_BLEND_CS_NONE)
  {
    module->blend_params->blend_cst =
      dt_develop_blend_default_module_blend_colorspace(module);
  }
  dt_iop_advertise_rastermask(module, blendop_params->mask_mode);

  // If we use default blending parameters or don't have a dev
  // we don't manage raster mask users and set all stuff to defaults
  if(blendop_params == module->default_blendop_params
     || module->dev == NULL)
  {
    module->raster_mask.sink.source = NULL;
    module->raster_mask.sink.id = INVALID_MASKID;
    return;
  }

  // only a module in raster mode consumes the source it names; one that left
  // raster mode keeps the name. Registered, it would be pruned on every run
  // (dt_dev_pixelpipe_prune_stale_raster_users), and every commit would
  // register it again and invalidate the source's cache
  const gboolean raster_mode = blendop_params->mask_mode & DEVELOP_MASK_RASTER;
  for(GList *iter = raster_mode ? module->dev->iop : NULL; iter; iter = g_list_next(iter))
  {
    dt_iop_module_t *candidate = iter->data;
    if(dt_iop_module_is(candidate, blendop_params->raster_mask_source))
    {
      if(candidate->multi_priority == blendop_params->raster_mask_instance)
      {
        dt_iop_raster_users_lock(candidate);
        const gboolean new = g_hash_table_insert(candidate->raster_mask.source.users,
                            module,
                            GINT_TO_POINTER(blendop_params->raster_mask_id));
        dt_iop_raster_users_unlock(candidate);
        module->raster_mask.sink.source = candidate;
        module->raster_mask.sink.id = blendop_params->raster_mask_id;

        // Only the genuinely-new case is interesting for the debug log: it's the
        // one time this exact user/source pairing gets registered. Logging every
        // "replaced" would just repeat on every commit for as long as the raster
        // mask is in use.
        if(new)
          dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_MASKS | DT_DEBUG_VERBOSE,
                        "request raster mask",
                        NULL,
                        module,
                        DT_DEVICE_NONE,
                        NULL,
                        NULL,
                        "from '%s%s' new",
                        candidate->op,
                        dt_iop_get_instance_id(candidate));

        _invalidate_raster_source_if_missing(pipe, candidate,
                                             blendop_params->raster_mask_id);

        // and the sources of the mask's raster elements
        _reconcile_raster_form_users(module, blendop_params, pipe);
        return;
      }
    }
  }

  /* We don't use a raster mask as source so we will remove this
     module as a user from the hash table and set sink source and id
     to default == 'nothing'
  */
  dt_iop_module_t *sink_source = module->raster_mask.sink.source;
  if(sink_source)
  {
    dt_iop_raster_users_lock(sink_source);
    if(g_hash_table_remove(sink_source->raster_mask.source.users, module))
      dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_MASKS | DT_DEBUG_VERBOSE,
                  "clear as raster user",
                  NULL, module, DT_DEVICE_NONE, NULL, NULL, "from '%s%s'",
                  sink_source->op, dt_iop_get_instance_id(sink_source));
    dt_iop_raster_users_unlock(sink_source);
  }
  module->raster_mask.sink.source = NULL;
  module->raster_mask.sink.id = INVALID_MASKID;

  // the sources of the mask's raster elements: a flexi mask gets here, as it
  // has no raster sink
  _reconcile_raster_form_users(module, blendop_params, pipe);
}

gboolean _iop_validate_params(dt_introspection_field_t *field,
                              gpointer params,
                              const gboolean report,
                              const char *name)
{
  dt_iop_params_t *p = ((uint8_t *)params + field->header.offset);

  gboolean all_ok = TRUE;
  gchar *values = NULL;

  switch(field->header.type)
  {
  case DT_INTROSPECTION_TYPE_STRUCT:
    for(int i = 0; i < field->Struct.entries; i++)
    {
      dt_introspection_field_t *entry = field->Struct.fields[i];

      all_ok &= _iop_validate_params(entry, params, report, name);
    }
    break;
  case DT_INTROSPECTION_TYPE_UNION:
    all_ok = FALSE;
    for(int i = field->Union.entries - 1; i >= 0 ; i--)
    {
      dt_introspection_field_t *entry = field->Union.fields[i];

      if(_iop_validate_params(entry, params, report && i == 0, name))
      {
        all_ok = TRUE;
        break;
      }
    }
    break;
  case DT_INTROSPECTION_TYPE_ARRAY:
    if(field->Array.type == DT_INTROSPECTION_TYPE_CHAR)
    {
      if(!memchr(p, '\0', field->Array.count))
      {
        if(report)
          dt_print(DT_DEBUG_ALWAYS,
             "[iop_validate_params] `%s' failed for not null terminated type string"
             " \"%s\";",
               name, field->header.type_name);
        all_ok = FALSE;
      }
    }
    else
    {
      for(int i = 0, item_offset = 0;
          i < field->Array.count;
          i++, item_offset += field->Array.field->header.size)
      {
        if(!_iop_validate_params(field->Array.field,
                                 (uint8_t *)params + item_offset, report, name))
        {
          if(report)
            dt_print(DT_DEBUG_ALWAYS, "[iop_validate_params] `%s' failed"
                   " for type \"%s\", for array element \"%d\"",
                     name, field->header.type_name, i);
          all_ok = FALSE;
          break;
        }
      }
    }
    break;
  case DT_INTROSPECTION_TYPE_FLOAT:
    all_ok = dt_isnan(*(float*)p)
          || dt_isinf(*(float*)p)
          || (*(float*)p >= field->Float.Min && *(float*)p <= field->Float.Max);
    gboolean relaxed = FALSE;
    if(!all_ok)
    {
      const float eps = 1.00001f;
      if(*(float*)p >= field->Float.Min / eps && *(float*)p <= field->Float.Max * eps)
      {
        all_ok = TRUE;
        relaxed = TRUE;
      }
    }
    values = g_strdup_printf
      (" (%.8f - [%f..%f] : default %f)%s",
       *(float*)p,
       field->Float.Min, field->Float.Max,
       field->Float.Default,
       relaxed ? " relaxed range" : "");
    break;
  case DT_INTROSPECTION_TYPE_INT:
    all_ok = (*(int*)p >= field->Int.Min && *(int*)p <= field->Int.Max);
    values = g_strdup_printf
       (" (%d - [%d..%d] : default %d)",
        *(int*)p,
        field->Int.Min, field->Int.Max,
        field->Int.Default);
    break;
  case DT_INTROSPECTION_TYPE_UINT:
    all_ok = (*(unsigned int*)p >= field->UInt.Min
              && *(unsigned int*)p <= field->UInt.Max);
    values = g_strdup_printf
      (" (%ud - [%ud..%ud] : default %ud)",
       *(unsigned int*)p,
       field->UInt.Min, field->UInt.Max,
       field->UInt.Default);
    break;
  case DT_INTROSPECTION_TYPE_USHORT:
    all_ok = (*(unsigned short int*)p >= field->UShort.Min
              && *(unsigned short int*)p <= field->UShort.Max);
    values = g_strdup_printf
      (" (%ud - [%ud..%ud] : default %ud)",
       *(unsigned short int*)p,
       field->UShort.Min, field->UShort.Max,
       field->UShort.Default);
    break;
  case DT_INTROSPECTION_TYPE_INT8:
    all_ok = (*(int8_t*)p >= field->Int8.Min && *(int8_t*)p <= field->Int8.Max);
    values = g_strdup_printf
      (" (%d - [%d..%d] : default %d)",
       *(int8_t*)p,
       field->Int8.Min, field->Int8.Max,
       (int8_t)field->Int8.Default);
    break;
  case DT_INTROSPECTION_TYPE_CHAR:
    all_ok = (*(char*)p >= field->Char.Min && *(char*)p <= field->Char.Max);
    values = g_strdup_printf
      (" (%c - [%c..%c] : default %c)",
       *(char*)p,
       field->Char.Min, field->Char.Max,
       field->Char.Default);
    break;
  case DT_INTROSPECTION_TYPE_FLOATCOMPLEX:
    all_ok = creal(*(float complex*)p) >= creal(field->FloatComplex.Min) &&
             creal(*(float complex*)p) <= creal(field->FloatComplex.Max) &&
             cimag(*(float complex*)p) >= cimag(field->FloatComplex.Min) &&
             cimag(*(float complex*)p) <= cimag(field->FloatComplex.Max);
    break;
  case DT_INTROSPECTION_TYPE_ENUM:
    all_ok = FALSE;
    for(dt_introspection_type_enum_tuple_t *i = field->Enum.values;
        i && i->name;
        i++)
    {
      if(i->value == *(int*)p)
      {
        all_ok = TRUE;
        break;
      }
    }
    values = g_strdup_printf
      (" (%d)", *(int*)p);
    break;
  case DT_INTROSPECTION_TYPE_BOOL:
    // *(gboolean*)p
    values = g_strdup_printf
      (" (%d)", *(gboolean*)p);
    break;
  case DT_INTROSPECTION_TYPE_OPAQUE:
    // TODO: special case float2
    break;
  default:
    dt_print(DT_DEBUG_ALWAYS,
             "[iop_validate_params] `%s' unsupported introspection type \"%s\" encountered,"
             " (field %s)",
             name, field->header.type_name, field->header.name);
    all_ok = FALSE;
    break;
  }

  if(all_ok)
  {
    dt_print(DT_DEBUG_PIPE | DT_DEBUG_VERBOSE,
             "[iop_validate_params] `%s' validated data for type \"%s\"%s%s%s",
             name, field->header.type_name,
             *field->header.name ? ", field: " : "",
             field->header.name, values ? values : "");
  }
  else if(report)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[iop_validate_params] `%s' failed for type \"%s\"%s%s%s",
             name, field->header.type_name,
             *field->header.name ? ", field: " : "",
             field->header.name, values ? values : "");
  }
  g_free(values);

  return all_ok;
}

void dt_iop_commit_params(dt_iop_module_t *module,
                          dt_iop_params_t *params,
                          dt_develop_blend_params_t *blendop_params,
                          dt_dev_pixelpipe_t *pipe,
                          dt_dev_pixelpipe_iop_t *piece)
{
  memcpy(piece->blendop_data, blendop_params, sizeof(dt_develop_blend_params_t));

  // copy the refinements previewed as off into the piece, under the blend
  // data's lock: the renderer reads only this copy
  dt_masks_refine_bypass_commit(module, piece);

  /* We have to take blending parameters into account for the hash if
      a) there is some blending active detected via the mask_mode or
      b) we have a blending module in focus so we have valid cachelines
  */
  const gboolean is_blending =
    piece->enabled && module->flags() & IOP_FLAGS_SUPPORTS_BLENDING &&
    (blendop_params->mask_mode != DEVELOP_MASK_DISABLED || dt_dev_gui_module() == module);

  /* 1. make blendop_params available dt_iop_module_t struct.
        Also checks for a new source raster mask module. This is important as we
        can't know from here if that raster mask is actually available: we handle
        this case by having dt_iop_commit_blend_params() partly invalidate the cache
        to enforce a valid raster, but only when the raster mask is actually in use.
  */
  // the pipe goes along whenever the module blends, not only in raster mode: a
  // raster element of the mask reads a source too, with no RASTER bit. It is
  // harmless, as dt_iop_commit_blend_params only invalidates a source that is
  // read and whose mask is missing from this pipe
  dt_iop_commit_blend_params(module, blendop_params, is_blending ? pipe : NULL);

#ifdef HAVE_OPENCL
  // assume process_cl is ready, commit_params can overwrite this.
  if(module->process_cl)
    piece->process_cl_ready = TRUE;
#endif

  // register if module allows tiling, commit_params can overwrite this.
  if(module->flags() & IOP_FLAGS_ALLOW_TILING)
    piece->process_tiling_ready = TRUE;

  if((piece->enabled || module->enabled) // better to check for both
    && module->so->get_introspection()
    && darktable.unmuted & DT_DEBUG_PARAMS)
  {
    if(!_iop_validate_params(module->so->get_introspection()->field,
                             params,
                             TRUE,
                             module->so->op))
    {
      // FIXME maybe we can hint a warning in the module UI or possibly
      // disable the piece ? Requires more introspection fixes (especially enums) to be safe
      dt_control_log
        (_("'%s' has an introspection error"), module->op);
    }
  }

  module->commit_params(module, params, pipe, piece);

  dt_hash_t phash = DT_INVALID_HASH;
  // 2. compute the hash only if piece is enabled
  if(piece->enabled)
  {
    phash = dt_hash(DT_INITHASH, &module->so->op, strlen(module->so->op));
    phash = dt_hash(phash, &module->instance, sizeof(int32_t));
    phash = dt_hash(phash, params, module->params_size);

    if(is_blending)
    {
      phash = dt_hash(phash, blendop_params, sizeof(dt_develop_blend_params_t));

      dt_masks_form_t *grp = dt_masks_get_from_id(darktable.develop, blendop_params->mask_id);
      if(grp)
      {
        phash = dt_masks_group_hash(phash, grp);
      }
      // a NO_MASKS module's blend mask, apart from its own shapes above
      dt_masks_form_t *blend_grp =
        dt_masks_get_from_id(darktable.develop, blendop_params->blend_mask_id);
      if(blend_grp)
      {
        phash = dt_masks_group_hash(phash, blend_grp);
      }

      // previewing a refinement as off changes the render but no parameter, so
      // it enters the hash, from the snapshot above, not from blend_data
      const dt_hash_t bph = dt_masks_refine_bypass_hash(&piece->refine_bypass);
      phash = dt_hash(phash, &bph, sizeof(dt_hash_t));
    }
  }
  piece->hash = phash;
}

void dt_iop_gui_cleanup_module(dt_iop_module_t *module)
{
  dt_masks_forget_module(module);
  if(darktable.develop->header_buttons_module == module)
    darktable.develop->header_buttons_module = NULL;
  g_slist_free_full(module->widget_list, g_free);
  module->widget_list = NULL;
  DT_CONTROL_SIGNAL_DISCONNECT_ALL(module, module->so->op);
  if(module->gui_cleanup) module->gui_cleanup(module);
  // before the destroy below: while hosted, the masks panel is parented in its
  // host, not in this module's expander, and would outlive it
  dt_iop_gui_blend_masks_panel_release(module);
  gtk_widget_destroy(module->expander ? module->expander : module->widget);
  // Do not leave borrowed GTK pointers behind while asynchronous signals can
  // still carry this module until the GUI thread drains their queue.
  module->expander = NULL;
  module->widget = NULL;
  dt_iop_gui_cleanup_blending(module);
  dt_pthread_mutex_destroy(&module->gui_lock);
  dt_free_align(module->gui_data);
  module->gui_data = NULL;
}

void dt_iop_gui_update(dt_iop_module_t *module)
{
  DT_ENTER_GUI_UPDATE();
  if(!dt_iop_is_hidden(module))
  {
    if(module->gui_data)
    {
      dt_bauhaus_update_from_field(module, NULL, NULL, NULL);

      if(module->params && module->gui_update)
      {
        if(module->widget && dt_conf_get_bool("plugins/darkroom/show_warnings"))
        {
          GtkWidget *label_widget = dt_gui_container_first_child
            (GTK_CONTAINER(gtk_widget_get_parent(module->widget)));
          if(!g_strcmp0(gtk_widget_get_name(label_widget), "iop-plugin-warning"))
            gtk_widget_destroy(label_widget);
          module->has_trouble = FALSE;
        }
        module->gui_update(module);
      }
      dt_iop_gui_update_blending(module);
      dt_iop_gui_update_expanded(module);
    }
    dt_iop_gui_update_header(module);
    dt_guides_update_module_widget(module);

    // this signal must be raised only safely when the darkroom and history
    // if available.
    if(!darktable.develop->history_updating
       && !darktable.develop->gui_synch
       && module->operation_tags() & IOP_TAG_DISTORT)
    {
      DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_DISTORT);
    }
  }
  DT_LEAVE_GUI_UPDATE();
}

void dt_iop_gui_reset(dt_iop_module_t *module)
{
  DT_ENTER_GUI_UPDATE();
  if(module->gui_reset && !dt_iop_is_hidden(module))
    module->gui_reset(module);
  DT_LEAVE_GUI_UPDATE();
}

// a reset drops the module's mask unless it is locked, and a NO_MASKS
// module's own shapes, which go with its params whatever the lock
static void _reset_remove_masks(dt_iop_module_t *module)
{
  const dt_develop_blend_params_t *bp = module->blend_params;
  const gboolean locked = dt_develop_blend_mask_locked(bp);
  const gboolean own_shapes = module->flags() & IOP_FLAGS_NO_MASKS;
  const dt_mask_id_t ids[] = { !locked || own_shapes ? bp->mask_id : NO_MASKID,
                               !locked ? bp->blend_mask_id : NO_MASKID };
  for(size_t k = 0; k < G_N_ELEMENTS(ids); k++)
  {
    if(!dt_is_valid_maskid(ids[k])) continue;
    dt_masks_form_t *grp = dt_masks_get_from_id(darktable.develop, ids[k]);
    if(grp) dt_masks_form_remove(module, NULL, grp);
  }
}

// resets the blend params to the defaults, but for a locked mask, which keeps
// its own (see dt_develop_blend_keep_locked_mask). `before` is the params as
// they were before dt_iop_reload_defaults(), which commits the defaults
// itself and so clears the lock
static void _commit_reset_blend_params(dt_iop_module_t *module,
                                       const dt_develop_blend_params_t *before)
{
  if(!dt_develop_blend_mask_locked(before))
  {
    dt_iop_commit_blend_params(module, module->default_blendop_params, NULL);
    return;
  }
  // not the default_blendop_params pointer itself: dt_iop_commit_blend_params
  // drops the raster mask source for that one, and a locked mask keeps it
  dt_develop_blend_params_t reset = *module->default_blendop_params;
  dt_develop_blend_keep_locked_mask(module, &reset, before);
  dt_iop_commit_blend_params(module, &reset, NULL);
}

void dt_iop_reset_params(dt_iop_module_t *module)
{
  _reset_remove_masks(module);
  const dt_develop_blend_params_t before = *module->blend_params;
  dt_iop_reload_defaults(module);
  _commit_reset_blend_params(module, &before);
}

// kept for direct callers from accelerators
static gboolean _gui_reset_callback(GtkButton *button,
                                    GdkEventButton *event,
                                    dt_iop_module_t *module)
{
  // never use the callback if module is always disabled
  const gboolean disabled = !module->default_enabled && module->hide_enable_button;
  if(disabled) return FALSE;

  // Ctrl is used to apply any auto-presets to the current module
  // If Ctrl was not pressed, or no auto-presets were applied, reset the module parameters
  if(!(event
       && dt_modifier_is(dt_gdk_event_get_state(event), GDK_CONTROL_MASK))
     || !dt_gui_presets_autoapply_for_module(module, NULL))
  {
    /* reset to default params */
    dt_iop_reset_params(module);

    // the module's forms changed behind the masks panel
    dt_iop_gui_blend_forms_reloaded(module);

    /* reset ui to its defaults */
    dt_iop_gui_reset(module);

    /* update ui to default params*/
    dt_iop_gui_update(module);

    dt_dev_add_history_item(module->dev, module, TRUE);
  }

  // rebuild the accelerators
  dt_iop_connect_accels_multi(module->so);

  return TRUE;
}

static void _gui_reset_clicked(GtkGestureSingle *gesture,
                               gint n_press,
                               gdouble x,
                               gdouble y,
                               dt_iop_module_t *module)
{
  // never use the callback if module is always disabled
  const gboolean disabled = !module->default_enabled && module->hide_enable_button;
  if(disabled) return;

  // Ctrl is used to apply any auto-presets to the current module
  // If Ctrl was not pressed, or no auto-presets were applied, reset the module parameters
  if(!((dt_key_modifier_state() & GDK_CONTROL_MASK)
       && dt_gui_presets_autoapply_for_module(module, NULL)))
  {
    /* reset to default params */
    dt_iop_reset_params(module);

    // the module's forms changed behind the masks panel
    dt_iop_gui_blend_forms_reloaded(module);

    /* reset ui to its defaults */
    dt_iop_gui_reset(module);

    /* update ui to default params*/
    dt_iop_gui_update(module);

    dt_dev_add_history_item(module->dev, module, TRUE);
  }

  // rebuild the accelerators
  dt_iop_connect_accels_multi(module->so);
}

// kept for direct callers from accelerators
static gboolean _presets_popup_callback(GtkWidget *button,
                                        GdkEventButton *event,
                                        dt_iop_module_t *module)
{
  const gboolean disabled = !module->default_enabled && module->hide_enable_button;
  if(disabled) return FALSE;

  dt_gui_presets_popup_menu_show_for_module(button, module);

  return TRUE;
}

static void _presets_popup_clicked(GtkGestureSingle *gesture,
                                   gint n_press,
                                   gdouble x,
                                   gdouble y,
                                   dt_iop_module_t *module)
{
  const gboolean disabled = !module->default_enabled && module->hide_enable_button;
  if(disabled) return;

  GtkWidget *button = dt_gui_get_widget(gesture);
  dt_gui_presets_popup_menu_show_for_module(button, module);
}

/* per-presets-button hysteresis state: a continuous trackpad gesture is a
 * series of swipes and each swipe ends with a short opposite-sign stream
 * (fingers lifting / rebounding), which the discrete scroll proxy turns
 * into a step back.  Mid-list that oscillates between two presets; at the
 * first/last preset it flashes between the boundary preset and its
 * neighbour and spams the "(first)"/"(last)" toast.  The state is stored
 * per button (not process-global) so that a step on one module's presets
 * cannot dampen another module's, and the dampener only applies to smooth
 * (trackpad) scrolls: reversing a clicky wheel is a deliberate direction
 * change and must apply immediately. */
typedef struct dt_presets_scroll_t
{
  gint64 last_step_time;
  int last_dir;
} dt_presets_scroll_t;

static void _presets_scrolled(GtkEventControllerScroll *controller,
                              gdouble dx,
                              gdouble dy,
                              dt_iop_module_t *module)
{
  if(dy == 0.0 && dx == 0.0) return;

  // preset cycling: right==down==next
  // the DISCRETE scroll proxy already accumulates smooth deltas into unit
  // steps, so dx/dy are integer steps here; only apply a preset when one
  // was actually emitted (a zero delta would query "adjacent to nothing"
  // and show a misleading "(last)" toast).
  const int delta = fabs(dx) > fabs(dy) ? (int)dx : (int)dy;
  if(delta == 0) return;

  GdkEvent *event = dt_gui_get_current_event(GTK_EVENT_CONTROLLER(controller));
  const gboolean smooth = event
    && dt_gdk_event_get_scroll_direction(event) == GDK_SCROLL_SMOOTH;
#if !GTK_CHECK_VERSION(4, 0, 0)
  if(event) gdk_event_free(event);
#endif

  GtkWidget *widget = dt_gui_get_widget(controller);
  dt_presets_scroll_t *state
    = g_object_get_data(G_OBJECT(widget), "dt_presets_scroll_state");
  if(!state)
  {
    state = g_malloc0(sizeof(dt_presets_scroll_t));
    g_object_set_data_full(G_OBJECT(widget), "dt_presets_scroll_state",
                           state, g_free);
  }

  const gint64 now = g_get_monotonic_time();
  if(smooth
     && state->last_dir != 0
     && (delta > 0) != (state->last_dir > 0)
     && now - state->last_step_time < 250000)
    return;
  state->last_dir = delta > 0 ? 1 : -1;
  state->last_step_time = now;

  dt_gui_presets_apply_adjacent_preset(module, delta);
}

gboolean dt_iop_has_focus(const dt_iop_module_t *module)
{
  return module
      && module->dev
      && module->dev->gui_attached
      && module == module->dev->gui_module
      && dt_dev_modulegroups_test_activated(darktable.develop);
}

void dt_iop_request_focus(dt_iop_module_t *module)
{
  dt_develop_t *dev = darktable.develop;
  dt_iop_module_t *out_focus_module = dev->gui_module;

  // disable global color picker on any focus change request
  // unless restrict histogram is active
  if(!darktable.lib->proxy.colorpicker.restrict_histogram)
    dt_iop_color_picker_reset(NULL, TRUE);

  if(DT_IN_GUI_UPDATE() || (out_focus_module == module))
    return;

  dev->gui_module = module;
  dev->focus_hash = TRUE;

  dt_free_align(dev->full.pipe->bcache_data);
  dev->full.pipe->bcache_data = NULL;
  dt_free_align(dev->preview_pipe->bcache_data);
  dev->preview_pipe->bcache_data = NULL;
  dt_free_align(dev->preview2.pipe->bcache_data);
  dev->preview2.pipe->bcache_data = NULL;

  /* lets lose the focus of previous focus module*/
  if(out_focus_module)
  {
    if(out_focus_module->gui_focus)
      out_focus_module->gui_focus(out_focus_module, FALSE);

    dt_iop_color_picker_reset(out_focus_module, TRUE);

    gtk_widget_set_state_flags(dt_iop_gui_get_pluginui(out_focus_module),
                               GTK_STATE_FLAG_NORMAL, TRUE);

    dt_iop_connect_accels_multi(out_focus_module->so);

    /* reset mask view */
    dt_masks_reset_form_gui();

    /* do stuff needed in the blending gui */
    dt_iop_gui_blending_lose_focus(out_focus_module);

    /* redraw the expander */
    gtk_widget_queue_draw(out_focus_module->expander);

    /* and finally collection restore hinter messages */
    dt_collection_hint_message(darktable.collection);

    if(darktable.cldiff_stats)  // handle visualizing of module having focus
      dt_dev_reprocess_center(dev, out_focus_module->iop_order);

    // we also remove the focus css class
    GtkWidget *iop_w = gtk_widget_get_parent(dt_iop_gui_get_pluginui(out_focus_module));
    dt_gui_remove_class(iop_w, "dt_module_focus");
    GtkWidget *hevb = dtgtk_expander_get_header_event_box(
      DTGTK_EXPANDER(out_focus_module->expander));
    dt_gui_remove_class(out_focus_module->expander, "dt_module_focus");
    dt_gui_remove_class(hevb, "dt_module_focus");
    dt_gui_remove_class(out_focus_module->header, "dt_module_focus");
  }

  /* set the focus on module */
  if(module)
  {
    gtk_widget_set_state_flags(dt_iop_gui_get_pluginui(module),
                               GTK_STATE_FLAG_SELECTED, TRUE);

    dt_iop_connect_accels_multi(module->so);

    if(module->gui_focus)
      module->gui_focus(module, TRUE);

    /* do stuff needed in the blending gui */
    dt_iop_gui_blending_gain_focus(module);

    /* redraw the expander */
    gtk_widget_queue_draw(module->expander);

    if(darktable.cldiff_stats)  // handle visualizing of module getting focus
      dt_dev_reprocess_center(dev, module->iop_order);

    // we also add the focus css class
    GtkWidget *iop_w =
      gtk_widget_get_parent(dt_iop_gui_get_pluginui(dev->gui_module));
    dt_gui_add_class(iop_w, "dt_module_focus");
    GtkWidget *hevb = dtgtk_expander_get_header_event_box(
      DTGTK_EXPANDER(dev->gui_module->expander));
    dt_gui_add_class(dev->gui_module->expander, "dt_module_focus");
    dt_gui_add_class(hevb, "dt_module_focus");
    dt_gui_add_class(dev->gui_module->header, "dt_module_focus");

    // update last preset name to get the update preset entry
    gboolean writeprotect = FALSE;
    gchar *name = dt_get_active_preset_name(module, &writeprotect);
    if(!writeprotect && name)
      dt_gui_store_last_preset(name);
    g_free(name);
  }

  /* update sticky accels window */
  if(darktable.view_manager->accels_window.window
     && darktable.view_manager->accels_window.sticky)
    dt_view_accels_refresh(darktable.view_manager);

  const int tags_filter = (out_focus_module ? out_focus_module->operation_tags_filter() : 0)
                        | (module ? module->operation_tags_filter() : 0);
  if(tags_filter)
  {
    dt_dev_pixelpipe_rebuild(dev);
  }

  // update guides button state
  dt_guides_update_button_state();
  // the always-on mask panel, if no module's mask is in it, says why: no relocate
  // comes for a module without a blending GUI, or for focus leaving one
  dt_iop_gui_blend_masks_panel_idle_sync();
  dt_iop_gui_blend_masks_panel_sync_toolbox();

  dt_control_change_cursor("default");
  dt_control_queue_redraw_center();
}

/*
 * NEW EXPANDER
 */

static void _gui_set_single_expanded(dt_iop_module_t *module, gboolean expanded)
{
  if(!module->expander) return;

  /* update expander arrow state */
  dtgtk_expander_set_expanded(DTGTK_EXPANDER(module->expander), expanded);

  /* store expanded state of module.
   * we do that first, so update_expanded won't think it should be visible
   * and undo our changes right away. */
  module->expanded = expanded;

  /* show / hide plugin widget */
  if(expanded)
  {
    /* set this module to receive focus / draw events*/
    dt_iop_request_focus(module);
    dt_iop_gui_blending_gain_focus(module);

    /* focus the current module */
    for(int k = 0; k < DT_UI_CONTAINER_SIZE; k++)
      dt_ui_container_focus_widget(darktable.gui->ui, k, module->expander);

    /* redraw center, iop might have post expose */
    dt_control_queue_redraw_center();
  }
  else
  {
    if(module->dev->gui_module == module)
    {
      dt_iop_request_focus(NULL);
      dt_control_queue_redraw_center();
    }
  }

  // a module folded without being focused loses its header too
  dt_iop_gui_blend_masks_panel_peek(module);

  char var[1024];
  snprintf(var, sizeof(var), "plugins/darkroom/%s/expanded", module->op);
  dt_conf_set_bool(var, expanded);
}

void dt_iop_gui_set_expanded(dt_iop_module_t *module,
                             const gboolean expanded,
                             const gboolean collapse_others)
{
  if(!module->expander) return;
  /* handle shiftclick on expander, hide all except this */
  if(collapse_others)
  {
    const int current_group = dt_dev_modulegroups_get_activated(module->dev);
    const gboolean group_only = dt_conf_get_bool("darkroom/ui/single_module_group_only");

    GList *iop = module->dev->iop;
    gboolean all_other_closed = TRUE;
    while(iop)
    {
      dt_iop_module_t *m = iop->data;
      if(m != module && (dt_iop_shown_in_group(m, current_group) || !group_only))
      {
        all_other_closed = all_other_closed && !m->expanded;
        _gui_set_single_expanded(m, FALSE);
      }

      iop = g_list_next(iop);
    }
    if(all_other_closed)
      _gui_set_single_expanded(module, !module->expanded);
    else
      _gui_set_single_expanded(module, TRUE);
  }
  else
  {
    /* else just toggle */
    _gui_set_single_expanded(module, expanded);
  }
}

void dt_iop_gui_update_expanded(dt_iop_module_t *module)
{
  if(!module->expander) return;

  const gboolean expanded = module->expanded;

  dtgtk_expander_set_expanded(DTGTK_EXPANDER(module->expander), expanded);
  dt_iop_gui_blend_masks_panel_peek(module);
}

static void _iop_plugin_body_pressed(GtkGestureSingle *gesture,
                                     gint n_press,
                                     gdouble x,
                                     gdouble y,
                                     dt_iop_module_t *module)
{
  /* the body only reacts to a primary click (focus); right-clicks -- on
   * the body background or bubbled up from a child widget without its own
   * right-click handling -- must not open the preset menu, that is the
   * header's job (see #21778) */
  if(gtk_gesture_single_get_current_button(gesture) == GDK_BUTTON_PRIMARY)
  {
    dt_iop_request_focus(module);
  }
}

static void _iop_plugin_header_released(GtkGestureSingle *gesture,
                                        gint n_press,
                                        gdouble x,
                                        gdouble y,
                                        dt_iop_module_t *module)
{
  if(n_press >= 2) return;

  // ignore clicks on buttons inside the header (presets, reset, enable, multiinstance)
#if GTK_CHECK_VERSION(4, 0, 0)
  /* GTK4 has no gtk_get_event_widget(): find the widget under the release
   * point inside the header instead, and ignore the release if it lands on
   * (or inside) a button -- the gesture receives releases over the whole
   * header, including its child buttons (e.g. a press started on the header
   * and released over a button).  The surface-compare alternative is wrong:
   * gdk_event_get_surface() always returns this widget's own surface. */
  GtkWidget *const header = dt_gui_get_widget(gesture);
  GtkWidget *target = gtk_widget_pick(header, x, y, GTK_PICK_DEFAULT);
  for(; target && target != header; target = gtk_widget_get_parent(target))
    if(GTK_IS_BUTTON(target)) return;
#else
  const GdkEvent *event = gtk_gesture_get_last_event(GTK_GESTURE(gesture), NULL);
  if(event && GTK_IS_BUTTON(gtk_get_event_widget((GdkEvent *)event)))
    return;
#endif

  const guint button = gtk_gesture_single_get_current_button(gesture);

  if(button == GDK_BUTTON_PRIMARY)
  {
    if(dt_modifier_is(dt_key_modifier_state(), GDK_SHIFT_MASK | GDK_CONTROL_MASK))
      ; // do nothing (for easier dragging)
    else if(_header_rename_click(dt_key_modifier_state()))
    {
      dt_iop_gui_rename_module(module);
      return;
    }
    else
    {
      const gboolean collapse_others =
        !dt_conf_get_bool("darkroom/ui/single_module")
        != (!dt_modifier_is(dt_key_modifier_state(), GDK_SHIFT_MASK));

      dt_iop_gui_set_expanded(module, !module->expanded, collapse_others);

      // rebuild the accelerators
      dt_iop_connect_accels_multi(module->so);

      //used to take focus away from module search text input box when module selected
      gtk_widget_grab_focus(dt_ui_center(darktable.gui->ui));

      return;
    }
  }
  else if(button == GDK_BUTTON_SECONDARY)
  {
    GtkWidget *widget = dt_gui_get_widget(gesture); 
    _presets_popup_callback(widget, NULL, module);
    return;
  }
}

static void _header_size_callback(GtkWidget *widget,
                                  GdkRectangle *allocation,
                                  GtkWidget *header)
{
  gchar *config = dt_conf_get_string("darkroom/ui/hide_header_buttons");

  GList *children = gtk_container_get_children(GTK_CONTAINER(header));

  const gint panel_trigger_width = 250;

  GList *button = children;
  GtkRequisition button_size;
  gtk_widget_show(GTK_WIDGET(button->data));
  gtk_widget_get_preferred_size(GTK_WIDGET(button->data), &button_size, NULL);

  int num_buttons = 0;
  for(button = g_list_last(children);
      button && GTK_IS_BUTTON(button->data);
      button = g_list_previous(button)) num_buttons++;

  gboolean hide_all = (allocation->width == 1);
  int num_to_unhide = (allocation->width - 2) / button_size.width;
  double opacity_leftmost = num_to_unhide > 0
    ? 1.0
    : (double) allocation->width / button_size.width;

  double opacity_others = 1.0;

  if(g_strcmp0(config, "glide")) // glide uses all defaults above
  {
    // these all (un)hide all buttons at the same time
    if(num_to_unhide < num_buttons) num_to_unhide = 0;

    if(!g_strcmp0(config, "smooth"))
    {
      opacity_others = opacity_leftmost;
    }
    else
    {
      if(!g_strcmp0(config, "fit"))
      {
        opacity_leftmost = 1.0;
      }
      else
      {
        GdkRectangle total_alloc;
        gtk_widget_get_allocation(header, &total_alloc);

        if(!g_strcmp0(config, "auto"))
        {
          opacity_leftmost = 1.0;
          if(total_alloc.width < panel_trigger_width) hide_all = TRUE;
        }
        else if(!g_strcmp0(config, "fade"))
        {
          opacity_leftmost = opacity_others =
            (total_alloc.width - panel_trigger_width) / 100.;
        }
        else
        {
          dt_print(DT_DEBUG_ALWAYS,
                   "[header size callback] unknown darkroom/ui/hide_header_buttons"
                   " option %s", config);
        }
      }
    }
  }

  GList *prev_button = NULL;

  for(button = g_list_last(children);
      button && GTK_IS_BUTTON(button->data);
      button = g_list_previous(button))
  {
    GtkWidget *b = GTK_WIDGET(button->data);

    if(!gtk_widget_get_visible(b))
    {
      if(num_to_unhide == 0) break;
      --num_to_unhide;
    }

    gtk_widget_set_visible(b, !hide_all);
    gtk_widget_set_opacity(b, opacity_others);

    prev_button = button;
  }
  if(prev_button && num_to_unhide == 0)
    gtk_widget_set_opacity(GTK_WIDGET(prev_button->data), opacity_leftmost);

  g_list_free(children);
  g_free(config);

  dt_gui_widget_reallocate_now(header);
}

gboolean dt_iop_show_hide_header_buttons(dt_iop_module_t *module,
                                         GdkEventCrossing *event,
                                         gboolean show_buttons,
                                         const gboolean always_hide)
{
  // check if Entry widget for module name edit exists
  GtkWidget *header = module->header;
  GtkWidget *focused = gtk_container_get_focus_child(GTK_CONTAINER(header));
  if(focused && GTK_IS_ENTRY(focused)) return TRUE;

  if(event && (darktable.develop->darkroom_skip_mouse_events ||
     event->detail == GDK_NOTIFY_INFERIOR ||
     event->mode != GDK_CROSSING_NORMAL)) return TRUE;

  const char *config = dt_conf_get_string_const("darkroom/ui/hide_header_buttons");

  gboolean dynamic = FALSE;
  double opacity = 1.0;
  if(!g_strcmp0(config, "always"))
  {
    show_buttons = TRUE;
  }
  else if(!g_strcmp0(config, "dim"))
  {
    if(!show_buttons) opacity = 0.3;
    show_buttons = TRUE;
  }
  else if(!g_strcmp0(config, "active"))
    ;
  else
    dynamic = TRUE;

  const gboolean disabled = !module->default_enabled && module->hide_enable_button;

  GList *children = gtk_container_get_children(GTK_CONTAINER(header));

  GList *button;
  for(button = g_list_last(children);
      button && GTK_IS_BUTTON(button->data);
      button = g_list_previous(button))
  {
    gtk_widget_set_no_show_all(GTK_WIDGET(button->data), TRUE);
    gtk_widget_set_visible(GTK_WIDGET(button->data), show_buttons && !always_hide && !disabled);
    gtk_widget_set_opacity(GTK_WIDGET(button->data), opacity);
  }
  if(GTK_IS_DRAWING_AREA(button->data))
  {
    // temporarily or permanently (de)activate width trigger widget
    if(dynamic)
      gtk_widget_set_visible(GTK_WIDGET(button->data), !show_buttons && !always_hide);
    else
      gtk_widget_destroy(GTK_WIDGET(button->data));
  }
  else
  {
    if(dynamic)
    {
      GtkWidget *space = gtk_drawing_area_new();
      gtk_box_pack_end(GTK_BOX(header), space, TRUE, TRUE, 0);
      gtk_widget_show(space);
      g_signal_connect(G_OBJECT(space), "size-allocate",
                       G_CALLBACK(_header_size_callback), header);
    }
  }

  g_list_free(children);

  if(dynamic && !show_buttons && !always_hide)
  {
    GdkRectangle fake_allocation = {.width = UINT16_MAX};
    _header_size_callback(NULL, &fake_allocation, header);
  }

  return TRUE;
}

static void _display_mask_indicator_callback(GtkToggleButton *bt,
                                             dt_iop_module_t *module)
{
  DT_GUARD_GUI_UPDATE();
  // the same as the mask header's overlay button, which it mirrors
  dt_iop_gui_blend_mask_display(module, gtk_toggle_button_get_active(bt));
}

typedef struct _mask_counts_t
{
  int total, circles, ellipses, paths, gradients, brushes, objects, rasters;
  GHashTable *params; // parametric elements by channel label
} _mask_counts_t;

static gboolean _count_mask_element(const dt_masks_point_group_t *pt,
                                    const dt_masks_form_t *form,
                                    const dt_masks_form_t *owner,
                                    void *data)
{
  _mask_counts_t *c = data;
  if(!form || (form->type & DT_MASKS_GROUP)) return FALSE;
  c->total++;
  if(form->type & DT_MASKS_CIRCLE) c->circles++;
  else if(form->type & DT_MASKS_ELLIPSE) c->ellipses++;
  else if(form->type & DT_MASKS_PATH) c->paths++;
  else if(form->type & DT_MASKS_GRADIENT) c->gradients++;
  else if(form->type & DT_MASKS_BRUSH) c->brushes++;
  // an edit made with AI support still holds its objects without it
  else if(form->type & DT_MASKS_OBJECT) c->objects++;
  else if(form->type & DT_MASKS_RASTER) c->rasters++;
  else if(form->type & DT_MASKS_PARAMETRIC)
  {
    const char *label = dt_masks_parametric_type_label(form);
    if(label)
      g_hash_table_insert(c->params, (gpointer)label,
                          GINT_TO_POINTER(GPOINTER_TO_INT(g_hash_table_lookup(c->params, label))
                                          + 1));
  }
  return FALSE;
}

// appends "<n> <kind>" to a comma-separated list, `fmt` being the plural
// form for `n` (ngettext at the caller, so each pair is extracted)
static void _append_count(GString *list, const int n, const char *fmt)
{
  if(n <= 0) return;
  if(list->len) g_string_append(list, ", ");
  g_string_append_printf(list, fmt, n);
}

static gboolean _mask_indicator_tooltip(GtkWidget *treeview,
                                        gint x,
                                        gint y,
                                        gboolean kb_mode,
                                        GtkTooltip* tooltip,
                                        dt_iop_module_t *module)
{
  if(!module || !module->mask_indicator || !module->blend_params) return FALSE;

  const gboolean raster = module->blend_params->mask_mode & DEVELOP_MASK_RASTER;
  _mask_counts_t c = { .params = g_hash_table_new(g_str_hash, g_str_equal) };

  if(raster)
    c.total = c.rasters = 1;
  else
    dt_masks_group_walk(module->dev->forms,
                        dt_masks_get_from_id(module->dev,
                                             dt_develop_blend_mask_group_id(module,
                                                                            module->blend_params)),
                        _count_mask_element, &c);

  gchar *part1 = NULL;
  if(c.total == 0)
  {
    part1 = g_strdup(_("this module has a mask with 0 elements (uniform mask)"));
  }
  else
  {
    GString *breakdown = g_string_new(NULL);
    _append_count(breakdown, c.circles, ngettext("%d circle", "%d circles", c.circles));
    _append_count(breakdown, c.ellipses, ngettext("%d ellipse", "%d ellipses", c.ellipses));
    _append_count(breakdown, c.paths, ngettext("%d path", "%d paths", c.paths));
    _append_count(breakdown, c.gradients, ngettext("%d gradient", "%d gradients", c.gradients));
    _append_count(breakdown, c.brushes, ngettext("%d brush", "%d brushes", c.brushes));
    _append_count(breakdown, c.objects, ngettext("%d AI object", "%d AI objects", c.objects));
    _append_count(breakdown, c.rasters,
                  ngettext("%d raster mask", "%d raster masks", c.rasters));

    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, c.params);
    while(g_hash_table_iter_next(&iter, &key, &value))
    {
      const int cnt = GPOINTER_TO_INT(value);
      const char *label = (const char *)key;
      g_string_append_printf(breakdown, "%s%d %s", (breakdown->len ? ", " : ""),
                             cnt, label);
    }

    part1 = g_strdup_printf(ngettext("this module has a mask with %d element (%s)",
                                     "this module has a mask with %d elements (%s)", c.total),
                            c.total, breakdown->str);

    g_string_free(breakdown, TRUE);
  }
  g_hash_table_destroy(c.params);

  gchar *part2 = NULL;
  if(raster && module->raster_mask.sink.source)
  {
    // the name is markup and the tooltip plain text: unescaped, a "&" in an
    // instance name would read "&amp;"
    gchar *markup = dt_history_item_get_name(module->raster_mask.sink.source);
    gchar *source = NULL;
    if(!pango_parse_markup(markup, -1, 0, NULL, &source, NULL, NULL))
      source = g_strdup(markup);
    g_free(markup);
    part2 = g_strdup_printf(_("taken from module %s"), source);
    g_free(source);
  }

  // the mask overlay button's tooltip first, as this one is clicked the same
  gchar *text = part2
    ? g_strconcat(dt_iop_gui_blend_showmask_tooltip(), "\n\n", part1, "\n", part2, NULL)
    : g_strconcat(dt_iop_gui_blend_showmask_tooltip(), "\n\n", part1, NULL);

  gtk_tooltip_set_text(tooltip, text);
  g_free(part1);
  g_free(part2);
  g_free(text);
  return TRUE;
}

// packs an indicator into the module header, clear of the buttons that
// dt_iop_show_hide_header_buttons hides
static void _header_pack_indicator(dt_iop_module_t *module, GtkWidget *indicator)
{
  gtk_box_pack_end(GTK_BOX(module->header), indicator, FALSE, FALSE, 0);

  // in dynamic modes, we need to put the indicator after the drawing area
  GList *children = gtk_container_get_children(GTK_CONTAINER(module->header));
  GList *child;

  for(child = g_list_last(children);
      child && GTK_IS_BUTTON(child->data);
      child = g_list_previous(child));

  if(GTK_IS_DRAWING_AREA(child->data))
  {
    GValue position = G_VALUE_INIT;
    g_value_init (&position, G_TYPE_INT);
    gtk_container_child_get_property(GTK_CONTAINER(module->header),
                                     child->data ,"position", &position);
    gtk_box_reorder_child(GTK_BOX(module->header), indicator,
                          g_value_get_int(&position));
  }
  g_list_free(children);

  dt_iop_show_hide_header_buttons(module, NULL, FALSE, FALSE);
}

void dt_iop_add_remove_mask_indicator(dt_iop_module_t *module, gboolean add)
{
  const gboolean show = add && dt_conf_get_bool("darkroom/ui/show_mask_indicator");

  if(module->mask_indicator)
  {
    if(!show)
    {
      gtk_widget_destroy(module->mask_indicator);
      module->mask_indicator = NULL;
      dt_iop_show_hide_header_buttons(module, NULL, FALSE, FALSE);
    }
  }
  else if(show)
  {
    module->mask_indicator = dtgtk_togglebutton_new(dtgtk_cairo_paint_showmask, 0, NULL);
    // can only be clicked with a valid alpha channel
    const gboolean valid_alpha = module->blend_colorspace(module, NULL, NULL) != IOP_CS_RAW;
    gtk_widget_set_sensitive(module->mask_indicator, valid_alpha);
    g_signal_connect(G_OBJECT(module->mask_indicator), "toggled",
                     G_CALLBACK(_display_mask_indicator_callback), module);
    g_signal_connect(G_OBJECT(module->mask_indicator), "query-tooltip",
                     G_CALLBACK(_mask_indicator_tooltip), module);
      // live with the module off too: clicking it switches the module on
      // (dt_iop_gui_blend_mask_display)
    gtk_widget_set_has_tooltip(module->mask_indicator, valid_alpha);
    _header_pack_indicator(module, module->mask_indicator);
  }
}

static void _mask_lock_indicator_clicked(GtkButton *button, dt_iop_module_t *module)
{
  dt_iop_gui_blend_set_mask_lock(module, FALSE);
}

void dt_iop_add_remove_mask_lock_indicator(dt_iop_module_t *module, const gboolean add)
{
  if(module->mask_lock_indicator && !add)
  {
    gtk_widget_destroy(module->mask_lock_indicator);
    module->mask_lock_indicator = NULL;
    dt_iop_show_hide_header_buttons(module, NULL, FALSE, FALSE);
  }
  else if(!module->mask_lock_indicator && add)
  {
    // a plain button rather than a toggle: it only ever shows the locked
    // state, and only the panel's own lock button locks
    module->mask_lock_indicator =
      dtgtk_button_new_full(dtgtk_cairo_paint_mask_lock, 0, NULL,
                            &(dtgtk_button_config_t){
                              .tooltip = _("mask locked\nclick to unlock"),
                            });
    g_signal_connect(G_OBJECT(module->mask_lock_indicator), "clicked",
                     G_CALLBACK(_mask_lock_indicator_clicked), module);
    _header_pack_indicator(module, module->mask_lock_indicator);
  }
}

static void _iop_tooltip_reposition(GtkWidget *widget,
                                    GdkRectangle *allocation,
                                    gpointer user_data)
{
  GdkWindow *window = gtk_widget_get_window(gtk_widget_get_toplevel(widget));
  if(!window) return;

  gtk_widget_get_allocation(user_data, allocation);
  gtk_widget_translate_coordinates(user_data, gtk_widget_get_toplevel(user_data),
                                   0, 0, &allocation->x, &allocation->y);
  gdk_window_move_to_rect(window, allocation, GDK_GRAVITY_SOUTH, GDK_GRAVITY_NORTH,
                          GDK_ANCHOR_FLIP_Y | GDK_ANCHOR_SLIDE_X, 0, 0);
}

gboolean _iop_tooltip_callback(GtkWidget *widget,
                               const gint x,
                               const gint y,
                               const gboolean keyboard_mode,
                               GtkTooltip *tooltip,
                               gpointer user_data)
{
  dt_iop_module_t *module = (dt_iop_module_t *)user_data;

  const char **des = module->description(module);

  if(!des) return FALSE;

  GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, DT_PIXEL_APPLY_DPI(10));
  GtkWidget *grid = gtk_grid_new();
  gtk_grid_set_column_homogeneous(GTK_GRID(grid), FALSE);
  gtk_grid_set_column_spacing(GTK_GRID(grid), DT_PIXEL_APPLY_DPI(10));
  gtk_widget_set_hexpand(grid, FALSE);

  GtkWidget *label = gtk_label_new(des[0]?des[0]:"");
  gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
  // if there is no more description, do not add a separator
  if(des[1]) dt_gui_add_class(label, "dt_section_label");
  gtk_box_pack_start(GTK_BOX(vbox), label, FALSE, FALSE, 0);

  const char *icon_purpose = "⟳";
  const char *icon_input   = "⇥";
  const char *icon_process = "⟴";
  const char *icon_output  = "↦";

  const char *icons[4] = {icon_purpose, icon_input, icon_process, icon_output};
  const char *ilabs[4] = {_("purpose"), _("input"), _("process"), _("output")};

  for(int k=1; k<5; k++)
  {
    if(des[k])
    {
      label = gtk_label_new(icons[k-1]);
      gtk_widget_set_halign(label, GTK_ALIGN_START);
      gtk_grid_attach(GTK_GRID(grid), label, 0, k, 1, 1);

      label = gtk_label_new(ilabs[k-1]);
      gtk_widget_set_halign(label, GTK_ALIGN_START);
      gtk_grid_attach(GTK_GRID(grid), label, 1, k, 1, 1);

      label = gtk_label_new(":");
      gtk_widget_set_halign(label, GTK_ALIGN_START);
      gtk_grid_attach(GTK_GRID(grid), label, 2, k, 1, 1);

      label = gtk_label_new(des[k]);
      gtk_widget_set_halign(label, GTK_ALIGN_START);
      gtk_grid_attach(GTK_GRID(grid), label, 3, k, 1, 1);
    }
  }

  gtk_box_pack_start(GTK_BOX(vbox), grid, FALSE, FALSE, 0);

  g_signal_connect(G_OBJECT(vbox), "size-allocate",
                   G_CALLBACK(_iop_tooltip_reposition), module->header);

  return dt_shortcut_tooltip_callback(widget, x, y, keyboard_mode, tooltip, vbox);
}

GtkWidget *dt_iop_gui_header_button(dt_iop_module_t *module,
                                    DTGTKCairoPaintIconFunc paint,
                                    dt_action_element_t element,
                                    GtkWidget *header)
{
  GtkWidget *button;

  if(element == DT_ACTION_ELEMENT_ENABLE)
  {
    char tooltip[512];
    gchar *module_label = dt_history_item_get_name(module);
    snprintf(tooltip, sizeof(tooltip),
            module->enabled ? _("'%s' is switched on") : _("'%s' is switched off"),
            module_label);
    g_free(module_label);
    button = dtgtk_togglebutton_new_full(paint, 0, module,
        &(dtgtk_button_config_t){
          .tooltip = tooltip,
          .active = module->enabled,
          .toggled_cb = G_CALLBACK(_gui_off_callback),
          .toggled_data = module,
        });
    gtk_widget_set_sensitive(button, !module->hide_enable_button);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), module->enabled);
    // marks the module's on/off toggle, so that darktable.css can style it
    // (.dt_module_enable_btn) without relying on its place in the header
    dt_gui_add_class(button, "dt_module_enable_btn");
    gtk_box_pack_start(GTK_BOX(header), button, FALSE, FALSE, 0);
  }
  else
  {
    button = dtgtk_button_new(paint, 0, NULL);
    if(element == DT_ACTION_ELEMENT_RESET)
    {
      gtk_widget_set_tooltip_text
        (button, _("reset parameters\nctrl+click to reapply any automatic presets"));
    }
    else if(element == DT_ACTION_ELEMENT_PRESETS)
    {
      dt_gui_connect_scroll(button, GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES
                                     | GTK_EVENT_CONTROLLER_SCROLL_DISCRETE,
                            _presets_scrolled, module);
    }
    gtk_box_pack_end(GTK_BOX(header), button, FALSE, FALSE, 0);
  }
  dt_gui_connect_motion(button, NULL, _header_enter_notify_callback, NULL,
                        GINT_TO_POINTER(element));
  if(element == DT_ACTION_ELEMENT_PRESETS || element == DT_ACTION_ELEMENT_INSTANCE)
  {
    // open the menu on release so that the GtkButton finishes its own
    // press/release cycle before the menu grabs the pointer: a grab on press
    // would swallow the release and leave the button stuck in its pressed
    // state.  connect "released" directly, as dt_gui_connect_click() would
    // also bridge "cancel" to a synthetic release and open the menu twice
    GtkGestureSingle *const gesture = dt_gui_connect_click(button, NULL, NULL, module);
    g_signal_connect(gesture, "released",
                     G_CALLBACK(element == DT_ACTION_ELEMENT_PRESETS
                                ? _presets_popup_clicked
                                : _gui_multiinstance_clicked),
                     module);
  }
  else
  {
    dt_gui_connect_click(button,
                         element == DT_ACTION_ELEMENT_ENABLE
                           ? _gui_off_button_clicked
                           : _gui_reset_clicked,
                         NULL, module);
  }
  dt_action_define(&module->so->actions, NULL, NULL, button, NULL);
  gtk_widget_show(button);

  return button;
}

static gboolean _on_drag_motion(GtkWidget *widget,
                                GdkDragContext *dc,
                                const gint x,
                                const gint y,
                                const guint time,
                                dt_iop_module_t *dest)
{
  gdk_drag_status(dc, 0, time);
  dtgtk_expander_set_drag_hover(DTGTK_EXPANDER(widget), FALSE, TRUE, time);

  GtkWidget *src_header = gtk_drag_get_source_widget(dc);
  if(!src_header) return TRUE;
  GtkWidget *src_expander = gtk_widget_get_ancestor(src_header, DTGTK_TYPE_EXPANDER);
  // only a drag of a module header moves modules: anything else dragged from
  // inside a module, like a row of the masks list, also has its expander as
  // ancestor, and would be taken for the module itself
  if(!src_expander || src_header != dtgtk_expander_get_header_event_box(DTGTK_EXPANDER(src_expander)))
    return TRUE;

  dt_iop_module_t *src = NULL;
  for(GList *iop = darktable.develop->iop; iop; iop = iop->next)
    if(((dt_iop_module_t *)iop->data)->expander == src_expander)
      src = iop->data;
  if(!src || dest == src) return TRUE;

  const gboolean above = y < gtk_widget_get_allocated_height(dest->header);

  if(above ^ (dest->iop_order > src->iop_order))
  {
    GList *dest_list = g_list_find(darktable.develop->iop, dest);
    do
    {
      dest_list = above ? dest_list->next : dest_list->prev;
      dest = dest_list->data;
    } while(!dest->expander || !gtk_widget_get_visible(dest->expander));
  }

  if(dest == src) return TRUE;

  if(x != DND_DROP)
  {
    if(src->iop_order < dest->iop_order
       ? dt_ioppr_check_can_move_after_iop(darktable.develop->iop, src, dest)
       : dt_ioppr_check_can_move_before_iop(darktable.develop->iop, src, dest))
    {
      dtgtk_expander_set_drag_hover(DTGTK_EXPANDER(widget), TRUE, !above, time);
      gdk_drag_status(dc, GDK_ACTION_COPY, time);
    }
  }
  else
  {
    gtk_drag_finish(dc, TRUE, FALSE, time);

    if(!(src->iop_order < dest->iop_order
         ? dt_ioppr_move_iop_after(darktable.develop, src, dest)
         : dt_ioppr_move_iop_before(darktable.develop, src, dest)))
      return TRUE;

    // we move the headers
    int position = 0;
    GtkBox *panel = dt_ui_get_container(darktable.gui->ui, DT_UI_CONTAINER_PANEL_RIGHT_CENTER);
    gtk_container_child_get(GTK_CONTAINER(panel), dest->expander,
                            "position", &position, NULL);
    gtk_box_reorder_child(panel, src->expander, position);

    dt_dev_add_history_item(src->dev, src, TRUE);

    dt_ioppr_check_iop_order(src->dev, 0, "_on_drag_drop end");

    // rebuild the accelerators
    dt_iop_connect_accels_multi(src->so);

    dt_dev_pixelpipe_rebuild(src->dev);

    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MODULE_MOVED);
  }

  return TRUE;
}

static gboolean _on_drag_drop(GtkWidget *widget,
                              GdkDragContext *dc,
                              const gint x,
                              const gint y,
                              const guint time,
                              dt_iop_module_t *module)
{
  return _on_drag_motion(widget, dc, DND_DROP, y, time, module);
}

void dt_iop_gui_set_expander(dt_iop_module_t *module)
{
  /* Build and synchronise the module UI under a GUI-update guard. Widget
   * construction can emit state-change signals after callbacks are connected;
   * none of those signals represent user actions. */
  DT_ENTER_GUI_UPDATE();

  GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_name(GTK_WIDGET(header), "module-header");

  GtkWidget *iopw = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *expander = dtgtk_expander_new(header, iopw);
  gtk_widget_set_name(expander, "iop-expander");

  /* per-module CSS class to enable styling of individual processing modules */
  char css_class[160] = { 0 };
  snprintf(css_class, sizeof(css_class), "dt_iop_%s", module->op);
  dt_gui_add_class(expander, css_class);

  GtkWidget *header_evb = dtgtk_expander_get_header_event_box(DTGTK_EXPANDER(expander));
  GtkWidget *body_evb = dtgtk_expander_get_body_event_box(DTGTK_EXPANDER(expander));
  GtkWidget *pluginui_frame = dtgtk_expander_get_frame(DTGTK_EXPANDER(expander));

  dt_gui_add_class(pluginui_frame, "dt_plugin_ui");

  static const GtkTargetEntry target_list[] = { { "iop", GTK_TARGET_SAME_APP, DND_TARGET_IOP } };

  gtk_drag_source_set(header_evb, GDK_BUTTON1_MASK, target_list, 1, GDK_ACTION_COPY);
  gtk_drag_dest_set(expander, GTK_DEST_DEFAULT_DROP | GTK_DEST_DEFAULT_HIGHLIGHT, target_list, 1, GDK_ACTION_COPY);
  g_signal_connect(expander, "drag-motion", G_CALLBACK(_on_drag_motion), module);
  g_signal_connect(expander, "drag-drop", G_CALLBACK(_on_drag_drop), module);

  module->header = header;

  /* setup the header box */
  // connect the header's released handler directly: dt_gui_connect_click()
  // would also bridge "cancel" to a synthetic release, which -- after the
  // presets menu (opened by the real release) grabs the pointer and cancels
  // the gesture -- would open the menu a second time
  GtkGestureSingle *const header_gesture = dt_gui_connect_click(header_evb, NULL, NULL, module);
  g_signal_connect(header_gesture, "released",
                   G_CALLBACK(_iop_plugin_header_released), module);
  dt_gui_connect_motion(header_evb, NULL,
                        _header_motion_notify_show_callback,
                        _header_motion_notify_hide_callback, module);
  dt_gui_connect_motion(header_evb, NULL,
                        _header_rename_cursor_enter,
                        _header_rename_cursor_leave, module);

  /* connect mouse button callbacks for focus and presets */
  dt_gui_connect_click(body_evb, _iop_plugin_body_pressed, NULL, module);
  dt_gui_connect_motion(body_evb, NULL,
                        _header_motion_notify_show_callback,
                        _header_motion_notify_hide_callback, module);

  /*
   * initialize the header widgets
   */
  /* init empty place for icon, this is then set in CSS if needed */
  char w_name[256] = { 0 };
  snprintf(w_name, sizeof(w_name), "iop-panel-icon-%s", module->op);
  GtkWidget *icon = gtk_label_new("");
  gtk_widget_set_name(icon, w_name);
  dt_gui_add_class(icon, "dt_icon");
  gtk_widget_set_valign(icon, GTK_ALIGN_CENTER);

  /* add module label & instance name */
  GtkWidget *lab = gtk_event_box_new();
  module->label = gtk_label_new(module->name());
  gtk_widget_set_name(module->label, "iop-panel-label");
  gtk_label_set_ellipsize(GTK_LABEL(module->label), PANGO_ELLIPSIZE_END);
  gtk_widget_set_valign(module->label, GTK_ALIGN_BASELINE);
  g_object_set(G_OBJECT(module->label), "xalign", 0.0, (gchar *)0);

  gtk_container_add(GTK_CONTAINER(lab), module->label);
  gtk_widget_set_valign(lab, GTK_ALIGN_BASELINE);
  gtk_widget_set_halign(lab, GTK_ALIGN_START);

  module->instance_name = gtk_label_new("");
  gtk_widget_set_name(module->instance_name, "iop-module-name");
  gtk_label_set_ellipsize(GTK_LABEL(module->instance_name), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_set_valign(module->instance_name, GTK_ALIGN_BASELINE);
  g_object_set(G_OBJECT(module->instance_name), "xalign", 0.0, (gchar *)0);

  if((module->flags() & IOP_FLAGS_DEPRECATED) && module->deprecated_msg())
    gtk_widget_set_tooltip_text(lab, module->deprecated_msg());
  else
  {
    g_signal_connect(lab, "query-tooltip", G_CALLBACK(_iop_tooltip_callback), module);
    g_signal_connect(header, "query-tooltip", G_CALLBACK(_iop_tooltip_callback), module);
    gtk_widget_set_has_tooltip(header, TRUE);
  }

  dt_action_define(&module->so->actions, NULL, NULL, lab, NULL);
  dt_gui_connect_motion(lab, NULL, _header_enter_notify_callback, NULL,
                        GINT_TO_POINTER(DT_ACTION_ELEMENT_SHOW));

  /* add right side header buttons */
  module->presets_button = dt_iop_gui_header_button(module,
                                                    dtgtk_cairo_paint_presets,
                                                    DT_ACTION_ELEMENT_PRESETS,
                                                    header);
  module->reset_button = dt_iop_gui_header_button(module,
                                                  dtgtk_cairo_paint_reset,
                                                  DT_ACTION_ELEMENT_RESET,
                                                  header);
  module->multimenu_button = dt_iop_gui_header_button(module,
                                                      dtgtk_cairo_paint_multiinstance,
                                                      DT_ACTION_ELEMENT_INSTANCE,
                                                      header);
  if(!(module->flags() & IOP_FLAGS_ONE_INSTANCE))
    gtk_widget_set_tooltip_text
      (module->multimenu_button,
       _("multiple instance actions\nright-click creates new instance"));

  // popover menu for the multimenu_button
  GSimpleActionGroup *instance_action_group = g_simple_action_group_new();
  g_action_map_add_action_entries(G_ACTION_MAP(instance_action_group),
                                  _instance_action_entries,
                                  G_N_ELEMENTS(_instance_action_entries),
                                  module);
  gtk_widget_insert_action_group(module->multimenu_button,
                                 "instances",
                                 G_ACTION_GROUP(instance_action_group));
  g_object_unref(instance_action_group);

  if(!(module->flags() & IOP_FLAGS_ONE_INSTANCE))
    gtk_widget_set_tooltip_text(module->presets_button,
                                _("presets\nright-click to apply on new instance"));

  /* add enabled button */
  module->off = dt_iop_gui_header_button(module,
                                         dtgtk_cairo_paint_switch,
                                         DT_ACTION_ELEMENT_ENABLE,
                                         header);
  dt_gui_add_class(module->off, "dt_transparent_background");
  dt_iop_gui_set_enable_button_icon(module->off, module);

  gtk_box_pack_start(GTK_BOX(header), icon, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(header), lab, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(header), module->instance_name, FALSE, FALSE, 0);

  dt_gui_add_help_link(lab, module->op);
  dt_gui_add_help_link(expander, module->op);
  dt_gui_add_help_link(header, "module_header");

  // show deprecated message if any
  if(module->deprecated_msg())
  {
    GtkWidget *lb = gtk_label_new(module->deprecated_msg());
    gtk_label_set_line_wrap(GTK_LABEL(lb), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(lb), 0); // don't propagate natural width
    gtk_label_set_xalign(GTK_LABEL(lb), 0.0);
    dt_gui_add_class(lb, "dt_warning");
    gtk_box_pack_start(GTK_BOX(iopw), lb, TRUE, TRUE, 0);
    gtk_widget_show(lb);
  }

  /* add the blending ui if supported */
  gtk_box_pack_start(GTK_BOX(iopw), module->widget, TRUE, TRUE, 0);
  dt_guides_init_module_widget(iopw, module);
  dt_iop_gui_init_blending(iopw, module);
  dt_gui_add_class(module->widget, "dt_plugin_ui_main");
  dt_gui_add_help_link(module->widget, module->op);
  gtk_widget_hide(iopw);

  module->expander = expander;

  /* update header */
  dt_iop_gui_update_header(module);

  gtk_widget_set_hexpand(module->widget, FALSE);
  gtk_widget_set_vexpand(module->widget, FALSE);

  gtk_widget_show_all(expander);
  dt_ui_container_add_widget(darktable.gui->ui,
                             DT_UI_CONTAINER_PANEL_RIGHT_CENTER, expander);
  dt_iop_show_hide_header_buttons(module, NULL, FALSE, FALSE);

  DT_LEAVE_GUI_UPDATE();
}

GtkWidget *dt_iop_gui_get_widget(dt_iop_module_t *module)
{
  return dtgtk_expander_get_body(DTGTK_EXPANDER(module->expander));
}

GtkWidget *dt_iop_gui_get_pluginui(dt_iop_module_t *module)
{
  // return gtkframe (pluginui_frame)
  return dtgtk_expander_get_frame(DTGTK_EXPANDER(module->expander));
}

void dt_iop_nap(int32_t usec)
{
  if(usec <= 0) return;

  // relinquish processor
  sched_yield();

  // additionally wait the given amount of time
  g_usleep(usec);
}

dt_iop_module_t *dt_iop_get_colorout_module(void)
{
  return dt_iop_get_module_from_list(darktable.develop->iop, "colorout");
}

dt_iop_module_t *dt_iop_get_module_from_list(GList *iop_list, const char *op)
{
  dt_iop_module_t *result = NULL;

  for(GList *modules = iop_list; modules; modules = g_list_next(modules))
  {
    dt_iop_module_t *mod = modules->data;
    if(dt_iop_module_is(mod, op))
    {
      result = mod;
      break;
    }
  }

  return result;
}

dt_iop_module_t *dt_iop_get_module(const char *op)
{
  return dt_iop_get_module_from_list(darktable.develop->iop, op);
}

dt_iop_module_so_t *dt_iop_get_module_so(const char *op)
{
  dt_iop_module_so_t *result = NULL;

  for(GList *modules = darktable.iop; modules; modules = g_list_next(modules))
  {
    dt_iop_module_so_t *mod_so = modules->data;
    if(dt_iop_module_so_is(mod_so, op))
    {
      result = mod_so;
      break;
    }
  }

  return result;
}

int dt_iop_get_module_flags(const char *op)
{
  GList *modules = darktable.iop;
  while(modules)
  {
    dt_iop_module_so_t *module_so = modules->data;
    if(dt_iop_module_so_is(module_so, op))
      return module_so->flags();
    modules = g_list_next(modules);
  }
  return 0;
}

static void _show_module_callback(dt_iop_module_t *module)
{
  // Showing the module, if it isn't already visible
  if(module->so->state == IOP_STATE_HIDDEN)
  {
    dt_iop_gui_set_state(module, IOP_STATE_ACTIVE);
  }

  const uint32_t current_group = dt_dev_modulegroups_get(module->dev);

  if(!dt_iop_shown_in_group(module, current_group))
  {
    dt_dev_modulegroups_switch(darktable.develop, module);
  }
  else
  {
    dt_dev_modulegroups_set(darktable.develop, current_group);
  }

  dt_iop_gui_set_expanded(module, !module->expanded,
                          dt_conf_get_bool("darkroom/ui/single_module"));
  if(module->expanded)
  {
    dt_iop_request_focus(module);
  }

  dt_iop_connect_accels_multi(module->so);
}

static void _request_module_focus_callback(dt_iop_module_t * module)
{
  dt_iop_request_focus(dt_dev_gui_module() == module ? NULL : module);
}

static void _enable_module_callback(dt_iop_module_t *module)
{
  //cannot toggle module if there's no enable button
  if(module->hide_enable_button) return;

  const gboolean active = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(module->off));
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(module->off), !active);
}

const gchar *dt_iop_get_localized_name(const gchar *op)
{
  // Prepare mapping op -> localized name
  static GHashTable *module_names = NULL;
  if(module_names == NULL)
  {
    module_names = g_hash_table_new(g_str_hash, g_str_equal);
    for(GList *iop = darktable.iop; iop; iop = g_list_next(iop))
    {
      dt_iop_module_so_t *module = iop->data;
      g_hash_table_insert(module_names, module->op, g_strdup(module->name()));
    }
  }
  if(op != NULL)
  {
    return (gchar *)g_hash_table_lookup(module_names, op);
  }
  else {
    return _("ERROR");
  }
}

const gchar *dt_iop_get_localized_aliases(const gchar *op)
{
  // Prepare mapping op -> localized name
  static GHashTable *module_aliases = NULL;
  if(module_aliases == NULL)
  {
    module_aliases = g_hash_table_new(g_str_hash, g_str_equal);
    for(GList *iop = darktable.iop; iop; iop = g_list_next(iop))
    {
      dt_iop_module_so_t *module = iop->data;
      g_hash_table_insert(module_aliases, module->op, g_strdup(module->aliases()));
    }
  }
  if(op != NULL)
  {
    return (gchar *)g_hash_table_lookup(module_aliases, op);
  }
  else {
    return _("ERROR");
  }
}

void dt_iop_so_gui_set_state(dt_iop_module_so_t *module, dt_iop_module_state_t state)
{
  module->state = state;

  char option[1024];
  GList *mods = NULL;
  if(state == IOP_STATE_HIDDEN)
  {
    for(mods = darktable.develop->iop; mods; mods = g_list_next(mods))
    {
      dt_iop_module_t *mod = mods->data;
      if(mod->so == module && mod->expander) gtk_widget_hide(GTK_WIDGET(mod->expander));
    }

    snprintf(option, sizeof(option), "plugins/darkroom/%s/visible", module->op);
    dt_conf_set_bool(option, FALSE);
    snprintf(option, sizeof(option), "plugins/darkroom/%s/favorite", module->op);
    dt_conf_set_bool(option, FALSE);
  }
  else if(state == IOP_STATE_ACTIVE)
  {
    if(!DT_IN_GUI_UPDATE())
    {
      int once = 0;

      for(mods = darktable.develop->iop; mods; mods = g_list_next(mods))
      {
        dt_iop_module_t *mod = mods->data;
        if(mod->so == module && mod->expander)
        {
          gtk_widget_show(GTK_WIDGET(mod->expander));
          if(!once)
          {
            dt_dev_modulegroups_switch(darktable.develop, mod);
            once = 1;
          }
        }
      }
    }

    /* module is shown lets set conf values */
    snprintf(option, sizeof(option), "plugins/darkroom/%s/visible", module->op);
    dt_conf_set_bool(option, TRUE);
    snprintf(option, sizeof(option), "plugins/darkroom/%s/favorite", module->op);
    dt_conf_set_bool(option, FALSE);
  }
  else if(state == IOP_STATE_FAVORITE)
  {
    for(mods = darktable.develop->iop; mods; mods = g_list_next(mods))
    {
      dt_iop_module_t *mod = mods->data;
      if(mod->so == module && mod->expander) gtk_widget_show(GTK_WIDGET(mod->expander));
    }

    /* module is shown and favorite lets set conf values */
    snprintf(option, sizeof(option), "plugins/darkroom/%s/visible", module->op);
    dt_conf_set_bool(option, TRUE);
    snprintf(option, sizeof(option), "plugins/darkroom/%s/favorite", module->op);
    dt_conf_set_bool(option, TRUE);
  }
}

void dt_iop_gui_set_state(dt_iop_module_t *module, dt_iop_module_state_t state)
{
  dt_iop_so_gui_set_state(module->so, state);
}

void dt_iop_update_multi_priority(dt_iop_module_t *module, const int new_priority)
{
  GHashTableIter iter;
  gpointer key, value;

  dt_iop_raster_users_lock(module);
  g_hash_table_iter_init(&iter, module->raster_mask.source.users);
  while(g_hash_table_iter_next(&iter, &key, &value))
  {
    dt_iop_module_t *sink_module = (dt_iop_module_t *)key;

    sink_module->blend_params->raster_mask_instance = new_priority;

    // also fix history entries
    for(GList *hiter = module->dev->history; hiter; hiter = g_list_next(hiter))
    {
      dt_dev_history_item_t *hist = hiter->data;
      if(hist->module == sink_module)
        hist->blend_params->raster_mask_instance = new_priority;
    }
  }
  dt_iop_raster_users_unlock(module);

  module->multi_priority = new_priority;
}

void dt_iop_update_multi_name(dt_iop_module_t *module,
                              const char *name,
                              const gboolean hand_edited,
                              const gboolean enable,
                              const gboolean force)
{
  const gboolean auto_module = dt_conf_get_bool("darkroom/ui/auto_module_name_update");

  char *l_name = g_strstrip(g_strdup(name));

  if(force
     || (auto_module
         && !module->multi_name_hand_edited))
  {
    g_strlcpy(module->multi_name, l_name, sizeof(module->multi_name));
    module->multi_name_hand_edited = hand_edited;
    dt_iop_gui_update_header(module);
    dt_iop_gui_blend_module_renamed(module);
    dt_dev_add_history_item(module->dev, module, enable);
  }

  g_free(l_name);
}

gboolean dt_iop_is_raster_mask_used(const dt_iop_module_t *module, const dt_mask_id_t id)
{
  GHashTableIter iter;
  gpointer key, value;

  gboolean used = FALSE;
  dt_iop_raster_users_lock(module);
  g_hash_table_iter_init(&iter, module->raster_mask.source.users);
  while(!used && g_hash_table_iter_next(&iter, &key, &value))
    used = GPOINTER_TO_INT(value) == id;
  dt_iop_raster_users_unlock(module);
  return used;
}

// does an enabled module downstream of `piece` in its own pipe hold a raster
// element reading mask `id` from piece's module? Judged from the pipe's nodes
// and its forms snapshot, which dt_dev_pixelpipe_process() refreshed before
// this run
static gboolean _pipe_has_raster_form_consumer(const dt_dev_pixelpipe_iop_t *piece,
                                               const dt_mask_id_t id)
{
  const GList *self = g_list_find(piece->pipe->nodes, piece);
  for(const GList *n = self ? g_list_next(self) : NULL; n; n = g_list_next(n))
  {
    const dt_dev_pixelpipe_iop_t *sink = n->data;
    const dt_develop_blend_params_t *bp = sink->blendop_data;
    if(!sink->enabled || !bp || !(bp->mask_mode & DEVELOP_MASK_FLEXI)) continue;
    const dt_masks_form_t *grp =
      dt_masks_get_from_id_ext(piece->pipe->forms, dt_develop_blend_mask_group_id(sink->module, bp));
    if(dt_masks_group_find_raster_of(piece->pipe->forms, grp, piece->module, id, FALSE))
      return TRUE;
  }
  return FALSE;
}

/** checks if we should store the mask for export or use in subsequent modules.
    The pipe->store_all_raster_masks is true if export has mask exporting so we
    want the mask data.
    This might be modifed if we don't want to include raster masks that are not
    consumed by other modules.
*/
gboolean dt_iop_is_raster_mask_stored(const dt_dev_pixelpipe_iop_t *piece, const dt_mask_id_t id)
{
  if(piece->pipe->store_all_raster_masks)
    return TRUE;

  if(dt_iop_is_raster_mask_used(piece->module, id)) return TRUE;
  // the users table is shared by every pipe, and another pipe's synch_all
  // takes a raster element's module out of it while it replays history from
  // the defaults (_reconcile_raster_form_users): a source processing then
  // would drop the mask its consumer is about to read
  return _pipe_has_raster_form_consumer(piece, id);
}

void dt_iop_piece_set_raster(dt_dev_pixelpipe_iop_t *piece,
                             float *mask,
                             const dt_iop_roi_t *const roi_in,
                             const dt_iop_roi_t *const roi_out)
{
  // Note: technically we don't need the roi_in here at all; provided as we later want more work to be done here
  // possibly changing a rastermask to something else
  const gboolean new = g_hash_table_replace(piece->raster_masks, GINT_TO_POINTER(BLEND_RASTER_ID), mask);

  // If we place a raster mask we must invalidate the following cachelines
  if(!new)
    dt_dev_pixelpipe_cache_invalidate_later(piece->pipe, piece->module->iop_order, "set raster: ");

  dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_MASKS,
    "write raster mask", piece->pipe, piece->module, DT_DEVICE_NONE, roi_in, roi_out, "%s (%ix%i)",
    new ? "new" : "replaced",
  roi_out->width, roi_out->height);
}

void dt_iop_piece_clear_raster(dt_dev_pixelpipe_iop_t *piece, float *mask)
{
  if(g_hash_table_remove(piece->raster_masks, GINT_TO_POINTER(BLEND_RASTER_ID)))
  {
    dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_MASKS,
        "delete raster mask", piece->pipe, piece->module, piece->pipe->devid, NULL, NULL);
    dt_dev_pixelpipe_cache_invalidate_later(piece->pipe, piece->module->iop_order, "clear raster: ");
  }
  dt_free_align(mask);
}


dt_iop_module_t *dt_iop_get_module_by_op_priority(GList *modules,
                                                  const char *operation,
                                                  const int multi_priority)
{
  dt_iop_module_t *mod_ret = NULL;

  for(GList *m = modules; m; m = g_list_next(m))
  {
    dt_iop_module_t *mod = m->data;

    if(dt_iop_module_is(mod, operation)
       && (mod->multi_priority == multi_priority || multi_priority == -1))
    {
      mod_ret = mod;
      break;
    }
  }
  return mod_ret;
}

typedef enum instance_filter_mode_t
{
  FILTER_NEUTRAL,
  FILTER_PREFER,
  FILTER_REQUIRE,
} instance_filter_mode_t;

dt_iop_module_t *_find_preferred_instance(const dt_iop_module_so_t *module,
                                          const gboolean prefer_expanded,
                                          const instance_filter_mode_t enabled_mode,
                                          const gboolean prefer_unmasked,
                                          const gboolean prefer_first)
{
  dt_iop_module_t *best_mod = NULL;
  int best_score = -1;

  for(GList *iop_mods = g_list_last(darktable.develop->iop);
      iop_mods;
      iop_mods = g_list_previous(iop_mods))
  {
    dt_iop_module_t *mod = iop_mods->data;

    if(mod->so == module && mod->iop_order != INT_MAX)
    {
      if (enabled_mode == FILTER_REQUIRE && !mod->enabled) continue;

      const gboolean prefer_enabled = enabled_mode == FILTER_PREFER;

      const gboolean no_mask = mod->blend_params->mask_mode == DEVELOP_MASK_DISABLED
                            || mod->blend_params->mask_mode == DEVELOP_MASK_ENABLED;
      const int score = (mod->expanded && prefer_expanded ? 8 : 0)
                      + (mod->enabled  && prefer_enabled  ? 4 : 0)
                      + (no_mask       && prefer_unmasked ? 2 : 0);

      if(score + (prefer_first ? 1 : 0) > best_score)
      {
        best_score = score;
        best_mod = mod;
      }
    }
  }

  return best_mod;
}

dt_iop_module_t *dt_iop_get_module_preferred_instance(const dt_iop_module_so_t *module)
{
  /*
   decide which module instance keyboard shortcuts will be applied to
   based on user preferences, as follows

    - Use the focused module, if it is an instance of this module type
      and the appropriate preference is checked. Otherwise

    - prefer expanded instances (when selected and instances of the
      module are expanded on the RHS of the screen, collapsed
      instances will be ignored)

    - prefer enabled instances (when selected, after applying the
      above rule, if instances of the module are active, inactive
      instances will be ignored)

    - prefer unmasked instances (when selected, after applying the
      above rules, if instances of the module are unmasked, masked
      instances will be ignored)

    - selection order (after applying the above rules, apply the
      shortcut to the first or last instance remaining)
  */

  // if any instance has focus, use that one
  dt_iop_module_t *gui_module = dt_dev_gui_module();
  if(DT_ACTION(module) == &darktable.control->actions_focus
     || (gui_module && gui_module->so == module
         && dt_conf_get_bool("accel/prefer_focused")))
    return gui_module;
  else
    return _find_preferred_instance(module,
                                    dt_conf_get_bool("accel/prefer_expanded"),
                                    dt_conf_get_bool("accel/prefer_enabled") ? FILTER_PREFER : FILTER_NEUTRAL,
                                    dt_conf_get_bool("accel/prefer_unmasked"),
                                    dt_conf_is_equal("accel/select_order", "first instance"));
}

dt_iop_module_t *dt_iop_get_module_enabled_preferring_unmasked_first_instance(const dt_iop_module_so_t *module)
{
  return _find_preferred_instance(module,
                                    FALSE,
                                    FILTER_REQUIRE,
                                    TRUE,
                                    TRUE);
}

/** adds keyboard accels to the first module in the pipe to handle
 * where there are multiple instances */
void dt_iop_connect_accels_multi(dt_iop_module_so_t *module)
{
  if(!darktable.develop->gui_attached) return;

  dt_iop_module_t *accel_mod_new = dt_iop_get_module_preferred_instance(module);

  // switch accelerators to new module
  if(accel_mod_new)
    dt_accel_connect_instance_iop(accel_mod_new);

  if(!strcmp(module->op, "exposure"))
    darktable.develop->proxy.exposure.module =
      _find_preferred_instance(module, FALSE, FILTER_PREFER, TRUE, TRUE);
}

void dt_iop_connect_accels_all(void)
{
  for(const GList *iop_mods = g_list_last(darktable.develop->iop);
      iop_mods;
      iop_mods = g_list_previous(iop_mods))
  {
    dt_iop_module_t *mod = iop_mods->data;
    dt_iop_connect_accels_multi(mod->so);
  }
}

dt_iop_module_t *dt_iop_get_module_by_instance_name(GList *modules,
                                                    const char *operation,
                                                    const char *multi_name)
{
  dt_iop_module_t *mod_ret = NULL;

  for(GList *m = modules; m; m = g_list_next(m))
  {
    dt_iop_module_t *mod = m->data;

    if((dt_iop_module_is(mod, operation))
       && ((multi_name == NULL) || (strcmp(mod->multi_name, multi_name) == 0)))
    {
      mod_ret = mod;
      break;
    }
  }
  return mod_ret;
}

/** count instances of a module **/
int dt_iop_count_instances(dt_iop_module_so_t *module)
{
  int inst_count = 0;

  for(const GList *iop_mods = g_list_last(darktable.develop->iop);
      iop_mods;
      iop_mods = g_list_previous(iop_mods))
  {
    dt_iop_module_t *mod = iop_mods->data;
    if(mod->so == module && mod->iop_order != INT_MAX)
    {
      inst_count++;
    }
  }
  return inst_count;
}

gboolean dt_iop_is_first_instance(GList *modules, const dt_iop_module_t *module)
{
  gboolean is_first = TRUE;
  GList *iop = modules;
  while(iop)
  {
    dt_iop_module_t *m = iop->data;
    if(dt_iop_module_is(m, module->op))
    {
      is_first = (m == module);
      break;
    }
    iop = g_list_next(iop);
  }

  return is_first;
}

const char *dt_iop_get_instance_name(const dt_iop_module_t *module)
{
  return (module->multi_priority > 0 || module->multi_name_hand_edited)
    ? module->multi_name
    : "";
}
const char *dt_iop_get_instance_id(const dt_iop_module_t *module)
{
  const char *ids[] = { "", ".1", ".2", ".3", ".4", ".5", ".6", ".x" };
  return ids[MIN(module->multi_priority, 7)];
}

void dt_iop_refresh_center(const dt_iop_module_t *module)
{
  DT_GUARD_GUI_UPDATE();
  dt_develop_t *dev = module->dev;
  if(dev && dev->gui_attached)
  {
    dt_dev_pixelpipe_cache_invalidate_later(dev->full.pipe, module->iop_order, "refresh: ");
    //ensure that commit_params gets called to pick up any GUI changes
    dev->full.pipe->changed |= DT_DEV_PIPE_SYNCH;
    dt_dev_invalidate(dev);
    dt_control_queue_redraw_center();
  }
}

void dt_iop_refresh_preview(const dt_iop_module_t *module)
{
  DT_GUARD_GUI_UPDATE();
  dt_develop_t *dev = module->dev;
  if(dev && dev->gui_attached)
  {
    dt_dev_pixelpipe_cache_invalidate_later(dev->preview_pipe, module->iop_order, "refresh: ");
    //ensure that commit_params gets called to pick up any GUI changes
    dev->full.pipe->changed |= DT_DEV_PIPE_SYNCH;
    dt_dev_invalidate_all(dev);
    dt_control_queue_redraw();
  }
}

void dt_iop_refresh_preview2(const dt_iop_module_t *module)
{
  DT_GUARD_GUI_UPDATE();
  dt_develop_t *dev = module->dev;
  if(dev && dev->gui_attached)
  {
    dt_dev_pixelpipe_cache_invalidate_later(dev->preview2.pipe, module->iop_order, "refresh: ");
    //ensure that commit_params gets called to pick up any GUI changes
    dev->full.pipe->changed |= DT_DEV_PIPE_SYNCH;
    dt_dev_invalidate_all(dev);
    dt_control_queue_redraw();
  }
}

void dt_iop_refresh_all(const dt_iop_module_t *module)
{
  dt_iop_refresh_preview(module);
  dt_iop_refresh_center(module);
  dt_iop_refresh_preview2(module);
}

const char **dt_iop_set_description(dt_iop_module_t *module,
                                    const char *main_text,
                                    const char *purpose,
                                    const char *input,
                                    const char *process,
                                    const char *output)
{
  static const char *str_out[5] = {NULL, NULL, NULL, NULL, NULL};

  str_out[0] = main_text;
  str_out[1] = purpose;
  str_out[2] = input;
  str_out[3] = process;
  str_out[4] = output;

  return (const char **)str_out;
}

const char *dt_iop_colorspace_to_name(const dt_iop_colorspace_type_t type)
{
  switch(type)
  {
    case IOP_CS_NONE:
      return "IOP_CS_NONE";
    case IOP_CS_RAW:
      return "IOP_CS_RAW";
    case IOP_CS_LAB:
      return "IOP_CS_LAB";
    case IOP_CS_RGB:
      return "IOP_CS_RGB";
    case IOP_CS_LCH:
      return "IOP_CS_LCH";
    case IOP_CS_HSL:
      return "IOP_CS_HSL";
    case IOP_CS_JZCZHZ:
      return "IOP_CS_JZCZHZ";
  }
  return "invalid IOP_CS";
}

gboolean dt_iop_have_required_input_format(const int req_ch,
                                           dt_iop_module_t *const module,
                                           const int ch,
                                           const void *const restrict ivoid,
                                           void *const restrict ovoid,
                                           const dt_iop_roi_t *const roi_in,
                                           const dt_iop_roi_t *const roi_out)
{
  if(ch == req_ch)
  {
    // don't fiddle with module's trouble information here
    return TRUE;
  }
  else
  {
    /* copy the input buffer to the output, take care about available channels
       as we don't know the size of available in/out buffers as the roi has no information
       about channels.
    */
    dt_iop_copy_image_roi(ovoid, ivoid, MIN(ch, req_ch) , roi_in, roi_out);
    // and set the module's trouble message
    if(module)
    {
      dt_iop_set_module_trouble_message(module,
        _("unsupported input"),
        _("you have placed this module at\n"
           "a position in the pipeline where\n"
           "the data format does not match\n"
           "its requirements."),
        "unsupported data format");
    }
    else
    {
      dt_print_pipe(DT_DEBUG_ALWAYS,
        "unsupported data format", NULL, NULL, DT_DEVICE_NONE, roi_in, roi_out, "no module given");
    }
    return FALSE;
  }
}

gboolean dt_iop_canvas_not_sensitive(const dt_develop_t *dev)
{
  return dt_iop_color_picker_is_visible(dev);
}

void dt_iop_gui_changed(dt_action_t *action, GtkWidget *widget, gpointer data)
{
  if(!action || action->type != DT_ACTION_TYPE_IOP_INSTANCE) return;
  dt_iop_module_t *module = (dt_iop_module_t *)action;

  if(module->gui_changed) module->gui_changed(module, widget, data);

  dt_iop_color_picker_reset(module, TRUE);

  dt_dev_add_history_item_target(darktable.develop, module, TRUE, widget);
}

gboolean dt_iop_module_is_skipped(const dt_develop_t *dev,
                                  const dt_iop_module_t *module)
{
  return dev->gui_module
      && dev->gui_module != module
      && (dev->gui_module->operation_tags_filter() & module->operation_tags())
      && (dev->gui_module->iop_order < module->iop_order);
}

gboolean dt_iop_module_modifies_roi_out(const dt_iop_module_t *module)
{
  return _iop_modify_roi_out != module->modify_roi_out;
}

gboolean dt_iop_module_modifies_roi_in(const dt_iop_module_t *module)
{
  return _iop_modify_roi_in != module->modify_roi_in;
}

enum
{
  // Multi-instance
//DT_ACTION_EFFECT_SHOW,
//DT_ACTION_EFFECT_UP,
//DT_ACTION_EFFECT_DOWN,
  DT_ACTION_EFFECT_NEW = 3,
//DT_ACTION_EFFECT_DELETE = 4,
  DT_ACTION_EFFECT_RENAME = 5,
  DT_ACTION_EFFECT_DUPLICATE = 6,
};

static float _action_process(gpointer target,
                             const dt_action_element_t element,
                             const dt_action_effect_t effect,
                             float move_size)
{
  dt_iop_module_t *module = target;

  if(DT_PERFORM_ACTION(move_size))
  {
    switch(element)
    {
    case DT_ACTION_ELEMENT_FOCUS:
      if(DT_ACTION_TOGGLE_NEEDED(effect, move_size,
           dt_dev_gui_module() == module))
        _request_module_focus_callback(module);
      break;
    case DT_ACTION_ELEMENT_ENABLE:
      if(DT_ACTION_TOGGLE_NEEDED(effect, move_size,
           module->off && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(module->off))))
        _enable_module_callback(module);
      break;
    case DT_ACTION_ELEMENT_SHOW:
      if(DT_ACTION_TOGGLE_NEEDED(effect, move_size,
            module->expanded))
        _show_module_callback(module);
      break;
    case DT_ACTION_ELEMENT_INSTANCE:;
      dt_iop_gui_multi_show_t multi_show;
      _get_multi_show(module, &multi_show);

      if     (effect == DT_ACTION_EFFECT_NEW       && multi_show.new  )
        _gui_copy_callback     (NULL, NULL, module);
      else if(effect == DT_ACTION_EFFECT_DUPLICATE && multi_show.new  )
        _gui_duplicate_callback(NULL, NULL, module);
      else if(effect == DT_ACTION_EFFECT_UP        && multi_show.up   )
        _gui_moveup_callback   (NULL, NULL, module);
      else if(effect == DT_ACTION_EFFECT_DOWN      && multi_show.down )
        _gui_movedown_callback (NULL, NULL, module);
      else if(effect == DT_ACTION_EFFECT_DELETE    && multi_show.close)
        _gui_delete_callback   (NULL, NULL, module);
      else if(effect == DT_ACTION_EFFECT_RENAME                               )
        _gui_rename_callback   (NULL, NULL, module);
      else _gui_multiinstance_callback(NULL, module);
      break;
    case DT_ACTION_ELEMENT_RESET:
      {
        GdkEventButton event = { .state = (effect == DT_ACTION_EFFECT_ACTIVATE_CTRL
                                           ? GDK_CONTROL_MASK
                                           : 0) };
        _gui_reset_callback(NULL, &event, module);
      }
      break;
    case DT_ACTION_ELEMENT_PRESETS:
      switch(effect)
      {
      case DT_ACTION_EFFECT_ACTIVATE:
        if(module->presets_button)
          _presets_popup_callback(module->presets_button, NULL, module);
        break;
      case DT_ACTION_EFFECT_NEXT:
        move_size *= -1;
      case DT_ACTION_EFFECT_PREVIOUS:
        dt_gui_presets_apply_adjacent_preset(module, move_size);
        return 0; // don't overwrite toast below
      default:
        dt_print(DT_DEBUG_ALWAYS,
                 "[imageop::_action_process] effect %d for presets not yet implemented",
                 effect);
        break;
      }
    }

    dt_action_widget_toast(target, NULL, "%s, %s",
                           dt_action_def_iop.elements[element].name,
                           dt_action_def_iop.elements[element].effects[effect]);
  }

  return element == DT_ACTION_ELEMENT_FOCUS
    ? dt_dev_gui_module() == module
    : (element == DT_ACTION_ELEMENT_ENABLE
       ? module->off && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(module->off))
       : (element == DT_ACTION_ELEMENT_SHOW
          ? module->expanded
          : 0));
}

const gchar *dt_action_effect_instance[]
  = { N_("show"),
      N_("move up"),
      N_("move down"),
      N_("new"),
      N_("delete"),
      N_("rename"),
      N_("duplicate"),
      NULL };

static const dt_action_element_def_t _action_elements[]
  = { { N_("show"), dt_action_effect_toggle },
      { N_("reset"), dt_action_effect_activate },
      { N_("presets"), dt_action_effect_presets },
      { N_("enable"), dt_action_effect_toggle },
      { N_("focus"), dt_action_effect_toggle },
      { N_("instance"), dt_action_effect_instance },
      { NULL } };

static const dt_shortcut_fallback_t _action_fallbacks[]
  = { { .element = DT_ACTION_ELEMENT_ENABLE,
        .button = DT_SHORTCUT_LEFT },
      { .element = DT_ACTION_ELEMENT_FOCUS,
        .button = DT_SHORTCUT_LEFT,
        .click = DT_SHORTCUT_LONG },
      { .element = DT_ACTION_ELEMENT_INSTANCE,
        .button = DT_SHORTCUT_RIGHT,
        .click = DT_SHORTCUT_DOUBLE },
      { .element = DT_ACTION_ELEMENT_RESET,
        .button = DT_SHORTCUT_LEFT,
        .click = DT_SHORTCUT_DOUBLE },
      { .element = DT_ACTION_ELEMENT_PRESETS,
        .button = DT_SHORTCUT_RIGHT },
      { } };

const dt_action_def_t dt_action_def_iop
  = { N_("processing module"),
      _action_process,
      _action_elements,
      _action_fallbacks };

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
