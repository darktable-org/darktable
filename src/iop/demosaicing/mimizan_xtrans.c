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
  Least-squares carrier demultiplexing of an X-Trans mosaic, after Mimizan Lab
  0.99.15 by Dragan Bojović (crates/mimizan-lab-xtrans of
  https://github.com/Draganito/mimizan, GPL-3.0-or-later; the method is
  described in docs/PAPER-XTRANS.md there).

  With g the share of green photosites the mosaic is
    m = L + C1*pg + C2*pd,  pg = [G] - g,  pd = [R] - [B]
    L = g*G + (1-g)*(R+B)/2,  C1 = G - (R+B)/2,  C2 = (R-B)/2.
  The 6x6 tile ties every frequency to 35 others, a multiple of 1/6 c/px
  away. Luminance and both chrominances of such a set of 36 bins are
  estimated at once by least squares under a prior on their spectra
  (power laws, white noise, a Gaussian lens). The white balance multiplies
  the noise of red and blue, so the noise of each colour is its own: a power
  of the balance, searched with the rest. The prior is the one the mosaic
  itself is most probable under (Whittle's likelihood, Nelder-Mead from four
  starts), the chrominance shares and exponent held weakly to where they
  usually are. Twenty-one priors around it are weighed per pixel by the
  local evidence. What is slow in the picture is held out of that: each
  photosite less the local mean of its own colour's photosites is
  separated, and the means are put back as colour. Where the picture is two
  colours on a line the colour is then fitted to the photosites at their own
  resolution, and kept where it leaves the luminance smoother. Everything
  runs under the sRGB curve; back in light, under noise that differs between
  the colours, each colour is lifted between its photosites to the mean its
  photosites have.

  The estimate works on FFT windows of MX_TILE pixels plus a margin of
  MX_MARGIN on every side. Outside the frame the mosaic is mirrored about
  the largest sub-frame whose edges are symmetry lines of the tile.
*/

#define MX_TILE 672
#define MX_MARGIN 48
#define MX_STRIDE 8         // every 8th set in each direction for the prior search
#define MX_PRIORS 21
#define MX_SEL_SIGMA 6.0    // window of the local evidence
#define MX_SEL_SHARP 20.0   // pixels' worth of evidence in the weight
#define MX_NOISE_TOP 8.0     // highest log of the noise the search may find
#define MX_SHARES_HOLD 3e-4  // per squared log of a chrominance share off its usual one
#define MX_EXPONENTS_HOLD 3e-4 // per squared difference of the exponents off its usual one
#define MX_EXPONENTS_USUAL -0.7 // usual chrominance exponent less the luminance's
#define MX_ROUNDS 400        // Nelder-Mead rounds from one start, at most
#define MX_SLOW 24.0         // Gaussian of the means of each colour's photosites held out of the separation
#define MX_HOLD_BLOCK 48     // side of the blocks that say what a colour lacks between its photosites
#define MX_FLATTEST 0.05     // share of the blocks with the least scatter, at whose end it is the photosites' own
#define MX_BURNT 0.9         // a block with a photosite this near the colour's brightest says nothing of the scatter
#define MX_PACKED (36 * 37 / 2)
#define MX_BORDER 120       // overlap of the row tiling, a multiple of 6 to keep the tile phase

static const double mx_shares_usual[2] = { -3.8, -2.2 }; // usual logs of the chrominance shares

typedef double complex mx_cplx;
typedef float complex mx_cplxf; // the windows and their transforms

typedef struct mx_prior_t
{
  double alpha, alpha_c, f0;
  double chroma[2];
  double noise, lens;
  double noise_rb[2]; // variance of the red and blue photosites' noise against the green ones'
  int oriented;
  double theta, k;
} mx_prior_t;

// a carrier of a modulation pattern; its coefficient is a times the phase of (k, l) about the
// tile's centre of symmetry, see mx_pattern_t
typedef struct mx_carrier_t
{
  int k, l;
  double a;
} mx_carrier_t;

// the modulation patterns of a tile and the carriers of C1 and C2
// per bin, the bins of its block of G below and above it, ascending
typedef struct mx_blocks_t
{
  int nlow[36], low[36][36];
  int nhigh[36], high[36][36];
} mx_blocks_t;

typedef struct mx_pattern_t
{
  double g;
  double pg[6][6], pd[6][6];
  int n[2];
  mx_carrier_t c[2][36];
  int block[36];  // the bins of a block of G are coupled by carrier pairs, those of two blocks not
  mx_blocks_t near[2];  // without and with the single carriers of noise that differs between the colours
  double red_blue;      // the share of red and blue photosites
  int to[2][36][12];        // per chrominance, bin and carrier: the bin the carrier brings it to
  double pair[2][12][12];   // per chrominance, the product of two carriers
  /* The tile is the same turned by half about a photosite (cx, cy), so about it the carriers
     are real. With every bin (a, b) of a set turned by phase = exp(-2 pi i (a cx + b cy) / 6)
     the covariance of the set is real: G = phase R phase^H. R is what is built and factored. */
  mx_cplx phase[36];
} mx_pattern_t;

typedef struct mx_geom_t
{
  int width, height;   // the buffer
  int fx, fy, fw, fh;  // the mirrored frame inside it
  int sx, sy;          // kept part of a window
  int tw, th;          // window, multiples of 6
  int nwx, nwy;        // windows across and down
} mx_geom_t;

typedef struct mx_fft_t
{
  int n, nr;
  int radix[32];
  mx_cplxf *root;
} mx_fft_t;

static inline int _mx_up6(const int n)
{
  return (n + 5) / 6 * 6;
}

static inline int _mx_reflect(const int i, const int n)
{
  if(n <= 1) return 0;
  const int period = 2 * (n - 1);
  int j = i % period;
  if(j < 0) j += period;
  return j >= n ? period - j : j;
}

static inline int _mx_color(const uint8_t (*const xtrans)[6], const int x, const int y)
{
  return xtrans[((y % 6) + 6) % 6][((x % 6) + 6) % 6];
}

// FALSE for a tile that is not the same turned by half about one of its photosites
static gboolean _mx_pattern(mx_pattern_t *p, const uint8_t (*const xtrans)[6], const int dx, const int dy)
{
  int greens = 0;
  for(int y = 0; y < 6; y++)
    for(int x = 0; x < 6; x++) greens += _mx_color(xtrans, x + dx, y + dy) == GREEN;
  p->g = greens / 36.0;
  for(int y = 0; y < 6; y++)
    for(int x = 0; x < 6; x++)
    {
      const int c = _mx_color(xtrans, x + dx, y + dy);
      p->pg[y][x] = c == GREEN ? 1.0 - p->g : -p->g;
      p->pd[y][x] = c == RED ? 1.0 : c == BLUE ? -1.0 : 0.0;
    }
  // the carriers about (cx, cy), for the first photosite about which they are all real
  gboolean real = FALSE;
  for(int centre = 0; centre < 36 && !real; centre++)
  {
    const int cx = centre % 6, cy = centre / 6;
    real = TRUE;
    for(int kind = 0; kind < 2; kind++)
    {
      p->n[kind] = 0;
      for(int l = 0; l < 6; l++)
        for(int k = 0; k < 6; k++)
        {
          double complex a = 0.0;
          for(int y = 0; y < 6; y++)
            for(int x = 0; x < 6; x++)
            {
              const double v = kind ? p->pd[y][x] : p->pg[y][x];
              a += v / 36.0 * cexp(-2.0 * I * M_PI * ((k * (x - cx) + l * (y - cy) + 72) % 6) / 6.0);
            }
          real &= fabs(cimag(a)) < 1e-9;
          if(cabs(a) > 1e-12) p->c[kind][p->n[kind]++] = (mx_carrier_t){ k, l, creal(a) };
        }
    }
    for(int i = 0; i < 36; i++) p->phase[i] = cexp(-2.0 * I * M_PI * (((i % 6) * cx + (i / 6) * cy) % 6) / 6.0);
  }
  if(!real) return FALSE;
  for(int kind = 0; kind < 2; kind++)
    for(int c = 0; c < p->n[kind]; c++)
    {
      for(int bin = 0; bin < 36; bin++)
        p->to[kind][bin][c] = ((bin / 6 + p->c[kind][c].l) % 6) * 6 + (bin % 6 + p->c[kind][c].k) % 6;
      for(int c2 = 0; c2 < p->n[kind]; c2++) p->pair[kind][c][c2] = p->c[kind][c].a * p->c[kind][c2].a;
    }
  p->red_blue = 0.0;
  for(int c = 0; c < p->n[1]; c++) p->red_blue += p->pair[1][c][c];
  // every bin takes the lowest bin it is coupled with, as in _mx_set_matrix: by carrier
  // pairs, and with noise that differs between the colours by single carriers too
  int block[36];
  for(int i = 0; i < 36; i++) block[i] = i;
  for(int single = 0; single < 2; single++)
  {
    for(gboolean changed = TRUE; changed;)
    {
      changed = FALSE;
      for(int kind = 0; kind < 2; kind++)
        for(int bin = 0; bin < 36; bin++)
          for(int c = 0; c < p->n[kind]; c++)
            for(int c2 = -single; c2 < p->n[kind]; c2++)
            {
              const int i = p->to[kind][bin][c], j = c2 < 0 ? bin : p->to[kind][bin][c2];
              const int m = MIN(block[i], block[j]);
              changed |= block[i] != m || block[j] != m;
              block[i] = block[j] = m;
            }
    }
    if(!single) memcpy(p->block, block, sizeof(block));
    mx_blocks_t *near = &p->near[single];
    for(int i = 0; i < 36; i++)
    {
      near->nlow[i] = near->nhigh[i] = 0;
      for(int k = 0; k < 36; k++)
        if(block[k] == block[i] && k != i)
        {
          if(k < i) near->low[i][near->nlow[i]++] = k;
          else near->high[i][near->nhigh[i]++] = k;
        }
    }
  }
  return TRUE;
}

// whether the noise differs between the colours
static inline int _mx_coupled(const mx_prior_t *p)
{
  return p->noise_rb[0] != 1.0 || p->noise_rb[1] != 1.0;
}

// a frame whose edges mirror the tile, at most 7 pixels smaller than the buffer
static gboolean _mx_tile_mirrors(const uint8_t (*const xtrans)[6], const int ox, const int oy,
                                 const int w, const int h)
{
  for(int y = 0; y < 6; y++)
    for(int d = 1; d < 6; d++)
      if(_mx_color(xtrans, ox - d, oy + y) != _mx_color(xtrans, ox + d, oy + y)
         || _mx_color(xtrans, ox + w - 1 + d, oy + y) != _mx_color(xtrans, ox + w - 1 - d, oy + y))
        return FALSE;
  for(int x = 0; x < 6; x++)
    for(int d = 1; d < 6; d++)
      if(_mx_color(xtrans, ox + x, oy - d) != _mx_color(xtrans, ox + x, oy + d)
         || _mx_color(xtrans, ox + x, oy + h - 1 + d) != _mx_color(xtrans, ox + x, oy + h - 1 - d))
        return FALSE;
  return TRUE;
}

static int _mx_fft_size(const int n)
{
  for(int m = _mx_up6(n);; m += 6)
  {
    int q = m / 6;
    while(q % 2 == 0) q /= 2;
    while(q % 3 == 0) q /= 3;
    if(q == 1) return m;
  }
}

static gboolean _mx_geometry(mx_geom_t *g, const uint8_t (*const xtrans)[6], const int width, const int height)
{
  g->width = width;
  g->height = height;
  mx_pattern_t pat;
  if(width < 24 || height < 24 || !_mx_pattern(&pat, xtrans, 0, 0)) return FALSE;
  for(int y = 0; y < 6; y++)
    for(int x = 0; x < 6; x++)
    {
      const int fw = (width - x - 1) / 3 * 3 + 1;
      const int fh = (height - y - 1) / 3 * 3 + 1;
      if(_mx_tile_mirrors(xtrans, x, y, fw, fh))
      {
        g->fx = x;
        g->fy = y;
        g->fw = fw;
        g->fh = fh;
        g->sx = MIN(MX_TILE, _mx_up6(width));
        g->sy = MIN(MX_TILE, _mx_up6(height));
        g->tw = _mx_fft_size(g->sx + 2 * MX_MARGIN);
        g->th = _mx_fft_size(g->sy + 2 * MX_MARGIN);
        g->nwx = (width + g->sx - 1) / g->sx;
        g->nwy = (height + g->sy - 1) / g->sy;
        return TRUE;
      }
    }
  return FALSE;
}

// the mosaic at (x, y) of the buffer, mirrored about the frame outside it
static inline float _mx_sample(const float *const m, const mx_geom_t *const g, const int x, const int y)
{
  const int sx = g->fx + _mx_reflect(x - g->fx, g->fw);
  const int sy = g->fy + _mx_reflect(y - g->fy, g->fh);
  return m[(size_t)sy * g->width + sx];
}

static inline float _mx_srgb(const float v)
{
  return v <= 0.0031308f ? 12.92f * v : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
}


/* ---- FFT of lengths 6 * 2^a * 3^b, Stockham ---- */

static void _mx_fft_plan(mx_fft_t *f, const int n)
{
  f->n = n;
  f->nr = 0;
  int q = n;
  while(q % 3 == 0) { f->radix[f->nr++] = 3; q /= 3; }
  while(q % 4 == 0) { f->radix[f->nr++] = 4; q /= 4; }
  while(q % 2 == 0) { f->radix[f->nr++] = 2; q /= 2; }
  f->root = dt_alloc_align_type(mx_cplxf, n);
  for(int k = 0; k < n; k++) f->root[k] = cexp(-2.0 * I * M_PI * k / n);
}

static void _mx_fft_free(mx_fft_t *f)
{
  dt_free_align(f->root);
  f->root = NULL;
}

// forward transform of x in place, y is scratch of the same length
// the product of finite numbers, without the care the operator takes of infinities
static inline mx_cplxf _mx_mul(const mx_cplxf a, const mx_cplxf b)
{
  return crealf(a) * crealf(b) - cimagf(a) * cimagf(b) + (crealf(a) * cimagf(b) + cimagf(a) * crealf(b)) * I;
}

// Stockham transform of the n values in x, with y as scratch
static void _mx_fft_line(const mx_fft_t *f, mx_cplxf *x, mx_cplxf *y)
{
  const int n = f->n;
  const mx_cplxf w3 = cexp(-2.0 * I * M_PI / 3.0), w9 = conjf(w3);
  mx_cplxf *a = x, *b = y;
  int len = n, s = 1;
  for(int r = 0; r < f->nr; r++)
  {
    const int p = f->radix[r];
    const int m = len / p;
    const int step = n / len;
    if(p == 2)
      for(int j = 0; j < m; j++)
      {
        const mx_cplxf t1 = f->root[j * step];
        for(int q = 0; q < s; q++)
        {
          const mx_cplxf a0 = a[q + s * j], a1 = a[q + s * (j + m)];
          b[q + s * (2 * j)] = a0 + a1;
          b[q + s * (2 * j + 1)] = _mx_mul(a0 - a1, t1);
        }
      }
    else if(p == 4)
      for(int j = 0; j < m; j++)
      {
        const mx_cplxf t1 = f->root[j * step], t2 = f->root[2 * j * step], t3 = f->root[3 * j * step];
        for(int q = 0; q < s; q++)
        {
          const mx_cplxf a0 = a[q + s * j], a1 = a[q + s * (j + m)];
          const mx_cplxf a2 = a[q + s * (j + 2 * m)], a3 = a[q + s * (j + 3 * m)];
          const mx_cplxf e0 = a0 + a2, e1 = a0 - a2, o0 = a1 + a3, o1 = a1 - a3;
          // o1 times -i
          const mx_cplxf r1 = cimagf(o1) - crealf(o1) * I;
          b[q + s * (4 * j)] = e0 + o0;
          b[q + s * (4 * j + 1)] = _mx_mul(e1 + r1, t1);
          b[q + s * (4 * j + 2)] = _mx_mul(e0 - o0, t2);
          b[q + s * (4 * j + 3)] = _mx_mul(e1 - r1, t3);
        }
      }
    else
      for(int j = 0; j < m; j++)
      {
        const mx_cplxf t1 = f->root[j * step], t2 = f->root[2 * j * step];
        for(int q = 0; q < s; q++)
        {
          const mx_cplxf a0 = a[q + s * j], a1 = a[q + s * (j + m)], a2 = a[q + s * (j + 2 * m)];
          b[q + s * (3 * j)] = a0 + a1 + a2;
          b[q + s * (3 * j + 1)] = _mx_mul(a0 + _mx_mul(w3, a1) + _mx_mul(w9, a2), t1);
          b[q + s * (3 * j + 2)] = _mx_mul(a0 + _mx_mul(w9, a1) + _mx_mul(w3, a2), t2);
        }
      }
    mx_cplxf *t = a;
    a = b;
    b = t;
    len = m;
    s *= p;
  }
  if(a != x) memcpy(x, a, sizeof(mx_cplxf) * n);
}

// 2D transform of a tw x th buffer; the inverse is scaled by 1/(tw*th)
static void _mx_fft2(const mx_fft_t *fw, const mx_fft_t *fh, mx_cplxf *buf, const gboolean inverse)
{
  const int tw = fw->n, th = fh->n;
  const size_t n = (size_t)tw * th;
  if(inverse)
    for(size_t k = 0; k < n; k++) buf[k] = conjf(buf[k]);
  DT_OMP_FOR()
  for(int y = 0; y < th; y++)
  {
    mx_cplxf *scratch = dt_alloc_align_type(mx_cplxf, tw);
    _mx_fft_line(fw, buf + (size_t)y * tw, scratch);
    dt_free_align(scratch);
  }
  // the columns, as many at once as lie in one cache line
  enum { at_once = 8 };
  DT_OMP_FOR()
  for(int x = 0; x < tw; x += at_once)
  {
    const int nc = MIN(at_once, tw - x);
    mx_cplxf *col = dt_alloc_align_type(mx_cplxf, (at_once + 1) * th);
    for(int y = 0; y < th; y++)
      for(int c = 0; c < nc; c++) col[c * th + y] = buf[(size_t)y * tw + x + c];
    for(int c = 0; c < nc; c++) _mx_fft_line(fh, col + c * th, col + at_once * th);
    for(int y = 0; y < th; y++)
      for(int c = 0; c < nc; c++) buf[(size_t)y * tw + x + c] = col[c * th + y];
    dt_free_align(col);
  }
  if(inverse)
  {
    const float scale = 1.0f / n;
    for(size_t k = 0; k < n; k++) buf[k] = conjf(buf[k]) * scale;
  }
}

// the spectrum of the window at (ox, oy) of the mosaic under the curve
static void _mx_spectrum(const float *const mc, const mx_geom_t *const g, const mx_fft_t *fw,
                         const mx_fft_t *fh, const int ox, const int oy, mx_cplxf *spec)
{
  DT_OMP_FOR()
  for(int y = 0; y < g->th; y++)
    for(int x = 0; x < g->tw; x++)
      spec[(size_t)y * g->tw + x] = _mx_sample(mc, g, ox + x, oy + y);
  _mx_fft2(fw, fh, spec, FALSE);
}

/* ---- the prior and the covariance of one set ---- */

static void _mx_power(const mx_prior_t *p, const double fu, const double fv, double *pl, double *pc)
{
  const double r2 = fu * fu + fv * fv;
  const double base = (p->f0 * p->f0 + r2) / (p->f0 * p->f0 + 0.0625);
  const double lens = exp(-4.0 * M_PI * M_PI * p->lens * p->lens * r2);
  double dir = 1.0;
  if(p->oriented && r2 > 0.0)
  {
    const double c = (fu * cos(p->theta) + fv * sin(p->theta)) / sqrt(r2);
    const double d = fmax(pow(c * c, p->k), 1e-3);
    // below 0.03 c/px the spectrum has no direction
    const double detail = r2 / (r2 + 0.03 * 0.03);
    dir = detail * d + (1.0 - detail);
  }
  *pl = lens * dir * pow(base, -p->alpha / 2.0);
  *pc = lens * dir * pow(base, -p->alpha_c / 2.0);
}

static inline double _mx_bin_freq(const int i, const int n)
{
  return 2 * i <= n ? (double)i / n : (double)i / n - 1.0;
}

// a bin at half the sampling rate stands for +1/2 and -1/2: the mean of both
static void _mx_bin_power(const mx_prior_t *p, const int u, const int v, const int tw, const int th,
                          double *pl, double *pc)
{
  const double fu = _mx_bin_freq(u, tw), fv = _mx_bin_freq(v, th);
  _mx_power(p, fu, fv, pl, pc);
  if(!p->oriented || (2 * u != tw && 2 * v != th)) return;
  double ql, qc;
  if(2 * u == tw)
    _mx_power(p, -fu, fv, &ql, &qc);
  else
    _mx_power(p, fu, -fv, &ql, &qc);
  *pl = 0.5 * (*pl + ql);
  *pc = 0.5 * (*pc + qc);
}

// covariance of the 36 bins of the set at (u0, v0), turned real (see mx_pattern_t), in g;
// chrominance powers in sc
static void _mx_set_matrix(const mx_geom_t *geo, const mx_pattern_t *pat, const mx_prior_t *p,
                           const int u0, const int v0, double *g, double sc[2][36])
{
  const int qw = geo->tw / 6, qh = geo->th / 6;
  double sl[36];
  for(int b = 0; b < 6; b++)
    for(int a = 0; a < 6; a++)
    {
      double l, c;
      _mx_bin_power(p, u0 + a * qw, v0 + b * qh, geo->tw, geo->th, &l, &c);
      sl[b * 6 + a] = l;
      sc[0][b * 6 + a] = c * p->chroma[0];
      sc[1][b * 6 + a] = c * p->chroma[1];
    }
  memset(g, 0, sizeof(double) * 36 * 36);
  for(int i = 0; i < 36; i++) g[i * 36 + i] = sl[i] + p->noise;
  // noise of variance 1 on green and noise_rb on red and blue: the pattern
  // 1 + (1 - g) * s - s * pg + d * pd, s and d half the sum and half the difference
  // of what red and blue have beyond green, ties the bins as a carrier does
  if(_mx_coupled(p))
  {
    const double s = 0.5 * (p->noise_rb[0] + p->noise_rb[1]) - 1.0, d = 0.5 * (p->noise_rb[0] - p->noise_rb[1]);
    for(int i = 0; i < 36; i++) g[i * 36 + i] += p->noise * pat->red_blue * s;
    for(int kind = 0; kind < 2; kind++)
    {
      const double weight = p->noise * (kind ? d : -s);
      for(int c = 0; c < pat->n[kind]; c++)
        for(int j = 0; j < 36; j++) g[pat->to[kind][j][c] * 36 + j] += pat->c[kind][c].a * weight;
    }
  }
  for(int kind = 0; kind < 2; kind++)
    for(int bin = 0; bin < 36; bin++)
    {
      const double s = sc[kind][bin];
      const int *to = pat->to[kind][bin];
      for(int c = 0; c < pat->n[kind]; c++)
      {
        double *row = g + to[c] * 36;
        for(int c2 = 0; c2 < pat->n[kind]; c2++) row[to[c2]] += pat->pair[kind][c][c2] * s;
      }
    }
}

/* What C2 takes of the red and blue photosites' noise beyond the green ones': of a
   variance w * noise, the part 1 - 1/sqrt(w), so that the luminance has the same noise
   on every photosite. own[0] adds to the power of C2, own[1] times the sum of C1 is
   taken from it, own[2] times the bin's own value added. */
static void _mx_own_noise(const mx_prior_t *p, const mx_pattern_t *pat, double own[3])
{
  const double er = p->noise * fmax(p->noise_rb[0] - sqrt(p->noise_rb[0]), 0.0);
  const double eb = p->noise * fmax(p->noise_rb[1] - sqrt(p->noise_rb[1]), 0.0);
  const double s = 0.5 * (er + eb), d = 0.5 * (er - eb);
  own[0] = s;
  own[1] = d;
  own[2] = d * pat->red_blue;
}

// Cholesky factor of a symmetric positive definite 36x36 matrix, lower triangle, in place;
// entries between two blocks are zero in G and in its factor
static void _mx_cholesky(double *g, const mx_blocks_t *b)
{
  for(int j = 0; j < 36; j++)
  {
    double d = g[j * 36 + j];
    for(int t = 0; t < b->nlow[j]; t++) d -= g[j * 36 + b->low[j][t]] * g[j * 36 + b->low[j][t]];
    d = sqrt(fmax(d, 1e-300));
    g[j * 36 + j] = d;
    for(int s = 0; s < b->nhigh[j]; s++)
    {
      const int i = b->high[j][s];
      double v = g[i * 36 + j];
      for(int t = 0; t < b->nlow[j]; t++) v -= g[i * 36 + b->low[j][t]] * g[j * 36 + b->low[j][t]];
      g[i * 36 + j] = v / d;
    }
  }
}

// the row of sets holding the conjugates of row v0, or -1 for a row that holds its own
static inline int _mx_mirrored(const int v0, const int qh)
{
  return v0 != 0 && 2 * v0 != qh ? qh - v0 : -1;
}

/* ---- the search for the prior ---- */

typedef struct mx_samples_t
{
  const mx_geom_t *geo;
  mx_pattern_t pat;
  int n;
  mx_cplx *y;  // per held set, window and bin: the spectrum turned as G is, as _mx_evidence takes them
} mx_samples_t;

// Whittle's likelihood of the samples under p, the level left free; larger is better
static double _mx_evidence(const mx_samples_t *s, const mx_prior_t *p)
{
  const int tw = s->geo->tw, th = s->geo->th;
  const int qw = tw / 6, qh = th / 6;
  const gboolean both = qw % MX_STRIDE == 0 && qh % MX_STRIDE == 0;
  const int nv = (qh + MX_STRIDE - 1) / MX_STRIDE, nu = (qw + MX_STRIDE - 1) / MX_STRIDE;
  double q = 0.0, d = 0.0, n = 0.0;
  DT_OMP_FOR(collapse(2) reduction(+ : q, d, n))
  for(int iv = 0; iv < nv; iv++)
    for(int iu = 0; iu < nu; iu++)
    {
      const int v0 = iv * MX_STRIDE, u0 = iu * MX_STRIDE;
      const int mirror = _mx_mirrored(v0, qh);
      if((mirror >= 0 && both && v0 > mirror) || (u0 == 0 && v0 == 0)) continue;
      const double times = mirror >= 0 && both ? 2.0 : 1.0;
      double g[36 * 36];
      double sc[2][36];
      const mx_blocks_t *near = &s->pat.near[_mx_coupled(p)];
      _mx_set_matrix(s->geo, &s->pat, p, u0, v0, g, sc);
      _mx_cholesky(g, near);
      double logdet = 0.0;
      for(int i = 0; i < 36; i++) logdet += 2.0 * log(g[i * 36 + i]);
      for(int w = 0; w < s->n; w++)
      {
        mx_cplx y[36];
        memcpy(y, s->y + ((size_t)(iv * nu + iu) * s->n + w) * 36, sizeof(y));
        for(int i = 0; i < 36; i++)
        {
          mx_cplx v = y[i];
          for(int t = 0; t < near->nlow[i]; t++) v -= g[i * 36 + near->low[i][t]] * y[near->low[i][t]];
          y[i] = v / g[i * 36 + i];
          q += times * creal(y[i] * conj(y[i]));
        }
      }
      d += times * logdet * s->n;
      n += times * 36.0 * s->n;
    }
  return -(n * log(q / n) + d) / n;
}

// z holds the exponents, the logs of the shares and of the noise, the lens, and the power
// of the balance the noise of red and blue has; start.noise_rb is the balance
static mx_prior_t _mx_to_prior(const double z[7], const mx_prior_t *start)
{
  mx_prior_t p = *start;
  p.alpha = CLAMP(z[0], 1.0, 8.0);
  p.alpha_c = CLAMP(z[1], 1.0, 8.0);
  p.chroma[0] = exp(CLAMP(z[2], -14.0, 5.0));
  p.chroma[1] = exp(CLAMP(z[3], -14.0, 5.0));
  p.noise = exp(CLAMP(z[4], -25.0, MX_NOISE_TOP));
  p.lens = fmin(fabs(z[5]), 4.0);
  for(int c = 0; c < 2; c++) p.noise_rb[c] = pow(start->noise_rb[c], CLAMP(z[6], 0.0, 2.0));
  return p;
}

typedef struct mx_vertex_t
{
  double z[7];
  double cost;
} mx_vertex_t;

static int _mx_vertex_cmp(const void *a, const void *b)
{
  const double ca = ((const mx_vertex_t *)a)->cost, cb = ((const mx_vertex_t *)b)->cost;
  return (ca > cb) - (ca < cb);
}

// the cost of a prior: minus the evidence, and the shares and the chrominance's exponent
// held weakly to where they usually are, which decides where the mosaic does not
static double _mx_cost(const mx_samples_t *s, const double z[7], const mx_prior_t *start)
{
  const mx_prior_t p = _mx_to_prior(z, start);
  double hold = 0.0;
  for(int c = 0; c < 2; c++)
  {
    const double off = CLAMP(z[2 + c], -14.0, 5.0) - mx_shares_usual[c];
    hold += MX_SHARES_HOLD * off * off;
  }
  const double between = p.alpha_c - p.alpha - MX_EXPONENTS_USUAL;
  return -_mx_evidence(s, &p) + hold + MX_EXPONENTS_HOLD * between * between;
}

/* the prior the mosaic under the curve is most probable under, from four starts; balance
   is what red and blue were multiplied by, and the power of it their noise has is searched
   with the rest */
static mx_prior_t _mx_fit_prior(const float *const mc, const mx_geom_t *const geo,
                                const uint8_t (*const xtrans)[6], const double balance[2])
{
  const mx_prior_t start = { 3.0, 3.0, 0.01, { 0.05, 0.05 }, 1e-4, 0.3, { balance[0], balance[1] }, 0, 0.0, 0.0 };
  const int nd = _mx_coupled(&start) ? 7 : 6;
  mx_samples_t s = { .geo = geo };
  _mx_pattern(&s.pat, xtrans, -MX_MARGIN, -MX_MARGIN);

  // windows at the first, middle and last tile position of each axis
  int px[3], py[3], nx = 0, ny = 0;
  for(int pass = 0; pass < 2; pass++)
  {
    const int n = pass ? geo->height : geo->width;
    const int step = pass ? geo->sy : geo->sx;
    const int all = (n + step - 1) / step;
    int *pos = pass ? py : px;
    int cnt = 0;
    if(all <= 3)
      for(int i = 0; i < all; i++) pos[cnt++] = i * step;
    else
    {
      pos[cnt++] = 0;
      pos[cnt++] = (all / 2) * step;
      pos[cnt++] = (all - 1) * step;
    }
    if(pass) ny = cnt; else nx = cnt;
  }
  // the bins of the held sets of every window
  const int tw = geo->tw, th = geo->th;
  const int qw = tw / 6, qh = th / 6;
  const int nv = (qh + MX_STRIDE - 1) / MX_STRIDE, nu = (qw + MX_STRIDE - 1) / MX_STRIDE;
  s.n = nx * ny;
  s.y = dt_alloc_align_type(mx_cplx, (size_t)nv * nu * s.n * 36);
  mx_cplxf *spec = dt_alloc_align_type(mx_cplxf, (size_t)tw * th);
  mx_fft_t fw, fh;
  _mx_fft_plan(&fw, tw);
  _mx_fft_plan(&fh, th);
  for(int w = 0; w < s.n; w++)
  {
    _mx_spectrum(mc, geo, &fw, &fh, px[w % nx] - MX_MARGIN, py[w / nx] - MX_MARGIN, spec);
    for(int iv = 0; iv < nv; iv++)
      for(int iu = 0; iu < nu; iu++)
        for(int i = 0; i < 36; i++)
          s.y[((size_t)(iv * nu + iu) * s.n + w) * 36 + i]
              = spec[(size_t)(iv * MX_STRIDE + i / 6 * qh) * tw + iu * MX_STRIDE + i % 6 * qw] * conj(s.pat.phase[i]);
  }
  _mx_fft_free(&fw);
  _mx_fft_free(&fh);
  dt_free_align(spec);

  const double x0[7] = { start.alpha, start.alpha_c, log(start.chroma[0]), log(start.chroma[1]),
                         log(start.noise), start.lens, 1.0 };
  const double steps[7] = { 0.6, 0.6, 1.0, 1.0, 2.0, 0.35, 0.5 };
  const double more[4][2] = { { 0.0, 0.0 }, { 6.0, 0.0 }, { 0.0, 0.5 }, { 6.0, 0.5 } };
  mx_vertex_t best = { .cost = INFINITY };
  for(int st = 0; st < 4; st++)
  {
    mx_vertex_t sx[8];
    memcpy(sx[0].z, x0, sizeof(x0));
    sx[0].z[4] += more[st][0];
    sx[0].z[5] += more[st][1];
    sx[0].cost = _mx_cost(&s, sx[0].z, &start);
    for(int k = 0; k < nd; k++)
    {
      sx[k + 1] = sx[0];
      sx[k + 1].z[k] += steps[k];
      sx[k + 1].cost = _mx_cost(&s, sx[k + 1].z, &start);
    }
    for(int it = 0; it < MX_ROUNDS; it++)
    {
      qsort(sx, nd + 1, sizeof(mx_vertex_t), _mx_vertex_cmp);
      if(sx[nd].cost - sx[0].cost < 2e-6) break;
      double centre[7] = { 0.0 };
      for(int v = 0; v < nd; v++)
        for(int k = 0; k < nd; k++) centre[k] += sx[v].z[k] / nd;
      const mx_vertex_t worst = sx[nd];
      mx_vertex_t along[2];
      const double ts[2] = { -1.0, -2.0 };
      for(int a = 0; a < 2; a++)
      {
        along[a] = worst;
        for(int k = 0; k < nd; k++) along[a].z[k] = centre[k] + ts[a] * (worst.z[k] - centre[k]);
        if(a == 1 && !(along[0].cost < sx[0].cost)) break;
        along[a].cost = _mx_cost(&s, along[a].z, &start);
      }
      const mx_vertex_t reflected = along[0];
      if(reflected.cost < sx[0].cost)
        sx[nd] = along[1].cost < reflected.cost ? along[1] : reflected;
      else if(reflected.cost < sx[nd - 1].cost)
        sx[nd] = reflected;
      else
      {
        const double t = reflected.cost < worst.cost ? -0.5 : 0.5;
        mx_vertex_t contracted = worst;
        for(int k = 0; k < nd; k++) contracted.z[k] = centre[k] + t * (worst.z[k] - centre[k]);
        contracted.cost = _mx_cost(&s, contracted.z, &start);
        if(contracted.cost < fmin(worst.cost, reflected.cost))
          sx[nd] = contracted;
        else
          for(int v = 1; v <= nd; v++)
          {
            for(int k = 0; k < nd; k++) sx[v].z[k] = sx[0].z[k] + 0.5 * (sx[v].z[k] - sx[0].z[k]);
            sx[v].cost = _mx_cost(&s, sx[v].z, &start);
          }
      }
    }
    qsort(sx, nd + 1, sizeof(mx_vertex_t), _mx_vertex_cmp);
    if(sx[0].cost < best.cost) best = sx[0];
  }
  dt_free_align(s.y);
  return _mx_to_prior(best.z, &start);
}

/* the priors weighed against each other: the one found, four shares of
   colour, eight directions at four times the colour, eight directions for
   lines near the sensor's limit */
static void _mx_bank(const mx_prior_t *found, mx_prior_t bank[MX_PRIORS])
{
  const double f[4] = { 0.0625, 0.25, 4.0, 16.0 };
  bank[0] = *found;
  for(int i = 0; i < 4; i++)
  {
    bank[1 + i] = *found;
    bank[1 + i].chroma[0] *= f[i];
    bank[1 + i].chroma[1] *= f[i];
  }
  mx_prior_t lines = *found;
  lines.alpha = fmin(found->alpha, 1.0);
  lines.alpha_c = 0.0;
  lines.chroma[0] = lines.chroma[1] = 0.0625;
  lines.noise = found->noise / 16.0;
  lines.lens = found->lens / 2.0;
  for(int j = 0; j < 8; j++)
  {
    bank[5 + j] = bank[3];
    bank[13 + j] = lines;
    bank[5 + j].oriented = bank[13 + j].oriented = 1;
    bank[5 + j].theta = bank[13 + j].theta = M_PI * j / 8.0;
    bank[5 + j].k = bank[13 + j].k = 8.0;
  }
}

/* ---- the first step: one prior on every window ---- */

typedef struct mx_ready_t
{
  int sets;
  double *factors;           // packed lower triangle per held set
  double (*powers)[2][36];   // chrominance powers per held set
  mx_blocks_t near;          // as in mx_pattern_t, for the prior set
  double own[3];             // as _mx_own_noise gives it, for the prior set
  int nfrom[2];
  int from[2][36][12];       // per chrominance and bin: the bins its carriers bring it from
  double afrom[2][36][12];
  mx_cplx phase[36];         // as in mx_pattern_t
  double logdet;             // per pixel of the window
} mx_ready_t;

static void _mx_ready_tables(mx_ready_t *r, const mx_pattern_t *pat)
{
  memcpy(r->phase, pat->phase, sizeof(r->phase));
  for(int kind = 0; kind < 2; kind++)
  {
    r->nfrom[kind] = pat->n[kind];
    for(int b = 0; b < 6; b++)
      for(int a = 0; a < 6; a++)
        for(int c = 0; c < pat->n[kind]; c++)
        {
          const mx_carrier_t *ci = &pat->c[kind][c];
          r->from[kind][b * 6 + a][c] = ((b + ci->l) % 6) * 6 + (a + ci->k) % 6;
          r->afrom[kind][b * 6 + a][c] = ci->a;
        }
  }
}

static gboolean _mx_ready_init(mx_ready_t *r, const mx_geom_t *geo, const mx_pattern_t *pat)
{
  r->sets = (geo->tw / 6) * (geo->th / 6 / 2 + 1);
  r->factors = dt_alloc_align_double((size_t)MX_PACKED * r->sets);
  r->powers = (double (*)[2][36])dt_alloc_align_double((size_t)2 * 36 * r->sets);
  _mx_ready_tables(r, pat);
  return r->factors && r->powers;
}

static void _mx_ready_set(mx_ready_t *r, const mx_geom_t *geo, const mx_pattern_t *pat, const mx_prior_t *p)
{
  const int qw = geo->tw / 6, qh = geo->th / 6;
  const mx_blocks_t *near = &pat->near[_mx_coupled(p)];
  r->near = *near;
  _mx_own_noise(p, pat, r->own);
  double logdet = 0.0;
  DT_OMP_FOR(reduction(+ : logdet))
  for(int v0 = 0; v0 <= qh / 2; v0++)
  {
    double g[36 * 36];
    double row = 0.0;
    for(int u0 = 0; u0 < qw; u0++)
    {
      const int set = v0 * qw + u0;
      _mx_set_matrix(geo, pat, p, u0, v0, g, r->powers[set]);
      _mx_cholesky(g, near);
      double *packed = r->factors + (size_t)set * MX_PACKED;
      for(int i = 0, at = 0; i < 36; at += ++i)
      {
        memcpy(packed + at, g + i * 36, sizeof(double) * (i + 1));
        row += 2.0 * log(g[i * 36 + i]);
      }
    }
    logdet += _mx_mirrored(v0, qh) >= 0 ? 2.0 * row : row;
  }
  r->logdet = logdet / ((double)geo->tw * geo->th);
}

static void _mx_ready_free(mx_ready_t *r)
{
  dt_free_align(r->factors);
  dt_free_align(r->powers);
}

/* the estimate on one window whose spectrum is spec: C1 + i*C2 in z1 and
   G^-1 M in z2, both back in the picture */
static void _mx_window_lmmse(const mx_ready_t *r, const mx_geom_t *geo, const mx_fft_t *fw,
                             const mx_fft_t *fh, const mx_cplxf *spec, mx_cplxf *z1, mx_cplxf *z2)
{
  const int tw = geo->tw, th = geo->th;
  const int qw = tw / 6, qh = th / 6;
  DT_OMP_FOR(collapse(2))
  for(int v0 = 0; v0 <= qh / 2; v0++)
    for(int u0 = 0; u0 < qw; u0++)
    {
      const int set = v0 * qw + u0;
      const double *l = r->factors + (size_t)set * MX_PACKED;
      // the bins turned as G is
      mx_cplx y[36];
      for(int b = 0; b < 6; b++)
        for(int a = 0; a < 6; a++)
          y[b * 6 + a] = spec[(size_t)(v0 + b * qh) * tw + u0 + a * qw] * conj(r->phase[b * 6 + a]);
      // L z = y
      int at = 0;
      for(int i = 0; i < 36; i++)
      {
        mx_cplx v = y[i];
        for(int t = 0; t < r->near.nlow[i]; t++) v -= l[at + r->near.low[i][t]] * y[r->near.low[i][t]];
        y[i] = v / l[at + i];
        at += i + 1;
      }
      // L^T x = z
      for(int i = 35; i >= 0; i--)
      {
        at -= i + 1;
        y[i] /= l[at + i];
        for(int t = 0; t < r->near.nlow[i]; t++) y[r->near.low[i][t]] -= l[at + r->near.low[i][t]] * y[i];
      }
      const int mirror = _mx_mirrored(v0, qh);
      for(int b = 0; b < 6; b++)
        for(int a = 0; a < 6; a++)
        {
          const int bin = b * 6 + a;
          mx_cplx sum[2], c[2];
          for(int kind = 0; kind < 2; kind++)
          {
            sum[kind] = 0.0;
            for(int f = 0; f < r->nfrom[kind]; f++)
              sum[kind] += r->afrom[kind][bin][f] * y[r->from[kind][bin][f]];
          }
          // C2 with the red and blue photosites' own noise; all turned back
          const mx_cplx turn = r->phase[bin];
          c[0] = turn * sum[0] * r->powers[set][0][bin];
          c[1] = turn * (sum[1] * (r->powers[set][1][bin] + r->own[0]) - r->own[1] * sum[0] + r->own[2] * y[bin]);
          const mx_cplx x_bin = turn * y[bin];
          const int x = u0 + a * qw;
          const size_t k = (size_t)(v0 + b * qh) * tw + x;
          z1[k] = c[0] + I * c[1];
          z2[k] = x_bin;
          if(mirror >= 0)
          {
            const size_t km = (size_t)(th - (v0 + b * qh)) * tw + (tw - x) % tw;
            z1[km] = conj(c[0]) + I * conj(c[1]);
            z2[km] = conj(x_bin);
          }
        }
    }
  _mx_fft2(fw, fh, z1, TRUE);
  _mx_fft2(fw, fh, z2, TRUE);
}

static void _mx_gaussian(float *kern, int *radius, const double sigma)
{
  const int r = MAX(1, (int)ceil(3.0 * sigma));
  double s = 0.0;
  for(int i = 0; i <= 2 * r; i++) s += exp(-(i - r) * (i - r) / (2.0 * sigma * sigma));
  for(int i = 0; i <= 2 * r; i++) kern[i] = exp(-(i - r) * (i - r) / (2.0 * sigma * sigma)) / s;
  *radius = r;
}

// separable Gaussian low-pass of a w x h plane, reflect-101 borders; tmp is a plane of the same size
static void _mx_blur(float *const out, const float *const in, float *const tmp, const int w, const int h,
                     const double sigma)
{
  float kern[2 * 3 * (int)MX_SLOW + 3];
  int r;
  _mx_gaussian(kern, &r, sigma);
  DT_OMP_FOR()
  for(int y = 0; y < h; y++)
  {
    const float *s = in + (size_t)y * w;
    float *o = tmp + (size_t)y * w;
    // away from the edges tap by tap along the row, at them through the mirror
    const int from = MIN(r, w), to = MAX(from, w - r);
    for(int x = 0; x < w; x++) o[x] = 0.0f;
    for(int t = -r; t <= r; t++)
    {
      const float kv = kern[t + r];
      for(int x = 0; x < from; x++) o[x] += kv * s[_mx_reflect(x + t, w)];
      for(int x = from; x < to; x++) o[x] += kv * s[x + t];
      for(int x = to; x < w; x++) o[x] += kv * s[_mx_reflect(x + t, w)];
    }
  }
  DT_OMP_FOR()
  for(int y = 0; y < h; y++)
  {
    float *o = out + (size_t)y * w;
    for(int x = 0; x < w; x++) o[x] = 0.0f;
    for(int t = -r; t <= r; t++)
    {
      const float kv = kern[t + r];
      const float *s = tmp + (size_t)_mx_reflect(y + t, h) * w;
      for(int x = 0; x < w; x++) o[x] += kv * s[x];
    }
  }
}

/* ---- the second step: colour that follows one line ---- */

#define MX_REF_PRE 1.0
#define MX_REF_WINDOW 2.0
#define MX_REF_HOLD 0.15f
#define MX_REF_FLOOR 0.001f
#define MX_REF_POWER 0.5f
#define MX_REF_CHECK 4.0f
#define MX_REF_CHECK_WINDOW 1.0

static inline void _mx_rgb(const float lum, const float c1, const float c2, const float g, float rgb[3])
{
  rgb[0] = lum - g * c1 + c2;
  rgb[1] = lum + (1.0f - g) * c1;
  rgb[2] = lum - g * c1 - c2;
}

// lum = m - C1*pg - C2*pd
static void _mx_luminance(float *lum, const float *mc, const float *c1, const float *c2,
                          const mx_pattern_t *pat, const int w, const int h)
{
  DT_OMP_FOR()
  for(int y = 0; y < h; y++)
    for(int x = 0; x < w; x++)
    {
      const size_t k = (size_t)y * w + x;
      lum[k] = mc[k] - c1[k] * pat->pg[y % 6][x % 6] - c2[k] * pat->pd[y % 6][x % 6];
    }
}

// what the luminance has between neighbours, squared, blurred
static void _mx_roughness(float *out, const float *lum, float *tmp, float *tmp2, const int w, const int h)
{
  DT_OMP_FOR()
  for(int y = 0; y < h; y++)
    for(int x = 0; x < w; x++)
    {
      const float *mid = lum + (size_t)y * w;
      const float v = mid[x] - (mid[_mx_reflect(x - 1, w)] + mid[_mx_reflect(x + 1, w)]
                                + lum[(size_t)_mx_reflect(y - 1, h) * w + x]
                                + lum[(size_t)_mx_reflect(y + 1, h) * w + x]) / 4.0f;
      tmp2[(size_t)y * w + x] = v * v;
    }
  _mx_blur(out, tmp2, tmp, w, h, MX_REF_CHECK_WINDOW);
}

/* the per-pixel fit of the line through the window's colours; mean holds 3
   planes, second 6 (rr, gg, bb, rg, rb, gb) */
static inline void _mx_refine_pixel(const float mean[3], const float second[6], const float first[3],
                                    const float mval, const int c, const float old1, const float old2,
                                    float *new1, float *new2)
{
  const double mu[3] = { mean[0], mean[1], mean[2] };
  const double s[3][3] = {
    { second[0] - mu[0] * mu[0], second[3] - mu[0] * mu[1], second[4] - mu[0] * mu[2] },
    { second[3] - mu[0] * mu[1], second[1] - mu[1] * mu[1], second[5] - mu[1] * mu[2] },
    { second[4] - mu[0] * mu[2], second[5] - mu[1] * mu[2], second[2] - mu[2] * mu[2] },
  };
  const double trace = s[0][0] + s[1][1] + s[2][2];
  *new1 = old1;
  *new2 = old2;
  if(trace <= FLT_MIN) return;
  int start = 0;
  for(int a = 1; a < 3; a++)
    if(s[a][a] > s[start][start]) start = a;
  double d[3] = { s[start][0], s[start][1], s[start][2] };
  double lambda = 0.0;
  for(int it = 0; it < 12; it++)
  {
    const double norm = fmax(sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]), 1e-300);
    for(int k = 0; k < 3; k++) d[k] /= norm;
    double next[3];
    for(int k = 0; k < 3; k++) next[k] = s[k][0] * d[0] + s[k][1] * d[1] + s[k][2] * d[2];
    lambda = next[0] * d[0] + next[1] * d[1] + next[2] * d[2];
    for(int k = 0; k < 3; k++) d[k] = next[k];
  }
  const double norm = fmax(sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]), 1e-300);
  for(int k = 0; k < 3; k++) d[k] /= norm;
  const double on_line = CLAMP((3.0 * lambda / trace - 1.0) / 2.0, 0.0, 1.0);
  const double dc0 = d[1] - (d[0] + d[2]) / 2.0, dc1 = (d[0] - d[2]) / 2.0;
  const double line_colour = lambda * (dc0 * dc0 + dc1 * dc1);
  const double colour = s[1][1] + (s[0][0] + s[2][2] + 2.0 * s[0][2]) / 4.0 - (s[0][1] + s[1][2])
                        + (s[0][0] + s[2][2] - 2.0 * s[0][2]) / 4.0;
  const double colour_on_line = CLAMP(line_colour / fmax(colour, FLT_MIN), 0.0, 1.0);
  const double trust = pow(on_line * colour_on_line, MX_REF_POWER) * line_colour
                       / (line_colour + MX_REF_FLOOR * MX_REF_FLOOR);
  double t_first = 0.0;
  for(int k = 0; k < 3; k++) t_first += d[k] * (first[k] - mu[k]);
  const double t = (MX_REF_HOLD * t_first + d[c] * (mval - mu[c])) / (MX_REF_HOLD + d[c] * d[c] + 1e-9);
  double xn[3];
  for(int k = 0; k < 3; k++) xn[k] = mu[k] + d[k] * t;
  const double n1 = xn[1] - (xn[0] + xn[2]) / 2.0, n2 = (xn[0] - xn[2]) / 2.0;
  *new1 = old1 + trust * (n1 - old1);
  *new2 = old2 + trust * (n2 - old2);
}

static inline float _mx_keep(const float before, const float after)
{
  return 1.0f / (1.0f + powf(after / fmaxf(before, FLT_MIN), MX_REF_CHECK));
}

/* c1 and c2 refined in place. planes holds 16 scratch planes of w x h. */
static void _mx_refine(const float *mc, float *c1, float *c2, const mx_pattern_t *pat,
                       const uint8_t (*const xtrans)[6], const int w, const int h, float **planes)
{
  const size_t n = (size_t)w * h;
  float *b[3] = { planes[0], planes[1], planes[2] };
  float *mean[3] = { planes[3], planes[4], planes[5] };
  float *second[6] = { planes[6], planes[7], planes[8], planes[9], planes[10], planes[11] };
  float *tmp = planes[12], *tmp2 = planes[13], *n1 = planes[14], *n2 = planes[15];
  const float g = pat->g;

  // the first step's channels, blurred until the pattern is gone
  for(int c = 0; c < 3; c++)
  {
    DT_OMP_FOR()
    for(size_t k = 0; k < n; k++)
    {
      const size_t x = k % w, y = k / w;
      const float lum = mc[k] - c1[k] * pat->pg[y % 6][x % 6] - c2[k] * pat->pd[y % 6][x % 6];
      float rgb[3];
      _mx_rgb(lum, c1[k], c2[k], g, rgb);
      tmp2[k] = rgb[c];
    }
    _mx_blur(b[c], tmp2, tmp, w, h, MX_REF_PRE);
    _mx_blur(mean[c], b[c], tmp, w, h, MX_REF_WINDOW);
  }
  const int pairs[6][2] = { { 0, 0 }, { 1, 1 }, { 2, 2 }, { 0, 1 }, { 0, 2 }, { 1, 2 } };
  for(int p = 0; p < 6; p++)
  {
    const float *x = b[pairs[p][0]], *y = b[pairs[p][1]];
    DT_OMP_FOR()
    for(size_t k = 0; k < n; k++) tmp2[k] = x[k] * y[k];
    _mx_blur(second[p], tmp2, tmp, w, h, MX_REF_WINDOW);
  }

  DT_OMP_FOR()
  for(size_t k = 0; k < n; k++)
  {
    const int x = k % w, y = k / w;
    const float lum = mc[k] - c1[k] * pat->pg[y % 6][x % 6] - c2[k] * pat->pd[y % 6][x % 6];
    float first[3];
    _mx_rgb(lum, c1[k], c2[k], g, first);
    const float mv[3] = { mean[0][k], mean[1][k], mean[2][k] };
    const float sv[6] = { second[0][k], second[1][k], second[2][k], second[3][k], second[4][k], second[5][k] };
    _mx_refine_pixel(mv, sv, first, mc[k], _mx_color(xtrans, x, y), c1[k], c2[k], &n1[k], &n2[k]);
  }

  // kept where the luminance comes out smoother than before
  float *before = b[0], *after = b[1], *lum = b[2];
  _mx_luminance(lum, mc, c1, c2, pat, w, h);
  _mx_roughness(before, lum, tmp, tmp2, w, h);
  _mx_luminance(lum, mc, n1, n2, pat, w, h);
  _mx_roughness(after, lum, tmp, tmp2, w, h);
  DT_OMP_FOR()
  for(size_t k = 0; k < n; k++)
  {
    const float keep = _mx_keep(before[k], after[k]);
    c1[k] += keep * (n1[k] - c1[k]);
    c2[k] += keep * (n2[k] - c2[k]);
  }
}

/* ---- what is slow in the picture, held ---- */

/* The share of each colour's photosites under the Gaussian of MX_SLOW px, which is separable
   over the tile: at (x, y) colour c has the sum over r of across[(c * 6 + r) * w + x]
   * down[r * h + y]. across holds 18 * w values, down 6 * h. */
static void _mx_counts(float *across, float *down, const uint8_t (*const xtrans)[6], const int w, const int h)
{
  float kern[2 * 3 * (int)MX_SLOW + 3];
  int r;
  _mx_gaussian(kern, &r, MX_SLOW);
  memset(across, 0, sizeof(float) * 18 * w);
  memset(down, 0, sizeof(float) * 6 * h);
  for(int row = 0; row < 6; row++)
    for(int x = 0; x < w; x++)
      for(int t = -r; t <= r; t++)
        across[(_mx_color(xtrans, _mx_reflect(x + t, w), row) * 6 + row) * w + x] += kern[t + r];
  for(int y = 0; y < h; y++)
    for(int t = -r; t <= r; t++) down[(_mx_reflect(y + t, h) % 6) * h + y] += kern[t + r];
}

/* each colour's photosites of the mosaic under the curve averaged under a Gaussian of
   MX_SLOW px: red, green and blue at every pixel. tmp and tmp2 are scratch planes. */
static gboolean _mx_colour_means(float *mean[3], const float *mc, const uint8_t (*const xtrans)[6],
                                 const int w, const int h, float *tmp, float *tmp2)
{
  const size_t n = (size_t)w * h;
  float *across = dt_alloc_align_float((size_t)18 * w), *down = dt_alloc_align_float((size_t)6 * h);
  const gboolean ok = across && down;
  if(ok) _mx_counts(across, down, xtrans, w, h);
  for(int c = 0; c < 3 && ok; c++)
  {
    DT_OMP_FOR()
    for(size_t k = 0; k < n; k++) tmp2[k] = _mx_color(xtrans, k % w, k / w) == c ? mc[k] : 0.0f;
    _mx_blur(mean[c], tmp2, tmp, w, h, MX_SLOW);
    DT_OMP_FOR()
    for(size_t k = 0; k < n; k++)
    {
      const size_t x = k % w, y = k / w;
      float count = 0.0f;
      for(int r = 0; r < 6; r++) count += across[(c * 6 + r) * w + x] * down[r * h + y];
      mean[c][k] /= count;
    }
  }
  dt_free_align(across);
  dt_free_align(down);
  return ok;
}

/* What a value gains in light where the variance it scatters with in light is the light
   itself: half the second derivative of the way back from the curve, times the square of the
   curve's slope, times the light. */
static inline float _mx_gain(const float light)
{
  const float step = 0.02f, y = _mx_srgb(light);
  const dt_aligned_pixel_t around = { y - step, y + step, 0.0f, 0.0f };
  dt_aligned_pixel_t back;
  dt_sRGB_to_linear_sRGB(around, back);
  const float bend = (0.5f * (back[0] + back[1]) - light) / (step * step);
  const float slope = 2.0f * step / (back[1] - back[0]);
  return bend * slope * slope * fmaxf(light, 0.0f);
}

static int _mx_double_cmp(const void *a, const void *b)
{
  const double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}

/* Per block of MX_HOLD_BLOCK px and colour, as _mx_lift takes them: the sum, count, sum of
   squares and largest of the colour's photosites in light, the gain of the colour where it
   stands between its photosites, and the colour's sum over all pixels. */
typedef float mx_block_stats_t[3][6];

/* The variance in light a colour lacks between its photosites, which brings its mean to
   theirs: per block the colour less its photosites' mean is that times the mean gain. The
   number is the gain-weighted median of what the blocks say, held between nothing and what
   the photosites scatter with in the flattest blocks. Blocks are bw x bh, the last row and
   column partial when the frame is not a multiple of the block; those count for the brightest
   photosite alone. */
static float _mx_lift(const mx_block_stats_t *st, const int bw, const int bh, const int fw, const int fh,
                      const int c)
{
  const int nb = bw * bh;
  const double area = (double)MX_HOLD_BLOCK * MX_HOLD_BLOCK;
  double top = 0.0;
  for(int b = 0; b < nb; b++) top = fmax(top, st[b][c][3]);
  double *scatter = dt_alloc_align_double(nb), *say = dt_alloc_align_double(2 * nb);
  if(!scatter || !say)
  {
    dt_free_align(scatter);
    dt_free_align(say);
    return 0.0f;
  }
  int ns = 0, ny = 0;
  for(int by = 0; by < fh; by++)
    for(int bx = 0; bx < fw; bx++)
    {
      const float *v = st[by * bw + bx][c];
      const double mean = v[0] / v[1], gains = v[4] / area;
      if(!(gains > 0.0)) continue;
      if(mean > 0.0 && v[3] < MX_BURNT * top) scatter[ns++] = fmax(v[2] / v[1] - mean * mean, 0.0) / mean;
      say[2 * ny] = (mean - v[5] / area) / gains;
      say[2 * ny++ + 1] = gains;
    }
  float lift = 0.0f;
  if(ny)
  {
    qsort(scatter, ns, sizeof(double), _mx_double_cmp);
    const double has = ns ? scatter[(int)(ns * MX_FLATTEST)] : 0.0;
    qsort(say, ny, 2 * sizeof(double), _mx_double_cmp);
    double half = 0.0, run = 0.0;
    for(int b = 0; b < ny; b++) half += 0.5 * say[2 * b + 1];
    int b = 0;
    while(b < ny - 1 && (run += say[2 * b + 1]) < half) b++;
    lift = CLAMP(say[2 * b], 0.0, has);
  }
  dt_free_align(scatter);
  dt_free_align(say);
  return lift;
}

// red, green and blue of the separation under the curve, back to light
static inline void _mx_light(const float *mc, const float *c1, const float *c2, const mx_pattern_t *pat,
                             const int w, const int x, const int y, dt_aligned_pixel_t lin)
{
  const size_t k = (size_t)y * w + x;
  const float lum = mc[k] - c1[k] * pat->pg[y % 6][x % 6] - c2[k] * pat->pd[y % 6][x % 6];
  dt_aligned_pixel_t rgb = { 0.0f, 0.0f, 0.0f, 0.0f };
  _mx_rgb(lum, c1[k], c2[k], pat->g, rgb);
  dt_sRGB_to_linear_sRGB(rgb, lin);
}

// what each colour lacks between its photosites, see _mx_lift; in is the mosaic in light
static void _mx_lifts(float lift[3], const float *in, const float *mc, const float *c1, const float *c2,
                      const mx_pattern_t *pat, const uint8_t (*const xtrans)[6], const int w, const int h)
{
  const int bw = (w + MX_HOLD_BLOCK - 1) / MX_HOLD_BLOCK, bh = (h + MX_HOLD_BLOCK - 1) / MX_HOLD_BLOCK;
  mx_block_stats_t *st = dt_alloc_align_type(mx_block_stats_t, (size_t)bw * bh);
  lift[0] = lift[1] = lift[2] = 0.0f;
  if(!st) return;
  DT_OMP_FOR(collapse(2))
  for(int by = 0; by < bh; by++)
    for(int bx = 0; bx < bw; bx++)
    {
      double v[3][6] = { { 0.0 } };
      for(int y = by * MX_HOLD_BLOCK; y < MIN(h, (by + 1) * MX_HOLD_BLOCK); y++)
        for(int x = bx * MX_HOLD_BLOCK; x < MIN(w, (bx + 1) * MX_HOLD_BLOCK); x++)
        {
          dt_aligned_pixel_t lin;
          _mx_light(mc, c1, c2, pat, w, x, y, lin);
          const int own = _mx_color(xtrans, x, y);
          const double site = in[(size_t)y * w + x];
          for(int c = 0; c < 3; c++)
          {
            if(c == own)
            {
              v[c][0] += site;
              v[c][1] += 1.0;
              v[c][2] += site * site;
              v[c][3] = fmax(v[c][3], site);
            }
            else
              v[c][4] += _mx_gain(lin[c]);
            v[c][5] += lin[c];
          }
        }
      for(int c = 0; c < 3; c++)
        for(int i = 0; i < 6; i++) st[by * bw + bx][c][i] = v[c][i];
    }
  for(int c = 0; c < 3; c++) lift[c] = _mx_lift(st, bw, bh, w / MX_HOLD_BLOCK, h / MX_HOLD_BLOCK, c);
  dt_free_align(st);
}

// rgb of the separation in light, each colour lifted by lift times its gain between its photosites
static void _mx_output(float *const out, const float *mc, const float *c1, const float *c2,
                       const mx_pattern_t *pat, const uint8_t (*const xtrans)[6], const float lift[3],
                       const int w, const int h)
{
  DT_OMP_FOR()
  for(int y = 0; y < h; y++)
    for(int x = 0; x < w; x++)
    {
      const size_t k = (size_t)y * w + x;
      dt_aligned_pixel_t lin;
      _mx_light(mc, c1, c2, pat, w, x, y, lin);
      const int own = _mx_color(xtrans, x, y);
      for(int c = 0; c < 3; c++)
      {
        const float v = c == own ? lin[c] : lin[c] + lift[c] * _mx_gain(lin[c]);
        out[4 * k + c] = fmaxf(0.0f, v);
      }
      out[4 * k + 3] = 0.0f;
    }
}

// the prior of the whole input, searched once and used on every row tile
static gboolean mimizan_xtrans_prior(mx_prior_t *found,
                                     const float *const in,
                                     const int width,
                                     const int height,
                                     const uint8_t (*const xtrans)[6],
                                     const double balance[2])
{
  mx_geom_t geo;
  if(!_mx_geometry(&geo, xtrans, width, height)) return FALSE;
  const size_t npix = (size_t)width * height;
  float *mc = dt_alloc_align_float(npix);
  if(!mc) return FALSE;
  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++) mc[k] = _mx_srgb(in[k]);
  *found = _mx_fit_prior(mc, &geo, xtrans, balance);
  dt_free_align(mc);
  dt_print(DT_DEBUG_PIPE, "[demosaic] Mimizan prior alpha=%.3f alpha_c=%.3f chroma=%.3g,%.3g noise=%.3g lens=%.3f"
           " noise_rb=%.3f,%.3f", found->alpha, found->alpha_c, found->chroma[0], found->chroma[1], found->noise,
           found->lens, found->noise_rb[0], found->noise_rb[1]);
  return TRUE;
}

static gboolean mimizan_xtrans_demosaic(float *const out,
                                        const float *const in,
                                        const int width,
                                        const int height,
                                        const uint8_t (*const xtrans)[6],
                                        const mx_prior_t *const found)
{
  mx_geom_t geo;
  if(!_mx_geometry(&geo, xtrans, width, height)) return FALSE;
  const size_t npix = (size_t)width * height;
  const size_t wpix = (size_t)geo.tw * geo.th;

  float *planes[18] = { NULL };
  float *mc = dt_alloc_align_float(npix);
  // the spectrum of every window, which no prior changes
  mx_cplxf *specs = dt_alloc_align_type(mx_cplxf, wpix * geo.nwx * geo.nwy);
  mx_cplxf *z1 = dt_alloc_align_type(mx_cplxf, wpix);
  mx_cplxf *z2 = dt_alloc_align_type(mx_cplxf, wpix);
  float *energy = dt_alloc_align_float(wpix);
  float *score = dt_alloc_align_float(wpix);
  float *wtmp = dt_alloc_align_float(wpix);
  gboolean ok = mc && specs && z1 && z2 && energy && score && wtmp;
  for(int i = 0; i < 18 && ok; i++) ok = (planes[i] = dt_alloc_align_float(npix)) != NULL;
  if(!ok) goto finish;

  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++) mc[k] = _mx_srgb(in[k]);

  // what is separated is each photosite less the mean of its own colour's photosites around it
  float *mean[3] = { planes[4], planes[5], planes[6] }, *rest = planes[7];
  if(!_mx_colour_means(mean, mc, xtrans, width, height, planes[8], planes[9]))
  {
    ok = FALSE;
    goto finish;
  }
  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++) rest[k] = mc[k] - mean[_mx_color(xtrans, k % width, k / width)][k];

  mx_prior_t bank[MX_PRIORS];
  _mx_bank(found, bank);

  mx_pattern_t at_window, pat;
  _mx_pattern(&at_window, xtrans, -MX_MARGIN, -MX_MARGIN);
  _mx_pattern(&pat, xtrans, 0, 0);
  mx_fft_t fw, fh;
  _mx_fft_plan(&fw, geo.tw);
  _mx_fft_plan(&fh, geo.th);
  mx_ready_t ready;
  if(!_mx_ready_init(&ready, &geo, &at_window))
  {
    ok = FALSE;
    _mx_ready_free(&ready);
    _mx_fft_free(&fw);
    _mx_fft_free(&fh);
    goto finish;
  }

  // running sums of the weights exp(-sharp/2 * (score - best)) against the best score so far
  float *a1 = planes[0], *a2 = planes[1], *total = planes[2], *best = planes[3];
  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++)
  {
    a1[k] = a2[k] = total[k] = 0.0f;
    best[k] = INFINITY;
  }

  for(int wy = 0; wy < geo.nwy; wy++)
    for(int wx = 0; wx < geo.nwx; wx++)
      _mx_spectrum(rest, &geo, &fw, &fh, wx * geo.sx - MX_MARGIN, wy * geo.sy - MX_MARGIN,
                   specs + wpix * (wy * geo.nwx + wx));

  for(int q = 0; q < MX_PRIORS; q++)
  {
    _mx_ready_set(&ready, &geo, &at_window, &bank[q]);
    const float logdet = ready.logdet;
    for(int wy = 0; wy < geo.nwy; wy++)
      for(int wx = 0; wx < geo.nwx; wx++)
      {
        const int x0 = wx * geo.sx, y0 = wy * geo.sy;
        const int ox = x0 - MX_MARGIN, oy = y0 - MX_MARGIN;
        _mx_window_lmmse(&ready, &geo, &fw, &fh, specs + wpix * (wy * geo.nwx + wx), z1, z2);
        // m * G^-1 m per pixel, then its local mean
        DT_OMP_FOR()
        for(int y = 0; y < geo.th; y++)
          for(int x = 0; x < geo.tw; x++)
            energy[(size_t)y * geo.tw + x]
                = creal(z2[(size_t)y * geo.tw + x]) * _mx_sample(rest, &geo, ox + x, oy + y);
        _mx_blur(score, energy, wtmp, geo.tw, geo.th, MX_SEL_SIGMA);
        const int nx = MIN(geo.sx, width - x0), ny = MIN(geo.sy, height - y0);
        DT_OMP_FOR()
        for(int y = 0; y < ny; y++)
          for(int x = 0; x < nx; x++)
          {
            const size_t i = (size_t)(y0 + y) * width + x0 + x;
            const size_t j = (size_t)(y + MX_MARGIN) * geo.tw + x + MX_MARGIN;
            const float s = logf(fmaxf(score[j], FLT_MIN)) + logdet;
            if(s < best[i])
            {
              const float down = isfinite(best[i]) ? expf(-0.5f * MX_SEL_SHARP * (best[i] - s)) : 0.0f;
              a1[i] *= down;
              a2[i] *= down;
              total[i] *= down;
              best[i] = s;
            }
            const float behind = 0.5f * MX_SEL_SHARP * (s - best[i]);
            if(behind > 42.0f) continue;
            const float wt = expf(-behind);
            a1[i] += wt * creal(z1[j]);
            a2[i] += wt * cimag(z1[j]);
            total[i] += wt;
          }
      }
  }
  _mx_ready_free(&ready);
  _mx_fft_free(&fw);
  _mx_fft_free(&fh);

  // the means back as colour
  float *c1 = planes[0], *c2 = planes[1];
  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++)
  {
    c1[k] = a1[k] / total[k] + mean[1][k] - 0.5f * (mean[0][k] + mean[2][k]);
    c2[k] = a2[k] / total[k] + 0.5f * (mean[0][k] - mean[2][k]);
  }
  _mx_refine(mc, c1, c2, &pat, xtrans, width, height, planes + 2);
  // where the balance is in the noise, a colour between its photosites lacks what makes its
  // mean in light its photosites'
  float lift[3] = { 0.0f, 0.0f, 0.0f };
  if(_mx_coupled(found)) _mx_lifts(lift, in, mc, c1, c2, &pat, xtrans, width, height);
  _mx_output(out, mc, c1, c2, &pat, xtrans, lift, width, height);

finish:
  for(int i = 0; i < 18; i++) dt_free_align(planes[i]);
  dt_free_align(mc);
  dt_free_align(specs);
  dt_free_align(z1);
  dt_free_align(z2);
  dt_free_align(energy);
  dt_free_align(score);
  dt_free_align(wtmp);
  if(!ok) dt_print(DT_DEBUG_ALWAYS, "[demosaic] can't allocate Mimizan buffers");
  return ok;
}

typedef enum mx_cl_kernel_t
{
  MX_K_CURVE,
  MX_K_GATHER,
  MX_K_FFT,
  MX_K_POWERS,
  MX_K_FACTOR,
  MX_K_FACTOR_PAIR,
  MX_K_LOGDET,
  MX_K_SOLVE,
  MX_K_SOLVE_PAIR,
  MX_K_SCORE_H,
  MX_K_BLUR_H,
  MX_K_BLUR_V,
  MX_K_INIT,
  MX_K_ACCUMULATE,
  MX_K_CHROMA,
  MX_K_CHANNEL,
  MX_K_PRODUCT,
  MX_K_REFINE,
  MX_K_ROUGH,
  MX_K_BLEND,
  MX_K_OUTPUT,
  MX_K_MEANS_H,
  MX_K_MEANS_V,
  MX_K_STATS,
  MX_KERNELS
} mx_cl_kernel_t;

typedef struct dt_mimizan_cl_global_t
{
  int kernel[MX_KERNELS];
} dt_mimizan_cl_global_t;

static const char *const _mx_kernel_names[MX_KERNELS]
    = { "mimizan_curve",   "mimizan_gather",  "mimizan_fft",     "mimizan_powers",
        "mimizan_factor",  "mimizan_factor_pair", "mimizan_logdet", "mimizan_solve", "mimizan_solve_pair",
        "mimizan_score_h", "mimizan_blur_h",  "mimizan_blur_v",  "mimizan_init",    "mimizan_accumulate",
        "mimizan_chroma",  "mimizan_channel", "mimizan_product", "mimizan_refine",  "mimizan_rough",
        "mimizan_blend",   "mimizan_output",  "mimizan_means_h", "mimizan_means_v",
        "mimizan_stats" };

static dt_mimizan_cl_global_t *_mx_init_cl_global(const int program)
{
  dt_mimizan_cl_global_t *g = malloc(sizeof(dt_mimizan_cl_global_t));
  for(int k = 0; k < MX_KERNELS; k++) g->kernel[k] = dt_opencl_create_kernel(program, _mx_kernel_names[k]);
  return g;
}

static void _mx_free_cl_global(dt_mimizan_cl_global_t *g)
{
  if(!g) return;
  for(int k = 0; k < MX_KERNELS; k++) dt_opencl_free_kernel(g->kernel[k]);
  free(g);
}

#ifdef HAVE_OPENCL

#define MX_LOCAL 64          // work group of the log det
#define MX_FACTOR_LOCAL 64   // work group of the factor, of sets of one block
#define MX_BLOCK 9           // bins of a block coupled by carrier pairs, as in the factor kernel
#define MX_BLOCK_PACKED (MX_BLOCK * (MX_BLOCK + 1) / 2)
#define MX_PAIR_PACKED (2 * MX_BLOCK * (2 * MX_BLOCK + 1) / 2)
#define MX_NBLOCKS (36 / MX_BLOCK)
#define MX_TERMS 24          // terms of an entry of G, as in the factor kernel
#define MX_NEED 27           // powers the terms of a block take, as in the factor kernel
#define MX_FFT_LOCAL 256     // work group of a line of the transform
#define MX_BATCH 8           // windows per launch
#define MX_SCORE_LOCAL 256   // work group of the horizontal evidence pass

static cl_mem _mx_constant(const int devid, const size_t size, void *host)
{
  return dt_opencl_copy_host_to_device_constant(devid, size, host);
}

/* transforms of the lines of nb windows of per lines of f->n float2 each in buf; the first
   npair windows take i times the elements pair further on as their imaginary part. With
   stride the lines are read from in as columns of rows of stride elements, otherwise in place. */
static cl_int _mx_rows_cl(const int devid, const int *kern, cl_mem buf, const int offset, cl_mem in,
                          const int in_offset, const int stride, const int nb, const int per,
                          const mx_fft_t *f, cl_mem root, const float sign, const int pair, const int npair)
{
  const int n = f->n;
  const int lines = nb * per;
  const int wsize = n * per;
  int n3 = 0;
  int n4 = 0;
  for(int r = 0; r < f->nr; r++)
  {
    n3 += f->radix[r] == 3;
    n4 += f->radix[r] == 4;
  }
  const int n2 = f->nr - n3 - n4;
  size_t sizes[2] = { (size_t)lines * MX_FFT_LOCAL, 1 };
  size_t local[2] = { MX_FFT_LOCAL, 1 };
  return dt_opencl_enqueue_kernel_2d_local_args(devid, kern[MX_K_FFT], sizes, local,
    CLARG(buf), CLARG(offset), CLARG(in), CLARG(in_offset), CLARG(stride), CLARG(root), CLARG(n), CLARG(lines),
    CLARG(per), CLARG(wsize), CLARG(pair), CLARG(npair), CLARG(n3), CLARG(n4), CLARG(n2), CLARG(sign),
    CLLOCAL(sizeof(float) * 2 * n), CLLOCAL(sizeof(float) * 2 * n));
}

/* 2D transforms of nb windows of fb->n rows of fa->n float2 in src: its rows
   in place, then its columns into the rows of dst, whose windows of fa->n rows
   of fb->n are the transforms transposed. The inverse is not scaled. With
   paired, the windows are transforms of real images: window j of dst holds
   window j in its real part and window j + (nb + 1) / 2 in its imaginary part. */
static cl_int _mx_fft_cl(const int devid, const int *kern, cl_mem src, const int src_offset, cl_mem dst,
                         const int dst_offset, const int nb, const mx_fft_t *fa, cl_mem root_a,
                         const mx_fft_t *fb, cl_mem root_b, const float sign, const int paired)
{
  const int w = fa->n, h = fb->n;
  const int n = paired ? (nb + 1) / 2 : nb;
  const cl_int err = _mx_rows_cl(devid, kern, src, src_offset, src, src_offset, 0, n, h, fa, root_a, sign,
                                 n * w * h, paired ? nb - n : 0);
  if(err != CL_SUCCESS) return err;
  return _mx_rows_cl(devid, kern, dst, dst_offset, src, src_offset, w, n, w, fb, root_b, sign, 0, 0);
}

static cl_int _mx_blur_cl(const int devid, const int *kern, cl_mem in, cl_mem out, cl_mem tmp,
                          const int w, const int h, cl_mem gauss, const int r)
{
  cl_int err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_BLUR_H], w, h,
    CLARG(in), CLARG(tmp), CLARG(w), CLARG(h), CLARG(gauss), CLARG(r));
  if(err != CL_SUCCESS) return err;
  return dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_BLUR_V], w, h,
    CLARG(tmp), CLARG(out), CLARG(w), CLARG(h), CLARG(gauss), CLARG(r));
}

static cl_mem _mx_gauss_cl(const int devid, const double sigma, int *r)
{
  float k[2 * 3 * (int)MX_SLOW + 3];
  _mx_gaussian(k, r, sigma);
  return _mx_constant(devid, sizeof(float) * (2 * *r + 1), k);
}

static cl_mem _mx_roots_cl(const int devid, const mx_fft_t *f)
{
  float *r = dt_alloc_align_float((size_t)2 * f->n);
  if(!r) return NULL;
  for(int k = 0; k < f->n; k++)
  {
    r[2 * k] = creal(f->root[k]);
    r[2 * k + 1] = cimag(f->root[k]);
  }
  cl_mem dev = dt_opencl_alloc_device_buffer(devid, sizeof(float) * 2 * f->n);
  if(dev && dt_opencl_write_buffer_to_device(devid, r, dev, 0, sizeof(float) * 2 * f->n, TRUE) != CL_SUCCESS)
  {
    dt_opencl_release_mem_object(dev);
    dev = NULL;
  }
  dt_free_align(r);
  return dev;
}

/* The demultiplexer on the GPU, one row tile of width x height. in is the
   single channel input image, out the four channel output image. */
static cl_int process_mimizan_xtrans_cl(const int devid,
                                        const dt_mimizan_cl_global_t *gk,
                                        cl_mem dev_in,
                                        cl_mem dev_out,
                                        cl_mem dev_xtrans,
                                        const uint8_t (*const xtrans)[6],
                                        const int width,
                                        const int height,
                                        const mx_prior_t *const found)
{
  mx_geom_t geo;
  if(!_mx_geometry(&geo, xtrans, width, height)) return DT_OPENCL_PROCESS_CL;
  const int *kern = gk->kernel;
  const int n = width * height;
  const int tw = geo.tw, th = geo.th;
  const int qw = tw / 6;
  const int sets = qw * (th / 6 / 2 + 1);
  // noise that differs between the colours couples each carrier block with its partner
  const int coupled = _mx_coupled(found);
  const int bsize = coupled ? 2 * MX_BLOCK : MX_BLOCK;
  const int nbl = 36 / bsize, packed = bsize * (bsize + 1) / 2;
  const int nlogdets = nbl * sets;
  const float scale = 1.0f / ((float)tw * th);
  const float sharp = MX_SEL_SHARP;
  const int margin = MX_MARGIN;
  cl_int err = CL_MEM_OBJECT_ALLOCATION_FAILURE;

  mx_prior_t bank[MX_PRIORS];
  _mx_bank(found, bank);
  mx_pattern_t at_window, pat;
  _mx_pattern(&at_window, xtrans, -MX_MARGIN, -MX_MARGIN);
  _mx_pattern(&pat, xtrans, 0, 0);
  mx_ready_t tables;
  _mx_ready_tables(&tables, &at_window);

  // the blocks of G of the window's tile, and the terms of their entries as in _mx_set_matrix
  int members[MX_NBLOCKS * MX_BLOCK];
  int blockof[36], position[36];
  int nblocks = 0;
  for(int b = 0; b < 36; b++)
  {
    int size = 0;
    for(int i = 0; i < 36; i++)
      if(at_window.block[i] == b)
      {
        if(size == MX_BLOCK || nblocks == MX_NBLOCKS) return DT_OPENCL_PROCESS_CL;
        blockof[i] = nblocks;
        position[i] = size;
        members[nblocks * MX_BLOCK + size++] = i;
      }
    if(size && size != MX_BLOCK) return DT_OPENCL_PROCESS_CL;
    nblocks += size != 0;
  }
  if(nblocks != MX_NBLOCKS || tables.nfrom[1] == 0) return DT_OPENCL_PROCESS_CL;
  // the blocks in pairs, b and b ^ 1, whose second chrominance each takes from the other
  int partner[MX_NBLOCKS], order[MX_NBLOCKS], placed[MX_NBLOCKS] = { 0 }, nordered = 0;
  for(int b = 0; b < MX_NBLOCKS; b++) partner[b] = blockof[tables.from[1][members[b * MX_BLOCK]][0]];
  for(int b = 0; b < MX_NBLOCKS; b++)
  {
    if(placed[b]) continue;
    const int q = partner[b];
    if(q == b || placed[q] || partner[q] != b) return DT_OPENCL_PROCESS_CL;
    order[nordered++] = b;
    order[nordered++] = q;
    placed[b] = placed[q] = 1;
  }
  int unordered[MX_NBLOCKS * MX_BLOCK];
  memcpy(unordered, members, sizeof(members));
  for(int b = 0; b < MX_NBLOCKS; b++)
    for(int q = 0; q < MX_BLOCK; q++)
    {
      const int i = unordered[order[b] * MX_BLOCK + q];
      members[b * MX_BLOCK + q] = i;
      blockof[i] = b;
    }
  int nterms[MX_NBLOCKS * MX_BLOCK_PACKED] = { 0 };
  int src[MX_NBLOCKS * MX_BLOCK_PACKED * MX_TERMS] = { 0 };
  float coef[MX_NBLOCKS * MX_BLOCK_PACKED * MX_TERMS] = { 0.0f };
  int need[MX_NBLOCKS * MX_NEED] = { 0 };
  int nneed[MX_NBLOCKS] = { 0 };
  for(int kind = -1; kind < 2; kind++)
    for(int bin = 0; bin < 36; bin++)
    {
      // the luminance on the diagonal, then the carrier pairs
      const int nc = kind < 0 ? 1 : at_window.n[kind];
      for(int c = 0; c < nc; c++)
        for(int c2 = 0; c2 < nc; c2++)
        {
          const int i = kind < 0 ? bin : at_window.to[kind][bin][c], j = kind < 0 ? bin : at_window.to[kind][bin][c2];
          if(j > i) continue;
          const int blk = blockof[i];
          const int q = position[i], r = position[j];
          const int e = blk * MX_BLOCK_PACKED + q * (q + 1) / 2 + r;
          if(blockof[j] != blk || nterms[e] == MX_TERMS) return DT_OPENCL_PROCESS_CL;
          const int k = kind < 0 ? 72 + bin : kind * 36 + bin;
          int at = 0;
          while(at < nneed[blk] && need[blk * MX_NEED + at] != k) at++;
          if(at == nneed[blk])
          {
            if(at == MX_NEED) return DT_OPENCL_PROCESS_CL;
            need[blk * MX_NEED + nneed[blk]++] = k;
          }
          const int t = e * MX_TERMS + nterms[e]++;
          src[t] = at;
          coef[t] = kind < 0 ? 1.0 : at_window.pair[kind][c][c2];
        }
    }
  // per chrominance and bin of a block, the carriers that bring it from the bins of the
  // block, for the first, or of the block's partner, for the second
  float rec[2 * MX_NBLOCKS * MX_BLOCK * MX_BLOCK] = { 0.0f };
  for(int kind = 0; kind < 2; kind++)
    for(int bin = 0; bin < 36; bin++)
      for(int f = 0; f < tables.nfrom[kind]; f++)
      {
        const int k = tables.from[kind][bin][f];
        if(blockof[k] != (kind ? blockof[bin] ^ 1 : blockof[bin])) return DT_OPENCL_PROCESS_CL;
        const int e = ((kind * MX_NBLOCKS + blockof[bin]) * MX_BLOCK + position[bin]) * MX_BLOCK + position[k];
        rec[e] += tables.afrom[kind][bin][f];
      }
  // per block of G and entry by position, what the noise adds per unit of it, as in _mx_set_matrix
  double unit[36 * 36] = { 0.0 };
  for(int i = 0; i < 36; i++) unit[i * 36 + i] = 1.0;
  if(coupled)
  {
    const double s = 0.5 * (found->noise_rb[0] + found->noise_rb[1]) - 1.0;
    const double d = 0.5 * (found->noise_rb[0] - found->noise_rb[1]);
    for(int i = 0; i < 36; i++) unit[i * 36 + i] += at_window.red_blue * s;
    for(int kind = 0; kind < 2; kind++)
      for(int c = 0; c < at_window.n[kind]; c++)
        for(int j = 0; j < 36; j++)
          unit[at_window.to[kind][j][c] * 36 + j] += at_window.c[kind][c].a * (kind ? d : -s);
  }
  float ncoef[2 * MX_PAIR_PACKED] = { 0.0f };
  for(int b = 0; b < nbl; b++)
    for(int q = 0; q < bsize; q++)
      for(int r = 0; r <= q; r++)
      {
        ncoef[b * packed + q * (q + 1) / 2 + r] = unit[members[b * bsize + q] * 36 + members[b * bsize + r]];
      }
  // the turn of the bins, in the order of the blocks
  float turn[72];
  for(int q = 0; q < 36; q++)
  {
    turn[2 * q] = creal(at_window.phase[members[q]]);
    turn[2 * q + 1] = cimag(at_window.phase[members[q]]);
  }
  float pattab[72];
  for(int t = 0; t < 36; t++)
  {
    pattab[t] = pat.pg[t / 6][t % 6];
    pattab[36 + t] = pat.pd[t / 6][t % 6];
  }
  const float g = pat.g;

  mx_fft_t fw, fh;
  _mx_fft_plan(&fw, tw);
  _mx_fft_plan(&fh, th);

  int r6, r1, r2, rs;
  cl_mem dev_g6 = _mx_gauss_cl(devid, MX_SEL_SIGMA, &r6);
  cl_mem dev_g1 = _mx_gauss_cl(devid, MX_REF_PRE, &r1);
  cl_mem dev_g2 = _mx_gauss_cl(devid, MX_REF_WINDOW, &r2);
  cl_mem dev_members = _mx_constant(devid, sizeof(members), members);
  cl_mem dev_ncoef = _mx_constant(devid, sizeof(ncoef), ncoef);
  cl_mem dev_turn = _mx_constant(devid, sizeof(turn), turn);
  cl_mem dev_slow = _mx_gauss_cl(devid, MX_SLOW, &rs);
  cl_mem dev_across = NULL, dev_down = NULL;
  float *across = dt_alloc_align_float((size_t)18 * width), *down = dt_alloc_align_float((size_t)6 * height);
  if(across && down)
  {
    _mx_counts(across, down, xtrans, width, height);
    dev_across = _mx_constant(devid, sizeof(float) * 18 * width, across);
    dev_down = _mx_constant(devid, sizeof(float) * 6 * height, down);
  }
  dt_free_align(across);
  dt_free_align(down);
  cl_mem dev_need = _mx_constant(devid, sizeof(need), need);
  cl_mem dev_nneed = _mx_constant(devid, sizeof(nneed), nneed);
  cl_mem dev_nterms = _mx_constant(devid, sizeof(nterms), nterms);
  cl_mem dev_src = _mx_constant(devid, sizeof(src), src);
  cl_mem dev_coef = _mx_constant(devid, sizeof(coef), coef);
  cl_mem dev_rec = _mx_constant(devid, sizeof(rec), rec);
  cl_mem dev_pat = _mx_constant(devid, sizeof(pattab), pattab);
  cl_mem dev_root_w = _mx_roots_cl(devid, &fw);
  cl_mem dev_root_h = _mx_roots_cl(devid, &fh);
  cl_mem dev_factors = dt_opencl_alloc_device_buffer(devid, sizeof(float) * MX_PACKED * sets);
  cl_mem dev_powers = dt_opencl_alloc_device_buffer(devid, sizeof(float) * 72 * sets);
  cl_mem dev_lum = dt_opencl_alloc_device_buffer(devid, sizeof(float) * 36 * sets);
  cl_mem dev_logdets = dt_opencl_alloc_device_buffer(devid, sizeof(float) * nlogdets);
  cl_mem dev_logdet = dt_opencl_alloc_device_buffer(devid, sizeof(float));
  const int windows = geo.nwx * geo.nwy;
  cl_mem dev_specs = dt_opencl_alloc_device_buffer(devid, sizeof(float) * 2 * tw * th * windows);
  const int batch = MIN(MX_BATCH, windows);
  cl_mem dev_z1 = dt_opencl_alloc_device_buffer(devid, sizeof(float) * 2 * tw * th * batch);
  cl_mem dev_z2 = dt_opencl_alloc_device_buffer(devid, sizeof(float) * 2 * tw * th * batch);
  cl_mem dev_z1n = dt_opencl_alloc_device_buffer(devid, sizeof(float) * 2 * tw * th * batch);
  cl_mem dev_z2n = dt_opencl_alloc_device_buffer(devid, sizeof(float) * 2 * tw * th * batch);
  cl_mem dev_score_h = dt_opencl_alloc_device_buffer(devid, sizeof(float) * tw * th * batch);
  cl_mem dev_mc = dt_opencl_alloc_device_buffer(devid, sizeof(float) * n);
  cl_mem dev_c1 = dt_opencl_alloc_device_buffer(devid, sizeof(float) * n);
  cl_mem dev_c2 = dt_opencl_alloc_device_buffer(devid, sizeof(float) * n);
  cl_mem dev_acc = dt_opencl_alloc_device_buffer(devid, sizeof(float) * 4 * n);
  cl_mem dev_mean[3], dev_rest = dt_opencl_alloc_device_buffer(devid, sizeof(float) * n);
  for(int c = 0; c < 3; c++) dev_mean[c] = dt_opencl_alloc_device_buffer(devid, sizeof(float) * n);
  cl_mem dev_planes[16] = { NULL };
  cl_mem dev_stats = NULL;
  mx_block_stats_t *stats_host = NULL;

  if(!dev_ncoef || !dev_turn || !dev_slow || !dev_across || !dev_down || !dev_rest || !dev_mean[0] || !dev_mean[1] || !dev_mean[2])
    goto finish;
  if(!dev_g6 || !dev_g1 || !dev_g2 || !dev_members || !dev_need || !dev_nneed || !dev_nterms || !dev_src || !dev_coef || !dev_rec || !dev_pat
     || !dev_root_w || !dev_root_h || !dev_factors || !dev_powers || !dev_lum || !dev_logdets || !dev_logdet || !dev_specs
     || !dev_z1 || !dev_z2 || !dev_z1n || !dev_z2n || !dev_score_h || !dev_mc || !dev_c1 || !dev_c2 || !dev_acc)
    goto finish;

  err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_CURVE], width, height,
    CLARG(dev_in), CLARG(dev_mc), CLARG(width), CLARG(height));
  if(err != CL_SUCCESS) goto finish;
  // what is separated is each photosite less the mean of its own colour's photosites around
  // it; the running sums hold the three colours' horizontal pass first
  err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_MEANS_H], width, height,
    CLARG(dev_mc), CLARG(dev_acc), CLARG(width), CLARG(height), CLARG(dev_xtrans), CLARG(dev_slow), CLARG(rs));
  if(err == CL_SUCCESS)
    err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_MEANS_V], width, height,
      CLARG(dev_acc), CLARG(dev_mc), CLARG(dev_mean[0]), CLARG(dev_mean[1]), CLARG(dev_mean[2]), CLARG(dev_rest),
      CLARG(width), CLARG(height), CLARG(dev_xtrans), CLARG(dev_slow), CLARG(rs), CLARG(dev_across),
      CLARG(dev_down));
  if(err == CL_SUCCESS)
    err = dt_opencl_enqueue_kernel_1d_args(devid, kern[MX_K_INIT], n, CLARG(dev_acc), CLARG(n));
  if(err != CL_SUCCESS) goto finish;

  // the spectrum of every window, which no prior changes, transposed
  for(int w = 0; w < windows; w++)
  {
    const int ox = (w % geo.nwx) * geo.sx - MX_MARGIN, oy = (w / geo.nwx) * geo.sy - MX_MARGIN;
    const int offset = w * tw * th;
    const int zero = 0;
    err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_GATHER], tw, th,
      CLARG(dev_rest), CLARG(dev_z1), CLARG(zero), CLARG(width), CLARG(geo.fx), CLARG(geo.fy),
      CLARG(geo.fw), CLARG(geo.fh), CLARG(ox), CLARG(oy), CLARG(tw), CLARG(th));
    if(err == CL_SUCCESS)
      err = _mx_fft_cl(devid, kern, dev_z1, zero, dev_specs, offset, 1, &fw, dev_root_w, &fh, dev_root_h, -1.0f, FALSE);
    if(err != CL_SUCCESS) goto finish;
  }

  // the first step: every prior on every window, weighed per pixel by the local evidence
  for(int q = 0; q < MX_PRIORS; q++)
  {
    const mx_prior_t *p = &bank[q];
    const float alpha = p->alpha, alpha_c = p->alpha_c, f0 = p->f0;
    const float chroma0 = p->chroma[0], chroma1 = p->chroma[1], noise = p->noise, lens = p->lens;
    const float theta = p->theta, kexp = p->k;
    const int oriented = p->oriented;
    double own[3];
    _mx_own_noise(p, &at_window, own);
    const float own0 = own[0], own1 = own[1], own2 = own[2];
    err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_POWERS], sets, 36,
      CLARG(dev_powers), CLARG(dev_lum), CLARG(tw), CLARG(th), CLARG(alpha), CLARG(alpha_c), CLARG(f0),
      CLARG(chroma0), CLARG(chroma1), CLARG(lens), CLARG(oriented), CLARG(theta), CLARG(kexp));
    if(err != CL_SUCCESS) goto finish;
    size_t sizes[2] = { (size_t)ROUNDUP(sets, MX_FACTOR_LOCAL), (size_t)nbl };
    size_t flocal[2] = { MX_FACTOR_LOCAL, 1 };
    size_t local[2] = { MX_LOCAL, 1 };
    err = dt_opencl_enqueue_kernel_2d_local_args(devid, kern[coupled ? MX_K_FACTOR_PAIR : MX_K_FACTOR], sizes, flocal,
      CLARG(dev_factors), CLARG(dev_logdets), CLARG(dev_powers), CLARG(dev_lum), CLARG(dev_need),
      CLARG(dev_nneed), CLARG(dev_nterms), CLARG(dev_src), CLARG(dev_coef), CLARG(dev_ncoef), CLARG(tw), CLARG(th),
      CLARG(noise), CLLOCAL(sizeof(float) * 2 * MX_NEED * MX_FACTOR_LOCAL));
    if(err != CL_SUCCESS) goto finish;
    err = dt_opencl_enqueue_kernel_2d_local_args(devid, kern[MX_K_LOGDET], local, local,
      CLARG(dev_logdets), CLARG(dev_logdet), CLARG(nlogdets), CLARG(scale), CLLOCAL(sizeof(float) * MX_LOCAL));
    if(err != CL_SUCCESS) goto finish;

    for(int w0 = 0; w0 < windows; w0 += batch)
    {
      const int nb = MIN(batch, windows - w0);
      // z2n holds the windows in pairs, see _mx_fft_cl
      const int npairs = (nb + 1) / 2;
      const int offset = w0 * tw * th;
      const int zero = 0;
      size_t solve[2] = { (size_t)sets, (size_t)nb };
      err = dt_opencl_enqueue_kernel_2d_args(devid, kern[coupled ? MX_K_SOLVE_PAIR : MX_K_SOLVE], solve[0], solve[1],
        CLARG(dev_specs), CLARG(offset), CLARG(dev_z1), CLARG(dev_z2), CLARG(dev_factors), CLARG(dev_powers),
        CLARG(dev_rec), CLARG(dev_members), CLARG(dev_turn), CLARG(tw), CLARG(th), CLARG(nb), CLARG(own0), CLARG(own1),
        CLARG(own2));
      if(err == CL_SUCCESS)
        err = _mx_fft_cl(devid, kern, dev_z1, zero, dev_z1n, zero, nb, &fh, dev_root_h, &fw, dev_root_w, 1.0f, FALSE);
      if(err == CL_SUCCESS)
        err = _mx_fft_cl(devid, kern, dev_z2, zero, dev_z2n, zero, nb, &fh, dev_root_h, &fw, dev_root_w, 1.0f, TRUE);
      if(err == CL_SUCCESS)
      {
        size_t rows[2] = { (size_t)ROUNDUP(geo.sx, MX_SCORE_LOCAL), (size_t)(geo.sy + 2 * r6) * nb };
        size_t row_local[2] = { MX_SCORE_LOCAL, 1 };
        err = dt_opencl_enqueue_kernel_2d_local_args(devid, kern[MX_K_SCORE_H], rows, row_local,
          CLARG(dev_z2n), CLARG(dev_rest), CLARG(dev_score_h), CLARG(width), CLARG(height), CLARG(geo.fx),
          CLARG(geo.fy), CLARG(geo.fw), CLARG(geo.fh), CLARG(tw), CLARG(th), CLARG(w0), CLARG(nb),
          CLARG(geo.nwx), CLARG(geo.sx), CLARG(geo.sy), CLARG(margin), CLARG(dev_g6), CLARG(r6), CLARG(scale),
          CLARG(npairs), CLLOCAL(sizeof(float) * (MX_SCORE_LOCAL + 2 * r6)));
      }
      if(err == CL_SUCCESS)
        err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_ACCUMULATE], geo.sx, geo.sy * nb,
          CLARG(dev_score_h), CLARG(dev_z1n), CLARG(dev_acc), CLARG(width), CLARG(height), CLARG(tw), CLARG(th),
          CLARG(w0), CLARG(nb), CLARG(geo.nwx), CLARG(geo.sx), CLARG(geo.sy), CLARG(margin), CLARG(dev_g6),
          CLARG(r6), CLARG(dev_logdet), CLARG(scale), CLARG(sharp));
      if(err != CL_SUCCESS) goto finish;
    }
  }
  err = dt_opencl_enqueue_kernel_1d_args(devid, kern[MX_K_CHROMA], n,
    CLARG(dev_acc), CLARG(dev_mean[0]), CLARG(dev_mean[1]), CLARG(dev_mean[2]), CLARG(dev_c1), CLARG(dev_c2),
    CLARG(n));
  if(err != CL_SUCCESS) goto finish;
  dt_opencl_release_mem_object(dev_specs);
  dt_opencl_release_mem_object(dev_acc);
  dt_opencl_release_mem_object(dev_rest);
  dev_specs = dev_acc = dev_rest = NULL;
  for(int c = 0; c < 3; c++)
  {
    dt_opencl_release_mem_object(dev_mean[c]);
    dev_mean[c] = NULL;
  }

  // the second step: colour that follows one line
  err = CL_MEM_OBJECT_ALLOCATION_FAILURE;
  for(int i = 0; i < 16; i++)
    if(!(dev_planes[i] = dt_opencl_alloc_device_buffer(devid, sizeof(float) * n))) goto finish;
  cl_mem *b = dev_planes, *stats = dev_planes + 3;
  cl_mem n1 = dev_planes[12], n2 = dev_planes[13];
  cl_mem tmp = dev_planes[14], tmp2 = dev_planes[15];
  for(int c = 0; c < 3; c++)
  {
    err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_CHANNEL], width, height,
      CLARG(dev_mc), CLARG(dev_c1), CLARG(dev_c2), CLARG(tmp2), CLARG(width), CLARG(height),
      CLARG(dev_pat), CLARG(g), CLARG(c));
    if(err == CL_SUCCESS) err = _mx_blur_cl(devid, kern, tmp2, b[c], tmp, width, height, dev_g1, r1);
    if(err == CL_SUCCESS) err = _mx_blur_cl(devid, kern, b[c], stats[c], tmp, width, height, dev_g2, r2);
    if(err != CL_SUCCESS) goto finish;
  }
  const int pairs[6][2] = { { 0, 0 }, { 1, 1 }, { 2, 2 }, { 0, 1 }, { 0, 2 }, { 1, 2 } };
  for(int k = 0; k < 6; k++)
  {
    err = dt_opencl_enqueue_kernel_1d_args(devid, kern[MX_K_PRODUCT], n,
      CLARG(b[pairs[k][0]]), CLARG(b[pairs[k][1]]), CLARG(tmp2), CLARG(n));
    if(err == CL_SUCCESS) err = _mx_blur_cl(devid, kern, tmp2, stats[3 + k], tmp, width, height, dev_g2, r2);
    if(err != CL_SUCCESS) goto finish;
  }
  const float hold = MX_REF_HOLD, floor = MX_REF_FLOOR, power = MX_REF_POWER, check = MX_REF_CHECK;
  err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_REFINE], width, height,
    CLARG(dev_mc), CLARG(dev_c1), CLARG(dev_c2), CLARG(stats[0]), CLARG(stats[1]), CLARG(stats[2]),
    CLARG(stats[3]), CLARG(stats[4]), CLARG(stats[5]), CLARG(stats[6]), CLARG(stats[7]), CLARG(stats[8]),
    CLARG(n1), CLARG(n2), CLARG(width), CLARG(height), CLARG(dev_pat), CLARG(g), CLARG(dev_xtrans),
    CLARG(hold), CLARG(floor), CLARG(power));
  if(err != CL_SUCCESS) goto finish;

  // kept where the luminance comes out smoother than before
  cl_mem before = b[0], after = b[1];
  err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_ROUGH], width, height,
    CLARG(dev_mc), CLARG(dev_c1), CLARG(dev_c2), CLARG(tmp2), CLARG(width), CLARG(height), CLARG(dev_pat));
  if(err == CL_SUCCESS) err = _mx_blur_cl(devid, kern, tmp2, before, tmp, width, height, dev_g1, r1);
  if(err == CL_SUCCESS)
    err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_ROUGH], width, height,
      CLARG(dev_mc), CLARG(n1), CLARG(n2), CLARG(tmp2), CLARG(width), CLARG(height), CLARG(dev_pat));
  if(err == CL_SUCCESS) err = _mx_blur_cl(devid, kern, tmp2, after, tmp, width, height, dev_g1, r1);
  if(err == CL_SUCCESS)
    err = dt_opencl_enqueue_kernel_1d_args(devid, kern[MX_K_BLEND], n,
      CLARG(before), CLARG(after), CLARG(n1), CLARG(n2), CLARG(dev_c1), CLARG(dev_c2), CLARG(n), CLARG(check));
  if(err != CL_SUCCESS) goto finish;

  // where the balance is in the noise, a colour between its photosites lacks what makes its
  // mean in light its photosites', see _mx_lifts
  float lift[3] = { 0.0f, 0.0f, 0.0f };
  if(coupled)
  {
    const int side = MX_HOLD_BLOCK;
    const int bw = (width + side - 1) / side, bh = (height + side - 1) / side;
    err = CL_MEM_OBJECT_ALLOCATION_FAILURE;
    dev_stats = dt_opencl_alloc_device_buffer(devid, sizeof(mx_block_stats_t) * bw * bh);
    stats_host = dt_alloc_align_type(mx_block_stats_t, (size_t)bw * bh);
    if(!dev_stats || !stats_host) goto finish;
    err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_STATS], bw, bh,
      CLARG(dev_in), CLARG(dev_mc), CLARG(dev_c1), CLARG(dev_c2), CLARG(dev_stats), CLARG(width), CLARG(height),
      CLARG(dev_pat), CLARG(g), CLARG(dev_xtrans), CLARG(side), CLARG(bw), CLARG(bh));
    if(err == CL_SUCCESS)
      err = dt_opencl_read_buffer_from_device(devid, stats_host, dev_stats, 0, sizeof(mx_block_stats_t) * bw * bh, TRUE);
    if(err != CL_SUCCESS) goto finish;
    for(int c = 0; c < 3; c++) lift[c] = _mx_lift(stats_host, bw, bh, width / side, height / side, c);
  }
  err = dt_opencl_enqueue_kernel_2d_args(devid, kern[MX_K_OUTPUT], width, height,
    CLARG(dev_mc), CLARG(dev_c1), CLARG(dev_c2), CLARG(dev_out), CLARG(width), CLARG(height),
    CLARG(dev_pat), CLARG(g), CLARG(dev_xtrans), CLARG(lift[0]), CLARG(lift[1]), CLARG(lift[2]));

finish:
  for(int i = 0; i < 16; i++) dt_opencl_release_mem_object(dev_planes[i]);
  for(int c = 0; c < 3; c++) dt_opencl_release_mem_object(dev_mean[c]);
  dt_opencl_release_mem_object(dev_rest);
  dt_opencl_release_mem_object(dev_ncoef);
  dt_opencl_release_mem_object(dev_turn);
  dt_opencl_release_mem_object(dev_slow);
  dt_opencl_release_mem_object(dev_across);
  dt_opencl_release_mem_object(dev_down);
  dt_opencl_release_mem_object(dev_stats);
  dt_free_align(stats_host);
  dt_opencl_release_mem_object(dev_g6);
  dt_opencl_release_mem_object(dev_g1);
  dt_opencl_release_mem_object(dev_g2);
  dt_opencl_release_mem_object(dev_members);
  dt_opencl_release_mem_object(dev_need);
  dt_opencl_release_mem_object(dev_nneed);
  dt_opencl_release_mem_object(dev_nterms);
  dt_opencl_release_mem_object(dev_src);
  dt_opencl_release_mem_object(dev_coef);
  dt_opencl_release_mem_object(dev_rec);
  dt_opencl_release_mem_object(dev_pat);
  dt_opencl_release_mem_object(dev_root_w);
  dt_opencl_release_mem_object(dev_root_h);
  dt_opencl_release_mem_object(dev_factors);
  dt_opencl_release_mem_object(dev_powers);
  dt_opencl_release_mem_object(dev_lum);
  dt_opencl_release_mem_object(dev_logdets);
  dt_opencl_release_mem_object(dev_logdet);
  dt_opencl_release_mem_object(dev_specs);
  dt_opencl_release_mem_object(dev_z1);
  dt_opencl_release_mem_object(dev_z2);
  dt_opencl_release_mem_object(dev_z1n);
  dt_opencl_release_mem_object(dev_z2n);
  dt_opencl_release_mem_object(dev_score_h);
  dt_opencl_release_mem_object(dev_mc);
  dt_opencl_release_mem_object(dev_c1);
  dt_opencl_release_mem_object(dev_c2);
  dt_opencl_release_mem_object(dev_acc);
  _mx_fft_free(&fw);
  _mx_fft_free(&fh);
  return err;
}

#endif
