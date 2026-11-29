/*
    This file is part of darktable,
    copyright (c) 2021-2024 darktable developers.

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

#include "colorspace.h"
#include "common.h"

typedef enum dt_iop_channelmixer_rgb_version_t
{
  CHANNELMIXERRGB_V_1 = 0, // $DESCRIPTION: "version 1 (2020)"
  CHANNELMIXERRGB_V_2 = 1, // $DESCRIPTION: "version 2 (2021)"
  CHANNELMIXERRGB_V_3 = 2, // $DESCRIPTION: "version 3 (Apr 2021)"
} dt_iop_channelmixer_rgb_version_t;


typedef enum dt_adaptation_t
{
  DT_ADAPTATION_LINEAR_BRADFORD = 0, // $DESCRIPTION: "linear Bradford (ICC v4)"
  DT_ADAPTATION_CAT16           = 1, // $DESCRIPTION: "CAT16 (CIECAM16)"
  DT_ADAPTATION_FULL_BRADFORD   = 2, // $DESCRIPTION: "non-linear Bradford"
  DT_ADAPTATION_XYZ             = 3, // $DESCRIPTION: "XYZ "
  DT_ADAPTATION_RGB             = 4, // $DESCRIPTION: "none (bypass)"
  DT_ADAPTATION_LAST
} dt_adaptation_t;


#define TRUE 1
#define FALSE 0

static inline float sqf(const float x)
{
  return x * x;
}

static inline float euclidean_norm(const float4 input)
{
  return fmax(sqrt_refined(sqf(input.x) + sqf(input.y) + sqf(input.z)), NORM_MIN);
}

/* x * y + ... over the first three channels, summed left to right as
   scalar_product() on the CPU */
static inline float _scalar_product(const float4 a, const float4 b)
{
  return a.x * b.x + a.y * b.y + a.z * b.z;
}

static inline float4 gamut_mapping(const float4 input, const float compression, const int clip)
{
  // Get the sum XYZ
  const float sum = input.x + input.y + input.z;
  const float Y = input.y;

  float4 output;
  float4 xyY = {  sum > 0.0f ? fp32_div(input.x, sum) : (float)0.34567,
                  sum > 0.0f ? fp32_div(input.y, sum) : (float)0.35850,
                  Y,
                  0.0f };

  // Convert to uvY
  float4 uvY = dt_xyY_to_uvY(xyY);

  // Get the chromaticity difference with white point uv
  const float2 D50 = { 0.20915914598542354f, 0.488075320769787f };
  const float2 delta = D50 - uvY.xy;
  const float Delta = Y * (sqf(delta.x) + sqf(delta.y));

  // Compress chromaticity (move toward white point)
  // compression 1 is the default and must not go through pow()
  const float correction = (compression == 0.0f) ? 0.f
                         : (compression == 1.0f) ? Delta
                         : dtcl_pow(Delta, compression);

  // Ensure the correction does not bring our uyY vector the other side of D50
  // that would switch to the opposite color, so we clip at D50
  const float2 tmp = fma((float2)correction, delta, uvY.xy);

  uvY.xy = (uvY.xy > D50) ? fmax(tmp, D50)
                          : fmin(tmp, D50);

  // Convert back to xyY
  xyY = dt_uvY_to_xyY(uvY);

  // Clip upon request
  if(clip) xyY.xy = fmax(xyY.xy, 0.0f);

  // Check sanity of y
  // since we later divide by y, it can't be zero
  xyY.y = fmax(xyY.y, NORM_MIN);

  // Check sanity of x and y :
  // since Z = Y (1 - x - y) / y, if x + y >= 1, Z will be negative
  const float scale = xyY.x + xyY.y;
  const int sanitize = scale >= 1.f;
  xyY.x = sanitize ? fp32_div(xyY.x, scale) : xyY.x;
  xyY.y = sanitize ? fp32_div(xyY.y, scale) : xyY.y;

  // Convert back to XYZ
  output = dt_xyY_to_XYZ(xyY);
  return output;
}

static inline float4 luma_chroma(const float4 input, const float4 saturation, const float4 lightness,
                                 const dt_iop_channelmixer_rgb_version_t version)
{
  float4 output = input;

  // Compute euclidean norm
  float norm = euclidean_norm(input);
  const float avg = fmax((input.x + input.y + input.z) * DT_ONE_THIRD, NORM_MIN);

  if(norm > 0.f && avg > 0.f)
  {
    // Compute flat lightness adjustment
    const float mix = _scalar_product(input, lightness);

    // Compensate the norm to get color ratios (R, G, B) = (1, 1, 1) for grey (colorless) pixels.
    if(version == CHANNELMIXERRGB_V_3) norm *= INVERSE_SQRT_3;

    // Ratios
    output.x = fp32_div(input.x, norm);
    output.y = fp32_div(input.y, norm);
    output.z = fp32_div(input.z, norm);

    // Compute ratios and a flat colorfulness adjustment for the whole pixel
    float coeff_ratio = 0.f;

    if(version == CHANNELMIXERRGB_V_1)
    {
      coeff_ratio += sqf(1.0f - output.x) * saturation.x;
      coeff_ratio += sqf(1.0f - output.y) * saturation.y;
      coeff_ratio += sqf(1.0f - output.z) * saturation.z;
    }
    else
      coeff_ratio = _scalar_product(output, saturation) * DT_ONE_THIRD;

    // Adjust the RGB ratios with the pixel correction

    // if the ratio was already invalid (negative), we accept the result to be invalid too
    // otherwise bright saturated blues end up solid black
    output.x = fmax(dt_mix(output.x, 1.0f, coeff_ratio), (output.x < 0.0f) ? output.x : 0.0f);
    output.y = fmax(dt_mix(output.y, 1.0f, coeff_ratio), (output.y < 0.0f) ? output.y : 0.0f);
    output.z = fmax(dt_mix(output.z, 1.0f, coeff_ratio), (output.z < 0.0f) ? output.z : 0.0f);

    // The above interpolation between original pixel ratios and (1, 1, 1) might change the norm of the
    // ratios. Compensate for that.
    if(version == CHANNELMIXERRGB_V_3) norm = fp32_div(norm, euclidean_norm(output) * INVERSE_SQRT_3);

    // Apply colorfulness adjustment channel-wise and repack with lightness to get LMS back
    norm *= fmax(1.f + fp32_div(mix, avg), 0.f);
    output.x *= norm;
    output.y *= norm;
    output.z *= norm;
  }

  return output;
}

/* Rows of three times v, summed left to right as
   dt_apply_transposed_color_matrix() on the CPU */
static inline float4 _rows_product(const float4 v, const float4 r0, const float4 r1, const float4 r2)
{
  return (float4)(r0.x * v.x + r0.y * v.y + r0.z * v.z,
                  r1.x * v.x + r1.y * v.y + r1.z * v.z,
                  r2.x * v.x + r2.y * v.y + r2.z * v.z,
                  0.0f);
}

/* convert_any_XYZ_to_LMS() of chromatic_adaptation.h, pipeline RGB for
   DT_ADAPTATION_RGB */
static inline float4 _XYZ_to_LMS(const float4 XYZ, const dt_adaptation_t kind,
                                 constant const float *const XYZ_to_RGB)
{
  switch(kind)
  {
    case DT_ADAPTATION_FULL_BRADFORD:
    case DT_ADAPTATION_LINEAR_BRADFORD:
      return _rows_product(XYZ, (float4)( 0.8951f,  0.2664f, -0.1614f, 0.f),
                                (float4)(-0.7502f,  1.7135f,  0.0367f, 0.f),
                                (float4)( 0.0389f, -0.0685f,  1.0296f, 0.f));
    case DT_ADAPTATION_CAT16:
      return _rows_product(XYZ, (float4)( 0.401288f, 0.650173f, -0.051461f, 0.f),
                                (float4)(-0.250268f, 1.204414f,  0.045854f, 0.f),
                                (float4)(-0.002079f, 0.048952f,  0.953127f, 0.f));
    case DT_ADAPTATION_XYZ:
      return XYZ;
    case DT_ADAPTATION_RGB:
    case DT_ADAPTATION_LAST:
    default:
      return matrix_product_float4(XYZ, XYZ_to_RGB);
  }
}

/* convert_any_LMS_to_XYZ() of chromatic_adaptation.h, pipeline RGB for
   DT_ADAPTATION_RGB */
static inline float4 _LMS_to_XYZ(const float4 LMS, const dt_adaptation_t kind,
                                 constant const float *const RGB_to_XYZ)
{
  switch(kind)
  {
    case DT_ADAPTATION_FULL_BRADFORD:
    case DT_ADAPTATION_LINEAR_BRADFORD:
      return _rows_product(LMS, (float4)( 0.9870f, -0.1471f,  0.1600f, 0.f),
                                (float4)( 0.4323f,  0.5184f,  0.0493f, 0.f),
                                (float4)(-0.0085f,  0.0400f,  0.9685f, 0.f));
    case DT_ADAPTATION_CAT16:
      return _rows_product(LMS, (float4)( 1.862068f, -1.011255f,  0.149187f, 0.f),
                                (float4)( 0.38752f ,  0.621447f, -0.008974f, 0.f),
                                (float4)(-0.015841f, -0.034123f,  1.049964f, 0.f));
    case DT_ADAPTATION_XYZ:
      return LMS;
    case DT_ADAPTATION_RGB:
    case DT_ADAPTATION_LAST:
    default:
      return matrix_product_float4(LMS, RGB_to_XYZ);
  }
}

/* downscale_vector() and upscale_vector() of common/math.h */
static inline float4 _downscale(const float4 v, const float scaling)
{
  const float d = (scaling > NORM_MIN) ? scaling + NORM_MIN : NORM_MIN;
  return (float4)(fp32_div(v.x, d), fp32_div(v.y, d), fp32_div(v.z, d), v.w);
}

static inline float4 _upscale(const float4 v, const float scaling)
{
  const float m = (scaling > NORM_MIN) ? scaling + NORM_MIN : NORM_MIN;
  return (float4)(v.x * m, v.y * m, v.z * m, v.w);
}

/* bradford_adapt_D50(), CAT16_adapt_D50() with full adaptation and
   XYZ_adapt_D50() of chromatic_adaptation.h */
static inline float4 _bradford_adapt(const float4 lms, const float4 illuminant,
                                     const float p, const int full)
{
  const float4 D50 = { 0.996078f, 1.020646f, 0.818155f, 0.f };
  float4 temp = { fp32_div(lms.x, illuminant.x), fp32_div(lms.y, illuminant.y),
                  fp32_div(lms.z, illuminant.z), 0.f };
  if(full) temp.z = (temp.z > 0.f) ? dtcl_pow(temp.z, p) : temp.z;
  return (float4)(D50.x * temp.x, D50.y * temp.y, D50.z * temp.z, 0.f);
}

static inline float4 _CAT16_adapt(const float4 lms, const float4 illuminant)
{
  const float4 D50 = { 0.994535f, 1.000997f, 0.833036f, 0.f };
  return (float4)(fp32_div(lms.x * D50.x, illuminant.x), fp32_div(lms.y * D50.y, illuminant.y),
                  fp32_div(lms.z * D50.z, illuminant.z), 0.f);
}

static inline float4 _XYZ_adapt(const float4 lms, const float4 illuminant)
{
  const float4 D50 = { 0.9642119944211994f, 1.0f, 0.8251882845188288f, 0.f };
  return (float4)(fp32_div(lms.x * D50.x, illuminant.x), fp32_div(lms.y * D50.y, illuminant.y),
                  fp32_div(lms.z * D50.z, illuminant.z), 0.f);
}

/* One pixel of _loop_switch() in channelmixerrgb.c, operation for operation.
   RGB_to_LMS and MIX_to_XYZ come from _adaptation_matrices(). */
static inline float4 _channelmixer(const float4 pix_in,
                                   const dt_adaptation_t kind,
                                   constant const float *const RGB_to_XYZ,
                                   constant const float *const XYZ_to_RGB,
                                   constant const float *const RGB_to_LMS,
                                   constant const float *const MIX_to_XYZ,
                                   const float4 illuminant,
                                   const float4 saturation,
                                   const float4 lightness,
                                   const float4 grey,
                                   const float p, const float gamut, const int clip,
                                   const int apply_grey,
                                   const dt_iop_channelmixer_rgb_version_t version)
{
  const float4 RGB = fmax(pix_in, clip ? 0.0f : -FLT_MAX);

  /* WE START IN PIPELINE RGB */
  float4 LMS;
  switch(kind)
  {
    case DT_ADAPTATION_FULL_BRADFORD:
    {
      const float4 XYZ = matrix_product_float4(RGB, RGB_to_XYZ);
      const float Y = XYZ.y;
      LMS = _XYZ_to_LMS(XYZ, kind, XYZ_to_RGB);
      LMS = _upscale(_bradford_adapt(_downscale(LMS, Y), illuminant, p, TRUE), Y);
      break;
    }
    case DT_ADAPTATION_LINEAR_BRADFORD:
      LMS = _bradford_adapt(matrix_product_float4(RGB, RGB_to_LMS), illuminant, p, FALSE);
      break;
    case DT_ADAPTATION_CAT16:
      LMS = _CAT16_adapt(matrix_product_float4(RGB, RGB_to_LMS), illuminant);
      break;
    case DT_ADAPTATION_XYZ:
      LMS = _XYZ_adapt(matrix_product_float4(RGB, RGB_to_XYZ), illuminant);
      break;
    case DT_ADAPTATION_RGB:
    case DT_ADAPTATION_LAST:
    default:
      LMS = RGB;
      break;
  }

  // Compute the 3D mix - this is a rotation + homothety of the vector base
  float4 XYZ = matrix_product_float4(LMS, MIX_to_XYZ);

  /* FROM HERE WE ARE MANDATORILY IN XYZ */

  // Gamut mapping happens in XYZ space no matter what
  if(clip) XYZ = fmax(XYZ, 0.0f);
  XYZ = gamut_mapping(XYZ, gamut, clip);

  // convert to LMS, XYZ or pipeline RGB
  LMS = _XYZ_to_LMS(XYZ, kind, XYZ_to_RGB);

  /* FROM HERE WE ARE IN LMS, XYZ OR PIPELINE RGB depending on user param */

  // Clip in LMS
  if(clip) LMS = fmax(LMS, 0.0f);

  // Apply lightness / saturation adjustment
  LMS = luma_chroma(LMS, saturation, lightness, version);

  // Clip in LMS
  if(clip) LMS = fmax(LMS, 0.0f);

  float4 out;
  if(apply_grey)
  {
    // Turn LMS, XYZ or pipeline RGB into monochrome
    const float grey_mix = fmax(_scalar_product(LMS, grey), 0.0f);
    out = (float4)(grey_mix, grey_mix, grey_mix, 0.0f);
  }
  else
  {
    // Convert back to XYZ
    XYZ = _LMS_to_XYZ(LMS, kind, RGB_to_XYZ);

    /* FROM HERE WE ARE MANDATORILY IN XYZ */

    // Clip in XYZ
    if(clip) XYZ = fmax(XYZ, 0.0f);

    // Convert back to RGB
    out = matrix_product_float4(XYZ, XYZ_to_RGB);

    if(clip) out = fmax(out, 0.f);
  }
  out.w = pix_in.w; // alpha mask
  return out;
}

/* One kernel per adaptation, so the switches in _channelmixer() resolve at
   compile time. */
#define CHANNELMIXERRGB_KERNEL(name, kind)                                                   \
kernel void                                                                                  \
name(read_only image2d_t in, write_only image2d_t out,                                       \
     const int width, const int height,                                                      \
     constant const float *const RGB_to_XYZ,                                                 \
     constant const float *const XYZ_to_RGB,                                                 \
     constant const float *const RGB_to_LMS,                                                 \
     constant const float *const MIX_to_XYZ,                                                 \
     const float4 illuminant,                                                                \
     const float4 saturation,                                                                \
     const float4 lightness,                                                                 \
     const float4 grey,                                                                      \
     const float p, const float gamut, const int clip, const int apply_grey,                 \
     const dt_iop_channelmixer_rgb_version_t version)                                        \
{                                                                                            \
  const int x = get_global_id(0);                                                            \
  const int y = get_global_id(1);                                                            \
  if(x >= width || y >= height) return;                                                      \
  write_imagef(out, (int2)(x, y),                                                            \
               _channelmixer(Areadpixel(in, x, y), kind, RGB_to_XYZ, XYZ_to_RGB,             \
                             RGB_to_LMS, MIX_to_XYZ, illuminant, saturation, lightness,      \
                             grey, p, gamut, clip, apply_grey, version));                    \
}

CHANNELMIXERRGB_KERNEL(channelmixerrgb_CAT16, DT_ADAPTATION_CAT16)
CHANNELMIXERRGB_KERNEL(channelmixerrgb_bradford_linear, DT_ADAPTATION_LINEAR_BRADFORD)
CHANNELMIXERRGB_KERNEL(channelmixerrgb_bradford_full, DT_ADAPTATION_FULL_BRADFORD)
CHANNELMIXERRGB_KERNEL(channelmixerrgb_XYZ, DT_ADAPTATION_XYZ)
CHANNELMIXERRGB_KERNEL(channelmixerrgb_RGB, DT_ADAPTATION_RGB)
