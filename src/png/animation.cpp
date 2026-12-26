//
//  animation.cpp
//  Efficient Compression Tool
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
//  RewriteFrames() handles the animations for which this does not work. It keeps
//  the frames as they are and only encodes their data again.
//

#include "animation.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../parallel.h"
#include "encode.h"
#include "imagescore.h"
#include "metadata.h"
#include "modesearch.h"
#include "paletteorder.h"

namespace png {

namespace {

enum { DISPOSE_NONE = 0, DISPOSE_BACKGROUND = 1, DISPOSE_PREVIOUS = 2 };
enum { BLEND_SOURCE = 0, BLEND_OVER = 1 };

/* The size of an fcTL chunk (38 bytes) and of an fdAT chunk without its data (16). */
const size_t kFrameOverhead = 54;

/* Runs of unchanged pixels up to this length are not made transparent, see
   DeriveFrame(). 6 to 8 work equally well; 0 and 16 are worse. */
const unsigned kKeepRun = 8;

/* Limit for the size of a canvas. */
const size_t kMaxCanvasPixels = (size_t)32 << 20;

/* Limit for the pixels of all new frames. They are held at once, because the color
   mode is chosen for all of them before any is encoded. RewriteFrames() handles
   larger animations, as it only holds the frames that it is encoding. */
const size_t kMaxFramePixels = (size_t)128 << 20;

/* Limit for the image of all frames that ChooseColorMode() encodes. Without it, the
   color mode is chosen from statistics. */
const size_t kMaxAtlasPixels = (size_t)48 << 20;

unsigned long long Gcd(unsigned long long a, unsigned long long b) {
  while (b) { unsigned long long t = a % b; a = b; b = t; }
  return a ? a : 1;
}

// ---------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------

struct Frame {
  unsigned w, h, x, y;
  unsigned delay_num, delay_den;
  unsigned char dispose_op, blend_op;
  Bytes idat;    // the encoded image
  Bytes pixels;  // for new frames, see PixelBytes()
};

struct Animation {
  Header header;
  unsigned num_plays = 0;
  /* True if the first fcTL precedes IDAT, so that the default image is also the
     first frame. If not, only decoders without APNG support show the default image,
     and it has to be kept as well. */
  bool default_in_anim = false;
  Bytes still;  // the default image, when it is not frame 0
  std::vector<Frame> frames;
  Metadata metadata;
  /* The chunks that depend on the color mode, which are only kept if it does not change. */
  Metadata mode_metadata;

  size_t CanvasPixels() const { return (size_t)header.w * header.h; }
};

unsigned Read16(const unsigned char* p) { return p[0] << 8 | p[1]; }

/* Reads an fcTL chunk without its sequence number. Returns false if it is not valid. */
bool ReadFrameControl(const unsigned char* data, const Header& header, Frame* f) {
  f->w = Read32(data);
  f->h = Read32(data + 4);
  f->x = Read32(data + 8);
  f->y = Read32(data + 12);
  f->delay_num = Read16(data + 16);
  f->delay_den = Read16(data + 18);
  if (!f->delay_den) f->delay_den = 100;  // 0 means 1/100 s
  f->dispose_op = data[20];
  f->blend_op = data[21];
  return f->dispose_op <= 2 && f->blend_op <= 1 && f->w && f->h && f->w <= header.w && f->h <= header.h &&
         f->x <= header.w - f->w && f->y <= header.h - f->h;
}

/* Reads an APNG. Returns false for anything but a well-formed animation. */
bool ReadAnimation(const Bytes& png, Animation* a) {
  if (ReadHeader(png, &a->header) || a->CanvasPixels() > kMaxCanvasPixels) return false;
  ColorMode& mode = a->header.mode;
  bool animated = false, seen_idat = false;
  unsigned num_frames = 0, sequence = 0;
  int position = 0;
  Bytes idat;
  const std::vector<Chunk> chunks = ReadChunks(png);
  if (!chunks.back().Is("IEND")) return false;
  for (size_t i = 1; i < chunks.size(); i++) {
    const Chunk& chunk = chunks[i];
    if (!chunk.IsValid() || chunk.Is("IHDR")) return false;
    if (chunk.Is("PLTE") || chunk.Is("tRNS")) {
      if (ReadColors(chunk, &mode)) return false;
      if (chunk.Is("PLTE")) position = 1;
    } else if (chunk.Is("acTL")) {
      if (seen_idat || chunk.size != 8) return false;
      animated = true;
      num_frames = Read32(chunk.data);
      a->num_plays = Read32(chunk.data + 4);
    } else if (chunk.Is("fcTL")) {
      Frame f;
      if (chunk.size != 26 || Read32(chunk.data) != sequence++ || !ReadFrameControl(chunk.data + 4, a->header, &f)) return false;
      if (!seen_idat) {
        /* This describes the default image, which has the size of the canvas. */
        if (!a->frames.empty() || f.w != a->header.w || f.h != a->header.h) return false;
        a->default_in_anim = true;
      }
      a->frames.push_back(f);
    } else if (chunk.Is("fdAT")) {
      if (chunk.size < 4 || a->frames.empty() || !seen_idat || Read32(chunk.data) != sequence++) return false;
      Bytes& data = a->frames.back().idat;
      data.insert(data.end(), chunk.data + 4, chunk.data + chunk.size);
    } else if (chunk.Is("IDAT")) {
      seen_idat = true;
      idat.insert(idat.end(), chunk.data, chunk.data + chunk.size);
      position = 2;
    } else if (chunk.Is("sBIT") || chunk.Is("bKGD") || chunk.Is("hIST")) {
      a->mode_metadata.lists[position].push_back(StoredChunk(chunk));
    }
  }
  if (!animated || !seen_idat || a->frames.empty() || num_frames != a->frames.size()) return false;
  if (mode.type == PALETTE && mode.palette.empty()) return false;
  if (a->default_in_anim) {
    if (!a->frames[0].idat.empty()) return false;
    a->frames[0].idat.swap(idat);
  } else {
    a->still.swap(idat);
  }
  a->metadata.Read(png);
  for (Metadata::List& list : a->metadata.lists) {
    list.erase(std::remove_if(list.begin(), list.end(), [](const StoredChunk& chunk) {
      return chunk.Is("acTL") || chunk.Is("fcTL") || chunk.Is("fdAT");
    }), list.end());
  }
  return std::none_of(a->frames.begin(), a->frames.end(), [](const Frame& f) {return f.idat.empty();});
}

/* Canvases are RGBA with 8 bits per sample, or with 16 for a 16-bit animation. As in
   PNG, 16-bit samples are big-endian. */
unsigned PixelBytes(const Animation& a) { return a.header.mode.depth == 16 ? 8 : 4; }

inline bool PxOpaque(const unsigned char* p, unsigned pb) {
  return pb == 4 ? p[3] == 255 : (p[6] == 255 && p[7] == 255);
}

inline bool PxClear(const unsigned char* p, unsigned pb) {
  return pb == 4 ? !p[3] : !(p[6] | p[7]);
}

/* The header for an image of this size in the animation. */
Header FrameHeader(const Animation& a, unsigned w, unsigned h) {
  Header header(a.header);
  header.w = w;
  header.h = h;
  return header;
}

/* Decodes a frame to RGBA. pb is the number of bytes per pixel, which can differ from that of
   the animation: a 16-bit animation whose samples fit in 8 bits is encoded with 8, and both
   have to be decoded with 16 to compare them. */
bool DecodeFrame(const Animation& a, unsigned w, unsigned h, const Bytes& idat, unsigned pb, Bytes* pixels) {
  Bytes stored;
  if (DecodeImage(FrameHeader(a, w, h), idat, &stored)) return false;
  pixels->resize((size_t)w * h * pb);
  Convert(stored.data(), a.header.mode, pixels->data(), ColorMode(RGBA, pb * 2), w, h);
  return true;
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
  StepWalker(const Animation& a, const Bytes& start, bool zero_hidden,
             bool limit16, unsigned pb)
      : a_(a), zero_hidden_(zero_hidden), limit16_(limit16), pb_(pb),
        i_(0), pending_(false), failed_(false) {
    if (start.empty()) canvas_.assign(a.CanvasPixels() * pb_, 0);
    else canvas_ = start;
  }

  /* Gets the next step. Returns false at the end of the animation, or if a frame
     cannot be decoded or composited (see failed()). */
  bool Next(Bytes** canvas, unsigned long long* num, unsigned long long* den) {
    size_t pixels = a_.CanvasPixels();
    for (; i_ < a_.frames.size(); i_++) {
      const Frame& f = a_.frames[i_];
      if (!DecodeFrame(a_, f.w, f.h, f.idat, pb_, &sub_)) { failed_ = true; return false; }
      unsigned char dispose = f.dispose_op;
      // The specification treats PREVIOUS in the first frame as BACKGROUND.
      if (!i_ && dispose == DISPOSE_PREVIOUS) dispose = DISPOSE_BACKGROUND;
      if (dispose == DISPOSE_PREVIOUS) saved_ = canvas_;
      if (f.blend_op == BLEND_OVER) {
        if (!BlitOver(&canvas_[0], a_.header.w, &sub_[0], f.x, f.y, f.w, f.h, pb_)) { failed_ = true; return false; }
      } else {
        BlitSource(&canvas_[0], a_.header.w, &sub_[0], f.x, f.y, f.w, f.h, pb_);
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

      if (dispose == DISPOSE_BACKGROUND) ClearRect(&canvas_[0], a_.header.w, f.x, f.y, f.w, f.h, pb_);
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
  const Bytes& canvas() const { return canvas_; }

 private:
  const Animation& a_;
  bool zero_hidden_, limit16_;
  unsigned pb_;
  size_t i_;
  bool pending_, failed_;
  unsigned long long num_, den_;
  Bytes canvas_, saved_, sub_, pending_canvas_, emit_canvas_;
};

/* True if two animations display the same canvases for the same time. start_a and
   start_b are the canvases that their first frames are drawn onto. If they match and
   end_b is given, it receives the canvas of b after its last frame was disposed of,
   which is where a second play can start. */
bool SameAnimation(const Animation& a, const Bytes& start_a,
                   const Animation& b, const Bytes& start_b, bool zero_hidden,
                   unsigned pb, Bytes* end_b = 0) {
  StepWalker wa(a, start_a, zero_hidden, false, pb), wb(b, start_b, zero_hidden, false, pb);
  for (;;) {
    Bytes*ca, *cb;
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
  Bytes rgba;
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

   The candidates are encoded with little effort to compare them. */
void DeriveFrame(const unsigned char* dst, const unsigned char* target, unsigned cw, unsigned ch,
                 unsigned pb, bool force_full, bool allow_over, ImageEncoder* encoder, Candidate* out) {
  unsigned x0, y0, x1, y1;
  /* Without changes the frame is still needed for its delay. It must not be empty, so
     use one pixel. */
  if (!DiffBox(dst, target, cw, ch, pb, &x0, &y0, &x1, &y1)) x0 = y0 = x1 = y1 = 0;
  if (force_full) { x0 = y0 = 0; x1 = cw - 1; y1 = ch - 1; }
  unsigned w = x1 - x0 + 1, h = y1 - y0 + 1;
  out->x = x0; out->y = y0; out->w = w; out->h = h;

  Bytes over;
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

  Bytes plain((size_t)w * h * pb);
  for (unsigned r = 0; r < h; r++) {
    memcpy(&plain[(size_t)r * w * pb], target + (((size_t)(y0 + r) * cw + x0) * pb), (size_t)w * pb);
  }

  /* A third candidate only makes long runs of unchanged pixels transparent. These
     compress to almost nothing, but short ones interrupt the data around them, which
     makes the filters predict worse. A run can only be written out if drawing it onto
     itself with OVER changes nothing, which is not the case for partial alpha. */
  Bytes mixed;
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

  size_t plain_cost = encoder->GetSize(&plain[0], (size_t)w * pb, h, pb, FILTER_SUM_SIGNED);
  size_t best_cost = plain_cost;
  int best = 0;
  if (over_ok) {
    size_t over_cost = encoder->GetSize(&over[0], (size_t)w * pb, h, pb, FILTER_SUM_SIGNED);
    if (over_cost <= best_cost) { best_cost = over_cost; best = 1; }
    if (mixed_ok) {
      size_t mixed_cost = encoder->GetSize(&mixed[0], (size_t)w * pb, h, pb, FILTER_SUM_SIGNED);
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
void PostDispose(unsigned char d, const Bytes& before,
                 const Bytes& shown, unsigned cw,
                 unsigned x, unsigned y, unsigned w, unsigned h, unsigned pb,
                 Bytes* post) {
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
bool DeriveFrames(const Animation& a, bool zero_hidden, std::vector<Frame>* out,
                  Bytes* after_last) {
  const unsigned cw = a.header.w, ch = a.header.h;
  const size_t pixels = a.CanvasPixels();
  const unsigned pb = PixelBytes(a);
  ImageEncoder encoder;
  const unsigned beam = DisposeBeam(pixels * pb);

  /* A canvas that the next frame can be drawn onto, the cost of all frames before that,
     and how it came about. */
  struct State {
    Bytes dst;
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
    StepWalker w(a, Bytes(), zero_hidden, true, pb);
    Bytes* target;
    unsigned long long dn, dd;
    for (size_t k = 0; w.Next(&target, &dn, &dd); k++) {
      for (size_t i = 0; i < level.size(); i++) {
        DeriveFrame(&level[i].dst[0], &(*target)[0], cw, ch, pb, !k && a.default_in_anim, k != 0,
                    &encoder, &level[i].cand);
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
          Bytes post;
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
  Bytes ops(n, DISPOSE_NONE);
  int cur_hist = 0;
  for (size_t k = n; k-- > 1;) {
    ops[k - 1] = hist[k][cur_hist].op;
    cur_hist = hist[k][cur_hist].parent;
  }
  std::vector<std::vector<Hist> >().swap(hist);
  std::vector<State>().swap(level);

  /* Build the frames. DeriveFrame() only depends on the canvas that a frame is drawn
     onto, so it returns the same results as in the search. */
  Bytes dst(pixels * pb, 0), before;
  Candidate cur;
  out->clear();
  out->reserve(n);
  size_t derived_pixels = 0;
  StepWalker w2(a, Bytes(), zero_hidden, true, pb);
  Bytes* target;
  unsigned long long dn, dd;
  for (size_t k = 0; w2.Next(&target, &dn, &dd); k++) {
    DeriveFrame(&dst[0], &(*target)[0], cw, ch, pb, !k && a.default_in_anim, k != 0, &encoder, &cur);
    before.swap(dst);

    Frame f = {cur.w, cur.h, cur.x, cur.y, (unsigned)dn, (unsigned)dd, k < n ? ops[k] : (unsigned char)DISPOSE_NONE, cur.blend_op, {}, {}};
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
        Bytes p = (d == DISPOSE_PREVIOUS) ? before : dst;
        if (d == DISPOSE_BACKGROUND) ClearRect(&p[0], cw, f.x, f.y, f.w, f.h, pb);
        if (zero_hidden) ZeroHiddenRGB(&p[0], pixels, pb);
        if (p == *after_last) { f.dispose_op = d; break; }
      }
    }
    out->push_back(std::move(f));
  }
  return !w2.failed() && out->size() == n;
}

// ---------------------------------------------------------------------------
// The color mode that all frames share
// ---------------------------------------------------------------------------

/* Stacks all images into one, so that a color mode can be chosen for all of them. Shorter
   rows are filled with their last pixel, which adds neither a color nor an edge. Returns
   false if the result would be too large. */
bool BuildAtlas(const std::vector<Frame>& images, unsigned pb, Bytes* atlas, unsigned* width, unsigned* height) {
  size_t w = 0, h = 0;
  for (const Frame& image : images) {
    w = std::max<size_t>(w, image.w);
    h += image.h;
  }
  if (h > kMaxAtlasPixels / w) return false;
  atlas->resize(w * h * pb);
  unsigned char* out = atlas->data();
  for (const Frame& image : images) {
    const size_t rowbytes = (size_t)image.w * pb;
    for (size_t y = 0; y < image.h; y++, out += w * pb) {
      memcpy(out, &image.pixels[y * rowbytes], rowbytes);
      for (size_t x = image.w; x < w; x++) memcpy(out + x * pb, out + rowbytes - pb, pb);
    }
  }
  *width = w;
  *height = h;
  return true;
}

/* Chooses color modes for the whole animation, by comparing them for an atlas of all images. To get
   the smallest files, the result is the best of the simple ones and, if that is a different one, the
   best of those that rank highest in a more thorough search. Which one is better for the frames only
   shows once they are encoded. Otherwise, it is the best one for the atlas. */
std::vector<ColorMode> ChooseColorModes(const std::vector<Frame>& images, unsigned pb, const ECTOptions& options, ColorFamily family, unsigned threads) {
  const unsigned level = options.Mode % 10000;
  const ColorMode raw(RGBA, pb * 2);
  std::vector<ColorMode> result;
  const auto add = [](std::vector<ColorMode>* modes, const ColorMode& mode) {
    if (!std::count(modes->begin(), modes->end(), mode)) modes->push_back(mode);
  };
  Bytes atlas;
  unsigned w, h;
  if (!BuildAtlas(images, pb, &atlas, &w, &h)) {
    std::vector<PixelRange> ranges;
    for (const Frame& image : images) ranges.push_back({image.pixels.data(), (size_t)image.w * image.h});
    const ColorStats stats = GetColorStats(ranges, raw.depth);
    if (CanUsePalette(stats, family)) return {GetPaletteMode(stats)};
    for (bool allow_key : {false, true}) {
      result.push_back(GetDirectMode(stats, family, allow_key));
      result.back().depth = std::max(result.back().depth, 8u);
    }
    if (result[0] == result[1]) result.pop_back();
    return result;
  }

  /* Returns the mode that leads to the smallest atlas. */
  const auto find_best = [&](const std::vector<ColorMode>& modes) {
    if (modes.size() == 1) return modes[0];
    std::vector<size_t> sizes(modes.size());
    RunJobs(modes.size(), threads, [&](size_t i) {
      const ColorMode& mode = modes[i];
      Bytes pixels(h * mode.RowBytes(w)), colors;
      Convert(atlas.data(), raw, pixels.data(), mode, w, h);
      AppendColors(&colors, mode);
      sizes[i] = colors.size() + ImageEncoder().GetSize(pixels.data(), mode.RowBytes(w), h, mode.PixelBytes(), FILTER_INCREMENTAL);
    });
    return modes[std::min_element(sizes.begin(), sizes.end()) - sizes.begin()];
  };

  /* How large an image has to be for a palette to pay off cannot be told from the number of
     colors. */
  const ColorStats stats = GetColorStats({{atlas.data(), (size_t)w * h}}, raw.depth);
  std::vector<ColorMode> modes;
  for (unsigned factor : {6, 3, 2}) add(&modes, GetSimpleMode(stats, w, h, factor, family));
  ColorMode simple = find_best(modes);
  if (simple.type == PALETTE) {
    if (stats.numcolors > 1) {
      Bytes indexes((size_t)w * h);
      ColorMode wide(simple);
      wide.depth = 8;
      Convert(atlas.data(), raw, indexes.data(), wide, w, h);
      const PaletteStats palette(wide, indexes.data(), w, h);
      const unsigned count = options.palette_sort ? options.palette_sort : level >= 4 ? 3 : 1;
      std::vector<unsigned> numbers;
      for (unsigned i = 0; i < kNumVariedOrders && numbers.size() < count; i++) {
        if (stats.transparent || !VariedOrderNeedsAlpha(i)) numbers.push_back(i);
      }
      std::vector<ColorMode> sorted(numbers.size(), ColorMode(PALETTE, simple.depth));
      RunJobs(sorted.size(), threads, [&](size_t i) {
        for (unsigned char color : MakeVariedOrder(palette, numbers[i], 1)) {
          sorted[i].palette.insert(sorted[i].palette.end(), palette.color(color), palette.color(color) + 4);
        }
      });
      modes = {simple};
      for (const ColorMode& mode : sorted) add(&modes, mode);
      simple = find_best(modes);
    }
    if (simple.depth < 8) {
      ColorMode wide(simple);
      wide.depth = 8;
      simple = find_best({simple, wide});
    }
  }
  result.push_back(simple);

  ModeSearch search;
  search.family = family;
  search.orders = std::max(level >= 8 ? 16u : 8u, options.palette_sort);
  search.threads = threads;
  modes.clear();
  for (const RankedMode& ranked : RankColorModes({atlas.data(), raw}, w, h, search)) {
    if (modes.size() < std::max(4u, options.palette_sort)) add(&modes, ranked.mode);
  }
  add(&modes, simple);
  if (!IsExhaustive(options)) return {find_best(modes)};
  add(&result, find_best(modes));
  return result;
}

// ---------------------------------------------------------------------------
// Encoding
// ---------------------------------------------------------------------------

/* The filter strategies to try for each frame, like those for a still image. */
std::vector<FilterStrategy> GetStrategies(const ECTOptions& options) {
  const unsigned level = options.Mode % 10000;
  if (options.Reuse) return {FILTER_GIVEN};
  std::vector<FilterStrategy> strategies;
  if (options.Allfilters) strategies = GetAllStrategies(options, level < 7 ? FILTER_EXACT : FILTER_EXACT_ROWS);
  if (options.Allfiltersbrute || options.Genetic) strategies.push_back(FILTER_GENETIC);
  if (!strategies.empty()) return strategies;
  if (options.Allfilterscheap) return {FILTER_ALL_INCREMENTAL};
  /* Brute force only looks at a few rows at a time, which is a poor estimate for frames
     with many transparent pixels. The strategy of the lower levels is tried as well, so
     that a higher level does not give a larger file. From level 7 on this gains more than
     the higher zopfli effort of the next level, which takes as long. */
  if (level >= 7) return {FILTER_DEFAULT, FILTER_EXACT_ROWS, FILTER_ALL_INCREMENTAL};
  if (level >= 3) return {FILTER_ALL_INCREMENTAL};
  return {FILTER_INCREMENTAL};
}

/* How the threads are shared by n images that are encoded at the same time. */
struct ThreadPlan {
  ThreadPlan(const ECTOptions& o, size_t n, unsigned threads) : options(o), images(std::min<size_t>(threads, n)), per_image(threads) {
    if (images < 2) return;
    /* These use all threads already. */
    options.DeflateMultithreading = 0;
    per_image = 1;
  }

  ECTOptions options;
  unsigned images;
  unsigned per_image;
};

/* Encodes an image with every strategy and returns the smallest result. The pixels are in
   the mode from. types are the filter types for FILTER_GIVEN. */
Bytes EncodeFrame(const Bytes& pixels, const ColorMode& from, const Header& header, const ThreadPlan& plan, bool clean, const Bytes& types) {
  Bytes best;
  std::vector<Bytes> known;
  for (const FilterStrategy strategy : GetStrategies(plan.options)) {
    EncoderSettings settings = GetEncoderSettings(plan.options, strategy, plan.per_image);
    settings.filter.types = types.data();
    Bytes population;
    if (strategy == FILTER_GENETIC) {
      population.resize((size_t)header.h * settings.filter.genetic.population);
      RandomFilters(population.data(), population.size());
      settings.filter.types = population.data();
    }
    Bytes filtered = FilterPixels(pixels.data(), from, header, settings.filter, clean);
    if (std::count(known.begin(), known.end(), filtered)) continue;
    const Bytes deflated = settings.deflate(&filtered);
    Bytes idat = MakeZlib(deflated, filtered.data(), filtered.size());
    known.push_back(std::move(filtered));
    if (best.empty() || idat.size() < best.size()) best.swap(idat);
  }
  return best;
}

// ---------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------

/* Writes an animation with new images, in the order of GetImages(). The rest comes from a. */
Bytes WriteAnimation(const Animation& a, const ColorMode& mode, const std::vector<Frame>& images, bool strip) {
  Header header(a.header);
  header.mode = mode;
  header.interlaced = false;
  /* A default image that is not part of the animation comes before the first fcTL.
     Otherwise it is frame 0 and comes after it. */
  const Bytes file = MakeFile(header, a.default_in_anim ? images[0].idat : images.back().idat);
  const size_t numframes = images.size() - !a.default_in_anim;

  Metadata chunks;
  Bytes data;
  Append32(&data, numframes);
  Append32(&data, a.num_plays);
  chunks.lists[0].push_back(StoredChunk("acTL", data));
  for (int position = 0; position < 3 && !strip; position++) {
    /* The frames come first after IDAT. */
    Metadata::List& list = chunks.lists[position];
    const Metadata::List& from = a.metadata.lists[position];
    const Metadata::List& mode_from = a.mode_metadata.lists[position];
    list.insert(list.end(), from.begin(), from.end());
    /* These come after PLTE, and depend on the color mode. */
    if (mode == a.header.mode) chunks.lists[std::max(position, 1)].insert(chunks.lists[std::max(position, 1)].end(), mode_from.begin(), mode_from.end());
  }
  Metadata::List frame_chunks;
  unsigned sequence = 0;
  for (size_t k = 0; k < numframes; k++) {
    const Frame& f = images[k];
    data.clear();
    for (unsigned value : {sequence++, f.w, f.h, f.x, f.y, f.delay_num << 16 | f.delay_den}) Append32(&data, value);
    data.push_back(f.dispose_op);
    data.push_back(f.blend_op);
    const StoredChunk control("fcTL", data);
    if (!k && a.default_in_anim) {
      chunks.lists[1].push_back(control);
      continue;
    }
    frame_chunks.push_back(control);
    data.clear();
    Append32(&data, sequence++);
    data.insert(data.end(), f.idat.begin(), f.idat.end());
    frame_chunks.push_back(StoredChunk("fdAT", data));
  }
  chunks.lists[2].insert(chunks.lists[2].begin(), frame_chunks.begin(), frame_chunks.end());
  return chunks.AddTo(file);
}

// ---------------------------------------------------------------------------
// Conservative rewrite: same frames, new streams
// ---------------------------------------------------------------------------

/* The frames, and the default image after them if it is not one of them. */
std::vector<Frame> GetImages(const Animation& a) {
  std::vector<Frame> images(a.frames);
  if (!a.default_in_anim) images.push_back({a.header.w, a.header.h, 0, 0, 0, 0, 0, 0, a.still, {}});
  return images;
}

/* True if both animations have the same frames, sample for sample. */
bool SameFrames(const Animation& a, const Animation& b, unsigned threads) {
  if (a.header.w != b.header.w || a.header.h != b.header.h || a.header.mode != b.header.mode || a.num_plays != b.num_plays ||
      a.default_in_anim != b.default_in_anim || a.frames.size() != b.frames.size()) {
    return false;
  }
  const std::vector<Frame> before = GetImages(a), after = GetImages(b);
  Bytes same(before.size());
  RunJobs(before.size(), threads, [&](size_t k) {
    const Frame& f = before[k];
    const Frame& g = after[k];
    if (f.w != g.w || f.h != g.h || f.x != g.x || f.y != g.y || f.delay_num != g.delay_num ||
        f.delay_den != g.delay_den || f.dispose_op != g.dispose_op || f.blend_op != g.blend_op) {
      return;
    }
    Bytes old_pixels, new_pixels;
    same[k] = !DecodeImage(FrameHeader(a, f.w, f.h), f.idat, &old_pixels) &&
              !DecodeImage(FrameHeader(b, g.w, g.h), g.idat, &new_pixels) && old_pixels == new_pixels;
  });
  return !std::count(same.begin(), same.end(), 0);
}

/* Keeps the area, delay, blend op, dispose op and samples of every frame and only encodes
   their data again. Used for --reuse, and if DeriveFrames() fails, for example because of
   partial alpha, or its result does not match the original. Returns nothing if there is an
   error. */
Bytes RewriteFrames(const Animation& a, const ECTOptions& options, unsigned threads) {
  std::vector<Frame> images = GetImages(a);
  const ThreadPlan plan(options, images.size(), threads);
  Bytes ok(images.size());
  RunJobs(images.size(), plan.images, [&](size_t k) {
    Frame& f = images[k];
    Header header = FrameHeader(a, f.w, f.h);
    Bytes pixels, types;
    if (DecodeImage(header, f.idat, &pixels, &types)) return;
    ok[k] = 1;
    header.interlaced = false;
    Bytes idat = EncodeFrame(pixels, header.mode, header, plan, false, types);
    /* Keep the original stream if the new one is not smaller. That is not possible for
       interlaced ones, as the result is not interlaced. */
    if (idat.size() < f.idat.size() || a.header.interlaced) f.idat.swap(idat);
  });
  if (std::count(ok.begin(), ok.end(), 0)) return {};
  return WriteAnimation(a, a.header.mode, images, options.strip);
}

// ---------------------------------------------------------------------------
// New frames
// ---------------------------------------------------------------------------

/* Builds the animation from new frames. Returns nothing if this is not possible. */
Bytes RebuildFrames(const Animation& a, const ECTOptions& options, unsigned threads) {
  /* Without --strict, the color of fully transparent pixels does not matter. */
  const bool zero_hidden = !options.Strict;
  const unsigned pb = PixelBytes(a);
  std::vector<Frame> images;
  Bytes after_last, still;
  if (!DeriveFrames(a, zero_hidden, &images, &after_last)) return {};
  if (!a.default_in_anim) {
    if (!DecodeFrame(a, a.header.w, a.header.h, a.still, pb, &still)) return {};
    if (zero_hidden) ZeroHiddenRGB(still.data(), a.CanvasPixels(), pb);
    images.push_back({a.header.w, a.header.h, 0, 0, 0, 0, 0, 0, {}, still});
  }

  Bytes result;
  for (const ColorMode& mode : ChooseColorModes(images, pb, options, GetColorFamily(a.metadata, a.header.mode.type), threads)) {
    const ThreadPlan plan(options, images.size(), threads);
    RunJobs(images.size(), plan.images, [&](size_t k) {
      Frame& f = images[k];
      Header header = FrameHeader(a, f.w, f.h);
      header.mode = mode;
      header.interlaced = false;
      f.idat = EncodeFrame(f.pixels, ColorMode(RGBA, pb * 2), header, plan, zero_hidden, {});
    });
    Bytes file = WriteAnimation(a, mode, images, options.strip);
    if (result.empty() || file.size() < result.size()) result.swap(file);
  }

  /* Decode the new animation and compare it with the original. The second comparison is for a
     viewer that does not clear the canvas between loops, which the specification leaves open.
     Both use the sample size of the original, as a 16-bit animation can become an 8-bit one,
     but not the other way around. */
  Animation b;
  Bytes new_after_last;
  if (!ReadAnimation(result, &b) || b.header.w != a.header.w || b.header.h != a.header.h || b.num_plays != a.num_plays ||
      b.default_in_anim != a.default_in_anim || !SameAnimation(a, {}, b, {}, zero_hidden, pb, &new_after_last) ||
      !SameAnimation(a, after_last, b, new_after_last, zero_hidden, pb)) {
    return {};
  }
  if (!a.default_in_anim) {
    Bytes new_still;
    if (!DecodeFrame(b, b.header.w, b.header.h, b.still, pb, &new_still)) return {};
    if (zero_hidden) ZeroHiddenRGB(new_still.data(), b.CanvasPixels(), pb);
    if (new_still != still) return {};
  }
  return result;
}

}  // namespace

AnimationResult OptimizeAnimation(const char* name, const Bytes& png, const ECTOptions& options, unsigned threads, Bytes* result) {
  Animation a;
  if (!HasChunk(png, "acTL") || !ReadAnimation(png, &a)) return NOT_ANIMATED;
  if (!options.strip) OptimizeMetadata(&a.metadata, options);

  /* --reuse asks for keeping the frames. */
  if (!options.Reuse) *result = RebuildFrames(a, options, threads);
  if (options.Reuse || result->empty()) {
    *result = RewriteFrames(a, options, threads);
    Animation b;
    if (result->empty() || !ReadAnimation(*result, &b) || !SameFrames(a, b, threads)) {
      fprintf(stderr, "%s: the frames could not be decoded or encoded, so the file stays as it is\n", name);
      return ANIMATION_ERROR;
    }
  }
  if (result->size() >= png.size()) *result = png;
  return ANIMATION_OPTIMIZED;
}

}  // namespace png
