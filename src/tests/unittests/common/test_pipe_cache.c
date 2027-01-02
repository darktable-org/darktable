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

#include "common/darktable.h"
#include "develop/pixelpipe_hb.h"

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

#define LINE ((size_t)DT_MEGA)
#define FRACTION 64

static dt_dev_pixelpipe_t pipe_;

static void _get(const dt_hash_t hash, const gboolean important)
{
  void *data = NULL;
  dt_iop_buffer_dsc_t format = { 0 }, *dsc = &format;
  dt_dev_pixelpipe_cache_get(&pipe_, hash, LINE, &data, &dsc, NULL, important);
  assert_non_null(data);
}

// important lines are the last to go, but they do not lift the limit
static void _memory_limit(void **state)
{
  static int fractions[4] = { 1024, 1, 1, 1 };
  darktable.dtresources.fractions = fractions;
  darktable.dtresources.level = 0;
  darktable.dtresources.total_memory = 512lu * DT_MEGA;
  const size_t limit = dt_get_available_mem() / FRACTION;
  assert_int_equal(limit, 8 * LINE);

  assert_true(dt_dev_pixelpipe_cache_init(&pipe_, 64, 0, FRACTION));
  for(dt_hash_t k = 0; k < 30; k++) _get(1000 + k, k % 3 == 0);
  dt_dev_pixelpipe_cache_checkmem(&pipe_, FALSE);
  assert_int_equal(pipe_.cache.allmem, limit);
  assert_true(dt_dev_pixelpipe_cache_available(&pipe_, 1029, LINE));
  assert_true(dt_dev_pixelpipe_cache_available(&pipe_, 1027, LINE));
  assert_false(dt_dev_pixelpipe_cache_available(&pipe_, 1028, LINE));
  assert_false(dt_dev_pixelpipe_cache_available(&pipe_, 1000, LINE));

  // a slider that is dragged leaves only important lines
  for(dt_hash_t k = 0; k < 20; k++) _get(2000 + k, TRUE);
  dt_dev_pixelpipe_cache_checkmem(&pipe_, FALSE);
  assert_int_equal(pipe_.cache.allmem, limit);
  for(dt_hash_t k = 0; k < 20; k++)
    assert_int_equal(dt_dev_pixelpipe_cache_available(&pipe_, 2000 + k, LINE), k >= 12);
  dt_dev_pixelpipe_cache_cleanup(&pipe_);
}

int main(int argc, char *argv[])
{
  const struct CMUnitTest tests[] = { cmocka_unit_test(_memory_limit) };
  return cmocka_run_group_tests(tests, NULL, NULL);
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
