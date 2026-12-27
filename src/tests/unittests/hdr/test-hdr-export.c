/* Copyright (C) 2026 darktable developers.
 * SPDX-License-Identifier: GPL-3.0-or-later */

#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <cmocka.h>

#include "imageio/format/hdr_export.h"

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

static void test_output_depth(void **state)
{
  (void)state;
  const dt_colorspaces_color_profile_type_t types[] =
    { DT_COLORSPACE_PQ_REC2020, DT_COLORSPACE_PQ_P3, DT_COLORSPACE_HLG_REC2020, DT_COLORSPACE_HLG_P3 };
  for(size_t i = 0; i < G_N_ELEMENTS(types); i++)
  {
    assert_int_equal(dt_imageio_hdr_depth(types[i], 8), 10);
    assert_int_equal(dt_imageio_hdr_depth(types[i], 10), 10);
    assert_int_equal(dt_imageio_hdr_depth(types[i], 12), 12);
  }
  assert_int_equal(dt_imageio_hdr_depth(DT_COLORSPACE_SRGB, 8), 8);
  assert_int_equal(dt_imageio_hdr_depth(DT_COLORSPACE_DISPLAY_P3, 8), 8);
}

static void test_rgb_rows(void **state)
{
  (void)state;
  const float rgba[] = { NAN, 0.5f, INFINITY, 0.5f, -0.5f, 1.5f, 0.25f, 1.0f };
  const uint8_t expected[] = { 0, 128, 255, 42, 0, 255, 64, 42 };
  uint8_t rgb[8] = { 0, 0, 0, 42, 0, 0, 0, 42 };
  assert_true(dt_imageio_pack_rgb(rgba, rgb, 4, 1, 2, 8));
  assert_memory_equal(rgb, expected, sizeof(expected));

  const int depths[] = { 10, 12, 16 };
  for(size_t i = 0; i < G_N_ELEMENTS(depths); i++)
  {
    const int depth = depths[i];
    const unsigned int levels = 1u << depth;
    const uint16_t reference[] = { 0, levels / 2, levels - 1, 42, 0, levels - 1, levels / 4, 42 };
    uint16_t packed[8] = { 0, 0, 0, 42, 0, 0, 0, 42 };
    assert_true(dt_imageio_pack_rgb(rgba, (uint8_t *)packed, 8, 1, 2, depth));
    assert_memory_equal(packed, reference, sizeof(reference));
  }
}

static void test_invalid_rgb_buffers(void **state)
{
  (void)state;
  const float pixel[4] = { 0 };
  uint16_t rgb[4] = { 0 };
  uint8_t *bytes = (uint8_t *)rgb;
  assert_false(dt_imageio_pack_rgb(NULL, bytes, 8, 1, 1, 10));
  assert_false(dt_imageio_pack_rgb(pixel, NULL, 8, 1, 1, 10));
  assert_false(dt_imageio_pack_rgb(pixel, bytes, 4, 1, 1, 10));
  assert_false(dt_imageio_pack_rgb(pixel, bytes, 7, 1, 1, 10));
  assert_false(dt_imageio_pack_rgb(pixel, bytes + 1, 8, 1, 1, 10));
  assert_false(dt_imageio_pack_rgb(pixel, bytes, 8, 0, 1, 10));
  assert_false(dt_imageio_pack_rgb(pixel, bytes, 8, 1, 1, 9));
}

int main(int argc, char *argv[])
{
  darktable.num_openmp_threads = dt_get_num_procs();
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_output_depth),
    cmocka_unit_test(test_rgb_rows),
    cmocka_unit_test(test_invalid_rgb_buffers)
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
