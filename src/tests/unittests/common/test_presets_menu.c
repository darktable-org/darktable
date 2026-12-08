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
 * cmocka unit test for dt_gui_presets_update_label(): the menu label must
 * show the preset name verbatim, not as escaped markup.
 */

#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include <cmocka.h>

#include "gui/presets.h"

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

static void test_ampersand_not_escaped(void **state)
{
  gchar *label = dt_gui_presets_update_label("B&W");
  assert_string_equal(label, "update preset B&W");
  g_free(label);
}

static void test_markup_characters_verbatim(void **state)
{
  gchar *label = dt_gui_presets_update_label("a<b>&c");
  assert_string_equal(label, "update preset a<b>&c");
  g_free(label);
}

static void test_underscore_kept_visible(void **state)
{
  gchar *label = dt_gui_presets_update_label("my_preset");
  assert_string_equal(label, "update preset my__preset");
  g_free(label);
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_ampersand_not_escaped),
    cmocka_unit_test(test_markup_characters_verbatim),
    cmocka_unit_test(test_underscore_kept_visible),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
