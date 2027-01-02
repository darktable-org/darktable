/*
    This file is part of darktable,
    Copyright (C) 2016-2026 darktable developers.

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

#pragma once

#include "common/iop_profile.h"
#include "libs/colorpicker.h"

struct dt_iop_buffer_dsc_t;
struct dt_iop_roi_t;
enum dt_iop_colorspace_type_t;

typedef enum dt_pixelpipe_picker_source_t
{
  PIXELPIPE_PICKER_INPUT = 0,
  PIXELPIPE_PICKER_OUTPUT = 1
} dt_pixelpipe_picker_source_t;

void dt_color_picker_backtransform_box(dt_develop_t *dev,
                                       const int num,
                                       const float *in,
                                       float *out);
void dt_color_picker_transform_box(dt_develop_t *dev,
                                   const int num,
                                   const float *in,
                                   float *out,
                                   gboolean scale);
gboolean dt_color_picker_box(dt_iop_module_t *module,
                             const dt_iop_roi_t *roi,
                             const dt_colorpicker_sample_t *const sample,
                             dt_pixelpipe_picker_source_t picker_source,
                             int *box);
void dt_color_picker_helper(const struct dt_iop_buffer_dsc_t *dsc,
                            const float *const pixel,
                            const struct dt_iop_roi_t *roi,
                            const int *const box,
                            const gboolean denoise,
                            lib_colorpicker_stats pick,
                            const enum dt_iop_colorspace_type_t image_cst,
                            const enum dt_iop_colorspace_type_t picker_cst,
                            const dt_iop_order_iccprofile_info_t *const profile);

gboolean dt_color_picker_rgb_stats(const struct dt_iop_buffer_dsc_t *dsc,
                                   const float *const input,
                                   const dt_iop_roi_t *roi_in,
                                   const int *const box,
                                   dt_colorpicker_sample_t *sample,
                                   const dt_iop_order_iccprofile_info_t *const display_profile,
                                   const dt_iop_order_iccprofile_info_t *const scope_profile);

#ifdef HAVE_OPENCL
typedef struct dt_color_picker_cl_global_t
{
  int kernel_stats_4ch;
  int kernel_stats_mosaic;
} dt_color_picker_cl_global_t;

dt_color_picker_cl_global_t *dt_color_picker_init_cl_global(void);
void dt_color_picker_free_cl_global(dt_color_picker_cl_global_t *g);

// dt_color_picker_helper() for an image on the OpenCL device: the statistics
// are reduced there, and only they are read back. Returns FALSE, having set
// nothing, where it has no kernel for the conversion or the device fails.
gboolean dt_color_picker_helper_cl(const int devid,
                                   const struct dt_iop_buffer_dsc_t *dsc,
                                   cl_mem img,
                                   const struct dt_iop_roi_t *roi,
                                   const int *const box,
                                   const gboolean denoise,
                                   lib_colorpicker_stats pick,
                                   const enum dt_iop_colorspace_type_t image_cst,
                                   const enum dt_iop_colorspace_type_t picker_cst,
                                   const dt_iop_order_iccprofile_info_t *const profile);
#endif

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
