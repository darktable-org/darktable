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
 * cmocka tests for the disk storage "create unique filename" option: an
 * export to a name that already exists gets "_01" before the extension,
 * with the extension spelled as the pattern gave it.
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <cmocka.h>

#include <glib.h>
#include <glib/gstdio.h>

#include "catalog_fixture.h"
#include "common/colorspaces.h"
#include "common/iop_profile.h"
#include "control/conf.h"
#include "imageio/imageio_module.h"

// value of plugins/imageio/storage/disk/overwrite for "create unique filename"
#define _ONCONFLICT_UNIQUEFILENAME 0

// export the test image once to pattern, as darktable-cli does
static void _export(const char *pattern)
{
  dt_conf_set_string("plugins/imageio/storage/disk/file_directory", pattern);
  dt_conf_set_int("plugins/imageio/storage/disk/overwrite", _ONCONFLICT_UNIQUEFILENAME);

  dt_imageio_module_storage_t *storage = dt_imageio_get_storage_by_name("disk");
  assert_non_null(storage);
  dt_imageio_module_format_t *format = dt_imageio_get_format_by_name("jpeg");
  assert_non_null(format);

  dt_imageio_module_data_t *sdata = storage->get_params(storage);
  assert_non_null(sdata);
  dt_imageio_module_data_t *fdata = format->get_params(format);
  assert_non_null(fdata);
  // small output: only the file name is checked
  fdata->max_width = 64;
  fdata->max_height = 64;
  fdata->style[0] = '\0';
  fdata->style_append = TRUE;

  dt_export_metadata_t metadata = { .flags = dt_lib_export_metadata_default_flags(),
                                    .list = NULL };
  dt_ioppr_set_thread_pq_peak_nits(0);

  const dt_imgid_t imgid = dt_test_catalog_image("mire1.cr2");
  assert_true(dt_is_valid_imgid(imgid));
  const int res = storage->store(storage, sdata, imgid, format, fdata, 1, 1,
                                 FALSE, FALSE, FALSE, 1.0, FALSE,
                                 DT_COLORSPACE_NONE, NULL, DT_INTENT_LAST, &metadata);
  assert_int_equal(res, 0);

  storage->free_params(storage, sdata);
  format->free_params(format, fdata);
}

// export twice to dir/name_pattern and check that dir then holds exactly
// first and second
static void _check_two_exports(const char *name_pattern,
                               const char *first,
                               const char *second)
{
  gchar *dir = g_dir_make_tmp("dt-export-unique-XXXXXX", NULL);
  assert_non_null(dir);
  gchar *pattern = g_build_filename(dir, name_pattern, NULL);

  _export(pattern);
  _export(pattern);

  int entries = 0;
  gboolean seen_first = FALSE, seen_second = FALSE;
  GDir *d = g_dir_open(dir, 0, NULL);
  assert_non_null(d);
  const char *name;
  while((name = g_dir_read_name(d)))
  {
    entries++;
    if(!g_strcmp0(name, first)) seen_first = TRUE;
    if(!g_strcmp0(name, second)) seen_second = TRUE;
    gchar *full = g_build_filename(dir, name, NULL);
    g_remove(full);
    g_free(full);
  }
  g_dir_close(d);
  g_rmdir(dir);
  g_free(pattern);
  g_free(dir);

  assert_int_equal(entries, 2);
  assert_true(seen_first);
  assert_true(seen_second);
}

// no extension in the pattern: disk storage appends ".jpg"
static void test_default_pattern(void **state)
{
  _check_two_exports("$(FILE.NAME)", "mire1.jpg", "mire1_01.jpg");
}

// the extension keeps the case the pattern gave it on a retry
static void test_extension_first_upper(void **state)
{
  _check_two_exports("$(FILE.NAME).$(EXPORT.EXTENSION^)", "mire1.Jpg", "mire1_01.Jpg");
}

static void test_extension_upper(void **state)
{
  _check_two_exports("$(FILE.NAME).$(EXPORT.EXTENSION^^)", "mire1.JPG", "mire1_01.JPG");
}

int main(int argc, char *argv[])
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_default_pattern),
    cmocka_unit_test(test_extension_first_upper),
    cmocka_unit_test(test_extension_upper),
  };

  return cmocka_run_group_tests(tests, dt_test_catalog_setup, dt_test_catalog_teardown);
}
