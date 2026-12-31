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

// Regression test: exporting with "exif data" on and "geo tags" off must not
// leak location data, neither the Exif.GPSInfo.* keys nor the GPS keys that
// cameras store in vendor XMP namespaces (DJI drones, sidecar .xmp).

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <setjmp.h>
// Exiv2 pulls in <iostream>, whose std::basic_ios::fail() cmocka's fail()
// macro would rewrite, so the C++ headers come before cmocka.h
#include <exiv2/exiv2.hpp>
#include <lcms2.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

extern "C"
{
#include <cmocka.h>
}

#include "common/darktable.h"
#include "common/exif.h"
#include "common/image.h"

// no C++ guards in these
extern "C"
{
#include "common/film.h"
#include "catalog_fixture.h"
}

// a minimal valid JPEG, 8x8 grey
static const unsigned char tiny_jpg[] = {
  0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01,
  0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xff, 0xdb, 0x00, 0x43,
  0x00, 0x10, 0x0b, 0x0c, 0x0e, 0x0c, 0x0a, 0x10, 0x0e, 0x0d, 0x0e, 0x12,
  0x11, 0x10, 0x13, 0x18, 0x28, 0x1a, 0x18, 0x16, 0x16, 0x18, 0x31, 0x23,
  0x25, 0x1d, 0x28, 0x3a, 0x33, 0x3d, 0x3c, 0x39, 0x33, 0x38, 0x37, 0x40,
  0x48, 0x5c, 0x4e, 0x40, 0x44, 0x57, 0x45, 0x37, 0x38, 0x50, 0x6d, 0x51,
  0x57, 0x5f, 0x62, 0x67, 0x68, 0x67, 0x3e, 0x4d, 0x71, 0x79, 0x70, 0x64,
  0x78, 0x5c, 0x65, 0x67, 0x63, 0xff, 0xc0, 0x00, 0x0b, 0x08, 0x00, 0x08,
  0x00, 0x08, 0x01, 0x01, 0x11, 0x00, 0xff, 0xc4, 0x00, 0x14, 0x00, 0x01,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0xff, 0xc4, 0x00, 0x14, 0x10, 0x01, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0xff, 0xda, 0x00, 0x08, 0x01, 0x01, 0x00, 0x00, 0x3f, 0x00,
  0x3f, 0xff, 0xd9
};
static const unsigned int tiny_jpg_len = 159;

static gchar *_dir = NULL;
static gchar *_src = NULL;
static gchar *_dst = NULL;
static dt_imgid_t _imgid = NO_IMGID;
static size_t _icc_size = 0;

static int _write_jpg(const char *path)
{
  return g_file_set_contents(path, (const gchar *)tiny_jpg, (gssize)tiny_jpg_len, NULL) ? 0 : -1;
}

static int _setup(void **state)
{
  if(dt_test_catalog_setup(state)) return -1;

  try
  {
    _dir = g_dir_make_tmp("dt-export-geotag-XXXXXX", NULL);
    if(!_dir) return -1;
    _src = g_build_filename(_dir, "src.jpg", NULL);
    _dst = g_build_filename(_dir, "dst.jpg", NULL);

    // may already be known to exiv2
    try
    {
      Exiv2::XmpProperties::ns("drone-dji");
    }
    catch(const Exiv2::Error &)
    {
      Exiv2::XmpProperties::registerNs("http://www.dji.com/drone-dji/1.0/", "drone-dji");
    }

    if(_write_jpg(_src)) return -1;

    {
      std::unique_ptr<Exiv2::Image> img = Exiv2::ImageFactory::open(_src);
      img->readMetadata();
      Exiv2::XmpData &xmp = img->xmpData();
      xmp["Xmp.drone-dji.GPSLatitude"] = "48.856614";
      xmp["Xmp.drone-dji.AbsoluteAltitude"] = "+95.20";
      xmp["Xmp.drone-dji.GimbalYawDegree"] = "-12.30";
      xmp["Xmp.aux.Lens"] = "24.0 mm f/2.8";
      img->writeMetadata();
    }

    // sidecar of the source image, with a location only it has
    {
      Exiv2::XmpData side;
      side["Xmp.drone-dji.LRFTargetLat"] = "48.857001";
      std::string packet;
      Exiv2::XmpParser::encode(packet, side);
      gchar *sidecar = g_strconcat(_src, ".xmp", NULL);
      const gboolean ok = g_file_set_contents(sidecar, packet.c_str(), (gssize)packet.size(), NULL);
      g_free(sidecar);
      if(!ok) return -1;
    }

    dt_film_t film;
    dt_film_init(&film);
    const dt_filmid_t filmid = dt_film_new(&film, _dir);
    dt_film_cleanup(&film);
    if(!dt_is_valid_filmid(filmid)) return -1;

    _imgid = dt_image_import(filmid, _src, TRUE, FALSE);
    if(!dt_is_valid_imgid(_imgid)) return -1;
  }
  catch(const Exiv2::Error &e)
  {
    fprintf(stderr, "setup: %s\n", e.what());
    return -1;
  }
  return 0;
}

static int _teardown(void **state)
{
  if(_src)
  {
    gchar *sidecar = g_strconcat(_src, ".xmp", NULL);
    g_remove(sidecar);
    g_free(sidecar);
    g_remove(_src);
  }
  if(_dst) g_remove(_dst);
  if(_dir) g_rmdir(_dir);
  g_free(_src);
  g_free(_dst);
  g_free(_dir);
  _src = _dst = _dir = NULL;
  return dt_test_catalog_teardown(state);
}

// the export input: darktable writes an Exif blob and an ICC profile into the
// file before dt_exif_xmp_attach_export() adds the XMP packet
static void _prepare_dst(void)
{
  if(_write_jpg(_dst)) fail_msg("cannot write %s", _dst);

  cmsHPROFILE profile = cmsCreate_sRGBProfile();
  cmsUInt32Number size = 0;
  cmsSaveProfileToMem(profile, NULL, &size);
  std::vector<cmsUInt8Number> bytes(size);
  cmsSaveProfileToMem(profile, bytes.data(), &size);
  cmsCloseProfile(profile);
  _icc_size = size;

  std::unique_ptr<Exiv2::Image> img = Exiv2::ImageFactory::open(_dst);
  img->readMetadata();
  Exiv2::ExifData &exif = img->exifData();
  exif["Exif.Image.Make"] = "DJI";
  exif["Exif.Photo.ExposureTime"] = "1/250";
  exif["Exif.Photo.ISOSpeedLatitudeyyy"] = uint32_t(100);
  exif["Exif.GPSInfo.GPSLatitude"] = "48/1 51/1 24/1";
  exif["Exif.GPSInfo.GPSDestLatitude"] = "48/1 51/1 30/1";

  Exiv2::DataBuf buf(bytes.data(), size);
#if EXIV2_TEST_VERSION(0, 28, 0)
  img->setIccProfile(std::move(buf), true);
#else
  img->setIccProfile(buf, true);
#endif
  img->writeMetadata();
}

static std::unique_ptr<Exiv2::Image> _export(const int32_t flags)
{
  _prepare_dst();

  dt_export_metadata_t m = { 0 };
  m.flags = flags;
  m.list = NULL;
  // returns TRUE on error
  assert_false(dt_exif_xmp_attach_export(_imgid, _dst, &m, NULL, NULL));

  std::unique_ptr<Exiv2::Image> img = Exiv2::ImageFactory::open(_dst);
  img->readMetadata();
  return img;
}

static bool _has_xmp(Exiv2::Image &img, const char *key)
{
  Exiv2::XmpData &xmp = img.xmpData();
  return xmp.findKey(Exiv2::XmpKey(key)) != xmp.end();
}

static bool _has_exif(Exiv2::Image &img, const char *key)
{
  Exiv2::ExifData &exif = img.exifData();
  return exif.findKey(Exiv2::ExifKey(key)) != exif.end();
}

static void _assert_icc(Exiv2::Image &img)
{
  assert_true(img.iccProfileDefined());
#if EXIV2_TEST_VERSION(0, 28, 0)
  assert_int_equal(img.iccProfile().size(), _icc_size);
#else
  assert_int_equal(img.iccProfile()->size_, _icc_size);
#endif
}

static void test_exif_without_geotag(void **state)
{
  (void)state;
  try
  {
    std::unique_ptr<Exiv2::Image> img = _export(DT_META_EXIF);

    assert_false(_has_xmp(*img, "Xmp.drone-dji.GPSLatitude"));
    assert_false(_has_xmp(*img, "Xmp.drone-dji.AbsoluteAltitude"));
    assert_false(_has_xmp(*img, "Xmp.drone-dji.LRFTargetLat"));
    assert_false(_has_exif(*img, "Exif.GPSInfo.GPSLatitude"));
    assert_false(_has_exif(*img, "Exif.GPSInfo.GPSDestLatitude"));

    assert_true(_has_exif(*img, "Exif.Image.Make"));
    assert_true(_has_exif(*img, "Exif.Photo.ExposureTime"));
    assert_true(_has_exif(*img, "Exif.Photo.ISOSpeedLatitudeyyy"));
    assert_true(_has_xmp(*img, "Xmp.aux.Lens"));
    assert_true(_has_xmp(*img, "Xmp.drone-dji.GimbalYawDegree"));
    _assert_icc(*img);
  }
  catch(const Exiv2::Error &e)
  {
    fail_msg("%s", e.what());
  }
}

static void test_exif_with_geotag(void **state)
{
  (void)state;
  try
  {
    std::unique_ptr<Exiv2::Image> img = _export(DT_META_EXIF | DT_META_GEOTAG);

    assert_true(_has_xmp(*img, "Xmp.drone-dji.GPSLatitude"));
    assert_true(_has_xmp(*img, "Xmp.drone-dji.LRFTargetLat"));
    assert_true(_has_exif(*img, "Exif.GPSInfo.GPSDestLatitude"));
    _assert_icc(*img);
  }
  catch(const Exiv2::Error &e)
  {
    fail_msg("%s", e.what());
  }
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_exif_without_geotag),
    cmocka_unit_test(test_exif_with_geotag),
  };
  return cmocka_run_group_tests(tests, _setup, _teardown);
}
