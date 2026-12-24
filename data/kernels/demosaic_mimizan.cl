/*
    This file is part of darktable,
    copyright (c) 2026 darktable developers.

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

// Mimizan X-Trans demultiplexer, see src/iop/demosaicing/mimizan_xtrans.c

#include "colorspace.h"

static inline float2 _cmul(const float2 a, const float2 b)
{
  return (float2)(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x);
}

// a * conj(b)
static inline float2 _cmulc(const float2 a, const float2 b)
{
  return (float2)(a.x * b.x + a.y * b.y, a.y * b.x - a.x * b.y);
}

static inline float2 _conj(const float2 a)
{
  return (float2)(a.x, -a.y);
}

static inline float _sample(global const float *mc, const int width, const int fx, const int fy,
                            const int fw, const int fh, const int x, const int y)
{
  return mc[(fy + fold_mirror(y - fy, fh - 1)) * width + fx + fold_mirror(x - fx, fw - 1)];
}

// x0, y0 and the kept size of window w
static inline int4 _window(const int w, const int nwx, const int sx, const int sy, const int width,
                           const int height)
{
  const int x0 = (w % nwx) * sx, y0 = (w / nwx) * sy;
  return (int4)(x0, y0, min(sx, width - x0), min(sy, height - y0));
}

// the mosaic under the sRGB curve
kernel void
mimizan_curve(read_only image2d_t in, global float *mc, const int width, const int height)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= width || y >= height) return;
  mc[y * width + x] = linear_to_srgb(readsingle(in, x, y));
}

// the window at (ox, oy), mirrored about the frame outside it
kernel void
mimizan_gather(global const float *mc, global float2 *spec, const int offset, const int width, const int fx,
               const int fy, const int fw, const int fh, const int ox, const int oy, const int tw, const int th)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= tw || y >= th) return;
  spec[offset + y * tw + x] = (float2)(_sample(mc, width, fx, fy, fw, fh, ox + x, oy + y), 0.0f);
}

/* Stockham transform of one line of n per work group: n3 stages of radix 3,
   n4 of radix 4, n2 of radix 2. sign > 0 gives the inverse, unscaled. The
   lines belong to windows of wsize elements, per lines each. With stride the
   line is read from in instead, as a column of rows of stride elements: the
   windows come out transposed. */
kernel void
mimizan_fft(global float2 *buf, const int offset, global const float2 *in, const int in_offset,
            const int stride, global const float2 *root, const int n, const int lines, const int per,
            const int wsize, const int pair, const int npair, const int n3, const int n4, const int n2,
            const float sign, local float2 *la, local float2 *lb)
{
  const int line = get_group_id(0);
  const int lid = get_local_id(0);
  const int ls = get_local_size(0);
  if(line >= lines) return;
  global float2 *base = buf + offset + (line / per) * wsize + (line % per) * n;
  // the first npair windows take i times the window pair elements on as their imaginary part
  const int paired = line / per < npair;
  global const float2 *from = stride ? in + in_offset + (line / per) * wsize + line % per : base;
  const int apart = stride ? stride : 1;
  for(int i = lid; i < n; i += ls)
  {
    const float2 q = paired ? from[i * apart + pair] : (float2)(0.0f, 0.0f);
    la[i] = from[i * apart] + (float2)(-q.y, q.x);
  }
  barrier(CLK_LOCAL_MEM_FENCE);

  const int inverse = sign > 0.0f;
  const float2 w3 = (float2)(-0.5f, inverse ? 0.86602540378443865f : -0.86602540378443865f);
  const float2 w9 = _cmul(w3, w3);
  local float2 *a = la;
  local float2 *b = lb;
  int len = n, s = 1;
  for(int r = 0; r < n3 + n4 + n2; r++)
  {
    const int p = r < n3 ? 3 : r < n3 + n4 ? 4 : 2;
    const int m = len / p;
    const int step = n / len;
    for(int idx = lid; idx < m * s; idx += ls)
    {
      const int j = idx / s;
      const int q = idx - j * s;
      // j * step * k < n for every k < p
      float2 t1 = root[j * step];
      if(inverse) t1 = _conj(t1);
      if(p == 2)
      {
        const float2 a0 = a[q + s * j], a1 = a[q + s * (j + m)];
        b[q + s * (2 * j)] = a0 + a1;
        b[q + s * (2 * j + 1)] = _cmul(a0 - a1, t1);
      }
      else if(p == 4)
      {
        float2 t2 = root[2 * j * step], t3 = root[3 * j * step];
        if(inverse)
        {
          t2 = _conj(t2);
          t3 = _conj(t3);
        }
        const float2 a0 = a[q + s * j], a1 = a[q + s * (j + m)];
        const float2 a2 = a[q + s * (j + 2 * m)], a3 = a[q + s * (j + 3 * m)];
        const float2 e0 = a0 + a2, e1 = a0 - a2, o0 = a1 + a3, o1 = a1 - a3;
        // o1 times -i, or i for the inverse
        const float2 r1 = inverse ? (float2)(-o1.y, o1.x) : (float2)(o1.y, -o1.x);
        b[q + s * (4 * j)] = e0 + o0;
        b[q + s * (4 * j + 1)] = _cmul(e1 + r1, t1);
        b[q + s * (4 * j + 2)] = _cmul(e0 - o0, t2);
        b[q + s * (4 * j + 3)] = _cmul(e1 - r1, t3);
      }
      else
      {
        float2 t2 = root[2 * j * step];
        if(inverse) t2 = _conj(t2);
        const float2 a0 = a[q + s * j], a1 = a[q + s * (j + m)], a2 = a[q + s * (j + 2 * m)];
        b[q + s * (3 * j)] = a0 + a1 + a2;
        b[q + s * (3 * j + 1)] = _cmul(a0 + _cmul(w3, a1) + _cmul(w9, a2), t1);
        b[q + s * (3 * j + 2)] = _cmul(a0 + _cmul(w9, a1) + _cmul(w3, a2), t2);
      }
    }
    barrier(CLK_LOCAL_MEM_FENCE);
    local float2 *t = a;
    a = b;
    b = t;
    len = m;
    s *= p;
  }
  for(int i = lid; i < n; i += ls) base[i] = a[i];
}

static inline float _bin_freq(const int i, const int n)
{
  const float f = fp32_div((float)i, (float)n);
  return 2 * i <= n ? f : f - 1.0f;
}

static inline float2 _power(const float fu, const float fv, const float alpha, const float alpha_c,
                            const float f0, const float lens, const int oriented, const float theta,
                            const float kexp)
{
  const float r2 = fu * fu + fv * fv;
  const float base = fp32_div(f0 * f0 + r2, f0 * f0 + 0.0625f);
  const float lp = dtcl_exp(-4.0f * M_PI_F * M_PI_F * lens * lens * r2);
  float dir = 1.0f;
  if(oriented && r2 > 0.0f)
  {
    const float c = fp32_div(fu * cos(theta) + fv * sin(theta), sqrt_refined(r2));
    const float d = fmax(dtcl_pow(c * c, kexp), 1e-3f);
    const float detail = fp32_div(r2, r2 + 0.03f * 0.03f);
    dir = detail * d + (1.0f - detail);
  }
  return (float2)(lp * dir * dtcl_pow(base, -0.5f * alpha), lp * dir * dtcl_pow(base, -0.5f * alpha_c));
}

// the luminance and the two chrominance powers of one bin of one set under the prior
kernel void
mimizan_powers(global float *powers, global float *lum, const int tw, const int th, const float alpha,
               const float alpha_c, const float f0, const float chroma0, const float chroma1, const float lens,
               const int oriented, const float theta, const float kexp)
{
  const int set = get_global_id(0);
  const int n = get_global_id(1);
  const int qw = tw / 6, qh = th / 6;
  const int sets = qw * (qh / 2 + 1);
  if(set >= sets || n >= 36) return;
  const int u0 = set / (qh / 2 + 1), v0 = set - u0 * (qh / 2 + 1);
  const int u = u0 + (n % 6) * qw, v = v0 + (n / 6) * qh;
  const float fu = _bin_freq(u, tw), fv = _bin_freq(v, th);
  float2 p = _power(fu, fv, alpha, alpha_c, f0, lens, oriented, theta, kexp);
  // a bin at half the sampling rate stands for +1/2 and -1/2
  if(oriented && (2 * u == tw || 2 * v == th))
  {
    const float2 r = 2 * u == tw ? _power(-fu, fv, alpha, alpha_c, f0, lens, oriented, theta, kexp)
                                 : _power(fu, -fv, alpha, alpha_c, f0, lens, oriented, theta, kexp);
    p = 0.5f * (p + r);
  }
  lum[n * sets + set] = p.x;
  powers[n * sets + set] = p.y * chroma0;
  powers[(36 + n) * sets + set] = p.y * chroma1;
}

/* Covariance of the bins of one block of one set under the prior, its
   Cholesky factor and log det, by one work item. The carriers couple the 36
   bins of a set only within blocks of MX_BLOCK bins, and noise that differs
   between the colours couples each block with its partner too: then a block
   of G is a pair of them, B = 2 * MX_BLOCK. G is turned real, see mx_pattern_t
   in mimizan_xtrans.c. An entry within one carrier block
   is the sum of its nterms[] terms, coef times one of the powers the block
   needs: need[] holds per carrier block the chrominance powers (0..71) and
   luminances (72 + bin) its terms take. Every entry adds the noise times
   ncoef[]. Sets are numbered with v0 fastest, as transposed spectra are
   stored; factors and powers are stored entry by entry across the sets, so
   that neighbouring sets read together, factors packed by position in the
   block of G, with the reciprocal of the diagonal in its place. */
#define MX_BLOCK 9
#define MX_BLOCK_PACKED (MX_BLOCK * (MX_BLOCK + 1) / 2)
#define MX_PAIR_PACKED (2 * MX_BLOCK * (2 * MX_BLOCK + 1) / 2)
#define MX_TERMS 24
#define MX_NEED 27
static inline void
_factor(global float *factors, global float *logdets, global const float *powers, global const float *lum,
        constant int *need, constant int *nneed, constant int *nterms, constant int *src, constant float *coef,
        constant float *ncoef, const int tw, const int th, const float noise, local float *pw, const int B)
{
  const int set = get_global_id(0);
  const int blk = get_global_id(1);
  const int qw = tw / 6, qh = th / 6;
  const int sets = qw * (qh / 2 + 1);
  if(set >= sets) return;
  const int v0 = set % (qh / 2 + 1);
  const int per = B / MX_BLOCK;

  // the powers the terms take, in local memory as the terms index them
  local float *sp = pw + get_local_id(0) * 2 * MX_NEED;
  for(int h = 0; h < per; h++)
  {
    const int cb = blk * per + h;
    for(int q = 0; q < nneed[cb]; q++)
    {
      const int k = need[cb * MX_NEED + q];
      sp[h * MX_NEED + q] = k < 72 ? powers[k * sets + set] : lum[(k - 72) * sets + set];
    }
  }

  // G, lower triangle packed by rows
  float g[MX_PAIR_PACKED];
  const int packed = B * (B + 1) / 2;
  #pragma unroll
  for(int q = 0; q < B; q++)
    #pragma unroll
    for(int r = 0; r <= q; r++)
    {
      const int e = q * (q + 1) / 2 + r;
      float v = noise * ncoef[blk * packed + e];
      if(q / MX_BLOCK == r / MX_BLOCK)
      {
        const int h = q / MX_BLOCK, cq = q % MX_BLOCK, cr = r % MX_BLOCK;
        const int ce = (blk * per + h) * MX_BLOCK_PACKED + cq * (cq + 1) / 2 + cr;
        const int t0 = ce * MX_TERMS;
        for(int t = 0; t < nterms[ce]; t++) v += coef[t0 + t] * sp[h * MX_NEED + src[t0 + t]];
      }
      g[e] = v;
    }

  // G = L L^T
  float s = 0.0f;
  #pragma unroll
  for(int j = 0; j < B; j++)
  {
    const float d = sqrt_refined(fmax(g[j * (j + 1) / 2 + j], FLT_MIN));
    const float id = dtcl_recip(d);
    s += 2.0f * dtcl_log(d);
    g[j * (j + 1) / 2 + j] = id;
    #pragma unroll
    for(int i = j + 1; i < B; i++) g[i * (i + 1) / 2 + j] *= id;
    #pragma unroll
    for(int i = j + 1; i < B; i++)
      #pragma unroll
      for(int k = j + 1; k <= i; k++) g[i * (i + 1) / 2 + k] -= g[i * (i + 1) / 2 + j] * g[k * (k + 1) / 2 + j];
  }

  #pragma unroll
  for(int e = 0; e < packed; e++) factors[(blk * packed + e) * sets + set] = g[e];
  const int mirrored = v0 != 0 && 2 * v0 != qh;
  logdets[blk * sets + set] = mirrored ? 2.0f * s : s;
}

kernel void
mimizan_factor(global float *factors, global float *logdets, global const float *powers,
               global const float *lum, constant int *need, constant int *nneed, constant int *nterms,
               constant int *src, constant float *coef, constant float *ncoef, const int tw, const int th,
               const float noise, local float *pw)
{
  _factor(factors, logdets, powers, lum, need, nneed, nterms, src, coef, ncoef, tw, th, noise, pw, MX_BLOCK);
}

kernel void
mimizan_factor_pair(global float *factors, global float *logdets, global const float *powers,
                    global const float *lum, constant int *need, constant int *nneed, constant int *nterms,
                    constant int *src, constant float *coef, constant float *ncoef, const int tw, const int th,
                    const float noise, local float *pw)
{
  _factor(factors, logdets, powers, lum, need, nneed, nterms, src, coef, ncoef, tw, th, noise, pw, 2 * MX_BLOCK);
}

// the log det per pixel of the window: the sum over the sets times scale, by one work group
kernel void
mimizan_logdet(global const float *logdets, global float *logdet, const int sets, const float scale,
               local float *part)
{
  const int lid = get_local_id(0);
  const int ls = get_local_size(0);
  float s = 0.0f;
  for(int k = lid; k < sets; k += ls) s += logdets[k];
  part[lid] = s;
  barrier(CLK_LOCAL_MEM_FENCE);
  for(int step = ls / 2; step > 0; step /= 2)
  {
    if(lid < step) part[lid] += part[lid + step];
    barrier(CLK_LOCAL_MEM_FENCE);
  }
  if(lid == 0) logdet[0] = part[0] * scale;
}

/* The estimate on one window: C1 + i*C2 into z1 and G^-1 M into z2, at the
   bins of each held set and of its mirror. One work item per held set.
   Spectra are transposed: bin (u, v) is at u * th + v. The blocks of G have
   B bins, see _factor. own holds what C2 takes of the red and blue
   photosites' own noise: added to its power, times the sum of C1 taken from
   it, times the bin's own value added. The factor is of G turned real: the
   bins are turned by the conjugate of turn before the solve and by turn
   after it. */
static inline void
_solve(global const float2 *specs, const int offset, global float2 *z1s, global float2 *z2s,
       global const float *factors, global const float *powers, constant float *rec, constant int *members, constant float2 *turn,
       const int tw, const int th, const int nb, const float own0, const float own1, const float own2, const int B)
{
  const int set = get_global_id(0);
  const int w = get_global_id(1);
  const int qw = tw / 6, qh = th / 6;
  const int sets = qw * (qh / 2 + 1);
  if(set >= sets || w >= nb) return;
  const int u0 = set / (qh / 2 + 1), v0 = set - u0 * (qh / 2 + 1);
  const int packed = B * (B + 1) / 2;
  global const float *l = factors + set;
  global const float2 *spec = specs + offset + w * tw * th;
  global float2 *z1 = z1s + w * tw * th;
  global float2 *z2 = z2s + w * tw * th;
  // the bins in the order of the blocks of G; the loops are unrolled, so that y is
  // indexed by constants and stays in registers
  float2 y[36];
  #pragma unroll
  for(int p = 0; p < 36; p++)
  {
    const int i = members[p];
    y[p] = _cmulc(spec[(u0 + (i % 6) * qw) * th + v0 + (i / 6) * qh], turn[p]);
  }

  #pragma unroll
  for(int b = 0; b < 36; b += B)
  {
    global const float *lb = l + (b / B) * packed * sets;
    // L z = y
    #pragma unroll
    for(int p = 0; p < B; p++)
    {
      float2 v = y[b + p];
      #pragma unroll
      for(int q = 0; q < p; q++) v -= lb[(p * (p + 1) / 2 + q) * sets] * y[b + q];
      y[b + p] = v * lb[(p * (p + 1) / 2 + p) * sets];
    }
    // L^T x = z
    #pragma unroll
    for(int p = B - 1; p >= 0; p--)
    {
      const float2 x = y[b + p] * lb[(p * (p + 1) / 2 + p) * sets];
      y[b + p] = x;
      #pragma unroll
      for(int q = 0; q < p; q++) y[b + q] -= lb[(p * (p + 1) / 2 + q) * sets] * x;
    }
  }

  // G^-1 M at the bins of the set and of its mirror
  const int mirrored = v0 != 0 && 2 * v0 != qh;
  #pragma unroll
  for(int p = 0; p < 36; p++)
  {
    const int i = members[p];
    const int x = u0 + (i % 6) * qw, v = v0 + (i / 6) * qh;
    const float2 back = _cmul(turn[p], y[p]);
    z2[x * th + v] = back;
    if(mirrored) z2[((tw - x) % tw) * th + th - v] = _conj(back);
  }

  // C1 + i*C2 of every bin: the first chrominance from the bins of its carrier block, the
  // second from those of the partner block b ^ 1
  #pragma unroll
  for(int b = 0; b < 36 / MX_BLOCK; b++)
    #pragma unroll
    for(int p = 0; p < MX_BLOCK; p++)
    {
      const int e = b * MX_BLOCK + p;
      float2 s0 = (float2)(0.0f, 0.0f), s1 = (float2)(0.0f, 0.0f);
      #pragma unroll
      for(int q = 0; q < MX_BLOCK; q++)
      {
        s0 += rec[e * MX_BLOCK + q] * y[b * MX_BLOCK + q];
        s1 += rec[(36 + e) * MX_BLOCK + q] * y[(b ^ 1) * MX_BLOCK + q];
      }
      const int i = members[e];
      const float2 c0 = _cmul(turn[e], s0 * powers[i * sets + set]);
      const float2 c1 = _cmul(turn[e], s1 * (powers[(36 + i) * sets + set] + own0) - own1 * s0 + own2 * y[e]);
      const int x = u0 + (i % 6) * qw, v = v0 + (i / 6) * qh;
      z1[x * th + v] = (float2)(c0.x - c1.y, c0.y + c1.x);
      if(mirrored) z1[((tw - x) % tw) * th + th - v] = (float2)(c0.x + c1.y, c1.x - c0.y);
    }
}

kernel void
mimizan_solve(global const float2 *specs, const int offset, global float2 *z1s, global float2 *z2s,
              global const float *factors, global const float *powers, constant float *rec,
              constant int *members, constant float2 *turn, const int tw, const int th, const int nb, const float own0,
              const float own1, const float own2)
{
  _solve(specs, offset, z1s, z2s, factors, powers, rec, members, turn, tw, th, nb, own0, own1, own2, MX_BLOCK);
}

kernel void
mimizan_solve_pair(global const float2 *specs, const int offset, global float2 *z1s, global float2 *z2s,
                   global const float *factors, global const float *powers, constant float *rec,
                   constant int *members, constant float2 *turn, const int tw, const int th, const int nb, const float own0,
                   const float own1, const float own2)
{
  _solve(specs, offset, z1s, z2s, factors, powers, rec, members, turn, tw, th, nb, own0, own1, own2, 2 * MX_BLOCK);
}

/* The horizontal pass of the evidence window over the kept columns of the
   windows w0 .. w0 + nb - 1, on the kept rows and r rows around them, which
   the margin holds. A work group takes get_local_size(0) columns of a row: e
   holds m * G^-1 m of them and of r columns on either side. Window j is in the
   real part of window j of z2, or in the imaginary part of window j - pairs. */
kernel void
mimizan_score_h(global const float2 *z2, global const float *mc, global float *out, const int width,
                const int height, const int fx, const int fy, const int fw, const int fh, const int tw,
                const int th, const int w0, const int nb, const int nwx, const int sx, const int sy,
                const int margin, constant float *kern, const int r, const float scale, const int pairs,
                local float *e)
{
  const int lid = get_local_id(0);
  const int ls = get_local_size(0);
  const int j = get_global_id(1) / (sy + 2 * r);
  const int valid = j < nb;
  const int4 win = _window(w0 + (valid ? j : 0), nwx, sx, sy, width, height);
  const int y = get_global_id(1) - j * (sy + 2 * r) + margin - r;
  const int x0 = get_group_id(0) * ls + margin;
  global const float2 *z = z2 + (j < pairs ? j : j - pairs) * tw * th + y * tw;
  for(int t = lid; t < ls + 2 * r; t += ls)
  {
    const int x = x0 - r + t;
    float v = 0.0f;
    if(valid && y < margin + win.w + r && x < margin + win.z + r)
      v = (j < pairs ? z[x].x : z[x].y) * scale
          * _sample(mc, width, fx, fy, fw, fh, win.x - margin + x, win.y - margin + y);
    e[t] = v;
  }
  barrier(CLK_LOCAL_MEM_FENCE);
  const int x = x0 + lid;
  if(!valid || x >= margin + win.z || y >= margin + win.w + r) return;
  float s = 0.0f;
  for(int t = -r; t <= r; t++) s += kern[t + r] * e[lid + r + t];
  out[j * tw * th + y * tw + x] = s;
}

// separable Gaussian, reflect-101 borders
kernel void
mimizan_blur_h(global const float *in, global float *out, const int w, const int h,
               constant float *kern, const int r)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= w || y >= h) return;
  float s = 0.0f;
  for(int t = -r; t <= r; t++) s += kern[t + r] * in[y * w + fold_mirror(x + t, w - 1)];
  out[y * w + x] = s;
}

kernel void
mimizan_blur_v(global const float *in, global float *out, const int w, const int h,
               constant float *kern, const int r)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= w || y >= h) return;
  float s = 0.0f;
  for(int t = -r; t <= r; t++) s += kern[t + r] * in[fold_mirror(y + t, h - 1) * w + x];
  out[y * w + x] = s;
}

// the running sums of C1, C2 and the weights, and the best score so far
kernel void
mimizan_init(global float4 *acc, const int n)
{
  const int k = get_global_id(0);
  if(k >= n) return;
  acc[k] = (float4)(0.0f, 0.0f, 0.0f, INFINITY);
}

/* the vertical pass of the evidence window, then the running sums of
   exp(-sharp/2 * (score - best)) against the best score so far, over the kept
   part of a window */
kernel void
mimizan_accumulate(global const float *score_h, global const float2 *z1, global float4 *acc, const int width,
                   const int height, const int tw, const int th, const int w0, const int nb, const int nwx,
                   const int sx, const int sy, const int margin, constant float *kern, const int r,
                   global const float *logdet, const float scale, const float sharp)
{
  const int b = get_global_id(1) / sy;
  if(b >= nb) return;
  const int4 win = _window(w0 + b, nwx, sx, sy, width, height);
  const int x = get_global_id(0);
  const int y = get_global_id(1) - b * sy;
  if(x >= win.z || y >= win.w) return;
  const int j = b * tw * th + (y + margin) * tw + x + margin;
  float score = 0.0f;
  for(int t = -r; t <= r; t++) score += kern[t + r] * score_h[j + t * tw];
  const float s = dtcl_log(fmax(score, FLT_MIN)) + logdet[0];
  const int i = (win.y + y) * width + win.x + x;
  float4 a = acc[i];
  if(s < a.w)
  {
    const float down = isfinite(a.w) ? dtcl_exp(-0.5f * sharp * (a.w - s)) : 0.0f;
    a = (float4)(a.x * down, a.y * down, a.z * down, s);
  }
  const float behind = 0.5f * sharp * (s - a.w);
  if(behind <= 42.0f)
  {
    const float wt = dtcl_exp(-behind);
    const float2 c = z1[j] * scale;
    a += (float4)(wt * c.x, wt * c.y, wt, 0.0f);
  }
  acc[i] = a;
}

// the estimate, with the means of the colours back as colour
kernel void
mimizan_chroma(global const float4 *acc, global const float *mr, global const float *mg,
               global const float *mb, global float *c1, global float *c2, const int n)
{
  const int k = get_global_id(0);
  if(k >= n) return;
  const float4 a = acc[k];
  c1[k] = fp32_div(a.x, a.z) + mg[k] - 0.5f * (mr[k] + mb[k]);
  c2[k] = fp32_div(a.y, a.z) + 0.5f * (mr[k] - mb[k]);
}

// the horizontal pass of the Gaussian over the photosites of red, green and blue each
kernel void
mimizan_means_h(global const float *mc, global float4 *out, const int w, const int h,
                global const unsigned char (*const xtrans)[6], constant float *kern, const int r)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= w || y >= h) return;
  float s[3] = { 0.0f, 0.0f, 0.0f };
  for(int t = -r; t <= r; t++)
  {
    const int xx = fold_mirror(x + t, w - 1);
    s[xtrans[y % 6][xx % 6]] += kern[t + r] * mc[y * w + xx];
  }
  out[y * w + x] = (float4)(s[0], s[1], s[2], 0.0f);
}

/* the vertical pass, by the share of each colour's photosites under the Gaussian (see
   _mx_counts): the means of red, green and blue, and each photosite less the mean of its own */
kernel void
mimizan_means_v(global const float4 *in, global const float *mc, global float *mr, global float *mg,
                global float *mb, global float *rest, const int w, const int h,
                global const unsigned char (*const xtrans)[6], constant float *kern, const int r,
                constant float *across, constant float *down)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= w || y >= h) return;
  float4 s = (float4)(0.0f);
  for(int t = -r; t <= r; t++) s += kern[t + r] * in[fold_mirror(y + t, h - 1) * w + x];
  float count[3] = { 0.0f, 0.0f, 0.0f };
  for(int c = 0; c < 3; c++)
    for(int q = 0; q < 6; q++) count[c] += across[(c * 6 + q) * w + x] * down[q * h + y];
  const int k = y * w + x;
  const float m[3] = { fp32_div(s.x, count[0]), fp32_div(s.y, count[1]), fp32_div(s.z, count[2]) };
  mr[k] = m[0];
  mg[k] = m[1];
  mb[k] = m[2];
  rest[k] = mc[k] - m[xtrans[y % 6][x % 6]];
}

static inline float _lum(global const float *mc, global const float *c1, global const float *c2,
                         constant float *pat, const int k, const int x, const int y)
{
  const int t = (y % 6) * 6 + x % 6;
  return mc[k] - c1[k] * pat[t] - c2[k] * pat[36 + t];
}

static inline float3 _rgb(const float lum, const float c1, const float c2, const float g)
{
  return (float3)(lum - g * c1 + c2, lum + (1.0f - g) * c1, lum - g * c1 - c2);
}

// one channel of the separation under the curve
kernel void
mimizan_channel(global const float *mc, global const float *c1, global const float *c2, global float *out,
                const int w, const int h, constant float *pat, const float g, const int channel)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= w || y >= h) return;
  const int k = y * w + x;
  const float3 rgb = _rgb(_lum(mc, c1, c2, pat, k, x, y), c1[k], c2[k], g);
  out[k] = channel == 0 ? rgb.x : channel == 1 ? rgb.y : rgb.z;
}

kernel void
mimizan_product(global const float *a, global const float *b, global float *out, const int n)
{
  const int k = get_global_id(0);
  if(k >= n) return;
  out[k] = a[k] * b[k];
}

// the line through the window's colours: the means of r, g, b and their second moments
kernel void
mimizan_refine(global const float *mc, global const float *c1, global const float *c2,
               global const float *mr, global const float *mg, global const float *mb,
               global const float *srr, global const float *sgg, global const float *sbb,
               global const float *srg, global const float *srb, global const float *sgb,
               global float *n1, global float *n2, const int w, const int h,
               constant float *pat, const float g, global const unsigned char (*const xtrans)[6],
               const float hold, const float floor, const float power)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= w || y >= h) return;
  const int k = y * w + x;
  const float old1 = c1[k], old2 = c2[k];
  n1[k] = old1;
  n2[k] = old2;
  const float mu[3] = { mr[k], mg[k], mb[k] };
  const float m00 = srr[k] - mu[0] * mu[0];
  const float m11 = sgg[k] - mu[1] * mu[1];
  const float m22 = sbb[k] - mu[2] * mu[2];
  const float m01 = srg[k] - mu[0] * mu[1];
  const float m02 = srb[k] - mu[0] * mu[2];
  const float m12 = sgb[k] - mu[1] * mu[2];
  const float s[3][3] = { { m00, m01, m02 }, { m01, m11, m12 }, { m02, m12, m22 } };
  const float trace = m00 + m11 + m22;
  if(trace <= FLT_MIN) return;
  int start = 0;
  for(int a = 1; a < 3; a++)
    if(s[a][a] > s[start][start]) start = a;
  float d[3] = { s[start][0], s[start][1], s[start][2] };
  float lambda = 0.0f;
  for(int it = 0; it < 12; it++)
  {
    const float norm = fmax(sqrt_refined(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]), FLT_MIN);
    for(int c = 0; c < 3; c++) d[c] = fp32_div(d[c], norm);
    float next[3];
    for(int c = 0; c < 3; c++) next[c] = s[c][0] * d[0] + s[c][1] * d[1] + s[c][2] * d[2];
    lambda = next[0] * d[0] + next[1] * d[1] + next[2] * d[2];
    for(int c = 0; c < 3; c++) d[c] = next[c];
  }
  const float norm = fmax(sqrt_refined(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]), FLT_MIN);
  for(int c = 0; c < 3; c++) d[c] = fp32_div(d[c], norm);
  const float on_line = clipf(0.5f * (fp32_div(3.0f * lambda, trace) - 1.0f));
  const float dc0 = d[1] - 0.5f * (d[0] + d[2]), dc1 = 0.5f * (d[0] - d[2]);
  const float line_colour = lambda * (dc0 * dc0 + dc1 * dc1);
  const float colour = m11 + 0.25f * (m00 + m22 + 2.0f * m02) - (m01 + m12) + 0.25f * (m00 + m22 - 2.0f * m02);
  const float colour_on_line = clipf(fp32_div(line_colour, fmax(colour, FLT_MIN)));
  const float trust = dtcl_pow(on_line * colour_on_line, power) * fp32_div(line_colour, line_colour + floor * floor);
  const float3 first = _rgb(_lum(mc, c1, c2, pat, k, x, y), old1, old2, g);
  const float fv[3] = { first.x, first.y, first.z };
  float t_first = 0.0f;
  for(int c = 0; c < 3; c++) t_first += d[c] * (fv[c] - mu[c]);
  const int c = xtrans[y % 6][x % 6];
  const float t = fp32_div(hold * t_first + d[c] * (mc[k] - mu[c]), hold + d[c] * d[c] + 1e-9f);
  const float xn0 = mu[0] + d[0] * t, xn1 = mu[1] + d[1] * t, xn2 = mu[2] + d[2] * t;
  n1[k] = old1 + trust * (xn1 - 0.5f * (xn0 + xn2) - old1);
  n2[k] = old2 + trust * (0.5f * (xn0 - xn2) - old2);
}

// what the luminance has between neighbours, squared
kernel void
mimizan_rough(global const float *mc, global const float *c1, global const float *c2, global float *out,
              const int w, const int h, constant float *pat)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= w || y >= h) return;
  const int xm = fold_mirror(x - 1, w - 1), xp = fold_mirror(x + 1, w - 1);
  const int ym = fold_mirror(y - 1, h - 1), yp = fold_mirror(y + 1, h - 1);
  const float v = _lum(mc, c1, c2, pat, y * w + x, x, y)
                  - 0.25f * (_lum(mc, c1, c2, pat, y * w + xm, xm, y) + _lum(mc, c1, c2, pat, y * w + xp, xp, y)
                     + _lum(mc, c1, c2, pat, ym * w + x, x, ym) + _lum(mc, c1, c2, pat, yp * w + x, x, yp));
  out[y * w + x] = v * v;
}

// kept where the luminance comes out smoother than before
kernel void
mimizan_blend(global const float *before, global const float *after, global const float *n1,
              global const float *n2, global float *c1, global float *c2, const int n, const float check)
{
  const int k = get_global_id(0);
  if(k >= n) return;
  const float keep = dtcl_recip(1.0f + dtcl_pow(fp32_div(after[k], fmax(before[k], FLT_MIN)), check));
  c1[k] += keep * (n1[k] - c1[k]);
  c2[k] += keep * (n2[k] - c2[k]);
}

// red, green and blue of the separation under the curve, back to light
static inline float3 _light(global const float *mc, global const float *c1, global const float *c2,
                            constant float *pat, const float g, const int w, const int x, const int y)
{
  const int k = y * w + x;
  const float3 rgb = _rgb(_lum(mc, c1, c2, pat, k, x, y), c1[k], c2[k], g);
  return (float3)(srgb_to_linear(rgb.x), srgb_to_linear(rgb.y), srgb_to_linear(rgb.z));
}

/* What a value gains in light where the variance it scatters with in light is the light
   itself: half the second derivative of the way back from the curve, times the square of the
   curve's slope, times the light. */
static inline float _gain(const float light)
{
  const float step = 0.02f, y = linear_to_srgb(light);
  const float below = srgb_to_linear(y - step), above = srgb_to_linear(y + step);
  const float bend = fp32_div(0.5f * (below + above) - light, step * step);
  const float slope = fp32_div(2.0f * step, above - below);
  return bend * slope * slope * fmax(light, 0.0f);
}

/* Per block of side and colour, as _mx_lift takes them: the sum, count, sum of squares and
   largest of the colour's photosites in light, the gain of the colour where it stands between
   its photosites, and the colour's sum over all pixels. */
kernel void
mimizan_stats(read_only image2d_t in, global const float *mc, global const float *c1, global const float *c2,
              global float *stats, const int w, const int h, constant float *pat, const float g,
              global const unsigned char (*const xtrans)[6], const int side, const int bw, const int bh)
{
  const int bx = get_global_id(0);
  const int by = get_global_id(1);
  if(bx >= bw || by >= bh) return;
  float v[3][6] = { { 0.0f } };
  for(int y = by * side; y < min(h, (by + 1) * side); y++)
    for(int x = bx * side; x < min(w, (bx + 1) * side); x++)
    {
      const float3 lin3 = _light(mc, c1, c2, pat, g, w, x, y);
      const float lin[3] = { lin3.x, lin3.y, lin3.z };
      const int own = xtrans[y % 6][x % 6];
      const float site = readsingle(in, x, y);
      for(int c = 0; c < 3; c++)
      {
        if(c == own)
        {
          v[c][0] += site;
          v[c][1] += 1.0f;
          v[c][2] += site * site;
          v[c][3] = fmax(v[c][3], site);
        }
        else
          v[c][4] += _gain(lin[c]);
        v[c][5] += lin[c];
      }
    }
  global float *o = stats + (by * bw + bx) * 18;
  for(int c = 0; c < 3; c++)
    for(int i = 0; i < 6; i++) o[c * 6 + i] = v[c][i];
}

// rgb of the separation in light, each colour lifted by lift times its gain between its photosites
kernel void
mimizan_output(global const float *mc, global const float *c1, global const float *c2,
               write_only image2d_t out, const int w, const int h, constant float *pat, const float g,
               global const unsigned char (*const xtrans)[6], const float lift_r, const float lift_g,
               const float lift_b)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= w || y >= h) return;
  const float3 lin = _light(mc, c1, c2, pat, g, w, x, y);
  const int own = xtrans[y % 6][x % 6];
  const float r = own == 0 ? lin.x : lin.x + lift_r * _gain(lin.x);
  const float gr = own == 1 ? lin.y : lin.y + lift_g * _gain(lin.y);
  const float b = own == 2 ? lin.z : lin.z + lift_b * _gain(lin.z);
  write_imagef(out, (int2)(x, y), (float4)(fmax(0.0f, r), fmax(0.0f, gr), fmax(0.0f, b), 0.0f));
}
