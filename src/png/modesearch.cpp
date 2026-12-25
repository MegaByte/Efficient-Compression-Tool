//
//  modesearch.cpp
//  Efficient Compression Tool
//
//  The order of a palette decides which numbers stand for the pixels. If colors that
//  are often next to each other get similar numbers, filters leave small values. No
//  single method finds the best order for all images, so this makes one with each of
//  many simple methods and compares them with a fast compressor.
//

#include "modesearch.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <numeric>
#include <utility>

#include "imagescore.h"
#include "../parallel.h"

namespace png {

namespace {

typedef std::vector<unsigned char> Order;  // the old index for each new one

/* What the methods need to know about the image. */
struct PaletteStats {
  size_t n;
  const unsigned char* palette;  // RGBA
  std::vector<uint32_t> count;   // how often each color occurs
  /* How often two colors are adjacent, as a symmetric matrix. In the second one, diagonal
     neighbors count half as much as the others. */
  std::vector<uint32_t> adjacent, with_diagonal;

  const unsigned char* color(size_t i) const { return palette + i * 4; }
};

PaletteStats CountColors(const ColorMode& mode, const Bytes& indexes, size_t w, size_t h) {
  PaletteStats s;
  const size_t n = s.n = mode.NumColors();
  s.palette = mode.palette.data();
  s.count.resize(256);
  std::vector<uint32_t> straight(65536), diagonal(65536);
  for (size_t y = 0; y < h; y++) {
    const unsigned char* row = &indexes[y * w];
    for (size_t x = 0; x < w; x++) s.count[row[x]]++;
    for (size_t x = 1; x < w; x++) straight[row[x - 1] << 8 | row[x]]++;
    if (!y) continue;
    const unsigned char* above = row - w;
    for (size_t x = 0; x < w; x++) straight[above[x] << 8 | row[x]]++;
    for (size_t x = 1; x < w; x++) diagonal[above[x - 1] << 8 | row[x]]++;
  }
  s.adjacent.resize(n * n);
  s.with_diagonal.resize(n * n);
  for (size_t a = 0; a < n; a++) {
    for (size_t b = 0; b < n; b++) {
      if (a == b) continue;
      s.adjacent[a * n + b] = straight[a << 8 | b] + straight[b << 8 | a];
      s.with_diagonal[a * n + b] = 2 * s.adjacent[a * n + b] + diagonal[a << 8 | b] + diagonal[b << 8 | a];
    }
  }
  return s;
}

template <class Key> Order SortBy(const PaletteStats& s, Key key) {
  Order order(s.n);
  std::iota(order.begin(), order.end(), 0);
  std::stable_sort(order.begin(), order.end(), [&](unsigned char a, unsigned char b) {return key(a) < key(b);});
  return order;
}

double Luma(const unsigned char* c) { return 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2]; }

/* Sorts by the position on the line through the color space along which the colors differ
   the most. */
Order SortByPrincipalAxis(const PaletteStats& s) {
  double mean[3] = {0, 0, 0}, cov[3][3] = {{0}}, axis[3] = {1, 1, 1};
  for (size_t i = 0; i < s.n; i++) {
    for (int k = 0; k < 3; k++) mean[k] += (double)s.color(i)[k] / s.n;
  }
  for (size_t i = 0; i < s.n; i++) {
    for (int a = 0; a < 3; a++) {
      for (int b = 0; b < 3; b++) cov[a][b] += (s.color(i)[a] - mean[a]) * (s.color(i)[b] - mean[b]);
    }
  }
  for (int round = 0; round < 32; round++) {
    double next[3], length = 0;
    for (int a = 0; a < 3; a++) {
      next[a] = cov[a][0] * axis[0] + cov[a][1] * axis[1] + cov[a][2] * axis[2];
      length += next[a] * next[a];
    }
    if (length < 1e-18) break;
    for (int a = 0; a < 3; a++) axis[a] = next[a] / sqrt(length);
  }
  return SortBy(s, [&](unsigned char i) {
    const unsigned char* c = s.color(i);
    return c[0] * axis[0] + c[1] * axis[1] + c[2] * axis[2];
  });
}

/* Sorts by the bits of the channels, from the high ones to the low ones. */
Order SortByInterleavedBits(const PaletteStats& s) {
  return SortBy(s, [&](unsigned char i) {
    const unsigned char* c = s.color(i);
    unsigned key = 0;
    for (int bit = 7; bit >= 0; bit--) {
      for (int k = 0; k < 3; k++) key = key << 1 | (c[k] >> bit & 1);
    }
    return key;
  });
}

enum { CHAIN_COLOR = 0, CHAIN_COUNT = 1, CHAIN_ADJACENT = 2 };

/* Starts with one color and repeatedly appends the one with the smallest distance to the
   last. With CHAIN_COUNT, frequent colors are closer, and with CHAIN_ADJACENT those that
   are often adjacent. */
Order Chain(const PaletteStats& s, size_t start, int type) {
  std::vector<bool> used(s.n);
  Order order;
  for (size_t last = start;;) {
    used[last] = true;
    order.push_back((unsigned char)last);
    if (order.size() == s.n) return order;
    const unsigned char* c = s.color(last);
    double best = INFINITY;
    size_t next = 0;
    for (size_t i = 0; i < s.n; i++) {
      if (used[i]) continue;
      const unsigned char* d = s.color(i);
      double distance = 0;
      for (int k = 0; k < 4; k++) distance += (c[k] - d[k]) * (c[k] - d[k]);
      if (type & CHAIN_COUNT) distance /= (double)s.count[i] * s.count[i];
      if (type & CHAIN_ADJACENT) distance /= s.adjacent[last * s.n + i] + 0.1;
      if (distance < best) {
        best = distance;
        next = i;
      }
    }
    last = next;
  }
}

/* Starts with the two colors that are adjacent most often, and then repeatedly adds the
   one that is adjacent most often to one of the two ends, at that end (Zeng et al.). */
Order GrowBothEnds(const PaletteStats& s, const std::vector<uint32_t>& adjacent) {
  const size_t n = s.n, pair = std::max_element(adjacent.begin(), adjacent.end()) - adjacent.begin();
  if (!adjacent[pair]) return Chain(s, 0, CHAIN_COLOR);
  std::deque<unsigned char> order = {(unsigned char)(pair / n), (unsigned char)(pair % n)};
  std::vector<bool> used(n);
  used[pair / n] = used[pair % n] = true;
  while (order.size() < n) {
    size_t best = n;
    uint32_t most = 0;
    bool front = false;
    for (size_t i = 0; i < n; i++) {
      if (used[i]) continue;
      const uint32_t head = adjacent[i * n + order.front()], tail = adjacent[i * n + order.back()];
      if (best == n || std::max(head, tail) > most) {
        best = i;
        most = std::max(head, tail);
        front = head >= tail;
      }
    }
    used[best] = true;
    if (front) order.push_front((unsigned char)best);
    else order.push_back((unsigned char)best);
  }
  return Order(order.begin(), order.end());
}

/* Joins chains of colors at their ends, for the most often adjacent pairs first (Memon and
   Venkateswaran). */
Order JoinChains(const PaletteStats& s, const std::vector<uint32_t>& adjacent) {
  const size_t n = s.n;
  std::vector<std::pair<uint32_t, uint32_t> > pairs;
  for (size_t a = 0; a < n; a++) {
    for (size_t b = a + 1; b < n; b++) {
      if (adjacent[a * n + b]) pairs.push_back({adjacent[a * n + b], (uint32_t)(a << 8 | b)});
    }
  }
  std::stable_sort(pairs.begin(), pairs.end(), [](const std::pair<uint32_t, uint32_t>& a, const std::pair<uint32_t, uint32_t>& b) {
    return a.first > b.first;
  });
  std::vector<Order> chains(n);
  std::vector<size_t> chain(n);  // the chain that each color is in
  for (size_t i = 0; i < n; i++) {
    chains[i].push_back((unsigned char)i);
    chain[i] = i;
  }
  for (const std::pair<uint32_t, uint32_t>& pair : pairs) {
    const unsigned char a = pair.second >> 8, b = pair.second & 255;
    Order& first = chains[chain[a]];
    Order& second = chains[chain[b]];
    if (&first == &second || (first.front() != a && first.back() != a) || (second.front() != b && second.back() != b)) continue;
    if (first.back() != a) std::reverse(first.begin(), first.end());
    if (second.front() != b) std::reverse(second.begin(), second.end());
    first.insert(first.end(), second.begin(), second.end());
    for (unsigned char i : second) chain[i] = chain[a];
    second.clear();
  }
  Order order;
  for (const Order& c : chains) order.insert(order.end(), c.begin(), c.end());
  return order;
}

/* Returns up to count different orders, the ones that are the most likely to be good
   first. For gray images, that is the one by brightness. The others are sorted by how much
   each one adds to those before it, measured on 171 images. */
std::vector<Order> MakeOrders(const PaletteStats& s, size_t count, bool gray) {
  const auto brightness = [&](unsigned char i) {return Luma(s.color(i));};
  const auto rgb = [&](unsigned char i) {return s.color(i)[0] << 16 | s.color(i)[1] << 8 | s.color(i)[2];};
  const auto alpha_brightness = [&](unsigned char i) {return s.color(i)[3] * 256 + Luma(s.color(i));};
  const auto popularity = [&](unsigned char i) {return -(double)s.count[i];};
  const Order by_brightness = SortBy(s, brightness), by_rgb = SortBy(s, rgb), by_popularity = SortBy(s, popularity);
  const size_t common = by_popularity[0], rare = by_popularity[s.n - 1];
  const size_t dark = by_brightness[0], light = by_brightness[s.n - 1];
  bool transparent = false;
  for (size_t i = 0; i < s.n; i++) transparent |= s.color(i)[3] < 255;

  std::vector<Order> orders;
  const auto add = [&](const Order& order) {
    if (std::find(orders.begin(), orders.end(), order) == orders.end()) orders.push_back(order);
    if (transparent) {
      /* With these colors first, the tRNS chunk is as short as possible. */
      Order first(order);
      std::stable_partition(first.begin(), first.end(), [&](unsigned char i) {return s.color(i)[3] < 255;});
      if (std::find(orders.begin(), orders.end(), first) == orders.end()) orders.push_back(first);
    }
    return orders.size() < count;
  };
  const auto add_reverse = [&](const Order& order) {return add(Order(order.rbegin(), order.rend()));};

  if (!((!gray || add(by_brightness)) &&
        add(Chain(s, common, CHAIN_ADJACENT)) &&
        add(SortByPrincipalAxis(s)) &&
        add(JoinChains(s, s.adjacent)) &&
        add(Chain(s, light, CHAIN_ADJACENT)) &&
        add(SortBy(s, alpha_brightness)) &&
        add(Chain(s, dark, CHAIN_COLOR)) &&
        add(JoinChains(s, s.with_diagonal)) &&
        add(Chain(s, light, CHAIN_COLOR)) &&
        add_reverse(SortByPrincipalAxis(s)) &&
        add_reverse(JoinChains(s, s.adjacent)) &&
        add_reverse(Chain(s, common, CHAIN_ADJACENT)) &&
        add_reverse(by_rgb) &&
        add(Chain(s, common, CHAIN_COUNT | CHAIN_ADJACENT)) &&
        add(Chain(s, rare, CHAIN_ADJACENT)) &&
        add(Chain(s, by_rgb[s.n - 1], CHAIN_ADJACENT)) &&
        add(Chain(s, rare, CHAIN_COLOR)) &&
        add(GrowBothEnds(s, s.adjacent)) &&
        add(GrowBothEnds(s, s.with_diagonal)))) return orders;

  /* These are rarely the best ones. */
  Order appearance(s.n);
  std::iota(appearance.begin(), appearance.end(), 0);
  for (const Order& order : {appearance, by_rgb, by_brightness, by_popularity, SortByInterleavedBits(s)}) {
    if (!add(order) || !add_reverse(order)) return orders;
  }
  for (size_t start : {common, dark, light, rare, (size_t)by_rgb[0], (size_t)by_rgb[s.n - 1]}) {
    for (int type = CHAIN_COLOR; type <= (CHAIN_COUNT | CHAIN_ADJACENT); type++) {
      if (!add(Chain(s, start, type))) return orders;
    }
  }
  return orders;
}

struct Candidate {
  ColorMode mode;
  Order order;       // of the palette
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
  Ranking(const unsigned char* pixels, unsigned w, unsigned h, unsigned depth, const ModeSearch& search)
      : pixels_(pixels), w_(w), h_(h), raw_(RGBA, depth), search_(search) {}

  std::vector<RankedMode> Run();

 private:
  void Add(const ColorMode& mode, const Order& order, bool unfiltered, bool filtered) {
    candidates_.push_back({mode, order, {unfiltered, filtered}, {SIZE_MAX, SIZE_MAX}});
  }
  void AddPalettes(const ColorStats& stats, bool gray);
  void Measure();
  Bytes GetRows(const Candidate& c) const;

  const unsigned char* pixels_;
  const size_t w_, h_;
  const ColorMode raw_;
  const ModeSearch& search_;
  Bytes indexes_;  // for the palette before it is sorted
  std::vector<Candidate> candidates_;
  size_t measured_ = 0;  // how many of the candidates have been measured
};

/* Returns the rows of the image in this color mode. */
Bytes Ranking::GetRows(const Candidate& c) const {
  const size_t rowbytes = c.mode.RowBytes(w_);
  Bytes rows(rowbytes * h_);
  if (c.order.empty()) {
    Convert(pixels_, raw_, rows.data(), c.mode, w_, h_);
    return rows;
  }
  /* Faster than looking up the colors again. */
  unsigned char position[256] = {0};
  for (size_t i = 0; i < c.order.size(); i++) position[c.order[i]] = (unsigned char)i;
  const unsigned depth = c.mode.depth;
  for (size_t y = 0; y < h_; y++) {
    const unsigned char* in = &indexes_[y * w_];
    unsigned char* out = &rows[y * rowbytes];
    for (size_t x = 0; x < w_; x++) out[x * depth / 8] |= position[in[x]] << (8 - depth - x * depth % 8);
  }
  return rows;
}

void Ranking::Measure() {
  RunJobs(candidates_.size() - measured_, search_.threads, [&](size_t k) {
    Candidate& c = candidates_[measured_ + k];
    const Bytes rows = GetRows(c);
    ImageScorer scorer;
    for (int i = 0; i < 2; i++) {
      if (!c.measure[i]) continue;
      c.sizes[i] = Overhead(c.mode) + scorer.Score(rows.data(), c.mode.RowBytes(w_), h_, c.mode.PixelBytes(), i ? FILTER_SUM : FILTER_NONE);
    }
  });
  measured_ = candidates_.size();
}

void Ranking::AddPalettes(const ColorStats& stats, bool gray) {
  ColorMode palette = GetPaletteMode(stats);
  const Bytes& colors = stats.palette;
  const unsigned packed = palette.depth;
  palette.depth = 8;
  indexes_.resize(w_ * h_);
  Convert(pixels_, raw_, indexes_.data(), palette, w_, h_);

  const std::vector<Order> orders = MakeOrders(CountColors(palette, indexes_, w_, h_), search_.orders, gray);
  const auto add = [&](const Order& order, unsigned depth, bool unfiltered, bool filtered) {
    ColorMode mode(PALETTE, depth);
    for (unsigned char i : order) mode.palette.insert(mode.palette.end(), &colors[i * 4], &colors[i * 4] + 4);
    Add(mode, order, unfiltered, filtered);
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
  }
  Measure();
}

std::vector<RankedMode> Ranking::Run() {
  if (search_.fixed) {
    Add(*search_.fixed, Order(), true, true);
  } else {
    const ColorStats stats = GetColorStats({{pixels_, w_ * h_}}, raw_.depth);
    const bool gray = !stats.colored && search_.family != NOT_GRAY;
    const bool palette = CanUsePalette(stats, search_.family);
    /* A palette is always better for large images with few colors. */
    const bool small = w_ * h_ < 100000;
    if (!palette || gray || small) {
      Add(GetDirectMode(stats, search_.family, true), Order(), true, true);
      if (stats.has_key && small) Add(GetDirectMode(stats, search_.family, false), Order(), true, true);
    }
    if (palette) AddPalettes(stats, gray);
  }
  Measure();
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

std::vector<RankedMode> RankColorModes(const unsigned char* pixels, unsigned w, unsigned h, unsigned depth, const ModeSearch& search) {
  return Ranking(pixels, w, h, depth, search).Run();
}

}  // namespace png
