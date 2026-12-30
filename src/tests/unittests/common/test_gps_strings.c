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
/*
 * cmocka unit tests for dt_util_latitude_str() and dt_util_longitude_str().
 */

#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#include <cmocka.h>

#include "common/utility.h"

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

static void _check(gchar *str, const char *expected)
{
  assert_non_null(str);
  assert_string_equal(str, expected);
  g_free(str);
}

static void test_latitude(void **state)
{
  _check(dt_util_latitude_str(37.7749f), "N 37° 46.494'");
  _check(dt_util_latitude_str(-0.5f), "S 00° 30.000'");
  // minutes that round up to 60 carry into the degrees
  _check(dt_util_latitude_str(48.999996f), "N 49° 00.000'");
  _check(dt_util_latitude_str(-48.999996f), "S 49° 00.000'");
  assert_null(dt_util_latitude_str(NAN));
}

static void test_longitude(void **state)
{
  _check(dt_util_longitude_str(122.4194f), "E 122° 25.164'");
  _check(dt_util_longitude_str(-8.999996f), "W 009° 00.000'");
  assert_null(dt_util_longitude_str(NAN));
}

int main(int argc, char *argv[])
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_latitude),
    cmocka_unit_test(test_longitude),
  };

  return cmocka_run_group_tests(tests, NULL, NULL);
}
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
