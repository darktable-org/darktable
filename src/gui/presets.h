/*
    This file is part of darktable,
    Copyright (C) 2010-2023 darktable developers.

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

#pragma once

#include "develop/blend.h"

#include <sqlite3.h>

struct dt_presets_params_t; // common/presets.h

// format flags stored into the presets database; the FOR_NOT_
// variants are negated to keep existing presets
typedef enum dt_gui_presets_format_flag_t
{
  FOR_LDR       = 1 << 0,
  FOR_RAW       = 1 << 1,
  FOR_HDR       = 1 << 2,
  FOR_NOT_MONO  = 1 << 3,
  FOR_NOT_COLOR = 1 << 4,
  FOR_MATRIX    = 1 << 5
} dt_gui_presets_format_flag_t;

enum // Lib and iop presets
{
  DT_ACTION_EFFECT_SHOW = DT_ACTION_EFFECT_DEFAULT_KEY,
//DT_ACTION_EFFECT_UP,
//DT_ACTION_EFFECT_DOWN,
  DT_ACTION_EFFECT_STORE = 3,
  DT_ACTION_EFFECT_DELETE = 4,
  DT_ACTION_EFFECT_EDIT = 5,
  DT_ACTION_EFFECT_UPDATE = 6,
  DT_ACTION_EFFECT_PREFERENCES = 7,
};
typedef struct dt_gui_presets_edit_dialog_t
{
  GtkWindow *parent;

  dt_iop_module_t *iop;
  gchar *module_name;
  gchar *operation;
  int op_version;

  GtkEntry *name, *description;
  GtkCheckButton *autoinit, *autoapply, *filter;
  GtkWidget *details;
  GtkWidget *model, *maker, *lens;
  GtkWidget *iso_min, *iso_max;
  GtkWidget *exposure_min, *exposure_max;
  GtkWidget *aperture_min, *aperture_max;
  GtkWidget *focal_length_min, *focal_length_max;
  GtkWidget *dialog, *and_label;
  gchar *original_name;
  gint old_id;
  GtkWidget *format_btn[5];

  GCallback callback;
  gpointer data;
} dt_gui_presets_edit_dialog_t;

#define DT_PRESETS_FOR_NOT (FOR_NOT_MONO | FOR_NOT_COLOR);

/** create a db table with presets for all operations. */
void dt_gui_presets_init();

/** add or replace a generic (i.e. non-exif specific) preset for this operation. */
/** the names _have_ to be marked for translation with _("") otherwise use dt_gui_presets_add_with_blendop */
#define dt_gui_presets_add_generic(name, ...) dt_gui_presets_add_generic(N##name, __VA_ARGS__)
void (dt_gui_presets_add_generic)(const char *name,
                                const dt_dev_operation_t op,
                                const int32_t version,
                                const void *params,
                                const int32_t params_size,
                                const gboolean enabled,
                                const dt_develop_blend_colorspace_t blend_cst);
#define BUILTIN_PRESET(name) BUILTIN_PREFIX name
/** same as add_generic but also supply blendop parameters for the presets. */
void dt_gui_presets_add_with_blendop(const char *name,
                                     const dt_dev_operation_t op,
                                     const int32_t version,
                                     const void *params,
                                     const int32_t params_size,
                                     const void *blend_params,
                                     const gboolean enabled);

/** update match strings for maker, model, lens. */
void dt_gui_presets_update_mml(const char *name,
                               const dt_dev_operation_t op,
                               const int32_t version,
                               const char *maker,
                               const char *model,
                               const char *lens);
/** update ranges for iso, aperture, exposure, and focal length, respectively. */
void dt_gui_presets_update_iso(const char *name,
                               const dt_dev_operation_t op,
                               const int32_t version,
                               const float min,
                               const float max);
void dt_gui_presets_update_av(const char *name,
                              const dt_dev_operation_t op,
                              const int32_t version,
                              const float min,
                              const float max);
void dt_gui_presets_update_tv(const char *name,
                              const dt_dev_operation_t op,
                              const int32_t version,
                              const float min,
                              const float max);
void dt_gui_presets_update_fl(const char *name,
                              const dt_dev_operation_t op,
                              const int32_t version,
                              const float min,
                              const float max);
/** update dt_gui_presets_format_flag_t */
void dt_gui_presets_update_format(const char *name,
                                  const dt_dev_operation_t op,
                                  const int32_t version,
                                  const int flag);
/** set auto apply property of preset. */
void dt_gui_presets_update_autoapply(const char *name,
                                     const dt_dev_operation_t op,
                                     const int32_t version,
                                     const gboolean autoapply);
/** set filter mode. if 1, the preset will only show for matching images. */
void dt_gui_presets_update_filter(const char *name,
                                  const dt_dev_operation_t op,
                                  const int32_t version,
                                  const int filter);

/** show the popup menu for the given module, with default behavior. */
void dt_gui_presets_popup_menu_show_for_module(GtkWidget *button, dt_iop_module_t *module);

/** ops for building a preset popup menu (dt_gui_presets_popup_menu_show()).
 *  rows() returns the menu's presets as dt_presets_params_t (common/presets.h,
 *  dt_presets_menu_rows_iop() or _lib()), name and writeprotect at least;
 *  the callbacks get one row each. */
typedef struct dt_gui_presets_menu_ops_t
{
  gpointer data;                     /* caller context, passed to every callback */
  const gchar *hide_defaults_pref;   /* conf key: which default presets to hide */
  GList *(*rows)(gpointer data);     /* the presets, freed with dt_presets_params_free */
  gboolean (*is_default)(const struct dt_presets_params_t *row, gpointer data);   /* dimmed built-in; NULL = none */
  gboolean (*is_disabled)(const struct dt_presets_params_t *row, gpointer data);  /* greyed out (wrong op version); NULL = none */
  gboolean (*is_active)(const struct dt_presets_params_t *row, gpointer data,
                        gboolean *writeprotect);               /* highlighted current-params match */
  int params_size;               /* 0 disables "store new preset" */
  void *activate_cb;             /* activate preset */
  void *manage_cb;               /* "manage presets..." item; NULL = none */
  void *edit_cb;                 /* "edit this preset.." */
  void *del_cb;                  /* "delete this preset" */
  void *store_cb;                /* "store new preset.." */
  void *update_cb;               /* "update preset" */
  void (*prefs)(GMenu *menu, GActionGroup *action_group, gpointer data); /* trailing prefs section; NULL = none */
} dt_gui_presets_menu_ops_t;

/** build the shared preset popup menu (the iop darkroom and lib header/
 *  modulegroups presets menus are the same menu).  The caller owns popping
 *  the menu up and any per-menu destroy cleanup; the menu is not popped and
 *  not destroyed here. */
GtkWidget *dt_gui_presets_popup_menu_show(GtkWidget *button,
                                          const dt_gui_presets_menu_ops_t *ops);

/** show popupmenu for favorite modules */
void dt_gui_favorite_presets_menu_show(GtkWidget *w);

/** apply a preset to the current module **/
void dt_gui_presets_apply_preset(const gchar* name, dt_iop_module_t *module);

/** the blend params of `module` as a preset stores them: with the forms of
    its mask (dt_masks_blend_blob_encode()). g_free() the result **/
void *dt_gui_presets_module_blend_blob(dt_iop_module_t *module, size_t *size);

/** an AI object stored as pixels, in a mask a preset or a style is about to
    store, applies to its own image only and is left out. TRUE to save without
    it: the user is asked, or, without a GUI to ask in, the log says so. For a
    style, `style_modules` names the modules whose masks hold one, one per line
    (dt_styles_history_pixel_mask_modules()); NULL for a preset. Every
    interactive save of a preset or style mask goes through here before it
    changes anything **/
gboolean dt_gui_presets_confirm_pixel_masks(const char *style_modules);

/** dt_gui_presets_confirm_pixel_masks() for a preset of `module`, when its
    mask holds such an object. TRUE to save the preset **/
gboolean dt_gui_presets_confirm_module_mask(dt_iop_module_t *module);

/** the blend part of dt_gui_presets_apply_preset(): commits a preset's stored
    blend params to `module`, converted to the current version with its mask
    migrated to flexi, or with the forms of its mask added to the image
    (dt_develop_blend_params_read()), and keeps a locked mask. Needs no GUI **/
void dt_gui_presets_apply_blend_params(dt_iop_module_t *module,
                                       const void *blendop_params,
                                       const int blendop_version,
                                       const int bl_length);

/** menu label of the "update preset <name>" entry; free with g_free() **/
gchar *dt_gui_presets_update_label(const char *preset_name);

/** apply next or previous preset to the current module **/
void dt_gui_presets_apply_adjacent_preset(dt_iop_module_t *module, const int direction);

/** apply any auto presets that are appropriate for the current module **/
gboolean dt_gui_presets_autoapply_for_module(dt_iop_module_t *module, GtkWidget *widget);

void dt_gui_presets_show_iop_edit_dialog(const char *name_in,
                                         dt_iop_module_t *module,
                                         GCallback final_callback,
                                         gpointer data,
                                         const gboolean allow_name_change,
                                         const gboolean allow_desc_change,
                                         const gboolean allow_remove,
                                         GtkWindow *parent);
void dt_gui_presets_show_edit_dialog(const char *name_in,
                                     const int rowid,
                                     GCallback final_callback,
                                     gpointer data,
                                     const gboolean allow_name_change,
                                     const gboolean allow_desc_change,
                                     const gboolean allow_remove,
                                     GtkWindow *parent);

gboolean dt_gui_presets_confirm_and_delete(const char *name,
                                           const char *module_name,
                                           const int rowid);

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
