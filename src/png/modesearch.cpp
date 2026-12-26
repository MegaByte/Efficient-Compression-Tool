//
//  modesearch.cpp
//  Efficient Compression Tool
//

#include "modesearch.h"

#include <algorithm>
#include <cstdint>

#include "imagescore.h"
#include "paletteorder.h"
#include "../parallel.h"

namespace png {

namespace {

struct Candidate {
  ColorMode mode;
  bool measure[2];   // whether to try it without and with filters
  size_t sizes[2];
};

/* The size of the PLTE and tRNS chunks. */
size_t Overhead(const ColorMode& mode) {
  if (mode.type != PALETTE) return mode.has_key ? 12 + mode.Channels() * 2 : 0;
  size_t alpha = mode.NumColors();
  while (alpha && mode.palette[alpha * 4 - 1] == 255) alpha--;
  return 12 + mode.NumColors() * 3 + (alpha ? 12 + alpha : 0);
}

/* Compares color modes for one image. */
class Ranking {
 public:
  Ranking(const Pixels& pixels, unsigned w, unsigned h, const ModeSearch& search)
      : pixels_(pixels), indexed_(pixels), w_(w), h_(h), search_(search) {
    const size_t rows = std::max<size_t>(search.maxpixels / w_ / kMaxBands, 8);
    if (w_ * h_ > search.maxpixels && rows * kMaxBands < h_) {
      bands_ = kMaxBands;
      bandrows_ = rows;
    } else {
      bandrows_ = h_;
    }
  }

  std::vector<RankedMode> Run();

 private:
  void Add(const ColorMode& mode, bool unfiltered, bool filtered) {
    candidates_.push_back({mode, {unfiltered, filtered}, {SIZE_MAX, SIZE_MAX}});
  }
  void AddPalettes(const ColorStats& stats, bool gray);
  void Measure();
  /* The first row of a band. The first band is at the top of the image and the last one at the bottom. */
  size_t GetStart(size_t band) const { return bands_ > 1 ? (h_ - bandrows_) * band / (bands_ - 1) : 0; }
  Bytes GetRows(const ColorMode& mode) const;

  static const size_t kMaxBands = 8;

  const Pixels pixels_;
  Pixels indexed_;  // with the palette before it is sorted, if there can be one
  const size_t w_, h_;
  const ModeSearch& search_;
  size_t bands_ = 1;  // the parts of the image that are compressed
  size_t bandrows_;   // the number of rows of each
  Bytes indexes_;  // of indexed_, if pixels_ does not have the same
  std::vector<Candidate> candidates_;
  size_t measured_ = 0;  // how many of the candidates have been measured
};

/* Returns the rows of the image in this color mode. */
Bytes Ranking::GetRows(const ColorMode& mode) const {
  const size_t rowbytes = mode.RowBytes(w_);
  Bytes rows(rowbytes * bandrows_ * bands_);
  for (size_t i = 0; i < bands_; i++) {
    Convert(indexed_.data + GetStart(i) * indexed_.mode.RowBytes(w_), indexed_.mode, &rows[i * bandrows_ * rowbytes], mode, w_, bandrows_);
  }
  return rows;
}

void Ranking::Measure() {
  RunJobs(candidates_.size() - measured_, search_.threads, [&](size_t k) {
    Candidate& c = candidates_[measured_ + k];
    const Bytes rows = GetRows(c.mode);
    const size_t h = bandrows_ * bands_;
    ImageScorer scorer;
    for (int i = 0; i < 2; i++) {
      if (!c.measure[i]) continue;
      c.sizes[i] = Overhead(c.mode) + scorer.Score(rows.data(), c.mode.RowBytes(w_), h, c.mode.PixelBytes(), i ? FILTER_SUM : FILTER_NONE) * h_ / h;
    }
  });
  measured_ = candidates_.size();
}

void Ranking::AddPalettes(const ColorStats& stats, bool gray) {
  const Bytes& colors = stats.palette;
  const unsigned packed = GetPaletteMode(stats).depth;

  const std::vector<Order> orders = MakeOrders(PaletteStats(indexed_.mode, indexed_.data, w_, h_), search_.orders, gray);
  const auto add = [&](const Order& order, unsigned depth, bool unfiltered, bool filtered) {
    ColorMode mode(PALETTE, depth);
    for (unsigned char i : order) mode.palette.insert(mode.palette.end(), &colors[i * 4], &colors[i * 4] + 4);
    Add(mode, unfiltered, filtered);
  };

  /* Which bit depth is best and whether filters help hardly depend on the order, so
     the first one shows what to try with the others. */
  const size_t first = candidates_.size();
  add(orders[0], 8, true, true);
  if (packed < 8) add(orders[0], packed, true, true);
  Measure();
  size_t smallest = SIZE_MAX;
  for (const Candidate& c : candidates_) smallest = std::min({smallest, c.sizes[0], c.sizes[1]});
  const size_t last = candidates_.size();
  for (size_t k = first; k < last; k++) {
    /* The order matters less without filters, as deflate finds the same matches. */
    const unsigned depth = candidates_[k].mode.depth;
    const bool unfiltered = candidates_[k].sizes[0] <= smallest + smallest / 100 * 3;
    const bool filtered = candidates_[k].sizes[1] <= smallest + smallest / 10;
    if (!unfiltered && !filtered) continue;
    for (size_t i = 1; i < orders.size(); i++) add(orders[i], depth, unfiltered, filtered);
    if (search_.known && search_.known->depth == depth) Add(*search_.known, unfiltered, filtered);
  }
  Measure();
}

std::vector<RankedMode> Ranking::Run() {
  if (search_.fixed) {
    Add(*search_.fixed, true, true);
  } else {
    const ColorStats stats = GetColorStats(pixels_, w_ * h_);
    if (search_.stats) *search_.stats = stats;
    const bool gray = !stats.colored && search_.family != NOT_GRAY;
    const bool palette = CanUsePalette(stats, search_.family);
    if (palette) {
      ColorMode mode = GetPaletteMode(stats);
      mode.depth = 8;
      if (pixels_.mode != mode) {
        indexes_.resize(w_ * h_);
        Convert(pixels_.data, pixels_.mode, indexes_.data(), mode, w_, h_);
        indexed_ = {indexes_.data(), mode};
      }
    }
    /* A palette is always better for large images with few colors. */
    const bool small = w_ * h_ < 100000;
    if (!palette || gray || (search_.colorpixels ? w_ * h_ < stats.numcolors * search_.colorpixels : small)) {
      Add(GetDirectMode(stats, search_.family, true), true, true);
      if (stats.has_key && small) Add(GetDirectMode(stats, search_.family, false), true, true);
    }
    if (palette) AddPalettes(stats, gray);
  }
  Measure();
  if (search_.indexes) search_.indexes->swap(indexes_);
  std::vector<RankedMode> result;
  for (const Candidate& c : candidates_) {
    for (int i = 0; i < 2; i++) {
      if (c.sizes[i] != SIZE_MAX) result.push_back({c.mode, i != 0, c.sizes[i]});
    }
  }
  std::stable_sort(result.begin(), result.end(), [](const RankedMode& a, const RankedMode& b) {return a.size < b.size;});
  return result;
}

}  // namespace

bool CanUsePalette(const ColorStats& stats, ColorFamily family) {
  return stats.depth <= 8 && stats.numcolors <= 256 && family != ONLY_GRAY;
}

ColorMode GetPaletteMode(const ColorStats& stats) {
  const size_t n = stats.numcolors;
  ColorMode mode(PALETTE, n <= 2 ? 1 : n <= 4 ? 2 : n <= 16 ? 4 : 8);
  mode.palette = stats.palette;
  return mode;
}

ColorMode GetDirectMode(const ColorStats& stats, ColorFamily family, bool use_key) {
  const bool gray = !stats.colored && family != NOT_GRAY;
  const bool key = stats.has_key && use_key;
  const bool alpha = stats.transparent && !key;
  ColorMode mode(gray ? alpha ? GRAY_ALPHA : GRAY : alpha ? RGBA : RGB, gray && !alpha ? stats.depth : std::max(stats.depth, 8u));
  mode.has_key = key;
  for (int k = 0; k < 3 && key; k++) mode.key[k] = stats.key[k] & ((1u << mode.depth) - 1);
  return mode;
}

ColorMode GetSimpleMode(const ColorStats& stats, size_t w, size_t h, unsigned factor, ColorFamily family) {
  const size_t pixels = w * h;
  const bool gray = !stats.colored && family != NOT_GRAY;
  /* A few pixels do not justify a tRNS chunk. */
  const ColorMode direct = GetDirectMode(stats, family, pixels > 49);
  if (!CanUsePalette(stats, family) || 8 + stats.numcolors * 4 > pixels / factor) return direct;
  const ColorMode palette = GetPaletteMode(stats);
  /* Shades of gray do not need a palette if they are as short. Only for large white images, the
     palette is better, as the value for white is 0. */
  const bool white = gray && stats.numcolors == 1 && stats.palette[0] == 255 && w > 20 && h > 20 &&
                     ((w > 225 && h > 225) || pixels > 75000 || (w > 250 && pixels > 40000));
  return gray && direct.type == GRAY && direct.depth <= palette.depth && !white ? direct : palette;
}

std::vector<RankedMode> RankColorModes(const Pixels& pixels, unsigned w, unsigned h, const ModeSearch& search) {
  return Ranking(pixels, w, h, search).Run();
}

}  // namespace png
