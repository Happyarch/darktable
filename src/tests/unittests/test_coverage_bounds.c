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

/* Tests for dt_coverage_largest_rect().
 *
 * The core of this file is a brute-force oracle. The linear histogram/stack
 * algorithm is easy to get subtly wrong at run boundaries in ways that only show
 * up on particular mask shapes, so the primary test does not assert on
 * hand-picked expected values at all: it enumerates every rectangle on hundreds
 * of random masks and requires the fast implementation to agree exactly,
 * including on the tie-break.
 */

#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cmocka.h>

#include "common/coverage_bounds.h"

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

#define THRESH 0.5f

static unsigned int _rng = 987654321u;
static unsigned int _rand(void)
{
  _rng = _rng * 1103515245u + 12345u;
  return (_rng >> 16) & 0x7fff;
}

// Same ordering rule as the implementation: area, then topmost, then leftmost.
static gboolean _better(const dt_coverage_rect_t *c, const dt_coverage_rect_t *b)
{
  const long ca = (long)c->width * c->height;
  const long ba = (long)b->width * b->height;
  if(ca != ba) return ca > ba;
  if(c->y != b->y) return c->y < b->y;
  return c->x < b->x;
}

/* O(n^2 m^2) reference: every top-left / bottom-right pair, tested by direct
 * summation over a prefix-sum table. Deliberately written the dumbest way that
 * is obviously correct -- if it shared any structure with the implementation it
 * would share its bugs. */
static gboolean _brute_force(const float *mask, int w, int h, dt_coverage_rect_t *out)
{
  int *ps = calloc((size_t)(w + 1) * (h + 1), sizeof(int));
  assert_non_null(ps);
  for(int y = 0; y < h; y++)
    for(int x = 0; x < w; x++)
      ps[(y + 1) * (w + 1) + (x + 1)] =
          (mask[y * w + x] >= THRESH ? 1 : 0)
          + ps[y * (w + 1) + (x + 1)] + ps[(y + 1) * (w + 1) + x]
          - ps[y * (w + 1) + x];

  dt_coverage_rect_t best = { 0, 0, 0, 0 };
  gboolean found = FALSE;
  for(int y0 = 0; y0 < h; y0++)
    for(int y1 = y0; y1 < h; y1++)
      for(int x0 = 0; x0 < w; x0++)
        for(int x1 = x0; x1 < w; x1++)
        {
          const int rw = x1 - x0 + 1, rh = y1 - y0 + 1;
          const int sum = ps[(y1 + 1) * (w + 1) + (x1 + 1)]
                          - ps[y0 * (w + 1) + (x1 + 1)]
                          - ps[(y1 + 1) * (w + 1) + x0]
                          + ps[y0 * (w + 1) + x0];
          if(sum != rw * rh) continue;  // contains an uncovered pixel
          const dt_coverage_rect_t cand = { .x = x0, .y = y0, .width = rw, .height = rh };
          if(!found || _better(&cand, &best))
          {
            best = cand;
            found = TRUE;
          }
        }
  free(ps);
  *out = best;
  return found;
}

static void _assert_matches_brute(const float *mask, int w, int h)
{
  dt_coverage_rect_t fast, slow;
  const gboolean f = dt_coverage_largest_rect(mask, w, h, THRESH, &fast);
  const gboolean s = _brute_force(mask, w, h, &slow);
  assert_int_equal(f, s);
  if(!f) return;
  assert_int_equal(fast.x, slow.x);
  assert_int_equal(fast.y, slow.y);
  assert_int_equal(fast.width, slow.width);
  assert_int_equal(fast.height, slow.height);
}

// The primary test: agreement with the oracle over many random shapes, at
// several densities. Sparse masks exercise the many-small-runs path; dense ones
// exercise long runs and the tie-break, which is where an off-by-one in the
// stack's left edge would otherwise hide.
static void test_coverage_matches_brute_force(void **state)
{
  (void)state;
  float mask[12 * 10];
  for(int density = 1; density <= 9; density++)
    for(int trial = 0; trial < 40; trial++)
    {
      for(int k = 0; k < 12 * 10; k++)
        mask[k] = ((int)(_rand() % 10) < density) ? 1.0f : 0.0f;
      _assert_matches_brute(mask, 12, 10);
    }
}

// Degenerate shapes, asserted explicitly rather than via the oracle so a
// regression names the case it broke.
static void test_coverage_explicit_cases(void **state)
{
  (void)state;
  dt_coverage_rect_t r;
  float mask[8 * 6];

  // Empty: nothing covered at all.
  for(int k = 0; k < 8 * 6; k++) mask[k] = 0.0f;
  assert_false(dt_coverage_largest_rect(mask, 8, 6, THRESH, &r));
  assert_int_equal(r.width, 0);
  assert_int_equal(r.height, 0);

  // Full: the whole frame.
  for(int k = 0; k < 8 * 6; k++) mask[k] = 1.0f;
  assert_true(dt_coverage_largest_rect(mask, 8, 6, THRESH, &r));
  assert_int_equal(r.x, 0);
  assert_int_equal(r.y, 0);
  assert_int_equal(r.width, 8);
  assert_int_equal(r.height, 6);

  // A single covered pixel.
  for(int k = 0; k < 8 * 6; k++) mask[k] = 0.0f;
  mask[3 * 8 + 5] = 1.0f;
  assert_true(dt_coverage_largest_rect(mask, 8, 6, THRESH, &r));
  assert_int_equal(r.x, 5);
  assert_int_equal(r.y, 3);
  assert_int_equal(r.width, 1);
  assert_int_equal(r.height, 1);

  // Narrow: one full column. Taller-and-thinner must beat nothing, and the
  // reported origin must be the column itself.
  for(int k = 0; k < 8 * 6; k++) mask[k] = 0.0f;
  for(int y = 0; y < 6; y++) mask[y * 8 + 2] = 1.0f;
  assert_true(dt_coverage_largest_rect(mask, 8, 6, THRESH, &r));
  assert_int_equal(r.x, 2);
  assert_int_equal(r.y, 0);
  assert_int_equal(r.width, 1);
  assert_int_equal(r.height, 6);

  // Tie: two identical 2x2 blocks, one above the other. Topmost must win.
  for(int k = 0; k < 8 * 6; k++) mask[k] = 0.0f;
  for(int y = 0; y < 2; y++)
    for(int x = 0; x < 2; x++)
    {
      mask[(y + 0) * 8 + (x + 1)] = 1.0f;
      mask[(y + 4) * 8 + (x + 1)] = 1.0f;
    }
  assert_true(dt_coverage_largest_rect(mask, 8, 6, THRESH, &r));
  assert_int_equal(r.y, 0);
  assert_int_equal(r.x, 1);
  assert_int_equal(r.width, 2);
  assert_int_equal(r.height, 2);

  // Tie at equal y: leftmost must win.
  for(int k = 0; k < 8 * 6; k++) mask[k] = 0.0f;
  for(int y = 1; y < 3; y++)
    for(int x = 0; x < 2; x++)
    {
      mask[y * 8 + (x + 0)] = 1.0f;
      mask[y * 8 + (x + 5)] = 1.0f;
    }
  assert_true(dt_coverage_largest_rect(mask, 8, 6, THRESH, &r));
  assert_int_equal(r.y, 1);
  assert_int_equal(r.x, 0);

  // Degenerate inputs must not crash and must report nothing.
  assert_false(dt_coverage_largest_rect(NULL, 8, 6, THRESH, &r));
  assert_false(dt_coverage_largest_rect(mask, 0, 6, THRESH, &r));
  assert_false(dt_coverage_largest_rect(mask, 8, 0, THRESH, &r));
  assert_false(dt_coverage_largest_rect(mask, 8, 6, THRESH, NULL));
}

// A curved boundary, which is what an aligned + lens-corrected bracket actually
// produces: the uncovered region is a barrel-shaped rim rather than a straight
// border, so the answer is not simply "inset by k pixels".
static void test_coverage_curved_boundary(void **state)
{
  (void)state;
  enum { W = 20, H = 16 };
  float mask[W * H];
  for(int y = 0; y < H; y++)
    for(int x = 0; x < W; x++)
    {
      const float nx = (x - (W - 1) * 0.5f) / ((W - 1) * 0.5f);
      const float ny = (y - (H - 1) * 0.5f) / ((H - 1) * 0.5f);
      mask[y * W + x] = (nx * nx + ny * ny <= 1.0f) ? 1.0f : 0.0f;
    }
  _assert_matches_brute(mask, W, H);
}

// The threshold must separate covered from partially-covered: a column of
// fractional values -- what resampling a coverage boundary produces -- must be
// excluded when the threshold sits above it, and included when it does not.
static void test_coverage_threshold_rejects_partial(void **state)
{
  (void)state;
  enum { W = 6, H = 5 };
  float mask[W * H];
  dt_coverage_rect_t r;

  for(int k = 0; k < W * H; k++) mask[k] = 1.0f;
  // One column left only fractionally covered, as a resampled edge would be.
  for(int y = 0; y < H; y++) mask[y * W + 3] = 0.999f;

  assert_true(dt_coverage_largest_rect(mask, W, H, 1.0f - 1e-6f, &r));
  // The fractional column must split the frame, not be swallowed into it.
  assert_true(r.width < W);
  assert_int_equal(r.height, H);

  // With a permissive threshold the same mask is entirely covered.
  assert_true(dt_coverage_largest_rect(mask, W, H, 0.5f, &r));
  assert_int_equal(r.width, W);
  assert_int_equal(r.height, H);
}

int main(int argc, char *argv[])
{
  (void)argc;
  (void)argv;
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_coverage_matches_brute_force),
    cmocka_unit_test(test_coverage_explicit_cases),
    cmocka_unit_test(test_coverage_curved_boundary),
    cmocka_unit_test(test_coverage_threshold_rejects_partial),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
