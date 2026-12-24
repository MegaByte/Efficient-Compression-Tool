//
//  apng.cpp
//  Efficient Compression Tool
//
//  Full APNG optimization.
//
//  Before this, an animation was the one PNG shape ECT could not touch: the
//  still-PNG path recompresses IDAT (the default image) and copies acTL/fcTL/
//  fdAT through verbatim, so on a typical animation -- where the default image
//  is a few percent of the file and the frames are the rest -- ECT saved
//  almost nothing.
//
//  This decodes the animation into the sequence of canvases a viewer actually
//  displays, then rebuilds the file from that sequence rather than from the
//  original chunks. Everything a frame is made of gets re-derived:
//
//    * the region (fcTL x/y/width/height): the bounding box of the pixels that
//      actually change, rather than whatever the producing tool emitted;
//    * the blend op: under APNG_BLEND_OP_OVER every pixel that already matches
//      the canvas can be encoded as fully transparent, so unchanged area inside
//      a frame's box turns into a run of zeroes instead of a copy of the image
//      underneath. This is where most of the win comes from -- files in the
//      wild are overwhelmingly BLEND_OP_SOURCE;
//    * the dispose op, chosen one frame ahead, because what a frame disposes to
//      is the canvas the next frame has to diff against;
//    * frames whose canvas is identical to the previous one, dropped with their
//      delay folded into the frame before them;
//    * the colour mode, which IHDR and PLTE force every frame to share, so it
//      is chosen from the statistics of all of them at once;
//    * and finally each frame's data stream, re-encoded through the same filter
//      search and zopfli backend as a still PNG.
//
//  Correctness is not argued, it is checked: the rebuilt file is parsed,
//  composited and compared against the original canvas sequence before it may
//  replace anything. Anything the diff path cannot prove -- 16-bit frames, or
//  an OVER blend with partial alpha, whose result depends on how a particular
//  decoder rounds -- falls back to conservative mode, which keeps every frame's
//  geometry and pixels exactly and only re-encodes the data streams.
//

#include "apng.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#ifndef NOMULTI
#include <atomic>
#include <thread>
#endif

#include "main.h"
#include "support.h"
#include "lodepng/lodepng_util.h"
#include "libdeflate/libdeflate.h"
#include "threadLocal.h"

namespace {

const unsigned char kPNGSignature[8] = {137, 80, 78, 71, 13, 10, 26, 10};

enum { DISPOSE_NONE = 0, DISPOSE_BACKGROUND = 1, DISPOSE_PREVIOUS = 2 };
enum { BLEND_SOURCE = 0, BLEND_OVER = 1 };

/* An fcTL plus one fdAT costs 38 + 16 bytes of container. Charged to every
   candidate region so the comparison between a small box and a large one is
   not biased by ignoring what the box itself costs. */
const size_t kFrameOverhead = 54;

/* Unchanged runs no longer than this are written out instead of being blanked;
   see the third candidate in DeriveFrame. Swept over the corpus: 0 (never keep
   a run, i.e. the plain OVER candidate) costs 6671 bytes against it, and the
   curve is flat from 6 to 8 and rises again by 16, so the exact value is not
   load-bearing. */
const unsigned kKeepRun = 8;

/* One canvas, for the parse to reject something absurd early. The displayed
   sequence is never materialised -- see StepWalker -- so the number of frames
   does not enter into it. */
const size_t kMaxCanvasPixels = (size_t)128 << 20;

/* The derived frames do have to be held all at once, because the colour mode
   is chosen from all of them before any is encoded. Past this an animation is
   handled conservatively, which needs one frame in memory at a time. */
const size_t kMaxFramePixels = (size_t)128 << 20;

/* The colour-mode search stacks every frame into one image so lodepng's own
   colour analysis and palette ordering see the whole animation. Past this the
   atlas is skipped and the mode comes from accumulated statistics instead. */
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
  /* True when the first fcTL precedes IDAT, i.e. the default image is also the
     animation's first frame. When false the default image is a still shown
     only by decoders that ignore the animation, and has to be kept too. */
  bool default_in_anim;
  std::vector<unsigned char> still;  // IDAT stream, when it is not frame 0
  std::vector<Frame> frames;
  /* Ancillary chunks bucketed as lodepng::getChunks does: 0 = IHDR..PLTE,
     1 = PLTE..IDAT, 2 = IDAT..IEND. `modedep` holds the ones that describe the
     colour mode (sBIT, bKGD), which are only kept if the mode does not move. */
  std::vector<std::vector<unsigned char> > anc[3];
  std::vector<std::vector<unsigned char> > modedep[3];
};

/* Parses an APNG. Returns false for anything that is not a well-formed
   animation this system is prepared to rewrite; the caller then leaves the
   file to the still-PNG path, which is what every APNG got before. */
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
    /* Everything downstream trusts this parse, so a corrupt animation has to
       reach the untouched-file path rather than a rewrite. */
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
    } else if (!memcmp(type, "sBIT", 4) || !memcmp(type, "bKGD", 4)) {
      a->modedep[location].push_back(std::vector<unsigned char>(&png[i], &png[i] + len + 12));
    } else {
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

/* Wraps one frame's data stream in a standalone PNG of the frame's own size.
   That is exactly what an APNG frame is -- a complete PNG image sharing the
   container's IHDR fields and palette -- so lodepng decodes it unmodified,
   including Adam7 and every colour type. */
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

/* Canvases are RGBA at the animation's own sample width: four bytes a pixel
   for everything up to 8 bits, eight for a 16-bit animation, whose samples
   cannot be narrowed without losing them. Sixteen-bit samples are big-endian,
   as PNG stores them, so a pixel's alpha is its last one or two bytes. */
unsigned PixelBytes(const Animation& a) { return a.bitdepth == 16 ? 8 : 4; }

inline bool PxOpaque(const unsigned char* p, unsigned pb) {
  return pb == 4 ? p[3] == 255 : (p[6] == 255 && p[7] == 255);
}

inline bool PxClear(const unsigned char* p, unsigned pb) {
  return pb == 4 ? !p[3] : !(p[6] | p[7]);
}

/* `bd` is the width to decode to, which is not always the animation's own: a
   16-bit animation whose samples all fit in 8 bits is legitimately re-encoded
   as an 8-bit one, and comparing the two then has to happen at the wider of
   the two or the canvases are not even the same size. */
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

/* Decodes a frame into the file's own colour mode, sample for sample, and
   reports that mode. Conservative mode hands these bytes straight back to the
   encoder, so re-encoding provably cannot change a pixel. */
unsigned DecodeFrameNative(const Animation& a, unsigned w, unsigned h, const std::vector<unsigned char>& zdata,
                           std::vector<unsigned char>* raw, LodePNGColorMode* mode) {
  std::vector<unsigned char> png;
  WrapFrame(a, w, h, zdata, &png);
  lodepng::State state;
  state.decoder.color_convert = 0;  // hand back the PNG's own samples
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

/* APNG_BLEND_OP_OVER, restricted to the cases whose result is not open to
   interpretation:

     source alpha 0    the destination stands. The composite the specification
                       gives divides by the output alpha, which is zero here,
                       so the colour is formally undefined -- decoders leave
                       the destination alone, and so does this, which is also
                       what --strict needs in order to keep hidden RGB.
     source alpha 255  the source replaces the destination.
     destination
     alpha 0           the source replaces the destination.

   What is left, partial alpha over partial alpha, is a floating point
   composite that decoders round differently, so it cannot be re-derived and
   re-encoded safely. Returns false when a frame needs it; the caller drops to
   conservative mode, which never has to composite anything. */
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

/* The RGB of a fully transparent pixel is not observable: it is invisible
   where it sits, OVER on top of it yields the source unchanged, and disposing
   to background writes zeroes anyway. Normalising it makes the canvas
   comparisons below exact rather than conservative, which is what lets frames
   be dropped and pixels be turned transparent. Skipped under --strict, the
   flag that means "do not touch hidden data". */
void ZeroHiddenRGB(unsigned char* canvas, size_t pixels, unsigned pb) {
  const unsigned colour = pb - pb / 4;  // everything but the alpha sample
  for (size_t p = 0; p < pixels; p++) {
    unsigned char* q = canvas + p * pb;
    if (PxClear(q, pb)) memset(q, 0, colour);
  }
}

/* The sequence of canvases an animation displays, and how long each is shown
   for. Consecutive frames displaying an unchanged canvas are one step, since
   that is what makes a redundant frame droppable and its delay foldable into
   the frame before it.

   Steps come out one at a time rather than as a list. Materialising the whole
   sequence is four bytes per pixel per frame, and everything that consumes it
   -- comparing two animations, and deriving the new frames -- only ever looks
   at one step at a time, so a fixed handful of canvases is enough however long
   the animation is. That is what lets a long or large animation be optimized
   properly instead of falling back to recompressing its streams.

   `limit16` refuses a merge whose summed delay will not fit the 16-bit fcTL
   fields, which the derivation needs because it has to write the result back
   out; the comparison does not, and merges freely on both sides. */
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

  /* Fills the next step. Returns false at the end of the animation or on a
     frame that cannot be decoded or composited; failed() tells them apart. */
  bool Next(std::vector<unsigned char>** canvas, unsigned long long* num, unsigned long long* den) {
    size_t pixels = (size_t)a_.w * a_.h;
    for (; i_ < a_.frames.size(); i_++) {
      const Frame& f = a_.frames[i_];
      if (DecodeFrameRGBA(a_, f.w, f.h, f.zdata, &sub_, pb_ == 8 ? 16 : 8)) { failed_ = true; return false; }
      unsigned char dispose = f.dispose_op;
      // "If the first frame uses DISPOSE_OP_PREVIOUS it should be treated as
      // DISPOSE_OP_BACKGROUND."
      if (!i_ && dispose == DISPOSE_PREVIOUS) dispose = DISPOSE_BACKGROUND;
      if (dispose == DISPOSE_PREVIOUS) saved_ = canvas_;
      if (f.blend_op == BLEND_OVER) {
        if (!BlitOver(&canvas_[0], a_.w, &sub_[0], f.x, f.y, f.w, f.h, pb_)) { failed_ = true; return false; }
      } else {
        BlitSource(&canvas_[0], a_.w, &sub_[0], f.x, f.y, f.w, f.h, pb_);
      }
      if (zero_hidden_) ZeroHiddenRGB(&canvas_[0], pixels, pb_);

      /* This frame extends the step being built when it shows the same canvas
         -- and, for the derivation, only when the summed delay can still be
         written into an fcTL. */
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

/* True when two animations display the same thing for the same length of time.
   `start_a`/`start_b` are the canvases the first frame of each draws onto.
   `end_b`, if given, receives b's canvas after its last frame has been
   disposed of -- the walk has to reach it anyway, and it is what a second play
   would start from. */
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
// Cheap size proxy, used to rank regions, blend ops and dispose ops
// ---------------------------------------------------------------------------

/* Really encoding every candidate would cost more than the final pass, so
   candidates are ranked with the classic minimum-sum-of-absolute-differences
   filter plus a fast deflate. It only has to order candidates, and it sees the
   same pixels the real encoder will. */
class ProxyScorer {
 public:
  ProxyScorer() : c_(libdeflate_alloc_compressor(6)) {}
  ~ProxyScorer() { if (c_) libdeflate_free_compressor(c_); }

  size_t Score(const unsigned char* rgba, unsigned w, unsigned h, unsigned pb) {
    size_t linebytes = (size_t)w * pb;
    if (!c_) return linebytes * h;
    filtered_.resize((linebytes + 1) * h);
    const unsigned char* prev = 0;
    for (unsigned r = 0; r < h; r++) {
      const unsigned char* line = rgba + (size_t)r * linebytes;
      unsigned char* out = &filtered_[(linebytes + 1) * r];
      unsigned char best = 0;
      unsigned long long bestsum = ~0ull;
      for (unsigned char type = 0; type < 5; type++) {
        unsigned long long sum = 0;
        for (size_t k = 0; k < linebytes && sum < bestsum; k++) {
          unsigned char v = Residual(line, prev, k, type, pb);
          sum += v < 128 ? v : 256u - v;
        }
        if (sum < bestsum) { bestsum = sum; best = type; }
      }
      out[0] = best;
      for (size_t k = 0; k < linebytes; k++) out[1 + k] = Residual(line, prev, k, best, pb);
      prev = line;
    }
    size_t bound = libdeflate_deflate_compress_bound(c_, filtered_.size());
    if (packed_.size() < bound) packed_.resize(bound);
    size_t n = libdeflate_deflate_compress(c_, &filtered_[0], filtered_.size(), &packed_[0], packed_.size());
    return n ? n : filtered_.size();
  }

 private:
  static unsigned char Residual(const unsigned char* line, const unsigned char* prev, size_t k,
                                unsigned char type, size_t bpp) {
    unsigned a = k >= bpp ? line[k - bpp] : 0;
    unsigned b = prev ? prev[k] : 0;
    unsigned c = (prev && k >= bpp) ? prev[k - bpp] : 0;
    switch (type) {
      case 1: return (unsigned char)(line[k] - a);
      case 2: return (unsigned char)(line[k] - b);
      case 3: return (unsigned char)(line[k] - ((a + b) >> 1));
      case 4: {
        int p = (int)a + (int)b - (int)c;
        int pa = p > (int)a ? p - (int)a : (int)a - p;
        int pb = p > (int)b ? p - (int)b : (int)b - p;
        int pc = p > (int)c ? p - (int)c : (int)c - p;
        unsigned pred = (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
        return (unsigned char)(line[k] - pred);
      }
      default: return line[k];
    }
  }
  struct libdeflate_compressor* c_;
  std::vector<unsigned char> filtered_;
  std::vector<unsigned char> packed_;
};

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

/* Builds the cheapest legal encoding of `target` given that the canvas holds
   `dst`: the minimal box, and inside it either SOURCE (write the target
   pixels) or OVER (write only what changes and leave the rest fully
   transparent). OVER is legal only where every pixel in the box either already
   matches the destination, is opaque, or lands on a transparent destination --
   see BlitOver. Both are scored and the smaller wins: OVER is not always
   better, because punching transparent holes through an otherwise smooth area
   can compress worse than simply repeating it.
   `allow_over` is false for the first frame, whose canvas is transparent, so
   the two are equivalent and SOURCE is the unambiguous choice.

   The scorer is a proxy, and it has been checked against the thing it stands
   in for. Carrying both candidates through to the real encoder and keeping the
   smaller stream moved 3 files out of 23, by 1355 bytes total (0.009%), for
   2.4x the wall time. Doing it the thorough way -- putting both variants'
   pixels into the colour-mode atlas so the shared mode could encode either --
   came out 1546 bytes WORSE than the proxy, because the extra colours cost
   more in a poorer shared mode than the better blend choice bought back. The
   proxy decides. */
void DeriveFrame(const unsigned char* dst, const unsigned char* target, unsigned cw, unsigned ch,
                 unsigned pb, bool force_full, bool allow_over, ProxyScorer* scorer, Candidate* out) {
  unsigned x0, y0, x1, y1;
  /* Nothing changed: the frame still has to exist, because it carries the
     delay, but a zero-sized one is illegal. One transparent pixel is the
     smallest frame that displays nothing. */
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
      /* Mirrors BlitOver exactly: a transparent source keeps the destination,
         so unchanged pixels cost nothing; an opaque one, or any one landing on
         a transparent destination, is written through. A target that is itself
         transparent but differs from the destination cannot be expressed at
         all -- OVER has no way to erase, or to replace hidden RGB. */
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

  /* Whether an unchanged pixel is left out is a per-pixel choice, not a
     per-frame one: OVER blanking all of them and SOURCE blanking none are the
     two ends of a range. Blanking pays on a long run, which deflates to
     nothing, and costs on a short one, which just punches a hole through
     otherwise smooth data and breaks the filter's predictions on both sides.
     So a third candidate keeps short runs and blanks the rest. A run can only
     be kept where writing the target through OVER is the identity: opaque
     replaces, fully transparent leaves the destination alone, and partial
     alpha over itself is neither. */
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

  size_t plain_cost = scorer->Score(&plain[0], w, h, pb);
  size_t best_cost = plain_cost;
  int best = 0;
  if (over_ok) {
    size_t over_cost = scorer->Score(&over[0], w, h, pb);
    if (over_cost <= best_cost) { best_cost = over_cost; best = 1; }
    if (mixed_ok) {
      size_t mixed_cost = scorer->Score(&mixed[0], w, h, pb);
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
  std::vector<unsigned char> pixels;  // 8-bit RGBA before encoding
  std::vector<unsigned char> zdata;   // the encoded stream afterwards
};

/* Which dispose op a frame carries says nothing about that frame -- it decides
   what the NEXT frame has to diff against, and it can flip that frame from
   SOURCE to OVER by clearing the area underneath it, which is worth far more
   than the box it saves. That makes the ops a chain rather than a per-frame
   choice, and their payoff arrives a frame late, so committing to whichever is
   cheapest for the next frame is blind to one that costs a little there and
   sets up the one after.

   So the ops are searched as a chain: several candidate canvases are carried
   forward at once and pruned by cumulative cost only once the next frame has
   been derived against each. Width 1 is exactly the greedy one-frame
   lookahead. Ops that leave an identical canvas are collapsed -- for a
   full-canvas frame, disposing to background and to previous both give a blank
   canvas -- so the real branching is well under three.
   Swept over the corpus at -3: width 1 (the greedy) 14444094 bytes, 2
   14442884, 3 14421422, 4 14420540, 6 14315890, 8 14315128 -- so it saturates
   at 6, for 2.2% more CPU (483s -> 494s over the corpus), because the search
   runs on the cheap proxy and the real encoding of the frames dwarfs it. Most
   of that is one 12-frame photographic animation where the greedy chain goes
   badly wrong and the beam saves 8.4%; the rest is 0.03% to 0.33% each.

   A live path costs a canvas, and up to three per surviving path exist at once
   while the next level is built, so the width is cut back on animations whose
   canvas is large enough for that to matter. */
const unsigned kDisposeBeam = 6;
const size_t kMaxBeamBytes = (size_t)192 << 20;

unsigned DisposeBeam(size_t canvas_bytes) {
  size_t fits = kMaxBeamBytes / (canvas_bytes * 3 + 1);
  if (fits < 1) fits = 1;
  return fits < kDisposeBeam ? (unsigned)fits : kDisposeBeam;
}

/* The canvas frame k leaves behind under dispose op `d`, given the canvas it
   drew onto (`before`), what it displayed, and the box it covered. */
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

/* Re-derives every frame's region, blend op and dispose op from the canvases
   the animation displays, which are walked twice rather than held: once to
   search the dispose chain, once to build the frames along the chain that won.
   Returns false if a frame cannot be decoded or composited, or if the frames
   it derives would not fit in memory. */
bool DeriveFrames(const Animation& a, bool zero_hidden, std::vector<OutFrame>* out,
                  std::vector<unsigned char>* after_last) {
  const unsigned cw = a.w, ch = a.h;
  const size_t pixels = (size_t)cw * ch;
  const unsigned pb = PixelBytes(a);
  ProxyScorer scorer;
  const unsigned beam = DisposeBeam(pixels * pb);

  /* A live path: the canvas its next frame draws onto, the cost of everything
     before that, and where it came from. */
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
      /* Prune to the beam. Only now can the ops that produced these states be
         told apart: they all cost the same until the frame after them exists. */
      for (size_t i = 1; i < level.size(); i++) {
        for (size_t j = i; j && level[j].cost < level[j - 1].cost; j--) std::swap(level[j], level[j - 1]);
      }
      if (level.size() > beam) level.resize(beam);
      hist.push_back(std::vector<Hist>(level.size()));
      for (size_t i = 0; i < level.size(); i++) {
        hist.back()[i].parent = level[i].parent;
        hist.back()[i].op = level[i].op;
      }

      /* Expand. Whether a step follows is not known until the walker is asked
         again, so the last expansion is thrown away -- one level of canvases,
         once per animation. */
      std::vector<State> next;
      for (size_t i = 0; i < level.size(); i++) {
        State& s = level[i];
        for (unsigned char d = 0; d < 3; d++) {
          if (!k && d == DISPOSE_PREVIOUS) continue;  // remapped to background by the spec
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

  /* Cheapest surviving path, walked back to the op each frame carries. */
  const size_t n = hist.size();
  std::vector<unsigned char> ops(n, DISPOSE_NONE);
  int cur_hist = 0;
  for (size_t k = n; k-- > 1;) {
    ops[k - 1] = hist[k][cur_hist].op;
    cur_hist = hist[k][cur_hist].parent;
  }
  std::vector<std::vector<Hist> >().swap(hist);
  std::vector<State>().swap(level);

  /* Replay it to build the frames. The derivation depends only on the canvas
     drawn onto, so following the chosen ops reproduces the searched path. */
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

    /* The frames themselves are the one thing that has to be held all at once,
       since the colour mode is chosen from all of them before any is encoded. */
    derived_pixels += (size_t)f.w * f.h;
    if (derived_pixels > kMaxFramePixels) return false;

    if (k + 1 < n) {
      PostDispose(f.dispose_op, before, *target, cw, f.x, f.y, f.w, f.h, pb, &dst);
    } else {
      dst = *target;
      /* The last frame's disposal is what a second play would start from, and
         the specification does not say whether a viewer clears the canvas
         between loops. Reproducing the original's post-disposal canvas exactly
         makes the question moot. */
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
// The colour mode every frame shares
// ---------------------------------------------------------------------------

/* Every frame is a sub-image of one PNG, so IHDR and PLTE describe all of them
   at once and the mode has to be chosen from all of them at once. The frames
   are stacked into a single image and handed to the ordinary encoder with
   auto_convert on, so ECT's colour-type, bit-depth and palette-ordering search
   runs over the whole animation's pixels; the mode it settles on is read back
   out of state.out_mode. Rows short of the atlas width repeat their last
   pixel, which introduces neither a colour nor an edge that was not there. */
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

/* Replaces mode->palette. lodepng's own palette builders are internal, and
   cleanup frees this buffer the same way it frees theirs. */
bool SetPalette(LodePNGColorMode* mode, const unsigned char* rgba, size_t count) {
  unsigned char* p = (unsigned char*)malloc(1024);
  if (!p) return false;
  memcpy(p, rgba, count * 4);
  free(mode->palette);
  mode->palette = p;
  mode->palettesize = count;
  return true;
}

/* The fallback when the atlas is too large to build: derive the mode from
   statistics accumulated frame by frame, which needs no extra memory. */
bool ModeFromStats(const LodePNGColorStats& stats, LodePNGColorMode* mode) {
  if (stats.bits == 16) {
    /* A PLTE entry is 8-bit, so a palette is not on offer, and anything
       narrower than 16 would drop samples. */
    mode->colortype = stats.colored ? (stats.alpha ? LCT_RGBA : LCT_RGB)
                                    : (stats.alpha ? LCT_GREY_ALPHA : LCT_GREY);
    mode->bitdepth = 16;
    return true;
  }
  if (stats.numcolors <= 256) {
    if (!SetPalette(mode, stats.palette, stats.numcolors)) return false;
    mode->colortype = LCT_PALETTE;
    mode->bitdepth = stats.numcolors <= 2 ? 1 : stats.numcolors <= 4 ? 2 : stats.numcolors <= 16 ? 4 : 8;
    return true;
  }
  mode->colortype = stats.colored ? (stats.alpha ? LCT_RGBA : LCT_RGB)
                                  : (stats.alpha ? LCT_GREY_ALPHA : LCT_GREY);
  mode->bitdepth = 8;
  return true;
}

/* lodepng's own deflate is not compiled into ECT: every encode goes through
   custom_deflate, and the default is a null pointer. The colour-mode search
   therefore brings its own, and it is libdeflate rather than zopfli because it
   only has to rank candidate modes against each other -- paying zopfli here
   would cost more than encoding every frame for real afterwards.
   Level 6 is enough to rank them: level 12, and separately a costlier filter
   strategy for the atlas, each moved the corpus by 284 bytes (0.002%). */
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

bool ChooseColorMode(const std::vector<OutFrame>& frames, const std::vector<unsigned char>& still,
                     unsigned still_w, unsigned still_h, unsigned pb, const APNGOptions& opt,
                     LodePNGColorMode* mode) {
  std::vector<unsigned char> atlas;
  unsigned aw = 0, ah = 0;
  bool have = false;
  if (BuildAtlas(frames, still, still_w, still_h, pb, &atlas, &aw, &ah)) {
    lodepng::State s;
    /* out_mode is outside what lodepng_state_init sets up; an auto_convert
       encode inits it before writing, but it has to be valid beforehand in
       case an encode fails earlier than that. */
    lodepng_color_mode_init(&s.out_mode);
    s.info_raw.bitdepth = pb == 8 ? 16 : 8;  // the atlas is in the animation's own samples
    s.encoder.zlibsettings.custom_deflate = SelectionDeflate;
    s.encoder.auto_convert = 1;
    s.encoder.quiet = 1;
    s.encoder.filter_strategy = LFS_INCREMENTAL;
    LodePNGPaletteSettings p;
    p.order = LPOS_NONE;
    p.dedup = 0;
    std::vector<unsigned char> tmp;
    size_t bestsize = (size_t)-1;
    /* div is the threshold auto_choose_color weighs a palette against a direct
       colour type with, and the still encoder learned not to pick it by mode:
       tying it to the level made -9 choose a worse colour type than -3 on the
       same image. All of the thresholds ECT uses are measured against each
       other instead, on an atlas of every frame. */
    static const unsigned kDivs[] = {6, 3, 2};
    unsigned bestdiv = kDivs[0];
    for (size_t i = 0; i < sizeof(kDivs) / sizeof(kDivs[0]); i++) {
      s.div = kDivs[i];
      tmp.clear();
      if (!lodepng::encode(tmp, &atlas[0], atlas.size(), aw, ah, s, p) && tmp.size() < bestsize) {
        bestsize = tmp.size();
        lodepng_color_mode_copy(mode, &s.out_mode);
        bestdiv = kDivs[i];
        have = true;
      }
      lodepng_color_mode_cleanup(&s.out_mode);
    }
    s.div = bestdiv;
    /* Palette order is a property of the one shared PLTE, so it is searched
       over the whole animation rather than per frame. */
    if (have && mode->colortype == LCT_PALETTE && mode->palettesize > 1) {
      unsigned budget = opt.palette_sort ? opt.palette_sort : ((opt.Mode % 10000) >= 4 ? 3 : 1);
      p.dedup = lodepng_palette_dedup_new();
      unsigned tried = 0;
      for (unsigned t = 0; t < ECTPaletteTrialCount() && tried < budget; t++) {
        int k[4];
        ECTPaletteTrial(t, k);
        if (k[2] && !lodepng_can_have_alpha(mode)) continue;
        p.order = (LodePNGPaletteOrderStrategy)k[0];
        p.priority = (LodePNGPalettePriorityStrategy)k[1];
        p.trans = (LodePNGPaletteTransparencyStrategy)k[2];
        p.direction = (LodePNGPaletteDirectionStrategy)k[3];
        tmp.clear();
        if (!lodepng::encode(tmp, &atlas[0], atlas.size(), aw, ah, s, p) && !s.note && tmp.size() < bestsize) {
          bestsize = tmp.size();
          lodepng_color_mode_copy(mode, &s.out_mode);
        }
        lodepng_color_mode_cleanup(&s.out_mode);
        tried++;
      }
      lodepng_palette_dedup_free(p.dedup);
      p.dedup = 0;
    }
    /* The palette bit depth is the theoretical minimum for the colour count,
       never a measured choice. Sub-byte packing saves raw bytes but breaks
       byte alignment, so filters and LZ77 both end up working on interleaved
       samples; the 8-bit form often wins anyway. Same competing encode the
       still path runs, scored over every frame at once. */
    if (have && mode->colortype == LCT_PALETTE && mode->bitdepth < 8) {
      lodepng::State s8;
      lodepng_color_mode_init(&s8.out_mode);
      s8.encoder.zlibsettings.custom_deflate = SelectionDeflate;
      s8.encoder.auto_convert = 0;
      s8.encoder.quiet = 1;
      s8.encoder.filter_strategy = LFS_INCREMENTAL;
      s8.info_raw.bitdepth = pb == 8 ? 16 : 8;
      s8.div = bestdiv;
      lodepng_color_mode_copy(&s8.info_png.color, mode);
      s8.info_png.color.bitdepth = 8;
      LodePNGPaletteSettings p8;
      p8.order = LPOS_NONE;
      p8.dedup = 0;
      tmp.clear();
      if (!lodepng::encode(tmp, &atlas[0], atlas.size(), aw, ah, s8, p8) && tmp.size() < bestsize) {
        bestsize = tmp.size();
        mode->bitdepth = 8;
      }
    }
  }
  if (!have) {
    LodePNGColorStats stats;
    lodepng_color_stats_init(&stats);
    LodePNGColorMode raw;
    lodepng_color_mode_init(&raw);
    raw.bitdepth = pb == 8 ? 16 : 8;
    for (size_t i = 0; i < frames.size(); i++) {
      lodepng_compute_color_stats(&stats, &frames[i].pixels[0], frames[i].w, frames[i].h, &raw);
    }
    if (!still.empty()) lodepng_compute_color_stats(&stats, &still[0], still_w, still_h, &raw);
    lodepng_color_mode_cleanup(&raw);
    have = ModeFromStats(stats, mode);
  }
  return have;
}

// ---------------------------------------------------------------------------
// Encoding
// ---------------------------------------------------------------------------

ECTFrameParams FrameParams(const APNGOptions& opt, unsigned threads, unsigned clean_alpha) {
  ECTFrameParams p;
  p.Mode = opt.Mode;
  p.multithreading = opt.multithreading;
  p.quiet = opt.quiet;
  p.iterations = opt.iterations;
  p.stagnations = opt.stagnations;
  p.ultra = opt.ultra;
  p.threads = threads;
  p.extreme = opt.extreme;
  p.clean_alpha = clean_alpha;
  p.srgb_substitution = !opt.strict;
  p.keep_srgb_hints = opt.strict || opt.srgb_compat;
  return p;
}

/* The filter strategies tried per frame, mirroring the still-PNG ladder. Each
   frame is its own zlib stream, so each picks its own filters. LFS_PREDEFINED
   only appears under --reuse, which is also what keeps the frame layout: a
   re-derived frame has no filters on disk to reuse. */
void FilterLadder(const APNGOptions& opt, std::vector<int>* out) {
  out->clear();
  if (opt.reuse) { out->push_back(LFS_PREDEFINED); return; }
  if (opt.allfilters) {
    static const int all[] = {LFS_ZERO, LFS_BRUTE_FORCE, LFS_SUB, LFS_UP, LFS_AVG, LFS_PAETH,
                              LFS_ENTROPY, LFS_DISTINCT_BIGRAMS, LFS_INCREMENTAL, LFS_INCREMENTAL2,
                              LFS_INCREMENTAL3};
    out->assign(all, all + sizeof(all) / sizeof(all[0]));
    if (opt.allfiltersbrute) {
      out->push_back(LFS_DISTINCT_BYTES);
      out->push_back(LFS_MINSUM);
    }
    if (opt.allfiltersbrute || opt.genetic) out->push_back(LFS_GENETIC);
    return;
  }
  if (opt.genetic) { out->push_back(LFS_GENETIC); return; }
  if (opt.allfilterscheap) { out->push_back(LFS_ALL_CHEAP); return; }
  unsigned mode = opt.Mode % 10000;
  if (mode >= 7) {
    /* Brute force scores each row's filter by compressing that row, which on
       frames full of transparent runs is a weaker predictor than the cheap
       incremental strategies -- on one palette animation it came out 4.7%
       bigger. It is not dropped, it is raced: a higher level must not be able
       to produce a worse file than a lower one.

       Racing starts here rather than at the top level because, measured
       against the levels either side of it, the extra filter search buys more
       than the extra zopfli effort it costs: -7 racing is 14154580 bytes over
       the corpus for 726s of CPU, against -8 not racing at 14242550 for 722s.
       It stops short of the faster levels for the opposite reason -- racing at
       -4 also beats -8 on both counts, but making -4 cost what -8 costs is not
       what asking for -4 means. */
    out->push_back(LFS_BRUTE_FORCE);
    out->push_back(LFS_ALL_CHEAP);
  } else if (mode >= 3) {
    out->push_back(LFS_ALL_CHEAP);
  } else {
    out->push_back(LFS_INCREMENTAL);
  }
}

/* Encodes one frame with every strategy in the ladder and keeps the smallest
   result, returning the whole standalone PNG of the winner so the caller can
   also lift PLTE and tRNS out of it.
   Both LFS_ALL_CHEAP and LFS_GENETIC seed their population by copying
   h * population_size bytes out of predefined_filters before doing anything
   else, so that buffer has to exist even though ALL_CHEAP overwrites it. */
unsigned EncodeBest(const unsigned char* raw, size_t rawsize, unsigned w, unsigned h,
                    const LodePNGColorMode* raw_mode, const LodePNGColorMode* png_mode,
                    const ECTFrameParams& p, const std::vector<int>& ladder,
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
    unsigned error = ECTEncodeAPNGFrame(raw, rawsize, w, h, raw_mode, png_mode, p, ladder[k], predefined, &cur);
    if (error) {
      if (!firsterror) firsterror = error;
      continue;
    }
    if (best->empty() || cur.size() < best->size()) best->swap(cur);
  }
  return best->empty() ? (firsterror ? firsterror : 1u) : 0u;
}

/* Pulls PLTE, tRNS and the IDAT payload out of a standalone PNG the frame
   encoder produced. PLTE and tRNS are identical for every frame -- the mode is
   pinned -- so they become the container's. */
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

/* Encodes a batch of images concurrently. Item `i` is frames[i] unless it is
   past the end, in which case it is the hidden default image. */
bool EncodeAll(std::vector<OutFrame>& frames, const std::vector<unsigned char>& still,
               unsigned still_w, unsigned still_h, const LodePNGColorMode* raw_mode,
               const LodePNGColorMode* png_mode, const APNGOptions& opt, unsigned threads,
               unsigned clean_alpha, std::vector<std::vector<unsigned char> >* pngs) {
  std::vector<int> ladder;
  FilterLadder(opt, &ladder);
  const size_t n = frames.size() + (still.empty() ? 0 : 1);
  pngs->assign(n, std::vector<unsigned char>());
  std::vector<unsigned> errors(n, 0);
  unsigned pool = threads < n ? threads : (unsigned)n;
  if (!pool) pool = 1;

  /* Frames already fill the pool, so the per-frame genetic search and
     --mt-deflate stay single threaded, as in ZopflipngBatch. */
  ECTFrameParams p = FrameParams(opt, pool > 1 ? 1 : threads, clean_alpha);
  if (pool > 1) p.multithreading = 0;

  struct Work {
    void Run(size_t k) {
      if (k < frames->size()) {
        OutFrame& f = (*frames)[k];
        (*errors)[k] = EncodeBest(&f.pixels[0], f.pixels.size(), f.w, f.h, raw_mode, png_mode,
                                  *p, *ladder, &(*pngs)[k]);
      } else {
        (*errors)[k] = EncodeBest(&(*still)[0], still->size(), still_w, still_h, raw_mode, png_mode,
                                  *p, *ladder, &(*pngs)[k]);
      }
    }
    std::vector<OutFrame>* frames;
    const std::vector<unsigned char>* still;
    unsigned still_w, still_h;
    const LodePNGColorMode *raw_mode, *png_mode;
    const ECTFrameParams* p;
    const std::vector<int>* ladder;
    std::vector<std::vector<unsigned char> >* pngs;
    std::vector<unsigned>* errors;
  } work;
  work.frames = &frames;
  work.still = &still;
  work.still_w = still_w;
  work.still_h = still_h;
  work.raw_mode = raw_mode;
  work.png_mode = png_mode;
  work.p = &p;
  work.ladder = &ladder;
  work.pngs = pngs;
  work.errors = &errors;

#ifndef NOMULTI
  if (pool > 1) {
    std::atomic<size_t> next(0);
    auto worker = [&]() {
      for (;;) {
        size_t k = next.fetch_add(1);
        if (k >= n) break;
        work.Run(k);
      }
    };
    std::vector<std::thread> tp;
    for (unsigned t = 0; t < pool; t++) tp.emplace_back(worker);
    for (size_t t = 0; t < tp.size(); t++) tp[t].join();
  } else
#endif
  {
    for (size_t k = 0; k < n; k++) work.Run(k);
  }
  for (size_t k = 0; k < n; k++) if (errors[k]) return false;
  return true;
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

  /* A default image that is not part of the animation is a separate still and
     has to come before the first fcTL; one that is part of it is frame 0, and
     its fcTL comes first instead. */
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

/* sBIT and bKGD describe the colour mode, so they only survive a rewrite that
   left the mode alone. */
bool ModeUnchanged(const Animation& a, const LodePNGColorMode& mode, const std::vector<unsigned char>& plte) {
  if (mode.colortype != a.colortype || mode.bitdepth != a.bitdepth) return false;
  if (mode.colortype == LCT_PALETTE && plte != a.plte) return false;
  return true;
}

// ---------------------------------------------------------------------------
// Conservative rewrite: same frames, better streams
// ---------------------------------------------------------------------------

/* True if a frame's standalone PNG decodes to exactly the samples it was encoded
   from. The mode is pinned on this path, so nothing is allowed to differ. */
bool FrameRoundTrips(const std::vector<unsigned char>& png, unsigned w, unsigned h,
                     const std::vector<unsigned char>& raw) {
  lodepng::State state;
  state.decoder.color_convert = 0;
  unsigned char* buf = 0;
  size_t bufsize = 0;
  unsigned gw = 0, gh = 0;
  bool same = !lodepng::decode(&buf, bufsize, gw, gh, state, &png[0], png.size()) &&
              gw == w && gh == h && bufsize == raw.size() && !memcmp(buf, &raw[0], bufsize);
  free(buf);
  return same;
}

/* Keeps every frame's region, delay, blend and dispose op, and hands the
   encoder back the exact samples it read, in the file's own colour mode. Only
   the filtering and the deflate stream change, so this is safe for the files
   the diff path will not touch: 16-bit frames, partial-alpha OVER blends, and
   anything that failed verification. Each frame is decoded again and compared
   before it is used; *mismatch reports one that did not survive that. */
bool BuildConservative(const Animation& a, const APNGOptions& opt, unsigned threads,
                       std::vector<unsigned char>* result, bool* mismatch) {
  std::vector<int> ladder;
  FilterLadder(opt, &ladder);
  const size_t n = a.frames.size() + (a.default_in_anim ? 0 : 1);
  std::vector<std::vector<unsigned char> > pngs(n);
  std::vector<unsigned> errors(n, 0);
  std::vector<unsigned char> bad(n, 0);
  std::vector<LodePNGColorMode> modes(n);
  for (size_t k = 0; k < n; k++) lodepng_color_mode_init(&modes[k]);

  unsigned pool = threads < n ? threads : (unsigned)n;
  if (!pool) pool = 1;
  ECTFrameParams p = FrameParams(opt, pool > 1 ? 1 : threads, 0);
  if (pool > 1) p.multithreading = 0;

  auto run = [&](size_t k) {
    unsigned w = k < a.frames.size() ? a.frames[k].w : a.w;
    unsigned h = k < a.frames.size() ? a.frames[k].h : a.h;
    const std::vector<unsigned char>& zdata = k < a.frames.size() ? a.frames[k].zdata : a.still;
    std::vector<unsigned char> raw;
    unsigned error = DecodeFrameNative(a, w, h, zdata, &raw, &modes[k]);
    /* --reuse keeps the filters the frame already carries, so only the deflate
       stream is redone. They have to be read back out of the frame, which is a
       standalone PNG of its own. */
    std::vector<unsigned char> disk_filters;
    if (!error && ladder.size() == 1 && ladder[0] == LFS_PREDEFINED) {
      std::vector<unsigned char> png;
      WrapFrame(a, w, h, zdata, &png);
      if (lodepng::getFilterTypes(disk_filters, png) || disk_filters.size() != h) error = 1;
    }
    if (!error) {
      error = EncodeBest(&raw[0], raw.size(), w, h, &modes[k], &modes[k], p, ladder, &pngs[k],
                         disk_filters.empty() ? 0 : &disk_filters[0]);
      if (!error && !FrameRoundTrips(pngs[k], w, h, raw)) error = bad[k] = 1;
    }
    errors[k] = error;
  };
#ifndef NOMULTI
  if (pool > 1) {
    std::atomic<size_t> next(0);
    auto worker = [&]() {
      for (;;) {
        size_t k = next.fetch_add(1);
        if (k >= n) break;
        run(k);
      }
    };
    std::vector<std::thread> tp;
    for (unsigned t = 0; t < pool; t++) tp.emplace_back(worker);
    for (size_t t = 0; t < tp.size(); t++) tp[t].join();
  } else
#endif
  {
    for (size_t k = 0; k < n; k++) run(k);
  }

  bool ok = true;
  for (size_t k = 0; k < n; k++) {
    if (errors[k]) ok = false;
    if (bad[k]) *mismatch = true;
  }
  if (ok) {
    std::vector<OutFrame> frames(a.frames.size());
    std::vector<unsigned char> plte, trns, idat, still;
    for (size_t k = 0; k < n; k++) {
      SplitFramePNG(pngs[k], &plte, &trns, &idat);
      const std::vector<unsigned char>& orig = k < a.frames.size() ? a.frames[k].zdata : a.still;
      std::vector<unsigned char>& dest = k < a.frames.size() ? frames[k].zdata : still;
      /* Never grow: an already well packed stream keeps its own bytes. */
      if (idat.size() < orig.size()) dest.swap(idat);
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
    /* The mode is the file's own, so sBIT and bKGD stay valid; the interlace
       method is the one thing that changes, and neither depends on it. */
    BuildAPNG(a, modes[0], true, plte, trns, frames, still, opt.strip, result);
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

int OptimizeAPNG(const char* Infile, const APNGOptions& opt) {
  std::vector<unsigned char> origpng;
  if (lodepng::load_file(origpng, Infile)) return ECT_APNG_ERROR;

  Animation a;
  if (!ParseAPNG(origpng, &a)) return ECT_APNG_NOT_APNG;

  const size_t pixels = (size_t)a.w * a.h;
  const bool zero_hidden = !opt.strict;
  const unsigned threads = opt.threads ? opt.threads : 1;

  /* The chunks that come across untouched are still worth recompressing, and
     they do not depend on anything the frame work decides, so this runs once
     for whichever build path ends up producing the file. */
  if (!opt.strip) ECTRecompressChunks(a.anc, FrameParams(opt, threads, 0));

  /* Re-derive the frames from what the animation displays. Everything below is
     checked against the original. A partial-alpha OVER blend cannot be
     reproduced -- the walker inside reports that by failing -- and --reuse asks
     for the frames to be kept as they are, which rules the whole path out. */
  std::vector<unsigned char> after_last;
  std::vector<OutFrame> frames;
  bool diffable = !opt.reuse && DeriveFrames(a, zero_hidden, &frames, &after_last);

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
    if (ChooseColorMode(frames, still_rgba, a.w, a.h, PixelBytes(a), opt, &mode)) {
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

  /* Nothing is written until the rebuilt animation has been decoded and
     composited again and matched against the original, both as a single play
     and as a second play by a viewer that does not clear the canvas in
     between -- the specification does not settle that, so neither reading may
     change. */
  if (have_result) {
    Animation b;
    std::vector<unsigned char> none, b_after_last;
    /* Compared at the original's sample width: the rewrite may legitimately
       have narrowed 16-bit samples that all fit in 8, and never widens. */
    const unsigned vpb = PixelBytes(a);
    bool good = ParseAPNG(result, &b) && b.w == a.w && b.h == a.h && b.num_plays == a.num_plays &&
                SameAnimation(a, none, b, none, zero_hidden, vpb, &b_after_last);
    if (good) good = SameAnimation(a, after_last, b, b_after_last, zero_hidden, vpb);
    if (!good) {
      if (!opt.quiet) {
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

  std::string tmpname = std::string(Infile) + ".tmp";
  if (lodepng::save_file(result, tmpname.c_str()) != 0) {
    fprintf(stderr, "Failed to write to file %s\n", tmpname.c_str());
    remove(tmpname.c_str());
    return ECT_APNG_ERROR;
  }
  if (RenameAndReplace(tmpname.c_str(), Infile)) {
    remove(tmpname.c_str());
    return ECT_APNG_ERROR;
  }
  return ECT_APNG_REPLACED;
}
