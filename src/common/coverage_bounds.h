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

/* Largest axis-aligned rectangle containing only covered pixels.
 *
 * Used by the HDR merge coverage crop: after an exposure bracket is aligned and
 * lens-corrected, the region every frame actually measured is an irregular blob,
 * and what the user needs out of it is the biggest plain rectangle that fits
 * entirely inside. Kept in its own translation unit, free of GUI and pixelpipe
 * dependencies, so it can be tested directly against a brute-force oracle.
 */

#pragma once

#include <glib.h>

typedef struct dt_coverage_rect_t
{
  int x, y, width, height;
} dt_coverage_rect_t;

/* Find the largest all-covered axis-aligned rectangle in `mask`.
 *
 * A pixel counts as covered when its value is >= `threshold`. The caller picks
 * the threshold; the HDR crop uses just below 1.0 so that any pixel which was
 * only partially covered after resampling and geometric distortion is excluded.
 *
 * Equal-area rectangles are resolved by topmost, then leftmost, so the result is
 * deterministic -- the same mask must not yield a different crop between the
 * preview and the export pipe.
 *
 * Returns TRUE and fills `out` when at least one pixel is covered; returns FALSE
 * and leaves `out` zeroed when nothing is.
 */
gboolean dt_coverage_largest_rect(const float *mask,
                                  const int width,
                                  const int height,
                                  const float threshold,
                                  dt_coverage_rect_t *out);

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
