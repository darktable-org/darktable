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

/*
  Mimizan Bayer separation, after the pixel-adaptive mode of Mimizan Lab
  by Dragan Bojović, https://github.com/Draganito/mimizan (GPL-3.0-or-later).

  The white-balanced mosaic is modelled as
    m = L + eps*sx*sy*C1 + (a*sx + b*sy)*C2,   sx = (-1)^x, sy = (-1)^y
  with L = (R+2G+B)/4, C1 = (2G-R-B)/4, C2 = (R-B)/4 and the carrier signs
  eps, a, b given by the CFA phase. C1 sits on the diagonal carrier, C2 on
  both axis carriers. The chrominances are demodulated and low-passed, and
  L is the mosaic minus the remodulated chrominance, so it keeps the full
  resolution of the photosites.

  The two copies of C2 are weighted per pixel against each other (Dubois
  2005): luminance leaks into one copy only, so the copy with less local
  energy is trusted. The weight is sharpened by the orientation of a
  structure tensor of the chroma-free baseband. Each copy has a pass band
  narrow towards the luminance and wide along the carrier, and is opened
  to a wide square band where the ring between the two bands is coherent
  across the copies, which marks it as chroma.
*/

#define MIMIZAN_BORDER 24  // reach of the estimate is 19 pixels, even for the CFA phase

#define MIMIZAN_TRANSITION 0.25
#define MIMIZAN_ATTENUATION 45.0
#define MIMIZAN_C1_NARROW 0.095
#define MIMIZAN_C1_WIDE 0.23
#define MIMIZAN_C2_NARROW 0.095
#define MIMIZAN_C2_WIDE 0.26
#define MIMIZAN_RING_WIDE 0.25
#define MIMIZAN_ENERGY_SIGMA 4.5
#define MIMIZAN_TENSOR_BAND 0.35
#define MIMIZAN_TENSOR_SIGMA 0.75
#define MIMIZAN_RING_POWER 1.5f
#define MIMIZAN_TENSOR_POWER 1.375f
#define MIMIZAN_RING_TENSOR 0.125f

typedef struct _mimizan_kernel_t
{
  int n;
  float k[64];
} _mimizan_kernel_t;

static double _mimizan_bessel_i0(const double x)
{
  const double y = x * x / 4.0;
  double term = 1.0;
  double sum = 1.0;
  for(int k = 1; k < 200; k++)
  {
    term *= y / ((double)k * k);
    sum += term;
    if(term < sum * 1e-17) break;
  }
  return sum;
}

// Kaiser-windowed sinc low-pass with unit DC gain and a null at Nyquist
static void _mimizan_lowpass(_mimizan_kernel_t *kern, const double cutoff)
{
  const double a = MIMIZAN_ATTENUATION;
  const double beta = a > 50.0 ? 0.1102 * (a - 8.7)
                    : a >= 21.0 ? 0.5842 * pow(a - 21.0, 0.4) + 0.07886 * (a - 21.0)
                    : 0.0;
  int n = (int)ceil((a - 8.0) / (2.285 * 2.0 * M_PI * MIMIZAN_TRANSITION));
  n = MAX(n, 3) | 1;
  const double m = (n - 1) / 2.0;
  const double i0b = _mimizan_bessel_i0(beta);
  double h[64];
  double s = 0.0, t = 0.0;
  for(int i = 0; i < n; i++)
  {
    const double d = i - m;
    const double sinc = d == 0.0 ? 2.0 * cutoff : sin(2.0 * M_PI * cutoff * d) / (M_PI * d);
    const double r = 2.0 * d / (n - 1.0);
    h[i] = sinc * _mimizan_bessel_i0(beta * sqrt(MAX(1.0 - r * r, 0.0))) / i0b;
    s += h[i];
    t += (i & 1) ? -h[i] : h[i];
  }
  // add a + b*(-1)^i to every tap so that sum(h) = 1 and sum(h*(-1)^i) = 0
  const double det = (double)n * n - 1.0;
  const double ca = ((1.0 - s) * n + t) / det;
  const double cb = (-t * n - (1.0 - s)) / det;
  kern->n = n;
  for(int i = 0; i < n; i++)
    kern->k[i] = (float)(h[i] + ca + ((i & 1) ? -cb : cb));
}

// rows of src convolved with k, reflect-101 borders
static void _mimizan_rows(float *const restrict out,
                          const float *const restrict src,
                          const int width,
                          const int height,
                          const _mimizan_kernel_t *const kern)
{
  const int n = kern->n;
  const int half = n / 2;
  DT_OMP_FOR()
  for(int row = 0; row < height; row++)
  {
    const float *const in = src + (size_t)row * width;
    float *const o = out + (size_t)row * width;
    for(int col = 0; col < width; col++)
    {
      float sum = 0.0f;
      if(col >= half && col < width - half)
        for(int t = 0; t < n; t++) sum += kern->k[t] * in[col + t - half];
      else
        for(int t = 0; t < n; t++) sum += kern->k[t] * in[_mx_reflect(col + t - half, width)];
      o[col] = sum;
    }
  }
}

// columns of src convolved with k, every source row scaled by gain and,
// with alternate, by (-1)^row; reflect-101 borders
static void _mimizan_cols(float *const restrict out,
                          const float *const restrict src,
                          const int width,
                          const int height,
                          const _mimizan_kernel_t *const kern,
                          const float gain,
                          const gboolean alternate)
{
  const int n = kern->n;
  const int half = n / 2;
  DT_OMP_FOR()
  for(int row = 0; row < height; row++)
  {
    float *const o = out + (size_t)row * width;
    for(int col = 0; col < width; col++) o[col] = 0.0f;
    for(int t = 0; t < n; t++)
    {
      const int sr = _mx_reflect(row + t - half, height);
      const float kv = kern->k[t] * gain * (alternate && (sr & 1) ? -1.0f : 1.0f);
      const float *const in = src + (size_t)sr * width;
      for(int col = 0; col < width; col++) o[col] += kv * in[col];
    }
  }
}

// out = band-limited demodulation of src: rows with kr, columns with kc
static void _mimizan_band(float *const out,
                          float *const scratch,
                          const float *const src,
                          const int width,
                          const int height,
                          const _mimizan_kernel_t *const kr,
                          const _mimizan_kernel_t *const kc,
                          const float gain,
                          const gboolean alternate)
{
  _mimizan_rows(scratch, src, width, height, kr);
  _mimizan_cols(out, scratch, width, height, kc, gain, alternate);
}

// p := G * p^2
static void _mimizan_energy(float *const restrict p,
                            float *const restrict scratch,
                            const int width,
                            const int height,
                            const _mimizan_kernel_t *const g)
{
  const size_t npix = (size_t)width * height;
  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++) p[k] *= p[k];
  _mimizan_band(p, scratch, p, width, height, g, g, 1.0f, FALSE);
}

// the filters of the separation
typedef struct _mimizan_filters_t
{
  _mimizan_kernel_t k1n, k1w, kn, kw, kr, kb, g, gt;
} _mimizan_filters_t;

static void _mimizan_filters(_mimizan_filters_t *f)
{
  _mimizan_lowpass(&f->k1n, MIMIZAN_C1_NARROW);
  _mimizan_lowpass(&f->k1w, MIMIZAN_C1_WIDE);
  _mimizan_lowpass(&f->kn, MIMIZAN_C2_NARROW);
  _mimizan_lowpass(&f->kw, MIMIZAN_C2_WIDE);
  _mimizan_lowpass(&f->kr, MIMIZAN_RING_WIDE);
  _mimizan_lowpass(&f->kb, MIMIZAN_TENSOR_BAND);
  int r;
  _mx_gaussian(f->g.k, &r, MIMIZAN_ENERGY_SIGMA);
  f->g.n = 2 * r + 1;
  _mx_gaussian(f->gt.k, &r, MIMIZAN_TENSOR_SIGMA);
  f->gt.n = 2 * r + 1;
}

// carrier signs of the CFA phase at the buffer origin
static void _mimizan_signs(const uint32_t filters, float *eps, float *ca, float *cb)
{
  const int c00 = FC(0, 0, filters);
  const int c01 = FC(0, 1, filters);
  *eps = (c00 == RED || c00 == BLUE) ? -1.0f : 1.0f;
  *ca = c00 == RED || (c00 != BLUE && c01 == BLUE) ? 1.0f : -1.0f;
  *cb = c00 == RED || (c00 != BLUE && c01 == RED) ? 1.0f : -1.0f;
}

static void mimizan_bayer_demosaic(float *const restrict out,
                                   const float *const restrict in,
                                   const int width,
                                   const int height,
                                   const uint32_t filters)
{
  float eps, ca, cb;
  _mimizan_signs(filters, &eps, &ca, &cb);
  _mimizan_filters_t f;
  _mimizan_filters(&f);
  const _mimizan_kernel_t *k1n = &f.k1n, *k1w = &f.k1w, *kn = &f.kn, *kw = &f.kw, *kr = &f.kr, *kb = &f.kb,
                          *g = &f.g, *gt = &f.gt;

  const size_t npix = (size_t)width * height;
  float *const mx = dt_alloc_align_float(npix);   // mosaic times (-1)^x
  float *const tmp = dt_alloc_align_float(npix);
  float *const ori = dt_alloc_align_float(npix);  // baseband orientation t
  float *const c2 = dt_alloc_align_float(npix);
  float *const c2b = dt_alloc_align_float(npix);
  float *const wa = dt_alloc_align_float(npix);   // weight of copy a
  float *const aw = dt_alloc_align_float(npix);
  float *const bw = dt_alloc_align_float(npix);
  float *const ra = dt_alloc_align_float(npix);
  float *const rb = dt_alloc_align_float(npix);
  float *const kap = dt_alloc_align_float(npix);

  if(!mx || !tmp || !ori || !c2 || !c2b || !wa || !aw || !bw || !ra || !rb || !kap)
  {
    dt_print(DT_DEBUG_ALWAYS, "[demosaic] can't allocate Mimizan buffers");
    dt_control_log(_("can't allocate demosaic buffer"));
    goto finish;
  }

  DT_OMP_FOR()
  for(int row = 0; row < height; row++)
    for(int col = 0; col < width; col++)
    {
      const size_t k = (size_t)row * width + col;
      mx[k] = (col & 1) ? -in[k] : in[k];
    }

  // orientation of the baseband: share of vertical second differences in
  // the structure tensor, 0.5 where flat
  _mimizan_band(ori, tmp, in, width, height, kb, kb, 1.0f, FALSE);
  DT_OMP_FOR()
  for(int row = 0; row < height; row++)
  {
    const float *const r0 = ori + (size_t)row * width;
    const float *const rm = ori + (size_t)MAX(row - 1, 0) * width;
    const float *const rp = ori + (size_t)MIN(row + 1, height - 1) * width;
    for(int col = 0; col < width; col++)
    {
      const int cm = MAX(col - 1, 0);
      const int cp = MIN(col + 1, width - 1);
      const float gx = r0[cp] - 2.0f * r0[col] + r0[cm];
      const float gy = rp[col] - 2.0f * r0[col] + rm[col];
      ra[(size_t)row * width + col] = gx * gx;
      rb[(size_t)row * width + col] = gy * gy;
    }
  }
  _mimizan_band(ra, tmp, ra, width, height, gt, gt, 1.0f, FALSE);
  _mimizan_band(rb, tmp, rb, width, height, gt, gt, 1.0f, FALSE);
  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++)
  {
    const float s = ra[k] + rb[k];
    ori[k] = s > FLT_MIN ? rb[k] / s : 0.5f;
  }

  // copy a at (0.5, 0): narrow in x, wide in y; copy b at (0, 0.5): the transpose
  _mimizan_rows(tmp, mx, width, height, kn);
  _mimizan_cols(c2, tmp, width, height, kw, ca, FALSE);
  _mimizan_cols(ra, tmp, width, height, kn, ca, FALSE);
  _mimizan_band(c2b, tmp, in, width, height, kw, kn, cb, TRUE);
  _mimizan_band(rb, tmp, in, width, height, kn, kn, cb, TRUE);
  _mimizan_band(aw, tmp, mx, width, height, kr, kr, ca, FALSE);
  _mimizan_band(bw, tmp, in, width, height, kr, kr, cb, TRUE);

  // weight of copy a: the energy share of copy b, times the orientation
  dt_iop_image_copy(wa, c2, npix);
  dt_iop_image_copy(kap, c2b, npix);
  _mimizan_energy(wa, tmp, width, height, g);
  _mimizan_energy(kap, tmp, width, height, g);
  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++)
  {
    const float ea = wa[k] * powf(1.0f - ori[k], MIMIZAN_TENSOR_POWER);
    const float eb = kap[k] * powf(ori[k], MIMIZAN_TENSOR_POWER);
    const float s = ea + eb;
    wa[k] = s > FLT_MIN ? eb / s : 0.5f;
  }

  // coherence of the ring between the narrow and the wide band across the
  // two copies: chroma is in both, a luminance leak in one
  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++)
  {
    ra[k] = aw[k] - ra[k];
    rb[k] = bw[k] - rb[k];
    kap[k] = ra[k] * rb[k];
  }
  _mimizan_band(kap, tmp, kap, width, height, g, g, 1.0f, FALSE);
  _mimizan_energy(ra, tmp, width, height, g);
  _mimizan_energy(rb, tmp, width, height, g);

  // open each copy towards the wide band by its gain, blend the copies
  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++)
  {
    const float d = sqrtf(ra[k] * rb[k]);
    const float kappa = d > FLT_MIN ? powf(CLIP(kap[k] / d), MIMIZAN_RING_POWER) : 0.0f;
    const float c = fminf(1.0f, MIMIZAN_RING_TENSOR * fabsf(2.0f * ori[k] - 1.0f));
    const float w = wa[k];
    const float ga = kappa + (1.0f - kappa) * c * w;
    const float gb = kappa + (1.0f - kappa) * c * (1.0f - w);
    const float a = c2[k] + ga * (aw[k] - c2[k]);
    const float b = c2b[k] + gb * (bw[k] - c2b[k]);
    c2[k] = w * a + (1.0f - w) * b;
    kap[k] = w * ga + (1.0f - w) * gb;
  }

  // C1 on the diagonal carrier, the two elongated bands blended by the same
  // weight and opened by the same gain
  float *const c1 = aw;
  float *const c1v = bw;
  float *const c1w = ra;
  _mimizan_band(c1, tmp, mx, width, height, k1n, k1w, eps, TRUE);
  _mimizan_band(c1v, tmp, mx, width, height, k1w, k1n, eps, TRUE);
  _mimizan_band(c1w, tmp, mx, width, height, kr, kr, eps, TRUE);

  DT_OMP_FOR()
  for(int row = 0; row < height; row++)
  {
    const float sy = (row & 1) ? -1.0f : 1.0f;
    for(int col = 0; col < width; col++)
    {
      const size_t k = (size_t)row * width + col;
      const float sx = (col & 1) ? -1.0f : 1.0f;
      const float w = wa[k];
      const float b1 = w * c1[k] + (1.0f - w) * c1v[k];
      const float C1 = b1 + kap[k] * (c1w[k] - b1);
      const float C2 = c2[k];
      const float L = in[k] - eps * sx * sy * C1 - (ca * sx + cb * sy) * C2;

      float p[3] = { L - C1 + 2.0f * C2, L + C1, L - C1 - 2.0f * C2 };
      // a channel below zero: all three give up the same share of their
      // distance to L, so hue and luminance stay
      float s = 1.0f;
      for(int c = 0; c < 3; c++)
        if(p[c] < 0.0f) s = fminf(s, L > 0.0f ? L / (L - p[c]) : 0.0f);
      for(int c = 0; c < 3; c++)
        out[4 * k + c] = s < 1.0f ? fmaxf(0.0f, L + s * (p[c] - L)) : p[c];
      out[4 * k + 3] = 0.0f;
    }
  }

finish:
  dt_free_align(mx);
  dt_free_align(tmp);
  dt_free_align(ori);
  dt_free_align(c2);
  dt_free_align(c2b);
  dt_free_align(wa);
  dt_free_align(aw);
  dt_free_align(bw);
  dt_free_align(ra);
  dt_free_align(rb);
  dt_free_align(kap);
}
enum
{
  MB_K_LOAD,
  MB_K_ROWS,
  MB_K_COLS,
  MB_K_SQUARE,
  MB_K_TENSOR,
  MB_K_ORIENTATION,
  MB_K_WEIGHT,
  MB_K_RING,
  MB_K_BLEND,
  MB_K_OUTPUT,
  MB_KERNELS
};

static const char *_mb_kernel_names[MB_KERNELS]
    = { "mimizan_bayer_load",   "mimizan_bayer_rows",        "mimizan_bayer_cols",   "mimizan_bayer_square",
        "mimizan_bayer_tensor", "mimizan_bayer_orientation", "mimizan_bayer_weight", "mimizan_bayer_ring",
        "mimizan_bayer_blend",  "mimizan_bayer_output" };

typedef struct dt_mimizan_bayer_cl_global_t
{
  int kernel[MB_KERNELS];
} dt_mimizan_bayer_cl_global_t;

static dt_mimizan_bayer_cl_global_t *_mb_init_cl_global(const int program)
{
  dt_mimizan_bayer_cl_global_t *g = malloc(sizeof(dt_mimizan_bayer_cl_global_t));
  for(int k = 0; k < MB_KERNELS; k++) g->kernel[k] = dt_opencl_create_kernel(program, _mb_kernel_names[k]);
  return g;
}

static void _mb_free_cl_global(dt_mimizan_bayer_cl_global_t *g)
{
  if(!g) return;
  for(int k = 0; k < MB_KERNELS; k++) dt_opencl_free_kernel(g->kernel[k]);
  free(g);
}

#ifdef HAVE_OPENCL

typedef struct _mb_cl_t
{
  int devid;
  const int *kern;
  int width, height;
  cl_mem tmp;
} _mb_cl_t;

static cl_int _mb_rows_cl(const _mb_cl_t *c, cl_mem out, cl_mem src, cl_mem k, const int n)
{
  return dt_opencl_enqueue_kernel_2d_args(c->devid, c->kern[MB_K_ROWS], c->width, c->height,
    CLARG(src), CLARG(out), CLARG(c->width), CLARG(c->height), CLARG(k), CLARG(n));
}

static cl_int _mb_cols_cl(const _mb_cl_t *c, cl_mem out, cl_mem src, cl_mem k, const int n, const float gain,
                          const int alternate)
{
  return dt_opencl_enqueue_kernel_2d_args(c->devid, c->kern[MB_K_COLS], c->width, c->height,
    CLARG(src), CLARG(out), CLARG(c->width), CLARG(c->height), CLARG(k), CLARG(n), CLARG(gain), CLARG(alternate));
}

// out = band-limited demodulation of src, as _mimizan_band()
static cl_int _mb_band_cl(const _mb_cl_t *c, cl_mem out, cl_mem src, cl_mem kr, const int nr, cl_mem kc,
                          const int nc, const float gain, const int alternate)
{
  cl_int err = _mb_rows_cl(c, c->tmp, src, kr, nr);
  if(err == CL_SUCCESS) err = _mb_cols_cl(c, out, c->tmp, kc, nc, gain, alternate);
  return err;
}

// p := G * p^2
static cl_int _mb_energy_cl(const _mb_cl_t *c, cl_mem p, cl_mem g, const int n)
{
  const int npix = c->width * c->height;
  cl_int err = dt_opencl_enqueue_kernel_1d_args(c->devid, c->kern[MB_K_SQUARE], npix, CLARG(p), CLARG(npix));
  if(err == CL_SUCCESS) err = _mb_band_cl(c, p, p, g, n, g, n, 1.0f, FALSE);
  return err;
}

static int process_mimizan_bayer_cl(const int devid,
                                    const dt_mimizan_bayer_cl_global_t *gd,
                                    cl_mem dev_in,
                                    cl_mem dev_out,
                                    const int width,
                                    const int height,
                                    const uint32_t filters)
{
  float eps, ca, cb;
  _mimizan_signs(filters, &eps, &ca, &cb);
  _mimizan_filters_t f;
  _mimizan_filters(&f);
  const int *kern = gd->kernel;
  const int npix = width * height;
  const float tensor_power = MIMIZAN_TENSOR_POWER, ring_power = MIMIZAN_RING_POWER,
              ring_tensor = MIMIZAN_RING_TENSOR;

  enum { NBUF = 12, NFILT = 8 };
  cl_mem b[NBUF] = { NULL };
  cl_mem k[NFILT] = { NULL };
  const _mimizan_kernel_t *fk[NFILT] = { &f.k1n, &f.k1w, &f.kn, &f.kw, &f.kr, &f.kb, &f.g, &f.gt };
  cl_int err = CL_MEM_OBJECT_ALLOCATION_FAILURE;
  for(int i = 0; i < NFILT; i++)
    if(!(k[i] = dt_opencl_copy_host_to_device_constant(devid, sizeof(float) * fk[i]->n, (void *)fk[i]->k)))
      goto finish;
  for(int i = 0; i < NBUF; i++)
    if(!(b[i] = dt_opencl_alloc_device_buffer(devid, sizeof(float) * npix))) goto finish;

  cl_mem k1n = k[0], k1w = k[1], kn = k[2], kw = k[3], kr = k[4], kb = k[5], g = k[6], gt = k[7];
  const int n1n = f.k1n.n, n1w = f.k1w.n, nn = f.kn.n, nw = f.kw.n, nr = f.kr.n, nb = f.kb.n, ng = f.g.n,
            ngt = f.gt.n;
  cl_mem m = b[0], mx = b[1], ori = b[2], c2 = b[3], c2b = b[4], wa = b[5], aw = b[6], bw = b[7], ra = b[8],
         rb = b[9], kap = b[10];
  const _mb_cl_t c = { devid, kern, width, height, b[11] };

  err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MB_K_LOAD], width, height,
    CLARG(dev_in), CLARG(m), CLARG(mx), CLARG(width), CLARG(height));

  // orientation of the baseband
  if(err == CL_SUCCESS) err = _mb_band_cl(&c, ori, m, kb, nb, kb, nb, 1.0f, FALSE);
  if(err == CL_SUCCESS)
    err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MB_K_TENSOR], width, height,
      CLARG(ori), CLARG(ra), CLARG(rb), CLARG(width), CLARG(height));
  if(err == CL_SUCCESS) err = _mb_band_cl(&c, ra, ra, gt, ngt, gt, ngt, 1.0f, FALSE);
  if(err == CL_SUCCESS) err = _mb_band_cl(&c, rb, rb, gt, ngt, gt, ngt, 1.0f, FALSE);
  if(err == CL_SUCCESS)
    err = dt_opencl_enqueue_kernel_1d_args(devid, kern[MB_K_ORIENTATION], npix,
      CLARG(ra), CLARG(rb), CLARG(ori), CLARG(npix));

  // the two copies of C2, narrow and wide
  if(err == CL_SUCCESS) err = _mb_rows_cl(&c, c.tmp, mx, kn, nn);
  if(err == CL_SUCCESS) err = _mb_cols_cl(&c, c2, c.tmp, kw, nw, ca, FALSE);
  if(err == CL_SUCCESS) err = _mb_cols_cl(&c, ra, c.tmp, kn, nn, ca, FALSE);
  if(err == CL_SUCCESS) err = _mb_band_cl(&c, c2b, m, kw, nw, kn, nn, cb, TRUE);
  if(err == CL_SUCCESS) err = _mb_band_cl(&c, rb, m, kn, nn, kn, nn, cb, TRUE);
  if(err == CL_SUCCESS) err = _mb_band_cl(&c, aw, mx, kr, nr, kr, nr, ca, FALSE);
  if(err == CL_SUCCESS) err = _mb_band_cl(&c, bw, m, kr, nr, kr, nr, cb, TRUE);

  // weight of copy a
  if(err == CL_SUCCESS) err = dt_opencl_enqueue_copy_buffer_to_buffer(devid, c2, wa, 0, 0, sizeof(float) * npix);
  if(err == CL_SUCCESS) err = dt_opencl_enqueue_copy_buffer_to_buffer(devid, c2b, kap, 0, 0, sizeof(float) * npix);
  if(err == CL_SUCCESS) err = _mb_energy_cl(&c, wa, g, ng);
  if(err == CL_SUCCESS) err = _mb_energy_cl(&c, kap, g, ng);
  if(err == CL_SUCCESS)
    err = dt_opencl_enqueue_kernel_1d_args(devid, kern[MB_K_WEIGHT], npix,
      CLARG(wa), CLARG(kap), CLARG(ori), CLARG(tensor_power), CLARG(npix));

  // coherence of the ring across the copies, then the blend
  if(err == CL_SUCCESS)
    err = dt_opencl_enqueue_kernel_1d_args(devid, kern[MB_K_RING], npix,
      CLARG(aw), CLARG(bw), CLARG(ra), CLARG(rb), CLARG(kap), CLARG(npix));
  if(err == CL_SUCCESS) err = _mb_band_cl(&c, kap, kap, g, ng, g, ng, 1.0f, FALSE);
  if(err == CL_SUCCESS) err = _mb_energy_cl(&c, ra, g, ng);
  if(err == CL_SUCCESS) err = _mb_energy_cl(&c, rb, g, ng);
  if(err == CL_SUCCESS)
    err = dt_opencl_enqueue_kernel_1d_args(devid, kern[MB_K_BLEND], npix,
      CLARG(c2), CLARG(c2b), CLARG(aw), CLARG(bw), CLARG(ra), CLARG(rb), CLARG(kap), CLARG(wa), CLARG(ori),
      CLARG(ring_power), CLARG(ring_tensor), CLARG(npix));

  // C1 and the output
  cl_mem c1 = aw, c1v = bw, c1w = ra;
  if(err == CL_SUCCESS) err = _mb_band_cl(&c, c1, mx, k1n, n1n, k1w, n1w, eps, TRUE);
  if(err == CL_SUCCESS) err = _mb_band_cl(&c, c1v, mx, k1w, n1w, k1n, n1n, eps, TRUE);
  if(err == CL_SUCCESS) err = _mb_band_cl(&c, c1w, mx, kr, nr, kr, nr, eps, TRUE);
  if(err == CL_SUCCESS)
    err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MB_K_OUTPUT], width, height,
      CLARG(m), CLARG(c1), CLARG(c1v), CLARG(c1w), CLARG(c2), CLARG(kap), CLARG(wa), CLARG(dev_out),
      CLARG(width), CLARG(height), CLARG(eps), CLARG(ca), CLARG(cb));

finish:
  for(int i = 0; i < NBUF; i++) dt_opencl_release_mem_object(b[i]);
  for(int i = 0; i < NFILT; i++) dt_opencl_release_mem_object(k[i]);
  return err;
}

#endif // HAVE_OPENCL
