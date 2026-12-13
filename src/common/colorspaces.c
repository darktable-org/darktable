/*
    This file is part of darktable,
    Copyright (C) 2010-2026 darktable developers.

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

#include "common/colorspaces_inline_conversions.h"
#include "common/colorspaces.h"
#include "common/hdr-transfer.h"
#include "common/iop_profile.h"
#include "common/colormatrices.c"
#include "common/darktable.h"
#include "common/debug.h"
#include "common/dttypes.h"
#include "common/file_location.h"
#include "common/math.h"
#include "common/matrices.h"
#include "common/printprof.h"
#include "common/utility.h"
#include "control/conf.h"
#include "control/control.h"
#include "develop/imageop.h"
#include "imageio/imageio_common.h"

#include <lcms2.h>
#include <strings.h>

#ifdef USE_COLORDGTK
#include "colord-gtk.h"
#endif

#ifdef _WIN32
#include <dwmapi.h>
#include <gdk/gdkwin32.h>
#include <icm.h>
#endif

static const cmsCIEXYZ d65 = {0.95045471, 1.00000000, 1.08905029};

//D60
//static const cmsCIExyY d60 = {0.32168, 0.33767, 1.0};

// D65:
static const cmsCIExyYTRIPLE sRGB_Primaries = {
  {0.6400, 0.3300, 1.0}, // red
  {0.3000, 0.6000, 1.0}, // green
  {0.1500, 0.0600, 1.0}  // blue
};

// D65:
static const cmsCIExyYTRIPLE Rec2020_Primaries = {
  {0.7080, 0.2920, 1.0}, // red
  {0.1700, 0.7970, 1.0}, // green
  {0.1310, 0.0460, 1.0}  // blue
};

// D65:
static const cmsCIExyYTRIPLE Rec709_Primaries = {
  {0.6400, 0.3300, 1.0}, // red
  {0.3000, 0.6000, 1.0}, // green
  {0.1500, 0.0600, 1.0}  // blue
};

// D65:
static const cmsCIExyYTRIPLE Adobe_Primaries = {
  {0.6400, 0.3300, 1.0}, // red
  {0.2100, 0.7100, 1.0}, // green
  {0.1500, 0.0600, 1.0}  // blue
};

// D65:
static const cmsCIExyYTRIPLE P3_Primaries = {
  {0.680, 0.320, 1.0}, // red
  {0.265, 0.690, 1.0}, // green
  {0.150, 0.060, 1.0}  // blue
};

// https://en.wikipedia.org/wiki/ProPhoto_RGB_color_space
// D50:
static const cmsCIExyYTRIPLE ProPhoto_Primaries = {
  /*       x,        y,       Y */
  { 0.734699, 0.265301, 1.0000 }, /* red   */
  { 0.159597, 0.840403, 1.0000 }, /* green */
  { 0.036598, 0.000105, 1.0000 }, /* blue  */
};

cmsCIEXYZTRIPLE Rec709_Primaries_Prequantized;

static const dt_colorspaces_color_profile_t *_get_profile
  (dt_colorspaces_t *self,
   dt_colorspaces_color_profile_type_t type,
   const char *filename,
   dt_colorspaces_profile_direction_t direction);

static int _colorspaces_get_matrix_from_profile(cmsHPROFILE prof,
                                                dt_colormatrix_t matrix,
                                                float *lutr,
                                                float *lutg,
                                                float *lutb,
                                                const int lutsize,
                                                const int input)
{
  // create an OpenCL processable matrix + tone curves from an cmsHPROFILE:
  // NOTE: may be invoked with matrix and LUT pointers set to null to find
  // out if the profile can be created at all.

  // check this first:
  if(!prof || !cmsIsMatrixShaper(prof)) return 1;

  // there are some profiles that contain both a color LUT for some specific
  // intent and a generic matrix. in some cases the matrix might be
  // deliberately wrong with swapped blue and red channels in order to easily
  // detect if a color managed software is applying the LUT or the matrix.
  // thus, if this profile contains LUT for any intent, it might also contain
  // swapped matrix, so the only right way to handle it is to let LCMS apply it.
  const int UsedDirection = input ? LCMS_USED_AS_INPUT : LCMS_USED_AS_OUTPUT;

  if(cmsIsCLUT(prof, INTENT_PERCEPTUAL, UsedDirection)
     || cmsIsCLUT(prof, INTENT_RELATIVE_COLORIMETRIC, UsedDirection)
     || cmsIsCLUT(prof, INTENT_ABSOLUTE_COLORIMETRIC, UsedDirection)
     || cmsIsCLUT(prof, INTENT_SATURATION, UsedDirection))
    return 1;

  cmsToneCurve *red_curve = cmsReadTag(prof, cmsSigRedTRCTag);
  cmsToneCurve *green_curve = cmsReadTag(prof, cmsSigGreenTRCTag);
  cmsToneCurve *blue_curve = cmsReadTag(prof, cmsSigBlueTRCTag);

  cmsCIEXYZ *red_color = cmsReadTag(prof, cmsSigRedColorantTag);
  cmsCIEXYZ *green_color = cmsReadTag(prof, cmsSigGreenColorantTag);
  cmsCIEXYZ *blue_color = cmsReadTag(prof, cmsSigBlueColorantTag);

  if(!red_curve
     || !green_curve
     || !blue_curve
     || !red_color
     || !green_color
     || !blue_color)
    return 2;

  dt_colormatrix_t matrix_tmp = { { red_color->X, green_color->X, blue_color->X },
                                  { red_color->Y, green_color->Y, blue_color->Y },
                                  { red_color->Z, green_color->Z,  blue_color->Z } };

  // some camera ICC profiles claim to have color locations for red,
  // green and blue base colors defined, but in fact these are all set
  // to zero. we catch this case here.
  float sum = 0.0f;
  for(int k1 = 0; k1 < 3; k1++)
    for(int k2 = 0; k2 < 3; k2++)
      sum += matrix_tmp[k1][k2];
  if(sum == 0.0f) return 3;

  if(input && lutr && lutg && lutb)
  {
    // mark as linear, if they are:
    if(cmsIsToneCurveLinear(red_curve))
      lutr[0] = -1.0f;
    else
      for(int k = 0; k < lutsize; k++)
        lutr[k] = cmsEvalToneCurveFloat(red_curve, k / (lutsize - 1.0f));
    if(cmsIsToneCurveLinear(green_curve))
      lutg[0] = -1.0f;
    else
      for(int k = 0; k < lutsize; k++)
        lutg[k] = cmsEvalToneCurveFloat(green_curve, k / (lutsize - 1.0f));
    if(cmsIsToneCurveLinear(blue_curve))
      lutb[0] = -1.0f;
    else
      for(int k = 0; k < lutsize; k++)
        lutb[k] = cmsEvalToneCurveFloat(blue_curve, k / (lutsize - 1.0f));
  }
  else
  {
    // invert profile->XYZ matrix for output profiles
    dt_colormatrix_t tmp;
    memcpy(tmp, matrix_tmp, sizeof(dt_colormatrix_t));
    if(mat3SSEinv(matrix_tmp, tmp))
      return 3;
    // also need to reverse gamma, to apply reverse before matrix multiplication:
    cmsToneCurve *rev_red = cmsReverseToneCurveEx(0x8000, red_curve);
    cmsToneCurve *rev_green = cmsReverseToneCurveEx(0x8000, green_curve);
    cmsToneCurve *rev_blue = cmsReverseToneCurveEx(0x8000, blue_curve);
    if(!rev_red || !rev_green || !rev_blue)
    {
      cmsFreeToneCurve(rev_red);
      cmsFreeToneCurve(rev_green);
      cmsFreeToneCurve(rev_blue);
      return 4;
    }

    if(lutr && lutg && lutb)
    {
      // pass on tonecurves, in case lutsize > 0:
      if(cmsIsToneCurveLinear(red_curve))
        lutr[0] = -1.0f;
      else
        for(int k = 0; k < lutsize; k++)
          lutr[k] = cmsEvalToneCurveFloat(rev_red, k / (lutsize - 1.0f));
      if(cmsIsToneCurveLinear(green_curve))
        lutg[0] = -1.0f;
      else
        for(int k = 0; k < lutsize; k++)
          lutg[k] = cmsEvalToneCurveFloat(rev_green, k / (lutsize - 1.0f));
      if(cmsIsToneCurveLinear(blue_curve))
        lutb[0] = -1.0f;
      else
        for(int k = 0; k < lutsize; k++)
          lutb[k] = cmsEvalToneCurveFloat(rev_blue, k / (lutsize - 1.0f));
    }

    cmsFreeToneCurve(rev_red);
    cmsFreeToneCurve(rev_green);
    cmsFreeToneCurve(rev_blue);
  }

  if(matrix)
    memcpy(matrix, matrix_tmp, sizeof(dt_colormatrix_t));

  return 0;
}

int dt_colorspaces_get_matrix_from_input_profile(cmsHPROFILE prof,
                                                 dt_colormatrix_t matrix,
                                                 float *lutr,
                                                 float *lutg,
                                                 float *lutb,
                                                 const int lutsize)
{
  return _colorspaces_get_matrix_from_profile(prof, matrix, lutr, lutg, lutb, lutsize, 1);
}

int dt_colorspaces_get_matrix_from_output_profile(cmsHPROFILE prof,
                                                  dt_colormatrix_t matrix,
                                                  float *lutr,
                                                  float *lutg,
                                                  float *lutb,
                                                  const int lutsize)
{
  return _colorspaces_get_matrix_from_profile(prof, matrix, lutr, lutg, lutb, lutsize, 0);
}

static cmsHPROFILE _colorspaces_create_lab_profile()
{
  return cmsCreateLab4Profile(cmsD50_xyY());
}

static void _compute_prequantized_primaries(const cmsCIExyY* whitepoint,
                                            const cmsCIExyYTRIPLE* primaries,
                                            cmsCIEXYZTRIPLE *primaries_prequantized)
{
  cmsHPROFILE profile = cmsCreateRGBProfile(whitepoint, primaries, NULL);

  cmsCIEXYZ *R = cmsReadTag(profile, cmsSigRedColorantTag);
  cmsCIEXYZ *G = cmsReadTag(profile, cmsSigGreenColorantTag);
  cmsCIEXYZ *B = cmsReadTag(profile, cmsSigBlueColorantTag);

  primaries_prequantized->Red.X   = (double)R->X;
  primaries_prequantized->Red.Y   = (double)R->Y;
  primaries_prequantized->Red.Z   = (double)R->Z;

  primaries_prequantized->Green.X = (double)G->X;
  primaries_prequantized->Green.Y = (double)G->Y;
  primaries_prequantized->Green.Z = (double)G->Z;

  primaries_prequantized->Blue.X  = (double)B->X;
  primaries_prequantized->Blue.Y  = (double)B->Y;
  primaries_prequantized->Blue.Z  = (double)B->Z;

  cmsCloseProfile(profile);
}

static cmsHPROFILE _create_lcms_profile(const char *desc,
                                        const char *dmdd,
                                        const cmsCIExyY *whitepoint,
                                        const cmsCIExyYTRIPLE *primaries,
                                        cmsToneCurve *trc,
#if LCMS_VERSION >= 2140
                                        const cmsVideoSignalType *cicp,
#else
                                        const void *cicp,
#endif
                                        const gboolean v2)
{
  cmsMLU *mlu1 = cmsMLUalloc(NULL, 1);
  cmsMLU *mlu2 = cmsMLUalloc(NULL, 1);
  cmsMLU *mlu3 = cmsMLUalloc(NULL, 1);
  cmsMLU *mlu4 = cmsMLUalloc(NULL, 1);

  cmsToneCurve *out_curves[3] = { trc, trc, trc };
  cmsHPROFILE profile = cmsCreateRGBProfile(whitepoint, primaries, out_curves);

  if(v2) cmsSetProfileVersion(profile, 2.4);
#if LCMS_VERSION >= 2140
  else if(cicp)
    cmsWriteTag(profile, cmsSigcicpTag, cicp);
#else
  (void)cicp;
#endif

  cmsSetHeaderFlags(profile, cmsEmbeddedProfileTrue);

  cmsMLUsetASCII(mlu1, "en", "US", "Public Domain");
  cmsWriteTag(profile, cmsSigCopyrightTag, mlu1);

  cmsMLUsetASCII(mlu2, "en", "US", desc);
  cmsWriteTag(profile, cmsSigProfileDescriptionTag, mlu2);

  cmsMLUsetASCII(mlu3, "en", "US", dmdd);
  cmsWriteTag(profile, cmsSigDeviceModelDescTag, mlu3);

  cmsMLUsetASCII(mlu4, "en", "US", "darktable");
  cmsWriteTag(profile, cmsSigDeviceMfgDescTag, mlu4);

  cmsMLUfree(mlu1);
  cmsMLUfree(mlu2);
  cmsMLUfree(mlu3);
  cmsMLUfree(mlu4);

  return profile;
}

// https://www.itu.int/dms_pubrec/itu-r/rec/bt/R-REC-BT.2100-2-201807-I!!PDF-F.pdf
// Perceptual Quantization / SMPTE standard ST.2084
static double _PQ_fct(double x)
{
  static const double M1 = 2610.0 / 16384.0;
  static const double M2 = (2523.0 / 4096.0) * 128.0;
  static const double C1 = 3424.0 / 4096.0;
  static const double C2 = (2413.0 / 4096.0) * 32.0;
  static const double C3 = (2392.0 / 4096.0) * 32.0;

  if(x == 0.0) return 0.0;
  const double sign = x;
  x = fabs(x);

  const double xpo = pow(x, 1.0 / M2);
  const double num = MAX(xpo - C1, 0.0);
  const double den = C2 - C3 * xpo;
  const double res = pow(num / den, 1.0 / M1);

  return copysign(res, sign);
}

// https://www.itu.int/dms_pubrec/itu-r/rec/bt/R-REC-BT.2100-2-201807-I!!PDF-F.pdf
// Hybrid Log-Gamma
static double _HLG_fct(double x)
{
  static const double Beta  = 0.04;
  static const double RA    = 5.591816309728916; // 1.0 / A where A = 0.17883277
  static const double B     = 0.28466892; // 1.0 - 4.0 * A
  static const double C     = 0.5599107295; // 0,5 –aln(4a)

  double e = MAX(x * (1.0 - Beta) + Beta, 0.0);

  if(e == 0.0) return 0.0;

  const double sign = e;
  e = fabs(e);

  double res = 0.0;

  if(e <= 0.5)
  {
    res = e * e / 3.0;
  }
  else
  {
    res = (exp((e - C) * RA) + B) / 12.0;
  }

  return copysign(res, sign);
}

static cmsToneCurve* _colorspaces_create_transfer(int32_t size, double (*fct)(double))
{
  float *values = g_malloc(sizeof(float) * size);

  for(int32_t i = 0; i < size; ++i)
  {
    const double x = (float)i / (size - 1);
    const double y = MIN(fct(x), 1.0f);
    values[i] = (float)y;
  }

  cmsToneCurve* result = cmsBuildTabulatedToneCurveFloat(NULL, size, values);
  g_free(values);
  return result;
}

static cmsHPROFILE _colorspaces_create_srgb_profile(const gboolean v2)
{
  cmsFloat64Number srgb_parameters[5] =
    { 2.4, 1.0 / 1.055,  0.055 / 1.055, 1.0 / 12.92, 0.04045 };
  cmsToneCurve *transferFunction = cmsBuildParametricToneCurve(NULL, 4, srgb_parameters);

#if LCMS_VERSION >= 2140
  cmsVideoSignalType cicp = { 1, 13, 0, 1 }; /* ITU-T Rec. H.273 */
#endif

  cmsHPROFILE profile = _create_lcms_profile("sRGB", "sRGB",
                                             &D65xyY, &sRGB_Primaries,
                                             transferFunction,
#if LCMS_VERSION >= 2140
                                             &cicp,
#else
                                             NULL,
#endif
                                             v2);

  cmsFreeToneCurve(transferFunction);

  return profile;
}

static cmsHPROFILE dt_colorspaces_create_srgb_profile()
{
  return _colorspaces_create_srgb_profile(TRUE);
}

static cmsHPROFILE dt_colorspaces_create_srgb_profile_v4()
{
  return _colorspaces_create_srgb_profile(FALSE);
}

static cmsHPROFILE _colorspaces_create_brg_profile()
{
  cmsFloat64Number srgb_parameters[5] =
    { 2.4, 1.0 / 1.055,  0.055 / 1.055, 1.0 / 12.92, 0.04045 };
  cmsToneCurve *transferFunction = cmsBuildParametricToneCurve(NULL, 4, srgb_parameters);

  cmsCIExyYTRIPLE BRG_Primaries =
    { sRGB_Primaries.Blue, sRGB_Primaries.Red, sRGB_Primaries.Green };

  cmsHPROFILE profile = _create_lcms_profile("BRG", "BRG",
                                             &D65xyY, &BRG_Primaries,
                                             transferFunction, NULL, TRUE);

  cmsFreeToneCurve(transferFunction);

  return profile;
}

static cmsHPROFILE _colorspaces_create_gamma_rec709_rgb_profile(void)
{
  cmsFloat64Number srgb_parameters[5] =
    { 1/0.45, 1.0 / 1.099,  0.099 / 1.099, 1.0 / 4.5, 0.081 };
  cmsToneCurve *transferFunction = cmsBuildParametricToneCurve(NULL, 4, srgb_parameters);

  cmsHPROFILE profile = _create_lcms_profile("Gamma Rec709 RGB", "Gamma Rec709 RGB",
                                             &D65xyY, &Rec709_Primaries,
                                             transferFunction, NULL, TRUE);

  cmsFreeToneCurve(transferFunction);

  return profile;
}

// Create the ICC virtual profile for adobe rgb space
static cmsHPROFILE dt_colorspaces_create_adobergb_profile(void)
{
  // AdobeRGB's "2.2" gamma is technically defined as 2 + 51/256
  cmsToneCurve *transferFunction = cmsBuildGamma(NULL, 2.19921875);

  cmsHPROFILE profile = _create_lcms_profile("Adobe RGB (compatible)", "Adobe RGB",
                                             &D65xyY, &Adobe_Primaries,
                                             transferFunction, NULL, TRUE);

  cmsFreeToneCurve(transferFunction);

  return profile;
}

cmsHPROFILE dt_colorspaces_create_alternate_profile(const char *makermodel)
{
  dt_profiled_colormatrix_t *preset = NULL;
  for(int k = 0; k < dt_alternate_colormatrix_cnt; k++)
  {
    if(!strcmp(makermodel, dt_alternate_colormatrices[k].makermodel))
    {
      preset = dt_alternate_colormatrices + k;
      break;
    }
  }
  if(!preset) return NULL;

  const float wxyz = preset->white[0] + preset->white[1] + preset->white[2];
  const float rxyz = preset->rXYZ[0] + preset->rXYZ[1] + preset->rXYZ[2];
  const float gxyz = preset->gXYZ[0] + preset->gXYZ[1] + preset->gXYZ[2];
  const float bxyz = preset->bXYZ[0] + preset->bXYZ[1] + preset->bXYZ[2];
  cmsCIExyY WP = { preset->white[0] / wxyz, preset->white[1] / wxyz, 1.0 };
  cmsCIExyYTRIPLE XYZPrimaries =
    { { preset->rXYZ[0] / rxyz, preset->rXYZ[1] / rxyz, 1.0 },
      { preset->gXYZ[0] / gxyz, preset->gXYZ[1] / gxyz, 1.0 },
      { preset->bXYZ[0] / bxyz, preset->bXYZ[1] / bxyz, 1.0 } };
  cmsToneCurve *Gamma[3];

  Gamma[0] = Gamma[1] = Gamma[2] = cmsBuildGamma(NULL, 1.0);

  cmsHPROFILE hp = cmsCreateRGBProfile(&WP, &XYZPrimaries, Gamma);
  cmsFreeToneCurve(Gamma[0]);
  if(hp == NULL)
    return NULL;

  char name[512];
  snprintf(name, sizeof(name), "darktable alternate %s", makermodel);
  cmsSetProfileVersion(hp, 2.1);
  cmsMLU *mlu0 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu0, "en", "US", "(dt internal)");
  cmsMLU *mlu1 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu1, "en", "US", name);
  cmsMLU *mlu2 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu2, "en", "US", name);
  cmsWriteTag(hp, cmsSigDeviceMfgDescTag, mlu0);
  cmsWriteTag(hp, cmsSigDeviceModelDescTag, mlu1);
  // this will only be displayed when the embedded profile is read by for example GIMP
  cmsWriteTag(hp, cmsSigProfileDescriptionTag, mlu2);
  cmsMLUfree(mlu0);
  cmsMLUfree(mlu1);
  cmsMLUfree(mlu2);

  return hp;
}

cmsHPROFILE dt_colorspaces_create_vendor_profile(const char *makermodel)
{
  dt_profiled_colormatrix_t *preset = NULL;
  for(int k = 0; k < dt_vendor_colormatrix_cnt; k++)
  {
    if(!strcmp(makermodel, dt_vendor_colormatrices[k].makermodel))
    {
      preset = dt_vendor_colormatrices + k;
      break;
    }
  }
  if(!preset) return NULL;

  const float wxyz = preset->white[0] + preset->white[1] + preset->white[2];
  const float rxyz = preset->rXYZ[0] + preset->rXYZ[1] + preset->rXYZ[2];
  const float gxyz = preset->gXYZ[0] + preset->gXYZ[1] + preset->gXYZ[2];
  const float bxyz = preset->bXYZ[0] + preset->bXYZ[1] + preset->bXYZ[2];
  cmsCIExyY WP = { preset->white[0] / wxyz, preset->white[1] / wxyz, 1.0 };
  cmsCIExyYTRIPLE XYZPrimaries =
    { { preset->rXYZ[0] / rxyz, preset->rXYZ[1] / rxyz, 1.0 },
      { preset->gXYZ[0] / gxyz, preset->gXYZ[1] / gxyz, 1.0 },
      { preset->bXYZ[0] / bxyz, preset->bXYZ[1] / bxyz, 1.0 } };
  cmsToneCurve *Gamma[3];

  Gamma[0] = Gamma[1] = Gamma[2] = cmsBuildGamma(NULL, 1.0);

  cmsHPROFILE hp = cmsCreateRGBProfile(&WP, &XYZPrimaries, Gamma);
  cmsFreeToneCurve(Gamma[0]);
  if(hp == NULL)
    return NULL;

  char name[512];
  snprintf(name, sizeof(name), "darktable vendor %s", makermodel);
  cmsSetProfileVersion(hp, 2.1);
  cmsMLU *mlu0 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu0, "en", "US", "(dt internal)");
  cmsMLU *mlu1 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu1, "en", "US", name);
  cmsMLU *mlu2 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu2, "en", "US", name);
  cmsWriteTag(hp, cmsSigDeviceMfgDescTag, mlu0);
  cmsWriteTag(hp, cmsSigDeviceModelDescTag, mlu1);
  // this will only be displayed when the embedded profile is read by for example GIMP
  cmsWriteTag(hp, cmsSigProfileDescriptionTag, mlu2);
  cmsMLUfree(mlu0);
  cmsMLUfree(mlu1);
  cmsMLUfree(mlu2);

  return hp;
}

cmsHPROFILE dt_colorspaces_create_darktable_profile(const char *makermodel)
{
  dt_profiled_colormatrix_t *preset = NULL;
  for(int k = 0; k < dt_profiled_colormatrix_cnt; k++)
  {
    if(!strcasecmp(makermodel, dt_profiled_colormatrices[k].makermodel))
    {
      preset = dt_profiled_colormatrices + k;
      break;
    }
  }
  if(!preset) return NULL;

  const float wxyz = preset->white[0] + preset->white[1] + preset->white[2];
  const float rxyz = preset->rXYZ[0] + preset->rXYZ[1] + preset->rXYZ[2];
  const float gxyz = preset->gXYZ[0] + preset->gXYZ[1] + preset->gXYZ[2];
  const float bxyz = preset->bXYZ[0] + preset->bXYZ[1] + preset->bXYZ[2];
  cmsCIExyY WP = { preset->white[0] / wxyz, preset->white[1] / wxyz, 1.0 };
  cmsCIExyYTRIPLE XYZPrimaries =
    { { preset->rXYZ[0] / rxyz, preset->rXYZ[1] / rxyz, 1.0 },
      { preset->gXYZ[0] / gxyz, preset->gXYZ[1] / gxyz, 1.0 },
      { preset->bXYZ[0] / bxyz, preset->bXYZ[1] / bxyz, 1.0 } };
  cmsToneCurve *Gamma[3];

  Gamma[0] = Gamma[1] = Gamma[2] = cmsBuildGamma(NULL, 1.0);

  cmsHPROFILE hp = cmsCreateRGBProfile(&WP, &XYZPrimaries, Gamma);
  cmsFreeToneCurve(Gamma[0]);
  if(hp == NULL) return NULL;

  char name[512];
  snprintf(name, sizeof(name), "darktable profiled %s", makermodel);
  cmsSetProfileVersion(hp, 2.1);
  cmsMLU *mlu0 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu0, "en", "US", "(dt internal)");
  cmsMLU *mlu1 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu1, "en", "US", name);
  cmsMLU *mlu2 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu2, "en", "US", name);
  cmsWriteTag(hp, cmsSigDeviceMfgDescTag, mlu0);
  cmsWriteTag(hp, cmsSigDeviceModelDescTag, mlu1);
  // this will only be displayed when the embedded profile is read by for example GIMP
  cmsWriteTag(hp, cmsSigProfileDescriptionTag, mlu2);
  cmsMLUfree(mlu0);
  cmsMLUfree(mlu1);
  cmsMLUfree(mlu2);

  return hp;
}

static cmsHPROFILE _colorspaces_create_xyz_profile(void)
{
  cmsHPROFILE hXYZ = cmsCreateXYZProfile();
  if(hXYZ == NULL) return NULL;

  cmsSetPCS(hXYZ, cmsSigXYZData);
  cmsSetHeaderRenderingIntent(hXYZ, INTENT_PERCEPTUAL);

  cmsSetProfileVersion(hXYZ, 2.1);
  cmsMLU *mlu0 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu0, "en", "US", "(dt internal)");
  cmsMLU *mlu1 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu1, "en", "US", "linear XYZ");
  cmsMLU *mlu2 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu2, "en", "US", "darktable linear XYZ");
  cmsWriteTag(hXYZ, cmsSigDeviceMfgDescTag, mlu0);
  cmsWriteTag(hXYZ, cmsSigDeviceModelDescTag, mlu1);
  // this will only be displayed when the embedded profile is read by for example GIMP
  cmsWriteTag(hXYZ, cmsSigProfileDescriptionTag, mlu2);
  cmsMLUfree(mlu0);
  cmsMLUfree(mlu1);
  cmsMLUfree(mlu2);

  return hXYZ;
}

static cmsHPROFILE dt_colorspaces_create_linear_rec709_rgb_profile(void)
{
  cmsToneCurve *transferFunction = cmsBuildGamma(NULL, 1.0);

  cmsHPROFILE profile = _create_lcms_profile("Linear Rec709 RGB", "Linear Rec709 RGB",
                                             &D65xyY, &Rec709_Primaries,
                                             transferFunction, NULL, TRUE);

  cmsFreeToneCurve(transferFunction);

  return profile;
}

static cmsHPROFILE _colorspaces_create_linear_rec2020_rgb_profile(void)
{
  cmsToneCurve *transferFunction = cmsBuildGamma(NULL, 1.0);

  cmsHPROFILE profile = _create_lcms_profile("Linear Rec2020 RGB", "Linear Rec2020 RGB",
                                             &D65xyY, &Rec2020_Primaries,
                                             transferFunction, NULL, TRUE);

  cmsFreeToneCurve(transferFunction);

  return profile;
}

static cmsHPROFILE _colorspaces_create_pq_rec2020_rgb_profile(void)
{
  cmsToneCurve *transferFunction = _colorspaces_create_transfer(4096, _PQ_fct);

  cmsHPROFILE profile = _create_lcms_profile("PQ Rec2020 RGB", "PQ Rec2020 RGB",
                                             &D65xyY, &Rec2020_Primaries,
                                             transferFunction, NULL, TRUE);

  cmsFreeToneCurve(transferFunction);

  return profile;
}

static cmsHPROFILE _colorspaces_create_hlg_rec2020_rgb_profile(void)
{
  cmsToneCurve *transferFunction = _colorspaces_create_transfer(4096, _HLG_fct);

  cmsHPROFILE profile = _create_lcms_profile("HLG Rec2020 RGB", "HLG Rec2020 RGB",
                                             &D65xyY, &Rec2020_Primaries,
                                             transferFunction, NULL, TRUE);

  cmsFreeToneCurve(transferFunction);

  return profile;
}

static cmsHPROFILE _colorspaces_create_pq_p3_rgb_profile(void)
{
  cmsToneCurve *transferFunction = _colorspaces_create_transfer(4096, _PQ_fct);

  cmsHPROFILE profile = _create_lcms_profile("PQ P3 RGB", "PQ P3 RGB",
                                             &D65xyY, &P3_Primaries,
                                             transferFunction, NULL, TRUE);

  cmsFreeToneCurve(transferFunction);

  return profile;
}

static cmsHPROFILE _colorspaces_create_hlg_p3_rgb_profile(void)
{
  cmsToneCurve *transferFunction = _colorspaces_create_transfer(4096, _HLG_fct);

  cmsHPROFILE profile = _create_lcms_profile("HLG P3 RGB", "HLG P3 RGB",
                                             &D65xyY, &P3_Primaries,
                                             transferFunction, NULL, TRUE);

  cmsFreeToneCurve(transferFunction);

  return profile;
}

static cmsHPROFILE _create_srgb_trc_profile(const char *name, const cmsCIExyYTRIPLE *primaries)
{
  cmsFloat64Number srgb_parameters[5] =
    { 2.4, 1.0 / 1.055,  0.055 / 1.055, 1.0 / 12.92, 0.04045 };
  cmsToneCurve *transferFunction = cmsBuildParametricToneCurve(NULL, 4, srgb_parameters);

  cmsHPROFILE profile = _create_lcms_profile(name, name, &D65xyY, primaries,
                                             transferFunction, NULL, TRUE);

  cmsFreeToneCurve(transferFunction);

  return profile;
}

static cmsHPROFILE _colorspaces_create_linear_prophoto_rgb_profile(void)
{
  cmsToneCurve *transferFunction = cmsBuildGamma(NULL, 1.0);

  cmsHPROFILE profile = _create_lcms_profile("Linear ProPhoto RGB", "Linear ProPhoto RGB",
                                             &D50xyY,  &ProPhoto_Primaries,
                                             transferFunction, NULL, TRUE);

  cmsFreeToneCurve(transferFunction);

  return profile;
}

static cmsHPROFILE _colorspaces_create_linear_infrared_profile(void)
{
  cmsToneCurve *transferFunction = cmsBuildGamma(NULL, 1.0);

  // linear rgb with r and b swapped:
  cmsCIExyYTRIPLE BGR_Primaries =
    { sRGB_Primaries.Blue, sRGB_Primaries.Green, sRGB_Primaries.Red };

  cmsHPROFILE profile = _create_lcms_profile("Linear Infrared BGR",
                                             "darktable Linear Infrared BGR",
                                             &D65xyY, &BGR_Primaries,
                                             transferFunction, NULL, FALSE);

  cmsFreeToneCurve(transferFunction);

  return profile;
}

const dt_colorspaces_color_profile_t *dt_colorspaces_get_work_profile
  (const dt_imgid_t imgid)
{
  // find the colorin module -- the pointer stays valid until darktable shuts down
  static const dt_iop_module_so_t *colorin = NULL;
  if(colorin == NULL)
  {
    for(const GList *modules = darktable.iop; modules; modules = g_list_next(modules))
    {
      const dt_iop_module_so_t *mod_so = (const dt_iop_module_so_t *)(modules->data);
      if(dt_iop_module_so_is(mod_so, "colorin"))
      {
        colorin = mod_so;
        break;
      }
    }
  }

  const dt_colorspaces_color_profile_t *p = NULL;

  if(colorin && colorin->get_p)
  {
    // get the profile assigned from colorin
    // FIXME: does this work when using JPEG thumbs and the image was never opened?
    sqlite3_stmt *stmt;
    // clang-format off
    DT_DEBUG_SQLITE3_PREPARE_V2(
      dt_database_get(darktable.db),
      "SELECT op_params"
      " FROM main.history"
      " WHERE imgid=?1 AND operation='colorin'"
      " ORDER BY num"
      " DESC LIMIT 1", -1,
      &stmt, NULL);
    // clang-format on
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    if(sqlite3_step(stmt) == SQLITE_ROW)
    {
      // use introspection to get the profile name from the binary params blob
      const void *params = sqlite3_column_blob(stmt, 0);
      const size_t params_size = sqlite3_column_bytes(stmt, 0);
      dt_colorspaces_color_profile_type_t *type = colorin->get_p(params, "type_work");
      char *filename = colorin->get_p(params, "filename_work");
      const dt_introspection_field_t *f = colorin->get_f("filename_work");

      // the blob comes from sidecars or the database unchecked: it may end
      // before the file name, or not terminate it. type_work precedes the
      // file name, so the same check keeps *type inside the blob
      if(type && filename && f
         && dt_util_blob_has_fixed_string(params, params_size,
                                          f->header.offset, f->header.size))
        p = dt_colorspaces_get_profile(*type, filename,
                                       DT_PROFILE_DIRECTION_WORK);
    }
    sqlite3_finalize(stmt);
  }

  // if all else fails -> fall back to linear Rec2020 RGB
  if(!p)
    p = dt_colorspaces_get_profile(DT_COLORSPACE_LIN_REC2020, "",
                                   DT_PROFILE_DIRECTION_WORK);

  return p;
}

const dt_colorspaces_color_profile_t *dt_colorspaces_get_output_profile
  (const dt_imgid_t imgid,
   dt_colorspaces_color_profile_type_t over_type,
   const char *over_filename)
{
  // find the colorout module -- the pointer stays valid until darktable shuts down
  static const dt_iop_module_so_t *colorout = NULL;
  if(colorout == NULL)
  {
    for(const GList *modules = darktable.iop; modules; modules = g_list_next(modules))
    {
      const dt_iop_module_so_t *mod_so = (const dt_iop_module_so_t *)(modules->data);
      if(dt_iop_module_so_is(mod_so, "colorout"))
      {
        colorout = mod_so;
        break;
      }
    }
  }

  const dt_colorspaces_color_profile_t *p = NULL;

  if(over_type != DT_COLORSPACE_NONE)
  {
    // return the profile specified in export.  we have that in here
    // to get rid of the if() check in all places calling this
    // function.
    p = dt_colorspaces_get_profile(over_type, over_filename,
                                   DT_PROFILE_DIRECTION_OUT | DT_PROFILE_DIRECTION_DISPLAY);
  }
  else if(colorout && colorout->get_p)
  {
    // get the profile assigned from colorout
    // FIXME: does this work when using JPEG thumbs and the image was never opened?
    sqlite3_stmt *stmt;
    // clang-format off
    DT_DEBUG_SQLITE3_PREPARE_V2(
      dt_database_get(darktable.db),
      "SELECT op_params"
      " FROM main.history"
      " WHERE imgid=?1 AND operation='colorout'"
      " ORDER BY num"
      " DESC LIMIT 1", -1,
      &stmt, NULL);
    // clang-format on
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    if(sqlite3_step(stmt) == SQLITE_ROW)
    {
      // use introspection to get the profile name from the binary params blob
      const void *params = sqlite3_column_blob(stmt, 0);
      const size_t params_size = sqlite3_column_bytes(stmt, 0);
      dt_colorspaces_color_profile_type_t *type = colorout->get_p(params, "type");
      char *filename = colorout->get_p(params, "filename");
      const dt_introspection_field_t *f = colorout->get_f("filename");

      // the blob comes from sidecars or the database unchecked: it may end
      // before the file name, or not terminate it. type precedes the file
      // name, so the same check keeps *type inside the blob
      if(type && filename && f
         && dt_util_blob_has_fixed_string(params, params_size,
                                          f->header.offset, f->header.size))
        p = dt_colorspaces_get_profile
          (*type, filename,
           DT_PROFILE_DIRECTION_OUT | DT_PROFILE_DIRECTION_DISPLAY);
    }
    sqlite3_finalize(stmt);
  }

  // if all else fails -> fall back to sRGB
  if(!p) p = dt_colorspaces_get_profile(DT_COLORSPACE_SRGB, "", DT_PROFILE_DIRECTION_OUT);

  return p;
}

#if 0
static void dt_colorspaces_create_cmatrix(float cmatrix[4][3], float mat[3][3])
{
  // sRGB D65, the linear part:
  static const dt_colormatrix_t rgb_to_xyz =
    { { 0.4124564f, 0.3575761f, 0.1804375f, 0.0f },
      { 0.2126729f, 0.7151522f, 0.0721750f, 0.0f },
      { 0.0193339f, 0.1191920f, 0.9503041f, 0.0f } };

  for(int c = 0; c < 3; c++)
  {
    for(int j = 0; j < 3; j++)
    {
      mat[c][j] = 0.0f;
      for(int k = 0; k < 3; k++)
      {
        mat[c][j] += rgb_to_xyz[k][j] * cmatrix[c][k];
      }
    }
  }
}
#endif

cmsHPROFILE dt_colorspaces_create_xyzmatrix_profile(const float mat[3][3])
{
  // mat: cam -> xyz
  dt_aligned_pixel_t x, y;
  for(int k = 0; k < 3; k++)
  {
    const float norm = mat[0][k] + mat[1][k] + mat[2][k];
    x[k] = mat[0][k] / norm;
    y[k] = mat[1][k] / norm;
  }
  cmsCIExyYTRIPLE CameraPrimaries =
    { { x[0], y[0], 1.0 },
      { x[1], y[1], 1.0 },
      { x[2], y[2], 1.0 } };
  cmsHPROFILE profile;

  cmsCIExyY D65;
  cmsXYZ2xyY(&D65, &d65);

  cmsToneCurve *Gamma[3];
  Gamma[0] = Gamma[1] = Gamma[2] = cmsBuildGamma(NULL, 1.0);
  profile = cmsCreateRGBProfile(&D65, &CameraPrimaries, Gamma);
  cmsFreeToneCurve(Gamma[0]);
  if(profile == NULL)
    return NULL;

  cmsSetProfileVersion(profile, 2.1);
  cmsMLU *mlu0 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu0, "en", "US", "(dt internal)");
  cmsMLU *mlu1 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu1, "en", "US", "color matrix built-in");
  cmsMLU *mlu2 = cmsMLUalloc(NULL, 1);
  cmsMLUsetASCII(mlu2, "en", "US", "color matrix built-in");
  cmsWriteTag(profile, cmsSigDeviceMfgDescTag, mlu0);
  cmsWriteTag(profile, cmsSigDeviceModelDescTag, mlu1);
  // this will only be displayed when the embedded profile is read by for example GIMP
  cmsWriteTag(profile, cmsSigProfileDescriptionTag, mlu2);
  cmsMLUfree(mlu0);
  cmsMLUfree(mlu1);
  cmsMLUfree(mlu2);

  return profile;
}

cmsHPROFILE dt_colorspaces_create_xyzimatrix_profile(float mat[3][3])
{
  // mat: xyz -> cam
  float imat[3][3];
  mat3inv((float *)imat, (float *)mat);
  return dt_colorspaces_create_xyzmatrix_profile(imat);
}

static cmsHPROFILE _ensure_rgb_profile(cmsHPROFILE profile)
{
  if(profile && cmsGetColorSpace(profile) == cmsSigGrayData)
  {
    cmsToneCurve *trc = cmsReadTag(profile, cmsSigGrayTRCTag);
    cmsCIEXYZ *wtpt = cmsReadTag(profile, cmsSigMediaWhitePointTag);
    cmsCIEXYZ *bkpt = cmsReadTag(profile, cmsSigMediaBlackPointTag);
    cmsCIEXYZ *chad = cmsReadTag(profile, cmsSigChromaticAdaptationTag);

    cmsMLU *cprt = cmsReadTag(profile, cmsSigCopyrightTag);
    cmsMLU *desc = cmsReadTag(profile, cmsSigProfileDescriptionTag);
    cmsMLU *dmnd = cmsReadTag(profile, cmsSigDeviceMfgDescTag);
    cmsMLU *dmdd = cmsReadTag(profile, cmsSigDeviceModelDescTag);

    cmsHPROFILE rgb_profile = cmsCreateProfilePlaceholder(0);

    cmsSetDeviceClass(rgb_profile, cmsSigDisplayClass);
    cmsSetColorSpace(rgb_profile, cmsSigRgbData);
    cmsSetPCS(rgb_profile, cmsSigXYZData);

    cmsWriteTag(rgb_profile, cmsSigCopyrightTag, cprt);
    cmsWriteTag(rgb_profile, cmsSigProfileDescriptionTag, desc);
    cmsWriteTag(rgb_profile, cmsSigDeviceMfgDescTag, dmnd);
    cmsWriteTag(rgb_profile, cmsSigDeviceModelDescTag, dmdd);

    cmsWriteTag(rgb_profile, cmsSigMediaBlackPointTag, bkpt);
    cmsWriteTag(rgb_profile, cmsSigMediaWhitePointTag, wtpt);
    cmsWriteTag(rgb_profile, cmsSigChromaticAdaptationTag, chad);
    cmsSetColorSpace(rgb_profile, cmsSigRgbData);
    cmsSetPCS(rgb_profile, cmsSigXYZData);

    // TODO: we still use prequantized primaries here, we will
    // probably want to rework this part to create a profile using
    // cmsCreateRGBProfile() as done in _create_lcms_profile().
    cmsWriteTag(rgb_profile, cmsSigRedColorantTag,
                (void *)&Rec709_Primaries_Prequantized.Red);
    cmsWriteTag(rgb_profile, cmsSigGreenColorantTag,
                (void *)&Rec709_Primaries_Prequantized.Green);
    cmsWriteTag(rgb_profile, cmsSigBlueColorantTag,
                (void *)&Rec709_Primaries_Prequantized.Blue);

    cmsWriteTag(rgb_profile, cmsSigRedTRCTag, (void *)trc);
    cmsLinkTag(rgb_profile, cmsSigGreenTRCTag, cmsSigRedTRCTag);
    cmsLinkTag(rgb_profile, cmsSigBlueTRCTag, cmsSigRedTRCTag);

    cmsCloseProfile(profile);
    profile = rgb_profile;
  }

  return profile;
}

cmsHPROFILE dt_colorspaces_get_rgb_profile_from_mem(uint8_t *data,
                                                    const uint32_t size)
{
  cmsHPROFILE profile = _ensure_rgb_profile(cmsOpenProfileFromMem(data, size));

  return profile;
}

void dt_colorspaces_cleanup_profile(cmsHPROFILE p)
{
  if(!p) return;
  cmsCloseProfile(p);
}

cmsHPROFILE dt_colorspaces_linearize_profile(cmsHPROFILE profile)
{
  cmsHPROFILE linear = dt_colorspaces_make_temporary_profile(profile);
  if(!linear) return NULL;
  cmsToneCurve *trc = cmsBuildGamma(NULL, 1.0);
  const gboolean valid = trc
    && cmsWriteTag(linear, cmsSigRedTRCTag, trc)
    && cmsWriteTag(linear, cmsSigGreenTRCTag, trc)
    && cmsWriteTag(linear, cmsSigBlueTRCTag, trc);
  cmsFreeToneCurve(trc);
  if(!valid)
  {
    cmsCloseProfile(linear);
    return NULL;
  }
  return linear;
}

cmsHPROFILE dt_colorspaces_make_temporary_profile(cmsHPROFILE profile)
{
  cmsUInt32Number size;
  cmsHPROFILE old_profile = profile;
  profile = NULL;

  if(old_profile && cmsSaveProfileToMem(old_profile, NULL, &size))
  {
    char *data = malloc(size);

    if(cmsSaveProfileToMem(old_profile, data, &size))
      profile = cmsOpenProfileFromMem(data, size);

    free(data);
  }

  return profile;
}

void dt_colorspaces_get_profile_name(cmsHPROFILE p,
                                     const char *language,
                                     const char *country,
                                     char *name,
                                     const size_t len)
{
  gchar *buf = NULL;
  wchar_t *wbuf = NULL;
  gchar *utf8 = NULL;

  cmsUInt32Number size =
    cmsGetProfileInfoASCII(p, cmsInfoDescription, language, country, NULL, 0);
  if(size == 0)
    goto error;

  buf = (char *)calloc(size + 1, sizeof(char));
  if(!buf)
    goto error;
  size = cmsGetProfileInfoASCII(p, cmsInfoDescription, language, country, buf, size);
  if(size == 0)
    goto error;

  // most unix like systems should work with this, but at least Windows doesn't
  if(sizeof(wchar_t) != 4 || g_utf8_validate(buf, -1, NULL))
    g_strlcpy(name, buf, len); // better a little weird than totally borked
  else
  {
    wbuf = (wchar_t *)calloc(size + 1, sizeof(wchar_t));
    if(!wbuf)
      goto error;
    size = cmsGetProfileInfo(p, cmsInfoDescription, language,
                             country, wbuf, sizeof(wchar_t) * size);
    if(size == 0) goto error;
    utf8 = g_ucs4_to_utf8((gunichar *)wbuf, -1, NULL, NULL, NULL);
    if(!utf8) goto error;
    g_strlcpy(name, utf8, len);
  }

  free(buf);
  free(wbuf);
  g_free(utf8);
  return;

error:
  if(buf)
    g_strlcpy(name, buf, len); // better a little weird than totally borked
  else
    *name = '\0'; // nothing to do here
  free(buf);
  free(wbuf);
  g_free(utf8);
}

static dt_colorspaces_color_profile_t *_create_profile
  (dt_colorspaces_color_profile_type_t type,
   cmsHPROFILE profile,
   const char *name,
   const int in_pos,
   const int out_pos,
   const gboolean display,
   const int work_pos,
   const gboolean display2)
{
  dt_colorspaces_color_profile_t *prof = calloc(1, sizeof(dt_colorspaces_color_profile_t));
  if(prof)
  {
    prof->type = type;
    g_strlcpy(prof->name, name, sizeof(prof->name));
    prof->profile = profile;
    prof->in_pos = in_pos;
    prof->out_pos = out_pos;
    prof->display = display;
    prof->work_pos = work_pos;
    prof->display2 = display2;
  }
  return prof;
}

// r is a constant once inlined: the channel offsets must be known for the
// stores to vectorize
static inline void _display_to_8bit_pixels(const float *const restrict in,
                                           uint8_t *const restrict out,
                                           const size_t n,
                                           const int r)
{
  DT_OMP_SIMD()
  for(size_t k = 0; k < n; k++)
  {
    out[4 * k + r] = dt_display_to_8bit(in[4 * k + 0]);
    out[4 * k + 1] = dt_display_to_8bit(in[4 * k + 1]);
    out[4 * k + 2 - r] = dt_display_to_8bit(in[4 * k + 2]);
    out[4 * k + 3] = 0xff;
  }
}

__DT_CLONE_TARGETS__
void dt_display_to_8bit_pixels(const float *const restrict in,
                               uint8_t *const restrict out,
                               const size_t n,
                               const gboolean bgr)
{
  if(bgr)
    _display_to_8bit_pixels(in, out, n, 2);
  else
    _display_to_8bit_pixels(in, out, n, 0);
}

void dt_colorspaces_transform_to_display(cmsHTRANSFORM xform,
                                         const uint8_t *const in,
                                         uint8_t *const out,
                                         const int width,
                                         const int height,
                                         const size_t in_stride,
                                         const size_t out_stride)
{
  DT_OMP_FOR()
  for(int y = 0; y < height; y++)
    cmsDoTransform(xform, in + y * in_stride, out + y * out_stride, width);
}

// this function is basically thread safe, at least when not called on
// the global darktable.color_profiles
static void _update_display_transforms(dt_colorspaces_t *self)
{
  if(self->transform_srgb_to_display) cmsDeleteTransform(self->transform_srgb_to_display);
  self->transform_srgb_to_display = NULL;

  if(self->transform_adobe_rgb_to_display)
    cmsDeleteTransform(self->transform_adobe_rgb_to_display);
  self->transform_adobe_rgb_to_display = NULL;

  // thumbnails are drawn by GTK, in what untagged values mean in the main
  // window
  const dt_color_encoding_t *device = &self->outputs[0].device;
  const dt_iop_color_intent_t intent = device->intent;
  cmsHPROFILE display_profile = device->profile;
  if(!display_profile) return;

  self->transform_srgb_to_display =
    cmsCreateTransform(_get_profile(self, DT_COLORSPACE_SRGB, "",
                                    DT_PROFILE_DIRECTION_DISPLAY)->profile,
                       TYPE_RGBA_8, display_profile, TYPE_BGRA_8, intent, 0);

  self->transform_adobe_rgb_to_display =
    cmsCreateTransform(_get_profile(self, DT_COLORSPACE_ADOBERGB, "",
                                    DT_PROFILE_DIRECTION_DISPLAY)->profile,
                       TYPE_RGBA_8, display_profile, TYPE_BGRA_8, intent, 0);
}

static inline int _window_index(const dt_colorspaces_color_profile_type_t window)
{
  return window == DT_COLORSPACE_DISPLAY2;
}

// the profile an output names, which colorout builds a presented pipe's
// transform with. a system display type names the window's system display
// profile: the registry entry of that type follows the window's device
// encoding, so it is that profile only on a cairo window
static cmsHPROFILE _output_profile(dt_colorspaces_t *self,
                                   const dt_colorspaces_color_profile_type_t type,
                                   const char *filename)
{
  if(dt_colorspaces_replaced_in_session(type))
    return self->system_display[_window_index(type)];
  const dt_colorspaces_color_profile_t *p =
    _get_profile(self, type, filename,
                 DT_PROFILE_DIRECTION_OUT | DT_PROFILE_DIRECTION_DISPLAY
                 | DT_PROFILE_DIRECTION_DISPLAY2);
  return p ? p->profile : NULL;
}

// thumbnails are drawn in the main window only
static void _update_window_transforms(dt_colorspaces_t *self,
                                      const int w)
{
  if(!w) _update_display_transforms(self);
}

// what a window wants unless the platform owns it: its system display
// profile, as both encodings. headroom 1: an 8-bit untagged surface has no
// way to say it reaches above reference white.
// make sure that xprofile_lock is held when calling this!
static void _describe_system_display(dt_colorspaces_t *self,
                                     const int w,
                                     dt_display_output_t *output)
{
  memset(output, 0, sizeof(*output));
  dt_color_encoding_t *const image = &output->image;
  image->type = w ? DT_COLORSPACE_DISPLAY2 : DT_COLORSPACE_DISPLAY;
  image->profile = _output_profile(self, image->type, "");
  // littlecms supports relative colorimetric for every profile, see
  // dt_presenter_image() for the rule
  image->intent = DT_INTENT_RELATIVE_COLORIMETRIC;
  image->headroom = 1.0f;
  // without color management in the platform, values reach the screen as
  // the device values the display profile describes
  output->device = *image;
  // cairo paints 8 bits
  output->format = DT_FRAME_RGB24;
}

// the registry's DISPLAY or DISPLAY2 entry is what the window shows 8-bit
// values as, its device encoding: the system display profile on a cairo
// window, the device the backend declared on a platform-owned one. as
// Krita, which takes its UI profile from its own surface where the OS
// manages color and the monitor profile only where it does not
// (KisMultiSurfaceStateManager.cpp:51-56 and :62-70)
// make sure that xprofile_lock is held when calling this!
static void _entry_follow_device(dt_colorspaces_t *self,
                                 const int w)
{
  const dt_colorspaces_color_profile_type_t type =
    w ? DT_COLORSPACE_DISPLAY2 : DT_COLORSPACE_DISPLAY;
  for(GList *iter = self->profiles; iter; iter = g_list_next(iter))
  {
    dt_colorspaces_color_profile_t *p = iter->data;
    if(p->type != type) continue;
    p->profile = self->outputs[w].device.profile;
    return;
  }
}

// replace a window's output, keeping its serial running, and rebuild what
// converts to its device encoding if that changed. returns what changed.
// make sure that xprofile_lock is held when calling this!
static dt_display_output_change_t _publish(dt_colorspaces_t *self,
                                           const int w,
                                           const dt_display_output_t *output)
{
  dt_display_output_t *const current = &self->outputs[w];
  const dt_display_output_change_t change = dt_display_output_diff(current, output);
  if(change == DT_DISPLAY_OUTPUT_UNCHANGED) return change;
  const uint32_t serial = current->serial + 1;
  *current = *output;
  current->serial = serial;
  if(change & DT_DISPLAY_OUTPUT_DEVICE)
  {
    _entry_follow_device(self, w);
    _update_window_transforms(self, w);
  }
  return change;
}

// the window's system display profile or the intent changed.
// make sure that xprofile_lock is held when calling this!
static void _system_display_changed(dt_colorspaces_t *self,
                                    const int w)
{
  if(self->platform_owned[w]) return;
  dt_display_output_t output;
  _describe_system_display(self, w, &output);
  _publish(self, w, &output);
}

void dt_colorspaces_get_display_output(const dt_colorspaces_color_profile_type_t window,
                                       dt_display_output_t *output)
{
  dt_colorspaces_t *self = darktable.color_profiles;
  pthread_rwlock_rdlock(&self->xprofile_lock);
  *output = self->outputs[_window_index(window)];
  pthread_rwlock_unlock(&self->xprofile_lock);
}

uint32_t dt_colorspaces_get_display_serial(const dt_colorspaces_color_profile_type_t window)
{
  dt_colorspaces_t *self = darktable.color_profiles;
  pthread_rwlock_rdlock(&self->xprofile_lock);
  const uint32_t serial = self->outputs[_window_index(window)].serial;
  pthread_rwlock_unlock(&self->xprofile_lock);
  return serial;
}

// a window's output may have changed from before to after: announce it by
// what changed. as in Krita (KisMultiSurfaceStateManager), the output is a
// value and consumers take the difference: producers compare its serial
// where they decide to render, on the redraw queued here, and only a new
// device encoding reaches what GTK draws, such as converted
// thumbnails. a new device profile is also a new registry entry, for what
// names it by type (thumbnails with cache_color_managed off, the style
// preview), announced as master announced a new display profile
static void _output_changed(const int w,
                            const dt_display_output_t *before,
                            const dt_display_output_t *after)
{
  const dt_display_output_change_t change = dt_display_output_diff(before, after);
  if(change & DT_DISPLAY_OUTPUT_DEVICE)
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_CONTROL_PROFILE_USER_CHANGED,
                            w ? DT_COLORSPACES_PROFILE_TYPE_DISPLAY2
                              : DT_COLORSPACES_PROFILE_TYPE_DISPLAY);
  if(before->device.profile != after->device.profile)
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_CONTROL_PROFILE_CHANGED);
  if(change == DT_DISPLAY_OUTPUT_UNCHANGED || !darktable.gui) return;
  GtkWidget *toplevel = w ? darktable.develop->second_wnd
                          : dt_ui_main_window(darktable.gui->ui);
  // nothing to redraw before the window is realized
  if(toplevel && gtk_widget_get_realized(toplevel))
    dt_control_queue_redraw_widget(toplevel);
}

void dt_colorspaces_set_window_output(const dt_colorspaces_color_profile_type_t window,
                                      const dt_display_output_t *output)
{
  dt_colorspaces_t *self = darktable.color_profiles;
  const int w = _window_index(window);

  pthread_rwlock_wrlock(&self->xprofile_lock);
  const dt_display_output_t before = self->outputs[w];
  dt_display_output_t resolved;
  if(output)
  {
    resolved = *output;
    resolved.image.profile = _output_profile(self, output->image.type, output->image.filename);
    resolved.device.profile = _output_profile(self, output->device.type,
                                              output->device.filename);
  }
  else
    _describe_system_display(self, w, &resolved);
  _publish(self, w, &resolved);
  // the owner is no part of the output, so it is set whether or not
  // _publish() replaced the output
  self->platform_owned[w] = output != NULL;
  const dt_display_output_t after = self->outputs[w];
  pthread_rwlock_unlock(&self->xprofile_lock);

  _output_changed(w, &before, &after);
}

typedef struct _system_profile_t
{
  uint8_t *data; // NULL for the sRGB placeholder of dt_colorspaces_init()
  size_t size;
  cmsHPROFILE profile;
} _system_profile_t;

static void _system_profile_add(dt_colorspaces_t *self,
                                uint8_t *data,
                                const size_t size,
                                cmsHPROFILE profile)
{
  _system_profile_t *s = g_malloc(sizeof(_system_profile_t));
  s->data = data;
  s->size = size;
  s->profile = profile;
  self->system_display_profiles = g_list_prepend(self->system_display_profiles, s);
}

static void _system_profile_free(gpointer data)
{
  _system_profile_t *s = data;
  dt_colorspaces_cleanup_profile(s->profile);
  g_free(s->data);
  g_free(s);
}

// the profile of these bytes, taking them: the one opened for the same
// bytes before, if any, so switching back and forth reuses it and the list
// holds each profile once. NULL if there are none, lcms rejects them or
// they are not an RGB profile.
// make sure that xprofile_lock is held when calling this!
static cmsHPROFILE _system_profile(dt_colorspaces_t *self,
                                   uint8_t *data,
                                   const size_t size)
{
  if(!data || !size)
  {
    g_free(data);
    return NULL;
  }

  for(GList *iter = self->system_display_profiles; iter; iter = g_list_next(iter))
  {
    const _system_profile_t *s = iter->data;
    if(s->data && s->size == size && !memcmp(s->data, data, size))
    {
      g_free(data);
      return s->profile;
    }
  }

  cmsHPROFILE profile = cmsOpenProfileFromMem(data, size);
  // what GTK draws and the frames for cairo windows are RGB: a printer or
  // Lab profile cannot describe a screen, and transforms to it fail
  if(profile && cmsGetColorSpace(profile) != cmsSigRgbData)
  {
    dt_print(DT_DEBUG_CONTROL, "[color profile] a display profile that is not RGB is no"
             " usable profile");
    cmsCloseProfile(profile);
    profile = NULL;
  }
  if(!profile)
  {
    g_free(data);
    return NULL;
  }
  _system_profile_add(self, data, size, profile);
  return profile;
}

// make window w's system display profile what the platform reported, a
// profile from _system_profile(), or sRGB for NULL: no usable report. TRUE
// if it changed.
// make sure that xprofile_lock is held when calling this!
static gboolean _system_display_set(dt_colorspaces_t *self,
                                    const int w,
                                    cmsHPROFILE profile)
{
  // the platform is the only source, so this is where a monitor profile
  // the system does not know about would show. sRGB is right for most
  // monitors without one: say it once. not on Wayland, where the
  // compositor converts or the window is sRGB, nor on macOS, where the
  // window is sRGB, and a window that gets a native backend reports
  // nothing here before the backend takes it
  if(!profile && !self->system_display_hinted[w] && !self->platform_owned[w]
     && dt_gui_get_session_type() != DT_GUI_SESSION_WAYLAND
     && dt_gui_get_session_type() != DT_GUI_SESSION_QUARTZ)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[colorspaces] no display profile reported for the %s window, using sRGB."
             " if the monitor is calibrated, install its profile in the system's color"
             " settings (see darktable-cmstest)", w ? "second" : "main");
    self->system_display_hinted[w] = TRUE;
  }
  if(!profile) profile = self->system_display_srgb;
  if(self->system_display[w] == profile) return FALSE;
  self->system_display[w] = profile;
  _system_display_changed(self, w);
  return TRUE;
}

// whether the soft proof menu offers this profile
static gboolean _offered(const dt_colorspaces_t *self,
                         const dt_colorspaces_color_profile_type_t type,
                         const char *filename)
{
  for(const GList *iter = self->profiles; iter; iter = g_list_next(iter))
  {
    const dt_colorspaces_color_profile_t *p = iter->data;
    if(p->out_pos > -1
       && p->type == type
       && (type != DT_COLORSPACE_FILE || dt_colorspaces_is_profile_equal(p->filename, filename)))
      return TRUE;
  }
  return FALSE;
}

// a stored soft proof profile its menu does not offer, such as a system
// display profile, becomes sRGB, the default, so that the menu and what is
// used agree
static void _drop_unoffered_choices(dt_colorspaces_t *self)
{
  if(!_offered(self, self->softproof.type, self->softproof.filename))
  {
    dt_print(DT_DEBUG_ALWAYS, "[colorspaces] soft proof profile `%s' is no soft proof"
             " choice, using sRGB", dt_colorspaces_get_name(self->softproof.type,
                                                            self->softproof.filename));
    self->softproof.type = DT_COLORSPACE_SRGB;
    self->softproof.filename[0] = '\0';
  }
}

static void cms_error_handler(const cmsContext ContextID,
                              const cmsUInt32Number ErrorCode,
                              const char *text)
{
  dt_print(DT_DEBUG_ALWAYS, "[lcms2] error %d: %s", ErrorCode, text);
}

static gint _sort_profiles(gconstpointer a, gconstpointer b)
{
  const dt_colorspaces_color_profile_t *profile_a = (dt_colorspaces_color_profile_t *)a;
  const dt_colorspaces_color_profile_t *profile_b = (dt_colorspaces_color_profile_t *)b;

  gchar *name_a = g_utf8_casefold(profile_a->name, -1);
  gchar *name_b = g_utf8_casefold(profile_b->name, -1);

  gint result = g_strcmp0(name_a, name_b);

  g_free(name_a);
  g_free(name_b);

  return result;
}

static GList *load_profile_from_dir(const char *subdir)
{
  GList *temp_profiles = NULL;
  const gchar *d_name;
  char datadir[PATH_MAX] = { 0 };
  char confdir[PATH_MAX] = { 0 };
  dt_loc_get_user_config_dir(confdir, sizeof(confdir));
  dt_loc_get_datadir(datadir, sizeof(datadir));
  char *lang = getenv("LANG");
  if(!lang) lang = "en_US";

  char *dirname = g_build_filename(confdir, "color", subdir, NULL);
  if(!g_file_test(dirname, G_FILE_TEST_IS_DIR))
  {
    g_free(dirname);
    dirname = g_build_filename(datadir, "color", subdir, NULL);
  }
  GDir *dir = g_dir_open(dirname, 0, NULL);
  if(dir)
  {
    while((d_name = g_dir_read_name(dir)))
    {
      char *filename = g_build_filename(dirname, d_name, NULL);
      const char *cc = filename + strlen(filename);
      for(; *cc != '.' && cc > filename; cc--)
        ;
      if(!g_ascii_strcasecmp(cc, ".icc") || !g_ascii_strcasecmp(cc, ".icm"))
      {
        size_t end;
        char *icc_content = dt_read_file(filename, &end);
        if(!icc_content) goto icc_loading_done;

        // TODO: add support for grayscale profiles, then remove
        // _ensure_rgb_profile() from here
        cmsHPROFILE tmpprof =
          _ensure_rgb_profile(cmsOpenProfileFromMem(icc_content, sizeof(char) * end));
        if(tmpprof)
        {
          dt_colorspaces_color_profile_t *prof = calloc(1, sizeof(dt_colorspaces_color_profile_t));
          if(prof)
          {
            dt_colorspaces_get_profile_name(tmpprof, lang, lang + 3,
                                            prof->name, sizeof(prof->name));

            g_strlcpy(prof->filename, filename, sizeof(prof->filename));
            prof->type = DT_COLORSPACE_FILE;
            prof->profile = tmpprof;
            // LittleCMS reserializes parsed separation LUTs at a different
            // precision. Embed the original bytes, even if the file changes
            if(cmsGetColorSpace(tmpprof) == cmsSigCmykData)
            {
              prof->separation_profile = g_bytes_new_with_free_func(icc_content, end, free, icc_content);
              icc_content = NULL;
            }
            // these will be set after sorting!
            prof->in_pos = -1;
            prof->out_pos = -1;
            prof->work_pos = -1;
            temp_profiles = g_list_prepend(temp_profiles, prof);
          }
        }

icc_loading_done:
        if(icc_content) free(icc_content);
      }
      g_free(filename);
    }
    g_dir_close(dir);
    temp_profiles = g_list_sort(temp_profiles, _sort_profiles);
  }
  g_free(dirname);
  return temp_profiles;
}

// what an earlier version stored as a window's display profile selection
static const char *const _retired_keys[2][3] =
  { { "ui_last/color/display_type", "ui_last/color/display_filename",
      "ui_last/color/display_intent" },
    { "ui_last/color/display2_type", "ui_last/color/display2_filename",
      "ui_last/color/display2_intent" } };

// the profile a window's stored selection chose instead of its system
// display profile, validated as that version did, or NULL. a missing type
// reads as 0, a file, as it did there
static gchar *_retired_choice(const int w)
{
  const dt_colorspaces_color_profile_type_t type = dt_conf_get_int(_retired_keys[w][0]);
  gchar *filename = dt_conf_get_string(_retired_keys[w][1]);
  gchar *name = NULL;
  if((unsigned int)type < DT_COLORSPACE_LAST
     && type != (w ? DT_COLORSPACE_DISPLAY2 : DT_COLORSPACE_DISPLAY)
     && (type != DT_COLORSPACE_FILE
         || (filename[0] && g_file_test(filename, G_FILE_TEST_IS_REGULAR))))
    name = g_strdup_printf("'%s'", dt_colorspaces_get_name(type, filename));
  g_free(filename);
  return name;
}

// the display profile always comes from the platform now. a selection an
// earlier version stored is migrated once: its intent becomes the soft
// proof's, which colorout took from it (softproof_intent was stored but
// never set), and a profile it chose is named in a notice
static void _migrate_display_selection(dt_colorspaces_t *self)
{
  gboolean stored = FALSE;
  for(int w = 0; w < 2; w++)
    for(int k = 0; k < 3; k++)
      stored |= dt_conf_key_exists(_retired_keys[w][k]);
  if(!stored) return;

  if(dt_conf_key_exists(_retired_keys[0][2]))
  {
    const int intent = dt_conf_get_int(_retired_keys[0][2]);
    if(intent >= 0 && intent < DT_INTENT_LAST)
      dt_conf_set_int("ui_last/color/softproof_intent", intent);
  }

  gchar *first = _retired_choice(0);
  gchar *second = _retired_choice(1);
  if(first || second)
  {
    self->retired_display_selection =
      first && second ? g_strdup_printf("%s, %s", first, second)
                      : g_strdup(first ? first : second);
    dt_print(DT_DEBUG_ALWAYS,
             "[colorspaces] the display profile now comes from the system's color"
             " settings: the stored selection %s is no longer used. the preference"
             " ui_last/display_profile_file can name a profile file instead",
             self->retired_display_selection);
  }
  g_free(first);
  g_free(second);

  for(int w = 0; w < 2; w++)
    for(int k = 0; k < 3; k++)
      dt_conf_remove_key(_retired_keys[w][k]);
}

void dt_colorspaces_notify_retired_selection(void)
{
  dt_colorspaces_t *self = darktable.color_profiles;
  if(!self->retired_display_selection) return;
  dt_control_log(_("the display profile now comes from the system's color settings:"
                   " %s is no longer used. a profile file can replace it in"
                   " preferences > miscellaneous"),
                 self->retired_display_selection);
  g_free(self->retired_display_selection);
  self->retired_display_selection = NULL;
}

dt_colorspaces_t *dt_colorspaces_init()
{
  cmsSetLogErrorHandler(cms_error_handler);

  dt_colorspaces_t *res = calloc(1, sizeof(dt_colorspaces_t));

  _compute_prequantized_primaries(&D65xyY, &Rec709_Primaries,
                                  &Rec709_Primaries_Prequantized);

  pthread_rwlock_init(&res->xprofile_lock, NULL);

  int in_pos = -1,
      out_pos = -1,
      work_pos = -1;

  // init the display profile with srgb so some stupid code that runs
  // before the real profile could be fetched has something to work
  // with
  cmsHPROFILE display = dt_colorspaces_create_srgb_profile();
  _system_profile_add(res, NULL, 0, display);
  res->system_display[0] = res->system_display[1] = res->system_display_srgb = display;
  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_DISPLAY,
                     display,
                     _("system display profile"), -1, -1,
                     TRUE, -1, FALSE));
  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_DISPLAY2, display,
                     _("system display profile (second window)"), -1, -1, FALSE,
                     -1, TRUE));
  // we want a v4 with parametric curve for input and a v2 with point trc for output
  // see http://ninedegreesbelow.com/photography/lcms-make-icc-profiles.html#profile-variants-and-versions
  // TODO: what about display?
  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_SRGB, dt_colorspaces_create_srgb_profile_v4(),
                     _("sRGB"), ++in_pos, -1, FALSE, -1, FALSE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_SRGB, dt_colorspaces_create_srgb_profile(),
                     _("sRGB (web-safe)"), -1, ++out_pos, TRUE, ++work_pos, TRUE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_ADOBERGB, dt_colorspaces_create_adobergb_profile(),
                     _("Adobe RGB (compatible)"), ++in_pos, ++out_pos, TRUE,
                     ++work_pos, TRUE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_LIN_REC709,
                     dt_colorspaces_create_linear_rec709_rgb_profile(),
                     _("linear Rec709 RGB"), ++in_pos, ++out_pos,
                     TRUE, ++work_pos, TRUE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_REC709, _colorspaces_create_gamma_rec709_rgb_profile(),
                     _("Rec709 RGB"), ++in_pos, ++out_pos, FALSE,
                     ++work_pos, FALSE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_LIN_REC2020,
                     _colorspaces_create_linear_rec2020_rgb_profile(),
                     _("linear Rec2020 RGB"), ++in_pos, ++out_pos,
                     TRUE, ++work_pos, TRUE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_PQ_REC2020,
                     _colorspaces_create_pq_rec2020_rgb_profile(),
                     _("PQ Rec2020 RGB"), ++in_pos, ++out_pos,
                     TRUE, ++work_pos, TRUE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_HLG_REC2020,
                     _colorspaces_create_hlg_rec2020_rgb_profile(),
                     _("HLG Rec2020 RGB"), ++in_pos, ++out_pos,
                     TRUE, ++work_pos, TRUE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_PQ_P3, _colorspaces_create_pq_p3_rgb_profile(),
                     _("PQ P3 RGB"), ++in_pos, ++out_pos, TRUE, ++work_pos, TRUE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_HLG_P3, _colorspaces_create_hlg_p3_rgb_profile(),
                     _("HLG P3 RGB"), ++in_pos, ++out_pos, TRUE, ++work_pos, TRUE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_DISPLAY_P3,
                     _create_srgb_trc_profile("Display P3 RGB", &P3_Primaries),
                     _("Display P3 RGB"), ++in_pos, ++out_pos,
                     TRUE, ++work_pos, TRUE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_SRGB_TRC_REC2020,
                     _create_srgb_trc_profile("Rec2020 RGB (sRGB transfer)", &Rec2020_Primaries),
                     _("Rec2020 RGB (sRGB transfer)"), ++in_pos, ++out_pos, FALSE, -1, FALSE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_PROPHOTO_RGB,
                     _colorspaces_create_linear_prophoto_rgb_profile(),
                     _("linear ProPhoto RGB"), ++in_pos, ++out_pos,
                     TRUE, ++work_pos, TRUE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_XYZ,
                     _colorspaces_create_xyz_profile(), _("linear XYZ"), ++in_pos,
                     dt_conf_get_bool("allow_lab_output") ? ++out_pos : -1,
                     FALSE, -1, FALSE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_LAB,
                     _colorspaces_create_lab_profile(), _("Lab"), ++in_pos,
                     dt_conf_get_bool("allow_lab_output") ? ++out_pos : -1,
                     FALSE, -1, FALSE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_INFRARED,
                     _colorspaces_create_linear_infrared_profile(),
                     _("linear infrared BGR"), ++in_pos, -1, FALSE, -1, FALSE));

  res->profiles = g_list_append
    (res->profiles,
     _create_profile(DT_COLORSPACE_BRG, _colorspaces_create_brg_profile(),
                     _("BRG (for testing)"), ++in_pos, ++out_pos, TRUE, -1, TRUE));

  _migrate_display_selection(res);

  // init softproof/gama checking from conf
  const int source = dt_conf_get_int("ui_last/color/softproof_source");
  res->softproof.type = dt_conf_get_int("ui_last/color/softproof_type");
  const char *tmp = dt_conf_get_string_const("ui_last/color/softproof_filename");
  g_strlcpy(res->softproof.filename, tmp, sizeof(res->softproof.filename));
  res->softproof.intent = dt_conf_get_int("ui_last/color/softproof_intent");
  res->softproof.bpc = dt_conf_get_bool("ui_last/color/softproof_bpc");
  // the setting is in nits, as its slider shows it
  res->softproof.headroom =
    dt_conf_get_int("ui_last/color/softproof_pq_peak_nits") / DT_HDR_REFERENCE_WHITE_NITS;
  res->mode = dt_conf_get_int("ui_last/color/mode");
  res->simulate_paper = dt_conf_get_bool("ui_last/color/proof_simulate_paper");
  res->simulation.headroom =
    dt_conf_get_int("ui_last/color/proof_device_peak_nits") / DT_HDR_REFERENCE_WHITE_NITS;
  res->preview_sdr_base = dt_conf_get_bool("ui_last/color/proof_sdr_base");
  res->use_print_profile = dt_conf_get_bool("ui_last/color/proof_use_print_profile");
  res->simulation.intent = dt_conf_get_int("ui_last/color/proof_printer_intent");
  res->simulation.bpc = dt_conf_get_bool("ui_last/color/proof_printer_bpc");
  g_strlcpy(res->simulation.filename, dt_conf_get_string_const("ui_last/color/proof_printer_filename"),
            sizeof(res->simulation.filename));

  // sanity checks to ensure the profile filenames are present

  if((unsigned int)res->softproof.intent >= DT_INTENT_LAST)
    res->softproof.intent = DT_INTENT_PERCEPTUAL;

  if((unsigned int)res->softproof.type >= DT_COLORSPACE_LAST
     || (res->softproof.type == DT_COLORSPACE_FILE
         && (!res->softproof.filename[0]
             || !g_file_test(res->softproof.filename, G_FILE_TEST_IS_REGULAR))))
    res->softproof.type = DT_COLORSPACE_SRGB;

  // temporary list of profiles to be added, we keep this separate to
  // be able to sort it before adding
  GList *temp_profiles;

  // read {userconfig,datadir}/color/in/*.icc, in this order.
  temp_profiles = load_profile_from_dir("in");
  for(GList *iter = temp_profiles; iter; iter = g_list_next(iter))
  {
    dt_colorspaces_color_profile_t *prof = iter->data;
    prof->in_pos = ++in_pos;
  }
  res->profiles = g_list_concat(res->profiles, temp_profiles);

  // read {conf,data}dir/color/out/*.icc
  temp_profiles = load_profile_from_dir("out");
  for(GList *iter = temp_profiles; iter; iter = g_list_next(iter))
  {
    dt_colorspaces_color_profile_t *prof = iter->data;
    const cmsColorSpaceSignature color_space = cmsGetColorSpace(prof->profile);
    // the working profile requires a matrix profile
    const gboolean is_valid_matrix_profile = dt_colorspaces_get_matrix_from_output_profile
      (prof->profile, NULL, NULL, NULL, NULL, 0) == 0
      && dt_colorspaces_get_matrix_from_input_profile
           (prof->profile, NULL, NULL, NULL, NULL, 0) == 0;
    prof->out_pos = ++out_pos;
    prof->display = prof->display2 = color_space == cmsSigRgbData;
    if(is_valid_matrix_profile)
      prof->work_pos = ++work_pos;
    else
      dt_print(DT_DEBUG_DEV,
               "output profile `%s' color space `%c%c%c%c'"
               " not supported for work profile",
               prof->name, (char)(color_space >> 24),
               (char)(color_space >> 16),
               (char)(color_space >> 8),
               (char)(color_space));
  }
  res->profiles = g_list_concat(res->profiles, temp_profiles);

  _drop_unoffered_choices(res);
  res->simulation.type = res->simulation.filename[0] ? DT_COLORSPACE_FILE
    : dt_conf_get_int("ui_last/color/proof_device_type");
  if(!dt_color_device_available(_get_profile(res, res->simulation.type,
                                              res->simulation.filename, DT_PROFILE_DIRECTION_OUT)))
    res->simulation.type = DT_COLORSPACE_NONE;
  // older configs with a paper profile should keep proofing against it
  res->softproof_source = source < 0
    ? (res->softproof.type == DT_COLORSPACE_FILE ? DT_PROOF_SOURCE_CUSTOM : DT_PROOF_SOURCE_EXPORT)
    : (dt_colorspaces_proof_source_t)source;

  if((unsigned int)res->mode > DT_PROFILE_GAMUTCHECK) res->mode = DT_PROFILE_NORMAL;

  // develop and its pipes exist before the GUI, and headless runs never
  // realize a window: every window has an output from here on
  for(int w = 0; w < 2; w++)
  {
    _describe_system_display(res, w, &res->outputs[w]);
    res->outputs[w].serial = 1;
  }

  _update_display_transforms(res);
  g_mutex_init(&res->proof_mutex);
  dt_colorspaces_publish_proof(res);

  return res;
}

float dt_colorspaces_target_headroom(const dt_colorspaces_color_profile_type_t type,
                                     const float headroom)
{
  switch(dt_colorspaces_hdr_transfer(type))
  {
    case DT_HDR_PQ:
      return headroom > 0.0f
        ? CLAMPS(headroom, 1.0f, DT_HDR_PQ_PEAK_NITS / DT_HDR_REFERENCE_WHITE_NITS)
        : DT_HDR_PQ_DEFAULT_PEAK_NITS / DT_HDR_REFERENCE_WHITE_NITS;
    case DT_HDR_HLG_REC2020:
    case DT_HDR_HLG_P3:
      // colorout's OOTF clips HLG at the nominal 1000 nit display
      return DT_HDR_HLG_PEAK_NITS / DT_HDR_REFERENCE_WHITE_NITS;
    default:
      return 1.0f;
  }
}

void dt_color_target_override(dt_color_target_t *t, const dt_color_target_t *override)
{
  // a profile override replaces the mastering target. PQ decoding itself is absolute
  if(override->type != DT_COLORSPACE_NONE)
  {
    t->type = override->type;
    g_strlcpy(t->filename, override->filename, sizeof(t->filename));
    t->headroom = override->headroom;
  }
  if((unsigned int)override->intent < DT_INTENT_LAST)
    t->intent = override->intent;
  t->bpc |= override->bpc;
  t->headroom = dt_colorspaces_target_headroom(t->type, t->headroom);
}

void dt_colorspaces_get_export_override(dt_color_target_t *override)
{
  memset(override, 0, sizeof(*override));
  override->type = dt_conf_get_int("plugins/lighttable/export/icctype");
  gchar *filename = dt_conf_get_string("plugins/lighttable/export/iccprofile");
  g_strlcpy(override->filename, filename, sizeof(override->filename));
  g_free(filename);
  override->intent = dt_conf_get_int("plugins/lighttable/export/iccintent");
  override->bpc = dt_conf_get_bool("plugins/lighttable/export/black_point_compensation");
  // in nits, as the export module shows it
  override->headroom =
    dt_conf_get_int("plugins/lighttable/export/pq_peak_nits") / DT_HDR_REFERENCE_WHITE_NITS;
}

dt_color_target_t dt_color_sdr_base(const dt_color_target_t *hdr)
{
  const gboolean p3 = hdr->type == DT_COLORSPACE_PQ_P3 || hdr->type == DT_COLORSPACE_HLG_P3;
  return (dt_color_target_t){
    .type = p3 ? DT_COLORSPACE_DISPLAY_P3 : DT_COLORSPACE_SRGB_TRC_REC2020,
    .intent = hdr->intent,
    .bpc = hdr->bpc,
    .headroom = 1.f
  };
}

dt_proof_settings_t dt_colorspaces_proof_settings(const dt_colorspaces_t *cp)
{
  dt_proof_settings_t settings = { .mode = cp->mode, .paper = cp->simulate_paper,
                                   .output = DT_COLOR_TARGET_KEEP, .simulation = DT_COLOR_TARGET_KEEP };
  gchar *printer = cp->use_print_profile || cp->softproof_source == DT_PROOF_SOURCE_PRINT
    ? dt_conf_get_string("plugins/print/printer/iccprofile") : NULL;
  switch(cp->softproof_source)
  {
    case DT_PROOF_SOURCE_IMAGE:
      break;
    case DT_PROOF_SOURCE_CUSTOM:
      settings.output = cp->softproof;
      break;
    case DT_PROOF_SOURCE_PRINT:
      settings.follow_format = TRUE;
      settings.levels = IMAGEIO_RGB | (dt_print_buffer_bits(printer) == 16 ? IMAGEIO_INT16 : IMAGEIO_INT8);
      if(dt_conf_key_exists("plugins/print/print/icctype"))
        settings.output.type = dt_conf_get_int("plugins/print/print/icctype");
      if(dt_conf_key_exists("plugins/print/print/iccintent"))
        settings.output.intent = dt_conf_get_int("plugins/print/print/iccintent");
      g_strlcpy(settings.output.filename, dt_conf_get_string_const("plugins/print/print/iccprofile"),
                sizeof(settings.output.filename));
      break;
    case DT_PROOF_SOURCE_EXPORT:
      dt_colorspaces_get_export_override(&settings.output);
      // the registry starts before the format modules. Entering darkroom
      // publishes another snapshot with the selected format
      if(darktable.imageio && darktable.imageio->plugins_format)
      {
        dt_imageio_module_format_t *format = dt_imageio_get_format();
        dt_imageio_module_data_t *params = dt_imageio_format_renders(format) ? format->get_params(format) : NULL;
        if(params)
        {
          settings.follow_format = TRUE;
          settings.format_flags = format->flags(params);
          settings.levels = format->levels(params);
          settings.sdr_base = cp->preview_sdr_base && (settings.format_flags & FORMAT_FLAGS_GAIN_MAP);
          format->free_params(format, params);
        }
      }
      break;
  }

  if(cp->use_print_profile)
  {
    settings.driver_managed = !*printer;
    if(*printer)
    {
      settings.simulation.type = DT_COLORSPACE_FILE;
      g_strlcpy(settings.simulation.filename, printer, sizeof(settings.simulation.filename));
      settings.simulation.intent = dt_conf_get_int("plugins/print/printer/iccintent");
      settings.simulation.bpc = dt_conf_get_bool("plugins/print/print/black_point_compensation");
    }
  }
  else
    settings.simulation = cp->simulation;
  g_free(printer);
  return settings;
}

void dt_colorspaces_publish_proof(dt_colorspaces_t *cp)
{
  const dt_proof_settings_t settings = cp->mode == DT_PROFILE_NORMAL
    ? (dt_proof_settings_t){ .output = DT_COLOR_TARGET_KEEP, .simulation = DT_COLOR_TARGET_KEEP }
    : dt_colorspaces_proof_settings(cp);
  g_mutex_lock(&cp->proof_mutex);
  cp->proof = settings;
  g_mutex_unlock(&cp->proof_mutex);
}

dt_proof_settings_t dt_colorspaces_proof_snapshot(dt_colorspaces_t *cp)
{
  g_mutex_lock(&cp->proof_mutex);
  const dt_proof_settings_t settings = cp->proof;
  g_mutex_unlock(&cp->proof_mutex);
  return settings;
}

void dt_color_delivery_resolve(dt_color_delivery_t *delivery,
                               const dt_color_target_t *image,
                               const dt_color_target_t *override)
{
  *delivery = (dt_color_delivery_t){ .target = *image };
  dt_color_target_override(&delivery->target, override);
  const dt_color_target_t *t = &delivery->target;
  delivery->profile = dt_colorspaces_get_profile(t->type, t->filename,
    DT_PROFILE_DIRECTION_OUT | DT_PROFILE_DIRECTION_DISPLAY | DT_PROFILE_DIRECTION_DISPLAY2);
  if(delivery->profile && cmsGetColorSpace(delivery->profile->profile) == cmsSigCmykData)
    delivery->separation = (dt_color_device_t){ .profile = delivery->profile->profile,
                                                .intent = t->intent, .bpc = t->bpc, .bits = 16 };
}

gboolean dt_color_device_available(const dt_colorspaces_color_profile_t *profile)
{
  if(!profile || profile->out_pos < 0) return FALSE;
  if(profile->type == DT_COLORSPACE_FILE)
  {
    const cmsColorSpaceSignature space = cmsGetColorSpace(profile->profile);
    return space == cmsSigRgbData || space == cmsSigCmykData;
  }
  // PQ and HLG share the same two sets of primaries. Offer each HDR
  // display once, with a peak independent of the incoming signal
  if(dt_colorspaces_hdr_transfer(profile->type))
    return dt_colorspaces_hdr_transfer(profile->type) == DT_HDR_PQ;
  return profile->type != DT_COLORSPACE_BRG && cmsIsMatrixShaper(profile->profile)
         && !cmsIsToneCurveLinear(cmsReadTag(profile->profile, cmsSigRedTRCTag));
}

gboolean dt_color_proof_has_paper(const dt_color_proof_t *proof)
{
  const cmsHPROFILE profile = proof->device.profile;
  return profile && cmsGetDeviceClass(profile) == cmsSigOutputClass
         && cmsIsIntentSupported(profile, INTENT_ABSOLUTE_COLORIMETRIC, LCMS_USED_AS_INPUT);
}

dt_color_proof_t dt_color_proof_resolve(dt_color_delivery_t *delivery,
                                        const dt_proof_settings_t *settings,
                                        const dt_colorspaces_color_mode_t mode)
{
  dt_color_proof_t proof = { .device = delivery->separation, .headroom = 1.f };
  if(mode == DT_PROFILE_NORMAL) return proof;

  dt_imageio_export_plan_t plan;
  if(settings->follow_format)
    proof.problem = dt_imageio_plan_export(&plan, delivery, settings->format_flags, settings->levels);
  if(settings->follow_format && !proof.problem)
  {
    proof.sdr_base = settings->sdr_base && plan.base.target.type != DT_COLORSPACE_NONE;
    if(proof.sdr_base)
      dt_color_delivery_resolve(delivery, &plan.base.target, &DT_COLOR_TARGET_KEEP);
    proof.device = plan.separation;
    if(!proof.device.profile)
    {
      proof.gain_map = !proof.sdr_base && plan.base.target.type != DT_COLORSPACE_NONE;
      proof.rgb_bits = dt_imageio_rendition_bits(proof.sdr_base ? &plan.base : &plan.primary);
      proof.unbounded = !proof.rgb_bits;
    }
  }

  const dt_color_target_t *sim = &settings->simulation;
  const cmsHPROFILE output = delivery->profile ? delivery->profile->profile : NULL;
  if(!proof.problem && sim->type != DT_COLORSPACE_NONE && !proof.device.profile)
  {
    const dt_colorspaces_color_profile_t *profile =
      dt_colorspaces_get_profile(sim->type, sim->filename, DT_PROFILE_DIRECTION_OUT);
    if(!dt_color_device_available(profile) || !output || cmsGetColorSpace(output) != cmsSigRgbData)
      proof.problem = _("cannot simulate the selected device");
    else if(dt_colorspaces_hdr_transfer(delivery->target.type)
            && cmsGetDeviceClass(profile->profile) == cmsSigOutputClass)
      proof.problem = _("select an SDR output or the SDR base for print simulation");
    else
    {
      proof.device = profile->type == DT_COLORSPACE_FILE
        ? dt_print_profile_conversion(output, profile->profile, sim->intent, sim->bpc, 16)
        : (dt_color_device_t){ .profile = profile->profile, .intent = DT_INTENT_RELATIVE_COLORIMETRIC };
      if(proof.device.profile)
      {
        proof.simulation = profile;
        proof.headroom = dt_colorspaces_target_headroom(sim->type, sim->headroom);
      }
    }
  }

  // an RGB printer profile can describe the delivered samples directly
  if(!proof.device.profile && output && cmsGetDeviceClass(output) == cmsSigOutputClass
     && cmsGetColorSpace(output) == cmsSigRgbData)
  {
    proof.direct_rgb = TRUE;
    proof.device.profile = output;
  }
  proof.paper = settings->paper && dt_color_proof_has_paper(&proof);
  proof.alarm = mode == DT_PROFILE_GAMUTCHECK && proof.device.profile && !proof.direct_rgb;
  return proof;
}

// preserve native integer codes for ICC devices. Reference displays use
// linear float RGB so their peak can exceed reference white
static cmsUInt32Number _device_format(const dt_color_device_t *device)
{
  return device->bits ? cmsFormatterForColorspaceOfProfile(device->profile, device->bits / 8, FALSE)
                      : TYPE_RGBA_FLT;
}

cmsHTRANSFORM dt_color_device_transform(cmsHPROFILE source, cmsUInt32Number input_format,
                                        const dt_color_device_t *device)
{
  return cmsCreateTransform(source, input_format, device->profile, _device_format(device), device->intent,
                            cmsFLAGS_NOCACHE | (device->bpc ? cmsFLAGS_BLACKPOINTCOMPENSATION : 0));
}

// Ultra HDR packs its primary as PQ even when colorout renders HLG
static void _proof_storage(const dt_color_proof_t *proof, const int transfer,
                           float *rgba, const size_t count)
{
  const int bits = proof->rgb_bits;
  if(!bits || bits > 16) return;
  const float maximum = (1u << bits) - 1;
  const gboolean pq = proof->gain_map && transfer != DT_HDR_PQ;
  DT_OMP_FOR()
  for(size_t i = 0; i < count; i++)
  {
    float *pixel = rgba + 4*i;
    if(pq) dt_imageio_gain_map_primary(pixel, transfer);
    for_three_channels(c)
      pixel[c] = bits == 8 ? dt_display_to_8bit(pixel[c]) / 255.f
                           : dt_imageio_rgb_code(pixel[c], maximum) / maximum;
    if(pq)
    {
      dt_hdr_decode(pixel, DT_HDR_PQ);
      dt_hdr_encode(pixel, transfer);
    }
  }
}

// display clipping is in linear light. Leave room for the s15Fixed16
// rounding of the ICC colorants when checking shared primaries
static void _limit_display(float *samples, const size_t count, const float peak,
                           const gboolean alarm, uint16_t *gamut)
{
  for(size_t i = 0; i < count; i++)
  {
    float *rgb = samples + 4*i;
    if(alarm)
    {
      const float hi = fmaxf(rgb[0], fmaxf(rgb[1], rgb[2]));
      const float lo = fminf(rgb[0], fminf(rgb[1], rgb[2]));
      const float tolerance = 4.f / 65536.f;
      gamut[3*i] = lo >= -tolerance * hi && hi <= peak * (1.f + tolerance);
      gamut[3*i+1] = gamut[3*i+2] = 0;
    }
    for_three_channels(c) rgb[c] = CLAMP(rgb[c], 0.f, peak);
  }
}

static gboolean _proof_device(const dt_color_proof_t *proof, cmsHPROFILE source,
                              const cmsUInt32Number input_format, cmsHPROFILE view,
                              float *rgba, float *inks, const size_t count)
{
  dt_color_device_t device = proof->device;
  const gboolean display = !device.bits && !proof->direct_rgb;
  if(display)
  {
    device.profile = dt_colorspaces_linearize_profile(device.profile);
    if(!device.profile) return FALSE;
  }
  cmsHTRANSFORM to_device = proof->direct_rgb ? NULL
    : dt_color_device_transform(source, input_format, &device);
  // black point compensation on the return leg adapts the medium's black
  // to the viewing space. Paper simulation preserves both media endpoints
  const gboolean adapt = !proof->paper && cmsGetDeviceClass(device.profile) == cmsSigOutputClass;
  cmsHTRANSFORM to_view = cmsCreateTransform(device.profile, _device_format(&device), view, TYPE_RGBA_FLT,
    proof->paper ? INTENT_ABSOLUTE_COLORIMETRIC : INTENT_RELATIVE_COLORIMETRIC,
    cmsFLAGS_NOCACHE | (adapt ? cmsFLAGS_BLACKPOINTCOMPENSATION : 0));
  cmsHTRANSFORM alarm = NULL;
  cmsContext context = NULL;
  if(proof->alarm && !display)
  {
    context = cmsCreateContext(NULL, NULL);
    if(context)
    {
      static const cmsUInt16Number codes[cmsMAXCHANNELS] = { 0 };
      cmsSetAlarmCodesTHR(context, codes);
      cmsHPROFILE lab = cmsCreateLab4Profile(NULL);
      alarm = cmsCreateProofingTransformTHR(context, source, input_format, lab, TYPE_Lab_16,
                                           device.profile, device.intent, INTENT_RELATIVE_COLORIMETRIC,
                                           cmsFLAGS_NOCACHE | cmsFLAGS_GAMUTCHECK);
      cmsCloseProfile(lab);
    }
  }
  if(display) cmsCloseProfile(device.profile);
  const gboolean ok = (proof->direct_rgb || to_device) && to_view && (!proof->alarm || display || alarm);
  if(ok)
  {
    DT_OMP_FOR()
    for(size_t start = 0; start < count; start += 256)
    {
      const size_t n = MIN(count - start, 256);
      union { float rgb[256 * 4]; uint16_t words[256 * 4]; uint8_t bytes[256 * 4]; } samples;
      uint16_t gamut[256 * 3];
      float *const pixels = rgba + 4 * start;
      uint16_t rgb[256 * 3];
      const void *input = pixels;
      if(input_format == TYPE_RGB_16)
      {
        for(size_t k = 0; k < n; k++)
          for_three_channels(c) rgb[3*k+c] = dt_imageio_rgb_code(pixels[4*k+c], 65535.f);
        input = rgb;
      }
      if(to_device) cmsDoTransform(to_device, input, &samples, n);
      if(display) _limit_display(samples.rgb, n, proof->headroom, proof->alarm, gamut);
      if(inks)
        for(size_t k = 0; k < 4 * n; k++)
          inks[4 * start + k] = device.bits == 16 ? samples.words[k] / 65535.f : samples.bytes[k] / 255.f;
      if(alarm) cmsDoTransform(alarm, input, gamut, n);
      cmsDoTransform(to_view, to_device ? &samples : input, pixels, n);
      for(size_t k = 0; k < n; k++)
      {
        pixels[4*k+3] = 1.f;
        if(proof->alarm && !(gamut[3*k] | gamut[3*k+1] | gamut[3*k+2]))
        {
          pixels[4*k] = 0.f;
          pixels[4*k+1] = pixels[4*k+2] = 1.f;
        }
      }
    }
  }
  if(alarm) cmsDeleteTransform(alarm);
  if(context) cmsDeleteContext(context);
  if(to_device) cmsDeleteTransform(to_device);
  if(to_view) cmsDeleteTransform(to_view);
  return ok;
}

gboolean dt_color_proof_apply(const dt_color_proof_t *proof, const dt_color_encoding_t *source,
                              cmsHPROFILE view, float *rgba, float *inks, const size_t count)
{
  const int transfer = dt_colorspaces_hdr_transfer(source->type);
  // LittleCMS can optimize a 16-bit RGB transform differently from a
  // float transform even when both receive the same quantized colors
  const gboolean rgb16 = !transfer && proof->rgb_bits == 16 && proof->device.bits == 16;
  if(!rgb16) _proof_storage(proof, transfer, rgba, count);
  if(!proof->device.profile) return TRUE;

  cmsHPROFILE linear = NULL;
  if(transfer)
  {
    linear = dt_colorspaces_linearize_profile(source->profile);
    if(!linear) return FALSE;
    DT_OMP_FOR()
    for(size_t i = 0; i < count; i++) dt_hdr_decode(rgba + 4*i, transfer);
  }
  cmsHPROFILE input = transfer ? linear : source->profile;
  const gboolean ok = _proof_device(proof, input, rgb16 ? TYPE_RGB_16 : TYPE_RGBA_FLT,
                                    view, rgba, inks, count);
  dt_colorspaces_cleanup_profile(linear);
  return ok;
}

void dt_colorspaces_cleanup(dt_colorspaces_t *self)
{
  g_mutex_clear(&self->proof_mutex);
  dt_conf_set_bool("ui_last/color/proof_simulate_paper", self->simulate_paper);
  dt_conf_set_int("ui_last/color/proof_device_type", self->simulation.type);
  dt_conf_set_int("ui_last/color/proof_device_peak_nits",
                  (int)roundf(self->simulation.headroom * DT_HDR_REFERENCE_WHITE_NITS));
  dt_conf_set_bool("ui_last/color/proof_sdr_base", self->preview_sdr_base);
  dt_conf_set_bool("ui_last/color/proof_use_print_profile", self->use_print_profile);
  dt_conf_set_string("ui_last/color/proof_printer_filename", self->simulation.filename);
  dt_conf_set_int("ui_last/color/proof_printer_intent", self->simulation.intent);
  dt_conf_set_bool("ui_last/color/proof_printer_bpc", self->simulation.bpc);
  dt_conf_set_int("ui_last/color/softproof_source", self->softproof_source);
  dt_conf_set_int("ui_last/color/softproof_type", self->softproof.type);
  dt_conf_set_string("ui_last/color/softproof_filename", self->softproof.filename);
  dt_conf_set_int("ui_last/color/softproof_intent", self->softproof.intent);
  dt_conf_set_bool("ui_last/color/softproof_bpc", self->softproof.bpc);
  dt_conf_set_int("ui_last/color/softproof_pq_peak_nits",
                  (int)roundf(self->softproof.headroom * DT_HDR_REFERENCE_WHITE_NITS));
  dt_conf_set_int("ui_last/color/mode", self->mode);

  if(self->transform_srgb_to_display)
    cmsDeleteTransform(self->transform_srgb_to_display);
  self->transform_srgb_to_display = NULL;

  if(self->transform_adobe_rgb_to_display)
    cmsDeleteTransform(self->transform_adobe_rgb_to_display);
  self->transform_adobe_rgb_to_display = NULL;

  for(GList *iter = self->profiles; iter; iter = g_list_next(iter))
  {
    dt_colorspaces_color_profile_t *p = iter->data;
    if(p->type != DT_COLORSPACE_DISPLAY && p->type != DT_COLORSPACE_DISPLAY2)
      dt_colorspaces_cleanup_profile(p->profile);
    if(p->separation_profile) g_bytes_unref(p->separation_profile);
  }
  g_list_free_full(self->profiles, free);
  g_list_free_full(self->system_display_profiles, _system_profile_free);

  pthread_rwlock_destroy(&self->xprofile_lock);
  g_free(self->retired_display_selection);
  g_free(self->display_file_rejected);

  free(self);
}

const char *dt_colorspaces_get_name(dt_colorspaces_color_profile_type_t type,
                                    const char *filename)
{
  switch(type)
  {
     case DT_COLORSPACE_NONE:
       return _("none");
     case DT_COLORSPACE_FILE:
       return filename && filename[0] ? filename : _("no filename");
     case DT_COLORSPACE_SRGB:
       return _("sRGB");
     case DT_COLORSPACE_ADOBERGB:
       return _("Adobe RGB (compatible)");
     case DT_COLORSPACE_LIN_REC709:
       return _("linear Rec709 RGB");
     case DT_COLORSPACE_LIN_REC2020:
       return _("linear Rec2020 RGB");
     case DT_COLORSPACE_XYZ:
       return _("linear XYZ");
     case DT_COLORSPACE_LAB:
       return _("Lab");
     case DT_COLORSPACE_INFRARED:
       return _("linear infrared BGR");
     case DT_COLORSPACE_DISPLAY:
       return _("system display profile");
     case DT_COLORSPACE_EMBEDDED_ICC:
       return _("embedded ICC profile");
     case DT_COLORSPACE_EMBEDDED_MATRIX:
       return _("embedded matrix");
     case DT_COLORSPACE_STANDARD_MATRIX:
       return _("standard color matrix");
     case DT_COLORSPACE_ENHANCED_MATRIX:
       return _("enhanced color matrix");
     case DT_COLORSPACE_VENDOR_MATRIX:
       return _("vendor color matrix");
     case DT_COLORSPACE_ALTERNATE_MATRIX:
       return _("alternate color matrix");
     case DT_COLORSPACE_BRG:
       return _("BRG (experimental)");
     case DT_COLORSPACE_DISPLAY2:
       return _("system display profile (second window)");
     case DT_COLORSPACE_REC709:
       return _("Rec709 RGB");
     case DT_COLORSPACE_PROPHOTO_RGB:
       return _("linear ProPhoto RGB");
     case DT_COLORSPACE_PQ_REC2020:
       return _("PQ Rec2020");
     case DT_COLORSPACE_HLG_REC2020:
       return _("HLG Rec2020");
     case DT_COLORSPACE_PQ_P3:
       return _("PQ P3");
     case DT_COLORSPACE_HLG_P3:
       return _("HLG P3");
     case DT_COLORSPACE_SRGB_TRC_REC2020:
       return _("Rec2020 RGB (sRGB transfer)");
     case DT_COLORSPACE_DISPLAY_P3:
       return _("Display P3");
     case DT_COLORSPACE_FORWARD_MATRIX:
       return _("DNG forward matrix");
     case DT_COLORSPACE_DNG_LOOK:
       return _("DNG embedded look");
     case DT_COLORSPACE_LAST:
       break;
  }

  return NULL;
}

#ifdef USE_COLORDGTK
// what a colord query is for: the window, which query of it, and the X
// atom's profile from the same query, if any. colord decides the query:
// its profile, else the atom's, else sRGB
typedef struct _colord_query_t
{
  int window;
  uint32_t query;
  cmsHPROFILE atom;
} _colord_query_t;

static void _colorspaces_get_display_profile_colord_callback(GObject *source,
                                                             GAsyncResult *res,
                                                             gpointer user_data)
{
  const _colord_query_t query = *(_colord_query_t *)user_data;
  g_free(user_data);
  dt_colorspaces_t *self = darktable.color_profiles;
  const int w = query.window;

  CdWindow *window = CD_WINDOW(source);
  GError *error = NULL;
  CdProfile *profile = cd_window_get_profile_finish(window, res, &error);
  const gchar *filename = error == NULL && profile ? cd_profile_get_filename(profile) : NULL;
  // read every time: the same file may hold another profile now, and the
  // same bytes give the same profile, which changes nothing
  guchar *data = NULL;
  gsize size = 0;
  if(filename) g_file_get_contents(filename, (gchar **)&data, &size, NULL);

  pthread_rwlock_wrlock(&self->xprofile_lock);
  const dt_display_output_t before = self->outputs[w];
  gboolean changed = FALSE;
  // a later query of the window has read the atom again and asked colord
  // again: this answer is stale, and must not undo what that one found
  if(query.query != self->system_display_query[w])
  {
    g_free(data);
    dt_print(DT_DEBUG_CONTROL, "[color profile] dropped colord's answer to a superseded query");
  }
  else
  {
    cmsHPROFILE p = _system_profile(self, data, size);
    const gboolean from_colord = p != NULL;
    if(!p) p = query.atom;
    changed = _system_display_set(self, w, p);
    if(changed)
      dt_print(DT_DEBUG_CONTROL, "[color profile] %s",
               from_colord ? "colord gave us a new screen profile"
               : p ? "colord has no usable screen profile, using the X atom's"
                   : "neither colord nor the X atom has a usable screen profile, using sRGB");
  }
  // colord answers after the GUI has drawn with the profile before, the
  // sRGB placeholder at startup (#19776)
  const dt_display_output_t after = self->outputs[w];
  pthread_rwlock_unlock(&self->xprofile_lock);

  if(profile)
    g_object_unref(profile);
  g_object_unref(window);

  _output_changed(w, &before, &after);
}
#endif

#if defined GDK_WINDOWING_X11
static int _gtk_get_monitor_num(GdkMonitor *monitor)
{
  GdkDisplay *display;
  int n_monitors, i;

  display = gdk_monitor_get_display(monitor);
  n_monitors = gdk_display_get_n_monitors(display);
  for(i = 0; i < n_monitors; i++)
  {
    if(gdk_display_get_monitor(display, i) == monitor) return i;
  }

  return -1;
}
#endif

// Get the display ICC profile of the monitor associated with the widget.
// For X display, uses the ICC profile specifications version 0.2 from
// http://burtonini.com/blog/computers/xicc
// Based on code from Gimp's modules/cdisplay_lcms.c
void dt_colorspaces_set_display_profile
  (const dt_colorspaces_color_profile_type_t profile_type)
{
  if(!dt_control_running()) return;

  dt_colorspaces_t *self = darktable.color_profiles;
  const int w = profile_type == DT_COLORSPACE_DISPLAY2;
  guint8 *buffer = NULL;
  gint buffer_size = 0;
  gchar *profile_source = NULL;
  cmsHPROFILE profile = NULL;
  cmsHPROFILE file_profile = NULL;
  gboolean changed = FALSE;
  gboolean ask_colord = FALSE;
#ifdef USE_COLORDGTK
  uint32_t query_serial = 0;
#endif

  // a file the user chose replaces what the platform would report, for
  // both windows. only a window darktable color-manages itself uses it: a
  // platform-owned output, and with it the registry entry, ignores the
  // system display profile. a file that is unreadable or no RGB profile
  // counts as none, so the platform is asked as with an empty preference
  gchar *file = dt_util_fix_path(dt_conf_get_string_const("ui_last/display_profile_file"));
  if(file)
  {
    guint8 *data = NULL;
    gsize size = 0;
    g_file_get_contents(file, (gchar **)&data, &size, NULL);
    pthread_rwlock_wrlock(&self->xprofile_lock);
    file_profile = _system_profile(self, data, size);
    // said once per file, not on every configure event
    const gboolean report = !file_profile && g_strcmp0(file, self->display_file_rejected);
    g_free(self->display_file_rejected);
    self->display_file_rejected = file_profile ? NULL : g_strdup(file);
    pthread_rwlock_unlock(&self->xprofile_lock);
    if(report)
    {
      dt_print(DT_DEBUG_ALWAYS, "[color profile] the display profile file `%s' is"
               " unreadable or not an RGB profile, using the system's display profile", file);
      dt_control_log(_("display profile file `%s' is unusable, using the system's display profile"),
                     file);
    }
    if(file_profile)
    {
      buffer_size = size;
      profile_source = g_strdup_printf("preference ui_last/display_profile_file `%s'", file);
      goto reported;
    }
  }

#if defined GDK_WINDOWING_X11

  // we will use the xatom no matter what configured when compiled
  // without colord
  gboolean use_xatom = TRUE;
#if defined USE_COLORDGTK
  gboolean use_colord = TRUE;
  const char *display_profile_source =
    (profile_type == DT_COLORSPACE_DISPLAY2)
    ? dt_conf_get_string_const("ui_last/display2_profile_source")
    : dt_conf_get_string_const("ui_last/display_profile_source");
  if(display_profile_source)
  {
    if(!strcmp(display_profile_source, "xatom"))
      use_colord = FALSE;
    else if(!strcmp(display_profile_source, "colord"))
      use_xatom = FALSE;
  }
#endif

  /* let's have a look at the xatom, just in case ... */
  if(use_xatom)
  {
    GtkWidget *widget = (profile_type == DT_COLORSPACE_DISPLAY2)
      ? darktable.develop->second_wnd
      : dt_ui_center(darktable.gui->ui);
    GdkWindow *window = gtk_widget_get_window(widget);
    GdkScreen *screen = gtk_widget_get_screen(widget);
    if(screen == NULL) screen = gdk_screen_get_default();

    GdkDisplay *display = gtk_widget_get_display(widget);
    int monitor = _gtk_get_monitor_num(gdk_display_get_monitor_at_window(display, window));

    char *atom_name;
    if(monitor > 0)
      atom_name = g_strdup_printf("_ICC_PROFILE_%d", monitor);
    else
      atom_name = g_strdup("_ICC_PROFILE");

    profile_source = g_strdup_printf("xatom %s", atom_name);

    GdkAtom type = GDK_NONE;
    gint format = 0;
    gdk_property_get(gdk_screen_get_root_window(screen),
                     gdk_atom_intern(atom_name, FALSE), GDK_NONE, 0,
                     64 * 1024 * 1024, FALSE, &type, &format, &buffer_size, &buffer);
    g_free(atom_name);
  }

#ifdef USE_COLORDGTK
  ask_colord = use_colord;
#endif

#elif defined GDK_WINDOWING_QUARTZ
  // every window's backing store is tagged sRGB by GTK (3.24.37 on, which
  // the build requires) and converted to the screen by macOS, so there is
  // nothing to ask: no report is sRGB, which also puts sRGB back once the
  // display profile file is cleared
#elif defined G_OS_WIN32
  GtkWidget *widget = (profile_type == DT_COLORSPACE_DISPLAY2)
      ? darktable.develop->second_wnd
      : dt_ui_center(darktable.gui->ui);
  // use the toplevel's window, which is already native. Calling
  // gdk_win32_window_get_handle() on the center widget's client-side window
  // makes GDK turn it into a native child window, which GDK then raises with
  // SetForegroundWindow() whenever the center overlay is re-allocated
  // (thumbnail hover, toasts, log messages), stealing the focus from other
  // applications (#20442).
  GdkWindow *window = gtk_widget_get_window(gtk_widget_get_toplevel(widget));
  HWND hwnd = (HWND)gdk_win32_window_get_handle(window);  // get window handle
  HMONITOR hMonitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST); // get monitor handle
  if(!hMonitor)
  {
    dt_print(DT_DEBUG_ALWAYS, "[win32 dt_colorspaces_set_display_profile] error getting monitor handle");
    goto cleanup_and_return;
  }
  MONITORINFOEXW monitorInfo;
  monitorInfo.cbSize = sizeof(MONITORINFOEXW);
  if(!GetMonitorInfoW(hMonitor, (LPMONITORINFO) &monitorInfo))  //get monitor info
  {
    dt_print(DT_DEBUG_ALWAYS, "[win32 dt_colorspaces_set_display_profile] error getting monitor info");
    goto cleanup_and_return;
  }
  // the monitor's default profile from WCS, not GDI's GetICMProfileW(): with
  // Advanced Color on, Windows treats darktable's 8-bit pixels as sRGB and
  // WCS answers "no profile", which means sRGB (Microsoft's "ICC profile
  // behavior with Advanced Color"); GIMP asks the same way (GIMP#7453)
  DISPLAY_DEVICEW device = { .cb = sizeof(DISPLAY_DEVICEW) };
  if(EnumDisplayDevicesW(monitorInfo.szDevice, 0, &device, 0))
  {
    // CLASS_MONITOR, which is 'mntr', a multi-character constant gcc warns about
    const DWORD monitor_class = 0x6D6E7472;
    BOOL per_user = FALSE;
    const WCS_PROFILE_MANAGEMENT_SCOPE scope =
      WcsGetUsePerUserProfiles(device.DeviceKey, monitor_class, &per_user) && per_user
      ? WCS_PROFILE_MANAGEMENT_SCOPE_CURRENT_USER
      : WCS_PROFILE_MANAGEMENT_SCOPE_SYSTEM_WIDE;
    DWORD name_size = 0;
    if(WcsGetDefaultColorProfileSize(scope, device.DeviceKey, CPT_ICC, CPST_NONE, 0,
                                     &name_size)
       && name_size > 0)
    {
      wchar_t *name = g_malloc0(name_size);
      if(WcsGetDefaultColorProfile(scope, device.DeviceKey, CPT_ICC, CPST_NONE, 0,
                                   name_size, name))
      {
        // a path, or a file name in the color directory. read the file
        // itself: a handle from OpenColorProfileW() is the WCS profile an
        // ICC file may embed, whose bytes are XML
        gchar *path = g_utf16_to_utf8(name, -1, NULL, NULL, NULL);
        wchar_t directory[MAX_PATH] = { 0 };
        DWORD directory_size = sizeof(directory);
        if(path && !g_path_is_absolute(path)
           && GetColorDirectoryW(NULL, directory, &directory_size))
        {
          gchar *dir = g_utf16_to_utf8(directory, -1, NULL, NULL, NULL);
          gchar *joined = dir ? g_build_filename(dir, path, NULL) : NULL;
          g_free(dir);
          g_free(path);
          path = joined;
        }
        gsize size = 0;
        if(path && g_path_is_absolute(path)
           && g_file_get_contents(path, (gchar **)&buffer, &size, NULL))
          buffer_size = size;
        g_free(path);
      }
      g_free(name);
    }
  }
  profile_source = g_strdup("windows color system");
#endif

reported:
  // the query needs no lock, and waiting for readers here rather than
  // giving up keeps a configure from leaving the previous screen's profile
  pthread_rwlock_wrlock(&self->xprofile_lock);
#ifdef USE_COLORDGTK
  query_serial = ++self->system_display_query[w];
#endif
  const dt_display_output_t before = self->outputs[w];
  // nothing usable from the platform means sRGB. with colord, its answer
  // decides, later and with the atom's profile
  profile = file_profile ? file_profile : _system_profile(self, buffer, buffer_size);
  // the hint to install a profile in the system's settings does not apply
  if(file_profile) self->system_display_hinted[w] = TRUE;
  if(!ask_colord)
  {
    changed = _system_display_set(self, w, profile);
    if(changed)
    {
      char name[512] = { 0 };
      if(profile) dt_colorspaces_get_profile_name(profile, "en", "US", name, sizeof(name));
      dt_print(DT_DEBUG_CONTROL, "[color profile] we got %s screen profile `%s'"
               " from the %s (size: %d)",
               profile ? "a new" : "no usable", profile ? name : "sRGB",
               profile_source ? profile_source : "platform", buffer_size);
    }
  }
  const dt_display_output_t after = self->outputs[w];
  pthread_rwlock_unlock(&self->xprofile_lock);
  _output_changed(w, &before, &after);
#if defined G_OS_WIN32
cleanup_and_return:
#endif
  g_free(profile_source);
  g_free(file);

#ifdef USE_COLORDGTK
  // colord answers asynchronously, and its callback decides the query
  if(ask_colord)
  {
    CdWindow *window = cd_window_new();
    GtkWidget *center_widget = w ? darktable.develop->second_wnd
                                 : dt_ui_center(darktable.gui->ui);
    _colord_query_t *query = g_new(_colord_query_t, 1);
    query->window = w;
    query->query = query_serial;
    query->atom = profile;
    cd_window_get_profile(window, center_widget, NULL,
                          _colorspaces_get_display_profile_colord_callback, query);
  }
#endif
}

static gboolean _colorspaces_is_base_name(const char *profile)
{
  const char *f = profile;
  while(*f != '\0')
  {
    if(*f == '/' || *f == '\\') return FALSE;
    f++;
  }
  return TRUE;
}

static const char *_colorspaces_get_base_name(const char *profile)
{
  const char* f = profile + strlen(profile);
  for(; f >= profile; f--)
  {
    if(*f == '/' || *f == '\\')
      return ++f;   // path separator found - return the filename
                    // only, without the leading separator
  }
  return f;         // no separator found - consider profile_name to
                    // be a "base" one
}

gboolean dt_colorspaces_is_profile_equal(const char *fullname,
                                         const char *filename)
{
  // for backward compatibility we need to also ensure that we check
  // for basename, indeed filename parameter may be in fact just a
  // basename as recorded in an iop.
  return _colorspaces_is_base_name(filename)
    ? !strcmp(_colorspaces_get_base_name(fullname), filename)
    : !strcmp(_colorspaces_get_base_name(fullname), _colorspaces_get_base_name(filename));
}

dt_colorspaces_color_profile_type_t dt_colorspaces_cicp_to_type
  (const dt_colorspaces_cicp_t *cicp,
   const char *filename)
{
  switch(cicp->color_primaries)
  {
    /* Give up immediately if unspecified */
    case DT_CICP_COLOR_PRIMARIES_UNSPECIFIED:
      if(cicp->transfer_characteristics == DT_CICP_TRANSFER_CHARACTERISTICS_UNSPECIFIED
         && cicp->matrix_coefficients == DT_CICP_MATRIX_COEFFICIENTS_UNSPECIFIED)
        return DT_COLORSPACE_NONE;
      break; /* unspecified */

    /* REC709 */
    case DT_CICP_COLOR_PRIMARIES_REC709:

      switch(cicp->transfer_characteristics)
      {
        /* SRGB */
        case DT_CICP_TRANSFER_CHARACTERISTICS_SRGB:
          return DT_COLORSPACE_SRGB;

        /* REC709 */
        case DT_CICP_TRANSFER_CHARACTERISTICS_REC709:
        case DT_CICP_TRANSFER_CHARACTERISTICS_REC601:      /* support equivalents just in case of mistagging */
        case DT_CICP_TRANSFER_CHARACTERISTICS_REC2020_10B: /* support equivalents just in case of mistagging */
        case DT_CICP_TRANSFER_CHARACTERISTICS_REC2020_12B: /* support equivalents just in case of mistagging */
          return DT_COLORSPACE_REC709;

        /* LINEAR REC709 */
        case DT_CICP_TRANSFER_CHARACTERISTICS_LINEAR:
          return DT_COLORSPACE_LIN_REC709;

        default:
          break;
      }

      break; /* REC709 */

    /* REC2020 */
    case DT_CICP_COLOR_PRIMARIES_REC2020:

      switch(cicp->transfer_characteristics)
      {
        case DT_CICP_TRANSFER_CHARACTERISTICS_SRGB:
          return DT_COLORSPACE_SRGB_TRC_REC2020;

        /* LINEAR REC2020 */
        case DT_CICP_TRANSFER_CHARACTERISTICS_LINEAR:
          return DT_COLORSPACE_LIN_REC2020;

        /* PQ REC2020 */
        case DT_CICP_TRANSFER_CHARACTERISTICS_PQ:
          return DT_COLORSPACE_PQ_REC2020;

        /* HLG REC2020 */
        case DT_CICP_TRANSFER_CHARACTERISTICS_HLG:
          return DT_COLORSPACE_HLG_REC2020;

        default:
          break;
      }

      break; /* REC2020 */

    /* P3 */
    case DT_CICP_COLOR_PRIMARIES_P3:

      switch(cicp->transfer_characteristics)
      {
        /* PQ P3 */
        case DT_CICP_TRANSFER_CHARACTERISTICS_PQ:
          return DT_COLORSPACE_PQ_P3;

        /* HLG P3 */
        case DT_CICP_TRANSFER_CHARACTERISTICS_HLG:
          return DT_COLORSPACE_HLG_P3;

        /* Display P3 */
        case DT_CICP_TRANSFER_CHARACTERISTICS_SRGB:
          return DT_COLORSPACE_DISPLAY_P3;

        default:
          break;
      }

      break; /* P3 */

    /* XYZ */
    case DT_CICP_COLOR_PRIMARIES_XYZ:

      switch(cicp->transfer_characteristics)
      {
        /* LINEAR XYZ */
        case DT_CICP_TRANSFER_CHARACTERISTICS_LINEAR:
          return DT_COLORSPACE_XYZ;

        default:
          break;
      }

      break; /* XYZ */

    default:
      break;
  }

  if(filename != NULL)
    dt_print(DT_DEBUG_IMAGEIO, "[colorin] unsupported CICP color profile"
             " for `%s': %d/%d/%d", filename,
             cicp->color_primaries,
             cicp->transfer_characteristics,
             cicp->matrix_coefficients);

  return DT_COLORSPACE_NONE;
}

static const dt_colorspaces_color_profile_t *_get_profile
  (dt_colorspaces_t *self,
   const dt_colorspaces_color_profile_type_t type,
   const char *filename,
   const dt_colorspaces_profile_direction_t direction)
{
  for(GList *iter = self->profiles; iter; iter = g_list_next(iter))
  {
    dt_colorspaces_color_profile_t *p = iter->data;
    if(((direction & DT_PROFILE_DIRECTION_IN && p->in_pos > -1)
        || (direction & DT_PROFILE_DIRECTION_OUT && p->out_pos > -1)
        || (direction & DT_PROFILE_DIRECTION_WORK && p->work_pos > -1)
        || (direction & DT_PROFILE_DIRECTION_DISPLAY && p->display)
        || (direction & DT_PROFILE_DIRECTION_DISPLAY2 && p->display2))
       && (p->type == type
           && (type != DT_COLORSPACE_FILE
               || dt_colorspaces_is_profile_equal(p->filename, filename))))
    {
      return p;
    }
  }

  return NULL;
}

const dt_colorspaces_color_profile_t *dt_colorspaces_get_profile
  (const dt_colorspaces_color_profile_type_t type,
   const char *filename,
   const dt_colorspaces_profile_direction_t direction)
{
  return _get_profile(darktable.color_profiles, type, filename, direction);
}

// Copied from dcraw's pseudoinverse()
static void dt_colorspaces_pseudoinverse(double (*in)[3],
                                         double (*out)[3],
                                         const int size)
{
  double work[3][6];

  for(int i = 0; i < 3; i++) {
    for(int j = 0; j < 6; j++)
      work[i][j] = j == i+3;
    for(int j = 0; j < 3; j++)
      for(int k = 0; k < size; k++)
        work[i][j] += in[k][i] * in[k][j];
  }
  for(int i = 0; i < 3; i++) {
    double num = work[i][i];
    for(int j = 0; j < 6; j++)
      work[i][j] /= num;
    for(int k = 0; k < 3; k++) {
      if(k==i) continue;
      num = work[k][i];
      for(int j = 0; j < 6; j++)
        work[k][j] -= work[i][j] * num;
    }
  }
  for(int i = 0; i < size; i++)
    for(int j = 0; j < 3; j++)
    {
      out[i][j] = 0.0f;
      for(int k = 0; k < 3; k++)
        out[i][j] += work[j][k+3] * in[i][k];
    }
}

gboolean dt_colorspaces_conversion_matrices_xyz(const float adobe_XYZ_to_CAM[4][3],
                                                float in_XYZ_to_CAM[9],
                                                double XYZ_to_CAM[4][3],
                                                double CAM_to_XYZ[3][4])
{
  if(dt_is_valid_colormatrix(in_XYZ_to_CAM[0]))
  {
    for(int i = 0; i < 9; i++)
        XYZ_to_CAM[i/3][i%3] = (double) in_XYZ_to_CAM[i];
    for(int i = 0; i < 3; i++)
      XYZ_to_CAM[3][i] = 0.0f;
  }
  else
  {
    if(!dt_is_valid_colormatrix(adobe_XYZ_to_CAM[0][0]))
      return FALSE;

    for(int i = 0; i < 4; i++)
      for(int j = 0; j < 3; j++)
        XYZ_to_CAM[i][j] = (double)adobe_XYZ_to_CAM[i][j];
  }

  // Invert the matrix
  double inverse[4][3];
  dt_colorspaces_pseudoinverse (XYZ_to_CAM, inverse, 4);
  for(int i = 0; i < 3; i++)
    for(int j = 0; j < 4; j++)
      CAM_to_XYZ[i][j] = inverse[j][i];

  return TRUE;
}

// Converted from dcraw's cam_xyz_coeff()
gboolean dt_colorspaces_conversion_matrices_rgb(const float adobe_XYZ_to_CAM[4][3],
                                                double out_RGB_to_CAM[4][3],
                                                double out_CAM_to_RGB[3][4],
                                                const float *embedded_matrix,
                                                double mul[4])
{
  double RGB_to_CAM[4][3];

  float XYZ_to_CAM[4][3];
  dt_mark_colormatrix_invalid(&XYZ_to_CAM[0][0]);

  if(embedded_matrix == NULL || !dt_is_valid_colormatrix(embedded_matrix[0]))
  {
    for(int k=0; k<4; k++)
      for(int i=0; i<3; i++)
        XYZ_to_CAM[k][i] = adobe_XYZ_to_CAM[k][i];
  }
  else
  {
    // keep in sync with reload_defaults from colorin.c
    // embedded matrix is used with higher priority than standard one
    XYZ_to_CAM[0][0] = embedded_matrix[0];
    XYZ_to_CAM[0][1] = embedded_matrix[1];
    XYZ_to_CAM[0][2] = embedded_matrix[2];

    XYZ_to_CAM[1][0] = embedded_matrix[3];
    XYZ_to_CAM[1][1] = embedded_matrix[4];
    XYZ_to_CAM[1][2] = embedded_matrix[5];

    XYZ_to_CAM[2][0] = embedded_matrix[6];
    XYZ_to_CAM[2][1] = embedded_matrix[7];
    XYZ_to_CAM[2][2] = embedded_matrix[8];
  }

  if(!dt_is_valid_colormatrix(XYZ_to_CAM[0][0]))
    return FALSE;

  static const double RGB_to_XYZ[3][3] = {
  // sRGB D65
    { 0.412453, 0.357580, 0.180423 },
    { 0.212671, 0.715160, 0.072169 },
    { 0.019334, 0.119193, 0.950227 },
  };

  // Multiply RGB matrix
  for(int i = 0; i < 4; i++)
    for(int j = 0; j < 3; j++)
    {
      RGB_to_CAM[i][j] = 0.0;
      for(int k = 0; k < 3; k++)
        RGB_to_CAM[i][j] += XYZ_to_CAM[i][k] * RGB_to_XYZ[k][j];
    }

  // Normalize cam_rgb so that cam_rgb * (1,1,1) is (1,1,1,1)
  for(int i = 0; i < 4; i++) {
    double num = 0.0;
    for(int j = 0; j < 3; j++)
      num += RGB_to_CAM[i][j];
    for(int j = 0; j < 3; j++)
       RGB_to_CAM[i][j] /= num;
    if(mul) mul[i] = 1.0 / num;
  }

  if(out_RGB_to_CAM)
    for(int i = 0; i < 4; i++)
      for(int j = 0; j < 3; j++)
        out_RGB_to_CAM[i][j] = RGB_to_CAM[i][j];

  if(out_CAM_to_RGB)
  {
    // Invert the matrix
    double inverse[4][3];
    dt_colorspaces_pseudoinverse (RGB_to_CAM, inverse, 4);
    for(int i = 0; i < 3; i++)
      for(int j = 0; j < 4; j++)
        out_CAM_to_RGB[i][j] = inverse[j][i];
  }

  return TRUE;
}

void dt_colorspaces_cygm_apply_coeffs_to_rgb(float *out,
                                             const float *in,
                                             const int num,
                                             double RGB_to_CAM[4][3],
                                             double CAM_to_RGB[3][4],
                                             const dt_aligned_pixel_t coeffs)
{
  // Create the CAM to RGB with applied WB matrix
  double CAM_to_RGB_WB[3][4];
  for(int a=0; a<3; a++)
    for(int b=0; b<4; b++)
      CAM_to_RGB_WB[a][b] = CAM_to_RGB[a][b] * coeffs[b];

  // Create the RGB->RGB+WB matrix
  double RGB_to_RGB_WB[3][3];
  for(int a=0; a<3; a++)
    for(int b=0; b<3; b++) {
      RGB_to_RGB_WB[a][b] = 0.0f;
      for(int c=0; c<4; c++)
        RGB_to_RGB_WB[a][b] += CAM_to_RGB_WB[a][c] * RGB_to_CAM[c][b];
    }

  DT_OMP_FOR(shared(RGB_to_RGB_WB))
  for(int i = 0; i < num; i++)
  {
    const float *inpos = &in[i*4];
    float *outpos = &out[i*4];
    outpos[0]=outpos[1]=outpos[2] = 0.0f;
    for(int a=0; a<3; a++)
      for(int b=0; b<3; b++)
        outpos[a] += RGB_to_RGB_WB[a][b] * inpos[b];
  }
}

void dt_colorspaces_cygm_to_rgb(float *out,
                                const int num,
                                const double CAM_to_RGB[3][4])
{
  DT_OMP_FOR()
  for(int i = 0; i < num; i++)
  {
    float *in = &out[i*4];
    dt_aligned_pixel_t o = {0.0f, 0.0f, 0.0f};
    for(int c = 0; c < 3; c++)
      for(int k = 0; k < 4; k++)
        o[c] += CAM_to_RGB[c][k] * in[k];
    for(int c = 0; c < 3; c++)
      in[c] = o[c];
  }
}

void dt_colorspaces_rgb_to_cygm(float *out,
                                const int num,
                                const double RGB_to_CAM[4][3])
{
  DT_OMP_FOR()
  for(int i = 0; i < num; i++)
  {
    float *in = &out[i*3];  //FIXME: is this correct or should it be i*4 ?
    dt_aligned_pixel_t o = {0.0f, 0.0f, 0.0f, 0.0f};
    for(int c = 0; c < 4; c++)
      for(int k = 0; k < 3; k++)
        o[c] += RGB_to_CAM[c][k] * in[k];
    for(int c = 0; c < 4; c++)
      in[c] = o[c];
  }
}

void cmsCIEXYZ_to_xy(const cmsCIEXYZ *const cmsXYZ,
                     float xy[2])
{
  dt_aligned_pixel_t XYZ = { cmsXYZ->X, cmsXYZ->Y, cmsXYZ->Z, 0.f };
  dt_aligned_pixel_t xyY;
  dt_D50_XYZ_to_xyY(XYZ, xyY);
  xy[0] = xyY[0];
  xy[1] = xyY[1];
}

gboolean dt_colorspaces_get_primaries_and_whitepoint_from_profile(cmsHPROFILE prof,
                                                                  float primaries[3][2],
                                                                  float whitepoint[2])
{
  cmsCIEXYZ *red_color = cmsReadTag(prof, cmsSigRedColorantTag);
  cmsCIEXYZ *green_color = cmsReadTag(prof, cmsSigGreenColorantTag);
  cmsCIEXYZ *blue_color = cmsReadTag(prof, cmsSigBlueColorantTag);
  cmsCIEXYZ *white_color = cmsReadTag(prof, cmsSigMediaWhitePointTag);

  if(!red_color || !green_color || !blue_color || !white_color) return FALSE;

  cmsCIEXYZ_to_xy(red_color, primaries[0]);
  cmsCIEXYZ_to_xy(green_color, primaries[1]);
  cmsCIEXYZ_to_xy(blue_color, primaries[2]);
  cmsCIEXYZ_to_xy(white_color, whitepoint);

  return TRUE;
}

static inline float _sanitizeY(const float y)
{
  if (y < FLT_EPSILON && y >= 0)
  {
    return FLT_EPSILON;
  }
  else if (y < 0 && y > -FLT_EPSILON)
  {
    return -FLT_EPSILON;
  }
  else
  {
    return y;
  }
}

void dt_make_transposed_matrices_from_primaries_and_whitepoint(const float primaries[3][2],
                                                               const float whitepoint[2],
                                                               dt_colormatrix_t RGB_to_XYZ_transposed)
{
  // http://www.brucelindbloom.com/index.html?Eqn_RGB_XYZ_Matrix.html
  dt_colormatrix_t primaries_matrix = { { 0.f } };
  for(size_t i = 0; i < 3; i++)
  {
    const float y = _sanitizeY(primaries[i][1]);
    // N.B. compared to linked equations, our matrix is transposed
    primaries_matrix[i][0] = primaries[i][0] / y;
    primaries_matrix[i][1] = 1.f;
    primaries_matrix[i][2] = (1.f - primaries[i][0] - y) / y;
  }

  dt_colormatrix_t primaries_inverse = { { 0.f } };
  mat3SSEinv(primaries_inverse, primaries_matrix);
  dt_aligned_pixel_t scale;
  const float y = _sanitizeY(whitepoint[1]);
  const dt_aligned_pixel_t XYZ_white
      = { whitepoint[0] / y, 1.f, (1.f - whitepoint[0] - y) / y };
  dt_apply_transposed_color_matrix(XYZ_white, primaries_inverse, scale);

  for(size_t i = 0; i < 3; i++)
    for(size_t j = 0; j < 3; j++) RGB_to_XYZ_transposed[i][j] = scale[i] * primaries_matrix[i][j];
}

// exhaustive switch with no default: when dt_colorspaces_color_profile_type_t
// gains a new value, the compiler warns and forces this list to be updated;
// DT_COLORSPACE_NONE and DT_COLORSPACE_FILE require additional context and are
// handled by callers
gboolean dt_colorspaces_profile_is_wide_gamut(const dt_colorspaces_color_profile_type_t type)
{
  switch(type)
  {
    // wider than sRGB
    case DT_COLORSPACE_ADOBERGB:
    case DT_COLORSPACE_PROPHOTO_RGB:
    case DT_COLORSPACE_SRGB_TRC_REC2020:
    case DT_COLORSPACE_LIN_REC2020:
    case DT_COLORSPACE_PQ_REC2020:
    case DT_COLORSPACE_HLG_REC2020:
    case DT_COLORSPACE_PQ_P3:
    case DT_COLORSPACE_HLG_P3:
    case DT_COLORSPACE_DISPLAY_P3:
    case DT_COLORSPACE_FORWARD_MATRIX:
      return TRUE;

    // sRGB primaries (gamma may differ but gamut is the same)
    case DT_COLORSPACE_SRGB:
    case DT_COLORSPACE_REC709:
    case DT_COLORSPACE_LIN_REC709:
      return FALSE;

    // non-RGB / internal / pseudo profiles — not wide-gamut
    case DT_COLORSPACE_NONE:
    case DT_COLORSPACE_FILE:
    case DT_COLORSPACE_XYZ:
    case DT_COLORSPACE_LAB:
    case DT_COLORSPACE_INFRARED:
    case DT_COLORSPACE_DISPLAY:
    case DT_COLORSPACE_DISPLAY2:
    case DT_COLORSPACE_EMBEDDED_ICC:
    case DT_COLORSPACE_EMBEDDED_MATRIX:
    case DT_COLORSPACE_DNG_LOOK:
    case DT_COLORSPACE_STANDARD_MATRIX:
    case DT_COLORSPACE_ENHANCED_MATRIX:
    case DT_COLORSPACE_VENDOR_MATRIX:
    case DT_COLORSPACE_ALTERNATE_MATRIX:
    case DT_COLORSPACE_BRG:
    case DT_COLORSPACE_LAST:
      return FALSE;
  }
  return FALSE;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
