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

/* Threshold separating "this pixel was fully measured" from "this pixel drew on
 * something that was not".
 *
 * NOT 1.0 and not 1.0 - 1e-6, and the reason is worth stating precisely because
 * it is smaller and nastier than it looks. A coverage plane reaching the crop
 * has been through several interpolating resamples -- a downscale in demosaic, a
 * warp in lens correction. That does NOT broadly drift the solid interior off
 * 1.0: measured on a real merge, 99.89% of samples still pass 1.0 - 1e-6. The
 * damage is a few hundred SCATTERED samples, about 0.01% of the frame, sitting
 * just under 1.0 from interpolation rounding.
 *
 * A largest-all-covered-rectangle search is close to the worst possible consumer
 * of that. One isolated sub-threshold pixel splits every rectangle passing
 * through its row and column. Measured: raising the cut-off from 1.0 - 1e-6 to
 * 0.99 -- reclassifying roughly 0.01% of samples -- changed the answer from
 * 2800x1516 to 2804x1864. Several hundred stray pixels were costing 348 rows.
 *
 * 0.99 sits in the gap between two genuinely separate populations: interpolation
 * rounding leaves samples a hair under 1.0, while a pixel that really touched an
 * uncovered neighbour loses a whole kernel tap and lands far lower -- near 0.75
 * for one tap of four. Pixels in between are the boundary ramp, and excluding
 * them is the conservative direction, which is the one this feature must err in.
 *
 * KNOWN FRAGILITY: this makes the result sensitive to a very small number of
 * stray samples. It is robust for the interpolators in play now, but a noisier
 * mask would want a morphological opening (erode then dilate by a pixel or two)
 * before the search, to delete isolated holes rather than rely on a threshold to
 * miss them.
 */
#define DT_COVERAGE_THRESHOLD 0.99f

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
