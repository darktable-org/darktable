/*
    This file is part of darktable,
    Copyright (C) 2012-2026 darktable developers.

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
#define NORM_MIN 1.52587890625e-05f // norm can't be < to 2^(-16)


constant sampler_t sampleri =  CLK_NORMALIZED_COORDS_FALSE | CLK_ADDRESS_CLAMP_TO_EDGE | CLK_FILTER_NEAREST;

constant sampler_t samplerf =  CLK_NORMALIZED_COORDS_FALSE | CLK_ADDRESS_CLAMP_TO_EDGE | CLK_FILTER_LINEAR;

constant sampler_t samplerc =  CLK_NORMALIZED_COORDS_FALSE | CLK_ADDRESS_CLAMP         | CLK_FILTER_NEAREST;

// sampler for when the bound checks are already done manually
constant sampler_t samplerA = CLK_NORMALIZED_COORDS_FALSE | CLK_ADDRESS_NONE            | CLK_FILTER_NEAREST;


#ifndef M_PI_F
#define M_PI_F 3.14159265358979323846f
#endif

#ifndef M_LN2f
#define M_LN2f 0.69314718055994530942f
#endif

#ifndef M_PI_2f
#define M_PI_2f 1.57079632679489661923f
#endif

#ifndef M_PI_4f
#define M_PI_4f 0.78539816339744830962f
#endif

#ifndef M_SQRT2_F
#define M_SQRT2_F 1.41421356237309504880f
#endif

#define DT_2PI_F 6.28318530717958647693f
#define INVERSE_SQRT_3 0.5773502691896258f
#define DT_ONE_THIRD 0x1.555556p-2f // the float nearest to 1/3, as in src/common/math.h

#define LUT_ELEM 512 // gamut LUT number of elements:

#define RED 0
#define GREEN 1
#define BLUE 2
#define ALPHA 3

/** By default we ensure FP_CONTRACT OFF and only enable it
    if there is a good reasons to do so because of the algorithm
    inside the kernel source.
    For minimal OpenCL vs CPU diffs we might want to match both.
*/
#pragma OPENCL FP_CONTRACT OFF

static inline float precise_div(const float a, const float b)
{
  /** OpenCL accepts an error of 2.5 for a default division, full IEEE precision
      can be enforced wit a global compiler flag but that is not supported on all
      drivers/platforms.
      As almost all platforms support fma() we can use Newton-Raphson refinement
      of the quotient for precise results.
      (See OpenCL manuals like from nvidia, amd ... they use such code)
      Also rawprepare uses this already.

      Note after code refinement (copilot):
      0x1p-64f and 0x1p64f are 2^-64 and 2^64. Restricting a, b, and the quotient
      to this range keeps them well away from FP32 overflow and the
      normal/subnormal boundaries.
      0x1p-10f is 2^-10, or about 0.098%. Since e = 1 − b*y, it measures the
      relative error of the reciprocal seed.
      In exact arithmetic, the Newton step squares that error: 2⁻¹⁰ becomes 2⁻²⁰.
      The quotient correction reduces the remaining error further, subject to FP32 rounding.      .
  */
  const float lo = 0x1p-64f;  // 5.42101086e-20f
  const float hi = 0x1p64f;   // 1.84467441e19f
  if(!(fabs(a) >= lo && fabs(a) <= hi &&
       fabs(b) >= lo && fabs(b) <= hi))
    return a / b;

  float y = native_recip(b);
  const float e = fma(-b, y, 1.0f);
  y = fma(y, e, y);
  const float q = a * y;

  if(!(fabs(e) <= 0x1p-10f
     && fabs(q) >= lo && fabs(q) <= hi))
      return a / b;

  const float r = fma(-b, q, a);
  return fma(r, y, q);
}

static inline float4 precise_div_4(const float4 a, const float4 b)
{
  const float lo = 0x1p-64f, hi = 0x1p64f;
  const float4 aa = fabs(a), ab = fabs(b);

  if(all((aa >= lo) & (aa <= hi) & (ab >= lo) & (ab <= hi)))
  {
    float4 y = native_recip(b);
    const float4 e = fma(-b, y, (float4)(1.0f));
    y = fma(y, e, y);
    const float4 q = a * y;
    const float4 aq = fabs(q);

    if(all((fabs(e) <= 0x1p-10f) & (aq >= lo) & (aq <= hi)))
    {
      const float4 r = fma(-b, q, a);
      return fma(r, y, q);
    }
  }
  return (float4)(precise_div(a.x, b.x), precise_div(a.y, b.y), precise_div(a.z, b.z), precise_div(a.w, b.w));
}


#if defined(DT_OPENCL_FAST) && DT_OPENCL_FAST == 1
  #define dtcl_sqrt(A) native_sqrt(A)
  #define dtcl_pow(A,B) native_powr(A,B)
  #define dtcl_exp(A) native_exp(A)
  #define dtcl_log(A) native_log(A)
  #define dtcl_log2(A) native_log2(A)
  #define dtcl_exp2(A) native_exp2(A)
  #define dtcl_exp10(A) native_exp10(A)
  #define dtcl_log10(A) native_log10(A)
  static inline float dtcl_recip(const float b)
  {
    return 1.0f / b;
  }
  static inline float4 dtcl_recip_4(const float4 b)
  {
    return 1.0f / b;
  }
  static inline float fp32_div(const float a, const float b)
  {
    return a / b;
  }
  static inline float4 fp32_div_4(const float4 a, const float4 b)
  {
    return a / b;
  }
  static inline float cbrt_refined(const float x)
  {
    return cbrt(x);
  }
  static inline float4 cbrt_refined_4(const float4 x)
  {
    return cbrt(x);
  }
  static inline float sqrt_refined(const float x)
  {
    return sqrt(x);
  }
  static inline float4 sqrt_refined_4(const float4 x)
  {
    return sqrt(x);
  }
  static inline float dt_fast_hypot(const float x, const float y)
  {
    return sqrt(x * x + y * y);
  }
  static inline float hypot_refined(const float x, const float y)
  {
    return hypot(x, y);
  }
#else
  #define dtcl_sqrt(A) sqrt(A)
  #define dtcl_pow(A,B) pow(A,B)
  #define dtcl_exp(A) exp(A)
  #define dtcl_log(A) log(A)
  #define dtcl_log2(A) log2(A)
  #define dtcl_exp2(A) exp2(A)
  #define dtcl_exp10(A) exp10(A)
  #define dtcl_log10(A) log10(A)

/** OpenCL doesn't require full IEEE 754 conformance and defines required precision
  of math functions mostly noting ulp. Some notes here as a reminder:

  The ULP is defined as follows:
  If _x_ is a real number that lies between two finite consecutive
  floating-point numbers _a_ and _b_, without being equal to one of them, then
  ulp(_x_) = |_b_ - _a_|, otherwise ulp(_x_) is the distance between the two
  non-equal finite floating-point numbers nearest _x_.
  Moreover, ulp(NaN) is NaN.

  Addition, subtraction, multiplication, fused multiply-add and conversion
  between integer and a single precision floating-point format are IEEE 754
  compliant and are therefore correctly rounded.

  1.0 / x and x / y       2.5 ulp
  trigonometrics          between 4 and 6 ulp
  cbrt                    2 ulp
  sqrt                    3 ulp
  exp, exp2, exp10, expm1 3 ulp
  log, log2, log10        3 ulp
  pow, pown, powr         16 ulp
  log1p                   2 ulp
  hypot                   4 ulp
  mix                     absolute error tolerance of 1e-3

  native_xxx              all are Implementation-defined

  ______________________________________________________________________________
  In dt we have refined function replacements for higher precision, they all
  - have a precision of 1 ulp for most arguments, in some cases like nonfinites
    or expected over/underflows some fallback to non-refined results,
  - don't ensure correct rounding
  - come with a performance penalty especially if the device does not provide
    hardware fma()

  There is the compiler option -cl-fp32-correctly-rounded-divide-sqrt ensuring
  precise divisions and square roots, but
  - not all platforms suppport it
  - it comes with a hefty performance penalty
  so we use our refined functions at important places and accept the remaining
  precision of 1 ulp and the not-guaranteed rounding.

  About the darktable OpenCL fast option:
  When enabled the darktable kernels are compiled for faster runtime code.
  Most notably, we use the native functions and the original functions are used
  instead of the precise replacements.
  We suggest to use the fast variant only on slow/old hardware.
*/

  static inline float dtcl_recip(const float b)
  {
    const float lo = 0x1p-64f, hi = 0x1p64f;
    if(!(fabs(b) >= lo && fabs(b) <= hi))
      return 1.0f / b;

    float y = native_recip(b);
    const float e = fma(-b, y, 1.0f);
    y = fma(y, e, y);

    if(!(fabs(e) <= 0x1p-10f && fabs(y) >= lo && fabs(y) <= hi))
      return 1.0f / b;

    const float r = fma(-b, y, 1.0f);
    return fma(r, y, y);
  }

  static inline float4 dtcl_recip_4(const float4 b)
  {
    const float lo = 0x1p-64f, hi = 0x1p64f;
    const float4 ab = fabs(b);

    if(all((ab >= lo) & (ab <= hi)))
    {
      float4 y = native_recip(b);
      const float4 e = fma(-b, y, 1.0f);
      y = fma(y, e, y);

      if(all(!(fabs(e) <= 0x1p-10f && fabs(y) >= lo && fabs(y) <= hi)))
        return (float4)1.0f / b;

      const float4 r = fma(-b, y, 1.0f);
      return fma(r, y, y);
    }
    return (float4)(dtcl_recip(b.x), dtcl_recip(b.y), dtcl_recip(b.z), dtcl_recip(b.w));
  }

  static inline float fp32_div(const float a, const float b)
  {
    return precise_div(a, b);
  }

  static inline float4 fp32_div_4(const float4 a, const float4 b)
  {
    return precise_div_4(a, b);
  }

  // a more precise cbrt() variant.
  // It uses cbrt(x) as a seed and refines it with one FP32 Newton step.
  // Avoids the refinement for y==zero or infinite
  static inline float cbrt_refined(const float x)
  {
    const float y = cbrt(x);
    if(y == 0.0f || isinf(y))
      return y;
    const float y2 = y * y;
    const float y2_err = fma(y, y, -y2);
    // Compensate for rounding in y * y when computing x - y^3.
    const float residual = fma(-y, y2_err, fma(-y, y2, x));
    return y + residual / (3.0f * y2);
  }

  static inline float4 cbrt_refined_4(const float4 x)
  {
    const float4 y = cbrt(x);

    if(all((y != 0.0f) & isfinite(y)))
    {
      const float4 y2 = y * y;
      const float4 y2_err = fma(y, y, -y2);
      const float4 residual = fma(-y, y2_err, fma(-y, y2, x));
      return y + residual / (3.0f * y2);
    }

    return (float4)(cbrt_refined(x.x), cbrt_refined(x.y),
                    cbrt_refined(x.z), cbrt_refined(x.w));
  }

  // sqrt(x) refined by one FP32 Newton step on the fma residual
  static inline float sqrt_refined(const float x)
  {
    const float y = sqrt(x);
    if(!(y > 0.0f) || isinf(y))
      return y;
    const float residual = fma(-y, y, x);
    return fma(residual, fp32_div(0.5f, y), y);
  }

  static inline float4 sqrt_refined_4(const float4 x)
  {
    return (float4)(sqrt_refined(x.x), sqrt_refined(x.y), sqrt_refined(x.z), sqrt_refined(x.w));
  }

  static inline float hypot_refined(const float x, const float y)
  {
    if(!isfinite(x) || !isfinite(y))  // handle exceptions as we do in CPU code
      return hypot(x, y);

    const float ax = fabs(x), ay = fabs(y);
    const float a = fmax(ax, ay), b = fmin(ax, ay);
    if(a == 0.0f)
      return 0.0f;

    if(a < 0x1p-60f || a > 0x1p60f) // again use the default handling of numerical extremes
      return hypot(x, y);

    const float aa = a * a;
    const float bb = b * b;
    const float s = aa + bb;

    const float e = ((aa - s) + bb) + (fma(a, a, -aa) + fma(b, b, -bb));

    const float h = sqrt(s);
    const float residual = fma(-h, h, s) + e;
    return fma(residual, fp32_div(0.5f, h), h);
  }

  static inline float dt_fast_hypot(const float x, const float y)
  {
    return sqrt_refined(x * x + y * y);
  }
#endif

static inline float4 dt_fast_hypot_4(const float4 a, const float4 b)
{
  return (float4) (dt_fast_hypot(a.x, b.x), dt_fast_hypot(a.y, b.y), dt_fast_hypot(a.z, b.z), dt_fast_hypot(a.w, b.w) );
}


// Kahan summation algorithm
#define Kahan_sum(m, c, add)        \
  {                                 \
    const float t1 = (add) - (c);   \
    const float t2 = (m) + t1;      \
    c = (t2 - m) - t1;              \
    m = t2;                         \
  }

/** Double-float ("float2") accumulator, a replacement for fp64 sums.
    acc.x holds the leading part, acc.y the low-order remainder, so that
    the represented value is acc.x + acc.y with |acc.y| <= ulp(acc.x) / 2.
    This gives roughly 44 significant bits (Knuth's TwoSum, Dekker/Bailey double-float).

    These rely on strict IEEE float add/sub, so they must not be reassociated:
    never compile with -cl-fast-relaxed-math / -cl-unsafe-math-optimizations.
    FP_CONTRACT is off above, -cl-mad-enable does not affect plain additions.
    Initialize with (float2)(0.0f, 0.0f).
*/

// acc += x
static inline float2 dt_accu_add(const float2 acc, const float x)
{
  // Knuth TwoSum of (acc.x, x): s + e == acc.x + x exactly
  const float s = acc.x + x;
  const float bb = s - acc.x;
  const float e = (acc.x - (s - bb)) + (x - bb);
  // fold the error and the old low part in, then renormalize (Fast2Sum)
  const float lo = acc.y + e;
  const float hi = s + lo;
  return (float2)(hi, lo - (hi - s));
}

// the accumulated value rounded to float
static inline float dt_accu_get(const float2 acc)
{
  return acc.x + acc.y;
}

// the accumulated value divided by d, rounded to float
static inline float dt_accu_get_div(const float2 acc, const float d)
{
  // quotient of the leading part, plus the correction from its exact
  // remainder (fma is exact here) and from the low part
  const float q = precise_div(acc.x, d);
  const float r = fma(-q, d, acc.x);
  return q + precise_div(r + acc.y, d);
}

static inline float scharr_gradient(global float *in, const int k, const int w)
{
  /** Use these as the compiler folding works depending on the provided division
      precision and that is only 2.5 ulp according to OpenCL precision specs and
      might be even worse with fast relaxed math.
      c47 = 47.0f / 255.0f, c162 = 162.0f / 255.0f
  */
  const float c47  = 0x1.79797ap-3f;
  const float c162 = 0x1.454546p-1f;
  const float gx = c47 * (in[k-w-1] - in[k-w+1] + in[k+w-1] - in[k+w+1])
                + c162 * (in[k-1]   - in[k+1]);
  const float gy = c47 * (in[k-w-1] - in[k+w-1] + in[k-w+1] - in[k+w+1])
                + c162 * (in[k-w]   - in[k+w]);
  return sqrt_refined(gx * gx + gy * gy);
}

static inline float dt_mix(const float x,
                           const float y,
                           const float a)
{
  if(a == 0.0f) return x;
  if(a == 1.0f) return y;
  return fma(y - x, a, x);
}

/* Mitchell-Netravali cubic filter weight (B = C = 1/3) at distance t.
   fma-pinned in the same nesting as dt_mitchell_weight() in
   src/common/math.h. */
static inline float dt_mitchell_weight(const float t)
{
  const float B = 1.0f / 3.0f, C = 1.0f / 3.0f;
  const float x = fabs(t);
  if(x < 1.0f)
    return (1.0f / 6.0f)
           * fma((12.0f - 9.0f * B - 6.0f * C) * x * x, x,
                 fma((-18.0f + 12.0f * B + 6.0f * C) * x, x, (6.0f - 2.0f * B)));
  else if(x < 2.0f)
    return (1.0f / 6.0f)
           * fma((-B - 6.0f * C) * x * x, x,
                 fma((6.0f * B + 30.0f * C) * x, x,
                     fma((-12.0f * B - 48.0f * C), x, (8.0f * B + 24.0f * C))));
  return 0.0f;
}

static inline float4 dt_mix4(const float4 x,
                             const float4 y,
                             const float a)
{
  if(a == 0.0f) return x;
  if(a == 1.0f) return y;
  return fma(y - x, (float4)a, x);
}

static inline float fastlog2(float x)
{
  union { float f; unsigned int i; } vx = { x };
  union { unsigned int i; float f; } mx = { (vx.i & 0x007FFFFF) | 0x3f000000 };

  float y = vx.i;

  y *= 1.1920928955078125e-7f;

  return y - 124.22551499f
    - 1.498030302f * mx.f
    - fp32_div(1.72587999f, 0.3520887068f + mx.f);
}

static inline float fastlog(float x)
{
  return M_LN2f * fastlog2(x);
}

static inline int
FC(const int row, const int col, const unsigned int filters)
{
  return filters >> ((((row) << 1 & 14) + ((col) & 1)) << 1) & 3;
}


static inline int
FCxtrans(const int row, const int col, global const unsigned char (*const xtrans)[6])
{
  // There used to be a few cases in xtrans demosaicers in which row or col was negative.
  // The +600 ensures a non-negative array index as in CPU code
  return xtrans[(row + 600) % 6][(col + 600) % 6];
}

static inline int
fcol(const int row, const int col, const unsigned int filters, global const unsigned char (*const xtrans)[6])
{
  return (filters == 9) ? xtrans[(row + 600) % 6][(col + 600) % 6]
                        : filters >> ((((row) << 1 & 14) + ((col) & 1)) << 1) & 3;
}

void
atomic_add_f(
    global float *val,
    const  float  delta)
{
#ifdef NVIDIA_SM_20
  // buys me another 3x--10x over the `algorithmic' improvements in the splat kernel below,
  // depending on configuration (sigma_s and sigma_r)
  float res = 0;
  asm volatile ("atom.global.add.f32 %0, [%1], %2;" : "=f"(res) : "l"(val), "f"(delta));

#else
  union
  {
    float f;
    unsigned int i;
  }
  old_val;
  union
  {
    float f;
    unsigned int i;
  }
  new_val;

  global volatile unsigned int *ival = (global volatile unsigned int *)val;

  do
  {
    // the following is equivalent to old_val.f = *val. however, as according to the opencl standard
    // we can not rely on global buffer val to be consistently cached (relaxed memory consistency) we 
    // access it via a slower but consistent atomic operation.
    old_val.i = atomic_add(ival, 0);
    new_val.f = old_val.f + delta;
  }
  while (atomic_cmpxchg (ival, old_val.i, new_val.i) != old_val.i);
#endif
}

static inline float fast_mexp2f(const float x)
{
  const float i1 = (float)0x3f800000u; // 2^0
  const float i2 = (float)0x3f000000u; // 2^-1
  const float k0 = i1 + x * (i2 - i1);
  union { float f; unsigned int i; } k;
  k.i = (k0 >= (float)0x800000u) ? k0 : 0;
  return k.f;
}

/* we use this exp approximation to maintain full identity with cpu path */
static inline float
dt_fast_expf(const float x)
{
  // meant for the range [-100.0f, 0.0f]. largest error ~ -0.06 at 0.0f.
  // will get _a_lot_ worse for x > 0.0f (9000 at 10.0f)..
  const int i1 = 0x3f800000u;
  // e^x, the comment would be 2^x
  const int i2 = 0x402DF854u;//0x40000000u;
  // const int k = CLAMPS(i1 + x * (i2 - i1), 0x0u, 0x7fffffffu);
  // without max clamping (doesn't work for large x, but is faster):
  const int k0 = i1 + x * (i2 - i1);
  union {
      float f;
      int k;
  } u;
  u.k = k0 > 0 ? k0 : 0;
  return u.f;
}

static inline float fsquare(const float a)
{
  return (a * a);
}

static inline float fcube(const float a)
{
  return (a * a * a);
}

static inline float clipf(const float a)
{
  return clamp(a, 0.0f, 1.0f);
}

static inline float4 clip4(const float4 a)
{
  return clamp(a, (float4)0.0f, (float4)1.0f);
}

static inline float fmax3(const float4 o)
{
  return fmax(fmax(o.x, o.y), o.z);
}

static inline float sum3(const float4 o)
{
  return o.x + o.y + o.z;
}

static inline float mean3(const float4 o)
{
  return sum3(o) * DT_ONE_THIRD;
}

static inline float fmin3(const float4 o)
{
  return fmin(fmin(o.x, o.y), o.z);
}

static inline int clip_mirror(int i, const int max)
{
  if(i < 0)
    i = -i;
  else if(i > max)
    i = max - (i - max);
  return i;
}

// as clip_mirror, but folding again as often as needed for offsets wider than the image
static inline int fold_mirror(int i, const int max)
{
  if(max <= 0) return 0;
  const int period = 2 * max;
  i = abs(i) % period;
  return i > max ? period - i : i;
}

/* Some inline functions making life easier when reading photosites
   or pixels from cl_mem images.
  The variants with a leading A use the faster samplerA interpolater, only
  to be used with safe positions as otherwise the read value will be undefined,
  (on AMD possibly NaN).
*/
static inline float readsingle(read_only image2d_t in, int col, int row)
{
  return read_imagef(in, sampleri, (int2)(col, row)).x;
}

static inline float Areadsingle(read_only image2d_t in, int col, int row)
{
  return read_imagef(in, samplerA, (int2)(col, row)).x;
}

static inline float4 readpixel(read_only image2d_t in, int col, int row)
{
  return read_imagef(in, sampleri, (int2)(col, row));
}

static inline float4 Areadpixel(read_only image2d_t in, int col, int row)
{
  return read_imagef(in, samplerA, (int2)(col, row));
}

static inline float4 Creadpixel(read_only image2d_t in, int col, int row)
{
  return read_imagef(in, samplerc, (int2)(col, row));
}

static inline float readalpha(read_only image2d_t in, int col, int row)
{
  return clipf(read_imagef(in, sampleri, (int2)(col, row)).w);
}

static inline void write_ipixel(write_only image2d_t out, const int2 pos, const float4 pixel)
{
  write_imagef(out, pos, pixel);
}
