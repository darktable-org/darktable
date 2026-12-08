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

#include "common.h"
#pragma OPENCL FP_CONTRACT OFF

#define HOMOGENITY_EPS 1e-10f

// directions along the both axes and both diagonals
constant const char2 dir[4] = { (char2)(1, 0), (char2)(0, 1), (char2)(1, 1), (char2)(-1, 1) };

// all possible offsets of a neighboring pixel in x/y directions
constant const char2 nboff[4] = { (char2)(1, 0), (char2)(0, 1), (char2)(-1, 0), (char2)(0, -1) };

int
hexidx1(const char2 hex, const int stride)
{
  return mad24(hex.y, stride, hex.x);
}

int
hexidx4(const char2 hex, const int stride)
{
  return mul24(mad24(hex.y, stride, hex.x), 4);
}

// copy image from image object to buffer.
kernel void
markesteijn_initial_copy(read_only image2d_t in, global float *rgb, const int width, const int height,
                         const int yoff, global const unsigned char (*const xtrans)[6])
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);

  if(x >= width || y >= height) return;

  global float *pix = rgb + 4 * mad24(y, width, x);

  // yoff is a multiple of 6 so the pattern phase is the same as in the full frame
  const int f = FCxtrans(y, x, xtrans);

  const float p = fmax(0.0f, Areadsingle(in, x, y + yoff));

  for(int c = 0; c < 3; c++)
    pix[c] = (c == f) ? p : 0.0f;
}


// find minimum and maximum allowed green values of red/blue pixel pairs
kernel void
markesteijn_green_minmax(global float *rgb, global float *gminmax, const int width, const int height, const int border,
                         const char2 sgreen, global const unsigned char (*const xtrans)[6],
                         global const char2 (*const allhex)[3][8], local float *buffer)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  const int xlsz = get_local_size(0);
  const int ylsz = get_local_size(1);
  const int xlid = get_local_id(0);
  const int ylid = get_local_id(1);
  const int xgid = get_group_id(0);
  const int ygid = get_group_id(1);

  // individual control variable in this work group and the work group size
  const int l = mad24(ylid, xlsz, xlid);
  const int lsz = mul24(xlsz, ylsz);

  // stride and maximum capacity of local buffer
  // cells of 1*float per pixel with a surrounding border of 3 cells
  const int stride = xlsz + 2*3;
  const int maxbuf = mul24(stride, ylsz + 2*3);

  // coordinates of top left pixel of buffer
  // this is 3 pixel left and above of the work group origin
  const int xul = mul24(xgid, xlsz) - 3;
  const int yul = mul24(ygid, ylsz) - 3;

  // total size of rgb (in units of 1*float)
  const int rgb_max = mul24(width, height);

  // we locally buffer rgb_0[1] (i.e. green) to speed-up reading
  for(int n = 0; n <= maxbuf/lsz; n++)
  {
    const int bufidx = mad24(n, lsz, l);
    if(bufidx >= maxbuf) continue;
    const int xx = xul + bufidx % stride;
    const int yy = yul + bufidx / stride;
    const int inidx = mad24(yy, width, xx);
    buffer[bufidx] = (inidx >= 0 && inidx < rgb_max) ? (rgb + 4 * inidx)[1] : 0.0f;
  }

  barrier(CLK_LOCAL_MEM_FENCE);

  // center the local buffer around current x,y-Pixel
  local float *buff = buffer +  mad24(ylid + 3, stride, xlid + 3);

  // take sufficient border into account
  if(x < border || x >= width-border || y < border || y >= height-border) return;

  // the color of this pixel
  const int f = FCxtrans(y, x, xtrans);

  // we only work on non-green pixels
  if(f == GREEN) return;

  // get min/max of *this* pixel
  float gmin = FLT_MAX;
  float gmax = 0.0f;
  global const char2 *const hex = allhex[y % 3][x % 3];
  for(int c = 0; c < 6; c++)
  {
    const float val = buff[hexidx1(hex[c], stride)];
    if(gmin > val) gmin = val;
    if(gmax < val) gmax = val;
  }

  // find the *one* neighboring non-green pixel in four directions
  local float *buff2nd = buff;                    // initialized here only to prevent compiler warning
  global const char2 *hex2nd = hex;               // initialized here only to prevent compiler warning
  for (int n = 0; n < 4; n++)
  {
    if(FCxtrans(y + nboff[n].y, x + nboff[n].x, xtrans) == 1) continue; // this is a green pixel
    buff2nd = buff + mad24(nboff[n].y, stride, nboff[n].x);
    hex2nd = allhex[(y + nboff[n].y) % 3][(x + nboff[n].x) % 3];
  }

  // we have found the second pixel: now include it into min/max calculation
  for(int c = 0; c < 6; c++)
  {
    const float val = buff2nd[hexidx1(hex2nd[c], stride)];
    if(gmin > val) gmin = val;
    if(gmax < val) gmax = val;
  }

  const int glidx = mad24(y, width, x);
  vstore2((float2)(gmin, gmax), glidx, gminmax);
}


// Interpolate green horizontally, vertically, and along both diagonals
kernel void
markesteijn_interpolate_green(global float *rgb_0, global float *rgb_1, global float *rgb_2, global float *rgb_3,
                              global float *gminmax, const int width, const int height, const int border,
                              const char2 sgreen, global const unsigned char (*const xtrans)[6],
                              global const char2 (*const allhex)[3][8], local float *buffer)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  const int xlsz = get_local_size(0);
  const int ylsz = get_local_size(1);
  const int xlid = get_local_id(0);
  const int ylid = get_local_id(1);
  const int xgid = get_group_id(0);
  const int ygid = get_group_id(1);

  // individual control variable in this work group and the work group size
  const int l = mad24(ylid, xlsz, xlid);
  const int lsz = mul24(xlsz, ylsz);

  // stride and maximum capacity of local buffer
  // cells of 4*float per pixel with a surrounding border of 6 cells
  const int stride = xlsz + 2*6;
  const int maxbuf = mul24(stride, ylsz + 2*6);

  // coordinates of top left pixel of buffer
  // this is 6 pixel left and above of the work group origin
  const int xul = mul24(xgid, xlsz) - 6;
  const int yul = mul24(ygid, ylsz) - 6;

  // total size of rgb_0 (in units of 4*float)
  const int rgb_0_max = mul24(width, height);

  // we locally buffer rgb_0 to speed-up reading
  for(int n = 0; n <= maxbuf/lsz; n++)
  {
    const int bufidx = mad24(n, lsz, l);
    if(bufidx >= maxbuf) continue;
    const int xx = xul + bufidx % stride;
    const int yy = yul + bufidx / stride;
    const int inidx = mad24(yy, width, xx);
    const float4 pixel = (inidx >= 0 && inidx < rgb_0_max) ? vload4(inidx, rgb_0) : (float4)0.0f;
    vstore4(pixel, bufidx, buffer);
  }

  barrier(CLK_LOCAL_MEM_FENCE);

  // center the local buffer around current x,y-Pixel
  local float *buff = buffer + 4 * mad24(ylid + 6, stride, xlid + 6);

  // take sufficient border into account
  if(x < border || x >= width-border || y < border || y >= height-border) return;

  // the color of this pixel
  const int f = FCxtrans(y, x, xtrans);

  // we only work on non-green pixels
  if(f == GREEN) return;


  // receive min/max of this pixel
  const float gmin = (gminmax + 2 * mad24(y, width, x))[0];
  const float gmax = (gminmax + 2 * mad24(y, width, x))[1];

  global const char2 *const hex = allhex[y % 3][x % 3];

  float color[8];

  color[0] = 0.6796875f * ((buff + hexidx4(hex[1], stride))[1] + (buff + hexidx4(hex[0], stride))[1])
             - 0.1796875f * ((buff + 2 * hexidx4(hex[1], stride))[1] + (buff + 2 * hexidx4(hex[0], stride))[1]);

  color[1] = 0.87109375f * (buff + hexidx4(hex[3], stride))[1]
             + 0.13f * (buff + hexidx4(hex[2], stride))[1]
             + 0.359375f * ((buff)[f] - (buff - hexidx4(hex[2], stride))[f]);

  for(int c = 0; c < 2; c++)
  {
    color[2 + c] = 0.640625f * (buff + hexidx4(hex[4 + c], stride))[1]
                   + 0.359375f * (buff - 2 * hexidx4(hex[4 + c], stride))[1]
                   + 0.12890625f * (2.0f * (buff)[f]
                                    - (buff + 3 * hexidx4(hex[4 + c], stride))[f]
                                    - (buff - 3 * hexidx4(hex[4 + c], stride))[f]);
  }

  global float *rgb[4] = { rgb_0, rgb_1, rgb_2, rgb_3 };
  const int glidx = 4 * mad24(y, width, x);

  for(int c = 0; c < 4; c++)
  {
    // note: the original C99 code makes use of the fact that (boolean)TRUE translates to (int)1.
    //       in OpenCL (boolean)TRUE is represented by (int)-1, though.
    const int d = (!((y - sgreen.y) % 3)) ? 1 : 0;
    (rgb[c ^ d] + glidx)[1] = clamp(color[c], gmin, gmax);
  }
}



// interpolate red and blue values for solitary green pixels.
// one work item per solitary green pixel; it runs all six directions in sequence and keeps
// the intermediate result in registers. The pixels written are never read by their neighbors.
kernel void
markesteijn_solitary_green(global float *rgb_0, global float *rgb_1, global float *rgb_2, global float *rgb_3,
                           const int width, const int height, const int border,
                           const char2 sgreen, global const unsigned char (*const xtrans)[6])
{
  // first column/row not below border that is congruent to sgreen modulo 3
  const int x0 = border + (((sgreen.x - border) % 3) + 3) % 3;
  const int y0 = border + (((sgreen.y - border) % 3) + 3) % 3;
  const int x = x0 + 3 * get_global_id(0);
  const int y = y0 + 3 * get_global_id(1);

  if(x >= width-border || y >= height-border) return;

  // the color of the pixel right to this one
  const int h0 = FCxtrans(y, x + 1, xtrans);

  const int glidx = 4 * mad24(y, width, x);

  // buffer used in direction d
  global float *rgbs[6] = { rgb_0 + glidx, rgb_1 + glidx, rgb_2 + glidx, rgb_2 + glidx, rgb_3 + glidx, rgb_3 + glidx };

  float color[4] = { 0.0f };

  for(int d = 0; d < 6; d++)
  {
    global const float *buff = rgbs[d];
    const float ocolor3 = color[3];
    float ocolor[2] = { color[0], color[2] };

    // direction and complement alternate with d
    const int dx = 1 - (d & 1);
    const int dy = d & 1;
    int h = h0 ^ ((d & 1) * 2);

    float diff = 0.0f;
    const int i = 4 * mad24(dy, width, dx);

    for(int c = 0; c < 2; c++, h ^= 2)
    {
      const int off = i << c;
      const float g = 2.0f * buff[1] - (buff + off)[1] - (buff - off)[1];
      color[h] = g + (buff + off)[h] + (buff - off)[h];
      diff += (d > 1) ? fsquare((buff + off)[1] - (buff - off)[1] - (buff + off)[h] + (buff - off)[h])
                        + fsquare(g)
                      : 0.0f;
    }

    color[3] = diff;

    if((d > 1) && (d & 1))
      for(int c = 0; c < 2; c++) color[c * 2] = (ocolor3 < diff) ? ocolor[c] : color[c * 2];

    if((d < 2) || (d & 1))
      for(int c = 0; c < 2; c++) rgbs[d][c * 2] = color[c * 2] * 0.5f;
  }
}


// recalculate green from interpolated values of closer pixels.
kernel void
markesteijn_recalculate_green(global float *rgb_0, global float *rgb_1, global float *rgb_2, global float *rgb_3,
                              global float *gminmax, const int width, const int height, const int border,
                              const char2 sgreen,
                              global const unsigned char (*const xtrans)[6], global const char2 (*const allhex)[3][8])
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);

  // take sufficient border into account
  if(x < border || x >= width-border || y < border || y >= height-border) return;

  global float *rgb[4] = { rgb_0, rgb_1, rgb_2, rgb_3 };

  // the color of this pixel
  const int f = FCxtrans(y, x, xtrans);

  // we only work on non-green pixels
  if(f == GREEN) return;

  const int pix = 2* mad24(y, width, x);
  // receive min/max of this pixel
  const float gmin = (gminmax + pix)[0];
  const float gmax = (gminmax + pix)[1];

  global const char2 *const hex = allhex[y % 3][x % 3];

  for(int d = 3; d < 6; d++)
  {
    const int id = (d - 2) ^ (!((y - sgreen.y) % 3) ? 1 : 0);
    global float *rfx = rgb[id] + 2*pix;
    const float val = (rfx - 2 * hexidx4(hex[d], width))[1]
                       + 2.0f * (rfx + hexidx4(hex[d], width))[1]
                       - (rfx - 2 * hexidx4(hex[d], width))[f]
                       - 2.0f * (rfx + hexidx4(hex[d], width))[f]
                       + 3.0f * (rfx)[f];

    rfx[1] = clamp(DT_ONE_THIRD * val, gmin, gmax);
  }
}


// interpolate red for blue pixels and vice versa
kernel void
markesteijn_red_and_blue(global float *rgb, const int width, const int height, const int border,
                         const int d, const char2 sgreen,
                         global const unsigned char (*const xtrans)[6], local float *buffer)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  const int xlsz = get_local_size(0);
  const int ylsz = get_local_size(1);
  const int xlid = get_local_id(0);
  const int ylid = get_local_id(1);
  const int xgid = get_group_id(0);
  const int ygid = get_group_id(1);

  // individual control variable in this work group and the work group size
  const int l = mad24(ylid, xlsz, xlid);
  const int lsz = mul24(xlsz, ylsz);

  // stride and maximum capacity of local buffer
  // cells of 4*float per pixel with a surrounding border of 3 cells
  const int stride = xlsz + 2*3;
  const int maxbuf = mul24(stride, ylsz + 2*3);

  // coordinates of top left pixel of buffer
  // this is 3 pixels left and above of the work group origin
  const int xul = mul24(xgid, xlsz) - 3;
  const int yul = mul24(ygid, ylsz) - 3;

  // total size of rgb (in units of 4*float)
  const int rgb_max = mul24(width, height);

  // we locally buffer rgb to speed-up reading
  for(int n = 0; n <= maxbuf/lsz; n++)
  {
    const int bufidx = mad24(n, lsz, l);
    if(bufidx >= maxbuf) continue;
    const int xx = xul + bufidx % stride;
    const int yy = yul + bufidx / stride;
    const int inidx = mad24(yy, width, xx);
    const float4 pixel = (inidx >= 0 && inidx < rgb_max) ? vload4(inidx, rgb) : (float4)0.0f;
    vstore4(pixel, bufidx, buffer);
  }

  barrier(CLK_LOCAL_MEM_FENCE);

  // center the local buffer around current x,y-Pixel
  local float *buff = buffer +  4 * mad24(ylid + 3, stride, xlid + 3);

  // take sufficient border into account
  if(x < border || x >= width-border || y < border || y >= height-border) return;

  // the "other" color relative to this pixel's one
  const int f = 2 -  FCxtrans(y, x, xtrans);

  // we don't work on green pixels
  if(f == GREEN) return;

  // center rgb around current pixel
  rgb += 4 * mad24(y, width, x);

  // in which direction to sample for the second pixel of this pair (horizontally or vertically)
  const int horiz = (y - sgreen.y) % 3 == 0 ? 1 : 0;
  const int c = horiz ? 4 : 4 * stride;
  const int h = horiz ? 12 * stride : 12;
  const int off = d > 1 || ((d == 0) && (c == 4)) || ((d == 1) && (c != 4)) ||
                  fabs((buff)[1] - (buff + c)[1]) + fabs((buff)[1] - (buff - c)[1]) <
                  2.0f * (fabs((buff)[1] - (buff + h)[1]) + fabs((buff)[1] - (buff - h)[1])) ? c : h;

  rgb[f] = ((buff + off)[f] + (buff - off)[f] + 2.0f * buff[1] - (buff + off)[1] - (buff - off)[1]) * 0.5f;
}


// interpolate red and blue for 2x2 blocks of green
kernel void
markesteijn_interpolate_twoxtwo(global float *rgb, const int width, const int height, const int border,
                                const int d, const char2 sgreen,
                                global const unsigned char (*const xtrans)[6], global const char2 (*const allhex)[3][8],
                                local float *buffer)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  const int xlsz = get_local_size(0);
  const int ylsz = get_local_size(1);
  const int xlid = get_local_id(0);
  const int ylid = get_local_id(1);
  const int xgid = get_group_id(0);
  const int ygid = get_group_id(1);

  // individual control variable in this work group and the work group size
  const int l = mad24(ylid, xlsz, xlid);
  const int lsz = mul24(xlsz, ylsz);

  // stride and maximum capacity of local buffer
  // cells of 4*float per pixel with a surrounding border of 2 cells
  const int stride = xlsz + 2*2;
  const int maxbuf = mul24(stride, ylsz + 2*2);

  // coordinates of top left pixel of buffer
  // this is 2 pixel left and above of the work group origin
  const int xul = mul24(xgid, xlsz) - 2;
  const int yul = mul24(ygid, ylsz) - 2;

  // total size of rgb (in units of 4*float)
  const int rgb_max = mul24(width, height);

  // we locally buffer rgb to speed-up reading
  for(int n = 0; n <= maxbuf/lsz; n++)
  {
    const int bufidx = mad24(n, lsz, l);
    if(bufidx >= maxbuf) continue;
    const int xx = xul + bufidx % stride;
    const int yy = yul + bufidx / stride;
    const int inidx = mad24(yy, width, xx);
    const float4 pixel = (inidx >= 0 && inidx < rgb_max) ? vload4(inidx, rgb) : (float4)0.0f;
    vstore4(pixel, bufidx, buffer);
  }

  barrier(CLK_LOCAL_MEM_FENCE);

  // center the local buffer around current x,y-Pixel
  local float *buff = buffer +  4 * mad24(ylid + 2, stride, xlid + 2);

  // take sufficient border into account
  if(x < border || x >= width-border || y < border || y >= height-border) return;

  // we only work on pixels within an 2x2 block of green.
  // for all other pixels which are in the same row or column
  // as the solitary green pixel we skip
  if((y - sgreen.y) % 3 == 0 || (x - sgreen.x) % 3 == 0) return;

  // center rgb around current pixel
  rgb += 4 * mad24(y, width, x);

  // get hexagon of surrounding pixels
  global const char2 *const hex = allhex[y % 3][x % 3];

  const int idx = hexidx4(hex[d], stride);
  const int idx1 = hexidx4(hex[d + 1], stride);

  float m[5];
  if(idx + idx1)
  {
    m[0] = 3.0f;
    m[1] = -2.0f;
    m[2] = -1.0f;
    m[3] = 2.0f;
    m[4] = DT_ONE_THIRD;
  }
  else
  {
    m[0] = 2.0f;
    m[1] = -1.0f;
    m[2] = -1.0f;
    m[3] = 1.0f;
    m[4] = 0.5f;
  }

  const float g = m[0] * buff[1] + m[1] * (buff + idx)[1] + m[2] * (buff + idx1)[1];

  for(int c = 0; c < 4; c += 2)
    rgb[c] = (g + m[3] * (buff + idx)[c] + (buff + idx1)[c]) * m[4];
}


// convert to perceptual YPbPr colorspace and differentiate along direction d
kernel void
markesteijn_differentiate(global float *rgb, global float *drv, const int width, const int height,
                          const int border, const int d, local float *buffer)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  const int xlsz = get_local_size(0);
  const int ylsz = get_local_size(1);
  const int xlid = get_local_id(0);
  const int ylid = get_local_id(1);
  const int xgid = get_group_id(0);
  const int ygid = get_group_id(1);

  // individual control variable in this work group and the work group size
  const int l = mad24(ylid, xlsz, xlid);
  const int lsz = mul24(xlsz, ylsz);

  // stride and maximum capacity of local buffer
  // cells of 4*float per pixel with a surrounding border of 1 cell
  const int stride = xlsz + 2*1;
  const int maxbuf = mul24(stride, ylsz + 2*1);

  // coordinates of top left pixel of buffer
  // this is 1 pixel left and above of the work group origin
  const int xul = mul24(xgid, xlsz) - 1;
  const int yul = mul24(ygid, ylsz) - 1;

  // total size of rgb (in units of 4*float)
  const int rgb_max = mul24(width, height);

  // we locally buffer rgb, converted to YPbPr, to speed-up reading
  for(int n = 0; n <= maxbuf/lsz; n++)
  {
    const int bufidx = mad24(n, lsz, l);
    if(bufidx >= maxbuf) continue;
    const int xx = xul + bufidx % stride;
    const int yy = yul + bufidx / stride;
    const int inidx = mad24(yy, width, xx);
    const float4 pixel = (inidx >= 0 && inidx < rgb_max) ? vload4(inidx, rgb) : (float4)0.0f;
    const float Y = 0.2627f * pixel.x + 0.6780f * pixel.y + 0.0593f * pixel.z;
    vstore4((float4)(Y, (pixel.z - Y) * 0.56433f, (pixel.x - Y) * 0.67815f, 0.0f), bufidx, buffer);
  }

  barrier(CLK_LOCAL_MEM_FENCE);

  // center the local buffer around current x,y-Pixel
  local float *buff = buffer +  4 * mad24(ylid + 1, stride, xlid + 1);

  // take sufficient border into account
  if(x < border || x >= width-border || y < border || y >= height-border) return;

  // center drv around current pixel
  drv += mad24(y, width, x);

  const char2 p = dir[d & 3];
  const int off = 4 * mad24(p.y, stride, p.x);

  drv[0] = fsquare(2.0f * (buff)[0] - (buff + off)[0] - (buff - off)[0])
           + fsquare(2.0f * (buff)[1] - (buff + off)[1] - (buff - off)[1])
           + fsquare(2.0f * (buff)[2] - (buff + off)[2] - (buff - off)[2]);
}


// Get threshold for homogeneity maps: minimum of the derivatives of all directions.
// Buffers of unused directions (ndir < 8) must be valid but are never read.
kernel void
markesteijn_homo_threshold(global float *drv0, global float *drv1, global float *drv2, global float *drv3,
                           global float *drv4, global float *drv5, global float *drv6, global float *drv7,
                           global float *thresh, const int width, const int height,
                           const int border, const int ndir)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);

  // take sufficient border into account
  if(x < border || x >= width-border || y < border || y >= height-border) return;

  const int glidx = mad24(y, width, x);

  float tr = fmin(fmin(drv0[glidx], drv1[glidx]), fmin(drv2[glidx], drv3[glidx]));
  if(ndir > 4)
    tr = fmin(tr, fmin(fmin(drv4[glidx], drv5[glidx]), fmin(drv6[glidx], drv7[glidx])));

  thresh[glidx] = tr;
}

// homogeneity map and its 5x5 sum in one go: for each pixel count the neighbors in its 3x3
// surrounding whose derivative is within the threshold, then sum these counts over 5x5.
// buffer holds the derivatives with a border of 3 cells, hbuffer the counts with a border of 2 cells
kernel void
markesteijn_homo_sum(global float *drv, global float *thresh, global uchar *homosum,
                     const int width, const int height, const int border,
                     local float *buffer, local uchar *hbuffer)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  const int xlsz = get_local_size(0);
  const int ylsz = get_local_size(1);
  const int xlid = get_local_id(0);
  const int ylid = get_local_id(1);
  const int xgid = get_group_id(0);
  const int ygid = get_group_id(1);

  const int l = mad24(ylid, xlsz, xlid);
  const int lsz = mul24(xlsz, ylsz);

  const int stride = xlsz + 2*3;
  const int maxbuf = mul24(stride, ylsz + 2*3);
  const int hstride = xlsz + 2*2;
  const int hmaxbuf = mul24(hstride, ylsz + 2*2);

  const int xul = mul24(xgid, xlsz) - 3;
  const int yul = mul24(ygid, ylsz) - 3;

  for(int n = 0; n <= maxbuf/lsz; n++)
  {
    const int bufidx = mad24(n, lsz, l);
    if(bufidx >= maxbuf) continue;
    const int xx = xul + bufidx % stride;
    const int yy = yul + bufidx / stride;
    buffer[bufidx] = (xx >= 0 && xx < width && yy >= 0 && yy < height) ? drv[mad24(yy, width, xx)] : 0.0f;
  }

  barrier(CLK_LOCAL_MEM_FENCE);

  // counts for all cells within 2 pixels of this work group; cells outside the image count as 0
  for(int n = 0; n <= hmaxbuf/lsz; n++)
  {
    const int bufidx = mad24(n, lsz, l);
    if(bufidx >= hmaxbuf) continue;
    const int hx = bufidx % hstride;
    const int hy = bufidx / hstride;
    const int xx = xul + 1 + hx;
    const int yy = yul + 1 + hy;
    uchar accu = 0;
    if(xx >= 0 && xx < width && yy >= 0 && yy < height)
    {
      const float tr = fmax(8.0f * thresh[mad24(yy, width, xx)], HOMOGENITY_EPS);
      // centered on this cell in buffer (offset of 1 cell relative to the count buffer)
      local float *b = buffer + mad24(hy + 1, stride, hx + 1);
      for(int v = -1; v <= 1; v++)
        for(int h = -1; h <= 1; h++)
          accu += (b[mad24(v, stride, h)] <= tr) ? 1 : 0;
    }
    hbuffer[bufidx] = accu;
  }

  barrier(CLK_LOCAL_MEM_FENCE);

  if(x < border || x >= width-border || y < border || y >= height-border) return;

  local uchar *hbuff = hbuffer + mad24(ylid + 2, hstride, xlid + 2);

  uchar accu = 0;
  for(int v = -2; v <= 2; v++)
    for(int h = -2; h <= 2; h++)
      accu += hbuff[mad24(v, hstride, h)];

  homosum[mad24(y, width, x)] = accu;
}


// accumulate contributions of all directions into the output image and normalize.
// the maximum homogeneity over all directions selects which directions contribute;
// for Markesteijn-3 (ndir == 8) only the better of the two directions d and d+4 is used.
// Buffers of unused directions (ndir < 4 or 8) must be valid but are never read.
kernel void
markesteijn_accu(global float *rgb0, global float *rgb1, global float *rgb2, global float *rgb3,
                 global float *rgb4, global float *rgb5, global float *rgb6, global float *rgb7,
                 global uchar *hs0, global uchar *hs1, global uchar *hs2, global uchar *hs3,
                 global uchar *hs4, global uchar *hs5, global uchar *hs6, global uchar *hs7,
                 write_only image2d_t out, const int width, const int height, const int border,
                 const int ndir, const int yoff)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);

  // take sufficient border into account
  if(x < border || x >= width-border || y < border || y >= height-border) return;

  const int glidx = mad24(y, width, x);

  uchar h[8] = { hs0[glidx], hs1[glidx], hs2[glidx], hs3[glidx], 0, 0, 0, 0 };
  uchar hmax = max(max(h[0], h[1]), max(h[2], h[3]));

  if(ndir > 4)
  {
    h[4] = hs4[glidx];
    h[5] = hs5[glidx];
    h[6] = hs6[glidx];
    h[7] = hs7[glidx];
    hmax = max(hmax, max(max(h[4], h[5]), max(h[6], h[7])));

    for(int d = 0; d < 4; d++)
    {
      const uchar h1 = h[d];
      const uchar h2 = h[d + 4];
      h[d] = (h1 < h2) ? 0 : h1;
      h[d + 4] = (h1 > h2) ? 0 : h2;
    }
  }

  hmax -= hmax >> 3;

  float4 pixel = (float4)0.0f;
  pixel += (h[0] >= hmax) ? (float4)(vload4(glidx, rgb0).xyz, 1.0f) : (float4)0.0f;
  pixel += (h[1] >= hmax) ? (float4)(vload4(glidx, rgb1).xyz, 1.0f) : (float4)0.0f;
  pixel += (h[2] >= hmax) ? (float4)(vload4(glidx, rgb2).xyz, 1.0f) : (float4)0.0f;
  pixel += (h[3] >= hmax) ? (float4)(vload4(glidx, rgb3).xyz, 1.0f) : (float4)0.0f;
  if(ndir > 4)
  {
    pixel += (h[4] >= hmax) ? (float4)(vload4(glidx, rgb4).xyz, 1.0f) : (float4)0.0f;
    pixel += (h[5] >= hmax) ? (float4)(vload4(glidx, rgb5).xyz, 1.0f) : (float4)0.0f;
    pixel += (h[6] >= hmax) ? (float4)(vload4(glidx, rgb6).xyz, 1.0f) : (float4)0.0f;
    pixel += (h[7] >= hmax) ? (float4)(vload4(glidx, rgb7).xyz, 1.0f) : (float4)0.0f;
  }

  pixel = (pixel.w > 0.0f) ? fp32_div_4(pixel, (float4)pixel.w) : (float4)0.0f;
  pixel.w = 0.0f;

  write_imagef(out, (int2)(x, y + yoff), fmax(0.0f, pixel));
}

