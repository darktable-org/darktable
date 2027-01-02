/*
    This file is part of darktable,
    Copyright (C) 2013-2026 darktable developers.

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

#include "develop/masks.h"
#include "bauhaus/bauhaus.h"
#include "common/debug.h"
#include "control/conf.h"
#include "control/control.h"
#include "develop/blend.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "develop/masks/path.h"

#pragma GCC diagnostic ignored "-Wshadow"

dt_masks_form_t *dt_masks_dup_masks_form(const dt_masks_form_t *form)
{
  if(!form) return NULL;

  dt_masks_form_t *new_form = malloc(sizeof(struct dt_masks_form_t));
  memcpy(new_form, form, sizeof(struct dt_masks_form_t));
  new_form->path_resize = dt_masks_path_resize_snapshot_ref(form->path_resize);

  // then duplicate the GList *points

  GList* newpoints = NULL;

  if(form->points)
  {
    const int size_item = (form->functions) ? form->functions->point_struct_size : 0;

    if(size_item != 0)
    {
      for(GList *pt = form->points; pt; pt = g_list_next(pt))
      {
        void *item = malloc(size_item);
        memcpy(item, pt->data, size_item);
        newpoints = g_list_prepend(newpoints, item);
      }
    }
  }
  // list was built in reverse order, so un-reverse it
  new_form->points = g_list_reverse(newpoints);

  return new_form;
}

static void *_dup_masks_form_cb(const void *formdata, const gpointer user_data)
{
  // duplicate the main form struct
  const dt_masks_form_t *form = (dt_masks_form_t *)formdata;
  const dt_masks_form_t *uform = (dt_masks_form_t *)user_data;
  const dt_masks_form_t *f = uform == NULL || form->formid != uform->formid ? form : uform;
  return (void *)dt_masks_dup_masks_form(f);
}

// duplicate the list of forms, replace item in the list with form with the same formid
GList *dt_masks_dup_forms_deep(GList *forms,
                               dt_masks_form_t *form)
{
  return (GList *)g_list_copy_deep(forms, _dup_masks_form_cb, (gpointer)form);
}

static dt_masks_point_group_t *_group_entry_in(const dt_develop_t *dev,
                                               const dt_masks_form_t *grp,
                                               const dt_mask_id_t formid,
                                               dt_mask_id_t *parentid,
                                               const int depth)
{
  if(!grp || !(grp->type & DT_MASKS_GROUP) || depth > DT_MASKS_NESTING_MAX) return NULL;
  for(GList *l = grp->points; l; l = g_list_next(l))
  {
    dt_masks_point_group_t *pt = l->data;
    if(pt->formid == formid)
    {
      if(parentid) *parentid = grp->formid;
      return pt;
    }
    // a form in a nested group (the mask manager builds those) is still used
    // by this module: without following it down, whichever group lists the
    // form first would win over the module's own
    const dt_masks_form_t *child = dt_masks_get_from_id(dev, pt->formid);
    if(child && (child->type & DT_MASKS_GROUP))
    {
      dt_masks_point_group_t *sub = _group_entry_in(dev, child, formid, parentid, depth + 1);
      if(sub) return sub;
    }
  }
  return NULL;
}

// gui->creation is set for any single form, including an AI object reopened
// to refine it, so a shape still being created is told apart by being in no
// group. the creation module's group is searched first: a form can be in
// several, and the tool must change the opacity its own module applies
dt_masks_point_group_t *dt_masks_group_entry(const dt_masks_form_t *form,
                                             dt_mask_id_t *parentid)
{
  if(parentid) *parentid = NO_MASKID;
  if(!form || (form->type & DT_MASKS_GROUP)) return NULL;

  const dt_develop_t *dev = darktable.develop;
  const dt_masks_form_gui_t *gui = dev->form_gui;
  const dt_iop_module_t *module = gui ? gui->creation_module : NULL;
  dt_masks_point_group_t *pt = (module && module->blend_params)
    ? _group_entry_in(dev, dt_masks_get_from_id(dev, module->blend_params->mask_id),
                      form->formid, parentid, 0)
    : NULL;
  for(const GList *l = dev->forms; l && !pt; l = g_list_next(l))
    pt = _group_entry_in(dev, l->data, form->formid, parentid, 0);
  return pt;
}

static int _get_opacity(const dt_masks_form_gui_t *gui,
                        const dt_masks_form_t *form)
{
  const dt_masks_point_group_t *fpt = g_list_nth_data(form->points, gui->group_edited);
  const dt_masks_form_t *sel = dt_masks_get_from_id(darktable.develop, fpt->formid);
  if(!sel) return 0;

  const dt_mask_id_t formid = sel->formid;

  // look for apacity
  const dt_masks_form_t *grp = dt_masks_get_from_id(darktable.develop, fpt->parentid);
  if(!grp || !(grp->type & DT_MASKS_GROUP)) return 0;

  int opacity = 0;
  for(GList *fpts = grp->points; fpts; fpts = g_list_next(fpts))
  {
    const dt_masks_point_group_t *fpt = fpts->data;
    if(fpt->formid == formid)
    {
      opacity = fpt->opacity * 100;
      break;
    }
  }

  return opacity;
}

static dt_masks_type_t _get_all_types_in_group(const dt_masks_form_t *form,
                                               const int depth)
{
  // a marker resolves to no form
  if(!form || depth > DT_MASKS_NESTING_MAX) return 0;
  if(form->type & DT_MASKS_GROUP)
  {
    dt_masks_type_t tp = 0;
    for(GList *l = form->points; l; l = g_list_next(l))
    {
      const dt_masks_point_group_t *pt = l->data;
      const dt_masks_form_t *f = dt_masks_get_from_id(darktable.develop, pt->formid);
      tp |= _get_all_types_in_group(f, depth + 1);
    }
    return tp;
  }
  else
  {
    return form->type;
  }
}

GSList *dt_masks_mouse_actions(const dt_masks_form_t *form)
{
  const dt_masks_type_t formtype = _get_all_types_in_group(form, 0);
  GSList *lm = NULL;

  if(form->functions && form->functions->setup_mouse_actions)
  {
    lm = form->functions->setup_mouse_actions(form);
  }
  // add the common action(s) shared by all shapes
  if(formtype != 0)
  {
    lm = dt_mouse_action_create_simple(lm, DT_MOUSE_ACTION_RIGHT, 0,
                                       _("[SHAPE] remove shape"));
  }

  return lm;
}

static void _set_hinter_message(const dt_masks_form_gui_t *gui,
                                const dt_masks_form_t *form)
{
  char msg[512] = "";

  const int ftype = form->type;

  int opacity = 100;

  const dt_masks_form_t *sel = form;
  if((ftype & DT_MASKS_GROUP) && (gui->group_edited >= 0))
  {
    // we get the selected form
    const dt_masks_point_group_t *fpt = g_list_nth_data(form->points, gui->group_edited);
    // group_edited can outlive a rebuild of form_visible that shortened it
    if(!fpt) return;
    sel = dt_masks_get_from_id(darktable.develop, fpt->formid);
    if(!sel) return;

    opacity = _get_opacity(gui, form);
  }
  else
  {
    // a new shape shows the default opacity; a tool reopened on a grouped
    // shape shows that shape's own, which is what ctrl+scroll changes there
    const dt_masks_point_group_t *pt = dt_masks_group_entry(form, NULL);
    opacity = pt
      ? (int)(pt->opacity * 100.0f)
      : (int)(dt_conf_get_float("plugins/darkroom/masks/opacity") * 100);
  }

  if(sel->functions && sel->functions->set_hint_message)
  {
    // pass the selected sub-form (sel), not the outer form: when editing a
    // group member, `form` is the group, so its type/points would not describe
    // the shape the hint is about (e.g. whether it is a clone with a source)
    sel->functions->set_hint_message(gui, sel, opacity, msg, sizeof(msg));
  }

  dt_control_hinter_message(msg);
}

void dt_masks_init_form_gui(dt_masks_form_gui_t *gui)
{
  memset(gui, 0, sizeof(dt_masks_form_gui_t));

  gui->posx = gui->posy = -1.0f;
  gui->posx_source = gui->posy_source = -1.0f;
  gui->source_pos_type = DT_MASKS_SOURCE_POS_RELATIVE_TEMP;
  gui->panel_hover_formids = NULL;
  gui->panel_selected_formid = INVALID_MASKID;
  gui->canvas_hover_formid = INVALID_MASKID;
}

void dt_masks_gui_form_create(dt_masks_form_t *form,
                              dt_masks_form_gui_t *gui,
                              const int index,
                              const dt_iop_module_t *module)
{
  const int npoints = g_list_length(gui->points);

  if(npoints == index)
    gui->points = g_list_append(gui->points, calloc(1, sizeof(dt_masks_form_gui_points_t)));
  else if(npoints > index)
    dt_masks_gui_form_remove(form, gui, index);
  else
    return;

  dt_masks_form_gui_points_t *gpt = g_list_nth_data(gui->points, index);

  if(dt_masks_get_points_border(darktable.develop, form,
                                &gpt->points, &gpt->points_count,
                                &gpt->border, &gpt->border_count, 0, NULL))
  {
    if(form->type & DT_MASKS_CLONE)
      dt_masks_get_points_border(darktable.develop, form,
                                 &gpt->source, &gpt->source_count, NULL, NULL, 1, module);
    gui->pipe_hash = darktable.develop->preview_pipe->backbuf_hash;
    gui->formid = form->formid;
  }
}

void dt_masks_form_gui_points_free(const gpointer data)
{
  if(!data) return;

  dt_masks_form_gui_points_t *gpt = (dt_masks_form_gui_points_t *)data;

  dt_free_align(gpt->points);
  dt_free_align(gpt->border);
  dt_free_align(gpt->source);
  free(gpt);
}

void dt_masks_gui_form_remove(dt_masks_form_t *form,
                              dt_masks_form_gui_t *gui,
                              const int index)
{
  dt_masks_form_gui_points_t *gpt = g_list_nth_data(gui->points, index);
  gui->pipe_hash = DT_INVALID_HASH;
  gui->formid = NO_MASKID;

  if(gpt)
  {
    gpt->points_count = gpt->border_count = gpt->source_count = 0;
    dt_free_align(gpt->points);
    gpt->points = NULL;
    dt_free_align(gpt->border);
    gpt->border = NULL;
    dt_free_align(gpt->source);
    gpt->source = NULL;
  }
}

// Maximum fraction of the image dimension by which a dragged mask node /
// anchor / clone source may be pushed outside the image.
#define DT_MASKS_MOVE_MARGIN 0.5f

void dt_masks_clamp_move_pts(float *pts, const float wd, const float ht)
{
  const float mx = DT_MASKS_MOVE_MARGIN * wd;
  const float my = DT_MASKS_MOVE_MARGIN * ht;
  pts[0] = fminf(fmaxf(pts[0], -mx), wd + mx);
  pts[1] = fminf(fmaxf(pts[1], -my), ht + my);
}

void dt_masks_gui_form_test_create(dt_masks_form_t *form,
                                   dt_masks_form_gui_t *gui,
                                   const dt_iop_module_t *module)
{
  // we test if the image has changed
  if(gui->pipe_hash != DT_INVALID_HASH)
  {
    if(gui->pipe_hash != darktable.develop->preview_pipe->backbuf_hash)
    {
      dt_print(DT_DEBUG_EXPOSE, "[dt_masks_gui_form_test_create] refreshes mask visualizer");
      gui->pipe_hash = DT_INVALID_HASH;
      gui->formid = NO_MASKID;
      g_list_free_full(gui->points, dt_masks_form_gui_points_free);
      gui->points = NULL;
    }
  }

  // we create the spots if needed
  if(gui->pipe_hash == DT_INVALID_HASH)
  {
    if(form->type & DT_MASKS_GROUP)
    {
      int pos = 0;
      for(GList *fpts = form->points; fpts;  fpts = g_list_next(fpts))
      {
        const dt_masks_point_group_t *fpt = fpts->data;
        dt_masks_form_t *sel = dt_masks_get_from_id(darktable.develop, fpt->formid);
        if(!sel) return;
        dt_masks_gui_form_create(sel, gui, pos, module);
        pos++;
      }
    }
    else
      dt_masks_gui_form_create(form, gui, 0, module);
  }
}

// does `id` name a form in `forms`, or a group marker in one of them? The two
// share one id space: a form taking a marker's id would be found wherever the
// marker's formid is looked up
static gboolean _id_taken(GList *forms, const dt_mask_id_t id)
{
  for(const GList *f = forms; f; f = g_list_next(f))
  {
    const dt_masks_form_t *ff = f->data;
    if(ff->formid == id) return TRUE;
    if(!(ff->type & DT_MASKS_GROUP)) continue;
    for(const GList *p = ff->points; p; p = g_list_next(p))
    {
      const dt_masks_point_group_t *pt = p->data;
      if(dt_masks_point_is_marker(pt) && pt->formid == id) return TRUE;
    }
  }
  return FALSE;
}

static void _check_id(dt_masks_form_t *form)
{
  dt_mask_id_t nid = 100;
  while(_id_taken(darktable.develop->forms, form->formid)) form->formid = nid++;
}

static void _set_group_name_from_module(const dt_iop_module_t *module,
                                        dt_masks_form_t *grp)
{
  gchar *module_label = dt_history_item_get_name(module);
  snprintf(grp->name, sizeof(grp->name), _("group `%s'"), module_label);
  g_free(module_label);
}

// a module's group: with `own`, the shapes an IOP_FLAGS_NO_MASKS module
// (retouch, spots) uses itself, otherwise its blend mask. The same group for
// every other module
static dt_mask_id_t _module_group_id(const dt_iop_module_t *module, const gboolean own)
{
  return own ? module->blend_params->mask_id
             : dt_develop_blend_mask_group_id(module, module->blend_params);
}

// a clone group is retouch's own list of shapes, never a blend mask
static dt_masks_form_t *_group_create(dt_develop_t *dev,
                                      const dt_iop_module_t *module,
                                      const dt_masks_type_t type)
{
  dt_masks_form_t* grp = dt_masks_create(type);
  _set_group_name_from_module(module, grp);
  _check_id(grp);
  dev->forms = g_list_append(dev->forms, grp);
  if(type & DT_MASKS_CLONE)
    module->blend_params->mask_id = grp->formid;
  else
    dt_develop_blend_set_mask_group_id(module, module->blend_params, grp->formid);
  return grp;
}

dt_masks_form_t *dt_masks_module_group_create(dt_develop_t *dev, dt_iop_module_t *module)
{
  dt_masks_form_t *grp = _group_create(dev, module, DT_MASKS_GROUP);
  grp->points = g_list_append(NULL, dt_masks_marker_new(dev->forms, grp, 0));
  return grp;
}

static dt_masks_form_t *_group_from_module(const dt_develop_t *dev,
                                           const dt_iop_module_t *module,
                                           const gboolean own)
{
  return dt_masks_get_from_id(dev, _module_group_id(module, own));
}

gboolean dt_masks_is_in_module(const dt_mask_id_t maskid, const dt_iop_module_t *module)
{
  if(!dt_is_valid_maskid(maskid) || !module) return FALSE;

  const dt_mask_id_t grid = _module_group_id(module, FALSE);
  if(maskid == grid) return TRUE;

  const dt_masks_form_t *root = dt_masks_get_from_id(module->dev, grid);
  return _group_entry_in(module->dev, root, maskid, NULL, 0) != NULL;
}

void dt_masks_register_forms(dt_develop_t *dev,
                             dt_iop_module_t *module,
                             GList *forms)
{
  for(GList *l = forms;
      l;
      l = g_list_next(l))
  {
    dt_masks_form_t *form = l->data;
    dev->forms = g_list_append(dev->forms, form);
  }

  dt_dev_add_masks_history_item(dev, module, TRUE);
}

void dt_masks_assign_unique_name(dt_develop_t *dev, dt_masks_form_t *form)
{
  // mask nb will be at least the length of the list

  // count only the same forms to have a clean numbering
  guint nb = 0;
  for(GList *l = dev->forms; l; l = g_list_next(l))
  {
    const dt_masks_form_t *f = l->data;
    if(f->type == form->type)
      nb++;
  }

  gboolean exist = FALSE;

  // check that we do not have duplicate, in case some masks have been
  // removed we can have hole and so nb could already exists.
  do
  {
    exist = FALSE;
    nb++;

    if(form->functions && form->functions->set_form_name)
      form->functions->set_form_name(form, nb);

    for(GList *l = dev->forms; l; l = g_list_next(l))
    {
      const dt_masks_form_t *f = l->data;
      if(!strcmp(f->name, form->name))
      {
        exist = TRUE;
        break;
      }
    }
  } while(exist);
}

// the opacity a new element starts at. Parametric and raster elements start
// opaque, as no canvas gesture sets theirs. A shape takes the remembered shape
// opacity, which goes back to 1 after each shape unless opacity is sticky
static float _new_shape_default_opacity(const dt_masks_type_t type)
{
  if(type & (DT_MASKS_PARAMETRIC | DT_MASKS_RASTER)) return 1.0f;
  const float op = dt_conf_get_float("plugins/darkroom/masks/opacity");
  if(dt_conf_get_bool("plugins/darkroom/masks/opacity_not_sticky"))
    dt_conf_set_float("plugins/darkroom/masks/opacity", 1.0f);
  return op;
}

dt_masks_point_group_t *dt_masks_group_insert_point(dt_develop_t *dev,
                                                    dt_iop_module_t *module,
                                                    dt_masks_form_t *form)
{
  // a clone group is retouch's own list of shapes, never a flexi mask. Every
  // other mask is one, whatever the mode: the mask of a module whose mask is
  // still off is switched on only after this, by the history item its element
  // commits (dt_dev_add_masks_history_item)
  const gboolean flexi = !(form->type & (DT_MASKS_CLONE | DT_MASKS_NON_CLONE));
  // is there already a masks group for this module ?
  dt_masks_form_t *grp = _group_from_module(dev, module, !flexi);
  if(!grp)
  {
    // we create a new group
    if(flexi)
      grp = dt_masks_module_group_create(dev, module);
    else
      grp = _group_create(dev, module, DT_MASKS_GROUP | DT_MASKS_CLONE);
  }
  // we add the form in this group
  dt_masks_point_group_t *grpt = calloc(1, sizeof(dt_masks_point_group_t));
  grpt->formid = form->formid;
  grpt->parentid = grp->formid;
  grpt->state = DT_MASKS_STATE_SHOW | DT_MASKS_STATE_USE;
  grpt->opacity = _new_shape_default_opacity(form->type);
  grpt->group_opacity = 1.0f;
  // a group's opacity is its marker's, which the panel edits: the reference
  // to it stays neutral (a traced AI object, object.c, is one)
  dt_masks_point_group_t *marker =
    (form->type & DT_MASKS_GROUP) ? dt_masks_group_marker(form) : NULL;
  if(marker)
  {
    marker->group_opacity = grpt->opacity;
    grpt->opacity = 1.0f;
  }

  if(flexi)
  {
    // a flexi element has no operator of its own: its group's marker holds it.
    // The panel's target group: on top of it, which for an empty group is
    // right after its marker, at whatever depth it is. Without one the
    // element lands in the top group
    dt_iop_gui_blend_data_t *bd = module->blend_data;
    dt_masks_form_t *owner = grp;
    GList *after = bd && bd->insert_active && dt_is_valid_maskid(bd->insert_after_fid)
                     ? dt_masks_group_find_node(dev->forms, grp, bd->insert_after_fid, &owner)
                     : NULL;
    grpt->parentid = owner->formid;
    owner->points = after ? g_list_insert_before(owner->points, after->next, grpt)
                          : g_list_append(owner->points, grpt);
  }
  else
  {
    if(grp->points)
      grpt->state |= form->type == DT_MASKS_BRUSH ? DT_MASKS_STATE_SUM : DT_MASKS_STATE_UNION;
    grp->points = g_list_append(grp->points, grpt);
  }
  return grpt;
}

void dt_masks_group_insert_member(dt_develop_t *dev,
                                  dt_iop_module_t *module,
                                  dt_masks_form_t *form,
                                  dt_masks_form_gui_t *gui)
{
  dt_masks_group_insert_point(dev, module, form);
  // we save the group
  dt_dev_add_masks_history_item(dev, module, TRUE);
  if(gui)
  {
    gui->panel_selected_formid = form->formid;
  }
  else if(dev && dev->form_gui)
  {
    dev->form_gui->panel_selected_formid = form->formid;
  }
  // the panel selects what joined the mask, never a retouch shape
  if(module && module->blend_data && !(form->type & (DT_MASKS_CLONE | DT_MASKS_NON_CLONE)))
  {
    dt_iop_gui_blend_data_t *bd = module->blend_data;
    bd->panel_selected_formid = form->formid;
  }
  // we update module gui
  if(gui) dt_masks_iop_update(module);
}

void dt_masks_gui_form_save_creation(dt_develop_t *dev,
                                     dt_iop_module_t *module,
                                     dt_masks_form_t *form,
                                     dt_masks_form_gui_t *gui)
{
  // the panel's list is rebuilt once, for what this leaves, not at each step
  if(module) dt_iop_gui_blend_masks_hold_rebuild(module);
  // we check if the id is already registered
  _check_id(form);

  if(gui) gui->creation = FALSE;

  dt_masks_assign_unique_name(dev, form);

  dev->forms = g_list_append(dev->forms, form);

  dt_dev_add_masks_history_item(dev, module, TRUE);

  if(module) dt_masks_group_insert_member(dev, module, form, gui);

  // show the form if needed
  if(gui)
  {
    dev->form_gui->formid = form->formid;
    dev->form_gui->panel_selected_formid = form->formid;
  }
  if(module && module->blend_data && !(form->type & (DT_MASKS_CLONE | DT_MASKS_NON_CLONE)))
  {
    dt_iop_gui_blend_data_t *bd = module->blend_data;
    bd->panel_selected_formid = form->formid;
  }
}

int dt_masks_form_duplicate(dt_develop_t *dev, const dt_mask_id_t formid)
{
  // we create a new empty form
  dt_masks_form_t *fbase = dt_masks_get_from_id(dev, formid);
  if(!fbase) return -1;
  dt_masks_form_t *fdest = dt_masks_create(fbase->type);
  _check_id(fdest);

  // we copy the base values
  fdest->source[0] = fbase->source[0];
  fdest->source[1] = fbase->source[1];
  fdest->source[2] = fbase->source[2];
  fdest->version = fbase->version;
  snprintf(fdest->name, sizeof(fdest->name), _("copy of `%s'"), fbase->name);

  darktable.develop->forms = g_list_append(dev->forms, fdest);

  // we copy all the points
  if(fbase->functions && fbase->functions->duplicate_points)
    fbase->functions->duplicate_points(dev, fbase, fdest);

  // we save the form
  dt_dev_add_masks_history_item(dev, NULL, TRUE);

  // and we return its id
  return fdest->formid;
}

dt_mask_id_t dt_masks_form_copy(dt_develop_t *dev, const dt_mask_id_t formid)
{
  dt_masks_form_t *base = dt_masks_get_from_id(dev, formid);
  if(!base) return INVALID_MASKID;
  dt_masks_form_t *dest = dt_masks_create(base->type);
  if(!dest) return INVALID_MASKID;
  _check_id(dest);
  memcpy(dest->source, base->source, sizeof(dest->source));
  dest->version = base->version;
  dt_strlcpy_fixed_to_fixed(dest->name, sizeof(dest->name), base->name, sizeof(base->name));
  dev->forms = g_list_append(dev->forms, dest);

  // a group's members are copied too: _group_duplicate_points in group.c
  // would do the same, but records a history item per member
  if(base->type & DT_MASKS_GROUP)
  {
    for(GList *l = base->points; l; l = g_list_next(l))
    {
      const dt_masks_point_group_t *pt = l->data;
      if(dt_masks_point_is_marker(pt))
      {
        dt_masks_group_copy_marker(dev->forms, dest, pt);
        continue;
      }
      const dt_mask_id_t nid = dt_masks_form_copy(dev, pt->formid);
      if(!dt_is_valid_maskid(nid)) continue;
      dt_masks_point_group_t *npt = calloc(1, sizeof(dt_masks_point_group_t));
      memcpy(npt, pt, sizeof(dt_masks_point_group_t));
      npt->formid = nid;
      npt->parentid = dest->formid;
      dest->points = g_list_append(dest->points, npt);
    }
  }
  else if(base->functions && base->functions->duplicate_points)
    base->functions->duplicate_points(dev, base, dest);

  return dest->formid;
}

int dt_masks_get_points_border(dt_develop_t *dev,
                               dt_masks_form_t *form,
                               float **points,
                               int *points_count,
                               float **border,
                               int *border_count,
                               const int source,
                               const dt_iop_module_t *module)
{
  if(form->functions && form->functions->get_points_border)
  {
    return form->functions->get_points_border(dev, form, points, points_count,
                                              border, border_count, source,
                                              module);
  }
  return 0;
}

int dt_masks_get_area(const dt_iop_module_t *module,
                      const dt_dev_pixelpipe_iop_t *piece,
                      dt_masks_form_t *form,
                      int *width,
                      int *height,
                      int *posx,
                      int *posy)
{
  if(form->functions && form->functions->get_area)
    return form->functions->get_area(module, piece, form, width, height, posx, posy);

  return 0;
}

int dt_masks_get_source_area(dt_iop_module_t *module,
                             dt_dev_pixelpipe_iop_t *piece,
                             dt_masks_form_t *form,
                             int *width,
                             int *height,
                             int *posx,
                             int *posy)
{
  *width = *height = *posx = *posy = 0;

  // must be a clone form
  if(form->type & DT_MASKS_CLONE)
  {
    if(form->functions && form->functions->get_source_area)
      return form->functions->get_source_area(module, piece, form, width, height,
                                              posx, posy);
  }
  return 0;
}

int dt_masks_version(void)
{
  return DEVELOP_MASKS_VERSION;
}

static int _masks_legacy_params_v1_to_v2(const dt_develop_t *dev, void *params)
{
  /*
   * difference: before v2 images were originally rotated on load, and then
   * maybe in flip iop
   * after v2: images are only rotated in flip iop.
   */

  dt_masks_form_t *m = (dt_masks_form_t *)params;

  const dt_image_orientation_t ori = dt_image_orientation(&dev->image_storage);

  if(ori == ORIENTATION_NONE)
  {
    // image is not rotated, we're fine!
    m->version = 2;
    return 0;
  }
  else
  {
    if(dev->iop == NULL) return 1;

    dt_iop_module_t *module = dt_iop_get_module_from_list(dev->iop, "flip");

    if(module == NULL) return 1;

    dt_dev_pixelpipe_iop_t piece = { 0 };

    module->init_pipe(module, NULL, &piece);
    module->commit_params(module, module->default_params, NULL, &piece);

    piece.buf_in.width = 1;
    piece.buf_in.height = 1;

    GList *p = m->points;

    if(!p) return 1;

    if(m->type & DT_MASKS_CIRCLE)
    {
      dt_masks_point_circle_t *circle = p->data;
      module->distort_backtransform(module, &piece, circle->center, 1);
    }
    else if(m->type & DT_MASKS_PATH)
    {
      for(; p; p = g_list_next(p))
      {
        dt_masks_point_path_t *path = p->data;
        module->distort_backtransform(module, &piece, path->corner, 1);
        module->distort_backtransform(module, &piece, path->ctrl1, 1);
        module->distort_backtransform(module, &piece, path->ctrl2, 1);
      }
    }
    else if(m->type & DT_MASKS_GRADIENT)
    { // TODO: new ones have wrong rotation.
      dt_masks_point_gradient_t *gradient = p->data;
      module->distort_backtransform(module, &piece, gradient->anchor, 1);

      if(ori == ORIENTATION_ROTATE_180_DEG)
        gradient->rotation -= 180.0f;
      else if(ori == ORIENTATION_ROTATE_CCW_90_DEG)
        gradient->rotation -= 90.0f;
      else if(ori == ORIENTATION_ROTATE_CW_90_DEG)
        gradient->rotation -= -90.0f;
    }
    else if(m->type & DT_MASKS_ELLIPSE)
    {
      dt_masks_point_ellipse_t *ellipse = p->data;
      module->distort_backtransform(module, &piece, ellipse->center, 1);

      if(ori & ORIENTATION_SWAP_XY)
      {
        const float y = ellipse->radius[0];
        ellipse->radius[0] = ellipse->radius[1];
        ellipse->radius[1] = y;
      }
    }
    else if(m->type & DT_MASKS_BRUSH)
    {
      for(; p; p = g_list_next(p))
      {
        dt_masks_point_brush_t *brush = p->data;
        module->distort_backtransform(module, &piece, brush->corner, 1);
        module->distort_backtransform(module, &piece, brush->ctrl1, 1);
        module->distort_backtransform(module, &piece, brush->ctrl2, 1);
      }
    }

    if(m->type & DT_MASKS_CLONE)
    {
      // NOTE: can be: DT_MASKS_CIRCLE, DT_MASKS_ELLIPSE, DT_MASKS_PATH
      module->distort_backtransform(module, &piece, m->source, 1);
    }

    m->version = 2;

    return 0;
  }
}

static void _masks_legacy_params_v2_to_v3_transform(const dt_image_t *img,
                                                      float *points)
{
  const float w = img->width;
  const float h = img->height;
  const float cx = img->crop_x;
  const float cy = img->crop_y;
  const float cw = img->p_width;
  const float ch = img->p_height;

  /*
   * masks coordinates are normalized, so we need to:
   * 1. de-normalize them by image original cropped dimensions
   * 2. un-crop them by adding top-left crop coordinates
   * 3. normalize them by the image fully uncropped dimensions
   */
  points[0] = ((points[0] * cw) + cx) / w;
  points[1] = ((points[1] * ch) + cy) / h;
}

static void _masks_legacy_params_v2_to_v3_transform_only_rescale
  (const dt_image_t *img,
   float *points,
   const size_t points_count)
{
  const float w = img->width;
  const float h = img->height;
  const float cw = img->p_width;
  const float ch = img->p_height;

  /*
   * masks coordinates are normalized, so we need to:
   * 1. de-normalize them by minimal of image original cropped dimensions
   * 2. normalize them by the minimal of image fully uncropped dimensions
   */
  for(size_t i = 0; i < points_count; i++)
    points[i] = ((points[i] * MIN(cw, ch))) / MIN(w, h);
}

static int _masks_legacy_params_v2_to_v3(const dt_develop_t *dev, void *params)
{
  /*
   * difference: before v3 images were originally cropped on load
   * after v3: images are cropped in rawprepare iop.
   */

  dt_masks_form_t *m = (dt_masks_form_t *)params;

  const dt_image_t *img = &(dev->image_storage);

  if(img->p_width == img->width
     && img->p_height == img->height)
  {
    // image has no "raw cropping", we're fine!
    m->version = 3;
    return 0;
  }
  else
  {
    GList *p = m->points;

    if(!p) return 1;

    if(m->type & DT_MASKS_CIRCLE)
    {
      dt_masks_point_circle_t *circle = p->data;
      _masks_legacy_params_v2_to_v3_transform(img, circle->center);
      _masks_legacy_params_v2_to_v3_transform_only_rescale(img, &circle->radius, 1);
      _masks_legacy_params_v2_to_v3_transform_only_rescale(img, &circle->border, 1);
    }
    else if(m->type & DT_MASKS_PATH)
    {
      for(; p; p = g_list_next(p))
      {
        dt_masks_point_path_t *path = p->data;
        _masks_legacy_params_v2_to_v3_transform(img, path->corner);
        _masks_legacy_params_v2_to_v3_transform(img, path->ctrl1);
        _masks_legacy_params_v2_to_v3_transform(img, path->ctrl2);
        _masks_legacy_params_v2_to_v3_transform_only_rescale(img, path->border, 2);
      }
    }
    else if(m->type & DT_MASKS_GRADIENT)
    {
      dt_masks_point_gradient_t *gradient = p->data;
      _masks_legacy_params_v2_to_v3_transform(img, gradient->anchor);
    }
    else if(m->type & DT_MASKS_ELLIPSE)
    {
      dt_masks_point_ellipse_t *ellipse = p->data;
      _masks_legacy_params_v2_to_v3_transform(img, ellipse->center);
      _masks_legacy_params_v2_to_v3_transform_only_rescale(img, ellipse->radius, 2);
      _masks_legacy_params_v2_to_v3_transform_only_rescale(img, &ellipse->border, 1);
    }
    else if(m->type & DT_MASKS_BRUSH)
    {
      for(; p;  p = g_list_next(p))
      {
        dt_masks_point_brush_t *brush = p->data;
        _masks_legacy_params_v2_to_v3_transform(img, brush->corner);
        _masks_legacy_params_v2_to_v3_transform(img, brush->ctrl1);
        _masks_legacy_params_v2_to_v3_transform(img, brush->ctrl2);
        _masks_legacy_params_v2_to_v3_transform_only_rescale(img, brush->border, 2);
      }
    }

    if(m->type & DT_MASKS_CLONE)
    {
      // NOTE: can be: DT_MASKS_CIRCLE, DT_MASKS_ELLIPSE, DT_MASKS_PATH
      _masks_legacy_params_v2_to_v3_transform(img, m->source);
    }

    m->version = 3;

    return 0;
  }
}

static int _masks_legacy_params_v3_to_v4(dt_develop_t *dev, void *params)
{
  /*
   * difference affecting ellipse
   * up to v3: only equidistant feathering
   * after v4: choice between equidistant and proportional feathering
   * type of feathering is defined in new flags parameter
   */

  dt_masks_form_t *m = (dt_masks_form_t *)params;

  GList *p = m->points;

  if(!p) return 1;

  if(m->type & DT_MASKS_ELLIPSE)
  {
    dt_masks_point_ellipse_t *ellipse = p->data;
    ellipse->flags = DT_MASKS_ELLIPSE_EQUIDISTANT;
  }

  m->version = 4;

  return 0;
}


static int _masks_legacy_params_v4_to_v5(dt_develop_t *dev, void *params)
{
  /*
   * difference affecting gradient
   * up to v4: only linear gradient (relative to input image)
   * after v5: curved gradients
   */

  dt_masks_form_t *m = (dt_masks_form_t *)params;

  GList *p = m->points;

  if(!p) return 1;

  if(m->type & DT_MASKS_GRADIENT)
  {
    dt_masks_point_gradient_t *gradient = p->data;
    gradient->curvature = 0.0f;
  }

  m->version = 5;

  return 0;
}

static int _masks_legacy_params_v5_to_v6(dt_develop_t *dev, void *params)
{
  /*
   * difference affecting gradient
   * up to v5: linear transition
   * after v5: linear or sigmoidal transition
   */

  dt_masks_form_t *m = (dt_masks_form_t *)params;

  GList *p = m->points;

  if(!p) return 1;

  if(m->type & DT_MASKS_GRADIENT)
  {
    dt_masks_point_gradient_t *gradient = p->data;
    gradient->state = DT_MASKS_GRADIENT_STATE_LINEAR;
  }

  m->version = 6;

  return 0;
}

static int _masks_legacy_params_v6_to_v7(dt_develop_t *dev, void *params)
{
  /*
   * difference affecting object
   * up to v6: a point was one prompt, and the form was never written
   * after v7: the first point references the stored mask pixels
   *
   * nothing to convert: the bump only marks the new point for builds that
   * cannot read it
   *
   * difference affecting group
   * v7 appended the refinement, the group name, the group opacity and the
   * preset note to the group point. The loader zero-fills them, which is
   * neutral for all but the group opacity, a gain that would blank the mask
   */

  dt_masks_form_t *m = (dt_masks_form_t *)params;
  if(m->type & DT_MASKS_GROUP)
    for(GList *l = m->points; l; l = g_list_next(l))
      ((dt_masks_point_group_t *)l->data)->group_opacity = 1.0f;

  m->version = 7;

  return 0;
}

size_t dt_masks_point_stride(const dt_masks_type_t type,
                             const int version,
                             const size_t point_size)
{
  // a group point stored before masks v7 stops where the refinement starts
  if((type & DT_MASKS_GROUP) && version < 7)
    return offsetof(dt_masks_point_group_t, refinement);
  return point_size;
}

int dt_masks_legacy_params(dt_develop_t *dev,
                           void *params,
                           const int old_version,
                           const int new_version)
{
  // apply every step from old_version up to new_version, in order
  if(old_version < 1 || old_version > new_version) return 1;

  int res = 0;
  if(!res && old_version < 2 && new_version >= 2)
    res = _masks_legacy_params_v1_to_v2(dev, params);
  if(!res && old_version < 3 && new_version >= 3)
    res = _masks_legacy_params_v2_to_v3(dev, params);
  if(!res && old_version < 4 && new_version >= 4)
    res = _masks_legacy_params_v3_to_v4(dev, params);
  if(!res && old_version < 5 && new_version >= 5)
    res = _masks_legacy_params_v4_to_v5(dev, params);
  if(!res && old_version < 6 && new_version >= 6)
    res = _masks_legacy_params_v5_to_v6(dev, params);
  if(!res && old_version < 7 && new_version >= 7)
    res = _masks_legacy_params_v6_to_v7(dev, params);

  return res;
}

// background tracing creates temporary forms alongside GUI edits
static dt_mask_id_t form_id = 0;

dt_mask_id_t dt_masks_new_marker_id(GList *forms)
{
  dt_mask_id_t id = time(NULL) + g_atomic_int_add(&form_id, 1);
  while(_id_taken(forms, id)) id = time(NULL) + g_atomic_int_add(&form_id, 1);
  return id;
}

dt_masks_point_group_t *dt_masks_marker_new(GList *forms,
                                            const dt_masks_form_t *grp,
                                            const dt_masks_state_t flexi_op)
{
  dt_masks_point_group_t *m = calloc(1, sizeof(dt_masks_point_group_t));
  if(!m) return NULL;
  m->formid = dt_masks_new_marker_id(forms);
  m->parentid = grp ? grp->formid : NO_MASKID;
  m->state = DT_MASKS_STATE_GROUP_MARKER | (flexi_op & DT_MASKS_STATE_FLEXI_OP);
  m->opacity = 1.0f;
  m->group_opacity = 1.0f;
  return m;
}

dt_masks_point_group_t *dt_masks_group_copy_marker(GList *forms,
                                                   dt_masks_form_t *dest,
                                                   const dt_masks_point_group_t *marker)
{
  dt_masks_point_group_t *pt = calloc(1, sizeof(dt_masks_point_group_t));
  if(!pt) return NULL;
  memcpy(pt, marker, sizeof(dt_masks_point_group_t));
  pt->formid = dt_masks_new_marker_id(forms);
  pt->parentid = dest->formid;
  dest->points = g_list_append(dest->points, pt);
  return pt;
}

// the marker id of the run headed by `head` in group `grp`: derived from the
// two, so the same run marked in two history snapshots gets the same id. The
// panel keys a group's selection, number and expanded state on it
static dt_mask_id_t _run_marker_id(GList *forms, const dt_mask_id_t grp, const dt_mask_id_t head)
{
  const gint64 key = ((gint64)grp << 32) | (guint32)head;
  // positive, and above the small ids _check_id hands out on a collision
  dt_mask_id_t id = (dt_mask_id_t)((g_int64_hash(&key) & 0x3fffffffu) | 0x40000000u);
  while(_id_taken(forms, id)) id = (dt_mask_id_t)(((guint32)id + 1u) | 0x40000000u);
  return id;
}

static int _combine_op(const int state)
{
  return dt_masks_eff_group_op(state) & DT_MASKS_STATE_OP_COMBINE;
}

// `grp` and the groups below it that have no markers yet: the classic ones a
// pass converts. Collected before marking, since a group nested twice is
// marked where it is met first and has to dissolve where it is met again too
static void _collect_classic(GList *forms,
                             const dt_masks_form_t *grp,
                             GHashTable *classic,
                             const int depth)
{
  if(!grp || !(grp->type & DT_MASKS_GROUP) || depth > DT_MASKS_NESTING_MAX) return;
  if(!dt_masks_group_marker(grp)) g_hash_table_add(classic, GINT_TO_POINTER(grp->formid));
  for(const GList *l = grp->points; l; l = g_list_next(l))
  {
    const dt_masks_point_group_t *pt = l->data;
    if(dt_masks_point_is_marker(pt)) continue;
    const dt_masks_form_t *child = dt_masks_get_from_id_ext(forms, pt->formid);
    if(child != grp) _collect_classic(forms, child, classic, depth + 1);
  }
}

static gboolean _has_visible_member(GList *forms, const dt_masks_form_t *g);

/* A group form migration synthesizes to hold part of a rewritten nested list.
   Its id is derived from its parent and `seed` rather than allocated, so every
   history snapshot holding the same tree derives the same one (the reason
   _run_marker_id exists), and it is registered in the caller's list so
   whoever persists that list picks it up. */
static dt_masks_form_t *_synth_group(GList **forms,
                                     const dt_mask_id_t parent,
                                     const dt_mask_id_t seed,
                                     const int flexi_op)
{
  dt_masks_form_t *g = dt_masks_create(DT_MASKS_GROUP);
  if(!g) return NULL;
  g->formid = _run_marker_id(*forms, parent, seed);
  *forms = g_list_append(*forms, g);
  dt_masks_point_group_t *mk = dt_masks_marker_new(*forms, g, flexi_op);
  mk->formid = _run_marker_id(*forms, g->formid, seed);
  g->points = g_list_append(NULL, mk);
  return g;
}

/* A plain member record referring to `formid`. A nested group's settings are
   its own group's: a reference carries none, so the panel shows only groups
   and elements (dev-doc/masks_data_model.md) */
static dt_masks_point_group_t *_synth_ref(const dt_mask_id_t formid,
                                          const dt_mask_id_t parent)
{
  dt_masks_point_group_t *pt = calloc(1, sizeof(dt_masks_point_group_t));
  if(!pt) return NULL;
  pt->formid = formid;
  pt->parentid = parent;
  pt->state = DT_MASKS_STATE_USE | DT_MASKS_STATE_SHOW;
  pt->opacity = 1.0f;
  pt->group_opacity = 1.0f;
  return pt;
}

/* Move the settings of `ref`, the member referring to the classic group `grp`
   just converted, onto the group's marker. In classic a group has no settings
   of its own: what shows as its opacity, inversion or refinement is stored on
   its reference. A freshly converted group's marker is plain, and a member's
   refinement, inversion and opacity apply to the nested result in the order a
   group applies its own (group.c _group_get_mask_roi_flexi), so the move is
   exact. Doing it before anything is dissolved into the group is what keeps
   it so: dissolving can give the marker settings of its own */
static void _move_ref_settings(GList *forms, dt_masks_form_t *grp, dt_masks_point_group_t *ref)
{
  dt_masks_point_group_t *mk = dt_masks_group_marker(grp);
  const gboolean inverted = (ref->state & DT_MASKS_STATE_INVERSE) != 0;
  const gboolean refined = ref->refinement.enabled != DT_MASKS_REFINE_OFF;
  if(!mk || (ref->opacity == 1.0f && !inverted && !refined)) return;
  if(ref->state & (DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE)) return;
  // a group with no member that renders is opaque, whatever its settings
  if(!_has_visible_member(forms, grp)) return;
  if((mk->state & (DT_MASKS_STATE_OP_DISABLE | DT_MASKS_STATE_OP_INVERT))
     || mk->group_opacity != 1.0f || mk->refinement.enabled != DT_MASKS_REFINE_OFF)
    return;

  if(refined)
  {
    mk->refinement = ref->refinement;
    mk->refinement.enabled = DT_MASKS_REFINE_GROUP;
    memset(&ref->refinement, 0, sizeof(ref->refinement));
  }
  if(inverted) mk->state |= DT_MASKS_STATE_OP_INVERT;
  mk->group_opacity = ref->opacity;
  ref->opacity = 1.0f;
  ref->state &= ~DT_MASKS_STATE_INVERSE;
}

// the flexi operator that folds members with classic's operator `op`: the
// combiner classic applies member by member (group.c dt_masks_combine_*)
static int _flexi_op_of_classic(const int op)
{
  switch(op)
  {
    case DT_MASKS_STATE_INTERSECTION: return DT_MASKS_STATE_FLEXI_MINIMUM;
    case DT_MASKS_STATE_DIFFERENCE:   return DT_MASKS_STATE_FLEXI_DIFFERENCE;
    case DT_MASKS_STATE_EXCLUSION:    return DT_MASKS_STATE_FLEXI_EXCLUSION;
    case DT_MASKS_STATE_SUM:          return DT_MASKS_STATE_FLEXI_SUM;
    default:                          return 0; // maximum
  }
}

// a member as a flexi element: what classic kept on it for its group, the
// operator above all, is its group's now
static void _plain_element(dt_masks_point_group_t *pt)
{
  pt->state &= ~(DT_MASKS_STATE_OP | DT_MASKS_STATE_FLEXI_OP);
  memset(pt->name, 0, sizeof(pt->name));
  pt->group_opacity = 1.0f;
  if(pt->refinement.enabled == DT_MASKS_REFINE_GROUP)
    memset(&pt->refinement, 0, sizeof(pt->refinement));
}

typedef struct _classic_run_t
{
  int op;         // 0 while only the base has been seen
  GList *members; // the run's member records, in order
} _classic_run_t;

/* Convert the classic list of `grp` into groups that each fold their members
   in order with one operator (dev-doc/masks_data_model.md). Classic
   applies every member's own operator to the accumulator in turn, the first
   member that renders being a copy whatever its operator (group.c
   _group_get_mask_roi). A run of members sharing an operator is one group
   folding with it; where the operator changes, the group so far becomes the
   first member of a new one. The list of `grp` holds the last group, so what
   refers to `grp` still refers to the whole. Every group made here goes into
   `made`, since it is converted like the classic ones */
static void _fold_classic_list(GList **forms, dt_masks_form_t *grp, GHashTable *made)
{
  GArray *runs = g_array_new(FALSE, TRUE, sizeof(_classic_run_t));
  _classic_run_t cur = { 0, NULL };
  gboolean seeded = FALSE;
  for(GList *l = grp->points; l; l = g_list_next(l))
  {
    dt_masks_point_group_t *pt = l->data;
    // a member that renders nothing carries no operator classic applies, and
    // stays where it is
    const gboolean live = !(pt->state & (DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE))
                          && dt_masks_get_from_id_ext(*forms, pt->formid);
    if(live && seeded)
    {
      const int op = _combine_op(pt->state);
      if(cur.op && op != cur.op)
      {
        g_array_append_val(runs, cur);
        cur.op = op;
        cur.members = NULL;
      }
      else if(!cur.op)
        cur.op = op;
    }
    seeded |= live;
    cur.members = g_list_append(cur.members, pt);
  }
  g_array_append_val(runs, cur);
  g_list_free(grp->points);
  grp->points = NULL;

  dt_masks_form_t *prev = NULL;
  for(guint k = 0; k < runs->len; k++)
  {
    _classic_run_t *r = &g_array_index(runs, _classic_run_t, k);
    const dt_mask_id_t head =
      r->members ? ((dt_masks_point_group_t *)r->members->data)->formid : grp->formid;
    const int flexi_op = _flexi_op_of_classic(r->op);
    dt_masks_form_t *into = grp;
    if(k + 1 < runs->len)
    {
      into = _synth_group(forms, grp->formid, head, flexi_op);
      g_hash_table_add(made, GINT_TO_POINTER(into->formid));
    }
    else
    {
      dt_masks_point_group_t *mk = dt_masks_marker_new(*forms, grp, flexi_op);
      mk->formid = _run_marker_id(*forms, grp->formid, head);
      grp->points = g_list_append(NULL, mk);
    }
    // classic broadcast a group-scope refinement onto every member of the run
    // and read it off the run head. It is the new group's own now, so it moves
    // to the group's marker before _plain_element drops it from the members
    const dt_masks_point_group_t *run_head = r->members ? r->members->data : NULL;
    dt_masks_point_group_t *into_mk = into->points ? into->points->data : NULL;
    if(run_head && into_mk && run_head->refinement.enabled == DT_MASKS_REFINE_GROUP)
      into_mk->refinement = run_head->refinement;

    if(prev) into->points = g_list_append(into->points, _synth_ref(prev->formid, into->formid));
    for(GList *m = r->members; m; m = g_list_next(m))
    {
      dt_masks_point_group_t *pt = m->data;
      _plain_element(pt);
      pt->parentid = into->formid;
      into->points = g_list_append(into->points, pt);
    }
    g_list_free(r->members);
    prev = into;
  }
  g_array_free(runs, TRUE);
}

// Convert `grp` and the classic groups nested in it, `ref` being the member
// that refers to `grp`. A nested group is converted before the list holding
// it, since that list's members move into the groups it is converted into,
// and takes its reference's settings as it is. `forms` is threaded by
// reference because the conversion makes group forms of its own, and they
// have to land in the list the caller goes on to persist -- dev->forms for
// the live tree, and each history item's own snapshot list when every stored
// state is normalized (_normalize_history_item in migrate_legacy.c)
static gboolean _convert_classic(GList **forms,
                                 dt_masks_form_t *grp,
                                 dt_masks_point_group_t *ref,
                                 const int depth,
                                 GHashTable *made)
{
  if(!grp || !(grp->type & DT_MASKS_GROUP) || (grp->type & DT_MASKS_CLONE)) return FALSE;
  // a malformed or cyclic tree must not spin here
  if(depth > DT_MASKS_NESTING_MAX) return FALSE;

  gboolean changed = FALSE;
  for(GList *l = grp->points; l; l = g_list_next(l))
  {
    dt_masks_point_group_t *pt = l->data;
    if(dt_masks_point_is_marker(pt)) continue;
    dt_masks_form_t *child = dt_masks_get_from_id_ext(*forms, pt->formid);
    if(child && child != grp && (child->type & DT_MASKS_GROUP))
      changed |= _convert_classic(forms, child, pt, depth + 1, made);
  }

  if(!grp->points)
  {
    grp->points = g_list_append(NULL, dt_masks_marker_new(*forms, grp, 0));
    changed = TRUE;
  }
  else if(!dt_masks_group_marker(grp))
  {
    _fold_classic_list(forms, grp, made);
    g_hash_table_add(made, GINT_TO_POINTER(grp->formid));
    if(ref) _move_ref_settings(*forms, grp, ref);
    changed = TRUE;
  }
  return changed;
}

// can the nested group `child`, referred to by the plain member `ref`, be
// replaced by its own members in a list folding with `flexi_op`? Only where
// that renders the same: the same operator, nothing applied to the child's
// result, and, for difference and exclusion, which fold in order, only as
// the base of the list, since folding in order from there is what the child
// did on its own
static gboolean _splices_into(const dt_masks_point_group_t *ref,
                              const dt_masks_form_t *child,
                              const int flexi_op,
                              const gboolean base)
{
  if(ref->opacity != 1.0f || ref->refinement.enabled != DT_MASKS_REFINE_OFF
     || (ref->state & (DT_MASKS_STATE_INVERSE | DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE)))
    return FALSE;
  const dt_masks_point_group_t *mk = dt_masks_group_marker(child);
  if(!mk || (mk->state & (DT_MASKS_STATE_OP_DISABLE | DT_MASKS_STATE_OP_INVERT))
     || mk->group_opacity != 1.0f || mk->refinement.enabled != DT_MASKS_REFINE_OFF
     || mk->name[0])
    return FALSE;
  if((mk->state & DT_MASKS_STATE_FLEXI_OP) != flexi_op) return FALSE;
  const gboolean ordered =
    flexi_op & (DT_MASKS_STATE_FLEXI_DIFFERENCE | DT_MASKS_STATE_FLEXI_EXCLUSION);
  return !ordered || base;
}

// the plain nested group member `pt` refers to, or NULL: not a clone group,
// which acts as an element
static dt_masks_form_t *_plain_child(GList *forms,
                                     const dt_masks_form_t *grp,
                                     const dt_masks_point_group_t *pt)
{
  if(dt_masks_point_is_marker(pt)) return NULL;
  dt_masks_form_t *child = dt_masks_get_from_id_ext(forms, pt->formid);
  return child && child != grp && (child->type & DT_MASKS_GROUP)
         && !(child->type & DT_MASKS_CLONE)
           ? child
           : NULL;
}

// replace the member `l` of `grp`, a reference to the nested group `child`,
// by the members of `child`: copies of them when `copy`, else the members
// themselves, which leaves `child` its marker alone
static void _splice_members(dt_masks_form_t *grp,
                            GList *l,
                            dt_masks_form_t *child,
                            const gboolean copy)
{
  for(GList *c = child->points; c;)
  {
    GList *next = g_list_next(c);
    dt_masks_point_group_t *cp = c->data;
    if(!dt_masks_point_is_marker(cp))
    {
      if(copy)
      {
        cp = calloc(1, sizeof(dt_masks_point_group_t));
        memcpy(cp, c->data, sizeof(dt_masks_point_group_t));
      }
      else
        child->points = g_list_delete_link(child->points, c);
      cp->parentid = grp->formid;
      grp->points = g_list_insert_before(grp->points, l, cp);
    }
    c = next;
  }
  free(l->data);
  grp->points = g_list_delete_link(grp->points, l);
}

// replace every nested group converted here by its own members wherever
// _splices_into allows, deepest first. A classic group's members are copied
// and its form stays as it was, since another module's mask can still name
// it. A group the conversion made has no other reference, so its members move
// and it leaves `forms`
static gboolean _splice_nested(GList **forms,
                               dt_masks_form_t *grp,
                               GHashTable *made,
                               GHashTable *classic,
                               const int depth)
{
  if(depth > DT_MASKS_NESTING_MAX) return FALSE;
  const dt_masks_point_group_t *mk = dt_masks_group_marker(grp);
  gboolean changed = FALSE;
  gboolean base = TRUE; // nothing before this member renders
  for(GList *l = grp->points; l;)
  {
    GList *next = g_list_next(l);
    dt_masks_point_group_t *pt = l->data;
    if(dt_masks_point_is_marker(pt))
    {
      l = next;
      continue;
    }
    dt_masks_form_t *child = _plain_child(*forms, grp, pt);
    if(child)
    {
      changed |= _splice_nested(forms, child, made, classic, depth + 1);
      if(mk && g_hash_table_contains(made, GINT_TO_POINTER(child->formid))
         && _splices_into(pt, child, mk->state & DT_MASKS_STATE_FLEXI_OP, base))
      {
        base = base && !_has_visible_member(*forms, child);
        const gboolean keep = g_hash_table_contains(classic, GINT_TO_POINTER(child->formid));
        _splice_members(grp, l, child, keep);
        if(!keep)
        {
          // the members are the holder's now: only the marker is freed
          free(child->points->data);
          g_list_free(child->points);
          child->points = NULL;
          *forms = g_list_remove(*forms, child);
          dt_masks_free_form(child);
        }
        changed = TRUE;
        l = next;
        continue;
      }
    }
    if(dt_masks_get_from_id_ext(*forms, pt->formid)
       && !(pt->state & (DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE)))
      base = FALSE;
    l = next;
  }
  return changed;
}

// a copy of the nested group `src` for the group `parent`, its form and marker
// ids its own. They are derived from the ids copied, so every history snapshot
// holding the same tree gets the same ones
static dt_masks_form_t *_copy_group(GList **forms,
                                    const dt_masks_form_t *src,
                                    const dt_mask_id_t parent)
{
  dt_masks_form_t *copy = calloc(1, sizeof(dt_masks_form_t));
  memcpy(copy, src, sizeof(dt_masks_form_t));
  copy->points = NULL;
  copy->formid = _run_marker_id(*forms, parent, src->formid);
  *forms = g_list_append(*forms, copy);
  for(const GList *l = src->points; l; l = g_list_next(l))
  {
    dt_masks_point_group_t *pt = calloc(1, sizeof(dt_masks_point_group_t));
    memcpy(pt, l->data, sizeof(dt_masks_point_group_t));
    pt->parentid = copy->formid;
    if(dt_masks_point_is_marker(pt))
      pt->formid = _run_marker_id(*forms, copy->formid, pt->formid);
    copy->points = g_list_append(copy->points, pt);
  }
  return copy;
}

// how many members of any form in `forms` refer to `fid`
static int _ref_count(GList *forms, const dt_mask_id_t fid)
{
  int n = 0;
  for(const GList *f = forms; f; f = g_list_next(f))
  {
    const dt_masks_form_t *form = f->data;
    if(!(form->type & DT_MASKS_GROUP)) continue;
    for(const GList *l = form->points; l; l = g_list_next(l))
    {
      const dt_masks_point_group_t *pt = l->data;
      if(!dt_masks_point_is_marker(pt) && pt->formid == fid) n++;
    }
  }
  return n;
}

// 1 when a module renders group `fid` as its mask, a use no group reference
// counts: `roots` holds every such id (dt_masks_group_mark_classic_runs)
static int _root_uses(GHashTable *roots, const dt_mask_id_t fid)
{
  return roots && g_hash_table_contains(roots, GINT_TO_POINTER(fid)) ? 1 : 0;
}

// Within one mask a group has one parent: the panel keys a group's rows on its
// id, and editing one place of it would edit the other. Classic can hold the
// same nested group twice, so each reference past the first gets a copy. With
// `classic_elsewhere`, a classic group another form refers to as well, or a
// module renders as its mask, gets a copy too, since converting it moves this
// reference's settings onto it. So does such a group already converted, by
// the mask that renders it being normalized first, when this reference has
// an opacity or inversion that _fold_nested_refs moves onto it. A copy is
// whole: with `in_copy`, `grp` is one, and every group in it is copied too,
// since only shapes link between masks
static gboolean _unshare_nested(GList **forms,
                                dt_masks_form_t *grp,
                                GHashTable *seen,
                                GHashTable *roots,
                                const int depth,
                                const gboolean classic_elsewhere,
                                const gboolean in_copy)
{
  if(!grp || !(grp->type & DT_MASKS_GROUP) || depth > DT_MASKS_NESTING_MAX) return FALSE;
  gboolean changed = FALSE;
  for(GList *l = grp->points; l; l = g_list_next(l))
  {
    dt_masks_point_group_t *pt = l->data;
    if(dt_masks_point_is_marker(pt)) continue;
    dt_masks_form_t *child = dt_masks_get_from_id_ext(*forms, pt->formid);
    if(!child || child == grp || !(child->type & DT_MASKS_GROUP)
       || (child->type & DT_MASKS_CLONE))
      continue;
    const gboolean settings = pt->opacity != 1.0f || (pt->state & DT_MASKS_STATE_INVERSE);
    const gboolean copy =
      in_copy || g_hash_table_contains(seen, GINT_TO_POINTER(child->formid))
      || (classic_elsewhere && (!dt_masks_group_marker(child) || settings)
          && _ref_count(*forms, child->formid) + _root_uses(roots, child->formid) > 1);
    if(copy)
    {
      child = _copy_group(forms, child, grp->formid);
      pt->formid = child->formid;
      changed = TRUE;
    }
    g_hash_table_add(seen, GINT_TO_POINTER(child->formid));
    changed |= _unshare_nested(forms, child, seen, roots, depth + 1, classic_elsewhere, copy);
  }
  return changed;
}

// every group form reachable from `grp`, `grp` included
static void _collect_reachable(GList *forms, const dt_masks_form_t *grp, GHashTable *out,
                               const int depth)
{
  if(depth > DT_MASKS_NESTING_MAX || !g_hash_table_add(out, GINT_TO_POINTER(grp->formid)))
    return;
  for(const GList *l = grp->points; l; l = g_list_next(l))
  {
    const dt_masks_point_group_t *pt = l->data;
    if(dt_masks_point_is_marker(pt)) continue;
    const dt_masks_form_t *child = dt_masks_get_from_id_ext(forms, pt->formid);
    if(child && (child->type & DT_MASKS_GROUP)) _collect_reachable(forms, child, out, depth + 1);
  }
}

// how many members reference `fid`, from any group but one this migration
// emptied: a dissolved classic group stays in `forms` holding its old list,
// though nothing reaches it any more. Another module's mask sharing `fid`
// still counts
static int _live_refs(GList *forms, const dt_mask_id_t fid, GHashTable *classic,
                      GHashTable *reachable)
{
  int n = 0;
  for(const GList *f = forms; f; f = g_list_next(f))
  {
    const dt_masks_form_t *g = f->data;
    if(!(g->type & DT_MASKS_GROUP)) continue;
    const gpointer key = GINT_TO_POINTER(g->formid);
    if(g_hash_table_contains(classic, key) && !g_hash_table_contains(reachable, key)) continue;
    for(const GList *l = g->points; l; l = g_list_next(l))
    {
      const dt_masks_point_group_t *pt = l->data;
      if(!dt_masks_point_is_marker(pt) && pt->formid == fid) n++;
    }
  }
  return n;
}

// does `g` hold a member that renders? With none, the fold returns an opaque
// mask without applying the group's invert or opacity (group.c, nb_members == 0)
static gboolean _has_visible_member(GList *forms, const dt_masks_form_t *g)
{
  for(const GList *l = g->points; l; l = g_list_next(l))
  {
    const dt_masks_point_group_t *pt = l->data;
    if(!dt_masks_point_is_marker(pt)
       && !(pt->state & (DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE))
       && dt_masks_get_from_id_ext(forms, pt->formid))
      return TRUE;
  }
  return FALSE;
}

/* Move a nested group reference's opacity and inversion onto the group's own
 * marker, where the panel shows a group's settings on its header, as it does
 * for a top-level group (dev-doc/masks_data_model.md).
 *
 * Exact because both take the same shape: a member contributes
 * `o * (inverted ? 1 - m : m)` to every flexi combine (group.c
 * _combine_masks_*), and a group's finished sub-mask is inverted, then scaled
 * by group_opacity (group.c _group_get_mask_roi_flexi). Uninverted, the
 * opacities multiply. Inverted, it holds only over a group at full opacity:
 * `o * (1 - g * x)` has no single-marker form, so that reference keeps its
 * settings, as does a refined or hidden one, or one to a group shared with
 * another reference. A classic tree holds none of those once _unshare_nested
 * has run, and the panel writes none, so every reference ends up with nothing
 * to show: the panel draws a nested group by its header only. A group with
 * nothing visible is no exception, since its holder leaves it out whatever
 * the settings, on its reference or on its marker. */
static gboolean _fold_nested_refs(GList *forms,
                                  dt_masks_form_t *grp,
                                  GHashTable *classic,
                                  GHashTable *reachable,
                                  GHashTable *roots,
                                  const int depth)
{
  if(depth > DT_MASKS_NESTING_MAX) return FALSE;
  gboolean changed = FALSE;
  for(GList *l = grp->points; l; l = g_list_next(l))
  {
    dt_masks_point_group_t *pt = l->data;
    if(dt_masks_point_is_marker(pt)) continue;
    dt_masks_form_t *child = dt_masks_get_from_id_ext(forms, pt->formid);
    if(!child || child == grp || !(child->type & DT_MASKS_GROUP)
       || (child->type & DT_MASKS_CLONE))
      continue;
    changed |= _fold_nested_refs(forms, child, classic, reachable, roots, depth + 1);

    const gboolean inverted = (pt->state & DT_MASKS_STATE_INVERSE) != 0;
    if(pt->opacity == 1.0f && !inverted) continue;
    if(pt->state & (DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE)) continue;
    if(pt->refinement.enabled != DT_MASKS_REFINE_OFF) continue;
    dt_masks_point_group_t *mk = dt_masks_group_marker(child);
    if(!mk
       || _live_refs(forms, child->formid, classic, reachable)
            + _root_uses(roots, child->formid) != 1)
      continue;
    if(inverted && mk->group_opacity != 1.0f) continue;

    if(inverted) mk->state ^= DT_MASKS_STATE_OP_INVERT;
    mk->group_opacity *= pt->opacity;
    pt->opacity = 1.0f;
    pt->state &= ~DT_MASKS_STATE_INVERSE;
    changed = TRUE;
  }
  return changed;
}

/* Replace a plain reference to a nested group holding one element by that
   element, where it renders the same. Every flexi combine of a single
   member is that member, so the group contributes
   g * (inverted ? 1 - m : m) of the member's own m = o * (inv ? 1 - x : x):
   - not inverted, that is the element at opacity g * o;
   - inverted, at o == 1, the element with its inversion flipped, at g.
   A group refinement applies after the member's own and has nowhere to go,
   and a bypassed or empty group, or a hidden member, renders as no group at
   all (group.c, nb_members == 0), which an element cannot. A parametric
   channel at its neutral range is not counted either, and a raster element
   whose source is gone drops its inversion, so both stay in their group.
   Returns whether anything changed */
static gboolean _collapse_single_members(GList *forms, dt_masks_form_t *grp, const int depth)
{
  if(depth > DT_MASKS_NESTING_MAX) return FALSE;
  gboolean changed = FALSE;
  for(GList *l = grp->points; l; l = g_list_next(l))
  {
    dt_masks_point_group_t *ref = l->data;
    if(dt_masks_point_is_marker(ref)) continue;
    dt_masks_form_t *child = dt_masks_get_from_id_ext(forms, ref->formid);
    if(!child || child == grp || !(child->type & DT_MASKS_GROUP)
       || (child->type & DT_MASKS_CLONE))
      continue;
    changed |= _collapse_single_members(forms, child, depth + 1);

    if(ref->opacity != 1.0f || ref->refinement.enabled != DT_MASKS_REFINE_OFF
       || (ref->state & (DT_MASKS_STATE_INVERSE | DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE)))
      continue;
    const dt_masks_point_group_t *mk = dt_masks_group_marker(child);
    if(!mk || g_list_length(child->points) != 2) continue;
    if((mk->state & DT_MASKS_STATE_OP_DISABLE) || mk->refinement.enabled != DT_MASKS_REFINE_OFF
       || mk->name[0])
      continue;
    const dt_masks_point_group_t *m = child->points->next->data;
    const dt_masks_form_t *f = dt_masks_get_from_id_ext(forms, m->formid);
    if(!f || (f->type & (DT_MASKS_GROUP | DT_MASKS_PARAMETRIC | DT_MASKS_RASTER))
       || (m->state & (DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE)))
      continue;
    const gboolean g_inv = (mk->state & DT_MASKS_STATE_OP_INVERT) != 0;
    if(g_inv && m->opacity != 1.0f) continue;

    // the element takes the reference's place and parent, and the group
    // stays behind unreferenced, as a dissolved one does
    dt_masks_point_group_t *e = calloc(1, sizeof(dt_masks_point_group_t));
    memcpy(e, m, sizeof(dt_masks_point_group_t));
    e->parentid = grp->formid;
    e->state = (e->state & ~(DT_MASKS_STATE_OP | DT_MASKS_STATE_FLEXI_OP))
               | (ref->state & (DT_MASKS_STATE_OP | DT_MASKS_STATE_FLEXI_OP));
    if(g_inv) e->state ^= DT_MASKS_STATE_INVERSE;
    e->opacity = mk->group_opacity * m->opacity;
    free(ref);
    l->data = e;
    changed = TRUE;
  }
  return changed;
}

/* In a group folding by union, a shape held twice with the same inversion and
 * no refinement contributes only its stronger reference: `max(o1 * x, o2 * x)`
 * is the larger opacity's term, and likewise with `1 - x`. The weaker one goes.
 * The no-op prune before marking only drops exact full-opacity repeats
 * (migrate_legacy.c _prune_noop_duplicate_refs); a repeat whose opacity came
 * from a dissolved faded group only shows up once the groups are merged. */
static gboolean _drop_dominated_refs(GList *forms, dt_masks_form_t *grp)
{
  gboolean changed = FALSE;
  for(GList *l = grp->points; l; l = g_list_next(l))
  {
    const dt_masks_point_group_t *mk = l->data;
    if(!dt_masks_point_is_marker(mk) || (mk->state & DT_MASKS_STATE_FLEXI_OP)) continue;
    for(GList *a = g_list_next(l); a && !dt_masks_point_is_marker(a->data); a = g_list_next(a))
    {
      dt_masks_point_group_t *pa = a->data;
      const dt_masks_form_t *f = dt_masks_get_from_id_ext(forms, pa->formid);
      if(!f || (f->type & (DT_MASKS_GROUP | DT_MASKS_PARAMETRIC | DT_MASKS_RASTER))
         || (pa->state & (DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE))
         || pa->refinement.enabled != DT_MASKS_REFINE_OFF)
        continue;
      for(GList *b = g_list_next(a); b && !dt_masks_point_is_marker(b->data);)
      {
        GList *bnext = g_list_next(b);
        dt_masks_point_group_t *pb = b->data;
        if(pb->formid == pa->formid
           && !(pb->state & (DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE))
           && pb->refinement.enabled == DT_MASKS_REFINE_OFF
           && (pb->state & DT_MASKS_STATE_INVERSE) == (pa->state & DT_MASKS_STATE_INVERSE))
        {
          pa->opacity = MAX(pa->opacity, pb->opacity);
          free(pb);
          grp->points = g_list_delete_link(grp->points, b);
          changed = TRUE;
        }
        b = bnext;
      }
    }
  }
  return changed;
}

// a member that is one plain term of its group's fold, as the absorption
// below compares them
static gboolean _is_plain_term(GList *forms, const dt_masks_point_group_t *pt)
{
  const dt_masks_form_t *f = dt_masks_get_from_id_ext(forms, pt->formid);
  return f && !(f->type & (DT_MASKS_GROUP | DT_MASKS_PARAMETRIC | DT_MASKS_RASTER))
         && !(pt->state & (DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE))
         && pt->refinement.enabled == DT_MASKS_REFINE_OFF;
}

// a group whose finished sub-mask is never below any member's own term:
// maximum, screen (a + b - ab) and sum (min(1, a + b)) all grow with every
// member, and nothing but a group opacity is applied to the result
static gboolean _is_growing_group(const dt_masks_point_group_t *mk)
{
  if(mk->state & (DT_MASKS_STATE_OP_DISABLE | DT_MASKS_STATE_OP_INVERT)) return FALSE;
  if(mk->refinement.enabled != DT_MASKS_REFINE_OFF) return FALSE;
  const int flexi_op = mk->state & DT_MASKS_STATE_FLEXI_OP;
  return flexi_op == 0 || flexi_op == DT_MASKS_STATE_FLEXI_SCREEN || flexi_op == DT_MASKS_STATE_FLEXI_SUM;
}

/* In a group folding by union, a shape adds nothing when a nested group beside
 * it holds it at least as strongly and folds to no less than it:
 * `max(o1 * x, r * g * fold(.., o2 * x, ..))` is the second term whenever
 * r * g * o2 >= o1, r being the reference's opacity and g the group's. In
 * `x u {x, sum y}`, which is `min(1, x + y)`, the lone x goes. */
static gboolean _drop_absorbed_members(GList *forms, dt_masks_form_t *grp)
{
  const dt_masks_point_group_t *mk = dt_masks_group_marker(grp);
  if(!mk || (mk->state & DT_MASKS_STATE_FLEXI_OP)) return FALSE;
  gboolean changed = FALSE;
  for(GList *a = grp->points; a;)
  {
    GList *anext = g_list_next(a);
    dt_masks_point_group_t *pa = a->data;
    gboolean absorbed = FALSE;
    for(GList *m = grp->points;
        m && !absorbed && !dt_masks_point_is_marker(pa) && _is_plain_term(forms, pa);
        m = g_list_next(m))
    {
      const dt_masks_point_group_t *ref = m->data;
      if(dt_masks_point_is_marker(ref) || ref->refinement.enabled != DT_MASKS_REFINE_OFF
         || (ref->state & (DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE | DT_MASKS_STATE_INVERSE)))
        continue;
      const dt_masks_form_t *child = dt_masks_get_from_id_ext(forms, ref->formid);
      if(!child || child == grp || !(child->type & DT_MASKS_GROUP)
         || (child->type & DT_MASKS_CLONE))
        continue;
      const dt_masks_point_group_t *cmk = dt_masks_group_marker(child);
      if(!cmk || !_is_growing_group(cmk)) continue;
      for(const GList *b = g_list_next(child->points); b && !absorbed; b = g_list_next(b))
      {
        const dt_masks_point_group_t *pb = b->data;
        absorbed = pb->formid == pa->formid && _is_plain_term(forms, pb)
                   && (pb->state & DT_MASKS_STATE_INVERSE) == (pa->state & DT_MASKS_STATE_INVERSE)
                   && ref->opacity * cmk->group_opacity * pb->opacity >= pa->opacity;
      }
    }
    if(absorbed)
    {
      free(pa);
      grp->points = g_list_delete_link(grp->points, a);
      changed = TRUE;
    }
    a = anext;
  }
  return changed;
}

// all of the above, on every list of the tree
static gboolean _simplify_unions(GList *forms, dt_masks_form_t *grp, const int depth)
{
  if(depth > DT_MASKS_NESTING_MAX) return FALSE;
  gboolean changed = _drop_dominated_refs(forms, grp);
  changed |= _drop_absorbed_members(forms, grp);
  for(GList *l = grp->points; l; l = g_list_next(l))
  {
    const dt_masks_point_group_t *pt = l->data;
    if(dt_masks_point_is_marker(pt)) continue;
    dt_masks_form_t *child = dt_masks_get_from_id_ext(forms, pt->formid);
    if(child && child != grp && (child->type & DT_MASKS_GROUP)
       && !(child->type & DT_MASKS_CLONE))
      changed |= _simplify_unions(forms, child, depth + 1);
  }
  return changed;
}

// a reference that applies nothing of its own to what it refers to
static gboolean _is_plain_ref(const dt_masks_point_group_t *ref)
{
  return ref->opacity == 1.0f && ref->refinement.enabled == DT_MASKS_REFINE_OFF
         && !(ref->state & (DT_MASKS_STATE_INVERSE | DT_MASKS_STATE_HIDDEN
                            | DT_MASKS_STATE_DISABLE));
}

// a group marker that applies nothing to its group's fold. A name counts: it
// says someone meant the group to be there
static gboolean _is_plain_marker(const dt_masks_point_group_t *mk)
{
  return !(mk->state & (DT_MASKS_STATE_OP_DISABLE | DT_MASKS_STATE_OP_INVERT))
         && mk->group_opacity == 1.0f && mk->refinement.enabled == DT_MASKS_REFINE_OFF
         && !mk->name[0];
}

// is `fid` some module's own mask? Its list is that mask, whoever else holds it
static gboolean _is_module_mask(const dt_mask_id_t fid)
{
  const dt_develop_t *dev = darktable.develop;
  for(const GList *m = dev ? dev->iop : NULL; m; m = g_list_next(m))
  {
    const dt_iop_module_t *mod = m->data;
    if(mod->blend_params
       && (mod->blend_params->mask_id == fid || mod->blend_params->blend_mask_id == fid))
      return TRUE;
  }
  return FALSE;
}

// the id of every group some module renders as its mask, the set
// _fold_nested_refs takes as `roots`
static GHashTable *_module_masks(void)
{
  GHashTable *ids = g_hash_table_new(NULL, NULL);
  const dt_develop_t *dev = darktable.develop;
  for(const GList *m = dev ? dev->iop : NULL; m; m = g_list_next(m))
  {
    const dt_iop_module_t *mod = m->data;
    if(mod->blend_params && dt_is_valid_maskid(mod->blend_params->mask_id))
      g_hash_table_add(ids, GINT_TO_POINTER(mod->blend_params->mask_id));
    if(mod->blend_params && dt_is_valid_maskid(mod->blend_params->blend_mask_id))
      g_hash_table_add(ids, GINT_TO_POINTER(mod->blend_params->blend_mask_id));
  }
  return ids;
}

// can the group `child` give its members away? Only when nothing else refers
// to it, since every other holder would lose them too
static gboolean _is_sole_owner_of(GList *forms, const dt_masks_form_t *child)
{
  GHashTable *none = g_hash_table_new(NULL, NULL);
  const gboolean sole = _live_refs(forms, child->formid, none, none) == 1
                        && !_is_module_mask(child->formid);
  g_hash_table_destroy(none);
  return sole;
}

/* Drop every reference to an empty nested group: it renders as no group at all
   (group.c, nb_members == 0), wherever it sits, difference's base included,
   since the next member that renders becomes the base. A named group stays */
static gboolean _drop_empty_groups(GList *forms, dt_masks_form_t *grp, const int depth)
{
  if(depth > DT_MASKS_NESTING_MAX) return FALSE;
  gboolean changed = FALSE;
  for(GList *l = grp->points; l;)
  {
    GList *next = g_list_next(l);
    dt_masks_point_group_t *pt = l->data;
    dt_masks_form_t *child = _plain_child(forms, grp, pt);
    if(child)
    {
      changed |= _drop_empty_groups(forms, child, depth + 1);
      const dt_masks_point_group_t *mk = dt_masks_group_marker(child);
      if(mk && !child->points->next && !mk->name[0])
      {
        free(pt);
        grp->points = g_list_delete_link(grp->points, l);
        changed = TRUE;
      }
    }
    l = next;
  }
  return changed;
}

/* Replace a plain reference to a nested group by that group's members where
   _splices_into says it renders the same. Unlike the migration's
   _splice_nested, any group qualifies, not just one the migration made, but
   only while this is its one reference: its members move, and the form stays
   behind holding its marker alone, unreferenced, as a deleted group does */
static gboolean _splice_sole_refs(GList *forms, dt_masks_form_t *grp, const int depth)
{
  if(depth > DT_MASKS_NESTING_MAX) return FALSE;
  const dt_masks_point_group_t *mk = dt_masks_group_marker(grp);
  gboolean changed = FALSE;
  gboolean base = TRUE; // nothing before this member renders
  for(GList *l = grp->points; l;)
  {
    GList *next = g_list_next(l);
    dt_masks_point_group_t *pt = l->data;
    if(dt_masks_point_is_marker(pt))
    {
      l = next;
      continue;
    }
    dt_masks_form_t *child = _plain_child(forms, grp, pt);
    if(child)
    {
      changed |= _splice_sole_refs(forms, child, depth + 1);
      if(mk && _splices_into(pt, child, mk->state & DT_MASKS_STATE_FLEXI_OP, base)
         && _is_sole_owner_of(forms, child))
      {
        base = base && !_has_visible_member(forms, child);
        _splice_members(grp, l, child, FALSE);
        changed = TRUE;
        l = next;
        continue;
      }
    }
    if(dt_masks_get_from_id_ext(forms, pt->formid)
       && !(pt->state & (DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE)))
      base = FALSE;
    l = next;
  }
  return changed;
}

/* Replace a plain reference to a plain nested group holding one member by
   that member. A single member folds to itself under every operator, and
   contributes `o * (inverted ? 1 - m : m)` of its own `m` wherever it sits,
   so it renders the same one level up. _collapse_single_members covers a
   group whose settings fold into its member; this one takes a nested group
   member too, since the group applies nothing */
static gboolean _collapse_plain_wrappers(GList *forms, dt_masks_form_t *grp, const int depth)
{
  if(depth > DT_MASKS_NESTING_MAX) return FALSE;
  gboolean changed = FALSE;
  for(GList *l = grp->points; l; l = g_list_next(l))
  {
    dt_masks_point_group_t *ref = l->data;
    dt_masks_form_t *child = _plain_child(forms, grp, ref);
    if(!child) continue;
    changed |= _collapse_plain_wrappers(forms, child, depth + 1);

    const dt_masks_point_group_t *mk = dt_masks_group_marker(child);
    if(!_is_plain_ref(ref) || !mk || !_is_plain_marker(mk) || g_list_length(child->points) != 2)
      continue;
    const dt_masks_point_group_t *m = child->points->next->data;
    // a parametric channel at its neutral range counts as no member, so its
    // group renders as none, while the channel on its own still folds in; a
    // raster element stays for the reason _collapse_single_members gives
    const dt_masks_form_t *f = dt_masks_get_from_id_ext(forms, m->formid);
    if(!f || (f->type & (DT_MASKS_PARAMETRIC | DT_MASKS_RASTER))) continue;

    // the member is copied: another reference to the group keeps it
    dt_masks_point_group_t *e = calloc(1, sizeof(dt_masks_point_group_t));
    memcpy(e, m, sizeof(dt_masks_point_group_t));
    e->parentid = grp->formid;
    free(ref);
    l->data = e;
    changed = TRUE;
  }
  return changed;
}

gboolean dt_masks_group_simplify(GList *forms, dt_masks_form_t *grp)
{
  if(!grp || !(grp->type & DT_MASKS_GROUP)) return FALSE;
  GHashTable *none = g_hash_table_new(NULL, NULL);
  GHashTable *roots = _module_masks();
  gboolean changed = FALSE;
  // each pass can open the way for another: a dropped empty group leaves a
  // one-member wrapper, a collapsed wrapper a group that splices
  for(int pass = 0; pass <= DT_MASKS_NESTING_MAX; pass++)
  {
    gboolean again = _drop_empty_groups(forms, grp, 0);
    again |= _fold_nested_refs(forms, grp, none, none, roots, 0);
    again |= _splice_sole_refs(forms, grp, 0);
    again |= _collapse_single_members(forms, grp, 0);
    again |= _collapse_plain_wrappers(forms, grp, 0);
    again |= _simplify_unions(forms, grp, 0);
    changed |= again;
    if(!again) break;
  }
  g_hash_table_destroy(roots);
  g_hash_table_destroy(none);
  return changed;
}

gboolean dt_masks_group_mark_classic_runs(GList **forms,
                                          dt_masks_form_t *grp,
                                          GHashTable *roots)
{
  // a classic group gets one reference before it is converted, since its
  // reference's settings move onto it
  GHashTable *seen = g_hash_table_new(NULL, NULL);
  gboolean changed = _unshare_nested(forms, grp, seen, roots, 0, TRUE, FALSE);
  g_hash_table_destroy(seen);

  GHashTable *classic = g_hash_table_new(NULL, NULL);
  _collect_classic(*forms, grp, classic, 0);
  GHashTable *made = g_hash_table_new(NULL, NULL);
  changed |= _convert_classic(forms, grp, NULL, 0, made);

  seen = g_hash_table_new(NULL, NULL);
  changed |= _unshare_nested(forms, grp, seen, roots, 0, FALSE, FALSE);
  g_hash_table_destroy(seen);

  // only a tree converted here: a flexi-authored one keeps what its author set
  if(changed)
  {
    _splice_nested(forms, grp, made, classic, 0);
    GHashTable *reachable = g_hash_table_new(NULL, NULL);
    _collect_reachable(*forms, grp, reachable, 0);
    _fold_nested_refs(*forms, grp, classic, reachable, roots, 0);
    g_hash_table_destroy(reachable);
    _collapse_single_members(*forms, grp, 0);
    _simplify_unions(*forms, grp, 0);
  }
  g_hash_table_destroy(made);
  g_hash_table_destroy(classic);
  return changed;
}

// the node of point `want`, or with no `want` of the first point with form id
// `id`
static GList *_find_node(GList *forms,
                         dt_masks_form_t *grp,
                         const dt_mask_id_t id,
                         const dt_masks_point_group_t *want,
                         dt_masks_form_t **owner,
                         const int depth)
{
  if(!grp || !(grp->type & DT_MASKS_GROUP) || depth > DT_MASKS_NESTING_MAX) return NULL;
  // the list itself first: most lookups are for a point of the top group, and
  // resolving every member's form on the way would make those slow
  for(GList *l = grp->points; l; l = g_list_next(l))
    if(want ? l->data == want : ((dt_masks_point_group_t *)l->data)->formid == id)
    {
      if(owner) *owner = grp;
      return l;
    }
  for(GList *l = grp->points; l; l = g_list_next(l))
  {
    dt_masks_point_group_t *pt = l->data;
    if(dt_masks_point_is_marker(pt)) continue;
    dt_masks_form_t *child = dt_masks_get_from_id_ext(forms, pt->formid);
    if(child == grp) continue;
    GList *found = _find_node(forms, child, id, want, owner, depth + 1);
    if(found) return found;
  }
  return NULL;
}

GList *dt_masks_group_find_node(GList *forms,
                                dt_masks_form_t *root,
                                const dt_mask_id_t id,
                                dt_masks_form_t **owner)
{
  return _find_node(forms, root, id, NULL, owner, 0);
}

GList *dt_masks_group_find_point(GList *forms,
                                 dt_masks_form_t *root,
                                 const dt_masks_point_group_t *pt,
                                 dt_masks_form_t **owner)
{
  return pt ? _find_node(forms, root, NO_MASKID, pt, owner, 0) : NULL;
}

static gboolean _walk(GList *forms,
                      const dt_masks_form_t *grp,
                      const dt_masks_group_visit_t visit,
                      void *data,
                      const int depth)
{
  if(!grp || !(grp->type & DT_MASKS_GROUP) || depth > DT_MASKS_NESTING_MAX) return FALSE;
  for(const GList *l = grp->points; l; l = g_list_next(l))
  {
    const dt_masks_point_group_t *pt = l->data;
    const dt_masks_form_t *f =
      dt_masks_point_is_marker(pt) ? NULL : dt_masks_get_from_id_ext(forms, pt->formid);
    if(visit(pt, f, grp, data)) return TRUE;
    if(f && f != grp && _walk(forms, f, visit, data, depth + 1)) return TRUE;
  }
  return FALSE;
}

gboolean dt_masks_group_walk(GList *forms,
                             const dt_masks_form_t *grp,
                             const dt_masks_group_visit_t visit,
                             void *data)
{
  return _walk(forms, grp, visit, data, 0);
}

static const dt_masks_point_raster_t *_find_raster_of(GList *forms,
                                                      const dt_masks_form_t *grp,
                                                      const dt_iop_module_t *source,
                                                      const dt_mask_id_t id,
                                                      const gboolean any_id,
                                                      const int depth)
{
  if(!grp || !(grp->type & DT_MASKS_GROUP) || depth > DT_MASKS_NESTING_MAX) return NULL;
  for(const GList *l = grp->points; l; l = g_list_next(l))
  {
    const dt_masks_point_group_t *pt = l->data;
    if(!pt || dt_masks_point_is_marker(pt)) continue;
    const dt_masks_form_t *f = dt_masks_get_from_id_ext(forms, pt->formid);
    if(!f || f == grp) continue;
    if(f->type & DT_MASKS_GROUP)
    {
      const dt_masks_point_raster_t *rp =
        _find_raster_of(forms, f, source, id, any_id, depth + 1);
      if(rp) return rp;
    }
    else if((f->type & DT_MASKS_RASTER) && f->points)
    {
      const dt_masks_point_raster_t *rp = f->points->data;
      if((any_id || rp->id == id) && dt_iop_module_is(source, rp->source)
         && source->multi_priority == rp->instance)
        return rp;
    }
  }
  return NULL;
}

const dt_masks_point_raster_t *dt_masks_group_find_raster_of(GList *forms,
                                                             const dt_masks_form_t *grp,
                                                             const dt_iop_module_t *source,
                                                             const dt_mask_id_t id,
                                                             const gboolean any_id)
{
  return _find_raster_of(forms, grp, source, id, any_id, 0);
}

dt_masks_form_t *dt_masks_create(const dt_masks_type_t type)
{
  dt_masks_form_t *form = calloc(1, sizeof(dt_masks_form_t));
  if(!form) return NULL;

  form->type = type;
  form->version = dt_masks_version();
  form->formid = time(NULL) + g_atomic_int_add(&form_id, 1);

  if(type & DT_MASKS_CIRCLE)
    form->functions = &dt_masks_functions_circle;
  else if(type & DT_MASKS_ELLIPSE)
    form->functions = &dt_masks_functions_ellipse;
  else if(type & DT_MASKS_BRUSH)
    form->functions = &dt_masks_functions_brush;
  else if(type & DT_MASKS_PATH)
    form->functions = &dt_masks_functions_path;
  else if(type & DT_MASKS_GRADIENT)
    form->functions = &dt_masks_functions_gradient;
  else if(type & DT_MASKS_GROUP)
    form->functions = &dt_masks_functions_group;
  else if(type & DT_MASKS_PARAMETRIC)
    form->functions = &dt_masks_functions_parametric;
  else if(type & DT_MASKS_RASTER)
    form->functions = &dt_masks_functions_raster;
  else if(type & DT_MASKS_OBJECT)
    form->functions = &dt_masks_functions_object;

  if(form->functions && form->functions->sanitize_config)
    form->functions->sanitize_config(type);

  return form;
}

dt_masks_form_t *dt_masks_create_ext(const dt_masks_type_t type)
{
  dt_masks_form_t *form = dt_masks_create(type);

  // all forms created here are registered in
  // darktable.develop->allforms for later cleanup
  if(form)
    darktable.develop->allforms = g_list_append(darktable.develop->allforms, form);

  return form;
}

void dt_masks_replace_current_forms(dt_develop_t *dev, GList *forms)
{
  GList *forms_tmp = dt_masks_dup_forms_deep(forms, NULL);

  while(dev->forms)
  {
    darktable.develop->allforms =
      g_list_append(darktable.develop->allforms, dev->forms->data);
    dev->forms = g_list_delete_link(dev->forms, dev->forms);
  }

  dev->forms = forms_tmp;
}

dt_masks_form_t *dt_masks_get_from_id_ext(GList *forms, const dt_mask_id_t id)
{
  for(; forms; forms = g_list_next(forms))
  {
    dt_masks_form_t *form = forms->data;
    if(form->formid == id) return form;
  }
  return NULL;
}

dt_masks_form_t *dt_masks_get_from_id(const dt_develop_t *dev, const dt_mask_id_t id)
{
  return dt_masks_get_from_id_ext(dev->forms, id);
}

gboolean dt_masks_module_mask_in_forms(dt_iop_module_t *module, GList *forms)
{
  return module
    && (module->flags() & IOP_FLAGS_SUPPORTS_BLENDING)
    && module->blend_params
    && ((dt_is_valid_maskid(module->blend_params->mask_id)
         && dt_masks_get_from_id_ext(forms, module->blend_params->mask_id) != NULL)
        || (dt_is_valid_maskid(module->blend_params->blend_mask_id)
            && dt_masks_get_from_id_ext(forms, module->blend_params->blend_mask_id) != NULL));
}

static inline gboolean _sane_val(const float val)
{
  return !dt_isnan(val) && val >= 0.0f;
}

// the point structs before the mask versions that grew them, so an older
// history is read at its stored size. only ellipse, gradient and group points
// ever changed size: see _masks_legacy_params_v3_to_v4, the two after it and
// _masks_legacy_params_v6_to_v7
typedef struct _masks_point_ellipse_v3_t
{
  float center[2];
  float radius[2];
  float rotation;
  float border;
} _masks_point_ellipse_v3_t;

typedef struct _masks_point_gradient_v4_t
{
  float anchor[2];
  float rotation;
  float compression;
  float steepness;
} _masks_point_gradient_v4_t;

typedef struct _masks_point_gradient_v5_t
{
  float anchor[2];
  float rotation;
  float compression;
  float steepness;
  float curvature;
} _masks_point_gradient_v5_t;

// a point's size in this form's blob: the current struct size for every
// type and version but the older ellipse and gradient layouts above and the
// group point before masks v7 (dt_masks_point_stride). by the
// functions, which size the allocation, not by the type bits: a crafted type
// can carry two shapes' bits, and a legacy size from the other shape would
// overflow the point
static size_t _point_size_at_version(const dt_masks_form_t *form)
{
  const size_t current = form->functions->point_struct_size;

  if(form->functions == &dt_masks_functions_ellipse)
    return form->version < 4 ? sizeof(_masks_point_ellipse_v3_t) : current;

  if(form->functions == &dt_masks_functions_gradient)
  {
    if(form->version < 5) return sizeof(_masks_point_gradient_v4_t);
    if(form->version == 5) return sizeof(_masks_point_gradient_v5_t);
  }

  if(form->functions == &dt_masks_functions_group)
    return dt_masks_point_stride(DT_MASKS_GROUP, form->version, current);

  return current;
}

dt_masks_form_t *dt_masks_form_from_stored(dt_develop_t *dev,
                                           const dt_imgid_t imgid,
                                           const dt_mask_id_t formid,
                                           const dt_masks_type_t type,
                                           const char *name,
                                           const int version,
                                           const void *points,
                                           const size_t points_bytes,
                                           const int nb_points,
                                           const void *source,
                                           const size_t source_bytes)
{
  dt_masks_form_t *form = dt_masks_create(type);
  if(!form) return NULL;
  form->formid = formid;
  g_strlcpy(form->name, name ? name : "", sizeof(form->name));
  form->version = version;
  form->points = NULL;
  if(source && source_bytes == sizeof(float) * 2)
  {
    memcpy(form->source, source, sizeof(float) * 2);
    form->source[2] = 0.0f;
  }
  else if(source && source_bytes == sizeof(float) * 3)
  {
    memcpy(form->source, source, sizeof(float) * 3);
  }
  else if(source && source_bytes == sizeof(float) * 4)
  {
    // migration: old format stored an unused scale field as source[3]; drop it
    memcpy(form->source, source, sizeof(float) * 3);
  }
  else
  {
    memset(form->source, 0, sizeof(float) * 3);
  }

  // and now we "read" the blob
  if(form->functions)
  {
    const char *const ptbuf = points;
    const size_t point_size = form->functions->point_struct_size;
    const size_t stored_size = _point_size_at_version(form);
    const size_t blob_size = ptbuf ? points_bytes : 0;
    // anything but nb_points points at the stored size is corrupt or an
    // unknown layout, and copying out of it would read past its end. a
    // group leaves the dropped form out like any it cannot find
    if(nb_points < 0 || blob_size != (size_t)nb_points * stored_size)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[_dev_read_masks_history] mask %s(%i) of image %i has %zu bytes"
               " of points, expected %d of %zu at mask version %d, dropped",
               form->name, formid, imgid, blob_size, nb_points, stored_size,
               form->version);
      dt_masks_free_form(form);
      return NULL;
    }
    for(int i = 0; i < nb_points; i++)
    {
      // zeroed: a point stored at an older version is shorter than ours,
      // and dt_masks_legacy_params below defaults the fields added since
      char *point = calloc(1, point_size);
      memcpy(point, ptbuf + i*stored_size, stored_size);
      form->points = g_list_append(form->points, point);
    }

    // the entry and producer of a pixel form's ref are read as strings,
    // but a blob from the database or an xmp need not terminate them:
    // force it here, the one place they enter the tree. by the functions,
    // which sized the points, not by the type bits: a crafted type can
    // carry a pixel form's bit along with another's
    if(form->functions == &dt_masks_functions_object && form->points)
    {
      dt_dtdata_ref_t *ref = form->points->data;
      ref->entry[sizeof(ref->entry) - 1] = '\0';
      ref->producer[sizeof(ref->producer) - 1] = '\0';
    }
  }

  /** For some reason we might find crazy radius or borders here so we check
      and report via log and a control message.
      We must never have a negative or NAN border/radius.
      In case of such errors we set bad values to something that can be handled
      in the module's mask interface
  */
  // a form with no points has nothing to check, and no point to read
  const gboolean has_points = form->points != NULL;
  if(has_points && (form->type & DT_MASKS_CIRCLE))
  {
    dt_masks_point_circle_t *ref = form->points->data;
    const gboolean safe_radius = _sane_val(ref->radius);
    const gboolean safe_border = _sane_val(ref->border);
    if(!safe_radius || !safe_border)
    {
      dt_print(DT_DEBUG_ALWAYS,
           "Image ID=%d has insane circle mask: radius=%.3f border=%.3f",
           imgid, ref->radius, ref->border);
      dt_control_log(_("Image ID=%d has insane circle mask: radius=%.3f border=%.3f"),
        imgid, ref->radius, ref->border);
      if(!safe_radius)  ref->radius = 0.01f;
      if(!safe_border)  ref->border = 0.01f * ref->radius;
    }
  }
  else if(has_points && (form->type & DT_MASKS_ELLIPSE))
  {
    dt_masks_point_ellipse_t *ref = form->points->data;
    const gboolean safe_radius0 = _sane_val(ref->radius[0]);
    const gboolean safe_radius1 = _sane_val(ref->radius[1]);
    const gboolean safe_border = _sane_val(ref->border);
    if(!safe_radius0 || !safe_radius1 || !safe_border)
    {
      dt_print(DT_DEBUG_ALWAYS,
           "Image ID=%d has insane ellipse mask: radii=%.3f/%.3f, border=%.3f",
           imgid, ref->radius[0], ref->radius[1], ref->border);
      dt_control_log(_("Image ID=%d has insane ellipse mask: radii=%.3f/%.3f, border=%.3f"),
        imgid, ref->radius[0], ref->radius[1], ref->border);
      if(!safe_radius0) ref->radius[0] = 0.01f;
      if(!safe_radius1) ref->radius[1] = 0.01f;
      if(!safe_border)  ref->border = 0.01f * ref->radius[0];
    }
  }
  else if(has_points && (form->type & DT_MASKS_PATH))
  {
    dt_masks_point_path_t *ref = form->points->data;
    const gboolean safe_border0 = _sane_val(ref->border[0]);
    const gboolean safe_border1 = _sane_val(ref->border[1]);
    if(!safe_border0 || !safe_border1)
    {
      dt_print(DT_DEBUG_ALWAYS,
        "Image ID=%d has insane path mask: borders=%.3f/%.3f",
        imgid, ref->border[0], ref->border[1]);
      dt_control_log(_("Image ID=%d has insane path mask: borders=%.3f/%.3f"),
        imgid, ref->border[0], ref->border[1]);
      if(!safe_border0)  ref->border[0] = 0.01f;
      if(!safe_border1)  ref->border[1] = 0.01f;
    }
  }
  else if(has_points && (form->type & DT_MASKS_BRUSH))
  {
    dt_masks_point_brush_t *ref = form->points->data;
    const gboolean safe_border0 = _sane_val(ref->border[0]);
    const gboolean safe_border1 = _sane_val(ref->border[1]);
    if(!safe_border0 || !safe_border1)
    {
      dt_print(DT_DEBUG_ALWAYS,
        "Image ID=%d has insane brush mask: borders=%.3f/%.3f",
        formid, ref->border[0], ref->border[1]);
      dt_control_log(_("Image ID=%d has insane brush mask: borders=%.3f/%.3f"),
        imgid, ref->border[0], ref->border[1]);
      if(!safe_border0)  ref->border[0] = 0.1f;
      if(!safe_border1)  ref->border[1] = 0.1f;
    }
  }
  // by the functions, which sized the point: with a shape's bit beside its
  // own, a crafted type would have the parametric point read from a smaller one
  else if(form->functions == &dt_masks_functions_parametric)
  {
    if(dt_masks_parametric_sanitize(form))
      dt_print(DT_DEBUG_ALWAYS,
               "Image ID=%d has a parametric mask with an invalid channel, reset",
               imgid);
  }

  if(form->version != dt_masks_version())
  {
    // the steps before masks v3 read the image's orientation and size
    if((form->version < 3 && !dev)
       || dt_masks_legacy_params(dev, form, form->version, dt_masks_version()))
    {
      const char *fname = "";
      if(dev)
      {
        fname = dev->image_storage.filename + strlen(dev->image_storage.filename);
        while(fname > dev->image_storage.filename && *fname != '/') fname--;
        if(fname > dev->image_storage.filename) fname++;
      }

      dt_print(DT_DEBUG_ALWAYS,
               "[_dev_read_masks_history] %s (imgid `%i'):"
               " mask version mismatch: history is %d, darktable is %d",
               fname, imgid, form->version, dt_masks_version());
      dt_control_log(_("%s: mask version mismatch: %d != %d"),
                     fname, dt_masks_version(), form->version);

      dt_masks_free_form(form);
      return NULL;
    }
  }

  return form;
}

GList *dt_masks_read_masks_history(dt_develop_t *dev, const dt_imgid_t imgid)
{
  dt_dev_history_item_t *hist_item = NULL;
  const dt_dev_history_item_t *hist_item_last = NULL;
  int num_prev = -1;

  sqlite3_stmt *stmt;
  // clang-format off
  if(dev->snapshot_id == -1)
  {
    DT_DEBUG_SQLITE3_PREPARE_V2(
      dt_database_get(darktable.db),
      "SELECT imgid, formid, form, name, version, points, points_count, source, num"
      " FROM main.masks_history"
      " WHERE imgid = ?1"
      "   AND num < ?2"
      " ORDER BY num",
      -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, dev->history_end);
  }
  else
  {
    DT_DEBUG_SQLITE3_PREPARE_V2(
      dt_database_get(darktable.db),
      "SELECT imgid, formid, form, name, version, points, points_count, source, num"
      " FROM memory.snapshot_masks_history"
      " WHERE id = ?1"
      "   AND num < ?2"
      " ORDER BY num",
      -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, dev->snapshot_id);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, dev->history_end);
  }
  // clang-format on

  while(sqlite3_step(stmt) == SQLITE_ROW)
  {
    // db record: 0-img, 1-formid, 2-form_type, 3-name, 4-version,
    // 5-points, 6-points_count, 7-source, 8-num

    const dt_mask_id_t formid = sqlite3_column_int(stmt, 1);
    const int num = sqlite3_column_int(stmt, 8);
    const dt_masks_type_t type = sqlite3_column_int(stmt, 2);
    const char *name = (const char *)sqlite3_column_text(stmt, 3);
    const int version = sqlite3_column_int(stmt, 4);
    const void *points = sqlite3_column_blob(stmt, 5);
    const int points_bytes = sqlite3_column_bytes(stmt, 5);
    const int nb_points = sqlite3_column_int(stmt, 6);
    const void *source = sqlite3_column_blob(stmt, 7);
    const int source_bytes = sqlite3_column_bytes(stmt, 7);
    dt_masks_form_t *form = dt_masks_form_from_stored
      (dev, imgid, formid, type, name, version,
       points, points_bytes, nb_points, source, source_bytes);
    if(!form) continue;

    // if this is a new history entry let's find it
    if(num_prev != num)
    {
      hist_item = NULL;
      for(GList *history = dev->history; history; history = g_list_next(history))
      {
        dt_dev_history_item_t *hitem = history->data;
        if(hitem->num == num)
        {
          hist_item = hitem;
          break;
        }
      }
      num_prev = num;
    }
    // add the form to the history entry
    if(hist_item)
    {
      hist_item->forms = g_list_append(hist_item->forms, form);
    }
    else
      dt_print(DT_DEBUG_ALWAYS,
               "[_dev_read_masks_history] can't find history entry %i"
               " while adding mask %s(%i)",
               num, form->name, formid);

    if(num < dev->history_end) hist_item_last = hist_item;
  }
  sqlite3_finalize(stmt);

  return hist_item_last ? hist_item_last->forms : NULL;
}

static void _restore_path_resize_forms(GList *forms, GList *saved)
{
  if(!saved) return;
  for(GList *l = forms; l; l = g_list_next(l))
  {
    dt_masks_form_t *form = l->data;
    if(form->type & DT_MASKS_PATH)
      dt_masks_path_resize_restore(form, dt_masks_get_from_id_ext(saved, form->formid));
  }
}

void dt_masks_restore_path_resize_after_undo(dt_develop_t *dev,
                                             const GList *saved_history,
                                             const int first_num)
{
  int num = first_num;
  for(const GList *l = dev->history; l; l = g_list_next(l))
  {
    const dt_dev_history_item_t *item = l->data;
    // the undo write numbers rows by list position, ignoring the old item num
    while(saved_history && num < item->num)
    {
      saved_history = g_list_next(saved_history);
      num++;
    }
    if(item->forms && item->num < dev->history_end)
    {
      const dt_dev_history_item_t *saved = saved_history && num == item->num
        ? saved_history->data : NULL;
      if(saved) _restore_path_resize_forms(item->forms, saved->forms);
    }
  }
}

void dt_masks_restore_path_resize_after_reload(dt_develop_t *dev,
                                              const GList *saved_history,
                                              const int saved_history_end,
                                              const GList *active_forms)
{
  // compression and other reloads may renumber rows, so index earlier
  // versions by form id and let the path code verify their exact outlines
  GHashTable *versions = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
                                               (GDestroyNotify)g_ptr_array_unref);
  GList *saved_active = NULL;
  int num = 0;
  for(const GList *l = saved_history; l && num < saved_history_end; l = g_list_next(l), num++)
  {
    const dt_dev_history_item_t *item = l->data;
    if(!item->forms) continue;
    saved_active = item->forms;
    for(const GList *f = item->forms; f; f = g_list_next(f))
    {
      const dt_masks_form_t *form = f->data;
      if(form->functions != &dt_masks_functions_path) continue;
      gpointer key = GINT_TO_POINTER(form->formid);
      GPtrArray *matches = g_hash_table_lookup(versions, key);
      if(!matches)
      {
        matches = g_ptr_array_new();
        g_hash_table_insert(versions, key, matches);
      }
      g_ptr_array_add(matches, f->data);
    }
  }

  for(const GList *l = dev->history; l; l = g_list_next(l))
  {
    const dt_dev_history_item_t *item = l->data;
    if(item->num >= dev->history_end) break;
    for(GList *f = item->forms; f; f = g_list_next(f))
    {
      dt_masks_form_t *form = f->data;
      if(form->functions != &dt_masks_functions_path) continue;
      const dt_masks_form_t *prior = item->forms == active_forms
        ? dt_masks_get_from_id_ext(saved_active, form->formid) : NULL;
      dt_masks_path_resize_restore_unchanged(form, prior,
        g_hash_table_lookup(versions, GINT_TO_POINTER(form->formid)));
    }
  }
  g_hash_table_destroy(versions);
}

void dt_masks_write_masks_history_item(const dt_imgid_t imgid,
                                       const int num,
                                       const dt_masks_form_t *form)
{
  sqlite3_stmt *stmt;

  // write the form into the database
  // clang-format off
  DT_DEBUG_SQLITE3_PREPARE_V2
    (dt_database_get(darktable.db),
     "INSERT INTO main.masks_history (imgid, num, formid, form, name,"
     "                                version, points, points_count,source)"
     " VALUES (?1, ?9, ?2, ?3, ?4, ?5, ?6, ?7, ?8)",
     -1, &stmt, NULL);
  // clang-format on
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 9, num);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, form->formid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 3, form->type);
  DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 4, form->name, -1, SQLITE_TRANSIENT);
  DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 8, form->source, 3 * sizeof(float), SQLITE_TRANSIENT);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 5, form->version);
  if(form->functions)
  {
    const size_t point_size = form->functions->point_struct_size;
    const guint nb = g_list_length(form->points);
    char *const restrict ptbuf = malloc(nb * point_size);
    int pos = 0;
    for(GList *points = form->points; points; points = g_list_next(points))
    {
      memcpy(ptbuf + pos, points->data, point_size);
      pos += point_size;
    }
    DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 6, ptbuf, nb * point_size, SQLITE_TRANSIENT);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 7, nb);
    sqlite3_step(stmt);
    free(ptbuf);
  }
  sqlite3_finalize(stmt);
}

void dt_masks_free_form(dt_masks_form_t *form)
{
  if(!form) return;
  g_list_free_full(form->points, free);
  form->points = NULL;
  dt_masks_path_resize_snapshot_unref(form->path_resize);
  free(form);
}

gboolean dt_masks_events_mouse_leave(dt_iop_module_t *module)
{
  dt_develop_t *dev = darktable.develop;
  if(dev->form_gui)
  {
    dt_masks_form_gui_t *gui = dev->form_gui;

    // an armed shape is hidden off the canvas (dt_masks_events_post_expose)
    if(gui->creation) dt_control_queue_redraw_center();

    // off the canvas nothing is hovered: the panel shows its selection again
    // (dt_iop_gui_blend_masks_hover_form), rather than the last shape the cursor
    // crossed on its way there
    if(dt_is_valid_maskid(gui->canvas_hover_formid))
    {
      gui->canvas_hover_formid = INVALID_MASKID;
      dt_iop_gui_blend_masks_hover_form(module, INVALID_MASKID);
    }

    dt_control_hinter_message("");
  }
  return FALSE;
}

gboolean dt_masks_events_mouse_enter(dt_iop_module_t *module)
{
  return FALSE;
}

// the parts of the gui state that hovering can change and that the
// shapes' post_expose() draw
static gboolean _gui_hover_state_equal(const dt_masks_form_gui_t *a,
                                       const dt_masks_form_gui_t *b)
{
  return a->form_selected == b->form_selected
    && a->border_selected == b->border_selected
    && a->source_selected == b->source_selected
    && a->pivot_selected == b->pivot_selected
    && a->select_only_border == b->select_only_border
    && a->point_selected == b->point_selected
    && a->point_edited == b->point_edited
    && a->feather_selected == b->feather_selected
    && a->bezier_ctrl == b->bezier_ctrl
    && a->seg_selected == b->seg_selected
    && a->point_border_selected == b->point_border_selected
    && a->group_edited == b->group_edited
    && a->group_selected == b->group_selected;
}

// The shapes' event callbacks run with history_mutex held. A view clamp they ask for
// through dt_masks_set_edit_mode() takes global_mutex, so it waits for the unlock
static int _events_locked = 0;
static gboolean _events_zoom_move = FALSE;

static void _events_lock(dt_develop_t *dev)
  ACQUIRE(&dev->history_mutex)
{
  dt_pthread_mutex_lock(&dev->history_mutex);
  _events_locked++;
}

static void _events_unlock(dt_develop_t *dev)
  RELEASE(&dev->history_mutex)
{
  _events_locked--;
  dt_pthread_mutex_unlock(&dev->history_mutex);
  if(!_events_locked && _events_zoom_move)
  {
    _events_zoom_move = FALSE;
    dt_dev_zoom_move(&dev->full, DT_ZOOM_MOVE, 0.0f, 0, 0.0f, 0.0f, TRUE);
  }
}

// return true in case of something has been exposed
gboolean dt_masks_events_mouse_moved(dt_iop_module_t *module,
                                     const float pzx,
                                     const float pzy,
                                     const double pressure,
                                     const int which,
                                     const float zoom_scale)
{
/*  For UI responsivness we want to avoid further processing if possible,
    so we do some tests and possibly return immediately.
    *module is either the module having focus or the mask manager (module == NULL)

    We can skip further processing if we have
    1. a module and it's not enabled
    2. the mask manager and it is not expanded
*/
  const gboolean skipped = (module && !module->enabled);

  dt_print(DT_DEBUG_MASKS | DT_DEBUG_VERBOSE,
    "[dt_masks_events_mouse_moved] %s %s",
    module ? module->so->op : "mask manager",
    skipped ? "skipped" : "");

  if(skipped) return FALSE;

  dt_masks_form_gui_t *gui = darktable.develop->form_gui;
  dt_masks_form_t *form = darktable.develop->form_visible;

  if(gui)
  {
    // This assume that if this event is generated the mouse is over
    // the center window
    float wd, ht;
    dt_masks_get_image_size(&wd, &ht, NULL, NULL);
    gui->posx = pzx * wd;
    gui->posy = pzy * ht;
  }

  // form->points can be mutated below (dragging a node); pixelpipe worker
  // threads deep-copy dev->forms concurrently in dt_dev_pixelpipe_process, so
  // this must be serialized against that read (see history_mutex there).
  _events_lock(darktable.develop);

  // initialized although only read when gui is set: gcc 12 cannot tell the
  // two conditions agree once _gui_hover_state_equal is inlined, and fails the
  // -Werror build with -Wmaybe-uninitialized
  dt_masks_form_gui_t before = { 0 };
  if(gui) before = *gui;

  int rep = 0;
  if(form->functions)
    rep = form->functions->mouse_moved(module, pzx, pzy, pressure, which, zoom_scale, form, 0, gui, 0);

  _events_unlock(darktable.develop);

  // brushes, paths and groups don't redraw for plain hovering (a long
  // brush or path takes long enough to draw that redrawing on every
  // motion event makes the pointer lag), so redraw here only if the
  // highlighted part changed
  if(gui && !_gui_hover_state_equal(&before, gui))
    dt_control_queue_redraw_center();

  if(gui) _set_hinter_message(gui, form);

  return rep != 0;
}

gboolean dt_masks_events_button_released(dt_iop_module_t *module,
                                         const float pzx,
                                         const float pzy,
                                         const int which,
                                         const uint32_t state,
                                         const float zoom_scale)
{
  dt_develop_t *dev = darktable.develop;
  dt_masks_form_t *form = dev->form_visible;
  dt_masks_form_gui_t *gui = dev->form_gui;

  gboolean ret = FALSE;
  if(form->functions)
  {
    // serialized against the pixelpipe's dt_masks_dup_forms_deep read of
    // dev->forms/form->points, see history_mutex use in dt_dev_pixelpipe_process.
    _events_lock(dev);
    ret = form->functions->button_released(module, pzx, pzy, which, state, form, 0, gui, 0);
    form->functions->mouse_moved(module, pzx, pzy, 0, which, zoom_scale, form, 0, gui, 0);
    _events_unlock(dev);
    // mouse_moved() no longer redraws for hovering, see dt_masks_events_mouse_moved()
    dt_control_queue_redraw_center();
  }

  return ret;
}

gboolean dt_masks_events_button_pressed(dt_iop_module_t *module,
                                        const float pzx,
                                        const float pzy,
                                        const double pressure,
                                        const int which,
                                        const int type,
                                        const uint32_t state)
{
  dt_masks_form_t *form = darktable.develop->form_visible;
  dt_masks_form_gui_t *gui = darktable.develop->form_gui;

  // allow to select a shape inside an iop
  if(gui && which == GDK_BUTTON_PRIMARY)
  {
    const dt_masks_form_t *sel = NULL;

    if((gui->form_selected
        || gui->source_selected
        || gui->point_selected
        || gui->seg_selected
        || gui->feather_selected)
       && !gui->creation && gui->group_edited >= 0)
    {
      // we get the selected form
      const dt_masks_point_group_t *fpt = g_list_nth_data(form->points, gui->group_edited);
      if(fpt)
      {
        sel = dt_masks_get_from_id(darktable.develop, fpt->formid);
      }
    }

    dt_masks_select_form(module, sel);
    // the panel follows the selection, and solo edit then narrows the canvas
    // to the selected shape, replacing form_visible. The old group would
    // rebuild gui->points from its own shapes, and the new one would draw
    // the selected shape with the outline of the old group's first one
    form = darktable.develop->form_visible;
    gui = darktable.develop->form_gui;
    if(!form) return FALSE;
  }

  if(form->functions)
  {
    // serialized against the pixelpipe's dt_masks_dup_forms_deep read of
    // dev->forms/form->points, see history_mutex use in dt_dev_pixelpipe_process.
    _events_lock(darktable.develop);
    const gboolean ret = form->functions->button_pressed(
                           module, pzx, pzy, pressure, which, type, state, form, 0, gui, 0) ||
                         which == 3; // swallow right-clicks so right-drag rotate is disabled
    _events_unlock(darktable.develop);
    return ret;
  }
  return FALSE;
}

gboolean dt_masks_scroll_over_mask(void)
{
  const dt_masks_form_t *form = darktable.develop->form_visible;
  const dt_masks_form_gui_t *gui = darktable.develop->form_gui;
  if(!form || !gui)
    return FALSE;

  // During shape creation, scroll adjusts size/border and stays over the mask.
  // Paths/polygons are built node by node and do not use scroll here.
  if(gui->creation)
    return !(form->type & DT_MASKS_PATH);

  // Otherwise form_visible is the group. group_edited is the active sub-form or
  // -1 when none. Scroll should count only when a sub-form is active.
  return gui->group_edited >= 0;
}

gboolean dt_masks_events_mouse_scrolled(dt_iop_module_t *module,
                                        const float pzx,
                                        const float pzy,
                                        const gboolean up,
                                        const uint32_t state)
{
  dt_masks_form_t *form = darktable.develop->form_visible;
  dt_masks_form_gui_t *gui = darktable.develop->form_gui;

  gboolean ret = FALSE;
  const gboolean incr = dt_mask_scroll_increases(up);

  if(form->functions)
  {
    // serialized against the pixelpipe's dt_masks_dup_forms_deep read of
    // dev->forms/form->points, see history_mutex use in dt_dev_pixelpipe_process.
    _events_lock(darktable.develop);
    ret = (form->functions->mouse_scrolled(module, pzx, pzy,
                                          incr ? 1 : 0,
                                          state, form, 0, gui, 0)) != 0;
    _events_unlock(darktable.develop);
  }

  if(gui)
  {
    // Do not update brush opacity here; it is mask density.
    if(gui->creation && dt_modifier_is(state, GDK_CONTROL_MASK))
    {
      const float amount = incr ? 0.05f : -0.05f;
      // a tool reopened on a grouped shape (the AI object's edit) changes
      // that shape's opacity, as outside the tool, and leaves the default
      // for the next new shape alone
      dt_mask_id_t parentid = NO_MASKID;
      if(dt_masks_group_entry(form, &parentid))
        dt_masks_form_change_opacity(module, form, parentid, amount);
      else
      {
        float opacity = dt_conf_get_float("plugins/darkroom/masks/opacity");

        opacity = CLAMP(opacity + amount, 0.05f, 1.0f);
        dt_conf_set_float("plugins/darkroom/masks/opacity", opacity);

        dt_toast_log(_("opacity: %.0f%%"), opacity * 100);
        dt_dev_masks_list_change(darktable.develop);
      }

      ret = TRUE;
    }

    _set_hinter_message(gui, form);
  }

  return ret;
}

// one outline per import_preview entry, in the same order: an entry without
// one keeps an empty outline, so the index still finds its form. In preview
// pipe coordinates, so redone whenever that pipe's output changes, as
// dt_masks_gui_form_test_create does for the shown mask
static void _import_preview_outlines(dt_develop_t *dev, dt_masks_form_gui_t *gui)
{
  g_list_free_full(gui->import_preview_points, dt_masks_form_gui_points_free);
  gui->import_preview_points = NULL;
  for(GList *l = gui->import_preview; l; l = g_list_next(l))
  {
    dt_masks_form_gui_points_t *gpt = calloc(1, sizeof(dt_masks_form_gui_points_t));
    dt_masks_form_t *f = dt_masks_get_from_id(dev, GPOINTER_TO_INT(l->data));
    if(gpt && f
       && !dt_masks_get_points_border(dev, f, &gpt->points, &gpt->points_count,
                                      &gpt->border, &gpt->border_count, 0, NULL))
      gpt->points_count = gpt->border_count = 0;
    gui->import_preview_points = g_list_append(gui->import_preview_points, gpt);
  }
  gui->import_preview_hash = dev->preview_pipe->backbuf_hash;
}

void dt_masks_set_import_preview(GList *formids)
{
  dt_develop_t *dev = darktable.develop;
  dt_masks_form_gui_t *gui = dev ? dev->form_gui : NULL;
  if(!gui || (!formids && !gui->import_preview)) return;

  g_list_free(gui->import_preview);
  gui->import_preview = NULL;
  for(GList *l = formids; l; l = g_list_next(l))
  {
    const dt_masks_form_t *f = dt_masks_get_from_id(dev, GPOINTER_TO_INT(l->data));
    if(f && f->functions && f->functions->post_expose)
      gui->import_preview = g_list_append(gui->import_preview, l->data);
  }
  _import_preview_outlines(dev, gui);
  dt_control_queue_redraw_center();
}

// each shape draws itself as a hovered panel row would have it, bold and with
// its anchors, through a scratch gui of its own: the shapes' post_expose read
// their outline from gui->points by index, and their highlight from the
// selection fields, which must not point at anything (see
// dt_masks_clear_form_gui)
void dt_masks_import_preview_post_expose(cairo_t *cr, const float zoom_scale)
{
  dt_masks_form_gui_t *gui = darktable.develop->form_gui;
  if(!gui || !gui->import_preview) return;
  if(gui->import_preview_hash != darktable.develop->preview_pipe->backbuf_hash)
    _import_preview_outlines(darktable.develop, gui);

  cairo_save(cr);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  dt_masks_form_gui_t scratch;
  dt_masks_init_form_gui(&scratch);
  // both lists too, so a raster shape finds its form by index (pixel_mask.c)
  scratch.points = scratch.import_preview_points = gui->import_preview_points;
  scratch.import_preview = gui->import_preview;
  scratch.form_selected = TRUE;
  scratch.point_border_selected = scratch.seg_selected = scratch.point_selected =
    scratch.feather_selected = -1;
  scratch.point_border_dragging = scratch.seg_dragging = scratch.feather_dragging =
    scratch.point_dragging = -1;
  scratch.point_edited = -1;

  int pos = 0;
  GList *p = gui->import_preview_points;
  for(GList *l = gui->import_preview; l && p; l = g_list_next(l), p = g_list_next(p), pos++)
  {
    const dt_masks_form_gui_points_t *gpt = p->data;
    dt_masks_form_t *f = dt_masks_get_from_id(darktable.develop, GPOINTER_TO_INT(l->data));
    if(!gpt || gpt->points_count < 1 || !f || !f->functions) continue;
    scratch.group_selected = pos;
    f->functions->post_expose(cr, zoom_scale, &scratch, pos, g_list_length(f->points));
  }
  cairo_restore(cr);
}

// visualize mask from viewport
void dt_masks_events_post_expose(const dt_iop_module_t *module,
                                 cairo_t *cr,
                                 const int32_t width,
                                 const int32_t height,
                                 const float pzx,
                                 const float pzy,
                                 const float zoom_scale)
{
  const dt_develop_t *dev = darktable.develop;
  dt_masks_form_t *form = dev->form_visible;
  dt_masks_form_gui_t *gui = dev->form_gui;
  if(!gui) return;
  if(!form) return;

  // we update the form if needed
  // add preview when creating a circle, ellipse and gradient
  if(!(((form->type & DT_MASKS_CIRCLE)
        || (form->type & DT_MASKS_ELLIPSE)
        || (form->type & DT_MASKS_GRADIENT))
       && gui->creation))
    dt_masks_gui_form_test_create(form, gui, module);

  // before the first click these shapes are only a preview drawn at the
  // pointer, so with the pointer off the canvas there is nothing to show. Not
  // before the update above: an armed brush ignores the pointer until its
  // gui points exist
  if(gui->creation && gui->guipoints_count == 0 && !gui->form_dragging
     && (form->type & (DT_MASKS_CIRCLE | DT_MASKS_ELLIPSE
                       | DT_MASKS_GRADIENT | DT_MASKS_BRUSH))
     && !dt_ui_pointer_on_canvas(darktable.gui->ui))
    return;

  cairo_save(cr);
  cairo_set_source_rgb(cr, .3, .3, .3);

  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);

  // draw form
  if(form->type & DT_MASKS_GROUP)
    dt_group_events_post_expose(cr, zoom_scale, form, gui);
  else if(form->functions)
    form->functions->post_expose(cr, zoom_scale, gui, 0, g_list_length(form->points));

  cairo_restore(cr);
}

void dt_masks_clear_form_gui(const dt_develop_t *dev)
{
  if(!dev->form_gui) return;
  if(dev->form_gui->scratchpad_cleanup)
  {
    dev->form_gui->scratchpad_cleanup(dev->form_gui);
    dev->form_gui->scratchpad_cleanup = NULL;
  }
  g_list_free_full(dev->form_gui->points, dt_masks_form_gui_points_free);
  dev->form_gui->points = NULL;
  dt_masks_dynbuf_free(dev->form_gui->guipoints);
  dev->form_gui->guipoints = NULL;
  dt_masks_dynbuf_free(dev->form_gui->guipoints_payload);
  dev->form_gui->guipoints_payload = NULL;
  dev->form_gui->guipoints_count = 0;
  dev->form_gui->pipe_hash = DT_INVALID_HASH;
  dev->form_gui->formid = 0;
  dev->form_gui->dx = dev->form_gui->dy = 0.0f;
  dev->form_gui->scrollx = dev->form_gui->scrolly = 0.0f;
  dev->form_gui->form_selected = dev->form_gui->border_selected =
    dev->form_gui->form_dragging = dev->form_gui->form_rotating =
    dev->form_gui->border_toggling = dev->form_gui->gradient_toggling = FALSE;
  dev->form_gui->source_selected = dev->form_gui->source_dragging = FALSE;
  dev->form_gui->source_rotating = dev->form_gui->counter_rotate_source = FALSE;
  dev->form_gui->rotate_about_source = FALSE;
  dev->form_gui->pivot_selected = FALSE;
  dev->form_gui->point_border_selected = dev->form_gui->seg_selected =
    dev->form_gui->point_selected = dev->form_gui->feather_selected = -1;
  dev->form_gui->point_border_dragging = dev->form_gui->seg_dragging =
    dev->form_gui->feather_dragging = dev->form_gui->point_dragging = -1;
  dev->form_gui->creation_closing_form = dev->form_gui->creation = FALSE;
  if(dt_conf_get_bool("plugins/darkroom/masks/opacity_not_sticky"))
    dt_conf_set_float("plugins/darkroom/masks/opacity", 1.0f);
  dev->form_gui->pressure_sensitivity = DT_MASKS_PRESSURE_OFF;
  dev->form_gui->creation_module = NULL;
  dev->form_gui->point_edited = -1;

  dev->form_gui->group_edited = -1;
  dev->form_gui->group_selected = -1;
  dev->form_gui->edit_mode = DT_MASKS_EDIT_OFF;
  // allow to select a shape inside an iop
  dt_masks_select_form(NULL, NULL);
}

void dt_masks_change_form_gui(dt_masks_form_t *newform)
{
  const dt_masks_form_t *old = darktable.develop->form_visible;

  // the module whose panel shows a pending row for the shape being created,
  // read before dt_masks_clear_form_gui() clears creation and creation_module
  dt_iop_module_t *const was_creating =
    (darktable.develop->form_gui && darktable.develop->form_gui->creation)
      ? darktable.develop->form_gui->creation_module
      : NULL;

  dt_masks_clear_form_gui(darktable.develop);
  darktable.develop->form_visible = newform;

  /* update sticky accels window */
  if(newform != old
     && darktable.view_manager->accels_window.window
     && darktable.view_manager->accels_window.sticky)
    dt_view_accels_refresh(darktable.view_manager);

  if(newform && newform->type != DT_MASKS_GROUP)
    darktable.develop->form_gui->creation = TRUE;

  // creation ended, or moved to another module: drop the old owner's pending
  // row. Only a right-click cancel refreshes the panel by itself, not a click
  // outside the canvas or focusing another module
  if(was_creating
     && (!darktable.develop->form_gui->creation
         || darktable.develop->form_gui->creation_module != was_creating))
    dt_iop_gui_blend_masks_creation_ended(was_creating);

  // a continuous creation (ctrl+click on a shape button) arms the next shape
  // as soon as one is committed. Its callers set creation_module only after
  // this returns, so the panel is told here, for its pending row to come back
  if(newform && darktable.develop->form_gui->creation
     && darktable.develop->form_gui->creation_continuous)
    dt_iop_gui_blend_masks_creation_continued(darktable.develop->form_gui->creation_continuous_module);
}

// the keyboard twin of the shapes' right-click cancel (see circle.c), so it
// ends in the same state: the module's shapes back on the canvas in edit mode,
// and its GUI resynced. Retouch and spots only release their shape buttons in
// gui_update, which dt_masks_iop_update reaches
gboolean dt_masks_cancel_creation(void)
{
  dt_masks_form_gui_t *gui = darktable.develop ? darktable.develop->form_gui : NULL;
  if(!gui || !gui->creation) return FALSE;

  dt_iop_module_t *module = gui->creation_module;
  gui->creation_continuous = FALSE;
  gui->creation_continuous_module = NULL;
  if(module)
  {
    dt_masks_set_edit_mode(module, DT_MASKS_EDIT_FULL);
    dt_masks_iop_update(module);
  }
  else
    dt_masks_change_form_gui(NULL);
  dt_control_queue_redraw_center();
  return TRUE;
}

// the canvas state keeps the module a shape is being drawn for, and the one a
// ctrl+click keeps re-arming. Left behind when the module goes (history
// replaced by a dropped xmp, image change), the first would be dereferenced
// by the next dt_masks_change_form_gui, and the second would also keep the
// panel halo hidden, as a shape creation never ending
void dt_masks_forget_module(dt_iop_module_t *module)
{
  dt_masks_form_gui_t *gui = module->dev ? module->dev->form_gui : NULL;
  if(!gui) return;

  if(gui->creation_continuous_module == module)
  {
    gui->creation_continuous = FALSE;
    gui->creation_continuous_module = NULL;
  }
  if(gui->creation_module == module)
  {
    gui->creation_module = NULL;
    // nothing is left to finish the shape being drawn
    if(module->dev == darktable.develop) dt_masks_change_form_gui(NULL);
  }
}

void dt_masks_reset_form_gui(void)
{
  dt_masks_change_form_gui(NULL);
  const dt_iop_module_t *m = dt_dev_gui_module();
  if(m
     && (m->flags() & IOP_FLAGS_SUPPORTS_BLENDING)
     && !(m->flags() & IOP_FLAGS_NO_MASKS)
     && m->blend_data)
  {
    dt_iop_gui_blend_data_t *bd = m->blend_data;
    bd->masks_shown = DT_MASKS_EDIT_OFF;

    if(bd->masks_edit)
      gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(bd->masks_edit), 0);

    for(int n = 0; n < DEVELOP_MASKS_NB_SHAPES; n++)
      if(bd->masks_shapes[n])
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(bd->masks_shapes[n]), 0);
  }
}

void dt_masks_reset_show_masks_icons(void)
{
  if(darktable.develop->first_load) return;
  for(GList *modules = darktable.develop->iop; modules; modules = g_list_next(modules))
  {
    const dt_iop_module_t *m = modules->data;
    if(m
       && (m->flags() & IOP_FLAGS_SUPPORTS_BLENDING)
       && !(m->flags() & IOP_FLAGS_NO_MASKS))
    {
      dt_iop_gui_blend_data_t *bd = m->blend_data;
      if(!bd) break;  // TODO: this doesn't look right. Why do we
                      // break the while look as soon as one module
                      // has no blend_data?
      bd->masks_shown = DT_MASKS_EDIT_OFF;
      gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(bd->masks_edit), FALSE);
      gtk_widget_queue_draw(bd->masks_edit);
      for(int n = 0; n < DEVELOP_MASKS_NB_SHAPES; n++)
      {
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(bd->masks_shapes[n]), 0);
        gtk_widget_queue_draw(bd->masks_shapes[n]);
      }
    }
  }
}

dt_masks_edit_mode_t dt_masks_get_edit_mode(void)
{
  return darktable.develop->form_gui
    ? darktable.develop->form_gui->edit_mode
    : DT_MASKS_EDIT_OFF;
}

static inline gboolean _masks_is_restricted_mode(void)
{
  return dt_masks_get_edit_mode() == DT_MASKS_EDIT_RESTRICTED;
}

// a locked mask cannot be edited, and the canvas only edits in edit mode. An
// off mask has nothing on the canvas either: its panel stays live, but only as
// a preview of what switching it on would give. Retouch and spots edit their
// own forms with the blend mask off. Read under history_mutex (recursive): a
// pipe's history replay commits the defaults, mask off and unlocked, before
// replaying (dt_dev_pixelpipe_synch_all)
static gboolean _edit_mode_refused(const dt_iop_module_t *module)
{
  dt_pthread_mutex_lock(&darktable.develop->history_mutex);
  const dt_develop_blend_params_t *bp = module->blend_params;
  // the canvas of a NO_MASKS module is its own shapes, which the blend
  // mask's lock does not cover
  const gboolean refused = !(module->flags() & IOP_FLAGS_NO_MASKS)
                           && (dt_develop_blend_mask_locked(bp)
                               || bp->mask_mode == DEVELOP_MASK_DISABLED);
  dt_pthread_mutex_unlock(&darktable.develop->history_mutex);
  return refused;
}

void dt_masks_set_edit_mode(dt_iop_module_t *module,
                            const dt_masks_edit_mode_t value)
{
  if(!module) return;
  dt_iop_gui_blend_data_t *bd = module->blend_data;
  if(!bd) return;

  if(value != DT_MASKS_EDIT_OFF && _edit_mode_refused(module))
  {
    dt_masks_set_edit_mode(module, DT_MASKS_EDIT_OFF);
    return;
  }

  dt_masks_form_t *grp = NULL;
  dt_masks_form_t *form =
    dt_masks_get_from_id(module->dev, module->blend_params->mask_id);

  if(value && form)
  {
    grp = dt_masks_create_ext(DT_MASKS_GROUP);
    grp->formid = NO_MASKID;
    dt_masks_group_ungroup(grp, form);
  }

  const dt_masks_edit_mode_t old_shown = bd->masks_shown;

  // leaving edit mode cancels any solo-edit so its toggle does not linger active
  if(value == DT_MASKS_EDIT_OFF)
  {
    bd->soloedit_formid = INVALID_MASKID;
  }

  bd->masks_shown = value;
  dt_masks_change_form_gui(grp);
  darktable.develop->form_gui->edit_mode = value;

  // the panel's "edit on canvas" does not stand for a NO_MASKS module's own
  // shapes
  if(bd->shapes_support)
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(bd->masks_edit),
                                 value == DT_MASKS_EDIT_OFF ? FALSE : TRUE);

  // Hiding (or changing) the mask overlay shrinks the editable canvas back to
  // the image, so a viewport that was panned to reach off-image handles is now
  // stale. Re-validate it: this no-op clamp snaps the pan back into bounds so
  // the picture re-centres immediately instead of lingering off-centre (which
  // also leaves the renderer churning) until the next manual pan.
  //
  // Not during a bulk history refresh: that reaches us from the
  // dt_iop_gui_update() loop in dt_dev_pop_history_items(), which holds
  // dev->history_mutex, whereas dt_dev_zoom_move() takes global_mutex and then
  // history_mutex -- the reverse of the order a pixelpipe worker uses, so the
  // two deadlock. Nothing is lost when hiding the overlay: after a history
  // reload the dirty pipe runs the image-only clamp itself. Worker validation
  // deliberately does not inspect mutable GUI overlay points.
  // Also avoid if we didn't change edit mode
  // Under a shape's event callback, which holds history_mutex too, the
  // clamp waits for _events_unlock()
  if(!darktable.develop->history_updating && old_shown != value)
  {
    if(_events_locked)
      _events_zoom_move = TRUE;
    else
      dt_dev_zoom_move(&darktable.develop->full, DT_ZOOM_MOVE, 0.0f, 0, 0.0f, 0.0f, TRUE);
  }

  dt_control_queue_redraw_center();
}

// put only `formids` on the canvas, in a scratch group, so only their outlines
// and handles become editable. The actual mask computation
// (blend_params->mask_id) is untouched, so every shape still composites.
// FALSE when the mask is locked, and editing was turned off instead
static gboolean _set_edit_mode_forms(dt_iop_module_t *module,
                                     GList *formids,
                                     const dt_masks_edit_mode_t value)
{
  if(value != DT_MASKS_EDIT_OFF && _edit_mode_refused(module))
  {
    dt_masks_set_edit_mode(module, DT_MASKS_EDIT_OFF);
    return FALSE;
  }

  dt_masks_form_t *grp = dt_masks_create_ext(DT_MASKS_GROUP);
  const dt_mask_id_t grid = module->blend_params->mask_id;
  for(GList *l = formids; l; l = g_list_next(l))
  {
    const dt_mask_id_t formid = GPOINTER_TO_INT(l->data);
    if(!dt_masks_get_from_id(darktable.develop, formid)) continue;
    dt_masks_point_group_t *fpt = calloc(1, sizeof(dt_masks_point_group_t));
    fpt->formid = formid;
    fpt->parentid = grid;
    fpt->state = DT_MASKS_STATE_SHOW | DT_MASKS_STATE_USE;
    fpt->opacity = 1.0f;
    grp->points = g_list_append(grp->points, fpt);
  }

  dt_masks_form_t *grp2 = dt_masks_create_ext(DT_MASKS_GROUP);
  grp2->formid = NO_MASKID;
  dt_masks_group_ungroup(grp2, grp);
  dt_masks_change_form_gui(grp2);
  darktable.develop->form_gui->edit_mode = value;
  return TRUE;
}

void dt_masks_set_edit_mode_single_form(dt_iop_module_t *module,
                                        const dt_mask_id_t formid,
                                        const dt_masks_edit_mode_t value)
{
  if(!module) return;

  GList *one = g_list_prepend(NULL, GINT_TO_POINTER(formid));
  const gboolean set = _set_edit_mode_forms(module, one, value);
  g_list_free(one);
  if(set) dt_control_queue_redraw_center();
}

void dt_masks_set_edit_mode_forms(dt_iop_module_t *module,
                                  GList *formids,
                                  const dt_masks_edit_mode_t value)
{
  if(!module || !_set_edit_mode_forms(module, formids, value)) return;

  dt_iop_gui_blend_data_t *bd = module->blend_data;
  if(bd)
  {
    bd->masks_shown = value;
    if(bd->shapes_support)
      gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(bd->masks_edit),
                                   value == DT_MASKS_EDIT_OFF ? FALSE : TRUE);
  }

  dt_control_queue_redraw_center();
}

void dt_masks_group_update_name(dt_iop_module_t *module)
{
  dt_masks_form_t *grp = _group_from_module(darktable.develop, module, TRUE);
  dt_masks_form_t *blend_grp = _group_from_module(darktable.develop, module, FALSE);
  if(blend_grp && blend_grp != grp) _set_group_name_from_module(module, blend_grp);
  if(!grp)
    return;

  _set_group_name_from_module(module, grp);
  dt_dev_add_masks_history_item(darktable.develop, module, TRUE);
  dt_masks_iop_update(module);
}

void dt_masks_group_add_members_of(dt_masks_form_t *grp, const dt_masks_form_t *src_grp)
{
  for(GList *points = src_grp->points; points; points = g_list_next(points))
  {
    const dt_masks_point_group_t *pt = points->data;
    if(dt_masks_point_is_marker(pt))
    {
      dt_masks_group_copy_marker(darktable.develop->forms, grp, pt);
      continue;
    }
    const dt_masks_form_t *form = dt_masks_get_from_id(darktable.develop, pt->formid);
    // shapes are shared with the source, but a parametric channel is copied:
    // two modules hardly want the same range, and a shared one would move both
    if(form && (form->type & DT_MASKS_PARAMETRIC))
      form = dt_masks_get_from_id(darktable.develop,
                                  dt_masks_form_copy(darktable.develop, form->formid));
    if(form)
    {
      dt_masks_point_group_t *grpt = dt_masks_group_add_form(grp, form);
      if(grpt)
      {
        grpt->state = pt->state;
        grpt->opacity = pt->opacity;
      }
    }
  }
}

void dt_masks_iop_use_same_as(dt_iop_module_t *module,
                              dt_iop_module_t *src)
{
  if(!module || !src) return;

  // we get the source group
  dt_masks_form_t *src_grp = _group_from_module(darktable.develop, src, FALSE);
  if(!src_grp || src_grp->type != DT_MASKS_GROUP) return;

  // is there already a masks group for this module ?
  dt_masks_form_t *grp = _group_from_module(darktable.develop, module, FALSE);
  if(!grp)
  {
    grp = _group_create(darktable.develop, module, DT_MASKS_GROUP);
  }
  dt_masks_group_add_members_of(grp, src_grp);

  // we save the group
  dt_dev_add_masks_history_item(darktable.develop, module, TRUE);
}

void dt_masks_iop_update(dt_iop_module_t *module)
{
  if(!module) return;

  dt_iop_gui_update(module);
  dt_iop_gui_update_masks(module);
}

void dt_masks_form_remove(dt_iop_module_t *module,
                          dt_masks_form_t *grp,
                          dt_masks_form_t *form)
{
  if(!form) return;
  const dt_mask_id_t id = form->formid;
  if(grp && !(grp->type & DT_MASKS_GROUP)) return;

  if(!(form->type & (DT_MASKS_CLONE|DT_MASKS_NON_CLONE))
     && grp)
  {
    // we try to remove the form from the masks group
    gboolean ok = FALSE;
    for(GList *forms = grp->points; forms; forms = g_list_next(forms))
    {
      dt_masks_point_group_t *grpt = forms->data;
      if(grpt->formid == id)
      {
        ok = TRUE;
        grp->points = g_list_remove(grp->points, grpt);
        free(grpt);
        break;
      }
    }
    if(ok)
    {
      dt_dev_add_masks_history_item(darktable.develop, module, TRUE);
      dt_masks_iop_update(module);
    }
    if(ok && grp->points == NULL) dt_masks_form_remove(module, NULL, grp);
    return;
  }

  if(form->type & DT_MASKS_GROUP && form->type & DT_MASKS_CLONE)
  {
    // when removing a cloning group the children have to be removed,
    // too, as they won't be shown in the mask manager and are thus
    // not accessible afterwards.
    while(form->points)
    {
      const dt_masks_point_group_t *group_child = form->points->data;
      dt_masks_form_t *child =
        dt_masks_get_from_id(darktable.develop, group_child->formid);
      dt_masks_form_remove(module, form, child);
      // no need to do anything to form->points, the recursive call
      // will have removed child from the list
    }
  }

  // if we are here that mean we have to permanently delete this form
  // we drop the form from all modules
  gboolean form_removed = FALSE;
  for(GList *iops = darktable.develop->iop; iops; iops = g_list_next(iops))
  {
    dt_iop_module_t *m = iops->data;
    if(!(m->flags() & IOP_FLAGS_SUPPORTS_BLENDING)) continue;
    // a NO_MASKS module has two groups, its own shapes and its blend mask
    const int ngroups = (m->flags() & IOP_FLAGS_NO_MASKS) ? 2 : 1;
    for(int k = 0; k < ngroups; k++)
    {
      const gboolean own = k == 0;
      // is the form the base group of the iop ?
      if(id == _module_group_id(m, own))
      {
        dt_print(DT_DEBUG_MASKS,
                 "[masks] dt_masks_form_remove '%s': %s %d->NO_MASKID"
                 " (form %d permanently removed)",
                 m->op, own ? "mask_id" : "blend_mask_id", id, id);
        if(own)
          m->blend_params->mask_id = NO_MASKID;
        else
          dt_develop_blend_set_mask_group_id(m, m->blend_params, NO_MASKID);
        dt_masks_iop_update(m);
        dt_dev_add_history_item(darktable.develop, m, TRUE);
      }
      else
      {
        dt_masks_form_t *iopgrp = _group_from_module(darktable.develop, m, own);
        if(iopgrp && (iopgrp->type & DT_MASKS_GROUP))
        {
          gboolean ok = FALSE;
          GList *forms = iopgrp->points;
          while(forms)
          {
            dt_masks_point_group_t *grpt = forms->data;
            if(grpt->formid == id)
            {
              ok = TRUE;
              iopgrp->points = g_list_remove(iopgrp->points, grpt);
              free(grpt);
              forms = iopgrp->points; // jump back to start of list
              continue;
            }
            forms = g_list_next(forms); // advance to next form
          }
          if(ok)
          {
            form_removed = TRUE;
            dt_masks_iop_update(m);
            if(iopgrp->points == NULL) dt_masks_form_remove(m, NULL, iopgrp);
          }
        }
      }
    }
  }
  // we drop the form from the general list
  for(GList *forms = darktable.develop->forms; forms; forms = g_list_next(forms))
  {
    const dt_masks_form_t *f = forms->data;
    if(f->formid == id)
    {
      darktable.develop->forms = g_list_remove(darktable.develop->forms, f);
      form_removed = TRUE;
      break;
    }
  }
  if(form_removed) dt_dev_add_masks_history_item(darktable.develop, module, TRUE);
}

dt_masks_remove_target_t dt_masks_remove_shape_target(const dt_iop_module_t *module,
                                                      const dt_masks_form_t *form,
                                                      const dt_mask_id_t parentid)
{
  // a shape of this module's own mask goes the way the panel's delete takes
  // it: it leaves this module only, even when another module links it, and
  // emptying its group leaves the group in place. Its parent is the group
  // holding it (dt_masks_group_ungroup), nested in the mask's own at any depth
  if(module && module->blend_data && module->blend_params
     && !(form->type & (DT_MASKS_CLONE | DT_MASKS_NON_CLONE)))
  {
    const dt_mask_id_t mask_id = _module_group_id(module, FALSE);
    dt_masks_form_t *grp = dt_masks_get_from_id(darktable.develop, mask_id);
    if(parentid == mask_id
       || (grp && dt_masks_group_find_node(darktable.develop->forms, grp, parentid, NULL)))
      return DT_MASKS_REMOVE_ELEMENT;
  }
  return DT_MASKS_REMOVE_FROM_PARENT;
}

void dt_masks_remove_shape(dt_iop_module_t *module,
                           dt_masks_form_t *form,
                           const dt_mask_id_t parentid)
{
  if(dt_masks_remove_shape_target(module, form, parentid) == DT_MASKS_REMOVE_ELEMENT)
    dt_iop_gui_blend_delete_element(module, form->formid);
  else
    dt_masks_form_remove(module, dt_masks_get_from_id(darktable.develop, parentid), form);
}

float dt_masks_form_change_opacity(dt_iop_module_t *module,
                                   dt_masks_form_t *form,
                                   const dt_mask_id_t parentid,
                                   const float amount)
{
  if(!form) return 0;
  dt_masks_form_t *grp = dt_masks_get_from_id(darktable.develop, parentid);
  if(!grp || !(grp->type & DT_MASKS_GROUP)) return 0;

  // we first need to test if the opacity can be set to the form
  if(form->type & DT_MASKS_GROUP) return 0;
  const dt_mask_id_t id = form->formid;

  // so we change the value inside the group
  for(GList *fpts = grp->points; fpts; fpts = g_list_next(fpts))
  {
    dt_masks_point_group_t *fpt = fpts->data;
    if(fpt->formid == id)
    {
      // down to 0: the toast below and the panel's low-opacity badge tell a
      // shape at 0 apart. The opacity of new shapes keeps a floor
      // (dt_masks_events_mouse_scrolled), as a forgotten 0 there would make
      // every shape drawn afterwards invisible
      const float opacity = CLAMP(fpt->opacity + amount, 0.0f, 1.0f);
      if(opacity != fpt->opacity)
      {
        fpt->opacity = opacity;
        dt_toast_log(_("opacity: %.0f%%"), opacity * 100);
        dt_dev_add_masks_history_item(darktable.develop, module, TRUE);
      }
      return opacity;
    }
  }
  return 0;
}

void dt_masks_form_move(dt_masks_form_t *grp,
                        const dt_mask_id_t formid,
                        const gboolean up)
{
  if(!grp || !(grp->type & DT_MASKS_GROUP)) return;

  // we search the form in the group
  dt_masks_point_group_t *grpt = NULL;
  guint pos = 0;
  for(GList *fpts = grp->points; fpts; fpts = g_list_next(fpts))
  {
    dt_masks_point_group_t *fpt = fpts->data;
    if(fpt->formid == formid)
    {
      grpt = fpt;
      break;
    }
    pos++;
  }

  // we remove the form and read it
  if(grpt)
  {
    if(!up && pos == 0) return;
    if(up && pos == g_list_length(grp->points) - 1) return;

    grp->points = g_list_remove(grp->points, grpt);
    if(!up)
      pos -= 1;
    else
      pos += 1;
    grp->points = g_list_insert(grp->points, grpt, pos);
  }
}

static int _find_in_group(const dt_masks_form_t *grp,
                          const dt_mask_id_t formid,
                          const int depth)
{
  if(!(grp->type & DT_MASKS_GROUP) || depth > DT_MASKS_NESTING_MAX) return 0;
  if(grp->formid == formid) return 1;

  int nb = 0;
  for(GList *forms = grp->points; forms; forms = g_list_next(forms))
  {
    const dt_masks_point_group_t *grpt = forms->data;
    const dt_masks_form_t *form = dt_masks_get_from_id(darktable.develop, grpt->formid);
    if(form)
    {
      if(form->type & DT_MASKS_GROUP) nb += _find_in_group(form, formid, depth + 1);
    }
  }
  return nb;
}

dt_masks_point_group_t *dt_masks_group_add_form(dt_masks_form_t *grp,
                                                const dt_masks_form_t *form)
{
  // add a form to group and check for self inclusion

  if(!(grp->type & DT_MASKS_GROUP)) return NULL;
  // either the form to add is not a group, so no risk
  // or we go through all points of form to see if we find a ref to grp->formid
  if(!(form->type & DT_MASKS_GROUP) || _find_in_group(form, grp->formid, 0) == 0)
  {
    dt_masks_point_group_t *grpt = calloc(1, sizeof(dt_masks_point_group_t));
    grpt->formid = form->formid;
    grpt->parentid = grp->formid;
    grpt->state = DT_MASKS_STATE_SHOW | DT_MASKS_STATE_USE;
    if(grp->points) grpt->state |= DT_MASKS_STATE_UNION;
    grpt->opacity = _new_shape_default_opacity(form->type);
    grpt->group_opacity = 1.0f;
    grp->points = g_list_append(grp->points, grpt);
    return grpt;
  }

  dt_control_log(_("masks can not contain themselves"));
  return NULL;
}

// Is `formid` one of the ids in `formids` (a GList of GINT_TO_POINTER ids)?
static gboolean _id_in_list(GList *formids, const dt_mask_id_t formid)
{
  for(GList *l = formids; l; l = g_list_next(l))
    if(GPOINTER_TO_INT(l->data) == formid) return TRUE;
  return FALSE;
}

static void _isolate_state(GList *forms,
                           dt_masks_form_t *grp,
                           GList *formids,
                           const dt_masks_state_t bits,
                           const int depth)
{
  if(!grp || !(grp->type & DT_MASKS_GROUP) || depth > DT_MASKS_NESTING_MAX) return;
  for(GList *l = grp->points; l; l = g_list_next(l))
  {
    dt_masks_point_group_t *pt = l->data;
    const gboolean named = !formids || _id_in_list(formids, pt->formid);
    // a marker, and the point holding a nested group, carry no member state
    // (dev-doc/masks_data_model.md): the bits go on the group's members
    // instead, which renders the same, since a group with nothing visible is
    // left out by its holder. They come off, of masks saved with them set
    pt->state &= ~bits;
    if(dt_masks_point_is_marker(pt)) continue;
    dt_masks_form_t *child = dt_masks_get_from_id_ext(forms, pt->formid);
    if(child && child != grp && (child->type & DT_MASKS_GROUP))
      // a nested group named whole is cleared all the way down, of an earlier
      // solo inside it. Any other is isolated in turn: hidden whole when it
      // holds nothing named
      _isolate_state(forms, child, named ? NULL : formids, bits, depth + 1);
    else if(!named)
      pt->state |= bits;
  }
}

void dt_masks_group_isolate_state(dt_masks_form_t *grp,
                                  GList *formids,
                                  const dt_masks_state_t bits)
{
  _isolate_state(darktable.develop ? darktable.develop->forms : NULL, grp, formids, bits, 0);
}

static void _ungroup(dt_masks_form_t *dest_grp,
                     dt_masks_form_t *grp,
                     const int depth)
{
  if(!grp || !dest_grp || depth > DT_MASKS_NESTING_MAX) return;
  if(!(grp->type & DT_MASKS_GROUP)
     || !(dest_grp->type & DT_MASKS_GROUP))
    return;

  for(GList *forms = grp->points; forms; forms = g_list_next(forms))
  {
    const dt_masks_point_group_t *grpt = forms->data;
    dt_masks_form_t *form = dt_masks_get_from_id(darktable.develop, grpt->formid);
    if(form)
    {
      if(form->type & DT_MASKS_GROUP)
      {
        _ungroup(dest_grp, form, depth + 1);
      }
      else
      {
        dt_masks_point_group_t *fpt = calloc(1, sizeof(dt_masks_point_group_t));
        fpt->formid = grpt->formid;
        fpt->parentid = grpt->parentid;
        fpt->state = grpt->state;
        fpt->opacity = grpt->opacity;
        fpt->group_opacity = grpt->group_opacity;
        dest_grp->points = g_list_append(dest_grp->points, fpt);
      }
    }
  }
}

void dt_masks_group_ungroup(dt_masks_form_t *dest_grp,
                            dt_masks_form_t *grp)
{
  _ungroup(dest_grp, grp, 0);
}

dt_hash_t dt_masks_group_hash(dt_hash_t hash, dt_masks_form_t *form)
{
  return dt_masks_group_hash_ext(hash, form,
                                 darktable.develop ? darktable.develop->forms : NULL);
}

static dt_hash_t _group_hash(dt_hash_t hash,
                             dt_masks_form_t *form,
                             GList *forms_list,
                             const int depth)
{
  if(!form || depth > DT_MASKS_NESTING_MAX) return hash;
  // basic infos
  hash = dt_hash(hash, &form->type, sizeof(dt_masks_type_t));
  hash = dt_hash(hash, &form->formid, sizeof(dt_mask_id_t));
  hash = dt_hash(hash, &form->version, sizeof(int));
  hash = dt_hash(hash, &form->source, sizeof(float) * 3);

  for(const GList *forms = form->points; forms; forms = g_list_next(forms))
  {
    if(form->type & DT_MASKS_GROUP)
    {
      const dt_masks_point_group_t *grpt = forms->data;
      // a marker refers to no form, but holds the settings its group renders
      // with. Its name is left out: renaming a group changes no pixel
      if(dt_masks_point_is_marker(grpt))
      {
        hash = dt_hash(hash, &grpt->state, sizeof(int));
        hash = dt_hash(hash, &grpt->group_opacity, sizeof(float));
        hash = dt_hash(hash, &grpt->refinement, sizeof(dt_masks_refinement_t));
        continue;
      }
      dt_masks_form_t *f = dt_masks_get_from_id_ext(forms_list, grpt->formid);
      if(f)
      {
        // state & opacity
        hash = dt_hash(hash, &grpt->state, sizeof(int));
        hash = dt_hash(hash, &grpt->opacity, sizeof(float));
        // the group opacity and the refinement are rendering inputs, as the
        // opacity above is: every field the group renderer reads must be
        // hashed, or the cache keeps showing the old mask
        hash = dt_hash(hash, &grpt->group_opacity, sizeof(float));
        hash = dt_hash(hash, &grpt->refinement, sizeof(dt_masks_refinement_t));
        hash = _group_hash(hash, f, forms_list, depth + 1);
      }
    }
    else if(form->functions)
    {
      hash = dt_hash(hash, forms->data, form->functions->point_struct_size);
    }
  }
  return hash;
}

dt_hash_t dt_masks_group_hash_ext(dt_hash_t hash,
                                  dt_masks_form_t *form,
                                  GList *forms_list)
{
  return _group_hash(hash, form, forms_list, 0);
}

// adds formid to used array
// if formid is a group it adds all the forms that belongs to that group
static void _cleanup_unused_recurs(GList *forms,
                                   const dt_mask_id_t formid,
                                   int *used,
                                   const int nb,
                                   const int depth)
{
  if(depth > DT_MASKS_NESTING_MAX) return;
  // `used` has one slot per form: an id naming no form here (a stale mask_id
  // from an earlier item, a lost member) would crowd out one that does
  const dt_masks_form_t *form = dt_masks_get_from_id_ext(forms, formid);
  if(!form) return;

  // first, we search for the formid in used table
  for(int i = 0; i < nb; i++)
  {
    if(used[i] == 0)
    {
      // we store the formid
      used[i] = formid;
      break;
    }
    if(used[i] == formid) break;
  }

  // if the form is a group, we iterate through the sub-forms
  if(form->type & DT_MASKS_GROUP)
  {
    for(GList *grpts = form->points; grpts; grpts = g_list_next(grpts))
    {
      const dt_masks_point_group_t *grpt = grpts->data;
      // a marker's id names no form, and `used` has room for one id per form
      if(dt_masks_point_is_marker(grpt)) continue;
      _cleanup_unused_recurs(forms, grpt->formid, used, nb, depth + 1);
    }
  }
}

// removes from _forms, the snapshot history item `start` carries, every form
// no module mask in effect at a position in [start, end) reaches: the items
// from start on, and the earlier ones no later item of the same module (up
// to start) has replaced. A replaced item's mask is no longer applied from
// start on, and the positions before start read an earlier snapshot, so
// keeping its forms here only resurrects shapes nothing uses.
static int _masks_cleanup_unused(GList **_forms,
                                 GList *history_list,
                                 const int start,
                                 const int end)
{
  int masks_removed = 0;
  GList *forms = *_forms;

  // we create a table to store the ids of used forms
  const guint nbf = g_list_length(forms);
  int *used = calloc(nbf, sizeof(int));

  int num = 0;
  for(GList *history = history_list;
      history && num < end && used;
      history = g_list_next(history), num++)
  {
    const dt_dev_history_item_t *hist = history->data;
    const dt_develop_blend_params_t *blend_params = hist->blend_params;
    if(!blend_params
       || !(dt_is_valid_maskid(blend_params->mask_id)
            || dt_is_valid_maskid(blend_params->blend_mask_id)))
      continue;

    gboolean replaced = FALSE;
    if(num < start && hist->module)
    {
      int later = num + 1;
      for(const GList *l = g_list_next(history);
          l && later <= start;
          l = g_list_next(l), later++)
      {
        if(((const dt_dev_history_item_t *)l->data)->module == hist->module)
        {
          replaced = TRUE;
          break;
        }
      }
    }
    if(!replaced)
    {
      // NO_MASKID for every module but a NO_MASKS one (blend.h)
      _cleanup_unused_recurs(forms, blend_params->mask_id, used, nbf, 0);
      _cleanup_unused_recurs(forms, blend_params->blend_mask_id, used, nbf, 0);
    }
  }

  // and we delete all unused forms
  GList *shapes = forms;
  while(shapes && used)
  {
    dt_masks_form_t *f = shapes->data;
    gboolean found = FALSE;
    for(int i = 0; i < nbf; i++)
    {
      if(used[i] == f->formid)
      {
        found = TRUE;
        break;
      }
      if(used[i] == 0) break;
    }

    shapes = g_list_next(shapes); // need to get 'next' now, because
                                  // we may be removing the current
                                  // node

    if(found == FALSE)
    {
      forms = g_list_remove(forms, f);
      // and add it to allforms for cleanup
      darktable.develop->allforms = g_list_append(darktable.develop->allforms, f);
      masks_removed = 1;
    }
  }

  free(used);

  *_forms = forms;

  return masks_removed;
}

// removes all unused forms from every forms snapshot in history. Each
// snapshot only has to keep what the positions reading it use, from its own
// item up to the next snapshot, so going back in history stays exact. Every
// item carrying forms is a snapshot, not just mask_manager ones: a module's
// own item carries one whenever its masks were recorded with it (see
// dt_dev_add_masks_history_item_ext), and history replay reads those too.
// A snapshot cleaned down to nothing becomes NULL, which replay reads as "no
// snapshot here", so an older one takes over: shapes only that older one
// keeps can come back, and only compressing history removes them.
void dt_masks_cleanup_unused_from_list(GList *history_list)
{
  int num = g_list_length(history_list) - 1;
  int end = num + 1;

  for(const GList *history = g_list_last(history_list);
      history;
      history = g_list_previous(history), num--)
  {
    dt_dev_history_item_t *hist = history->data;
    if(hist->forms)
    {
      _masks_cleanup_unused(&hist->forms, history_list, num, end);
      end = num;
    }
  }
}

void dt_masks_cleanup_unused(dt_develop_t *dev)
{
  dt_masks_change_form_gui(NULL);

  // we remove the forms from history
  dt_masks_cleanup_unused_from_list(dev->history);

  // and we save all that
  GList *forms = NULL;
  dt_iop_module_t *module = NULL;
  int num = 0;
  for(const GList *history = dev->history;
      history && num < dev->history_end;
      history = g_list_next(history))
  {
    const dt_dev_history_item_t *hist = history->data;

    if(hist->forms) forms = hist->forms;
    if(hist->module
       && strcmp(hist->op_name, "mask_manager") != 0)
      module = hist->module;

    num++;
  }

  dt_masks_replace_current_forms(dev, forms);

  if(module)
    dt_dev_add_history_item(dev, module, module->enabled);
  else
    dt_dev_add_masks_history_item(dev, NULL, TRUE);
}

gboolean dt_masks_point_in_form_exact(const float x,
                                      const float y,
                                      const float *points,
                                      const int points_start,
                                      const int points_count)
{
  // we use ray casting algorithm to avoid most problems with
  // horizontal segments, y should be rounded as int so that there's
  // very little chance than y==points...

  if(points_count > 2 + points_start)
  {
    const int start = (points[points_start * 2] == DT_INVALID_COORDINATE
                       && points[points_start * 2 + 1] != DT_INVALID_COORDINATE)
         ? points[points_start * 2 + 1]
         : points_start;

    int nb = 0;

    for(int i = start, next = start + 1; i < points_count;)
    {
      const float y1 = points[i * 2 + 1];
      const float y2 = points[next * 2 + 1];
      //if we need to skip points (in case of deleted point, because
      //of self-intersection)
      if(points[next * 2] == DT_INVALID_COORDINATE)
      {
        next = (y2 == DT_INVALID_COORDINATE) ? start : (int)y2;
        continue;
      }
      if(((y <= y2 && y > y1)
          || (y >= y2 && y < y1))
         && (points[i * 2] > x))
        nb++;

      if(next == start) break;
      i = next++;
      if(next >= points_count) next = start;
    }
    return (nb & 1) != 0;
  }
  return FALSE;
}

gboolean dt_masks_point_in_form_near(const float x,
                                     const float y,
                                     const float *points,
                                     const int points_start,
                                     const int points_count,
                                     const float distance,
                                     int *near)
{
  // we use ray casting algorithm to avoid most problems with
  // horizontal segments.

  const float distance2 = sqf(distance);

  *near = -1;

  if(points_count > 2 + points_start)
  {
    const int start = (points[points_start * 2] == DT_INVALID_COORDINATE
                       && points[points_start * 2 + 1] != DT_INVALID_COORDINATE)
      ? points[points_start * 2 + 1]
      : points_start;

    int nb = 0;
    for(int i = start, next = start + 1; i < points_count;)
    {
      const float x1 = points[i * 2];
      const float y1 = points[i * 2 + 1];
      const float y2 = points[next * 2 + 1];
      const float dd = sqf(x1 - x) + sqf(y1 - y);

      if(dd < distance2)
        *near = i * 2;

      //if we need to jump to skip points (in case of deleted point,
      //because of self-intersection)
      if(points[next * 2] == DT_INVALID_COORDINATE)
      {
        next = (y2 == DT_INVALID_COORDINATE) ? start : (int)y2;
        continue;
      }
      if((y <= y2 && y > y1)
         || (y >= y2 && y < y1))
      {
        if(x1 > x)
          nb++;
      }

      if(next == start) break;
      i = next++;
      if(next >= points_count)
        next = start;
    }
    return (nb & 1) != 0;
  }
  return FALSE;
}

float dt_masks_drag_factor(dt_masks_form_gui_t *gui,
                           const int index,
                           const int k,
                           const gboolean border)
{
  // we need the reference points
  dt_masks_form_gui_points_t *gpt = g_list_nth_data(gui->points, index);

  if(!gpt) return 0.0f;

  const float *boundary = border ? gpt->border : gpt->points;
  const float xref = gpt->points[0];
  const float yref = gpt->points[1];
  const float rx = boundary[k * 2] - xref;
  const float ry = boundary[k * 2 + 1] - yref;
  const float deltax = gui->posx + gui->dx - xref;
  const float deltay = gui->posy + gui->dy - yref;

  // we remap dx, dy to the right values, as it will be used in next
  // movements
  gui->dx = xref - gui->posx;
  gui->dy = yref - gui->posy;

  const float r = dt_fast_hypotf(rx, ry);
  const float d = (rx * deltax + ry * deltay) / r;
  const float s = fmaxf(r > 0.0f ? (r + d) / r : 0.0f, 0.0f);

  return s;
}

float dt_masks_change_size(const gboolean up,
                           const float value,
                           const float min,
                           const float max)
{
  const float v =
    up
    ? value / 0.97f
    : value * 0.97f;

  return CLAMP(v, min, max);
}

float dt_masks_change_rotation(const gboolean up,
                               const float value,
                               const gboolean is_degree)
{
  const float step = 40.f;
  const float incr = is_degree ? 360.f / step : DT_2PI_F / step;
  const float max  = is_degree ? 360.0        : M_PI_F;
  const float v =
    up
    ? value + incr
    : value - incr;

  if(is_degree)
    return fmodf(v + max, max);
  else
  {
    return v > max ? v - (2.0f * max) : v;
  }
}

// allow to select a shape inside an iop
void dt_masks_select_form(dt_iop_module_t *module,
                          const dt_masks_form_t *sel)
{
  gboolean selection_changed = FALSE;

  if(sel)
  {
    if(sel->formid != darktable.develop->mask_form_selected_id)
    {
      darktable.develop->mask_form_selected_id = sel->formid;
      selection_changed = TRUE;
    }
    // clicking a shape on the canvas always selects it -- including
    // re-clicking the already-selected shape -- and never deselects; a
    // shape can only be deselected by clicking empty canvas or another
    // shape's own row/title in the panel.
  }
  else
  {
    if(darktable.develop->mask_form_selected_id != 0)
    {
      darktable.develop->mask_form_selected_id = 0;
      selection_changed = TRUE;
    }
  }
  if(selection_changed)
  {
    if(!module && darktable.develop->mask_form_selected_id == 0)
      module = dt_dev_gui_module();
    if(module)
    {
      if(module->masks_selection_changed)
        module->masks_selection_changed(module, darktable.develop->mask_form_selected_id);
      // mirror the canvas selection into the flexi mask list (highlight its row)
      dt_iop_gui_blend_masks_select_form(module, darktable.develop->mask_form_selected_id);
    }
  }
}

// draw a cross where the source position of a clone mask will be created
void dt_masks_draw_clone_source_pos(cairo_t *cr,
                                    const float zoom_scale,
                                    const float x,
                                    const float y)
{
  const float dx = 3.5f / zoom_scale;
  const float dy = 3.5f / zoom_scale;

  double dashed[] = { 4.0, 4.0 };
  dashed[0] /= zoom_scale;
  dashed[1] /= zoom_scale;

  cairo_set_dash(cr, dashed, 0, 0);
  const double lwidth = (dt_iop_canvas_not_sensitive(darktable.develop) ? 0.5 : 1.0) / zoom_scale;
  cairo_set_line_width(cr, 3.0 * lwidth);
  cairo_set_source_rgba(cr, .3, .3, .3, .8);

  cairo_move_to(cr, x + dx, y);
  cairo_line_to(cr, x - dx, y);
  cairo_move_to(cr, x, y + dy);
  cairo_line_to(cr, x, y - dy);
  cairo_stroke_preserve(cr);

  cairo_set_line_width(cr, lwidth);
  cairo_set_source_rgba(cr, .8, .8, .8, .8);
  cairo_stroke(cr);
}

// sets if the initial source position for a clone mask will be
// absolute or relative, based on mouse position and key state
void dt_masks_set_source_pos_initial_state(dt_masks_form_gui_t *gui,
                                           const uint32_t state,
                                           const float pzx,
                                           const float pzy)
{
  if(dt_modifier_is(state, GDK_SHIFT_MASK | GDK_CONTROL_MASK))
    gui->source_pos_type = DT_MASKS_SOURCE_POS_ABSOLUTE;
  else if(dt_modifier_is(state, GDK_SHIFT_MASK))
    gui->source_pos_type = DT_MASKS_SOURCE_POS_RELATIVE_TEMP;
  else
    dt_print(DT_DEBUG_ALWAYS,
             "[dt_masks_set_source_pos_initial_state] unknown state for setting masks position type");

  // both source types record an absolute position, for the relative
  // type, the first time is used the position is recorded, the second
  // time a relative position is calculated based on that one
  float wd, ht;
  dt_masks_get_image_size(&wd, &ht, NULL, NULL);
  gui->posx_source = pzx * wd;
  gui->posy_source = pzy * ht;
}

// set the initial source position value for a clone mask
void dt_masks_set_source_pos_initial_value(dt_masks_form_gui_t *gui,
                                           const int mask_type,
                                           dt_masks_form_t *form,
                                           const float pzx,
                                           const float pzy)
{
  float wd, ht, iwidth, iheight;
  dt_masks_get_image_size(&wd, &ht, &iwidth, &iheight);

  // if this is the first time the relative pos is used
  if(gui->source_pos_type == DT_MASKS_SOURCE_POS_RELATIVE_TEMP)
  {
    // if it has not been defined by the user, set some default
    if(gui->posx_source == -1.0f && gui->posy_source == -1.0f)
    {
      if(form->functions && form->functions->initial_source_pos)
      {
        form->functions->initial_source_pos(iwidth, iheight, &gui->posx_source, &gui->posy_source);
      }
      else
        dt_print(DT_DEBUG_ALWAYS, "[dt_masks_set_source_pos_initial_value]"
                 " unsupported masks type when calculating source position initial value\n");

      float pts[2] = { pzx * wd + gui->posx_source, pzy * ht + gui->posy_source };
      dt_dev_distort_backtransform(darktable.develop, pts, 1);

      form->source[0] = pts[0] / iwidth;
      form->source[1] = pts[1] / iheight;
    }
    else
    {
      // if a position was defined by the user, use the absolute value
      // the first time
      float pts[2] = { gui->posx_source, gui->posy_source };
      dt_dev_distort_backtransform(darktable.develop, pts, 1);

      form->source[0] = pts[0] / iwidth;
      form->source[1] = pts[1] / iheight;

      gui->posx_source = gui->posx_source - pzx * wd;
      gui->posy_source = gui->posy_source - pzy * ht;
    }

    gui->source_pos_type = DT_MASKS_SOURCE_POS_RELATIVE;
  }
  else if(gui->source_pos_type == DT_MASKS_SOURCE_POS_RELATIVE)
  {
    // original pos was already defined and relative value calculated,
    // just use it
    float pts[2] = { pzx * wd + gui->posx_source,
                     pzy * ht + gui->posy_source };
    dt_dev_distort_backtransform(darktable.develop, pts, 1);

    form->source[0] = pts[0] / iwidth;
    form->source[1] = pts[1] / iheight;
  }
  else if(gui->source_pos_type == DT_MASKS_SOURCE_POS_ABSOLUTE)
  {
    // an absolute position was defined by the user
    float pts_src[2] = { gui->posx_source, gui->posy_source };
    dt_dev_distort_backtransform(darktable.develop, pts_src, 1);

    form->source[0] = pts_src[0] / iwidth;
    form->source[1] = pts_src[1] / iheight;
  }
  else
    dt_print(DT_DEBUG_ALWAYS, "[dt_masks_set_source_pos_initial_value]"
             " unknown source position type\n");
}

// calculates the source position value for preview drawing, on cairo coordinates
void dt_masks_calculate_source_pos_value(const dt_masks_form_gui_t *gui,
                                         const int mask_type,
                                         const float initial_xpos,
                                         const float initial_ypos,
                                         const float xpos,
                                         const float ypos,
                                         float *px,
                                         float *py,
                                         const int adding)
{
  float wd, ht, iwidth, iheight;
  dt_masks_get_image_size(&wd, &ht, &iwidth, &iheight);

  float x = 0.0f, y = 0.0f;

  if(gui->source_pos_type == DT_MASKS_SOURCE_POS_RELATIVE)
  {
    x = xpos + gui->posx_source;
    y = ypos + gui->posy_source;
  }
  else if(gui->source_pos_type == DT_MASKS_SOURCE_POS_RELATIVE_TEMP)
  {
    if(gui->posx_source == -1.0f && gui->posy_source == -1.0f)
    {
#if 0 //TODO: replace individual cases with this generic one (will
      //require passing 'form' through multiple layers...)
      if(form->functions && form->functions->initial_source_pos)
      {
        form->functions->initial_source_pos(iwidth, iheight, &x, &y);
        x += xpos;
        y += ypos;
      }
#else
      if(mask_type & DT_MASKS_CIRCLE)
      {
        dt_masks_functions_circle.initial_source_pos(iwidth, iheight, &x, &y);
        x += xpos;
        y += ypos;
      }
      else if(mask_type & DT_MASKS_ELLIPSE)
      {
        dt_masks_functions_ellipse.initial_source_pos(iwidth, iheight, &x, &y);
        x += xpos;
        y += ypos;
      }
      else if(mask_type & DT_MASKS_PATH)
      {
        dt_masks_functions_path.initial_source_pos(iwidth, iheight, &x, &y);
        x += xpos;
        y += ypos;
      }
      else if(mask_type & DT_MASKS_BRUSH)
      {
        dt_masks_functions_brush.initial_source_pos(iwidth, iheight, &x, &y);
        x += xpos;
        y += ypos;
      }
#endif
      else
        dt_print(DT_DEBUG_ALWAYS, "[dt_masks_calculate_source_pos_value]"
                 " unsupported masks type when calculating source position value\n");
    }
    else
    {
      x = gui->posx_source;
      y = gui->posy_source;
    }
  }
  else if(gui->source_pos_type == DT_MASKS_SOURCE_POS_ABSOLUTE)
  {
    // if the user is actually adding the mask follow the cursor
    if(adding)
    {
      x = xpos + gui->posx_source - initial_xpos;
      y = ypos + gui->posy_source - initial_ypos;
    }
    else
    {
      // if not added yet set the start position
      x = gui->posx_source;
      y = gui->posy_source;
    }
  }
  else
    dt_print(DT_DEBUG_ALWAYS,
             "[dt_masks_calculate_source_pos_value]"
             " unknown source position type for setting source position value\n");

  *px = x;
  *py = y;
}

// shapes are drawn in the overlay color over a neutral edge, white round a dark
// color and black round a light one, so one of the two stays visible whatever
// is underneath. Not the color's own dark shade, as guides use: that is black
// at full contrast and vanishes over a dark picture
static void _masks_set_line_color(cairo_t *cr, const double alpha)
{
  dt_draw_set_color_overlay(cr, TRUE, alpha);
}

static void _masks_set_edge_color(cairo_t *cr, const double alpha)
{
  const double amt = 0.5 + darktable.gui->overlay_contrast * 0.5;
  const double lum = amt * (0.2126 * darktable.gui->overlay_red
                            + 0.7152 * darktable.gui->overlay_green
                            + 0.0722 * darktable.gui->overlay_blue);
  const double edge = lum < 0.5 ? 1.0 : 0.0;
  // the overlay contrast setting sets how far the two tones stand apart
  cairo_set_source_rgba(cr, edge, edge, edge,
                        alpha * (0.4 + 0.5 * darktable.gui->overlay_contrast));
}

void dt_masks_draw_anchor(cairo_t *cr,
                          const gboolean selected,
                          const float zoom_scale,
                          const float x,
                          const float y)
{
  const float anchor_size = DT_PIXEL_APPLY_DPI(selected ? 8.0f : 5.0f) / zoom_scale;

  cairo_set_dash(cr, NULL, 0, 0);
  _masks_set_line_color(cr, 0.8);
  cairo_rectangle(cr,
                  x - (anchor_size * 0.5f),
                  y - (anchor_size * 0.5f),
                  anchor_size,
                  anchor_size);
  cairo_fill_preserve(cr);
  const double lwidth = (dt_iop_canvas_not_sensitive(darktable.develop) ? 0.5 : 1.0) / zoom_scale;
  cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(selected ? 2.0 : 1.0) * lwidth);
  _masks_set_edge_color(cr, 1.0);
  cairo_stroke(cr);
}

void dt_masks_draw_ctrl(cairo_t *cr,
                        const float x,
                        const float y,
                        const float zoom_scale,
                        const gboolean selected)
{
  const float ctrl_size = DT_PIXEL_APPLY_DPI(selected ? 3.0f : 1.5f) / zoom_scale;

  cairo_arc(cr, x, y, ctrl_size, 0, 2.0 * M_PI);

  _masks_set_line_color(cr, 0.8);
  cairo_fill_preserve(cr);

  const double lwidth = (dt_iop_canvas_not_sensitive(darktable.develop) ? 0.5 : 1.0) / zoom_scale;
  cairo_set_line_width(cr, lwidth);
  _masks_set_edge_color(cr, 1.0);
  cairo_stroke(cr);
}

void dt_masks_draw_arrow(cairo_t *cr,
                         const float from_x,
                         const float from_y,
                         const float to_x,
                         const float to_y,
                         const float zoom_scale,
                         const gboolean touch_dest)
{
  const float dx = from_x - to_x;
  const float dy = from_y - to_y;
  const float arrow_size = DT_PIXEL_APPLY_DPI(24.0f);

  const float arrow_scale = arrow_size / sqrtf(3.f * zoom_scale);

  const gboolean draw_arrow = TRUE;

  float cangle = atanf(dx / dy);

  if(dy > 0)
    cangle = M_PI_2 - cangle;
  else
    cangle = -M_PI_2 - cangle;

  // move a bit away from the path
  const float x = to_x + (touch_dest
                          ? 0.f
                          : 5.f * cosf(cangle) / zoom_scale);

  const float y = to_y + (touch_dest
                          ? 0.f
                          : 5.f * sinf(cangle) / zoom_scale);

  cairo_move_to(cr, from_x, from_y); // start
  cairo_line_to(cr, x, y);           // end + a bit of space

  // no arrow when size too small
  if(draw_arrow)
  {
    // then draw to line for the arrow itself

    cairo_move_to(cr,
                  x + arrow_scale * cosf(cangle + (0.4)),
                  y + arrow_scale * sinf(cangle + (0.4)));

    cairo_line_to(cr, x, y);

    cairo_line_to(cr,
                  x + arrow_scale * cosf(cangle - (0.4)),
                  y + arrow_scale * sinf(cangle - (0.4)));
  }
}

void dt_masks_stroke_arrow(cairo_t *cr,
                           const dt_masks_form_gui_t *gui,
                           const int group,
                           const float zoom_scale)
{
  const double dashed[] = { 0, 0 };
  cairo_set_dash(cr, dashed, 0, 0);

  const double lwidth = (dt_iop_canvas_not_sensitive(darktable.develop) ? 0.5 : 1.0) / zoom_scale;
  if((gui->group_selected == group) && (gui->form_selected || gui->form_dragging))
    cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(2.5) * lwidth);
  else
    cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(1.5) * lwidth);

  _masks_set_edge_color(cr, 1.0);
  cairo_stroke_preserve(cr);

  if((gui->group_selected == group) && (gui->form_selected || gui->form_dragging))
    cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(1.0) * lwidth);
  else
    cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(0.5) * lwidth);

  _masks_set_line_color(cr, 0.8);
  cairo_stroke(cr);
}

void dt_masks_closest_point(const int count,
                            const int nb_ctrl,
                            const float *points,
                            const float px,
                            const float py,
                            float *x,
                            float *y)
{
  float dist = FLT_MAX;
  *x = px;
  *y = py;

  for(int i = nb_ctrl; i < count; i++)
  {
    const float dx = points[i * 2] - px;
    const float dy = points[i * 2 + 1] - py;

    const float d = sqf(dx*dx + dy*dy);
    if(d < dist)
    {
      *x = points[i * 2];
      *y = points[i * 2 + 1];
      dist = d;
    }
  }
}

void dt_masks_rotate_ctrl_points(dt_develop_t *dev,
                                 const float *const gpt_points,
                                 const int points_count,
                                 const int nb,
                                 const float cx,
                                 const float cy,
                                 const float cos_a,
                                 const float sin_a,
                                 const float iwidth,
                                 const float iheight,
                                 float *const out)
{
  // the control points are the first nb*3 (x,y) pairs of the display buffer
  const int nctrl = nb * 3;
  if(nctrl < 1 || points_count < nctrl)
    return;

  // rotate every control point around the screen pivot into a scratch buffer,
  // then back-transform the whole batch in one pipe traversal (cheaper and more
  // accurate than inverting the pipe per point)
  float *const scr = dt_alloc_align_float((size_t)nctrl * 2);
  if(!scr)
    return;

  for(int i = 0; i < nctrl; i++)
  {
    const float rx = gpt_points[i * 2] - cx;
    const float ry = gpt_points[i * 2 + 1] - cy;
    scr[i * 2] = cx + rx * cos_a - ry * sin_a;
    scr[i * 2 + 1] = cy + rx * sin_a + ry * cos_a;
  }

  dt_dev_distort_backtransform(dev, scr, nctrl);

  for(int i = 0; i < nctrl; i++)
  {
    out[i * 2] = scr[i * 2] / iwidth;
    out[i * 2 + 1] = scr[i * 2 + 1] / iheight;
  }

  dt_free_align(scr);
}

void dt_masks_line_stroke(cairo_t *cr,
                          const gboolean border,
                          const gboolean source,
                          const gboolean selected,
                          const float zoom_scale)
{
  // the colored line's width, and the edge added on each side of it
  const double size_border     = DT_PIXEL_APPLY_DPI(1.0);
  const double size_source     = DT_PIXEL_APPLY_DPI(1.5);
  const double size_mask       = DT_PIXEL_APPLY_DPI(1.25);
  const double edge_border     = DT_PIXEL_APPLY_DPI(0.75);
  const double edge_mask       = DT_PIXEL_APPLY_DPI(0.75);
  // a hovered or selected shape has to stand out from the ones at rest, in
  // weight as well as in opacity
  const double factor_selected = 2.0;
  const double edge_selected   = 1.5;

  double dashed[] = { DT_PIXEL_APPLY_DPI(4.0), DT_PIXEL_APPLY_DPI(4.0) };
  dashed[0] /= zoom_scale;
  dashed[1] /= zoom_scale;
  const int len = sizeof(dashed) / sizeof(dashed[0]);

  double dashed_restricted[] = { DT_PIXEL_APPLY_DPI(8.0), DT_PIXEL_APPLY_DPI(12.0) };
  dashed_restricted[0] /= zoom_scale;
  dashed_restricted[1] /= zoom_scale;

  const gboolean restricted = _masks_is_restricted_mode();

  const double lwidth = (dt_iop_canvas_not_sensitive(darktable.develop) ? 0.5 : 1.0) / zoom_scale;
  const double line_width =
    ((border ? size_border : (source ? size_source : size_mask))
     * (selected ? factor_selected : 1.0)) * lwidth;
  const double edge_width =
    (border ? edge_border : edge_mask) * (selected ? edge_selected : 1.0) * lwidth;

  // first the edge, as wide as the line plus an edge on each side. A border's
  // dashes are edged dash by dash, so it still reads as dashed. A clone source
  // is the negative of a shape, the two tones swapped, which keeps it apart
  // from the shape it copies to
  if(restricted && !border)
    _masks_set_edge_color(cr, 0.1);
  else if(source)
    _masks_set_line_color(cr, selected ? 1.0 : 0.6);
  else
    _masks_set_edge_color(cr, selected ? 1.0 : 0.6);

  cairo_set_dash(cr, dashed, border ? len : 0, 0);
  cairo_set_line_width(cr, line_width + 2.0 * edge_width);
  cairo_stroke_preserve(cr);

  // then the line itself, in the overlay color (the edge tone for a source)
  cairo_set_line_width(cr, line_width);

  if(restricted && !border)
  {
    cairo_set_dash(cr, dashed_restricted, len, 4);
    _masks_set_line_color(cr, 1.0);
  }
  else if(source)
    _masks_set_edge_color(cr, selected ? 1.0 : 0.6);
  else
    _masks_set_line_color(cr, selected ? 1.0 : 0.75);

  cairo_stroke(cr);
}

// stroke the outline points from..to, and back to from if close_path.
// they are about one image pixel apart, so a long brush or path has
// hundreds of thousands of them and one cairo stroke over all of them
// stalls the GUI thread for seconds. points closer than a screen pixel
// to the last one drawn are skipped, and the path is stroked in chunks
// so cairo can drop the ones outside the view cheaply. a chunk is a
// whole number of dash periods long (4+4 and 8+12 in
// dt_masks_line_stroke()), which keeps the dashes continuous across
// chunks.
void dt_masks_stroke_polyline(cairo_t *cr,
                              const float *const pts,
                              const int from,
                              const int to,
                              const gboolean close_path,
                              const gboolean border,
                              const gboolean source,
                              const gboolean selected,
                              const float zoom_scale)
{
  const float min_dist2 = 1.0f / (zoom_scale * zoom_scale);
  const float chunk_len = DT_PIXEL_APPLY_DPI(320.0f) / zoom_scale;
  const int end = close_path ? to + 1 : to;

  float last_x = pts[from * 2];
  float last_y = pts[from * 2 + 1];
  float len = 0.0f;
  cairo_move_to(cr, last_x, last_y);

  for(int i = from + 1; i <= end; i++)
  {
    const int k = i > to ? from : i;
    const float x = pts[k * 2];
    const float y = pts[k * 2 + 1];
    float dx = x - last_x;
    float dy = y - last_y;
    const float d2 = dx * dx + dy * dy;
    if(i < end && d2 < min_dist2) continue;

    float d = sqrtf(d2);
    while(len + d >= chunk_len)
    {
      const float t = (chunk_len - len) / d;
      last_x += t * dx;
      last_y += t * dy;
      cairo_line_to(cr, last_x, last_y);
      dt_masks_line_stroke(cr, border, source, selected, zoom_scale);
      cairo_move_to(cr, last_x, last_y);
      dx = x - last_x;
      dy = y - last_y;
      d -= chunk_len - len;
      len = 0.0f;
    }
    cairo_line_to(cr, x, y);
    len += d;
    last_x = x;
    last_y = y;
  }
  dt_masks_line_stroke(cr, border, source, selected, zoom_scale);
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
