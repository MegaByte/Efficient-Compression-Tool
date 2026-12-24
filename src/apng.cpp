//
//  apng.cpp
//  Efficient Compression Tool
//
//  Full APNG optimization.
//
//  Decodes the animation into the canvases that a viewer displays and builds a new
//  file from them:
//
//    * the area of a frame is the bounding box of the pixels that change;
//    * with APNG_BLEND_OP_OVER, unchanged pixels in that box can be transparent;
//    * the dispose op is chosen to suit the frames that follow (see kDisposeBeam);
//    * a frame that displays the same canvas as the one before it is dropped, and
//      its delay is added to that of the other;
//    * one color mode is chosen for all frames, because they share IHDR and PLTE;
//    * the data of each frame is encoded like that of a still PNG.
//
//  The result is decoded again and only used if it displays the same as the original.
//  BuildConservative() handles the animations for which this does not work. It keeps
//  the frames as they are and only encodes their data again.
//

#include "apng.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>

#include "imagescore.h"
#include "main.h"
#include "parallel.h"
#include "support.h"
#include "lodepng/lodepng_util.h"
#include "libdeflate/libdeflate.h"
#include "threadLocal.h"

namespace {

const unsigned char kPNGSignature[8] = {137, 80, 78, 71, 13, 10, 26, 10};

enum { DISPOSE_NONE = 0, DISPOSE_BACKGROUND = 1, DISPOSE_PREVIOUS = 2 };
enum { BLEND_SOURCE = 0, BLEND_OVER = 1 };

/* The size of an fcTL chunk (38 bytes) and of an fdAT chunk without its data (16). */
const size_t kFrameOverhead = 54;

/* Runs of unchanged pixels up to this length are not made transparent, see
   DeriveFrame(). 6 to 8 work equally well; 0 and 16 are worse. */
const unsigned kKeepRun = 8;

/* Limit for the size of a canvas, in bytes at 4 bytes per pixel. */
const size_t kMaxCanvasPixels = (size_t)128 << 20;

/* Limit for the pixels of all new frames. They are held at once, because the color
   mode is chosen for all of them before any is encoded. BuildConservative() handles
   larger animations, as it only holds the frames that it is encoding. */
const size_t kMaxFramePixels = (size_t)128 << 20;

/* Limit for the image of all frames that ChooseColorMode() encodes. Without it, the
   color mode is chosen from statistics. */
const size_t kMaxAtlasPixels = (size_t)48 << 20;

inline unsigned Read32(const unsigned char* p) {
  return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) | ((unsigned)p[2] << 8) | (unsigned)p[3];
}

inline void Push32(std::vector<unsigned char>& v, unsigned x) {
  v.push_back((x >> 24) & 255);
  v.push_back((x >> 16) & 255);
  v.push_back((x >> 8) & 255);
  v.push_back(x & 255);
}

// Append a complete chunk: length, type, data, CRC.
void PushChunk(std::vector<unsigned char>& png, const char* type, const unsigned char* data, size_t len) {
  size_t start = png.size();
  Push32(png, (unsigned)len);
  png.insert(png.end(), type, type + 4);
  if (len) png.insert(png.end(), data, data + len);
  Push32(png, libdeflate_crc32(0, &png[start + 4], len + 4));
}

void PushChunk(std::vector<unsigned char>& png, const char* type, const std::vector<unsigned char>& data) {
  PushChunk(png, type, data.empty() ? (const unsigned char*)"" : &data[0], data.size());
}

unsigned long long Gcd(unsigned long long a, unsigned long long b) {
  while (b) { unsigned long long t = a % b; a = b; b = t; }
  return a ? a : 1;
}

// ---------------------------------------------------------------------------
// Parsing
// ---------------------------------------------------------------------------

struct Frame {
  unsigned w, h, x, y;
  unsigned delay_num, delay_den;
  unsigned char dispose_op, blend_op;
  std::vector<unsigned char> zdata;  // the frame's own zlib stream
};

struct Animation {
  unsigned w, h;
  unsigned char bitdepth, colortype, interlace;
  std::vector<unsigned char> plte, trns;
  bool has_plte, has_trns;
  unsigned num_plays;
  /* True if the first fcTL precedes IDAT, so that the default image is also the
     first frame. If not, only decoders without APNG support show the default image,
     and it has to be kept as well. */
  bool default_in_anim;
  std::vector<unsigned char> still;  // IDAT stream, when it is not frame 0
  std::vector<Frame> frames;
  /* Ancillary chunks by position, as in lodepng::getChunks: 0 = IHDR..PLTE,
     1 = PLTE..IDAT, 2 = IDAT..IEND. modedep holds those that depend on the color
     mode (sBIT, bKGD, hIST), which are only kept if it does not change. */
  std::vector<std::vector<unsigned char> > anc[3];
  std::vector<std::vector<unsigned char> > modedep[3];
};

/* Parses an APNG. Returns false for anything but a well-formed animation, which the
   caller then handles like a still PNG. */
bool ParseAPNG(const std::vector<unsigned char>& png, Animation* a) {
  if (png.size() < 8 || memcmp(&png[0], kPNGSignature, 8)) return false;
  a->has_plte = a->has_trns = false;
  a->default_in_anim = false;
  a->num_plays = 0;
  a->w = a->h = 0;
  bool have_ihdr = false, have_actl = false, seen_idat = false;
  unsigned num_frames_declared = 0;
  unsigned next_seq = 0;
  int location = 0;
  std::vector<unsigned char> idat;
  size_t i = 8;
  while (i + 12 <= png.size()) {
    unsigned len = Read32(&png[i]);
    if (len > 0x7fffffffu || i + 12 + (size_t)len > png.size()) return false;
    const char* type = (const char*)&png[i + 4];
    const unsigned char* data = &png[i + 8];
    /* The rest of the code relies on this function, so it rejects damaged chunks. */
    if (Read32(&png[i + 8 + len]) != libdeflate_crc32(0, &png[i + 4], len + 4)) return false;

    if (!memcmp(type, "IHDR", 4)) {
      if (have_ihdr || len != 13) return false;
      have_ihdr = true;
      a->w = Read32(data);
      a->h = Read32(data + 4);
      a->bitdepth = data[8];
      a->colortype = data[9];
      if (data[10] || data[11]) return false;  // unknown compression/filter method
      a->interlace = data[12];
      if (!a->w || !a->h) return false;
      location = 0;
    } else if (!memcmp(type, "PLTE", 4)) {
      if (!have_ihdr) return false;
      a->plte.assign(data, data + len);
      a->has_plte = true;
      location = 1;
    } else if (!memcmp(type, "tRNS", 4)) {
      a->trns.assign(data, data + len);
      a->has_trns = true;
    } else if (!memcmp(type, "acTL", 4)) {
      if (seen_idat || len != 8) return false;  // acTL must precede IDAT
      have_actl = true;
      num_frames_declared = Read32(data);
      a->num_plays = Read32(data + 4);
    } else if (!memcmp(type, "fcTL", 4)) {
      if (!have_ihdr || len != 26) return false;
      if (Read32(data) != next_seq++) return false;
      Frame f;
      f.w = Read32(data + 4);
      f.h = Read32(data + 8);
      f.x = Read32(data + 12);
      f.y = Read32(data + 16);
      f.delay_num = ((unsigned)data[20] << 8) | data[21];
      f.delay_den = ((unsigned)data[22] << 8) | data[23];
      if (!f.delay_den) f.delay_den = 100;  // 0 means 1/100 s
      f.dispose_op = data[24];
      f.blend_op = data[25];
      if (f.dispose_op > 2 || f.blend_op > 1) return false;
      if (!f.w || !f.h || f.w > a->w || f.h > a->h) return false;
      if (f.x > a->w - f.w || f.y > a->h - f.h) return false;
      if (!seen_idat) {
        // The fcTL for the default image must describe the whole canvas.
        if (!a->frames.empty()) return false;
        if (f.w != a->w || f.h != a->h || f.x || f.y) return false;
        a->default_in_anim = true;
      }
      a->frames.push_back(f);
    } else if (!memcmp(type, "fdAT", 4)) {
      if (len < 4 || a->frames.empty() || !seen_idat) return false;
      if (Read32(data) != next_seq++) return false;
      Frame& f = a->frames.back();
      f.zdata.insert(f.zdata.end(), data + 4, data + len);
    } else if (!memcmp(type, "IDAT", 4)) {
      if (!have_ihdr) return false;
      seen_idat = true;
      idat.insert(idat.end(), data, data + len);
      location = 2;
    } else if (!memcmp(type, "IEND", 4)) {
      break;
    } else if (!memcmp(type, "sBIT", 4) || !memcmp(type, "bKGD", 4) || !memcmp(type, "hIST", 4)) {
      a->modedep[location].push_back(std::vector<unsigned char>(&png[i], &png[i] + len + 12));
    } else if (memcmp(type, "iDOT", 4)) {  // Apple's index into IDAT is wrong after a new encode
      a->anc[location].push_back(std::vector<unsigned char>(&png[i], &png[i] + len + 12));
    }
    i += 12 + (size_t)len;
  }

  if (!have_ihdr || !have_actl || !seen_idat || a->frames.empty()) return false;
  if (num_frames_declared != a->frames.size()) return false;
  if (a->colortype == 3 && !a->has_plte) return false;
  if (a->default_in_anim) {
    if (!a->frames[0].zdata.empty()) return false;  // frame 0 is IDAT, it cannot also have fdAT
    a->frames[0].zdata.swap(idat);
  } else {
    a->still.swap(idat);
  }
  for (size_t k = 0; k < a->frames.size(); k++) {
    if (a->frames[k].zdata.empty()) return false;
  }
  if ((size_t)a->w * a->h > kMaxCanvasPixels / 4) return false;
  return true;
}

// ---------------------------------------------------------------------------
// Frame decoding
// ---------------------------------------------------------------------------

/* Makes a standalone PNG of the frame's size from its data. A frame is encoded like a
   PNG with the IHDR fields and the palette of the file, so lodepng can decode it,
   including Adam7 and all color types. */
void WrapFrame(const Animation& a, unsigned w, unsigned h, const std::vector<unsigned char>& zdata,
               std::vector<unsigned char>* out) {
  out->clear();
  out->reserve(zdata.size() + 128);
  out->insert(out->end(), kPNGSignature, kPNGSignature + 8);
  std::vector<unsigned char> ihdr;
  Push32(ihdr, w);
  Push32(ihdr, h);
  ihdr.push_back(a.bitdepth);
  ihdr.push_back(a.colortype);
  ihdr.push_back(0);
  ihdr.push_back(0);
  ihdr.push_back(a.interlace);
  PushChunk(*out, "IHDR", ihdr);
  if (a.has_plte) PushChunk(*out, "PLTE", a.plte);
  if (a.has_trns) PushChunk(*out, "tRNS", a.trns);
  PushChunk(*out, "IDAT", zdata);
  PushChunk(*out, "IEND", 0, 0);
}

/* Canvases are RGBA with 8 bits per sample, or with 16 for a 16-bit animation. As in
   PNG, 16-bit samples are big-endian. */
unsigned PixelBytes(const Animation& a) { return a.bitdepth == 16 ? 8 : 4; }

inline bool PxOpaque(const unsigned char* p, unsigned pb) {
  return pb == 4 ? p[3] == 255 : (p[6] == 255 && p[7] == 255);
}

inline bool PxClear(const unsigned char* p, unsigned pb) {
  return pb == 4 ? !p[3] : !(p[6] | p[7]);
}

/* bd is the number of bits per sample to decode to. It can differ from that of the
   animation: a 16-bit animation whose samples fit in 8 bits is encoded with 8, and
   both have to be decoded with 16 to compare them. */
unsigned DecodeFrameRGBA(const Animation& a, unsigned w, unsigned h, const std::vector<unsigned char>& zdata,
                         std::vector<unsigned char>* rgba, unsigned bd) {
  const unsigned pb = bd == 16 ? 8 : 4;
  std::vector<unsigned char> png;
  WrapFrame(a, w, h, zdata, &png);
  unsigned char* buf = 0;
  size_t bufsize = 0;
  unsigned gw = 0, gh = 0;
  unsigned error = lodepng::decode(&buf, bufsize, gw, gh, &png[0], png.size(), LCT_RGBA, bd);
  if (!error && (gw != w || gh != h || bufsize != (size_t)w * h * pb)) error = 1;
  if (!error) rgba->assign(buf, buf + bufsize);
  free(buf);
  return error;
}

/* Decodes a frame without converting its samples, and also returns their color mode. */
unsigned DecodeFrameNative(const Animation& a, unsigned w, unsigned h, const std::vector<unsigned char>& zdata,
                           std::vector<unsigned char>* raw, LodePNGColorMode* mode) {
  std::vector<unsigned char> png;
  WrapFrame(a, w, h, zdata, &png);
  lodepng::State state;
  state.decoder.color_convert = 0;  // keep the PNG's own samples
  unsigned char* buf = 0;
  size_t bufsize = 0;
  unsigned gw = 0, gh = 0;
  unsigned error = lodepng::decode(&buf, bufsize, gw, gh, state, &png[0], png.size());
  if (!error && (gw != w || gh != h)) error = 1;
  if (!error) {
    raw->assign(buf, buf + bufsize);
    error = lodepng_color_mode_copy(mode, &state.info_png.color);
  }
  free(buf);
  return error;
}

// ---------------------------------------------------------------------------
// Compositing
// ---------------------------------------------------------------------------

void BlitSource(unsigned char* canvas, unsigned cw, const unsigned char* sub,
                unsigned x, unsigned y, unsigned w, unsigned h, unsigned pb) {
  for (unsigned r = 0; r < h; r++) {
    memcpy(canvas + (((size_t)(y + r) * cw + x) * pb), sub + ((size_t)r * w * pb), (size_t)w * pb);
  }
}

/* APNG_BLEND_OP_OVER, for the cases in which all decoders agree:

     source alpha 0       the destination stays as it is, including hidden RGB
                          (which matters for --strict)
     source alpha 255     the source replaces the destination
     destination alpha 0  the source replaces the destination

   Anything else is partial alpha on top of a visible pixel, which decoders round
   differently, so the canvas is not known exactly. Returns false in that case, and the
   caller has to keep the frames as they are. */
bool BlitOver(unsigned char* canvas, unsigned cw, const unsigned char* sub,
              unsigned x, unsigned y, unsigned w, unsigned h, unsigned pb) {
  for (unsigned r = 0; r < h; r++) {
    unsigned char* d = canvas + (((size_t)(y + r) * cw + x) * pb);
    const unsigned char* s = sub + ((size_t)r * w * pb);
    for (unsigned c = 0; c < w; c++, d += pb, s += pb) {
      if (PxClear(s, pb)) continue;
      if (PxOpaque(s, pb) || PxClear(d, pb)) memcpy(d, s, pb);
      else return false;
    }
  }
  return true;
}

void ClearRect(unsigned char* canvas, unsigned cw, unsigned x, unsigned y, unsigned w, unsigned h,
               unsigned pb) {
  for (unsigned r = 0; r < h; r++) {
    memset(canvas + (((size_t)(y + r) * cw + x) * pb), 0, (size_t)w * pb);
  }
}

/* Zeroes the RGB of fully transparent pixels. It is never visible: OVER replaces such
   pixels with the source, and disposing to background writes zeros. Without this,
   canvases that look the same could compare as different. Not used with --strict. */
void ZeroHiddenRGB(unsigned char* canvas, size_t pixels, unsigned pb) {
  const unsigned color = pb - pb / 4;  // everything but the alpha sample
  for (size_t p = 0; p < pixels; p++) {
    unsigned char* q = canvas + p * pb;
    if (PxClear(q, pb)) memset(q, 0, color);
  }
}

/* Returns the canvases that an animation displays, one at a time, and how long each is
   shown. Consecutive frames that display the same canvas are one step. Only a few
   canvases are in memory at once, however long the animation is.

   With limit16, frames are not merged if the sum of their delays does not fit in the
   16-bit fields of an fcTL chunk. That is needed for writing the steps to a file, but
   not for comparing two animations. */
class StepWalker {
 public:
  StepWalker(const Animation& a, const std::vector<unsigned char>& start, bool zero_hidden,
             bool limit16, unsigned pb)
      : a_(a), zero_hidden_(zero_hidden), limit16_(limit16), pb_(pb),
        i_(0), pending_(false), failed_(false) {
    size_t pixels = (size_t)a.w * a.h;
    if (start.empty()) canvas_.assign(pixels * pb_, 0);
    else canvas_ = start;
  }

  /* Gets the next step. Returns false at the end of the animation, or if a frame
     cannot be decoded or composited (see failed()). */
  bool Next(std::vector<unsigned char>** canvas, unsigned long long* num, unsigned long long* den) {
    size_t pixels = (size_t)a_.w * a_.h;
    for (; i_ < a_.frames.size(); i_++) {
      const Frame& f = a_.frames[i_];
      if (DecodeFrameRGBA(a_, f.w, f.h, f.zdata, &sub_, pb_ == 8 ? 16 : 8)) { failed_ = true; return false; }
      unsigned char dispose = f.dispose_op;
      // The specification treats PREVIOUS in the first frame as BACKGROUND.
      if (!i_ && dispose == DISPOSE_PREVIOUS) dispose = DISPOSE_BACKGROUND;
      if (dispose == DISPOSE_PREVIOUS) saved_ = canvas_;
      if (f.blend_op == BLEND_OVER) {
        if (!BlitOver(&canvas_[0], a_.w, &sub_[0], f.x, f.y, f.w, f.h, pb_)) { failed_ = true; return false; }
      } else {
        BlitSource(&canvas_[0], a_.w, &sub_[0], f.x, f.y, f.w, f.h, pb_);
      }
      if (zero_hidden_) ZeroHiddenRGB(&canvas_[0], pixels, pb_);

      /* A frame that shows the same canvas is added to the pending step. */
      bool same = pending_ && canvas_ == pending_canvas_;
      unsigned long long mn = 0, md = 0;
      if (same) {
        mn = num_ * f.delay_den + (unsigned long long)f.delay_num * den_;
        md = den_ * f.delay_den;
        unsigned long long g = Gcd(mn, md);
        mn /= g;
        md /= g;
        if (limit16_ && (mn > 65535 || md > 65535)) same = false;
      }
      bool emit = pending_ && !same;
      if (emit) emit_canvas_.swap(pending_canvas_);
      unsigned long long en = num_, ed = den_;
      if (same) {
        num_ = mn;
        den_ = md;
      } else {
        pending_canvas_ = canvas_;
        unsigned long long g = Gcd(f.delay_num, f.delay_den);
        num_ = f.delay_num / g;
        den_ = f.delay_den / g;
        pending_ = true;
      }

      if (dispose == DISPOSE_BACKGROUND) ClearRect(&canvas_[0], a_.w, f.x, f.y, f.w, f.h, pb_);
      else if (dispose == DISPOSE_PREVIOUS) canvas_.swap(saved_);

      if (emit) {
        i_++;
        *canvas = &emit_canvas_;
        *num = en;
        *den = ed;
        return true;
      }
    }
    if (pending_) {
      pending_ = false;
      emit_canvas_.swap(pending_canvas_);
      *canvas = &emit_canvas_;
      *num = num_;
      *den = den_;
      return true;
    }
    return false;
  }

  bool failed() const { return failed_; }
  const std::vector<unsigned char>& canvas() const { return canvas_; }

 private:
  const Animation& a_;
  bool zero_hidden_, limit16_;
  unsigned pb_;
  size_t i_;
  bool pending_, failed_;
  unsigned long long num_, den_;
  std::vector<unsigned char> canvas_, saved_, sub_, pending_canvas_, emit_canvas_;
};

/* True if two animations display the same canvases for the same time. start_a and
   start_b are the canvases that their first frames are drawn onto. If they match and
   end_b is given, it receives the canvas of b after its last frame was disposed of,
   which is where a second play can start. */
bool SameAnimation(const Animation& a, const std::vector<unsigned char>& start_a,
                   const Animation& b, const std::vector<unsigned char>& start_b, bool zero_hidden,
                   unsigned pb, std::vector<unsigned char>* end_b = 0) {
  StepWalker wa(a, start_a, zero_hidden, false, pb), wb(b, start_b, zero_hidden, false, pb);
  for (;;) {
    std::vector<unsigned char>*ca, *cb;
    unsigned long long na, da, nb, db;
    bool ga = wa.Next(&ca, &na, &da);
    bool gb = wb.Next(&cb, &nb, &db);
    if (wa.failed() || wb.failed()) return false;
    if (!ga || !gb) {
      if (ga != gb) return false;
      if (end_b) *end_b = wb.canvas();
      return true;
    }
    if (*ca != *cb) return false;
    if (na * db != nb * da) return false;
  }
}

// ---------------------------------------------------------------------------
// Region and blend derivation
// ---------------------------------------------------------------------------

struct Candidate {
  unsigned x, y, w, h;
  unsigned char blend_op;
  std::vector<unsigned char> rgba;
  size_t cost;
};

// The smallest box outside which `target` and `dst` agree.
bool DiffBox(const unsigned char* dst, const unsigned char* target, unsigned cw, unsigned ch,
             unsigned pb, unsigned* x0, unsigned* y0, unsigned* x1, unsigned* y1) {
  unsigned minx = cw, miny = ch, maxx = 0, maxy = 0;
  for (unsigned r = 0; r < ch; r++) {
    const unsigned char* d = dst + (size_t)r * cw * pb;
    const unsigned char* t = target + (size_t)r * cw * pb;
    if (!memcmp(d, t, (size_t)cw * pb)) continue;
    if (r < miny) miny = r;
    maxy = r;
    for (unsigned c = 0; c < minx; c++) {
      if (memcmp(d + c * pb, t + c * pb, pb)) { minx = c; break; }
    }
    for (unsigned c = cw; c > maxx; c--) {
      if (memcmp(d + (c - 1) * pb, t + (c - 1) * pb, pb)) { maxx = c - 1; break; }
    }
  }
  if (miny > maxy) return false;
  *x0 = minx; *y0 = miny; *x1 = maxx; *y1 = maxy;
  return true;
}

/* Finds the cheapest frame that turns the canvas dst into target. It covers the smallest
   box with all changes, and either uses SOURCE or OVER, where unchanged pixels can be
   transparent. OVER only works if every changed pixel is opaque, or drawn onto a fully
   transparent one and not fully transparent itself (see BlitOver()). It is not always
   better: transparent holes in a smooth area can compress worse than the pixels.
   allow_over is false for the first frame, as both ops are equivalent on an empty
   canvas.

   The candidates are compared with a fast estimate. Encoding them properly takes more
   than twice as long and gains almost nothing. */
void DeriveFrame(const unsigned char* dst, const unsigned char* target, unsigned cw, unsigned ch,
                 unsigned pb, bool force_full, bool allow_over, ImageScorer* scorer, Candidate* out) {
  unsigned x0, y0, x1, y1;
  /* Without changes the frame is still needed for its delay. It must not be empty, so
     use one pixel. */
  if (!DiffBox(dst, target, cw, ch, pb, &x0, &y0, &x1, &y1)) x0 = y0 = x1 = y1 = 0;
  if (force_full) { x0 = y0 = 0; x1 = cw - 1; y1 = ch - 1; }
  unsigned w = x1 - x0 + 1, h = y1 - y0 + 1;
  out->x = x0; out->y = y0; out->w = w; out->h = h;

  std::vector<unsigned char> over;
  bool over_ok = allow_over;
  if (over_ok) {
    over.resize((size_t)w * h * pb);
    for (unsigned r = 0; r < h && over_ok; r++) {
      const unsigned char* d = dst + (((size_t)(y0 + r) * cw + x0) * pb);
      const unsigned char* t = target + (((size_t)(y0 + r) * cw + x0) * pb);
      unsigned char* s = &over[(size_t)r * w * pb];
      /* The reverse of BlitOver(). OVER cannot make a pixel transparent or change
         hidden RGB. */
      for (unsigned c = 0; c < w; c++, d += pb, t += pb, s += pb) {
        if (!memcmp(d, t, pb)) {
          memset(s, 0, pb);
        } else if (PxOpaque(t, pb) || (!PxClear(t, pb) && PxClear(d, pb))) {
          memcpy(s, t, pb);
        } else {
          over_ok = false;
          break;
        }
      }
    }
  }

  std::vector<unsigned char> plain((size_t)w * h * pb);
  for (unsigned r = 0; r < h; r++) {
    memcpy(&plain[(size_t)r * w * pb], target + (((size_t)(y0 + r) * cw + x0) * pb), (size_t)w * pb);
  }

  /* A third candidate only makes long runs of unchanged pixels transparent. These
     compress to almost nothing, but short ones interrupt the data around them, which
     makes the filters predict worse. A run can only be written out if drawing it onto
     itself with OVER changes nothing, which is not the case for partial alpha. */
  std::vector<unsigned char> mixed;
  bool mixed_ok = false;
  if (over_ok) {
    mixed = over;
    for (unsigned r = 0; r < h; r++) {
      const unsigned char* d = dst + (((size_t)(y0 + r) * cw + x0) * pb);
      const unsigned char* t = target + (((size_t)(y0 + r) * cw + x0) * pb);
      unsigned char* s = &mixed[(size_t)r * w * pb];
      unsigned c = 0;
      while (c < w) {
        if (memcmp(d + c * pb, t + c * pb, pb)) { c++; continue; }
        unsigned run = c, fillable = 1;
        while (run < w && !memcmp(d + run * pb, t + run * pb, pb)) {
          const unsigned char* q = t + (size_t)run * pb;
          if (!PxClear(q, pb) && !PxOpaque(q, pb)) fillable = 0;
          run++;
        }
        if (fillable && run - c <= kKeepRun) {
          memcpy(s + (size_t)c * pb, t + (size_t)c * pb, (size_t)(run - c) * pb);
          mixed_ok = true;
        }
        c = run;
      }
    }
  }

  size_t plain_cost = scorer->Score(&plain[0], (size_t)w * pb, h, pb);
  size_t best_cost = plain_cost;
  int best = 0;
  if (over_ok) {
    size_t over_cost = scorer->Score(&over[0], (size_t)w * pb, h, pb);
    if (over_cost <= best_cost) { best_cost = over_cost; best = 1; }
    if (mixed_ok) {
      size_t mixed_cost = scorer->Score(&mixed[0], (size_t)w * pb, h, pb);
      if (mixed_cost < best_cost) { best_cost = mixed_cost; best = 2; }
    }
  }
  if (best) {
    out->blend_op = BLEND_OVER;
    out->rgba.swap(best == 1 ? over : mixed);
    out->cost = best_cost + kFrameOverhead;
    return;
  }
  out->blend_op = BLEND_SOURCE;
  out->rgba.swap(plain);
  out->cost = plain_cost + kFrameOverhead;
}

// ---------------------------------------------------------------------------
// Output frames
// ---------------------------------------------------------------------------

struct OutFrame {
  unsigned x, y, w, h;
  unsigned delay_num, delay_den;
  unsigned char dispose_op, blend_op;
  std::vector<unsigned char> pixels;  // RGBA, see PixelBytes()
  std::vector<unsigned char> zdata;   // the encoded stream
};

/* The dispose op of a frame determines the canvas that the next frame is drawn onto, so
   its effect only shows in the cost of later frames. DeriveFrames() therefore searches
   for the best sequence of ops: it tries all ops after each frame and keeps the
   kDisposeBeam cheapest canvases once the next frame has been derived for each. A width
   of 1 would just choose the best op for the next frame. More than 6 gains almost
   nothing.

   Each of them can lead to three canvases for the next frame, which are all in memory
   at once, so kMaxBeamBytes reduces the width for large canvases. */
const unsigned kDisposeBeam = 6;
const size_t kMaxBeamBytes = (size_t)192 << 20;

unsigned DisposeBeam(size_t canvas_bytes) {
  size_t fits = kMaxBeamBytes / (canvas_bytes * 3 + 1);
  if (fits < 1) fits = 1;
  return fits < kDisposeBeam ? (unsigned)fits : kDisposeBeam;
}

/* The canvas after dispose op d, given the canvas before the frame was drawn, the
   canvas with the frame, and the box of the frame. */
void PostDispose(unsigned char d, const std::vector<unsigned char>& before,
                 const std::vector<unsigned char>& shown, unsigned cw,
                 unsigned x, unsigned y, unsigned w, unsigned h, unsigned pb,
                 std::vector<unsigned char>* post) {
  if (d == DISPOSE_PREVIOUS) {
    *post = before;
    return;
  }
  *post = shown;
  if (d == DISPOSE_BACKGROUND) ClearRect(&(*post)[0], cw, x, y, w, h, pb);
}

/* Derives the area, blend op and dispose op of every frame from the canvases that the
   animation displays. Goes through the animation twice, so that these do not have to be
   kept: first to search for the dispose ops, then to build the frames with them.
   *after_last receives the canvas after the last frame was disposed of. Returns false if
   a frame cannot be decoded or composited, or if the new frames are too large. */
bool DeriveFrames(const Animation& a, bool zero_hidden, std::vector<OutFrame>* out,
                  std::vector<unsigned char>* after_last) {
  const unsigned cw = a.w, ch = a.h;
  const size_t pixels = (size_t)cw * ch;
  const unsigned pb = PixelBytes(a);
  ImageScorer scorer(6);
  const unsigned beam = DisposeBeam(pixels * pb);

  /* A canvas that the next frame can be drawn onto, the cost of all frames before that,
     and how it came about. */
  struct State {
    std::vector<unsigned char> dst;
    size_t cost;
    int parent;          // index into hist[k - 1]
    unsigned char op;    // dispose op that produced dst
    Candidate cand;
  };
  struct Hist { int parent; unsigned char op; };
  std::vector<std::vector<Hist> > hist;

  std::vector<State> level(1);
  level[0].dst.assign(pixels * pb, 0);
  level[0].cost = 0;
  level[0].parent = -1;
  level[0].op = DISPOSE_NONE;

  {
    StepWalker w(a, std::vector<unsigned char>(), zero_hidden, true, pb);
    std::vector<unsigned char>* target;
    unsigned long long dn, dd;
    for (size_t k = 0; w.Next(&target, &dn, &dd); k++) {
      for (size_t i = 0; i < level.size(); i++) {
        DeriveFrame(&level[i].dst[0], &(*target)[0], cw, ch, pb, !k && a.default_in_anim, k != 0,
                    &scorer, &level[i].cand);
        level[i].cost += level[i].cand.cost;
      }
      /* Keep the cheapest. Those that only differ in the op before this frame had the
         same cost until now. */
      for (size_t i = 1; i < level.size(); i++) {
        for (size_t j = i; j && level[j].cost < level[j - 1].cost; j--) std::swap(level[j], level[j - 1]);
      }
      if (level.size() > beam) level.resize(beam);
      hist.push_back(std::vector<Hist>(level.size()));
      for (size_t i = 0; i < level.size(); i++) {
        hist.back()[i].parent = level[i].parent;
        hist.back()[i].op = level[i].op;
      }

      /* Try all ops after this frame. This is also done after the last frame, because
         only the next call of w.Next() shows that there are no more. */
      std::vector<State> next;
      for (size_t i = 0; i < level.size(); i++) {
        State& s = level[i];
        for (unsigned char d = 0; d < 3; d++) {
          if (!k && d == DISPOSE_PREVIOUS) continue;  // same as BACKGROUND, see StepWalker
          std::vector<unsigned char> post;
          PostDispose(d, s.dst, *target, cw, s.cand.x, s.cand.y, s.cand.w, s.cand.h, pb, &post);
          size_t j = 0;
          for (; j < next.size(); j++) {
            if (next[j].dst == post) break;
          }
          if (j < next.size()) {
            if (s.cost < next[j].cost) {
              next[j].cost = s.cost;
              next[j].parent = (int)i;
              next[j].op = d;
            }
            continue;
          }
          next.push_back(State());
          next.back().dst.swap(post);
          next.back().cost = s.cost;
          next.back().parent = (int)i;
          next.back().op = d;
        }
      }
      level.swap(next);
    }
    if (w.failed()) return false;
    *after_last = w.canvas();
  }
  if (hist.empty()) return false;

  /* Follow the cheapest path back. For each path, hist[k] has the op
     of frame k - 1. */
  const size_t n = hist.size();
  std::vector<unsigned char> ops(n, DISPOSE_NONE);
  int cur_hist = 0;
  for (size_t k = n; k-- > 1;) {
    ops[k - 1] = hist[k][cur_hist].op;
    cur_hist = hist[k][cur_hist].parent;
  }
  std::vector<std::vector<Hist> >().swap(hist);
  std::vector<State>().swap(level);

  /* Build the frames. DeriveFrame() only depends on the canvas that a frame is drawn
     onto, so it returns the same results as in the search. */
  std::vector<unsigned char> dst(pixels * pb, 0), before;
  Candidate cur;
  out->clear();
  out->reserve(n);
  size_t derived_pixels = 0;
  StepWalker w2(a, std::vector<unsigned char>(), zero_hidden, true, pb);
  std::vector<unsigned char>* target;
  unsigned long long dn, dd;
  for (size_t k = 0; w2.Next(&target, &dn, &dd); k++) {
    DeriveFrame(&dst[0], &(*target)[0], cw, ch, pb, !k && a.default_in_anim, k != 0, &scorer, &cur);
    before.swap(dst);

    OutFrame f;
    f.x = cur.x; f.y = cur.y; f.w = cur.w; f.h = cur.h;
    f.blend_op = cur.blend_op;
    f.delay_num = (unsigned)dn;
    f.delay_den = (unsigned)dd;
    f.dispose_op = k < n ? ops[k] : DISPOSE_NONE;
    f.pixels.swap(cur.rgba);

    derived_pixels += (size_t)f.w * f.h;
    if (derived_pixels > kMaxFramePixels) return false;

    if (k + 1 < n) {
      PostDispose(f.dispose_op, before, *target, cw, f.x, f.y, f.w, f.h, pb, &dst);
    } else {
      dst = *target;
      /* The specification does not say whether a viewer clears the canvas between
         loops. If it does not, the next loop starts with the canvas that the last frame
         leaves, so use an op that leaves the same one as in the original. */
      for (unsigned char d = 0; d < 3; d++) {
        if (!k && d == DISPOSE_PREVIOUS) continue;
        std::vector<unsigned char> p = (d == DISPOSE_PREVIOUS) ? before : dst;
        if (d == DISPOSE_BACKGROUND) ClearRect(&p[0], cw, f.x, f.y, f.w, f.h, pb);
        if (zero_hidden) ZeroHiddenRGB(&p[0], pixels, pb);
        if (p == *after_last) { f.dispose_op = d; break; }
      }
    }
    out->push_back(OutFrame());
    OutFrame& dstf = out->back();
    dstf.x = f.x; dstf.y = f.y; dstf.w = f.w; dstf.h = f.h;
    dstf.delay_num = f.delay_num; dstf.delay_den = f.delay_den;
    dstf.dispose_op = f.dispose_op; dstf.blend_op = f.blend_op;
    dstf.pixels.swap(f.pixels);
  }
  return !w2.failed() && out->size() == n;
}

// ---------------------------------------------------------------------------
// The color mode that all frames share
// ---------------------------------------------------------------------------

/* Stacks all frames into one image, so that a color mode can be chosen for all of them.
   Shorter rows are filled with their last pixel, which adds neither a color nor an edge.
   Returns false if the image would be too large. */
bool BuildAtlas(const std::vector<OutFrame>& frames, const std::vector<unsigned char>& still,
                unsigned still_w, unsigned still_h, unsigned pb,
                std::vector<unsigned char>* atlas, unsigned* aw, unsigned* ah) {
  unsigned width = still.empty() ? 0 : still_w;
  size_t height = still.empty() ? 0 : still_h;
  for (size_t i = 0; i < frames.size(); i++) {
    if (frames[i].w > width) width = frames[i].w;
    height += frames[i].h;
  }
  if (!width || !height || height > 0x7fffffffu) return false;
  if ((size_t)width * height > kMaxAtlasPixels) return false;
  atlas->assign((size_t)width * height * pb, 0);
  size_t row = 0;
  for (size_t i = 0; i <= frames.size(); i++) {
    const unsigned char* src;
    unsigned fw, fh;
    if (i < frames.size()) {
      src = &frames[i].pixels[0];
      fw = frames[i].w;
      fh = frames[i].h;
    } else {
      if (still.empty()) break;
      src = &still[0];
      fw = still_w;
      fh = still_h;
    }
    for (unsigned r = 0; r < fh; r++, row++) {
      unsigned char* d = &(*atlas)[row * width * pb];
      memcpy(d, src + (size_t)r * fw * pb, (size_t)fw * pb);
      for (unsigned c = fw; c < width; c++) memcpy(d + c * pb, d + (fw - 1) * pb, pb);
    }
  }
  *aw = width;
  *ah = (unsigned)row;
  return true;
}

/* Replaces mode->palette. lodepng has no public function for this. It expects a buffer
   from malloc with room for 256 colors, which it frees itself. */
bool SetPalette(LodePNGColorMode* mode, const unsigned char* rgba, size_t count) {
  unsigned char* p = (unsigned char*)malloc(1024);
  if (!p) return false;
  memcpy(p, rgba, count * 4);
  free(mode->palette);
  mode->palette = p;
  mode->palettesize = count;
  return true;
}

/* Chooses a color mode from statistics, for animations that are too large for an
   atlas. */
bool ModeFromStats(const LodePNGColorStats& stats, LodePNGColorFamily family, LodePNGColorMode* mode) {
  const bool gray = !stats.colored && family != LCF_NOT_GRAY;
  // A PLTE entry is 8-bit, so there is no palette for 16-bit samples.
  if (stats.bits != 16 && stats.numcolors <= 256 && !(gray && family == LCF_GRAY)) {
    if (!SetPalette(mode, stats.palette, stats.numcolors)) return false;
    mode->colortype = LCT_PALETTE;
    mode->bitdepth = stats.numcolors <= 2 ? 1 : stats.numcolors <= 4 ? 2 : stats.numcolors <= 16 ? 4 : 8;
    return true;
  }
  mode->colortype = gray ? (stats.alpha ? LCT_GREY_ALPHA : LCT_GREY) : (stats.alpha ? LCT_RGBA : LCT_RGB);
  mode->bitdepth = stats.bits == 16 ? 16 : 8;
  return true;
}

/* The deflate function for comparing color modes. lodepng needs one, because its own is
   not part of ECT. Higher levels than 6 make no difference for the choice. */
unsigned SelectionDeflate(unsigned char** out, size_t* outsize, const unsigned char* in, size_t insize,
                          const LodePNGCompressSettings* settings) {
  static thread_local struct libdeflate_compressor* c = 0;
  if (!c) {
    c = libdeflate_alloc_compressor(6);
    if (!c) return 83;
  }
  size_t bound = libdeflate_deflate_compress_bound(c, insize);
  unsigned char* buf = (unsigned char*)malloc(bound);
  if (!buf) return 83;
  size_t n = libdeflate_deflate_compress(c, in, insize, buf, bound);
  if (!n) {
    free(buf);
    return 83;
  }
  *out = buf;
  *outsize = n;
  return 0;
}

struct ColorMode : LodePNGColorMode {
  ColorMode() { lodepng_color_mode_init(this); }
  ColorMode(const ColorMode& other) {
    lodepng_color_mode_init(this);
    lodepng_color_mode_copy(this, &other);
  }
  ColorMode& operator=(const ColorMode& other) {
    lodepng_color_mode_copy(this, &other);
    return *this;
  }
  ~ColorMode() { lodepng_color_mode_cleanup(this); }
};

/* The size of an image encoded in a color mode, by a quick encoder. */
size_t SizeInMode(const std::vector<unsigned char>& pixels, unsigned w, unsigned h, unsigned bitdepth,
                  const LodePNGColorMode& mode) {
  lodepng::State s;
  s.info_raw.bitdepth = bitdepth;
  s.encoder.zlibsettings.custom_deflate = SelectionDeflate;
  s.encoder.auto_convert = 0;
  s.encoder.quiet = 1;
  s.encoder.filter_strategy = LFS_INCREMENTAL;
  lodepng_color_mode_copy(&s.info_png.color, &mode);
  LodePNGPaletteSettings p;
  p.order = LPOS_NONE;
  p.dedup = 0;
  std::vector<unsigned char> png;
  return lodepng::encode(png, &pixels[0], pixels.size(), w, h, s, p) ? SIZE_MAX : png.size();
}

/* Picks the color mode for the whole animation by encoding an atlas of all frames
   in the modes that come into question. */
bool ChooseColorMode(const std::vector<OutFrame>& frames, const std::vector<unsigned char>& still,
                     unsigned still_w, unsigned still_h, unsigned pb, const ECTOptions& opt,
                     LodePNGColorFamily family, unsigned threads, LodePNGColorMode* mode) {
  ColorMode raw;
  raw.bitdepth = pb == 8 ? 16 : 8;
  LodePNGColorStats stats;
  lodepng_color_stats_init(&stats);
  std::vector<unsigned char> atlas;
  unsigned w = 0, h = 0;
  if (!BuildAtlas(frames, still, still_w, still_h, pb, &atlas, &w, &h)) {
    for (size_t i = 0; i < frames.size(); i++) {
      lodepng_compute_color_stats(&stats, &frames[i].pixels[0], frames[i].w, frames[i].h, &raw);
    }
    if (!still.empty()) lodepng_compute_color_stats(&stats, &still[0], still_w, still_h, &raw);
    return ModeFromStats(stats, family, mode);
  }
  if (lodepng_compute_color_stats(&stats, &atlas[0], w, h, &raw)) return false;

  std::vector<ColorMode> modes;
  std::vector<size_t> sizes;
  auto measure = [&]() {
    const size_t known = sizes.size();
    sizes.resize(modes.size());
    RunJobs(modes.size() - known, threads, [&](size_t i) {
      sizes[known + i] = SizeInMode(atlas, w, h, raw.bitdepth, modes[known + i]);
    });
  };
  auto add = [&](const ColorMode& candidate) {
    for (const ColorMode& m : modes) {
      if (lodepng_color_mode_equal(&m, &candidate)) return;
    }
    modes.push_back(candidate);
  };

  /* How large an image has to be for a palette to pay off cannot be told from the
     number of colors. All thresholds that the still path uses are tried. */
  for (unsigned div : {6, 3, 2}) {
    ColorMode candidate;
    if (lodepng_auto_choose_color(&candidate, &stats, div, family)) return false;
    add(candidate);
  }
  if (modes.size() > 1 || modes[0].colortype == LCT_PALETTE) {
    measure();
    size_t best = std::min_element(sizes.begin(), sizes.end()) - sizes.begin();
    if (sizes[best] == SIZE_MAX) return false;

    /* The order of the palette and whether its indexes are packed matter as well.
       Packed ones are shorter, but filters and deflate work on whole bytes. */
    const ColorMode palette = modes[best];
    if (palette.colortype == LCT_PALETTE && palette.palettesize > 1) {
      std::vector<ColorMode> sorted;
      std::vector<LodePNGPaletteSettings> orders;
      const unsigned budget = opt.palette_sort ? opt.palette_sort : opt.Mode % 10000 >= 4 ? 3 : 1;
      for (unsigned t = 0; t < ECTPaletteTrialCount() && orders.size() < budget; t++) {
        int k[4];
        ECTPaletteTrial(t, k);
        if (k[2] && !lodepng_can_have_alpha(&palette)) continue;
        LodePNGPaletteSettings p;
        p.order = (LodePNGPaletteOrderStrategy)k[0];
        p.priority = (LodePNGPalettePriorityStrategy)k[1];
        p.trans = (LodePNGPaletteTransparencyStrategy)k[2];
        p.direction = (LodePNGPaletteDirectionStrategy)k[3];
        p.dedup = 0;
        orders.push_back(p);
        sorted.push_back(palette);
      }
      std::vector<unsigned> errors(orders.size());
      RunJobs(orders.size(), threads, [&](size_t i) {
        errors[i] = lodepng_sort_palette(&sorted[i], &atlas[0], &raw, w, h, &orders[i]);
      });
      modes.assign(1, palette);
      sizes = {sizes[best]};
      for (size_t i = 0; i < sorted.size(); i++) {
        if (!errors[i]) add(sorted[i]);
      }
      measure();
      best = std::min_element(sizes.begin(), sizes.end()) - sizes.begin();
    }
    if (palette.colortype == LCT_PALETTE && modes[best].bitdepth < 8) {
      ColorMode unpacked = modes[best];
      unpacked.bitdepth = 8;
      if (SizeInMode(atlas, w, h, raw.bitdepth, unpacked) < sizes[best]) {
        modes[best] = unpacked;
      }
    }
    return !lodepng_color_mode_copy(mode, &modes[best]);
  }
  return !lodepng_color_mode_copy(mode, &modes[0]);
}

// ---------------------------------------------------------------------------
// Encoding
// ---------------------------------------------------------------------------

/* The filter strategies to try for each frame, like those for a still PNG. --reuse keeps
   the frames as they are, so LFS_PREDEFINED never applies to new frames, which have no
   filters to reuse. */
void FilterLadder(const ECTOptions& opt, std::vector<int>* out) {
  out->clear();
  if (opt.Reuse) { out->push_back(LFS_PREDEFINED); return; }
  if (opt.Allfilters) {
    static const int all[] = {LFS_ZERO, LFS_BRUTE_FORCE, LFS_SUB, LFS_UP, LFS_AVG, LFS_PAETH,
                              LFS_ENTROPY, LFS_DISTINCT_BIGRAMS, LFS_INCREMENTAL, LFS_INCREMENTAL2,
                              LFS_INCREMENTAL3};
    out->assign(all, all + sizeof(all) / sizeof(all[0]));
    if (opt.Allfiltersbrute) {
      out->push_back(LFS_DISTINCT_BYTES);
      out->push_back(LFS_MINSUM);
    }
    if (opt.Allfiltersbrute || opt.Genetic) out->push_back(LFS_GENETIC);
    return;
  }
  if (opt.Genetic) { out->push_back(LFS_GENETIC); return; }
  if (opt.Allfilterscheap) { out->push_back(LFS_ALL_CHEAP); return; }
  unsigned mode = opt.Mode % 10000;
  if (mode >= 7) {
    /* Brute force only looks at a few rows at a time, which is a poor estimate for frames
       with many transparent pixels. The strategy of the lower levels is tried as well, so
       that a higher level does not give a larger file. From level 7 on this gains more
       than the higher zopfli effort of the next level, which takes as long. */
    out->push_back(LFS_BRUTE_FORCE);
    out->push_back(LFS_ALL_CHEAP);
  } else if (mode >= 3) {
    out->push_back(LFS_ALL_CHEAP);
  } else {
    out->push_back(LFS_INCREMENTAL);
  }
}

/* Encodes one frame with every strategy and keeps the smallest result. This is a whole
   PNG, so that the caller can get PLTE and tRNS from it as well.
   For LFS_ALL_CHEAP and LFS_GENETIC, predefined_filters is an initial population, from
   which the encoder reads h bytes for each genome. */
unsigned EncodeBest(const unsigned char* raw, size_t rawsize, unsigned w, unsigned h,
                    const LodePNGColorMode* raw_mode, const LodePNGColorMode* png_mode,
                    const ECTOptions& opt, unsigned threads, bool clean_alpha, const std::vector<int>& ladder,
                    std::vector<unsigned char>* best, const unsigned char* disk_filters = 0) {
  unsigned firsterror = 0;
  std::vector<unsigned char> cur, population;
  lodepng::State defaults;
  for (size_t k = 0; k < ladder.size(); k++) {
    const unsigned char* predefined = ladder[k] == LFS_PREDEFINED ? disk_filters : 0;
    if (ladder[k] == LFS_ALL_CHEAP || ladder[k] == LFS_GENETIC) {
      size_t n = (size_t)h * (ladder[k] == LFS_ALL_CHEAP ? 3 : defaults.encoder.ga.population_size);
      population.assign(n, 0);
      if (ladder[k] == LFS_GENETIC) lodepng::randomFilter(&population[0], (unsigned)n);
      predefined = &population[0];
    }
    unsigned error = ECTEncodeAPNGFrame(raw, rawsize, w, h, raw_mode, png_mode, opt, threads, clean_alpha, ladder[k], predefined, &cur);
    if (error) {
      if (!firsterror) firsterror = error;
      continue;
    }
    if (best->empty() || cur.size() < best->size()) best->swap(cur);
  }
  return best->empty() ? (firsterror ? firsterror : 1u) : 0u;
}

/* Gets PLTE, tRNS and the image data from a PNG of EncodeBest(). PLTE and tRNS are the
   same for all frames, because these are encoded with the same color mode. */
void SplitFramePNG(const std::vector<unsigned char>& png, std::vector<unsigned char>* plte,
                   std::vector<unsigned char>* trns, std::vector<unsigned char>* idat) {
  plte->clear();
  trns->clear();
  idat->clear();
  size_t i = 8;
  while (i + 12 <= png.size()) {
    unsigned len = Read32(&png[i]);
    if (i + 12 + (size_t)len > png.size()) break;
    const char* type = (const char*)&png[i + 4];
    if (!memcmp(type, "PLTE", 4)) plte->assign(&png[i + 8], &png[i + 8] + len);
    else if (!memcmp(type, "tRNS", 4)) trns->assign(&png[i + 8], &png[i + 8] + len);
    else if (!memcmp(type, "IDAT", 4)) idat->insert(idat->end(), &png[i + 8], &png[i + 8] + len);
    else if (!memcmp(type, "IEND", 4)) break;
    i += 12 + (size_t)len;
  }
}

/* The options for encoding n images at once. If they fill the pool already, the
   search for each of them stays single threaded. */
ECTOptions FrameOptions(const ECTOptions& opt, size_t n, unsigned* threads, unsigned* pool) {
  ECTOptions o = opt;
  *pool = *threads < n ? *threads : (unsigned)n;
  if (*pool > 1) {
    o.DeflateMultithreading = 0;
    *threads = 1;
  }
  return o;
}

/* Encodes the frames, and after them the hidden default image if there is one. */
bool EncodeAll(const std::vector<OutFrame>& frames, const std::vector<unsigned char>& still,
               unsigned still_w, unsigned still_h, const LodePNGColorMode* raw_mode,
               const LodePNGColorMode* png_mode, const ECTOptions& opt, unsigned threads,
               bool clean_alpha, std::vector<std::vector<unsigned char> >* pngs) {
  std::vector<int> ladder;
  FilterLadder(opt, &ladder);
  const size_t n = frames.size() + (still.empty() ? 0 : 1);
  pngs->assign(n, std::vector<unsigned char>());
  std::vector<unsigned> errors(n, 0);
  unsigned pool;
  const ECTOptions o = FrameOptions(opt, n, &threads, &pool);
  RunJobs(n, pool, [&](size_t k) {
    const bool frame = k < frames.size();
    const std::vector<unsigned char>& pixels = frame ? frames[k].pixels : still;
    errors[k] = EncodeBest(&pixels[0], pixels.size(), frame ? frames[k].w : still_w, frame ? frames[k].h : still_h,
                           raw_mode, png_mode, o, threads, clean_alpha, ladder, &(*pngs)[k]);
  });
  return std::all_of(errors.begin(), errors.end(), [](unsigned e) {return !e;});
}

// ---------------------------------------------------------------------------
// Assembly
// ---------------------------------------------------------------------------

void BuildAPNG(const Animation& a, const LodePNGColorMode& mode, bool keep_modedep,
               const std::vector<unsigned char>& plte, const std::vector<unsigned char>& trns,
               const std::vector<OutFrame>& frames, const std::vector<unsigned char>& still,
               bool strip, std::vector<unsigned char>* out) {
  out->clear();
  out->insert(out->end(), kPNGSignature, kPNGSignature + 8);
  std::vector<unsigned char> ihdr;
  Push32(ihdr, a.w);
  Push32(ihdr, a.h);
  ihdr.push_back((unsigned char)mode.bitdepth);
  ihdr.push_back((unsigned char)mode.colortype);
  ihdr.push_back(0);
  ihdr.push_back(0);
  ihdr.push_back(0);  // frames are re-encoded, so the output is never interlaced
  PushChunk(*out, "IHDR", ihdr);

  std::vector<unsigned char> actl;
  Push32(actl, (unsigned)frames.size());
  Push32(actl, a.num_plays);
  PushChunk(*out, "acTL", actl);

  for (int loc = 0; loc < 2; loc++) {
    if (!strip) {
      for (size_t k = 0; k < a.anc[loc].size(); k++) {
        out->insert(out->end(), a.anc[loc][k].begin(), a.anc[loc][k].end());
      }
      if (keep_modedep) {
        for (size_t k = 0; k < a.modedep[loc].size(); k++) {
          out->insert(out->end(), a.modedep[loc][k].begin(), a.modedep[loc][k].end());
        }
      }
    }
    if (loc == 0) {
      if (!plte.empty()) PushChunk(*out, "PLTE", plte);
      if (!trns.empty()) PushChunk(*out, "tRNS", trns);
    }
  }

  /* A default image that is not part of the animation comes before the first fcTL.
     Otherwise it is frame 0 and comes after it. */
  if (!still.empty()) PushChunk(*out, "IDAT", still);

  unsigned seq = 0;
  for (size_t k = 0; k < frames.size(); k++) {
    const OutFrame& f = frames[k];
    std::vector<unsigned char> fctl;
    Push32(fctl, seq++);
    Push32(fctl, f.w);
    Push32(fctl, f.h);
    Push32(fctl, f.x);
    Push32(fctl, f.y);
    fctl.push_back((f.delay_num >> 8) & 255);
    fctl.push_back(f.delay_num & 255);
    fctl.push_back((f.delay_den >> 8) & 255);
    fctl.push_back(f.delay_den & 255);
    fctl.push_back(f.dispose_op);
    fctl.push_back(f.blend_op);
    PushChunk(*out, "fcTL", fctl);
    if (!k && still.empty()) {
      PushChunk(*out, "IDAT", f.zdata);
    } else {
      std::vector<unsigned char> fdat;
      fdat.reserve(f.zdata.size() + 4);
      Push32(fdat, seq++);
      fdat.insert(fdat.end(), f.zdata.begin(), f.zdata.end());
      PushChunk(*out, "fdAT", fdat);
    }
  }

  if (!strip) {
    for (size_t k = 0; k < a.anc[2].size(); k++) {
      out->insert(out->end(), a.anc[2][k].begin(), a.anc[2][k].end());
    }
    if (keep_modedep) {
      for (size_t k = 0; k < a.modedep[2].size(); k++) {
        out->insert(out->end(), a.modedep[2][k].begin(), a.modedep[2][k].end());
      }
    }
  }
  PushChunk(*out, "IEND", 0, 0);
}

/* sBIT, bKGD and hIST depend on the color mode and are only kept if it is the same. */
bool ModeUnchanged(const Animation& a, const LodePNGColorMode& mode, const std::vector<unsigned char>& plte) {
  if (mode.colortype != a.colortype || mode.bitdepth != a.bitdepth) return false;
  if (mode.colortype == LCT_PALETTE && plte != a.plte) return false;
  return true;
}

// ---------------------------------------------------------------------------
// Conservative rewrite: same frames, new streams
// ---------------------------------------------------------------------------

/* True if both animations have the same frames, sample for sample. */
bool SameFrames(const Animation& a, const Animation& b, unsigned threads) {
  if (a.w != b.w || a.h != b.h || a.num_plays != b.num_plays || a.default_in_anim != b.default_in_anim ||
      a.frames.size() != b.frames.size()) {
    return false;
  }
  const size_t n = a.frames.size() + (a.default_in_anim ? 0 : 1);
  std::vector<unsigned char> same(n);
  RunJobs(n, threads, [&](size_t k) {
    Frame still = {a.w, a.h, 0, 0, 0, 0, 0, 0, {}};
    const Frame& f = k < a.frames.size() ? a.frames[k] : still;
    const Frame& g = k < a.frames.size() ? b.frames[k] : still;
    if (f.w != g.w || f.h != g.h || f.x != g.x || f.y != g.y || f.delay_num != g.delay_num ||
        f.delay_den != g.delay_den || f.dispose_op != g.dispose_op || f.blend_op != g.blend_op) {
      return;
    }
    std::vector<unsigned char> before, after;
    ColorMode before_mode, after_mode;
    same[k] = !DecodeFrameNative(a, f.w, f.h, k < a.frames.size() ? f.zdata : a.still, &before, &before_mode) &&
              !DecodeFrameNative(b, f.w, f.h, k < a.frames.size() ? g.zdata : b.still, &after, &after_mode) &&
              lodepng_color_mode_equal(&before_mode, &after_mode) && before == after;
  });
  return std::find(same.begin(), same.end(), 0) == same.end();
}

/* Keeps the area, delay, blend op, dispose op and samples of every frame and only encodes
   their data again. Used for --reuse, and if DeriveFrames() fails, for example because of
   partial alpha, or its result does not match the original. The frames of the result are
   decoded and compared; *mismatch is set to true if they differ. */
bool BuildConservative(const Animation& a, const ECTOptions& opt, unsigned threads,
                       std::vector<unsigned char>* result, bool* mismatch) {
  std::vector<int> ladder;
  FilterLadder(opt, &ladder);
  const size_t n = a.frames.size() + (a.default_in_anim ? 0 : 1);
  std::vector<std::vector<unsigned char> > pngs(n);
  std::vector<unsigned> errors(n, 0);
  std::vector<LodePNGColorMode> modes(n);
  for (size_t k = 0; k < n; k++) lodepng_color_mode_init(&modes[k]);

  unsigned pool;
  const ECTOptions o = FrameOptions(opt, n, &threads, &pool);
  RunJobs(n, pool, [&](size_t k) {
    unsigned w = k < a.frames.size() ? a.frames[k].w : a.w;
    unsigned h = k < a.frames.size() ? a.frames[k].h : a.h;
    const std::vector<unsigned char>& zdata = k < a.frames.size() ? a.frames[k].zdata : a.still;
    std::vector<unsigned char> raw;
    unsigned error = DecodeFrameNative(a, w, h, zdata, &raw, &modes[k]);
    /* --reuse keeps the filter types of the frame. getFilterTypes() reads them from a
       standalone PNG. */
    std::vector<unsigned char> disk_filters;
    if (!error && ladder.size() == 1 && ladder[0] == LFS_PREDEFINED) {
      std::vector<unsigned char> png;
      WrapFrame(a, w, h, zdata, &png);
      if (lodepng::getFilterTypes(disk_filters, png) || disk_filters.size() != h) error = 1;
    }
    if (!error) {
      error = EncodeBest(&raw[0], raw.size(), w, h, &modes[k], &modes[k], o, threads, false, ladder, &pngs[k],
                         disk_filters.empty() ? 0 : &disk_filters[0]);
    }
    errors[k] = error;
  });

  bool ok = true;
  for (size_t k = 0; k < n; k++) {
    if (errors[k]) ok = false;
  }
  if (ok) {
    std::vector<OutFrame> frames(a.frames.size());
    std::vector<unsigned char> plte, trns, idat, still;
    for (size_t k = 0; k < n; k++) {
      SplitFramePNG(pngs[k], &plte, &trns, &idat);
      const std::vector<unsigned char>& orig = k < a.frames.size() ? a.frames[k].zdata : a.still;
      std::vector<unsigned char>& dest = k < a.frames.size() ? frames[k].zdata : still;
      /* Keep the original stream if the new one is not smaller. That is not possible for
         interlaced ones, as the result is not interlaced. */
      if (idat.size() < orig.size() || a.interlace) dest.swap(idat);
      else dest = orig;
    }
    for (size_t k = 0; k < a.frames.size(); k++) {
      frames[k].x = a.frames[k].x; frames[k].y = a.frames[k].y;
      frames[k].w = a.frames[k].w; frames[k].h = a.frames[k].h;
      frames[k].delay_num = a.frames[k].delay_num;
      frames[k].delay_den = a.frames[k].delay_den;
      frames[k].dispose_op = a.frames[k].dispose_op;
      frames[k].blend_op = a.frames[k].blend_op;
    }
    /* The color mode is the same, so sBIT, bKGD and hIST stay valid. They do not depend
       on interlacing, which is removed. */
    BuildAPNG(a, modes[0], true, plte, trns, frames, still, opt.strip, result);
    Animation b;
    *mismatch = !ParseAPNG(*result, &b) || !SameFrames(a, b, pool * threads);
    ok = !*mismatch;
  }
  for (size_t k = 0; k < n; k++) lodepng_color_mode_cleanup(&modes[k]);
  return ok;
}

}  // namespace

// ---------------------------------------------------------------------------
// Driver
// ---------------------------------------------------------------------------

bool ECTIsAnimatedPNG(const char* Infile) {
  FILE* fp = fopen(Infile, "rb");
  if (!fp) return false;
  unsigned char buf[8];
  bool anim = false;
  if (fread(buf, 1, 8, fp) == 8 && !memcmp(buf, kPNGSignature, 8)) {
    for (;;) {
      if (fread(buf, 1, 8, fp) != 8) break;
      if (!memcmp(buf + 4, "acTL", 4)) { anim = true; break; }
      if (!memcmp(buf + 4, "IDAT", 4) || !memcmp(buf + 4, "IEND", 4)) break;
      unsigned len = Read32(buf);
      if (len > 0x7fffffffu || fseek(fp, (long)len + 4, SEEK_CUR)) break;
    }
  }
  fclose(fp);
  return anim;
}

int OptimizeAPNG(const char* Infile, const ECTOptions& opt, unsigned threads) {
  std::vector<unsigned char> origpng;
  if (lodepng::load_file(origpng, Infile)) return ECT_APNG_ERROR;

  Animation a;
  if (!ParseAPNG(origpng, &a)) return ECT_APNG_NOT_APNG;

  const size_t pixels = (size_t)a.w * a.h;
  const bool zero_hidden = !opt.Strict;

  /* These chunks do not depend on how the frames are encoded, so this is done once for
     both ways to build the file. */
  LodePNGColorFamily family = LCF_ANY;
  if (!opt.strip) {
    ECTRecompressChunks(a.anc, opt);
    family = ECTColorFamily(a.anc, a.colortype);
  }

  /* Partial alpha makes DeriveFrames() fail, and --reuse asks for keeping the frames. */
  std::vector<unsigned char> after_last;
  std::vector<OutFrame> frames;
  bool diffable = !opt.Reuse && DeriveFrames(a, zero_hidden, &frames, &after_last);

  std::vector<unsigned char> still_rgba;
  if (diffable && !a.default_in_anim) {
    if (DecodeFrameRGBA(a, a.w, a.h, a.still, &still_rgba, a.bitdepth == 16 ? 16 : 8)) diffable = false;
    else if (zero_hidden) ZeroHiddenRGB(&still_rgba[0], pixels, PixelBytes(a));
  }

  std::vector<unsigned char> result;
  bool have_result = false;

  if (diffable) {
    LodePNGColorMode mode;
    lodepng_color_mode_init(&mode);
    if (ChooseColorMode(frames, still_rgba, a.w, a.h, PixelBytes(a), opt, family, threads, &mode)) {
      LodePNGColorMode raw;
      lodepng_color_mode_init(&raw);
      raw.bitdepth = a.bitdepth == 16 ? 16 : 8;
      unsigned clean = zero_hidden && mode.colortype == LCT_RGBA && mode.bitdepth == 8;
      std::vector<std::vector<unsigned char> > pngs;
      if (EncodeAll(frames, still_rgba, a.w, a.h, &raw, &mode, opt, threads, clean, &pngs)) {
        std::vector<unsigned char> plte, trns, idat, still;
        for (size_t k = 0; k < pngs.size(); k++) {
          SplitFramePNG(pngs[k], &plte, &trns, &idat);
          if (k < frames.size()) frames[k].zdata.swap(idat);
          else still.swap(idat);
        }
        BuildAPNG(a, mode, ModeUnchanged(a, mode, plte) && !a.interlace, plte, trns, frames, still,
                  opt.strip, &result);
        have_result = true;
      }
      lodepng_color_mode_cleanup(&raw);
    }
    lodepng_color_mode_cleanup(&mode);
  }

  /* Decode the new animation and compare it with the original. The second comparison is
     for a viewer that does not clear the canvas between loops, which the specification
     leaves open. */
  if (have_result) {
    Animation b;
    std::vector<unsigned char> none, b_after_last;
    /* Use the sample size of the original. A 16-bit animation can become an 8-bit one,
       but not the other way around. */
    const unsigned vpb = PixelBytes(a);
    bool good = ParseAPNG(result, &b) && b.w == a.w && b.h == a.h && b.num_plays == a.num_plays &&
                SameAnimation(a, none, b, none, zero_hidden, vpb, &b_after_last);
    if (good) good = SameAnimation(a, after_last, b, b_after_last, zero_hidden, vpb);
    if (good && !a.default_in_anim) {
      std::vector<unsigned char> still;
      good = !b.default_in_anim && !DecodeFrameRGBA(b, b.w, b.h, b.still, &still, vpb == 8 ? 16 : 8);
      if (good && zero_hidden) ZeroHiddenRGB(&still[0], pixels, vpb);
      good &= still == still_rgba;
    }
    if (!good) {
      if (opt.SavingsCounter) {
        fprintf(stderr, "%s: APNG frame rewrite did not verify, keeping the original frame layout\n", Infile);
      }
      have_result = false;
      result.clear();
    }
  }

  if (!have_result) {
    bool mismatch = false;
    have_result = BuildConservative(a, opt, threads, &result, &mismatch);
    if (mismatch) {
      fprintf(stderr, "%s: optimized APNG frame does not decode to the original, result discarded\n", Infile);
      return ECT_APNG_ERROR;
    }
  }

  if (!have_result || result.size() >= origpng.size()) return ECT_APNG_NOGAIN;

  return ReplaceFile(Infile, result.data(), result.size()) ? ECT_APNG_ERROR : ECT_APNG_REPLACED;
}
