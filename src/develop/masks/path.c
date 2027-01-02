/*
    This file is part of darktable,
    Copyright (C) 2013-2026 darktable developers.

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

#include "bauhaus/bauhaus.h"
#include "common/debug.h"
#include "common/imagebuf.h"
#include "common/ras2vect.h"
#include "common/undo.h"
#include "control/conf.h"
#include "control/control.h"
#include "develop/blend.h"
#include "develop/imageop.h"
#include "develop/masks.h"
#include "develop/masks/path.h"
#include "develop/openmp_maths.h"

#include <assert.h>

// a move makes a new baseline so earlier history snapshots keep their geometry
typedef struct
{
  gint refs;
  GList *points;
} _resize_baseline_t;

typedef struct dt_masks_path_resize_snapshot_t
{
  gint refs;
  _resize_baseline_t *baseline;
  GList *displayed;
  float offset_px;
} _resize_snapshot_t;

// only the live editor needs the cache of previously computed offsets
typedef struct
{
  const dt_masks_form_t *owner;
  GHashTable *results;
  guint settings;
  guint64 revision;
  guint64 applied_request;
} _resize_state_t;

// Cache key quantization: 1/16 image-pixel buckets (offsets are integer px or a
// percentage of a fixed baseline, so this never collides distinct requests).
#define RESIZE_KEY_Q 16.0f

// Accessed only from GUI-thread scroll/button/slider events — no mutex needed.
static GHashTable *_resize_states = NULL;
static guint64 _resize_revision = 0;
static guint64 _resize_request = 0;

// Polygon area centroid (shoelace) of `n` points stored with the given stride
// (number of floats between consecutive points; 2 for a packed x,y array). The
// area centroid is rotation-invariant (rotating the shape about it leaves it
// fixed), which is exactly what the clone/heal source rotation needs: a
// bounding-box center would shift every time the shape is re-rotated and make
// the source drift. Falls back to the arithmetic mean for a degenerate
// (near-zero-area) polygon.
static void _path_centroid(const float *const pts,
                           const int n,
                           const int stride,
                           float *const ox,
                           float *const oy)
{
  double a = 0.0, cx = 0.0, cy = 0.0, mx = 0.0, my = 0.0;
  for(int i = 0; i < n; i++)
  {
    const int j = (i + 1) % n;
    const double xi = pts[i * stride], yi = pts[i * stride + 1];
    const double xj = pts[j * stride], yj = pts[j * stride + 1];
    const double cr = xi * yj - xj * yi;
    a += cr;
    cx += (xi + xj) * cr;
    cy += (yi + yj) * cr;
    mx += xi;
    my += yi;
  }
  if(fabs(a) > 1e-9)
  {
    *ox = (float)(cx / (3.0 * a));
    *oy = (float)(cy / (3.0 * a));
  }
  else if(n > 0)
  {
    *ox = (float)(mx / n);
    *oy = (float)(my / n);
  }
}

static void _path_bounding_box_raw(const float *const points,
                                   const float *border,
                                   const int nb_corner,
                                   const int num_points,
                                   const int num_borders,
                                   float *x_min,
                                   float *x_max,
                                   float *y_min,
                                   float *y_max);

static void _path_bounding_box(const float *const points,
                               const float *border,
                               const int nb_corner,
                               const int num_points,
                               const int num_borders,
                               int *width,
                               int *height,
                               int *posx,
                               int *posy);


/** get the point of the path at pos t [0,1]  */
static void _path_get_XY(const float p0x,
                         const float p0y,
                         const float p1x,
                         const float p1y,
                         const float p2x,
                         const float p2y,
                         const float p3x,
                         const float p3y,
                         const float t,
                         float *x,
                         float *y)
{
  const float ti = 1.0f - t;
  const float a = ti * ti * ti;
  const float b = 3.0f * t * ti * ti;
  const float c = 3.0f * t * t * ti;
  const float d = t * t * t;
  *x = p0x * a + p1x * b + p2x * c + p3x * d;
  *y = p0y * a + p1y * b + p2y * c + p3y * d;
}

/**
 * Get the point of the path at pos t [0,1] AND the corresponding border point
 *
 * The border point is rad units away in the perpendicular direction. The
 * tangent used to derive that perpendicular comes from either the smoothed
 * per-corner tangent field (dense masks) or a finite-difference sample of
 * the curve (sparse masks) — see the body for the switch.
 *
 * @param seg_start segment start data, 7 floats:
 *                  [0..1] corner XY, [2..3] outgoing ctrl XY,
 *                  [4] signed border radius,
 *                  [5..6] smoothed unit tangent (0,0 if unset or rejected)
 * @param seg_end   segment end data, same layout (with incoming ctrl at [2..3])
 * @param t         position on the segment, between 0 and 1
 * @param rad       border radius at t (interpolated from the two endpoint radii)
 * @param xc        out: x coordinate of the point on the path
 * @param yc        out: y coordinate of the point on the path
 * @param xb        out: x coordinate of the point on the border
 *                  (DT_INVALID_COORDINATE if degenerate)
 * @param yb        out: y coordinate of the point on the border
 *                  (DT_INVALID_COORDINATE if degenerate)
 */
static void _path_border_get_XY(const float *seg_start,
                                const float *seg_end,
                                const float t,
                                const float rad,
                                float *xc,
                                float *yc,
                                float *xb,
                                float *yb)
{
  const float p0x = seg_start[0], p0y = seg_start[1];
  const float p1x = seg_start[2], p1y = seg_start[3];
  const float p2x = seg_end[2],   p2y = seg_end[3];
  const float p3x = seg_end[0],   p3y = seg_end[1];

  _path_get_XY(p0x, p0y, p1x, p1y, p2x, p2y, p3x, p3y, t, xc, yc);

  double dx, dy;
  const gboolean have_smoothed = (seg_start[5] != 0.0f || seg_start[6] != 0.0f)
                              && (seg_end[5]   != 0.0f || seg_end[6]   != 0.0f);
  if(have_smoothed)
  {
    // slerp between smoothed per-corner tangents. keeps the vector on
    // the unit circle so the border doesn't drift mid-segment
    const double ax = (double)seg_start[5], ay = (double)seg_start[6];
    const double bx = (double)seg_end[5],   by = (double)seg_end[6];
    double dot = ax * bx + ay * by;
    if(dot > 1.0) dot = 1.0;
    else if(dot < -1.0) dot = -1.0;
    const double theta = acos(dot);
    const double sin_theta = sin(theta);
    if(sin_theta < 1e-6)
    {
      const double ti = 1.0 - (double)t;
      dx = ti * ax + (double)t * bx;
      dy = ti * ay + (double)t * by;
    }
    else
    {
      const double wa = sin((1.0 - (double)t) * theta) / sin_theta;
      const double wb = sin((double)t * theta) / sin_theta;
      dx = wa * ax + wb * bx;
      dy = wa * ay + wb * by;
    }
  }
  else if(p0x == p1x && p0y == p1y && p1x == p2x && p1y == p2y && p2x == p3x && p2y == p3y)
  {
    // a segment of zero length, as between two sharp nodes on one spot,
    // has no direction: one computed from it is rounding noise
    dx = dy = 0.0;
  }
  else
  {
    // derivative in double precision to survive rounding on sharp corners
    const double ti = 1.0 - (double)t;

    const double t_t = (double)t * t;
    const double ti_ti = ti * ti;
    const double t_ti = t * ti;

    const double a = 3.0 * ti_ti;
    const double b = 3.0 * (ti_ti - 2.0 * t_ti);
    const double c = 3.0 * (2.0 * t_ti - t_t);
    const double d = 3.0 * t_t;

    dx = -p0x * a + p1x * b + p2x * c + p3x * d;
    dy = -p0y * a + p1y * b + p2y * c + p3y * d;

    // ctrl coincides with corner (common in potrace output): fall back
    // to a finite-difference sample of the curve for a valid tangent
    if(dx == 0 && dy == 0)
    {
      const double dt = 0.1;
      float xc2, yc2;
      if((double)t + dt <= 1.0)
      {
        _path_get_XY(p0x, p0y, p1x, p1y, p2x, p2y, p3x, p3y, t + (float)dt, &xc2, &yc2);
        dx = (double)xc2 - (double)*xc;
        dy = (double)yc2 - (double)*yc;
      }
      else
      {
        _path_get_XY(p0x, p0y, p1x, p1y, p2x, p2y, p3x, p3y, t - (float)dt, &xc2, &yc2);
        dx = (double)*xc - (double)xc2;
        dy = (double)*yc - (double)yc2;
      }
    }
  }

  if(dx == 0 && dy == 0)
  {
    *xb = DT_INVALID_COORDINATE;
    *yb = DT_INVALID_COORDINATE;
    return;
  }
  const double l = 1.0 / sqrt(dx * dx + dy * dy);
  *xb = (*xc) + rad * dy * l;
  *yb = (*yc) - rad * dx * l;
}


/**
 * Angle between the line (x_ref, y_ref) -> (x1, y1) and the x-axis.
 *
 * @param[in] x1 x coordinate of the first point
 * @param[in] y1 y coordinate of the first point
 * @param[in] x_ref x coordinate of the reference point
 * @param[in] y_ref y coordinate of the reference point
 *
 * @return The angle in radians between the two points.
 */
static inline
float angle_2d(const float x1, const float y1, const float x_ref, const float y_ref)
{
  return atan2f(y1 - y_ref, x1 - x_ref);
}


/**
 * Computes the angle between the line (x_ref, y_ref) -> (x1, y1)
 * and the line (x_ref, y_ref) -> (x2, y2).
 * Bezier control points are given as 0..1 percentages of the
 * image size. However as the image is not a square, the aspect
 * ratio is needed to correct.
 *
 * @param[in] x_ref x coordinate of the reference point
 * @param[in] y_ref y coordinate of the reference point
 * @param[in] x1 x coordinate of the first point
 * @param[in] y1 y coordinate of the first point
 * @param[in] x2 x coordinate of the second point
 * @param[in] y2 y coordinate of the second point
 * @param[in] aspect_ratio aspect ratio of the image
 *
 * @return The angle in radians between the two lines.
 */
static inline
float _get_ctrl_angle(const float x_ref,
                      const float y_ref,
                      const float x1,
                      const float y1,
                      const float x2,
                      const float y2,
                      const float aspect_ratio)
{
  const float x1a = x1 * aspect_ratio;
  const float x2a = x2 * aspect_ratio;
  const float x_refa = x_ref * aspect_ratio;
  return angle_2d(x2a, y2, x_refa, y_ref) - angle_2d(x1a, y1, x_refa, y_ref);
}

/**
 * Set the angle between two bezier control points.
 *
 * @param[in] x_ref x coordinate of the reference point
 * @param[in] y_ref y coordinate of the reference point
 * @param[in] angle the angle in radians to set between the two points
 * @param[in] move_p2 whether to move the first or second point
 * @param[in,out] x1 x coordinate of the first point
 * @param[in,out] y1 y coordinate of the first point
 * @param[in,out] x2 x coordinate of the second point
 * @param[in,out] y2 y coordinate of the second point
 * @param[in] aspect_ratio aspect ratio of the image
 */
static
void _set_ctrl_angle(const float x_ref,
                     const float y_ref,
                     const float angle,
                     const gboolean move_p2,
                     float *x1,
                     float *y1,
                     float *x2,
                     float *y2,
                     const float aspect_ratio)
{

  const float x1a = *x1 * aspect_ratio;
  const float x2a = *x2 * aspect_ratio;
  const float x_refa = x_ref * aspect_ratio;

  if(!move_p2) // move p1
  {
    const float length1 = dt_fast_hypotf(x1a - x_refa, *y1 - y_ref);
    const float angle2 = angle_2d(x2a, *y2, x_refa, y_ref);
    const float angle1 = angle2 - angle;

    *x1 = (x_refa + length1 * cosf(angle1)) / aspect_ratio;
    *y1 = y_ref + length1 * sinf(angle1);
  }
  else // move p2
{
    const float length2 = dt_fast_hypotf(x2a - x_refa, *y2 - y_ref);
    const float angle1 = angle_2d(x1a, *y1, x_refa, y_ref);
    const float angle2 = angle1 + angle;

    *x2 = (x_refa + length2 * cosf(angle2)) / aspect_ratio;
    *y2 = y_ref + length2 * sinf(angle2);
  }
}

/**
 * Computes the distance ratio of the bezier control points.
 *
 * @param[in] x_ref x coordinate of the reference point
 * @param[in] y_ref y coordinate of the reference point
 * @param[in] x1 x coordinate of the first point
 * @param[in] y1 y coordinate of the first point
 * @param[in] x2 x coordinate of the second point
 * @param[in] y2 y coordinate of the second point
 * @param[in] aspect_ratio aspect ratio of the image
 *
 * @return The length ratio between the two points.
 */
static inline
float _get_ctrl_scale(const float x_ref,
                      const float y_ref,
                      const float x1,
                      const float y1,
                      const float x2,
                      const float y2,
                      const float aspect_ratio)
{
  const float x1a = x1 * aspect_ratio;
  const float x2a = x2 * aspect_ratio;
  const float x_refa = x_ref * aspect_ratio;

  const float length1 = dt_fast_hypotf(x1a - x_refa, y1 - y_ref);
  const float length2 = dt_fast_hypotf(x2a - x_refa, y2 - y_ref);
  return length1 / length2;
}

/**
 * Scales the distance of one of the two bezier control points.
 *
 * @param[in] x_ref x coordinate of the reference point
 * @param[in] y_ref y coordinate of the reference point
 * @param[in] scale scale factor to apply
 * @param[in] move_p2 whether to move the second control point
 * @param[in,out] x1 x coordinate of the first point
 * @param[in,out] y1 y coordinate of the first point
 * @param[in,out] x2 x coordinate of the second point
 * @param[in,out] y2 y coordinate of the second point
 * @param[in] aspect_ratio aspect ratio of the image
 */
static
void _set_ctrl_scale(const float x_ref,
                     const float y_ref,
                     const float scale,
                     const gboolean move_p2,
                     float *x1,
                     float *y1,
                     float *x2,
                     float *y2,
                     const float aspect_ratio)
{
  // x,y coordinates are in a 0..1 range, but the image is not square.
  // Therefore use the x coordinate to correct.
  const float x1a = *x1 * aspect_ratio;
  const float x2a = *x2 * aspect_ratio;
  const float x_refa = x_ref * aspect_ratio;

  if(!move_p2) // move p1
  {
    const float length2 = dt_fast_hypotf(x2a - x_refa, *y2 - y_ref);
    const float angle1 = angle_2d(x1a, *y1, x_refa, y_ref);
    const float length1 = length2 * scale;

    *x1 = (x_refa + length1 * cosf(angle1)) / aspect_ratio;
    *y1 = y_ref + length1 * sinf(angle1);
  }
  else // move p2
  {
    const float length1 = dt_fast_hypotf(x1a - x_refa, *y1 - y_ref);
    const float angle2 = angle_2d(x2a, *y2, x_refa, y_ref);
    const float length2 = length1 / scale;

    *x2 = (x_refa + length2 * cosf(angle2)) / aspect_ratio;
    *y2 = y_ref + length2 * sinf(angle2);
  }
}

/**
 * Force a bezier control point to be symmetric opposite the other one.
 *
 * @param[in] x_ref x coordinate of the reference point
 * @param[in] y_ref y coordinate of the reference point
 * @param[in] move_p2 whether to move the second control point
 * @param[in,out] x1 x coordinate of the first point
 * @param[in,out] y1 y coordinate of the first point
 * @param[in,out] x2 x coordinate of the second point
 * @param[in,out] y2 y coordinate of the second point
 */
static
void _set_ctrl_symmetric(const float x_ref,
                         const float y_ref,
                         const gboolean move_p2,
                         float *x1,
                         float *y1,
                         float *x2,
                         float *y2)
{
  if(!move_p2) // move p1
  {
    *x1 = x_ref - (*x2 - x_ref);
    *y1 = y_ref - (*y2 - y_ref);
  }
  else // move p2
  {
    *x2 = x_ref - (*x1 - x_ref);
    *y2 = y_ref - (*y1 - y_ref);
  }
}



/**
 * Update the bezier control points of a corner, when the user drags the other
 * control point.
 *
 * @param[in] point the path point to update
 * @param[in] new_x the new x coordinate of the control point to update
 * @param[in] new_y the new y coordinate of the control point to update
 * @param[in] ctrl_select the control point that the user selected (1 or 2)
 * @param[in] ctrl_mode the edit mode to apply (user holds SHIFT or CRTL?)
 * @param[in] ctrl_angle the angle to preserve, if required by the edit mode
 * @param[in] ctrl_scale the distance ratio to preserve, if required by the edit mode
 * @param[in] aspect_ratio the aspect ratio of the image
 */
static
void _update_bezier_ctrl_points(dt_masks_point_path_t* point,
                                const float new_x,
                                const float new_y,
                                const dt_masks_path_ctrl_t ctrl_select,
                                const dt_masks_path_edit_mode_t ctrl_mode,
                                const float ctrl_angle,
                                const float ctrl_scale,
                                const float aspect_ratio)
{
  gboolean move_p2; // is p2 the dependend node that is moved if restrictions apply?

  if(ctrl_select == DT_MASKS_PATH_CTRL1)
  {
    point->ctrl1[0] = new_x;
    point->ctrl1[1] = new_y;
    move_p2 = TRUE;
  }
  else
  {
    assert(ctrl_select == DT_MASKS_PATH_CTRL2);
    point->ctrl2[0] = new_x;
    point->ctrl2[1] = new_y;
    move_p2 = FALSE;
  }

  switch (ctrl_mode)
  {
    case DT_MASKS_BEZIER_NONE:
      _set_ctrl_scale(point->corner[0], point->corner[1],
                     ctrl_scale, move_p2,
                     &point->ctrl1[0], &point->ctrl1[1],
                     &point->ctrl2[0], &point->ctrl2[1],
                     aspect_ratio);
      _set_ctrl_angle(point->corner[0], point->corner[1],
                     ctrl_angle, move_p2,
                     &point->ctrl1[0], &point->ctrl1[1],
                     &point->ctrl2[0], &point->ctrl2[1],
                     aspect_ratio);
      break;
    case DT_MASKS_BEZIER_SINGLE:
      break;
    case DT_MASKS_BEZIER_SYMMETRIC:
      _set_ctrl_symmetric(point->corner[0], point->corner[1],
                         move_p2,
                         &point->ctrl1[0], &point->ctrl1[1],
                         &point->ctrl2[0], &point->ctrl2[1]);
      break;
    case DT_MASKS_BEZIER_SING_SYMM:
      _set_ctrl_angle(point->corner[0], point->corner[1],
                     ctrl_angle, move_p2,
                     &point->ctrl1[0], &point->ctrl1[1],
                     &point->ctrl2[0], &point->ctrl2[1],
                     aspect_ratio);
      break;
    default:
      assert(FALSE);
  }
}

/** Get the control points of a segment to match exactly a catmull-rom
 * spline */
static void _path_catmull_to_bezier(const float x1,
                                    const float y1,
                                    const float x2,
                                    const float y2,
                                    const float x3,
                                    const float y3,
                                    const float x4,
                                    const float y4,
                                    float *bx1,
                                    float *by1,
                                    float *bx2,
                                    float *by2)
{
  *bx1 = (-x1 + 6 * x2 + x3) / 6;
  *by1 = (-y1 + 6 * y2 + y3) / 6;
  *bx2 = (x2 + 6 * x3 - x4) / 6;
  *by2 = (y2 + 6 * y3 - y4) / 6;
}

/** initialise all control points to eventually match a catmull-rom
 * like spline */
static void _path_init_ctrl_points(dt_masks_form_t *form)
{
  // if we have less that 3 points, what to do ??
  const guint nb = g_list_length(form->points);
  if(nb < 2) return;

  const GList *form_points = form->points;
  for(int k = 0; k < nb; k++)
  {
    dt_masks_point_path_t *point3 = form_points->data;
    // if the point has not been set manually, we redefine it
    if(point3->state & DT_MASKS_POINT_STATE_NORMAL)
    {
      // we want to get point-2 (into pt1), point-1 (into pt2),
      // point+1 (into pt4), point+2 (into pt5), wrapping around to
      // the other end of the list
      // prev, wrapping around if already on first element
      const GList *pt2 = g_list_prev_wraparound(form_points);
      const GList *pt1 = g_list_prev_wraparound(pt2);
       // next, wrapping around if on last element
      const GList *pt4 = g_list_next_wraparound(form_points, form->points);
      const GList *pt5 = g_list_next_wraparound(pt4, form->points);
      dt_masks_point_path_t *point1 = pt1->data;
      dt_masks_point_path_t *point2 = pt2->data;
      dt_masks_point_path_t *point4 = pt4->data;
      dt_masks_point_path_t *point5 = pt5->data;

      float bx1 = 0.0f, by1 = 0.0f, bx2 = 0.0f, by2 = 0.0f;
      _path_catmull_to_bezier(point1->corner[0],
                              point1->corner[1],
                              point2->corner[0],
                              point2->corner[1],
                              point3->corner[0],
                              point3->corner[1],
                              point4->corner[0],
                              point4->corner[1],
                              &bx1,
                              &by1,
                              &bx2,
                              &by2);
      if(point2->ctrl2[0] == -1.0) point2->ctrl2[0] = bx1;
      if(point2->ctrl2[1] == -1.0) point2->ctrl2[1] = by1;
      point3->ctrl1[0] = bx2;
      point3->ctrl1[1] = by2;
      _path_catmull_to_bezier(point2->corner[0],
                              point2->corner[1],
                              point3->corner[0],
                              point3->corner[1],
                              point4->corner[0],
                              point4->corner[1],
                              point5->corner[0],
                              point5->corner[1],
                              &bx1,
                              &by1,
                              &bx2,
                              &by2);
      if(point4->ctrl1[0] == -1.0) point4->ctrl1[0] = bx2;
      if(point4->ctrl1[1] == -1.0) point4->ctrl1[1] = by2;
      point3->ctrl2[0] = bx1;
      point3->ctrl2[1] = by1;
    }
    // keep form_points tracking the kth element of form->points
    form_points = g_list_next(form_points);
  }
}

static gboolean _path_is_clockwise(dt_masks_form_t *form)
{
  if(!g_list_shorter_than(form->points,3)) // if we have at least three points...
  {
    float sum = 0.0f;
    for(const GList *form_points = form->points;
        form_points;
        form_points = g_list_next(form_points))
    {
      // next, wrapping around if on last elt
      const GList *next = g_list_next_wraparound(form_points, form->points);
      // kth element of form->points
      dt_masks_point_path_t *point1 = form_points->data;
      dt_masks_point_path_t *point2 = next->data;
      sum += (point2->corner[0] - point1->corner[0])
        * (point2->corner[1] + point1->corner[1]);
    }
    return (sum < 0);
  }
  // return dummy answer
  return TRUE;
}

/** fill eventual gaps between 2 points with a line */
static int _path_fill_gaps(const int lastx,
                           const int lasty,
                           const int x,
                           const int y,
                           dt_masks_dynbuf_t *points)
{
  dt_masks_dynbuf_reset(points);
  dt_masks_dynbuf_add_2(points, x, y);

  // now we want to be sure everything is continuous
  if(x - lastx > 1)
  {
    for(int j = x - 1; j > lastx; j--)
    {
      const int yyy = (j - lastx) * (y - lasty) / (float)(x - lastx) + lasty;
      const int lasty2 = dt_masks_dynbuf_get(points, -1);
      if(lasty2 - yyy > 1)
      {
        for(int jj = lasty2 + 1; jj < yyy; jj++)
        {
          dt_masks_dynbuf_add_2(points, j, jj);
        }
      }
      else if(lasty2 - yyy < -1)
      {
        for(int jj = lasty2 - 1; jj > yyy; jj--)
        {
          dt_masks_dynbuf_add_2(points, j, jj);
        }
      }
      dt_masks_dynbuf_add_2(points, j, yyy);
    }
  }
  else if(x - lastx < -1)
  {
    for(int j = x + 1; j < lastx; j++)
    {
      int yyy = (j - lastx) * (y - lasty) / (float)(x - lastx) + lasty;
      int lasty2 = dt_masks_dynbuf_get(points, -1);
      if(lasty2 - yyy > 1)
      {
        for(int jj = lasty2 + 1; jj < yyy; jj++)
        {
          dt_masks_dynbuf_add_2(points, j, jj);
        }
      }
      else if(lasty2 - yyy < -1)
      {
        for(int jj = lasty2 - 1; jj > yyy; jj--)
        {
          dt_masks_dynbuf_add_2(points, j, jj);
        }
      }
      dt_masks_dynbuf_add_2(points, j, yyy);
    }
  }
  return 1;
}

/**
 * fill the gap between 2 points with an arc of circle
 * this function is here because we can have gap in border, esp. if
 * the corner is very sharp. It is used for convex and concave corners,
 * overlapping segemts are cut out later.
 *
 * @param cmax the center point of the circle
 * @param bmin starting point of border
 * @param bmax ending point of border
 * @param dpoints the dynbuf where we the points are stored
 * @param dborder the dynbuf where we the border points are stored
 * @param fill_seg_indexes store the indexes of the points
 *                         added to the dynbufs
 * @param clockwise whether to turn clockwise or anti-clockwise
 * @param dense enables dense-mask guards: sweep the shorter way and
 *              skip < ~6 deg arcs
 */
static void _path_points_fill_border_gaps(float *cmax,
                                          float *bmin,
                                          float *bmax,
                                          dt_masks_dynbuf_t *dpoints,
                                          dt_masks_dynbuf_t *dborder,
                                          dt_masks_intbuf_t *fill_seg_indexes,
                                          const gboolean clockwise,
                                          const gboolean dense)
{
  // Degenerate geometry (e.g. a freshly-added node whose control points
  // coincide with its corner) can leave a border or center point unset
  // (DT_INVALID_COORDINATE == -FLT_MAX). Computing an arc through such a point
  // yields an infinite radius and an arc length `l` that saturates to INT_MAX;
  // 2*(l-1) then overflows to a negative reserve count, defeating the dynbuf
  // growth check and driving the fill loop below into an unbounded
  // out-of-bounds write. Bail out on such input.
  if(bmin[0] == DT_INVALID_COORDINATE || bmax[0] == DT_INVALID_COORDINATE
     || cmax[0] == DT_INVALID_COORDINATE)
    return;

  // we want to find the start and end angles
  double a1 = angle_2d(bmin[0], bmin[1], cmax[0], cmax[1]);
  double a2 = angle_2d(bmax[0], bmax[1], cmax[0], cmax[1]);

  if(a1 == a2) return;

  if(dense)
  {
    // dense: sweep the shorter way and skip < ~6 deg arcs. avoids
    // phantom near-2*pi wraps at corners where local geometry disagrees
    // with the global winding, plus per-node noise bumps
    if(a2 - a1 > M_PI)
      a1 += 2.0 * M_PI;
    else if(a1 - a2 > M_PI)
      a2 += 2.0 * M_PI;
    if(fabs(a2 - a1) < 0.1) return;
  }
  else
  {
    // sparse: original clockwise-based logic; keeps concave features
    if(a2 < a1 && clockwise) a2 += 2.0 * M_PI;
    if(a2 > a1 && !clockwise) a1 += 2.0 * M_PI;
  }

  // we determine start and end radius too
  const float r1 = dt_fast_hypotf(bmin[1] - cmax[1], bmin[0] - cmax[0]);
  const float r2 = dt_fast_hypotf(bmax[1] - cmax[1], bmax[0] - cmax[0]);

  // and the max length of the circle arc
  const float radius = fmaxf(r1, r2);
  // a non-finite radius would make `arc_len` saturate to INT_MAX and overflow
  // the `2*(l-1)` reserve count below; reject it defensively
  if(!isfinite(radius)) return;
  const double arc_len = (a2 > a1 ? (a2 - a1) : (a1 - a2)) * (double)radius;
  if(arc_len < 2.0 || arc_len > (double)(INT_MAX / 4)) return;
  const int l = (int)arc_len;

  // and now we add the points
  const float incra = (a2 - a1) / l;
  const float incrr = (r2 - r1) / l;
  float rr = r1 + incrr;
  float aa = a1 + incra;

  // remember the indexes of the points we add
  const int start_pt_index = dt_masks_dynbuf_position(dpoints)/2;
  dt_masks_intbuf_add_2(fill_seg_indexes, start_pt_index, start_pt_index + 2*(l-1));

  // allocate entries in the dynbufs
  float *dpoints_ptr = dt_masks_dynbuf_reserve_n(dpoints, 2*(l-1));
  float *dborder_ptr = dborder ? dt_masks_dynbuf_reserve_n(dborder, 2*(l-1)) : NULL;
  // and fill them in: the same center pos for each point in dpoints,
  //  and the corresponding border point at successive angular
  //  positions for dborder
  if(dpoints_ptr)
  {
    for(int i = 1; i < l; i++)
    {
      *dpoints_ptr++ = cmax[0];
      *dpoints_ptr++ = cmax[1];
      if(dborder_ptr)
      {
        *dborder_ptr++ = cmax[0] + rr * cosf(aa);
        *dborder_ptr++ = cmax[1] + rr * sinf(aa);
      }
      rr += incrr;
      aa += incra;
    }
  }
}

static inline
float _smoothstep(const float p1, const float p2, const float t)
{
  return p1 + (p2 - p1) * t * t * (3.0 - 2.0 * t);
}

/** recursive function to get all points of the path AND all point of the border */
/** the function take care to avoid big gaps between points */
static void _path_points_recurs(float *p1,
                                float *p2,
                                const double tmin,
                                const double tmax,
                                float *path_min,
                                float *path_max,
                                float *border_min,
                                float *border_max,
                                float *rpath,
                                float *rborder,
                                dt_masks_dynbuf_t *dpoints,
                                dt_masks_dynbuf_t *dborder,
                                const int withborder)
{
  // we calculate points if needed
  // Caveat: When the border distance changes by a lot, the resulting border
  //         that is offset from the bezier curve can make strange bends.
  if(path_min[0] == DT_INVALID_COORDINATE)
  {
    _path_border_get_XY(p1, p2, tmin,
                        _smoothstep(p1[4], p2[4], tmin),
                        path_min, path_min + 1,
                        border_min, border_min + 1);
  }
  if(path_max[0] == DT_INVALID_COORDINATE)
  {
    _path_border_get_XY(p1, p2, tmax,
                        _smoothstep(p1[4], p2[4], tmax),
                        path_max, path_max + 1,
                        border_max, border_max + 1);
  }
  // are the points near ?
  if((tmax - tmin < 0.0001)
     || ((int)path_min[0] - (int)path_max[0] < 1
         && (int)path_min[0] - (int)path_max[0] > -1
         && (int)path_min[1] - (int)path_max[1] < 1
         && (int)path_min[1] - (int)path_max[1] > -1
         && (!withborder
             || ((int)border_min[0] - (int)border_max[0] < 1
                 && (int)border_min[0] - (int)border_max[0] > -1
                 && (int)border_min[1] - (int)border_max[1] < 1
                 && (int)border_min[1] - (int)border_max[1] > -1))))
  {
    dt_masks_dynbuf_add_2(dpoints, path_max[0], path_max[1]);
    rpath[0] = path_max[0];
    rpath[1] = path_max[1];

    if(withborder)
    {
      dt_masks_dynbuf_add_2(dborder, border_max[0], border_max[1]);
      rborder[0] = border_max[0];
      rborder[1] = border_max[1];
    }
    return;
  }

  // we split in two part
  double tx = (tmin + tmax) / 2.0;
  float c[2] = { DT_INVALID_COORDINATE, DT_INVALID_COORDINATE };
  float b[2] = { DT_INVALID_COORDINATE, DT_INVALID_COORDINATE };
  float rc[2] = { 0 }, rb[2] = { 0 };
  _path_points_recurs(p1, p2, tmin, tx, path_min, c, border_min, b, rc, rb,
                      dpoints, dborder, withborder);
  _path_points_recurs(p1, p2, tx, tmax, rc, path_max, rb,
                      border_max, rpath, rborder, dpoints, dborder, withborder);
}


static inline
float _dist_squared_2d(const float x1, const float y1, const float x2, const float y2)
{
  return (x1 - x2) * (x1 - x2) + (y1 - y2) * (y1 - y2);
}

/* Border point indexes are in range [min, max), indexes >= max are
   wrapped around */
static inline
int _border_index_wrap_around(const int min, const int max, const int idx)
{
  return ((idx - min) % (max - min)) + min;
}

/* Bring border point indexes into a consistent order for comparison,
   despite the wrap-around. */
static inline
int _border_index_order(const int index, const int wrap_index, const int offset)
{
  return index >= wrap_index ? index : index + offset;
}

/**
 * Part of intersection point optimization.
 * Check if one of the neighbors of idx_target is closer to idx_source
 * than idx_target itself.
 *
 * @param border array of points which make up the border
 * @param border_first start index of the border
 * @param border_last end index of the border
 * @param idx_fixed index of the fixed point
 * @param idx_optimize index of the point to optimize
 *
 * @return index of the point in the border which is closer to idx_fixed
 *
 * This function does not optimize across border_wrap.
 */
static inline
int _find_closer_point(const float* const border,
                       const int border_first,
                       const int border_last,
                       const int idx_fixed,
                       const int idx_optimize)
{
  float min_dist = _dist_squared_2d(border[idx_fixed * 2], border[idx_fixed * 2 + 1],
                                   border[idx_optimize * 2], border[idx_optimize * 2 + 1]);
  int min_idx = idx_optimize;

  int neighbors[] = { _border_index_wrap_around(border_first, border_last, idx_optimize - 1),
                      _border_index_wrap_around(border_first, border_last, idx_optimize + 1) };

  for(int i = 0; i < 2; i++)
  {
    const float dist = _dist_squared_2d(border[neighbors[i] * 2], border[neighbors[i] * 2 + 1],
                                  border[idx_fixed * 2], border[idx_fixed * 2 + 1]);
    if(dist < min_dist)
    {
      min_dist = dist;
      min_idx = neighbors[i];
    }
  }

  return min_idx;
}


/**
 * Optimize to find closer intersection points.
 *
 * Does not optimize acress border_wrap.
 * Preserves bounds on both sides, so the order of intersections in
 * find_intersection will not be messed up.
 *
 * @param border the border array
 * @param border_first the first point index in the border array
 * @param border_wrap the rightmost point in the shape (start of find_intersection)
 * @param border_last the last index in the border array
 * @param idx1 a pointer to the index of the first intersection point
 * @param idx2 a pointer to the index of the second intersection point
 * @param idx1_min_ord the ordered minimum index for the first intersection point
 * @param idx1_max_ord the ordered maximum index for the first intersection point
 * @param idx2_min_ord the ordered minimum index for the second intersection point
 * @param idx2_max_ord the ordered maximum index for the second intersection point
 */
static void _optimize_intersection_points(const float* const border,
                                          const int border_first,
                                          const int border_wrap,
                                          const int border_last,
                                          int *idx1,
                                          int *idx2,
                                          const int idx1_min_ord,
                                          const int idx1_max_ord,
                                          const int idx2_min_ord,
                                          const int idx2_max_ord)
{
  const int MAX_ITER = 20;
  int iter = 0;
  int new_idx1, new_idx2, new_idx1_ord, new_idx2_ord;
  gboolean idx1_updated;

  const int nb_border_p = border_last - border_first;

  // idx1, idx2 may have been wrapped around, ensure correct order
  const int idx1_ord = _border_index_order(*idx1, border_wrap, nb_border_p);
  const int idx2_ord = _border_index_order(*idx2, border_wrap, nb_border_p);

  // Don't optimize segments that are very short.
  // Also make sure the resulting intersection is not length <= 0.
  // (We move at most by 1 point per iteration on each side.)
  if(idx1_ord + 2 * (MAX_ITER + 1) > idx2_ord) return;

  // In the optimization loop, we take turns, trying to move point 1
  // and then point 2. We stop, if we make no progress during an
  // iteration, or when we have reached MAX_ITER.
  while(iter < MAX_ITER)
  {

    // Optimize point 1
    new_idx1 = _find_closer_point(border, border_first, border_last, *idx2, *idx1);

    if((*idx1 >= border_wrap) != (new_idx1 >= border_wrap))
    {
      new_idx1 = *idx1; // revert, don't move a point across border_wrap
    }

    new_idx1_ord = _border_index_order(new_idx1, border_wrap, nb_border_p);
    if((new_idx1_ord < idx1_min_ord) || (new_idx1_ord > idx1_max_ord))
    {
      new_idx1 = *idx1; // revert, don't move a point out of bounds
    }

    if(new_idx1 != *idx1)
    {
      *idx1 = new_idx1;
      idx1_updated = TRUE;
    }
    else
    {
      idx1_updated = FALSE;
    }

    // Optimize point 2
    new_idx2 = _find_closer_point(border, border_first, border_last, *idx1, *idx2);

    if((*idx2 >= border_wrap) != (new_idx2 >= border_wrap))
    {
      new_idx2 = *idx2; // revert, don't move a point across border_wrap
    }

    new_idx2_ord = _border_index_order(new_idx2, border_wrap, nb_border_p);
    if((new_idx2_ord < idx2_min_ord) || (new_idx2_ord > idx2_max_ord))
    {
      new_idx2 = *idx2; // revert, don't move a point out of bounds
    }

    if(new_idx2 != *idx2)
    {
      *idx2 = new_idx2;
    }
    else
    {
      if(!idx1_updated) break; // Optimization tried both sides and did not find an improvement.
    };

    iter++;
  }
}


/**
 * In general we don't want to cut out intersecting segments that
 * go "outside" of the shape, only loops that go "inside". We test
 * for this by making sure that the segment does not contain the
 * index of any extremum.
 * However the circles created by _path_points_fill_border_gaps
 * may weirdly loop around concave control points, so we make an
 * exception and cut them, even if they contain an extremum.
 *
 * @param seg_start the start of the potential segment to cut
 * @param seg_end the end of the segment
 * @param extrema_ord the 4 extrema of the shape in order
 * @param gap_fill_segments filler segments that can be cut,
 *                          even if containing extrema
 *
 * @return true if the segment can be cut out
 */
static gboolean _check_cutable(const int seg_start,
                               const int seg_end,
                               const int* const extrema_ord,
                               const dt_masks_intbuf_t* const gap_fill_segments)
{

  // Relative amount of fill points that make it acceptable
  // to cut out the segment. This parameter can be tweaked.
  const float FILL_POINT_CUT_RATIO = 0.5f;
  const float seg_len = seg_end - seg_start;
  float fill_len = 0.0f;

  for(int i=0; i < gap_fill_segments->pos; i+=2)
  {
    const int fill_start = gap_fill_segments->buffer[i];
    const int fill_end   = gap_fill_segments->buffer[i+1];

    if(fill_end >= seg_start && fill_start <= seg_end)
    {
      fill_len += MIN(seg_end, fill_end) - MAX(seg_start, fill_start);
    }
  }
  if((fill_len / seg_len) > FILL_POINT_CUT_RATIO)
  {
    return TRUE;
  }

  // This is not a segment that mostly consists of fill points, but it
  // can still be cut, if it does not contain an extremum.
  for(int i=0; i<4; i++)
  {
    if(seg_start < extrema_ord[i] && extrema_ord[i] < seg_end)
    {
      return FALSE;
    }
  }

  return TRUE;
}


/**
 * Each corner has two bezier controls, so the total is 3*nb_point
 */
static inline int _nb_wctrl_points(const int nb_point)
{
  return nb_point * 3;
}

/**
 * Find all self-intersections in a path.
 *
 * \param[in,out] inter intersections as pairs of (start, end) indexes into "border"
 * \param[in] gap_fill_segments indexes of filler arcs (start,end)
 * \param[in] nb_corners number of corners
 * \param[in] border shape border, control points first, then all points
 * \param[in] border_len number of points in "border"
 *
 * \return number of self-intersections found
 */
static int _path_find_self_intersection(dt_masks_dynbuf_t *inter,
                                        const dt_masks_intbuf_t* const gap_fill_segments,
                                        const int nb_corners,
                                        float* const border,
                                        const int border_len)
{
  if(nb_corners == 0 || border_len == 0) return 0;

  int inter_count = 0;

  const int border_first = _nb_wctrl_points(nb_corners); // index of the first non-control point
  const int nb_border_p = border_len - border_first;     // number of bp without control points

  // an invalid sample takes the place of the one before it, which for
  // the first sample is the last valid one
  int last_valid = border_len - 1;
  while(last_valid >= border_first
        && (border[last_valid * 2] == DT_INVALID_COORDINATE
            || border[last_valid * 2 + 1] == DT_INVALID_COORDINATE))
    last_valid--;
  if(last_valid < border_first) return 0;

  // we search extrema of the shape in x and y
  int xmin = INT_MAX, xmax = INT_MIN, ymin = INT_MAX, ymax = INT_MIN;
  int posextr[4] = { -1 }; // xmin,xmax,ymin,ymax
  for(int i = border_first; i < border_len; i++)
  {
    if((border[i * 2] == DT_INVALID_COORDINATE) || (border[i * 2 + 1] == DT_INVALID_COORDINATE))
    {
      const int src = i > border_first ? i - 1 : last_valid;
      border[i * 2] = border[src * 2];
      border[i * 2 + 1] = border[src * 2 + 1];
    }
    if(xmin > border[i * 2])
    {
      xmin = border[i * 2];
      posextr[0] = i;
    }
    if(xmax < border[i * 2])
    {
      xmax = border[i * 2];
      posextr[1] = i;
    }
    if(ymin > border[i * 2 + 1])
    {
      ymin = border[i * 2 + 1];
      posextr[2] = i;
    }
    if(ymax < border[i * 2 + 1])
    {
      ymax = border[i * 2 + 1];
      posextr[3] = i;
    }
  }

  // posextr[1] will be our loop start, we go from [posextr[1] to border_len) and
  // then from [border_first to posextr[1]). This makes comparing the order
  // of indexes difficult, since there is a wrap-around in the middle.
  // This is solved by introducing "_ord" variants of variables. The new
  // index range is [posextr[1] to posextr[1] + nb_border_p).
  int posextr_ord[4];
  for(int i = 0; i < 4; i++)
  {
    posextr_ord[i] = _border_index_order(posextr[i], posextr[1], nb_border_p);
  }

  const int border_last_ord = posextr_ord[1] + nb_border_p - 1;

  // *binter is a bitmap that can fit the the shape and stores ome
  // index of a point from *border per pixel. It is used to find pixels
  // that are visited twice => self-intersections.
  xmin -= 1, ymin -= 1;
  xmax += 1, ymax += 1;
  const int hb = ymax - ymin;
  const int wb = xmax - xmin;

  const size_t ss = (size_t)hb * wb;
  if(ss < 10 || hb < 0 || wb < 0) return 0;

  int *binter = dt_alloc_align_int(ss);
  if(binter == NULL) return 0;
  memset(binter, 0, sizeof(int) * ss);

  // Buffer for extra points to fill gaps between points in *border
  dt_masks_dynbuf_t *extra = dt_masks_dynbuf_init(100000, "path extra");
  if(extra == NULL)
  {
    dt_free_align(binter);
    return 0;
  }

  // We'll iterate through all border points, but we can't start at
  // border[border_first] because it may be in a self-intersected
  // section so we choose a point where we are sure there's no intersection:
  // one from border shape extrema (here x_max).
  // the border is closed: the last sample comes before the first one
  const int prev = posextr[1] > border_first ? posextr[1] - 1 : border_len - 1;
  int lastx = border[prev * 2];
  int lasty = border[prev * 2 + 1];

  for(int ii = border_first; ii < border_len; ii++)
  {
    // we want to loop from one border extremity
    // i: [posextr[1]...border_len) ... [border_first...posextr[1])
    int i = ii - border_first + posextr[1];
    if(i >= border_len) i = i - nb_border_p;

    if(inter_count >= nb_corners * 4) break;

    // we want to be sure everything is continuous
    _path_fill_gaps(lastx, lasty, border[i * 2], border[i * 2 + 1], extra);

    // extra represent all the points between the last one and the current one
    // for all the points in extra, we'll check for self-intersection
    // and "register" them in binter
    for(int j = dt_masks_dynbuf_position(extra) / 2 - 1; j >= 0; j--)
    {
      const int xx = (dt_masks_dynbuf_buffer(extra))[j * 2];
      const int yy = (dt_masks_dynbuf_buffer(extra))[j * 2 + 1];

      // check x and y: the pixel index alone can wrap into another row
      if(xx < xmin || xx >= xmax || yy < ymin || yy >= ymax)
      {
        dt_masks_dynbuf_free(extra);
        dt_free_align(binter);
        return 0;
      }
      const int pixel = (yy - ymin) * wb + (xx - xmin);
      if((xx == lastx && yy == lasty))
      {
        // we haven't move from last pixel.
        // this is not a real self-interesection, so we just update binter
        binter[pixel] = i;
        continue;
      }
      lastx = xx;
      lasty = yy;

      // we check also 2 points around to be sure catching intersection
      int v[3] = { 0 };
      v[0] = binter[pixel];
      if(xx > xmin) v[1] = binter[pixel - 1];
      if(yy > ymin) v[2] = binter[pixel - wb];

      for(int k = 0; k < 3; k++)
      {

        // Check if we have moved on from the last point
        if(v[k] == i || v[k] == i - 1) continue;

        if(v[k] == 0)
        {
          // there wasn't anything "registered" at this place in binter yet
          // we do it now
          binter[pixel] = i;
          continue;
        }

        // there's already a border point "registered" at this
        // coordinate.  so we've potentially found a
        // self-intersection portion between v[k] and i
        const int curr_start = v[k];
        const int curr_end = i;

        const int curr_start_ord = _border_index_order(curr_start, posextr[1], nb_border_p);
        const int curr_end_ord = _border_index_order(curr_end, posextr[1], nb_border_p);

        assert(curr_start != curr_end);
        assert(curr_start_ord < curr_end_ord);

        if(_check_cutable(curr_start_ord, curr_end_ord, posextr_ord, gap_fill_segments))
        {
          // we have found a self-intersection portion, between curr_start
          // and curr_end and we are sure that this portion either doesn't
          // include one of the shape extrema or it is mostly a filler
          // segment.

          if(inter_count == 0)
          {
            // we have found the first self-intersection portion

            int opt_start = curr_start;
            int opt_end = curr_end;
            // Invariant limits to keep inter consistent
            // idx1_min_ord: posextr[1] - dummy, minimum ordered index
            // idx1_max_ord: border_last_ord - dummy, maximum ordered index
            // idx2_min_ord: posextr[1] - dummy, minimum ordered index
            // idx2_max_ord: curr_end_ord - don't go beyond the current loop index
            _optimize_intersection_points(border, border_first, posextr[1], border_len, &opt_start, &opt_end,
                                          posextr[1], border_last_ord, posextr[1], curr_end_ord);

            dt_masks_dynbuf_add_2(inter, opt_start, opt_end);
            inter_count++;
            continue;
          }

          // We want to check, if the new self-intersection partially
          // or fully overlaps with any previous one.
          int prev_start;
          int prev_end;
          int prev_start_ord;
          int prev_end_ord;

          // Loop over all previously found self-intersections
          int n;
          for(n = 0; n < inter_count; n++)
          {
            prev_start = dt_masks_dynbuf_get_absolute(inter, n * 2);
            prev_end = dt_masks_dynbuf_get_absolute(inter, n * 2 + 1);

            prev_start_ord = _border_index_order(prev_start, posextr[1], nb_border_p);
            prev_end_ord = _border_index_order(prev_end, posextr[1], nb_border_p);

            assert(prev_start_ord <= prev_end_ord);
            assert(prev_end_ord <= curr_end_ord);

            if(prev_start_ord <= curr_start_ord && curr_start_ord <= prev_end_ord)
            {
              // The new self-intersection starts in a previous self-intersection,
              // there is nothing to do (the start is on a segment that does not exist,
              // so it makes no sense to cut).
              break;
            }
            if(curr_start_ord < prev_start_ord && prev_end_ord < curr_end_ord)
            {
              // The new self-intersection fully contains an old one.

              // Update the old intersection.
              // All further known intersecting segments also have to be contained
              // in this updated one.
              // Look at a segment "later" that is in the list after "prev".
              // - curr_start < prev_start < prev_end < curr_end
              // - Segment ends are monotonus: prev_end < later_end < curr_end
              // Cases for later_start:
              // if later_start < prev_start => later fully contains prev, so
              //                                prev would have been updated already
              // else "later" is contained in "curr".
              dt_masks_dynbuf_reset_position(inter, n * 2);
              inter_count = n + 1;

              int opt_start = curr_start;
              int opt_end = curr_end;

              // Invariant limits to keep inter consistent
              // idx1_min_ord: posextr[1] - dummy, minimum ordered index
              // idx1_max_ord: prev_start_ord - preserve "curr_start_ord < prev_start_ord"
              // idx2_min_ord: prev_end_ord - preserve "prev_end_ord < curr_end_ord"
              // idx2_max_ord: curr_end_ord - don't go beyond the current loop index
              _optimize_intersection_points(border, border_first, posextr[1], border_len, &opt_start, &opt_end,
                                            posextr[1], prev_start_ord, prev_end_ord, curr_end_ord);

              dt_masks_dynbuf_add_2(inter, opt_start, opt_end);

              break;
            }
          }

          if(n == inter_count // for loop did not exit with break
             && prev_end_ord < curr_start_ord)
          {
            // We have a new self-intersection that does not overlap the last one.

            int opt_start = curr_start;
            int opt_end = curr_end;

            // Invariant limits to keep inter consistent
            // idx1_min_ord: prev_end_ord - preserve "prev_end_ord < curr_start_ord"
            // idx1_max_ord: border_last_ord - dummy, maximum ordered index
            // idx2_min_ord: posextr[1] - dummy, minimum ordered index
            // idx2_max_ord: curr_end_ord - don't go beyond the current loop index
            _optimize_intersection_points(border, border_first, posextr[1], border_len, &opt_start, &opt_end,
                                          prev_end_ord, border_last_ord, posextr[1], curr_end_ord);

            dt_masks_dynbuf_add_2(inter, opt_start, opt_end);

            inter_count++;
          }
        }
      }
    }
  }

  dt_masks_dynbuf_free(extra);
  dt_free_align(binter);

  // and we return the number of self-intersection found
  return inter_count;
}

/** get all points of the path and the border */
/** this take care of gaps and self-intersection and iop distortions */
static int _path_get_pts_border(dt_develop_t *dev,
                                dt_masks_form_t *form,
                                const int iop_order,
                                const int transf_direction,
                                dt_dev_pixelpipe_t *pipe,
                                float **points,
                                int *points_count,
                                float **border,
                                int *border_count,
                                const gboolean source)
{
  double start2 = dt_get_debug_wtime();

  const float wd = pipe->iwidth, ht = pipe->iheight;
  const guint nb = g_list_length(form->points);

  dt_masks_dynbuf_t *dpoints = NULL, *dborder = NULL, *intersections = NULL;
  dt_masks_intbuf_t *gap_fill_segs = NULL;

  *points = NULL;
  *points_count = 0;
  if(border) *border = NULL;
  if(border) *border_count = 0;

  dpoints = dt_masks_dynbuf_init(1000000, "path dpoints");
  if(dpoints == NULL) return 0;

  if(border)
  {
    dborder = dt_masks_dynbuf_init(1000000, "path dborder");
    if(dborder == NULL)
    {
      dt_masks_dynbuf_free(dpoints);
      return 0;
    }
  }

  intersections = dt_masks_dynbuf_init(10 * MAX(nb, 1), "path intersections");
  gap_fill_segs = dt_masks_intbuf_init(10 * MAX(nb, 1), "path gap_fill_segs");

  if(intersections == NULL || gap_fill_segs == NULL)
  {
    dt_masks_dynbuf_free(dpoints);
    dt_masks_dynbuf_free(dborder);

    if(intersections) dt_masks_dynbuf_free(intersections);
    if(gap_fill_segs) dt_masks_intbuf_free(gap_fill_segs);
    return 0;
  }

  // we store all points
  float dx = 0.0f, dy = 0.0f;

  if(source && nb > 0 && transf_direction != DT_DEV_TRANSFORM_DIR_ALL)
  {
    dt_masks_point_path_t *pt = form->points->data;
    dx = (pt->corner[0] - form->source[0]) * wd;
    dy = (pt->corner[1] - form->source[1]) * ht;
  }
  for(const GList *l = form->points; l; l = g_list_next(l))
  {
    const dt_masks_point_path_t *const pt = l->data;
    float *const buf = dt_masks_dynbuf_reserve_n(dpoints, 6);
    if(buf)
    {
      buf[0] = pt->ctrl1[0] * wd - dx;
      buf[1] = pt->ctrl1[1] * ht - dy;
      buf[2] = pt->corner[0] * wd - dx;
      buf[3] = pt->corner[1] * ht - dy;
      buf[4] = pt->ctrl2[0] * wd - dx;
      buf[5] = pt->ctrl2[1] * ht - dy;
    }
  }
  // for the border, we store value too
  if(dborder)
  {
    dt_masks_dynbuf_add_zeros(dborder, 6 * nb);  // need six zeros for each border point
  }

  // smoothed unit tangent per corner (chord across +/- N neighbours),
  // consumed by _path_border_get_XY. decouples the feather from local
  // per-node tangent noise on dense (AI-generated) paths. sparse masks
  // skip it to preserve manual geometry
  float *smoothed_tangents = NULL;
  if(nb >= 30)
  {
    smoothed_tangents = dt_alloc_align_float(2 * nb);
    if(smoothed_tangents)
    {
      float *corner_xy = dt_alloc_align_float(2 * nb);
      if(corner_xy)
      {
        int i = 0;
        for(const GList *l = form->points; l; l = g_list_next(l), i++)
        {
          const dt_masks_point_path_t *pt = l->data;
          corner_xy[i * 2]     = pt->corner[0] * wd - dx;
          corner_xy[i * 2 + 1] = pt->corner[1] * ht - dy;
        }
        const int N = MAX(1, (int)nb / 40);
        for(int k = 0; k < (int)nb; k++)
        {
          const int kp = (k - N + (int)nb) % (int)nb;
          const int kn = (k + N) % (int)nb;
          const float tx = corner_xy[kn * 2]     - corner_xy[kp * 2];
          const float ty = corner_xy[kn * 2 + 1] - corner_xy[kp * 2 + 1];
          const float len = dt_fast_hypotf(tx, ty);

          // the wide chord is only a valid tangent while it still points the
          // way the path locally runs. Across a spike or notch narrower than
          // 2N corners it spans the whole feature instead, and its normal
          // then falls on the inside of one flank, dragging the border into
          // the shape. Compare it with the immediate chord and drop it there;
          // the segment falls back to the exact derivative in
          // _path_border_get_XY, which is what happened before smoothing.
          const int kp1 = (k - 1 + (int)nb) % (int)nb;
          const int kn1 = (k + 1) % (int)nb;
          const float lx = corner_xy[kn1 * 2]     - corner_xy[kp1 * 2];
          const float ly = corner_xy[kn1 * 2 + 1] - corner_xy[kp1 * 2 + 1];
          const float llen = dt_fast_hypotf(lx, ly);
          const gboolean agrees = len > 0.0f && llen > 0.0f
            && (tx * lx + ty * ly) / (len * llen) >= 0.5f;  // within ~60 degrees

          if(agrees)
          {
            smoothed_tangents[k * 2]     = tx / len;
            smoothed_tangents[k * 2 + 1] = ty / len;
          }
          else
          {
            smoothed_tangents[k * 2]     = 0.0f;
            smoothed_tangents[k * 2 + 1] = 0.0f;
          }
        }
        dt_free_align(corner_xy);
      }
      else
      {
        dt_free_align(smoothed_tangents);
        smoothed_tangents = NULL;
      }
    }
  }

  float *border_init = dt_calloc_align_float((size_t)6 * nb);
  int cw = _path_is_clockwise(form);
  if(cw == 0) cw = -1;

  dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
           "[masks %s] path_points init took %0.04f sec", form->name,
           dt_get_lap_time(&start2));

  // we render all segments
  const GList *form_points = form->points;
  for(int k = 0; k < nb; k++)
  {
    const int pb = dborder ? dt_masks_dynbuf_position(dborder) : 0;
    border_init[k * 6 + 2] = -pb;
    // next, wrapping around if on last element
    const GList *pt2 = g_list_next_wraparound(form_points, form->points);
    const GList *pt3 = g_list_next_wraparound(pt2, form->points);
    // kth element of form->points
    dt_masks_point_path_t *point1 = form_points->data;
    dt_masks_point_path_t *point2 = pt2->data;
    dt_masks_point_path_t *point3 = pt3->data;
    const int k1 = k;
    const int k2 = (k + 1) % (int)nb;
    const int k3 = (k + 2) % (int)nb;
    float p1[7] = { point1->corner[0] * wd - dx,
                    point1->corner[1] * ht - dy,
                    point1->ctrl2[0] * wd - dx,
                    point1->ctrl2[1] * ht - dy,
                    cw * point1->border[1] * MIN(wd, ht),
                    smoothed_tangents ? smoothed_tangents[k1 * 2]     : 0.0f,
                    smoothed_tangents ? smoothed_tangents[k1 * 2 + 1] : 0.0f };
    float p2[7] = { point2->corner[0] * wd - dx,
                    point2->corner[1] * ht - dy,
                    point2->ctrl1[0] * wd - dx,
                    point2->ctrl1[1] * ht - dy,
                    cw * point2->border[0] * MIN(wd, ht),
                    smoothed_tangents ? smoothed_tangents[k2 * 2]     : 0.0f,
                    smoothed_tangents ? smoothed_tangents[k2 * 2 + 1] : 0.0f };
    float p3[7] = { point2->corner[0] * wd - dx,
                    point2->corner[1] * ht - dy,
                    point2->ctrl2[0] * wd - dx,
                    point2->ctrl2[1] * ht - dy,
                    cw * point2->border[1] * MIN(wd, ht),
                    smoothed_tangents ? smoothed_tangents[k2 * 2]     : 0.0f,
                    smoothed_tangents ? smoothed_tangents[k2 * 2 + 1] : 0.0f };
    float p4[7] = { point3->corner[0] * wd - dx,
                    point3->corner[1] * ht - dy,
                    point3->ctrl1[0] * wd - dx,
                    point3->ctrl1[1] * ht - dy,
                    cw * point3->border[0] * MIN(wd, ht),
                    smoothed_tangents ? smoothed_tangents[k3 * 2]     : 0.0f,
                    smoothed_tangents ? smoothed_tangents[k3 * 2 + 1] : 0.0f };

    // advance form_points for next iteration so that it tracks the
    // kth element of form->points
    form_points = g_list_next(form_points);

    // and we determine all points by recursion (to be sure the
    // distance between 2 points is <=1)
    float rc[2] = { 0 }, rb[2] = { 0 };
    float bmin[2] = { DT_INVALID_COORDINATE, DT_INVALID_COORDINATE };
    float bmax[2] = { DT_INVALID_COORDINATE, DT_INVALID_COORDINATE };
    float cmin[2] = { DT_INVALID_COORDINATE, DT_INVALID_COORDINATE };
    float cmax[2] = { DT_INVALID_COORDINATE, DT_INVALID_COORDINATE };

    _path_points_recurs(p1, p2, 0.0, 1.0, cmin, cmax, bmin, bmax,
                        rc, rb, dpoints, dborder, border && (nb >= 3));

    // we check gaps in the border (sharp edges)
    if(dborder && (fabs(dt_masks_dynbuf_get(dborder, -2) - rb[0]) > 1.0f
                   || fabs(dt_masks_dynbuf_get(dborder, -1) - rb[1]) > 1.0f))
    {
      bmin[0] = dt_masks_dynbuf_get(dborder, -2);
      bmin[1] = dt_masks_dynbuf_get(dborder, -1);
    }

    dt_masks_dynbuf_add_2(dpoints, rc[0], rc[1]);

    border_init[k * 6 + 4] = dborder ? -dt_masks_dynbuf_position(dborder) : 0;

    if(dborder)
    {
      if(rb[0] == DT_INVALID_COORDINATE)
      {
        if(dt_masks_dynbuf_get(dborder, - 2) == DT_INVALID_COORDINATE)
        {
          if(dt_masks_dynbuf_position(dborder) >= 6 * nb + 4)
          {
            dt_masks_dynbuf_set(dborder, -2, dt_masks_dynbuf_get(dborder, -4));
            dt_masks_dynbuf_set(dborder, -1, dt_masks_dynbuf_get(dborder, -3));
          }
          else
          {
            // the node header, not a sample, precedes the first segment's
            // only sample: use where the next segment's border starts
            float next_c[2], next_b[2];
            _path_border_get_XY(p3, p4, 0.00001f, p3[4], next_c, next_c + 1, next_b, next_b + 1);
            dt_masks_dynbuf_set(dborder, -2, next_b[0]);
            dt_masks_dynbuf_set(dborder, -1, next_b[1]);
          }
        }
        rb[0] = dt_masks_dynbuf_get(dborder, -2);
        rb[1] = dt_masks_dynbuf_get(dborder, -1);
      }
      dt_masks_dynbuf_add_2(dborder, rb[0], rb[1]);

      (dt_masks_dynbuf_buffer(dborder))[k * 6] =
        border_init[k * 6] = (dt_masks_dynbuf_buffer(dborder))[pb];
      (dt_masks_dynbuf_buffer(dborder))[k * 6 + 1] =
        border_init[k * 6 + 1] = (dt_masks_dynbuf_buffer(dborder))[pb + 1];
    }

    // we first want to be sure that there are no gaps in border
    if(dborder && nb >= 3)
    {
      // we get the next point (start of the next segment) t=0.00001f
      // to workaround rounding effects with full optimization that
      // result in bmax[0] NOT being set to DT_INVALID_COORDINATE when
      // t=0 and the two points in p3 are identical (as is the case on
      // a control node set to sharp corner)
      _path_border_get_XY(p3, p4, 0.00001f, p3[4], cmin, cmin + 1, bmax, bmax + 1);
      if(bmax[0] == DT_INVALID_COORDINATE)
      {
        _path_border_get_XY(p3, p4, 0.00001f, p3[4], cmin, cmin + 1, bmax, bmax + 1);
      }
      // the last segment closes on the border's first valid sample,
      // which is past the first segment when that one has zero length
      if(bmax[0] == DT_INVALID_COORDINATE && k == nb - 1)
      {
        const float *const db = dt_masks_dynbuf_buffer(dborder);
        for(size_t i = 6 * nb; i < dt_masks_dynbuf_position(dborder); i += 2)
        {
          if(db[i] != DT_INVALID_COORDINATE)
          {
            bmax[0] = db[i];
            bmax[1] = db[i + 1];
            break;
          }
        }
      }
      if(bmax[0] - rb[0] > 1
         || bmax[0] - rb[0] < -1
         || bmax[1] - rb[1] > 1
         || bmax[1] - rb[1] < -1)
      {

        _path_points_fill_border_gaps(rc, rb, bmax,
                                      dpoints, dborder, gap_fill_segs,
                                      _path_is_clockwise(form),
                                      smoothed_tangents != NULL);
      }
    }
  }

  *points_count = dt_masks_dynbuf_position(dpoints) / 2;
  *points = dt_masks_dynbuf_harvest(dpoints);
  dt_masks_dynbuf_free(dpoints);

  if(dborder)
  {
    *border_count = dt_masks_dynbuf_position(dborder) / 2;
    *border = dt_masks_dynbuf_harvest(dborder);
    dt_masks_dynbuf_free(dborder);
  }

  dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
           "[masks %s] path_points point recurs %0.04f sec",
           form->name, dt_get_lap_time(&start2));

  // we don't want the border to self-intersect
  int inter_count = 0;
  if(border)
  {

    inter_count = _path_find_self_intersection(intersections, gap_fill_segs, nb, *border, *border_count);

    // the search fills invalid samples in from valid ones. A border with
    // none, as when all nodes sit on one spot, goes onto the path, whose
    // samples match the border's one for one
    if(*points_count == *border_count)
    {
      for(int i = _nb_wctrl_points(nb); i < *border_count; i++)
      {
        if((*border)[i * 2] == DT_INVALID_COORDINATE)
        {
          (*border)[i * 2] = (*points)[i * 2];
          (*border)[i * 2 + 1] = (*points)[i * 2 + 1];
        }
      }
    }

    // a feather handle copied its segment's first sample before the
    // search filled the invalid ones in
    for(int k = 0; k < nb; k++)
    {
      if((*border)[k * 6] == DT_INVALID_COORDINATE)
      {
        const int pb = -border_init[k * 6 + 2];
        (*border)[k * 6] = (*border)[pb];
        (*border)[k * 6 + 1] = (*border)[pb + 1];
      }
    }

    dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
             "[masks %s] path_points self-intersect took %0.04f sec", form->name,
             dt_get_lap_time(&start2));
  }

  // and we transform them with all distorted modules
  if(source && transf_direction == DT_DEV_TRANSFORM_DIR_ALL)
  {
    // we transform with all distortion that happen *before* the module
    // so we have now the TARGET points in module input reference
    if(dt_dev_distort_transform_plus(dev, pipe, iop_order,
                                     DT_DEV_TRANSFORM_DIR_BACK_EXCL,
                                     *points, *points_count))
    {
      // now we move all the points by the shift
      // so we have now the SOURCE points in module input reference
      float pts[2] = { form->source[0] * wd, form->source[1] * ht };
      if(!dt_dev_distort_transform_plus(dev, pipe, iop_order,
                                        DT_DEV_TRANSFORM_DIR_BACK_EXCL, pts, 1))
        goto fail;

      dx = pts[0] - (*points)[2];
      dy = pts[1] - (*points)[3];
      float *const ptsbuf = DT_IS_ALIGNED(*points);

      DT_OMP_FOR(if(*points_count > 100))
      for(int i = 0; i < *points_count; i++)
      {
        ptsbuf[i * 2]     += dx;
        ptsbuf[i * 2 + 1] += dy;
      }

      // rotate the source outline by form->source[2] around its area centroid.
      // The centroid is rotation-invariant, so re-rotating (or rotating the
      // target, which the source geometry inherits) keeps the source in place;
      // retouch.c rotates the cloned/healed source around the centroid of the
      // rasterized mask, which approximates this outline centroid (they differ
      // only by the feather), so the overlay tracks the sampled region.
      if(!feqf(form->source[2], 0.0f, 0.01f))
      {
        // area centroid of the source = rotation pivot. The buffer starts with
        // nb*3 control-point entries (ctrl1/corner/ctrl2 per node) that are NOT
        // in boundary order, so only the dense outline that follows is a valid
        // polygon for the shoelace centroid.
        float cx = 0.0f, cy = 0.0f;
        const int off = _nb_wctrl_points(nb);
        if(*points_count - off >= 3)
          _path_centroid(&ptsbuf[off * 2], *points_count - off, 2, &cx, &cy);
        else
          _path_centroid(ptsbuf, *points_count, 2, &cx, &cy);

        const float rc = cosf(form->source[2]);
        const float rs = sinf(form->source[2]);

        DT_OMP_FOR(if(*points_count > 100))
        for(int i = 0; i < *points_count; i++)
        {
          const float rx = ptsbuf[i * 2]     - cx;
          const float ry = ptsbuf[i * 2 + 1] - cy;
          ptsbuf[i * 2]     = cx + rx * rc - ry * rs;
          ptsbuf[i * 2 + 1] = cy + rx * rs + ry * rc;
        }
      }

      // we apply the rest of the distortions (those after the module)
      // so we have now the SOURCE points in final image reference
      if(!dt_dev_distort_transform_plus(dev, pipe, iop_order,
                                        DT_DEV_TRANSFORM_DIR_FORW_INCL, *points,
                                        *points_count))
        goto fail;
    }

    dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
             "[masks %s] path_points end took %0.04f sec",
             form->name, dt_get_lap_time(&start2));

    dt_masks_dynbuf_free(intersections);
    dt_masks_intbuf_free(gap_fill_segs);

    dt_free_align(border_init);
    dt_free_align(smoothed_tangents);
    return 1;
  }
  // Note: the if(source) branch above always returns, so this is not really an else-if.
  if(dt_dev_distort_transform_plus(dev, pipe, iop_order, transf_direction,
                                        *points, *points_count))
  {
    if(!border
       || dt_dev_distort_transform_plus(dev, pipe, iop_order,
                                        transf_direction, *border, *border_count))
    {
      dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
               "[masks %s] path_points transform took %0.04f sec", form->name,
               dt_get_lap_time(&start2));

      if(border)
      {
        // we don't want to copy the falloff points
        for(int k = 0; k < nb; k++)
          for(int i = 2; i < 6; i++) (*border)[k * 6 + i] = border_init[k * 6 + i];

        // now we want to write the skipping zones
        for(int i = 0; i < inter_count; i++)
        {
          const int v = (dt_masks_dynbuf_buffer(intersections))[i * 2];
          const int w = (dt_masks_dynbuf_buffer(intersections))[ i * 2 + 1];
          if(v <= w)
          {
            (*border)[v * 2] = DT_INVALID_COORDINATE;
            (*border)[v * 2 + 1] = w;
          }
          else
          {
            if(w > _nb_wctrl_points(nb))
            {
              if(((*border)[nb * 6] == DT_INVALID_COORDINATE) && ((*border)[nb * 6 + 1] == DT_INVALID_COORDINATE))
                (*border)[nb * 6 + 1] = w;
              else if((*border)[nb * 6] == DT_INVALID_COORDINATE)
                (*border)[nb * 6 + 1] = MAX((*border)[nb * 6 + 1], w);
              else
                (*border)[nb * 6 + 1] = w;
              (*border)[nb * 6] = DT_INVALID_COORDINATE;
            }
            (*border)[v * 2] = DT_INVALID_COORDINATE;
            (*border)[v * 2 + 1] = DT_INVALID_COORDINATE;
          }
        }
      }

      dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
               "[masks %s] path_points end took %0.04f sec", form->name,
               dt_get_lap_time(&start2));

      dt_masks_dynbuf_free(intersections);
      dt_masks_intbuf_free(gap_fill_segs);
      dt_free_align(border_init);
      dt_free_align(smoothed_tangents);
      return 1;
    }
  }

  // if we failed, then free all and return
fail:
  dt_masks_dynbuf_free(intersections);
  dt_masks_intbuf_free(gap_fill_segs);
  dt_free_align(border_init);
  dt_free_align(smoothed_tangents);
  dt_free_align(*points);
  *points = NULL;
  *points_count = 0;
  if(border) dt_free_align(*border);
  if(border) *border = NULL;
  if(border) *border_count = 0;
  return 0;
}

/** get the distance between point (x,y) and the path */
static void _path_get_distance(const float x,
                               const float y,
                               const float as,
                               dt_masks_form_gui_t *gui,
                               const int index,
                               const int corner_count,
                               gboolean *inside,
                               gboolean *inside_border,
                               int *nearest,
                               gboolean *inside_source,
                               float *dist)
{
  // initialise returned values
  *inside_source = FALSE;
  *inside = FALSE;
  *inside_border = FALSE;
  *nearest = -1;
  *dist = FLT_MAX;

  if(!gui) return;

  dt_masks_form_gui_points_t *gpt = g_list_nth_data(gui->points, index);
  if(!gpt) return;

  // we first check if we are inside the source form
  if(dt_masks_point_in_form_exact(x, y, gpt->source, corner_count * 6, gpt->source_count))
  {
    *inside_source = TRUE;
    *inside = TRUE;

    float x_min = FLT_MAX, y_min = FLT_MAX;
    float x_max = FLT_MIN, y_max = FLT_MIN;

    for(int i = _nb_wctrl_points(corner_count); i < gpt->source_count; i++)
    {
      const float xx = gpt->source[i * 2];
      const float yy = gpt->source[i * 2 + 1];

      x_min = fminf(x_min, xx);
      x_max = fmaxf(x_max, xx);
      y_min = fminf(y_min, yy);
      y_max = fmaxf(y_max, yy);

      const float dd = sqf(xx - x) + sqf(yy - y);
      *dist = fminf(*dist, dd);
    }

    const float cx = x - (x_min + (x_max - x_min) / 2.0f);
    const float cy = y - (y_min + (y_max - y_min) / 2.0f);
    const float dd = sqf(cx) + sqf(cy);
    *dist = fminf(*dist, dd);

    return;
  }

  // we check if it's inside borders
  if(!dt_masks_point_in_form_near(x, y, gpt->border,
                                  _nb_wctrl_points(corner_count), gpt->border_count,
                                  as, nearest))
  {
    if(*nearest != -1)
    {
      *inside_border = TRUE;
    }
    else
    {
      // the ray cast misses a node inside a border loop left uncut around
      // a sharp inward corner: test the nodes and feather handles as
      // _path_events_mouse_moved() does, so they can still be grabbed
      if(gpt->points_count >= _nb_wctrl_points(corner_count)
         && gpt->border_count >= _nb_wctrl_points(corner_count))
      {
        for(int k = 0; k < corner_count; k++)
        {
          const float *const corner = &gpt->points[k * 6 + 2];
          const float *const handle = &gpt->border[k * 6];
          if((fabsf(x - corner[0]) < as && fabsf(y - corner[1]) < as)
             || (fabsf(x - handle[0]) < as && fabsf(y - handle[1]) < as))
          {
            *nearest = k;
            *dist = fminf(sqf(x - corner[0]) + sqf(y - corner[1]),
                          sqf(x - handle[0]) + sqf(y - handle[1]));
            return;
          }
        }
      }
      return;
    }
  }
  else
    *inside_border = TRUE;

  *inside = TRUE;

  // and we check if it's inside form
  if(gpt->points_count > 2 + _nb_wctrl_points(corner_count))
  {
    const float as2 = sqf(as);
    int current_seg = 1;

    float x_min = FLT_MAX, y_min = FLT_MAX;
    float x_max = FLT_MIN, y_max = FLT_MIN;

    for(int i = _nb_wctrl_points(corner_count); i < gpt->points_count; i++)
    {
      //if we need to jump to skip points (in case of deleted point,
      //because of self-intersection)
      if(gpt->points[i * 2] == DT_INVALID_COORDINATE)
      {
        if(gpt->points[i * 2 + 1] == DT_INVALID_COORDINATE)
          break;
        i = (int)gpt->points[i * 2 + 1] - 1;
        continue;
      }
      // do we change of path segment ?
      if(gpt->points[i * 2 + 1] == gpt->points[current_seg * 6 + 3]
         && gpt->points[i * 2] == gpt->points[current_seg * 6 + 2])
      {
        current_seg = (current_seg + 1) % corner_count;
      }
      //distance from tested point to current form point
      const float xx = gpt->points[i * 2];
      const float yy = gpt->points[i * 2 + 1];

      x_min = fminf(x_min, xx);
      x_max = fmaxf(x_max, xx);
      y_min = fminf(y_min, yy);
      y_max = fmaxf(y_max, yy);

      const float dd = sqf(xx - x) + sqf(yy - y);
      *dist = fminf(*dist, dd);

      if(dd < as2)
      {
        if(current_seg == 0)
          *nearest = corner_count - 1;
        else
          *nearest = current_seg - 1;
      }
    }

    const float cx = x - (x_min + (x_max - x_min) / 2.0f);
    const float cy = y - (y_min + (y_max - y_min) / 2.0f);
    const float dd = sqf(cx) + sqf(cy);
    *dist = fminf(*dist, dd);
  }
}

static int _path_get_points_border(dt_develop_t *dev,
                                   dt_masks_form_t *form,
                                   float **points,
                                   int *points_count,
                                   float **border,
                                   int *border_count,
                                   const int source,
                                   const dt_iop_module_t *module)
{
  if(source && !module) return 0;
  const int ioporder = (module) ? module->iop_order : 0;
  return _path_get_pts_border(dev, form, ioporder,
                              DT_DEV_TRANSFORM_DIR_ALL, dev->preview_pipe, points,
                              points_count, border, border_count, source);
}

static GList *_copy_points(const GList *points)
{
  GList *copy = NULL;
  for(const GList *l = points; l; l = g_list_next(l))
  {
    dt_masks_point_path_t *pt = malloc(sizeof(dt_masks_point_path_t));
    memcpy(pt, l->data, sizeof(dt_masks_point_path_t));
    copy = g_list_prepend(copy, pt);
  }
  return g_list_reverse(copy);
}

static gboolean _points_equal(const GList *a, const GList *b)
{
  for(; a && b; a = g_list_next(a), b = g_list_next(b))
    if(memcmp(a->data, b->data, sizeof(dt_masks_point_path_t))) return FALSE;
  return !a && !b;
}

static _resize_baseline_t *_resize_baseline_new(const GList *points)
{
  _resize_baseline_t *baseline = g_new(_resize_baseline_t, 1);
  baseline->refs = 1;
  baseline->points = _copy_points(points);
  return baseline;
}

static void _resize_baseline_unref(_resize_baseline_t *baseline)
{
  if(!g_atomic_int_dec_and_test(&baseline->refs)) return;
  g_list_free_full(baseline->points, free);
  g_free(baseline);
}

_resize_snapshot_t *dt_masks_path_resize_snapshot_ref(_resize_snapshot_t *snapshot)
{
  if(snapshot) g_atomic_int_inc(&snapshot->refs);
  return snapshot;
}

void dt_masks_path_resize_snapshot_unref(_resize_snapshot_t *snapshot)
{
  if(!snapshot || !g_atomic_int_dec_and_test(&snapshot->refs)) return;
  _resize_baseline_unref(snapshot->baseline);
  g_list_free_full(snapshot->displayed, free);
  g_free(snapshot);
}

static void _resize_snapshot_replace(dt_masks_form_t *form,
                                      _resize_baseline_t *baseline,
                                      const float offset_px)
{
  _resize_snapshot_t *snapshot = g_new(_resize_snapshot_t, 1);
  snapshot->refs = 1;
  snapshot->displayed = _copy_points(form->points);
  snapshot->offset_px = offset_px;
  if(baseline)
  {
    g_atomic_int_inc(&baseline->refs);
    snapshot->baseline = baseline;
  }
  else
    snapshot->baseline = _resize_baseline_new(form->points);

  dt_masks_path_resize_snapshot_unref(form->path_resize);
  form->path_resize = snapshot;
}

void dt_masks_path_resize_restore(dt_masks_form_t *form, const dt_masks_form_t *saved)
{
  if(!saved || !saved->path_resize || form->type != saved->type
     || !_points_equal(form->points, saved->path_resize->displayed))
    return;

  _resize_snapshot_t *snapshot = dt_masks_path_resize_snapshot_ref(saved->path_resize);
  dt_masks_path_resize_snapshot_unref(form->path_resize);
  form->path_resize = snapshot;
}

static gboolean _resize_matches(const dt_masks_form_t *form)
{
  return form->path_resize && _points_equal(form->points, form->path_resize->displayed);
}

static gboolean _resize_snapshots_equal(const _resize_snapshot_t *a,
                                       const _resize_snapshot_t *b)
{
  return a == b || (a && b && a->offset_px == b->offset_px
                    && (a->baseline == b->baseline
                        || _points_equal(a->baseline->points, b->baseline->points)));
}

static gboolean _same_resize_outline(const dt_masks_form_t *form, const dt_masks_form_t *saved)
{
  return saved && form->formid == saved->formid && form->type == saved->type
    && _points_equal(form->points, saved->points);
}

void dt_masks_path_resize_restore_unchanged(dt_masks_form_t *form,
                                           const dt_masks_form_t *active,
                                           const GPtrArray *versions)
{
  if(_same_resize_outline(form, active))
  {
    dt_masks_path_resize_restore(form, active);
    return;
  }
  if(!versions) return;

  const dt_masks_form_t *match = NULL;
  const _resize_snapshot_t *snapshot = NULL;
  for(guint i = 0; i < versions->len; i++)
  {
    const dt_masks_form_t *saved = g_ptr_array_index(versions, i);
    if(!_same_resize_outline(form, saved)) continue;
    const _resize_snapshot_t *candidate = _resize_matches(saved) ? saved->path_resize : NULL;
    // the same outline can have a different baseline in another history step
    if(match && !_resize_snapshots_equal(candidate, snapshot)) return;
    match = saved;
    snapshot = candidate;
  }
  dt_masks_path_resize_restore(form, match);
}

static void _resize_result_free(gpointer data)
{
  g_list_free_full(data, free);
}

static void _resize_state_free(gpointer data)
{
  _resize_state_t *st = data;
  g_hash_table_destroy(st->results);
  free(st);
}

static _resize_state_t *_resize_state_find(const dt_masks_form_t *form)
{
  _resize_state_t *st = _resize_states
    ? g_hash_table_lookup(_resize_states, GINT_TO_POINTER(form->formid)) : NULL;
  return st && st->owner == form ? st : NULL;
}

static void _resize_state_invalidate(dt_masks_form_t *form)
{
  if(_resize_state_find(form))
    g_hash_table_remove(_resize_states, GINT_TO_POINTER(form->formid));
  dt_masks_path_resize_snapshot_unref(form->path_resize);
  form->path_resize = NULL;
}

static void _translate_points(const GList *points, const float dx, const float dy)
{
  for(const GList *l = points; l; l = g_list_next(l))
  {
    dt_masks_point_path_t *pt = l->data;
    pt->corner[0] += dx;
    pt->corner[1] += dy;
    pt->ctrl1[0] += dx;
    pt->ctrl1[1] += dy;
    pt->ctrl2[0] += dx;
    pt->ctrl2[1] += dy;
  }
}

void dt_masks_path_translate(dt_masks_form_t *form, const float dx, const float dy)
{
  if(dx == 0.0f && dy == 0.0f) return;
  if(form->path_resize && !_resize_matches(form))
    _resize_state_invalidate(form);

  _translate_points(form->points, dx, dy);
  if(!form->path_resize) return;

  _resize_baseline_t *baseline = _resize_baseline_new(form->path_resize->baseline->points);
  _translate_points(baseline->points, dx, dy);
  _resize_snapshot_replace(form, baseline, form->path_resize->offset_px);
  _resize_baseline_unref(baseline);

  _resize_state_t *st = _resize_state_find(form);
  if(!st) return;
  st->revision = ++_resize_revision;
  GHashTableIter it;
  gpointer shape;
  g_hash_table_iter_init(&it, st->results);
  while(g_hash_table_iter_next(&it, NULL, &shape))
    _translate_points(shape, dx, dy);
}

// The settings a morph depends on, so that a cached result made under others is
// not handed back after the user changed them.
static guint _resize_settings(void)
{
  guint h = g_str_hash(dt_conf_get_string_const("masks/path_resize_resolution"));
  h = h * 31 + g_str_hash(dt_conf_get_string_const("masks/path_resize_curve_smoothing"));
  return h;
}

static _resize_state_t *_resize_state_get(dt_masks_form_t *form)
{
  if(!_resize_matches(form))
  {
    _resize_state_invalidate(form);
    _resize_snapshot_replace(form, NULL, 0.0f);
  }

  const guint settings = _resize_settings();
  _resize_state_t *st = _resize_state_find(form);
  if(!st)
  {
    if(!_resize_states)
      _resize_states = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, _resize_state_free);
    st = calloc(1, sizeof(_resize_state_t));
    st->owner = form;
    st->results = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, _resize_result_free);
    st->settings = settings;
    st->revision = ++_resize_revision;
    g_hash_table_insert(_resize_states, GINT_TO_POINTER(form->formid), st);
  }
  else if(st->settings != settings)
  {
    g_hash_table_remove_all(st->results);
    st->settings = settings;
    st->revision = ++_resize_revision;
  }
  return st;
}

// One row of Meijster phase 2: the lower-envelope-of-parabolas 1D transform.
// g[] holds the squared phase-1 distances on entry and the full 2D squared
// distances on exit; s/t/row are caller-provided scratch of rw ints each.
static void _edt_row(int *const g, int *const s, int *const t, int *const row, const int rw)
{
  for(int x = 0; x < rw; x++)
    row[x] = g[x];

  int q = 0;
  s[0] = 0;
  t[0] = 0;

  // build lower envelope of parabolas f(x, i) = row[i] + (x-i)^2
  for(int u = 1; u < rw; u++)
  {
    // pop parabolas whose contribution at t[q] is exceeded by the new one at u
    while(q >= 0)
    {
      const long fq = (long)row[s[q]] + (long)(t[q] - s[q]) * (t[q] - s[q]);
      const long fu = (long)row[u] + (long)(t[q] - u) * (t[q] - u);
      if(fq <= fu)
        break;
      q--;
    }
    if(q < 0)
    {
      q = 0;
      s[0] = u;
      t[0] = 0;
    }
    else
    {
      // intersection (sep): first x where parabola u beats s[q]. The numerator
      // can be negative, so use a floor division (the denominator is always
      // positive) — C truncates toward zero, which would bias the transition by
      // one pixel for negative numerators.
      const int si = s[q];
      const long num = (long)u * u - (long)si * si + (long)row[u] - (long)row[si];
      const long den = 2L * (u - si);
      long quo = num / den;
      if(num % den != 0 && num < 0)
        quo--;
      const int w = (int)quo + 1;
      if(w < rw)
      {
        q++;
        s[q] = u;
        t[q] = w;
      }
    }
  }

  // scan right to left, assigning each pixel to its closest parabola
  for(int u = rw - 1; u >= 0; u--)
  {
    g[u] = row[s[q]] + (u - s[q]) * (u - s[q]);
    if(u == t[q])
      q--;
  }
}

/* Compute the squared Euclidean distance transform of a binary seed image.
 * seeds[y*rw+x] = 1 → seed (distance 0), 0 → non-seed.
 * dist2[y*rw+x]  = squared pixel distance to the nearest seed.
 * Uses the Meijster 2000 two-pass separable algorithm, O(rw*rh) time.
 */
static void _edt_compute(const int *seeds, int *dist2, const int rw, const int rh)
{
  const int INF = rw + rh + 1; // safe upper bound on any distance

  // ── Phase 1: per-column vertical distances (squared) ──────────────────────
  // dist2[y*rw+x] ← (min vertical distance from (x,y) to any seed in column x)^2
  // Walking one column at a time strides a whole row of memory per step, which
  // dominates the transform. Instead a thread takes a band of columns and runs
  // down it row by row, carrying the distance of each column of the band, so
  // every access is to a few contiguous cache lines.
  enum { BAND = 64 };
  DT_OMP_FOR()
  for(int x0 = 0; x0 < rw; x0 += BAND)
  {
    const int x1 = MIN(rw, x0 + BAND);
    int d[BAND];

    // forward scan: distance to nearest seed above
    for(int x = x0; x < x1; x++)
      d[x - x0] = INF;
    for(int y = 0; y < rh; y++)
      for(int x = x0; x < x1; x++)
      {
        int *c = &d[x - x0];
        if(seeds[(size_t)y * rw + x])
          *c = 0;
        else if(*c < INF)
          (*c)++;
        dist2[(size_t)y * rw + x] = *c;
      }

    // backward scan: update with the distance to nearest seed below, and
    // square the vertical distances
    for(int x = x0; x < x1; x++)
      d[x - x0] = INF;
    for(int y = rh - 1; y >= 0; y--)
      for(int x = x0; x < x1; x++)
      {
        int *c = &d[x - x0];
        if(seeds[(size_t)y * rw + x])
          *c = 0;
        else if(*c < INF)
          (*c)++;
        const int v = MIN(*c, dist2[(size_t)y * rw + x]);
        dist2[(size_t)y * rw + x] = (v < INF) ? v * v : INF * INF;
      }
  }

  // ── Phase 2: per-row parabola envelope → full 2D squared distances ────────
  // For each row y, compute: dist2[y*rw+x] = min_{x'} (g[x'] + (x-x')^2)
  // where g[x'] = dist2[y*rw+x'] from phase 1.
  // Rows are independent, so we parallelize. Each thread gets its own s/t/row
  // scratch buffers (3 × rw ints) to avoid per-row heap allocation inside the loop.
  const size_t nthreads = dt_get_num_threads();
  int *scratch = malloc(3 * nthreads * (size_t)rw * sizeof(int));
  if(scratch)
  {
    DT_OMP_FOR()
    for(int y = 0; y < rh; y++)
    {
      const int tid = dt_get_thread_num();
      int *s = scratch + ((size_t)tid * 3 + 0) * rw;   // parabola center indices
      int *t = scratch + ((size_t)tid * 3 + 1) * rw;   // transition points
      int *row = scratch + ((size_t)tid * 3 + 2) * rw; // copy of g before overwrite
      _edt_row(&dist2[y * rw], s, t, row, rw);
    }
    free(scratch);
  }
  else
  {
    // fallback: sequential with a single shared set of scratch buffers
    int *s = malloc((size_t)rw * sizeof(int));
    int *t = malloc((size_t)rw * sizeof(int));
    int *row = malloc((size_t)rw * sizeof(int));
    if(s && t && row)
      for(int y = 0; y < rh; y++)
        _edt_row(&dist2[y * rw], s, t, row, rw);
    free(s);
    free(t);
    free(row);
  }
}

// A clone/retouch source is anchored to the path's first node (see
// _path_get_points_border: the source mask is offset by first_corner - source).
// A resize relocates that node, which would drag the source along. Pass the
// first node's corner captured *before* the resize; this shifts form->source by
// the same delta so the source area stays put.
static void _path_keep_source(dt_masks_form_t *form, const float old_fx, const float old_fy)
{
  if(!(form->type & DT_MASKS_CLONE) || !form->points)
    return;
  const dt_masks_point_path_t *pt = form->points->data;
  form->source[0] += pt->corner[0] - old_fx;
  form->source[1] += pt->corner[1] - old_fy;
}

// Legacy "resize": scale every node towards/away from the form's centroid.
// Unlike grow/shrink (inset/outset), this changes the shape's overall size
// while preserving its proportions and node count.
// Returns TRUE if the shape was modified (caller commits the history item and
// recreates the gui), FALSE if a size bound was hit and nothing changed.
static gboolean _path_resize_centroid(dt_masks_form_t *form, const int up)
{
  // get the center of gravity of the form (like if it was a simple polygon)
  float bx = 0.0f;
  float by = 0.0f;
  float surf = 0.0f;

  for(const GList *form_points = form->points; form_points; form_points = g_list_next(form_points))
  {
    const GList *next = g_list_next_wraparound(form_points, form->points); // next w/ wrap
    dt_masks_point_path_t *point1 = form_points->data; // kth element of form->points
    dt_masks_point_path_t *point2 = next->data;

    surf += point1->corner[0] * point2->corner[1] - point2->corner[0] * point1->corner[1];

    bx += (point1->corner[0] + point2->corner[0]) *
          (point1->corner[0] * point2->corner[1] - point2->corner[0] * point1->corner[1]);
    by += (point1->corner[1] + point2->corner[1]) *
          (point1->corner[0] * point2->corner[1] - point2->corner[0] * point1->corner[1]);
  }
  bx /= 3.0f * surf;
  by /= 3.0f * surf;

  surf = sqrtf(fabsf(surf));
  if(!up && surf < 0.001f)
    return FALSE;
  if(up && surf > 2.0f)
    return FALSE;

  // first node's position before the scale, to keep a clone source anchored
  const dt_masks_point_path_t *first = form->points->data;
  const float old_fx = first->corner[0], old_fy = first->corner[1];

  // now we move each point
  for(GList *l = form->points; l; l = g_list_next(l))
  {
    dt_masks_point_path_t *point = l->data;
    const float x = dt_masks_change_size(up, point->corner[0] - bx, -FLT_MAX, FLT_MAX);
    const float y = dt_masks_change_size(up, point->corner[1] - by, -FLT_MAX, FLT_MAX);

    // we stretch ctrl points
    const float ct1x =
      dt_masks_change_size(up, point->ctrl1[0] - point->corner[0], -FLT_MAX, FLT_MAX);
    const float ct1y =
      dt_masks_change_size(up, point->ctrl1[1] - point->corner[1], -FLT_MAX, FLT_MAX);
    const float ct2x =
      dt_masks_change_size(up, point->ctrl2[0] - point->corner[0], -FLT_MAX, FLT_MAX);
    const float ct2y =
      dt_masks_change_size(up, point->ctrl2[1] - point->corner[1], -FLT_MAX, FLT_MAX);

    // and we set the new points
    point->corner[0] = bx + x;
    point->corner[1] = by + y;
    point->ctrl1[0] = point->corner[0] + ct1x;
    point->ctrl1[1] = point->corner[1] + ct1y;
    point->ctrl2[0] = point->corner[0] + ct2x;
    point->ctrl2[1] = point->corner[1] + ct2y;
  }

  // now the redraw/save stuff
  _path_init_ctrl_points(form);
  _path_keep_source(form, old_fx, old_fy);

  surf = dt_masks_change_size(up, surf, -FLT_MAX, FLT_MAX);
  dt_toast_log(_("size: %3.2f%%"), surf * 50.0f);
  return TRUE;
}

// Largest baseline bounding-box dimension in image pixels (min 1). Used to
// convert "% of path size" amounts to/from an absolute image-pixel offset.
// Seeds from the first node, as corners may lie outside [0,1] for off-canvas
// paths.
static float _path_bbox_max_px(const GList *points, const float iwidth, const float iheight)
{
  const dt_masks_point_path_t *first = points->data;
  float bbx0 = first->corner[0], bbx1 = first->corner[0];
  float bby0 = first->corner[1], bby1 = first->corner[1];
  for(const GList *pl = points; pl; pl = g_list_next(pl))
  {
    const dt_masks_point_path_t *bpt = pl->data;
    bbx0 = fminf(bbx0, bpt->corner[0]);
    bbx1 = fmaxf(bbx1, bpt->corner[0]);
    bby0 = fminf(bby0, bpt->corner[1]);
    bby1 = fmaxf(bby1, bpt->corner[1]);
  }
  return fmaxf(fmaxf((bbx1 - bbx0) * iwidth, (bby1 - bby0) * iheight), 1.0f);
}

// Mean feather (border) across all nodes, so re-vectorized nodes inherit it.
static float _path_mean_border(dt_masks_form_t *form)
{
  const guint nb = g_list_length(form->points);
  float mean = 0.0f;
  for(const GList *bl = form->points; bl; bl = g_list_next(bl))
  {
    const dt_masks_point_path_t *bp = bl->data;
    mean += bp->border[0] + bp->border[1];
  }
  return fmaxf(0.0005f, mean / (2.0f * (float)nb));
}

// Convert a (positive) resize amount in the chosen unit to an absolute offset in
// image pixels. For "% of path size" the percentage is of the baseline bounding
// box, so `points` must be the fixed baseline to keep results cache-stable.
static float _path_offset_px(const GList *points,
                             const float iwidth,
                             const float iheight,
                             const int amount,
                             const gboolean use_percent)
{
  if(!use_percent)
    return (float)amount;
  return (float)amount / 100.0f * _path_bbox_max_px(points, iwidth, iheight);
}

// Inverse of _path_offset_px: an absolute (signed) image-pixel offset back to an
// amount in the chosen unit, for displaying the current offset on the slider.
static float _path_offset_amount(const GList *points,
                                 const float iwidth,
                                 const float iheight,
                                 const float offset_px,
                                 const gboolean use_percent)
{
  if(!use_percent)
    return offset_px;
  return offset_px / _path_bbox_max_px(points, iwidth, iheight) * 100.0f;
}

// Stepwise offset radius read from config (used by the scroll-wheel gesture).
static float _path_resize_offset_px(
  const GList *points, const float iwidth, const float iheight, int *amount, gboolean *use_percent)
{
  const int resize_amount = MAX(1, dt_conf_get_int("masks/path_resize_amount"));
  const gboolean pct =
    !g_strcmp0(dt_conf_get_string_const("masks/path_resize_unit"), "% of path size");
  *amount = resize_amount;
  *use_percent = pct;
  return _path_offset_px(points, iwidth, iheight, resize_amount, pct);
}

// Raster canvas the grow/shrink pipeline works on. It is anchored on the shape,
// not on the image: `x0`/`y0` are the canvas origin in image pixels and `scale`
// converts image pixels to raster pixels. The canvas is padded well beyond the
// shape so a grow never runs into its edge (which would flatten the outline
// along the border instead of letting it expand off-canvas).
typedef struct _path_canvas_t
{
  int rw, rh;   // raster size in pixels
  float x0, y0; // canvas origin in image pixels (may be negative)
  float scale;  // image px → raster px
  float iw, ih; // image size in pixels, for the normalized ↔ image mapping
} _path_canvas_t;

// normalized mask coords → raster pixel coords
static inline float _canvas_x(const _path_canvas_t *c, const float nx)
{
  return (nx * c->iw - c->x0) * c->scale;
}
static inline float _canvas_y(const _path_canvas_t *c, const float ny)
{
  return (ny * c->ih - c->y0) * c->scale;
}

// Rasterize the closed bezier path into a binary float mask following the
// ras2forms convention: value < 0.5 → inside, value >= 0.5 → outside.
// Returns a buffer owned by the caller (dt_free_align), or NULL on allocation
// failure.
static float *_path_rasterize(dt_masks_form_t *form, const _path_canvas_t *c)
{
  const int rw = c->rw, rh = c->rh;
  // Render the path as alpha=1 on a cleared A8 surface, then invert.
  cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_A8, rw, rh);
  cairo_t *cr2 = cairo_create(surf);
  cairo_set_operator(cr2, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba(cr2, 0, 0, 0, 0);
  cairo_paint(cr2);
  cairo_set_source_rgba(cr2, 0, 0, 0, 1);

  _path_init_ctrl_points(form); // ensure ctrl1/ctrl2 are valid

  {
    const GList *seg = form->points;
    const dt_masks_point_path_t *first = seg->data;
    cairo_move_to(cr2, _canvas_x(c, first->corner[0]), _canvas_y(c, first->corner[1]));
    for(; seg; seg = g_list_next(seg))
    {
      const dt_masks_point_path_t *a = seg->data;
      const GList *seg2 = g_list_next_wraparound(seg, form->points);
      const dt_masks_point_path_t *b = seg2->data;
      cairo_curve_to(cr2,
                     _canvas_x(c, a->ctrl2[0]),
                     _canvas_y(c, a->ctrl2[1]),
                     _canvas_x(c, b->ctrl1[0]),
                     _canvas_y(c, b->ctrl1[1]),
                     _canvas_x(c, b->corner[0]),
                     _canvas_y(c, b->corner[1]));
    }
  }
  cairo_close_path(cr2);
  cairo_fill(cr2);
  cairo_surface_flush(surf);

  const unsigned char *pixels = cairo_image_surface_get_data(surf);
  const int pstride = cairo_image_surface_get_stride(surf);

  float *mask = dt_alloc_align_float((size_t)rw * rh);
  if(mask)
  {
    DT_OMP_FOR()
    for(int y = 0; y < rh; y++)
      for(int x = 0; x < rw; x++)
        mask[y * rw + x] = (pixels[y * pstride + x] > 127) ? 0.0f : 1.0f;
  }

  cairo_destroy(cr2);
  cairo_surface_destroy(surf);
  return mask;
}

// Inset (shrink, up=FALSE) / outset (grow, up=TRUE) the binary mask by r_float
// pixels using an exact Euclidean distance transform (Meijster). Returns a new
// binary buffer in the same <0.5-inside convention (caller frees), or NULL on
// allocation failure. Does not free `mask`.
static float *
_path_morph_edt(const float *mask, const int rw, const int rh, const float r_float, const int up)
{
  // grow (up=TRUE):  seeds = inside pixels; new inside if dist ≤ r_float
  // shrink (up=FALSE): seeds = outside pixels; new inside if original
  //                    inside AND dist to outside > r_float
  const size_t npx = (size_t)rw * rh;
  // g_try_malloc_n (not g_malloc_n) so a large allocation that fails returns
  // NULL and we no-op the resize, instead of aborting the whole application.
  int *seeds_map = g_try_malloc_n(npx, sizeof(int));
  int *dist2 = g_try_malloc_n(npx, sizeof(int));
  float *morphed = dt_alloc_align_float(npx);
  if(!seeds_map || !dist2 || !morphed)
  {
    g_free(seeds_map);
    g_free(dist2);
    dt_free_align(morphed);
    return NULL;
  }

  DT_OMP_FOR()
  for(size_t i = 0; i < npx; i++)
    seeds_map[i] = up ? (mask[i] < 0.5f ? 1 : 0) : (mask[i] >= 0.5f ? 1 : 0);

  _edt_compute(seeds_map, dist2, rw, rh);
  g_free(seeds_map);

  const float r2 = r_float * r_float;
  DT_OMP_FOR()
  for(size_t i = 0; i < npx; i++)
  {
    if(up)
      morphed[i] = ((float)dist2[i] <= r2) ? 0.0f : 1.0f;
    else
      morphed[i] = (mask[i] < 0.5f && (float)dist2[i] > r2) ? 0.0f : 1.0f;
  }
  g_free(dist2);
  return morphed;
}

typedef struct _v2_t
{
  double x, y;
} _v2_t;

static inline _v2_t _v2_sub(const _v2_t a, const _v2_t b)
{
  return (_v2_t){ a.x - b.x, a.y - b.y };
}

static inline double _v2_dot(const _v2_t a, const _v2_t b)
{
  return a.x * b.x + a.y * b.y;
}

static inline double _v2_len(const _v2_t a)
{
  return sqrt(_v2_dot(a, a));
}

static inline _v2_t _v2_unit(const _v2_t a)
{
  const double l = _v2_len(a);
  return l > 1e-12 ? (_v2_t){ a.x / l, a.y / l } : (_v2_t){ 0.0, 0.0 };
}

// Squared distance from p to the segment a-b.
static double _v2_seg_dist2(const _v2_t p, const _v2_t a, const _v2_t b)
{
  const _v2_t ab = _v2_sub(b, a), ap = _v2_sub(p, a);
  const double l2 = _v2_dot(ab, ab);
  const double t = l2 > 0.0 ? CLAMP(_v2_dot(ap, ab) / l2, 0.0, 1.0) : 0.0;
  const _v2_t d = { ap.x - t * ab.x, ap.y - t * ab.y };
  return _v2_dot(d, d);
}

static inline _v2_t _q_at(const GArray *q, const int i)
{
  const int n = (int)q->len;
  return g_array_index(q, _v2_t, ((i % n) + n) % n);
}

// Sample the closed bezier outline of a re-vectorized form (in raster pixels)
// one pixel apart along its length. Potrace's handles make the speed along a
// segment very uneven, so the curve is first sampled finely and then resampled
// by arclength: the windows below count samples and expect them evenly spaced.
static GArray *_path_flatten(const GList *points)
{
  GArray *fine = g_array_new(FALSE, FALSE, sizeof(_v2_t));
  for(const GList *l = points; l; l = g_list_next(l))
  {
    const dt_masks_point_path_t *a = l->data;
    const dt_masks_point_path_t *b = g_list_next_wraparound(l, points)->data;
    const _v2_t p0 = { a->corner[0], a->corner[1] }, p1 = { a->ctrl2[0], a->ctrl2[1] };
    const _v2_t p2 = { b->ctrl1[0], b->ctrl1[1] }, p3 = { b->corner[0], b->corner[1] };
    const double len = _v2_len(_v2_sub(p1, p0)) + _v2_len(_v2_sub(p2, p1)) + _v2_len(_v2_sub(p3, p2));
    const int n = CLAMP((int)ceil(4.0 * len), 4, 16384);
    for(int k = 0; k < n; k++)
    {
      const double t = (double)k / n, u = 1.0 - t;
      const double w0 = u * u * u, w1 = 3.0 * u * u * t, w2 = 3.0 * u * t * t, w3 = t * t * t;
      const _v2_t p = { w0 * p0.x + w1 * p1.x + w2 * p2.x + w3 * p3.x,
                        w0 * p0.y + w1 * p1.y + w2 * p2.y + w3 * p3.y };
      g_array_append_val(fine, p);
    }
  }

  GArray *q = g_array_new(FALSE, FALSE, sizeof(_v2_t));
  const int nf = (int)fine->len;
  double next = 0.0, walked = 0.0;
  for(int i = 0; i < nf; i++)
  {
    const _v2_t a = _q_at(fine, i), b = _q_at(fine, i + 1);
    const double seg = _v2_len(_v2_sub(b, a));
    while(next <= walked + seg && seg > 0.0)
    {
      const double t = (next - walked) / seg;
      const _v2_t p = { a.x + t * (b.x - a.x), a.y + t * (b.y - a.y) };
      g_array_append_val(q, p);
      next += 1.0;
    }
    walked += seg;
  }
  g_array_free(fine, TRUE);
  return q;
}

static double _outline_area2(const GArray *q)
{
  double a = 0.0;
  for(int i = 0; i < (int)q->len; i++)
  {
    const _v2_t p = _q_at(q, i), n = _q_at(q, i + 1);
    a += p.x * n.y - n.x * p.y;
  }
  return a;
}

static void _outline_reverse(GArray *q)
{
  for(guint i = 0, j = q->len - 1; i < j; i++, j--)
  {
    const _v2_t t = g_array_index(q, _v2_t, i);
    g_array_index(q, _v2_t, i) = g_array_index(q, _v2_t, j);
    g_array_index(q, _v2_t, j) = t;
  }
}

// Directions the outline arrives at and leaves sample k along, measured over a
// pixel or two: the outline is a smooth potrace curve, not the staircase of the
// raster, and a longer window would tilt the tangent where a straight edge
// meets an arc. They are one
// direction at a smooth node; at a sharp corner they differ, which is what
// keeps the corner when the handles are fitted.
static void _outline_tangents(const GArray *q, const int k, _v2_t *tin, _v2_t *tout)
{
  const double window = 1.5;
  const int maxsteps = (int)q->len / 4;
  int back = k, fwd = k;
  double acc = 0.0;
  for(int s = 0; s < maxsteps && acc < window; s++, back--)
    acc += _v2_len(_v2_sub(_q_at(q, back), _q_at(q, back - 1)));
  acc = 0.0;
  for(int s = 0; s < maxsteps && acc < window; s++, fwd++)
    acc += _v2_len(_v2_sub(_q_at(q, fwd + 1), _q_at(q, fwd)));

  const _v2_t here = _q_at(q, k);
  const _v2_t vin = _v2_unit(_v2_sub(here, _q_at(q, back)));
  const _v2_t vout = _v2_unit(_v2_sub(_q_at(q, fwd), here));
  if(_v2_dot(vin, vout) < 0.82) // more than ~35 degrees: a corner
  {
    *tin = vin;
    *tout = vout;
  }
  else
  {
    *tin = *tout = _v2_unit(_v2_sub(_q_at(q, fwd), _q_at(q, back)));
  }
}

// Fit one cubic to the samples q[i0..i0+m], leaving q[i0] along `t0` and
// arriving at q[i0+m] along `t1`, by least squares on the two handle lengths
// (Schneider), refining the sample parameters a few times by Newton steps.
// Returns the largest distance of a sample from the fitted curve and where it
// is, as an offset in 1..m-1 from i0.
static double _fit_span(const GArray *q,
                        const int i0,
                        const int m,
                        const _v2_t t0,
                        const _v2_t t1,
                        double *h0,
                        double *h1,
                        int *worst)
{
  const _v2_t p0 = _q_at(q, i0), p3 = _q_at(q, i0 + m);
  const double chord = _v2_len(_v2_sub(p3, p0));
  double *u = g_malloc((size_t)(m + 1) * sizeof(double));
  u[0] = 0.0;
  for(int k = 1; k <= m; k++)
    u[k] = u[k - 1] + _v2_len(_v2_sub(_q_at(q, i0 + k), _q_at(q, i0 + k - 1)));
  const double total = u[m] > 0.0 ? u[m] : 1.0;
  for(int k = 0; k <= m; k++)
    u[k] /= total;

  double a1 = chord / 3.0, a2 = chord / 3.0;
  _v2_t c1 = p0, c2 = p3;
  for(int pass = 0; pass < 4; pass++)
  {
    double c00 = 0.0, c01 = 0.0, c11 = 0.0, x0 = 0.0, x1 = 0.0;
    for(int k = 0; k <= m; k++)
    {
      const double t = u[k], v = 1.0 - t;
      const double b0 = v * v * v, b1 = 3.0 * v * v * t, b2 = 3.0 * v * t * t, b3 = t * t * t;
      const _v2_t e1 = { t0.x * b1, t0.y * b1 }, e2 = { -t1.x * b2, -t1.y * b2 };
      const _v2_t qk = _q_at(q, i0 + k);
      const _v2_t r = { qk.x - (b0 + b1) * p0.x - (b2 + b3) * p3.x,
                        qk.y - (b0 + b1) * p0.y - (b2 + b3) * p3.y };
      c00 += _v2_dot(e1, e1);
      c01 += _v2_dot(e1, e2);
      c11 += _v2_dot(e2, e2);
      x0 += _v2_dot(e1, r);
      x1 += _v2_dot(e2, r);
    }
    const double det = c00 * c11 - c01 * c01;
    a1 = a2 = chord / 3.0;
    if(fabs(det) > 1e-12)
    {
      const double s1 = (x0 * c11 - x1 * c01) / det, s2 = (c00 * x1 - c01 * x0) / det;
      // a handle that comes out negative or tiny would fold the curve back
      if(s1 > 1e-3 * chord && s2 > 1e-3 * chord)
      {
        a1 = fmin(s1, chord);
        a2 = fmin(s2, chord);
      }
    }
    c1 = (_v2_t){ p0.x + a1 * t0.x, p0.y + a1 * t0.y };
    c2 = (_v2_t){ p3.x - a2 * t1.x, p3.y - a2 * t1.y };

    // Newton step on each sample's parameter, towards the curve's closest point
    for(int k = 1; k < m; k++)
    {
      const double t = u[k], v = 1.0 - t;
      const double b0 = v * v * v, b1 = 3.0 * v * v * t, b2 = 3.0 * v * t * t, b3 = t * t * t;
      const _v2_t pt = { b0 * p0.x + b1 * c1.x + b2 * c2.x + b3 * p3.x,
                         b0 * p0.y + b1 * c1.y + b2 * c2.y + b3 * p3.y };
      const _v2_t d1 = { 3.0 * (v * v * (c1.x - p0.x) + 2.0 * v * t * (c2.x - c1.x) + t * t * (p3.x - c2.x)),
                         3.0 * (v * v * (c1.y - p0.y) + 2.0 * v * t * (c2.y - c1.y) + t * t * (p3.y - c2.y)) };
      const _v2_t d2 = { 6.0 * (v * (c2.x - 2.0 * c1.x + p0.x) + t * (p3.x - 2.0 * c2.x + c1.x)),
                         6.0 * (v * (c2.y - 2.0 * c1.y + p0.y) + t * (p3.y - 2.0 * c2.y + c1.y)) };
      const _v2_t diff = _v2_sub(pt, _q_at(q, i0 + k));
      const double den = _v2_dot(d1, d1) + _v2_dot(diff, d2);
      if(fabs(den) > 1e-12)
        u[k] = CLAMP(t - _v2_dot(diff, d1) / den, u[k - 1], 1.0);
    }
  }
  *h0 = a1;
  *h1 = a2;

  // distance of the samples to the fitted curve, itself sampled finely
  enum { NB = 32 };
  _v2_t bz[NB + 1];
  for(int j = 0; j <= NB; j++)
  {
    const double t = (double)j / NB, v = 1.0 - t;
    const double b0 = v * v * v, b1 = 3.0 * v * v * t, b2 = 3.0 * v * t * t, b3 = t * t * t;
    bz[j] = (_v2_t){ b0 * p0.x + b1 * c1.x + b2 * c2.x + b3 * p3.x,
                     b0 * p0.y + b1 * c1.y + b2 * c2.y + b3 * p3.y };
  }
  double worst2 = 0.0;
  *worst = m / 2;
  for(int k = 1; k < m; k++)
  {
    const _v2_t qk = _q_at(q, i0 + k);
    double d2 = 1e30;
    for(int j = 0; j < NB; j++)
      d2 = fmin(d2, _v2_seg_dist2(qk, bz[j], bz[j + 1]));
    if(d2 > worst2)
    {
      worst2 = d2;
      *worst = k;
    }
  }
  g_free(u);
  return sqrt(worst2);
}

// Signed turn of the outline at sample k, between the way in and the way out
// `w` samples away.
static double _outline_bend(const GArray *q, const int k, const int w)
{
  const _v2_t a = _v2_sub(_q_at(q, k), _q_at(q, k - w)), b = _v2_sub(_q_at(q, k + w), _q_at(q, k));
  return atan2(a.x * b.y - a.y * b.x, _v2_dot(a, b));
}

// The sample of q[i0..i0+m] (as an offset from i0) where the outline's bend
// changes the most, e.g. where a straight edge runs into the arc of a rounded
// corner, or 0 if it changes nowhere to speak of. A cubic cannot follow an arc
// and a line at once, and splitting there is what lets each side fit on its own.
// The change is judged against the span's own sharpest bend, so that it is found
// as well on the wide arc of a large offset as on the tight one of a small one.
static int _outline_break(const GArray *q, const int i0, const int m)
{
  const int w = 3;
  if(m < 4 * w + 2)
    return 0;

  double peak = 0.0;
  for(int k = w; k <= m - w; k++)
    peak = fmax(peak, fabs(_outline_bend(q, i0 + k, w)));
  if(peak < 0.004) // rad: the outline is straight, there is nothing to find
    return 0;

  double best = 0.3 * peak;
  int at = 0;
  for(int k = 2 * w; k <= m - 2 * w; k++)
  {
    const double jump = fabs(_outline_bend(q, i0 + k + w, w) - _outline_bend(q, i0 + k - w, w));
    if(jump > best)
    {
      best = jump;
      at = k;
    }
  }
  return at;
}

// One fitted cubic of the outline: from sample `start` to `end`, leaving along
// `t0` with handle length `h0` and arriving along `t1` with handle length `h1`.
typedef struct _span_t
{
  int start, end;
  _v2_t t0, t1;
  double h0, h1;
} _span_t;

// Append to `spans` the cubics that follow the outline q[i0..i0+m] to within
// `tol` pixels, splitting it wherever one cubic is not enough. Splitting is what
// lets a few original nodes follow a shape that the offset has deformed, without
// every re-trace choosing its own node set.
static void _fit_split(const GArray *q,
                       const int i0,
                       const int m,
                       const double tol,
                       const int depth,
                       GArray *spans)
{
  _span_t sp = { .start = i0 % (int)q->len, .end = (i0 + m) % (int)q->len };
  _v2_t unused;
  _outline_tangents(q, i0, &unused, &sp.t0);
  _outline_tangents(q, i0 + m, &sp.t1, &unused);
  int worst;
  double err = _fit_span(q, i0, m, sp.t0, sp.t1, &sp.h0, &sp.h1, &worst);

  if(err > tol)
  {
    // a nearly straight run can miss only because its end tangents are tilted by
    // the curve that ends it. Aiming them along the chord is then a kink too
    // small to see, and the run fits.
    const _v2_t chord = _v2_unit(_v2_sub(_q_at(q, i0 + m), _q_at(q, i0)));
    if(_v2_dot(chord, sp.t0) > 0.9986 && _v2_dot(chord, sp.t1) > 0.9986) // 3 degrees
    {
      _span_t alt = sp;
      alt.t0 = alt.t1 = chord;
      int w;
      if(_fit_span(q, i0, m, alt.t0, alt.t1, &alt.h0, &alt.h1, &w) <= tol)
      {
        g_array_append_val(spans, alt);
        return;
      }
    }
  }

  if(err > tol && m >= 8)
  {
    // the worst sample or the sharpest change of bend is where a cubic gives up,
    // but on a jagged run that can peel off a sliver at a time: after a few
    // tries halve the run, which always ends
    const int brk = depth < 8 ? _outline_break(q, i0, m) : 0;
    const int k = depth >= 8 ? m / 2 : brk ? brk : CLAMP(worst, 2, m - 2);
    _fit_split(q, i0, k, tol, depth + 1, spans);
    _fit_split(q, i0 + k, m - k, tol, depth + 1, spans);
  }
  else
  {
    g_array_append_val(spans, sp);
  }
}

// Re-vectorize a binary mask back into path points via potrace, anchored on the
// nodes of the shape it was made from. Potrace picks whatever nodes suit each
// raster, so tracing every offset alone gives a node set that changes from one
// step to the next. Instead the traced outline is only used as a curve: each
// original node moves to where it lands on it (the point nearest to the node
// pushed `offset_px` along its outward normal), and the handles are fitted to
// the outline between them, with extra nodes only where a cubic cannot follow it.
// Coordinates are normalized to [0,1] and `mean_border` is stamped on every node.
// Returns a newly-owned points list (caller frees), or NULL if no usable
// boundary was produced. Does not free `morphed`.
static GList *_path_revectorize(float *morphed,
                                const _path_canvas_t *c,
                                const double alphamax,
                                const double tol_px,
                                const float mean_border,
                                const GList *anchors,
                                const double offset_px)
{
  const int rw = c->rw, rh = c->rh;
  // out_signs runs parallel to new_forms: '+' for outer boundaries, '-' for
  // holes. A hole can have more nodes than the outer contour, so select on the
  // sign first and only use node count as a tie-breaker among outer boundaries.
  GList *signs = NULL;
  GList *new_forms = ras2forms(morphed, rw, rh, NULL, 0.5f, 2, alphamax, &signs);

  dt_masks_form_t *best = NULL;
  int best_n = 0;
  GList *sl = signs;
  for(GList *fl = new_forms; fl; fl = g_list_next(fl))
  {
    dt_masks_form_t *f = fl->data;
    const gboolean outer = !sl || GPOINTER_TO_INT(sl->data) == '+';
    const int npts = g_list_length(f->points);
    if(outer && npts > best_n)
    {
      best_n = npts;
      best = f;
    }
    if(sl)
      sl = g_list_next(sl);
  }
  g_list_free(signs);

  if(!best || best_n < 3)
  {
    dt_print(DT_DEBUG_MASKS, "[masks path] inset REJECTED: ras2forms empty");
    g_list_free_full(new_forms, (GDestroyNotify)dt_masks_free_form);
    return NULL;
  }

  dt_print(DT_DEBUG_MASKS,
           "[masks path] ras2forms: %d forms, best=%d pts",
           g_list_length(new_forms),
           best_n);

  // the traced outline, in raster pixels, running the way the anchors do
  GArray *q = _path_flatten(best->points);
  g_list_free_full(new_forms, (GDestroyNotify)dt_masks_free_form);

  const int nq = (int)q->len;
  if(nq < 12)
  {
    g_array_free(q, TRUE);
    return NULL;
  }
  const int na = (int)g_list_length((GList *)anchors);
  GArray *at = g_array_new(FALSE, FALSE, sizeof(_v2_t)); // anchors, raster px
  for(const GList *l = anchors; l; l = g_list_next(l))
  {
    const dt_masks_point_path_t *pt = l->data;
    const _v2_t p = { _canvas_x(c, pt->corner[0]), _canvas_y(c, pt->corner[1]) };
    g_array_append_val(at, p);
  }
  const double area = _outline_area2(at);
  if(area * _outline_area2(q) < 0.0)
    _outline_reverse(q);

  // where each anchor lands: the outline sample nearest its offset position
  int *land = g_malloc((size_t)na * sizeof(int));
  int ai = 0;
  for(const GList *l = anchors; l; l = g_list_next(l), ai++)
  {
    const dt_masks_point_path_t *pt = l->data;
    const _v2_t p = g_array_index(at, _v2_t, ai);
    // outward normal: the tangent turned away from the side the area lies on
    _v2_t tan = { pt->ctrl2[0] * c->iw - pt->ctrl1[0] * c->iw,
                  pt->ctrl2[1] * c->ih - pt->ctrl1[1] * c->ih };
    if(_v2_len(tan) < 1e-9)
    {
      const dt_masks_point_path_t *nx = g_list_next_wraparound(l, anchors)->data;
      const dt_masks_point_path_t *pv = g_list_prev_wraparound(l)->data;
      tan = (_v2_t){ (nx->corner[0] - pv->corner[0]) * c->iw, (nx->corner[1] - pv->corner[1]) * c->ih };
    }
    tan = _v2_unit(tan);
    const double sgn = area >= 0.0 ? 1.0 : -1.0;
    const _v2_t target = { p.x + sgn * offset_px * tan.y, p.y - sgn * offset_px * tan.x };
    double best_d2 = 1e30;
    land[ai] = 0;
    for(int k = 0; k < nq; k++)
    {
      const _v2_t d = _v2_sub(_q_at(q, k), target);
      const double d2 = _v2_dot(d, d);
      if(d2 < best_d2)
      {
        best_d2 = d2;
        land[ai] = k;
      }
    }
  }

  // keep the anchors that still come in order along the outline, so a part the
  // offset has squeezed out simply loses its nodes. A jagged outline scatters
  // the landings, and a single one that lands far ahead must not cost every
  // node behind it: follow the landings as a walk around the outline and keep
  // the longest run of them that keeps advancing
  GArray *keep = g_array_new(FALSE, FALSE, sizeof(int));
  {
    long *pos = g_malloc((size_t)na * sizeof(long));
    int *tail = g_malloc((size_t)na * sizeof(int)); // tail[l]: end of the best run of length l+1
    int *prev = g_malloc((size_t)na * sizeof(int));
    int runs = 0;
    for(int i = 0; i < na; i++)
    {
      int d = i ? (land[i] - land[i - 1]) % nq : 0;
      if(d < 0)
        d += nq;
      if(d > nq / 2)
        d -= nq;
      pos[i] = i ? pos[i - 1] + d : 0;

      int lo = 0, hi = runs;
      while(lo < hi)
      {
        const int mid = (lo + hi) / 2;
        if(pos[tail[mid]] < pos[i])
          lo = mid + 1;
        else
          hi = mid;
      }
      prev[i] = lo ? tail[lo - 1] : -1;
      tail[lo] = i;
      if(lo == runs)
        runs++;
    }

    int *run = g_malloc((size_t)(runs > 0 ? runs : 1) * sizeof(int));
    int n = 0;
    for(int i = runs ? tail[runs - 1] : -1; i >= 0; i = prev[i])
      run[n++] = i;
    // from the start of the run, one lap at most and no two nodes on one sample
    long first = 0, last = 0;
    for(int j = n - 1; j >= 0; j--)
    {
      const long here = pos[run[j]];
      if(j == n - 1)
        first = last = here;
      else if(here > last + 1 && here - first < nq - 2)
        last = here;
      else
        continue;
      g_array_append_val(keep, land[run[j]]);
    }
    g_free(run);
    g_free(prev);
    g_free(tail);
    g_free(pos);
  }
  g_free(land);
  g_array_free(at, TRUE);
  if(keep->len < 3)
  {
    // everything collapsed onto itself: spread a few nodes over the outline
    g_array_set_size(keep, 0);
    for(int i = 0; i < 4; i++)
    {
      const int k = (i * nq / 4) % nq;
      g_array_append_val(keep, k);
    }
  }

  // fit the cubics, adding the nodes they need
  GArray *spans = g_array_new(FALSE, FALSE, sizeof(_span_t));
  for(int j = 0; j < (int)keep->len; j++)
  {
    const int i0 = g_array_index(keep, int, j);
    const int i1 = g_array_index(keep, int, (j + 1) % keep->len);
    const int m = ((i1 - i0) % nq + nq) % nq;
    if(m > 0)
      _fit_split(q, i0, m, tol_px, 0, spans);
  }
  g_array_free(keep, TRUE);

  // each span starts at a node and ends where the next one starts: the node
  // takes its outgoing handle from the span it opens, its incoming one from the
  // span it closes
  const int nn = (int)spans->len;
  GList *points = NULL;
  if(nn >= 3)
  {
    const float ux = 1.0f / (c->scale * c->iw), uy = 1.0f / (c->scale * c->ih);
    const float nx0 = c->x0 / c->iw, ny0 = c->y0 / c->ih;
    for(int j = 0; j < nn; j++)
    {
      const _span_t *out = &g_array_index(spans, _span_t, j);
      const _span_t *in = &g_array_index(spans, _span_t, (j + nn - 1) % nn);
      const _v2_t here = _q_at(q, out->start);
      const _v2_t c1 = { here.x - in->h1 * in->t1.x, here.y - in->h1 * in->t1.y };
      const _v2_t c2 = { here.x + out->h0 * out->t0.x, here.y + out->h0 * out->t0.y };

      dt_masks_point_path_t *pt = calloc(1, sizeof(dt_masks_point_path_t));
      pt->corner[0] = here.x * ux + nx0;
      pt->corner[1] = here.y * uy + ny0;
      pt->ctrl1[0] = c1.x * ux + nx0;
      pt->ctrl1[1] = c1.y * uy + ny0;
      pt->ctrl2[0] = c2.x * ux + nx0;
      pt->ctrl2[1] = c2.y * uy + ny0;
      pt->border[0] = pt->border[1] = mean_border;
      pt->state = DT_MASKS_POINT_STATE_USER;
      points = g_list_prepend(points, pt);
    }
    points = g_list_reverse(points);
  }
  g_array_free(spans, TRUE);
  g_array_free(q, TRUE);
  return points;
}

typedef struct _resize_config_t
{
  float width, height;
  int resolution;
  gboolean sharp;
} _resize_config_t;

static _resize_config_t _resize_config(void)
{
  _resize_config_t config = { 0 };
  dt_masks_get_image_size(NULL, NULL, &config.width, &config.height);
  const char *res = dt_conf_get_string_const("masks/path_resize_resolution");
  const int value = res ? atoi(res) : 0;
  config.resolution = value > 0 ? value : 2048;
  config.sharp = !g_strcmp0(dt_conf_get_string_const("masks/path_resize_curve_smoothing"), "sharp");
  return config;
}

// One-shot grow/shrink of form->points by offset_img_px image pixels (up=TRUE
// grows / outsets, FALSE shrinks / insets): rasterize → EDT offset → re-vectorize
// → swap in the new points. The caller owns the baseline, the result cache and
// re-anchoring a clone source. Returns TRUE on success, FALSE on a no-op (too few
// points, an allocation failure or an empty re-vectorization — form->points is
// left untouched in that case).
static gboolean _path_morph_core(dt_masks_form_t *form,
                                 const float offset_img_px,
                                 const int up,
                                 const _resize_config_t *config)
{
  if(g_list_length(form->points) < 3)
    return FALSE;

  const float iwidth = config->width, iheight = config->height;
  if(iwidth <= 0.0f || iheight <= 0.0f)
    return FALSE;

  // The raster canvas is anchored on the shape's own bounding box, not on the
  // image: rasterizing on an image-sized canvas would clip everything growing
  // past the border and re-vectorize it as a straight line along that border.
  // Pad the box by the grow offset plus some slack, so the morphed outline is
  // always surrounded by empty canvas and off-image parts survive intact.
  _path_init_ctrl_points(form); // ctrl points take part in the bbox
  const dt_masks_point_path_t *bfirst = form->points->data;
  float bbx0 = bfirst->corner[0], bbx1 = bfirst->corner[0];
  float bby0 = bfirst->corner[1], bby1 = bfirst->corner[1];
  for(const GList *pl = form->points; pl; pl = g_list_next(pl))
  {
    const dt_masks_point_path_t *p = pl->data;
    const float xs[3] = { p->corner[0], p->ctrl1[0], p->ctrl2[0] };
    const float ys[3] = { p->corner[1], p->ctrl1[1], p->ctrl2[1] };
    for(int k = 0; k < 3; k++)
    {
      bbx0 = fminf(bbx0, xs[k]);
      bbx1 = fmaxf(bbx1, xs[k]);
      bby0 = fminf(bby0, ys[k]);
      bby1 = fmaxf(bby1, ys[k]);
    }
  }

  // bbox in image pixels, padded by the offset (only a grow needs the room, but
  // padding a shrink too costs nothing and keeps the mapping uniform) plus a
  // slack margin that guarantees a few empty pixels around the traced boundary.
  const float bw_img = fmaxf(1.0f, (bbx1 - bbx0) * iwidth);
  const float bh_img = fmaxf(1.0f, (bby1 - bby0) * iheight);
  const float pad_img = fmaxf(offset_img_px, 0.0f) + fmaxf(2.0f, 0.02f * fmaxf(bw_img, bh_img));
  const float cw_img = bw_img + 2.0f * pad_img;
  const float ch_img = bh_img + 2.0f * pad_img;

  // Raster resolution and the offset radius (in raster pixels). The tracing
  // resolution applies to the padded canvas, so the raster cost stays constant
  // no matter how far the shape extends beyond the image.
  const int trace_res = config->resolution;
  // the canvas is anchored on the shape, so a small shape would be blown up to
  // the full resolution; past two raster pixels per image pixel that only costs
  // time, the outline cannot get more exact than the image it is drawn on
  const float rscale = fminf((float)trace_res / fmaxf(cw_img, ch_img), 2.0f);

  const _path_canvas_t canvas = { .rw = MAX(1, (int)(cw_img * rscale + 0.5f)),
                                  .rh = MAX(1, (int)(ch_img * rscale + 0.5f)),
                                  .x0 = bbx0 * iwidth - pad_img,
                                  .y0 = bby0 * iheight - pad_img,
                                  .scale = rscale,
                                  .iw = iwidth,
                                  .ih = iheight };
  const int rw = canvas.rw, rh = canvas.rh;

  // radius in raster pixels (float for sub-pixel EDT threshold)
  const float r_float = fmaxf(0.5f, offset_img_px * rscale);

  dt_print(DT_DEBUG_MASKS,
           "[masks path] inset: rw=%d rh=%d org=%.1f,%.1f r_float=%.2f up=%d",
           rw,
           rh,
           canvas.x0,
           canvas.y0,
           r_float,
           up);

  // New nodes inherit the original mean feather.
  const float mean_border = _path_mean_border(form);

  // Curve smoothing sets how far the fitted outline may stray from the traced
  // one. The tolerance is a geometric error expressed in *image* pixels, so it
  // means the same regardless of the internal tracing resolution; it is then
  // converted to raster pixels for the fit.
  const gboolean sharp = config->sharp;
  const double alphamax = sharp ? 0.0 : 1.3;
  const double tol_img = sharp ? 0.5 : 2.0;
  // The traced outline itself wanders by about a raster pixel (potrace fits it
  // to within 0.8 of one, on top of the staircase it started from). A tolerance
  // inside that wobble would make the nodes depend on it, and on a large path,
  // traced coarsely, they would appear and vanish from one step to the next.
  // "sharp" asks for the opposite, so it keeps its tolerance
  const double tol_px = sharp ? tol_img * rscale : fmax(tol_img * rscale, 3.0);

  // rasterize → EDT inset/outset → re-vectorize
  float *mask = _path_rasterize(form, &canvas);
  if(!mask)
    return FALSE;

  float *morphed = _path_morph_edt(mask, rw, rh, r_float, up);
  dt_free_align(mask);
  if(!morphed)
    return FALSE;

  GList *new_points = _path_revectorize(morphed,
                                        &canvas,
                                        alphamax,
                                        tol_px,
                                        mean_border,
                                        form->points,
                                        up ? r_float : -r_float);
  dt_free_align(morphed);
  if(!new_points)
    return FALSE;

  g_list_free_full(form->points, free);
  form->points = new_points;

  return TRUE;
}

// takes ownership of the points after a successful resize
static void _path_resize_install(dt_masks_form_t *form,
                                 _resize_state_t *st,
                                 GList *points,
                                 const float offset_px,
                                 const int cache_key)
{
  const dt_masks_point_path_t *first = form->points ? form->points->data : NULL;
  const float old_x = first ? first->corner[0] : 0.0f;
  const float old_y = first ? first->corner[1] : 0.0f;
  g_list_free_full(form->points, free);
  form->points = points;
  if(cache_key) g_hash_table_insert(st->results, GINT_TO_POINTER(cache_key), _copy_points(points));
  _resize_snapshot_replace(form, form->path_resize->baseline, offset_px);
  _path_keep_source(form, old_x, old_y);
}

// resolve an absolute offset from the baseline, leaving the displayed shape
// untouched if computing a new outline fails
static gboolean
_path_resize_apply(dt_masks_form_t *form, _resize_state_t *st, const float offset_px)
{
  st->revision = ++_resize_revision;
  const int key = (int)lroundf(offset_px * RESIZE_KEY_Q);
  const GList *baseline = form->path_resize->baseline->points;
  const GList *src = key ? g_hash_table_lookup(st->results, GINT_TO_POINTER(key)) : baseline;
  if(src)
  {
    _path_resize_install(form, st, _copy_points(src), offset_px, 0);
    return TRUE;
  }

  dt_masks_form_t snapshot = { .points = _copy_points(baseline) };
  const _resize_config_t config = _resize_config();
  if(!_path_morph_core(&snapshot, fabsf(offset_px), offset_px > 0.0f, &config))
  {
    g_list_free_full(snapshot.points, free);
    return FALSE;
  }
  _path_resize_install(form, st, snapshot.points, offset_px, key);
  return TRUE;
}

// Stepwise grow/shrink driven by the scroll wheel: advance the cumulative offset
// by one config-sized step from the baseline. Reversing direction or revisiting
// an offset restores the cached shape losslessly.
static gboolean _path_resize_morph(dt_masks_form_t *form, const int up)
{
  if(g_list_length(form->points) < 3)
    return FALSE;

  float iwidth, iheight, dummy_w, dummy_h;
  dt_masks_get_image_size(&dummy_w, &dummy_h, &iwidth, &iheight);
  if(iwidth <= 0.0f || iheight <= 0.0f)
    return FALSE;

  _resize_state_t *st = _resize_state_get(form);

  int step_amount;
  gboolean use_percent;
  const GList *baseline = form->path_resize->baseline->points;
  const float step_px = _path_resize_offset_px(baseline, iwidth, iheight, &step_amount, &use_percent);

  const float target = form->path_resize->offset_px + (up ? step_px : -step_px);
  if(!_path_resize_apply(form, st, target))
    return FALSE;

  // toast the cumulative offset in the configured unit
  const int disp = (int)roundf(_path_offset_amount(
    baseline, iwidth, iheight, form->path_resize->offset_px, use_percent));
  dt_toast_log(_("resize: %+d %s"), disp, use_percent ? "%" : "px");
  return TRUE;
}

// Grow/shrink to an absolute signed amount in the given unit (the mask editor's
// slider). The amount is measured from the baseline, so +3 then +8 then +3 again
// lands back on the cached +3 result and 0 restores the baseline. Returns TRUE if
// a usable shape resulted.
static gboolean
_path_resize_amount(dt_masks_form_t *const form, const int amount, const gboolean use_percent)
{
  if(!form || g_list_length(form->points) < 3)
    return FALSE;

  float iwidth, iheight, dummy_w, dummy_h;
  dt_masks_get_image_size(&dummy_w, &dummy_h, &iwidth, &iheight);
  if(iwidth <= 0.0f || iheight <= 0.0f)
    return FALSE;

  _resize_state_t *st = _resize_state_get(form);
  const float sign = (amount < 0) ? -1.0f : 1.0f;
  const float offset_px =
    sign * _path_offset_px(form->path_resize->baseline->points, iwidth, iheight, abs(amount), use_percent);

  return _path_resize_apply(form, st, offset_px);
}

struct dt_masks_path_resize_request_t
{
  dt_masks_form_t snapshot;
  // identity only: replay moves old forms to allforms, so their addresses
  // cannot be reused by replacements while this image is open
  const dt_masks_form_t *original;
  _resize_config_t config;
  dt_imgid_t imgid;
  guint64 revision, sequence;
  guint settings;
  float offset;
  gboolean ready;
};

dt_masks_path_resize_request_t *dt_masks_path_resize_prepare(dt_masks_form_t *form,
                                                            const int amount,
                                                            const gboolean percent)
{
  if(!darktable.develop || !form || !(form->type & DT_MASKS_PATH)
     || g_list_length(form->points) < 3) return NULL;
  _resize_state_t *st = _resize_state_get(form);
  dt_masks_path_resize_request_t *request = g_new0(dt_masks_path_resize_request_t, 1);
  request->config = _resize_config();
  request->imgid = darktable.develop->image_storage.id;
  request->revision = st->revision;
  request->sequence = ++_resize_request;
  request->settings = st->settings;
  request->original = form;
  const GList *baseline = form->path_resize->baseline->points;
  request->offset = (amount < 0 ? -1.0f : 1.0f)
    * _path_offset_px(baseline, request->config.width, request->config.height, abs(amount), percent);
  const int key = (int)lroundf(request->offset * RESIZE_KEY_Q);
  const GList *cached = key ? g_hash_table_lookup(st->results, GINT_TO_POINTER(key)) : baseline;
  request->ready = cached != NULL;
  request->snapshot.points = _copy_points(cached ? cached : baseline);
  return request;
}

void dt_masks_path_resize_compute(dt_masks_path_resize_request_t *request)
{
  if(!request->ready)
    request->ready = _path_morph_core(&request->snapshot, fabsf(request->offset),
                                     request->offset > 0.0f, &request->config);
}

dt_masks_path_resize_result_t dt_masks_path_resize_finish(dt_masks_form_t *form,
                                                        dt_masks_path_resize_request_t *request)
{
  if(!form || form != request->original || !darktable.develop)
    return DT_MASKS_PATH_RESIZE_STALE;
  _resize_state_t *st = _resize_state_find(form);
  const _resize_config_t current = _resize_config();
  if(!st || darktable.develop->image_storage.id != request->imgid
     || st->revision != request->revision || request->sequence <= st->applied_request
     || _resize_settings() != request->settings
     || current.width != request->config.width || current.height != request->config.height
     || !_resize_matches(form))
    return DT_MASKS_PATH_RESIZE_STALE;
  if(!request->ready) return DT_MASKS_PATH_RESIZE_FAILED;

  const int key = (int)lroundf(request->offset * RESIZE_KEY_Q);
  _path_resize_install(form, st, request->snapshot.points, request->offset, key);
  request->snapshot.points = NULL;
  st->applied_request = request->sequence;
  return DT_MASKS_PATH_RESIZE_APPLIED;
}

void dt_masks_path_resize_free(dt_masks_path_resize_request_t *request)
{
  if(!request) return;
  g_list_free_full(request->snapshot.points, free);
  g_free(request);
}

// Report the resize offset currently applied to a form, in the requested unit,
// so the slider can mirror it (e.g. after a scroll-wheel resize). Returns FALSE
// (amount 0) when the form has no active resize state.
static gboolean
_path_resize_get(dt_masks_form_t *const form, const gboolean use_percent, float *amount)
{
  *amount = 0.0f;
  if(!form || !_resize_matches(form))
    return FALSE;

  float iwidth, iheight, dummy_w, dummy_h;
  dt_masks_get_image_size(&dummy_w, &dummy_h, &iwidth, &iheight);
  if(iwidth <= 0.0f || iheight <= 0.0f)
    return FALSE;

  *amount = _path_offset_amount(form->path_resize->baseline->points,
                                iwidth, iheight, form->path_resize->offset_px, use_percent);
  return TRUE;
}

static int _path_events_mouse_scrolled(dt_iop_module_t *module,
                                       const float pzx,
                                       const float pzy,
                                       const int up,
                                       const uint32_t state,
                                       dt_masks_form_t *form,
                                       const dt_mask_id_t parentid,
                                       dt_masks_form_gui_t *gui,
                                       const int index)
{
  // resize a shape even if on a node or segment
  if(gui->form_selected
     || gui->point_selected >= 0
     || gui->feather_selected >= 0  // bezier control points
     || gui->seg_selected >= 0
     || gui->point_border_selected >= 0)
  {
    // we register the current position
    if(gui->scrollx == 0.0f && gui->scrolly == 0.0f)
    {
      gui->scrollx = pzx;
      gui->scrolly = pzy;
    }
    if(dt_modifier_is(state, GDK_CONTROL_MASK))
    {
      // we try to change the opacity
      dt_masks_form_change_opacity(module, form, parentid, up ? 0.05f : -0.05f);
    }
    else
    {
      // resize don't care where the mouse is inside a shape
      if(dt_modifier_is(state, GDK_SHIFT_MASK))
      {
        float feather_size = 0.0f;

        // do not exceed upper limit of 1.0
        for(const GList *l = form->points; l; l = g_list_next(l))
        {
          const dt_masks_point_path_t *point = l->data;
          if(up
             && (point->border[0] > 1.0f
                 || point->border[1] > 1.0f))
            return 1;
        }
        for(const GList *l = form->points; l; l = g_list_next(l))
        {
          dt_masks_point_path_t *point = l->data;

          point->border[0] = dt_masks_change_size
            (up,
             point->border[0],
             0.0005f,
             0.5f);
          point->border[1] = dt_masks_change_size
            (up,
             point->border[1],
             0.0005f,
             0.5f);

          feather_size += point->border[0] + point->border[1];
        }

        const float masks_border = dt_masks_change_size
          (up,
           dt_conf_get_float(DT_MASKS_CONF(form->type, path, border)),
           0.0005f,
           0.5f);

        dt_conf_set_float(DT_MASKS_CONF(form->type, path, border), masks_border);
        // a resize restores the baseline's borders wholesale, so drop it
        // here as _path_modify_property does for the same property
        _resize_state_invalidate(form);
        dt_toast_log(_("fade-out border: %3.2f%%"),
                     feather_size * 50.0f / g_list_length(form->points));
      }
      else if(dt_modifier_is(state, GDK_CONTROL_MASK | GDK_SHIFT_MASK) &&
              gui->edit_mode == DT_MASKS_EDIT_FULL)
      {
        // legacy resize: scale all nodes towards/away from the centroid
        if(!_path_resize_centroid(form, up))
          return 1;
        // the scaled outline is the new baseline for shrink/grow
        _resize_state_invalidate(form);
      }
      else if(gui->edit_mode == DT_MASKS_EDIT_FULL)
      {
        // grow/shrink: rasterize, inset/outset, re-vectorize
        if(!_path_resize_morph(form, up))
          return 1;
      }
      else
      {
        return 0;
      }

      dt_dev_add_masks_history_item(darktable.develop, module, TRUE);

      // we recreate the form points
      dt_masks_gui_form_create(form, gui, index, module);
    }
    return 1;
  }
  return 0;
}

static int _path_events_button_pressed(dt_iop_module_t *module,
                                       const float pzx,
                                       const float pzy,
                                       const double pressure,
                                       const int which,
                                       const int type,
                                       const uint32_t state,
                                       dt_masks_form_t *form,
                                       const dt_mask_id_t parentid,
                                       dt_masks_form_gui_t *gui,
                                       const int index)
{
  if(type == GDK_2BUTTON_PRESS
     || type == GDK_3BUTTON_PRESS)
    return 1;

  if(!gui) return 0;

  dt_masks_form_gui_points_t *gpt = g_list_nth_data(gui->points, index);
  if(!gpt) return 0;

  float wd, ht, iwidth, iheight;
  dt_masks_get_image_size(&wd, &ht, &iwidth, &iheight);

  const float masks_border =
    MIN(dt_conf_get_float(DT_MASKS_CONF(form->type, path, border)), 0.5f);

  if(gui->creation
     && which == GDK_BUTTON_PRIMARY
     && form->points == NULL
     && (dt_modifier_is(state, GDK_CONTROL_MASK | GDK_SHIFT_MASK)
         || dt_modifier_is(state, GDK_SHIFT_MASK)))
  {
    // set some absolute or relative position for the source of the clone mask
    if(form->type & DT_MASKS_CLONE)
      dt_masks_set_source_pos_initial_state(gui, state, pzx, pzy);

    return 1;
  }
  else if(gui->creation
          && (which == GDK_BUTTON_SECONDARY || gui->creation_closing_form))
  {
    // we don't want a form with less than 3 points
    if(g_list_shorter_than(form->points, 4))
    {
      // we don't really have a way to know if the user wants to
      // cancel the continuous add here or just cancelling this mask,
      // let's assume that this is not a mistake and cancel the
      // continuous add
      gui->creation_continuous = FALSE;
      gui->creation_continuous_module = NULL;
      dt_masks_set_edit_mode(module, DT_MASKS_EDIT_FULL);
      dt_masks_iop_update(module);
      dt_control_queue_redraw_center();
      return 1;
    }
    else
    {
      // we delete last point (the one we are currently dragging)
      dt_masks_point_path_t *point = g_list_last(form->points)->data;
      form->points = g_list_remove(form->points, point);
      free(point);
      point = NULL;

      gui->point_dragging = -1;

      _path_init_ctrl_points(form);

      dt_masks_gui_form_create(form, gui, index, module);

      // we save the form and quit creation mode
      dt_iop_module_t *crea_module = gui->creation_module;
      dt_masks_gui_form_save_creation(darktable.develop, crea_module, form, gui);

      if(crea_module)
      {
        dt_dev_add_history_item(darktable.develop, crea_module, TRUE);
        // and we switch in edit mode to show all the forms
        // spots and retouch have their own handling of creation_continuous
        if(gui->creation_continuous
           && (dt_iop_module_is(crea_module, "spots")
               || dt_iop_module_is(crea_module, "retouch")))
          dt_masks_set_edit_mode_single_form(crea_module, form->formid, DT_MASKS_EDIT_FULL);
        else if(!gui->creation_continuous)
          dt_masks_set_edit_mode(crea_module, DT_MASKS_EDIT_FULL);
        dt_masks_iop_update(crea_module);
      }

      gui->creation_module = NULL;

      if(gui->creation_continuous)
      {
        //spot and retouch manage creation_continuous in their own way
        if(crea_module
           && !dt_iop_module_is(crea_module, "spots")
           && !dt_iop_module_is(crea_module, "retouch"))
        {
          dt_iop_gui_blend_data_t *bd = crea_module->blend_data;
          for(int n = 0; n < DEVELOP_MASKS_NB_SHAPES; n++)
            if(bd->masks_type[n] == form->type)
              gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(bd->masks_shapes[n]), TRUE);

          gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(bd->masks_edit), FALSE);
          dt_masks_form_t *newform = dt_masks_create(form->type);
          dt_masks_change_form_gui(newform);
          darktable.develop->form_gui->creation = TRUE;
          darktable.develop->form_gui->creation_module = crea_module;
          darktable.develop->form_gui->creation_continuous = TRUE;
          darktable.develop->form_gui->creation_continuous_module = crea_module;
        }
        else
        {
          dt_masks_form_t *form_new = dt_masks_create(form->type);
          dt_masks_change_form_gui(form_new);
          darktable.develop->form_gui->creation_module = gui->creation_continuous_module;
        }
      }
      else if(form->type & (DT_MASKS_CLONE | DT_MASKS_NON_CLONE))
      {
        dt_masks_form_t *grp = darktable.develop->form_visible;
        if(!grp || !(grp->type & DT_MASKS_GROUP)) return 1;
        int pos3 = 0, pos2 = -1;
        for(GList *fs = grp->points; fs; fs = g_list_next(fs))
        {
          dt_masks_point_group_t *pt = fs->data;
          if(pt->formid == form->formid)
          {
            pos2 = pos3;
            break;
          }
          pos3++;
        }
        if(pos2 < 0) return 1;
        dt_masks_form_gui_t *gui2 = darktable.develop->form_gui;
        if(!gui2) return 1;
        gui2->group_selected = pos2;

        dt_masks_select_form(crea_module,
                             dt_masks_get_from_id(darktable.develop, form->formid));
      }

      dt_control_queue_redraw_center();
    }
  }
  else if(which == GDK_BUTTON_PRIMARY)
  {
    if(gui->creation)
    {
      dt_masks_point_path_t *bzpt = malloc(sizeof(dt_masks_point_path_t));
      int nb = g_list_length(form->points);
      // change the values
      float pts[2] = { pzx * wd, pzy * ht };
      dt_dev_distort_backtransform(darktable.develop, pts, 1);

      bzpt->corner[0] = pts[0] / iwidth;
      bzpt->corner[1] = pts[1] / iheight;
      bzpt->ctrl1[0] = bzpt->ctrl1[1] = bzpt->ctrl2[0] = bzpt->ctrl2[1] = -1.0;
      bzpt->state = DT_MASKS_POINT_STATE_NORMAL;

      bzpt->border[0] = bzpt->border[1] = MAX(0.0005f, masks_border);

      // if that's the first point we should add another one as base point
      if(nb == 0)
      {
        dt_masks_point_path_t *bzpt2 = malloc(sizeof(dt_masks_point_path_t));
        bzpt2->corner[0] = pts[0] / iwidth;
        bzpt2->corner[1] = pts[1] / iheight;
        bzpt2->ctrl1[0] = bzpt2->ctrl1[1] = bzpt2->ctrl2[0] = bzpt2->ctrl2[1] = -1.0;
        bzpt2->border[0] = bzpt2->border[1] = MAX(0.0005f, masks_border);
        bzpt2->state = DT_MASKS_POINT_STATE_NORMAL;
        form->points = g_list_append(form->points, bzpt2);

        if(form->type & DT_MASKS_CLONE)
        {
          dt_masks_set_source_pos_initial_value(gui, DT_MASKS_PATH, form, pzx, pzy);
        }
        else
        {
          // not used by regular masks
          form->source[0] = form->source[1] = 0.0f;
        }
        nb++;
      }
      form->points = g_list_append(form->points, bzpt);

      // if this is a ctrl click, the last created point is a sharp one
      if(dt_modifier_is(state, GDK_CONTROL_MASK))
      {
        dt_masks_point_path_t *bzpt3 = g_list_nth_data(form->points, nb - 1);
        bzpt3->ctrl1[0] = bzpt3->ctrl2[0] = bzpt3->corner[0];
        bzpt3->ctrl1[1] = bzpt3->ctrl2[1] = bzpt3->corner[1];
        bzpt3->state = DT_MASKS_POINT_STATE_USER;
      }

      gui->point_dragging = nb;

      _path_init_ctrl_points(form);

      // we recreate the form points
      dt_masks_gui_form_create(form, gui, index, module);

      dt_control_queue_redraw_center();
      return 1;
    }
    else if((gui->form_selected || gui->source_selected) && gui->edit_mode == DT_MASKS_EDIT_FULL &&
            dt_modifiers_include(state, GDK_CONTROL_MASK))
    {
      // Modifier scheme (matches the rotate combo used elsewhere for masks):
      // - CTRL: rotate only the shape under the pointer (source or target)
      // - CTRL+SHIFT: rotate both shapes together about their centroids
      gui->rotate_about_source = FALSE;
      if(dt_modifiers_include(state, GDK_SHIFT_MASK))
      {
        gui->form_rotating = TRUE;
        gui->counter_rotate_source = FALSE; // joint rotation
        // If the joint rotation was grabbed on the source, the mouse circles the
        // source centroid; measure its angular sweep there so the rotation gain
        // matches grabbing the target (see rotate_about_source in masks.h).
        gui->rotate_about_source = gui->source_selected;
      }
      else if(gui->source_selected)
      {
        gui->source_rotating = TRUE; // source only
      }
      else
      {
        gui->form_rotating = TRUE;
        gui->counter_rotate_source = TRUE; // target only, source stays put
      }

      gui->point_edited = -1;
      gui->seg_selected = -1;

      // the rotation pivot is recomputed each motion event from the displayed
      // outline (see the form_rotating/source_rotating branches in mouse_moved);
      // here we only record the initial mouse position for the incremental delta
      gui->scrollx = gui->scrolly = 0.0f;
      gui->dx = pzx;
      gui->dy = pzy;
      return 1;
    }
    else if(gui->source_selected && gui->edit_mode == DT_MASKS_EDIT_FULL)
    {
      if(!gpt) return 0;
      // we start the form dragging
      gui->source_dragging = TRUE;
      gui->point_edited = -1;
      // Anchor the drag on the (unrotated) source position rather than the
      // displayed corner gpt->source[2]: when the source is rotated
      // (source[2] != 0) the displayed corner differs from form->source, so
      // grabbing the corner would snap the anchor onto it and make the source
      // jump on every click. Use the forward-transformed source position so the
      // offset is computed against the same point that form->source represents.
      float anchor[2] = { form->source[0] * iwidth, form->source[1] * iheight };
      dt_dev_distort_transform(darktable.develop, anchor, 1);
      gui->dx = anchor[0] - gui->posx;
      gui->dy = anchor[1] - gui->posy;
      return 1;
    }
    else if(gui->form_selected && gui->edit_mode == DT_MASKS_EDIT_FULL)
    {
      gui->form_dragging = TRUE;
      gui->point_edited = -1;
      // gpt is only refreshed by a redraw (dt_masks_gui_form_create, from
      // post_expose). If the shape or the view changed since, as after an
      // edit elsewhere or on the first click in edit mode, its corner is stale
      // and the drag would jump the shape away, so it is refreshed here, for
      // one shape only. gpt stays the same struct
      dt_masks_gui_form_create(form, gui, index, module);
      if(!gpt->points || gpt->points_count == 0) return 0;
      gui->dx = gpt->points[2] - gui->posx;
      gui->dy = gpt->points[3] - gui->posy;
      return 1;
    }
    else if(gui->point_selected >= 0)
    {
      // if ctrl is pressed, we change the type of point
      if(gui->point_edited == gui->point_selected
         && dt_modifier_is(state, GDK_CONTROL_MASK))
      {
        dt_masks_point_path_t *point
            = (dt_masks_point_path_t *)g_list_nth_data(form->points, gui->point_edited);
        if(point == NULL)
        {
          gui->point_selected = -1;
          return 1;
        }
        if(point->state != DT_MASKS_POINT_STATE_NORMAL)
        {
          point->state = DT_MASKS_POINT_STATE_NORMAL;
          _path_init_ctrl_points(form);
        }
        else
        {
          point->ctrl1[0] = point->ctrl2[0] = point->corner[0];
          point->ctrl1[1] = point->ctrl2[1] = point->corner[1];
          point->state = DT_MASKS_POINT_STATE_USER;
        }
        dt_dev_add_masks_history_item(darktable.develop, module, TRUE);

        // we recreate the form points
        dt_masks_gui_form_create(form, gui, index, module);
        gpt->clockwise = _path_is_clockwise(form);
        return 1;
      }
      // we register the current position to avoid accidental move
      if(gui->point_edited < 0 && gui->scrollx == 0.0f && gui->scrolly == 0.0f)
      {
        gui->scrollx = pzx;
        gui->scrolly = pzy;
      }
      gui->point_edited = gui->point_dragging = gui->point_selected;
      gpt->clockwise = _path_is_clockwise(form);
      dt_control_queue_redraw_center();
      return 1;
    }
    else if(gui->feather_selected >= 0)  // Bézier control point
    {
      gui->feather_dragging = gui->feather_selected;

      gui->bezier_mode = DT_MASKS_BEZIER_NONE;
      if(dt_modifier_is(state, GDK_SHIFT_MASK))
        gui->bezier_mode = DT_MASKS_BEZIER_SINGLE;
      else if(dt_modifier_is(state, GDK_CONTROL_MASK))
        gui->bezier_mode = DT_MASKS_BEZIER_SYMMETRIC;
      else if(dt_modifier_is(state, GDK_CONTROL_MASK | GDK_SHIFT_MASK))
        gui->bezier_mode = DT_MASKS_BEZIER_SING_SYMM;

      dt_masks_point_path_t *point
          = (dt_masks_point_path_t *)g_list_nth_data(form->points, gui->feather_selected);
      gui->bezier_ctrl_angle = _get_ctrl_angle(point->corner[0], point->corner[1],
                                             point->ctrl1[0], point->ctrl1[1],
                                             point->ctrl2[0], point->ctrl2[1],
                                             iwidth/iheight);
      gui->bezier_ctrl_scale = _get_ctrl_scale(point->corner[0], point->corner[1],
                                             point->ctrl1[0], point->ctrl1[1],
                                             point->ctrl2[0], point->ctrl2[1],
                                             iwidth/iheight);
      // a handle on its corner, or within rounding of it, has no usable
      // length or direction, so there is no ratio or angle to keep: moving
      // the other one with it would throw that one to infinity. Lengths are
      // in image heights, as in _get_ctrl_scale(), so the limit is a pixel
      const float aspect = iwidth / iheight;
      const float len1 = dt_fast_hypotf((point->ctrl1[0] - point->corner[0]) * aspect,
                                        point->ctrl1[1] - point->corner[1]);
      const float len2 = dt_fast_hypotf((point->ctrl2[0] - point->corner[0]) * aspect,
                                        point->ctrl2[1] - point->corner[1]);
      if(!(len1 >= 1.0f / iheight && len2 >= 1.0f / iheight)
         && (gui->bezier_mode == DT_MASKS_BEZIER_NONE
             || gui->bezier_mode == DT_MASKS_BEZIER_SING_SYMM))
        gui->bezier_mode = DT_MASKS_BEZIER_SINGLE;

      dt_control_queue_redraw_center();
      return 1;
    }
    else if(gui->point_border_selected >= 0)
    {
      gui->point_edited = -1;
      gui->point_border_dragging = gui->point_border_selected;
      dt_control_queue_redraw_center();
      return 1;
    }
    else if(gui->seg_selected >= 0)
    {
      gui->point_edited = -1;
      // add a node with SHIFT+click on a segment. This used to be CTRL+click,
      // but CTRL is now reserved for the rotate gesture, and SHIFT matches the
      // add-node modifier used by brushes.
      if(dt_modifier_is(state, GDK_SHIFT_MASK))
      {
        // we add a new point to the path
        dt_masks_point_path_t *bzpt = malloc(sizeof(dt_masks_point_path_t));
        // change the values
        float pts[2] = { pzx * wd, pzy * ht };
        dt_dev_distort_backtransform(darktable.develop, pts, 1);

        bzpt->corner[0] = pts[0] / iwidth;
        bzpt->corner[1] = pts[1] / iheight;
        bzpt->ctrl1[0] = bzpt->ctrl1[1] = bzpt->ctrl2[0] = bzpt->ctrl2[1] = -1.0;
        bzpt->state = DT_MASKS_POINT_STATE_NORMAL;

        // interpolate the border width of the two neighbour points'
        const GList* first = g_list_nth(form->points, gui->seg_selected);
        // next, wrapping around if on last element
        const GList* second = g_list_next_wraparound(first, form->points);
        dt_masks_point_path_t *left = first->data;
        dt_masks_point_path_t *right = second->data;
        bzpt->border[0] = MAX(0.0005f, (left->border[0] + right->border[0]) * 0.5);
        bzpt->border[1] = MAX(0.0005f, (left->border[1] + right->border[1]) * 0.5);

        form->points = g_list_insert(form->points, bzpt, gui->seg_selected + 1);
        _path_init_ctrl_points(form);
        dt_masks_gui_form_create(form, gui, index, module);
        gui->point_edited = gui->point_dragging =
          gui->point_selected = gui->seg_selected + 1;
        gui->seg_selected = -1;
        dt_control_queue_redraw_center();
      }
      else
      {
        // we move the entire segment
        gui->seg_dragging = gui->seg_selected;
        gui->dx = gpt->points[gui->seg_selected * 6 + 2] - gui->posx;
        gui->dy = gpt->points[gui->seg_selected * 6 + 3] - gui->posy;
      }
      return 1;
    }
    gui->point_edited = -1;
  }
  else if(which == GDK_BUTTON_SECONDARY && gui->point_selected >= 0)
  {
    // we remove the point (and the entire form if there is too few points)
    if(g_list_shorter_than(form->points, 4))
    {
      // if the form doesn't belong to a group, we don't delete it
      if(!dt_is_valid_maskid(parentid)) return 1;

      // we hide the form
      if(!(darktable.develop->form_visible->type & DT_MASKS_GROUP))
        dt_masks_change_form_gui(NULL);
      else if(g_list_shorter_than(darktable.develop->form_visible->points, 2))
        dt_masks_change_form_gui(NULL);
      else
      {
        const int emode = gui->edit_mode;
        dt_masks_clear_form_gui(darktable.develop);
        for(GList *forms = darktable.develop->form_visible->points;
            forms;
            forms = g_list_next(forms))
        {
          dt_masks_point_group_t *guipt = forms->data;
          if(guipt->formid == form->formid)
          {
            darktable.develop->form_visible->points
                = g_list_remove(darktable.develop->form_visible->points, guipt);
            free(guipt);
            break;
          }
        }
        gui->edit_mode = emode;
      }

      // we delete or remove the shape
      _resize_state_invalidate(form);
      dt_masks_remove_shape(module, form, parentid);
      dt_control_queue_redraw_center();
      return 1;
    }
    dt_masks_point_path_t *point
        = (dt_masks_point_path_t *)g_list_nth_data(form->points, gui->point_selected);
    if(point == NULL)
    {
      gui->point_selected = -1;
      return 1;
    }
    form->points = g_list_remove(form->points, point);
    free(point);
    gui->point_selected = -1;
    _path_init_ctrl_points(form);

    _resize_state_invalidate(form);
    dt_dev_add_masks_history_item(darktable.develop, module, TRUE);

    // we recreate the form points
    dt_masks_gui_form_create(form, gui, index, module);
    gpt->clockwise = _path_is_clockwise(form);

    return 1;
  }
  else if(which == GDK_BUTTON_SECONDARY && gui->feather_selected >= 0)  // right-click to reset Bézier controls
  {
    dt_masks_point_path_t *point
        = (dt_masks_point_path_t *)g_list_nth_data(form->points, gui->feather_selected);
    if(point != NULL
       && point->state != DT_MASKS_POINT_STATE_NORMAL)
    {
      point->state = DT_MASKS_POINT_STATE_NORMAL;
      _path_init_ctrl_points(form);

      dt_dev_add_masks_history_item(darktable.develop, module, TRUE);

      // we recreate the form points
      dt_masks_gui_form_create(form, gui, index, module);
      gpt->clockwise = _path_is_clockwise(form);
    }
    return 1;
  }
  else if(which == GDK_BUTTON_SECONDARY
          && dt_is_valid_maskid(parentid)
          && gui->edit_mode == DT_MASKS_EDIT_FULL)
  {
    // we hide the form
    if(!(darktable.develop->form_visible->type & DT_MASKS_GROUP))
      dt_masks_change_form_gui(NULL);
    else if(g_list_shorter_than(darktable.develop->form_visible->points, 2))
      dt_masks_change_form_gui(NULL);
    else
    {
      dt_masks_clear_form_gui(darktable.develop);
      for(GList *forms = darktable.develop->form_visible->points;
          forms;
          forms = g_list_next(forms))
      {
        dt_masks_point_group_t *guipt = forms->data;
        if(guipt->formid == form->formid)
        {
          darktable.develop->form_visible->points
              = g_list_remove(darktable.develop->form_visible->points, guipt);
          free(guipt);
          break;
        }
      }
      gui->edit_mode = DT_MASKS_EDIT_FULL;
    }

    // we remove the shape
    dt_masks_remove_shape(module, form, parentid);
    return 1;
  }

  return 0;
}

static int _path_events_button_released(dt_iop_module_t *module,
                                        const float pzx,
                                        const float pzy,
                                        const int which,
                                        const uint32_t state,
                                        dt_masks_form_t *form,
                                        const dt_mask_id_t parentid,
                                        dt_masks_form_gui_t *gui,
                                        const int index)
{
  if(!gui) return 0;
  if(gui->creation) return 1;

  dt_masks_form_gui_points_t *gpt = g_list_nth_data(gui->points, index);
  if(!gpt) return 0;

  if(gui->form_dragging)
  {
    // the move was already applied incrementally, tick by tick, in
    // mouse_moved (each tick recomputes its own delta from the *current*
    // corner, so the shape is already at the correct final position by the
    // time the button comes up) -- just finalise. Do NOT recompute pts from
    // this release event's own pzx/pzy and re-apply a second, independent
    // delta here: that used the constant press-time anchor (gui->dx/dy)
    // against whatever position this one event happens to carry, so any
    // discrepancy between it and the last mouse_moved tick's position -- a
    // slightly stale/short release event is enough -- silently re-moved the
    // already-correctly-placed shape a second time, observed live as the
    // shape snapping to a wrong position (typically the image's top-left
    // corner) right on mouse-up.
    gui->form_dragging = FALSE;

    dt_dev_add_masks_history_item(darktable.develop, module, TRUE);

    // we recreate the form points
    dt_masks_gui_form_create(form, gui, index, module);

    return 1;
  }
  else if(gui->form_rotating)
  {
    // rotation was applied incrementally in mouse_moved; just finalise
    gui->form_rotating = FALSE;
    gui->rotate_about_source = FALSE;
    gui->scrollx = gui->scrolly = 0.0f;
    // the shape changed, so the shrink/grow baseline is stale
    _resize_state_invalidate(form);

    dt_dev_add_masks_history_item(darktable.develop, module, TRUE);
    dt_masks_gui_form_create(form, gui, index, module);

    return 1;
  }
  else if(gui->source_rotating)
  {
    gui->source_rotating = FALSE;
    gui->scrollx = gui->scrolly = 0.0f;

    dt_dev_add_masks_history_item(darktable.develop, module, TRUE);
    dt_masks_gui_form_create(form, gui, index, module);

    return 1;
  }
  else if(gui->source_dragging)
  {
    // same reasoning as gui->form_dragging just above: mouse_moved already
    // set form->source fresh on every tick, so recomputing it again here
    // from this release event's own pzx/pzy is redundant and risks
    // re-moving the already-correctly-placed source a second time if this
    // event's position ever diverges from the last tick's.
    gui->source_dragging = FALSE;

    dt_dev_add_masks_history_item(darktable.develop, module, TRUE);

    // we recreate the form points
    dt_masks_gui_form_create(form, gui, index, module);

    return 1;
  }
  else if(gui->seg_dragging >= 0)
  {
    gui->seg_dragging = -1;
    gpt->clockwise = _path_is_clockwise(form);
    _resize_state_invalidate(form);
    dt_dev_add_masks_history_item(darktable.develop, module, TRUE);
    return 1;
  }
  else if(gui->point_dragging >= 0)
  {
    // the move was already applied, tick by tick, in mouse_moved (each tick
    // sets point->corner/ctrl1/ctrl2 to their fresh absolute position) -- the
    // node is already at the correct final position by the time the button
    // comes up. Do NOT recompute pts from this release event's own pzx/pzy
    // and re-apply a second, independent delta on top here: same anti-pattern
    // as gui->form_dragging above, just at node granularity -- an event whose
    // position happens to differ from the last mouse_moved tick (e.g. a
    // spurious/stale release carrying a leftover (0,0)) silently re-moved the
    // already-correctly-placed node a second time, observed live as the node
    // snapping to the image's top-left corner right on mouse-up.
    gui->point_dragging = -1;
    if(gui->scrollx != 0.0f || gui->scrolly != 0.0f)
    {
      gui->scrollx = gui->scrolly = 0;
      return 1;
    }
    gui->scrollx = gui->scrolly = 0;

    _resize_state_invalidate(form);
    dt_dev_add_masks_history_item(darktable.develop, module, TRUE);

    // we recreate the form points
    dt_masks_gui_form_create(form, gui, index, module);
    gpt->clockwise = _path_is_clockwise(form);

    return 1;
  }
  else if(gui->feather_dragging >= 0)  // Bézier control point
  {
    dt_masks_point_path_t *point
        = (dt_masks_point_path_t *)g_list_nth_data(form->points, gui->feather_dragging);
    gui->feather_dragging = -1;
    gui->bezier_mode = DT_MASKS_BEZIER_NONE;
    point->state = DT_MASKS_POINT_STATE_USER;

    _path_init_ctrl_points(form);

    _resize_state_invalidate(form);
    dt_dev_add_masks_history_item(darktable.develop, module, TRUE);

    // we recreate the form points
    dt_masks_gui_form_create(form, gui, index, module);
    gpt->clockwise = _path_is_clockwise(form);

    return 1;
  }
  else if(gui->point_border_dragging >= 0)
  {
    gui->point_border_dragging = -1;

    // we save the move
    dt_dev_add_masks_history_item(darktable.develop, module, TRUE);
    return 1;
  }

  return 0;
}

static int _path_events_mouse_moved(dt_iop_module_t *module,
                                    float pzx,
                                    float pzy,
                                    const double pressure,
                                    const int which,
                                    const float zoom_scale,
                                    dt_masks_form_t *form,
                                    const dt_mask_id_t parentid,
                                    dt_masks_form_gui_t *gui,
                                    const int index)
{
  // centre view will have zoom_scale * backbuf_width pixels, we want
  // the handle offset to scale with DPI:
  const float as = dt_masks_sensitive_dist(zoom_scale);

  if(!gui) return 0;
  dt_masks_form_gui_points_t *gpt = g_list_nth_data(gui->points, index);
  if(!gpt) return 0;

  float wd, ht, iwidth, iheight;
  dt_masks_get_image_size(&wd, &ht, &iwidth, &iheight);

  if(gui->point_dragging >= 0)
  {
    float pts[2] = { pzx * wd, pzy * ht };
    if(gui->creation && !g_list_shorter_than(form->points, 4))
    {
      // if we are near the first point, we have to say that the form should be closed
      if(pts[0] - gpt->points[2] < as
         && pts[0] - gpt->points[2] > -as
         && pts[1] - gpt->points[3] < as
         && pts[1] - gpt->points[3] > -as)
      {
        gui->creation_closing_form = TRUE;
      }
      else
      {
        gui->creation_closing_form = FALSE;
      }
    }

    dt_dev_distort_backtransform(darktable.develop, pts, 1);
    dt_masks_point_path_t *bzpt = g_list_nth_data(form->points, gui->point_dragging);
    pzx = pts[0] / iwidth;
    pzy = pts[1] / iheight;

    // if first point, adjust the source accordingly
    if((form->type & DT_MASKS_CLONE)
       && gui->point_dragging == 0)
    {
      form->source[0] += (pzx - bzpt->corner[0]);
      form->source[1] += (pzy - bzpt->corner[1]);
    }

    bzpt->ctrl1[0] += pzx - bzpt->corner[0];
    bzpt->ctrl2[0] += pzx - bzpt->corner[0];
    bzpt->ctrl1[1] += pzy - bzpt->corner[1];
    bzpt->ctrl2[1] += pzy - bzpt->corner[1];
    bzpt->corner[0] = pzx;
    bzpt->corner[1] = pzy;

    _path_init_ctrl_points(form);

    // we recreate the form points
    dt_masks_gui_form_create(form, gui, index, module);
    dt_control_queue_redraw_center();
    return 1;
  }
  else if(gui->seg_dragging >= 0)
  {
    // we get point0 new values
    const GList *const pt = g_list_nth(form->points, gui->seg_dragging);
    const GList *const pt2 = g_list_next_wraparound(pt, form->points);
    dt_masks_point_path_t *point = pt->data;
    dt_masks_point_path_t *point2 = pt2->data;
    float pts[2] = { pzx * wd + gui->dx, pzy * ht + gui->dy };
    dt_dev_distort_backtransform(darktable.develop, pts, 1);
    const float dx = pts[0] / iwidth - point->corner[0];
    const float dy = pts[1] / iheight - point->corner[1];

    // if first or last segment, adjust the source accordingly as the source point
    // is at the end of the first segment and at the start of the last one.
    if((form->type & DT_MASKS_CLONE)
       && (gui->seg_dragging == 0
           || gui->seg_dragging == (g_list_length(form->points) - 1)))
    {
      form->source[0] += dx;
      form->source[1] += dy;
    }

    // we move all points
    point->corner[0] += dx;
    point->corner[1] += dy;
    point->ctrl1[0]  += dx;
    point->ctrl1[1]  += dy;
    point->ctrl2[0]  += dx;
    point->ctrl2[1]  += dy;

    point2->corner[0] += dx;
    point2->corner[1] += dy;
    point2->ctrl1[0]  += dx;
    point2->ctrl1[1]  += dy;
    point2->ctrl2[0]  += dx;
    point2->ctrl2[1]  += dy;

    _path_init_ctrl_points(form);

    dt_dev_add_masks_history_item(darktable.develop, module, TRUE);

    // we recreate the form points
    dt_masks_gui_form_create(form, gui, index, module);

    dt_control_queue_redraw_center();
    return 1;
  }
  else if(gui->feather_dragging >= 0)
  {
    float pts[2] = { pzx * wd, pzy * ht };
    dt_dev_distort_backtransform(darktable.develop, pts, 1);
    dt_masks_point_path_t *point
        = (dt_masks_point_path_t *)g_list_nth_data(form->points, gui->feather_dragging);

    _update_bezier_ctrl_points(point, pts[0] / iwidth, pts[1] / iheight,
                               gui->bezier_ctrl, gui->bezier_mode,
                               gui->bezier_ctrl_angle, gui->bezier_ctrl_scale, iwidth/iheight);
    point->state = DT_MASKS_POINT_STATE_USER;

    _path_init_ctrl_points(form);
    // we recreate the form points
    dt_masks_gui_form_create(form, gui, index, module);
    dt_control_queue_redraw_center();
    return 1;
  }
  else if(gui->point_border_dragging >= 0)
  {
    const int k = gui->point_border_dragging;

    // now we want to know the position reflected on actual corner/border segment
    const float a = (gpt->border[k * 6 + 1] - gpt->points[k * 6 + 3])
                    / (float)(gpt->border[k * 6] - gpt->points[k * 6 + 2]);
    const float b = gpt->points[k * 6 + 3] - a * gpt->points[k * 6 + 2];

    float pts[2] = { (a * pzy * ht + pzx * wd - b * a) / (a * a + 1.0), a * pts[0] + b };

    dt_dev_distort_backtransform(darktable.develop, pts, 1);

    dt_masks_point_path_t *point = g_list_nth_data(form->points, k);
    const float nx = point->corner[0] * iwidth;
    const float ny = point->corner[1] * iheight;
    const float nr = dt_fast_hypotf(pts[0] - nx, pts[1] - ny);
    const float bdr = nr / fminf(iwidth,
                                 iheight);

    point->border[0] = point->border[1] = bdr;

    // we recreate the form points
    dt_masks_gui_form_create(form, gui, index, module);
    dt_control_queue_redraw_center();
    return 1;
  }
  else if(gui->form_dragging || gui->source_dragging)
  {
    float pts[2] = { pzx * wd + gui->dx, pzy * ht + gui->dy };
    dt_masks_clamp_move_pts(pts, wd, ht);
    dt_dev_distort_backtransform(darktable.develop, pts, 1);

    // we move all points
    if(gui->form_dragging)
    {
      dt_masks_point_path_t *point = form->points->data;
      const float dx = pts[0] / iwidth - point->corner[0];
      const float dy = pts[1] / iheight - point->corner[1];
      dt_masks_path_translate(form, dx, dy);
    }
    else
    {
      form->source[0] = pts[0] / iwidth;
      form->source[1] = pts[1] / iheight;
    }

    // we recreate the form points
    dt_masks_gui_form_create(form, gui, index, module);
    dt_control_queue_redraw_center();
    return 1;
  }
  else if(gui->source_rotating)
  {
    if(!gpt || gpt->source_count < 6)
    {
      gui->dx = pzx;
      gui->dy = pzy;
      return 1;
    }

    const float cmx = pzx * wd;
    const float cmy = pzy * ht;
    const float pmx = gui->dx * wd;
    const float pmy = gui->dy * ht;

    // Rotate the source around its area centroid (computed from the dense
    // outline, which follows the nb*3 control-point entries). The centroid is
    // rotation-invariant, so the source spins in place; it is the same pivot used
    // by the source display and (approximately) the pixel sampler, so the overlay
    // tracks the cloned/healed result. The destination is untouched.
    const int off = _nb_wctrl_points(g_list_length(form->points));
    float cx = cmx, cy = cmy;
    if(gpt->source_count - off >= 3)
      _path_centroid(&gpt->source[off * 2], gpt->source_count - off, 2, &cx, &cy);

    float dv = atan2f(cmy - cy, cmx - cx) - atan2f(pmy - cy, pmx - cx);
    if(fabsf(dv) > M_PI_F)
      dv -= copysignf(DT_2PI_F, dv);

    form->source[2] += dv;

    gui->dx = pzx;
    gui->dy = pzy;

    dt_masks_gui_form_create(form, gui, index, module);
    dt_control_queue_redraw_center();
    return 1;
  }
  else if(gui->form_rotating)
  {
    // Rotate in screen (backbuffer pixel) space for perfect visual pivot.
    // The outer gpt (fetched at top of function) already has the current display positions.
    if(!gpt || gpt->points_count < 6)
    {
      // not enough data; just swallow the event
      gui->dx = pzx;
      gui->dy = pzy;
      return 1;
    }

    // current and previous mouse in backbuffer pixels
    const float cmx = pzx * wd;
    const float cmy = pzy * ht;
    const float pmx = gui->dx * wd;
    const float pmy = gui->dy * ht;

    // area centroid of the shape on screen, computed from the dense outline
    // (which follows the nb*3 control-point entries) so the destination spins
    // around its rotation-invariant centroid -- the same point the source and
    // the rasterized mask rotate about (see the note in _path_get_pts_border).
    const int nc = g_list_length(form->points);
    const int off = _nb_wctrl_points(nc);
    float cx = cmx, cy = cmy;
    if(gpt->points_count - off >= 3)
      _path_centroid(&gpt->points[off * 2], gpt->points_count - off, 2, &cx, &cy);

    // Pivot used to read the mouse's angular sweep. For a joint rotation grabbed
    // on the source, the mouse circles the source centroid, which is offset from
    // the destination centroid; measuring the sweep about the destination would
    // under-report the angle (smaller subtended angle at a distant pivot) and
    // make the source feel "heavier" to rotate. Measure about the source centroid
    // in that case. The destination geometry is still rotated about cx,cy below.
    float mx = cx, my = cy;
    if(gui->rotate_about_source && gpt->source_count - off >= 3)
      _path_centroid(&gpt->source[off * 2], gpt->source_count - off, 2, &mx, &my);

    float dv = atan2f(cmy - my, cmx - mx) - atan2f(pmy - my, pmx - mx);
    if(fabsf(dv) > M_PI_F)
      dv -= copysignf(DT_2PI_F, dv);
    const float c = cosf(dv);
    const float s = sinf(dv);

    // The source is derived from the destination shape (translated by the
    // source-to-target offset), so rotating the destination geometry already
    // rotates the source by the same amount around its own centroid -- provided
    // that offset stays constant. Remember the reference corner (first node,
    // which anchors the offset) so we can hold the offset fixed below; otherwise
    // the source would orbit the destination instead of spinning in place.
    dt_masks_point_path_t *const pt0 = form->points ? form->points->data : NULL;
    const float ref_old[2] = { pt0 ? pt0->corner[0] : 0.f, pt0 ? pt0->corner[1] : 0.f };

    // Rotate each node's three control points (ctrl1, corner, ctrl2) around the
    // screen centroid and project them back to image coordinates in one batch,
    // then scatter the result into the path nodes.
    float *const npts = dt_alloc_align_float((size_t)nc * 6);
    if(npts)
    {
      dt_masks_rotate_ctrl_points(
        darktable.develop, gpt->points, gpt->points_count, nc, cx, cy, c, s, iwidth, iheight, npts);

      int k = 0;
      for(GList *l = form->points; l; l = g_list_next(l), k++)
      {
        dt_masks_point_path_t *pt = l->data;
        pt->ctrl1[0] = npts[k * 6 + 0];
        pt->ctrl1[1] = npts[k * 6 + 1];
        pt->corner[0] = npts[k * 6 + 2];
        pt->corner[1] = npts[k * 6 + 3];
        pt->ctrl2[0] = npts[k * 6 + 4];
        pt->ctrl2[1] = npts[k * 6 + 5];
      }
      dt_free_align(npts);
    }

    // Source bookkeeping only matters for clone/heal forms (those with a source).
    // - joint rotation: both shapes rotate by dv. The source inherits the
    //   rotation from the destination geometry, so source[2] is left untouched.
    // - target-only rotation: cancel that inherited rotation so the source keeps
    //   its current orientation.
    if(form->type & DT_MASKS_CLONE)
    {
      if(gui->counter_rotate_source)
        form->source[2] -= dv;

      // Hold the source-to-target offset constant by shifting the source anchor
      // by the displacement of the reference corner. This keeps the source
      // centroid in place (it spins or stays, but never orbits).
      if(pt0)
      {
        form->source[0] += pt0->corner[0] - ref_old[0];
        form->source[1] += pt0->corner[1] - ref_old[1];
      }
    }

    // remember current mouse (backbuffer-normalized) for next incremental step
    gui->dx = pzx;
    gui->dy = pzy;

    dt_masks_gui_form_create(form, gui, index, module);
    dt_control_queue_redraw_center();
    return 1;
  }

  gui->form_selected = FALSE;
  gui->border_selected = FALSE;
  gui->source_selected = FALSE;
  gui->feather_selected = -1;
  gui->point_selected = -1;
  gui->seg_selected = -1;
  gui->point_border_selected = -1;
  // are we near a point or feather ?
  const guint nb = g_list_length(form->points);

  pzx *= wd;
  pzy *= ht;

  if((gui->group_selected == index) && gui->point_edited >= 0)
  {
    const int k = gui->point_edited;
    // we only select feather if the point is not "sharp"
    if(gpt->points[k * 6 + 2] != gpt->points[k * 6 + 4]
       && gpt->points[k * 6 + 3] != gpt->points[k * 6 + 5])
    {
      if(pzx - gpt->points[k * 6] > -as
         && pzx - gpt->points[k * 6] < as
         && pzy - gpt->points[k * 6 + 1] > -as
         && pzy - gpt->points[k * 6 + 1] < as)
      {
        gui->feather_selected = k;
        gui->bezier_ctrl = DT_MASKS_PATH_CTRL1;
        return 1;
      }

      if(pzx - gpt->points[k * 6 + 4] > -as
         && pzx - gpt->points[k * 6 + 4] < as
         && pzy - gpt->points[k * 6 + 5] > -as
         && pzy - gpt->points[k * 6 + 5] < as)
      {
        gui->feather_selected = k;
        gui->bezier_ctrl = DT_MASKS_PATH_CTRL2;
        return 1;
      }
    }
    // corner ??
    if(pzx - gpt->points[k * 6 + 2] > -as
       && pzx - gpt->points[k * 6 + 2] < as
       && pzy - gpt->points[k * 6 + 3] > -as
       && pzy - gpt->points[k * 6 + 3] < as)
    {
      gui->point_selected = k;
      return 1;
    }
  }

  for(int k = 0; k < nb; k++)
  {
    // corner ??
    if(!gui->select_only_border
       && pzx - gpt->points[k * 6 + 2] > -as
       && pzx - gpt->points[k * 6 + 2] < as
       && pzy - gpt->points[k * 6 + 3] > -as
       && pzy - gpt->points[k * 6 + 3] < as)
    {
      gui->point_selected = k;
      return 1;
    }

    // border corner ??
    if(pzx - gpt->border[k * 6] > -as
       && pzx - gpt->border[k * 6] < as
       && pzy - gpt->border[k * 6 + 1] > -as
       && pzy - gpt->border[k * 6 + 1] < as)
    {
      gui->point_border_selected = k;
      return 1;
    }
  }

  // are we inside the form or the borders or near a segment ???
  gboolean in = FALSE, inb = FALSE, ins = FALSE;
  int nearest = 0;
  float dist = 0;
  _path_get_distance(pzx, pzy, as, gui, index, nb, &in, &inb, &nearest, &ins, &dist);
  // Note: segment selection is intentionally NOT gated on select_only_border
  // (SHIFT). SHIFT now also means "add a node on a segment" (matching brushes),
  // and SHIFT is what sets select_only_border -- gating here would make the
  // segment deselect under SHIFT and break add-node. Border handles are matched
  // earlier (and return first), so this only enables SHIFT+click add-node.
  gui->seg_selected = dist < sqf(as) ? nearest : -1;

  // no segment selected, set form or source selection
  if(nearest < 0)
  {
    if(ins)
    {
      gui->form_selected = TRUE;
      gui->source_selected = TRUE;
    }
    else if(inb)
    {
      gui->form_selected = TRUE;
      gui->border_selected = TRUE;
    }
    else if(in)
    {
      gui->form_selected = TRUE;
    }
  }
  if(!gui->form_selected && !gui->border_selected && gui->seg_selected < 0)
    return 0;
  if(gui->edit_mode != DT_MASKS_EDIT_FULL)
    return 0;
  return 1;
}

static void _path_events_post_expose(cairo_t *cr,
                                     const float zoom_scale,
                                     dt_masks_form_gui_t *gui,
                                     const int index,
                                     const int nb)
{
  if(!gui) return;
  dt_masks_form_gui_points_t *gpt = g_list_nth_data(gui->points, index);
  if(!gpt) return;

  // draw path
  if(gpt->points_count > _nb_wctrl_points(nb) + 6)
  {
    int seg = 1, seg2 = 0;
    int start = _nb_wctrl_points(nb);
    for(int i = start; i < gpt->points_count; i++)
    {
      // we decide to highlight the form segment by segment
      if(gpt->points[i * 2 + 1] == gpt->points[seg * 6 + 3]
         && gpt->points[i * 2] == gpt->points[seg * 6 + 2])
      {
        // this is the end of the last segment, so we have to draw it

        dt_masks_stroke_polyline
          (cr, gpt->points, start, i, FALSE, FALSE, FALSE,
           (gui->group_selected == index)
           && (gui->form_selected || gui->form_dragging || gui->seg_selected == seg2),
           zoom_scale);
        // and we update the segment number
        seg = (seg + 1) % nb;
        seg2++;
        start = i;
      }
    }
  }

  // draw corners
  if(gui->group_selected == index && gpt->points_count > _nb_wctrl_points(nb) + 6)
  {
    for(int k = 0; k < nb; k++)
      dt_masks_draw_anchor(cr,
                           k == gui->point_dragging
                           || k == gui->point_selected,
                           zoom_scale,
                           gpt->points[k * 6 + 2],
                           gpt->points[k * 6 + 3]);
  }

  // draw Bézier control points
  if((gui->group_selected == index) && gui->point_edited >= 0)
  {
    const int k = gui->point_edited;

    cairo_move_to(cr, gpt->points[k*6+2], gpt->points[k*6+3]);
    cairo_line_to(cr, gpt->points[k*6], gpt->points[k*6+1]);
    dt_masks_line_stroke(cr, TRUE, FALSE, FALSE, zoom_scale);
    dt_masks_draw_ctrl(cr, gpt->points[k*6], gpt->points[k*6+1], zoom_scale,
                       k == gui->feather_dragging || k == gui->feather_selected);


    cairo_move_to(cr, gpt->points[k*6+2], gpt->points[k*6+3]);
    cairo_line_to(cr, gpt->points[k*6+4], gpt->points[k*6+5]);
    dt_masks_line_stroke(cr, TRUE, FALSE, FALSE, zoom_scale);
    dt_masks_draw_ctrl(cr, gpt->points[k*6+4], gpt->points[k*6+5], zoom_scale,
                       k == gui->feather_dragging || k == gui->feather_selected);
  }

  // draw border and corners
  if((gui->show_all_feathers
      || gui->group_selected == index)
     && gpt->border_count > _nb_wctrl_points(nb) + 6)
  {
    int start = -1;
    for(int i = _nb_wctrl_points(nb); i < gpt->border_count; i++)
    {
      if(gpt->border[i * 2] == DT_INVALID_COORDINATE)
      {
        // break the polyline at each self-intersection cut so cairo
        // doesn't draw a shortcut line_to across the invalid region
        if(start >= 0)
          dt_masks_stroke_polyline(cr, gpt->border, start, i - 1, FALSE, TRUE, FALSE,
                                   gui->border_selected, zoom_scale);
        start = -1;
        if(gpt->border[i * 2 + 1] == DT_INVALID_COORDINATE) break;
        i = gpt->border[i * 2 + 1] - 1;
        continue;
      }
      if(start < 0) start = i;
    }
    if(start >= 0)
      dt_masks_stroke_polyline(cr, gpt->border, start, gpt->border_count - 1, FALSE, TRUE, FALSE,
                               gui->border_selected, zoom_scale);

    // we draw the path segment by segment
    for(int k = 0; k < nb; k++)
    {
      if(gui->point_border_selected == k)
      {
        // visually connect the selected border control point to the original point
        cairo_move_to(cr, gpt->points[k * 6 + 2], gpt->points[k * 6 + 3]);
        cairo_line_to(cr, gpt->border[k * 6],     gpt->border[k * 6 + 1]);
        dt_masks_line_stroke(cr, TRUE, FALSE, FALSE, zoom_scale);
      }

      // draw the border control point
      dt_masks_draw_anchor(cr,
                           gui->point_border_selected == k,
                           zoom_scale,
                           gpt->border[k * 6],
                           gpt->border[k * 6 + 1]);
    }
  }

  // draw a cross where the source will be created
  if(gui->creation
     && darktable.develop->form_visible
     && (darktable.develop->form_visible->type & DT_MASKS_CLONE))
  {
    const int k = nb - 1;
    if((k * 6 + 2) >= 0)
    {
      float x = 0.f, y = 0.f;
      dt_masks_calculate_source_pos_value(gui, DT_MASKS_PATH,
                                          gpt->points[2], gpt->points[3],
                                          gpt->points[k * 6 + 2], gpt->points[k * 6 + 3],
                                          &x, &y, TRUE);
      dt_masks_draw_clone_source_pos(cr, zoom_scale, x, y);
    }
    else
    {
      float x = 0.0f, y = 0.0f;
      dt_masks_calculate_source_pos_value(gui, DT_MASKS_PATH,
                                          gui->posx, gui->posy,
                                          gui->posx, gui->posy,
                                          &x, &y, FALSE);
      dt_masks_draw_clone_source_pos(cr, zoom_scale, x, y);
    }
  }

  // draw the source if needed
  if(!gui->creation && gpt->source_count > _nb_wctrl_points(nb) + 6)
  {
    // look for the destination point closest to the source to avoid
    // the arrow to cross the mask.
    float to_x = 0.0f;
    float to_y = 0.0f;
    float from_x = 0.0f;
    float from_y = 0.0f;

    int width = 0;
    int height = 0;
    int posx = 0;
    int posy = 0;

    // 1. find source path bounding box
    _path_bounding_box(gpt->source, NULL, nb,
                       gpt->source_count, 0,
                       &width, &height, &posx, &posy);

    // 2. source area center
    const float center_x = (float)posx + (float)width / 2.f;
    const float center_y = (float)posy + (float)height / 2.f;

    // 3. dest border, closest to source area center
    dt_masks_closest_point(gpt->points_count,
                           _nb_wctrl_points(nb),
                           gpt->points,
                           center_x, center_y,
                           &to_x, &to_y);

    // 4. source border, closest to point border
    dt_masks_closest_point(gpt->source_count,
                           _nb_wctrl_points(nb),
                           gpt->source,
                           to_x, to_y,
                           &from_x, &from_y);

    // 5. we draw the line between source and dest
    dt_masks_draw_arrow(cr,
                        from_x, from_y,
                        to_x, to_y,
                        zoom_scale,
                        FALSE);

    dt_masks_stroke_arrow(cr, gui, index, zoom_scale);

    // we draw the source
    dt_masks_stroke_polyline
      (cr, gpt->source, _nb_wctrl_points(nb), gpt->source_count - 1, TRUE, FALSE, TRUE,
       (gui->group_selected == index) && (gui->form_selected || gui->form_dragging),
       zoom_scale);
  }
}

static void _path_bounding_box_raw(const float *const points,
                                   const float *border,
                                   const int nb_corner,
                                   const int num_points,
                                   const int num_borders,
                                   float *x_min,
                                   float *x_max,
                                   float *y_min,
                                   float *y_max)
{
  float xmin, xmax, ymin, ymax;
  xmin = ymin = FLT_MAX;
  xmax = ymax = FLT_MIN;

  for(int i = _nb_wctrl_points(nb_corner); i < num_borders; i++)
  {
    // we look at the borders
    const float xx = border[i * 2];
    const float yy = border[i * 2 + 1];
    if(xx == DT_INVALID_COORDINATE)
    {
     if(yy == DT_INVALID_COORDINATE) break; // that means we have to skip the end of the border path
      i = yy - 1;
      continue;
    }
    xmin = MIN(xx, xmin);
    xmax = MAX(xx, xmax);
    ymin = MIN(yy, ymin);
    ymax = MAX(yy, ymax);
  }
  for(int i = _nb_wctrl_points(nb_corner); i < num_points; i++)
  {
    // we look at the path too
    const float xx = points[i * 2];
    const float yy = points[i * 2 + 1];
    xmin = MIN(xx, xmin);
    xmax = MAX(xx, xmax);
    ymin = MIN(yy, ymin);
    ymax = MAX(yy, ymax);
  }

  *x_min = xmin;
  *x_max = xmax;
  *y_min = ymin;
  *y_max = ymax;
}

static void _path_bounding_box(const float *const points,
                               const float *border,
                               const int nb_corner,
                               const int num_points,
                               const int num_borders,
                               int *width,
                               int *height,
                               int *posx,
                               int *posy)
{
  // now we want to find the area, so we search min/max points
  float xmin, xmax, ymin, ymax;
  _path_bounding_box_raw(points, border, nb_corner, num_points,
                         num_borders, &xmin, &xmax, &ymin, &ymax);
  *height = ymax - ymin + 4;
  *width = xmax - xmin + 4;
  *posx = xmin - 2;
  *posy = ymin - 2;
}

static int _get_area(const dt_iop_module_t *const module,
                     const dt_dev_pixelpipe_iop_t *const piece,
                     dt_masks_form_t *const form,
                     int *width,
                     int *height,
                     int *posx,
                     int *posy,
                     const gboolean get_source)
{
  if(!module) return 0;

  // we get buffers for all points
  float *points = NULL, *border = NULL;
  int points_count = 0, border_count = 0;

  if(!_path_get_pts_border(module->dev, form, module->iop_order,
                           DT_DEV_TRANSFORM_DIR_BACK_INCL, piece->pipe,
                           &points, &points_count,
                           &border, &border_count, get_source))
  {
    dt_free_align(points);
    dt_free_align(border);
    return 0;
  }

  const guint nb_corner = g_list_length(form->points);
  _path_bounding_box(points, border, nb_corner, points_count, border_count,
                     width, height, posx, posy);

  dt_free_align(points);
  dt_free_align(border);
  return 1;
}

static int _path_get_source_area(dt_iop_module_t *module,
                                 dt_dev_pixelpipe_iop_t *piece,
                                 dt_masks_form_t *form,
                                 int *width,
                                 int *height,
                                 int *posx,
                                 int *posy)
{
  return _get_area(module, piece, form, width, height, posx, posy, TRUE);
}

static int _path_get_area(const dt_iop_module_t *const module,
                          const dt_dev_pixelpipe_iop_t *const piece,
                          dt_masks_form_t *const form,
                          int *width,
                          int *height,
                          int *posx,
                          int *posy)
{
  return _get_area(module, piece, form, width, height, posx, posy, FALSE);
}

/** we write a falloff segment */
static void _path_falloff(float *const restrict buffer,
                          int *p0,
                          int *p1,
                          const int posx,
                          const int posy,
                          const int bw)
{
  // segment length
  int l = dt_fast_hypotf(p1[0] - p0[0], p1[1] - p0[1]) + 1;

  const float lx = p1[0] - p0[0];
  const float ly = p1[1] - p0[1];

  for(int i = 0; i < l; i++)
  {
    // position
    const int x = (int)((float)i * lx / (float)l) + p0[0] - posx;
    const int y = (int)((float)i * ly / (float)l) + p0[1] - posy;
    const float op = 1.0 - (float)i / (float)l;
    size_t idx = y * bw + x;
    buffer[idx] = fmaxf(buffer[idx], op);
    // this one is to avoid gap due to int rounding
    if(x > 0)
      buffer[idx - 1] = fmaxf(buffer[idx - 1], op);
    // this one is to avoid gap due to int rounding
    if(y > 0)
      buffer[idx - bw] = fmaxf(buffer[idx - bw], op);
  }
}

static int _path_get_mask(const dt_iop_module_t *const module,
                          const dt_dev_pixelpipe_iop_t *const piece,
                          dt_masks_form_t *const form,
                          float **buffer,
                          int *width,
                          int *height,
                          int *posx,
                          int *posy)
{
  if(!module) return 0;
  double start = dt_get_debug_wtime();
  double start2 = start;

  // we get buffers for all points
  float *points = NULL, *border = NULL;
  int points_count, border_count;
  if(!_path_get_pts_border(module->dev, form, module->iop_order,
                           DT_DEV_TRANSFORM_DIR_BACK_INCL, piece->pipe,
                           &points, &points_count,
                           &border, &border_count, FALSE))
  {
    dt_free_align(points);
    dt_free_align(border);
    return 0;
  }

  dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
           "[masks %s] path points took %0.04f sec",
           form->name, dt_get_lap_time(&start));
  start2 = start;

  // now we want to find the area, so we search min/max points
  const guint nb_corner = g_list_length(form->points);
  _path_bounding_box(points, border, nb_corner, points_count, border_count,
                     width, height, posx, posy);

  const int hb = *height;
  const int wb = *width;

  dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
           "[masks %s] path_fill min max took %0.04f sec", form->name,
           dt_get_lap_time(&start2));

  // we allocate the buffer
  const size_t bufsize = (size_t)(*width) * (*height);
  // ensure that the buffer is zeroed, as the following code only
  // actually sets the path+falloff pixels
  float *const restrict bufptr = *buffer = dt_calloc_align_float(bufsize);
  if(*buffer == NULL)
  {
    dt_free_align(points);
    dt_free_align(border);
    return 0;
  }

  // we write all the point around the path into the buffer
  const int nbp = border_count;
  if(nbp > 2)
  {
    int lastx = (int)points[(nbp - 1) * 2];
    int lasty = (int)points[(nbp - 1) * 2 + 1];
    int lasty2 = (int)points[(nbp - 2) * 2 + 1];

    int just_change_dir = 0;
    for(int ii = _nb_wctrl_points(nb_corner);
        ii < 2 * nbp - _nb_wctrl_points(nb_corner);
        ii++)
    {
      // we are writing more than 1 loop in the case the dir in y change
      // exactly at start/end point
      int i = ii;
      if(ii >= nbp)
        i = (ii - _nb_wctrl_points(nb_corner))
          % (nbp - _nb_wctrl_points(nb_corner)) + _nb_wctrl_points(nb_corner);
      const int xx = (int)points[i * 2];
      const int yy = (int)points[i * 2 + 1];

      // we don't store the point if it has the same y value as the last one
      if(yy == lasty) continue;

      // we want to be sure that there is no y jump
      if(yy - lasty > 1 || yy - lasty < -1)
      {
        if(yy < lasty)
        {
          for(int j = yy + 1; j < lasty; j++)
          {
            const int nx = (j - yy) * (lastx - xx) / (float)(lasty - yy) + xx;
            const size_t idx = (size_t)(j - (*posy)) * (*width) + nx - (*posx);
            assert(idx < bufsize);
            bufptr[idx] = 1.0f;
          }
          lasty2 = yy + 2;
          lasty = yy + 1;
        }
        else
        {
          for(int j = lasty + 1; j < yy; j++)
          {
            const int nx = (j - lasty) * (xx - lastx) / (float)(yy - lasty) + lastx;
            const size_t idx = (size_t)(j - (*posy)) * (*width) + nx - (*posx);
            assert(idx < bufsize);
            bufptr[idx] = 1.0f;
          }
          lasty2 = yy - 2;
          lasty = yy - 1;
        }
      }
      // if we change the direction of the path (in y), then we add a extra point
      if((lasty - lasty2) * (lasty - yy) > 0)
      {
        const size_t idx = (size_t)(lasty - (*posy)) * (*width) + lastx + 1 - (*posx);
        assert(idx < bufsize);
        bufptr[idx] = 1.0f;
        just_change_dir = 1;
      }
      // we add the point
      if(just_change_dir && ii == i)
      {
        // if we have changed the direction, we have to be careful
        // that point can be at the same place as the previous one,
        // especially on sharp edges
        const size_t idx = (size_t)(yy - (*posy)) * (*width) + xx - (*posx);
        assert(idx < bufsize);
        float v = bufptr[idx];
        if(v > 0.0)
        {
          if(xx - (*posx) > 0)
          {
            const size_t idx_ = (size_t)(yy - (*posy)) * (*width) + xx - 1 - (*posx);
            assert(idx_ < bufsize);
            bufptr[idx_] = 1.0f;
          }
          else if(xx - (*posx) < (*width) - 1)
          {
            const size_t idx_ = (size_t)(yy - (*posy)) * (*width) + xx + 1 - (*posx);
            assert(idx_ < bufsize);
            bufptr[idx_] = 1.0f;
          }
        }
        else
        {
          const size_t idx_ = (size_t)(yy - (*posy)) * (*width) + xx - (*posx);
          assert(idx_ < bufsize);
          bufptr[idx_] = 1.0f;
          just_change_dir = 0;
        }
      }
      else
      {
        const size_t idx_ = (size_t)(yy - (*posy)) * (*width) + xx - (*posx);
        assert(idx_ < bufsize);
        bufptr[idx_] = 1.0f;
      }
      // we change last values
      lasty2 = lasty;
      lasty = yy;
      lastx = xx;
      if(ii != i) break;
    }
  }
  dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
           "[masks %s] path_fill draw path took %0.04f sec", form->name,
           dt_get_lap_time(&start2));

  DT_OMP_FOR()
  for(int yy = 0; yy < hb; yy++)
  {
    int state = 0;
    for(int xx = 0; xx < wb; xx++)
    {
      const float v = bufptr[yy * wb + xx];
      if(v == 1.0f) state = !state;
      if(state) bufptr[yy * wb + xx] = 1.0f;
    }
  }

  dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
           "[masks %s] path_fill fill plain took %0.04f sec", form->name,
           dt_get_lap_time(&start2));

  // now we fill the falloff
  int p0[2] = { 0 }, p1[2] = { 0 };
  float pf1[2] = { 0.0f };
  int last0[2] = { -100, -100 }, last1[2] = { -100, -100 };
  int next = 0;
  for(int i = _nb_wctrl_points(nb_corner); i < border_count; i++)
  {
    p0[0] = points[i * 2];
    p0[1] = points[i * 2 + 1];
    if(next > 0)
      p1[0] = pf1[0] = border[next * 2], p1[1] = pf1[1] = border[next * 2 + 1];
    else
      p1[0] = pf1[0] = border[i * 2], p1[1] = pf1[1] = border[i * 2 + 1];

    // now we check p1 value to know if we have to skip a part
    if(next == i) next = 0;
    while(pf1[0] == DT_INVALID_COORDINATE)
    {
      if(pf1[1] == DT_INVALID_COORDINATE)
        next = i - 1;
      else
        next = p1[1];
      p1[0] = pf1[0] = border[next * 2];
      p1[1] = pf1[1] = border[next * 2 + 1];
    }

    // and we draw the falloff
    if(last0[0] != p0[0]
       || last0[1] != p0[1]
       || last1[0] != p1[0]
       || last1[1] != p1[1])
    {
      _path_falloff(bufptr, p0, p1, *posx, *posy, *width);
      last0[0] = p0[0];
      last0[1] = p0[1];
      last1[0] = p1[0];
      last1[1] = p1[1];
    }
  }

  dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
           "[masks %s] path_fill fill falloff took %0.04f sec", form->name,
           dt_get_lap_time(&start2));

  dt_free_align(points);
  dt_free_align(border);

  dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
           "[masks %s] path fill buffer took %0.04f sec", form->name,
           dt_get_lap_time(&start));

  return 1;
}


/** crop path to roi given by xmin, xmax, ymin, ymax. path segments
    outside of roi are replaced by nodes lying on roi borders. */
static int _path_crop_to_roi(float *path,
                             const int point_count,
                             const float xmin,
                             const float xmax,
                             const float ymin,
                             const float ymax)
{
  int point_start = -1;
  int l = -1, r = -1;


  // first try to find a node clearly inside roi
  for(int k = 0; k < point_count; k++)
  {
    const float x = path[2 * k];
    const float y = path[2 * k + 1];

    if(x >= xmin + 1
       && y >= ymin + 1
       && x <= xmax - 1
       && y <= ymax - 1)
    {
      point_start = k;
      break;
    }
  }

  if(point_start < 0)
    return 0; // no point means roi lies completely within path

  // find the crossing points with xmin and replace segment by nodes
  // on border
  for(int k = 0; k < point_count; k++)
  {
    const int kk = (k + point_start) % point_count;

    if(l < 0 && path[2 * kk] < xmin) l = k;       // where we leave roi
    if(l >= 0 && path[2 * kk] >= xmin) r = k - 1; // where we re-enter roi

    // replace that segment
    if(l >= 0 && r >= 0)
    {
      const int count = r - l + 1;
      const int ll = (l - 1 + point_start) % point_count;
      const int rr = (r + 1 + point_start) % point_count;
      const float delta_y = (count == 1)
        ? 0
        : (path[2 * rr + 1] - path[2 * ll + 1]) / (count - 1);

      const float start_y = path[2 * ll + 1];

      for(int n = 0; n < count; n++)
      {
        const int nn = (n + l + point_start) % point_count;
        path[2 * nn] = xmin;
        path[2 * nn + 1] = start_y + n * delta_y;
      }

      l = r = -1;
    }
  }

  // find the crossing points with xmax and replace segment by nodes on border
  for(int k = 0; k < point_count; k++)
  {
    const int kk = (k + point_start) % point_count;

    if(l < 0 && path[2 * kk] > xmax) l = k;       // where we leave roi
    if(l >= 0 && path[2 * kk] <= xmax) r = k - 1; // where we re-enter roi

    // replace that segment
    if(l >= 0 && r >= 0)
    {
      const int count = r - l + 1;
      const int ll = (l - 1 + point_start) % point_count;
      const int rr = (r + 1 + point_start) % point_count;
      const float delta_y = (count == 1)
        ? 0
        : (path[2 * rr + 1] - path[2 * ll + 1]) / (count - 1);

      const float start_y = path[2 * ll + 1];

      for(int n = 0; n < count; n++)
      {
        const int nn = (n + l + point_start) % point_count;
        path[2 * nn] = xmax;
        path[2 * nn + 1] = start_y + n * delta_y;
      }

      l = r = -1;
    }
  }

  // find the crossing points with ymin and replace segment by nodes on border
  for(int k = 0; k < point_count; k++)
  {
    const int kk = (k + point_start) % point_count;

    if(l < 0 && path[2 * kk + 1] < ymin) l = k;       // where we leave roi
    if(l >= 0 && path[2 * kk + 1] >= ymin) r = k - 1; // where we re-enter roi

    // replace that segment
    if(l >= 0 && r >= 0)
    {
      const int count = r - l + 1;
      const int ll = (l - 1 + point_start) % point_count;
      const int rr = (r + 1 + point_start) % point_count;
      const float delta_x = (count == 1)
        ? 0
        : (path[2 * rr] - path[2 * ll]) / (count - 1);

      const float start_x = path[2 * ll];

      for(int n = 0; n < count; n++)
      {
        const int nn = (n + l + point_start) % point_count;
        path[2 * nn] = start_x + n * delta_x;
        path[2 * nn + 1] = ymin;
      }

      l = r = -1;
    }
  }

  // find the crossing points with ymax and replace segment by nodes on border
  for(int k = 0; k < point_count; k++)
  {
    const int kk = (k + point_start) % point_count;

    if(l < 0 && path[2 * kk + 1] > ymax) l = k;       // where we leave roi
    if(l >= 0 && path[2 * kk + 1] <= ymax) r = k - 1; // where we re-enter roi

    // replace that segment
    if(l >= 0 && r >= 0)
    {
      const int count = r - l + 1;
      const int ll = (l - 1 + point_start) % point_count;
      const int rr = (r + 1 + point_start) % point_count;
      const float delta_x = (count == 1)
        ? 0
        : (path[2 * rr] - path[2 * ll]) / (count - 1);

      const float start_x = path[2 * ll];

      for(int n = 0; n < count; n++)
      {
        const int nn = (n + l + point_start) % point_count;
        path[2 * nn] = start_x + n * delta_x;
        path[2 * nn + 1] = ymax;
      }

      l = r = -1;
    }
  }
  return 1;
}

/** we write a falloff segment respecting limits of buffer */
static void _path_falloff_roi(float *buffer,
                              int *p0,
                              int *p1,
                              const int bw,
                              const int bh)
{
  // segment length
  const int l = dt_fast_hypotf(p1[0] - p0[0], p1[1] - p0[1]) + 1;

  const float lx = p1[0] - p0[0];
  const float ly = p1[1] - p0[1];

  const int dx = lx < 0 ? -1 : 1;
  const int dy = ly < 0 ? -1 : 1;
  const int dpy = dy * bw;

  for(int i = 0; i < l; i++)
  {
    // position
    const int x = (int)((float)i * lx / (float)l) + p0[0];
    const int y = (int)((float)i * ly / (float)l) + p0[1];
    const float op = 1.0f - (float)i / (float)l;
    float *buf = buffer + (size_t)y * bw + x;

    if(x >= 0 && x < bw && y >= 0 && y < bh)
      buf[0] = MAX(buf[0], op);
    if(x + dx >= 0 && x + dx < bw && y >= 0 && y < bh)
      buf[dx] = MAX(buf[dx], op); // this one is to avoid gap due to int rounding
    if(x >= 0 && x < bw && y + dy >= 0 && y + dy < bh)
      buf[dpy] = MAX(buf[dpy], op); // this one is to avoid gap due to int rounding
  }
}

// build a stamp which can be combined with other shapes in the same group
// prerequisite: 'buffer' is all zeros, unless extent is given
static int _path_get_mask_roi(const dt_iop_module_t *const module,
                              const dt_dev_pixelpipe_iop_t *const piece,
                              dt_masks_form_t *const form,
                              const dt_iop_roi_t *roi,
                              float *buffer,
                              dt_masks_extent_t *const extent)
{
  if(!module) return 0;
  double start = dt_get_debug_wtime();
  double start2 = 0.0;

  const int px = roi->x;
  const int py = roi->y;
  const int width = roi->width;
  const int height = roi->height;
  const float scale = roi->scale;

  // we need to take care of four different cases:
  // 1) path and feather are outside of roi
  // 2) path is outside of roi, feather reaches into roi
  // 3) roi lies completely within path
  // 4) all other situations :)
  int path_in_roi = 0;
  int feather_in_roi = 0;
  int path_encircles_roi = 0;

  // we get buffers for all points
  float *points = NULL, *border = NULL;
  int points_count = 0, border_count = 0;
  if(!_path_get_pts_border(module->dev, form, module->iop_order,
                           DT_DEV_TRANSFORM_DIR_BACK_INCL, piece->pipe,
                           &points, &points_count,
                           &border, &border_count, FALSE) || (points_count <= 2))
  {
    dt_free_align(points);
    dt_free_align(border);
    return 0;
  }

  dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
           "[masks %s] path points took %0.04f sec",
           form->name, dt_get_lap_time(&start));
  start2 = start;

  const guint nb_corner = g_list_length(form->points);

  // we shift and scale down path and border
  for(int i = _nb_wctrl_points(nb_corner); i < border_count; i++)
  {
    const float xx = border[2 * i];
    const float yy = border[2 * i + 1];
    if(xx == DT_INVALID_COORDINATE)
    {
      if(yy == DT_INVALID_COORDINATE) break; // that means we have to skip the end of the border path
      i = yy - 1;
      continue;
    }
    border[2 * i] = xx * scale - px;
    border[2 * i + 1] = yy * scale - py;
  }
  for(int i = _nb_wctrl_points(nb_corner); i < points_count; i++)
  {
    const float xx = points[2 * i];
    const float yy = points[2 * i + 1];
    points[2 * i] = xx * scale - px;
    points[2 * i + 1] = yy * scale - py;
  }

  // now check if path is at least partially within roi
  for(int i = _nb_wctrl_points(nb_corner); i < points_count; i++)
  {
    const int xx = points[i * 2];
    const int yy = points[i * 2 + 1];

    if(xx > 1 && yy > 1 && xx < width - 2 && yy < height - 2)
    {
      path_in_roi = 1;
      break;
    }
  }

  // if not this still might mean that path fully encircles roi -> we
  // need to check that
  if(!path_in_roi)
  {
    int nb = 0;
    int last = -9999;
    const int x = width / 2;
    const int y = height / 2;

    for(int i = _nb_wctrl_points(nb_corner); i < points_count; i++)
    {
      const int yy = (int)points[2 * i + 1];
      if(yy != last && yy == y)
      {
        if(points[2 * i] > x) nb++;
      }
      last = yy;
    }
    // if there is an uneven number of intersection points roi lies
    // within path
    if(nb & 1)
    {
      path_in_roi = 1;
      path_encircles_roi = 1;
    }
  }

  // now check if feather is at least partially within roi
  for(int i = _nb_wctrl_points(nb_corner); i < border_count; i++)
  {
    const float xx = border[i * 2];
    const float yy = border[i * 2 + 1];
    if(xx == DT_INVALID_COORDINATE)
    {
      if(yy == DT_INVALID_COORDINATE) break; // that means we have to skip the end of the border path
      i = yy - 1;
      continue;
    }
    if(xx > 1 && yy > 1 && xx < width - 2 && yy < height - 2)
    {
      feather_in_roi = 1;
      break;
    }
  }

  // if path and feather completely lie outside of roi -> we're
  // done/mask remains empty
  if(!path_in_roi && !feather_in_roi)
  {
    dt_free_align(points);
    dt_free_align(border);
    if(extent) *extent = (dt_masks_extent_t){ 0, 0, 0, 0 };
    return 1;
  }

  // now get min/max values
  float xmin, xmax, ymin, ymax;
  _path_bounding_box_raw(points, border, nb_corner, points_count, border_count,
                         &xmin, &xmax, &ymin, &ymax);

  dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
           "[masks %s] path_fill min max took %0.04f sec", form->name,
           dt_get_lap_time(&start2));

  if(extent)
  {
    // what the fills below write: the path and its feather, plus the pixel
    // either side that the falloff adds against rounding gaps
    const int x0 = CLAMP(floorf(xmin) - 3.0f, 0.0f, (float)width);
    const int y0 = CLAMP(floorf(ymin) - 3.0f, 0.0f, (float)height);
    const int x1 = CLAMP(ceilf(xmax) + 4.0f, (float)x0, (float)width);
    const int y1 = CLAMP(ceilf(ymax) + 4.0f, (float)y0, (float)height);
    DT_OMP_FOR()
    for(int y = y0; y < y1; y++)
      memset(buffer + (size_t)y * width + x0, 0, sizeof(float) * (x1 - x0));
    *extent = (dt_masks_extent_t){ x0, y0, x1, y1 };
  }

  dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
           "[masks %s] path_fill clear mask took %0.04f sec", form->name,
           dt_get_lap_time(&start2));

  // deal with path if it does not lie outside of roi
  if(path_in_roi)
  {
    // second copy of path which we can modify when cropping to roi
    float *cpoints = dt_alloc_align_float((size_t)2 * points_count);
    if(cpoints == NULL)
    {
      dt_free_align(points);
      dt_free_align(border);
      return 0;
    }
    memcpy(cpoints, points, sizeof(float) * 2 * points_count);

    // now we clip cpoints to roi -> catch special case when roi lies
    // completely within path.  dirty trick: we allow path to extend
    // one pixel beyond height-1. this avoids need of special handling
    // of the last roi line in the following edge-flag polygon fill
    // algorithm.
    const int crop_success = _path_crop_to_roi(cpoints + 2 * _nb_wctrl_points(nb_corner),
                                               points_count - _nb_wctrl_points(nb_corner),
                                               0,
                                               width - 1,
                                               0,
                                               height);
    path_encircles_roi = path_encircles_roi || !crop_success;

    dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
             "[masks %s] path_fill crop to roi took %0.04f sec", form->name,
             dt_get_lap_time(&start2));

    if(path_encircles_roi)
    {
      // roi lies completely within path
      for(size_t k = 0; k < (size_t)width * height; k++)
        buffer[k] = 1.0f;
      if(extent) *extent = (dt_masks_extent_t){ 0, 0, width, height };
    }
    else
    {
      // all other cases

      // edge-flag polygon fill: we write all the point around the path into the buffer
      float xlast = cpoints[(points_count - 1) * 2];
      float ylast = cpoints[(points_count - 1) * 2 + 1];

      for(int i = _nb_wctrl_points(nb_corner); i < points_count; i++)
      {
        float xstart = xlast;
        float ystart = ylast;

        float xend = xlast = cpoints[i * 2];
        float yend = ylast = cpoints[i * 2 + 1];

        if(ystart > yend)
        {
          float tmp;
          tmp = ystart, ystart = yend, yend = tmp;
          tmp = xstart, xstart = xend, xend = tmp;
        }

        // we don't need special handling of ystart==yend
        // as following loop will take care
        const float m = (xstart - xend) / (ystart - yend);

        for(int yy = (int)ceilf(ystart);
            (float)yy < yend;
            yy++) // this would normally never touch the last roi line
                  // => see comment further above
        {
          const float xcross = xstart + m * (yy - ystart);

          int xx = floorf(xcross);
          if((float)xx + 0.5f <= xcross)
            xx++;

          if(xx < 0 || xx >= width || yy < 0 || yy >= height)
            continue; // sanity check just to be on the safe side

          const size_t index = (size_t)yy * width + xx;

          buffer[index] = 1.0f - buffer[index];
        }
      }

      dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
               "[masks %s] path_fill draw path took %0.04f sec", form->name,
               dt_get_lap_time(&start2));

      // we fill the inside plain
      // we don't need to deal with parts of shape outside of roi
      const int xxmin = MAX(xmin, 0);
      const int xxmax = MIN(xmax, width - 1);
      const int yymin = MAX(ymin, 0);
      const int yymax = MIN(ymax, height - 1);

      DT_OMP_FOR_CAP_THREADS(MIN(8, dt_get_num_threads()), )
      for(int yy = yymin; yy <= yymax; yy++)
      {
        int state = 0;
        for(int xx = xxmin; xx <= xxmax; xx++)
        {
          const size_t index = (size_t)yy * width + xx;
          const float v = buffer[index];
          if(v > 0.5f) state = !state;
          if(state) buffer[index] = 1.0f;
        }
      }

      dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
               "[masks %s] path_fill fill plain took %0.04f sec", form->name,
               dt_get_lap_time(&start2));
    }
    dt_free_align(cpoints);
  }

  // deal with feather if it does not lie outside of roi
  if(!path_encircles_roi)
  {
    int *dpoints = dt_alloc_align_int(4 * border_count);
    if(dpoints == NULL)
    {
      dt_free_align(points);
      dt_free_align(border);
      return 0;
    }

    int dindex = 0;
    int p0[2], p1[2];
    float pf1[2];
    int last0[2] = { -100, -100 };
    int last1[2] = { -100, -100 };
    int next = 0;
    for(int i = _nb_wctrl_points(nb_corner); i < border_count; i++)
    {
      p0[0] = floorf(points[i * 2] + 0.5f);
      p0[1] = ceilf(points[i * 2 + 1]);
      if(next > 0)
      {
        p1[0] = pf1[0] = border[next * 2];
        p1[1] = pf1[1] = border[next * 2 + 1];
      }
      else
      {
        p1[0] = pf1[0] = border[i * 2];
        p1[1] = pf1[1] = border[i * 2 + 1];
      }

      // now we check p1 value to know if we have to skip a part
      if(next == i) next = 0;
      while(pf1[0] == DT_INVALID_COORDINATE)
      {
        if(pf1[1] == DT_INVALID_COORDINATE)
          next = i - 1;
        else
          next = p1[1];
        p1[0] = pf1[0] = border[next * 2];
        p1[1] = pf1[1] = border[next * 2 + 1];
      }

      // and we draw the falloff
      if(last0[0] != p0[0]
         || last0[1] != p0[1]
         || last1[0] != p1[0]
         || last1[1] != p1[1])
      {
        dpoints[dindex] = p0[0];
        dpoints[dindex + 1] = p0[1];
        dpoints[dindex + 2] = p1[0];
        dpoints[dindex + 3] = p1[1];
        dindex += 4;

        last0[0] = p0[0];
        last0[1] = p0[1];
        last1[0] = p1[0];
        last1[1] = p1[1];
      }
    }

    DT_OMP_FOR()
    for(int n = 0; n < dindex; n += 4)
      _path_falloff_roi(buffer, dpoints + n, dpoints + n + 2, width, height);

    dt_free_align(dpoints);

    dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
             "[masks %s] path_fill fill falloff took %0.04f sec", form->name,
             dt_get_lap_time(&start2));
  }

  dt_free_align(points);
  dt_free_align(border);

  dt_print(DT_DEBUG_MASKS | DT_DEBUG_PERF,
           "[masks %s] path fill buffer took %0.04f sec", form->name,
           dt_get_lap_time(&start));

  return 1;
}

static GSList *_path_setup_mouse_actions(const dt_masks_form_t *const form)
{
  GSList *lm = NULL;
  lm = dt_mouse_action_create_simple(lm, DT_MOUSE_ACTION_LEFT, 0,
                                     _("[PATH creation] add a smooth node"));
  lm = dt_mouse_action_create_simple(lm, DT_MOUSE_ACTION_LEFT, GDK_CONTROL_MASK,
                                     _("[PATH creation] add a sharp node"));
  lm = dt_mouse_action_create_simple(lm, DT_MOUSE_ACTION_RIGHT, 0,
                                     _("[PATH creation] terminate path creation"));
  lm = dt_mouse_action_create_simple(lm, DT_MOUSE_ACTION_LEFT, GDK_CONTROL_MASK,
                                     _("[PATH on node] switch between smooth/sharp node"));
  lm = dt_mouse_action_create_simple(lm, DT_MOUSE_ACTION_RIGHT, 0,
                                     _("[PATH on node] remove the node"));
  lm = dt_mouse_action_create_simple(lm, DT_MOUSE_ACTION_RIGHT, 0,
                                     _("[PATH on feather] reset curvature"));
  lm = dt_mouse_action_create_simple(
    lm, DT_MOUSE_ACTION_LEFT, GDK_SHIFT_MASK, _("[PATH on segment] add node"));
  lm = dt_mouse_action_create_simple(lm,
                                     DT_MOUSE_ACTION_LEFT_DRAG,
                                     GDK_CONTROL_MASK,
                                     _("[PATH] rotate shape (source only on a clone source)"));
  lm = dt_mouse_action_create_simple(lm,
                                     DT_MOUSE_ACTION_LEFT_DRAG,
                                     GDK_SHIFT_MASK | GDK_CONTROL_MASK,
                                     _("[PATH] rotate shape and source together"));
  lm = dt_mouse_action_create_simple(lm, DT_MOUSE_ACTION_SCROLL, 0, _("[PATH] grow/shrink"));
  lm = dt_mouse_action_create_simple(
    lm, DT_MOUSE_ACTION_SCROLL, GDK_CONTROL_MASK | GDK_SHIFT_MASK, _("[PATH] resize"));
  lm = dt_mouse_action_create_simple(lm, DT_MOUSE_ACTION_SCROLL, GDK_SHIFT_MASK,
                                     _("[PATH] change fade-out border"));
  lm = dt_mouse_action_create_simple(lm, DT_MOUSE_ACTION_SCROLL,
                                     GDK_CONTROL_MASK, _("[PATH] change opacity"));
  return lm;
}

static void _path_sanitize_config(dt_masks_type_t type)
{
  // nothing to do (yet?)
}

static void _path_set_form_name(dt_masks_form_t *const form,
                                const size_t nb)
{
  snprintf(form->name, sizeof(form->name), _("path #%d"), (int)nb);
}

static void _path_set_hint_message(const dt_masks_form_gui_t *const gui,
                                   const dt_masks_form_t *const form,
                                   const int opacity,
                                   char *const restrict msgbuf,
                                   const size_t msgbuf_len)
{
  if(gui->creation && g_list_length(form->points) < 4)
    g_strlcat(msgbuf,
              _("<b>add node</b>: click, <b>add sharp node</b>: ctrl+click\n"
                "<b>cancel</b>: right-click"),
              msgbuf_len);
  else if(gui->creation)
    g_strlcat(msgbuf,
              _("<b>add node</b>: click, <b>add sharp node</b>: ctrl+click\n"
                "<b>finish path</b>: right-click"),
              msgbuf_len);
  else if(gui->point_selected >= 0)
    g_strlcat(msgbuf,
              _("<b>move node</b>: drag, <b>remove node</b>: right-click\n"
                "<b>switch smooth/sharp mode</b>: ctrl+click"),
              msgbuf_len);
  else if(gui->feather_selected >= 0)
    g_strlcat(msgbuf,
              _("<b>node curvature</b>: drag, <b>force symmetry</b>: ctrl+drag,\n"
                "<b>move single handle</b>: shift+drag, <b>reset curvature</b>: right-click"),
              msgbuf_len);
  else if(gui->seg_selected >= 0)
    g_strlcat(msgbuf,
              _("<b>move segment</b>: drag, <b>add node</b>: shift+click\n"
                "<b>remove path</b>: right-click"),
              msgbuf_len);
  else if(gui->source_selected)
    // the source only exists for clone/heal forms, so joint rotation always applies here
    g_strlcat(msgbuf,
              _("<b>move</b>: drag, <b>rotate source</b>: ctrl+drag, "
                "<b>rotate both</b>: shift+ctrl+drag"),
              msgbuf_len);
  else if(gui->form_selected)
  {
    g_snprintf(
      msgbuf, msgbuf_len,
      _("<b>grow/shrink</b>: scroll, <b>resize</b>: ctrl+shift+scroll\n"
        "<b>fade-out border</b>: shift+scroll, <b>opacity</b>: ctrl+scroll (%d%%), "
        "<b>rotate</b>: ctrl+drag"),
      opacity);
    // joint rotation of both shapes only makes sense when there is a source
    // (clone/heal forms, e.g. in the retouch module)
    if(form->type & DT_MASKS_CLONE)
      g_strlcat(msgbuf, _(", <b>rotate both</b>: shift+ctrl+drag"), msgbuf_len);
  }
}

static void _path_duplicate_points(dt_develop_t *const dev,
                                   dt_masks_form_t *const base,
                                   dt_masks_form_t *const dest)
{
  (void)dev; // unused arg, keep compiler from complaining
  for(const GList *pts = base->points; pts; pts = g_list_next(pts))
  {
    dt_masks_point_path_t *pt = pts->data;
    dt_masks_point_path_t *npt = malloc(sizeof(dt_masks_point_path_t));
    memcpy(npt, pt, sizeof(dt_masks_point_path_t));
    dest->points = g_list_append(dest->points, npt);
  }
}

static void _path_initial_source_pos(const float iwd,
                                     const float iht,
                                     float *x,
                                     float *y)
{
  *x = (0.02f * iwd);
  *y = (0.02f * iht);
}

static void _path_modify_property(dt_masks_form_t *const form,
                                  dt_masks_property_t prop,
                                  const float old_val,
                                  const float new_val,
                                  float *sum,
                                  int *count,
                                  float *min,
                                  float *max)
{
  float ratio = (!old_val || !new_val) ? 1.0f : new_val / old_val;

  // a genuine user change (not a no-op refresh, where old_val == new_val). When
  // it mutates the shape we must drop the shrink/grow baseline so a subsequent
  // resize re-captures the edited shape, instead of composing on the stale one.
  const gboolean geom_changed = (ratio != 1.0f);

  switch(prop)
  {
    case DT_MASKS_PROPERTY_SIZE:;
      // get the center of gravity of the form (like if it was a simple polygon)
      float bx = 0.0f;
      float by = 0.0f;
      float surf = 0.0f;

      for(const GList *form_points = form->points;
          form_points;
          form_points = g_list_next(form_points))
      {
        const GList *next = g_list_next_wraparound(form_points, form->points);
        float *point1 = ((dt_masks_point_path_t *)form_points->data)->corner;
        float *point2 = ((dt_masks_point_path_t *)next->data)->corner;
        surf += point1[0] * point2[1] - point2[0] * point1[1];

        bx += (point1[0] + point2[0]) * (point1[0] * point2[1] - point2[0] * point1[1]);
        by += (point1[1] + point2[1]) * (point1[0] * point2[1] - point2[0] * point1[1]);
      }
      const float area = surf;
      surf = sqrtf(fabsf(area));

      if(geom_changed)
      {
        if(area)
        {
          bx /= 3.0f * area;
          by /= 3.0f * area;
          ratio = CLAMP(ratio, 0.001f / surf, 2.0f / surf);
        }

        for(GList *l = form->points; l; l = g_list_next(l))
        {
          dt_masks_point_path_t *point = l->data;
          const float x = (point->corner[0] - bx) * ratio;
          const float y = (point->corner[1] - by) * ratio;
          const float ct1x = (point->ctrl1[0] - point->corner[0]) * ratio;
          const float ct1y = (point->ctrl1[1] - point->corner[1]) * ratio;
          const float ct2x = (point->ctrl2[0] - point->corner[0]) * ratio;
          const float ct2y = (point->ctrl2[1] - point->corner[1]) * ratio;

          point->corner[0] = bx + x;
          point->corner[1] = by + y;
          point->ctrl1[0] = point->corner[0] + ct1x;
          point->ctrl1[1] = point->corner[1] + ct1y;
          point->ctrl2[0] = point->corner[0] + ct2x;
          point->ctrl2[1] = point->corner[1] + ct2y;
        }
        _path_init_ctrl_points(form);
        _resize_state_invalidate(form);
      }

      surf *= ratio;
      *max = fminf(*max, 2.0f / surf);
      *min = fmaxf(*min, 0.001f / surf);
      *sum += surf / 2.0f;
      ++*count;
      break;
    case DT_MASKS_PROPERTY_FEATHER:;
      for(const GList *l = form->points; l; l = g_list_next(l))
      {
        dt_masks_point_path_t *point = l->data;
        const float b0 = CLAMP(point->border[0] * ratio, 0.0005f, 1.0f);
        const float b1 = CLAMP(point->border[1] * ratio, 0.0005f, 1.0f);
        if(geom_changed)
        {
          point->border[0] = b0;
          point->border[1] = b1;
        }
        *sum += b0 + b1;
        *max = fminf(*max, fminf(1.0f / b0, 1.0f / b1));
        *min = fmaxf(*min, fmaxf(0.0005f / b0, 0.0005f / b1));
        *count += 2;
      }
      if(geom_changed)
        _resize_state_invalidate(form);
      break;
    case DT_MASKS_PROPERTY_ROTATION:;
      // Paths have no stored rotation angle. This reuses the exact
      // machinery of the canvas CTRL+drag rotation (dt_masks_rotate_ctrl_points +
      // _path_centroid over the display buffer).
      if(new_val != old_val && form->points)
      {
        dt_develop_t *const dev = darktable.develop;
        dt_masks_form_gui_t *const gui = dev->form_gui;
        const dt_masks_form_t *const fv = dev->form_visible;

        // the display buffer for this form lives in gui->points at the form's
        // index within the visible group (0 for a standalone shape)
        int idx = 0;
        if(gui && fv && (fv->type & DT_MASKS_GROUP))
        {
          int p = 0;
          for(const GList *l = fv->points; l; l = g_list_next(l), p++)
            if(((dt_masks_point_group_t *)l->data)->formid == form->formid)
            {
              idx = p;
              break;
            }
        }
        dt_masks_form_gui_points_t *const gpt = gui ? g_list_nth_data(gui->points, idx) : NULL;

        const int nc = g_list_length(form->points);
        const int off = _nb_wctrl_points(nc);
        if(gpt && gpt->points_count - off >= 3)
        {
          float dwidth, dheight, iwidth, iheight;
          dt_masks_get_image_size(&dwidth, &dheight, &iwidth, &iheight);

          // rotation-invariant area centroid of the on-screen outline, the same
          // pivot the canvas rotation uses
          float cx = 0.0f, cy = 0.0f;
          _path_centroid(&gpt->points[off * 2], gpt->points_count - off, 2, &cx, &cy);

          const float a = deg2radf(new_val - old_val);
          const float c = cosf(a), s = sinf(a);
          float *const npts = dt_alloc_align_float((size_t)nc * 6);
          if(npts)
          {
            dt_masks_rotate_ctrl_points(
              dev, gpt->points, gpt->points_count, nc, cx, cy, c, s, iwidth, iheight, npts);
            int k = 0;
            for(GList *l = form->points; l; l = g_list_next(l), k++)
            {
              dt_masks_point_path_t *pt = l->data;
              pt->ctrl1[0] = npts[k * 6 + 0];
              pt->ctrl1[1] = npts[k * 6 + 1];
              pt->corner[0] = npts[k * 6 + 2];
              pt->corner[1] = npts[k * 6 + 3];
              pt->ctrl2[0] = npts[k * 6 + 4];
              pt->ctrl2[1] = npts[k * 6 + 5];
            }
            dt_free_align(npts);
          }
          // the shape changed, so the shrink/grow baseline is stale
          _resize_state_invalidate(form);
        }
      }
      // relative dial: report the slider's own value so it stays where set
      *sum += new_val;
      ++*count;
      break;
    default:;
  }
}

// The function table for paths.  This must be public, i.e. no "static" keyword.
const dt_masks_functions_t dt_masks_functions_path = {
  .point_struct_size = sizeof(struct dt_masks_point_path_t),
  .sanitize_config = _path_sanitize_config,
  .setup_mouse_actions = _path_setup_mouse_actions,
  .set_form_name = _path_set_form_name,
  .set_hint_message = _path_set_hint_message,
  .modify_property = _path_modify_property,
  .resize = _path_resize_amount,
  .resize_get = _path_resize_get,
  .duplicate_points = _path_duplicate_points,
  .initial_source_pos = _path_initial_source_pos,
  .get_distance = _path_get_distance,
  .get_points_border = _path_get_points_border,
  .get_mask = _path_get_mask,
  .get_mask_roi = _path_get_mask_roi,
  .get_area = _path_get_area,
  .get_source_area = _path_get_source_area,
  .mouse_moved = _path_events_mouse_moved,
  .mouse_scrolled = _path_events_mouse_scrolled,
  .button_pressed = _path_events_button_pressed,
  .button_released = _path_events_button_released,
  .post_expose = _path_events_post_expose
};

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
