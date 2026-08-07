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

/* Round-trip tests for the HDR merge float DNG writer and its coverage-mask
 * reader.
 *
 * These assert on the FILE, not on the writer's return value: everything is read
 * back through libtiff independently, because the interesting failures here are
 * tags that were accepted by TIFFSetField and then written wrong. Two such bugs
 * were found exactly this way during development -- passing a bare value where
 * libtiff wanted a pointer, and passing double where it stores RATIONAL as
 * float. Both segfaulted or silently corrupted geometry, and neither was
 * visible from the writer's own point of view.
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
#include <glib.h>
#include <glib/gstdio.h>
#include <tiffio.h>

#include "common/darktable.h"      // dt_free_align
#include "common/hdr_alignment.h"  // DT_HDR_VALID: the writer and the aligner must agree on it
#include "imageio/imageio_dng.h"

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

#ifndef PHOTOMETRIC_CFA
#define PHOTOMETRIC_CFA 32803
#endif

#define FULL_W 96
#define FULL_H 72
#define ACT_X 4
#define ACT_Y 2
#define ACT_W 88
#define ACT_H 68

// A coverage shape with an asymmetric border, so a transposed or mirrored mask
// cannot pass by accident.
static int _covered(const int x, const int y)
{
  return x >= 5 && y >= 3 && x < ACT_W - 9 && y < ACT_H - 7;
}

static gchar *_tmp_path(const char *leaf)
{
  return g_build_filename(g_get_tmp_dir(), leaf, NULL);
}

static void _fill(float **pix, uint8_t **cov)
{
  *pix = malloc(sizeof(float) * ACT_W * ACT_H);
  *cov = malloc(ACT_W * ACT_H);
  assert_non_null(*pix);
  assert_non_null(*cov);
  for(int y = 0; y < ACT_H; y++)
    for(int x = 0; x < ACT_W; x++)
    {
      (*pix)[y * ACT_W + x] = (float)((x * 7 + y * 13) % 251) / 251.0f;
      (*cov)[y * ACT_W + x] = _covered(x, y) ? DT_HDR_VALID : 0;
    }
}

static const float _wb[3] = { 2.0f, 1.0f, 1.5f };
static const float _cam[4][3] = { { 0.9f, 0.1f, 0.0f },
                                  { 0.0f, 1.0f, 0.0f },
                                  { 0.0f, 0.0f, 1.1f },
                                  { 0.0f, 0.0f, 0.0f } };

static void _base_request(dt_imageio_dng_write_request_t *req,
                          const char *path,
                          const float *pix,
                          const uint8_t *cov)
{
  memset(req, 0, sizeof(*req));
  req->filename = path;
  req->pixel = pix;
  req->geo.full_width = FULL_W;
  req->geo.full_height = FULL_H;
  req->geo.active_x = ACT_X;
  req->geo.active_y = ACT_Y;
  req->geo.active_width = ACT_W;
  req->geo.active_height = ACT_H;
  req->filter = 0x94949494u;  // RGGB
  req->whitelevel = 1.0f;
  req->wb_coeffs = _wb;
  req->adobe_XYZ_to_CAM = _cam;
  req->camera_maker = "SONY";
  req->camera_model = "ILCE-7M2";
  req->camera_makermodel = "SONY ILCE-7M2";
  req->coverage = cov;
}

/* Everything the DNG must say about its own geometry, read back with libtiff
 * rather than trusted. The geometry tags are the ones that silently corrupt:
 * they are accepted unconditionally by TIFFSetField and only a read-back can
 * tell whether the right bytes landed. */
static void test_dng_geometry_round_trip(void **state)
{
  (void)state;
  float *pix;
  uint8_t *cov;
  _fill(&pix, &cov);
  gchar *path = _tmp_path("dt-test-hdr-geometry.dng");

  dt_imageio_dng_write_request_t req;
  _base_request(&req, path, pix, cov);
  assert_true(dt_imageio_dng_write_float(&req));

  TIFF *tif = TIFFOpen(path, "r");
  assert_non_null(tif);

  uint32_t w = 0, h = 0;
  uint16_t bps = 0, spp = 0, fmt = 0, photo = 0;
  TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &w);
  TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &h);
  TIFFGetField(tif, TIFFTAG_BITSPERSAMPLE, &bps);
  TIFFGetField(tif, TIFFTAG_SAMPLESPERPIXEL, &spp);
  TIFFGetField(tif, TIFFTAG_SAMPLEFORMAT, &fmt);
  TIFFGetField(tif, TIFFTAG_PHOTOMETRIC, &photo);
  assert_int_equal(w, FULL_W);
  assert_int_equal(h, FULL_H);
  assert_int_equal(bps, 32);
  assert_int_equal(spp, 1);
  assert_int_equal(fmt, SAMPLEFORMAT_IEEEFP);
  assert_int_equal(photo, PHOTOMETRIC_CFA);

  // ActiveArea is (top, left, bottom, right), bottom/right exclusive.
  uint32_t *aa = NULL;
  assert_true(TIFFGetField(tif, TIFFTAG_ACTIVEAREA, &aa) && aa);
  assert_int_equal(aa[0], ACT_Y);
  assert_int_equal(aa[1], ACT_X);
  assert_int_equal(aa[2], ACT_Y + ACT_H);
  assert_int_equal(aa[3], ACT_X + ACT_W);

  // RATIONAL arrays: libtiff stores these as float. Reading them back as float
  // is what proves the writer did not hand it doubles.
  float *origin = NULL, *size = NULL, *scale = NULL;
  assert_true(TIFFGetField(tif, TIFFTAG_DEFAULTCROPORIGIN, &origin) && origin);
  assert_true(TIFFGetField(tif, TIFFTAG_DEFAULTCROPSIZE, &size) && size);
  assert_true(TIFFGetField(tif, TIFFTAG_DEFAULTSCALE, &scale) && scale);
  assert_float_equal(origin[0], 0.0f, 1e-6);
  assert_float_equal(origin[1], 0.0f, 1e-6);
  assert_float_equal(size[0], (float)ACT_W, 1e-3);
  assert_float_equal(size[1], (float)ACT_H, 1e-3);
  assert_float_equal(scale[0], 1.0f, 1e-6);
  assert_float_equal(scale[1], 1.0f, 1e-6);

  // rawprepare has already normalized, so black must be declared zero -- any
  // other value would be applied a second time on re-import.
  // Both are count-prefixed array tags, so the read takes a count out-param
  // too; asking for just the value pointer scribbles the count over it.
  float *black = NULL;
  uint32_t *white = NULL;
  uint16_t bcount = 0, wcount = 0;
  assert_true(TIFFGetField(tif, TIFFTAG_BLACKLEVEL, &bcount, &black) && black);
  assert_int_equal(bcount, 1);
  assert_float_equal(black[0], 0.0f, 1e-6);
  assert_true(TIFFGetField(tif, TIFFTAG_WHITELEVEL, &wcount, &white) && white);
  assert_int_equal(wcount, 1);
  assert_int_equal(white[0], 1);

  // Camera identity: without Make/Model rawspeed cannot resolve a decoder at all.
  char *make = NULL, *model = NULL, *unique = NULL;
  assert_true(TIFFGetField(tif, TIFFTAG_MAKE, &make));
  assert_true(TIFFGetField(tif, TIFFTAG_MODEL, &model));
  assert_true(TIFFGetField(tif, TIFFTAG_UNIQUECAMERAMODEL, &unique));
  assert_string_equal(make, "SONY");
  assert_string_equal(model, "ILCE-7M2");
  assert_string_equal(unique, "SONY ILCE-7M2");

  TIFFClose(tif);
  g_unlink(path);
  g_free(path);
  free(pix);
  free(cov);
}

/* The CFA description must survive in full-sensor phase, for both layouts. A
 * wrong pattern here swaps colour channels on re-import, which is the kind of
 * bug that looks like a colour-management problem and gets chased in the wrong
 * file entirely. */
static void test_dng_cfa_pattern_round_trip(void **state)
{
  (void)state;
  float *pix;
  uint8_t *cov;
  _fill(&pix, &cov);

  // Bayer RGGB
  {
    gchar *path = _tmp_path("dt-test-hdr-bayer.dng");
    dt_imageio_dng_write_request_t req;
    _base_request(&req, path, pix, cov);
    assert_true(dt_imageio_dng_write_float(&req));

    TIFF *tif = TIFFOpen(path, "r");
    assert_non_null(tif);
    uint16_t *dim = NULL;
    uint8_t *pat = NULL;
    uint32_t count = 0;
    assert_true(TIFFGetField(tif, TIFFTAG_CFAREPEATPATTERNDIM, &dim) && dim);
    assert_int_equal(dim[0], 2);
    assert_int_equal(dim[1], 2);
    assert_true(TIFFGetField(tif, TIFFTAG_CFAPATTERN, &count, &pat) && pat);
    assert_int_equal(count, 4);
    // 0=R 1=G 2=B, so RGGB is 0,1,1,2.
    assert_int_equal(pat[0], 0);
    assert_int_equal(pat[1], 1);
    assert_int_equal(pat[2], 1);
    assert_int_equal(pat[3], 2);
    TIFFClose(tif);
    g_unlink(path);
    g_free(path);
  }

  // X-Trans: 6x6, written verbatim.
  {
    uint8_t xtrans[6][6] = { { 1, 1, 0, 1, 1, 2 },
                             { 1, 1, 2, 1, 1, 0 },
                             { 2, 0, 1, 0, 2, 1 },
                             { 1, 1, 2, 1, 1, 0 },
                             { 1, 1, 0, 1, 1, 2 },
                             { 0, 2, 1, 2, 0, 1 } };
    gchar *path = _tmp_path("dt-test-hdr-xtrans.dng");
    dt_imageio_dng_write_request_t req;
    _base_request(&req, path, pix, cov);
    req.filter = 9u;
    req.xtrans = (const uint8_t (*)[6])xtrans;
    assert_true(dt_imageio_dng_write_float(&req));

    TIFF *tif = TIFFOpen(path, "r");
    assert_non_null(tif);
    uint16_t *dim = NULL;
    uint8_t *pat = NULL;
    uint32_t count = 0;
    assert_true(TIFFGetField(tif, TIFFTAG_CFAREPEATPATTERNDIM, &dim) && dim);
    assert_int_equal(dim[0], 6);
    assert_int_equal(dim[1], 6);
    assert_true(TIFFGetField(tif, TIFFTAG_CFAPATTERN, &count, &pat) && pat);
    assert_int_equal(count, 36);
    for(int j = 0; j < 6; j++)
      for(int i = 0; i < 6; i++)
        assert_int_equal(pat[j * 6 + i], xtrans[j][i]);
    TIFFClose(tif);
    g_unlink(path);
    g_free(path);
  }

  free(pix);
  free(cov);
}

/* The mask SubIFD must be described the way rawspeed expects, because that is
 * what keeps it from being mistaken for the raw payload:
 * DngDecoder::dropUnsuportedChunks() drops IFDs whose NewSubFileType has bit 2
 * set, and that bit is the entire contract. */
static void test_dng_mask_subifd_shape(void **state)
{
  (void)state;
  float *pix;
  uint8_t *cov;
  _fill(&pix, &cov);
  gchar *path = _tmp_path("dt-test-hdr-mask.dng");

  dt_imageio_dng_write_request_t req;
  _base_request(&req, path, pix, cov);
  assert_true(dt_imageio_dng_write_float(&req));

  TIFF *tif = TIFFOpen(path, "r");
  assert_non_null(tif);

  uint16_t n_sub = 0;
  toff_t *offsets = NULL;
  assert_true(TIFFGetField(tif, TIFFTAG_SUBIFD, &n_sub, &offsets) && offsets);
  assert_int_equal(n_sub, 1);
  const toff_t off = offsets[0];
  assert_true(TIFFSetSubDirectory(tif, off));

  uint32_t subfile = 0, mw = 0, mh = 0;
  uint16_t bps = 0, spp = 0, photo = 0, comp = 0;
  assert_true(TIFFGetField(tif, TIFFTAG_SUBFILETYPE, &subfile));
  TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &mw);
  TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &mh);
  TIFFGetFieldDefaulted(tif, TIFFTAG_BITSPERSAMPLE, &bps);
  TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLESPERPIXEL, &spp);
  TIFFGetField(tif, TIFFTAG_PHOTOMETRIC, &photo);
  TIFFGetField(tif, TIFFTAG_COMPRESSION, &comp);

  assert_true((subfile & FILETYPE_MASK) != 0);  // the bit rawspeed keys on
  assert_int_equal(mw, FULL_W);                 // shares the raw IFD's coordinates
  assert_int_equal(mh, FULL_H);
  assert_int_equal(bps, 8);
  assert_int_equal(spp, 1);
  assert_int_equal(photo, PHOTOMETRIC_MASK);
  assert_int_equal(comp, COMPRESSION_ADOBE_DEFLATE);

  TIFFClose(tif);
  g_unlink(path);
  g_free(path);
  free(pix);
  free(cov);
}

/* Write then read the coverage plane and require it back byte for byte, cropped
 * to the active area. This is the property the final crop rests on: if coverage
 * shifts by even a row between write and read, the crop silently includes
 * photosites no frame measured. */
static void test_dng_mask_contents_exact(void **state)
{
  (void)state;
  float *pix;
  uint8_t *cov;
  _fill(&pix, &cov);
  gchar *path = _tmp_path("dt-test-hdr-maskdata.dng");

  dt_imageio_dng_write_request_t req;
  _base_request(&req, path, pix, cov);
  assert_true(dt_imageio_dng_write_float(&req));

  int rw = 0, rh = 0;
  uint8_t *back = dt_imageio_dng_read_transparency_mask(path, &rw, &rh);
  assert_non_null(back);
  assert_int_equal(rw, ACT_W);
  assert_int_equal(rh, ACT_H);
  for(int y = 0; y < ACT_H; y++)
    for(int x = 0; x < ACT_W; x++)
      assert_int_equal(back[y * ACT_W + x], _covered(x, y) ? DT_HDR_VALID : 0);

  dt_free_align(back);
  g_unlink(path);
  g_free(path);
  free(pix);
  free(cov);
}

static void test_dng_no_mask_and_bad_geometry(void **state)
{
  (void)state;
  float *pix;
  uint8_t *cov;
  _fill(&pix, &cov);

  // A merge written without coverage must have no mask, and the reader must say
  // so plainly rather than inventing one -- NULL is the ordinary answer for
  // every DNG that is not a coverage-carrying merge.
  {
    gchar *path = _tmp_path("dt-test-hdr-nomask.dng");
    dt_imageio_dng_write_request_t req;
    _base_request(&req, path, pix, cov);
    req.coverage = NULL;
    assert_true(dt_imageio_dng_write_float(&req));

    int rw = -1, rh = -1;
    assert_null(dt_imageio_dng_read_transparency_mask(path, &rw, &rh));
    assert_int_equal(rw, 0);
    assert_int_equal(rh, 0);
    g_unlink(path);
    g_free(path);
  }

  // Geometry that cannot contain the active area must be refused, and must not
  // leave a partial file behind: a truncated DNG still imports and then
  // misbehaves far from the cause.
  {
    gchar *path = _tmp_path("dt-test-hdr-bad.dng");
    g_unlink(path);
    dt_imageio_dng_write_request_t req;
    _base_request(&req, path, pix, cov);
    req.geo.active_x = FULL_W;  // starts past the right edge
    assert_false(dt_imageio_dng_write_float(&req));
    assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    g_free(path);
  }

  // Reader on a file that is not a DNG at all.
  {
    gchar *path = _tmp_path("dt-test-hdr-garbage.dng");
    FILE *f = g_fopen(path, "wb");
    assert_non_null(f);
    fwrite("not a tiff at all", 1, 17, f);
    fclose(f);
    int rw = -1, rh = -1;
    assert_null(dt_imageio_dng_read_transparency_mask(path, &rw, &rh));
    g_unlink(path);
    g_free(path);
  }

  free(pix);
  free(cov);
}

int main(int argc, char *argv[])
{
  (void)argc;
  (void)argv;
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_dng_geometry_round_trip),
    cmocka_unit_test(test_dng_cfa_pattern_round_trip),
    cmocka_unit_test(test_dng_mask_subifd_shape),
    cmocka_unit_test(test_dng_mask_contents_exact),
    cmocka_unit_test(test_dng_no_mask_and_bad_geometry),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
