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

#include "dtgtk/colorwheel.h"
#include "bauhaus/bauhaus.h"
#include "common/colorspaces.h"
#include "gui/gtk.h"

struct _GtkDarktableColorWheel
{
  GtkDrawingArea parent_instance;
  GtkWidget *hue, *chroma, *luminance;
  GtkWidget *popup, *popup_wheel;
  GArray *colors;
  float hue_value, chroma_value, scale;
  double drag_x, drag_y, last_dx, last_dy;
  guint pressed_button;
  gboolean dragging, resetting, expanded;
};

enum
{
  WHEEL_COLOR,
  WHEEL_HUE,
  WHEEL_CHROMA,
  WHEEL_LUMINANCE,
  WHEEL_FORCE_CHROMA,
  WHEEL_FOCUS
};

G_DEFINE_TYPE(GtkDarktableColorWheel, dtgtk_color_wheel, GTK_TYPE_DRAWING_AREA)

static guint _color_changed;
static void _popup_show(GtkDarktableColorWheel *wheel);

static double _radius(GtkWidget *widget)
{
  return MAX(1.0, MIN(gtk_widget_get_allocated_width(widget),
                     gtk_widget_get_allocated_height(widget))
                   / 2.0 - DT_PIXEL_APPLY_DPI(8));
}

void dtgtk_color_wheel_update(GtkWidget *widget)
{
  GtkDarktableColorWheel *wheel = DTGTK_COLOR_WHEEL(widget);
  if(!wheel->hue || !wheel->chroma) return;

  wheel->hue_value = dt_bauhaus_slider_get(wheel->hue);
  wheel->chroma_value = dt_bauhaus_slider_get(wheel->chroma);
  if(!wheel->dragging)
    wheel->scale = MAX(dt_bauhaus_slider_get_soft_max(wheel->chroma),
                        wheel->chroma_value);
  if(wheel->popup_wheel)
    dtgtk_color_wheel_update(wheel->popup_wheel);
  gtk_widget_queue_draw(widget);
}

static void _slider_changed(GtkWidget *slider,
                             GtkDarktableColorWheel *wheel)
{
  dtgtk_color_wheel_update(GTK_WIDGET(wheel));
}

static void _emit_color(GtkDarktableColorWheel *wheel,
                        const float hue,
                        const float chroma)
{
  if(!wheel->hue || !wheel->chroma) return;
  if(hue == wheel->hue_value
     && chroma == wheel->chroma_value)
    return;

  wheel->hue_value = hue;
  wheel->chroma_value = chroma;
  g_signal_emit(wheel, _color_changed, 0, hue, chroma);
  gtk_widget_queue_draw(GTK_WIDGET(wheel));
}

static void _reset(GtkDarktableColorWheel *wheel)
{
  if(!wheel->hue || !wheel->chroma) return;
  _emit_color(wheel, dt_bauhaus_slider_get_default(wheel->hue),
               dt_bauhaus_slider_get_default(wheel->chroma));
}

static float _slider_action(GtkWidget *slider,
                             const gboolean force,
                             const dt_action_effect_t effect,
                             const float size)
{
  const dt_action_def_t *def = dt_bauhaus_action_def(DT_BAUHAUS_SLIDER);
  const char *element = force ? "force" : "value";
  for(int i = 0; def->elements[i].name; i++)
    if(!strcmp(def->elements[i].name, element))
      return def->process(slider, i, effect, size);
  return DT_ACTION_NOT_VALID;
}

static gboolean _draw(GtkWidget *widget,
                        cairo_t *cr)
{
  GtkDarktableColorWheel *wheel = DTGTK_COLOR_WHEEL(widget);
  const double radius = _radius(widget);
  cairo_save(cr);
  cairo_translate(cr, gtk_widget_get_allocated_width(widget) / 2.0,
                  gtk_widget_get_allocated_height(widget) / 2.0);

  cairo_pattern_t *mesh = cairo_pattern_create_mesh();
  const guint segments = wheel->colors->len - 1;
  for(guint i = 0; i < segments; i++)
  {
    cairo_mesh_pattern_begin_patch(mesh);
    cairo_mesh_pattern_move_to(mesh, 0.0, 0.0);
    cairo_mesh_pattern_line_to(mesh, 0.0, 0.0);
    cairo_mesh_pattern_set_corner_color_rgb(mesh, 0, 1.0, 1.0, 1.0);
    cairo_mesh_pattern_set_corner_color_rgb(mesh, 1, 1.0, 1.0, 1.0);
    for(guint j = 0; j < 2; j++)
    {
      const float angle = (i + j) * DT_2PI_F / segments;
      const GdkRGBA color = g_array_index(wheel->colors, GdkRGBA, i + j);
      cairo_mesh_pattern_line_to(mesh, -radius * sinf(angle), radius * cosf(angle));
      cairo_mesh_pattern_set_corner_color_rgb(mesh, j + 2,
                                              color.red, color.green, color.blue);
    }
    cairo_mesh_pattern_end_patch(mesh);
  }
  cairo_set_source(cr, mesh);
  cairo_arc(cr, 0.0, 0.0, radius, 0.0, 2.0 * M_PI);
  cairo_fill(cr);
  cairo_pattern_destroy(mesh);

  const float angle = deg2radf(wheel->hue_value);
  const float position = wheel->scale > 0.f
    ? CLAMP(wheel->chroma_value / wheel->scale, 0.f, 1.f) : 0.f;
  cairo_arc(cr, -radius * position * sinf(angle), radius * position * cosf(angle),
            DT_PIXEL_APPLY_DPI(4), 0.0, 2.0 * M_PI);
  cairo_set_source_rgb(cr, 0.0, 0.0, 0.0);
  cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(3));
  cairo_stroke_preserve(cr);
  cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
  cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(1));
  cairo_stroke(cr);
  if(gtk_widget_has_focus(widget))
    gtk_render_focus(gtk_widget_get_style_context(widget), cr,
                      -radius, -radius, 2.0 * radius, 2.0 * radius);
  cairo_restore(cr);
  return FALSE;
}

static guint _modifiers(const guint state)
{
  const guint primary = dt_gui_primary_modifier();
  return state & GDK_CONTROL_MASK ? (state & ~GDK_CONTROL_MASK) | primary : state;
}

static void _apply_position(GtkDarktableColorWheel *wheel,
                             const guint state)
{
  const double distance = hypot(wheel->drag_x, wheel->drag_y);
  const guint primary = _modifiers(GDK_CONTROL_MASK);
  const gboolean force = dt_modifier_is(state, primary | GDK_SHIFT_MASK);
  const float limit = force ? dt_bauhaus_slider_get_hard_max(wheel->chroma)
                            : wheel->scale;
  const float hue = distance * _radius(GTK_WIDGET(wheel)) < DT_PIXEL_APPLY_DPI(2)
    ? wheel->hue_value
    : fmodf(rad2degf(atan2f(-wheel->drag_x, wheel->drag_y)) + 360.f, 360.f);
  const float chroma = distance * _radius(GTK_WIDGET(wheel)) < DT_PIXEL_APPLY_DPI(2)
    ? 0.f : CLAMP(distance * wheel->scale, 0.f, limit);
  _emit_color(wheel, hue, chroma);
}

static void _drag_begin(GtkGestureDrag *gesture,
                         double x,
                         double y,
                         GtkDarktableColorWheel *wheel)
{
  if(wheel->resetting
     || !wheel->hue
     || !wheel->chroma)
    return;
  GtkWidget *widget = GTK_WIDGET(wheel);
  const double radius = _radius(widget);
  const double dx = (x - gtk_widget_get_allocated_width(widget) / 2.0) / radius;
  const double dy = (y - gtk_widget_get_allocated_height(widget) / 2.0) / radius;
  if(hypot(dx, dy) > 1.0)
  {
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_DENIED);
    return;
  }

  dtgtk_color_wheel_update(widget);
  wheel->dragging = TRUE;
  wheel->last_dx = wheel->last_dy = 0.0;
  const guint state = _modifiers
    (dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(gesture)));
  const float angle = deg2radf(wheel->hue_value);
  const float position = wheel->scale > 0.f ? wheel->chroma_value / wheel->scale : 0.f;
  wheel->drag_x = state & _modifiers(GDK_CONTROL_MASK) ? -position * sinf(angle) : dx;
  wheel->drag_y = state & _modifiers(GDK_CONTROL_MASK) ? position * cosf(angle) : dy;
  gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  gtk_widget_grab_focus(widget);
  if(!(state & _modifiers(GDK_CONTROL_MASK))) _apply_position(wheel, state);
}

static void _drag_update(GtkGestureDrag *gesture,
                          double dx,
                          double dy,
                          GtkDarktableColorWheel *wheel)
{
  if(!wheel->dragging) return;
  GtkWidget *widget = GTK_WIDGET(wheel);
  const guint state = _modifiers
    (dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(gesture)));
  const float speed = dt_accel_get_speed_multiplier(widget, state);
  wheel->drag_x += (dx - wheel->last_dx) * speed / _radius(widget);
  wheel->drag_y += (dy - wheel->last_dy) * speed / _radius(widget);
  wheel->last_dx = dx;
  wheel->last_dy = dy;
  _apply_position(wheel, state);
}

static void _drag_end(GtkGestureDrag *gesture,
                       double dx,
                       double dy,
                       GtkDarktableColorWheel *wheel)
{
  _drag_update(gesture, dx, dy, wheel);
  wheel->dragging = FALSE;
  gtk_widget_queue_draw(GTK_WIDGET(wheel));
}

static void _drag_cancel(GtkGesture *gesture,
                          GdkEventSequence *sequence,
                          GtkDarktableColorWheel *wheel)
{
  wheel->dragging = FALSE;
  dtgtk_color_wheel_update(GTK_WIDGET(wheel));
}

static void _pressed(GtkGestureSingle *gesture,
                      int n_press,
                      double x,
                      double y,
                      GtkDarktableColorWheel *wheel)
{
  const guint button = dt_gui_current_button(gesture);
  wheel->pressed_button = button;
  if(button == GDK_BUTTON_PRIMARY)
  {
    wheel->resetting = n_press == 2;
    if(wheel->resetting)
    {
      wheel->dragging = FALSE;
      _reset(wheel);
    }
    gtk_widget_grab_focus(GTK_WIDGET(wheel));
  }
}

static void _released(GtkGestureSingle *gesture,
                       int n_press,
                       double x,
                       double y,
                       GtkDarktableColorWheel *wheel)
{
  const guint button = wheel->pressed_button;
  wheel->pressed_button = 0;
  if(button == GDK_BUTTON_SECONDARY) _popup_show(wheel);
}

static void _click_cancel(GtkGesture *gesture,
                           GdkEventSequence *sequence,
                           GtkDarktableColorWheel *wheel)
{
  wheel->pressed_button = 0;
}

static void _scroll(GtkEventControllerScroll *controller,
                     double dx,
                     double dy,
                     GtkDarktableColorWheel *wheel)
{
  if(!wheel->luminance) return;
  const guint state = _modifiers
    (dt_gui_get_current_event_state(GTK_EVENT_CONTROLLER(controller)));
  const float speed = dt_accel_get_speed_multiplier(wheel->luminance, state);
  // the slider action applies the base speed itself
  const float base = dt_accel_get_speed_multiplier(wheel->luminance, GDK_MODIFIER_MASK);
  const float amount = fabs(dy) * speed / MAX(base, FLT_EPSILON);
  _slider_action(wheel->luminance, FALSE,
                   dy > 0 ? DT_ACTION_EFFECT_DOWN : DT_ACTION_EFFECT_UP, amount);
}

static gboolean _key_pressed(GtkEventControllerKey *controller,
                              guint keyval,
                              guint keycode,
                              GdkModifierType state,
                              GtkDarktableColorWheel *wheel)
{
  state = _modifiers(state);
  const double step = DT_PIXEL_APPLY_DPI(2)
    * dt_accel_get_speed_multiplier(GTK_WIDGET(wheel), state)
    / _radius(GTK_WIDGET(wheel));
  const float angle = deg2radf(wheel->hue_value);
  const float position = wheel->scale > 0.f ? wheel->chroma_value / wheel->scale : 0.f;
  wheel->drag_x = -position * sinf(angle);
  wheel->drag_y = position * cosf(angle);
  switch(keyval)
  {
    case GDK_KEY_Left: wheel->drag_x -= step; break;
    case GDK_KEY_Right: wheel->drag_x += step; break;
    case GDK_KEY_Up: wheel->drag_y -= step; break;
    case GDK_KEY_Down: wheel->drag_y += step; break;
    case GDK_KEY_Home: _reset(wheel); return TRUE;
    case GDK_KEY_Menu: _popup_show(wheel); return TRUE;
    default: return FALSE;
  }
  if(wheel->chroma) _apply_position(wheel, state);
  return TRUE;
}

static void _popup_changed(GtkWidget *widget,
                            float hue,
                            float chroma,
                            GtkDarktableColorWheel *wheel)
{
  _emit_color(wheel, hue, chroma);
}

static void _popup_show(GtkDarktableColorWheel *wheel)
{
  if(wheel->expanded
     || !wheel->hue
     || !wheel->chroma)
    return;
  if(!wheel->popup)
  {
    wheel->popup = gtk_popover_new(GTK_WIDGET(wheel));
    g_object_ref_sink(wheel->popup);
    wheel->popup_wheel = dtgtk_color_wheel_new();
    DTGTK_COLOR_WHEEL(wheel->popup_wheel)->expanded = TRUE;
    gtk_widget_set_size_request(wheel->popup_wheel,
                                 DT_PIXEL_APPLY_DPI(280), DT_PIXEL_APPLY_DPI(280));
    dtgtk_color_wheel_bind(wheel->popup_wheel, wheel->hue,
                            wheel->chroma, wheel->luminance);
    dtgtk_color_wheel_set_colors(wheel->popup_wheel,
                                  (GdkRGBA *)wheel->colors->data, wheel->colors->len);
    g_signal_connect_object(wheel->popup_wheel, "color-changed",
                             G_CALLBACK(_popup_changed), wheel, 0);
    gtk_container_add(GTK_CONTAINER(wheel->popup), wheel->popup_wheel);
  }
  dtgtk_color_wheel_update(wheel->popup_wheel);
  gtk_widget_show_all(wheel->popup);
  gtk_popover_popup(GTK_POPOVER(wheel->popup));
  gtk_widget_grab_focus(wheel->popup_wheel);
}

static void _dispose(GObject *object)
{
  GtkDarktableColorWheel *wheel = DTGTK_COLOR_WHEEL(object);
  if(wheel->popup)
  {
    gtk_widget_destroy(wheel->popup);
    g_clear_object(&wheel->popup);
    wheel->popup_wheel = NULL;
  }
  g_clear_object(&wheel->hue);
  g_clear_object(&wheel->chroma);
  g_clear_object(&wheel->luminance);
  G_OBJECT_CLASS(dtgtk_color_wheel_parent_class)->dispose(object);
}

static void _finalize(GObject *object)
{
  GtkDarktableColorWheel *wheel = DTGTK_COLOR_WHEEL(object);
  g_array_free(wheel->colors, TRUE);
  G_OBJECT_CLASS(dtgtk_color_wheel_parent_class)->finalize(object);
}

static void dtgtk_color_wheel_class_init(GtkDarktableColorWheelClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->dispose = _dispose;
  object_class->finalize = _finalize;
  GTK_WIDGET_CLASS(klass)->draw = _draw;
  _color_changed = g_signal_new("color-changed", G_TYPE_FROM_CLASS(klass),
                                 G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                                 G_TYPE_NONE, 2, G_TYPE_FLOAT, G_TYPE_FLOAT);
}

static void dtgtk_color_wheel_init(GtkDarktableColorWheel *wheel)
{
  wheel->colors = g_array_new(FALSE, FALSE, sizeof(GdkRGBA));
  for(int i = 0; i <= 72; i++)
  {
    dt_aligned_pixel_t RGB;
    hsl2rgb(RGB, i / 72.f, 1.f, 0.5f);
    const GdkRGBA color = { RGB[0], RGB[1], RGB[2], 1.0 };
    g_array_append_val(wheel->colors, color);
  }
  gtk_widget_set_can_focus(GTK_WIDGET(wheel), TRUE);
  GtkGesture *click = GTK_GESTURE(dt_gui_connect_click(wheel, _pressed, NULL, wheel));
  g_signal_connect(click, "released", G_CALLBACK(_released), wheel);
  g_signal_connect(click, "cancel", G_CALLBACK(_click_cancel), wheel);
  GtkGesture *drag = dt_gui_connect_drag(wheel, _drag_begin, _drag_end,
                                         _drag_update, wheel);
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), GDK_BUTTON_PRIMARY);
  gtk_gesture_group(click, drag);
  g_signal_connect(drag, "cancel", G_CALLBACK(_drag_cancel), wheel);
  dt_gui_connect_scroll(wheel, GTK_EVENT_CONTROLLER_SCROLL_VERTICAL
                                | GTK_EVENT_CONTROLLER_SCROLL_DISCRETE, _scroll, wheel);
  dt_gui_connect_key(wheel, _key_pressed, wheel);
}

GtkWidget *dtgtk_color_wheel_new(void)
{
  return g_object_new(DTGTK_TYPE_COLOR_WHEEL, NULL);
}

void dtgtk_color_wheel_bind(GtkWidget *widget,
                            GtkWidget *hue,
                            GtkWidget *chroma,
                            GtkWidget *luminance)
{
  GtkDarktableColorWheel *wheel = DTGTK_COLOR_WHEEL(widget);
  g_return_if_fail(!wheel->hue && !wheel->chroma);
  g_return_if_fail(hue && chroma);
  wheel->hue = g_object_ref(hue);
  wheel->chroma = g_object_ref(chroma);
  if(luminance) wheel->luminance = g_object_ref(luminance);
  g_signal_connect_object(hue, "value-changed", G_CALLBACK(_slider_changed), wheel, 0);
  g_signal_connect_object(chroma, "value-changed",
                            G_CALLBACK(_slider_changed), wheel, 0);
  dtgtk_color_wheel_update(widget);
}

void dtgtk_color_wheel_set_colors(GtkWidget *widget,
                                  const GdkRGBA *colors,
                                  const guint count)
{
  GtkDarktableColorWheel *wheel = DTGTK_COLOR_WHEEL(widget);
  g_return_if_fail(colors && count > 3);
  g_array_set_size(wheel->colors, 0);
  g_array_append_vals(wheel->colors, colors, count);
  if(wheel->popup_wheel)
    dtgtk_color_wheel_set_colors(wheel->popup_wheel, colors, count);
  gtk_widget_queue_draw(widget);
}

static float _action_process(gpointer target,
                              dt_action_element_t element,
                              dt_action_effect_t effect,
                              float size)
{
  GtkDarktableColorWheel *wheel = DTGTK_COLOR_WHEEL(target);
  if(element == WHEEL_FOCUS)
  {
    if(DT_PERFORM_ACTION(size)) gtk_widget_grab_focus(GTK_WIDGET(wheel));
    return gtk_widget_has_focus(GTK_WIDGET(wheel));
  }
  if(element == WHEEL_COLOR && DT_PERFORM_ACTION(size))
  {
    if(effect == DT_ACTION_EFFECT_POPUP)
    {
      _popup_show(wheel);
      return wheel->chroma_value;
    }
    if(effect == DT_ACTION_EFFECT_RESET)
    {
      _reset(wheel);
      return wheel->chroma_value;
    }
  }
  GtkWidget *slider = element == WHEEL_HUE ? wheel->hue
    : element == WHEEL_LUMINANCE ? wheel->luminance : wheel->chroma;
  if(!slider) return DT_ACTION_NOT_VALID;
  return _slider_action(slider, element == WHEEL_FORCE_CHROMA, effect, size);
}

static const dt_action_element_def_t _elements[] =
{
  { N_("color"), dt_action_effect_value },
  { N_("hue"), dt_action_effect_value },
  { N_("chroma"), dt_action_effect_value },
  { N_("luminance"), dt_action_effect_value },
  { N_("force chroma"), dt_action_effect_value },
  { N_("focus"), dt_action_effect_activate },
  { NULL }
};

static const dt_shortcut_fallback_t _fallbacks[] =
{
  { .button = DT_SHORTCUT_LEFT, .click = DT_SHORTCUT_DOUBLE,
    .effect = DT_ACTION_EFFECT_RESET },
  { .button = DT_SHORTCUT_RIGHT, .effect = DT_ACTION_EFFECT_POPUP },
  { .element = WHEEL_LUMINANCE, .move = DT_SHORTCUT_MOVE_SCROLL,
    .effect = DT_ACTION_EFFECT_DEFAULT_MOVE },
  { .element = WHEEL_FORCE_CHROMA,
    .mods = GDK_CONTROL_MASK | GDK_SHIFT_MASK, .speed = 10.0 },
  { }
};

const dt_action_def_t dt_action_def_color_wheel =
{
  N_("color wheel"), _action_process, _elements, _fallbacks
};
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
