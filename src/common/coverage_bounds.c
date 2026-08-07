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

#include "common/coverage_bounds.h"

#include <stdlib.h>
#include <string.h>

/* Maximal rectangle by the standard histogram reduction: walk rows top to
 * bottom keeping, for each column, the run of consecutive covered pixels ending
 * at this row. Each row's histogram is then solved for its largest rectangle
 * with a monotonic stack, which is linear because every column is pushed and
 * popped at most once. O(width * height) overall, against O(n^2 m^2) for the
 * obvious search -- and at 24 megapixels the obvious search is not an option.
 *
 * The whole thing is integer arithmetic after the threshold comparison, so the
 * result cannot drift between the preview pipe and the export pipe.
 */

// Is `cand` better than the incumbent `best`? Larger area wins; ties go to the
// topmost rectangle and then the leftmost. Without a total order here the same
// mask could yield different crops in two pipes that happened to visit equal
// candidates in a different order, which the user would see as the image
// shifting between preview and export.
static inline gboolean _rect_is_better(const dt_coverage_rect_t *cand,
                                       const dt_coverage_rect_t *best)
{
  const int64_t ca = (int64_t)cand->width * cand->height;
  const int64_t ba = (int64_t)best->width * best->height;
  if(ca != ba) return ca > ba;
  if(cand->y != best->y) return cand->y < best->y;
  return cand->x < best->x;
}

gboolean dt_coverage_largest_rect(const float *mask,
                                  const int width,
                                  const int height,
                                  const float threshold,
                                  dt_coverage_rect_t *out)
{
  if(!out) return FALSE;
  *out = (dt_coverage_rect_t){ 0, 0, 0, 0 };
  if(!mask || width <= 0 || height <= 0) return FALSE;

  // heights[] is the histogram; stack[] holds column indices with strictly
  // increasing heights. One extra slot lets the sentinel pass below push safely.
  int *heights = calloc((size_t)width + 1, sizeof(int));
  int *stack = malloc(((size_t)width + 1) * sizeof(int));
  if(!heights || !stack)
  {
    free(heights);
    free(stack);
    return FALSE;
  }

  dt_coverage_rect_t best = { 0, 0, 0, 0 };

  for(int y = 0; y < height; y++)
  {
    const float *row = mask + (size_t)y * width;
    for(int x = 0; x < width; x++)
      heights[x] = (row[x] >= threshold) ? heights[x] + 1 : 0;

    // Sentinel column of height 0 forces every remaining stack entry to be
    // popped and evaluated, so the last run does not need special-casing.
    int sp = 0;
    for(int x = 0; x <= width; x++)
    {
      const int h = (x == width) ? 0 : heights[x];
      while(sp > 0 && heights[stack[sp - 1]] > h)
      {
        const int top = stack[--sp];
        const int rh = heights[top];
        // The popped bar extends left to just after the previous stack entry:
        // everything between is at least as tall, which is what makes this
        // linear rather than a rescan.
        const int left = (sp > 0) ? stack[sp - 1] + 1 : 0;
        const dt_coverage_rect_t cand = { .x = left,
                                          .y = y - rh + 1,
                                          .width = x - left,
                                          .height = rh };
        if(cand.width > 0 && cand.height > 0 && _rect_is_better(&cand, &best))
          best = cand;
      }
      if(x < width) stack[sp++] = x;
    }
  }

  free(heights);
  free(stack);

  if(best.width <= 0 || best.height <= 0) return FALSE;
  *out = best;
  return TRUE;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
