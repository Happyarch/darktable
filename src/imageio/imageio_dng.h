/*
    This file is part of darktable,
    Copyright (C) 2011-2026 darktable developers.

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

// imageio_dng — DNG writers
//
// Three entry points for three different DNG flavors:
//   - dt_imageio_dng_write_float      32-bit float CFA (HDR merge)
//   - dt_imageio_dng_write_cfa_bayer  16-bit uint Bayer CFA (raw round-trip)
//   - dt_imageio_dng_write_linear     16-bit uint LinearRaw 3ch (demosaicked)
//
// The float writer is hand-rolled byte assembly into a small TIFF
// header buffer; the two uint16 writers use libtiff.

#pragma once

#include <stdint.h>
#include <glib.h>

#include "common/dttypes.h"  // for dt_aligned_pixel_t

struct dt_image_t;

// optional embedded JPEG preview for the uint16 DNG writers. when
// non-NULL, the writer uses the canonical Adobe layout (IFD0 = JPEG
// preview, SubIFD0 = raw payload) so library browsers (Finder,
// Photomator, Lightroom) can render thumbnails without decoding the
// raw. when NULL, falls back to the historical single-IFD layout
typedef struct dt_imageio_dng_preview_t
{
  const uint8_t *data;     // pre-encoded JPEG bytes, 8-bit YCbCr
  int            len;      // length of @p data in bytes
  int            width;    // declared image width
  int            height;   // declared image height
} dt_imageio_dng_preview_t;

// Sensor geometry for the float DNG writer.
//
// The merge accumulates the ACTIVE area only (rawprepare's output), but a DNG
// that wants the same lens correction as its source has to describe the same
// sensor the source described: the embedded Sony/DNG correction models are
// expressed relative to the full sensor, so an active-area-only file silently
// applies them against the wrong reference frame. The writer therefore
// reconstructs the full canvas and places the active mosaic at (active_x,
// active_y), exactly where the raw decoder found it.
typedef struct dt_imageio_dng_geometry_t
{
  int full_width, full_height;      // full sensor canvas written to the file
  int active_x, active_y;           // active-area origin within that canvas
  int active_width, active_height;  // dimensions of the supplied mosaic

  // Source-DNG passthrough. When set, these are copied verbatim rather than
  // derived, per the plan's "preserve exactly" rule for DNG sources.
  //
  // UNTESTED STUB: there is no Pixel 8 Pro (or any other source-DNG) fixture on
  // this machine, so nothing here has ever been exercised against a real file.
  // It is deliberately left as a marked stub rather than plausible-looking code:
  // callers must not set have_default_crop until a source-DNG fixture exists and
  // the round-trip is verified. See docs/aligned-raw-hdr-merge-plan.md D3b.
  gboolean have_default_crop;
  double default_crop_origin[2];
  double default_crop_size[2];
  double default_scale[2];
} dt_imageio_dng_geometry_t;

// One call's worth of "what to write" for the float DNG writer.
typedef struct dt_imageio_dng_write_request_t
{
  const char *filename;  // output path (UTF-8)
  const float *pixel;    // active-area float CFA, active_width*active_height, row-major

  dt_imageio_dng_geometry_t geo;

  // CFA description in FULL-SENSOR phase, NOT the crop-relative phase the old
  // single-IFD writer wanted. Because the mosaic is replaced onto the full
  // canvas at its original offset, the pattern that describes it is the sensor's
  // own, unshifted. Passing a crop-adjusted pattern here inverts the colours on
  // any sensor whose crop origin is odd.
  uint32_t filter;             // dcraw 2x2 CFA filters word, or 9u for X-Trans
  const uint8_t (*xtrans)[6];  // X-Trans 6x6 pattern (used iff filter == 9u)

  float whitelevel;                     // pre-normalized white level (1.0f for HDR)
  const float *wb_coeffs;               // camera-RGB raw-to-white multipliers (3)
  const float (*adobe_XYZ_to_CAM)[3];   // XYZ->cameraRGB (4x3, first 3 rows used)

  // Camera identity, written as IFD0 TIFF tags. These are NOT redundant with the
  // Exif blob applied afterwards: RawSpeed looks up the camera from IFD0
  // Make/Model when it selects a decoder (without them it reports "Failed to
  // find MAKE entry"), and UniqueCameraModel is a DNG-specific tag that an Exif
  // blob copied from the source raw does not carry at all.
  //
  // The photographic Exif -- FocalLength, FNumber, SubjectDistance,
  // FocalLengthIn35mmFilm, focal-plane resolution -- is deliberately NOT written
  // here. dt_exif_write_blob() supplies it from the source frame after this
  // writer closes the file, and duplicating it through libtiff's EXIF IFD risks
  // exiv2 replacing the block and losing whichever copy it did not author.
  const char *camera_maker;       // NULL/empty to omit
  const char *camera_model;       // NULL/empty to omit
  const char *camera_makermodel;  // NULL/empty to omit; becomes UniqueCameraModel

  const void *exif;  // optional Exif blob to embed (NULL = skip)
  int exif_len;

  // Optional coverage plane, active-area sized and active-area aligned, as
  // produced by the merge (DT_HDR_VALID / 0). Written as a DNG transparency-mask
  // SubIFD at full-sensor dimensions, zero outside the active area. NULL to omit
  // the mask entirely, which is what makes this writer a drop-in for callers
  // that have no coverage to report.
  const uint8_t *coverage;
} dt_imageio_dng_write_request_t;

// @brief Write a 32-bit float CFA DNG (Bayer or X-Trans).
//
// Used by HDR merge: pixel data is float pre-normalized to [0, whitelevel], so
// values may exceed any single sensor's white point. BlackLevel is declared zero
// because rawprepare has already normalized the data, and the optical margins of
// the reconstructed canvas are zero for the same reason.
//
// Returns TRUE on success. On any failure the partial output is closed and
// DELETED rather than left behind: a truncated DNG that still opens is worse
// than no DNG, because it imports and then misbehaves far from the cause.
gboolean dt_imageio_dng_write_float(const dt_imageio_dng_write_request_t *req);

// @brief Write a Bayer CFA mosaic as a DNG file.
//
// The output file contains a single IFD with PhotometricInterpretation=CFA.
// All DNG metadata required for darktable re-import is sourced from @p img:
//   - BlackLevel[4]                from img->raw_black_level_separate
//   - WhiteLevel                   from img->raw_white_point
//   - CFAPattern / CFARepeatDim    from img->buf_dsc.filters (dcraw format)
//   - AsShotNeutral                from img->wb_coeffs (inverted)
//   - ColorMatrix1                 from img->adobe_XYZ_to_CAM
//   - Make / Model / UniqueModel   from img->camera_maker / camera_model
//
// @param filename output path (UTF-8)
// @param cfa      Bayer mosaic (uint16, width * height samples, row-major)
// @param width    image width in pixels (CFA samples per row)
// @param height   image height in rows
// @param img      source image, for DNG metadata
// @param exif_blob optional Exif blob to embed (NULL = skip)
// @param exif_len  size of exif_blob in bytes
// @return 0 on success, non-zero on failure (file is removed on failure)
int dt_imageio_dng_write_cfa_bayer(const char *filename,
                                   const uint16_t *cfa,
                                   int width,
                                   int height,
                                   const struct dt_image_t *img,
                                   const void *exif_blob,
                                   int exif_len,
                                   const dt_imageio_dng_preview_t *preview);

// @brief Write a demosaicked 3-channel linear DNG.
//
// Used for sensors the bayer DNG round-trip can't handle (X-Trans,
// Foveon-like, pre-demosaicked raws). The output file has
// PhotometricInterpretation=LinearRaw, SamplesPerPixel=3, and carries
// the camera's ColorMatrix1 / AsShotNeutral / BlackLevel / WhiteLevel
// so darktable re-imports it as a raw-origin image and skips its own
// demosaic stage.
//
// Pixel data is interpreted as float-normalized camRGB in [0, ~1+]
// (1.0 = source sensor white point after black subtract). The writer
// scales that to uint16 using black = img->raw_black_level,
// white = img->raw_white_point, so the encoding matches what the
// corresponding raw CFA data would be in ADC units.
//
// @param filename output path (UTF-8)
// @param rgb      interleaved 3ch float RGB, width*height*3 samples
// @param width    image width in pixels
// @param height   image height in pixels
// @param img      source image, for DNG metadata + encoding range
// @param exif_blob optional Exif blob to embed (NULL = skip)
// @param exif_len  size of exif_blob in bytes
// @return 0 on success, non-zero on failure (file removed on failure)
int dt_imageio_dng_write_linear(const char *filename,
                                const float *rgb,
                                int width,
                                int height,
                                const struct dt_image_t *img,
                                const void *exif_blob,
                                int exif_len,
                                const dt_imageio_dng_preview_t *preview);

// @brief Read the DNG transparency mask (coverage plane) from an HDR merge DNG.
//
// Locates the SubIFD whose NewSubFileType has the transparency bit set,
// validates that it is an 8-bit single-sample image, and returns the portion
// covering the file's ActiveArea -- i.e. the mask expressed in the same
// coordinates as the post-rawprepare buffer, so callers never have to reason
// about the sensor margin.
//
// Returns a dt_alloc_align'd buffer of (*width * *height) bytes that the caller
// frees with dt_free_align(), or NULL if the file has no valid mask. NULL is the
// ordinary answer for every DNG that is not a coverage-carrying HDR merge, so it
// is not by itself an error.
//
// @param filename source path (UTF-8)
// @param width    out: mask width  (the file's active-area width)
// @param height   out: mask height (the file's active-area height)
uint8_t *dt_imageio_dng_read_transparency_mask(const char *filename,
                                               int *width,
                                               int *height);

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
