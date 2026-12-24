/*
 * jpegtran.c
 *
 * This file was part of the Independent JPEG Group's software:
 * Copyright (C) 1995-2010, Thomas G. Lane, Guido Vollbeding.
 * libjpeg-turbo Modifications:
 * Copyright (C) 2010, 2014, D. R. Commander.
 * mozjpeg Modifications:
 * Copyright (C) 2014, Mozilla Corporation.
 * For conditions of distribution and use, see the accompanying README file.
 *
 * This file contains a command-line user interface for JPEG transcoding.
 * It is very similar to cjpeg.c, and partly to djpeg.c, but provides
 * lossless transcoding between different JPEG file formats.  It also
 * provides some lossless and sort-of-lossless transformations of JPEG data.
 */

/* Modified by Felix Hanau: optimizes a file in place instead of being a program
 * of its own. The coefficients are read once, encoded in every layout worth
 * trying, and the smallest result is decoded again and compared before it
 * replaces the file. */

#include "mozjpeg/jinclude.h"
#include "mozjpeg/jpeglib.h"
#include "mozjpeg/transupp.h"           /* Support routines for jpegtran */
#include "main.h"
#include "support.h"
#include <algorithm>
#include <setjmp.h>

struct ErrorManager {
  struct jpeg_error_mgr base;           /* must come first */
  jmp_buf escape;
  const char* file;
};

/* libjpeg reports errors through longjmp, which must not skip destructors, so
 * everything that has to be released lives here and nothing in Run() does. */
struct Transcoder {
  ErrorManager err;
  struct jpeg_decompress_struct src, check;
  struct jpeg_compress_struct dst;
  bool src_live, check_live, dst_live;

  const unsigned char* in;
  size_t in_size;
  size_t image_size;                    /* of the image itself, up to EOI */

  jvirt_barray_ptr* coefs;              /* as read */
  jvirt_barray_ptr* out_coefs;          /* after the transformation, if any */
  jpeg_transform_info transform;
  bool transformed;                     /* out_coefs has been filled */
  bool copy_exif;

  unsigned char* out;                   /* the encoding in progress */
  unsigned long out_size;
  unsigned char* best;
  unsigned long best_size;
};

static bool is_exif(jpeg_saved_marker_ptr marker) {
  return marker->marker == JPEG_APP0 + 1 && marker->data_length >= 6 && !memcmp(marker->data, "Exif\0", 6);
}

static void copy_markers(Transcoder* t, bool exif_only) {
  for (jpeg_saved_marker_ptr marker = t->src.marker_list; marker; marker = marker->next) {
    if (exif_only && !is_exif(marker)) continue;
    if (t->dst.write_JFIF_header && marker->marker == JPEG_APP0 &&
        marker->data_length >= 5 && !memcmp(marker->data, "JFIF", 5))
      continue;                 /* reject duplicate JFIF */
    if (t->dst.write_Adobe_marker && marker->marker == JPEG_APP0 + 14 &&
        marker->data_length >= 5 && !memcmp(marker->data, "Adobe", 5))
      continue;                 /* reject duplicate Adobe */
    jpeg_write_marker(&t->dst, marker->marker, marker->data, marker->data_length);
  }
}

/* Map Exif orientation values to correct JXFORM_CODE */
static const JXFORM_CODE orient_jxform[9] = {
  JXFORM_NONE,
  JXFORM_NONE,
  JXFORM_FLIP_H,
  JXFORM_ROT_180,
  JXFORM_FLIP_V,
  JXFORM_TRANSPOSE,
  JXFORM_ROT_90,
  JXFORM_TRANSVERSE,
  JXFORM_ROT_270
};

/* Get Exif image orientation. Copied from adjust_exif_parameters. */
LOCAL(unsigned int)
get_exif_orientation (JOCTET *data, unsigned int length)
{
  boolean is_motorola; /* Flag for byte order */
  unsigned int number_of_tags, tagnum;
  unsigned int offset;

  if (length < 12) return 0; /* Length of an IFD entry */

  /* Discover byte order */
  if (GETJOCTET(data[0]) == 0x49 && GETJOCTET(data[1]) == 0x49)
    is_motorola = FALSE;
  else if (GETJOCTET(data[0]) == 0x4D && GETJOCTET(data[1]) == 0x4D)
    is_motorola = TRUE;
  else
    return 0;

  /* Check Tag Mark */
  if (is_motorola) {
    if (GETJOCTET(data[2]) != 0) return 0;
    if (GETJOCTET(data[3]) != 0x2A) return 0;
  } else {
    if (GETJOCTET(data[3]) != 0) return 0;
    if (GETJOCTET(data[2]) != 0x2A) return 0;
  }

  /* Get first IFD offset (offset to IFD0) */
  if (is_motorola) {
    if (GETJOCTET(data[4]) != 0) return 0;
    if (GETJOCTET(data[5]) != 0) return 0;
    offset = GETJOCTET(data[6]);
    offset <<= 8;
    offset += GETJOCTET(data[7]);
  } else {
    if (GETJOCTET(data[7]) != 0) return 0;
    if (GETJOCTET(data[6]) != 0) return 0;
    offset = GETJOCTET(data[5]);
    offset <<= 8;
    offset += GETJOCTET(data[4]);
  }
  if (offset > length - 2) return 0; /* check end of data segment */

  /* Get the number of directory entries contained in this IFD */
  if (is_motorola) {
    number_of_tags = GETJOCTET(data[offset]);
    number_of_tags <<= 8;
    number_of_tags += GETJOCTET(data[offset+1]);
  } else {
    number_of_tags = GETJOCTET(data[offset+1]);
    number_of_tags <<= 8;
    number_of_tags += GETJOCTET(data[offset]);
  }
  if (number_of_tags == 0) return 0;
  offset += 2;

  /* Search for Orientation Tag in this IFD */
  do {
    if (offset > length - 12) return 0; /* check end of data segment */
    /* Get Tag number */
    if (is_motorola) {
      tagnum = GETJOCTET(data[offset]);
      tagnum <<= 8;
      tagnum += GETJOCTET(data[offset+1]);
    } else {
      tagnum = GETJOCTET(data[offset+1]);
      tagnum <<= 8;
      tagnum += GETJOCTET(data[offset]);
    }
    if (tagnum == 0x0112) {
      if (is_motorola) {
        return GETJOCTET(data[offset+9]);
      } else {
        return GETJOCTET(data[offset+8]);
      }
    }
    offset += 12;
  } while (--number_of_tags);
  return 0;
}

METHODDEF(void)
output_message (j_common_ptr cinfo)
{
  char buffer[JMSG_LENGTH_MAX];
  (*cinfo->err->format_message) (cinfo, buffer);
  fprintf(stderr, "%s: %s\n", ((ErrorManager*)cinfo->err)->file, buffer);
}

METHODDEF(void)
error_exit (j_common_ptr cinfo)
{
  (*cinfo->err->output_message) (cinfo);
  longjmp(((ErrorManager*)cinfo->err)->escape, 1);
}

enum Layout {
  BASELINE,             /* one scan, or as few as the format allows */
  BASELINE_LUMA_SPLIT,  /* luma and chroma in separate scans */
  BASELINE_SPLIT,       /* one scan per component */
  PROGRESSIVE           /* the best of the scan scripts that mozjpeg tries */
};

/* Encodes the coefficients and keeps the result if it is the smallest so far. */
static void Encode(Transcoder* t, Layout layout, const ECTOptions& Options) {
  static const jpeg_scan_info luma_split[2] = {{1, {0}, 0, 63, 0, 0}, {2, {1, 2}, 0, 63, 0, 0}};
  static const jpeg_scan_info split[4] = {{1, {0}, 0, 63, 0, 0}, {1, {1}, 0, 63, 0, 0}, {1, {2}, 0, 63, 0, 0}, {1, {3}, 0, 63, 0, 0}};
  struct jpeg_compress_struct* dst = &t->dst;

  dst->err = &t->err.base;
  jpeg_create_compress(dst);
  t->dst_live = true;
  /* Must precede the defaults, which depend on it. */
  jpeg_c_set_int_param(dst, JINT_COMPRESS_PROFILE, layout == PROGRESSIVE ? JCP_MAX_COMPRESSION : JCP_FASTEST);
  jpeg_copy_critical_parameters(&t->src, dst);
  if (t->transform.transform != JXFORM_NONE) {
    t->out_coefs = jtransform_adjust_parameters(&t->src, dst, t->coefs, &t->transform);
  }
  dst->optimize_coding = !Options.Arithmetic;
  dst->arith_code = Options.Arithmetic;
  if (layout != PROGRESSIVE) {
    dst->num_scans = layout == BASELINE ? 0 : layout == BASELINE_LUMA_SPLIT ? 2 : dst->num_components;
    dst->scan_info = layout == BASELINE ? 0 : layout == BASELINE_LUMA_SPLIT ? luma_split : split;
  }

  jpeg_mem_dest(dst, &t->out, &t->out_size);
  /* Only sets up the encoder; the image data is written at the end. */
  jpeg_write_coefficients(dst, t->out_coefs);
  if (!Options.strip || t->copy_exif) {
    copy_markers(t, Options.strip);
  }
  /* Some transformations work in place, so this must happen only once. */
  if (t->transform.transform != JXFORM_NONE && !t->transformed) {
    jtransform_execute_transformation(&t->src, dst, t->coefs, &t->transform);
    t->transformed = true;
  }
  jpeg_finish_compress(dst);
  jpeg_destroy_compress(dst);
  t->dst_live = false;

  if (!t->best || t->out_size < t->best_size) {
    std::swap(t->best, t->out);
    std::swap(t->best_size, t->out_size);
  }
  free(t->out);
  t->out = 0;
  t->out_size = 0;
}

/* Decodes the best encoding and compares its coefficients and quantization
 * tables with what went into it. */
static bool Verify(Transcoder* t) {
  struct jpeg_decompress_struct* check = &t->check;
  check->err = &t->err.base;
  jpeg_create_decompress(check);
  t->check_live = true;
  jpeg_mem_src(check, t->best, t->best_size);
  jpeg_read_header(check, TRUE);
  jvirt_barray_ptr* coefs = jpeg_read_coefficients(check);
  if (check->num_components != t->src.num_components || check->jpeg_color_space != t->src.jpeg_color_space) return false;
  const bool plain = t->transform.transform == JXFORM_NONE;
  if (plain && (check->image_width != t->src.image_width || check->image_height != t->src.image_height)) return false;

  for (int ci = 0; ci < check->num_components; ci++) {
    const jpeg_component_info* a = &t->src.comp_info[ci];
    const jpeg_component_info* b = &check->comp_info[ci];
    if (plain && (a->h_samp_factor != b->h_samp_factor || a->v_samp_factor != b->v_samp_factor ||
                  !a->quant_table != !b->quant_table ||
                  (a->quant_table && memcmp(a->quant_table->quantval, b->quant_table->quantval, sizeof(a->quant_table->quantval))))) return false;
    for (JDIMENSION row = 0; row < b->height_in_blocks; row++) {
      JBLOCKARRAY x = (*t->src.mem->access_virt_barray) ((j_common_ptr)&t->src, t->out_coefs[ci], row, 1, FALSE);
      JBLOCKARRAY y = (*check->mem->access_virt_barray) ((j_common_ptr)check, coefs[ci], row, 1, FALSE);
      if (memcmp(x[0], y[0], b->width_in_blocks * sizeof(JBLOCK))) return false;
    }
  }
  return true;
}

/* Finds the best encoding. Returns false on error or if there is nothing to
 * do; a message has been printed if one is due. */
static bool Run(Transcoder* t, const ECTOptions& Options) {
  struct jpeg_decompress_struct* src = &t->src;
  if (setjmp(t->err.escape)) return false;

  src->err = jpeg_std_error(&t->err.base);
  src->err->output_message = output_message;
  src->err->error_exit = error_exit;
  jpeg_create_decompress(src);
  t->src_live = true;
  jpeg_mem_src(src, t->in, t->in_size);
  if (!Options.strip) {
    jcopy_markers_setup(src, JCOPYOPT_ALL);
  } else if (Options.Autorotate) {
    jpeg_save_markers(src, JPEG_APP0 + 1, 0xFFFF);
  }
  jpeg_read_header(src, TRUE);

  /* Exif is usually the first APP1 marker, but XMP may precede it. */
  t->transform.transform = JXFORM_NONE;
  for (jpeg_saved_marker_ptr marker = src->marker_list; Options.Autorotate && marker; marker = marker->next) {
    if (!is_exif(marker)) continue;
    unsigned orientation = get_exif_orientation(marker->data + 6, marker->data_length - 6);
    if (orientation > 1 && orientation <= 8) {
      t->transform.transform = orient_jxform[orientation];
      t->transform.perfect = Options.Autorotate > 1;
      t->transform.trim = TRUE;
      /* If perfect requested but not possible, show warning and do not transform */
      if (!jtransform_request_workspace(src, &t->transform)) {
        fprintf(stderr, "ECT: %s can't be transformed perfectly\n", t->err.file);
        t->transform.transform = JXFORM_NONE;
        t->copy_exif = true;
      }
    }
    break;
  }

  t->out_coefs = t->coefs = jpeg_read_coefficients(src);
  if (Options.Strict && src->err->num_warnings) {
    fprintf(stderr, "%s: damaged, left alone in strict mode\n", t->err.file);
    return false;
  }
  /* What is left in the buffer follows the image. A truncated file ends with a
   * marker made up by the library, which is not in our buffer. */
  const JOCTET* rest = src->src->next_input_byte;
  t->image_size = rest >= t->in && rest <= t->in + t->in_size ? rest - t->in : t->in_size;

  const bool progressive = src->progressive_mode || Options.Progressive;
  const bool multiscan = progressive || src->input_scan_number > 1 || src->jpeg_color_space == JCS_RGB;
  Encode(t, BASELINE, Options);
  /* More than one scan is common for progressive files but rare otherwise, and
   * some hardware decoders cannot read it. */
  if (multiscan && src->num_components >= 3) {
    if (src->num_components == 3) Encode(t, BASELINE_LUMA_SPLIT, Options);
    Encode(t, BASELINE_SPLIT, Options);
  }
  if (progressive) Encode(t, PROGRESSIVE, Options);

  if (!Verify(t)) {
    fprintf(stderr, "%s: optimized JPEG does not decode to the original image, result discarded\n", t->err.file);
    return false;
  }
  return true;
}

/* Finds the header of the Multi-Picture Format index, which offsets to further
 * images in the file are relative to. Returns 0 if there is none. */
static size_t FindMPF(const unsigned char* p, size_t size, size_t* length) {
  size_t pos = 2;
  while (pos + 4 <= size && p[pos] == 0xFF) {
    unsigned marker = p[pos + 1];
    if (marker == 0xFF) {pos++; continue;}
    if (marker == 0xDA || marker == 0xD9) break;
    size_t len = p[pos + 2] << 8 | p[pos + 3];
    if (len < 2 || len > size - pos - 2) break;
    if (marker == 0xE2 && len >= 6 + 8 && !memcmp(p + pos + 4, "MPF", 4)) {
      *length = len - 6;
      return pos + 8;
    }
    pos += 2 + len;
  }
  return 0;
}

/* The first image of a multi-picture file changed its size, which moves the
 * others. Updates the index. Returns false if it cannot be made sense of. */
static bool UpdateMPF(const unsigned char* in, size_t old_end, unsigned char* out, size_t new_end) {
  size_t old_len, len;
  size_t old_base = FindMPF(in, old_end, &old_len);
  size_t base = FindMPF(out, new_end, &len);
  if (!old_base) return true;
  if (!base || len != old_len) return false;
  unsigned char* p = out + base;
  const bool big = p[0] == 'M';
  if (memcmp(p, big ? "MM\0*" : "II*\0", 4)) return false;
  auto get = [&](size_t at, unsigned n) {
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++) v |= (uint32_t)p[at + i] << 8 * (big ? n - 1 - i : i);
    return v;
  };
  auto put = [&](size_t at, uint32_t v) {
    for (unsigned i = 0; i < 4; i++) p[at + i] = v >> 8 * (big ? 3 - i : i);
  };
  size_t ifd = get(4, 4);
  if (ifd > len || len - ifd < 2) return false;
  size_t tags = get(ifd, 2);
  if ((len - ifd - 2) / 12 < tags) return false;
  for (size_t i = 0; i < tags; i++) {
    size_t tag = ifd + 2 + 12 * i;
    if (get(tag, 2) != 0xB002) continue;
    size_t count = get(tag + 4, 4), list = get(tag + 8, 4);
    if (list > len || count > len - list || count % 16) return false;
    for (size_t e = list; e < list + count; e += 16) {
      size_t offset = get(e + 8, 4);
      if (!offset) {
        if (get(e + 4, 4) == old_end) put(e + 4, new_end);
        continue;
      }
      if (old_base + offset < old_end) return false;
      put(e + 8, old_base + offset - old_end + new_end - base);
    }
    return true;
  }
  return false;
}

/* Returns 0 on success, including when the file could not be made smaller. */
int OptimizeJPEG(const char* Infile, const ECTOptions& Options) {
  std::vector<unsigned char> in, result;
  if (ReadFile(Infile, &in)) return 1;

  Transcoder* t = (Transcoder*)calloc(1, sizeof(Transcoder));
  if (!t) exit(1);
  t->err.file = Infile;
  t->in = in.data();
  t->in_size = in.size();
  bool ok = Run(t, Options);
  bool rotated = t->transformed;
  size_t image_size = t->image_size;
  if (ok) result.assign(t->best, t->best + t->best_size);
  /* Run() cannot be entered again, so an error in here must not return to it. */
  if (!setjmp(t->err.escape)) {
    if (t->dst_live) {t->dst_live = false; jpeg_destroy_compress(&t->dst);}
    if (t->check_live) {t->check_live = false; jpeg_destroy_decompress(&t->check);}
    if (t->src_live) {t->src_live = false; jpeg_destroy_decompress(&t->src);}
  }
  /* After an error in the encoder t->out may point to a buffer that it has
   * already freed, so it has to be left. */
  free(t->best);
  free(t);
  if (!ok) return 1;

  /* Phones store more than one image in a file: a gain map for HDR displays,
   * a second view, or a video after the end of the picture. */
  if (!Options.strip && image_size < in.size() &&
      (Options.Strict || !std::all_of(in.begin() + image_size, in.end(), [](unsigned char c) {return c == 0;}))) {
    size_t new_size = result.size();
    if (!UpdateMPF(in.data(), image_size, result.data(), new_size)) {
      fprintf(stderr, "%s: unsupported multi-picture index, left alone\n", Infile);
      return 0;
    }
    result.insert(result.end(), in.begin() + image_size, in.end());
  }
  /* A rotated image is what was asked for, even if it is bigger. */
  if (result.size() >= in.size() && !rotated) return 0;
  return ReplaceFile(Infile, result.data(), result.size());
}
