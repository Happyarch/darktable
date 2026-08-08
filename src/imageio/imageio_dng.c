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

#include "common/darktable.h"
#include "imageio/imageio_dng.h"
#include "imageio/imageio_jpeg.h"
#include "common/colorspaces_inline_conversions.h"
#include "common/exif.h"
#include "common/image.h"
#include "develop/imageop_math.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tiffio.h>

#ifdef _WIN32
#include <wchar.h>
#endif

// fallback for libtiff < 4.6
#ifndef TIFFTAG_PREVIEWCOLORSPACE
#define TIFFTAG_PREVIEWCOLORSPACE 50970
#endif

// DNG uses SRATIONAL / RATIONAL for matrix and WB tags. libtiff accepts
// these as float/double arrays and handles the conversion; we just pass
// the values as double

// libtiff error/warning handlers — replacing whatever else in the
// process may have installed (e.g. ImageMagick's, which crashes on
// NULL exception context). these just log to stderr and never abort
static void _dt_dng_tiff_warning(const char *module,
                                 const char *fmt, va_list ap)
{
  if(darktable.unmuted & DT_DEBUG_IMAGEIO)
  {
    fprintf(stderr, "%11.4f [imageio_dng] warning: %s: ",
            dt_get_wtime() - darktable.start_wtime,
            module ? module : "(none)");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
  }
}

static void _dt_dng_tiff_error(const char *module,
                               const char *fmt, va_list ap)
{
  fprintf(stderr, "%11.4f [imageio_dng] error: %s: ",
          dt_get_wtime() - darktable.start_wtime,
          module ? module : "(none)");
  vfprintf(stderr, fmt, ap);
  fprintf(stderr, "\n");
}

static void _install_dng_tiff_handlers(void)
{
  TIFFSetWarningHandler(_dt_dng_tiff_warning);
  TIFFSetErrorHandler(_dt_dng_tiff_error);
}

// register DNG tags that some libtiff builds lack or drop between IFDs.
// PreviewColorSpace is missing from the built-in table; CFA pattern
// tags survive IFD0 but vanish in SubIFD0 on e.g. the libtiff that
// ships with Linux Mint, breaking rawspeed re-import
static void _register_extra_dng_fields(TIFF *tif)
{
  static const TIFFFieldInfo extra[] = {
    { TIFFTAG_PREVIEWCOLORSPACE, 1, 1, TIFF_LONG, FIELD_CUSTOM,
      TRUE, FALSE, (char *)"PreviewColorSpace" },
    { TIFFTAG_CFAREPEATPATTERNDIM, 2, 2, TIFF_SHORT, FIELD_CUSTOM,
      TRUE, FALSE, (char *)"CFARepeatPatternDim" },
    { TIFFTAG_CFAPATTERN, -1, -1, TIFF_BYTE, FIELD_CUSTOM,
      TRUE, TRUE, (char *)"CFAPattern" },
  };
  TIFFMergeFieldInfo(tif, extra, sizeof(extra) / sizeof(extra[0]));
}

// map the dcraw 2x2 CFA filters word to 4 single-byte channel indices
// for the DNG CFAPattern tag: 0=R, 1=G, 2=B, following DNG spec §A.3.1
static void _cfa_bytes_from_filters(uint32_t filters, uint8_t out[4])
{
  out[0] = FC(0, 0, filters);
  out[1] = FC(0, 1, filters);
  out[2] = FC(1, 0, filters);
  out[3] = FC(1, 1, filters);
}

// shared DNG metadata block: written on whichever IFD readers consult
// first for camera/colour information. for single-IFD layouts that's
// the raw IFD; for the canonical preview-leading layout (IFD0 = JPEG
// preview, SubIFD0 = raw) it's IFD0
static void _set_dng_shared_metadata(TIFF *tif, const dt_image_t *img)
{
  TIFFSetField(tif, TIFFTAG_XRESOLUTION, 300.0);
  TIFFSetField(tif, TIFFTAG_YRESOLUTION, 300.0);
  TIFFSetField(tif, TIFFTAG_RESOLUTIONUNIT, RESUNIT_INCH);

  gchar *software = g_strdup_printf("darktable %s", darktable_package_version);
  TIFFSetField(tif, TIFFTAG_SOFTWARE, software);
  g_free(software);

  if(img->camera_maker[0])
    TIFFSetField(tif, TIFFTAG_MAKE, img->camera_maker);
  if(img->camera_model[0])
    TIFFSetField(tif, TIFFTAG_MODEL, img->camera_model);
  if(img->camera_makermodel[0])
    TIFFSetField(tif, TIFFTAG_UNIQUECAMERAMODEL, img->camera_makermodel);

  // OriginalRawFileName: UTF-8 bytes, not zero-terminated ASCII
  if(img->filename[0])
  {
    const size_t fn_len = strlen(img->filename);
    TIFFSetField(tif, TIFFTAG_ORIGINALRAWFILENAME,
                 (uint32_t)fn_len, img->filename);
  }

  const uint8_t dng_version[4]  = { 1, 4, 0, 0 };
  const uint8_t dng_backward[4] = { 1, 2, 0, 0 };
  TIFFSetField(tif, TIFFTAG_DNGVERSION, dng_version);
  TIFFSetField(tif, TIFFTAG_DNGBACKWARDVERSION, dng_backward);

  TIFFSetField(tif, TIFFTAG_BASELINEEXPOSURE, 0.0f);

  // AsShotNeutral: inverse of wb_coeffs, normalized so max=1. omit
  // entirely when missing so the reader derives a default from
  // CalibrationIlluminant1 + ColorMatrix1 instead of a fake daylight
  if(img->wb_coeffs[0] > 0.0f
     && img->wb_coeffs[1] > 0.0f
     && img->wb_coeffs[2] > 0.0f)
  {
    float neutral[3];
    for(int i = 0; i < 3; i++) neutral[i] = 1.0f / img->wb_coeffs[i];
    const float m = fmaxf(neutral[0], fmaxf(neutral[1], neutral[2]));
    if(m > 0.0f) for(int i = 0; i < 3; i++) neutral[i] /= m;
    TIFFSetField(tif, TIFFTAG_ASSHOTNEUTRAL, 3, neutral);
  }

  // ColorMatrix1 (XYZ D65 -> cameraRGB, 3x3, row-major [camRGB][XYZ]).
  // fall back to XYZ-D65->sRGB when source has no matrix so the DNG is
  // still renderable; mirrors dt_imageio_dng_write_float
  float color_matrix[9];
  float non_zero = 0.0f;
  for(int k = 0; k < 3; k++)
    for(int i = 0; i < 3; i++)
      non_zero += fabsf(img->adobe_XYZ_to_CAM[k][i]);
  if(non_zero > 0.0f)
  {
    for(int k = 0; k < 3; k++)
      for(int i = 0; i < 3; i++)
        color_matrix[k * 3 + i] = img->adobe_XYZ_to_CAM[k][i];
  }
  else
  {
    memcpy(color_matrix, xyz_to_srgb_d65, sizeof(color_matrix));
  }
  TIFFSetField(tif, TIFFTAG_COLORMATRIX1, 9, color_matrix);
  // CalibrationIlluminant1 = D65 (21). required alongside ColorMatrix1
  // — without it strict readers (and older dt) ignore the matrix
  TIFFSetField(tif, TIFFTAG_CALIBRATIONILLUMINANT1, (uint16_t)21);
}

// Adobe DNG IFD0 thumbnail convention: ~256 px long-edge JPEG.
// decode supplied preview, downsample, re-encode. returns g_malloc'd
// bytes (caller frees) or NULL on failure
#define DNG_THUMB_MAX_DIM 256
#define DNG_THUMB_JPEG_QUALITY 85
static uint8_t *_make_thumb_jpeg(const uint8_t *src_jpeg,
                                 const int src_len,
                                 int *out_w,
                                 int *out_h,
                                 int *out_len)
{
  dt_imageio_jpeg_t jpg;
  if(dt_imageio_jpeg_decompress_header(src_jpeg, (size_t)src_len, &jpg))
    return NULL;
  if(jpg.width <= 0 || jpg.height <= 0) return NULL;

  uint8_t *rgbx = dt_alloc_align_uint8((size_t)4 * jpg.width * jpg.height);
  if(!rgbx) return NULL;
  if(dt_imageio_jpeg_decompress(&jpg, rgbx))
  {
    dt_free_align(rgbx);
    return NULL;
  }

  const int sw = jpg.width, sh = jpg.height;
  const int long_edge = sw > sh ? sw : sh;
  const int dw = (long_edge <= DNG_THUMB_MAX_DIM)
    ? sw : (sw * DNG_THUMB_MAX_DIM + long_edge / 2) / long_edge;
  const int dh = (long_edge <= DNG_THUMB_MAX_DIM)
    ? sh : (sh * DNG_THUMB_MAX_DIM + long_edge / 2) / long_edge;

  uint8_t *small = dt_alloc_align_uint8((size_t)4 * dw * dh);
  if(!small) { dt_free_align(rgbx); return NULL; }

  for(int y = 0; y < dh; y++)
  {
    const int sy0 = y * sh / dh;
    const int sy1 = (y + 1) * sh / dh;
    for(int x = 0; x < dw; x++)
    {
      const int sx0 = x * sw / dw;
      const int sx1 = (x + 1) * sw / dw;
      uint32_t r = 0, g = 0, b = 0, n = 0;
      for(int sy = sy0; sy < sy1; sy++)
        for(int sx = sx0; sx < sx1; sx++)
        {
          const uint8_t *p = rgbx + 4 * ((size_t)sy * sw + sx);
          r += p[0]; g += p[1]; b += p[2]; n++;
        }
      if(n == 0) n = 1;
      uint8_t *dst = small + 4 * ((size_t)y * dw + x);
      dst[0] = (uint8_t)(r / n);
      dst[1] = (uint8_t)(g / n);
      dst[2] = (uint8_t)(b / n);
      dst[3] = 0;
    }
  }
  dt_free_align(rgbx);

  const size_t max_out = (size_t)4 * dw * dh + 1024;
  uint8_t *jpeg = g_try_malloc(max_out);
  if(!jpeg) { dt_free_align(small); return NULL; }
  const int written = dt_imageio_jpeg_compress(small, jpeg, dw, dh,
                                               DNG_THUMB_JPEG_QUALITY);
  dt_free_align(small);
  if(written <= 0 || written > (int)max_out)
  {
    g_free(jpeg);
    return NULL;
  }
  *out_w = dw;
  *out_h = dh;
  *out_len = written;
  return jpeg;
}

// write canonical Adobe-layout IFD0: JPEG thumbnail + DNG metadata +
// SubIFD pointer table (n_subifds = 1 raw-only, or 2 with full preview)
static int _write_thumb_ifd0(TIFF *tif,
                             const dt_image_t *img,
                             const dt_imageio_dng_preview_t *p,
                             const int n_subifds)
{
  TIFFSetField(tif, TIFFTAG_SUBFILETYPE, FILETYPE_REDUCEDIMAGE);
  TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, (uint32_t)p->width);
  TIFFSetField(tif, TIFFTAG_IMAGELENGTH, (uint32_t)p->height);
  TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, (uint16_t)8);
  TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, (uint16_t)3);
  TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
  TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_YCBCR);
  TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_JPEG);
  TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
  TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, (uint32_t)p->height);
  TIFFSetField(tif, TIFFTAG_PREVIEWCOLORSPACE, (uint32_t)2);

  _set_dng_shared_metadata(tif, img);

  toff_t sub_offsets[2] = { 0, 0 };
  TIFFSetField(tif, TIFFTAG_SUBIFD, (uint16_t)n_subifds, sub_offsets);

  if(TIFFWriteRawStrip(tif, 0, (void *)p->data, (tmsize_t)p->len) < 0)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[imageio_dng] TIFFWriteRawStrip failed for JPEG thumbnail "
             "(%d bytes, %dx%d)", p->len, p->width, p->height);
    return 1;
  }
  if(!TIFFWriteDirectory(tif))
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[imageio_dng] TIFFWriteDirectory failed for JPEG thumbnail IFD0");
    return 1;
  }
  return 0;
}

// write SubIFD1: full-res JPEG preview, no DNG tags (they live on IFD0)
static int _write_full_preview_subifd(TIFF *tif,
                                      const dt_imageio_dng_preview_t *p)
{
  TIFFSetField(tif, TIFFTAG_SUBFILETYPE, FILETYPE_REDUCEDIMAGE);
  TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, (uint32_t)p->width);
  TIFFSetField(tif, TIFFTAG_IMAGELENGTH, (uint32_t)p->height);
  TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, (uint16_t)8);
  TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, (uint16_t)3);
  TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
  TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_YCBCR);
  TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_JPEG);
  TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
  TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, (uint32_t)p->height);
  TIFFSetField(tif, TIFFTAG_PREVIEWCOLORSPACE, (uint32_t)2);

  if(TIFFWriteRawStrip(tif, 0, (void *)p->data, (tmsize_t)p->len) < 0)
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[imageio_dng] TIFFWriteRawStrip failed for full preview "
             "(%d bytes, %dx%d)", p->len, p->width, p->height);
    return 1;
  }
  if(!TIFFWriteDirectory(tif))
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[imageio_dng] TIFFWriteDirectory failed for full preview SubIFD");
    return 1;
  }
  return 0;
}

int dt_imageio_dng_write_cfa_bayer(const char *filename,
                                   const uint16_t *cfa,
                                   int width,
                                   int height,
                                   const dt_image_t *img,
                                   const void *exif_blob,
                                   int exif_len,
                                   const dt_imageio_dng_preview_t *preview)
{
  if(!filename || !cfa || !img || width <= 0 || height <= 0)
    return 1;

  _install_dng_tiff_handlers();

#ifdef _WIN32
  wchar_t *wfilename = g_utf8_to_utf16(filename, -1, NULL, NULL, NULL);
  TIFF *tif = TIFFOpenW(wfilename, "wl");
  g_free(wfilename);
#else
  TIFF *tif = TIFFOpen(filename, "wl");
#endif
  if(!tif) return 1;
  _register_extra_dng_fields(tif);

  // canonical Adobe layout: IFD0=thumb, SubIFD0=raw, SubIFD1=full preview.
  // on thumb generation failure fall back to preview-as-IFD0 (old behavior)
  const gboolean canonical = (preview && preview->data && preview->len > 0
                              && preview->width > 0 && preview->height > 0);
  uint8_t *thumb_jpeg = NULL;
  int thumb_w = 0, thumb_h = 0, thumb_len = 0;
  if(canonical)
    thumb_jpeg = _make_thumb_jpeg(preview->data, preview->len,
                                  &thumb_w, &thumb_h, &thumb_len);
  const gboolean have_thumb = (thumb_jpeg != NULL);

  if(canonical)
  {
    dt_imageio_dng_preview_t ifd0;
    if(have_thumb)
      ifd0 = (dt_imageio_dng_preview_t){
        .data = thumb_jpeg, .len = thumb_len,
        .width = thumb_w, .height = thumb_h };
    else
      ifd0 = *preview;

    if(_write_thumb_ifd0(tif, img, &ifd0, have_thumb ? 2 : 1) != 0)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[imageio_dng] write_cfa_bayer: thumbnail IFD0 failed, aborting");
      g_free(thumb_jpeg);
      TIFFClose(tif);
      g_unlink(filename);
      return 1;
    }
    // some libtiff builds drop merged field info on TIFFCreateDirectory,
    // so re-register or CFA tags are rejected as unknown on the SubIFD
    TIFFCreateDirectory(tif);
    _register_extra_dng_fields(tif);
  }

  // raw payload IFD: single IFD when no preview, otherwise SubIFD0
  TIFFSetField(tif, TIFFTAG_SUBFILETYPE, 0);
  TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, (uint32_t)width);
  TIFFSetField(tif, TIFFTAG_IMAGELENGTH, (uint32_t)height);
  TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, (uint16_t)16);
  TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, (uint16_t)1);
  TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
  TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_CFA);
  TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT);
  TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_NONE);
  TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
  TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, TIFFDefaultStripSize(tif, 0));
  // shared metadata only on single-IFD layout — canonical has it on IFD0
  if(!canonical)
    _set_dng_shared_metadata(tif, img);

  const int crop_x = (img->crop_x > 0) ? img->crop_x : 0;
  const int crop_y = (img->crop_y > 0) ? img->crop_y : 0;
  const int vis_w  = (img->p_width  > 0 && img->p_width  <= width  - crop_x)
                     ? img->p_width  : (width  - crop_x);
  const int vis_h  = (img->p_height > 0 && img->p_height <= height - crop_y)
                     ? img->p_height : (height - crop_y);

  // CFAPattern and BlackLevel are indexed from ActiveArea[0,0], so
  // rotate per-site arrays when ActiveArea starts on an odd row/col
  const int dy = crop_y & 1;
  const int dx = crop_x & 1;

  const uint16_t cfa_repeat_dim[2] = { 2, 2 };
  TIFFSetField(tif, TIFFTAG_CFAREPEATPATTERNDIM, cfa_repeat_dim);

  uint8_t cfa_pattern[4];
  {
    uint8_t native[4];
    _cfa_bytes_from_filters(img->buf_dsc.filters, native);
    for(int yy = 0; yy < 2; yy++)
      for(int xx = 0; xx < 2; xx++)
        cfa_pattern[yy * 2 + xx] = native[((yy + dy) & 1) * 2 + ((xx + dx) & 1)];
  }
  TIFFSetField(tif, TIFFTAG_CFAPATTERN, 4, cfa_pattern);

  const uint8_t cfa_plane_color[3] = { 0, 1, 2 };   // R, G, B
  TIFFSetField(tif, TIFFTAG_CFAPLANECOLOR, 3, cfa_plane_color);
  TIFFSetField(tif, TIFFTAG_CFALAYOUT, (uint16_t)1); // rectangular

  const uint16_t bl_repeat_dim[2] = { 2, 2 };
  TIFFSetField(tif, TIFFTAG_BLACKLEVELREPEATDIM, bl_repeat_dim);

  float black_level[4];
  const gboolean have_separate
    = (img->raw_black_level_separate[0] != 0
       || img->raw_black_level_separate[1] != 0
       || img->raw_black_level_separate[2] != 0
       || img->raw_black_level_separate[3] != 0);
  if(have_separate)
  {
    for(int yy = 0; yy < 2; yy++)
      for(int xx = 0; xx < 2; xx++)
        black_level[yy * 2 + xx] =
          (float)img->raw_black_level_separate[((yy + dy) & 1) * 2 + ((xx + dx) & 1)];
  }
  else
  {
    for(int i = 0; i < 4; i++)
      black_level[i] = (float)img->raw_black_level;
  }
  TIFFSetField(tif, TIFFTAG_BLACKLEVEL, 4, black_level);

  const uint32_t white = img->raw_white_point
    ? img->raw_white_point : 65535u;
  TIFFSetField(tif, TIFFTAG_WHITELEVEL, 1, &white);

  // advertise the visible region inside the full raw buffer; without
  // these tags the importer renders the optical-black margins too

  const uint32_t active_area[4] = {
    (uint32_t)crop_y, (uint32_t)crop_x,
    (uint32_t)(crop_y + vis_h), (uint32_t)(crop_x + vis_w),
  };
  const float default_scale[2] = { 1.0f, 1.0f };
  const float default_crop_origin[2] = { 0.0f, 0.0f };
  const float default_crop_size[2] = { (float)vis_w, (float)vis_h };
  TIFFSetField(tif, TIFFTAG_ACTIVEAREA, active_area);
  TIFFSetField(tif, TIFFTAG_DEFAULTSCALE, default_scale);
  TIFFSetField(tif, TIFFTAG_DEFAULTCROPORIGIN, default_crop_origin);
  TIFFSetField(tif, TIFFTAG_DEFAULTCROPSIZE, default_crop_size);

  // scanline write
  int res = 0;
  for(int y = 0; y < height && res == 0; y++)
  {
    const uint16_t *row = cfa + (size_t)y * width;
    if(TIFFWriteScanline(tif, (void *)row, y, 0) < 0)
      res = 1;
  }

  // SubIFD1 = full-res preview when we have both thumb and original
  if(res == 0 && have_thumb)
  {
    if(!TIFFWriteDirectory(tif))
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[imageio_dng] TIFFWriteDirectory failed closing raw SubIFD0");
      res = 1;
    }
    else
    {
      TIFFCreateDirectory(tif);
      _register_extra_dng_fields(tif);
      if(_write_full_preview_subifd(tif, preview) != 0) res = 1;
    }
  }

  TIFFClose(tif);
  g_free(thumb_jpeg);

  // embed source EXIF (datetime, ISO, shutter, etc.)
  // dt_exif_write_blob takes a non-const pointer; we don't modify it
  if(res == 0 && exif_blob && exif_len > 0)
    dt_exif_write_blob((uint8_t *)exif_blob, (uint32_t)exif_len,
                       filename, 0);

  if(res != 0)
    g_unlink(filename);

  return res;
}

int dt_imageio_dng_write_linear(const char *filename,
                                const float *rgb,
                                int width,
                                int height,
                                const dt_image_t *img,
                                const void *exif_blob,
                                int exif_len,
                                const dt_imageio_dng_preview_t *preview)
{
  if(!filename || !rgb || !img || width <= 0 || height <= 0)
    return 1;

  _install_dng_tiff_handlers();

#ifdef _WIN32
  wchar_t *wfilename = g_utf8_to_utf16(filename, -1, NULL, NULL, NULL);
  TIFF *tif = TIFFOpenW(wfilename, "wl");
  g_free(wfilename);
#else
  TIFF *tif = TIFFOpen(filename, "wl");
#endif
  if(!tif) return 1;
  _register_extra_dng_fields(tif);

  // canonical layout when a preview is provided (see write_cfa_bayer)
  const gboolean canonical = (preview && preview->data && preview->len > 0
                              && preview->width > 0 && preview->height > 0);
  uint8_t *thumb_jpeg = NULL;
  int thumb_w = 0, thumb_h = 0, thumb_len = 0;
  if(canonical)
    thumb_jpeg = _make_thumb_jpeg(preview->data, preview->len,
                                  &thumb_w, &thumb_h, &thumb_len);
  const gboolean have_thumb = (thumb_jpeg != NULL);

  if(canonical)
  {
    dt_imageio_dng_preview_t ifd0;
    if(have_thumb)
      ifd0 = (dt_imageio_dng_preview_t){
        .data = thumb_jpeg, .len = thumb_len,
        .width = thumb_w, .height = thumb_h };
    else
      ifd0 = *preview;

    if(_write_thumb_ifd0(tif, img, &ifd0, have_thumb ? 2 : 1) != 0)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[imageio_dng] write_linear: thumbnail IFD0 failed, aborting");
      g_free(thumb_jpeg);
      TIFFClose(tif);
      g_unlink(filename);
      return 1;
    }
    // see comment in write_cfa_bayer
    TIFFCreateDirectory(tif);
    _register_extra_dng_fields(tif);
  }

  // baseline TIFF tags, 3 samples per pixel (demosaicked)
  TIFFSetField(tif, TIFFTAG_SUBFILETYPE, 0);
  TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, (uint32_t)width);
  TIFFSetField(tif, TIFFTAG_IMAGELENGTH, (uint32_t)height);
  TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, (uint16_t)16);
  TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, (uint16_t)3);
  TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
  TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, 34892);  // LinearRaw
  TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, SAMPLEFORMAT_UINT);
  TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_NONE);
  TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
  TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, TIFFDefaultStripSize(tif, 0));
  if(!canonical)
    _set_dng_shared_metadata(tif, img);

  // NO CFA tags: this is demosaicked data.
  //     encode as normalized: BlackLevel=0, WhiteLevel=65535. the
  //     pixel data is already un-WB'd camRGB in [0, 1] range (the
  //     raw_restore_linear pipeline does matrix + un-boost + un-WB
  //     before handing off). the consumer applies WB via
  //     AsShotNeutral, reads uint16 as [0, 65535] and normalizes to
  //     [0, 1] via black/white
  const uint32_t white_norm = 65535u;
  const float black3[3] = { 0.0f, 0.0f, 0.0f };
  TIFFSetField(tif, TIFFTAG_BLACKLEVEL, 3, black3);
  TIFFSetField(tif, TIFFTAG_WHITELEVEL, 1, &white_norm);

  // linear DNG: buffer is already at visible dims (post-demosaic);
  // ACTIVEAREA covers the full buffer, no margin to crop
  const uint32_t active_area[4] = {
    0, 0, (uint32_t)height, (uint32_t)width,
  };
  const float default_scale[2] = { 1.0f, 1.0f };
  const float default_crop_origin[2] = { 0.0f, 0.0f };
  const float default_crop_size[2] = { (float)width, (float)height };
  TIFFSetField(tif, TIFFTAG_ACTIVEAREA, active_area);
  TIFFSetField(tif, TIFFTAG_DEFAULTSCALE, default_scale);
  TIFFSetField(tif, TIFFTAG_DEFAULTCROPORIGIN, default_crop_origin);
  TIFFSetField(tif, TIFFTAG_DEFAULTCROPSIZE, default_crop_size);

  // scanline write: float [0, 1] normalized camRGB -> uint16
  //     [0, 65535]. BlackLevel=0 and WhiteLevel=65535 let the
  //     re-importer recover the [0, 1] range via the standard raw
  //     normalization (val - black) / (white - black)
  const float clip_hi = 65535.0f;
  uint16_t *scan = g_malloc((size_t)width * 3 * sizeof(uint16_t));
  int res = 0;
  if(!scan)
  {
    TIFFClose(tif);
    g_unlink(filename);
    return 1;
  }
  for(int y = 0; y < height && res == 0; y++)
  {
    const float *row = rgb + (size_t)y * width * 3;
    for(int x = 0; x < width; x++)
    {
      for(int c = 0; c < 3; c++)
      {
        float adc = row[x * 3 + c] * 65535.0f;
        if(adc < 0.0f) adc = 0.0f;
        if(adc > clip_hi) adc = clip_hi;
        scan[x * 3 + c] = (uint16_t)(adc + 0.5f);
      }
    }
    if(TIFFWriteScanline(tif, scan, y, 0) < 0) res = 1;
  }
  g_free(scan);

  // SubIFD1 = full-res preview when we have both thumb and original
  if(res == 0 && have_thumb)
  {
    if(!TIFFWriteDirectory(tif))
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[imageio_dng] TIFFWriteDirectory failed closing linear SubIFD0");
      res = 1;
    }
    else
    {
      TIFFCreateDirectory(tif);
      _register_extra_dng_fields(tif);
      if(_write_full_preview_subifd(tif, preview) != 0) res = 1;
    }
  }

  TIFFClose(tif);
  g_free(thumb_jpeg);

  if(res == 0 && exif_blob && exif_len > 0)
    dt_exif_write_blob((uint8_t *)exif_blob, (uint32_t)exif_len,
                       filename, 0);

  if(res != 0)
    g_unlink(filename);

  return res;
}

// =============================================================================
// =============================================================================
// dt_imageio_dng_write_float — libtiff float CFA DNG writer (HDR merge)
//
// This replaces a hand-rolled byte-level TIFF assembler that emitted a single
// IFD with no ActiveArea, no DefaultCrop*, and no room for an auxiliary image.
// The merge now has to say three things that writer had no way to express: what
// the full sensor looked like, where the active area sits inside it, and which
// photosites every bracket frame actually covered.
// =============================================================================

// PhotometricInterpretation for a CFA mosaic (DNG spec). Not in older tiff.h.
#ifndef PHOTOMETRIC_CFA
#define PHOTOMETRIC_CFA 32803
#endif

// Shared metadata for the float DNG. Deliberately does NOT take a dt_image_t:
// the merge job assembles its colour data from several frames and has no single
// source image to point at, so everything crosses in the request.
static void _set_float_dng_metadata(TIFF *tif,
                                    const dt_imageio_dng_write_request_t *req)
{
  TIFFSetField(tif, TIFFTAG_XRESOLUTION, 300.0);
  TIFFSetField(tif, TIFFTAG_YRESOLUTION, 300.0);
  TIFFSetField(tif, TIFFTAG_RESOLUTIONUNIT, RESUNIT_INCH);

  gchar *software = g_strdup_printf("darktable %s", darktable_package_version);
  TIFFSetField(tif, TIFFTAG_SOFTWARE, software);
  g_free(software);

  // Camera identity. RawSpeed resolves its decoder from IFD0 Make/Model, so
  // without these it cannot identify the file at all; UniqueCameraModel is
  // required by DNG and is not carried by an Exif blob copied from the source.
  if(req->camera_maker && req->camera_maker[0])
    TIFFSetField(tif, TIFFTAG_MAKE, req->camera_maker);
  if(req->camera_model && req->camera_model[0])
    TIFFSetField(tif, TIFFTAG_MODEL, req->camera_model);
  if(req->camera_makermodel && req->camera_makermodel[0])
    TIFFSetField(tif, TIFFTAG_UNIQUECAMERAMODEL, req->camera_makermodel);

  const uint8_t dng_version[4]  = { 1, 4, 0, 0 };
  const uint8_t dng_backward[4] = { 1, 2, 0, 0 };
  TIFFSetField(tif, TIFFTAG_DNGVERSION, dng_version);
  TIFFSetField(tif, TIFFTAG_DNGBACKWARDVERSION, dng_backward);
  TIFFSetField(tif, TIFFTAG_BASELINEEXPOSURE, 0.0f);

  // AsShotNeutral: inverse of wb_coeffs, normalized so max = 1. Omitted rather
  // than faked when the coefficients are missing, so the reader falls back to
  // CalibrationIlluminant1 + ColorMatrix1 instead of a wrong daylight guess.
  if(req->wb_coeffs
     && req->wb_coeffs[0] > 0.0f
     && req->wb_coeffs[1] > 0.0f
     && req->wb_coeffs[2] > 0.0f)
  {
    float neutral[3];
    for(int i = 0; i < 3; i++) neutral[i] = 1.0f / req->wb_coeffs[i];
    const float m = fmaxf(neutral[0], fmaxf(neutral[1], neutral[2]));
    if(m > 0.0f) for(int i = 0; i < 3; i++) neutral[i] /= m;
    TIFFSetField(tif, TIFFTAG_ASSHOTNEUTRAL, 3, neutral);
  }

  // ColorMatrix1 (XYZ D65 -> cameraRGB). Fall back to XYZ-D65->sRGB when the
  // source carried no matrix, so the DNG still renders rather than failing to
  // open; mirrors what the hand-rolled writer did.
  float color_matrix[9];
  float non_zero = 0.0f;
  if(req->adobe_XYZ_to_CAM)
    for(int k = 0; k < 3; k++)
      for(int i = 0; i < 3; i++)
        non_zero += fabsf(req->adobe_XYZ_to_CAM[k][i]);
  if(non_zero > 0.0f)
  {
    for(int k = 0; k < 3; k++)
      for(int i = 0; i < 3; i++)
        color_matrix[k * 3 + i] = req->adobe_XYZ_to_CAM[k][i];
  }
  else
  {
    memcpy(color_matrix, xyz_to_srgb_d65, sizeof(color_matrix));
  }
  TIFFSetField(tif, TIFFTAG_COLORMATRIX1, 9, color_matrix);
  TIFFSetField(tif, TIFFTAG_CALIBRATIONILLUMINANT1, (uint16_t)21);  // D65
}

// CFA description in full-sensor phase. The mosaic is replaced onto the canvas
// at the offset the decoder found it, so the pattern that describes it is the
// sensor's own -- not the crop-shifted one the old single-IFD writer wanted.
static void _set_cfa_pattern_tags(TIFF *tif,
                                  const dt_imageio_dng_write_request_t *req)
{
  if(req->filter == 9u && req->xtrans)
  {
    const uint16_t dim[2] = { 6, 6 };
    uint8_t pattern[36];
    for(int j = 0; j < 6; j++)
      for(int i = 0; i < 6; i++)
        pattern[j * 6 + i] = req->xtrans[j][i];
    TIFFSetField(tif, TIFFTAG_CFAREPEATPATTERNDIM, dim);
    TIFFSetField(tif, TIFFTAG_CFAPATTERN, 36, pattern);
  }
  else
  {
    const uint16_t dim[2] = { 2, 2 };
    uint8_t pattern[4];
    _cfa_bytes_from_filters(req->filter, pattern);
    TIFFSetField(tif, TIFFTAG_CFAREPEATPATTERNDIM, dim);
    TIFFSetField(tif, TIFFTAG_CFAPATTERN, 4, pattern);
  }
}

// Geometry: ActiveArea plus the DefaultCrop pair.
//
// ActiveArea is what makes the reconstructed canvas honest -- it tells the
// reader that the margin we padded with zeros is margin, not black image data.
static void _set_geometry_tags(TIFF *tif,
                               const dt_imageio_dng_geometry_t *g)
{
  // ActiveArea is (top, left, bottom, right), bottom/right exclusive.
  const uint32_t active[4] = { (uint32_t)g->active_y,
                               (uint32_t)g->active_x,
                               (uint32_t)(g->active_y + g->active_height),
                               (uint32_t)(g->active_x + g->active_width) };
  TIFFSetField(tif, TIFFTAG_ACTIVEAREA, active);

  // These three are RATIONAL tags. libtiff stores RATIONAL arrays as float, so
  // they must be handed float[2] -- passing double[2] reads past the values and
  // writes garbage geometry (or crashes). The public struct keeps double because
  // that is the natural type for the caller; the narrowing happens here.
  float origin[2], size[2], scale[2];
  if(g->have_default_crop)
  {
    // UNTESTED source-DNG passthrough -- see dt_imageio_dng_geometry_t. No
    // caller sets this yet and no fixture exercises it.
    for(int i = 0; i < 2; i++)
    {
      origin[i] = (float)g->default_crop_origin[i];
      size[i] = (float)g->default_crop_size[i];
      scale[i] = (float)g->default_scale[i];
    }
  }
  else
  {
    // Derived from the decoded geometry: the default crop IS the active area,
    // expressed relative to it (DefaultCropOrigin is measured from the active
    // area's top-left, not the canvas's), at square pixels.
    origin[0] = origin[1] = 0.0f;
    size[0] = (float)g->active_width;
    size[1] = (float)g->active_height;
    scale[0] = scale[1] = 1.0f;
  }
  TIFFSetField(tif, TIFFTAG_DEFAULTCROPORIGIN, origin);
  TIFFSetField(tif, TIFFTAG_DEFAULTCROPSIZE, size);
  TIFFSetField(tif, TIFFTAG_DEFAULTSCALE, scale);
}

// Copy one canvas row: zeros in the optical margin, active data in the middle.
// BlackLevel is declared zero for this file, so a zero margin is consistent with
// the declared encoding rather than an arbitrary filler value.
static void _fill_canvas_row_float(float *row,
                                   const dt_imageio_dng_geometry_t *g,
                                   const float *pixel,
                                   const int y)
{
  memset(row, 0, (size_t)g->full_width * sizeof(float));
  const int ay = y - g->active_y;
  if(ay < 0 || ay >= g->active_height) return;
  memcpy(row + g->active_x,
         pixel + (size_t)ay * g->active_width,
         (size_t)g->active_width * sizeof(float));
}

static gboolean _write_float_raw_ifd(TIFF *tif,
                                     const dt_imageio_dng_write_request_t *req,
                                     const gboolean with_mask)
{
  const dt_imageio_dng_geometry_t *g = &req->geo;

  TIFFSetField(tif, TIFFTAG_SUBFILETYPE, 0);
  TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, (uint32_t)g->full_width);
  TIFFSetField(tif, TIFFTAG_IMAGELENGTH, (uint32_t)g->full_height);
  TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, (uint16_t)32);
  TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, (uint16_t)1);
  TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, (uint16_t)SAMPLEFORMAT_IEEEFP);
  TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, (uint16_t)PHOTOMETRIC_CFA);
  TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
  TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_NONE);
  TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
  TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, TIFFDefaultStripSize(tif, 0));

  _set_cfa_pattern_tags(tif, req);
  _set_geometry_tags(tif, &req->geo);
  _set_float_dng_metadata(tif, req);

  // rawprepare has already subtracted black and rescaled, so the data really is
  // black-at-zero; declaring anything else would double-correct on re-import.
  // Both are count-prefixed array tags, so both take a POINTER. WhiteLevel is
  // LONG and BlackLevel RATIONAL (float, as above); handing TIFFSetField a bare
  // value for either is read as a pointer and segfaults.
  const float black = 0.0f;
  const uint32_t white = (uint32_t)roundf(req->whitelevel);
  TIFFSetField(tif, TIFFTAG_BLACKLEVEL, (uint16_t)1, &black);
  TIFFSetField(tif, TIFFTAG_WHITELEVEL, (uint16_t)1, &white);

  // The SubIFD pointer table must be declared BEFORE the parent directory is
  // written; libtiff backpatches the offsets when each SubIFD is closed.
  toff_t sub_offsets[1] = { 0 };
  if(with_mask)
    TIFFSetField(tif, TIFFTAG_SUBIFD, (uint16_t)1, sub_offsets);

  float *row = dt_alloc_align_float((size_t)g->full_width);
  if(!row) return FALSE;
  gboolean ok = TRUE;
  for(int y = 0; y < g->full_height && ok; y++)
  {
    _fill_canvas_row_float(row, g, req->pixel, y);
    if(TIFFWriteScanline(tif, row, (uint32_t)y, 0) < 0)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[imageio_dng] failed writing raw scanline %d of %d",
               y, g->full_height);
      ok = FALSE;
    }
  }
  dt_free_align(row);
  if(!ok) return FALSE;

  if(!TIFFWriteDirectory(tif))
  {
    dt_print(DT_DEBUG_ALWAYS, "[imageio_dng] TIFFWriteDirectory failed for raw IFD");
    return FALSE;
  }
  return TRUE;
}

// Coverage as a standard DNG transparency mask: NewSubFileType=4, photometric
// "mask", 8-bit, one sample, at full-sensor dimensions so it shares a coordinate
// system with the raw IFD and needs no offset bookkeeping downstream.
//
// The optical margin is zero here too, and that is not merely padding: no
// bracket frame measured the margin, so "not covered" is the truthful value and
// the final crop must exclude it just as it excludes a warped-away edge.
static gboolean _write_coverage_mask_subifd(TIFF *tif,
                                            const dt_imageio_dng_write_request_t *req)
{
  const dt_imageio_dng_geometry_t *g = &req->geo;

  TIFFSetField(tif, TIFFTAG_SUBFILETYPE, (uint32_t)FILETYPE_MASK);
  TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, (uint32_t)g->full_width);
  TIFFSetField(tif, TIFFTAG_IMAGELENGTH, (uint32_t)g->full_height);
  TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, (uint16_t)8);
  TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, (uint16_t)1);
  TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, (uint16_t)SAMPLEFORMAT_UINT);
  TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, (uint16_t)PHOTOMETRIC_MASK);
  TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
  TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_ADOBE_DEFLATE);
  TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
  TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, TIFFDefaultStripSize(tif, 0));

  uint8_t *row = dt_alloc_align_uint8((size_t)g->full_width);
  if(!row) return FALSE;
  gboolean ok = TRUE;
  for(int y = 0; y < g->full_height && ok; y++)
  {
    memset(row, 0, (size_t)g->full_width);
    const int ay = y - g->active_y;
    if(ay >= 0 && ay < g->active_height)
      memcpy(row + g->active_x,
             req->coverage + (size_t)ay * g->active_width,
             (size_t)g->active_width);
    if(TIFFWriteScanline(tif, row, (uint32_t)y, 0) < 0)
    {
      dt_print(DT_DEBUG_ALWAYS,
               "[imageio_dng] failed writing mask scanline %d of %d",
               y, g->full_height);
      ok = FALSE;
    }
  }
  dt_free_align(row);
  if(!ok) return FALSE;

  if(!TIFFWriteDirectory(tif))
  {
    dt_print(DT_DEBUG_ALWAYS, "[imageio_dng] TIFFWriteDirectory failed for mask SubIFD");
    return FALSE;
  }
  return TRUE;
}

static gboolean _geometry_is_sane(const dt_imageio_dng_geometry_t *g)
{
  return g->full_width > 0 && g->full_height > 0
      && g->active_width > 0 && g->active_height > 0
      && g->active_x >= 0 && g->active_y >= 0
      && g->active_x + g->active_width <= g->full_width
      && g->active_y + g->active_height <= g->full_height;
}

gboolean dt_imageio_dng_write_float(const dt_imageio_dng_write_request_t *req)
{
  if(!req || !req->filename || !req->pixel) return FALSE;
  if(!_geometry_is_sane(&req->geo))
  {
    dt_print(DT_DEBUG_ALWAYS,
             "[imageio_dng] refusing to write %s: active area %dx%d+%d+%d "
             "does not fit the %dx%d sensor canvas",
             req->filename, req->geo.active_width, req->geo.active_height,
             req->geo.active_x, req->geo.active_y,
             req->geo.full_width, req->geo.full_height);
    return FALSE;
  }

  _install_dng_tiff_handlers();

  TIFF *tif = TIFFOpen(req->filename, "w");
  if(!tif)
  {
    dt_print(DT_DEBUG_ALWAYS, "[imageio_dng] cannot open %s for writing", req->filename);
    return FALSE;
  }
  _register_extra_dng_fields(tif);

  const gboolean with_mask = req->coverage != NULL;
  gboolean ok = _write_float_raw_ifd(tif, req, with_mask);
  if(ok && with_mask)
    ok = _write_coverage_mask_subifd(tif, req);

  TIFFClose(tif);

  // A half-written DNG is worse than none: it still imports, and then misbehaves
  // somewhere far from the cause. Delete it and let the caller report failure.
  if(!ok)
  {
    g_unlink(req->filename);
    return FALSE;
  }

  if(req->exif && req->exif_len > 0)
    dt_exif_write_blob((uint8_t *)req->exif, req->exif_len, req->filename, 0);

  return TRUE;
}

// Read the coverage plane back out of an HDR merge DNG.
//
// Returning NULL is the ordinary answer for any DNG that is not a
// coverage-carrying merge, so every failure path here is quiet by default --
// this gets called speculatively on files that were never expected to have a
// mask, and logging each one would be noise rather than diagnosis.
uint8_t *dt_imageio_dng_read_transparency_mask(const char *filename,
                                               int *width,
                                               int *height)
{
  if(!filename || !width || !height) return NULL;
  *width = 0;
  *height = 0;

  _install_dng_tiff_handlers();
  TIFF *tif = TIFFOpen(filename, "r");
  if(!tif) return NULL;

  // The active area bounds what the rest of darktable ever sees: rawprepare hands
  // the pipeline the active rectangle, so a mask covering the whole sensor canvas
  // would be offset from every buffer it is compared against. Default to the full
  // image when the tag is absent, which is the same thing for an active-area
  // canvas (what the merge writes today) and still correct for a full-sensor one.
  uint32_t aa[4] = { 0, 0, 0, 0 };
  uint32_t *aa_p = NULL;
  gboolean have_aa = FALSE;
  if(TIFFGetField(tif, TIFFTAG_ACTIVEAREA, &aa_p) && aa_p)
  {
    for(int i = 0; i < 4; i++) aa[i] = aa_p[i];
    have_aa = TRUE;
  }

  // Walk the SubIFDs looking for the transparency mask. Deliberately keyed on
  // NewSubFileType rather than position or photometric: that bit is what the DNG
  // spec makes authoritative, and it is the same bit rawspeed uses to know this
  // IFD is not the raw payload.
  uint16_t n_sub = 0;
  toff_t *sub_offsets = NULL;
  if(!TIFFGetField(tif, TIFFTAG_SUBIFD, &n_sub, &sub_offsets)
     || n_sub == 0
     || !sub_offsets)
  {
    TIFFClose(tif);
    return NULL;
  }

  // Copy the offsets: libtiff owns that array and invalidates it on directory
  // change, which is exactly what TIFFSetSubDirectory() below does.
  toff_t *offsets = g_malloc_n(n_sub, sizeof(toff_t));
  if(!offsets)
  {
    TIFFClose(tif);
    return NULL;
  }
  memcpy(offsets, sub_offsets, (size_t)n_sub * sizeof(toff_t));

  uint8_t *mask = NULL;
  for(uint16_t s = 0; s < n_sub && !mask; s++)
  {
    if(!TIFFSetSubDirectory(tif, offsets[s])) continue;

    uint32_t subfile = 0;
    if(!TIFFGetField(tif, TIFFTAG_SUBFILETYPE, &subfile)) continue;
    if(!(subfile & FILETYPE_MASK)) continue;

    uint32_t mw = 0, mh = 0;
    uint16_t bps = 0, spp = 0;
    TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &mw);
    TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &mh);
    TIFFGetFieldDefaulted(tif, TIFFTAG_BITSPERSAMPLE, &bps);
    TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLESPERPIXEL, &spp);
    if(mw == 0 || mh == 0 || bps != 8 || spp != 1) continue;

    // Clamp the requested window to what the mask actually contains rather than
    // trusting ActiveArea against a differently-sized mask; a malformed pair of
    // tags should yield a smaller mask, never an out-of-bounds read.
    uint32_t x0 = 0, y0 = 0, x1 = mw, y1 = mh;
    if(have_aa)
    {
      y0 = MIN(aa[0], mh);
      x0 = MIN(aa[1], mw);
      y1 = MIN(aa[2], mh);
      x1 = MIN(aa[3], mw);
    }
    if(x1 <= x0 || y1 <= y0) continue;

    const uint32_t out_w = x1 - x0;
    const uint32_t out_h = y1 - y0;

    if((uint64_t)TIFFScanlineSize(tif) < (uint64_t)mw) continue;

    uint8_t *row = dt_alloc_align_uint8((size_t)TIFFScanlineSize(tif));
    uint8_t *out = dt_alloc_align_uint8((size_t)out_w * out_h);
    if(!row || !out)
    {
      dt_free_align(row);
      dt_free_align(out);
      break;
    }

    // Read from row 0, not from y0. The mask is DEFLATE-compressed, and a
    // compressed strip has no random access: asking libtiff for a scanline in
    // the middle of one fails outright with "Compression algorithm does not
    // support random access". Rows before the active area are decoded and
    // discarded, which costs nothing worth optimising against a mask this size.
    gboolean ok = TRUE;
    for(uint32_t y = 0; y < y1 && ok; y++)
    {
      if(TIFFReadScanline(tif, row, y, 0) < 0) ok = FALSE;
      else if(y >= y0) memcpy(out + (size_t)(y - y0) * out_w, row + x0, out_w);
    }
    dt_free_align(row);

    if(ok)
    {
      mask = out;
      *width = (int)out_w;
      *height = (int)out_h;
    }
    else
      dt_free_align(out);
  }

  g_free(offsets);
  TIFFClose(tif);
  return mask;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
