/* Copyright (C) 2026 darktable developers.
 * SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool dt_heif_gainmap_supported(void);

// both buffers are borrowed until the encoder returns, PQ is full-range Rec2020 RGB16
bool dt_heif_write_gainmap(const char *filename,
                           const float *sdr,
                           const uint16_t *pq,
                           float headroom,
                           int width,
                           int height,
                           int depth,
                           int quality,
                           bool display_p3,
                           const void *exif,
                           int exif_len,
                           const char *xmp);

#ifdef __cplusplus
}
#endif
