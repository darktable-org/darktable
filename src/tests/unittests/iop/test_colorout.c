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

#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <cmocka.h>
#include <glib/gstdio.h>

#include "iop/colorout.c"

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

static dt_develop_t dev;
static dt_iop_module_t module = { .op = "colorout", .dev = &dev };
static int device = DT_DEVICE_CPU;

#define COUNT 12
static const dt_iop_roi_t roi = { .width = 4, .height = 3, .scale = 1.0f };

// linear Rec2020, and what becomes of it in each output
static const struct { dt_aligned_pixel_t rgb; dt_color_fit_t srgb, pq, hlg; } patches[COUNT] = {
  { { 0.f, 0.f, 0.f, 0.f }, DT_COLOR_FITS, DT_COLOR_FITS, DT_COLOR_FITS },
  { { .18f, .18f, .18f, 0.f }, DT_COLOR_FITS, DT_COLOR_FITS, DT_COLOR_FITS },
  { { .999f, .999f, .999f, 0.f }, DT_COLOR_FITS, DT_COLOR_FITS, DT_COLOR_FITS },
  { { 1.05f, 1.05f, 1.05f, 0.f }, DT_COLOR_TOO_BRIGHT, DT_COLOR_FITS, DT_COLOR_FITS },
  { { 4.8f, 4.8f, 4.8f, 0.f }, DT_COLOR_TOO_BRIGHT, DT_COLOR_FITS, DT_COLOR_FITS },
  // 1000 nits is 4.93 times reference white
  { { 5.1f, 5.1f, 5.1f, 0.f }, DT_COLOR_TOO_BRIGHT, DT_COLOR_FITS, DT_COLOR_TOO_BRIGHT },
  { { 50.f, 50.f, 50.f, 0.f }, DT_COLOR_TOO_BRIGHT, DT_COLOR_TOO_BRIGHT, DT_COLOR_TOO_BRIGHT },
  // the green of Rec2020
  { { 0.f, .4f, 0.f, 0.f }, DT_COLOR_TOO_SATURATED, DT_COLOR_FITS, DT_COLOR_FITS },
  { { .3f, .25f, .2f, 0.f }, DT_COLOR_FITS, DT_COLOR_FITS, DT_COLOR_FITS },
  { { .2f, .3f, -.05f, 0.f }, DT_COLOR_TOO_SATURATED, DT_COLOR_TOO_SATURATED, DT_COLOR_TOO_SATURATED },
  { { -.02f, -.02f, -.02f, 0.f }, DT_COLOR_TOO_DARK, DT_COLOR_TOO_DARK, DT_COLOR_TOO_DARK },
  { { .5f, .5f, .5f, 0.f }, DT_COLOR_FITS, DT_COLOR_FITS, DT_COLOR_FITS }
};

static void _render_intent(const dt_colorspaces_color_profile_type_t type, const float peak,
                           const float margin, const dt_iop_color_intent_t intent,
                           dt_aligned_pixel_t *const out)
{
  dt_iop_colorout_params_t p = { .type = type, .intent = intent, .peak = peak };
  dt_dev_pixelpipe_t pipe = { .type = DT_DEV_PIXELPIPE_FULL, .devid = device, .icc = DT_COLOR_TARGET_NONE,
                              .proof = DT_PROOF_NONE, .gamut_margin = margin };
  dt_dev_pixelpipe_iop_t piece = { .pipe = &pipe, .module = &module, .colors = 4, .enabled = TRUE };
  init_pipe(&module, &pipe, &piece);
  assert_int_equal((uintptr_t)piece.data % _Alignof(dt_iop_colorout_data_t), 0);
  commit_params(&module, (dt_iop_params_t *)&p, &pipe, &piece);
  assert_int_equal(pipe.output_encoding.type, 0);
  assert_int_equal(pipe.colorout_encoding.type, type);

  dt_aligned_pixel_t lab[COUNT];
  const dt_iop_order_iccprofile_info_t *work =
    dt_ioppr_add_profile_info_to_list(&dev, DT_COLORSPACE_LIN_REC2020, "", DT_INTENT_RELATIVE_COLORIMETRIC);
  for(int k = 0; k < COUNT; k++)
  {
    dt_aligned_pixel_t xyz;
    dt_apply_transposed_color_matrix(patches[k].rgb, work->matrix_in_transposed, xyz);
    dt_XYZ_to_Lab(xyz, lab[k]);
    lab[k][3] = 0.0f;
  }
  // a cache line holds what an earlier run left
  for(int k = 0; k < COUNT; k++)
    for(int c = 0; c < 4; c++) out[k][c] = -3.f;
#ifdef HAVE_OPENCL
  if(device != DT_DEVICE_CPU)
  {
    assert_true(piece.process_cl_ready);
    cl_mem src = dt_opencl_copy_host_to_image(device, lab, roi.width, roi.height, 4 * sizeof(float));
    cl_mem dst = dt_opencl_alloc_device(device, roi.width, roi.height, 4 * sizeof(float));
    assert_non_null(src);
    assert_non_null(dst);
    assert_int_equal(process_cl(&module, &piece, src, dst, &roi, &roi), CL_SUCCESS);
    assert_int_equal(dt_opencl_copy_image_to_host(device, out, dst, roi.width, roi.height, 4 * sizeof(float)), CL_SUCCESS);
    dt_opencl_release_mem_object(src);
    dt_opencl_release_mem_object(dst);
  }
  else
#endif
    process(&module, &piece, lab, out, &roi, &roi);
  cleanup_pipe(&module, &pipe, &piece);
}

static void _render(const dt_colorspaces_color_profile_type_t type, const float peak,
                    const float margin, dt_aligned_pixel_t *const out)
{
  _render_intent(type, peak, margin, DT_INTENT_RELATIVE_COLORIMETRIC, out);
}

// the same colors are marked on both paths, and only by their light, which
// a transfer function does not change
static void _warning(void **state)
{
  dt_aligned_pixel_t srgb[COUNT], pq[COUNT], hlg[COUNT], linear[COUNT];
  _render(DT_COLORSPACE_SRGB, 203.f, 0.f, srgb);
  _render(DT_COLORSPACE_PQ_REC2020, 1000.f, 0.f, pq);
  _render(DT_COLORSPACE_HLG_REC2020, 1000.f, 0.f, hlg);
  _render(DT_COLORSPACE_LIN_REC2020, 203.f, 0.f, linear);
  for(int k = 0; k < COUNT; k++)
  {
    print_message("patch %d\n", k);
    assert_int_equal((int)srgb[k][3], patches[k].srgb);
    assert_int_equal((int)pq[k][3], patches[k].pq);
    assert_int_equal((int)hlg[k][3], patches[k].hlg);
    // a linear file holds any color
    assert_int_equal((int)linear[k][3], DT_COLOR_FITS);
    for(int c = 0; c < 3; c++) assert_float_equal(linear[k][c], patches[k].rgb[c], 2e-3f * MAX(1.f, patches[k].rgb[c]));
  }
}

// a warning only marks, and the target peak is not a limit
static void _marks_only(void **state)
{
  const dt_colorspaces_color_profile_type_t types[] = { DT_COLORSPACE_SRGB, DT_COLORSPACE_PQ_REC2020, DT_COLORSPACE_HLG_REC2020 };
  for(size_t i = 0; i < G_N_ELEMENTS(types); i++)
  {
    dt_aligned_pixel_t plain[COUNT], marked[COUNT], low[COUNT];
    _render(types[i], 1000.f, -1.f, plain);
    _render(types[i], 1000.f, 0.f, marked);
    _render(types[i], 300.f, 0.f, low);
    for(int k = 0; k < COUNT; k++)
    {
      assert_true(plain[k][3] == 0.f);
      assert_memory_equal(plain[k], marked[k], 3 * sizeof(float));
      assert_memory_equal(low[k], marked[k], sizeof(low[k]));
    }
  }
}

// a margin moves both ends of the signal inwards
static void _margin(void **state)
{
  dt_aligned_pixel_t out[COUNT];
  _render(DT_COLORSPACE_SRGB, 203.f, .05f, out);
  assert_int_equal((int)out[0][3], DT_COLOR_TOO_DARK);
  assert_int_equal((int)out[1][3], DT_COLOR_FITS);
  // sRGB signal .9996
  assert_int_equal((int)out[2][3], DT_COLOR_TOO_BRIGHT);
  assert_int_equal((int)out[11][3], DT_COLOR_FITS);
}

// a matrix profile has one conversion. old edits can hold any intent for it
static void _intents(void **state)
{
  dt_aligned_pixel_t relative[COUNT], other[COUNT];
  _render(DT_COLORSPACE_SRGB, 203.f, -1.f, relative);
  for(int intent = 0; intent < DT_INTENT_LAST; intent++)
  {
    _render_intent(DT_COLORSPACE_SRGB, 203.f, -1.f, intent, other);
    assert_memory_equal(relative, other, sizeof(relative));
  }
}

// littlecms writes no fourth channel
static void _forced_lcms(void **state)
{
  if(device != DT_DEVICE_CPU) skip();
  dt_conf_set_bool("plugins/lighttable/export/force_lcms2", TRUE);
  dt_aligned_pixel_t linear[COUNT];
  _render(DT_COLORSPACE_LIN_REC2020, 203.f, 0.f, linear);
  dt_conf_set_bool("plugins/lighttable/export/force_lcms2", FALSE);
  for(int k = 0; k < COUNT; k++) assert_true(linear[k][3] == 0.f);
}

// the overlay takes the working RGB, also of an image without a history
static void _sink_without_encoding(void **state)
{
  const dt_iop_colorout_params_t p = { .type = DT_COLORSPACE_SRGB, .peak = 203.f };
  dt_dev_pixelpipe_t pipe = { .type = DT_DEV_PIXELPIPE_FULL, .devid = device, .icc = DT_COLOR_TARGET_NONE,
                              .proof = DT_PROOF_NONE, .gamut_margin = -1.f,
                              .output.image.type = DT_COLORSPACE_NONE };
  dt_dev_pixelpipe_iop_t piece = { .pipe = &pipe, .module = &module, .colors = 4, .enabled = TRUE };
  init_pipe(&module, &pipe, &piece);
  commit_params(&module, (dt_iop_params_t *)&p, &pipe, &piece);
  assert_false(piece.enabled);
  cleanup_pipe(&module, &pipe, &piece);
}

static void _migration(void **state)
{
  typedef struct { int type; char filename[DT_IOP_COLOR_ICC_LEN]; int intent; } v5_t;
  const struct { int type; float peak; } cases[] = {
    { DT_COLORSPACE_SRGB, 203.f }, { DT_COLORSPACE_DISPLAY_P3, 203.f }, { DT_COLORSPACE_LIN_REC2020, 203.f },
    { DT_COLORSPACE_PQ_P3, 1000.f }, { DT_COLORSPACE_HLG_REC2020, 1000.f }
  };
  for(size_t i = 0; i < G_N_ELEMENTS(cases); i++)
  {
    const v5_t old = { .type = cases[i].type, .intent = DT_INTENT_SATURATION };
    void *params = NULL;
    int32_t size = 0;
    int version = 0;
    assert_int_equal(legacy_params(&module, &old, 5, &params, &size, &version), 0);
    assert_int_equal(size, sizeof(dt_iop_colorout_params_t));
    assert_int_equal(version, 6);
    const dt_iop_colorout_params_t *p = params;
    assert_int_equal(p->type, cases[i].type);
    assert_int_equal(p->intent, DT_INTENT_SATURATION);
    assert_true(p->peak == cases[i].peak);
    assert_false(p->bpc);
    free(params);
  }
}

static void _remove_directory(const char *path)
{
  GDir *dir = g_dir_open(path, 0, NULL);
  if(!dir) return;
  const char *name;
  while((name = g_dir_read_name(dir)))
  {
    g_autofree char *child = g_build_filename(path, name, NULL);
    if(g_file_test(child, G_FILE_TEST_IS_DIR)) _remove_directory(child);
    else g_unlink(child);
  }
  g_dir_close(dir);
  g_rmdir(path);
}

int main(int argc, char *argv[])
{
  const gboolean opencl = argc > 1 && !strcmp(argv[1], "--opencl");
  char *tmpdir = g_dir_make_tmp("darktable-colorout-XXXXXX", NULL);
  if(!tmpdir) return 1;
  char *args[] = { "test_colorout", "--library", ":memory:", "--configdir", tmpdir, "--cachedir", tmpdir,
                   "--datadir", COLOROUT_TEST_DATADIR, "--moduledir", COLOROUT_TEST_MODULEDIR,
                   "--conf", opencl ? "opencl=TRUE" : "opencl=FALSE", "--conf", "clplatform_other=TRUE",
                   "-t", "2", NULL };
  int result = dt_init(G_N_ELEMENTS(args) - 1, args, FALSE, FALSE, NULL);
  if(result == 0)
  {
    dt_iop_module_so_t so = { 0 };
    module.so = &so;
#ifdef HAVE_OPENCL
    if(opencl)
    {
      device = dt_opencl_lock_device(DT_DEV_PIXELPIPE_FULL);
      if(device != DT_DEVICE_CPU) init_global(&so);
      module.global_data = so.data;
    }
#endif
    const struct CMUnitTest tests[] = {
      cmocka_unit_test(_warning), cmocka_unit_test(_marks_only), cmocka_unit_test(_margin), cmocka_unit_test(_intents),
      cmocka_unit_test(_forced_lcms), cmocka_unit_test(_sink_without_encoding), cmocka_unit_test(_migration)
    };
    result = opencl && device == DT_DEVICE_CPU ? 77 : cmocka_run_group_tests(tests, NULL, NULL);
    for(GList *l = dev.allprofile_info; l; l = l->next) dt_ioppr_free_profile_info(l->data);
    g_list_free(dev.allprofile_info);
#ifdef HAVE_OPENCL
    if(device != DT_DEVICE_CPU)
    {
      cleanup_global(&so);
      dt_opencl_unlock_device(device);
    }
#endif
    dt_cleanup();
  }
  _remove_directory(tmpdir);
  g_free(tmpdir);
  return result;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
