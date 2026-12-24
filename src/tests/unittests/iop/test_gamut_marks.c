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

#include "develop/pixelpipe_hb.c"

#include "common/interpolation.h"

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

// what colorout marks in the fourth channel reaches the end of the pipe

#define SIZE 32
static const dt_iop_roi_t roi = { .width = SIZE, .height = SIZE, .scale = 1.0f };
static dt_develop_t dev;
static dt_dev_pixelpipe_t pipe_;
static float *input, *output;

static float _mark(const size_t k)
{
  return -(float)(k % 4);
}

// module on the pipe, with one of its choices and the opacity of its blending
static void _run(const char *op, const char *field, const int choice, const float opacity)
{
  dt_iop_module_t *module = dt_iop_get_module_from_list(dev.iop, op);
  assert_non_null(module);
  dt_dev_pixelpipe_iop_t *piece = dt_dev_distort_get_iop_pipe(&dev, &pipe_, module);
  assert_non_null(piece);
  *(int *)module->get_p(module->params, field) = choice;
  dt_develop_blend_params_t blend;
  memcpy(&blend, module->default_blendop_params, sizeof(blend));
  blend.blend_cst = DEVELOP_BLEND_CS_RGB_DISPLAY;
  blend.mask_mode = opacity < 100.f ? DEVELOP_MASK_ENABLED : DEVELOP_MASK_DISABLED;
  blend.opacity = opacity;
  module->enabled = piece->enabled = TRUE;
  dt_iop_commit_params(module, module->params, &blend, &pipe_, piece);
  piece->dsc_in = piece->dsc_out = pipe_.dsc;

  dt_develop_tiling_t tiling = { 0 };
  module->tiling_callback(module, piece, &roi, &roi, &tiling);
  dt_iop_buffer_dsc_t format = pipe_.dsc, *out_format = &pipe_.dsc;
  dt_pixelpipe_flow_t flow = 0;
  void *out = output;
  for(size_t k = 0; k < 4 * SIZE * SIZE; k++)
  {
    input[k] = k % 4 == 3 ? _mark(k / 4) : .1f + .8f * (k % 101) / 101.f;
    output[k] = -9.f;
  }
  assert_false(_pixelpipe_process_on_CPU(&pipe_, &dev, input, &format, &roi, &out, &out_format, &roi,
                                         module, piece, &tiling, &flow, 1));
  assert_int_equal(!!(flow & PIXELPIPE_FLOW_BLENDED_ON_CPU), opacity < 100.f);
}

static size_t _lost(void)
{
  size_t lost = 0;
  for(size_t k = 0; k < SIZE * SIZE; k++) lost += output[4 * k + 3] != _mark(k);
  return lost;
}

// random clips every channel, Floyd-Steinberg quantizes them, and blending
// writes the opacity
static void _modules(void **state)
{
  const int methods[] = { 0 /* random */, 3 /* Floyd-Steinberg 8-bit */, 5 /* auto */, 0x107 /* posterize */ };
  for(size_t i = 0; i < G_N_ELEMENTS(methods); i++)
    for(int blended = 0; blended < 2; blended++)
    {
      print_message("dither %d, %s\n", methods[i], blended ? "blended" : "alone");
      pipe_.gamut_margin = 0.0f;
      _run("dither", "dither_type", methods[i], blended ? 50.f : 100.f);
      assert_int_equal(_lost(), 0);
    }
}

// the opacity that a mask view shows is not replaced
static void _mask_view(void **state)
{
  pipe_.gamut_margin = 0.0f;
  pipe_.mask_display = DT_DEV_PIXELPIPE_DISPLAY_MASK;
  _run("dither", "dither_type", 0, 100.f);
  pipe_.mask_display = DT_DEV_PIXELPIPE_DISPLAY_NONE;
  assert_true(_lost() > 0);
}

// ahead of colorout the fourth channel is the module's own
static void _before_colorout(void **state)
{
  dt_iop_module_t *module = dt_iop_get_module_from_list(dev.iop, "dither");
  const int order = module->iop_order;
  module->iop_order = dt_ioppr_get_iop_order(dev.iop_order_list, "colorout", 0) - 1;
  _run("dither", "dither_type", 0, 100.f);
  module->iop_order = order;
  assert_true(_lost() > 0);
}

// scaling keeps the kind of a mark away from an edge, and invents none
static void _scaling(void **state)
{
  enum { IN = 200 };
  float *const in = dt_alloc_align_float(4 * IN * IN), *const out = dt_alloc_align_float(4 * 4 * IN * IN);
  const dt_iop_roi_t roi_in = { .width = IN, .height = IN, .scale = 1.f };
  for(int type = DT_INTERPOLATION_FIRST; type < DT_INTERPOLATION_LAST; type++)
    for(int step = 0; step < 3; step++)
    {
      const float scale = (const float[]){ .37f, .9f, 1.6f }[step];
      const dt_iop_roi_t roi_out = { .width = IN * scale, .height = IN * scale, .scale = scale };
      const dt_interpolation_t *const filter = dt_interpolation_new(type);
      for(int mark = DT_COLOR_TOO_SATURATED; mark < DT_COLOR_FITS; mark++)
      {
        // the left half is marked
        for(int k = 0; k < 4 * IN * IN; k++) in[k] = k % 4 == 3 && k / 4 % IN < IN / 2 ? mark : 0.f;
        dt_interpolation_resample(filter, out, &roi_out, in, &roi_in);
        const float reach = 4.f * MAX(scale, 1.f);
        for(int k = 0; k < roi_out.width * roi_out.height; k++)
        {
          const dt_color_fit_t fit = dt_color_fit_read(out[4 * k + 3]);
          const float edge = k % roi_out.width - IN / 2 * scale;
          assert_true(fit <= DT_COLOR_FITS && fit >= DT_COLOR_TOO_SATURATED);
          if(fabsf(edge) > reach) assert_int_equal(fit, edge < 0.f ? mark : DT_COLOR_FITS);
        }
      }
    }
  assert_int_equal(dt_color_fit_read(1.f), DT_COLOR_FITS);
  assert_int_equal(dt_color_fit_read(-3.8f), DT_COLOR_TOO_SATURATED);
  dt_free_align(in);
  dt_free_align(out);
}

// a new target peak keeps the results of the modules that do not aim at it
static void _target_peak_key(void **state)
{
  const char *aiming[] = { "sigmoid", "agx", "filmicrgb" };
  for(size_t i = 0; i < G_N_ELEMENTS(aiming); i++)
  {
    dt_iop_module_t *module = dt_iop_get_module_from_list(dev.iop, aiming[i]);
    assert_non_null(module);
    dt_dev_pixelpipe_iop_t *piece = dt_dev_distort_get_iop_pipe(&dev, &pipe_, module);
    assert_non_null(piece);
    const int position = g_list_index(pipe_.nodes, piece) + 1;
    const gboolean enabled = module->enabled;
    module->enabled = piece->enabled = TRUE;
    dt_hash_t before[2], with[2], blend[2];
    for(int k = 0; k < 2; k++)
    {
      pipe_.image_headroom = k ? 5.f : 1.f;
      before[k] = dt_dev_pixelpipe_cache_hash(&roi, &pipe_, position - 1);
      with[k] = dt_dev_pixelpipe_cache_hash(&roi, &pipe_, position);
      blend[k] = _bcache_hash(piece, &roi, position);
    }
    pipe_.image_headroom = 1.f;
    module->enabled = piece->enabled = enabled;
    assert_true(before[0] == before[1]);
    assert_true(with[0] != with[1]);
    assert_true(blend[0] != blend[1]);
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
  char *tmpdir = g_dir_make_tmp("darktable-gamut-marks-XXXXXX", NULL);
  if(!tmpdir) return 1;
  char *args[] = { "test_gamut_marks", "--library", ":memory:", "--configdir", tmpdir, "--cachedir", tmpdir,
                   "--datadir", GAMUT_MARKS_TEST_DATADIR, "--moduledir", GAMUT_MARKS_TEST_MODULEDIR,
                   "--conf", "opencl=FALSE", "-t", "2", NULL };
  int result = dt_init(G_N_ELEMENTS(args) - 1, args, FALSE, TRUE, NULL);
  if(result == 0)
  {
    dt_dev_init(&dev, FALSE);
    dev.iop = dt_iop_load_modules_ext(&dev, TRUE);
    dev.iop_order_list = dt_ioppr_get_iop_order_list(NO_IMGID, FALSE);
    dt_ioppr_resync_modules_order(&dev);
    input = dt_alloc_align_float(4 * SIZE * SIZE);
    output = dt_alloc_align_float(4 * SIZE * SIZE);
    dt_dev_pixelpipe_init_dummy(&pipe_, SIZE, SIZE);
    dt_dev_pixelpipe_set_input(&pipe_, &dev, input, SIZE, SIZE, 1.0f);
    dt_dev_pixelpipe_create_nodes(&pipe_, &dev);
    pipe_.dsc = (dt_iop_buffer_dsc_t){ .channels = 4, .datatype = TYPE_FLOAT, .cst = IOP_CS_RGB };

    const struct CMUnitTest tests[] = {
      cmocka_unit_test(_modules), cmocka_unit_test(_mask_view), cmocka_unit_test(_before_colorout),
      cmocka_unit_test(_scaling), cmocka_unit_test(_target_peak_key)
    };
    result = cmocka_run_group_tests(tests, NULL, NULL);
    dt_dev_pixelpipe_cleanup(&pipe_);
    dt_dev_cleanup(&dev);
    dt_free_align(input);
    dt_free_align(output);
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
