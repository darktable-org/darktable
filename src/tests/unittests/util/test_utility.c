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
 * cmocka tests for dt_util_strcase_ends_with_extension /
 * dt_util_strcase_extension_offset / dt_util_filename_add_sequence
 */
#include <limits.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>

#include <cmocka.h>

#include "common/utility.h"

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

static void test_ends_with_extension(void **state)
{
  assert_true(dt_util_strcase_ends_with_extension("name.jpg", "jpg"));
  assert_true(dt_util_strcase_ends_with_extension("name.JPG", "jpg"));
  assert_true(dt_util_strcase_ends_with_extension("name.JpG", "jpg"));
  assert_false(dt_util_strcase_ends_with_extension("name.png", "jpg"));
  assert_false(dt_util_strcase_ends_with_extension("namejpg", "jpg"));
  assert_false(dt_util_strcase_ends_with_extension(".jpg", "jpg")); // no basename before the dot
  assert_false(dt_util_strcase_ends_with_extension("jpg", "jpg")); // no dot at all
  assert_false(dt_util_strcase_ends_with_extension(NULL, "jpg"));
  assert_false(dt_util_strcase_ends_with_extension("name.jpg", NULL));
}

static void test_extension_offset(void **state)
{
  // no match: append point is end of string
  assert_int_equal(dt_util_strcase_extension_offset("name", "jpg"), strlen("name"));

  // match (any case): point is before ".ext", where "_01" goes
  // ("name.JPG" + unique -> "name_01.JPG", not "name.JPG_01.jpg")
  assert_int_equal(dt_util_strcase_extension_offset("name.jpg", "jpg"), strlen("name"));
  assert_int_equal(dt_util_strcase_extension_offset("name.JPG", "jpg"), strlen("name"));

  // different extension: treat as absent
  assert_int_equal(dt_util_strcase_extension_offset("name.png", "jpg"), strlen("name.png"));
}

static void _assert_add_sequence(const char *filename,
                                 const char *ext,
                                 const int seq,
                                 const char *expected)
{
  gchar *result = dt_util_filename_add_sequence(filename, ext, seq);
  assert_string_equal(result, expected);
  g_free(result);
}

static void test_filename_add_sequence(void **state)
{
  _assert_add_sequence("/tmp/name.jpg", "jpg", 1, "/tmp/name_01.jpg");

  // the extension keeps the case the pattern gave it: $(EXPORT.EXTENSION^^)
  // asked for "JPG", and a unique-filename retry must not undo that
  _assert_add_sequence("/tmp/name.JPG", "jpg", 1, "/tmp/name_01.JPG");
  _assert_add_sequence("/tmp/name.JpG", "jpg", 2, "/tmp/name_02.JpG");
  _assert_add_sequence("/tmp/name.JPG", "jpg", 123, "/tmp/name_123.JPG");

  // a different extension is part of the name, not replaced
  _assert_add_sequence("/tmp/name.png", "jpg", 1, "/tmp/name.png_01");

  // the copy format has an empty extension and the name ends with "."
  _assert_add_sequence("/tmp/name.", "", 1, "/tmp/name_01.");
}

int main(int argc, char *argv[])
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_ends_with_extension),
    cmocka_unit_test(test_extension_offset),
    cmocka_unit_test(test_filename_add_sequence),
  };

  return cmocka_run_group_tests(tests, NULL, NULL);
}
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
