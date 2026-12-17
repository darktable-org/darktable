/*
    This file is part of darktable,
    Copyright (C) 2009-2024 darktable developers.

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

#include "common/colorspaces.h"
#include "common/image.h"
#include "develop/pixelpipe.h"

/** wrapper around exiv2, C++ */
G_BEGIN_DECLS

typedef enum dt_dng_illuminant_t // from adobes dng_sdk
{
	DT_LS_Unknown              =  0,
	DT_LS_Daylight             =  1,
	DT_LS_Fluorescent          =  2,
	DT_LS_Tungsten             =  3,
	DT_LS_Flash                =  4,
	DT_LS_FineWeather          =  9,
	DT_LS_CloudyWeather        = 10,
	DT_LS_Shade                = 11,
	DT_LS_DaylightFluorescent  = 12, // D  5700 - 7100K
	DT_LS_DayWhiteFluorescent  = 13, // N  4600 - 5500K
	DT_LS_CoolWhiteFluorescent = 14, // W  3800 - 4500K
	DT_LS_WhiteFluorescent     = 15, // WW 3250 - 3800K
	DT_LS_WarmWhiteFluorescent = 16, // L  2600 - 3250K
	DT_LS_StandardLightA       = 17,
	DT_LS_StandardLightB       = 18,
	DT_LS_StandardLightC       = 19,
	DT_LS_D55                  = 20,
	DT_LS_D65                  = 21,
	DT_LS_D75                  = 22,
	DT_LS_D50                  = 23,
	DT_LS_ISOStudioTungsten    = 24,
	DT_LS_Other                = 25 // in SDK this is 255, in dt this is the last defined
} dt_dng_illuminant_t;

// stores hard-coded crop factors for models for which we can't calculate the correct value
struct dt_model_cropfactor
{
  const char *model;
  float cropfactor;
};

typedef struct dt_dng_illuminant_data_t
{
    int temp;
    char name[28];
    float xy[2];
    float CA[9];
} dt_dng_illuminant_data_t;

/** set the list of available tags from Exvi2 */
void dt_exif_set_exiv2_taglist();

/** get the list of available tags from Exvi2 */
/** must not be freed */
const GList* dt_exif_get_exiv2_taglist();

/** ensure DateTime string is in canonical EXIF format */
void dt_exif_sanitize_datetime(char *datetime);

/** read metadata from file with full path name, XMP data trumps IPTC data trumps EXIF data, store to image
 * struct. returns TRUE if no success. */
gboolean dt_exif_read(dt_image_t *img, const char *path);

/** the pixel dimensions of `path`, from its metadata alone: no pixels are
    decoded. Unlike dt_exif_read(), it reads no IPTC, XMP or other metadata
    (creator, rights, tags, GPS), which --harvest-masks-xmp promises not to
    read. FALSE if the file cannot be opened or declares no size, leaving
    *width and *height untouched */
gboolean dt_exif_get_dimensions(const char *path, int *width, int *height);

/** read exif data to image struct from given data blob, wherever you got it from.
    returns TRUE in case of an error */
gboolean dt_exif_read_from_blob(dt_image_t *img, uint8_t *blob, const int size);

/** allocate an EXIF blob for the rendered profile and dimensions and return its length */
int dt_exif_read_blob(uint8_t **blob, const char *path, const dt_imgid_t imgid,
                      const dt_colorspaces_color_profile_type_t profile, const int out_width,
                      const int out_height, const gboolean dng_mode);

/** Reads exif tags that are not cached in the database */
void dt_exif_img_check_additional_tags(dt_image_t *img, const char *filename);

/** write blob to file exif. merges with existing exif information.*/
int dt_exif_write_blob(uint8_t *blob, uint32_t size, const char *path, const int compressed);

/** stamp the file as neural restore output. call AFTER
 * dt_exif_write_blob(), which would otherwise overwrite it with the
 * source image's metadata. */
gboolean dt_exif_xmp_write_neural_restore(const char *path, const char *task);

/** write xmp sidecar file. */
/** if force_write is FALSE, the current contents of the sidecar file are compared against what
    would be written, and the write is skipped if they are the same.  This preserves the sidecar
    timestamp for the case where multiple computers share a drive and the crawler is used to
    find new edits. */
gboolean dt_exif_xmp_write(const dt_imgid_t imgid, const char *filename, const gboolean force_write);

/** write xmp packet inside an image. */
gboolean dt_exif_xmp_attach_export(const dt_imgid_t imgid, const char *filename, void *metadata,
    dt_develop_t *dev, dt_dev_pixelpipe_t *pipe, gboolean keep_format_xmp);

/** get the xmp blob for imgid. */
char *dt_exif_xmp_read_string(const dt_imgid_t imgid);

/** read xmp sidecar file. Returns TRUE in case of any error*/
gboolean dt_exif_xmp_read(dt_image_t *img, const char *filename, const gboolean history_only);

/** apply default import metadata */
void dt_exif_apply_default_metadata(dt_image_t *img);

/** fetch largest exif thumbnail jpg bytestream into buffer. Returns TRUE in case of any error */
gboolean dt_exif_get_thumbnail(const char *path, uint8_t **buffer, size_t *size, char **mime_type);

/** thread safe init and cleanup. */
void dt_exif_init();
void dt_exif_cleanup();

/** encode / decode op params */
char *dt_exif_xmp_encode(const unsigned char *input, const int len, int *output_len);
char *dt_exif_xmp_encode_internal(const unsigned char *input, const int len, int *output_len, gboolean do_compress);
unsigned char *dt_exif_xmp_decode(const char *input, const int len, int *output_len);

/** look for color space hints in data and tell the caller if it's sRGB, AdobeRGB or something else. used for mipmaps */
dt_colorspaces_color_profile_type_t dt_exif_get_color_space(const uint8_t *data, size_t size);

/** look for basic info in data. used import jobs */
void dt_exif_get_basic_data(const uint8_t *data, size_t size, dt_image_basic_exif_t *basic_exif);

G_END_DECLS

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
