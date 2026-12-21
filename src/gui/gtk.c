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

#include "common/darktable.h"

#ifdef HAVE_GPHOTO2
#include "common/camera_control.h"
#endif

#include "common/collection.h"
#include "common/color_picker.h"
#include "common/colorspaces.h"
#include "common/file_location.h"
#include "common/l10n.h"
#include "common/image.h"
#include "common/gimp.h"
#include "gui/guides.h"
#include "gui/presenter.h"
#include "gui/splash.h"
#include "bauhaus/bauhaus.h"
#include "develop/blend.h"
#include "develop/blend_gui_internal.h"
#include "develop/develop.h"
#include "develop/imageop.h"
// dt_masks_get_edit_mode: the flexi panel's edge halo stands down while
// on-canvas mask editing is armed (see _flexi_proximity_poll)
#include "develop/masks.h"
#include "dtgtk/button.h"
#include "dtgtk/drawingarea.h"
#include "dtgtk/expander.h"
#include "dtgtk/paint.h"
#include "dtgtk/sidepanel.h"
#include "dtgtk/thumbtable.h"
#include "gui/accelerators.h"
#include "gui/gtk.h"

#include "common/styles.h"
#include "common/usermanual_url.h"
#include "common/utility.h"
#include "control/conf.h"
#include "control/control.h"
#include "control/signal.h"
#include "gui/presets.h"
#include "views/view.h"
#include "gui/about.h"
#include "gui/preferences.h"

#include <gdk/gdkkeysyms.h>

#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/gdkwayland.h>
#endif

#ifdef GDK_WINDOWING_X11
#include <gdk/gdkx.h>
#endif

#include <gtk/gtk.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef MAC_INTEGRATION
#include <gtkosxapplication.h>
#endif

#ifdef GDK_WINDOWING_QUARTZ
#include "osx/osx.h"
#endif

#ifdef _WIN32
#include <dwmapi.h>
#include <gdk/gdkwin32.h>
#endif

#include <pthread.h>

/*
 * NEW UI API
 */

#define DT_UI_PANEL_MODULE_SPACING 0
#define DT_UI_PANEL_BOTTOM_DEFAULT_SIZE 120

#ifdef GDK_WINDOWING_QUARTZ
// macOS has a fixed DPI of 72
#define DT_UI_DEFAULT_DPI_RESOLUTION 72
#else
// according to man xrandr and the docs of gdk_screen_set_resolution 96 is the default
#define DT_UI_DEFAULT_DPI_RESOLUTION 96
#endif

typedef enum dt_gui_view_switch_t
{
  DT_GUI_VIEW_SWITCH_TO_TETHERING = 1,
  DT_GUI_VIEW_SWITCH_TO_LIGHTTABLE,
  DT_GUI_VIEW_SWITCH_TO_DARKROOM,
  DT_GUI_VIEW_SWITCH_TO_MAP,
  DT_GUI_VIEW_SWITCH_TO_SLIDESHOW,
  DT_GUI_VIEW_SWITCH_TO_PRINT
} dt_gui_view_switch_to_t;

const char *_ui_panel_config_names[]
    = { "header", "toolbar_top", "toolbar_bottom", "left", "right", "bottom", "flexi" };

typedef struct dt_ui_t
{
  /* container widgets */
  GtkWidget *containers[DT_UI_CONTAINER_SIZE];

  /* panel widgets */
  GtkWidget *panels[DT_UI_PANEL_SIZE];

  /* center widget */
  GtkWidget *center;
  GtkWidget *center_base;
  GtkWidget *snapshot;

  /* main widget */
  GtkWidget *main_window;

  /* thumb table */
  dt_thumbtable_t *thumbtable;

  /* log msg and toast labels */
  GtkWidget *log_msg, *toast_msg;

  /* flexi masks panel, the canvas position of masks_panel_position (see
     dt_ui_flexi_panel_*): an overlay on the canvas, put on either side by its
     halign (dt_ui_flexi_panel_set_side), or a column of centerrow when always
     on (dt_masks_gui_panel_always_on) */
  GtkWidget *flexi_panel_overlay;  // outer box (body + resize handle), an overlay on the canvas or a column beside it
  GtkWidget *flexi_panel_body;     // vertical box: header + scroll (flexi_content)
  GtkWidget *flexi_frame;          // #iop-expander: header + content row, styled like a module
  GtkWidget *flexi_header;         // where blend_gui.c reparents flexi masks header into (sticky above scroll)
  GtkWidget *flexi_content;        // where blend_gui.c reparents flexi masks content into
  GtkWidget *flexi_handle;         // resize-handle drawing area, side toggled with the panel
  GtkWidget *flexi_content_row;    // horizontal box holding the scroll and, beside it, the handle
  // the scrollers of the split content (dt_ui_flexi_panel_set_split), weak
  // references: the module owning them can go with its widgets
  GtkWidget *flexi_split_scroll[2];
  /* the edge strips: narrow full-height columns in centerrow, one each side
     of the canvas. Columns, not overlays: a strip over the image edge would
     take the clicks that mask nodes at and beyond the image border need (see
     dt_masks_events_mouse_moved's off_image handling). Both show while there
     is a panel, and a click toggles it on that side (_flexi_slivers_update) */
  GtkWidget *flexi_sliver[2];      // [0] = left of the canvas, [1] = right of it
  /* the sliver's reach. A 1px strip is too small to aim at, so approaching
     either edge of the canvas reveals a wide band over it -- visible, and
     clickable for as long as it is shown. It is an overlay on the canvas
     rather than a column, so revealing it never re-lays out the center row and
     the image does not move; and it exists only while the pointer is already
     at the edge, which is what keeps it from standing between the canvas and
     the clicks that belong to it. See _flexi_proximity_poll. */
  GtkWidget *flexi_halo[2];        // same indexing as flexi_sliver
  guint flexi_proximity_timeout;   // pointer poll that reveals/hides the halos
  gboolean flexi_mask_active;      // TRUE when the hosted module's mask is actually in use
  gchar *flexi_mask_label;         // human-readable current mask type, for the hint
  gboolean flexi_panel_right;      // current side (FALSE = left, TRUE = right)
  gboolean flexi_has_content;      // the edge strips are live (there is a panel to reach)
  gboolean flexi_in_view;          // the darkroom is showing, so the strips may take room
  GtkWidget *flexi_centerrow;     // the panel's home when docked as a real column
  gboolean flexi_column;           // always-on: the panel is a column of centerrow, not an overlay
  GtkWidget *flexi_idle;           // always-on: what the panel says with no module to show
  gboolean flexi_shown_before_tab; // the panel was on screen when collapse-all took the panels away
  gboolean flexi_keep_shown;       // collapse-all is being undone: the side panel does not hide the panel
} dt_ui_t;

/* initialize the whole left panel */
static void _ui_init_panel_left(struct dt_ui_t *ui, GtkWidget *container);
/* initialize the whole right panel */
static void _ui_init_panel_right(dt_ui_t *ui, GtkWidget *container);
/* initialize the flexi masks panel (the canvas position) */
static void _ui_init_panel_flexi(dt_ui_t *ui, GtkWidget *container);
static void _flexi_follow_side_panel(const dt_ui_t *ui, const dt_ui_panel_t p);
static void _flexi_restore_after_tab(const dt_ui_t *ui);
/* the collapsed flexi panel's edge tabs, defined below the panel itself but
   built by it (see the "flexi masks panel" section) */
static GtkWidget *_flexi_build_sliver(dt_ui_t *ui, const gboolean right);
static GtkWidget *_flexi_build_halo(dt_ui_t *ui, const gboolean right);
static void _flexi_slivers_update(dt_ui_t *ui, const gboolean show);
static void _flexi_sync_scrollbar_side(dt_ui_t *ui);
static void _flexi_sync_header_scrollbar_pad(dt_ui_t *ui);
static void _flexi_apply_side_classes(dt_ui_t *ui);
static void _flexi_report_occlusion(dt_ui_t *ui);
static guint _flexi_occlusion_idle = 0;
static void _flexi_overlay_size_allocate(GtkWidget *w, GdkRectangle *a, gpointer d);
static void _flexi_content_row_size_allocate(GtkWidget *w, GdkRectangle *a, gpointer d);
static gboolean _flexi_canvas_target_active(void);
static gboolean _flexi_picker_handle_hovered(const float cx, const float cy);
/* initialize the top container of panel */
static GtkWidget *_ui_init_panel_container_top(GtkWidget *container);
/* initialize the center container of panel */
static GtkWidget *_ui_init_panel_container_center(GtkWidget *container, gboolean left);
/* initialize the bottom container of panel */
static GtkWidget *_ui_init_panel_container_bottom(GtkWidget *container);
/* initialize the top container of panel */
static void _ui_init_panel_top(dt_ui_t *ui, GtkWidget *container);
/* initialize the center top panel */
static void _ui_init_panel_center_top(dt_ui_t *ui, GtkWidget *container);
/* initialize the center bottom panel */
static void _ui_init_panel_center_bottom(dt_ui_t *ui, GtkWidget *container);
/* initialize the bottom panel */
static void _ui_init_panel_bottom(dt_ui_t *ui, GtkWidget *container);
/* generic callback for redraw widget signals */
static void _ui_widget_redraw_callback(gpointer instance, GtkWidget *widget);
/* callback for redraw log signals */
static void _ui_log_redraw_callback(gpointer instance, GtkWidget *widget);
static void _ui_toast_redraw_callback(gpointer instance, GtkWidget *widget);

// set class function to add CSS classes with just a simple line call
void dt_gui_add_class(GtkWidget *widget, const gchar *class_name)
{
  GtkStyleContext *context = gtk_widget_get_style_context(widget);
  gtk_style_context_add_class(context, class_name);
}

void dt_gui_remove_class(GtkWidget *widget, const gchar *class_name)
{
  GtkStyleContext *context = gtk_widget_get_style_context(widget);
  gtk_style_context_remove_class(context, class_name);
}

gboolean dt_gui_pointer_is_grabbed()
{
#if GTK_CHECK_VERSION(4, 0, 0)
  /* GTK4 migration: delete this function and every !dt_gui_pointer_is_grabbed()
   * check in the culling/thumbtable hover handlers (they become no-ops).
   * GTK4 removed gdk_seat_grab()/gdk_device_grab() (see migration guide
   * "Stop using grabs"), so darktable never grabs the pointer and no phantom
   * crossing events exist to filter.  More fundamentally, GtkLayout and
   * GtkEventBox were removed in GTK4 ("GtkLayout ... has been removed in
   * favor of the existing GtkFixed", "GtkEventBox is no longer needed and
   * has been removed"), so the lighttable/culling widgets must be reworked
   * anyway -- a GtkGridView with one widget per thumbnail gives native
   * per-image enter/leave events, which supersedes both the manual
   * hit-testing and this guard entirely. */
  return FALSE;
#else
  /* the keyboard shortcut machinery grabs the pointer on every key press
   * (gdk_seat_grab()), which makes GDK (and the Quartz tracking areas
   * behind it on macOS) synthesize crossing events that are not real
   * pointer movements; this lets callers tell those apart from genuine
   * crossings
   *
   * the shortcut machinery's own flag is checked first: on macOS the
   * Quartz backend doesn't implement device grabs and GDK's serial-based
   * grab bookkeeping (serials are always 0 there) can silently drop the
   * grab before it is released, making gdk_display_device_is_grabbed()
   * return FALSE while a shortcut action is still running */
  return dt_shortcut_pointer_grabbed()
      || gdk_display_device_is_grabbed(gdk_display_get_default(),
                                       gdk_seat_get_pointer(gdk_display_get_default_seat(gdk_display_get_default())));
#endif
}

/*
 * OLD UI API
 */
static void _init_widgets(dt_gui_gtk_t *gui);

static void _init_main_table(GtkWidget *container);

static void _fullscreen_key_accel_callback(dt_action_t *action)
{
  GtkWidget *widget = darktable.develop &&
                      darktable.develop->second_wnd &&
                      gtk_window_is_active(GTK_WINDOW(darktable.develop->second_wnd))
                    ? darktable.develop->second_wnd
                    : dt_ui_main_window(darktable.gui->ui);

  if(gdk_window_get_state(gtk_widget_get_window(widget)) & GDK_WINDOW_STATE_FULLSCREEN)
    gtk_window_unfullscreen(GTK_WINDOW(widget));
  else
    gtk_window_fullscreen(GTK_WINDOW(widget));

  dt_dev_invalidate(darktable.develop);

  /* redraw center view */
  gtk_widget_queue_draw(widget);

#ifdef __APPLE__
  // workaround for GTK Quartz backend bug
  gtk_window_set_title(GTK_WINDOW(widget),
                       widget == dt_ui_main_window(darktable.gui->ui)
                       ? "darktable"
                       : _("darktable - darkroom preview"));
#endif
}

static void _set_tooltip_css(const gboolean hidden)
{
  if(!darktable.gui->tooltip_css_provider)
  {
    darktable.gui->tooltip_css_provider = gtk_css_provider_new();
#if GTK_CHECK_VERSION(4, 0, 0)
    gtk_style_context_add_provider_for_display
      (gdk_display_get_default(),
       GTK_STYLE_PROVIDER(darktable.gui->tooltip_css_provider),
       GTK_STYLE_PROVIDER_PRIORITY_USER + 2);
#else
    gtk_style_context_add_provider_for_screen
      (gdk_screen_get_default(),
       GTK_STYLE_PROVIDER(darktable.gui->tooltip_css_provider),
       GTK_STYLE_PROVIDER_PRIORITY_USER + 2);
#endif
  }

  const char *css = hidden
    ? "tooltip { opacity: 0; background: transparent; }"
    : "";
#if GTK_CHECK_VERSION(4, 0, 0)
  gtk_css_provider_load_from_data(darktable.gui->tooltip_css_provider, css, -1);
#else
  GError *error = NULL;
  if(!gtk_css_provider_load_from_data(darktable.gui->tooltip_css_provider,
                                      css, -1, &error))
  {
    dt_print(DT_DEBUG_ALWAYS, "%s: error parsing tooltip CSS: %s",
             G_STRFUNC, error->message);
    g_clear_error(&error);
  }
#endif
}

static void _toggle_tooltip_visibility(dt_action_t *action)
{
  const gboolean tooltip_hidden = !dt_conf_get_bool("ui/hide_tooltips");
  dt_conf_set_bool("ui/hide_tooltips", tooltip_hidden);
  darktable.gui->hide_tooltips += tooltip_hidden ? 1 : -1;
  _set_tooltip_css(tooltip_hidden);
  dt_toast_log(tooltip_hidden ? _("tooltips off") : _("tooltips on"));
}

static inline void _update_focus_peaking_button()
{
  // read focus peaking global state and update toggle button accordingly
  const gboolean state = darktable.gui->show_focus_peaking;
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(darktable.gui->focus_peaking_button),
                               state);
}

static void _focuspeaking_switch_button_callback(GtkWidget *button,
                                                 gpointer user_data)
{
  // button method
  const gboolean state_memory = darktable.gui->show_focus_peaking;
  const gboolean state_new = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(button));

  if(state_memory == state_new) return; // nothing to change, bypass

  // the pipe workers read it when they publish a frame
  g_atomic_int_set(&darktable.gui->show_focus_peaking, state_new);

  gtk_widget_queue_draw(button);

  // make sure the second window if active is updated
  dt_dev_reprocess_center(darktable.develop, INT_MAX);

  // we inform that all thumbnails need to be redraw
  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MIPMAP_UPDATED, -1);
}

static gchar *_panels_get_view_path(char *suffix)
{
  if(!darktable.view_manager)
    return NULL;

  const dt_view_t *cv = dt_view_manager_get_current_view(darktable.view_manager);
  if(!cv)
    return NULL;

  // in lighttable, we store panels states per layout
  char lay[32] = "";
  if(g_strcmp0(cv->module_name, "lighttable") == 0)
  {
    if(dt_view_lighttable_preview_state(darktable.view_manager))
      g_snprintf(lay, sizeof(lay), "preview/");
    else
      g_snprintf(lay, sizeof(lay), "%d/",
                 dt_view_lighttable_get_layout(darktable.view_manager));
  }
  else if(g_strcmp0(cv->module_name, "darkroom") == 0)
  {
    g_snprintf(lay, sizeof(lay), "%d/",
               dt_view_darkroom_get_layout(darktable.view_manager));
  }

  return g_strdup_printf("%s/ui/%s%s", cv->module_name, lay, suffix);
}

static gchar *_panels_get_panel_path(const dt_ui_panel_t panel,
                                     char *suffix)
{
  gchar *v = _panels_get_view_path("");
  if(!v) return NULL;
  dt_util_str_cat(&v, "%s%s", _ui_panel_config_names[panel], suffix);
  return v;
}

static gboolean _panel_is_visible(const dt_ui_panel_t panel)
{
  gchar *key = _panels_get_view_path("panel_collaps_state");
  if(dt_conf_get_int(key))
  {
    g_free(key);
    return FALSE;
  }
  key = _panels_get_panel_path(panel, "_visible");
  const gboolean ret = dt_conf_get_bool(key);
  g_free(key);
  return ret;
}

static void _panels_controls_accel_callback(dt_action_t *action)
{
  gchar *key = _panels_get_view_path("panels_collapse_controls");
  gboolean visible = TRUE;
  if(dt_conf_key_exists(key)) visible = dt_conf_get_bool(key);

  // Inverse the current parameter and save it
  visible = !visible;
  dt_conf_set_bool(key, visible);
  g_free(key);

  // Show/hide the collapsing controls in the borders
  gtk_widget_set_visible(GTK_WIDGET(darktable.gui->widgets.right_border), visible);
  gtk_widget_set_visible(GTK_WIDGET(darktable.gui->widgets.left_border), visible);
  gtk_widget_set_visible(GTK_WIDGET(darktable.gui->widgets.top_border), visible);
  gtk_widget_set_visible(GTK_WIDGET(darktable.gui->widgets.bottom_border), visible);
}

static void _panel_toggle(const dt_ui_border_t border,
                          const dt_ui_t *ui)
{
  switch(border)
  {
    case DT_UI_BORDER_LEFT: // left border
    {
      dt_ui_panel_show(ui, DT_UI_PANEL_LEFT,
                       !_panel_is_visible(DT_UI_PANEL_LEFT), TRUE);
    }
    break;

    case DT_UI_BORDER_RIGHT: // right border
    {
      dt_ui_panel_show(ui, DT_UI_PANEL_RIGHT,
                       !_panel_is_visible(DT_UI_PANEL_RIGHT), TRUE);
    }
    break;

    case DT_UI_BORDER_TOP: // top border
    {
      const gboolean show_ct = _panel_is_visible(DT_UI_PANEL_CENTER_TOP);
      const gboolean show_t = _panel_is_visible(DT_UI_PANEL_TOP);
      // all visible => toolbar hidden => all hidden => toolbar visible => all visible
      if(show_ct && show_t)
        dt_ui_panel_show(ui, DT_UI_PANEL_CENTER_TOP, FALSE, TRUE);
      else if(!show_ct && show_t)
        dt_ui_panel_show(ui, DT_UI_PANEL_TOP, FALSE, TRUE);
      else if(!show_ct && !show_t)
        dt_ui_panel_show(ui, DT_UI_PANEL_CENTER_TOP, TRUE, TRUE);
      else
        dt_ui_panel_show(ui, DT_UI_PANEL_TOP, TRUE, TRUE);
      dt_control_hinter_message("");
    }
    break;

    case DT_UI_BORDER_BOTTOM: // bottom border
    default:
    {
      const gboolean show_cb = _panel_is_visible(DT_UI_PANEL_CENTER_BOTTOM);
      const gboolean show_b = _panel_is_visible(DT_UI_PANEL_BOTTOM);
      // all visible => toolbar hidden => all hidden => toolbar visible => all visible
      if(show_cb && show_b)
        dt_ui_panel_show(ui, DT_UI_PANEL_CENTER_BOTTOM, FALSE, TRUE);
      else if(!show_cb && show_b)
        dt_ui_panel_show(ui, DT_UI_PANEL_BOTTOM, FALSE, TRUE);
      else if(!show_cb && !show_b)
        dt_ui_panel_show(ui, DT_UI_PANEL_CENTER_BOTTOM, TRUE, TRUE);
      else
        dt_ui_panel_show(ui, DT_UI_PANEL_BOTTOM, TRUE, TRUE);
    }
    break;
  }
}

static void _toggle_side_borders_accel_callback(dt_action_t *action)
{
  /* toggle panel viewstate */
  dt_ui_toggle_panels_visibility(darktable.gui->ui);

  /* trigger invalidation of centerview to reprocess pipe */
  dt_dev_invalidate(darktable.develop);
  gtk_widget_queue_draw(dt_ui_center(darktable.gui->ui));
}

static void _toggle_panel_accel_callback(dt_action_t *action)
{
  if(!g_ascii_strcasecmp(action->id, "left"))
    _panel_toggle(DT_UI_BORDER_LEFT, darktable.gui->ui);
  else if(!g_ascii_strcasecmp(action->id, "right"))
    _panel_toggle(DT_UI_BORDER_RIGHT, darktable.gui->ui);
  else if(!g_ascii_strcasecmp(action->id, "top"))
    _panel_toggle(DT_UI_BORDER_TOP, darktable.gui->ui);
  else
    _panel_toggle(DT_UI_BORDER_BOTTOM, darktable.gui->ui);
}

static void _toggle_header_accel_callback(dt_action_t *action)
{
  dt_ui_panel_show(darktable.gui->ui, DT_UI_PANEL_TOP,
                   !_panel_is_visible(DT_UI_PANEL_TOP), TRUE);
}
static void _toggle_filmstrip_accel_callback(dt_action_t *action)
{
  dt_ui_panel_show(darktable.gui->ui, DT_UI_PANEL_BOTTOM,
                   !_panel_is_visible(DT_UI_PANEL_BOTTOM), TRUE);
}
static void _toggle_top_tool_accel_callback(dt_action_t *action)
{
  dt_ui_panel_show(darktable.gui->ui, DT_UI_PANEL_CENTER_TOP,
                   !_panel_is_visible(DT_UI_PANEL_CENTER_TOP), TRUE);
}
static void _toggle_bottom_tool_accel_callback(dt_action_t *action)
{
  dt_ui_panel_show(darktable.gui->ui, DT_UI_PANEL_CENTER_BOTTOM,
                   !_panel_is_visible(DT_UI_PANEL_CENTER_BOTTOM),
                   TRUE);
}
static void _toggle_top_all_accel_callback(dt_action_t *action)
{
  const gboolean v = (_panel_is_visible(DT_UI_PANEL_CENTER_TOP)
                      || _panel_is_visible(DT_UI_PANEL_TOP));
  dt_ui_panel_show(darktable.gui->ui, DT_UI_PANEL_TOP, !v, TRUE);
  dt_ui_panel_show(darktable.gui->ui, DT_UI_PANEL_CENTER_TOP, !v, TRUE);
}
static void _toggle_bottom_all_accel_callback(dt_action_t *action)
{
  const gboolean v = (_panel_is_visible(DT_UI_PANEL_CENTER_BOTTOM)
                      || _panel_is_visible(DT_UI_PANEL_BOTTOM));
  dt_ui_panel_show(darktable.gui->ui, DT_UI_PANEL_BOTTOM, !v, TRUE);
  dt_ui_panel_show(darktable.gui->ui, DT_UI_PANEL_CENTER_BOTTOM, !v, TRUE);
}

static void _borders_button_pressed(GtkGestureSingle *gesture,
                                     gint n_press,
                                     gdouble x,
                                     gdouble y,
                                     gpointer user_data)
{
  _panel_toggle(GPOINTER_TO_INT(user_data), darktable.gui->ui);
}

// FIXME: if this is only called from scroll handlers, move this logic to scroll proxy
// FIXME: just call with GdkModifierType as state
static gboolean _dt_gui_ignore_scroll(const GdkModifierType mods_pressed)
{
  const gboolean ignore_without_mods =
    dt_conf_get_bool("darkroom/ui/sidebar_scroll_default");

  if(mods_pressed == 0)
    return ignore_without_mods;
  if(mods_pressed == darktable.gui->sidebar_scroll_mask)
    return !ignore_without_mods;
  return FALSE;
}

gboolean dt_gui_ignore_scroll(GdkEventScroll *event)
{
  const GdkModifierType mods_pressed =
    (dt_gdk_event_get_state(event) & gtk_accelerator_get_default_mod_mask());
  const gboolean ignore = _dt_gui_ignore_scroll(mods_pressed);

  // the mask is the "handle it here" modifier: consume it so the event
  // carries it no further once the widget decides to handle the scroll
  if(!ignore && mods_pressed == darktable.gui->sidebar_scroll_mask)
    event->state &= ~darktable.gui->sidebar_scroll_mask;

  return ignore;
}

gboolean dt_gui_ignore_scroll_controller(GtkEventControllerScroll *controller)
{
  const GdkModifierType state = dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(controller));
  return _dt_gui_ignore_scroll(state & gtk_accelerator_get_default_mod_mask());
}

GdkModifierType dt_gui_get_current_event_state(GtkEventController *controller)
{
#if GTK_CHECK_VERSION(4, 0, 0)
  return gtk_event_controller_get_current_event_state(controller);
#else
  (void)controller;
  GdkEvent *event = gtk_get_current_event();
  GdkModifierType state = 0;
  if(event)
  {
    gdk_event_get_state(event, &state);
    gdk_event_free(event);
  }
  return state;
#endif
}

gboolean dt_gui_get_scroll_deltas(const GdkEvent *event,
                                  gdouble *delta_x,
                                  gdouble *delta_y)
{
  // avoid double counting real and emulated events when receiving smooth scrolls
  if(gdk_event_get_pointer_emulated((GdkEvent*)event)) return FALSE;

  gboolean handled = FALSE;
  switch(dt_gdk_event_get_scroll_direction(event))
  {
    // is one-unit cardinal, e.g. from a mouse scroll wheel
    case GDK_SCROLL_LEFT:
      if(delta_x)
      {
        *delta_x = -1.0;
        if(delta_y) *delta_y = 0.0;
        handled = TRUE;
      }
      break;
    case GDK_SCROLL_RIGHT:
      if(delta_x)
      {
        *delta_x = 1.0;
        if(delta_y) *delta_y = 0.0;
        handled = TRUE;
      }
      break;
    case GDK_SCROLL_UP:
      if(delta_y)
      {
        if(delta_x) *delta_x = 0.0;
        *delta_y = -1.0;
        handled = TRUE;
      }
      break;
    case GDK_SCROLL_DOWN:
      if(delta_y)
      {
        if(delta_x) *delta_x = 0.0;
        *delta_y = 1.0;
        handled = TRUE;
      }
      break;
    // is trackpad (or touch) scroll
    case GDK_SCROLL_SMOOTH:
      if((delta_x && dt_gdk_event_get_scroll_delta_x(event) != 0) || (delta_y && dt_gdk_event_get_scroll_delta_y(event) != 0))
      {
#ifdef GDK_WINDOWING_QUARTZ // on macOS deltas need to be scaled
        if(delta_x) *delta_x = dt_gdk_event_get_scroll_delta_x(event) / DT_UI_SCROLL_SMOOTH_DELTA_SCALE;
        if(delta_y) *delta_y = dt_gdk_event_get_scroll_delta_y(event) / DT_UI_SCROLL_SMOOTH_DELTA_SCALE;
#else
         if(delta_x) *delta_x = dt_gdk_event_get_scroll_delta_x(event);
         if(delta_y) *delta_y = dt_gdk_event_get_scroll_delta_y(event);
#endif
        handled = TRUE;
      }
      break;
    default:
      break;
    }
  return handled;
}

gboolean dt_gui_get_scroll_unit_deltas(const GdkEvent *event,
                                       int *delta_x,
                                       int *delta_y)
{
  // avoid double counting real and emulated events when receiving smooth scrolls
  if(gdk_event_get_pointer_emulated((GdkEvent*)event)) return FALSE;

  // accumulates scrolling regardless of source or the widget being scrolled
  static gdouble acc_x = 0.0, acc_y = 0.0;

  gboolean handled = FALSE;

  switch(dt_gdk_event_get_scroll_direction(event))
  {
    // is one-unit cardinal, e.g. from a mouse scroll wheel
    case GDK_SCROLL_LEFT:
      if(delta_x)
      {
        *delta_x = -1;
        if(delta_y) *delta_y = 0;
        handled = TRUE;
      }
      break;
    case GDK_SCROLL_RIGHT:
      if(delta_x)
      {
        *delta_x = 1;
        if(delta_y) *delta_y = 0;
        handled = TRUE;
      }
      break;
    case GDK_SCROLL_UP:
      if(delta_y)
      {
        if(delta_x) *delta_x = 0;
        *delta_y = -1;
        handled = TRUE;
      }
      break;
    case GDK_SCROLL_DOWN:
      if(delta_y)
      {
        if(delta_x) *delta_x = 0;
        *delta_y = 1;
        handled = TRUE;
      }
      break;
    // is trackpad (or touch) scroll
    case GDK_SCROLL_SMOOTH:
      // stop events reset accumulated delta
      if(dt_gdk_event_is_scroll_stop(event))
      {
        acc_x = acc_y = 0.0;
        break;
      }
      {
        // same direction-change handling as the discrete scroll proxy:
        // drop the remainder accumulated in the previous direction so the
        // first tick of the new direction is not spent cancelling it
        const gdouble scroll_delta_x = dt_gdk_event_get_scroll_delta_x(event);
        const gdouble scroll_delta_y = dt_gdk_event_get_scroll_delta_y(event);
        if((scroll_delta_x < 0.0 && acc_x > 0.0) || (scroll_delta_x > 0.0 && acc_x < 0.0))
          acc_x = 0.0;
        if((scroll_delta_y < 0.0 && acc_y > 0.0) || (scroll_delta_y > 0.0 && acc_y < 0.0))
          acc_y = 0.0;
        // accumulate trackpad/touch scrolls until they make a unit
        // scroll, and only then tell caller that there is a scroll to
        // handle
#ifdef GDK_WINDOWING_QUARTZ // on macOS deltas need to be scaled
        acc_x += scroll_delta_x / DT_UI_SCROLL_SMOOTH_DELTA_SCALE;
        acc_y += scroll_delta_y / DT_UI_SCROLL_SMOOTH_DELTA_SCALE;
#else
        acc_x += scroll_delta_x;
        acc_y += scroll_delta_y;
#endif
      }
      const gdouble amt_x = trunc(acc_x);
      const gdouble amt_y = trunc(acc_y);
      if(amt_x != 0 || amt_y != 0)
      {
        acc_x -= amt_x;
        acc_y -= amt_y;
        if((delta_x && amt_x != 0) || (delta_y && amt_y != 0))
        {
          if(delta_x) *delta_x = (int)amt_x;
          if(delta_y) *delta_y = (int)amt_y;
          handled = TRUE;
        }
      }
      break;
    default:
      break;
  }
  return handled;
}

gboolean dt_gui_get_scroll_delta(const GdkEvent *event,
                                 gdouble *delta)
{
  gdouble delta_x, delta_y;
  if(dt_gui_get_scroll_deltas(event, &delta_x, &delta_y))
  {
    // treat right like up, left like down
    *delta = fabs(delta_x) > fabs(delta_y) ? -delta_x : delta_y;
    return TRUE;
  }
  return FALSE;
}

gboolean dt_gui_get_scroll_unit_delta(const GdkEvent *event,
                                      int *delta)
{
  int delta_x, delta_y;
  if(dt_gui_get_scroll_unit_deltas(event, &delta_x, &delta_y))
  {
    // treat right like up, left like down
    *delta = abs(delta_x) > abs(delta_y) ? -delta_x : delta_y;
    return TRUE;
  }
  return FALSE;
}

static gboolean _draw_borders(GtkWidget *widget,
                              cairo_t *crf,
                              const gpointer user_data)
{
  // draw arrows on borders
  if(!dt_control_running())
    return TRUE;

  const int which = GPOINTER_TO_INT(user_data);
  GtkAllocation allocation;
  gtk_widget_get_allocation(widget, &allocation);
  const float width = allocation.width, height = allocation.height;
  cairo_surface_t *cst = dt_cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
  cairo_t *cr = cairo_create(cst);

  GdkRGBA color;
  GtkStyleContext *context = gtk_widget_get_style_context(widget);
  gtk_render_background(context, cr, 0, 0, width, height);
  gtk_style_context_get_color(context, gtk_widget_get_state_flags(widget), &color);

  // draw gui arrows.
  gdk_cairo_set_source_rgba(cr, &color);

  switch(which)
  {
    case DT_UI_BORDER_LEFT:
      if(dt_ui_panel_visible(darktable.gui->ui, DT_UI_PANEL_LEFT))
      {
        cairo_move_to(cr, width, height / 2 - width);
        cairo_rel_line_to(cr, 0.0, 2 * width);
        cairo_rel_line_to(cr, -width, -width);
      }
      else
      {
        cairo_move_to(cr, 0.0, height / 2 - width);
        cairo_rel_line_to(cr, 0.0, 2 * width);
        cairo_rel_line_to(cr, width, -width);
      }
      break;
    case DT_UI_BORDER_RIGHT:
      if(dt_ui_panel_visible(darktable.gui->ui, DT_UI_PANEL_RIGHT))
      {
        cairo_move_to(cr, 0.0, height / 2 - width);
        cairo_rel_line_to(cr, 0.0, 2 * width);
        cairo_rel_line_to(cr, width, -width);
      }
      else
      {
        cairo_move_to(cr, width, height / 2 - width);
        cairo_rel_line_to(cr, 0.0, 2 * width);
        cairo_rel_line_to(cr, -width, -width);
      }
      break;
    case DT_UI_BORDER_TOP:
      if(dt_ui_panel_visible(darktable.gui->ui, DT_UI_PANEL_TOP))
      {
        cairo_move_to(cr, width / 2 - height, height);
        cairo_rel_line_to(cr, 2 * height, 0.0);
        cairo_rel_line_to(cr, -height, -height);
      }
      else
      {
        cairo_move_to(cr, width / 2 - height, 0.0);
        cairo_rel_line_to(cr, 2 * height, 0.0);
        cairo_rel_line_to(cr, -height, height);
      }
      break;
    default: // bottom
      if(dt_ui_panel_visible(darktable.gui->ui, DT_UI_PANEL_BOTTOM))
      {
        cairo_move_to(cr, width / 2 - height, 0.0);
        cairo_rel_line_to(cr, 2 * height, 0.0);
        cairo_rel_line_to(cr, -height, height);
      }
      else
      {
        cairo_move_to(cr, width / 2 - height, height);
        cairo_rel_line_to(cr, 2 * height, 0.0);
        cairo_rel_line_to(cr, -height, -height);
      }
      break;
  }
  cairo_close_path(cr);
  cairo_fill(cr);

  cairo_destroy(cr);
  cairo_set_source_surface(crf, cst, 0, 0);
  cairo_paint(crf);
  cairo_surface_destroy(cst);
  return TRUE;
}

static gboolean _draw(GtkWidget *da,
                      cairo_t *cr,
                      gpointer user_data)
{
  GtkWidget *ss = dt_ui_snapshot(darktable.gui->ui);
  darktable.gui->drawing_snapshot = da == ss;
  if(!darktable.gui->drawing_snapshot) gtk_widget_queue_draw(ss);

  cairo_t *pcr = dt_presenter_begin(da, cr);
  dt_control_expose(da, pcr);
  dt_presenter_end(da, pcr);

  return TRUE;
}

static GdkDevice *_touchpad = NULL;
static gint64 _touchpad_last_gesture = 0;
#define DT_TOUCHPAD_ASSOCIATION_USEC (500 * G_TIME_SPAN_MILLISECOND)

static void _display_pref_changed(gpointer instance,
                                  gpointer user_data)
{
  // the display profile file preference applies without a restart; asking
  // again with the file unchanged changes nothing
  dt_colorspaces_set_display_profile(DT_COLORSPACE_DISPLAY);
  if(darktable.develop && darktable.develop->second_wnd)
    dt_colorspaces_set_display_profile(DT_COLORSPACE_DISPLAY2);
}

static void _touchpad_gestures_pref_changed(gpointer instance,
                                            gpointer user_data)
{
  (void)instance;
  dt_gui_gtk_t *gui = user_data;
  gui->touchpad_gestures_enabled = dt_conf_get_bool("darkroom/ui/touchpad_gestures");
}

/* record the device that produced a touchpad gesture, so a follow-up smooth
 * scroll stream from a possibly-different device is still panned (see
 * dt_gui_scroll_should_pan).  Replaces the old _input_event switch. */
static void _record_touchpad_device(const GdkEvent *event)
{
  GdkDevice *const device = dt_gdk_event_get_source_device(event);
  if(device != _touchpad)
  {
    if(_touchpad)
      g_object_remove_weak_pointer(G_OBJECT(_touchpad), (gpointer *)&_touchpad);
    _touchpad = device;
    if(_touchpad)
      g_object_add_weak_pointer(G_OBJECT(_touchpad), (gpointer *)&_touchpad);
  }
  _touchpad_last_gesture = g_get_monotonic_time();

  if(_touchpad)
    dt_print(DT_DEBUG_INPUT,
             "[touchpad] gesture event type=%d source='%s' source_type=%d",
             dt_gdk_event_get_type(event),
             gdk_device_get_name(_touchpad),
             gdk_device_get_source(_touchpad));
  else
    dt_print(DT_DEBUG_INPUT,
             "[touchpad] gesture event type=%d without source device",
             dt_gdk_event_get_type(event));
}

/* set while a touchscreen pinch runs on the center view, so the single-finger
 * touch pan does not fight the zoom for the viewport */
static gboolean _center_touch_pinching = FALSE;

/* GtkGestureZoom replaces the old "event" signal handler that forwarded raw
 * GDK_TOUCHPAD_PINCH events: the phase field becomes the begin /
 * scale-changed / end signals (and "end" fires on cancel as well, so the
 * view's END/CANCEL reset still runs).  The gesture setup, the touchscreen
 * pinch filter, the enabled pref and the active tracking are all inside
 * dt_gui_connect_pinch(); this handler only records the pinch device (for the
 * follow-up scroll pan routing) and forwards the parsed event. */
static void _pinch_event(GtkGesture *gesture,
                         const dt_gui_pinch_event_t *e,
                         gpointer user_data)
{
  (void)user_data;
  GtkWidget *widget = dt_gui_get_widget(gesture);
  // only a real touchpad may take over the scroll-stream pan routing
  if(e->event && !e->touchscreen)
    _record_touchpad_device(e->event);

  // a second finger on the screen hands the viewport over to the pinch, so the
  // finger that is still dragging must stop panning (see _touch_moved)
  if(e->touchscreen)
  {
    _center_touch_pinching = e->phase == GDK_TOUCHPAD_GESTURE_PHASE_BEGIN
                             || e->phase == GDK_TOUCHPAD_GESTURE_PHASE_UPDATE;
  }

  dt_print(DT_DEBUG_INPUT,
           "[%s] pinch x=%.2f y=%.2f phase=%d dx=%.3f dy=%.3f scale=%.6f state=0x%x",
           e->touchscreen ? "touchscreen" : "touchpad",
           e->x, e->y, e->phase, e->dx, e->dy, e->scale, e->state);
  if(dt_view_manager_gesture_pinch(darktable.view_manager, e->x, e->y,
                                   e->dx, e->dy, e->phase, e->scale, e->state))
  {
    gtk_widget_queue_draw(widget);
  }
  else
  {
    dt_print(DT_DEBUG_INPUT,
             "[%s] pinch ignored by current view",
             e->touchscreen ? "touchscreen" : "touchpad");
  }
}

gboolean dt_gui_scroll_should_pan(const GdkEvent *event)
{
  if(!darktable.gui->touchpad_gestures_enabled)
    return FALSE;
  if(dt_modifiers_include(dt_gdk_event_get_state(event), GDK_CONTROL_MASK))
    return FALSE;
  if(dt_gdk_event_get_scroll_direction(event) != GDK_SCROLL_SMOOTH)
    return FALSE;
  if(dt_gdk_event_is_scroll_stop(event))
    return FALSE;
#ifdef GDK_WINDOWING_QUARTZ
  /* Quartz exposes both the built-in trackpad and ordinary pointing devices
   * as the Core Pointer (GDK_SOURCE_MOUSE).  In the tested setup, trackpad
   * gestures arrive as smooth events while a standard mouse produces
   * discrete events, but that is an observed device/backend convention, not
   * a portable GDK contract.  Keep this fallback scoped to Quartz: a global
   * "smooth means touchpad" rule would reintroduce the mouse-wheel regression
   * fixed by #21765. */
  // Route every non-ctrl smooth scroll to pan so that two-finger panning works
  // in views like darkroom (both standalone and interleaved with a pinch-zoom
  // gesture whose translational component macOS delivers as a separate scroll
  // stream).
  return TRUE;
#else
  GdkDevice *const device = dt_gdk_event_get_source_device(event);
  // Also accept a mouse-classified device briefly after it produced a real
  // touchpad pinch. The weak pointer prevents device-removal aliasing, and the
  // timeout prevents one gesture from changing scroll routing for the session.
  const gint64 elapsed = g_get_monotonic_time() - _touchpad_last_gesture;
  const gboolean recent_touchpad_gesture =
    device && device == _touchpad && elapsed >= 0
    && elapsed <= DT_TOUCHPAD_ASSOCIATION_USEC;
  return device && (gdk_device_get_source(device) == GDK_SOURCE_TOUCHPAD
                    || recent_touchpad_gesture);
#endif
}

float dt_gui_scroll_zoom_delta(const GdkEvent *event,
                               const gdouble dx, const gdouble dy)
{
  // zoom direction convention: up (the backward scroll) zooms in, down zooms
  // out.  The horizontal axis depends on how the scroll was produced: with the
  // shift modifier still set, the OS has rotated a vertical wheel step into a
  // left/right scroll (on macOS, Windows and X11 alike), so LEFT keeps meaning
  // "wheel up" and zooms in, preserving the wheel's muscle memory.  Without
  // shift (wheel tilt, two-finger swipe) RIGHT is the positive direction and
  // zooms in, LEFT zooms out.
  //
  // Discrete wheels carry a normalized direction, so left/right is resolved
  // from that rather than from the raw delta sign, whose polarity is not
  // canonical across platforms.  Smooth (fractional) scrolls have no
  // direction; their dominant delta is used with the same convention.
  const gboolean shift = dt_modifiers_include(dt_gdk_event_get_state(event),
                                              GDK_SHIFT_MASK);
  switch(dt_gdk_event_get_scroll_direction(event))
  {
    case GDK_SCROLL_UP:
      return 0.5f;
    case GDK_SCROLL_DOWN:
      return -0.5f;
    case GDK_SCROLL_LEFT:
      return shift ? 0.5f : -0.5f;
    case GDK_SCROLL_RIGHT:
      return shift ? -0.5f : 0.5f;
    default: // GDK_SCROLL_SMOOTH
    {
      if(fabs(dx) > fabs(dy))
        return shift ? (dx < 0 ? 0.5f : -0.5f) : (dx > 0 ? 0.5f : -0.5f);
      return dy < 0 ? 0.5f : -0.5f;
    }
  }
}

static void _scrolled(GtkEventControllerScroll *controller,
                      gdouble dx,
                      gdouble dy,
                      gpointer user_data)
{
  (void)dx;
  (void)dy;
  (void)user_data;
  GtkWidget *widget = dt_gui_get_widget(controller);
  GdkEvent *event = dt_gui_get_current_event(GTK_EVENT_CONTROLLER(controller));
  if(!event) return;
  GdkDevice *device = dt_gdk_event_get_source_device(event);
  const gboolean ctrl_pressed = dt_modifier_is(dt_gdk_event_get_state(event), GDK_CONTROL_MASK);
  const gboolean is_smooth = dt_gdk_event_get_scroll_direction(event) == GDK_SCROLL_SMOOTH
                             && !dt_gdk_event_is_scroll_stop(event);

  dt_print(DT_DEBUG_INPUT,
           "[scroll] direction=%d smooth=%s stop=%s ctrl=%s"
           " x=%.1f y=%.1f dx=%.3f dy=%.3f state=0x%x"
           " device='%s' source-type=%d",
           dt_gdk_event_get_scroll_direction(event),
           dt_gdk_event_get_scroll_direction(event) == GDK_SCROLL_SMOOTH ? "yes" : "no",
           dt_gdk_event_is_scroll_stop(event) ? "yes" : "no",
           ctrl_pressed ? "yes" : "no",
           dt_gdk_event_get_x(event), dt_gdk_event_get_y(event), dt_gdk_event_get_scroll_delta_x(event), dt_gdk_event_get_scroll_delta_y(event), dt_gdk_event_get_state(event),
           device ? gdk_device_get_name(device) : "<none>",
           device ? (int)gdk_device_get_source(device) : -1);
  if(dt_gui_scroll_should_pan(event))
  {
    gdouble delta_x = 0.0, delta_y = 0.0;
    if(!dt_gui_get_scroll_deltas(event, &delta_x, &delta_y))
    {
      dt_print(DT_DEBUG_INPUT,
               "[touchpad] smooth scroll ignored (likely pointer emulated), source='%s' source_type=%d",
               device ? gdk_device_get_name(device) : "<none>",
               device ? gdk_device_get_source(device) : -1);
      goto out;
    }

    delta_x *= DT_UI_SCROLL_SMOOTH_DELTA_SCALE;
    delta_y *= DT_UI_SCROLL_SMOOTH_DELTA_SCALE;
    if((delta_x != 0.0 || delta_y != 0.0)
       && dt_view_manager_gesture_pan(darktable.view_manager, dt_gdk_event_get_x(event), dt_gdk_event_get_y(event),
                                      delta_x, delta_y, dt_gdk_event_get_state(event) & 0xf))
    {
      dt_print(DT_DEBUG_INPUT,
               "[touchpad] pan x=%.2f y=%.2f dx=%.3f dy=%.3f source='%s'",
               dt_gdk_event_get_x(event), dt_gdk_event_get_y(event), delta_x, delta_y,
               device ? gdk_device_get_name(device) : "<none>");
      gtk_widget_queue_draw(widget);
      goto out;
    }
    else if(delta_x != 0.0 || delta_y != 0.0)
    {
      dt_print(DT_DEBUG_INPUT,
               "[touchpad] pan not handled by current view (no gesture_pan handler?)"
               " dx=%.3f dy=%.3f",
               delta_x, delta_y);
    }
  }
  else if(is_smooth)
  {
    dt_print(DT_DEBUG_INPUT,
             "[touchpad] smooth scroll not treated as pan: gestures_enabled=%d ctrl=%d source='%s' source_type=%d",
             darktable.gui->touchpad_gestures_enabled,
             ctrl_pressed,
             device ? gdk_device_get_name(device) : "<none>",
             device ? (int)gdk_device_get_source(device) : -1);
  }

  {
    int delta_x, delta_y;
    if(dt_gui_get_scroll_unit_deltas(event, &delta_x, &delta_y))
    {
      const gboolean up = dt_gui_scroll_zoom_delta(event, delta_x, delta_y) > 0.0f;
      dt_print(DT_DEBUG_INPUT,
               "[scroll] discrete fallback x=%.2f y=%.2f up=%d state=0x%x source='%s' source_type=%d",
               dt_gdk_event_get_x(event), dt_gdk_event_get_y(event), up, dt_gdk_event_get_state(event),
               device ? gdk_device_get_name(device) : "<none>",
               device ? gdk_device_get_source(device) : -1);
      dt_view_manager_scrolled(darktable.view_manager, dt_gdk_event_get_x(event), dt_gdk_event_get_y(event),
                               up,
                               dt_gdk_event_get_state(event) & 0xf);
      gtk_widget_queue_draw(widget);
    }
  }

out:
#if !GTK_CHECK_VERSION(4, 0, 0)
  gdk_event_free(event);
#endif
}

static gboolean
_borders_scrolled(GtkWidget *widget, GdkEventScroll *event, const gpointer user_data)
{
  // pass the scroll event to the matching side panel
  gtk_widget_event(GTK_WIDGET(user_data), (GdkEvent *)event);

  return TRUE;
}

static void _scrollbar_changed(GtkWidget *widget,
                               gpointer user_data)
{
  DT_GUARD_GUI_UPDATE();

  GtkAdjustment *adjustment_x =
    gtk_range_get_adjustment(GTK_RANGE(darktable.gui->scrollbars.hscrollbar));
  GtkAdjustment *adjustment_y =
    gtk_range_get_adjustment(GTK_RANGE(darktable.gui->scrollbars.vscrollbar));

  const gdouble value_x = gtk_adjustment_get_value(adjustment_x);
  const gdouble value_y = gtk_adjustment_get_value(adjustment_y);

  dt_view_manager_scrollbar_changed(darktable.view_manager, value_x, value_y);
}

gboolean _valid_window_placement(const gint saved_x,
                                 const gint saved_y,
                                 const gint window_width,
                                 const gint window_height,
                                 const gint border)
{
  GdkDisplay *display = gdk_display_get_default();
  const gint n_monitors = gdk_display_get_n_monitors(display);

  // check each monitor
  for(gint i = 0; i < n_monitors; i++)
  {
    GdkMonitor *monitor = gdk_display_get_monitor(display, i);
    GdkRectangle geometry;
    gdk_monitor_get_geometry(monitor, &geometry);

    // Calculate effective area excluding border
    const gint eff_x = geometry.x + border;
    const gint eff_y = geometry.y + border;
    const gint eff_width = geometry.width - (2 * border);
    const gint eff_height = geometry.height - (2 * border);

    if(eff_width <= 0 || eff_height <= 0) continue;

    // Check overlap
    const gboolean x_overlap = (saved_x < eff_x + eff_width) && (saved_x + window_width > eff_x);
    const gboolean y_overlap = (saved_y < eff_y + eff_height) && (saved_y + window_height > eff_y);

    if(x_overlap && y_overlap)
    {
      return TRUE;
    }
  }
  return FALSE;
}

int dt_gui_gtk_load_config()
{
  GtkWidget *widget = dt_ui_main_window(darktable.gui->ui);
  const int width = dt_conf_get_int("ui_last/window_w");
  const int height = dt_conf_get_int("ui_last/window_h");
  const gint x = MAX(0, dt_conf_get_int("ui_last/window_x"));
  const gint y = MAX(0, dt_conf_get_int("ui_last/window_y"));

  gtk_window_resize(GTK_WINDOW(widget), width, height);
  if(_valid_window_placement(x, y, width, height, 24))
    gtk_window_move(GTK_WINDOW(widget), x, y);
  else
    gtk_window_move(GTK_WINDOW(widget), 0, 0);
  const gboolean fullscreen = dt_conf_get_bool("ui_last/fullscreen");

  if(fullscreen)
    gtk_window_fullscreen(GTK_WINDOW(widget));
  else
  {
    gtk_window_unfullscreen(GTK_WINDOW(widget));
    const gboolean maximized = dt_conf_get_bool("ui_last/maximized");
    if(maximized)
      gtk_window_maximize(GTK_WINDOW(widget));
    else
      gtk_window_unmaximize(GTK_WINDOW(widget));
  }

  if(dt_conf_key_exists("ui/show_focus_peaking"))
    darktable.gui->show_focus_peaking = dt_conf_get_bool("ui/show_focus_peaking");
  else
    darktable.gui->show_focus_peaking = FALSE;

  return 0;
}

int dt_gui_gtk_write_config()
{
  GtkWidget *widget = dt_ui_main_window(darktable.gui->ui);
  gint x, y, width, height;
  // Use gtk_window_get_size() instead of gtk_widget_get_allocation() to get
  // the content size without window decorations. This is especially important
  // on Wayland where CSD (Client-Side Decorations) are included in allocation
  // but not in the size set by gtk_window_resize().
  gtk_window_get_size(GTK_WINDOW(widget), &width, &height);
  gtk_window_get_position(GTK_WINDOW(widget), &x, &y);
  dt_conf_set_int("ui_last/window_x", x);
  dt_conf_set_int("ui_last/window_y", y);
  dt_conf_set_int("ui_last/window_w", width);
  dt_conf_set_int("ui_last/window_h", height);
  dt_conf_set_bool("ui_last/maximized",
                   (gdk_window_get_state(gtk_widget_get_window(widget))
                    & GDK_WINDOW_STATE_MAXIMIZED));
  dt_conf_set_bool("ui_last/fullscreen",
                   (gdk_window_get_state(gtk_widget_get_window(widget))
                    & GDK_WINDOW_STATE_FULLSCREEN));
  dt_conf_set_bool("ui/show_focus_peaking", darktable.gui->show_focus_peaking);

  return 0;
}

void dt_gui_gtk_set_source_rgb(cairo_t *cr,
                               const dt_gui_color_t color)
{
  const GdkRGBA bc = darktable.gui->colors[color];
  cairo_set_source_rgb(cr, bc.red, bc.green, bc.blue);
}

void dt_gui_gtk_set_source_rgba(cairo_t *cr,
                                const dt_gui_color_t color,
                                const float opacity_coef)
{
  const GdkRGBA bc = darktable.gui->colors[color];
  cairo_set_source_rgba(cr, bc.red, bc.green, bc.blue, bc.alpha * opacity_coef);
}

void dt_gui_gtk_quit()
{
  GtkWidget *win = dt_ui_main_window(darktable.gui->ui);
  dt_gui_add_class(win, "dt_gui_quit");
  gtk_window_set_title(GTK_WINDOW(win), _("closing darktable..."));

  // Write out windows dimension
  dt_gui_gtk_write_config();

  const dt_gui_widgets_t *widgets = &darktable.gui->widgets;
  g_signal_handlers_block_by_func(widgets->left_border,
                                  _draw_borders, GINT_TO_POINTER(DT_UI_BORDER_LEFT));
  g_signal_handlers_block_by_func(widgets->right_border,
                                  _draw_borders, GINT_TO_POINTER(DT_UI_BORDER_RIGHT));
  g_signal_handlers_block_by_func(widgets->top_border,
                                  _draw_borders, GINT_TO_POINTER(DT_UI_BORDER_TOP));
  g_signal_handlers_block_by_func(widgets->bottom_border,
                                  _draw_borders, GINT_TO_POINTER(DT_UI_BORDER_BOTTOM));

  // hide main window
  gtk_widget_hide(dt_ui_main_window(darktable.gui->ui));

  if(darktable.gui->main_loop)
    g_main_loop_quit(darktable.gui->main_loop);
}

static void _quit_callback(dt_action_t *action)
{
  if(darktable.develop && dt_view_get_current() == DT_VIEW_DARKROOM)
  {
    dt_dev_write_history(darktable.develop);
    if(!dt_check_gimpmode("file"))
      dt_image_write_sidecar_file(darktable.develop->image_storage.id);
  }

  if(dt_check_gimpmode_ok("file"))
  {
    dt_control_log(_("exporting to GIMP"));
    dt_gui_cursor_set_busy();
    g_usleep(10000);
    dt_gui_process_events();
    darktable.gimp.error = !dt_export_gimp_file(darktable.gimp.imgid);
    dt_gui_cursor_clear_busy();
  }
  dt_control_quit();
}

static gboolean _gui_quit_callback(GtkWidget *widget,
                                   GdkEvent *event,
                                   gpointer user_data)
{
  const dt_view_type_flags_t cv = dt_view_get_current();
  // if we are in lighttable preview mode, then just exit preview instead of closing dt
  if(cv == DT_VIEW_LIGHTTABLE
      && dt_view_lighttable_preview_state(darktable.view_manager))
    dt_view_lighttable_set_preview_state(darktable.view_manager, FALSE, FALSE, FALSE, DT_LIGHTTABLE_CULLING_RESTRICTION_AUTO);
  else
    _quit_callback(NULL);
  return TRUE;
}

void dt_gui_store_last_preset(const char *name)
{
  g_free(darktable.gui->last_preset);
  darktable.gui->last_preset = g_strdup(name);
}

static void _gui_switch_view_key_accel_callback(dt_action_t *action)
{
  dt_ctl_switch_mode_to(action->id);
}

#if defined(GDK_WINDOWING_QUARTZ) || defined(GDK_WINDOWING_MACOS)
/* GTK3's Quartz backend reports Command as MOD2, while GTK4 uses META.
 * Keep the platform mapping here instead of teaching every editable widget
 * about the backend-specific modifier. */
static gboolean _osx_command_modifier(GdkModifierType state)
{
#if GTK_CHECK_VERSION(4, 0, 0)
  const GdkModifierType command = GDK_META_MASK;
#else
  const GdkModifierType command = GDK_MOD2_MASK;
#endif

  return (state & command)
      && !(state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK | GDK_MOD1_MASK));
}

static gboolean _osx_edit_action(GtkWidget *focus,
                                 const guint keyval,
                                 const GdkModifierType state)
{
  if(!_osx_command_modifier(state))
    return FALSE;

  const guint key = gdk_keyval_to_lower(keyval);
#if GTK_CHECK_VERSION(4, 0, 0)
  const char *action = NULL;
  switch(key)
  {
    case GDK_KEY_c: action = "clipboard.copy"; break;
    case GDK_KEY_x: action = "clipboard.cut"; break;
    case GDK_KEY_v: action = "clipboard.paste"; break;
    case GDK_KEY_a: action = "selection.select-all"; break;
    default: return FALSE;
  }

  /* GTK4's GtkText actions are the semantic edit operations.  Activating
   * them on the focused widget keeps IME, selection and clipboard ownership
   * inside GTK instead of synthesizing a Ctrl key event. */
  return gtk_widget_activate_action(focus, action, NULL);
#else
  if(GTK_IS_EDITABLE(focus))
  {
    GtkEditable *editable = GTK_EDITABLE(focus);
    switch(key)
    {
      case GDK_KEY_c: gtk_editable_copy_clipboard(editable); return TRUE;
      case GDK_KEY_x: gtk_editable_cut_clipboard(editable); return TRUE;
      case GDK_KEY_v: gtk_editable_paste_clipboard(editable); return TRUE;
      case GDK_KEY_a: gtk_editable_select_region(editable, 0, -1); return TRUE;
      default: return FALSE;
    }
  }
  else if(GTK_IS_TEXT_VIEW(focus))
  {
    GtkTextView *text_view = GTK_TEXT_VIEW(focus);
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(text_view);
    GtkClipboard *clipboard = gtk_widget_get_clipboard(focus, GDK_SELECTION_CLIPBOARD);
    switch(key)
    {
      case GDK_KEY_c:
        gtk_text_buffer_copy_clipboard(buffer, clipboard);
        return TRUE;
      case GDK_KEY_x:
        gtk_text_buffer_cut_clipboard(buffer, clipboard,
                                      gtk_text_view_get_editable(text_view));
        return TRUE;
      case GDK_KEY_v:
        gtk_text_buffer_paste_clipboard(buffer, clipboard, NULL,
                                        gtk_text_view_get_editable(text_view));
        return TRUE;
      case GDK_KEY_a:
      {
        GtkTextIter start, end;
        gtk_text_buffer_get_bounds(buffer, &start, &end);
        gtk_text_buffer_select_range(buffer, &end, &start);
        return TRUE;
      }
      default: return FALSE;
    }
  }
#endif

  return FALSE;
}

#if GTK_CHECK_VERSION(4, 0, 0)
static gboolean _osx_edit_key_pressed(GtkEventControllerKey *controller,
                                      guint keyval,
                                      guint keycode,
                                      GdkModifierType state,
                                      gpointer user_data)
{
  GtkWidget *window = dt_gui_get_widget(controller);
  GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(window));
  return focus ? _osx_edit_action(focus, keyval, state) : GDK_EVENT_PROPAGATE;
}
#else
static gboolean _osx_edit_key_pressed(GtkWidget *window,
                                      GdkEventKey *event,
                                      gpointer user_data)
{
  GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(window));
  guint keyval;
  GdkModifierType state;
  gdk_event_get_keyval((GdkEvent *)event, &keyval);
  gdk_event_get_state((GdkEvent *)event, &state);
  return focus ? _osx_edit_action(focus, keyval, state) : FALSE;
}
#endif

static void _osx_connect_edit_commands(GtkWindow *window)
{
  if(g_object_get_data(G_OBJECT(window), "dt-osx-edit-commands"))
    return;
  g_object_set_data(G_OBJECT(window), "dt-osx-edit-commands", window);

#if GTK_CHECK_VERSION(4, 0, 0)
  GtkEventController *controller = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(controller, GTK_PHASE_CAPTURE);
  dt_gui_add_controller(GTK_WIDGET(window), controller);
  g_signal_connect(controller, "key-pressed",
                   G_CALLBACK(_osx_edit_key_pressed), NULL);
#else
  g_signal_connect(window, "key-press-event",
                   G_CALLBACK(_osx_edit_key_pressed), NULL);
#endif
}

static gboolean _osx_realize_hook(GSignalInvocationHint *ihint,
                                  guint n_param_values,
                                  const GValue *param_values,
                                  gpointer data)
{
  if(n_param_values > 0)
  {
    GObject *object = g_value_get_object(&param_values[0]);
    if(object && GTK_IS_WINDOW(object))
      _osx_connect_edit_commands(GTK_WINDOW(object));
  }
  return TRUE;
}

static gulong _osx_realize_hook_id;
static guint _osx_realize_signal_id;

static void _osx_init_edit_commands(void)
{
  _osx_realize_signal_id = g_signal_lookup("realize", GTK_TYPE_WIDGET);
  _osx_realize_hook_id = g_signal_add_emission_hook(_osx_realize_signal_id, 0,
                                                     _osx_realize_hook, NULL, NULL);

  GList *windows = gtk_window_list_toplevels();
  for(GList *iter = windows; iter; iter = g_list_next(iter))
    _osx_connect_edit_commands(GTK_WINDOW(iter->data));
  g_list_free(windows);
}

#endif

/* The window-level "key-press-event" bridge above only sees keys in windows
 * that nothing else intercepts first -- dialogs, essentially.  darktable
 * connects dt_shortcut_dispatcher() to the *generic* "event" signal of the
 * main window (and of the darkroom and bauhaus popups), and GTK3 emits
 * "event" before the type-specific signal: a TRUE return there suppresses
 * "key-press-event" entirely.  The dispatcher also forwards the event to the
 * focus widget itself, so an editable in the main window resolves the key
 * long before this file gets a chance at it.  Give the dispatcher an explicit
 * hook so the platform mapping still lives here, and the ordering is
 * deterministic instead of dependent on signal connection order. */
gboolean dt_gui_osx_edit_command(GtkWidget *focus,
                                 GdkEvent *event)
{
#if defined(GDK_WINDOWING_QUARTZ) || defined(GDK_WINDOWING_MACOS)
  if(!focus || dt_gdk_event_get_type(event) != GDK_KEY_PRESS)
    return FALSE;

  return _osx_edit_action(focus, dt_gdk_event_get_keyval(event),
                          dt_gdk_event_get_state(event));
#else
  (void)focus;
  (void)event;
  return FALSE;
#endif
}

#ifdef MAC_INTEGRATION
static gboolean _osx_quit_callback(GtkosxApplication *OSXapp,
                                   gpointer user_data)
{
  GList *windows, *window;
  windows = gtk_window_list_toplevels();
  for(window = windows; window != NULL; window = g_list_next(window))
    if(gtk_window_get_modal(GTK_WINDOW(window->data))
       && gtk_widget_get_visible(GTK_WIDGET(window->data)))
      break;
  if(window == NULL) _quit_callback(NULL);
  g_list_free(windows);
  return TRUE;
}

static gboolean _osx_openfile_callback(GtkosxApplication *OSXapp,
                                       gchar *path,
                                       gpointer user_data)
{
  // when multiple files are dropped on the app icon this callback
  // gets called for each file individually so we don't request to
  // open the darkroom here.
  return dt_is_valid_imgid(dt_load_from_string(path, FALSE, NULL));
}
#endif

dt_gui_session_type_t dt_gui_get_session_type(void)
{
#ifdef GDK_WINDOWING_QUARTZ
  return DT_GUI_SESSION_QUARTZ;
#elif defined(GDK_WINDOWING_WAYLAND)
  GdkDisplay* disp = gdk_display_get_default();
  return G_TYPE_CHECK_INSTANCE_TYPE(disp, GDK_TYPE_WAYLAND_DISPLAY)
    ? DT_GUI_SESSION_WAYLAND
    : DT_GUI_SESSION_X11;
#elif defined(GDK_WINDOWING_X11)
  GdkDisplay* disp = gdk_display_get_default();
  return G_TYPE_CHECK_INSTANCE_TYPE(disp, GDK_TYPE_X11_DISPLAY)
    ? DT_GUI_SESSION_X11
    : DT_GUI_SESSION_WAYLAND;
#else
  return DT_GUI_SESSION_UNKNOWN;
#endif
}

// does display server suport windows with server-side decorations (SSD)?
static gboolean _check_ssd_support(void)
{
#ifdef GDK_WINDOWING_WAYLAND
  // servers which support SSD (e.g. Plasma/KWin but not Gnome/Mutter)
  // have xdg-decoration-unstable-v1 protocol in registery
  if(dt_gui_get_session_type() == DT_GUI_SESSION_WAYLAND)
  {
    GdkDisplay* disp = gdk_display_get_default();
    return gdk_wayland_display_query_registry(disp, "zxdg_decoration_manager_v1");
  }
  else
#endif
  {
    // X11, MacOS, and Windows can handle SSD
    return TRUE;
  }
}

static gboolean _configure(GtkWidget *da,
                           GdkEventConfigure *event,
                           const gpointer user_data)
{
#ifndef GDK_WINDOWING_QUARTZ
  dt_configure_ppd_dpi((dt_gui_gtk_t *) user_data);
#endif

  return dt_control_configure(da, event, user_data);
}

// keep the center at least min_center_width wide across all three side
// columns when the window shrinks. _panel_set_side_panel_width only acts while
// a handle is dragged, and a panel's width is a size request, which GTK honors
// at the center's expense: the canvas would disappear.
//
// Shrinks the widest column first, never below min_panel_width, until the
// center fits or every column is at its floor. As in _handle_panel_widths,
// the panels do not grow back: lost panel width can be dragged back, a lost
// canvas cannot
static void _enforce_center_width(void)
{
  if(!g_atomic_int_get(&darktable.gui_running))
    // panels are not laid out yet; allocations would all read 0
    return;

  dt_ui_t *ui = darktable.gui->ui;
  GtkWidget *main_window = ui ? dt_ui_main_window(ui) : NULL;
  if(!main_window) return;

  int app_window_w = 0;
  gtk_window_get_size(GTK_WINDOW(main_window), &app_window_w, NULL);

  int fixed_w = darktable.gui->dpi_factor * dt_conf_get_int("min_center_width");
  if(gtk_widget_get_visible(darktable.gui->widgets.left_border))
    fixed_w += gtk_widget_get_allocated_width(darktable.gui->widgets.left_border);
  if(gtk_widget_get_visible(darktable.gui->widgets.right_border))
    fixed_w += gtk_widget_get_allocated_width(darktable.gui->widgets.right_border);

  const dt_ui_panel_t cols[] =
    { DT_UI_PANEL_LEFT, DT_UI_PANEL_RIGHT, DT_UI_PANEL_FLEXI };
  const int min_w = darktable.gui->dpi_factor * dt_conf_get_int("min_panel_width");

  int w[G_N_ELEMENTS(cols)] = { 0 };
  int total = 0;
  for(size_t i = 0; i < G_N_ELEMENTS(cols); i++)
  {
    GtkWidget *p = ui->panels[cols[i]];
    if(p && gtk_widget_get_visible(p)) w[i] = gtk_widget_get_allocated_width(p);
    total += w[i];
  }

  int excess = total - (app_window_w - fixed_w);
  while(excess > 0)
  {
    int widest = -1;
    for(size_t i = 0; i < G_N_ELEMENTS(cols); i++)
      if(w[i] > min_w && (widest < 0 || w[i] > w[widest])) widest = (int)i;
    if(widest < 0) break;  // every column already at its floor; nothing to give
    const int give = MIN(w[widest] - min_w, excess);
    w[widest] -= give;
    excess -= give;
    dt_ui_panel_set_size(ui, cols[widest], w[widest]);
  }
}

static gboolean _window_configure(GtkWidget *da,
                                  const GdkEvent *event,
                                  gpointer user_data)
{
  static int oldx = 0;
  static int oldy = 0;

  // the window may have been resized, not just moved
  _enforce_center_width();

  // FIXME: On Wayland we always configure as the even->configure x, y
  // are always 0.
  if(oldx != event->configure.x
     || oldy != event->configure.y
     || dt_gui_get_session_type() == DT_GUI_SESSION_WAYLAND)
  {
    // maybe we are on another screen now with > 50% of the area
    dt_colorspaces_set_display_profile(DT_COLORSPACE_DISPLAY);
    oldx = event->configure.x;
    oldy = event->configure.y;
  }

  return FALSE;
}

guint dt_gui_translated_key_state(const GdkEventKey *event)
{
  if(gdk_keyval_to_lower(dt_gdk_event_get_keyval(event)) == gdk_keyval_to_upper(dt_gdk_event_get_keyval(event)) )
  {
    //not an alphabetic character
    //find any modifiers consumed to produce keyval
    guint consumed;
    gdk_keymap_translate_keyboard_state
      (gdk_keymap_get_for_display(gdk_display_get_default()),
       dt_gdk_event_get_keycode(event), dt_gdk_event_get_state(event), event->group,
       NULL, NULL, NULL, &consumed);
    return dt_gdk_event_get_state(event) & ~consumed & gtk_accelerator_get_default_mod_mask();
  }
  else
    return dt_gdk_event_get_state(event) & gtk_accelerator_get_default_mod_mask();
}

static void _button_pressed(GtkGestureSingle *gesture,
                            gint n_press,
                            gdouble x,
                            gdouble y,
                            gpointer user_data)
{
  double pressure = 1.0;
  GdkEvent *event = dt_gui_get_current_event(GTK_EVENT_CONTROLLER(gesture));
  if(event)
  {
    GdkDevice *device = dt_gdk_event_get_source_device(event);
    if(device && gdk_device_get_source(device) == GDK_SOURCE_PEN)
      gdk_event_get_axis(event, GDK_AXIS_PRESSURE, &pressure);
  }
  GtkWidget *w = dt_gui_get_widget(gesture);
  darktable.gui->press_in_snapshot = w == dt_ui_snapshot(darktable.gui->ui);
  // n_press replaces the old GDK_BUTTON_PRESS/GDK_2BUTTON_PRESS/GDK_3BUTTON_PRESS
  // event-type distinction that dt_control_button_pressed() stores
  dt_control_button_pressed(x, y, pressure,
                            gtk_gesture_single_get_current_button(gesture),
                            n_press >= 3 ? GDK_3BUTTON_PRESS
                                         : (n_press == 2 ? GDK_2BUTTON_PRESS : GDK_BUTTON_PRESS),
                            dt_gui_current_state(gesture) & 0xf);
  gtk_widget_grab_focus(w);
  gtk_widget_queue_draw(w);
#if !GTK_CHECK_VERSION(4, 0, 0)
  if(event) gdk_event_free(event);
#endif
}

static void _button_released(GtkGestureSingle *gesture,
                             gint n_press,
                             gdouble x,
                             gdouble y,
                             gpointer user_data)
{
  // the cancel handler re-emits a synthetic release with no button; the old
  // handler never saw one (see the Phase 3 note in gtk.h)
  const guint button = gtk_gesture_single_get_current_button(gesture);
  if(!button) return;

  GtkWidget *w = dt_gui_get_widget(gesture);
  dt_control_button_released(x, y, button, dt_gui_current_state(gesture) & 0xf);
  gtk_widget_queue_draw(w);
}

static void _mouse_moved(GtkEventControllerMotion *controller,
                         gdouble x,
                         gdouble y,
                         dt_gui_gtk_t *gui)
{
  double pressure = 1.0;
  GdkEvent *event = dt_gui_get_current_event(GTK_EVENT_CONTROLLER(controller));
  if(event)
  {
    GdkDevice *device = dt_gdk_event_get_source_device(event);
    if(device && gdk_device_get_source(device) == GDK_SOURCE_PEN)
    {
      gdk_event_get_axis(event, GDK_AXIS_PRESSURE, &pressure);
      gui->have_pen_pressure = pressure != 1.0;
    }
  }
  darktable.gui->pointer_in_snapshot =
    dt_gui_get_widget(controller) == dt_ui_snapshot(darktable.gui->ui);
  dt_control_mouse_moved(x, y, pressure,
                         dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(controller)) & 0xf);
#if !GTK_CHECK_VERSION(4, 0, 0)
  if(event) gdk_event_free(event);
#endif

  dt_ui_t *ui = darktable.gui->ui;
  if(ui)
  {
    const gboolean halo_visible =
      (ui->flexi_halo[0] && gtk_widget_get_visible(ui->flexi_halo[0]))
      || (ui->flexi_halo[1] && gtk_widget_get_visible(ui->flexi_halo[1]));
    if(halo_visible
       && (_flexi_canvas_target_active() || _flexi_picker_handle_hovered(x, y)))
    {
      for(int i = 0; i < 2; i++)
        if(ui->flexi_halo[i] && gtk_widget_get_visible(ui->flexi_halo[i]))
          gtk_widget_set_visible(ui->flexi_halo[i], FALSE);
    }
  }
}

/* Feed touch motion to dt_control_mouse_moved() for panning and
 * press-and-drag interactions. See dt_gui_connect_touch_motion(). */
static void _touch_moved(GtkGesture *gesture,
                         gdouble x,
                         gdouble y,
                         gpointer user_data)
{
  (void)user_data;
  const GdkModifierType state =
    dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(gesture)) & 0xf;
  dt_print(DT_DEBUG_INPUT,
           "[touchscreen] motion x=%.1f y=%.1f state=0x%x%s",
           x, y, state, _center_touch_pinching ? " ignored, pinch active" : "");
  if(_center_touch_pinching)
    return;
  dt_control_mouse_moved(x, y, 1.0, (int)state);
}

static void _center_leave(GtkEventControllerMotion *controller,
                          gpointer user_data)
{
  dt_control_mouse_leave();
}

static void _center_enter(GtkEventControllerMotion *controller,
                          gdouble x,
                          gdouble y,
                          gpointer user_data)
{
  dt_control_mouse_enter();
}

static const char* _get_source_name(const int pos)
{
  static const gchar *SOURCE_NAMES[]
    = { "GDK_SOURCE_MOUSE",    "GDK_SOURCE_PEN",
        "GDK_SOURCE_ERASER",   "GDK_SOURCE_CURSOR",
        "GDK_SOURCE_KEYBOARD", "GDK_SOURCE_TOUCHSCREEN",
        "GDK_SOURCE_TOUCHPAD", "GDK_SOURCE_TRACKPOINT",
        "GDK_SOURCE_TABLET_PAD" };
  if(pos >= G_N_ELEMENTS(SOURCE_NAMES))
    return "<UNKNOWN>";
  return SOURCE_NAMES[pos];
}

static const char* _get_mode_name(const int pos)
{
  static const gchar *MODE_NAMES[] = { "GDK_MODE_DISABLED", "GDK_MODE_SCREEN",
                                       "GDK_MODE_WINDOW" };
  if(pos >= G_N_ELEMENTS(MODE_NAMES))
    return "<UNKNOWN>";
  return MODE_NAMES[pos];
}

static const char* _get_axis_name(const int pos)
{
  static const gchar *AXIS_NAMES[]
    = { "GDK_AXIS_IGNORE",   "GDK_AXIS_X",      "GDK_AXIS_Y",     "GDK_AXIS_PRESSURE",
        "GDK_AXIS_XTILT",    "GDK_AXIS_YTILT",  "GDK_AXIS_WHEEL", "GDK_AXIS_DISTANCE",
        "GDK_AXIS_ROTATION", "GDK_AXIS_SLIDER", "GDK_AXIS_LAST" };
  if(pos >= G_N_ELEMENTS(AXIS_NAMES))
    return "<UNKNOWN>";
  return AXIS_NAMES[pos];
}

void dt_open_url(const char* url)
{
  GError *error = NULL;

#ifdef __APPLE__
  const gboolean uri_success = dt_osx_open_url(url);
#else
  GtkWidget *win = dt_ui_main_window(darktable.gui->ui);

  // TODO: call the web browser directly so that file:// style base for local installs works
  // GTK4: gtk_show_uri_on_window() is gone (use gtk_show_uri()); this
  // whole helper is GTK3-only until then.
  const gboolean uri_success = gtk_show_uri_on_window(GTK_WINDOW(win),
                                                      url,
                                                      gtk_get_current_event_time(),
                                                      &error);
#endif

  if(uri_success)
  {
    dt_control_log(_("URL opened in web browser"));
  }
  else
  {
    dt_control_log(_("error while opening URL in web browser"));
    if(error != NULL)
    {
      dt_print(DT_DEBUG_ALWAYS, "unable to read file: %s", error->message);
      g_error_free(error);
    }
  }
}

#ifdef MAC_INTEGRATION
static void _osx_ctl_switch_mode_to(GtkWidget *mi,
                                    gpointer mode)
{
  dt_ctl_switch_mode_to((const char*) mode);
}

static void _osx_add_view_menu_item(GtkWidget* menu,
                                    const char* label,
                                    gpointer mode)
{
  GtkWidget *mi = gtk_menu_item_new_with_label(label);
  gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
  gtk_widget_show(mi);
  g_signal_connect(G_OBJECT(mi), "activate",
                   G_CALLBACK(_osx_ctl_switch_mode_to), mode);
}

static void _open_url(GtkWidget *widget, gpointer url)
{
  dt_open_url((const char *) url);
}
#endif

// This is based on GIMP's implementation:
// https://gitlab.gnome.org/GNOME/gimp/-/blob/master/app/widgets/gimpwidgets-utils.c#L2655
// Set win32 title bar color based on theme (background color).
#ifdef _WIN32
static void _window_set_titlebar_color_callback(GtkWidget *widget)
{
  GdkWindow *window = gtk_widget_get_window(widget);
  if(window)
  {
    GtkStyleContext *style = gtk_widget_get_style_context(widget);
    if(style)
    {
      GdkRGBA *bg_color = NULL;
      gtk_style_context_get(style, gtk_widget_get_state_flags(widget),
                            GTK_STYLE_PROPERTY_BACKGROUND_COLOR, &bg_color, NULL);
      if(bg_color)
      {
        HWND hwnd = (HWND)gdk_win32_window_get_handle(window);
        if(hwnd)
        {
          // attempt to set the title bar color to theme's background color.
          // this is supported starting with Windows 11 Build 22000
          COLORREF titlebar_color = RGB((BYTE)(bg_color->red * 255),
                                        (BYTE)(bg_color->green * 255),
                                        (BYTE)(bg_color->blue * 255));

          HRESULT hr = DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR,
                                             &titlebar_color, sizeof(titlebar_color));
          if(FAILED(hr))
          {
            // if setting title bar color failed,
            // attempt to set it light/dark depending to theme's background color.
            // this is supported starting with Windows 10 version 1809.
            //
            // if the background color is below the threshold (currently 0.5),
            // then we're likely in dark mode
            gboolean use_dark_mode = (bg_color->red   * bg_color->alpha < 0.5 &&
                                      bg_color->green * bg_color->alpha < 0.5 &&
                                      bg_color->blue  * bg_color->alpha < 0.5);

            DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE,
                                  &use_dark_mode, sizeof(use_dark_mode));
          }
        }

        gdk_rgba_free(bg_color);
      }
    }
  }

  g_signal_chain_from_overridden_handler(widget);
}
#endif

void dt_gui_gtk_cleanup(dt_gui_gtk_t *gui)
{
#if defined(GDK_WINDOWING_QUARTZ) || defined(GDK_WINDOWING_MACOS)
  if(_osx_realize_hook_id)
  {
    g_signal_remove_emission_hook(_osx_realize_signal_id, _osx_realize_hook_id);
    _osx_realize_hook_id = 0;
  }
#endif
  if(gui->tooltip_css_provider)
  {
#if GTK_CHECK_VERSION(4, 0, 0)
    gtk_style_context_remove_provider_for_display
      (gdk_display_get_default(), GTK_STYLE_PROVIDER(gui->tooltip_css_provider));
#else
    gtk_style_context_remove_provider_for_screen
      (gdk_screen_get_default(), GTK_STYLE_PROVIDER(gui->tooltip_css_provider));
#endif
    g_clear_object(&gui->tooltip_css_provider);
  }
  if(_flexi_occlusion_idle)
  {
    g_source_remove(_flexi_occlusion_idle);
    _flexi_occlusion_idle = 0;
  }
  g_clear_pointer(&gui->last_preset, g_free);
}

int dt_gui_theme_init(dt_gui_gtk_t *gui)
{
  if(gui->gtkrc[0] != '\0')
    return 0;	// avoid duplicate initializatoin
  if(!gui->ui)
    gui->ui = g_malloc0(sizeof(dt_ui_t));

  const char *css_theme = dt_conf_get_string_const("ui_last/theme");
  if(css_theme)
  {
    g_strlcpy(gui->gtkrc, css_theme, sizeof(gui->gtkrc));
  }
  else
    g_snprintf(gui->gtkrc, sizeof(gui->gtkrc), "darktable");
  // actually load the theme
  dt_gui_load_theme(gui->gtkrc);
  return 1;
}

int dt_gui_gtk_init(dt_gui_gtk_t *gui)
{
  // force gtk3 to use normal scroll bars instead of the popup
  // thing. they get in the way of controls the alternative would be
  // to gtk_scrolled_window_set_overlay_scrolling(..., FALSE); every
  // single widget that might have scroll bars
  g_setenv("GTK_OVERLAY_SCROLLING", "0", 0);

  // same for ubuntus overlay-scrollbar-gtk3
  g_setenv("LIBOVERLAY_SCROLLBAR", "0", 0);

  // unset gtk rc from kde:
  char path[PATH_MAX] = { 0 };
  char datadir[PATH_MAX] = { 0 };
  char sharedir[PATH_MAX] = { 0 };
  char configdir[PATH_MAX] = { 0 };

  dt_loc_get_datadir(datadir, sizeof(datadir));
  dt_loc_get_sharedir(sharedir, sizeof(sharedir));
  dt_loc_get_user_config_dir(configdir, sizeof(configdir));

#ifdef _WIN32
  // set win32 title bar color based on theme (background color)
  g_signal_override_class_handler("map", gtk_window_get_type(),
                                  G_CALLBACK(_window_set_titlebar_color_callback));
  g_signal_override_class_handler("style-updated", gtk_window_get_type(),
                                  G_CALLBACK(_window_set_titlebar_color_callback));
#endif

  GtkWidget *widget;
  if(!gui->ui)
    gui->ui = g_malloc0(sizeof(dt_ui_t));
  gui->hide_tooltips = dt_conf_get_bool("ui/hide_tooltips") ? 1 : 0;
  gui->grouping = dt_conf_get_bool("ui_last/grouping");
  gui->expanded_group_id = NO_IMGID;
  gui->show_overlays = dt_conf_get_bool("lighttable/ui/expose_statuses");
  gui->last_preset = NULL;
  gui->have_pen_pressure = FALSE;

  // load the style / theme
  GtkSettings *settings = gtk_settings_get_default();
  g_object_set(G_OBJECT(settings), "gtk-application-prefer-dark-theme", TRUE, (gchar *)0);
  g_object_set(G_OBJECT(settings), "gtk-theme-name", "Adwaita", (gchar *)0);
  g_object_unref(settings);

  // smooth scrolling must be enabled to handle trackpad/touch events
  gui->scroll_mask = GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK;

  // key accelerator that enables scrolling of side panels
  gui->sidebar_scroll_mask = GDK_MOD1_MASK | GDK_CONTROL_MASK;

  // Init focus peaking
  gui->show_focus_peaking = dt_conf_get_bool("ui/show_focus_peaking");

  gui->touchpad_gestures_enabled = dt_conf_get_bool("darkroom/ui/touchpad_gestures");
  DT_CONTROL_SIGNAL_CONNECT(DT_SIGNAL_PREFERENCES_CHANGE,
                            _touchpad_gestures_pref_changed, gui);
  DT_CONTROL_SIGNAL_CONNECT(DT_SIGNAL_PREFERENCES_CHANGE,
                            _display_pref_changed, NULL);

  /* Have the delete event (window close) end the program */
  snprintf(path, sizeof(path), "%s/icons", datadir);
  gtk_icon_theme_append_search_path(gtk_icon_theme_get_default(), path);
  snprintf(path, sizeof(path), "%s/icons", sharedir);
  gtk_icon_theme_append_search_path(gtk_icon_theme_get_default(), path);

  //init overlay colors
  dt_guides_set_overlay_colors();

#if defined(GDK_WINDOWING_QUARTZ) || defined(GDK_WINDOWING_MACOS)
  /* Install this before constructing the rest of the UI so dialogs and
   * auxiliary windows created later receive the same semantic edit bridge. */
  _osx_init_edit_commands();
#endif

  // Initializing widgets
  _init_widgets(gui);

#ifdef MAC_INTEGRATION
  GtkosxApplication *OSXApp = g_object_new(GTKOSX_TYPE_APPLICATION, NULL);

  // View menu
  GtkWidget *view_root_menu = gtk_menu_item_new_with_label(C_("menu", "Views"));
  gtk_widget_show(view_root_menu);

  GtkWidget *view_menu = gtk_menu_new();
  _osx_add_view_menu_item(view_menu, C_("menu", "Lighttable"), "lighttable");
  _osx_add_view_menu_item(view_menu, C_("menu", "Darkroom"), "darkroom");

  GtkWidget *sep = gtk_separator_menu_item_new();
  gtk_menu_shell_append(GTK_MENU_SHELL(view_menu), sep);
  gtk_widget_show(sep);

  _osx_add_view_menu_item(view_menu, C_("menu", "Slideshow"), "slideshow");
#ifdef HAVE_MAP
  _osx_add_view_menu_item(view_menu, C_("menu", "Map"), "map");
#endif
  _osx_add_view_menu_item(view_menu, C_("menu", "Print"), "print");
#ifdef HAVE_GPHOTO2
  _osx_add_view_menu_item(view_menu, C_("menu", "Tethering"), "tethering");
#endif

  gtk_menu_item_set_submenu(GTK_MENU_ITEM(view_root_menu), view_menu);

  // Window menu
  GtkWidget *window_root_menu = gtk_menu_item_new_with_label(C_("menu", "Window"));
  gtk_widget_show(window_root_menu);

  GtkWidget *window_menu = gtk_menu_new();
  gtk_widget_show(window_menu);
  gtk_menu_item_set_submenu(GTK_MENU_ITEM(window_root_menu), window_menu);

  // Help menu
  GtkWidget *help_root_menu = gtk_menu_item_new_with_label(C_("menu", "Help"));
  gtk_widget_show(help_root_menu);

  GtkWidget *help_menu = gtk_menu_new();
  GtkWidget *help_manual = gtk_menu_item_new_with_label(C_("menu", "darktable Manual"));
  gtk_menu_shell_append(GTK_MENU_SHELL(help_menu), help_manual);
  gtk_widget_show(help_manual);
  dt_gui_add_help_link(help_manual, "document_root");
  g_signal_connect(G_OBJECT(help_manual), "activate",
                   G_CALLBACK(dt_gui_show_help), help_manual);

  GtkWidget *help_home = gtk_menu_item_new_with_label(C_("menu", "darktable Homepage"));
  gtk_menu_shell_append(GTK_MENU_SHELL(help_menu), help_home);
  gtk_widget_show(help_home);
  g_signal_connect(G_OBJECT(help_home), "activate",
                   G_CALLBACK(_open_url), "https://www.darktable.org");

  gtk_menu_item_set_submenu(GTK_MENU_ITEM(help_root_menu), help_menu);

  // build the menu bar
  GtkWidget *menu_bar = gtk_menu_bar_new();
  gtk_menu_shell_append(GTK_MENU_SHELL(menu_bar), view_root_menu);
  gtk_menu_shell_append(GTK_MENU_SHELL(menu_bar), window_root_menu);
  gtk_menu_shell_append(GTK_MENU_SHELL(menu_bar), help_root_menu);

  // park the menubar inside the (already constructed) main window so
  // gtk-mac-integration finds a real Quartz-backed GtkWindow as the
  // toplevel. the GtkMenuBar widget itself stays hidden — the items
  // are mirrored into the native macOS NSMenu by mac-integration
  GtkWidget *main_vbox = gtk_bin_get_child(GTK_BIN(gui->ui->main_window));
  gtk_box_pack_start(GTK_BOX(main_vbox), menu_bar, FALSE, FALSE, 0);
  gtk_widget_set_no_show_all(menu_bar, TRUE);

  gtkosx_application_set_menu_bar(OSXApp, GTK_MENU_SHELL(menu_bar));

  // Now the application menu (first item)
  // GTK automatically translates the item with index 0 so no need to localize.
  // Furthermore, the application name (darktable) is automatically appended.
  GtkWidget *mi_about = gtk_menu_item_new_with_label("About");
  g_signal_connect(G_OBJECT(mi_about), "activate",
                   G_CALLBACK(darktable_show_about_dialog), NULL);
  gtkosx_application_insert_app_menu_item(OSXApp, mi_about, 0);

  GtkWidget *mi_prefs = gtk_menu_item_new_with_label(C_("menu", "Preferences"));
  g_signal_connect(G_OBJECT(mi_prefs), "activate",
                   G_CALLBACK(dt_gui_preferences_show), NULL);
  gtkosx_application_insert_app_menu_item(OSXApp, mi_prefs, 1);

  gtkosx_application_set_window_menu(OSXApp, GTK_MENU_ITEM(window_root_menu));
  gtkosx_application_set_help_menu(OSXApp, GTK_MENU_ITEM(help_root_menu));

  g_signal_connect_data(G_OBJECT(OSXApp), "NSApplicationBlockTermination",
                        G_CALLBACK(_osx_quit_callback), NULL, NULL, 0);
  g_signal_connect_data(G_OBJECT(OSXApp), "NSApplicationOpenFile",
                        G_CALLBACK(_osx_openfile_callback), NULL, NULL, 0);
#endif

  widget = dt_ui_center(darktable.gui->ui);
  g_signal_connect(G_OBJECT(widget), "configure-event",
                  G_CALLBACK(_configure), gui);
  for(int i = 2; i; i--, widget = dt_ui_snapshot(darktable.gui->ui))
  {
    gtk_widget_add_events(widget,
                          GDK_POINTER_MOTION_MASK | GDK_BUTTON_PRESS_MASK
                          | GDK_BUTTON_RELEASE_MASK | GDK_ENTER_NOTIFY_MASK
                          | GDK_LEAVE_NOTIFY_MASK | GDK_TOUCHPAD_GESTURE_MASK
                          | darktable.gui->scroll_mask);

    g_signal_connect(G_OBJECT(widget), "draw",
                    G_CALLBACK(_draw), NULL);

    // input via controllers (GTK4-compatible; the old motion/button/scroll
    // event signals and the pinch "event" handler are GTK3-only)
    dt_gui_connect_motion(widget, _mouse_moved, _center_enter, _center_leave, gui);
    dt_gui_connect_click(widget, _button_pressed, _button_released, NULL);
    dt_gui_connect_scroll(widget, GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES,
                          _scrolled, NULL);

    dt_gui_connect_pinch(widget, _pinch_event, NULL);
    dt_gui_connect_touch_motion(widget, _touch_moved, gui);
  }

  // TODO: left, right, top, bottom:
  // leave-notify-event

  widget = darktable.gui->scrollbars.vscrollbar;
  g_signal_connect(G_OBJECT(widget), "value-changed",
                   G_CALLBACK(_scrollbar_changed), NULL);

  widget = darktable.gui->scrollbars.hscrollbar;
  g_signal_connect(G_OBJECT(widget), "value-changed",
                   G_CALLBACK(_scrollbar_changed), NULL);

  dt_action_t *pnl = dt_action_section(&darktable.control->actions_global, N_("panels"));
  dt_action_t *ac;
  ac = dt_action_define(pnl, NULL, N_("left"),
                        darktable.gui->widgets.left_border, NULL);
  dt_action_register(ac, NULL, _toggle_panel_accel_callback,
                     GDK_KEY_L, GDK_CONTROL_MASK | GDK_SHIFT_MASK);

  ac = dt_action_define(pnl, NULL, N_("right"),
                        darktable.gui->widgets.right_border, NULL);
  dt_action_register(ac, NULL, _toggle_panel_accel_callback,
                     GDK_KEY_R, GDK_CONTROL_MASK | GDK_SHIFT_MASK);

  ac = dt_action_define(pnl, NULL, N_("top"), darktable.gui->widgets.top_border, NULL);
  dt_action_register(ac, NULL, _toggle_panel_accel_callback,
                     GDK_KEY_T, GDK_CONTROL_MASK | GDK_SHIFT_MASK);

  ac = dt_action_define(pnl, NULL, N_("bottom"),
                        darktable.gui->widgets.bottom_border, NULL);
  dt_action_register(ac, NULL, _toggle_panel_accel_callback,
                     GDK_KEY_B, GDK_CONTROL_MASK | GDK_SHIFT_MASK);

  dt_gui_presets_init();

  widget = dt_ui_center(darktable.gui->ui);
  dt_gui_add_class(widget, "dt_transparent_background");

  // TODO: make this work as: libgnomeui testgnome.c
  /*  GtkContainer *box = GTK_CONTAINER(darktable.gui->widgets.plugins_vbox);
  GtkScrolledWindow *swin = GTK_SCROLLED_WINDOW(darktable.gui->
                                                widgets.right_scrolled_window);
  gtk_container_set_focus_vadjustment (box, gtk_scrolled_window_get_vadjustment (swin));
  */
  // update the profile when the window is moved. resize is already handled in configure()
  widget = dt_ui_main_window(darktable.gui->ui);
  g_signal_connect(G_OBJECT(widget), "configure-event",
                   G_CALLBACK(_window_configure), NULL);
  g_signal_override_class_handler("query-tooltip", gtk_widget_get_type(),
                                  G_CALLBACK(dt_shortcut_tooltip_callback));

  ac = dt_action_section(&darktable.control->actions_global, N_("switch views"));
  dt_action_register(ac, N_("tethering"), _gui_switch_view_key_accel_callback,
                     GDK_KEY_t, 0);
  dt_action_register(ac, N_("lighttable"), _gui_switch_view_key_accel_callback,
                     GDK_KEY_l, 0);
  dt_action_register(ac, N_("darkroom"), _gui_switch_view_key_accel_callback,
                     GDK_KEY_d, 0);
  dt_action_register(ac, N_("map"), _gui_switch_view_key_accel_callback,
                     GDK_KEY_m, 0);
  dt_action_register(ac, N_("slideshow"), _gui_switch_view_key_accel_callback,
                     GDK_KEY_s, 0);
  dt_action_register(ac, NC_("view", "print"), _gui_switch_view_key_accel_callback,
                     GDK_KEY_p, 0);

  // register actions for applying styles via shortcuts
  dt_init_styles_actions();

  // register ctrl-q to quit:
  dt_action_register(&darktable.control->actions_global, N_("quit"),
                     _quit_callback, GDK_KEY_q, GDK_CONTROL_MASK);

  // Full-screen accelerator (no ESC handler here to enable quit-slideshow using ESC)
  dt_action_register(&darktable.control->actions_global, N_("fullscreen"),
                     _fullscreen_key_accel_callback, GDK_KEY_F11, 0);

  // Side-border hide/show
  dt_action_register(pnl, N_("all"), _toggle_side_borders_accel_callback, GDK_KEY_Tab, 0);
  dt_action_register(pnl, N_("collapsing controls"), _panels_controls_accel_callback,
                     GDK_KEY_b, 0);
  // specific top/bottom toggles
  dt_action_register(pnl, N_("header"), _toggle_header_accel_callback,
                     GDK_KEY_h, GDK_CONTROL_MASK);
  dt_action_register(pnl, N_("filmstrip and timeline"), _toggle_filmstrip_accel_callback,
                     GDK_KEY_f, GDK_CONTROL_MASK);
  dt_action_register(pnl, N_("top toolbar"), _toggle_top_tool_accel_callback, 0, 0);
  dt_action_register(pnl, N_("bottom toolbar"), _toggle_bottom_tool_accel_callback, 0, 0);
  dt_action_register(pnl, N_("all top"), _toggle_top_all_accel_callback, 0, 0);
  dt_action_register(pnl, N_("all bottom"), _toggle_bottom_all_accel_callback, 0, 0);

  dt_action_register(&darktable.control->actions_global, N_("toggle tooltip visibility"),
                     _toggle_tooltip_visibility,
                     GDK_KEY_T, GDK_SHIFT_MASK);
  dt_action_register(&darktable.control->actions_global, N_("reinitialise input devices"),
                     dt_shortcuts_reinitialise,
                     GDK_KEY_I, GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_MOD1_MASK);

  DT_CLEAR_GUI_UPDATE();

  // let's try to support pressure sensitive input devices like tablets for mask drawing
  dt_print(DT_DEBUG_INPUT, "[input device] Input devices found:\n");

  GList *input_devices
      = gdk_seat_get_slaves(gdk_display_get_default_seat(gdk_display_get_default()),
                            GDK_SEAT_CAPABILITY_ALL);

  for(GList *l = input_devices; l != NULL; l = g_list_next(l))
  {
    GdkDevice *device = (GdkDevice *)l->data;
    const GdkInputSource source = gdk_device_get_source(device);
    const gint n_axes = (source == GDK_SOURCE_KEYBOARD ? 0 : gdk_device_get_n_axes(device));

    dt_print(DT_DEBUG_INPUT,
             "%s (%s), source: %s, mode: %s, %d axes, %d keys",
             gdk_device_get_name(device),
             (source != GDK_SOURCE_KEYBOARD) && gdk_device_get_has_cursor(device)
             ? "with cursor"
             : "no cursor",
             _get_source_name(source),
             _get_mode_name(gdk_device_get_mode(device)), n_axes,
             source != GDK_SOURCE_KEYBOARD ? gdk_device_get_n_keys(device) : 0);

    for(int i = 0; i < n_axes; i++)
    {
      dt_print(DT_DEBUG_INPUT, "  %s",
               _get_axis_name(gdk_device_get_axis_use(device, i)));
    }
  }
  g_list_free(input_devices);

  // create focus-peaking button
  darktable.gui->focus_peaking_button =
    dtgtk_togglebutton_new_full(dtgtk_cairo_paint_focus_peaking, 0, NULL,
      &(dtgtk_button_config_t){
        .tooltip = _("toggle focus-peaking mode"),
        .clicked_cb = G_CALLBACK(_focuspeaking_switch_button_callback),
      });
  _update_focus_peaking_button();

  // toggle focus peaking everywhere
  ac = dt_action_define(&darktable.control->actions_global, NULL,
                        N_("toggle focus peaking"),
                        darktable.gui->focus_peaking_button, &dt_action_def_toggle);
  dt_shortcut_register(ac, 0, 0, GDK_KEY_f, GDK_CONTROL_MASK | GDK_SHIFT_MASK);

  return 0;
}

void dt_gui_gtk_run(dt_gui_gtk_t *gui)
{
  GtkWidget *widget = dt_ui_center(darktable.gui->ui);
  GtkAllocation allocation;
  gtk_widget_get_allocation(widget, &allocation);

  // need to pre-configure views to avoid crash caused by draw coming
  // before configure-event
  darktable.control->tabborder = 8;
  const int tb = darktable.control->tabborder;
  dt_view_manager_configure(darktable.view_manager,
                            allocation.width - 2 * tb, allocation.height - 2 * tb);
#ifdef MAC_INTEGRATION
  gtkosx_application_ready(g_object_new(GTKOSX_TYPE_APPLICATION, NULL));
#endif
#ifdef GDK_WINDOWING_QUARTZ
  dt_osx_focus_window();
#endif
  /* start the event loop */
  if(dt_control_running())
  {
    g_atomic_int_set(&darktable.gui_running, 1);
    gui->main_loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(gui->main_loop);
    g_main_loop_unref(gui->main_loop);
    gui->main_loop = NULL;
    g_atomic_int_set(&darktable.gui_running, 0);
  }
}

// refactored function to read current ppd, because gtk for osx has
// been unreliable we use the specific function here. Anyway, if
// nothing meaningful is found we default back to 1.0
double dt_get_system_gui_ppd(GtkWidget *widget)
{
  double res = 0.0f;
#ifdef GDK_WINDOWING_QUARTZ
  res = dt_osx_get_ppd();
#else
  res = gtk_widget_get_scale_factor(widget);
#endif
  if((res < 1.0f) || (res > 4.0f))
  {
    dt_print(DT_DEBUG_CONTROL, "[dt_get_system_gui_ppd] can't detect system ppd");
    return 1.0f;
  }
  dt_print(DT_DEBUG_CONTROL, "[dt_get_system_gui_ppd] system ppd is %f", res);
  return res;
}

double dt_get_screen_resolution(GtkWidget *widget)
{
  float screen_dpi = dt_conf_get_float("screen_dpi_overwrite");
  char opt_str[64] = "";
  if(screen_dpi > 0.0)
  {
    strncpy(opt_str, "from the configuration file", sizeof(opt_str));
  }
  else
  {
    screen_dpi = gdk_screen_get_resolution(gtk_widget_get_screen(widget));
    if(screen_dpi < 0.0)
    {
      screen_dpi = 96.0;
      strncpy(opt_str, "(default value)", sizeof(opt_str));
    }
  }
  gdk_screen_set_resolution(gtk_widget_get_screen(widget), screen_dpi);
  dt_print(DT_DEBUG_CONTROL, "[screen resolution] setting the screen resolution to %f dpi %s",
            screen_dpi, opt_str);
  return screen_dpi;
}

void dt_configure_ppd_dpi(dt_gui_gtk_t *gui)
{
  GtkWidget *widget = gui->ui->main_window;

  gui->ppd = gui->ppd_thb = dt_get_system_gui_ppd(widget);
  gui->filter_image = CAIRO_FILTER_GOOD;
  gui->dpi = dt_get_screen_resolution(widget);
  gui->dpi_factor = gui->dpi / DT_UI_DEFAULT_DPI_RESOLUTION;
}

static void _window_active_changed(GtkWindow *window,
                                   GParamSpec *pspec,
                                   gpointer user_data)
{
  gtk_window_set_urgency_hint(window, FALSE);
}


static void _ui_log_button_press_event(GtkGestureSingle *gesture,
                                       gint n_press,
                                       gdouble x,
                                       gdouble y,
                                       const gpointer user_data)
{
  gtk_widget_hide(GTK_WIDGET(user_data));
}

static GtkWidget *_init_outer_border(const gint width,
                                     const gint height,
                                     const gint which)
{
  GtkWidget *widget = gtk_drawing_area_new();
  gtk_widget_set_size_request(widget, width, height);
  dt_gui_add_class(widget, "dt_transparent_background");
  gtk_widget_set_events(widget,
                        GDK_EXPOSURE_MASK | GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK
                        | GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK | GDK_STRUCTURE_MASK
                        | darktable.gui->scroll_mask);
  g_signal_connect(widget, "draw",
                   G_CALLBACK(_draw_borders), GINT_TO_POINTER(which));
  dt_gui_connect_click(widget, _borders_button_pressed, NULL, GINT_TO_POINTER(which));
  gtk_widget_set_name(GTK_WIDGET(widget), "outer-border");
  gtk_widget_show(widget);

  return widget;
}

static void _init_widgets(dt_gui_gtk_t *gui)
{

  GtkWidget *container;
  GtkWidget *widget;

  // Creating the main window
  widget = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  gtk_widget_set_name(widget, "main_window");
  gui->ui->main_window = widget;

#ifdef GDK_WINDOWING_QUARTZ
  dt_osx_setup_dialogs();
#endif

  if(!_check_ssd_support())
  {
    // if must use client-side decoration (CSD), set up custom
    // titlebar which allows for hiding that titlebar in maximized
    // windows when using an extensions such as Unite
    GtkWidget *header_bar = gtk_header_bar_new();
    gtk_header_bar_set_title(GTK_HEADER_BAR(header_bar), "darktable");
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header_bar), TRUE);
    gtk_window_set_titlebar(GTK_WINDOW(widget), header_bar);
    gtk_widget_show(header_bar);
  }

  dt_configure_ppd_dpi(gui);

  gtk_window_set_default_size(GTK_WINDOW(widget),
                              DT_PIXEL_APPLY_DPI(900), DT_PIXEL_APPLY_DPI(500));
  // allows for proper window resizing
  gtk_window_set_type_hint(GTK_WINDOW(widget), GDK_WINDOW_TYPE_HINT_NORMAL);

  gtk_window_set_icon_name(GTK_WINDOW(widget), "darktable");
  gtk_window_set_title(GTK_WINDOW(widget), "darktable");

  g_signal_connect(G_OBJECT(widget), "delete_event",
                   G_CALLBACK(_gui_quit_callback), NULL);
  g_signal_connect(G_OBJECT(widget), "notify::is-active",
                   G_CALLBACK(_window_active_changed), NULL);

  container = widget;

  // Adding the outermost vbox
  widget = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_container_add(GTK_CONTAINER(container), widget);

  /* connect to signal redraw all */
  DT_CONTROL_SIGNAL_CONNECT(DT_SIGNAL_CONTROL_REDRAW_ALL,
                            _ui_widget_redraw_callback, gui->ui->main_window);

  container = widget;

  // Initializing the top border
  gui->widgets.top_border = _init_outer_border(-1, DT_PIXEL_APPLY_DPI(10),
                                               DT_UI_BORDER_TOP);
  gtk_box_pack_start(GTK_BOX(container), gui->widgets.top_border, FALSE, TRUE, 0);

  // Initializing the main table
  _init_main_table(container);

  // Initializing the bottom border
  gui->widgets.bottom_border = _init_outer_border(-1, DT_PIXEL_APPLY_DPI(10),
                                                  DT_UI_BORDER_BOTTOM);
  gtk_box_pack_start(GTK_BOX(container), gui->widgets.bottom_border, FALSE, TRUE, 0);

  dt_gui_apply_theme();
}

static const dt_action_def_t _action_def_focus_tabs;

static void _init_main_table(GtkWidget *container)
{
  GtkWidget *widget;

  // Creating the table
  widget = gtk_grid_new();
  gtk_box_pack_start(GTK_BOX(container), widget, TRUE, TRUE, 0);

  container = widget;

  // Adding the left border
  darktable.gui->widgets.left_border = _init_outer_border(DT_PIXEL_APPLY_DPI(10), -1,
                                                          DT_UI_BORDER_LEFT);
  gtk_grid_attach(GTK_GRID(container), darktable.gui->widgets.left_border,
                 0, 0, 1, 2);

  // Adding the right border
  darktable.gui->widgets.right_border = _init_outer_border(DT_PIXEL_APPLY_DPI(10), -1,
                                                           DT_UI_BORDER_RIGHT);;
  gtk_grid_attach(GTK_GRID(container), darktable.gui->widgets.right_border,
                 4, 0, 1, 2);

  /* initialize the top container */
  _ui_init_panel_top(darktable.gui->ui, container);

  /*
   * initialize the center top/center/bottom
   */
  widget = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_hexpand(GTK_WIDGET(widget), TRUE);
  gtk_widget_set_vexpand(GTK_WIDGET(widget), TRUE);
  gtk_grid_attach(GTK_GRID(container), widget, 2, 1, 1, 1);

  /* initialize the center top panel */
  _ui_init_panel_center_top(darktable.gui->ui, widget);

  // centerrow holds centergrid (the canvas) between the flexi masks panel's two
  // edge hairlines; the panel itself floats over the canvas as an overlay (see
  // the "flexi masks panel" section), so it gets exactly the canvas's own
  // height, with the window's top/bottom bars above and below it.
  GtkWidget *centerrow = dt_gui_hbox();
  gtk_widget_set_vexpand(centerrow, TRUE);
  dt_gui_box_add(widget, dt_gui_expand(centerrow));

  GtkWidget *centergrid = gtk_grid_new();
  gtk_widget_set_vexpand(centergrid, TRUE);
  dt_gui_box_add(centerrow, dt_gui_expand(centergrid));

  /* setup center drawing area */
  GtkWidget *ocda = gtk_overlay_new();
  GtkWidget *cda = gtk_drawing_area_new();
  gtk_widget_set_size_request(cda, DT_PIXEL_APPLY_DPI(50), DT_PIXEL_APPLY_DPI(200));
  gtk_widget_set_hexpand(ocda, TRUE);
  gtk_widget_set_vexpand(ocda, TRUE);
  dt_gui_add_class(cda, "dt_transparent_background");
  gtk_widget_set_can_focus(cda, TRUE);
  darktable.gui->ui->snapshot = gtk_drawing_area_new();
  gtk_widget_set_no_show_all(darktable.gui->ui->snapshot, TRUE);
  GtkWidget *sidebyside = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_pack_start(GTK_BOX(sidebyside), cda, TRUE, TRUE, 0);
  gtk_box_pack_start(GTK_BOX(sidebyside), darktable.gui->ui->snapshot, TRUE, TRUE, 0);
  gtk_box_set_homogeneous(GTK_BOX(sidebyside), TRUE);
  gtk_overlay_add_overlay(GTK_OVERLAY(ocda), sidebyside);

  gtk_grid_attach(GTK_GRID(centergrid), ocda, 0, 0, 1, 1);
  darktable.gui->ui->center = cda;
  darktable.gui->ui->center_base = ocda;

  /* initialize the thumb panel */
  darktable.gui->ui->thumbtable = dt_thumbtable_new();

  /* the log message */
  GtkWidget *eb = gtk_event_box_new();
  darktable.gui->ui->log_msg = gtk_label_new("");
  dt_gui_connect_click(eb, _ui_log_button_press_event, NULL, darktable.gui->ui->log_msg);
  gtk_label_set_ellipsize(GTK_LABEL(darktable.gui->ui->log_msg), PANGO_ELLIPSIZE_MIDDLE);
  dt_gui_add_class(darktable.gui->ui->log_msg, "dt_messages");
  gtk_container_add(GTK_CONTAINER(eb), darktable.gui->ui->log_msg);
  gtk_widget_set_no_show_all(darktable.gui->ui->log_msg, TRUE);
  gtk_widget_set_valign(eb, GTK_ALIGN_END);
  gtk_widget_set_halign(eb, GTK_ALIGN_CENTER);
  gtk_overlay_add_overlay(GTK_OVERLAY(ocda), eb);

  /* the toast message */
  eb = gtk_event_box_new();
  darktable.gui->ui->toast_msg = gtk_label_new("");
  dt_gui_connect_click(eb, _ui_log_button_press_event, NULL, darktable.gui->ui->toast_msg);
  gtk_widget_set_events(eb, darktable.gui->scroll_mask);
  dt_gui_connect_scroll(eb, GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES, _scrolled, NULL);
  gtk_label_set_ellipsize(GTK_LABEL(darktable.gui->ui->toast_msg), PANGO_ELLIPSIZE_MIDDLE);

  PangoAttrList *attrlist = pango_attr_list_new();
  PangoAttribute *attr = pango_attr_font_features_new("tnum");
  pango_attr_list_insert(attrlist, attr);
  gtk_label_set_attributes(GTK_LABEL(darktable.gui->ui->toast_msg), attrlist);
  pango_attr_list_unref(attrlist);

  dt_gui_add_class(darktable.gui->ui->toast_msg, "dt_messages");
  gtk_container_add(GTK_CONTAINER(eb), darktable.gui->ui->toast_msg);
  gtk_widget_set_no_show_all(darktable.gui->ui->toast_msg, TRUE);
  gtk_widget_set_valign(eb, GTK_ALIGN_START);
  gtk_widget_set_halign(eb, GTK_ALIGN_CENTER);
  gtk_overlay_add_overlay(GTK_OVERLAY(ocda), eb);

  /* center should redraw when signal redraw center is raised*/
  DT_CONTROL_SIGNAL_CONNECT(DT_SIGNAL_CONTROL_REDRAW_CENTER, _ui_widget_redraw_callback,
                            darktable.gui->ui->center);

  /* update log message label */
  DT_CONTROL_SIGNAL_CONNECT(DT_SIGNAL_CONTROL_LOG_REDRAW, _ui_log_redraw_callback,
                            darktable.gui->ui->log_msg);

  /* update toast message label */
  DT_CONTROL_SIGNAL_CONNECT(DT_SIGNAL_CONTROL_TOAST_REDRAW, _ui_toast_redraw_callback,
                            darktable.gui->ui->toast_msg);

  // Adding the scrollbars
  GtkWidget *vscrollBar = gtk_scrollbar_new(GTK_ORIENTATION_VERTICAL, NULL);
  GtkWidget *hscrollBar = gtk_scrollbar_new(GTK_ORIENTATION_HORIZONTAL, NULL);

  gtk_grid_attach_next_to(GTK_GRID(centergrid), vscrollBar, ocda, GTK_POS_RIGHT, 1, 1);
  gtk_grid_attach_next_to(GTK_GRID(centergrid), hscrollBar, ocda, GTK_POS_BOTTOM, 1, 1);

  darktable.gui->scrollbars.vscrollbar = vscrollBar;
  darktable.gui->scrollbars.hscrollbar = hscrollBar;

  /* initialize the center bottom panel */
  _ui_init_panel_center_bottom(darktable.gui->ui, widget);

  /* initialize the bottom panel */
  _ui_init_panel_bottom(darktable.gui->ui, container);

  /* initialize  left panel */
  _ui_init_panel_left(darktable.gui->ui, container);

  /* initialize right panel */
  _ui_init_panel_right(darktable.gui->ui, container);

  /* initialize the flexi masks panel (the canvas position): an overlay on the
     canvas, with only its edge hairlines packed into centerrow */
  _ui_init_panel_flexi(darktable.gui->ui, centerrow);

  gtk_widget_show_all(container);

   dt_action_define(&darktable.control->actions_focus, NULL,
                    N_("tabs"), NULL, &_action_def_focus_tabs);
}

void dt_ui_container_swap_left_right(struct dt_ui_t *ui,
                                     const gboolean swap)
{
  if(swap ^ strcmp("left", gtk_widget_get_name(gtk_widget_get_ancestor(*ui->containers, DTGTK_TYPE_SIDE_PANEL))))
    for(GtkWidget **c = ui->containers; c < ui->containers + 3; c++) {GtkWidget *tmp = *c; *c = c[3]; c[3] = tmp;}
}

GtkBox *dt_ui_get_container(const struct dt_ui_t *ui,
                            const dt_ui_container_t c)
{
  return GTK_BOX(ui->containers[c]);
}
void dt_ui_container_add_widget(const dt_ui_t *ui,
                                const dt_ui_container_t c,
                                GtkWidget *w)
{
  g_return_if_fail(GTK_IS_BOX(ui->containers[c]));

  switch(c)
  {
    /* if box is right lets pack at end for nicer alignment */
    case DT_UI_CONTAINER_PANEL_TOP_RIGHT:
    case DT_UI_CONTAINER_PANEL_CENTER_TOP_RIGHT:
    case DT_UI_CONTAINER_PANEL_CENTER_BOTTOM_RIGHT:
      gtk_box_pack_end(GTK_BOX(ui->containers[c]), w, FALSE, FALSE, 0);
      break;

    /* if box is center we want it to fill as much as it can */
    case DT_UI_CONTAINER_PANEL_TOP_CENTER:
    case DT_UI_CONTAINER_PANEL_CENTER_TOP_LEFT:
    case DT_UI_CONTAINER_PANEL_CENTER_TOP_CENTER:
    case DT_UI_CONTAINER_PANEL_CENTER_BOTTOM_CENTER:
    case DT_UI_CONTAINER_PANEL_BOTTOM:
      gtk_box_pack_start(GTK_BOX(ui->containers[c]), w, TRUE, TRUE, 0);
      break;

    default:
    {
      gtk_box_pack_start(GTK_BOX(ui->containers[c]), w, FALSE, FALSE, 0);
    }
    break;
  }
}

void dt_ui_container_focus_widget(const dt_ui_t *ui,
                                  const dt_ui_container_t c,
                                  GtkWidget *w)
{
  g_return_if_fail(GTK_IS_CONTAINER(ui->containers[c]));

  if(GTK_WIDGET(ui->containers[c]) != gtk_widget_get_parent(w)) return;

  gtk_container_set_focus_child(GTK_CONTAINER(ui->containers[c]), w);
  gtk_widget_queue_draw(ui->containers[c]);
}

void dt_ui_container_foreach(const struct dt_ui_t *ui,
                             const dt_ui_container_t c,
                             const GtkCallback callback)
{
  g_return_if_fail(GTK_IS_CONTAINER(ui->containers[c]));
  gtk_container_foreach(GTK_CONTAINER(ui->containers[c]),
                        callback, (gpointer)ui->containers[c]);
}

void dt_ui_container_destroy_children(const struct dt_ui_t *ui,
                                      const dt_ui_container_t c)
{
  dt_gui_container_destroy_children(GTK_CONTAINER(ui->containers[c]));
}

void dt_ui_toggle_panels_visibility(const struct dt_ui_t *ui)
{
  gchar *key = _panels_get_view_path("panel_collaps_state");
  const uint32_t state = dt_conf_get_int(key);

  if(state)
  {
    dt_conf_set_int(key, 0);
  }
  else
  {
    if(!dt_conf_get_bool("collapse_help_shown") &&
       !dt_gui_show_yes_no_dialog(_("collapsing panels"), "",
                                  _("this is the first time you pressed the shortcut\n"
                                    "to collapse all side and top/bottom panels.\n"
                                    "by default this is the TAB key.\n"
                                    "pressing it again will restore the panels.\n\n"
                                    "do you want to collapse all panels now?")))
      return;

    dt_conf_set_bool("collapse_help_shown", TRUE);
    dt_conf_set_int(key, 1);
    ((dt_ui_t *)ui)->flexi_shown_before_tab = !dt_ui_flexi_panel_is_collapsed((dt_ui_t *)ui);
  }

  dt_ui_restore_panels(ui);
  if(state) _flexi_restore_after_tab(ui);
  g_free(key);
}

void dt_ui_notify_user()
{
  if(darktable.gui
     && !gtk_window_is_active(GTK_WINDOW(dt_ui_main_window(darktable.gui->ui))))
  {
    gtk_window_set_urgency_hint(GTK_WINDOW(dt_ui_main_window(darktable.gui->ui)), TRUE);
#ifdef MAC_INTEGRATION
#ifdef GTK_TYPE_OSX_APPLICATION
    gtk_osxapplication_attention_request(g_object_new(GTK_TYPE_OSX_APPLICATION, NULL),
                                         INFO_REQUEST);
#else
    gtkosx_application_attention_request(g_object_new(GTKOSX_TYPE_APPLICATION, NULL),
                                         INFO_REQUEST);
#endif
#endif
  }
}

static void _ui_init_bottom_panel_size(GtkWidget *widget)
{
  gchar *key = _panels_get_panel_path(DT_UI_PANEL_BOTTOM, "_size");
  int s = DT_UI_PANEL_BOTTOM_DEFAULT_SIZE; // default panel size
  if(key && dt_conf_key_exists(key))
    s = CLAMP(dt_conf_get_int(key),
              dt_conf_get_int("min_panel_height"),
              dt_conf_get_int("max_panel_height"));
  gtk_widget_set_size_request(widget, -1, s);

  g_free(key);
}

static void _ui_init_flexi_panel_size(GtkWidget *widget)
{
  if(!widget) return;
  gchar *key = _panels_get_panel_path(DT_UI_PANEL_FLEXI, "_size");
  int s = 300; // default flexi panel size
  if(key && dt_conf_key_exists(key))
    s = CLAMP(dt_conf_get_int(key),
              darktable.gui->dpi_factor * dt_conf_get_int("min_panel_width"),
              darktable.gui->dpi_factor * dt_conf_get_int("max_panel_width"));
  gtk_widget_set_size_request(widget, s, -1);

  g_free(key);
}

void dt_ui_restore_panels(const dt_ui_t *ui)
{
  /* restore bottom panel size */
  _ui_init_bottom_panel_size(ui->panels[DT_UI_PANEL_BOTTOM]);

  /* restore flexi panel size */
  _ui_init_flexi_panel_size(ui->panels[DT_UI_PANEL_FLEXI]);

  /* restore from a previous collapse all panel state if enabled */
  gchar *key = _panels_get_view_path("panel_collaps_state");
  const uint32_t state = dt_conf_get_int(key);
  g_free(key);

  if(state)
  {
    /* hide all panels (we let saved state as it is, to recover them
     * when pressing TAB)*/
    for(int k = 0; k < DT_UI_PANEL_SIZE; k++)
      dt_ui_panel_show(ui, k, FALSE, FALSE);
  }
  else
  {
    /* restore the visible state of panels */
    for(int k = 0; k < DT_UI_PANEL_SIZE; k++)
    {
      // the mask panel's own fold decides if it shows (dt_ui_flexi_panel_set_collapsed),
      // not a stored flag: any panel shown after a collapse-all records all the
      // others as hidden, which would keep its content hidden from then on
      if(k == DT_UI_PANEL_FLEXI)
      {
        dt_ui_panel_show(ui, k, TRUE, FALSE);
        continue;
      }
      key = _panels_get_panel_path(k, "_visible");
      if(dt_conf_key_exists(key))
        dt_ui_panel_show(ui, k, dt_conf_get_bool(key), FALSE);
      else
        dt_ui_panel_show(ui, k, TRUE, TRUE);

      g_free(key);
    }
  }

  // restore the visible state of the collapsing controls
  gint visible = TRUE;
  key = _panels_get_view_path("panels_collapse_controls");
  if(dt_conf_key_exists(key)) visible = dt_conf_get_bool(key);
  dt_conf_set_bool(key, visible);
  g_free(key);

  gtk_widget_set_visible(GTK_WIDGET(darktable.gui->widgets.right_border), visible);
  gtk_widget_set_visible(GTK_WIDGET(darktable.gui->widgets.left_border), visible);
  gtk_widget_set_visible(GTK_WIDGET(darktable.gui->widgets.top_border), visible);
  gtk_widget_set_visible(GTK_WIDGET(darktable.gui->widgets.bottom_border), visible);
}

void dt_ui_update_scrollbars(dt_ui_t *ui)
{
  if(!darktable.gui->scrollbars.visible) return;

  /* update scrollbars for current view */
  const dt_view_t *cv = dt_view_manager_get_current_view(darktable.view_manager);

  DT_ENTER_GUI_UPDATE();
  if(cv->vscroll_size > cv->vscroll_viewport_size)
  {
    gtk_adjustment_configure
      (gtk_range_get_adjustment(GTK_RANGE(darktable.gui->scrollbars.vscrollbar)),
       cv->vscroll_pos, cv->vscroll_lower, cv->vscroll_size, 0,
       cv->vscroll_viewport_size,
       cv->vscroll_viewport_size);
  }

  if(cv->hscroll_size > cv->hscroll_viewport_size)
  {
    gtk_adjustment_configure
      (gtk_range_get_adjustment(GTK_RANGE(darktable.gui->scrollbars.hscrollbar)),
       cv->hscroll_pos, cv->hscroll_lower, cv->hscroll_size, 0,
       cv->hscroll_viewport_size,
       cv->hscroll_viewport_size);
  }
  DT_LEAVE_GUI_UPDATE();

  gtk_widget_set_visible(darktable.gui->scrollbars.vscrollbar,
                         cv->vscroll_size > cv->vscroll_viewport_size);
  gtk_widget_set_visible(darktable.gui->scrollbars.hscrollbar,
                         cv->hscroll_size > cv->hscroll_viewport_size);
}

void dt_ui_scrollbars_show(dt_ui_t *ui,
                           const gboolean show)
{
  darktable.gui->scrollbars.visible = show;

  if(show)
  {
    dt_ui_update_scrollbars(ui);
  }
  else
  {
    gtk_widget_hide(darktable.gui->scrollbars.vscrollbar);
    gtk_widget_hide(darktable.gui->scrollbars.hscrollbar);
  }
}

static void _handle_panel_widths(const dt_ui_panel_t p)
{
  if(!g_atomic_int_get(&darktable.gui_running))
    // we don't want to change panels while the gui isn't fully initialized
    return;

  if(p != DT_UI_PANEL_LEFT && p != DT_UI_PANEL_RIGHT)
    return;

  const dt_ui_panel_t other_panel = p == DT_UI_PANEL_LEFT? DT_UI_PANEL_RIGHT : DT_UI_PANEL_LEFT;

  if(!gtk_widget_get_visible(darktable.gui->ui->panels[other_panel]))
    // the other side panel is hidden, so nothing to do
    return;

  // get the width of the application window
  int app_window_width = 0;
  GtkWidget *main_window = dt_ui_main_window(darktable.gui->ui);
  gtk_window_get_size(GTK_WINDOW(main_window), &app_window_width, NULL);

  // calculate total used width
  int used_w = 0;
  used_w += gtk_widget_get_allocated_width(darktable.gui->ui->panels[other_panel]);

  // width of left and right border
  used_w += gtk_widget_get_allocated_width(darktable.gui->widgets.left_border);
  used_w += gtk_widget_get_allocated_width(darktable.gui->widgets.right_border);

  // calculate width of center column
  const int center_col_w = app_window_width - used_w;

  // the required width of the panel to be shown
  const int required_width = gtk_widget_get_allocated_width(darktable.gui->ui->panels[p]);

  // check if the center column is allowed to shrink by required_width
  const int min_center_width =
    darktable.gui->dpi_factor * dt_conf_get_int("min_center_width");

  if(center_col_w - required_width < min_center_width)
  {
    // the center column gives not enough room for the panel, so we need to shrink
    // at least one of the side panels
    int shrink_width = -1 * (center_col_w - required_width - min_center_width);

    const int min_panel_width =
      darktable.gui->dpi_factor * dt_conf_get_int("min_panel_width");
    const int other_panel_width = gtk_widget_get_allocated_width(darktable.gui->ui->panels[other_panel]);

    // first shrink the other panel, respecting the min_panel_width
    if(other_panel_width > min_panel_width) {
      const int shrink = MIN(other_panel_width - min_panel_width, shrink_width);
      dt_ui_panel_set_size(darktable.gui->ui, other_panel, other_panel_width - shrink);
      shrink_width -= shrink;
    }

    if(shrink_width > 0) {
      // still some size left, try to shrink this panel
      if(required_width > min_panel_width) {
        const int shrink = MIN(required_width - min_panel_width, shrink_width);
        dt_ui_panel_set_size(darktable.gui->ui, p, required_width - shrink);
      }
    }
  }
}

void dt_ui_panel_show(const dt_ui_t *ui,
                      const dt_ui_panel_t p,
                      const gboolean show,
                      const gboolean write)
{
  g_return_if_fail(GTK_IS_WIDGET(ui->panels[p]));

  // for left and right sides, panels are inside a gtkoverlay
  GtkWidget *over_panel = NULL;
  if(p == DT_UI_PANEL_LEFT || p == DT_UI_PANEL_RIGHT || p == DT_UI_PANEL_BOTTOM)
    over_panel = gtk_widget_get_parent(ui->panels[p]);

  if(show)
  {
    gtk_widget_show(ui->panels[p]);
    if(over_panel) gtk_widget_show(over_panel);
    _handle_panel_widths(p);
  }
  else
  {
    gtk_widget_hide(ui->panels[p]);
    if(over_panel) gtk_widget_hide(over_panel);
  }

  if(p == DT_UI_PANEL_LEFT || p == DT_UI_PANEL_RIGHT) _flexi_follow_side_panel(ui, p);

  // force redraw of the border (to be sure the arrow in the right direction)
  if(p == DT_UI_PANEL_TOP || p == DT_UI_PANEL_CENTER_TOP)
    gtk_widget_queue_draw(darktable.gui->widgets.top_border);
  else if(p == DT_UI_PANEL_BOTTOM || p == DT_UI_PANEL_CENTER_BOTTOM)
    gtk_widget_queue_draw(darktable.gui->widgets.bottom_border);
  else if(p == DT_UI_PANEL_LEFT)
    gtk_widget_queue_draw(darktable.gui->widgets.left_border);
  else if(p == DT_UI_PANEL_RIGHT)
    gtk_widget_queue_draw(darktable.gui->widgets.right_border);

  if(write)
  {
    gchar *key;
    if(show)
    {
      // we reset the collaps_panel value if we show a panel
      key = _panels_get_view_path("panel_collaps_state");
      if(dt_conf_get_int(key) != 0)
      {
        dt_conf_set_int(key, 0);
        g_free(key);
        // we ensure that all panels state are recorded as hidden
        for(int k = 0; k < DT_UI_PANEL_SIZE; k++)
        {
          key = _panels_get_panel_path(k, "_visible");
          dt_conf_set_bool(key, FALSE);
          g_free(key);
        }
      }
      else
        g_free(key);
      key = _panels_get_panel_path(p, "_visible");
      dt_conf_set_bool(key, show);
      g_free(key);
    }
    else
    {
      // if it was the last visible panel, we set collaps_panel value instead
      // so collapsing panels after will have an effect
      gboolean collapse = TRUE;
      for(int k = 0; k < DT_UI_PANEL_SIZE; k++)
      {
        if(k != p && dt_ui_panel_visible(ui, k))
        {
          collapse = FALSE;
          break;
        }
      }

      if(collapse)
      {
        key = _panels_get_view_path("panel_collaps_state");
        dt_conf_set_int(key, 1);
        g_free(key);
      }
      else
      {
        key = _panels_get_panel_path(p, "_visible");
        dt_conf_set_bool(key, show);
        g_free(key);
      }
    }
  }
}

gboolean dt_ui_panel_visible(const dt_ui_t *ui,
                             const dt_ui_panel_t p)
{
  g_return_val_if_fail(GTK_IS_WIDGET(ui->panels[p]), FALSE);
  return gtk_widget_get_visible(ui->panels[p]);
}

int dt_ui_panel_get_size(dt_ui_t *ui,
                         const dt_ui_panel_t p)
{
  gchar *key = NULL;

  if(p == DT_UI_PANEL_LEFT
     || p == DT_UI_PANEL_RIGHT
     || p == DT_UI_PANEL_BOTTOM
     || p == DT_UI_PANEL_FLEXI)
  {
    int size = 0;

    key = _panels_get_panel_path(p, "_size");
    if(key && dt_conf_key_exists(key))
    {
      size = dt_conf_get_int(key);
    }
    else // size hasn't been adjusted, so return default sizes
    {
      if(p == DT_UI_PANEL_BOTTOM)
        size = DT_UI_PANEL_BOTTOM_DEFAULT_SIZE;
      else if(p == DT_UI_PANEL_FLEXI)
        size = 300;
    }
    g_free(key);
    return size;
  }
  return -1;
}

void dt_ui_panel_set_size(const dt_ui_t *ui,
                          const dt_ui_panel_t p,
                          const int s)
{
  gchar *key = NULL;

  // this both applies the size AND writes it to conf, so a bad value does not
  // just trip gtk_widget_set_size_request's 'width >= -1' assertion, it comes
  // back on the next launch. Callers here always mean a real pixel size; -1
  // ("natural size") is not something any of them intends. The size also
  // arrives unvalidated from Lua (_panel_set_size_cb in lua/gui.c).
  if(s < 0) return;

  if(p == DT_UI_PANEL_LEFT
     || p == DT_UI_PANEL_RIGHT
     || p == DT_UI_PANEL_BOTTOM
     || p == DT_UI_PANEL_FLEXI)
  {
    if(p == DT_UI_PANEL_BOTTOM)
      gtk_widget_set_size_request(ui->panels[p], -1, s);
    else
      gtk_widget_set_size_request(ui->panels[p], s, -1);
    key = _panels_get_panel_path(p, "_size");
    dt_conf_set_int(key, s);
    g_free(key);
  }
}

gboolean dt_ui_panel_ancestor(const struct dt_ui_t *ui,
                              const dt_ui_panel_t p,
                              GtkWidget *w)
{
  g_return_val_if_fail(GTK_IS_WIDGET(ui->panels[p]), FALSE);
  return gtk_widget_is_ancestor(w, ui->panels[p])
    || gtk_widget_is_ancestor(ui->panels[p], w);
}

GtkWidget *dt_ui_center(const dt_ui_t *ui)
{
  return ui->center;
}
GtkWidget *dt_ui_center_base(const dt_ui_t *ui)
{
  return ui->center_base;
}
GtkWidget *dt_ui_snapshot(const dt_ui_t *ui)
{
  return ui->snapshot;
}

// asks GDK rather than trusting enter and leave: under a GTK grab (a popup, a
// modal popover) the center view's leave goes to the grab widget instead, and
// the ungrab does not replay it once the pointer is elsewhere
gboolean dt_ui_pointer_on_canvas(const dt_ui_t *ui)
{
  if(!ui->center || !gtk_widget_get_realized(ui->center)) return FALSE;

  GdkDevice *pointer =
    gdk_seat_get_pointer(gdk_display_get_default_seat(gtk_widget_get_display(ui->center)));
  GdkWindow *under = pointer ? gdk_device_get_window_at_position(pointer, NULL, NULL) : NULL;
  if(!under) return FALSE;

  GtkWidget *canvas[] = { ui->center, ui->snapshot, ui->flexi_halo[0], ui->flexi_halo[1] };
  for(int i = 0; i < G_N_ELEMENTS(canvas); i++)
    if(canvas[i] && gtk_widget_get_visible(canvas[i])
       && under == gtk_widget_get_window(canvas[i]))
      return TRUE;
  return FALSE;
}
dt_thumbtable_t *dt_ui_thumbtable(const struct dt_ui_t *ui)
{
  return ui->thumbtable;
}
GtkWidget *dt_ui_log_msg(const struct dt_ui_t *ui)
{
  return ui->log_msg;
}
GtkWidget *dt_ui_toast_msg(const struct dt_ui_t *ui)
{
  return ui->toast_msg;
}

GtkWidget *dt_ui_main_window(const dt_ui_t *ui)
{
  return ui->main_window;
}

static GtkWidget *_ui_init_panel_container_top(GtkWidget *container)
{
  GtkWidget *w = gtk_box_new(GTK_ORIENTATION_VERTICAL, DT_UI_PANEL_MODULE_SPACING);
  gtk_box_pack_start(GTK_BOX(container), w, FALSE, FALSE, 0);
  return w;
}

static gboolean _ui_init_panel_container_center_scroll_event(GtkWidget *widget,
                                                             const GdkEventScroll *event)
{
  // just make sure nothing happens unless ctrl-alt are pressed:
  return (((dt_gdk_event_get_state(event) & gtk_accelerator_get_default_mod_mask())
           != darktable.gui->sidebar_scroll_mask)
          != dt_conf_get_bool("darkroom/ui/sidebar_scroll_default"));
  // GTK4: return GDK_EVENT_PROPAGATE/GDK_EVENT_STOP
}

static gboolean _on_drag_motion_drop(GtkWidget *empty, GdkDragContext *dc, const gint x, const gint y, const guint time, const gboolean drop)
{
  GtkWidget *widget = gtk_widget_get_parent(empty);
  if(drop) gtk_widget_set_opacity(gtk_drag_get_source_widget(dc), 1.0);

  gboolean ret = TRUE;
  gpointer last = NULL;
  for(GList *m = gtk_container_get_children(GTK_CONTAINER(widget)); m; m = g_list_delete_link(m, m))
    if(m->data != empty && gtk_widget_get_visible(GTK_WIDGET(m->data))) last = m->data;
  if(last)
    g_signal_emit_by_name(last, "drag-motion", dc, drop ? -1 : x, G_MAXINT, time, &ret);
  else if(dt_view_get_current() == DT_VIEW_DARKROOM)
    gdk_drag_status(dc, 0, time); // don't allow dropping in empty panel on other side
  else if(drop)
  {
    // drop in empty panel; dragged expander handles its own move; pass destination panel in dc
    GtkWidget *src_expander = gtk_widget_get_ancestor
      (gtk_drag_get_source_widget(dc), DTGTK_TYPE_EXPANDER);
    if(src_expander)
      g_signal_emit_by_name(src_expander, "drag-motion", widget, x, y, time, &ret);
  }
  else
    gdk_drag_status(dc, GDK_ACTION_COPY, time);

  return ret;
}

static void _on_drag_leave(GtkWidget *widget, GdkDragContext *dc, const guint time, gpointer user_data)
{
  dtgtk_expander_set_drag_hover(NULL, FALSE, FALSE, time);
}

static gboolean _remove_modules_visibility(const gpointer key,
                                           gpointer value,
                                           gpointer prefix)
{
  return g_str_has_prefix(key, prefix)
         && (g_str_has_suffix(key, "_visible")
          || g_str_has_suffix(key, "_position"));
}

static void _restore_default_modules(GSimpleAction *action,
                                     GVariant *parameter,
                                     gpointer user_data)
{
  const dt_view_t *cv = dt_view_manager_get_current_view(darktable.view_manager);
  gchar *prefix = g_strdup_printf("plugins/%s/", cv->module_name);
  g_hash_table_foreach_remove(darktable.conf->table, _remove_modules_visibility, prefix);
  g_free(prefix);
  dt_ctl_reload_view(cv);
}

static void _toggle_module_visibility(GSimpleAction *action,
                                      GVariant *parameter,
                                      gpointer user_data)
{
  dt_lib_module_t *module = (dt_lib_module_t *)user_data;

  dt_lib_set_visible(module, !dt_lib_is_visible(module));
  dt_ctl_reload_view(dt_view_manager_get_current_view(darktable.view_manager));

  g_simple_action_set_state(action, g_variant_new_boolean(dt_lib_is_visible(module)));
}

static void _add_remove_modules_at_widget(dt_action_t *action,
                                          GtkWidget *parent,
                                          const gint x,
                                          const gint y)
{
  GActionEntry action_entries[] =
  {
    { "restore", _restore_default_modules, NULL, NULL }
  };

  GSimpleActionGroup *action_group = g_simple_action_group_new();
  g_action_map_add_action_entries(G_ACTION_MAP(action_group),
                                  action_entries,
                                  G_N_ELEMENTS(action_entries),
                                  NULL);
  gtk_widget_insert_action_group(darktable.gui->ui->main_window,
                                 "modules",
                                 G_ACTION_GROUP(action_group));
  g_object_unref(action_group);

  const dt_view_type_flags_t cv = dt_view_get_current();
  GMenu *menu = g_menu_new();
  GMenu *section = menu;

  for(const GList *iter = darktable.lib->plugins; iter; iter = iter->next)
  {
    dt_lib_module_t *module = iter->data;
    if(!module->name || dt_masks_gui_is_host_lib(module)) continue;
    const dt_view_type_flags_t mv = module->views(module);
    // the navigation module is not expandable but can be hidden, see
    // _lib_navigation_collapse_callback() in libs/navigation.c
    if((mv & cv || mv & (mv - 1) || mv & DT_VIEW_MULTI) // either current view or supports more than one view
       && (module->expandable(module)
           || module == darktable.lib->proxy.navigation.module))
    {
      gchar *action_name = g_strdup_printf("toggle_%s", module->plugin_name);
      GSimpleAction *item_action = g_simple_action_new_stateful(action_name,
                                                                NULL,
                                                                g_variant_new_boolean(dt_lib_is_visible(module)));
      g_signal_connect(item_action, "activate", G_CALLBACK(_toggle_module_visibility), module);
      g_action_map_add_action(G_ACTION_MAP(action_group), G_ACTION(item_action));

      GMenuItem *item = g_menu_item_new(module->name(module), NULL);
      gchar *detailed_action = g_strdup_printf("modules.%s", action_name);
      g_menu_item_set_detailed_action(item, detailed_action);
      g_menu_append_item(section, item);
      g_object_unref(item);
      g_free(detailed_action);
      g_free(action_name);
    }
  }

  section = g_menu_new();
  g_menu_append_section(menu, NULL, G_MENU_MODEL(section));

  g_menu_append(section, _("restore defaults"), "modules.restore");

  // popup the menu
  //
  // anchor the popover on an ancestor whose allocation does not move
  // when modules are shown or hidden: the widget the click arrived on
  // is the filler box at the end of the panel's module list, so its
  // origin shifts by the height of every module toggled from the menu,
  // dragging the still-open popover with it
  gint ax = x, ay = y;
  GtkWidget *anchor = NULL;

  if(dt_ui_panel_ancestor(darktable.gui->ui, DT_UI_PANEL_LEFT, parent))
    anchor = darktable.gui->ui->panels[DT_UI_PANEL_LEFT];
  else if(dt_ui_panel_ancestor(darktable.gui->ui, DT_UI_PANEL_RIGHT, parent))
    anchor = darktable.gui->ui->panels[DT_UI_PANEL_RIGHT];
  else if(dt_ui_panel_ancestor(darktable.gui->ui, DT_UI_PANEL_FLEXI, parent))
    anchor = darktable.gui->ui->panels[DT_UI_PANEL_FLEXI];

  if(!anchor)
    anchor = gtk_widget_get_ancestor(parent, GTK_TYPE_SCROLLED_WINDOW);

  if(anchor && gtk_widget_translate_coordinates(parent, anchor, x, y, &ax, &ay))
    parent = anchor;
  else
    ax = x, ay = y;

  GtkWidget *popover_menu = dt_gui_popover_menu_from_model(parent, menu);
  g_object_unref(section);
  g_object_unref(menu);
  GdkRectangle rect = { ax, ay, 1, 1 };
  gtk_popover_set_pointing_to(GTK_POPOVER(popover_menu), &rect);
  gtk_popover_popup(GTK_POPOVER(popover_menu));
}

static void _add_remove_modules(dt_action_t *action)
{
  if(!action || !action->target) return;
  _add_remove_modules_at_widget(action, GTK_WIDGET(action->target), 0, 0);
}

static void _side_panel_press(GtkGestureSingle *gesture,
                              gint n_press,
                              gdouble x,
                              gdouble y,
                              gpointer user_data)
{
  // this gesture only serves right clicks; a primary press would be a
  // shortcut-activated toggle/activate effect (see dt_gui_current_button)
  if(dt_gui_current_button(gesture) != GDK_BUTTON_SECONDARY) return;

  _add_remove_modules_at_widget(NULL,
                                dt_gui_get_widget(gesture),
                                (gint)x,
                                (gint)y);
}

static gboolean _side_panel_draw(GtkWidget *widget,
                                 cairo_t *cr,
                                 gpointer user_data)
{
  // in lighttable view, if there are no thumbs displayed in the
  // center view, we have lines to modules which need to be updated as
  // we expand and collapse modules in the side panels
  if(darktable.collection
     && dt_view_get_current() == DT_VIEW_LIGHTTABLE
     && dt_collection_get_count(darktable.collection) == 0)
    gtk_widget_queue_draw(darktable.gui->ui->center);
  return FALSE;
}

#if GTK_CHECK_VERSION(4, 0, 0)
/* GTK4 panel-scroll gating: a BUBBLE controller on the panel's content box
 * decides whether the panel's scrolled window may scroll.  It runs only when
 * the event bubbles up from the background (a child control with its own
 * scroll handling claims the event at TARGET phase first and never reaches
 * this controller); returning PROPAGATE lets the scrolled window's internal
 * controller do the actual scrolling, STOP consumes the scroll just like the
 * GTK3 handler's return TRUE.  See the GTK3 signal handler below. */
static gboolean _panel_center_scroll(GtkEventControllerScroll *controller,
                                     gdouble dx,
                                     gdouble dy,
                                     gpointer user_data)
{
  const GdkModifierType mods =
    dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(controller))
    & gtk_accelerator_get_default_mod_mask();
  return ((mods != darktable.gui->sidebar_scroll_mask)
          != dt_conf_get_bool("darkroom/ui/sidebar_scroll_default"))
    ? GDK_EVENT_STOP : GDK_EVENT_PROPAGATE;
}

/* GTK4 border scroll: forward the scroll over a side border to the panel's
 * scrolled window by scrolling its adjustment directly, honoring the same
 * modifiers/config gate (the GTK3 path forwards the raw event, which the
 * panel's scroll-event handler then gates). */
static gboolean _borders_scrolled_controller(GtkEventControllerScroll *controller,
                                             gdouble dx,
                                             gdouble dy,
                                             gpointer user_data)
{
  GtkWidget *sw = user_data;
  const GdkModifierType mods =
    dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(controller))
    & gtk_accelerator_get_default_mod_mask();
  if(((mods != darktable.gui->sidebar_scroll_mask)
      != dt_conf_get_bool("darkroom/ui/sidebar_scroll_default")))
    return GDK_EVENT_STOP;   // gated away, same as the GTK3 consume

  GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(sw));
  if(adj)
    gtk_adjustment_set_value
      (adj, gtk_adjustment_get_value(adj) + dy * gtk_adjustment_get_step_increment(adj));
  return GDK_EVENT_STOP;
}
#endif

static GtkWidget *_ui_init_panel_container_center(GtkWidget *container,
                                                  const gboolean left)
{
  /* create the scrolled window */
  GtkAdjustment *vadj = gtk_adjustment_new(0, 0, 100, 1, 10, 10);
  GtkWidget *sw = gtk_scrolled_window_new(NULL, GTK_ADJUSTMENT(vadj));
  gtk_widget_set_can_focus(sw, TRUE);
  gtk_scrolled_window_set_placement(GTK_SCROLLED_WINDOW(sw),
                                    left ? GTK_CORNER_TOP_LEFT : GTK_CORNER_TOP_RIGHT);
  gtk_box_pack_start(GTK_BOX(container), sw, TRUE, TRUE, 0);
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw), GTK_POLICY_NEVER,
                                 dt_conf_get_bool("panel_scrollbars_always_visible")
                                 ? GTK_POLICY_ALWAYS
                                 : GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(sw), TRUE);

#if GTK_CHECK_VERSION(4, 0, 0)
  {
    GtkWidget *const border =
      left ? darktable.gui->widgets.right_border : darktable.gui->widgets.left_border;
    GtkEventController *border_scroll =
      gtk_event_controller_scroll_new(border, GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
    dt_gui_add_controller(border, border_scroll);
    g_signal_connect(border_scroll, "scroll",
                     G_CALLBACK(_borders_scrolled_controller), sw);
  }
#else
  g_signal_connect(
    G_OBJECT(left ? darktable.gui->widgets.right_border : darktable.gui->widgets.left_border),
    "scroll-event",
    G_CALLBACK(_borders_scrolled),
    sw);

  /* avoid scrolling with wheel, it's distracting (you'll end up over
   * a control, and scroll it's value), only scroll on modifier */
  g_signal_connect(G_OBJECT(sw), "scroll-event",
                   G_CALLBACK(_ui_init_panel_container_center_scroll_event),
                   NULL);
#endif

  /* create the container */
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_name(box, "plugins_vbox_left");
  gtk_container_add(GTK_CONTAINER(sw), box);
#if GTK_CHECK_VERSION(4, 0, 0)
  /* GTK4 panel-scroll gating, see _panel_center_scroll */
  {
    GtkEventController *panel_scroll =
      gtk_event_controller_scroll_new(box, GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
    gtk_event_controller_set_propagation_phase(panel_scroll, GTK_PHASE_BUBBLE);
    dt_gui_add_controller(box, panel_scroll);
    g_signal_connect(panel_scroll, "scroll", G_CALLBACK(_panel_center_scroll), NULL);
  }
#endif
  g_signal_connect_swapped(box, "draw", G_CALLBACK(_side_panel_draw), NULL);

  GtkWidget *empty = gtk_event_box_new();
  gtk_widget_set_tooltip_text(empty, _("right-click to show/hide modules"));
  gtk_box_pack_end(GTK_BOX(box), empty, TRUE, TRUE, 0);
  gtk_drag_dest_set(empty, 0, NULL, 0, GDK_ACTION_COPY);
  g_signal_connect(empty, "drag-motion", G_CALLBACK(_on_drag_motion_drop), GINT_TO_POINTER(FALSE));
  g_signal_connect(empty, "drag-drop", G_CALLBACK(_on_drag_motion_drop), GINT_TO_POINTER(TRUE));
  g_signal_connect(empty, "drag-leave", G_CALLBACK(_on_drag_leave), NULL);
  dt_gui_connect_click_secondary(empty, _side_panel_press, NULL, NULL);
  dt_action_t *ac = dt_action_define(&darktable.control->actions_global, NULL,
                                     N_("show/hide modules"), empty, NULL);
  dt_action_register(ac, NULL, _add_remove_modules, 0, 0);
  return box;
}

static GtkWidget *_ui_init_panel_container_bottom(GtkWidget *container)
{
  GtkWidget *w = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_pack_start(GTK_BOX(container), w, FALSE, FALSE, 0);
  return w;
}

static int panel_drag_start_size = 0;
static gdouble panel_drag_start_x = 0.0;
static gboolean panel_canvas_toast_shown = FALSE;

static void _panel_handle_button_pressed(GtkGestureSingle *gesture,
                                          gint n_press,
                                          gdouble x,
                                          gdouble y,
                                          gpointer user_data)
{
  if(gtk_gesture_single_get_current_button(gesture) != GDK_BUTTON_PRIMARY) return;

  GtkWidget *handle = dt_gui_get_widget(gesture);
  GtkWidget *widget = (GtkWidget *)user_data;

  if(n_press == 2)
  {
    // double-click hides the panel
    darktable.gui->widgets.panel_handle_dragging = FALSE;
    if(strcmp(gtk_widget_get_name(handle), "panel-handle-right") == 0)
      dt_ui_panel_show(darktable.gui->ui, DT_UI_PANEL_RIGHT, FALSE, TRUE);
    else if(strcmp(gtk_widget_get_name(handle), "panel-handle-left") == 0)
      dt_ui_panel_show(darktable.gui->ui, DT_UI_PANEL_LEFT, FALSE, TRUE);
    else if(strcmp(gtk_widget_get_name(handle), "panel-handle-bottom") == 0)
      dt_ui_panel_show(darktable.gui->ui, DT_UI_PANEL_BOTTOM, FALSE, TRUE);
    return;
  }

  {
    const GdkEvent *event = gtk_gesture_get_last_event(GTK_GESTURE(gesture), NULL);
    gdouble root_x = 0, root_y = 0;
    if(event) dt_gui_get_event_coords(event, &root_x, &root_y);
    panel_drag_start_x = root_x;
  }

  if(strcmp(gtk_widget_get_name(handle), "panel-handle-bottom") == 0)
    panel_drag_start_size = gtk_widget_get_allocated_height(widget);
  else
    panel_drag_start_size = gtk_widget_get_allocated_width(widget);

  panel_canvas_toast_shown = FALSE;
  darktable.gui->widgets.panel_handle_dragging = TRUE;
}

static void _panel_handle_button_released(GtkGestureSingle *gesture,
                                          gint n_press,
                                          gdouble x,
                                          gdouble y,
                                          gpointer user_data)
{
  panel_canvas_toast_shown = FALSE;
  darktable.gui->widgets.panel_handle_dragging = FALSE;
}

static void _panel_handle_cursor_set(GtkWidget *handle, const gboolean entering)
{
  // GTK produces a lot of GDK_NOTIFY_ANCESTOR when dragging handle,
  // but we only care about events when enter/leave the drag region.
  if(darktable.gui->widgets.panel_handle_dragging)
    return;

  const gboolean bottom =
    strcmp(gtk_widget_get_name(handle), "panel-handle-bottom") == 0;
  dt_gui_cursor_set(handle,
                    entering ? (bottom ? "ns-resize" : "ew-resize") : NULL,
                    "panel-handle");
}

static void _panel_handle_cursor_enter(GtkEventControllerMotion *controller,
                                       gdouble x,
                                       gdouble y,
                                       gpointer user_data)
{
  _panel_handle_cursor_set(dt_gui_get_widget(controller), TRUE);
}

static void _panel_handle_cursor_leave(GtkEventControllerMotion *controller,
                                       gpointer user_data)
{
  _panel_handle_cursor_set(dt_gui_get_widget(controller), FALSE);
}

// the room an always-on mask panel takes from the center, 0 while it is an overlay
// or out of sight
static int _flexi_column_width(const dt_ui_t *ui)
{
  if(!ui->flexi_column || !ui->flexi_panel_overlay
     || !gtk_widget_get_visible(ui->flexi_panel_overlay))
    return 0;
  return gtk_widget_get_allocated_width(ui->flexi_panel_overlay);
}

static void _panel_set_side_panel_width(GtkWidget *widget, const dt_ui_panel_t panel, const gdouble delta_x)
{
  // get the width of the application window
  int app_window_w = 0;
  GtkWidget *main_window = dt_ui_main_window(darktable.gui->ui);
  gtk_window_get_size(GTK_WINDOW(main_window), &app_window_w, NULL);

  const int min_center_w =
    darktable.gui->dpi_factor * dt_conf_get_int("min_center_width");

  int max_w =
    darktable.gui->dpi_factor * dt_conf_get_int("max_panel_width");
  int used_w = min_center_w;

  // Constraint: window width - center min - other side panels (if visible) - borders
  if(gtk_widget_get_visible(darktable.gui->widgets.left_border))
    used_w += gtk_widget_get_allocated_width(darktable.gui->widgets.left_border);
  if(gtk_widget_get_visible(darktable.gui->widgets.right_border))
    used_w += gtk_widget_get_allocated_width(darktable.gui->widgets.right_border);
  // DT_UI_PANEL_FLEXI is deliberately absent: it is an overlay on the canvas,
  // not a column beside it (see the flexi masks panel section below), so it
  // takes no width from the center and must not be arbitrated against the two
  // that do -- counting it would shrink the budget for a column that does not
  // exist. Always on it does exist, and _flexi_column_width counts it below
  const dt_ui_panel_t side_panels[] = { DT_UI_PANEL_LEFT, DT_UI_PANEL_RIGHT };
  for(size_t i = 0; i < G_N_ELEMENTS(side_panels); i++)
  {
    if(side_panels[i] == panel) continue;
    GtkWidget *p = darktable.gui->ui->panels[side_panels[i]];
    if(p && gtk_widget_get_visible(p))
      used_w += gtk_widget_get_allocated_width(p);
  }

  if(panel != DT_UI_PANEL_FLEXI) used_w += _flexi_column_width(darktable.gui->ui);

  const gboolean canvas_constrained = (app_window_w - used_w < max_w);
  if(canvas_constrained)
    max_w = app_window_w - used_w;

  const int min_w = darktable.gui->dpi_factor * dt_conf_get_int("min_panel_width");
  // the window can be narrower than its panels, making app_window_w - used_w
  // negative, and CLAMP() with high < low returns a nonsense width, which
  // dt_ui_panel_set_size would apply (failing gtk_widget_set_size_request's
  // 'width >= -1' assertion) and save. So the ceiling never falls below the
  // floor: no panel shrinks past min_panel_width
  max_w = MAX(max_w, min_w);

  const int target_w = (int)(panel_drag_start_size + delta_x);
  if(target_w > max_w + (int)DT_PIXEL_APPLY_DPI(2) && canvas_constrained)
  {
    if(!panel_canvas_toast_shown)
    {
      dt_toast_log(_("cannot expand panel: minimum visible canvas size reached"));
      panel_canvas_toast_shown = TRUE;
    }
  }
  else if(target_w <= max_w)
  {
    panel_canvas_toast_shown = FALSE;
  }

  int sx = CLAMP(target_w, min_w, max_w);
  dt_ui_panel_set_size(darktable.gui->ui, panel, sx);
}

static void _panel_handle_motion_callback(GtkEventControllerMotion *controller,
                                          gdouble x,
                                          gdouble y,
                                          const gpointer user_data)
{
  GtkWidget *handle = dt_gui_get_widget(controller);
  GtkWidget *widget = (GtkWidget *)user_data;
  if(darktable.gui->widgets.panel_handle_dragging)
  {
    gdouble root_x = 0, root_y = 0;
    GdkEvent *event = dt_gui_get_current_event(GTK_EVENT_CONTROLLER(controller));
    if(event) dt_gui_get_event_coords(event, &root_x, &root_y);
    const gdouble delta_x = root_x - panel_drag_start_x;

    if(strcmp(gtk_widget_get_name(handle), "panel-handle-right") == 0)
    {
      _panel_set_side_panel_width(widget, DT_UI_PANEL_RIGHT, -delta_x);
    }
    else if(strcmp(gtk_widget_get_name(handle), "panel-handle-left") == 0)
    {
      _panel_set_side_panel_width(widget, DT_UI_PANEL_LEFT, delta_x);
    }
    else if(strcmp(gtk_widget_get_name(handle), "panel-handle-bottom") == 0)
    {
      const gint sy = gtk_widget_get_allocated_height(widget);
      int sx = panel_drag_start_size;
      sx = CLAMP((sy + darktable.gui->widgets.panel_handle_y - y),
                 darktable.gui->dpi_factor * dt_conf_get_int("min_panel_height"),
                 darktable.gui->dpi_factor * dt_conf_get_int("max_panel_height"));
      dt_ui_panel_set_size(darktable.gui->ui, DT_UI_PANEL_BOTTOM, sx);
      gtk_widget_set_size_request(widget, -1, sx);
    }

    gtk_widget_queue_resize(widget);
#if !GTK_CHECK_VERSION(4, 0, 0)
    if(event) gdk_event_free(event);
#endif
  }
}

static void _ui_init_panel_left(dt_ui_t *ui,
                                GtkWidget *container)
{
  GtkWidget *widget;

  /* create left panel main widget and add it to ui */
  darktable.gui->widgets.panel_handle_dragging = FALSE;
  widget = ui->panels[DT_UI_PANEL_LEFT] = dtgtk_side_panel_new();
  gtk_widget_set_name(widget, "left");

  GtkWidget *over = gtk_overlay_new();
  gtk_container_add(GTK_CONTAINER(over), widget);
  // we add a transparent overlay over the modules margins to resize the panel
  GtkWidget *handle = gtk_drawing_area_new();
  gtk_widget_set_halign(handle, GTK_ALIGN_END);
  gtk_widget_set_valign(handle, GTK_ALIGN_FILL);
  gtk_widget_set_size_request(handle, DT_RESIZE_HANDLE_SIZE, -1);
  gtk_overlay_add_overlay(GTK_OVERLAY(over), handle);
  gtk_widget_set_name(GTK_WIDGET(handle), "panel-handle-left");

  dt_gui_connect_click(handle, _panel_handle_button_pressed, _panel_handle_button_released, widget);
  dt_gui_connect_motion(handle, _panel_handle_motion_callback,
                        _panel_handle_cursor_enter, _panel_handle_cursor_leave, widget);
  gtk_widget_show(handle);

  gtk_grid_attach(GTK_GRID(container), over, 1, 1, 1, 1);

  /* add top,center,bottom*/
  container = widget;
  ui->containers[DT_UI_CONTAINER_PANEL_LEFT_TOP] =
    _ui_init_panel_container_top(container);
  ui->containers[DT_UI_CONTAINER_PANEL_LEFT_CENTER] =
    _ui_init_panel_container_center(container, FALSE);
  ui->containers[DT_UI_CONTAINER_PANEL_LEFT_BOTTOM] =
    _ui_init_panel_container_bottom(container);

  /* lets show all widgets */
  gtk_widget_show_all(ui->panels[DT_UI_PANEL_LEFT]);
}

static void _ui_init_panel_right(dt_ui_t *ui,
                                 GtkWidget *container)
{
  GtkWidget *widget;

  /* create left panel main widget and add it to ui */
  darktable.gui->widgets.panel_handle_dragging = FALSE;
  widget = ui->panels[DT_UI_PANEL_RIGHT] = dtgtk_side_panel_new();
  gtk_widget_set_name(widget, "right");

  GtkWidget *over = gtk_overlay_new();
  gtk_container_add(GTK_CONTAINER(over), widget);
  // we add a transparent overlay over the modules margins to resize the panel
  GtkWidget *handle = gtk_drawing_area_new();
  gtk_widget_set_halign(handle, GTK_ALIGN_START);
  gtk_widget_set_valign(handle, GTK_ALIGN_FILL);
  gtk_widget_set_size_request(handle, DT_RESIZE_HANDLE_SIZE, -1);
  gtk_overlay_add_overlay(GTK_OVERLAY(over), handle);
  gtk_widget_set_name(GTK_WIDGET(handle), "panel-handle-right");

  dt_gui_connect_click(handle, _panel_handle_button_pressed, _panel_handle_button_released, widget);
  dt_gui_connect_motion(handle, _panel_handle_motion_callback,
                        _panel_handle_cursor_enter, _panel_handle_cursor_leave, widget);
  gtk_widget_show(handle);

  gtk_grid_attach(GTK_GRID(container), over, 3, 1, 1, 1);

  /* add top,center,bottom*/
  container = widget;
  ui->containers[DT_UI_CONTAINER_PANEL_RIGHT_TOP] =
    _ui_init_panel_container_top(container);
  ui->containers[DT_UI_CONTAINER_PANEL_RIGHT_CENTER] =
    _ui_init_panel_container_center(container, TRUE);
  ui->containers[DT_UI_CONTAINER_PANEL_RIGHT_BOTTOM] =
    _ui_init_panel_container_bottom(container);

  /* lets show all widgets */
  gtk_widget_show_all(ui->panels[DT_UI_PANEL_RIGHT]);
}

// flexi masks panel (see dt_ui_flexi_panel_* in gtk.h): an overlay on the
// canvas (dt_ui_center_base) on one side, with its own resize handle and its
// own width (dt_ui_panel_get_size, DT_UI_PANEL_FLEXI).
//
// An overlay, not a column, so that opening it leaves the image's size, zoom
// and position alone: a column would re-fit the picture being judged each
// time the panel opens. For the same reason it is not one of
// _panel_set_side_panel_width's side_panels[]: it takes no width from the
// center. Only the two 1px hairlines (ui->flexi_sliver) are columns in
// centerrow, marking the edge as live.
//
// Always on (dt_masks_gui_panel_always_on), it is a column too: always on screen
// until the user folds it, so its room is the canvas's to give up once and not
// to lose on every focus change (dt_ui_flexi_panel_update_layout)

// centerrow's left-to-right order: the hairlines bracket the canvas, which
// falls into place between them by elimination.
static void _flexi_dock_reorder(dt_ui_t *ui)
{
  if(!ui->flexi_centerrow) return;
  GtkBox *row = GTK_BOX(ui->flexi_centerrow);

  // an always-on panel is a column too, between its hairline and the canvas: put
  // at its end first, so that the hairline goes outside it
  if(ui->flexi_column && ui->flexi_panel_overlay)
    gtk_box_reorder_child(row, ui->flexi_panel_overlay, ui->flexi_panel_right ? -1 : 0);

  if(ui->flexi_sliver[0]) gtk_box_reorder_child(row, ui->flexi_sliver[0], 0);
  if(ui->flexi_sliver[1]) gtk_box_reorder_child(row, ui->flexi_sliver[1], -1);
}

// a canvas gesture in progress that the halo must not interrupt: holding a
// mouse button down on the canvas (panning, dragging a picker box, handle
// or split line) or drawing a new shape. An armed color picker on its own
// does not suppress the halo: users activate a parametric channel picker,
// hide the panel to see the image, and still need the halo to bring it back
static gboolean _flexi_canvas_op_pending(void)
{
  if(darktable.control && darktable.control->button_down)
    return TRUE;
  const dt_develop_t *dev = darktable.develop;
  if(dev && dev->form_gui
     && (dev->form_gui->creation || dev->form_gui->creation_continuous))
    return TRUE;
  return FALSE;
}

// check if any shape element (a node, an edge, a control point or a whole shape)
// is highlighted on canvas or being actively edited/dragged
static gboolean _flexi_shape_highlighted(void)
{
  const dt_develop_t *dev = darktable.develop;
  if(!dev || !dev->form_gui || !dev->form_visible) return FALSE;
  const dt_masks_form_gui_t *gui = dev->form_gui;

  if(gui->point_selected >= 0 || gui->point_border_selected >= 0
     || gui->point_dragging >= 0 || gui->point_border_dragging >= 0)
    return TRUE;

  if(gui->seg_selected >= 0 || gui->seg_dragging >= 0
     || gui->border_selected || gui->border_toggling)
    return TRUE;

  if(gui->feather_selected >= 0 || gui->feather_dragging >= 0
     || gui->pivot_selected || gui->source_selected
     || gui->source_dragging || gui->source_rotating)
    return TRUE;

  if(gui->form_selected || gui->form_dragging || gui->form_rotating
     || dt_is_valid_maskid(gui->canvas_hover_formid))
    return TRUE;

  return FALSE;
}

// check if a mask element or the focused module's canvas overlay currently
// claims the pointer. While a color picker is active, darkroom.c routes
// canvas events to the picker before masks and module overlays
// (dt_iop_canvas_not_sensitive), so stale hover state there must not block
// the halo
static gboolean _flexi_canvas_target_active(void)
{
  const dt_develop_t *dev = darktable.develop;
  if(!dev || dt_iop_canvas_not_sensitive(dev)) return FALSE;
  if(_flexi_shape_highlighted()) return TRUE;
  dt_iop_module_t *module = dev->gui_module;
  return module && module->canvas_overlay_active && module->canvas_overlay_active(module);
}

// true when an active area color picker has a corner resize handle under
// canvas coordinates (cx, cy), matching views/darkroom.c:button_pressed
static gboolean _flexi_picker_handle_hovered(const float cx, const float cy)
{
  dt_develop_t *dev = darktable.develop;
  if(!dev || !dt_iop_canvas_not_sensitive(dev)) return FALSE;
  const dt_colorpicker_sample_t *sample =
    darktable.lib ? darktable.lib->proxy.colorpicker.primary_sample : NULL;
  if(!sample || sample->size != DT_LIB_COLORPICKER_SIZE_BOX) return FALSE;
  // a deferred area picker starts with a zeroed box until the user drags one
  if(sample->box[2] <= sample->box[0] || sample->box[3] <= sample->box[1]) return FALSE;
  if(!dev->preview_pipe) return FALSE;
  const int procw = dev->preview_pipe->backbuf_width;
  const int proch = dev->preview_pipe->backbuf_height;
  if(procw <= 0 || proch <= 0) return FALSE;

  float zoom_x = 0.0f, zoom_y = 0.0f, zoom_scale = 0.0f;
  dt_dev_get_pointer_zoom_pos(&dev->full, cx, cy, &zoom_x, &zoom_y, &zoom_scale);
  if(zoom_scale <= 0.0f) return FALSE;

  dt_boundingbox_t sbox;
  dt_color_picker_transform_box(dev, 2, sample->box, sbox, TRUE);

  const float handle_px = 6.0f;
  const float hx = handle_px / (procw * zoom_scale);
  const float hy = handle_px / (proch * zoom_scale);
  const float dx0 = fabsf(zoom_x - sbox[0]);
  const float dx1 = fabsf(zoom_x - sbox[2]);
  const float dy0 = fabsf(zoom_y - sbox[1]);
  const float dy1 = fabsf(zoom_y - sbox[3]);
  return MIN(dx0, dx1) < hx && MIN(dy0, dy1) < hy;
}

// the halo has nothing to offer a focused module that cannot be masked
static gboolean _flexi_halo_unwanted(void)
{
  const dt_iop_module_t *module = darktable.develop ? darktable.develop->gui_module : NULL;
  if(!module) return FALSE;
  return !(module->flags() & IOP_FLAGS_SUPPORTS_BLENDING);
}

// clicking a sliver pins the panel open on that side. Like the toolbar button
// and the "blend mask" caption (dt_masks_gui_flexi_inline_collapse_clicked in
// develop/masks_gui_panel_host.c), it never switches the mask on: showing the
// panel is a view action, and the first control the user touches in it
// switches the mask on
static void _flexi_sliver_activate(dt_ui_t *ui, const gboolean right)
{
  dt_ui_flexi_panel_set_side(ui, right);
  // record the side here and not only on the expand below: a relocate of the
  // panel re-applies the stored side (dt_iop_gui_blend_masks_panel_relocate in
  // develop/masks_gui_panel_host.c), which would pull the panel straight back
  // to whichever edge the key still named
  dt_conf_set_bool("plugins/darkroom/blend/masks_panel_side_right", right);

  dt_iop_module_t *module = darktable.develop ? darktable.develop->gui_module : NULL;
  if(module)
  {
    if(!module->expanded)
    {
      const gboolean collapse_others = dt_conf_get_bool("darkroom/ui/single_module");
      dt_iop_gui_set_expanded(module, TRUE, collapse_others);
    }
  }
  dt_ui_flexi_panel_set_collapsed(ui, FALSE, TRUE, TRUE);
}

// click the docked panel's header to fold it away, as the "blend mask" header
// does embedded in a module (see _masks_header_clicked in blend_gui.c). The
// buttons on the header consume their own clicks
static void _flexi_header_pressed(GtkGestureSingle *gesture,
                                  const gint n_press,
                                  const gdouble x,
                                  const gdouble y,
                                  gpointer user_data)
{
  if(n_press != 1
     || gtk_gesture_single_get_current_button(gesture) != GDK_BUTTON_PRIMARY)
    return;
  dt_ui_flexi_panel_set_collapsed(darktable.gui->ui, TRUE, TRUE, TRUE);
}

// set once the pointer has actually moved far enough for the press to be a
// resize rather than a click, so releasing without moving can mean "hide"
// without stealing the drag (see _flexi_handle_released).
static gboolean _flexi_handle_dragged = FALSE;

// claimed whatever the button, so no press on the grip reaches the widgets
// beneath it or the window's shortcut dispatcher
static void _flexi_handle_pressed(GtkGestureSingle *gesture,
                                  const gint n_press,
                                  const gdouble x,
                                  const gdouble y,
                                  GtkWidget *widget)
{
  dt_gui_claim(gesture);
  if(gtk_gesture_single_get_current_button(gesture) != GDK_BUTTON_PRIMARY) return;

  const GdkEvent *event = gtk_gesture_get_last_event(GTK_GESTURE(gesture), NULL);
  gdouble root_x = 0, root_y = 0;
  if(event) dt_gui_get_event_coords(event, &root_x, &root_y);
  panel_drag_start_x = root_x;
  panel_drag_start_size = gtk_widget_get_allocated_width(widget);
  panel_canvas_toast_shown = FALSE;
  darktable.gui->widgets.panel_handle_dragging = TRUE;
  _flexi_handle_dragged = FALSE;
}

// connected as "released" alone: dt_gui_connect_click() would also turn a
// canceled press into a release, which here would read as a click and fold the
// panel away
static void _flexi_handle_released(GtkGestureSingle *gesture,
                                   const gint n_press,
                                   const gdouble x,
                                   const gdouble y,
                                   GtkWidget *widget)
{
  if(gtk_gesture_single_get_current_button(gesture) != GDK_BUTTON_PRIMARY) return;
  panel_canvas_toast_shown = FALSE;
  darktable.gui->widgets.panel_handle_dragging = FALSE;
  // a press that never moved was a click, and a click here hides the panel.
  // Deciding on release rather than press is what lets one control carry
  // both: the drag has already declared itself by then.
  if(!_flexi_handle_dragged)
  {
    // the handle is about to be unmapped with the pointer still inside it,
    // and an unmapped widget is not guaranteed a leave-notify, so put the
    // cursor back here rather than relying on the crossing handler
    dt_control_change_cursor("default");
    dt_ui_flexi_panel_set_collapsed(darktable.gui->ui, TRUE, TRUE, TRUE);
  }
}

static void _flexi_handle_motion(GtkEventControllerMotion *controller,
                                 const gdouble x,
                                 const gdouble y,
                                 GtkWidget *widget)
{
  // a drag lasts as long as the button is held, so read that off the event,
  // not the flag alone: only the release clears the flag, and a release can
  // miss this widget (a grab elsewhere, the panel folding under the pointer).
  // The panel would then resize on a bare hover, with the cursor stuck
  if(darktable.gui->widgets.panel_handle_dragging
     && !(dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(controller)) & GDK_BUTTON1_MASK))
  {
    darktable.gui->widgets.panel_handle_dragging = FALSE;
    // the pointer is over the handle (this is its own motion event), so the
    // cursor the crossing handler could not set on the way in belongs now
    dt_control_change_cursor("ew-resize");
  }

  if(darktable.gui->widgets.panel_handle_dragging)
  {
    gdouble root_x = 0, root_y = 0;
    GdkEvent *event = dt_gui_get_current_event(GTK_EVENT_CONTROLLER(controller));
    if(event) dt_gui_get_event_coords(event, &root_x, &root_y);
#if !GTK_CHECK_VERSION(4, 0, 0)
    if(event) gdk_event_free(event);
#endif
    const gdouble delta_x = root_x - panel_drag_start_x;
    // a few pixels of slop, so the hand shaking on a click does not turn it
    // into a resize (and stop it being read as a click)
    if(fabs(delta_x) > DT_PIXEL_APPLY_DPI(3)) _flexi_handle_dragged = TRUE;
    // the handle sits on the edge facing the canvas: for the left-side
    // flexi panel that's its right edge (dragging right grows it), for the
    // right-side panel it's the left edge (dragging left grows it)
    const gdouble signed_delta = darktable.gui->ui->flexi_panel_right ? -delta_x : delta_x;
    // the left and right panels' width arbitration, which also weighs the
    // window width, the other panels and min_center_width, so that the canvas
    // keeps its room. Same drag start (panel_drag_start_size, set by
    // _flexi_handle_pressed)
    _panel_set_side_panel_width(widget, DT_UI_PANEL_FLEXI, signed_delta);
    gtk_widget_queue_resize(widget);
    // the panel just got wider or narrower, so it covers more or less canvas
    _flexi_report_occlusion(darktable.gui->ui);
  }
}

// a GtkDrawingArea has no CSS gadget, so GTK3 never folds min-width into its
// size request and gtk_widget_get_preferred_width reports 0 whatever the theme
// says. Read the property off the style context instead, and let the caller
// apply it by hand. `fallback` keeps a themeless widget usable rather than
// zero-width, which for a hit target means unreachable.
static int _flexi_css_min_width(GtkWidget *w, const int fallback)
{
  if(!w) return fallback;
  int v = -1;
  gtk_style_context_get(gtk_widget_get_style_context(w),
                        gtk_widget_get_state_flags(w), "min-width", &v, NULL);
  return v > 0 ? v : fallback;
}

static void _flexi_handle_crossing(GtkEventControllerMotion *controller,
                                   const gboolean entering)
{
  // the flexi handle is always a side (left/right) handle, never the
  // bottom one, so it's always the ew-resize cursor -- see
  // _panel_handle_cursor_enter/_leave for the general (left/right/bottom)
  // equivalent used by the other panel handles
  // the arrow drawn on the handle brightens under the pointer, so the crossing
  // has to repaint it (a GtkDrawingArea gets no PRELIGHT state of its own)
  GtkWidget *w = dt_gui_get_widget(controller);
  g_object_set_data(G_OBJECT(w), "flexi-handle-hover", GINT_TO_POINTER(entering));
  gtk_widget_queue_draw(w);

  // leave the cursor alone during a real drag: it carries on outside the handle
  // until the button comes up. A flag set with no button down is stale (see
  // _flexi_handle_motion), and would leave "ew-resize" over the whole canvas
  if(darktable.gui->widgets.panel_handle_dragging)
  {
    if(dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(controller)) & GDK_BUTTON1_MASK)
      return;
    darktable.gui->widgets.panel_handle_dragging = FALSE;
  }
  dt_control_change_cursor(entering ? "ew-resize" : "default");
}

static void _flexi_handle_enter(GtkEventControllerMotion *controller,
                                gdouble x,
                                gdouble y,
                                GtkWidget *widget)
{
  _flexi_handle_crossing(controller, TRUE);
}

static void _flexi_handle_leave(GtkEventControllerMotion *controller,
                                GtkWidget *widget)
{
  _flexi_handle_crossing(controller, FALSE);
}

// TRUE while the handle is a visible grip carrying its fold-away arrow, FALSE
// while it is an invisible strip like the left and right panels' grips: still
// draggable and still clickable, just not painted
static gboolean _flexi_handle_is_shown(void)
{
  return dt_conf_get_bool("plugins/darkroom/masks/show_panel_handle");
}

// the handle is both the resize grip and the panel's fold-away control (a
// click on it collapses, see _flexi_handle_released), so it says
// so: an arrow pointing the way that fold sends the panel, drawn like the view's
// own border expanders (_draw_borders) and like the canvas halo's. Opaque, at
// the theme's own colors: it stands on the image, and a translucent strip there
// reads as a rendering artifact rather than a control.
static gboolean _flexi_handle_draw(GtkWidget *w, cairo_t *cr, gpointer user_data)
{
  dt_ui_t *ui = darktable.gui->ui;
  GtkStyleContext *ctx = gtk_widget_get_style_context(w);
  const int width = gtk_widget_get_allocated_width(w);
  const int height = gtk_widget_get_allocated_height(w);

  // hidden: paint nothing, not even the background. The left and right panels'
  // grips are invisible strips that only the resize cursor announces, and this
  // one is asked to be the same -- a painted band, however thin, is still a band
  // lying over the image.
  if(!_flexi_handle_is_shown()) return FALSE;

  const gboolean hover =
    GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "flexi-handle-hover"));

  // GTK does not put a plain GtkDrawingArea into PRELIGHT on its own, so the
  // ":hover" rule for this handle would never match. Push the state we already
  // track into the context ourselves, inside a save/restore so it does not stick.
  gtk_style_context_save(ctx);
  if(hover)
    gtk_style_context_set_state(ctx,
                                gtk_style_context_get_state(ctx) | GTK_STATE_FLAG_PRELIGHT);
  gtk_render_background(ctx, cr, 0, 0, width, height);

  GdkRGBA fg;
  gtk_style_context_get_color(ctx, gtk_style_context_get_state(ctx), &fg);
  gtk_style_context_restore(ctx);
  gdk_cairo_set_source_rgba(cr, &fg);

  // folding sends the panel back to its own edge, so the arrow points that way:
  // outwards, which is left for a panel docked left. Same convention as
  // _draw_borders -- the arrow shows where the panel is going.
  //
  // half the allocation, so that a margin is left either side and the arrow
  // does not seem to spill over the handle's edge
  const double s = width * 0.5;
  const double cx = width * 0.5, cy = height * 0.5;
  const double dir = ui->flexi_panel_right ? 1.0 : -1.0;
  cairo_move_to(cr, cx - dir * s * 0.5, cy - s);
  cairo_rel_line_to(cr, 0.0, 2 * s);
  cairo_rel_line_to(cr, dir * s, -s);
  cairo_close_path(cr);
  cairo_fill(cr);
  return FALSE;
}

// a scrolled window as the panel's content has it (see the comment where
// _ui_init_panel_flexi makes the outer one), for the split content's too
static GtkWidget *_flexi_scroll_new(void)
{
  GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
  gtk_widget_set_can_focus(scroll, TRUE);
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER,
                                 dt_conf_get_bool("panel_scrollbars_always_visible")
                                 ? GTK_POLICY_ALWAYS
                                 : GTK_POLICY_AUTOMATIC);
#if !GTK_CHECK_VERSION(4, 0, 0)
  g_signal_connect(G_OBJECT(scroll), "scroll-event",
                   G_CALLBACK(_ui_init_panel_container_center_scroll_event), NULL);
#endif
  return scroll;
}

static void _ui_init_panel_flexi(dt_ui_t *ui,
                                 GtkWidget *container)
{
  // dtgtk_side_panel_new(), not a plain GtkBox, so that wide content
  // (gradient sliders) cannot make the panel wider than its size, and the
  // resize handle works: dtgtk_side_panel_get_preferred_width clamps to
  // dt_ui_panel_get_size for widgets named "left", "right" or
  // "masks-docked-panel". The
  // header is the module's "blend mask" header, reparented into
  // ui->flexi_header (dt_iop_gui_blend_masks_panel_relocate)
  GtkWidget *widget = ui->flexi_panel_body = dtgtk_side_panel_new();
  gtk_widget_set_name(widget, "masks-docked-panel");

  // the header sits inside an event box so a click anywhere on it folds
  // the panel away, the way darktable's own module headers take their clicks
  // (see dtgtk_expander_get_header_event_box). The header is the panel's biggest
  // control-free surface, which makes it a far easier target than an icon.
  //
  // Wrapping rather than replacing the box: blend_gui.c reparents its own
  // header into dt_ui_flexi_panel_header()'s return value and packs into it, so
  // that has to stay the GtkBox it already is. The event box has no window of
  // its own to paint, and the icons inside the header keep their own windows, so
  // their clicks are consumed before they ever reach this.
  GtkWidget *hdr_evb = gtk_event_box_new();
  gtk_event_box_set_visible_window(GTK_EVENT_BOX(hdr_evb), FALSE);
  // the panel is framed and headed the way a module is, an #iop-expander
  // holding a #module-header, in the states of a module showing its mask. So
  // whatever a theme, its options or user.css do to modules reaches the panel
  // too: header color, rounded corners, borders. dt_ui_flexi_panel_set_active
  // follows the mask the way dt_module_active follows a module's power button
  GtkWidget *frame = ui->flexi_frame = dt_gui_vbox();
  gtk_widget_set_name(frame, "iop-expander");
  dt_gui_add_class(frame, "dt_module_expanded");
  dt_gui_add_class(frame, "dt_module_focus");
  ui->flexi_header = dt_gui_vbox();
  gtk_widget_set_name(ui->flexi_header, "module-header");
  gtk_container_add(GTK_CONTAINER(hdr_evb), ui->flexi_header);
  // the gesture is invisible, so the header has to say it is there. The buttons
  // sitting in the header keep their own tooltips over their own area.
  gtk_widget_set_tooltip_text(hdr_evb, _("click to hide the mask panel"));
  dt_gui_connect_click(hdr_evb, _flexi_header_pressed, NULL, NULL);
  dt_gui_box_add(frame, hdr_evb);
  gtk_widget_show_all(hdr_evb);

  // scrolled window: gives vertical overflow scrolling like the LEFT/RIGHT
  // panels, and its scroll-event handler makes plain wheel-scroll respect
  // "darkroom/ui/sidebar_scroll_default" the same way theirs does (see
  // _ui_init_panel_container_center) -- without this, a bare wheel scroll
  // over the masks panel would always fall through to whatever slider is
  // under the pointer instead of scrolling the panel, unlike LEFT/RIGHT
  GtkWidget *scroll = _flexi_scroll_new();

  // the handle's row: the scrollable content and the handle beside it, not
  // beside the whole panel, so that the header, which folds the panel on a
  // click (_flexi_header_pressed), keeps the full width and is no part of the
  // grip. No spacing: the image would show through the gap as a seam
  GtkWidget *content_row = ui->flexi_content_row = dt_gui_hbox();
  gtk_widget_set_vexpand(scroll, TRUE);
  dt_gui_box_add(content_row, dt_gui_expand(scroll));
  gtk_widget_set_vexpand(content_row, TRUE);
  dt_gui_box_add(frame, dt_gui_expand(content_row));
  gtk_widget_set_vexpand(frame, TRUE);
  dt_gui_box_add(widget, dt_gui_expand(frame));
  gtk_widget_show(frame);

  ui->flexi_content = dt_gui_vbox();
  gtk_container_add(GTK_CONTAINER(scroll), ui->flexi_content);

  // what an always-on panel says with no module to show (dt_ui_flexi_panel_set_idle).
  // In the header, so that the empty panel keeps a header to carry the frame's
  // rounded corner (a header with nothing in it has no height, and the body's
  // square corner shows instead). Hidden whenever a mask is in the panel
  ui->flexi_idle = gtk_label_new(NULL);
  gtk_label_set_line_wrap(GTK_LABEL(ui->flexi_idle), TRUE);
  gtk_label_set_xalign(GTK_LABEL(ui->flexi_idle), 0.0f);
  dt_gui_add_class(ui->flexi_idle, "dt_masks_idle");
  gtk_widget_set_no_show_all(ui->flexi_idle, TRUE);
  dt_gui_box_add(ui->flexi_header, ui->flexi_idle);
#if GTK_CHECK_VERSION(4, 0, 0)
  /* GTK4 panel-scroll gating, see _panel_center_scroll */
  {
    GtkEventController *panel_scroll =
      gtk_event_controller_scroll_new(ui->flexi_content, GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
    gtk_event_controller_set_propagation_phase(panel_scroll, GTK_PHASE_BUBBLE);
    dt_gui_add_controller(ui->flexi_content, panel_scroll);
    g_signal_connect(panel_scroll, "scroll", G_CALLBACK(_panel_center_scroll), NULL);
  }
#endif

  // the scrollbar appears and disappears with the content's height, and the
  // header's inset follows it (see _flexi_sync_header_scrollbar_pad)
  g_signal_connect(G_OBJECT(content_row), "size-allocate",
                   G_CALLBACK(_flexi_content_row_size_allocate), NULL);

  GtkWidget *over = ui->flexi_panel_overlay = dt_gui_hbox();
  gtk_widget_set_vexpand(widget, TRUE);
  dt_gui_box_add(over, dt_gui_expand(widget));

  GtkWidget *handle = ui->flexi_handle = gtk_drawing_area_new();
  gtk_widget_set_valign(handle, GTK_ALIGN_FILL);
  gtk_widget_set_name(handle, "masks-panel-handle");
  // it does two jobs, and only one of them is guessable from the resize cursor
  gtk_widget_set_tooltip_text(handle, _("drag to resize the mask panel\n"
                                        "click to hide it"));
  g_signal_connect(G_OBJECT(handle), "draw", G_CALLBACK(_flexi_handle_draw), NULL);
  dt_gui_box_add(content_row, handle);
  gtk_widget_set_events(handle,
                        GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK
                        | GDK_ENTER_NOTIFY_MASK
                        | GDK_LEAVE_NOTIFY_MASK | GDK_POINTER_MOTION_MASK);
  GtkGestureSingle *handle_gesture = dt_gui_connect_click(handle, _flexi_handle_pressed, NULL, widget);
  g_signal_connect(handle_gesture, "released", G_CALLBACK(_flexi_handle_released), widget);
  dt_gui_connect_motion(handle, _flexi_handle_motion, _flexi_handle_enter, _flexi_handle_leave,
                        widget);
  dt_ui_flexi_panel_update_handle(ui);
  gtk_widget_show(handle);

  ui->panels[DT_UI_PANEL_FLEXI] = widget;
  const int width = dt_ui_panel_get_size(ui, DT_UI_PANEL_FLEXI);
  gtk_widget_set_size_request(widget, width, -1);

  ui->flexi_panel_right = FALSE;
  _flexi_sync_scrollbar_side(ui);
  ui->flexi_centerrow = container;
  // an overlay on the canvas, a column in centerrow only when always on
  // (dt_ui_flexi_panel_update_layout): showing and hiding it must not re-lay
  // out the center row, or the image would resize every time the panel
  // appeared. It paints its own background for the same reason -- the panel is
  // transparent by design and there is no grid background to show through out
  // here, only the photo (see "#masks-docked-panel.dt_masks_floating").
  if(ui->flexi_panel_body) dt_gui_add_class(ui->flexi_panel_body, "dt_masks_floating");
  _flexi_apply_side_classes(ui);
  gtk_widget_set_halign(over, GTK_ALIGN_START);
  gtk_widget_set_valign(over, GTK_ALIGN_FILL);
  gtk_overlay_add_overlay(GTK_OVERLAY(dt_ui_center_base(ui)), over);
  // whatever width the panel actually ends up with is what it hides from the
  // canvas, so let the allocation itself drive the report rather than trying to
  // predict it at every call site (dt_dev_set_occlusion only records it for
  // the pan clamp and lays nothing out, so this cannot feed back into another
  // allocation)
  g_signal_connect(G_OBJECT(over), "size-allocate",
                   G_CALLBACK(_flexi_overlay_size_allocate), NULL);

  // the edge hairlines, one outside each end of the row, and the bands they
  // grow into over the canvas when the pointer comes near
  ui->flexi_sliver[0] = _flexi_build_sliver(ui, FALSE);
  ui->flexi_sliver[1] = _flexi_build_sliver(ui, TRUE);
  dt_gui_box_add(container, ui->flexi_sliver[0]);
  dt_gui_box_add(container, ui->flexi_sliver[1]);
  ui->flexi_halo[0] = _flexi_build_halo(ui, FALSE);
  ui->flexi_halo[1] = _flexi_build_halo(ui, TRUE);
  _flexi_dock_reorder(ui);

  gtk_widget_show_all(widget);
  gtk_widget_set_no_show_all(over, TRUE);
  gtk_widget_hide(over);
}

// a GtkDrawingArea paints nothing of its own (the resize handles above are the
// precedent, and they are meant to be invisible), so render the style context
// by hand to let darktable.css own the sliver's look -- resting tint and
// :hover. It carries no "mask in use" state (see dt_ui_flexi_panel_set_icon)
static gboolean _flexi_sliver_is_right(dt_ui_t *ui, GtkWidget *w);

// the arrow's width, and half its height. Themed via #masks-halo's min-height so
// it can be tuned without a rebuild, defaulting to the width of the view's own
// outer borders -- which is what sizes the expander arrows this one matches.
static double _flexi_halo_arrow_size(GtkWidget *halo)
{
  int h = -1;
  gtk_style_context_get(gtk_widget_get_style_context(halo),
                        gtk_widget_get_state_flags(halo), "min-height", &h, NULL);
  return h > 0 ? (double)h : (double)DT_PIXEL_APPLY_DPI(10);
}

static gboolean _flexi_sliver_draw(GtkWidget *w, cairo_t *cr, gpointer user_data)
{
  // kept only for its room (see _flexi_slivers_update): the canvas' own margin
  // color, as darkroom.c paints it, so it reads as part of the canvas
  if(!darktable.gui->ui->flexi_has_content)
  {
    dt_gui_gtk_set_source_rgb(cr, DT_GUI_COLOR_DARKROOM_BG);
    cairo_paint(cr);
    return FALSE;
  }

  GtkStyleContext *ctx = gtk_widget_get_style_context(w);
  const int width = gtk_widget_get_allocated_width(w);
  const int height = gtk_widget_get_allocated_height(w);
  gtk_render_background(ctx, cr, 0, 0, width, height);
  gtk_render_frame(ctx, cr, 0, 0, width, height);

  // the halo says what it opens and where: the mask-panel icon above an arrow.
  // The icon is the darkroom toolbar button's, filled when the focused module
  // has a mask and outlined when not. The arrow is the view's panel-expander
  // triangle (as in _draw_borders), pointing inwards: a click brings the
  // panel out from this edge (_flexi_proximity_poll). Not on the 1px
  // hairline, which has no room
  dt_ui_t *ui = darktable.gui->ui;
  const gboolean is_halo = (w == ui->flexi_halo[0] || w == ui->flexi_halo[1]);
  if(is_halo && width > 1)
  {
    if(_flexi_canvas_target_active()) return FALSE;
    const gboolean point_right = !_flexi_sliver_is_right(ui, w);
    const GtkStateFlags state = gtk_style_context_get_state(ctx);

    // both glyphs go to a group first, so they can be outlined as one shape:
    // they sit over the picture, and a light patch there swallows them
    cairo_push_group(cr);

    GdkRGBA fg;
    gtk_style_context_get_color(ctx, state, &fg);
    gdk_cairo_set_source_rgba(cr, &fg);

    // s is the arrow's width and half its height, giving the same 1:2 wedge the
    // border arrows get from their border width. It must NOT be derived from
    // this widget's height: the band runs the whole canvas, so anything scaled
    // off that is enormous.
    const double s = MIN(_flexi_halo_arrow_size(w), width);
    const double icon = MIN(width * 0.72, s * 2.0);
    const double gap = DT_PIXEL_APPLY_DPI(3);
    const double cx = width * 0.5;
    // the pair is centered as a unit, so neither piece drifts off center as the
    // band is re-themed to a different width
    const double top = height * 0.5 - (icon + gap + 2 * s) * 0.5;

    // dtgtk painters save and restore the context themselves (see PREAMBLE /
    // FINISH in paint.c) and draw with the current source, which is already set
    dtgtk_cairo_paint_masks_panel(cr, cx - icon * 0.5, top, icon, icon,
                                  ui->flexi_mask_active ? CPF_SPECIAL_FLAG : CPF_NONE,
                                  NULL);

    const double acy = top + icon + gap + s;
    const double dir = point_right ? 1.0 : -1.0;
    cairo_move_to(cr, cx - dir * s * 0.5, acy - s);
    cairo_rel_line_to(cr, 0.0, 2 * s);
    cairo_rel_line_to(cr, dir * s, -s);
    cairo_close_path(cr);
    cairo_fill(cr);

    cairo_pattern_t *glyphs = cairo_pop_group(cr);

    // the outline is the glyphs dilated by outline-width in eight directions,
    // themed via #masks-halo's outline-color and outline-width (outline-style
    // must not be none, or GTK computes the width as 0)
    GdkRGBA *outline = NULL;
    int ow = 0;
    gtk_style_context_get(ctx, state, "outline-color", &outline, "outline-width", &ow, NULL);
    if(outline && ow > 0 && outline->alpha > 0.0)
    {
      cairo_push_group(cr);
      cairo_set_source_rgb(cr, outline->red, outline->green, outline->blue);
      for(int dy = -1; dy <= 1; dy++)
        for(int dx = -1; dx <= 1; dx++)
        {
          if(!dx && !dy) continue;
          cairo_save(cr);
          cairo_translate(cr, dx * ow, dy * ow);
          cairo_mask(cr, glyphs);
          cairo_restore(cr);
        }
      // painted opaque and faded as a whole, so the overlapping passes do not
      // stack up where they cross
      cairo_pop_group_to_source(cr);
      cairo_paint_with_alpha(cr, outline->alpha);
    }
    if(outline) gdk_rgba_free(outline);

    cairo_set_source(cr, glyphs);
    cairo_paint(cr);
    cairo_pattern_destroy(glyphs);
  }
  return FALSE;
}

// which side this strip is, recovered from the widget rather than tracked: the
// hairline and its halo are interchangeable apart from where they sit, and both
// carry the same handlers.
static gboolean _flexi_sliver_is_right(dt_ui_t *ui, GtkWidget *w)
{
  return w == ui->flexi_sliver[1] || w == ui->flexi_halo[1];
}

static void _flexi_sliver_hint(dt_ui_t *ui, const gboolean right)
{
  dt_iop_module_t *module = darktable.develop ? darktable.develop->gui_module : NULL;
  const char *mname = module ? module->name() : _("blend mask");
  const char *iname = module ? dt_iop_get_instance_name(module) : "";
  gchar *mod_name = (iname && strlen(iname) > 0)
    ? g_strdup_printf("%s (%s)", mname, iname)
    : g_strdup(mname);

  // the hint bar, not a GTK tooltip: a 5px strip is a poor tooltip anchor
  gchar *hint;
  const gboolean this_side_docked =
    !dt_ui_flexi_panel_is_collapsed(ui) && ui->flexi_panel_right == right;
  if(!dt_ui_flexi_panel_is_collapsed(ui) && !this_side_docked)
    // the panel is out on the other edge, and this click brings it across
    hint = g_markup_printf_escaped(_("%s: blend mask panel - click to move it here"), mod_name);
  else if(this_side_docked)
    hint = g_markup_printf_escaped(_("%s: blend mask panel - click to hide"), mod_name);
  else if(ui->flexi_mask_active)
    hint = g_markup_printf_escaped(_("%s: blend mask - %s, click to show the panel here"),
                           mod_name,
                           ui->flexi_mask_label ? ui->flexi_mask_label : _("active"));
  else
    hint = g_markup_printf_escaped(
      _("%s: blend mask - off, click to show the panel here"), mod_name);
  dt_control_hinter_message(hint);
  g_free(mod_name);
  g_free(hint);
}

static void _flexi_sliver_enter(GtkEventControllerMotion *controller,
                                gdouble x,
                                gdouble y,
                                GtkWidget *w)
{
  dt_ui_t *ui = darktable.gui->ui;
  if(!ui->flexi_has_content) return;
  _flexi_sliver_hint(ui, _flexi_sliver_is_right(ui, w));
}

static void _flexi_sliver_leave(GtkEventControllerMotion *controller, GtkWidget *w)
{
  dt_control_hinter_message("");
}

static void _flexi_sliver_pressed(GtkGestureSingle *gesture,
                                  const gint n_press,
                                  const gdouble x,
                                  const gdouble y,
                                  GtkWidget *w)
{
  if(gtk_gesture_single_get_current_button(gesture) != GDK_BUTTON_PRIMARY) return;
  dt_ui_t *ui = darktable.gui->ui;
  if(!ui->flexi_has_content) return;
  dt_gui_claim(gesture);
  const gboolean right = _flexi_sliver_is_right(ui, w);

  // the strip stays put once the panel is docked, so it needs something to do
  // there too: it is a toggle for its own side. Clicking the edge the panel is
  // already pinned to folds it away; clicking either edge otherwise brings it
  // out there.
  if(!dt_ui_flexi_panel_is_collapsed(ui) && ui->flexi_panel_right == right)
    dt_ui_flexi_panel_set_collapsed(ui, TRUE, TRUE, TRUE);
  else
    _flexi_sliver_activate(ui, right);
}

// how wide the band is, which is also how near the pointer must come to
// reveal it, so that it appears under the pointer, never away from it. From
// the CSS (#masks-halo's min-width), read off the style context as
// _flexi_css_min_width does, and applied by _flexi_halo_sync_width. A fallback
// keeps a themeless band reachable
#define FLEXI_HALO_FALLBACK_WIDTH DT_PIXEL_APPLY_DPI(26)

static int _flexi_halo_width(GtkWidget *halo)
{
  return halo ? _flexi_css_min_width(halo, FLEXI_HALO_FALLBACK_WIDTH) : 0;
}

// keep the panel's scrollbar off its resize handle, on the canvas-facing
// edge: on the panel's outer edge, whichever side it is docked on. Under the
// handle, the scrollbar's presses would resize or fold the panel
// (_flexi_handle_released)
static void _flexi_sync_scrollbar_side(dt_ui_t *ui)
{
  if(!ui || !ui->flexi_content) return;
  // get_ancestor, not get_parent: flexi_content is a GtkBox, not
  // GtkScrollable, so its parent is a GtkViewport the scrolled window adds
  GtkWidget *scroll = gtk_widget_get_ancestor(ui->flexi_content, GTK_TYPE_SCROLLED_WINDOW);
  if(!GTK_IS_SCROLLED_WINDOW(scroll)) return;
  // TOP_RIGHT places the child at the top right, which puts the vertical
  // scrollbar on the left; TOP_LEFT is the default, scrollbar on the right
  const GtkCornerType corner = ui->flexi_panel_right ? GTK_CORNER_TOP_LEFT : GTK_CORNER_TOP_RIGHT;
  gtk_scrolled_window_set_placement(GTK_SCROLLED_WINDOW(scroll), corner);
  for(int i = 0; i < 2; i++)
    if(ui->flexi_split_scroll[i])
      gtk_scrolled_window_set_placement(GTK_SCROLLED_WINDOW(ui->flexi_split_scroll[i]), corner);
  _flexi_sync_header_scrollbar_pad(ui);
}

// overlay scrolling is off (dt_gui_gtk_init), so the scrollbar takes width
// from the rows, on the panel's outer edge (_flexi_sync_scrollbar_side), but
// not from the header, which is outside the scroll. Inset the header's outer
// end by the scrollbar's current width, which comes and goes with the
// content's height (policy AUTOMATIC), so it cannot be in the CSS. The
// panel's own insets are there ("handle and content padding")
static void _flexi_sync_header_scrollbar_pad(dt_ui_t *ui)
{
  if(!ui || !ui->flexi_header || !ui->flexi_content) return;
  // split, the header sits above the top half, whose scrollbar is the one
  // that takes width from the rows under it
  GtkWidget *scroll = ui->flexi_split_scroll[0]
                          ? ui->flexi_split_scroll[0]
                          : gtk_widget_get_ancestor(ui->flexi_content, GTK_TYPE_SCROLLED_WINDOW);
  if(!GTK_IS_SCROLLED_WINDOW(scroll)) return;

  GtkWidget *vsb = gtk_scrolled_window_get_vscrollbar(GTK_SCROLLED_WINDOW(scroll));
  const int pad = (vsb && gtk_widget_get_visible(vsb) && gtk_widget_get_child_visible(vsb))
                      ? gtk_widget_get_allocated_width(vsb)
                      : 0;
  // which end of the header faces it is the panel's outer edge, the same
  // question the placement above answers
  const gboolean at_end = ui->flexi_panel_right;

  GList *rows = gtk_container_get_children(GTK_CONTAINER(ui->flexi_header));
  for(GList *r = rows; r; r = g_list_next(r))
  {
    if(!GTK_IS_CONTAINER(r->data)) continue;
    GList *kids = gtk_container_get_children(GTK_CONTAINER(r->data));

    // the outermost visible child on that side, found from the allocations
    // rather than from the packing order: the expander placeholder is at the
    // start when docked left, at the end when docked right
    // (_masks_header_apply_side in develop/masks_gui_panel_host.c)
    GtkWidget *edge = NULL;
    int best = 0;
    for(GList *k = kids; k; k = g_list_next(k))
    {
      GtkWidget *w = k->data;
      if(!gtk_widget_get_visible(w)) continue;
      GtkAllocation a;
      gtk_widget_get_allocation(w, &a);
      const int v = at_end ? a.x + a.width : -a.x;
      if(!edge || v > best)
      {
        edge = w;
        best = v;
      }
    }

    // one pass to set, none to clear first: a clear followed by a set would
    // queue two resizes per allocation and never settle. Setting a margin a
    // widget already has is a no-op in GTK, so a stable value stops the cycle
    for(GList *k = kids; k; k = g_list_next(k))
    {
      GtkWidget *w = k->data;
      const int m = (w == edge) ? pad : 0;
      // both ends every time, so a dock change does not leave the inset it put
      // on the side that is now the inner one
      gtk_widget_set_margin_start(w, at_end ? 0 : m);
      gtk_widget_set_margin_end(w, at_end ? m : 0);
    }
    g_list_free(kids);
  }
  g_list_free(rows);
}

// push the themed width into the size request, which is the only thing a
// GtkDrawingArea actually sizes itself by (see _flexi_halo_width)
static void _flexi_halo_sync_width(dt_ui_t *ui)
{
  if(!ui) return;
  for(int i = 0; i < 2; i++)
    if(ui->flexi_halo[i])
      gtk_widget_set_size_request(ui->flexi_halo[i], _flexi_halo_width(ui->flexi_halo[i]), -1);
}

static GtkWidget *_flexi_build_sliver(dt_ui_t *ui, const gboolean right)
{
  GtkWidget *s = gtk_drawing_area_new();
  gtk_widget_set_name(s, "masks-sliver");
  gtk_widget_set_size_request(s, DT_PIXEL_APPLY_DPI(1), -1);
  gtk_widget_set_valign(s, GTK_ALIGN_FILL);
  gtk_widget_set_events(s, GDK_BUTTON_PRESS_MASK | GDK_ENTER_NOTIFY_MASK
                           | GDK_LEAVE_NOTIFY_MASK);
  g_signal_connect(G_OBJECT(s), "draw", G_CALLBACK(_flexi_sliver_draw), NULL);
  dt_gui_connect_motion(s, NULL, _flexi_sliver_enter, _flexi_sliver_leave, s);
  dt_gui_connect_click(s, _flexi_sliver_pressed, NULL, s);
  gtk_widget_set_no_show_all(s, TRUE);
  gtk_widget_hide(s);
  return s;
}

static void _flexi_halo_motion(GtkEventControllerMotion *controller,
                               gdouble x,
                               gdouble y,
                               gpointer user_data)
{
  dt_ui_t *ui = darktable.gui->ui;
  GtkWidget *w = (GtkWidget *)user_data;
  const gboolean right = _flexi_sliver_is_right(ui, w);
  GtkWidget *center = dt_ui_center(ui);
  if(!center) return;

  gdouble cx = x;
  if(right)
  {
    const int cw = gtk_widget_get_allocated_width(center);
    const int hw = gtk_widget_get_allocated_width(w);
    cx = cw - hw + x;
  }
  gdouble cy = y;

  GdkEvent *event = dt_gui_get_current_event(GTK_EVENT_CONTROLLER(controller));
  double pressure = 1.0;
  if(event)
  {
    GdkDevice *device = dt_gdk_event_get_source_device(event);
    if(device && gdk_device_get_source(device) == GDK_SOURCE_PEN)
    {
      gdk_event_get_axis(event, GDK_AXIS_PRESSURE, &pressure);
      darktable.gui->have_pen_pressure = pressure != 1.0;
    }
  }

  dt_control_mouse_moved(cx, cy, pressure,
                         dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(controller)) & 0xf);
#if !GTK_CHECK_VERSION(4, 0, 0)
  if(event) gdk_event_free(event);
#endif

  if(_flexi_canvas_target_active() || _flexi_picker_handle_hovered(cx, cy))
  {
    gtk_widget_set_visible(w, FALSE);
    dt_control_hinter_message("");
  }
}

// the halo passes its motion on to the canvas, so for the canvas the pointer
// is still on it: entering the halo undoes the canvas leave that comes just
// before, and leaving it, possibly straight off the window edge, is a canvas
// leave. Otherwise an armed shape stays drawn where the halo saw it last
static void _flexi_halo_enter(GtkEventControllerMotion *controller,
                              gdouble x,
                              gdouble y,
                              GtkWidget *w)
{
  dt_control_mouse_enter();
  _flexi_sliver_enter(controller, x, y, w);
}

static void _flexi_halo_leave(GtkEventControllerMotion *controller, GtkWidget *w)
{
  _flexi_sliver_leave(controller, w);
  // hiding the halo yields to the canvas directly beneath it, so the pointer
  // is still on the canvas: only report a canvas leave when crossing off a
  // visible halo
  if(gtk_widget_get_visible(w))
    dt_control_mouse_leave();
}

// the wide band the hairline grows into on approach. An overlay child of the
// canvas, not a column: a column would push the image sideways every time the
// pointer wandered near an edge. Carries the same handlers as the hairline, so
// clicking it toggles the panel, exactly as on the 1px hairline.
static GtkWidget *_flexi_build_halo(dt_ui_t *ui, const gboolean right)
{
  GtkWidget *h = gtk_drawing_area_new();
  gtk_widget_set_name(h, "masks-halo");
  // the gradient has to fade towards the middle of the canvas, so it needs to
  // know which way that is
  dt_gui_add_class(h, right ? "dt_masks_right" : "dt_masks_left");
  // the width comes from #masks-halo's min-width in darktable.css, but a
  // GtkDrawingArea ignores min-width, so it has to be pushed into a size request
  // by hand -- here for the initial state, and again from
  // _flexi_halo_sync_width whenever the docked class changes it
  gtk_widget_set_size_request(h, _flexi_halo_width(h), -1);
  gtk_widget_set_halign(h, right ? GTK_ALIGN_END : GTK_ALIGN_START);
  gtk_widget_set_valign(h, GTK_ALIGN_FILL);
  gtk_widget_set_events(h, GDK_BUTTON_PRESS_MASK | GDK_ENTER_NOTIFY_MASK
                           | GDK_LEAVE_NOTIFY_MASK);
  g_signal_connect(G_OBJECT(h), "draw", G_CALLBACK(_flexi_sliver_draw), NULL);
  dt_gui_connect_motion(h, (GCallback)_flexi_halo_motion, _flexi_halo_enter,
                        _flexi_halo_leave, h);
  dt_gui_connect_click(h, _flexi_sliver_pressed, NULL, h);
  gtk_widget_set_no_show_all(h, TRUE);
  gtk_overlay_add_overlay(GTK_OVERLAY(dt_ui_center_base(ui)), h);
  gtk_widget_hide(h);
  return h;
}

// reveal a halo when the pointer reaches its edge of the canvas, hide it again
// when it leaves. Polled rather than event-driven: the band has to react to a
// pointer that is not over it yet, which no crossing event on it can report.
//
// While it is shown it takes clicks over that strip of canvas, so it stands
// down for an active drag or shape creation (_flexi_canvas_op_pending), for a
// focused module that cannot be masked (_flexi_halo_unwanted), and dynamically
// when a mask shape, module overlay handle or area color picker corner handle
// under the pointer claims the click (_flexi_canvas_target_active,
// _flexi_picker_handle_hovered).
//
// It deliberately does NOT stand down for armed mask editing or an armed color
// picker generally, even though shape nodes and picker drags are valid right up
// to the image border. Suppressing it there would take the panel's quickest
// control away during exactly the work the panel is for. The overlap is a 26px
// strip that only exists while the pointer is already inside it.
static gboolean _flexi_proximity_poll(gpointer user_data)
{
  dt_ui_t *ui = (dt_ui_t *)user_data;
  GtkWidget *base = dt_ui_center_base(ui);
  if(!base || !ui->flexi_halo[0] || !ui->flexi_halo[1])
  {
    ui->flexi_proximity_timeout = 0;
    return G_SOURCE_REMOVE;
  }

  gboolean near[2] = { FALSE, FALSE };

  // which edges are live depends on where the panel is.
  //
  // Folded away: both, and either one opens it on that side.
  //
  // Docked: only the *opposite* edge, where clicking moves the panel across --
  // so switching sides is one click instead of closing and reopening. The
  // panel's own edge is deliberately dead: that strip is the panel's outer
  // margin and its scrollbar, and a hover target on a scrollbar makes the
  // scrollbar undraggable. The way out lives on the header, the grip, the
  // toolbar button and the shortcut instead, which is where docking UIs put it.
  const gboolean collapsed = dt_ui_flexi_panel_is_collapsed(ui);
  gboolean live[2] = { collapsed || ui->flexi_panel_right,
                       collapsed || !ui->flexi_panel_right };

  if(!_flexi_canvas_op_pending() && !_flexi_canvas_target_active()
     && !_flexi_halo_unwanted() && gtk_widget_get_realized(base))
  {
    GdkWindow *win = gtk_widget_get_window(base);
    GdkDisplay *display = gtk_widget_get_display(base);
    GdkDevice *pointer = gdk_seat_get_pointer(gdk_display_get_default_seat(display));
    gint px = 0, py = 0, ox = 0, oy = 0;
    gdk_device_get_position(pointer, NULL, &px, &py);
    if(win) gdk_window_get_origin(win, &ox, &oy);

    GtkAllocation a;
    gtk_widget_get_allocation(base, &a);
    if(!gtk_widget_get_has_window(base)) { ox += a.x; oy += a.y; }

    if(py >= oy && py < oy + a.height)
    {
      // each side is measured on its own: only one of the two can be sitting on
      // an expanded panel, so only one of them is at the narrower docked width
      const int w0 = _flexi_halo_width(ui->flexi_halo[0]);
      const int w1 = _flexi_halo_width(ui->flexi_halo[1]);
      near[0] = live[0] && px >= ox && px < ox + w0;
      near[1] = live[1] && px >= ox + a.width - w1 && px < ox + a.width;
      if((near[0] || near[1]) && _flexi_picker_handle_hovered(px - ox, py - oy))
        near[0] = near[1] = FALSE;
    }
  }

  for(int i = 0; i < 2; i++)
    if(gtk_widget_get_visible(ui->flexi_halo[i]) != near[i])
      gtk_widget_set_visible(ui->flexi_halo[i], near[i]);

  return G_SOURCE_CONTINUE;
}

// tell the darkroom viewport how much of the canvas this panel is standing on,
// so the image is laid out in what is left of it. The panel is an overlay, so
// without this the viewport believes it has the full width: the image stays
// centered under the panel, and panning stops at the canvas edge with the
// covered strip permanently out of reach.
static void _flexi_apply_occlusion(dt_ui_t *ui)
{
  if(!ui || !darktable.develop) return;

  // an always-on panel has its own column: the canvas is laid out beside it and
  // nothing is hidden under it
  if(ui->flexi_column)
  {
    dt_dev_set_occlusion(&darktable.develop->full, 0, 0);
    return;
  }

  int32_t w = 0;
  GtkWidget *over = ui->flexi_panel_overlay;
  if(over && gtk_widget_get_visible(over))
  {
    // the allocation once it has one, the size request before then: a panel
    // that has just been shown is not laid out yet, and reporting 0 for that
    // first frame would lay the image out under it and then move it
    w = gtk_widget_get_allocated_width(over);
    if(w <= 1) gtk_widget_get_size_request(ui->panels[DT_UI_PANEL_FLEXI], &w, NULL);
    w = MAX(0, w);
  }

  dt_dev_set_occlusion(&darktable.develop->full,
                       ui->flexi_panel_right ? 0 : w,
                       ui->flexi_panel_right ? w : 0);
}

static gboolean _flexi_report_occlusion_idle_cb(gpointer data)
{
  _flexi_occlusion_idle = 0;
  if(darktable.gui && darktable.gui->ui)
    _flexi_apply_occlusion(darktable.gui->ui);
  return G_SOURCE_REMOVE;
}

static void _flexi_report_occlusion(dt_ui_t *ui)
{
  if(!ui || !darktable.develop) return;
  if(!_flexi_occlusion_idle)
    // defer to the main loop: callers include header and panel updates
    // invoked while dev->history_mutex is held, whereas
    // dt_dev_set_occlusion() takes global_mutex (the reverse of
    // dt_dev_get_viewport_params() and _dev_zoom_move() on the pipe worker)
    _flexi_occlusion_idle = g_idle_add_full(G_PRIORITY_HIGH_IDLE,
                                            _flexi_report_occlusion_idle_cb,
                                            NULL, NULL);
}

static void _flexi_overlay_size_allocate(GtkWidget *w, GdkRectangle *a, gpointer d)
{
  _flexi_report_occlusion(darktable.gui->ui);
}

// always-on (dt_masks_gui_panel_always_on): the panel is a column of the center row
// and takes its room from the canvas, instead of an overlay floating over it.
// Moved here and not rebuilt, so what it hosts stays where it is
void dt_ui_flexi_panel_update_layout(dt_ui_t *ui)
{
  if(!ui || !ui->flexi_panel_overlay || !ui->flexi_centerrow) return;
  const gboolean column = dt_masks_gui_panel_always_on();
  if(column == ui->flexi_column) return;

  GtkWidget *over = ui->flexi_panel_overlay;
  GtkWidget *base = dt_ui_center_base(ui);
  g_object_ref(over);
  if(column)
  {
    gtk_container_remove(GTK_CONTAINER(base), over);
    gtk_box_pack_start(GTK_BOX(ui->flexi_centerrow), over, FALSE, FALSE, 0);
    gtk_widget_set_halign(over, GTK_ALIGN_FILL);
    // the panel inside expands, and a GtkBox honors a child's computed expand
    // as well as its packing flag: unpinned, the column would be given half of
    // the free width, with its content at the width it is sized to and the
    // rest empty. Set explicitly, the column's own value wins over the child's
    gtk_widget_set_hexpand(over, FALSE);
  }
  else
  {
    gtk_container_remove(GTK_CONTAINER(ui->flexi_centerrow), over);
    gtk_overlay_add_overlay(GTK_OVERLAY(base), over);
    gtk_widget_set_halign(over, ui->flexi_panel_right ? GTK_ALIGN_END : GTK_ALIGN_START);
  }
  g_object_unref(over);
  ui->flexi_column = column;
  _flexi_dock_reorder(ui);
  _flexi_report_occlusion(ui);
}

// the header's inset is set once the allocation is over, not during it: a
// margin changed inside an allocation queues a resize GTK does not act on
// until something else lays the panel out. The allocations the outer child is
// picked from are only final afterwards, too
static guint _flexi_header_pad_idle = 0;

static gboolean _flexi_header_pad_idle_cb(gpointer data)
{
  _flexi_header_pad_idle = 0;
  _flexi_sync_header_scrollbar_pad(darktable.gui->ui);
  return G_SOURCE_REMOVE;
}

static void _flexi_content_row_size_allocate(GtkWidget *w, GdkRectangle *a, gpointer d)
{
  if(!_flexi_header_pad_idle)
    // ahead of the frame clock's repaint (G_PRIORITY_HIGH_IDLE + 20), or the
    // header would be drawn once without its inset and then jump
    _flexi_header_pad_idle = g_idle_add_full(G_PRIORITY_HIGH_IDLE, _flexi_header_pad_idle_cb,
                                             NULL, NULL);
}

// the edge strips: shown whenever there is a mask panel to show at all -- NOT only while it is
// folded away. The strip is invisible at rest, so leaving it in place costs
// nothing to look at, and a target that comes and goes with the panel's state
// is one the hand cannot learn: while docked it folds the panel, while folded
// it brings it back, and it is in the same place either way.
//
// Both sides get one. The panel follows whichever the user reaches for (see
// a click on either), so both have to be reachable before there is a side to
// have at all.
static void _flexi_slivers_update(dt_ui_t *ui, const gboolean show)
{
  _flexi_halo_sync_width(ui);

  ui->flexi_has_content = show;
  // the strips are columns of centerrow, so showing or hiding them re-lays out
  // the canvas and moves the image by a pixel. Their room is kept for as long
  // as the canvas position is in use, whatever is focused; with no panel to
  // reach they pass for canvas (_flexi_sliver_draw) and take no input
  const gboolean reserve =
    show || (ui->flexi_in_view && dt_masks_gui_panel_position() == MASKS_PANEL_POS_CANVAS);

  for(int i = 0; i < 2; i++)
  {
    if(ui->flexi_sliver[i])
    {
      gtk_widget_set_visible(ui->flexi_sliver[i], reserve);
      gtk_widget_queue_draw(ui->flexi_sliver[i]);
    }
    // whether a halo is up is the proximity poll's business, but with no panel
    // to reach for there must be none, and no poll looking for one either
    if(!show && ui->flexi_halo[i]) gtk_widget_set_visible(ui->flexi_halo[i], FALSE);
  }

  if(show && !ui->flexi_proximity_timeout)
    ui->flexi_proximity_timeout = g_timeout_add(100, _flexi_proximity_poll, ui);
  else if(!show && ui->flexi_proximity_timeout)
  {
    g_source_remove(ui->flexi_proximity_timeout);
    ui->flexi_proximity_timeout = 0;
  }
}

GtkWidget *dt_ui_flexi_panel_header(dt_ui_t *ui)
{
  return ui ? ui->flexi_header : NULL;
}

GtkWidget *dt_ui_flexi_panel_content(dt_ui_t *ui)
{
  return ui ? ui->flexi_content : NULL;
}

GtkWidget *dt_ui_flexi_panel_scroller_new(dt_ui_t *ui)
{
  GtkWidget *scroll = _flexi_scroll_new();
  if(ui)
    gtk_scrolled_window_set_placement(GTK_SCROLLED_WINDOW(scroll),
                                      ui->flexi_panel_right ? GTK_CORNER_TOP_LEFT
                                                            : GTK_CORNER_TOP_RIGHT);
  return scroll;
}

void dt_ui_flexi_panel_set_split(dt_ui_t *ui, GtkWidget *top, GtkWidget *bottom)
{
  if(!ui || !ui->flexi_content) return;
  GtkWidget *now[2] = { top, bottom };
  for(int i = 0; i < 2; i++)
  {
    if(ui->flexi_split_scroll[i])
      g_object_remove_weak_pointer(G_OBJECT(ui->flexi_split_scroll[i]),
                                   (gpointer *)&ui->flexi_split_scroll[i]);
    ui->flexi_split_scroll[i] = now[i];
    if(now[i])
      g_object_add_weak_pointer(G_OBJECT(now[i]), (gpointer *)&ui->flexi_split_scroll[i]);
  }

  // the half's scrollbar comes and goes with its own content, which does not
  // reallocate the content row the header's inset normally follows
  if(top)
  {
    GtkWidget *vsb = gtk_scrolled_window_get_vscrollbar(GTK_SCROLLED_WINDOW(top));
    g_signal_handlers_disconnect_by_func(vsb, G_CALLBACK(_flexi_content_row_size_allocate), NULL);
    g_signal_connect(vsb, "size-allocate", G_CALLBACK(_flexi_content_row_size_allocate), NULL);
  }

  // split, the panel is as tall as its window and the two halves scroll apart:
  // the outer scroller must not, or the halves would scroll inside it
  GtkWidget *outer = gtk_widget_get_ancestor(ui->flexi_content, GTK_TYPE_SCROLLED_WINDOW);
  if(GTK_IS_SCROLLED_WINDOW(outer))
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(outer), GTK_POLICY_NEVER,
                                   top && bottom ? GTK_POLICY_NEVER
                                   : dt_conf_get_bool("panel_scrollbars_always_visible")
                                     ? GTK_POLICY_ALWAYS
                                     : GTK_POLICY_AUTOMATIC);
  _flexi_sync_scrollbar_side(ui);
}

void dt_ui_flexi_panel_set_active(dt_ui_t *ui, const gboolean active)
{
  if(!ui || !ui->flexi_frame) return;
  if(active)
    dt_gui_add_class(ui->flexi_frame, "dt_module_active");
  else
    dt_gui_remove_class(ui->flexi_frame, "dt_module_active");
}

// which edge the panel is docked against, as a CSS class, so a theme can style
// the canvas-facing side differently from the one against the window chrome --
// chunk-rounded-header.css rounds the canvas-facing top corner with it, the way
// it rounds #left/#right's module headers
static void _flexi_apply_side_classes(dt_ui_t *ui)
{
  if(!ui || !ui->flexi_panel_body) return;
  const gboolean right = ui->flexi_panel_right;
  dt_gui_remove_class(ui->flexi_panel_body,
                      right ? "dt_masks_left" : "dt_masks_right");
  dt_gui_add_class(ui->flexi_panel_body,
                   right ? "dt_masks_right" : "dt_masks_left");
}

void dt_ui_flexi_panel_update_handle(dt_ui_t *ui)
{
  if(!ui || !ui->flexi_handle) return;

  const gboolean shown = _flexi_handle_is_shown();

  // both widths live in darktable.css, on #masks-panel-handle and its
  // .dt_masks_handle_hidden variant, together with the content padding that
  // has to add up with them (see the "handle and content padding" block there). The
  // class goes on first: the width is read back off the style context, so it has
  // to be the width of the state being switched into. A GtkDrawingArea ignores
  // min-width itself, hence the read-and-apply (see _flexi_css_min_width).
  if(shown)
    dt_gui_remove_class(ui->flexi_handle, "dt_masks_handle_hidden");
  else
    dt_gui_add_class(ui->flexi_handle, "dt_masks_handle_hidden");
  gtk_widget_set_size_request(
    ui->flexi_handle, _flexi_css_min_width(ui->flexi_handle, DT_RESIZE_HANDLE_SIZE), -1);
  gtk_widget_queue_draw(ui->flexi_handle);

  // and the panel says which state it is in, so the padding on its canvas-facing
  // side can make up whatever the handle does not
  if(ui->flexi_panel_body)
  {
    if(shown)
      dt_gui_remove_class(ui->flexi_panel_body, "dt_masks_handle_hidden");
    else
      dt_gui_add_class(ui->flexi_panel_body, "dt_masks_handle_hidden");
  }
}

void dt_ui_flexi_panel_set_side(dt_ui_t *ui, const gboolean right)
{
  if(!ui->flexi_panel_overlay || ui->flexi_panel_right == right) return;
  ui->flexi_panel_right = right;

  // an overlay child of the canvas, its side is purely its halign there --
  // nothing is re-laid out and the image never moves. Always on, it is a column
  // and changes ends
  if(ui->flexi_column)
    _flexi_dock_reorder(ui);
  else
    gtk_widget_set_halign(ui->flexi_panel_overlay,
                          right ? GTK_ALIGN_END : GTK_ALIGN_START);

  if(ui->flexi_handle && ui->flexi_content_row)
    // the handle is a column of the content row, so moving it to the other edge
    // is a reorder: first child when the panel is docked right (its inner edge
    // faces left), last child when it is docked left
    gtk_box_reorder_child(GTK_BOX(ui->flexi_content_row), ui->flexi_handle,
                          right ? 0 : 1);

  // the canvas-facing edge just changed ends, and the theme styles it by side
  _flexi_apply_side_classes(ui);

  // the covered side just changed ends
  _flexi_report_occlusion(ui);

  // the handle moved to the other edge, so the scrollbar has to move too
  _flexi_sync_scrollbar_side(ui);

  // and the header's sides with it, now rather than at the next relocate
  dt_iop_gui_blend_masks_panel_side_changed();
}

// the side panel the mask panel is docked next to
static dt_ui_panel_t _flexi_side_panel(const dt_ui_t *ui)
{
  return ui->flexi_panel_right ? DT_UI_PANEL_RIGHT : DT_UI_PANEL_LEFT;
}

// show or hide the panel as the user's fold and its surroundings say, without
// touching the fold
static void _flexi_reapply_fold(dt_ui_t *ui)
{
  dt_ui_flexi_panel_set_collapsed(ui, dt_conf_get_bool("plugins/darkroom/blend/masks_panel_collapsed"),
                                  ui->flexi_has_content, FALSE);
}

// that side panel was just shown or hidden: the always-on panel goes or comes back
// with it, to the fold the user left it in
static void _flexi_follow_side_panel(const dt_ui_t *ui, const dt_ui_panel_t p)
{
  if(!ui->flexi_panel_overlay || !ui->flexi_in_view || !dt_masks_gui_panel_always_on()) return;
  if(_flexi_side_panel(ui) != p) return;
  _flexi_reapply_fold((dt_ui_t *)ui);
}

// the second collapse-all key press gives back the state from before the first,
// also a panel the user had opened from its strip beside a hidden side panel,
// which the side panel following alone would leave hidden
static void _flexi_restore_after_tab(const dt_ui_t *ui)
{
  dt_ui_t *u = (dt_ui_t *)ui;
  const gboolean was_shown = u->flexi_shown_before_tab;
  u->flexi_shown_before_tab = FALSE;
  if(!u->flexi_panel_overlay
     || !dt_masks_model_tab_keeps_panel(dt_masks_gui_panel_always_on(), u->flexi_in_view,
                                        was_shown))
    return;
  u->flexi_keep_shown = TRUE;
  _flexi_reapply_fold(u);
  u->flexi_keep_shown = FALSE;
}

void dt_ui_flexi_panel_set_idle(dt_ui_t *ui, const char *text)
{
  if(!ui || !ui->flexi_idle) return;
  if(text) gtk_label_set_text(GTK_LABEL(ui->flexi_idle), text);
  gtk_widget_set_visible(ui->flexi_idle, text != NULL);
}

void dt_ui_flexi_panel_set_collapsed(dt_ui_t *ui,
                                     const gboolean collapsed,
                                     const gboolean has_content,
                                     const gboolean persist)
{
  if(!ui->flexi_panel_overlay) return;

  dt_ui_flexi_panel_update_layout(ui);

  const gboolean was_collapsed = dt_ui_flexi_panel_is_collapsed(ui);

  if(persist)
  {
    dt_masks_gui_panel_set_collapsed_pref(collapsed);
    // pinning is what freezes the side: the click that opened the panel says
    // which edge the user wants it on. A deliberate fold is not a side change,
    // so only the expand direction records one. Written directly --
    // develop/masks_gui_panel_host.c reads it back through
    // dt_masks_gui_panel_side_right.
    if(!collapsed)
      dt_conf_set_bool("plugins/darkroom/blend/masks_panel_side_right",
                       ui->flexi_panel_right);
  }
  // an always-on panel is part of the side it is docked on. The stored fold is not
  // touched: only an action of the user (persist) shows it while that side is
  // away, and the panel is back with the side
  const gboolean hide
    = dt_masks_model_canvas_panel_hidden(collapsed, persist, dt_masks_gui_panel_always_on(),
                                         ui->flexi_in_view,
                                         dt_ui_panel_visible(ui, _flexi_side_panel(ui)),
                                         ui->flexi_keep_shown);
  if(!hide)
  {
    _ui_init_flexi_panel_size(ui->panels[DT_UI_PANEL_FLEXI]);
    // collapse-all hides the content too: opening the panel has to bring it back
    gtk_widget_show(ui->panels[DT_UI_PANEL_FLEXI]);
  }
  gtk_widget_set_visible(ui->flexi_panel_overlay, !hide);
  _flexi_report_occlusion(ui);

  // has_content alone, not "collapsed && has_content": the edge strip is the
  // way in *and* the way out, so it stays put while the panel is docked
  _flexi_slivers_update(ui, has_content);

  // the panel is where "edit on canvas" is driven from, so it must not stay
  // armed once the panel folds away to the sliver -- and re-expanding
  // puts back the editing mode that collapsing interrupted. Only on a real
  // transition: the same-state re-applications (see dt_masks_gui_flexi_release)
  // are not the user putting the panel away or bringing it back.
  if(hide != was_collapsed) dt_iop_gui_blend_masks_panel_collapsed(hide);

  // the canvas position's folds all land here (the edge strip, the header, the
  // grip, the toolbar button, the position radios), so this is where the
  // toolbox button learns about them
  dt_iop_gui_blend_masks_panel_sync_toolbox();
}

void dt_ui_flexi_panel_set_icon(dt_ui_t *ui, const gboolean active, const char *mask_type_label)
{
  const gboolean active_changed = ui->flexi_mask_active != active;
  const gboolean label_changed = g_strcmp0(ui->flexi_mask_label, mask_type_label) != 0;
  if(!active_changed && !label_changed) return;

  ui->flexi_mask_active = active;
  g_free(ui->flexi_mask_label);
  ui->flexi_mask_label = g_strdup(mask_type_label);

  // no "mask in use" state on the sliver: it would be a permanent bar down
  // the canvas for anyone with a mask. The darkroom toolbox button shows it,
  // and the halo, which shows only at the pointer, in its icon's fill (see
  // _flexi_sliver_draw)
  if(active_changed)
    for(int i = 0; i < 2; i++)
      if(ui->flexi_halo[i]) gtk_widget_queue_draw(ui->flexi_halo[i]);
}

void dt_ui_flexi_panel_set_in_view(dt_ui_t *ui, const gboolean in_view)
{
  if(!ui) return;
  ui->flexi_in_view = in_view;
  _flexi_slivers_update(ui, in_view && ui->flexi_has_content);
}

gboolean dt_ui_flexi_panel_is_collapsed(dt_ui_t *ui)
{
  if(!ui->flexi_panel_overlay) return TRUE;
  return !gtk_widget_get_visible(ui->flexi_panel_overlay);
}

gboolean dt_ui_flexi_panel_is_right(dt_ui_t *ui)
{
  return ui && ui->flexi_panel_right;
}

void dt_ui_flexi_panel_get_cover(dt_ui_t *ui, int *left, int *right)
{
  int cover[2] = { 0, 0 };
  if(ui)
  {
    const gboolean collapsed = dt_ui_flexi_panel_is_collapsed(ui);
    if(!collapsed && !ui->flexi_column)
      cover[ui->flexi_panel_right ? 1 : 0] =
        MAX(0, gtk_widget_get_allocated_width(ui->flexi_panel_overlay));

    // a halo is only up while the pointer is at its edge, but it comes up
    // under any pointer that goes there to reach for the canvas. Which edges
    // are live is as in _flexi_proximity_poll
    if(ui->flexi_has_content && !_flexi_halo_unwanted())
    {
      const gboolean live[2] = { collapsed || ui->flexi_panel_right,
                                 collapsed || !ui->flexi_panel_right };
      for(int i = 0; i < 2; i++)
        if(live[i]) cover[i] = MAX(cover[i], _flexi_halo_width(ui->flexi_halo[i]));
    }
  }
  if(left) *left = cover[0];
  if(right) *right = cover[1];
}


static void _ui_init_panel_top(dt_ui_t *ui,
                               GtkWidget *container)
{
  GtkWidget *widget;

  /* create the panel box */
  ui->panels[DT_UI_PANEL_TOP] = widget = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_hexpand(GTK_WIDGET(widget), TRUE);
  gtk_grid_attach(GTK_GRID(container), widget, 1, 0, 3, 1);
  gtk_widget_set_name(widget, "top-hinter");

  /* add container for top left */
  ui->containers[DT_UI_CONTAINER_PANEL_TOP_LEFT] =
    gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_pack_start(GTK_BOX(widget), ui->containers[DT_UI_CONTAINER_PANEL_TOP_LEFT],
                     FALSE, FALSE,
                     DT_UI_PANEL_MODULE_SPACING);

  /* add container for top center */
  ui->containers[DT_UI_CONTAINER_PANEL_TOP_CENTER] =
    gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_pack_start(GTK_BOX(widget), ui->containers[DT_UI_CONTAINER_PANEL_TOP_CENTER],
                     TRUE, TRUE,
                     DT_UI_PANEL_MODULE_SPACING);

  /* add container for top right */
  ui->containers[DT_UI_CONTAINER_PANEL_TOP_RIGHT] =
    gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_pack_end(GTK_BOX(widget), ui->containers[DT_UI_CONTAINER_PANEL_TOP_RIGHT],
                   FALSE, FALSE,
                   DT_UI_PANEL_MODULE_SPACING);
}

static void _ui_init_panel_bottom(dt_ui_t *ui,
                                  GtkWidget *container)
{
  GtkWidget *widget;

  /* create the panel box */
  ui->panels[DT_UI_PANEL_BOTTOM] = widget = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  // gtk_widget_set_hexpand(GTK_WIDGET(widget), TRUE);
  // gtk_widget_set_vexpand(GTK_WIDGET(widget), TRUE);
  gtk_widget_set_name(widget, "bottom");
  _ui_init_bottom_panel_size(widget);

  GtkWidget *over = gtk_overlay_new();
  gtk_container_add(GTK_CONTAINER(over), widget);
  // we add a transparent overlay over the modules margins to resize the panel
  GtkWidget *handle = gtk_drawing_area_new();
  gtk_widget_set_halign(handle, GTK_ALIGN_FILL);
  gtk_widget_set_valign(handle, GTK_ALIGN_START);
  gtk_widget_set_size_request(handle, -1, DT_RESIZE_HANDLE_SIZE);
  gtk_overlay_add_overlay(GTK_OVERLAY(over), handle);

  gtk_widget_set_name(GTK_WIDGET(handle), "panel-handle-bottom");

  dt_gui_connect_click(handle, _panel_handle_button_pressed, _panel_handle_button_released, widget);
  dt_gui_connect_motion(handle, _panel_handle_motion_callback,
                        _panel_handle_cursor_enter, _panel_handle_cursor_leave, widget);
  gtk_widget_show(handle);

  gtk_grid_attach(GTK_GRID(container), over, 1, 2, 3, 1);

  /* add the container */
  ui->containers[DT_UI_CONTAINER_PANEL_BOTTOM] =
    gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_pack_start(GTK_BOX(widget),
                     ui->containers[DT_UI_CONTAINER_PANEL_BOTTOM], TRUE, TRUE,
                     DT_UI_PANEL_MODULE_SPACING);
  gtk_widget_show(widget);
}


static void _ui_init_panel_center_top(dt_ui_t *ui,
                                      GtkWidget *container)
{
  GtkWidget *widget;

  /* create the panel box */
  ui->panels[DT_UI_PANEL_CENTER_TOP] = widget = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_name(widget, "header-toolbar");
  dt_gui_add_class(widget, "dt_big_btn_canvas");

  gtk_box_pack_start(GTK_BOX(container), widget, FALSE, TRUE, 0);

  /* add container for center top left */
  ui->containers[DT_UI_CONTAINER_PANEL_CENTER_TOP_LEFT] =
    gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_pack_start(GTK_BOX(widget),
                     ui->containers[DT_UI_CONTAINER_PANEL_CENTER_TOP_LEFT], TRUE, TRUE,
                     DT_UI_PANEL_MODULE_SPACING);

  /* add container for center top center */
  ui->containers[DT_UI_CONTAINER_PANEL_CENTER_TOP_CENTER] =
    gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_pack_start(GTK_BOX(widget),
                     ui->containers[DT_UI_CONTAINER_PANEL_CENTER_TOP_CENTER], TRUE, FALSE,
                     DT_UI_PANEL_MODULE_SPACING);

  /* add container for center top right */
  ui->containers[DT_UI_CONTAINER_PANEL_CENTER_TOP_RIGHT] =
    gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_pack_end(GTK_BOX(widget),
                   ui->containers[DT_UI_CONTAINER_PANEL_CENTER_TOP_RIGHT], FALSE, FALSE,
                   DT_UI_PANEL_MODULE_SPACING);
}

static void _ui_init_panel_center_bottom(dt_ui_t *ui,
                                         GtkWidget *container)
{
  GtkWidget *widget;

  /* create the panel box */
  ui->panels[DT_UI_PANEL_CENTER_BOTTOM] =
    widget = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_name(widget, "footer-toolbar");
  dt_gui_add_class(widget, "dt_big_btn_canvas");
  gtk_box_pack_start(GTK_BOX(container), widget, FALSE, TRUE, 0);

  /* adding the center bottom left toolbox */
  ui->containers[DT_UI_CONTAINER_PANEL_CENTER_BOTTOM_LEFT] =
    gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_pack_start(GTK_BOX(widget),
                     ui->containers[DT_UI_CONTAINER_PANEL_CENTER_BOTTOM_LEFT],
                     TRUE, TRUE,
                     DT_UI_PANEL_MODULE_SPACING);

  /* adding the center box */
  ui->containers[DT_UI_CONTAINER_PANEL_CENTER_BOTTOM_CENTER] =
    gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_pack_start(GTK_BOX(widget),
                     ui->containers[DT_UI_CONTAINER_PANEL_CENTER_BOTTOM_CENTER],
                     FALSE, TRUE,
                     DT_UI_PANEL_MODULE_SPACING);

  /* adding the right toolbox */
  ui->containers[DT_UI_CONTAINER_PANEL_CENTER_BOTTOM_RIGHT] =
    gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_pack_start(GTK_BOX(widget),
                     ui->containers[DT_UI_CONTAINER_PANEL_CENTER_BOTTOM_RIGHT],
                     TRUE, TRUE,
                     DT_UI_PANEL_MODULE_SPACING);
}

/* this is called as a signal handler, the signal raising logic asserts the gdk lock. */
static void _ui_widget_redraw_callback(gpointer instance,
                                       GtkWidget *widget)
{
   gtk_widget_queue_draw(widget);
}

#define ALLMESSSIZE (DT_CTL_LOG_SIZE * DT_CTL_LOG_MSG_SIZE)
static void _ui_log_redraw_callback(gpointer instance,
                                    GtkWidget *widget)
{
  const dt_control_t *dc = darktable.control;
  // draw log message, if any
  dt_pthread_mutex_lock(&darktable.control->log_mutex);
  if(dc->log_ack != dc->log_pos)
  {
    const int32_t first_message = MAX(dc->log_ack, dc->log_pos - (DT_CTL_LOG_SIZE-1));
    gchar *message = g_try_malloc(ALLMESSSIZE);
    if(message)
    {
      message[0] = 0;
      for(int32_t idx = first_message; idx < dc->log_pos; idx++)
      {
        g_strlcat(message, dc->log_message[idx & (DT_CTL_LOG_SIZE-1)], ALLMESSSIZE);
        if(idx != dc->log_pos -1)
          g_strlcat(message, "\n", ALLMESSSIZE);
      }
      gtk_label_set_markup(GTK_LABEL(widget), message);
      g_free(message);
    }

    if(!gtk_widget_get_visible(widget))
    {
      const int h = gtk_widget_get_allocated_height(dt_ui_center_base(darktable.gui->ui));
      gtk_widget_set_margin_bottom
        (gtk_widget_get_parent(widget), MAX(0, 0.15 * h - DT_PIXEL_APPLY_DPI(10)));
      gtk_widget_show(widget);
    }
  }
  else
  {
    if(gtk_widget_get_visible(widget)) gtk_widget_hide(widget);
  }
  dt_pthread_mutex_unlock(&darktable.control->log_mutex);
}

static void _ui_toast_redraw_callback(gpointer instance,
                                      GtkWidget *widget)
{
  const dt_control_t *dc = darktable.control;
  // draw toast message, if any
  dt_pthread_mutex_lock(&darktable.control->log_mutex);
  if(dc->toast_ack != dc->toast_pos)
  {
    const int32_t first_message = MAX(dc->toast_ack, dc->toast_pos - (DT_CTL_TOAST_SIZE-1));
    gchar *message = g_try_malloc(ALLMESSSIZE);
    if(message)
    {
      message[0] = 0;
      for(int32_t idx = first_message; idx < dc->toast_pos; idx++)
      {
        g_strlcat(message, darktable.control->toast_message[idx & (DT_CTL_TOAST_SIZE-1)], ALLMESSSIZE);
        if(idx != dc->toast_pos -1)
          g_strlcat(message, "\n", ALLMESSSIZE);
      }
      gtk_label_set_markup(GTK_LABEL(widget), message);
      g_free(message);
    }

    if(!gtk_widget_get_visible(widget))
    {
      const int h = gtk_widget_get_allocated_height(dt_ui_center_base(darktable.gui->ui));
      gtk_widget_set_margin_bottom
        (gtk_widget_get_parent(widget), 0.15 * h - DT_PIXEL_APPLY_DPI(10));
      gtk_widget_show(widget);
    }
  }
  else
  {
    if(gtk_widget_get_visible(widget)) gtk_widget_hide(widget);
  }
  dt_pthread_mutex_unlock(&darktable.control->log_mutex);
}
#undef ALLMESSSIZE

void dt_ellipsize_combo(GtkComboBox *cbox)
{
  GList *renderers = gtk_cell_layout_get_cells(GTK_CELL_LAYOUT(cbox));

  for(const GList *it = renderers; it; it = g_list_next(it))
  {
    GtkCellRendererText *tr = GTK_CELL_RENDERER_TEXT(it->data);
    g_object_set(G_OBJECT(tr), "ellipsize", PANGO_ELLIPSIZE_MIDDLE, (gchar *)0);
  }
  g_list_free(renderers);
}

typedef struct result_t
{
  enum {RESULT_NONE, RESULT_NO, RESULT_YES} result;
  char *entry_text;
  GtkWidget *window, *entry, *button_yes, *button_no;
  GMainLoop *loop;
} result_t;

static void _yes_no_button_handler(GtkButton *button, const gpointer data)
{
  result_t *result = (result_t *)data;

  if((void *)button == (void *)result->button_yes)
    result->result = RESULT_YES;
  else if((void *)button == (void *)result->button_no)
    result->result = RESULT_NO;

  if(result->entry)
    result->entry_text = g_strdup(gtk_entry_get_text(GTK_ENTRY(result->entry)));

  gtk_widget_destroy(result->window);
  g_main_loop_quit(result->loop);
}

// enter in the entry answers yes, escape answers no
static void _string_dialog_activate(GtkEntry *entry, const gpointer data)
{
  result_t *result = (result_t *)data;
  if(result->button_yes) gtk_button_clicked(GTK_BUTTON(result->button_yes));
}

static gboolean _string_dialog_key_pressed(GtkEventControllerKey *controller,
                                           const guint keyval,
                                           const guint keycode,
                                           const GdkModifierType state,
                                           result_t *result)
{
  if(keyval != GDK_KEY_Escape) return FALSE;
  if(result->button_no)
    gtk_button_clicked(GTK_BUTTON(result->button_no));
  else
    gtk_widget_destroy(result->window);
  return TRUE;
}

gboolean dt_gui_show_standalone_yes_no_dialog(const char *title,
                                              const char *markup,
                                              const char *no_text,
                                              const char *yes_text)
{
  GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
#ifdef GDK_WINDOWING_QUARTZ
  dt_osx_disallow_fullscreen(window);
#endif

  // themes not yet loaded, no CSS add some manual padding
  const int padding = darktable.themes ? 0 : 5;

  gtk_window_set_icon_name(GTK_WINDOW(window), "darktable");
  gtk_window_set_title(GTK_WINDOW(window), title);
  GMainLoop *loop = g_main_loop_new(NULL, FALSE);
  g_signal_connect_swapped(window, "destroy", G_CALLBACK(g_main_loop_quit), loop);

  if(darktable.gui)
  {
    GtkWindow *win = GTK_WINDOW(dt_ui_main_window(darktable.gui->ui));
    gtk_window_set_modal(GTK_WINDOW(window), TRUE);

    if(win && gtk_widget_get_visible(GTK_WIDGET(win)))
    {
      gtk_window_set_transient_for(GTK_WINDOW(window), win);
      gtk_window_set_position(GTK_WINDOW(window), GTK_WIN_POS_CENTER_ON_PARENT);
    }
    else
    {
      gtk_window_set_position(GTK_WINDOW(window), GTK_WIN_POS_MOUSE);
    }
  }
  else
  {
    gtk_window_set_position(GTK_WINDOW(window), GTK_WIN_POS_MOUSE);
  }

  GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, padding);
  gtk_container_add(GTK_CONTAINER(window), vbox);

  GtkWidget *mhbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, padding);
  gtk_box_pack_start(GTK_BOX(vbox), mhbox, TRUE, TRUE, padding);

  if(padding)
  {
    gtk_box_pack_start(GTK_BOX(mhbox),
                       gtk_box_new(GTK_ORIENTATION_VERTICAL, padding), TRUE, TRUE, padding);
  }

  GtkWidget *label = gtk_label_new(NULL);
  gtk_label_set_markup(GTK_LABEL(label), markup);
  gtk_box_pack_start(GTK_BOX(mhbox), label, TRUE, TRUE, padding);

  if(padding)
  {
    gtk_box_pack_start(GTK_BOX(mhbox),
                       gtk_box_new(GTK_ORIENTATION_VERTICAL, padding), TRUE, TRUE, padding);
  }

  GtkWidget *hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_pack_start(GTK_BOX(vbox), hbox, TRUE, TRUE, 0);

  result_t result = {.result = RESULT_NONE, .window = window, .loop = loop};

  GtkWidget *button;

  if(no_text)
  {
    button = gtk_button_new_with_mnemonic(no_text);
    result.button_no = button;
    g_signal_connect(G_OBJECT(button), "clicked",
                     G_CALLBACK(_yes_no_button_handler), &result);
    gtk_box_pack_start(GTK_BOX(hbox), button, TRUE, TRUE, 0);
  }

  if(yes_text)
  {
    button = gtk_button_new_with_mnemonic(yes_text);
    result.button_yes = button;
    g_signal_connect(G_OBJECT(button), "clicked",
                     G_CALLBACK(_yes_no_button_handler), &result);
    gtk_box_pack_start(GTK_BOX(hbox), button, TRUE, TRUE, 0);
  }

  gtk_widget_show_all(window);

  // to prevent the splash screen from hiding the yes/no dialog
  dt_splash_screen_destroy();

  gtk_window_set_keep_above(GTK_WINDOW(window), TRUE);
  g_main_loop_run(loop);
  g_main_loop_unref(loop);

  return result.result == RESULT_YES;
}

char *dt_gui_show_standalone_string_dialog(const char *title,
                                           const char *markup,
                                           const char *placeholder,
                                           const char *no_text,
                                           const char *yes_text)
{
  GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
#ifdef GDK_WINDOWING_QUARTZ
  dt_osx_disallow_fullscreen(window);
#endif

  gtk_window_set_icon_name(GTK_WINDOW(window), "darktable");
  gtk_window_set_title(GTK_WINDOW(window), title);
  GMainLoop *loop = g_main_loop_new(NULL, FALSE);
  g_signal_connect_swapped(window, "destroy", G_CALLBACK(g_main_loop_quit), loop);

  if(darktable.gui)
  {
    GtkWindow *win = GTK_WINDOW(dt_ui_main_window(darktable.gui->ui));
    gtk_window_set_transient_for(GTK_WINDOW(window), win);
    if(gtk_widget_get_visible(GTK_WIDGET(win)))
    {
      gtk_window_set_position(GTK_WINDOW(window), GTK_WIN_POS_CENTER_ON_PARENT);
    }
    else
    {
      gtk_window_set_position(GTK_WINDOW(window), GTK_WIN_POS_MOUSE);
    }
  }
  else
  {
    gtk_window_set_position(GTK_WINDOW(window), GTK_WIN_POS_MOUSE);
  }

  GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
  gtk_widget_set_margin_start(vbox, 10);
  gtk_widget_set_margin_end(vbox, 10);
  gtk_widget_set_margin_top(vbox, 7);
  gtk_widget_set_margin_bottom(vbox, 5);
  gtk_container_add(GTK_CONTAINER(window), vbox);

  GtkWidget *label = gtk_label_new(NULL);
  gtk_label_set_markup(GTK_LABEL(label), markup);
  gtk_box_pack_start(GTK_BOX(vbox), label, TRUE, TRUE, 0);

  GtkWidget *entry = gtk_entry_new();
  g_object_ref(entry);
  if(placeholder)
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), placeholder);
  gtk_box_pack_start(GTK_BOX(vbox), entry, TRUE, TRUE, 0);

  GtkWidget *hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
  gtk_widget_set_margin_top(hbox, 10);
  gtk_box_pack_start(GTK_BOX(vbox), hbox, TRUE, TRUE, 0);

  result_t result = {.result = RESULT_NONE, .window = window, .entry = entry, .loop = loop};

  GtkWidget *button;

  if(no_text)
  {
    button = gtk_button_new_with_label(no_text);
    result.button_no = button;
    g_signal_connect(G_OBJECT(button), "clicked",
                     G_CALLBACK(_yes_no_button_handler), &result);
    gtk_box_pack_start(GTK_BOX(hbox), button, TRUE, TRUE, 0);
  }

  if(yes_text)
  {
    button = gtk_button_new_with_label(yes_text);
    result.button_yes = button;
    g_signal_connect(G_OBJECT(button), "clicked",
                     G_CALLBACK(_yes_no_button_handler), &result);
    gtk_box_pack_start(GTK_BOX(hbox), button, TRUE, TRUE, 0);
  }

  g_signal_connect(entry, "activate", G_CALLBACK(_string_dialog_activate), &result);
  // on the window and in the capture phase, not on the entry: escape has to
  // cancel whichever of the entry and the buttons has the focus
  gtk_event_controller_set_propagation_phase(
    dt_gui_connect_key(window, _string_dialog_key_pressed, &result), GTK_PHASE_CAPTURE);

  gtk_widget_show_all(window);
  // what the dialog asks for is typed first. The window is presented too: opened
  // from a popover that is closing, it is not given the keyboard focus otherwise
  gtk_window_present(GTK_WINDOW(window));
  gtk_widget_grab_focus(entry);
  g_main_loop_run(loop);
  g_main_loop_unref(loop);

  if(result.result == RESULT_YES)
    return result.entry_text;

  g_free(result.entry_text);
  return NULL;
}

typedef struct dt_gui_dialog_run_t
{
  GMainLoop *loop;
  gint response;
  gboolean done;     // ended before the loop ran, e.g. answered from show
  gboolean destroyed;
} dt_gui_dialog_run_t;

static void _dialog_run_end(dt_gui_dialog_run_t *run)
{
  run->done = TRUE;
  if(g_main_loop_is_running(run->loop)) g_main_loop_quit(run->loop);
}

static void _dialog_run_response(gpointer dialog,
                                 const gint response,
                                 dt_gui_dialog_run_t *run)
{
  run->response = response;
  _dialog_run_end(run);
}

static void _dialog_run_unmap(GtkWidget *dialog,
                              dt_gui_dialog_run_t *run)
{
  _dialog_run_end(run);
}

// the unmap that comes with the destroy ends the loop
static void _dialog_run_destroy(GtkWidget *dialog,
                                dt_gui_dialog_run_t *run)
{
  run->destroyed = TRUE;
}

// GtkDialog's own handler has already answered GTK_RESPONSE_DELETE_EVENT;
// stop only the destroy that would follow, as gtk_dialog_run() did
#if GTK_CHECK_VERSION(4, 0, 0)
static gboolean _dialog_run_close(GtkWindow *dialog,
                                  dt_gui_dialog_run_t *run)
#else
static gboolean _dialog_run_close(GtkWidget *dialog,
                                  GdkEvent *event,
                                  dt_gui_dialog_run_t *run)
#endif
{
  _dialog_run_end(run);
  return TRUE;
}

gint dt_gui_dialog_run(GtkDialog *dialog)
{
  dt_gui_dialog_run_t run = { .loop = g_main_loop_new(NULL, FALSE),
                              .response = GTK_RESPONSE_NONE };
  g_object_ref(dialog);

  const gboolean was_modal = gtk_window_get_modal(GTK_WINDOW(dialog));
  if(!was_modal) gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
  if(!gtk_widget_get_visible(GTK_WIDGET(dialog)))
    gtk_widget_set_visible(GTK_WIDGET(dialog), TRUE);

  g_signal_connect(dialog, "response", G_CALLBACK(_dialog_run_response), &run);
  g_signal_connect(dialog, "unmap", G_CALLBACK(_dialog_run_unmap), &run);
  g_signal_connect(dialog, "destroy", G_CALLBACK(_dialog_run_destroy), &run);
#if GTK_CHECK_VERSION(4, 0, 0)
  // after GtkDialog's class handler, which emits the response
  g_signal_connect_after(dialog, "close-request", G_CALLBACK(_dialog_run_close), &run);
#else
  // after the handler GtkDialog connects at init, which emits the response
  g_signal_connect(dialog, "delete-event", G_CALLBACK(_dialog_run_close), &run);
#endif

  if(!run.done) g_main_loop_run(run.loop);
  g_main_loop_unref(run.loop);

  // a destroyed dialog has dropped its handlers already
  if(!run.destroyed)
  {
    if(!was_modal) gtk_window_set_modal(GTK_WINDOW(dialog), FALSE);
    g_signal_handlers_disconnect_by_data(dialog, &run);
  }

  g_object_unref(dialog);
  return run.response;
}

gint dt_gui_native_dialog_run(GtkNativeDialog *dialog)
{
  dt_gui_dialog_run_t run = { .loop = g_main_loop_new(NULL, FALSE),
                              .response = GTK_RESPONSE_NONE };
  g_object_ref(dialog);

  const gboolean was_modal = gtk_native_dialog_get_modal(dialog);
  gtk_native_dialog_set_modal(dialog, TRUE);

  g_signal_connect(dialog, "response", G_CALLBACK(_dialog_run_response), &run);
  gtk_native_dialog_show(dialog);

  if(!run.done) g_main_loop_run(run.loop);
  g_main_loop_unref(run.loop);

  g_signal_handlers_disconnect_by_data(dialog, &run);
  if(!was_modal) gtk_native_dialog_set_modal(dialog, FALSE);

  g_object_unref(dialog);
  return run.response;
}

gboolean dt_gui_show_yes_no_dialog(const char *title,
                                   const char *wname,
                                   const char *format, ...)
{
  va_list ap;
  va_start(ap, format);
  gchar *question = g_strdup_vprintf(format, ap);
  va_end(ap);

  GtkWindow *win = NULL;
  for(GList *wins = gtk_window_list_toplevels();
      wins;
      wins = g_list_delete_link(wins, wins))
  {
    if(gtk_window_is_active(wins->data))
      win = wins->data;
  }
  // asked from a popover menu, which has just closed, no window is active:
  // without a parent the window manager places the dialog anywhere
  if(!win && darktable.gui)
    win = GTK_WINDOW(dt_ui_main_window(darktable.gui->ui));

  GtkWidget *dialog = gtk_message_dialog_new(win,
                                             GTK_DIALOG_DESTROY_WITH_PARENT,
                                             GTK_MESSAGE_QUESTION,
                                             GTK_BUTTONS_NONE,
                                             "%s", question);
  GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
  gtk_widget_set_name(content, wname);
  gtk_dialog_add_buttons(GTK_DIALOG(dialog),
                         _("_yes"), GTK_RESPONSE_YES,
                         _("_no"), GTK_RESPONSE_NO,
                         NULL);
  gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_NO);
  gtk_window_set_title(GTK_WINDOW(dialog), title);
  if(win) gtk_window_set_position(GTK_WINDOW(dialog), GTK_WIN_POS_CENTER_ON_PARENT);

#ifdef GDK_WINDOWING_QUARTZ
    dt_osx_disallow_fullscreen(dialog);
#endif

  const int resp = gtk_dialog_run(GTK_DIALOG(dialog));
  gtk_widget_destroy(dialog);
  g_free(question);

  return resp == GTK_RESPONSE_YES;
}

// TODO: should that go to another place than gtk.c?
void dt_gui_add_help_link(GtkWidget *widget,
                          const char *link)
{
  g_object_set_data(G_OBJECT(widget), "dt-help-url", dt_get_help_url(link));
  gtk_widget_add_events(widget, GDK_BUTTON_PRESS_MASK);
}

// TODO: this doesn't work for all widgets. the reason being that the
// GtkEventBox we put libs/iops into catches events.
char *dt_gui_get_help_url(GtkWidget *widget)
{
  while(widget)
  {
    // if the widget doesn't have a help url set go up the widget
    // hierarchy to find a parent that has an url
    gchar *help_url = g_object_get_data(G_OBJECT(widget), "dt-help-url");

    if(help_url)
      return help_url;

    // TODO: shall we cross from libs/iops to the core gui? if not,
    // here is the place to break out of the loop

    widget = gtk_widget_get_parent(widget);
  }

  return "/";	// default to top level of manual
}

void dt_gui_dialog_add_help(GtkDialog *dialog,
                            const char *topic)
{
  GtkWidget *help = gtk_dialog_add_button(dialog, _("?"), GTK_RESPONSE_NONE);
  GtkWidget *box = gtk_widget_get_parent(help);
  gtk_button_box_set_child_non_homogeneous(GTK_BUTTON_BOX(box), help, TRUE);
  gtk_box_reorder_child(GTK_BOX(box), help, 0);
  dt_gui_add_help_link(help, topic);
  g_signal_handlers_disconnect_by_data(help, dialog);
  g_signal_connect(help, "clicked", G_CALLBACK(dt_gui_show_help), NULL);
}

void dt_gui_show_help(GtkWidget *widget)
{
  // TODO: When the widget doesn't have a help url set we should
  // probably look at the parent(s)
  gchar *help_url = dt_gui_get_help_url(widget);
  if(help_url && *help_url)
  {
    dt_print(DT_DEBUG_CONTROL, "[context help] opening `%s'", help_url);
    char *base_url = dt_get_manual_base_url();

    char *last_base_url = dt_conf_get_string("context_help/last_url");

    // if url is https://www.darktable.org/usermanual/,
    // it is the old deprecated url and we need to update it
    if(!last_base_url
        || !*last_base_url
        || (strcmp(base_url, last_base_url) != 0))
    {
      g_free(last_base_url);
      last_base_url = base_url;

      // ask the user if darktable.org may be accessed
      if(dt_gui_show_yes_no_dialog(_("access the online user manual?"), "",
                                    _("do you want to access `%s'?"), last_base_url))
      {
        dt_conf_set_string("context_help/last_url", last_base_url);
      }
      else
      {
        g_free(base_url);
        base_url = NULL;
      }
    }
    if(base_url)
    {
      char *url = dt_get_manual_url(help_url);

      dt_open_url(url);

      g_free(base_url);
      g_free(url);
    }
  }
  else
  {
    dt_control_log(_("there is no help available for this element"));
  }
}

static void _add_theme_import(char **themecss,
                              const char *configdir,
                              const char *dirname,
                              const char *css_name)
{
  GError *error = NULL;

  gchar *csspath = g_build_filename(configdir,
                                    dirname ? dirname : "", css_name, NULL);

  gchar *csspath_uri = g_filename_to_uri(csspath, NULL, &error);
  if (csspath_uri == NULL)
    dt_print(DT_DEBUG_ALWAYS,
             "%s: could not convert path %s to URI. Error: %s",
             G_STRFUNC, csspath, error->message);

  if (g_file_test(csspath, G_FILE_TEST_EXISTS))
  {
    *themecss = g_strconcat(*themecss,
                           "@import url('", csspath_uri, "');", NULL);
  }
  g_free(csspath);
  g_free(csspath_uri);
}

// load a CSS theme
void dt_gui_load_theme(const char *theme)
{
  char theme_css[PATH_MAX] = { 0 };
  g_snprintf(theme_css, sizeof(theme_css), "%s.css", theme);

  if(!dt_conf_key_exists("use_system_font"))
    dt_conf_set_bool("use_system_font", TRUE);

  //set font size
  if(dt_conf_get_bool("use_system_font"))
    gtk_settings_reset_property(gtk_settings_get_default(), "gtk-font-name");
  else
  {
    //font name can only use period as decimal separator
    //but printf format strings use comma for some locales, so replace comma with period
    gchar *font_size = g_strdup_printf("%.1f", dt_conf_get_float("font_size"));
    gchar *font_size_updated = dt_util_str_replace(font_size, ",", ".");

    gchar *font_name = g_strdup_printf("Sans %s", font_size_updated);
    g_object_set(gtk_settings_get_default(), "gtk-font-name", font_name, NULL);
    g_free(font_size_updated);
    g_free(font_size);
    g_free(font_name);
  }

  char datadir[PATH_MAX] = { 0 }, configdir[PATH_MAX] = { 0 };
  dt_loc_get_datadir(datadir, sizeof(datadir));
  dt_loc_get_user_config_dir(configdir, sizeof(configdir));

  // user dir theme
  gchar *path = g_build_filename(configdir, "themes", theme_css, NULL);
  if(!g_file_test(path, G_FILE_TEST_EXISTS))
  {
    // dt dir theme
    g_free(path);
    path = g_build_filename(datadir, "themes", theme_css, NULL);
    if(!g_file_test(path, G_FILE_TEST_EXISTS))
    {
      // fallback to default theme
      g_free(path);
      // NOTE: When changing the default theme, don't forget to change it here!
      path = g_build_filename(datadir, "themes", "darktable-elegant-grey.css", NULL);
      dt_conf_set_string("ui_last/theme", "darktable-elegant-grey");
    }
    else
      dt_conf_set_string("ui_last/theme", theme);
  }
  else
    dt_conf_set_string("ui_last/theme", theme);

  GError *error = NULL;

  // one provider, reloaded in place: adding a new one per reload left the
  // previous ones on the screen, so a theme variant switched off in
  // preferences kept applying until restart
  static GtkStyleProvider *themes_style_provider = NULL;
  if(!themes_style_provider)
  {
    themes_style_provider = GTK_STYLE_PROVIDER(gtk_css_provider_new());
    gtk_style_context_add_provider_for_screen
      (gdk_screen_get_default(), themes_style_provider, GTK_STYLE_PROVIDER_PRIORITY_USER + 1);
  }

  // We load the themes in this specific order:
  //   1. The main darktable-*.css
  //   2. condensed.css (if enabled)
  //   3. OS specific tweaks (linux|macos|windows).css (if any)
  //   4. user.css (if enabled)

  gchar *path_uri = g_filename_to_uri(path, NULL, &error);
  if (path_uri == NULL)
    dt_print(DT_DEBUG_ALWAYS,
             "%s: could not convert path %s to URI. Error: %s",
             G_STRFUNC, path, error->message);

  gchar *themecss = g_strjoin(NULL, "@import url('", path_uri, "');", NULL);

  // chunk-condensed.css

  if(dt_conf_get_bool("themes/condensed"))
  {
    _add_theme_import(&themecss, datadir, "themes", "chunk-condensed.css");
  }

  // chunk-rounded-header

  if(dt_conf_get_bool("themes/rounded-header"))
  {
    _add_theme_import(&themecss, datadir, "themes", "chunk-rounded-header.css");
  }

  // chunk-colored-accent

  int index = dt_conf_get_int("themes/accent-color");

  if(index > 0)
  {
    const char *colors[] =
        {
            "none",
            "green",
            "blue",
            "yellow",
            "orange"
        };

    char *chunk = g_strdup_printf
      ("chunk-%s-accent-color.css",
       colors[index]);
    _add_theme_import(&themecss, datadir, "themes", chunk);
    g_free(chunk);
  }

  // focused module border

  const char *border_colors[] =
      {
          "none",
          "light",
          "dark",
          "green",
          "blue",
          "yellow",
          "orange"};

  index = dt_conf_get_int("themes/focused-module-border");

  if (index > 0)
  {
    char *chunk = g_strdup_printf("chunk-%s-focused-module-border.css",
                                  border_colors[index]);
    _add_theme_import(&themecss, datadir, "themes", chunk);
    g_free(chunk);
  }

  index = dt_conf_get_int("themes/expanded-module-border");

  if (index > 0)
  {
    char *chunk = g_strdup_printf("chunk-%s-expanded-module-border.css",
                                  border_colors[index]);
    _add_theme_import(&themecss, datadir, "themes", chunk);
    g_free(chunk);
  }

  // load any OS specific themes tweak file to fix some platform specific issues

#ifdef __APPLE__
  _add_theme_import(&themecss, datadir, "themes", "macos.css");
#elif defined(_WIN32)
  _add_theme_import(&themecss, datadir, "themes", "windows.css");
#else
  _add_theme_import(&themecss, datadir, "themes", "linux.css");
#endif

  // and finally user.css

  if (dt_conf_get_bool("themes/usercss"))
  {
    _add_theme_import(&themecss, configdir, NULL, "user.css");
  }

  g_free(path_uri);
  g_free(path);

  if(!gtk_css_provider_load_from_data(GTK_CSS_PROVIDER(themes_style_provider),
                                      themecss, -1, &error))
  {
    dt_print(DT_DEBUG_ALWAYS,
             "%s: error parsing combined CSS %s: %s",
             G_STRFUNC, themecss, error->message);
    g_clear_error(&error);
  }

  g_free(themecss);

  _set_tooltip_css(dt_conf_get_bool("ui/hide_tooltips"));
}

void dt_gui_apply_theme()
{
  // setup the colors

  GdkRGBA *c = darktable.gui->colors;
  GtkWidget *main_window = dt_ui_main_window(darktable.gui->ui);
  GtkStyleContext *ctx = gtk_widget_get_style_context(main_window);

  c[DT_GUI_COLOR_BG] = (GdkRGBA){ 0.1333, 0.1333, 0.1333, 1.0 };

  const struct color_init
  {
    const char *name;
    GdkRGBA default_col;
  } init[DT_GUI_COLOR_LAST]
      = { [DT_GUI_COLOR_DARKROOM_BG] = { "darkroom_bg_color", { .2, .2, .2, 1.0 } },
          [DT_GUI_COLOR_DARKROOM_PREVIEW_BG] = { "darkroom_preview_bg_color", { .1, .1, .1, 1.0 } },
          [DT_GUI_COLOR_LIGHTTABLE_BG] = { "lighttable_bg_color", { .2, .2, .2, 1.0 } },
          [DT_GUI_COLOR_LIGHTTABLE_PREVIEW_BG] = { "lighttable_preview_bg_color", { .1, .1, .1, 1.0 } },
          [DT_GUI_COLOR_LIGHTTABLE_FONT] = { "lighttable_bg_font_color", { .7, .7, .7, 1.0 } },
          [DT_GUI_COLOR_PRINT_BG] = { "print_bg_color", { .2, .2, .2, 1.0 } },
          [DT_GUI_COLOR_BRUSH_CURSOR] = { "brush_cursor", { 1., 1., 1., 0.9 } },
          [DT_GUI_COLOR_BRUSH_TRACE] = { "brush_trace", { 0., 0., 0., 0.8 } },
          [DT_GUI_COLOR_BUTTON_FG] = { "button_fg", { 0.7, 0.7, 0.7, 0.55 } },
          [DT_GUI_COLOR_THUMBNAIL_BG] = { "thumbnail_bg_color", { 0.4, 0.4, 0.4, 1.0 } },
          [DT_GUI_COLOR_THUMBNAIL_SELECTED_BG] = { "thumbnail_selected_bg_color", { 0.6, 0.6, 0.6, 1.0 } },
          [DT_GUI_COLOR_THUMBNAIL_HOVER_BG] = { "thumbnail_hover_bg_color", { 0.8, 0.8, 0.8, 1.0 } },
          [DT_GUI_COLOR_THUMBNAIL_OUTLINE] = { "thumbnail_outline_color", { 0.2, 0.2, 0.2, 1.0 } },
          [DT_GUI_COLOR_THUMBNAIL_SELECTED_OUTLINE]
          = { "thumbnail_selected_outline_color", { 0.4, 0.4, 0.4, 1.0 } },
          [DT_GUI_COLOR_THUMBNAIL_HOVER_OUTLINE] = { "thumbnail_hover_outline_color", { 0.6, 0.6, 0.6, 1.0 } },
          [DT_GUI_COLOR_THUMBNAIL_FONT] = { "thumbnail_font_color", { 0.425, 0.425, 0.425, 1.0 } },
          [DT_GUI_COLOR_THUMBNAIL_SELECTED_FONT] = { "thumbnail_selected_font_color", { 0.5, 0.5, 0.5, 1.0 } },
          [DT_GUI_COLOR_THUMBNAIL_HOVER_FONT] = { "thumbnail_hover_font_color", { 0.7, 0.7, 0.7, 1.0 } },
          [DT_GUI_COLOR_THUMBNAIL_BORDER] = { "thumbnail_border_color", { 0.1, 0.1, 0.1, 1.0 } },
          [DT_GUI_COLOR_THUMBNAIL_SELECTED_BORDER] = { "thumbnail_selected_border_color", { 0.9, 0.9, 0.9, 1.0 } },
          [DT_GUI_COLOR_FILMSTRIP_BG] = { "filmstrip_bg_color", { 0.2, 0.2, 0.2, 1.0 } },
          [DT_GUI_COLOR_TIMELINE_BG] = { "timeline_bg_color", { 0.4, 0.4, 0.4, 1.0 } },
          [DT_GUI_COLOR_TIMELINE_FG] = { "timeline_fg_color", { 0.8, 0.8, 0.8, 1.0 } },
          [DT_GUI_COLOR_TIMELINE_TEXT_BG] = { "timeline_text_bg_color", { 0., 0., 0., 0.8 } },
          [DT_GUI_COLOR_TIMELINE_TEXT_FG] = { "timeline_text_fg_color", { 1., 1., 1., 0.9 } },
          [DT_GUI_COLOR_CULLING_SELECTED_BORDER] = { "culling_selected_border_color", { 0.1, 0.1, 0.1, 1.0 } },
          [DT_GUI_COLOR_CULLING_FILMSTRIP_SELECTED_BORDER]
          = { "culling_filmstrip_selected_border_color", { 0.1, 0.1, 0.1, 1.0 } },
          [DT_GUI_COLOR_PREVIEW_HOVER_BORDER] = { "preview_hover_border_color", { 0.9, 0.9, 0.9, 1.0 } },
          [DT_GUI_COLOR_LOG_BG] = { "log_bg_color", { 0.1, 0.1, 0.1, 1.0 } },
          [DT_GUI_COLOR_LOG_FG] = { "log_fg_color", { 0.6, 0.6, 0.6, 1.0 } },
          [DT_GUI_COLOR_MAP_COUNT_SAME_LOC] = { "map_count_same_loc_color", { 1.0, 1.0, 1.0, 1.0 } },
          [DT_GUI_COLOR_MAP_COUNT_DIFF_LOC] = { "map_count_diff_loc_color", { 1.0, 0.85, 0.0, 1.0 } },
          [DT_GUI_COLOR_MAP_COUNT_BG] = { "map_count_bg_color", { 0.0, 0.0, 0.0, 1.0 } },
          [DT_GUI_COLOR_MAP_LOC_SHAPE_HIGH] = { "map_count_circle_color_h", { 1.0, 1.0, 0.8, 1.0 } },
          [DT_GUI_COLOR_MAP_LOC_SHAPE_LOW] = { "map_count_circle_color_l", { 0.0, 0.0, 0.0, 1.0 } },
          [DT_GUI_COLOR_MAP_LOC_SHAPE_DEF] = { "map_count_circle_color_d", { 1.0, 0.0, 0.0, 1.0 } },
          [DT_GUI_COLOR_COLOR_ASSESSMENT_BG] = { "color_assessment_bg_color", { 0.4663, 0.4663, 0.4663, 1.0} },
          [DT_GUI_COLOR_COLOR_ASSESSMENT_FG] = { "color_assessment_fg_color", { 1.0, 1.0, 1.0, 1.0} } };

  // starting from 1 as DT_GUI_COLOR_BG is not part of this table
  for(int i = 1; i < DT_GUI_COLOR_LAST; i++)
  {
    if(!gtk_style_context_lookup_color(ctx, init[i].name, &c[i]))
    {
      c[i] = init[i].default_col;
    }
  }
}

GdkModifierType dt_key_modifier_state()
{
  guint state = 0;
  GdkWindow *window = gtk_widget_get_window(dt_ui_main_window(darktable.gui->ui));
  gdk_device_get_state
    (gdk_seat_get_pointer(gdk_display_get_default_seat
                          (gdk_window_get_display(window))), window, NULL, &state);
  return state;

/* FIXME double check correct way of doing this (merge conflict with
   Input System NG 20210319)

  GdkKeymap *keymap = gdk_keymap_get_for_display(gdk_display_get_default());
  return gdk_keymap_get_modifier_state(keymap) & gdk_keymap_get_modifier_mask(keymap, GDK_MODIFIER_INTENT_DEFAULT_MOD_MASK);
*/
}

static void _reset_all_bauhaus(GtkNotebook *notebook,
                               GtkWidget *box)
{
  // every widget reset below produces its own history entry, tagged with that
  // widget as its undo target. _dev_undo_start_record_target() drops a change
  // without recording undo when its target matches the previous one and the two
  // fall inside darkroom/undo/merge_same_secs, which keeps a slider drag from
  // filling the undo stack but cannot tell that drag apart from a reset writing
  // to the same slider. without the record opened here, resetting a widget the
  // user has just moved by hand reads as a continuation of the move and the
  // value it held is lost for good. opening one clears the stored target, and
  // the records raised inside the loop nest into it, so the page reverts on a
  // single undo rather than one per widget
  dt_dev_undo_start_record(darktable.develop);

  // toggles go last rather than in widget order: a module may switch one of
  // its own checkboxes on in reaction to one of its sliders changing, so a
  // checkbox reset while sliders are still to come could be undone again by
  // a slider that is reset after it
  for(int toggles_pass = 0; toggles_pass < 2; toggles_pass++)
  {
    for(GList *c = gtk_container_get_children(GTK_CONTAINER(box));
        c;
        c = g_list_delete_link(c, c))
    {
      if(DT_IS_BAUHAUS_WIDGET(c->data)
         && (dt_bauhaus_widget_get_type(c->data) == DT_BAUHAUS_TOGGLE)
            == (toggles_pass == 1))
        dt_bauhaus_widget_reset(GTK_WIDGET(c->data));
    }
  }

  dt_dev_undo_end_record(darktable.develop);

  dt_gui_remove_class(gtk_notebook_get_tab_label(GTK_NOTEBOOK(notebook), box), "changed");
}

static void _notebook_size_callback(GtkNotebook *notebook,
                                    GdkRectangle *allocation,
                                    gpointer *data)
{
  const int n = gtk_notebook_get_n_pages(notebook);
  g_return_if_fail(n > 0);

  GtkRequestedSize *sizes = g_malloc_n(n, sizeof(GtkRequestedSize));

  for(int i = 0; i < n; i++)
  {
    sizes[i].data = gtk_notebook_get_tab_label(notebook,
                                               gtk_notebook_get_nth_page(notebook, i));
    sizes[i].minimum_size = 0;
    GtkRequisition natural_size;
    gtk_widget_get_preferred_size(sizes[i].data, NULL, &natural_size);
    sizes[i].natural_size = natural_size.width;
  }

  GtkAllocation first, last;
  gtk_widget_get_allocation(sizes[0].data, &first);
  gtk_widget_get_allocation(sizes[n - 1].data, &last);

  // ignore tab padding; CSS sets padding for label
  const gint total_space = last.x + last.width - first.x;

  if(total_space > 0)
  {
    gtk_distribute_natural_allocation(total_space, n, sizes);

    for(int i = 0; i < n; i++)
      gtk_widget_set_size_request(sizes[i].data, sizes[i].minimum_size, -1);

    gtk_widget_size_allocate(GTK_WIDGET(notebook), allocation);

    for(int i = 0; i < n; i++)
      gtk_widget_set_size_request(sizes[i].data, -1, -1);
  }

  g_free(sizes);
}

// GTK_STATE_FLAG_PRELIGHT does not seem to get set on the label on
// hover so state-flags-changed cannot update
// darktable.control->element for shortcut mapping
static void _notebook_motion_notify_callback(GtkEventControllerMotion *controller,
                                             gdouble x,
                                             gdouble y,
                                             gpointer user_data)
{
  // a TARGET-phase controller only fires when the notebook itself is the
  // event target, i.e. not while hovering the tab labels - same gate as the
  // old gtk_get_event_widget() check
  GtkNotebook *notebook = GTK_NOTEBOOK(dt_gui_get_widget(controller));
  GtkAllocation notebook_alloc, label_alloc;
  gtk_widget_get_allocation(GTK_WIDGET(notebook), &notebook_alloc);

  const int n = gtk_notebook_get_n_pages(notebook);
  for(int i = 0; i < n; i++)
  {
    gtk_widget_get_allocation(gtk_notebook_get_tab_label
                              (notebook, gtk_notebook_get_nth_page(notebook, i)),
                              &label_alloc);
    if(x + notebook_alloc.x < label_alloc.x + label_alloc.width)
    {
      darktable.control->element = i;
      break;
    }
  }
}

static float _action_process_tabs(const gpointer target,
                                  const dt_action_element_t element,
                                  const dt_action_effect_t effect,
                                  const float move_size)
{
  GtkNotebook *notebook = GTK_NOTEBOOK(target);
  GtkWidget *reset_page = gtk_notebook_get_nth_page(notebook, element);

  if(DT_PERFORM_ACTION(move_size))
  {
    switch(effect)
    {
    case DT_ACTION_EFFECT_ACTIVATE:
      gtk_notebook_set_current_page(notebook, element);
      break;
    case DT_ACTION_EFFECT_NEXT:
      gtk_notebook_next_page(notebook);
      break;
    case DT_ACTION_EFFECT_PREVIOUS:
      gtk_notebook_prev_page(notebook);
      break;
    case DT_ACTION_EFFECT_RESET:;
      _reset_all_bauhaus(notebook, reset_page);
      dt_action_widget_toast(NULL, GTK_WIDGET(notebook), "%s %s",
                             gtk_notebook_get_tab_label_text(notebook, reset_page),
                             _("reset"));
      break;
    default:
      dt_print(DT_DEBUG_ALWAYS,
               "[_action_process_tabs] unknown shortcut effect (%d) for tabs",
               effect);
      break;
    }
  }

  if(effect == DT_ACTION_EFFECT_RESET)
    return gtk_style_context_has_class
      (gtk_widget_get_style_context
       (gtk_notebook_get_tab_label(notebook, reset_page)), "changed");

  const int c = gtk_notebook_get_current_page(notebook);

  if(DT_PERFORM_ACTION(move_size))
    dt_action_widget_toast
      (NULL, GTK_WIDGET(notebook),
       gtk_notebook_get_tab_label_text(notebook, gtk_notebook_get_nth_page(notebook, c)));

  return -1 - c + (c == element ? DT_VALUE_PATTERN_ACTIVE : 0);
}

static void _find_notebook(GtkWidget *widget,
                           GtkWidget **p)
{
  if(*p || !gtk_widget_get_visible(widget)) return;
  if(GTK_IS_NOTEBOOK(widget))
    *p = widget;
  else if(GTK_IS_CONTAINER(widget))
    gtk_container_foreach(GTK_CONTAINER(widget), (GtkCallback)_find_notebook, p);
}

static float _action_process_focus_tabs(const gpointer target,
                                        const dt_action_element_t element,
                                        const dt_action_effect_t effect,
                                        const float move_size)
{
  GtkWidget *notebook = NULL;
  _find_notebook(target, &notebook);

  if(notebook)
    return _action_process_tabs(notebook, element, effect, move_size);

  if(DT_PERFORM_ACTION(move_size))
    dt_action_widget_toast(&darktable.control->actions_focus, NULL, _("does not contain pages"));
  return NAN;
}

const gchar *dt_action_effect_tabs[]
  = { N_("activate"),
      N_("next"),
      N_("previous"),
      N_("reset"),
      NULL };

static GtkNotebook *_current_notebook = NULL;
static dt_action_def_t *_current_action_def = NULL;

GtkNotebook *dt_ui_notebook_new(dt_action_def_t *def)
{
  _current_notebook = GTK_NOTEBOOK(gtk_notebook_new());
  if(!def->name)
  {
    _current_action_def = def;
    def->name = "tabs";
    def->process = _action_process_tabs;
  }

  gtk_drag_dest_unset(GTK_WIDGET(_current_notebook));
  // a tab click grabs focus for the notebook, and the side panel viewport
  // clamps its scroll position to the focused widget; for a notebook taller
  // than the panel that scrolls the tabs to the top of the panel
  gtk_widget_set_can_focus(GTK_WIDGET(_current_notebook), FALSE);
  return _current_notebook;
}

static void _notebook_scroll_callback(GtkEventControllerScroll *controller,
                                      gdouble dx,
                                      gdouble dy,
                                      gpointer user_data)
{
  if(dt_gui_ignore_scroll_controller(controller)) return;

  // the DISCRETE controller already accumulated smooth deltas into units
  const int delta_x = (int)dx, delta_y = (int)dy;
  if(delta_x == 0 && delta_y == 0) return;

  // RIGHT: delta_x > 0, DOWN: delta_y > 0 -> next, like in filmstrip and lists
  const int delta = abs(delta_x) > abs(delta_y) ? -delta_x : -delta_y;
  _action_process_tabs(GTK_NOTEBOOK(dt_gui_get_widget(controller)),
                       DT_ACTION_EFFECT_DEFAULT_KEY,
                       delta < 0
                       ? DT_ACTION_EFFECT_NEXT
                       : DT_ACTION_EFFECT_PREVIOUS, delta);
}

static void _notebook_button_press_callback(GtkGestureSingle *gesture,
                                            gint n_press,
                                            gdouble x,
                                            gdouble y,
                                            gpointer user_data)
{
  if(n_press != 2) return;

  GtkNotebook *notebook = GTK_NOTEBOOK(dt_gui_get_widget(gesture));
  _reset_all_bauhaus(notebook, gtk_notebook_get_nth_page(notebook, gtk_notebook_get_current_page(notebook)));
}

#if !GTK_CHECK_VERSION(4, 0, 0)
// page of a dt_ui_notebook: a vertical box that requests no height unless it
// is the current page. the GTK3 GtkNotebook requests the height of its tallest
// page, so this makes the notebook as tall as the page it shows
typedef struct
{
  GtkBox parent;
} GtkDarktableNotebookPage;

typedef struct
{
  GtkBoxClass parent_class;
} GtkDarktableNotebookPageClass;

G_DEFINE_TYPE(GtkDarktableNotebookPage, _notebook_page, GTK_TYPE_BOX)

static gboolean _notebook_page_is_current(GtkWidget *page)
{
  GtkWidget *notebook = gtk_widget_get_parent(page);
  return !GTK_IS_NOTEBOOK(notebook)
    || gtk_notebook_page_num(GTK_NOTEBOOK(notebook), page)
       == gtk_notebook_get_current_page(GTK_NOTEBOOK(notebook));
}

static void _notebook_page_get_preferred_height(GtkWidget *widget,
                                                gint *minimum,
                                                gint *natural)
{
  if(_notebook_page_is_current(widget))
    GTK_WIDGET_CLASS(_notebook_page_parent_class)->get_preferred_height
      (widget, minimum, natural);
  else
    *minimum = *natural = 0;
}

static void _notebook_page_get_preferred_height_for_width(GtkWidget *widget,
                                                          gint width,
                                                          gint *minimum,
                                                          gint *natural)
{
  if(_notebook_page_is_current(widget))
    GTK_WIDGET_CLASS(_notebook_page_parent_class)->get_preferred_height_for_width
      (widget, width, minimum, natural);
  else
    *minimum = *natural = 0;
}

static void _notebook_page_get_preferred_height_and_baseline_for_width(GtkWidget *widget,
                                                                       gint width,
                                                                       gint *minimum,
                                                                       gint *natural,
                                                                       gint *minimum_baseline,
                                                                       gint *natural_baseline)
{
  if(_notebook_page_is_current(widget))
    GTK_WIDGET_CLASS(_notebook_page_parent_class)->get_preferred_height_and_baseline_for_width
      (widget, width, minimum, natural, minimum_baseline, natural_baseline);
  else
  {
    *minimum = *natural = 0;
    if(minimum_baseline) *minimum_baseline = -1;
    if(natural_baseline) *natural_baseline = -1;
  }
}

static void _notebook_page_class_init(GtkDarktableNotebookPageClass *class)
{
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(class);

  widget_class->get_preferred_height = _notebook_page_get_preferred_height;
  widget_class->get_preferred_height_for_width
    = _notebook_page_get_preferred_height_for_width;
  widget_class->get_preferred_height_and_baseline_for_width
    = _notebook_page_get_preferred_height_and_baseline_for_width;
}

static void _notebook_page_init(GtkDarktableNotebookPage *page)
{
}

// GTK caches the height each page requested, and switching pages only
// queues a resize of the notebook, so the pages have to be invalidated too
static void _notebook_switch_page_callback(GtkNotebook *notebook,
                                           GtkWidget *page,
                                           guint page_num,
                                           gpointer user_data)
{
  gtk_container_foreach(GTK_CONTAINER(notebook),
                        (GtkCallback)gtk_widget_queue_resize, NULL);
}
#endif

GtkWidget *dt_ui_notebook_page(GtkNotebook *notebook,
                               const char *text,
                               const char *tooltip)
{
  if(notebook != _current_notebook)
  {
    _current_notebook = 0;
    _current_action_def = 0;
  }
  GtkWidget *label = gtk_label_new(_(text));
#if GTK_CHECK_VERSION(4, 0, 0)
  GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
#else
  GtkWidget *page = g_object_new(_notebook_page_get_type(),
                                 "orientation", GTK_ORIENTATION_VERTICAL, NULL);
#endif
  if(strlen(text) > 2)
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
  gtk_widget_set_tooltip_text(label, tooltip ? tooltip : _(text));
  gtk_widget_set_has_tooltip(GTK_WIDGET(notebook), FALSE);

  const gint page_num = gtk_notebook_append_page(notebook, page, label);
#if GTK_CHECK_VERSION(4, 0, 0)
  // the GTK4 GtkNotebook keeps its pages in a GtkStack, which requests the
  // height of its tallest child unless it is told not to
  GtkWidget *stack = gtk_widget_get_parent(page);
  if(GTK_IS_STACK(stack))
    gtk_stack_set_vhomogeneous(GTK_STACK(stack), FALSE);
#endif
  gtk_container_child_set(GTK_CONTAINER(notebook), page,
                          "tab-expand", TRUE, "tab-fill", TRUE, NULL);
  if(page_num == 1 &&
     !g_signal_handler_find(G_OBJECT(notebook),
                            G_SIGNAL_MATCH_FUNC, 0, 0, NULL, _notebook_size_callback, NULL))
  {
    g_signal_connect(G_OBJECT(notebook), "size-allocate",
                     G_CALLBACK(_notebook_size_callback), NULL);
#if !GTK_CHECK_VERSION(4, 0, 0)
    g_signal_connect_after(G_OBJECT(notebook), "switch-page",
                           G_CALLBACK(_notebook_switch_page_callback), NULL);
#endif
    dt_gui_connect_motion(GTK_WIDGET(notebook), _notebook_motion_notify_callback, NULL, NULL, NULL);
    dt_gui_connect_scroll(GTK_WIDGET(notebook),
                          GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES | GTK_EVENT_CONTROLLER_SCROLL_DISCRETE,
                          _notebook_scroll_callback, NULL);
    GtkGestureSingle *const notebook_click =
      dt_gui_connect_click(GTK_WIDGET(notebook), _notebook_button_press_callback, NULL, NULL);
#if GTK_CHECK_VERSION(4, 0, 0)
    (void)notebook_click;
#else
    /* GtkNotebook overrides the button-press class handler and never chains
     * up to gtk_widget_real_button_event(), so a BUBBLE-phase gesture never
     * sees notebook presses; TARGET phase dispatches from
     * gtk_widget_event_internal() for events delivered to the notebook
     * itself (tab presses do target it -- GtkLabel has no own window). */
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(notebook_click), GTK_PHASE_TARGET);
#endif
  }
  if(_current_action_def)
  {
    dt_action_element_def_t *elements =
      calloc(page_num + 2, sizeof(dt_action_element_def_t));
    if(_current_action_def->elements)
      memcpy(elements, _current_action_def->elements,
             page_num * sizeof(dt_action_element_def_t));
    elements[page_num].name = text;
    elements[page_num].effects = dt_action_effect_tabs;
    if(_current_action_def->elements)
      free((void *)_current_action_def->elements);
    _current_action_def->elements = elements;
  }

  return page;
}

const dt_action_element_def_t _action_elements_tabs_all_rgb[]
  = { { N_("all"  ), dt_action_effect_tabs },
      { N_("red"  ), dt_action_effect_tabs },
      { N_("green"), dt_action_effect_tabs },
      { N_("blue" ), dt_action_effect_tabs },
      { NULL       , dt_action_effect_tabs } };

const dt_action_def_t dt_action_def_tabs_all_rgb
  = { N_("tabs"),
      _action_process_tabs,
      _action_elements_tabs_all_rgb };

const dt_action_def_t dt_action_def_tabs_rgb
  = { N_("tabs"),
      _action_process_tabs,
      _action_elements_tabs_all_rgb + 1 };

const dt_action_def_t dt_action_def_tabs_none
  = { N_("tabs"),
      _action_process_tabs,
      _action_elements_tabs_all_rgb + 4 };

static const dt_action_def_t _action_def_focus_tabs
  = { N_("tabs"),
      _action_process_focus_tabs,
      DT_ACTION_ELEMENTS_NUM(tabs),
      NULL, TRUE };

static void _get_height_if_visible(GtkWidget *w,
                                   gint *height)
{
  if(gtk_widget_get_visible(w)) *height = gtk_widget_get_allocated_height(w);
}

static gint _get_container_row_heigth(GtkWidget *w)
{
  gint height = DT_PIXEL_APPLY_DPI(10);

  if(GTK_IS_TREE_VIEW(w))
  {
    gint row_height = 0;

    const gint num_columns = gtk_tree_view_get_n_columns(GTK_TREE_VIEW(w));
    for(int c = 0; c < num_columns; c++)
    {
      gint cell_height = 0;
      gtk_tree_view_column_cell_get_size(gtk_tree_view_get_column(GTK_TREE_VIEW(w), c),
                                        NULL, NULL, NULL, NULL, &cell_height);
      if(cell_height > row_height) row_height = cell_height;
    }
    /* GtkTreeView's vertical-separator style property defaults to 2 (GTK3 source: #define _TREE_VIEW_VERTICAL_SEPARATOR 2) */
    if(row_height > 0) height = row_height + 2;
  }
  else if(GTK_IS_TEXT_VIEW(w))
  {
    PangoLayout *layout = gtk_widget_create_pango_layout(w, "X");
    pango_layout_get_pixel_size(layout, NULL, &height);
    g_object_unref(layout);
  }
  else
    gtk_container_foreach(GTK_CONTAINER(w), (GtkCallback)_get_height_if_visible, &height);

  return height;
}

static gboolean _resize_wrap_draw(GtkWidget *w,
                                  void *cr,
                                  const char *config_str)
{
  GtkWidget *sw = gtk_widget_get_parent(w);
  if(GTK_IS_VIEWPORT(sw)) sw = gtk_widget_get_parent(sw);

  const gint increment = _get_container_row_heigth(w);

  gint height = dt_conf_get_int(config_str);

  const gint max_height = DT_PIXEL_APPLY_DPI(1000);

  height = (height < 1) ? 1 : (height > max_height) ? max_height : height;

  dt_conf_set_int(config_str, height);

  gint content_height;
  gtk_widget_get_preferred_height(w, NULL, &content_height);

  const gint min_height =
    -gtk_scrolled_window_get_min_content_height(GTK_SCROLLED_WINDOW(sw));

  if(content_height < min_height) content_height = min_height;

  if(height > content_height) height = content_height;

  height += increment - 1;
  height -= height % increment;

  GtkBorder padding, margin;
  gtk_style_context_get_padding(gtk_widget_get_style_context(w),
                                gtk_widget_get_state_flags(w),
                                &padding);
  gtk_style_context_get_margin(gtk_widget_get_style_context(sw),
                               gtk_widget_get_state_flags(sw),
                               &margin);

  gint old_height = 0;
  gtk_widget_get_size_request(sw, NULL, &old_height);
  const gint new_height =
    height + padding.top + padding.bottom + margin.top + margin.bottom;

  if(new_height != old_height)
  {
    gtk_widget_set_size_request(sw, -1, new_height);

    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(sw));
    gint value = gtk_adjustment_get_value(adj);
    value -= value % increment;
    gtk_adjustment_set_value(adj, value);
  }

  return FALSE;
}

static gboolean _resize_wrap_scroll(GtkScrolledWindow *sw,
                                    GdkEventScroll *event,
                                    const char *config_str)
{
  // no move needed
  int delta_y = 0;
  dt_gui_get_scroll_unit_delta((const GdkEvent *)event, &delta_y);

  if(delta_y == 0 )
    return FALSE;

  GtkWidget *w = gtk_bin_get_child(GTK_BIN(sw));

  if(GTK_IS_VIEWPORT(w))
    w = gtk_bin_get_child(GTK_BIN(w));

  const gint increment = _get_container_row_heigth(w);

  if(dt_modifier_is(dt_gdk_event_get_state(event), GDK_SHIFT_MASK | GDK_MOD1_MASK))
  {
    const gint new_size = dt_conf_get_int(config_str) + increment*delta_y;

    dt_toast_log(_("never show more than %d lines"), 1 + new_size / increment);

    dt_conf_set_int(config_str, new_size);
    gtk_widget_queue_draw(w);
  }
  else
  {
    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(sw);

    const gint before = gtk_adjustment_get_value(adj);

    gint value = before + increment*delta_y;

    value -= value % increment;
    gtk_adjustment_set_value(adj, value);
    const gint after = gtk_adjustment_get_value(adj);

    if(after == before)
      gtk_propagate_event(gtk_widget_get_parent(GTK_WIDGET(sw)), (GdkEvent*)event);
  }

  return TRUE;
}

static gboolean _scroll_wrap_height(GtkWidget *w,
                                    const GdkEventScroll *event,
                                    const char *config_str)
{
  if(dt_modifier_is(dt_gdk_event_get_state(event), GDK_SHIFT_MASK | GDK_MOD1_MASK))
  {
    int delta_y;
    if(dt_gui_get_scroll_unit_delta((const GdkEvent *)event, &delta_y))
    {
      //adjust height
      const int height = dt_conf_get_int(config_str) + delta_y;
      dt_conf_set_int(config_str, height);
      dtgtk_drawing_area_set_height(w, height);
    }
    return TRUE;
  }

  return FALSE;
}

#if GTK_CHECK_VERSION(4, 0, 0)
/* GTK4 version of _resize_wrap_scroll: the scroll controller callback can
 * return GDK_EVENT_PROPAGATE, so the "at the end of the inner scrolled
 * window, let the parent scroll" pass-through is expressible (the GTK3
 * handler had to gtk_propagate_event() manually).  CAPTURE phase runs before
 * the scrolled window's own BUBBLE controller, so no double scroll. */
static gboolean _resize_wrap_scroll_controller(GtkEventControllerScroll *controller,
                                               gdouble dx,
                                               gdouble dy,
                                               gpointer user_data)
{
  GtkScrolledWindow *sw = GTK_SCROLLED_WINDOW(dt_gui_get_widget(controller));
  const char *config_str = user_data;
  const GdkModifierType state =
    dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(controller));
  const int delta_y = (int)dy;
  if(delta_y == 0) return GDK_EVENT_PROPAGATE;

  GtkWidget *w = gtk_bin_get_child(GTK_BIN(sw));
  if(GTK_IS_VIEWPORT(w)) w = gtk_bin_get_child(GTK_BIN(w));

  const gint increment = _get_container_row_heigth(w);

  if(dt_modifier_is(state, GDK_SHIFT_MASK | GDK_MOD1_MASK))
  {
    const gint new_size = dt_conf_get_int(config_str) + increment * delta_y;

    dt_toast_log(_("never show more than %d lines"), 1 + new_size / increment);

    dt_conf_set_int(config_str, new_size);
    gtk_widget_queue_draw(w);
    return GDK_EVENT_STOP;
  }

  GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(sw);

  const gint before = gtk_adjustment_get_value(adj);

  gint value = before + increment * delta_y;

  value -= value % increment;
  gtk_adjustment_set_value(adj, value);
  const gint after = gtk_adjustment_get_value(adj);

  // pass through to the parent scrolled window when the inner one can't move
  return after == before ? GDK_EVENT_PROPAGATE : GDK_EVENT_STOP;
}

/* GTK4 version of _scroll_wrap_height: the drawing area has no scrolled
 * window of its own, so plain scrolls propagate to the panel's scrolled
 * window (the GTK3 handler returned FALSE for that). */
static gboolean _scroll_wrap_height_controller(GtkEventControllerScroll *controller,
                                               gdouble dx,
                                               gdouble dy,
                                               gpointer user_data)
{
  GtkWidget *w = dt_gui_get_widget(controller);
  const char *config_str = user_data;
  const GdkModifierType state =
    dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(controller));

  if(dt_modifier_is(state, GDK_SHIFT_MASK | GDK_MOD1_MASK))
  {
    const int delta_y = (int)dy;
    if(delta_y != 0)
    {
      //adjust height
      const int height = dt_conf_get_int(config_str) + delta_y;
      dt_conf_set_int(config_str, height);
      dtgtk_drawing_area_set_height(w, height);
    }
    return GDK_EVENT_STOP;
  }

  // otherwise let the enclosing scrolled window handle it
  return GDK_EVENT_PROPAGATE;
}
#endif

#define DT_RESIZE_WRAP_STATE_KEY "dt-resize-wrap-state"

typedef struct dt_resize_wrap_state_t
{
  gboolean dragging;
  gboolean handle_hover;
  gboolean pointer_inside;
} dt_resize_wrap_state_t;

static dt_resize_wrap_state_t *_resize_wrap_state(GtkWidget *widget)
{
  return g_object_get_data(G_OBJECT(widget), DT_RESIZE_WRAP_STATE_KEY);
}

static void _resize_wrap_set_handle_hover(GtkWidget *widget,
                                          dt_resize_wrap_state_t *state,
                                          const gboolean handle_hover)
{
  if(state->handle_hover == handle_hover) return;
  state->handle_hover = handle_hover;
  dt_gui_cursor_set(widget,
                    handle_hover ? "ns-resize" : NULL,
                    "resize-wrap/handle");
}

static gboolean _resize_wrap_draw_handle(GtkWidget *w,
                                         void *cr,
                                         gpointer user_data)
{
  dt_resize_wrap_state_t *state = _resize_wrap_state(w);
  if(!state || !state->pointer_inside)
    return FALSE;

  GtkAllocation allocation;
  gtk_widget_get_allocation(w, &allocation);

  set_color(cr, state->handle_hover
                ? darktable.bauhaus->color_fg_hover
                : darktable.bauhaus->color_fg_insensitive);
  cairo_move_to(cr, allocation.width / 8 * 3,
                allocation.height - DT_RESIZE_HANDLE_SIZE / 4 * 3);
  cairo_line_to(cr, allocation.width / 8 * 5,
                allocation.height - DT_RESIZE_HANDLE_SIZE / 4 * 3);
  cairo_set_line_width(cr, DT_RESIZE_HANDLE_SIZE / 2);
  cairo_stroke(cr);

  return FALSE;
}

/* Keep resize state per wrapper. Multiple metadata rows can contain resize
 * wrappers at once; shared hover/drag state lets one row clear another row's
 * cursor. */
static void _resize_wrap_motion_controller(GtkEventControllerMotion *controller,
                                           gdouble x,
                                           gdouble y,
                                           gpointer user_data)
{
  GtkWidget *widget = dt_gui_get_widget(controller);
  dt_resize_wrap_state_t *state = _resize_wrap_state(widget);
  const char *config_str = user_data;
  if(!state) return;

  if(state->dragging)
  {
    // keeps resize box from shrinking when user clicks above very
    // bottom of handle
    const int new_height = round(y + 0.5 * DT_RESIZE_HANDLE_SIZE);
    if(DTGTK_IS_DRAWING_AREA(widget))
    {
      // enforce configuration limits
      dt_conf_set_int(config_str, new_height);
      const int height = dt_conf_get_int(config_str);
      dtgtk_drawing_area_set_height(widget, height);
    }
    else
    {
      dt_conf_set_int(config_str, new_height);
      gtk_widget_queue_draw(gtk_bin_get_child(GTK_BIN(gtk_bin_get_child(GTK_BIN(widget)))));
    }
    return;
  }

  /* motion-controller coordinates are relative to the controller's widget,
   * including when the event bubbled from a child window.  The old event
   * signal only reached this wrapper for events from its own window, so
   * retaining that window check leaves the resize cursor and indicator stale
   * over wrapped tree views and scrolled widgets */
  const gboolean pointer_inside_changed = !state->pointer_inside;
  state->pointer_inside = TRUE;
  gboolean redraw = pointer_inside_changed;
  if(!(dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(controller)) & GDK_BUTTON1_MASK))
  {
    const gboolean handle_hover =
      y >= gtk_widget_get_allocated_height(widget) - DT_RESIZE_HANDLE_SIZE;
    if(handle_hover != state->handle_hover)
    {
      _resize_wrap_set_handle_hover(widget, state, handle_hover);
      redraw = TRUE;
    }
  }
  if(redraw)
    gtk_widget_queue_draw(widget);
}

static void _resize_wrap_button_pressed(GtkGestureSingle *gesture,
                                        gint n_press,
                                        gdouble x,
                                        gdouble y,
                                        gpointer user_data)
{
  GtkWidget *widget = dt_gui_get_widget(gesture);
  dt_resize_wrap_state_t *state = _resize_wrap_state(widget);
  if(!state) return;
  if(y >= gtk_widget_get_allocated_height(widget) - DT_RESIZE_HANDLE_SIZE
     && gtk_gesture_single_get_current_button(gesture) == GDK_BUTTON_PRIMARY)
  {
    // The resize wrapper and some wrapped drawing areas (notably scopes) can
    // have more than one gesture on the same widget.  Claim the sequence at
    // the handle so the wrapped widget cannot start its own drag as well.
    dt_gui_claim(gesture);
    state->dragging = TRUE;
    // go through the hover setter rather than setting the cursor directly, so
    // that handle_hover records the cursor now on the widget. The release path
    // only clears it when it sees handle_hover change back to FALSE, so a
    // press that arrives without a preceding hover motion -- the motion
    // handler ignores events coming from a child window -- would otherwise
    // leave "ns-resize" on the widget for good.
    _resize_wrap_set_handle_hover(widget, state, TRUE);
  }
  else
    dt_gui_deny(gesture);
}

static void _resize_wrap_button_released(GtkGestureSingle *gesture,
                                         gint n_press,
                                         gdouble x,
                                         gdouble y,
                                         gpointer user_data)
{
  GtkWidget *widget = dt_gui_get_widget(gesture);
  dt_resize_wrap_state_t *state = _resize_wrap_state(widget);
  if(!state || !state->dragging) return;

  state->dragging = FALSE;
  _resize_wrap_set_handle_hover
    (widget, state,
     y >= gtk_widget_get_allocated_height(widget) - DT_RESIZE_HANDLE_SIZE);
  gtk_widget_queue_draw(widget);
}

static void _resize_wrap_enter_leave_controller(GtkEventControllerMotion *controller,
                                                gpointer user_data,
                                                const gboolean is_enter)
{
  GtkWidget *widget = dt_gui_get_widget(controller);

  // the crossing detail/mode distinguish child crossings and grab-break
  // leaves; with the BUBBLE-phase motion controller they arrive as the
  // controller's current event, exactly as the old signal's GdkEventCrossing
  GdkCrossingMode mode = GDK_CROSSING_NORMAL;
  GdkNotifyType detail = GDK_NOTIFY_NONLINEAR;
  GdkEvent *event = dt_gui_get_current_event(GTK_EVENT_CONTROLLER(controller));
  if(event)
  {
#if GTK_CHECK_VERSION(4, 0, 0)
    mode = gdk_crossing_event_get_mode(event);
    detail = gdk_crossing_event_get_detail(event);
#else
    mode = event->crossing.mode;
    detail = event->crossing.detail;
#endif
  }

  dt_resize_wrap_state_t *state = _resize_wrap_state(widget);
  if(!state)
  {
#if !GTK_CHECK_VERSION(4, 0, 0)
    if(event) gdk_event_free(event);
#endif
    return;
  }

  state->pointer_inside =
    is_enter || detail == GDK_NOTIFY_INFERIOR || state->dragging;

  if(!is_enter && !state->dragging)
    _resize_wrap_set_handle_hover(widget, state, FALSE);

  gtk_widget_queue_draw(widget);

  if(mode == GDK_CROSSING_GTK_UNGRAB && state->dragging)
  {
    state->dragging = FALSE;
    state->pointer_inside = FALSE;
    _resize_wrap_set_handle_hover(widget, state, FALSE);
  }
#if !GTK_CHECK_VERSION(4, 0, 0)
  if(event) gdk_event_free(event);
#endif
}

static void _resize_wrap_enter_controller(GtkEventControllerMotion *controller,
                                          gdouble x,
                                          gdouble y,
                                          gpointer user_data)
{
  _resize_wrap_enter_leave_controller(controller, user_data, TRUE);
}

static void _resize_wrap_leave_controller(GtkEventControllerMotion *controller,
                                          gpointer user_data)
{
  _resize_wrap_enter_leave_controller(controller, user_data, FALSE);
}


GtkWidget *dt_ui_resize_wrap(GtkWidget *w,
                             const gint min_size,
                             char *config_str)
{
  if(!w)
    w = dtgtk_drawing_area_new_with_height(min_size);

  gtk_widget_set_has_tooltip(w, TRUE);
  g_object_set_data(G_OBJECT(w), "scroll-resize-tooltip", GINT_TO_POINTER(TRUE));

  if(DTGTK_IS_DRAWING_AREA(w))
  {
    const float height = dt_conf_get_int(config_str);
    dtgtk_drawing_area_set_height(w, height);
#if GTK_CHECK_VERSION(4, 0, 0)
    GtkEventController *scroll = gtk_event_controller_scroll_new
      (w, GTK_EVENT_CONTROLLER_SCROLL_VERTICAL | GTK_EVENT_CONTROLLER_SCROLL_DISCRETE);
    dt_gui_add_controller(w, scroll);
    g_signal_connect(scroll, "scroll", G_CALLBACK(_scroll_wrap_height_controller), config_str);
#else
    g_signal_connect(G_OBJECT(w), "scroll-event",
                     G_CALLBACK(_scroll_wrap_height), config_str);
#endif
  }
  else
  {
    GtkWidget *sw = dt_gui_scroll_wrap(w);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_height
      (GTK_SCROLLED_WINDOW(sw), - DT_PIXEL_APPLY_DPI(min_size));
#if GTK_CHECK_VERSION(4, 0, 0)
    GtkEventController *scroll = gtk_event_controller_scroll_new
      (sw, GTK_EVENT_CONTROLLER_SCROLL_VERTICAL | GTK_EVENT_CONTROLLER_SCROLL_DISCRETE);
    gtk_event_controller_set_propagation_phase(scroll, GTK_PHASE_CAPTURE);
    dt_gui_add_controller(sw, scroll);
    g_signal_connect(scroll, "scroll", G_CALLBACK(_resize_wrap_scroll_controller), config_str);
#else
    g_signal_connect(G_OBJECT(sw), "scroll-event",
                     G_CALLBACK(_resize_wrap_scroll), config_str);
#endif
    g_signal_connect(G_OBJECT(w), "draw",
                     G_CALLBACK(_resize_wrap_draw), config_str);
    gtk_widget_set_margin_bottom(sw, DT_RESIZE_HANDLE_SIZE);
    w = gtk_event_box_new();
    gtk_container_add(GTK_CONTAINER(w), sw);
  }

  g_object_set_data_full(G_OBJECT(w), DT_RESIZE_WRAP_STATE_KEY,
                         g_new0(dt_resize_wrap_state_t, 1), g_free);

  gtk_widget_add_events(w, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK
                         | GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK
                         | GDK_POINTER_MOTION_MASK | darktable.gui->scroll_mask);

  // resize handle interaction: claim the press before interactive graph
  // gestures on the same drawing area, and keep resize motion in capture too
  // so claimed drags still update the size
  GtkGestureSingle *resize_click =
    dt_gui_connect_click(w, _resize_wrap_button_pressed,
                         _resize_wrap_button_released, config_str);
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(resize_click),
                                             GTK_PHASE_CAPTURE);
  {
    GtkEventController *motion = gtk_event_controller_motion_new(w);
    /* keep resize motion in capture too: claiming the press stops later
     * target/bubble handlers, so a bubble-phase resize controller would not
     * receive the drag motion */
    gtk_event_controller_set_propagation_phase(motion, GTK_PHASE_CAPTURE);
    dt_gui_add_controller(w, motion);
    g_signal_connect(motion, "motion", G_CALLBACK(_resize_wrap_motion_controller), config_str);
    g_signal_connect(motion, "enter", G_CALLBACK(_resize_wrap_enter_controller), config_str);
    g_signal_connect(motion, "leave", G_CALLBACK(_resize_wrap_leave_controller), config_str);
  }
  g_signal_connect_after(G_OBJECT(w), "draw",
                         G_CALLBACK(_resize_wrap_draw_handle), NULL);

  return w;
}

gboolean dt_gui_container_has_children(GtkContainer *container)
{
  g_return_val_if_fail(GTK_IS_CONTAINER(container), FALSE);
  GList *children = gtk_container_get_children(container);
  const gboolean has_children = children != NULL;
  g_list_free(children);
  return has_children;
}

int dt_gui_container_num_children(GtkContainer *container)
{
  g_return_val_if_fail(GTK_IS_CONTAINER(container), FALSE);
  GList *children = gtk_container_get_children(container);
  const int num_children = g_list_length(children);
  g_list_free(children);
  return num_children;
}

GtkWidget *dt_gui_container_first_child(GtkContainer *container)
{
  g_return_val_if_fail(GTK_IS_CONTAINER(container), NULL);
  GList *children = gtk_container_get_children(container);
  GtkWidget *child = children ? (GtkWidget*)children->data : NULL;
  g_list_free(children);
  return child;
}

GtkWidget *dt_gui_container_nth_child(GtkContainer *container,
                                      const int which)
{
  g_return_val_if_fail(GTK_IS_CONTAINER(container), NULL);
  GList *children = gtk_container_get_children(container);
  GtkWidget *child = (GtkWidget*)g_list_nth_data(children, which);
  g_list_free(children);
  return child;
}

static void _remove_child(GtkWidget *widget,
                          const gpointer data)
{
  gtk_container_remove((GtkContainer*)data, widget);
}

void dt_gui_container_remove_children(GtkContainer *container)
{
  g_return_if_fail(GTK_IS_CONTAINER(container));
  gtk_container_foreach(container, _remove_child, container);
}

static void _delete_child(GtkWidget *widget,
                          const gpointer data)
{
  (void)data;  // avoid unreferenced-parameter warning
  gtk_widget_destroy(widget);
}

void dt_gui_container_destroy_children(GtkContainer *container)
{
  g_return_if_fail(GTK_IS_CONTAINER(container));
  gtk_container_foreach(container, _delete_child, NULL);
}

gboolean dt_gui_forward_scroll(GtkEventControllerScroll *controller,
                               GtkWidget *target)
{
#if !GTK_CHECK_VERSION(4, 0, 0)
  GdkEvent *event = dt_gui_get_current_event(GTK_EVENT_CONTROLLER(controller));
  if(!event) return FALSE;
  gtk_widget_event(target, event);
  gdk_event_free(event);
  return TRUE;
#else
  /* GTK4: no gtk_widget_event() -- reimplement as a scroll controller on the
   * target widget (see the declaration in gtk.h). */
  (void)controller;
  (void)target;
  return FALSE;
#endif
}

// draw rounded rectangle
void dt_gui_draw_rounded_rectangle(cairo_t *cr,
                                   const float width,
                                   const float height,
                                   const float x,
                                   const float y)
{
  const float radius = height / 5.0f;
  cairo_new_sub_path(cr);
  cairo_arc(cr, x + width - radius, y + radius, radius, -M_PI_2, 0);
  cairo_arc(cr, x + width - radius, y + height - radius, radius, 0, M_PI_2);
  cairo_arc(cr, x + radius, y + height - radius, radius, M_PI_2, M_PI);
  cairo_arc(cr, x + radius, y + radius, radius, M_PI, 1.5 * M_PI);
  cairo_close_path(cr);
  cairo_fill(cr);
}

void dt_gui_widget_reallocate_now(GtkWidget *widget)
{
  GtkAllocation allocation = {};
  gtk_widget_get_allocation(widget, &allocation);
  if(allocation.width > 1)
    gtk_widget_size_allocate(widget, &allocation);
  gtk_widget_queue_resize(widget);
}

gboolean dt_gui_search_start(GtkWidget *widget,
                             GdkEventKey *event,
                             GtkSearchEntry *entry)
{
  if(gtk_search_entry_handle_event(entry, (GdkEvent *)event))
  {
    gtk_entry_grab_focus_without_selecting(GTK_ENTRY(entry));
    return TRUE;
  }

  return FALSE;
}

void dt_gui_search_stop(GtkSearchEntry *entry,
                        GtkWidget *widget)
{
  gtk_widget_grab_focus(widget);

  gtk_entry_set_text(GTK_ENTRY(entry), "");

  if(GTK_IS_TREE_VIEW(widget))
  {
    GtkTreePath *path = NULL;
    gtk_tree_view_get_cursor(GTK_TREE_VIEW(widget), &path, NULL);
    gtk_tree_selection_select_path
      (gtk_tree_view_get_selection(GTK_TREE_VIEW(widget)), path);
    gtk_tree_path_free(path);
  }
}

static void _collapse_button_changed(GtkDarktableToggleButton *widget,
                                     const gpointer user_data)
{
  const dt_gui_collapsible_section_t *cs = (dt_gui_collapsible_section_t *)user_data;

  if(cs->module && cs->module->type == DT_ACTION_TYPE_IOP_INSTANCE)
      dt_iop_request_focus((dt_iop_module_t *)cs->module);
  else if(cs->module && cs->module->type == DT_ACTION_TYPE_LIB)
    darktable.lib->gui_module = (struct dt_lib_module_t *)cs->module;

  const gboolean active = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(cs->toggle));
  dtgtk_expander_set_expanded(DTGTK_EXPANDER(cs->expander), active);
  dtgtk_togglebutton_set_paint(DTGTK_TOGGLEBUTTON(cs->toggle),
                               dtgtk_cairo_paint_solid_arrow,
                               (active ? CPF_DIRECTION_DOWN : CPF_DIRECTION_LEFT), NULL);
  dt_conf_set_bool(cs->confname, active);
}

static void _collapse_expander_click(GtkGestureSingle *gesture,
                                     gint n_press,
                                     gdouble x,
                                     gdouble y,
                                     gpointer user_data)
{
  if(gtk_gesture_single_get_current_button(gesture) != GDK_BUTTON_PRIMARY) return;

  const dt_gui_collapsible_section_t *cs = (dt_gui_collapsible_section_t *)user_data;

  const gboolean active = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(cs->toggle));
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(cs->toggle), !active);
}

void dt_gui_update_collapsible_section(const dt_gui_collapsible_section_t *cs)
{
  const gboolean active = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(cs->toggle));
  dtgtk_togglebutton_set_paint(DTGTK_TOGGLEBUTTON(cs->toggle),
                               dtgtk_cairo_paint_solid_arrow,
                               (active ? CPF_DIRECTION_DOWN : CPF_DIRECTION_LEFT), NULL);
  dtgtk_expander_set_expanded(DTGTK_EXPANDER(cs->expander), active);

  gtk_widget_set_visible(GTK_WIDGET(cs->container), active);
}

void dt_gui_hide_collapsible_section(const dt_gui_collapsible_section_t *cs)
{
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(cs->toggle), FALSE);
  gtk_widget_hide(GTK_WIDGET(cs->container));
}

void dt_gui_new_collapsible_section(dt_gui_collapsible_section_t *cs,
                                    const char *confname,
                                    const char *label,
                                    GtkBox *parent,
                                    dt_action_t *module)
{
  const gboolean expanded = dt_conf_get_bool(confname);

  cs->confname = g_strdup(confname);
  cs->parent = parent;
  cs->module = module;

  // collapsible section header
  GtkWidget *destdisp_head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, DT_BAUHAUS_SPACE);
  GtkWidget *header_evb = gtk_event_box_new();
  GtkWidget *destdisp = dt_ui_section_label_new(label);
  cs->label = destdisp;
  dt_gui_add_class(destdisp_head, "dt_section_expander");
  gtk_container_add(GTK_CONTAINER(header_evb), destdisp);

  cs->toggle = dtgtk_togglebutton_new(dtgtk_cairo_paint_solid_arrow,
                                      (expanded
                                       ? CPF_DIRECTION_DOWN
                                       : CPF_DIRECTION_LEFT),
                                      NULL);
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(cs->toggle), expanded);
  dt_gui_add_class(cs->toggle, "dt_ignore_fg_state");
  dt_gui_add_class(cs->toggle, "dt_transparent_background");

  cs->container = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, DT_BAUHAUS_SPACE));
  gtk_widget_set_name(GTK_WIDGET(cs->container), "collapsible");
  gtk_box_pack_start(GTK_BOX(destdisp_head), header_evb, TRUE, TRUE, 0);
  gtk_box_pack_start(GTK_BOX(destdisp_head), cs->toggle, FALSE, FALSE, 0);

  cs->expander = dtgtk_expander_new(destdisp_head, GTK_WIDGET(cs->container));
  gtk_box_pack_end(cs->parent, cs->expander, FALSE, FALSE, 0);
  dtgtk_expander_set_expanded(DTGTK_EXPANDER(cs->expander), expanded);
  gtk_widget_set_name(cs->expander, "collapse-block");

  g_signal_connect(G_OBJECT(cs->toggle), "toggled",
                   G_CALLBACK(_collapse_button_changed), cs);

  dt_gui_connect_click(header_evb, _collapse_expander_click, NULL, cs);
}

void dt_gui_collapsible_section_set_label(dt_gui_collapsible_section_t *cs,
                                          const char *label)
{
  if(!cs || !cs->label || !label)
    return;
  gtk_label_set_text(GTK_LABEL(cs->label), label);
  dt_control_queue_redraw_widget(cs->label);
}

gboolean dt_gui_long_click(const guint second,
                           const guint first)
{
  int delay = 0;
  g_object_get(gtk_settings_get_default(), "gtk-double-click-time", &delay, NULL);
  return second - delay > first;
}

void dt_gui_add_controller(GtkWidget *widget,
                           gpointer controller)
{
#if GTK_CHECK_VERSION(4, 0, 0)
  gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(controller));
#else
  // GTK3 has no gtk_widget_add_controller(): the widget only keeps a
  // weak pointer to the controller, so release our reference when the
  // widget is destroyed.  This must not be done from a weak notify on
  // the widget, see the comment on the declaration.
  g_signal_connect_swapped(widget, "destroy", G_CALLBACK(g_object_unref), controller);
#endif
}

static void _gesture_cancel(GtkGestureSingle *gesture,
                            GdkEventSequence *sequence,
                            GtkWidget *widget)
{
  g_signal_emit_by_name(gesture, "released", 1, .0, .0);
}

GtkGestureSingle *(dt_gui_connect_click)(GtkWidget *widget,
                                         GCallback pressed,
                                         GCallback released,
                                         gpointer data)
{
  GtkGesture *gesture = gtk_gesture_multi_press_new(widget);
  dt_gui_add_controller(widget, gesture);
  // GTK4 GtkGesture *gesture = gtk_gesture_click_new();
  //      gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(gesture));

  // GtkGestureSingle:button defaults to GDK_BUTTON_PRIMARY on GTK3, which
  // would silently drop right/middle clicks.  The old button-press-event
  // handlers reacted to all buttons, so listen to any button; callers
  // distinguish them via gtk_gesture_single_get_current_button().
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gesture), 0);

  if(pressed) g_signal_connect(gesture, "pressed", G_CALLBACK(pressed), data);
  if(released)
  {
    g_signal_connect(gesture, "released", G_CALLBACK(released), data);
    g_signal_connect(gesture, "cancel", G_CALLBACK(_gesture_cancel), NULL);
  }

  return (GtkGestureSingle *)gesture;
}

GtkGestureSingle *(dt_gui_connect_click_secondary)(GtkWidget *widget,
                                                   GCallback pressed,
                                                   GCallback released,
                                                   gpointer data)
{
  GtkGestureSingle *gesture = dt_gui_connect_click(widget, pressed, released, data);
  gtk_gesture_single_set_button(gesture, GDK_BUTTON_SECONDARY);
  /* make the right-button shortcut effects reachable: store the gesture under
   * DT_ACTION_GESTURE_KEY so _action_process_toggle/_action_process_button
   * route "right-toggle"/"right-on"/"activate-right" through the same
   * "pressed" signal a real right-click produces.  Handlers must read
   * dt_gui_current_button()/dt_gui_current_state() (gtk.h) so a
   * primary-effect shortcut (which emits a synthetic primary press) is not
   * mistaken for a right click. */
  g_object_set_data(G_OBJECT(widget), DT_ACTION_GESTURE_KEY, gesture);
  return gesture;
}

void dt_gui_gesture_claim(GtkGesture *gesture,
                          GdkEventSequence *sequence,
                          gpointer user_data)
{
  gtk_gesture_set_sequence_state(gesture, sequence, GTK_EVENT_SEQUENCE_CLAIMED);
}

GtkGesture *(dt_gui_connect_drag)(GtkWidget *widget,
                                  GCallback drag_begin,
                                  GCallback drag_end,
                                  GCallback drag_update,
                                  gpointer data)
{
  GtkGesture *gesture = gtk_gesture_drag_new(widget);
  dt_gui_add_controller(widget, gesture);
  // GTK4 GtkGesture *gesture = gtk_gesture_drag_new();
  //      gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(gesture));
  if(drag_begin) g_signal_connect(gesture, "drag-begin", G_CALLBACK(drag_begin), data);
  if(drag_end) g_signal_connect(gesture, "drag-end", G_CALLBACK(drag_end), data);
  if(drag_update) g_signal_connect(gesture, "drag-update", G_CALLBACK(drag_update), data);

  return gesture;
}

/* per-gesture state for dt_gui_connect_pinch: handler + active tracking.  Kept
 * on the gesture object (g_object_set_data_full) so it lives exactly as long
 * as the gesture -- no static state, safe for several pinch gestures at once. */
typedef struct dt_gui_pinch_ctx_t
{
  dt_gui_pinch_handler_t handler;
  gpointer user_data;
  gboolean active;
  gboolean touchscreen;      /* no GdkEventTouchpadPinch to read the pinch from */
  gdouble focal_x, focal_y;  /* previous focal point, for the touchscreen deltas */
} dt_gui_pinch_ctx_t;

/* the gesture's last event.  Touch sequences are keyed by their
 * GdkEventSequence, touchpad gestures by the NULL sequence, so ask for the
 * sequence that was updated last rather than for NULL. */
static const GdkEvent *_pinch_last_event(GtkGesture *gesture)
{
  return gtk_gesture_get_last_event(gesture,
                                    gtk_gesture_get_last_updated_sequence(gesture));
}

static void _pinch_dispatch(GtkGesture *gesture,
                            const GdkTouchpadGesturePhase phase,
                            const gboolean have_event,
                            const gdouble touch_scale)
{
  dt_gui_pinch_ctx_t *ctx = g_object_get_data(G_OBJECT(gesture), "dt-gui-pinch-ctx");
  if(!ctx) return;

  dt_gui_pinch_event_t e = { 0 };
  e.phase = phase;
  e.scale = 1.0;   /* the default when the sequence's last event is gone (END) */
  e.touchscreen = ctx->touchscreen;
  if(have_event)
  {
    e.event = _pinch_last_event(gesture);
    if(e.event)
    {
      const gboolean touchpad_pinch =
        dt_gdk_event_get_type(e.event) == GDK_TOUCHPAD_PINCH;
      // the source is decided once, at BEGIN: a sequence that changes kind
      // mid-gesture would mix two incompatible scale references
      if(touchpad_pinch == ctx->touchscreen)
        return;

      e.state = dt_gdk_event_get_state(e.event) & 0xf;
      if(!ctx->touchscreen)
      {
        dt_gdk_touchpad_pinch_get_deltas(e.event, &e.dx, &e.dy);
        e.scale = dt_gdk_touchpad_pinch_get_scale(e.event);
#if GTK_CHECK_VERSION(4, 0, 0)
        // GTK4 has no root-coords API: surface-relative position (see gtk.c)
        gdk_event_get_position(e.event, &e.x, &e.y);
#else
        e.x = dt_gdk_event_get_root_x(e.event);
        e.y = dt_gdk_event_get_root_y(e.event);
#endif
      }
      else
      {
        gdouble cx = 0.0, cy = 0.0;
        if(!gtk_gesture_get_bounding_box_center(gesture, &cx, &cy))
          return;
        e.scale = touch_scale > 0.0 ? touch_scale : 1.0;
        // the bounding box is in the coordinate space the touch events were
        // delivered in, and the last event carries the same point in both
        // spaces: their difference is the window origin the consumers subtract
        // again (zero on GTK4, where both are surface-relative)
        e.x = cx + dt_gdk_event_get_root_x(e.event) - dt_gdk_event_get_x(e.event);
        e.y = cy + dt_gdk_event_get_root_y(e.event) - dt_gdk_event_get_y(e.event);
        if(phase == GDK_TOUCHPAD_GESTURE_PHASE_UPDATE)
        {
          // a viewport pan delta like the touchpad's dx/dy, but negated: on a
          // touchscreen the content is expected to follow the fingers
          e.dx = ctx->focal_x - e.x;
          e.dy = ctx->focal_y - e.y;
        }
        ctx->focal_x = e.x;
        ctx->focal_y = e.y;
      }
    }
  }

  ctx->handler(gesture, &e, ctx->user_data);
}

static void _pinch_begin(GtkGestureZoom *gesture,
                         GdkEventSequence *sequence,
                         gpointer user_data)
{
  (void)sequence;
  (void)user_data;
  dt_gui_pinch_ctx_t *ctx = g_object_get_data(G_OBJECT(gesture), "dt-gui-pinch-ctx");
  if(!ctx)
    return;

  const GdkEvent *event = _pinch_last_event(GTK_GESTURE(gesture));
  if(!event)
    return;

  const GdkEventType type = dt_gdk_event_get_type(event);
  if(type == GDK_TOUCHPAD_PINCH)
  {
    // the preference covers two-finger touchpad gestures only
    if(!darktable.gui->touchpad_gestures_enabled)
      return;
    ctx->touchscreen = FALSE;
  }
  else if(type == GDK_TOUCH_BEGIN || type == GDK_TOUCH_UPDATE || type == GDK_TOUCH_END)
  {
    ctx->touchscreen = TRUE;
  }
  else
  {
    return;
  }

  ctx->active = TRUE;
  _pinch_dispatch(GTK_GESTURE(gesture), GDK_TOUCHPAD_GESTURE_PHASE_BEGIN, TRUE, 1.0);
}

static void _pinch_scale_changed(GtkGestureZoom *gesture,
                                 gdouble scale,
                                 gpointer user_data)
{
  (void)user_data;
  dt_gui_pinch_ctx_t *ctx = g_object_get_data(G_OBJECT(gesture), "dt-gui-pinch-ctx");
  // ctx->active already carries the preference decision taken at BEGIN, so a
  // preference toggled mid-gesture cannot swallow the matching END
  if(!ctx || !ctx->active)
    return;
  // for a touchscreen the signal argument is the only scale there is: the
  // distance between the fingers over their distance when the gesture began
  _pinch_dispatch(GTK_GESTURE(gesture), GDK_TOUCHPAD_GESTURE_PHASE_UPDATE, TRUE, scale);
}

static void _pinch_end(GtkGestureZoom *gesture,
                       GdkEventSequence *sequence,
                       gpointer user_data)
{
  (void)sequence;
  (void)user_data;
  dt_gui_pinch_ctx_t *ctx = g_object_get_data(G_OBJECT(gesture), "dt-gui-pinch-ctx");
  if(!ctx || !ctx->active)
    return;
  ctx->active = FALSE;
  // also fires after cancel (see gtkgesture.c: the cancel path ends the
  // sequence), so the consumer's END/CANCEL handling always runs; the
  // sequence's last event is already gone here, hence no event data
  _pinch_dispatch(GTK_GESTURE(gesture), GDK_TOUCHPAD_GESTURE_PHASE_END, FALSE, 1.0);
}

GtkGesture *(dt_gui_connect_pinch)(GtkWidget *widget,
                                   dt_gui_pinch_handler_t handler,
                                   gpointer data)
{
  GtkGesture *gesture = gtk_gesture_zoom_new(widget);
  dt_gui_add_controller(widget, gesture);
  // GTK4 GtkGesture *gesture = gtk_gesture_zoom_new();
  //      gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(gesture));

  dt_gui_pinch_ctx_t *ctx = g_new0(dt_gui_pinch_ctx_t, 1);
  ctx->handler = handler;
  ctx->user_data = data;
  g_object_set_data_full(G_OBJECT(gesture), "dt-gui-pinch-ctx", ctx, g_free);

  g_signal_connect(gesture, "begin", G_CALLBACK(_pinch_begin), NULL);
  g_signal_connect(gesture, "scale-changed", G_CALLBACK(_pinch_scale_changed), NULL);
  g_signal_connect(gesture, "end", G_CALLBACK(_pinch_end), NULL);

  return gesture;
}

/* per-gesture state for dt_gui_connect_touch_motion, kept on the gesture
 * object exactly like the pinch context above. */
typedef struct dt_gui_touch_motion_ctx_t
{
  dt_gui_touch_motion_handler_t handler;
  gpointer user_data;
} dt_gui_touch_motion_ctx_t;

static void _touch_motion_update(GtkGestureDrag *gesture,
                                 gdouble offset_x,
                                 gdouble offset_y,
                                 gpointer user_data)
{
  (void)user_data;
  dt_gui_touch_motion_ctx_t *ctx =
    g_object_get_data(G_OBJECT(gesture), "dt-gui-touch-motion-ctx");
  if(!ctx)
    return;

  // the drag reports an offset from where the finger landed; motion handlers
  // want the position itself
  gdouble x = 0.0, y = 0.0;
  if(!gtk_gesture_drag_get_start_point(gesture, &x, &y))
    return;
  ctx->handler(GTK_GESTURE(gesture), x + offset_x, y + offset_y, ctx->user_data);
}

GtkGesture *(dt_gui_connect_touch_motion)(GtkWidget *widget,
                                          dt_gui_touch_motion_handler_t handler,
                                          gpointer data)
{
#if GTK_CHECK_VERSION(4, 0, 0)
  GtkGesture *gesture = gtk_gesture_drag_new();
#else
  GtkGesture *gesture = gtk_gesture_drag_new(widget);
#endif
  dt_gui_add_controller(widget, gesture);

  // pointer drags already reach the motion controller, this gesture only fills
  // in what GDK no longer emulates for touch
  gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(gesture), TRUE);

  dt_gui_touch_motion_ctx_t *ctx = g_new0(dt_gui_touch_motion_ctx_t, 1);
  ctx->handler = handler;
  ctx->user_data = data;
  g_object_set_data_full(G_OBJECT(gesture), "dt-gui-touch-motion-ctx", ctx, g_free);

  g_signal_connect(gesture, "drag-update", G_CALLBACK(_touch_motion_update), NULL);

  return gesture;
}

#if !GTK_CHECK_VERSION(4, 0, 0)
static GdkWindow *_dt_gui_cursor_window(GtkWidget *widget)
{
  if(!widget) return NULL;

  GdkWindow *window = gtk_widget_get_window(widget);
  if(GTK_IS_TREE_VIEW(widget))
  {
    GdkWindow *bin = gtk_tree_view_get_bin_window(GTK_TREE_VIEW(widget));
    if(bin) window = bin;
  }
  return window;
}
#endif

GdkCursor *dt_gui_cursor_new_for_name(GdkDisplay *display, const char *cursor_name)
{
  if(!display || !cursor_name) return NULL;

  GdkCursor *cursor = gdk_cursor_new_from_name(display, cursor_name);

#if !GTK_CHECK_VERSION(4, 0, 0)
  // GTK3 fallback: some CSS cursor names are not supported by all
  // backends (for example "wait", "help", and "none"). GTK4 supports
  // the CSS cursor name API on all backends, so this branch disappears
  // when the application moves to GTK4.
  if(!cursor)
  {
    GdkCursorType type = GDK_LEFT_PTR;
    if(!strcmp(cursor_name, "none"))           type = GDK_BLANK_CURSOR;
    else if(!strcmp(cursor_name, "wait"))      type = GDK_WATCH;
    else if(!strcmp(cursor_name, "grab"))      type = GDK_HAND1;
    else if(!strcmp(cursor_name, "pointer"))   type = GDK_HAND2;
    else if(!strcmp(cursor_name, "cell"))      type = GDK_PLUS;
    else if(!strcmp(cursor_name, "help"))      type = GDK_QUESTION_ARROW;
    else if(!strcmp(cursor_name, "ns-resize")) type = GDK_DOUBLE_ARROW;
    else if(!strcmp(cursor_name, "ew-resize")
            || !strcmp(cursor_name, "col-resize")) type = GDK_SB_H_DOUBLE_ARROW;
    cursor = gdk_cursor_new_for_display(display, type);
  }
#endif

  return cursor;
}

GdkCursor *dt_gui_cursor_get(GtkWidget *widget)
{
  if(!widget) return NULL;
#if GTK_CHECK_VERSION(4, 0, 0)
  return gtk_widget_get_cursor(widget);
#else
  GdkWindow *window = _dt_gui_cursor_window(widget);
  return window ? gdk_window_get_cursor(window) : NULL;
#endif
}

void dt_gui_cursor_apply(GtkWidget *widget, GdkCursor *cursor)
{
  if(!widget) return;
#if GTK_CHECK_VERSION(4, 0, 0)
  gtk_widget_set_cursor(widget, cursor);
#else
  GdkWindow *window = _dt_gui_cursor_window(widget);
  if(window) gdk_window_set_cursor(window, cursor);
#endif
}

#if !GTK_CHECK_VERSION(4, 0, 0)
GdkCursor *dt_gui_cursor_rename(GtkWidget *widget)
{
  static GdkCursor *cursor = NULL;
  if(cursor) return cursor;
  const int size = 24, scale = gtk_widget_get_scale_factor(widget);
  cairo_surface_t *surface =
    cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size * scale, size * scale);
  cairo_surface_set_device_scale(surface, scale, scale);
  cairo_t *cr = cairo_create(surface);
  cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
  cairo_set_line_width(cr, 1.2);
  // the arrow
  cairo_move_to(cr, 1.5, 1.5);
  cairo_line_to(cr, 1.5, 16.5);
  cairo_line_to(cr, 5.5, 12.5);
  cairo_line_to(cr, 8.5, 19.5);
  cairo_line_to(cr, 11, 18.5);
  cairo_line_to(cr, 8, 11.5);
  cairo_line_to(cr, 13.5, 11.5);
  cairo_close_path(cr);
  cairo_set_source_rgb(cr, 1, 1, 1);
  cairo_fill_preserve(cr);
  cairo_set_source_rgb(cr, 0, 0, 0);
  cairo_stroke(cr);
  // the pencil, tip down and left
  cairo_move_to(cr, 12, 22);
  cairo_line_to(cr, 12.85, 18.61);
  cairo_line_to(cr, 19.22, 12.24);
  cairo_line_to(cr, 21.76, 14.78);
  cairo_line_to(cr, 15.39, 21.15);
  cairo_close_path(cr);
  cairo_set_source_rgb(cr, 1, 1, 1);
  cairo_fill_preserve(cr);
  cairo_set_source_rgb(cr, 0, 0, 0);
  cairo_stroke(cr);
  cairo_move_to(cr, 12.85, 18.61);
  cairo_line_to(cr, 15.39, 21.15);
  cairo_stroke(cr);
  cairo_destroy(cr);
  cursor = gdk_cursor_new_from_surface(gtk_widget_get_display(widget), surface, 1.5, 1.5);
  cairo_surface_destroy(surface);
  return cursor;
}
#endif

void dt_gui_cursor_set(GtkWidget *widget, const char *cursor_name, const char *owner)
{
  if(!widget) return;

  dt_control_cursor_debug(owner,
                          cursor_name ? "set" : "clear",
                          widget,
                          cursor_name);
#if GTK_CHECK_VERSION(4, 0, 0)
  if(cursor_name)
    gtk_widget_set_cursor_from_name(widget, cursor_name);
  else
    gtk_widget_set_cursor(widget, NULL);
#else
  GdkCursor *cursor = dt_gui_cursor_new_for_name(gtk_widget_get_display(widget), cursor_name);
  dt_gui_cursor_apply(widget, cursor);
  if(cursor) g_object_unref(cursor);
#endif
}

GtkEventController *(dt_gui_connect_motion)(GtkWidget *widget,
                                            GCallback motion,
                                            GCallback enter,
                                            GCallback leave,
                                            gpointer data)
{
  GtkEventController *controller = gtk_event_controller_motion_new(widget);
  gtk_event_controller_set_propagation_phase(controller, GTK_PHASE_TARGET);
  dt_gui_add_controller(widget, controller);
  // GTK4 gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(controller));

  /* GTK3: event controllers don't request input events from GDK -- the
   * motion controller's event mask is 0 -- so the widget must keep its own
   * event mask or it never receives enter/leave/motion events at all.  The
   * pointer-motion mask is what makes the "motion" signal fire: without
   * it, motion over a child window goes to the parent layout instead and
   * hover-triggered updates (e.g. the thumbnail block overlays re-showing
   * after their timeout) stop working (see #21782).
   * The enter/leave masks are also still needed by _main_do_event_keymap.
   * GTK4 migration: delete this call -- GTK4 delivers all input events
   * to every widget automatically. */
  gtk_widget_add_events(widget,
                        GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK
                        | GDK_POINTER_MOTION_MASK);

  if(motion) g_signal_connect(controller, "motion", G_CALLBACK(motion), data);
  if(enter) g_signal_connect(controller, "enter", G_CALLBACK(enter), data);
  if(leave) g_signal_connect(controller, "leave", G_CALLBACK(leave), data);

  return controller;
}

typedef void (*scroll_handler_t)(GtkEventControllerScroll*, gdouble, gdouble, gpointer);
static gdouble _scroll_discrete_dx = 0.0;
static gdouble _scroll_discrete_dy = 0.0;
static const char *_scroll_real_handler_key = "real-scroll-handler";

static gboolean _scroll_sidebar(GtkEventControllerScroll* controller,
                                gdouble dy,
                                GdkEvent* event)
{
  GtkWidget *const widget =
    dt_gui_get_widget(controller);
  const GtkWidget *panel = NULL;
  if(dt_ui_panel_ancestor(darktable.gui->ui, DT_UI_PANEL_LEFT, widget))
    panel = darktable.gui->ui->panels[DT_UI_PANEL_LEFT];
  else if(dt_ui_panel_ancestor(darktable.gui->ui, DT_UI_PANEL_RIGHT, widget))
    panel = darktable.gui->ui->panels[DT_UI_PANEL_RIGHT];
  else if(dt_ui_panel_ancestor(darktable.gui->ui, DT_UI_PANEL_FLEXI, widget))
    panel = darktable.gui->ui->panels[DT_UI_PANEL_FLEXI];
  if(!panel) return FALSE;

#if GTK_CHECK_VERSION(4, 0, 0)
  // GTK4 has no raw event forwarding: the decision is taken from the
  // modifiers and the panel's scrolled window is scrolled directly.
  const gboolean ignore = _dt_gui_ignore_scroll
    (dt_gdk_event_get_state(event) & gtk_accelerator_get_default_mod_mask());
#else
  const gboolean ignore = dt_gui_ignore_scroll(&event->scroll);
#endif
  if(ignore)
  {
    GtkWidget *const sw = gtk_widget_get_ancestor(widget, GTK_TYPE_SCROLLED_WINDOW);
    if(sw)
    {
#if GTK_CHECK_VERSION(4, 0, 0)
      GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(sw));
      if(adj)
        gtk_adjustment_set_value
          (adj, gtk_adjustment_get_value(adj) + dy * gtk_adjustment_get_step_increment(adj));
#else
      gtk_widget_event(sw, event);
#endif
      return TRUE;
    }
  }
  return FALSE;
}

static float _scroll_attenuate(gdouble delta)
{
#ifndef GDK_WINDOWING_QUARTZ
  // Linux/Windows smooth scroll events are 0 < delta <= 1, slightly
  // amplify small deltas and damp larger deltas
  const double scale = 0.95;
  const double compression = 0.9;
#else
  // MacOS scrolling is apparently distance-based, so can produce a
  // range of large/small deltas. Most are delta 1, a few can be as
  // high as 10. Compress the higher scroll deltas in particular, and
  // place them all in range of Linux/Windows scrolling.
  const double scale = 0.06;
  const double compression = 0.7;
#endif
  return scale * copysign(pow(fabs(delta), compression), delta);
}

static void _scroll_proxy_real(GtkEventControllerScroll* controller,
                               gdouble dx,
                               gdouble dy,
                               gpointer user_data,
                               gboolean discrete)
{
  GdkEvent *const event = dt_gui_get_current_event(GTK_EVENT_CONTROLLER(controller));
  if(!event) return;
  // FIXME: make sure this logic is right -- want to ignore emulated pointer events, attenuate scroll events with data, and use any deltas not emulated
  if(gdk_event_get_event_type(event) == GDK_SCROLL
     // don't double counting real and emulated smooth scroll events
     && !gdk_event_get_pointer_emulated(event)
     && !_scroll_sidebar(controller, dy, event))
  {
    const GdkScrollDirection direction = dt_gdk_event_get_scroll_direction(event);
    if(direction == GDK_SCROLL_SMOOTH)
    {
      // Wheel notches arrive here as GDK_SCROLL_SMOOTH events with
      // |delta| == 1.0.  For the discrete proxy a notch must be exactly
      // one step, so keep those deltas unattenuated: attenuating a notch
      // to 0.95 (the Linux/Windows scale) left it below the 1.0 emit
      // threshold, so the first notch of a direction silently did
      // nothing, and the fractional remainder it built up made the first
      // tick after a direction change do nothing either.  The non-
      // discrete (smooth/touchpad) proxy keeps the attenuation.  macOS
      // scroll deltas are distance-based (several units per event), so it
      // keeps the compression on both paths.
#ifndef GDK_WINDOWING_QUARTZ
      if(!discrete)
#endif
      {
        dx = _scroll_attenuate(dx);
        dy = _scroll_attenuate(dy);
      }
      if(discrete)
      {
        // a change in scroll direction must not be spent cancelling the
        // remainder accumulated in the previous direction: if it is kept,
        // the first tick of the new direction does nothing and a second
        // one is needed before the value changes.  Drop the stale
        // remainder so the new direction responds on its very first tick.
        if((dx < 0.0 && _scroll_discrete_dx > 0.0) || (dx > 0.0 && _scroll_discrete_dx < 0.0))
          _scroll_discrete_dx = 0.0;
        if((dy < 0.0 && _scroll_discrete_dy > 0.0) || (dy > 0.0 && _scroll_discrete_dy < 0.0))
          _scroll_discrete_dy = 0.0;
        _scroll_discrete_dx += dx;
        _scroll_discrete_dy += dy;
        dx = dy = 0.0;
        // can return |delta| > 1, but clamping to -1 < delta < 1 dulls
        // responsiveness, so it is up to the caller to handle this
        // FIXME: actually clamp and if caller doesn't want clamping
        //        they should not use discerete scrolling?
        // FIXME: make another flag to setup func if want to clamp?
        if(fabs(_scroll_discrete_dx) >= 1.0)
        {
          const int steps = trunc(_scroll_discrete_dx);
          _scroll_discrete_dx -= steps;
          dx = steps;
        }
        if(fabs(_scroll_discrete_dy) >= 1.0)
        {
          const int steps = trunc(_scroll_discrete_dy);
          _scroll_discrete_dy -= steps;
          dy = steps;
        }
      }
    }
    if(dx != 0.0 || dy != 0.0)
    {
      const scroll_handler_t real_handler =
        g_object_get_data(G_OBJECT(controller), _scroll_real_handler_key);
      real_handler(controller, dx, dy, user_data);
    }
  }
#if !GTK_CHECK_VERSION(4, 0, 0)
  gdk_event_free(event);
#endif
}

static void _scroll_proxy(GtkEventControllerScroll* controller,
                          gdouble dx,
                          gdouble dy,
                          gpointer data)
{
  _scroll_proxy_real(controller, dx, dy, data, FALSE);
}

static void _scroll_discrete_proxy(GtkEventControllerScroll* controller,
                                   gdouble dx,
                                   gdouble dy,
                                   gpointer data)
{
  _scroll_proxy_real(controller, dx, dy, data, TRUE);
}

GtkEventController *(dt_gui_connect_scroll)(GtkWidget *widget,
                                               GtkEventControllerScrollFlags flags,
                                               GCallback scroll,
                                               gpointer data)
{
  // FIXME: instead of using two proxy functions, set controller property if discrete
  const scroll_handler_t proxy =
    (flags & GTK_EVENT_CONTROLLER_SCROLL_DISCRETE) ?
    _scroll_discrete_proxy : _scroll_proxy;
  // proxy will attenuate, so bypass GTK's discrete scrolling code
  flags &= ~GTK_EVENT_CONTROLLER_SCROLL_DISCRETE;

  GtkEventController *const controller = gtk_event_controller_scroll_new(widget, flags);
  /* BUBBLE phase matches the bubbling behavior of the replaced
   * "scroll-event" signal: the controller fires whenever the event target
   * is the widget or any of its descendants (e.g. child widgets such as
   * thumbnails or star icons placed on a GtkLayout).  GTK_PHASE_TARGET
   * would only fire when the widget is the target itself. */
  gtk_event_controller_set_propagation_phase(controller, GTK_PHASE_BUBBLE);
  dt_gui_add_controller(widget, controller);
  // GTK4 gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(controller));
  g_signal_connect(controller, "scroll", G_CALLBACK(proxy), data);
  g_object_set_data(G_OBJECT(controller), _scroll_real_handler_key, scroll);
  return controller;
}

/*
 * GTK3 bridge for GtkEventControllerKey.
 *
 * On GTK3, key events are delivered to the toplevel window, not to the
 * focus widget, so a key controller with GTK_PHASE_TARGET attached to a
 * widget never receives them.  This bridge connects the classic
 * "key-press-event" signal (which GTK routes to the focus widget) and
 * forwards to the controller-style callback so the GTK4 API can be used
 * unchanged.
 *
 * GTK4 migration: DELETE this entire bridge; dt_gui_connect_key() then
 * connects the controller's "key-pressed" signal directly.
 */
#if !GTK_CHECK_VERSION(4, 0, 0)
typedef struct _KeyBridgeData
{
  GCallback cb;
  gpointer data;
  GtkEventControllerKey *controller;
} KeyBridgeData;

static void _key_bridge_free(gpointer p, GClosure *cl)
{
  g_free(p);
}

static gboolean _key_bridge_handler(GtkWidget *widget, GdkEventKey *event, gpointer user)
{
  KeyBridgeData *d = user;
  guint keyval;
  guint16 keycode;
  GdkModifierType state;
  gdk_event_get_keyval((GdkEvent *)event, &keyval);
  gdk_event_get_keycode((GdkEvent *)event, &keycode);
  gdk_event_get_state((GdkEvent *)event, &state);

  return ((gboolean(*)(GtkEventControllerKey *, guint, guint, GdkModifierType, gpointer))d->cb)
    (d->controller, keyval, keycode, state, d->data);
}
#endif

GtkEventController *(dt_gui_connect_key)(GtkWidget *widget,
                                          GCallback pressed,
                                          gpointer data)
{
  GtkEventController *controller = gtk_event_controller_key_new(widget);
  gtk_event_controller_set_propagation_phase(controller, GTK_PHASE_TARGET);
  dt_gui_add_controller(widget, controller);
  // GTK4 gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(controller));

  if(pressed)
  {
#if GTK_CHECK_VERSION(4, 0, 0)
    g_signal_connect(controller, "key-pressed", G_CALLBACK(pressed), data);
#else
    /* GtkEventControllerKey with GTK_PHASE_TARGET never fires on GTK3:
     * key events are delivered to the toplevel window, not to the focus
     * widget, so the TARGET-phase controllers are never reached.  Connect
     * the classic key-press-event signal instead, which GTK routes to the
     * focus widget (this is what the pre-migration code did).  The
     * controller is still returned so callers can use dt_gui_get_widget()
     * and the GTK4 migration keeps the controller path above. */
    KeyBridgeData *d = g_new0(KeyBridgeData, 1);
    d->cb = pressed;
    d->data = data;
    d->controller = GTK_EVENT_CONTROLLER_KEY(controller);
    g_signal_connect_data(widget, "key-press-event",
                          G_CALLBACK(_key_bridge_handler), d, _key_bridge_free, 0);
#endif
  }

  return controller;
}

/*
 * GTK3 bridge for focus changes.
 *
 * GTK 3.24's GtkEventControllerKey does have "focus-in" and "focus-out",
 * but gtk_widget_event_internal() only runs TARGET-phase controllers on the
 * widget owning the event's GdkWindow. A GtkEntry has no window of its own,
 * so they never fire there. Connect the classic focus signals instead and
 * call the controller-style callbacks.
 *
 * GTK4 migration: DELETE this bridge; dt_gui_connect_focus() then connects
 * GtkEventControllerFocus "enter" and "leave" directly.
 */
#if !GTK_CHECK_VERSION(4, 0, 0)
typedef struct _FocusBridgeData
{
  GCallback cb;
  gpointer data;
  GtkEventController *controller;
} FocusBridgeData;

static gboolean _focus_bridge_handler(GtkWidget *widget,
                                      GdkEventFocus *event,
                                      gpointer user)
{
  FocusBridgeData *d = user;
  ((void(*)(GtkEventController *, gpointer))d->cb)(d->controller, d->data);
  return FALSE;
}

static void _focus_bridge_connect(GtkWidget *widget,
                                  const char *signal,
                                  GCallback cb,
                                  gpointer data,
                                  GtkEventController *controller)
{
  FocusBridgeData *d = g_new0(FocusBridgeData, 1);
  d->cb = cb;
  d->data = data;
  d->controller = controller;
  g_signal_connect_data(widget, signal,
                        G_CALLBACK(_focus_bridge_handler), d, _key_bridge_free, 0);
}
#endif

GtkEventController *(dt_gui_connect_focus)(GtkWidget *widget,
                                            GCallback enter,
                                            GCallback leave,
                                            gpointer data)
{
#if GTK_CHECK_VERSION(4, 0, 0)
  GtkEventController *controller = gtk_event_controller_focus_new();
  dt_gui_add_controller(widget, controller);
  if(enter) g_signal_connect(controller, "enter", G_CALLBACK(enter), data);
  if(leave) g_signal_connect(controller, "leave", G_CALLBACK(leave), data);
#else
  // only there for dt_gui_get_widget() in the callbacks; GTK_PHASE_NONE
  // keeps it from also handling the key and focus events it can see
  GtkEventController *controller = gtk_event_controller_key_new(widget);
  gtk_event_controller_set_propagation_phase(controller, GTK_PHASE_NONE);
  dt_gui_add_controller(widget, controller);
  if(enter) _focus_bridge_connect(widget, "focus-in-event", enter, data, controller);
  if(leave) _focus_bridge_connect(widget, "focus-out-event", leave, data, controller);
#endif

  return controller;
}

static int busy_nest_count = 0;

void dt_gui_cursor_set_busy()
{
  ++busy_nest_count;
  if(busy_nest_count == 1 && darktable.gui != NULL)
  {
    // this is not a nested call, so store the current mouse cursor and set it to be the
    // "watch" cursor
    dt_control_set_temp_cursor("wait");
    dt_control_forbid_change_cursor();
    // since the main reason for calling this function is that we won't be running the Gtk main
    // loop for a while, ensure that the mouse cursor gets updated
    dt_gui_process_events();
    if(darktable.control->progress_system.proxy.module)
    {
      GtkWidget *progress_widget = darktable.control->progress_system.proxy.module->widget;
      gtk_widget_realize(progress_widget);
      gtk_grab_add(progress_widget);
    }
  }
}

void dt_gui_cursor_clear_busy()
{
  // ensure that we have a prior call to set_busy; if not, this call is a no-op
  if(busy_nest_count > 0)
  {
    --busy_nest_count;
    if(busy_nest_count == 0 && darktable.gui != NULL)
    {
      // we've matched the last of the pending set_busy calls, so it is now time
      // to restore the original mouse cursor
      dt_control_allow_change_cursor();
      dt_control_clear_temp_cursor();
      if(darktable.control->progress_system.proxy.module)
        gtk_grab_remove(darktable.control->progress_system.proxy.module->widget);
    }
  }
}

void dt_gui_process_events()
{
  // process pending Gtk/GDK events; we need to limit the total calls because once the LUA
  // interpreeter starts the script installer we would end up in an infinite loop
  unsigned max_iter = 1000;
  while(g_main_context_iteration(NULL, FALSE) && --max_iter > 0)
    continue;
}

GtkWidget *(dt_gui_box_add)(const char *file, const int line, const char *function, GtkBox *box, gpointer list[])
{
  if(!GTK_IS_BOX(box)) dt_print(DT_DEBUG_ALWAYS, "%s:%d %s: trying to add widgets to non-box container using dt_gui_box_add", file, line, function);
  for(int i = 1; *list != (gpointer)-1; list++, i++)
  {
    if(!GTK_IS_WIDGET(*list))
      dt_print(DT_DEBUG_ALWAYS, "%s:%d %s: trying to add invalid widget to box (#%d)", file, line, function, i);
    else if(gtk_widget_get_parent(*list))
      dt_print(DT_DEBUG_ALWAYS, "%s:%d %s: trying to add widget that already has a parent to box (#%d)", file, line, function, i);
    else
      gtk_container_add(GTK_CONTAINER(box), GTK_WIDGET(*list)); // GTK4 gtk_box_append
  }

  return GTK_WIDGET(box);
}

static void _focus_out_commit(GtkEventController *controller,
                              gpointer user_data)
{
  GtkCellEditable *editable = GTK_CELL_EDITABLE(dt_gui_get_widget(controller));
  gtk_cell_editable_editing_done(editable);
  gtk_cell_editable_remove_widget(editable);
}

static void _commit_on_focus_loss_callback(GtkCellRenderer *renderer,
                                           GtkCellEditable *editable,
                                           gchar *path,
                                           const gpointer user_data)
{
  GtkCellEditable **active_editable = user_data;
  if(active_editable)
    g_set_weak_pointer(active_editable, editable);

  dt_gui_connect_focus(editable, NULL, _focus_out_commit, NULL);
}

void dt_gui_commit_on_focus_loss(GtkCellRenderer *renderer, GtkCellEditable **active_editable)
{
  g_signal_connect(renderer, "editing-started", G_CALLBACK(_commit_on_focus_loss_callback), (gpointer)active_editable);
}

static gboolean _resize_dialog(GtkWidget *widget, GdkEvent *event, const char *conf)
{
  char buf[256];
  int width, height, x, y;

  // Use gtk_window_get_size() instead of gtk_widget_get_allocation() to get
  // the content size without window decorations. This is especially important
  // on Wayland where CSD (Client-Side Decorations) are included in allocation
  // but not in the size set by gtk_window_resize().
  gtk_window_get_size(GTK_WINDOW(widget), &width, &height);
  gtk_window_get_position(GTK_WINDOW(widget), &x, &y);

  dt_conf_set_int(dt_buf_printf(buf, "ui_last/%s_dialog_width", conf), width);
  dt_conf_set_int(dt_buf_printf(buf, "ui_last/%s_dialog_height", conf), height);
  dt_conf_set_int(dt_buf_printf(buf, "ui_last/%s_dialog_x", conf), x);
  dt_conf_set_int(dt_buf_printf(buf, "ui_last/%s_dialog_y", conf), y);
  return FALSE;
}

void dt_gui_dialog_restore_size(GtkDialog *dialog, const char *conf)
{
  char buf[256];
  const int width = dt_conf_get_int(dt_buf_printf(buf, "ui_last/%s_dialog_width", conf));
  const int height = dt_conf_get_int(dt_buf_printf(buf, "ui_last/%s_dialog_height", conf));
  const double factor = dt_conf_is_default(buf) ? darktable.gui->dpi_factor : 1.0;
  gtk_window_resize(GTK_WINDOW(dialog), factor * width, factor * height);

  const int x = dt_conf_get_int(dt_buf_printf(buf, "ui_last/%s_dialog_x", conf));
  const int y = dt_conf_get_int(dt_buf_printf(buf, "ui_last/%s_dialog_y", conf));
  if(x && y)
    gtk_window_move(GTK_WINDOW(dialog), x, y);
  else
    gtk_window_set_position(GTK_WINDOW(dialog), GTK_WIN_POS_CENTER_ON_PARENT);
  g_signal_connect(dialog, "configure-event", G_CALLBACK(_resize_dialog), (gpointer)conf);
}

PangoFontDescription *dt_gui_get_font(void)
{
  return pango_font_description_copy_static(darktable.bauhaus->pango_font_desc);
}

// a GMenuModel attribute holds only a GVariant, so the painter is stored as
// an integer and read back by _popover_menu_apply_item_icon
#define DT_POPOVER_PAINT_ICON_ATTRIBUTE "dt-paint-icon"

void dt_gui_menu_item_set_paint_icon(GMenuItem *item, DTGTKCairoPaintIconFunc paint)
{
  if(!item || !paint) return;
  g_menu_item_set_attribute(item, DT_POPOVER_PAINT_ICON_ATTRIBUTE, "t",
                            (guint64)(guintptr)paint);
}

#if !GTK_CHECK_VERSION(4, 0, 0)
typedef struct dt_popover_tooltip_context_t
{
  dt_gui_popover_tooltip_factory_t factory;
  gpointer user_data;
} dt_popover_tooltip_context_t;

// the menu a GtkPopoverMenu builds from a model is a GtkStack of GtkBoxes of
// GtkModelButtons, with no scrolling of its own, so a model with more items
// than fit on the monitor is simply cut off. wrap each stack page in a
// scrolled window bounded by the main window's content area to keep it reachable.
//
// the stack has to stay the popover's direct child: gtk_popover_menu_open_submenu(),
// which every submenu button triggers, casts that child to GTK_STACK and would
// warn on anything else
static void _popover_menu_make_scrollable(GtkWidget *popover_menu,
                                          GtkWidget *parent)
{
  GtkWidget *stack = gtk_bin_get_child(GTK_BIN(popover_menu));
  if(!GTK_IS_STACK(stack)) return;

  // the stack sizes itself to the widest page, so a menu with one long submenu
  // entry pads every short page out to that width. let each page keep its own
  gtk_stack_set_hhomogeneous(GTK_STACK(stack), FALSE);
  gtk_stack_set_vhomogeneous(GTK_STACK(stack), FALSE);

  GdkWindow *window = gtk_widget_get_window(gtk_widget_get_toplevel(parent));
  if(!window) return;

  GtkWidget *toplevel = gtk_widget_get_toplevel(parent);
  if(!gtk_widget_get_window(toplevel)) return;

  // a GTK3 popover is drawn inside its toplevel's window and cannot escape it,
  // so the content area is the whole budget. taking the monitor or the GdkWindow
  // height instead would push the top entries under the title bar, out of reach
  GtkAllocation allocation;
  gtk_widget_get_allocation(toplevel, &allocation);

  const gint max_height = allocation.height;

  GList *pages = gtk_container_get_children(GTK_CONTAINER(stack));
  for(GList *p = pages; p; p = g_list_next(p))
  {
    GtkWidget *page = GTK_WIDGET(p->data);

    // a page already wrapped on an earlier popup must not be nested again
    if(GTK_IS_SCROLLED_WINDOW(page)) continue;

    // the stack addresses its pages by name, and the submenu buttons refer to
    // them by that name, so it has to move to the scrolled window with the page
    gchar *name = NULL;
    gint position = 0;
    gtk_container_child_get(GTK_CONTAINER(stack),
                            page,
                            "name", &name,
                            "position", &position,
                            NULL);

    g_object_ref(page);
    gtk_container_remove(GTK_CONTAINER(stack), page);

    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
                                   GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    // without this the scrolled window claims a minimal height instead of the
    // page's own, and every menu would come up as a thin scrolling strip
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(sw), TRUE);
    gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(sw), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(sw), max_height);

    gtk_container_add(GTK_CONTAINER(sw), page);
    g_object_unref(page);

    gtk_stack_add_named(GTK_STACK(stack), sw, name);

    gtk_container_child_set(GTK_CONTAINER(stack), sw, "position", position, NULL);
    gtk_widget_show_all(sw);

    g_free(name);
  }
  g_list_free(pages);
}

// in GTK 3 GtkModelButton hides its image child when iconic is FALSE (the
// default for menus), so items with both an icon and text only show text.
// walk the popover and make any non-empty image widget visible so icons appear
// next to their labels
static void _popover_menu_reveal_icons(GtkWidget *widget)
{
  if(GTK_IS_MODEL_BUTTON(widget))
  {
    GList *bc = gtk_container_get_children(GTK_CONTAINER(widget));
    if(bc && GTK_IS_BOX(bc->data))
    {
      GList *boxc = gtk_container_get_children(GTK_CONTAINER(bc->data));
      if(boxc && GTK_IS_IMAGE(boxc->data))
      {
        GtkImage *img = GTK_IMAGE(boxc->data);
        if(gtk_image_get_storage_type(img) != GTK_IMAGE_EMPTY)
          gtk_widget_set_visible(GTK_WIDGET(img), TRUE);
      }
      g_list_free(boxc);
    }
    g_list_free(bc);
  }
  else if(GTK_IS_CONTAINER(widget))
  {
    GList *children = gtk_container_get_children(GTK_CONTAINER(widget));
    for(GList *l = children; l; l = l->next)
      _popover_menu_reveal_icons(GTK_WIDGET(l->data));
    g_list_free(children);
  }
}

// the model buttons under `w`, a submenu's back button (an inverted one) aside
static void _popover_menu_item_buttons(GtkWidget *w, GList **out)
{
  if(GTK_IS_MODEL_BUTTON(w))
  {
    gboolean inverted = FALSE;
    g_object_get(w, "inverted", &inverted, NULL);
    if(!inverted) *out = g_list_prepend(*out, w);
  }
  else if(GTK_IS_CONTAINER(w))
  {
    GList *children = gtk_container_get_children(GTK_CONTAINER(w));
    for(GList *l = children; l; l = l->next)
      _popover_menu_item_buttons(GTK_WIDGET(l->data), out);
    g_list_free(children);
  }
}

static gboolean _popover_menu_query_tooltip(GtkWidget *widget,
                                            gint x,
                                            gint y,
                                            gboolean keyboard_mode,
                                            GtkTooltip *tooltip,
                                            gpointer user_data)
{
  (void)x;
  (void)y;
  (void)keyboard_mode;

  dt_popover_tooltip_context_t *ctx = (dt_popover_tooltip_context_t *)user_data;
  const char *tooltip_id = g_object_get_data(G_OBJECT(widget), "dt-popover-tooltip-id");
  const char *tooltip_text = g_object_get_data(G_OBJECT(widget), "dt-popover-tooltip-text");

  if(ctx && ctx->factory && tooltip_id)
  {
    GtkWidget *custom = ctx->factory(tooltip_id, ctx->user_data);
    if(custom)
    {
      gtk_tooltip_set_custom(tooltip, custom);
      return TRUE;
    }
  }

  if(tooltip_text)
  {
    gtk_tooltip_set_text(tooltip, tooltip_text);
    return TRUE;
  }

  return FALSE;
}

// draw the icon dt_gui_menu_item_set_paint_icon() gave item `i` of `model`
// into its button. A pixbuf GIcon on the model instead would be PNG-encoded and
// decoded again, and a glycin-backed gdk-pixbuf does both in sandboxed helper
// processes: the first menu opened waits for them to start, up to a second
static void _popover_menu_apply_item_icon(GtkWidget *button,
                                          GMenuModel *model,
                                          const int i)
{
  guint64 paint_ptr = 0;
  if(!g_menu_model_get_item_attribute(model, i, DT_POPOVER_PAINT_ICON_ATTRIBUTE,
                                      "t", &paint_ptr)
     || !paint_ptr)
    return;
  const DTGTKCairoPaintIconFunc paint = (DTGTKCairoPaintIconFunc)(guintptr)paint_ptr;

  // the image is the first child of the GtkModelButton's box (gtkmodelbutton.c)
  GtkWidget *image = NULL;
  GList *bc = gtk_container_get_children(GTK_CONTAINER(button));
  if(bc && GTK_IS_BOX(bc->data))
  {
    GList *boxc = gtk_container_get_children(GTK_CONTAINER(bc->data));
    if(boxc && GTK_IS_IMAGE(boxc->data)) image = GTK_WIDGET(boxc->data);
    g_list_free(boxc);
  }
  g_list_free(bc);
  if(!image) return;

  // render in device pixels, so the icon stays sharp on a HiDPI screen
  const int size = DT_PIXEL_APPLY_DPI(16);
  const double ppd = darktable.gui->ppd;
  cairo_surface_t *cst =
    cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)(size * ppd), (int)(size * ppd));
  cairo_surface_set_device_scale(cst, ppd, ppd);
  cairo_t *cr = cairo_create(cst);
  cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(1.5));
  dt_gui_gtk_set_source_rgba(cr, DT_GUI_COLOR_BUTTON_FG, 1.0);
  paint(cr, 0, 0, size, size, 0, NULL);
  cairo_destroy(cr);
  gtk_image_set_from_surface(GTK_IMAGE(image), cst);
  cairo_surface_destroy(cst);
  // GtkModelButton hides its image in a labeled menu item, as in
  // _popover_menu_reveal_icons
  gtk_widget_set_visible(image, TRUE);
}

static void _popover_menu_apply_item_attributes(GtkWidget *button,
                                                GMenuModel *model,
                                                const int i,
                                                dt_popover_tooltip_context_t *ctx)
{
  _popover_menu_apply_item_icon(button, model, i);

  char *tooltip_id = NULL;
  char *tip = NULL;

  const gboolean has_tooltip_id = g_menu_model_get_item_attribute(model, i, "tooltip-id", "s", &tooltip_id);
  const gboolean has_tip = g_menu_model_get_item_attribute(model, i, "tooltip", "s", &tip);

  if(has_tooltip_id && ctx && ctx->factory)
  {
    gtk_widget_set_has_tooltip(button, TRUE);
    g_object_set_data_full(G_OBJECT(button), "dt-popover-tooltip-id", tooltip_id, g_free);
    tooltip_id = NULL;
    if(has_tip)
      g_object_set_data_full(G_OBJECT(button), "dt-popover-tooltip-text", tip, g_free);
    else
      g_object_set_data(G_OBJECT(button), "dt-popover-tooltip-text", NULL);
    tip = NULL;
    g_signal_connect(button, "query-tooltip", G_CALLBACK(_popover_menu_query_tooltip), ctx);
  }
  else if(has_tip)
  {
    gtk_widget_set_tooltip_text(button, tip);
  }

  g_free(tooltip_id);
  g_free(tip);

  // the item's action target, for a caller that reacts to the pointer over
  // it: GTK3 keeps the item behind the button private (gtkmenusectionbox.c)
  GVariant *target = g_menu_model_get_item_attribute_value(model, i, G_MENU_ATTRIBUTE_TARGET, NULL);
  if(target)
    g_object_set_data_full(G_OBJECT(button), "dt-popover-target", target,
                           (GDestroyNotify)g_variant_unref);
}

static void _popover_menu_apply_submenu_tooltips(GMenuModel *model,
                                                 const int i,
                                                 GMenuModel *submenu,
                                                 GtkStack *stack,
                                                 dt_popover_tooltip_context_t *ctx);

// apply the tooltip and icon attributes of `model` to the buttons of a submenu page,
// matched by label: GTK3 packs a back button first on such a page, which
// throws off matching by position, and binds each button's text to its
// item's label (gtkmenusectionbox.c). Callers only set the attribute on the
// model, so a GTK4 port replaces this walk and nothing else
// (GTK4 builds a nested popover per submenu, with no stack pages)
static void _popover_menu_apply_page_tooltips(GMenuModel *model,
                                              GList *buttons,
                                              GtkStack *stack,
                                              dt_popover_tooltip_context_t *ctx)
{
  const int n_items = g_menu_model_get_n_items(model);
  for(int i = 0; i < n_items; i++)
  {
    GMenuModel *section = g_menu_model_get_item_link(model, i, G_MENU_LINK_SECTION);
    if(section)
    {
      _popover_menu_apply_page_tooltips(section, buttons, stack, ctx);
      g_object_unref(section);
      continue;
    }
    GMenuModel *submenu = g_menu_model_get_item_link(model, i, G_MENU_LINK_SUBMENU);
    if(submenu)
    {
      _popover_menu_apply_submenu_tooltips(model, i, submenu, stack, ctx);
      g_object_unref(submenu);
    }
    char *label = NULL;
    if(g_menu_model_get_item_attribute(model, i, G_MENU_ATTRIBUTE_LABEL, "s", &label))
    {
      gchar *plain_label = dt_str_replace(label, "__", "_");
      for(GList *b = buttons; b; b = b->next)
      {
        gchar *text = NULL;
        g_object_get(b->data, "text", &text, NULL);
        if(!g_strcmp0(text, label) || !g_strcmp0(text, plain_label))
          _popover_menu_apply_item_attributes(GTK_WIDGET(b->data), model, i, ctx);
        g_free(text);
      }
      g_free(plain_label);
    }
    g_free(label);
  }
}

// the tooltips of the page of submenu `submenu`, item `i` of `model`: GTK3
// names the page after the item's label
static void _popover_menu_apply_submenu_tooltips(GMenuModel *model,
                                                 const int i,
                                                 GMenuModel *submenu,
                                                 GtkStack *stack,
                                                 dt_popover_tooltip_context_t *ctx)
{
  char *label = NULL;
  if(!g_menu_model_get_item_attribute(model, i, G_MENU_ATTRIBUTE_LABEL, "s", &label)) return;
  GtkWidget *page = gtk_stack_get_child_by_name(stack, label);
  g_free(label);
  if(!page) return;
  GList *buttons = NULL;
  _popover_menu_item_buttons(page, &buttons);
  _popover_menu_apply_page_tooltips(submenu, buttons, stack, ctx);
  g_list_free(buttons);
}

// walk GMenuModel and apply tooltip and icon attributes to its GtkModelButton widgets
static void _popover_menu_apply_tooltips(GMenuModel *model,
                                         GtkWidget *box,
                                         GtkStack *stack,
                                         dt_popover_tooltip_context_t *ctx)
{
  if(!model || !box) return;
  GtkWidget *target_box = box;
  if(g_strcmp0(G_OBJECT_TYPE_NAME(box), "GtkMenuSectionBox") == 0)
  {
    GList *c = gtk_container_get_children(GTK_CONTAINER(box));
    if(c)
    {
      target_box = GTK_WIDGET(c->data);
      g_list_free(c);
    }
  }

  GList *children = gtk_container_get_children(GTK_CONTAINER(target_box));
  GList *child_iter = children;
  const int n_items = g_menu_model_get_n_items(model);

  for(int i = 0; i < n_items && child_iter; i++)
  {
    GMenuModel *section = g_menu_model_get_item_link(model, i, G_MENU_LINK_SECTION);
    GMenuModel *submenu = g_menu_model_get_item_link(model, i, G_MENU_LINK_SUBMENU);

    if(section)
    {
      while(child_iter && g_strcmp0(G_OBJECT_TYPE_NAME(child_iter->data), "GtkMenuSectionBox") != 0)
        child_iter = child_iter->next;
      if(child_iter)
      {
        _popover_menu_apply_tooltips(section, GTK_WIDGET(child_iter->data), stack, ctx);
        child_iter = child_iter->next;
      }
      g_object_unref(section);
    }
    else if(submenu)
    {
      while(child_iter && !GTK_IS_MODEL_BUTTON(child_iter->data))
        child_iter = child_iter->next;
      if(child_iter)
      {
        _popover_menu_apply_item_attributes(GTK_WIDGET(child_iter->data), model, i, ctx);
        child_iter = child_iter->next;
      }
      _popover_menu_apply_submenu_tooltips(model, i, submenu, stack, ctx);
      g_object_unref(submenu);
    }
    else
    {
      while(child_iter && !GTK_IS_MODEL_BUTTON(child_iter->data))
        child_iter = child_iter->next;
      if(child_iter)
      {
        GtkWidget *item_widget = GTK_WIDGET(child_iter->data);
        _popover_menu_apply_item_attributes(item_widget, model, i, ctx);
        child_iter = child_iter->next;
      }
    }
  }
  g_list_free(children);
}

static void _popover_menu_set_tooltips(GtkWidget *popover,
                                       GMenuModel *model,
                                       dt_popover_tooltip_context_t *ctx)
{
  GtkWidget *stack = gtk_bin_get_child(GTK_BIN(popover));
  if(!stack || !GTK_IS_STACK(stack)) return;
  GList *pages = gtk_container_get_children(GTK_CONTAINER(stack));
  if(pages)
  {
    _popover_menu_apply_tooltips(model, GTK_WIDGET(pages->data), GTK_STACK(stack), ctx);
    g_list_free(pages);
  }
}

// GTK3 workaround: its popover slides submenus in as pages of one stack, named
// after their labels (see gtk_menu_section_box_insert_func in
// gtkmenusectionbox.c), and a menu model has no other name to give them. Two
// submenus with the same label then open the same page, whichever was meant.
// A repeated label gets zero-width spaces appended: it looks the same and
// names a page of its own. Labels on one page are made unique the same way,
// as _popover_menu_apply_page_tooltips finds an item's button by its label.
// GTK4's nested popovers attach each submenu to its own button, so the GTK4
// port drops this
static void _popover_menu_unique_labels(GMenuModel *model, GHashTable *seen, GHashTable *page)
{
  if(!G_IS_MENU(model)) return;
  const int n_items = g_menu_model_get_n_items(model);
  for(int i = 0; i < n_items; i++)
  {
    GMenuModel *section = g_menu_model_get_item_link(model, i, G_MENU_LINK_SECTION);
    if(section)
    {
      _popover_menu_unique_labels(section, seen, page);
      g_object_unref(section);
      continue;
    }
    GMenuModel *submenu = g_menu_model_get_item_link(model, i, G_MENU_LINK_SUBMENU);
    gchar *label = NULL;
    if(g_menu_model_get_item_attribute(model, i, G_MENU_ATTRIBUTE_LABEL, "s", &label))
    {
      GString *unique = g_string_new(label);
      while(g_hash_table_contains(page, unique->str)
            || (submenu && g_hash_table_contains(seen, unique->str)))
        g_string_append(unique, "\xe2\x80\x8b"); // U+200B
      if(strcmp(unique->str, label))
      {
        GMenuItem *item = g_menu_item_new_from_model(model, i);
        g_menu_item_set_label(item, unique->str);
        g_menu_remove(G_MENU(model), i);
        g_menu_insert_item(G_MENU(model), i, item);
        g_object_unref(item);
      }
      g_hash_table_add(page, g_strdup(unique->str));
      if(submenu) g_hash_table_add(seen, g_strdup(unique->str));
      g_string_free(unique, TRUE);
      g_free(label);
    }
    if(submenu)
    {
      GHashTable *sub_page = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
      _popover_menu_unique_labels(submenu, seen, sub_page);
      g_hash_table_destroy(sub_page);
      g_object_unref(submenu);
    }
  }
}
#endif

GtkWidget *dt_gui_popover_menu_from_model(GtkWidget *parent, GMenu *menu)
{
  return dt_gui_popover_menu_from_model_full(parent, menu, NULL, NULL);
}

GtkWidget *dt_gui_popover_menu_from_model_full(GtkWidget *parent,
                                               GMenu *menu,
                                               dt_gui_popover_tooltip_factory_t tooltip_factory,
                                               gpointer tooltip_user_data)
{
  GtkWidget *popover_menu;

#if !GTK_CHECK_VERSION(4, 0, 0)
  dt_popover_tooltip_context_t *tooltip_ctx = NULL;
  if(tooltip_factory)
  {
    tooltip_ctx = g_malloc0(sizeof(dt_popover_tooltip_context_t));
    tooltip_ctx->factory = tooltip_factory;
    tooltip_ctx->user_data = tooltip_user_data;
  }

  GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  // the popover's own top page
  g_hash_table_add(seen, g_strdup("main"));
  GHashTable *top_page = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  _popover_menu_unique_labels(G_MENU_MODEL(menu), seen, top_page);
  g_hash_table_destroy(top_page);
  g_hash_table_destroy(seen);
  popover_menu = gtk_popover_new_from_model(parent, G_MENU_MODEL(menu));
  if(tooltip_ctx)
    g_object_set_data_full(G_OBJECT(popover_menu), "dt-popover-tooltip-context", tooltip_ctx, g_free);
  _popover_menu_reveal_icons(popover_menu);
  _popover_menu_set_tooltips(popover_menu, G_MENU_MODEL(menu), tooltip_ctx);
  _popover_menu_make_scrollable(popover_menu, parent);
#else
  (void)tooltip_factory;
  (void)tooltip_user_data;
  popover_menu = gtk_popover_menu_new_from_model_full(G_MENU_MODEL(menu),
                                                      GTK_POPOVER_MENU_NESTED);
  gtk_widget_set_parent(popover_menu, parent);
#endif

  return popover_menu;
}


// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
