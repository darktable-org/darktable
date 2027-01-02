/* Copyright (C) 2026 darktable developers.
 * SPDX-License-Identifier: GPL-3.0-or-later */

#define _DARWIN_C_SOURCE
#include "imageio/format/heif_apple.h"

#import <CoreImage/CoreImage.h>
#import <ImageIO/ImageIO.h>

#include <cmath>
#include <exiv2/exiv2.hpp>
#include "common/darktable.h"

bool dt_heif_gainmap_supported(void)
{
  if(@available(macOS 15.0, *)) return true;
  return false;
}

// pass filtered TIFF metadata through a container ImageIO can read
// writing metadata after encoding can strip the gain map on odd image sizes
static NSData *_metadata_container(const void *exif, const int exif_len, const char *xmp)
{
  NSData *data = nil;
  dt_pthread_mutex_lock(&darktable.exiv2_threadsafe);
  try
  {
    Exiv2::ExifData fields;
    Exiv2::ExifParser::decode(fields, static_cast<const uint8_t *>(exif), exif_len);
    auto image = Exiv2::ImageFactory::create(Exiv2::ImageType::jpeg);
    image->setExifData(fields);
    if(xmp && *xmp) image->setXmpPacket(xmp);
    image->writeMetadata();
    auto &io = image->io();
    if(io.open() == 0)
    {
      const auto bytes = io.mmap();
      if(bytes) data = [NSData dataWithBytes:bytes length:io.size()];
      io.munmap();
      io.close();
    }
  }
  catch(const std::exception &error)
  {
    dt_print(DT_DEBUG_IMAGEIO, "[heif] failed to read export metadata: %s", error.what());
  }
  dt_pthread_mutex_unlock(&darktable.exiv2_threadsafe);
  return data;
}

static CIImage *_set_metadata(CIImage *base, const void *exif, const int exif_len, const char *xmp)
{
  NSData *data = _metadata_container(exif, exif_len, xmp);
  if(!data) return nil;
  CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
  if(!source) return nil;
  NSDictionary *properties = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL));
  CFRelease(source);
  if(!properties) return nil;

  // omit container dimensions and orientation, the export pipeline already applied them
  NSMutableDictionary *metadata = [NSMutableDictionary dictionary];
  for(NSString *key in @[(__bridge NSString *)kCGImagePropertyTIFFDictionary,
                         (__bridge NSString *)kCGImagePropertyExifDictionary,
                         (__bridge NSString *)kCGImagePropertyExifAuxDictionary,
                         (__bridge NSString *)kCGImagePropertyGPSDictionary,
                         (__bridge NSString *)kCGImagePropertyIPTCDictionary])
    if(properties[key]) metadata[key] = properties[key];
  return [base imageBySettingProperties:metadata];
}

API_AVAILABLE(macos(15.0))
static CIImage *_pq_image(const uint16_t *pq, const size_t width, const size_t height,
                          const float headroom)
{
  const size_t stride = width * 3 * sizeof(uint16_t);
  CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceITUR_2100_PQ);
  if(!space) return nil;
  CGDataProviderRef data = CGDataProviderCreateWithData(NULL, pq, height * stride, NULL);
  CGImageRef image = data ? CGImageCreateWithContentHeadroom(
    headroom, width, height, 16, 48, stride, space,
    kCGImageAlphaNone | kCGImageByteOrder16Host, data, NULL, false, kCGRenderingIntentDefault) : NULL;
  if(data) CGDataProviderRelease(data);
  CGColorSpaceRelease(space);
  if(!image) return nil;
  CIImage *result = [CIImage imageWithCGImage:image];
  CGImageRelease(image);
  return result;
}

API_AVAILABLE(macos(15.0))
static bool _has_gainmap(NSData *file)
{
  CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)file, NULL);
  if(!source) return false;
  CFDictionaryRef map = CGImageSourceCopyAuxiliaryDataInfoAtIndex(
    source, CGImageSourceGetPrimaryImageIndex(source), kCGImageAuxiliaryDataTypeISOGainMap);
  CFRelease(source);
  if(!map) return false;
  CFRelease(map);
  return true;
}

bool dt_heif_write_gainmap(const char *filename, const float *sdr, const uint16_t *pq,
                           const float headroom, const int width, const int height,
                           const int depth, const int quality, const bool display_p3,
                           const void *exif, const int exif_len, const char *xmp)
{
  if(!filename || !sdr || !pq || width <= 0 || height <= 0 || (depth != 8 && depth != 10)
     || quality < 0 || quality > 100 || !std::isfinite(headroom) || headroom < 1.0f
     || (size_t)width > SIZE_MAX / (4 * sizeof(float)) / height)
    return false;

  if(@available(macOS 15.0, *))
  {
    @autoreleasepool
    {
      CIImage *hdr = _pq_image(pq, width, height, headroom);
      if(!hdr) return false;

      const size_t stride = (size_t)width * 4 * sizeof(float);
      NSData *pixels = [NSData dataWithBytesNoCopy:const_cast<float *>(sdr)
                                           length:stride * height freeWhenDone:NO];
      CGColorSpaceRef space = CGColorSpaceCreateWithName(display_p3 ? kCGColorSpaceDisplayP3
                                                                      : kCGColorSpaceSRGB);
      if(!space) return false;
      CIImage *base = [CIImage imageWithBitmapData:pixels bytesPerRow:stride
                                              size:CGSizeMake(width, height)
                                            format:kCIFormatRGBXf colorSpace:space];
      if(base && exif && exif_len > 0) base = _set_metadata(base, exif, exif_len, xmp);

      NSData *output = nil;
      NSError *error = nil;
      if(base)
      {
        CIContext *context = [CIContext contextWithOptions:@{ kCIContextCacheIntermediates: @NO }];
        NSDictionary *options = @{
          kCIImageRepresentationHDRImage: hdr,
          kCIImageRepresentationHDRGainMapAsRGB: @YES,
          (__bridge NSString *)kCGImageDestinationLossyCompressionQuality: @(quality / 100.0)
        };
        output = depth == 10
          ? [context HEIF10RepresentationOfImage:base colorSpace:space options:options error:&error]
          : [context HEIFRepresentationOfImage:base format:kCIFormatRGBX8 colorSpace:space options:options];
      }
      CGColorSpaceRelease(space);

      // a valid Core Image result can still lack the requested auxiliary image
      if(!output || !_has_gainmap(output))
      {
        dt_print(DT_DEBUG_IMAGEIO, "[heif] %s",
                 error ? error.localizedDescription.UTF8String : "missing ISO gain map");
        return false;
      }
      NSString *path = [NSString stringWithUTF8String:filename];
      return path && [output writeToFile:path options:NSDataWritingAtomic error:&error];
    }
  }
  return false;
}
