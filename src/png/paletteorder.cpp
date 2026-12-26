//
//  paletteorder.cpp
//  Efficient Compression Tool
//
//  The order of a palette decides which numbers stand for the pixels. If colors that
//  are often next to each other get similar numbers, filters leave small values. No
//  single method finds the best order for all images, so there are many simple ones.
//

#include "paletteorder.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <deque>
#include <numeric>
#include <utility>

#include "../parallel.h"
#include "../unaligned.h"
#include "imagescore.h"

namespace png {

namespace {

template <class Key> Order SortBy(const PaletteStats& s, Key key) {
  Order order(s.n);
  std::iota(order.begin(), order.end(), 0);
  std::stable_sort(order.begin(), order.end(), [&](unsigned char a, unsigned char b) {return key(a) < key(b);});
  return order;
}

double Luma(const unsigned char* c) { return 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2]; }

unsigned GetRGB(const unsigned char* c) { return c[0] << 16 | c[1] << 8 | c[2]; }

/* The bits of the channels, from the high ones to the low ones. */
unsigned InterleaveBits(const unsigned char* c) {
  unsigned bits = 0;
  for (int bit = 7; bit >= 0; bit--) {
    for (int k = 0; k < 3; k++) bits = bits << 1 | (c[k] >> bit & 1);
  }
  return bits;
}

/* The square of the distance in RGB. Other color spaces give nearly the same results. */
double GetDistance(const unsigned char* a, const unsigned char* b) {
  double distance = 0;
  for (int k = 0; k < 3; k++) distance += (a[k] - b[k]) * (a[k] - b[k]);
  return distance;
}

/* Sorts by the position on the line through the color space along which the colors differ
   the most. */
Order SortByPrincipalAxis(const PaletteStats& s) {
  double mean[3] = {0, 0, 0}, cov[3][3] = {{0}}, axis[3] = {1, 1, 1};
  for (size_t i = 0; i < s.n; i++) {
    for (int k = 0; k < 3; k++) mean[k] += s.color(i)[k];
  }
  for (double& m : mean) m /= s.n;
  for (size_t i = 0; i < s.n; i++) {
    const unsigned char* c = s.color(i);
    const double d[3] = {c[0] - mean[0], c[1] - mean[1], c[2] - mean[2]};
    for (int a = 0; a < 3; a++) {
      for (int b = 0; b < 3; b++) cov[a][b] += d[a] * d[b];
    }
  }
  for (int round = 0; round < 32; round++) {
    double next[3] = {0, 0, 0};
    for (int a = 0; a < 3; a++) {
      for (int b = 0; b < 3; b++) next[a] += cov[a][b] * axis[b];
    }
    const double length = std::sqrt(next[0] * next[0] + next[1] * next[1] + next[2] * next[2]);
    if (length < 1e-9) break;
    for (int a = 0; a < 3; a++) axis[a] = next[a] / length;
  }
  std::vector<double> positions(s.n);
  for (size_t i = 0; i < s.n; i++) {
    const unsigned char* c = s.color(i);
    positions[i] = (c[0] - mean[0]) * axis[0] + (c[1] - mean[1]) * axis[1] + (c[2] - mean[2]) * axis[2];
  }
  return SortBy(s, [&](unsigned char i) {return positions[i];});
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
      double distance = GetDistance(c, d) + (c[3] - d[3]) * (c[3] - d[3]);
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
  if (!adjacent[pair]) return SortBy(s, [](unsigned char) {return 0;});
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
  const int n = s.n;
  typedef std::pair<uint32_t, std::pair<int, int> > Pair;
  std::vector<Pair> pairs;
  for (int a = 0; a < n; a++) {
    for (int b = a + 1; b < n; b++) {
      if (adjacent[a * n + b]) pairs.push_back({adjacent[a * n + b], {a, b}});
    }
  }
  std::sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) {return a.first > b.first;});
  std::vector<std::vector<int> > neighbors(n);  // in the chains
  std::vector<int> chain(n);  // the number of the chain that each color is in
  std::iota(chain.begin(), chain.end(), 0);
  for (const Pair& pair : pairs) {
    const int a = pair.second.first, b = pair.second.second;
    if (neighbors[a].size() > 1 || neighbors[b].size() > 1 || chain[a] == chain[b]) continue;
    neighbors[a].push_back(b);
    neighbors[b].push_back(a);
    const int from = chain[b], to = chain[a];
    std::replace(chain.begin(), chain.end(), from, to);
  }
  Order order;
  std::vector<bool> used(n);
  for (int start = 0; start < n; start++) {
    if (used[start] || neighbors[start].size() > 1) continue;
    for (int i = start; i >= 0;) {
      used[i] = true;
      order.push_back((unsigned char)i);
      int next = -1;
      for (int neighbor : neighbors[i]) {
        if (!used[neighbor]) next = neighbor;
      }
      i = next;
    }
  }
  return order;
}

/* Repeatedly adds the color that is adjacent most often to the ones already placed, where recent
   ones count more. This is only good as a start for a genetic search. */
Order GrowByRecency(const PaletteStats& s) {
  const size_t n = s.n;
  std::vector<uint64_t> scores(n);
  for (size_t i = 0; i < n; i++) scores[i] = std::accumulate(&s.adjacent[i * n], &s.adjacent[i * n] + n, (uint64_t)0);
  size_t next = std::max_element(scores.begin(), scores.end()) - scores.begin();
  std::fill(scores.begin(), scores.end(), 0);
  std::vector<bool> used(n);
  Order order;
  for (;;) {
    used[next] = true;
    order.push_back((unsigned char)next);
    if (order.size() == n) return order;
    for (size_t i = 0; i < n; i++) scores[i] += (uint64_t)s.adjacent[i * n + next] * order.size();
    next = n;
    for (size_t i = 0; i < n; i++) {
      if (!used[i] && (next == n || scores[i] > scores[next])) next = i;
    }
  }
}

/* A variant of Chain() for the genetic search. */
Order SimpleChain(const PaletteStats& s, int type) {
  std::vector<bool> used(s.n);
  Order order;
  for (size_t last = 0;;) {
    used[last] = true;
    order.push_back((unsigned char)last);
    if (order.size() == s.n) return order;
    double best = -1;
    size_t next = 0;
    for (size_t i = 0; i < s.n; i++) {
      if (used[i]) continue;
      double distance = GetDistance(s.color(last), s.color(i));
      if (type & CHAIN_COUNT) distance /= s.count[i] + 1.0;
      if (type & CHAIN_ADJACENT) distance /= s.adjacent[last * s.n + i] + 1.0;
      if (best < 0 || distance < best) {
        best = distance;
        next = i;
      }
    }
    last = next;
  }
}

/* A genetic search for the order with the smallest size after filtering and a fast deflate. It
   starts with the results of the other methods, so it is at least as good as those. */
class GeneticOrderSearch {
 public:
  GeneticOrderSearch(const PaletteStats& stats, unsigned threads) : s_(stats), n_(stats.n), threads_(threads) {}
  Order Run();

 private:
  typedef std::vector<int> Genome;

  unsigned Random() {
    state_ ^= state_ << 13;
    state_ ^= state_ >> 7;
    state_ ^= state_ << 17;
    return state_ >> 32;
  }
  template <class Key> void AddSorted(Key key);
  void Add(const Order& order) { population_.push_back(Genome(order.begin(), order.end())); }
  void AddInitial();
  size_t GetSize(const Genome& genome) const;
  void GetSizes(size_t first);
  Genome MakeChild();

  const PaletteStats& s_;
  const int n_;
  const unsigned threads_;
  uint64_t state_ = 0x9e3779b97f4a7c15u;
  std::vector<Genome> population_;
  std::vector<size_t> sizes_;
};

template <class Key> void GeneticOrderSearch::AddSorted(Key key) {
  std::vector<uint64_t> keys(n_);
  for (int i = 0; i < n_; i++) keys[i] = key(i);
  Genome genome(n_);
  std::iota(genome.begin(), genome.end(), 0);
  std::sort(genome.begin(), genome.end(), [&](int a, int b) {return keys[a] < keys[b];});
  population_.push_back(genome);
}

void GeneticOrderSearch::AddInitial() {
  const PaletteStats& s = s_;
  Genome identity(n_);
  std::iota(identity.begin(), identity.end(), 0);
  population_.push_back(identity);
  AddSorted([&](int i) {return s.color(i)[0] * 2 + s.color(i)[1] * 3 + s.color(i)[2];});
  AddSorted([&](int i) {return GetRGB(s.color(i));});
  AddSorted([&](int i) {return (uint64_t)s.color(i)[3] << 24 | s.color(i)[2] << 16 | s.color(i)[1] << 8 | s.color(i)[0];});
  AddSorted([&](int i) {return (uint64_t)(Luma(s.color(i)) * 1000);});
  Add(SortByPrincipalAxis(s));
  Add(SimpleChain(s, CHAIN_COUNT));
  Add(GrowBothEnds(s, s.adjacent));
  Add(JoinChains(s, s.adjacent));
  Add(GrowByRecency(s));
  Add(SimpleChain(s, CHAIN_ADJACENT));
  Add(SimpleChain(s, CHAIN_COUNT | CHAIN_ADJACENT));
  AddSorted([&](int i) {return InterleaveBits(s.color(i));});
  AddSorted([&](int i) {return ~(uint64_t)s.count[i];});
  AddSorted([&](int i) {return InterleaveBits(s.color(i));});
  /* The lightness in CIE Lab. */
  AddSorted([&](int i) {
    const unsigned char* c = s.color(i);
    const double y = (0.2126729 * c[0] + 0.7151522 * c[1] + 0.0721750 * c[2]) / 255.0;
    const double f = y > 216. / 24389. ? std::pow(y, 1. / 3.) : (24389. / 27. * y + 16.) / 116.;
    return (uint64_t)((116. * f - 16.) * 1000.);
  });
  Add(SimpleChain(s, CHAIN_COLOR));
  Add(GrowBothEnds(s, s.with_diagonal));
  Add(JoinChains(s, s.with_diagonal));
  for (int i = 0; i < 4; i++) {
    Genome genome(identity);
    for (int k = n_ - 1; k > 0; k--) std::swap(genome[k], genome[Random() % (k + 1)]);
    population_.push_back(genome);
  }
}

size_t GeneticOrderSearch::GetSize(const Genome& genome) const {
  unsigned char positions[256] = {0};
  for (int i = 0; i < n_; i++) positions[genome[i]] = i;
  Bytes image(s_.w * s_.h);
  for (size_t i = 0; i < image.size(); i++) image[i] = positions[s_.indexes[i]];
  return ImageEncoder().GetSize(image.data(), s_.w, s_.h, 1, FILTER_SUM_SIGNED);
}

/* Calculates the sizes from this individual on. */
void GeneticOrderSearch::GetSizes(size_t first) {
  sizes_.resize(population_.size());
  RunJobs(population_.size() - first, threads_, [&](size_t i) {sizes_[first + i] = GetSize(population_[first + i]);});
}

GeneticOrderSearch::Genome GeneticOrderSearch::MakeChild() {
  const auto select = [&]() -> const Genome& {
    const unsigned a = Random() % population_.size(), b = Random() % population_.size();
    return population_[sizes_[a] < sizes_[b] ? a : b];
  };
  const Genome& parent1 = select();
  const Genome& parent2 = select();
  /* A part of the first parent stays where it is. The other colors are in the order of the second
     one. */
  int begin = Random() % n_, end = Random() % n_;
  if (begin > end) std::swap(begin, end);
  Genome child(n_);
  std::vector<bool> used(n_);
  for (int i = begin; i <= end; i++) {
    child[i] = parent1[i];
    used[parent1[i]] = true;
  }
  int to = (end + 1) % n_;
  for (int i = 0; i < n_; i++) {
    const int color = parent2[(end + 1 + i) % n_];
    if (used[color]) continue;
    child[to] = color;
    to = (to + 1) % n_;
  }
  if (Random() % 100 < 35) {
    const int a = Random() % n_, b = Random() % n_;
    std::swap(child[a], child[b]);
  }
  if (Random() % 100 < 20) {
    int a = Random() % n_, b = Random() % n_;
    if (a > b) std::swap(a, b);
    std::reverse(child.begin() + a, child.begin() + b + 1);
  }
  return child;
}

Order GeneticOrderSearch::Run() {
  const int kGenerations = 40;
  AddInitial();
  GetSizes(0);
  for (int generation = 0;; generation++) {
    /* The first one of the smallest always survives. */
    const size_t best = std::min_element(sizes_.begin(), sizes_.end()) - sizes_.begin();
    if (generation == kGenerations) return Order(population_[best].begin(), population_[best].end());
    std::vector<Genome> next = {population_[best]};
    while (next.size() < population_.size()) next.push_back(MakeChild());
    sizes_[0] = sizes_[best];
    population_.swap(next);
    GetSizes(1);
  }
}

/* What each of the orders in the list of MakeVariedOrder() does. */
enum Method { SORT, NEAREST, NEAREST_COMMON, NEAREST_ADJACENT, GROW_ENDS, JOIN_CHAINS, PRINCIPAL_AXIS, INTERLEAVED_BITS, GENETIC };
/* What the colors are sorted by. The methods for the nearest color start with the first one. For
   the others this does not matter. */
enum Criterion { BY_COUNT, BY_BITS, BY_RGB, BY_LAB, BY_YUV };
enum AlphaUse { ALPHA_FIRST, ALPHA_IGNORED, ALPHA_SORTED };

/* The numbers are Method, Criterion, AlphaUse and whether to sort in reverse. A smaller --pal_sort
   uses the first ones, so they are sorted by how much each one adds to those before it, measured on
   40 images. */
const unsigned char kVariedOrders[kNumVariedOrders][4] = {
  {0,1,0,0}, {2,2,0,0}, {2,2,0,1}, {2,0,0,1}, {5,4,0,1},
  {0,2,0,0}, {3,1,0,0}, {0,4,0,0}, {2,0,0,0}, {0,0,0,1},
  {1,2,0,0}, {3,3,0,0}, {2,3,0,1}, {1,0,0,1}, {0,0,0,0},
  {0,0,1,0}, {0,0,1,1}, {0,1,0,1}, {0,2,0,1}, {0,2,1,0},
  {0,2,1,1}, {0,2,2,0}, {0,2,2,1}, {0,3,0,0}, {0,3,0,1},
  {0,3,1,0}, {0,3,1,1}, {0,3,2,0}, {0,3,2,1}, {0,4,0,1},
  {0,4,1,0}, {0,4,1,1}, {0,4,2,0}, {0,4,2,1}, {1,0,0,0},
  {1,0,1,0}, {1,0,1,1}, {1,0,2,0}, {1,0,2,1}, {1,1,0,0},
  {1,1,0,1}, {1,1,1,0}, {1,1,1,1}, {1,1,2,0}, {1,1,2,1},
  {1,2,0,1}, {1,2,1,0}, {1,2,1,1}, {1,2,2,0}, {1,2,2,1},
  {1,3,0,0}, {1,3,0,1}, {1,3,1,0}, {1,3,1,1}, {1,3,2,0},
  {1,3,2,1}, {1,4,0,0}, {1,4,0,1}, {1,4,1,0}, {1,4,1,1},
  {1,4,2,0}, {1,4,2,1}, {2,0,1,0}, {2,0,1,1}, {2,0,2,0},
  {2,0,2,1}, {2,1,0,0}, {2,1,0,1}, {2,1,1,0}, {2,1,1,1},
  {2,1,2,0}, {2,1,2,1}, {2,2,1,0}, {2,2,1,1}, {2,2,2,0},
  {2,2,2,1}, {2,3,0,0}, {2,3,1,0}, {2,3,1,1}, {2,3,2,0},
  {2,3,2,1}, {2,4,0,0}, {2,4,0,1}, {2,4,1,1}, {2,4,2,1},
  {3,0,0,0}, {3,0,0,1}, {3,0,1,0}, {3,0,1,1}, {3,0,2,0},
  {3,0,2,1}, {3,1,0,1}, {3,1,1,0}, {3,1,1,1}, {3,1,2,0},
  {3,1,2,1}, {3,2,0,0}, {3,2,0,1}, {3,2,1,0}, {3,2,1,1},
  {3,2,2,0}, {3,2,2,1}, {3,3,0,1}, {3,3,1,0}, {3,3,1,1},
  {3,3,2,0}, {3,3,2,1}, {3,4,0,0}, {3,4,0,1}, {3,4,1,0},
  {3,4,1,1}, {3,4,2,0}, {3,4,2,1}, {4,4,0,1}, {4,4,1,1},
  {5,4,1,1}, {6,4,0,1}, {6,4,1,1}, {7,4,0,1}, {7,4,1,1},
  {0,0,2,0}, {0,0,2,1}, {0,1,1,0}, {0,1,1,1}, {0,1,2,0},
  {0,1,2,1}, {2,4,1,0}, {2,4,2,0}, {4,4,2,1}, {5,4,2,1},
  {6,4,2,1}, {7,4,2,1}, {8,4,0,1}, {8,4,1,1}, {8,4,2,1},
};

/* The keys have the number of the color in the lowest byte, the criterion from bit 8 on, and in the
   highest bit whether the color belongs behind those with alpha. The place that a method chooses
   goes in the byte from bit 40 on, which the criterion with the bits uses as well. */
const uint64_t kLast = (uint64_t)1 << 63;
const unsigned kPlaceShift = 40;

/* The key for one color, without its number. */
uint64_t GetKey(const unsigned char* c, uint32_t count, Criterion criterion, AlphaUse alpha) {
  const double r = c[0], g = c[1], b = c[2];
  uint64_t key = 0;
  switch (criterion) {
    case BY_COUNT:
      key = (uint64_t)count << 8;
      break;
    case BY_BITS:
      for (int bit = 0; bit < 8; bit++) {
        for (int k = 0; k < (alpha == ALPHA_IGNORED ? 3 : 4); k++) key |= (uint64_t)(c[k] >> bit & 1) << (5 * bit + 11 - k);
      }
      break;
    case BY_RGB:
      key = (uint64_t)GetRGB(c) << 16;
      break;
    case BY_LAB: {
      double x = (0.4124564 * r + 0.3575761 * g + 0.1804375 * b) / 255 / 95.047;
      double y = (0.2126729 * r + 0.7151522 * g + 0.0721750 * b) / 255 / 100;
      double z = (0.0193339 * r + 0.1191920 * g + 0.9503041 * b) / 255 / 108.883;
      for (double* v : {&x, &y, &z}) *v = *v > 216. / 24389. ? std::pow(*v, 1. / 3.) : 24389. / 27. * *v + 4. / 29.;
      const auto part = [](double value) {return (uint64_t)std::max(value, 0.0);};
      key = part((y * 116 - 16) / 100 * 255) << 32 | part((x - y) * 500 + 256) << 24 | part((y - z) * 200 + 256) << 16;
      break;
    }
    case BY_YUV:
      key = (uint64_t)Luma(c) << 32 | (uint64_t)((-0.14713 * r - 0.28886 * g + 0.436 * b + 111.18) / 0.872) << 24 |
            (uint64_t)((0.615 * r - 0.51499 * g - 0.10001 * b + 156.825) / 1.23) << 16;
      break;
  }
  if (alpha != ALPHA_IGNORED && criterion != BY_COUNT && criterion != BY_BITS) key |= (uint64_t)c[3] << 8;
  if (alpha == ALPHA_FIRST && c[3] == 255) key |= kLast;
  return key;
}

/* Starts with the first or last color and then repeatedly takes the nearest one. */
void PlaceNearest(const PaletteStats& s, Method method, AlphaUse alpha, bool reverse, std::vector<uint64_t>* keys) {
  std::vector<uint64_t>& k = *keys;
  size_t best = 0;
  for (size_t i = 1; i < s.n; i++) {
    const uint64_t key = k[i] & ~kLast, bestkey = k[best] & ~kLast;
    if (!best || (reverse ? key > bestkey : key < bestkey)) best = i;
  }
  for (size_t i = 0; i < s.n; i++) {
    std::swap(k[i], k[best]);
    const size_t last = k[i] & 255;
    k[i] |= (uint64_t)i << kPlaceShift;
    double smallest = INT_MAX;
    best = i + 1;
    for (size_t j = i + 1; j < s.n; j++) {
      const size_t next = k[j] & 255;
      double distance = GetDistance(s.color(last), s.color(next));
      if (alpha == ALPHA_SORTED) distance += (s.color(last)[3] - s.color(next)[3]) * (s.color(last)[3] - s.color(next)[3]);
      /* The square works best. Exponents of 1 and of more than 3 are worse. */
      if (method == NEAREST_COMMON) distance /= (double)s.count[next] * s.count[next];
      if (method == NEAREST_ADJACENT) {
        if (!distance) continue;
        distance /= s.adjacent[last * s.n + next] + 1.0;
      }
      if (distance < smallest) {
        smallest = distance;
        best = j;
      }
    }
  }
}

}  // namespace

PaletteStats::PaletteStats(const ColorMode& mode, const unsigned char* indexes, size_t w, size_t h)
    : n(mode.NumColors()), palette(mode.palette.data()), transparent(false), indexes(indexes), w(w), h(h),
      count(256), adjacent(n * n), with_diagonal(n * n) {
  for (size_t i = 0; i < n; i++) transparent |= color(i)[3] < 255;
  std::vector<uint32_t> straight(n * n), diagonal(n * n);
  for (size_t y = 0; y < h; y++) {
    const unsigned char* row = indexes + y * w;
    count[row[0]]++;
    if (!y) {
      for (size_t x = 1; x < w; x++) {
        count[row[x]]++;
        straight[row[x - 1] * n + row[x]]++;
      }
      continue;
    }
    const unsigned char* above = row - w;
    straight[above[0] * n + row[0]]++;
    for (size_t x = 1; x < w;) {
      /* Areas of one color only change its count. */
      const uint64_t pixels = w - x >= 8 ? ECTLoadU64(row + x) : 0;
      if (w - x >= 8 && ECTLoadU64(row + x - 1) == pixels && ECTLoadU64(above + x) == pixels && ECTLoadU64(above + x - 1) == pixels) {
        count[row[x]] += 8;
        x += 8;
        continue;
      }
      for (const size_t end = std::min(w, x + 8); x < end; x++) {
        const size_t color = row[x];
        count[color]++;
        straight[row[x - 1] * n + color]++;
        straight[above[x] * n + color]++;
        diagonal[above[x - 1] * n + color]++;
      }
    }
  }
  for (size_t a = 0; a < n; a++) {
    for (size_t b = 0; b < n; b++) {
      if (a == b) continue;
      adjacent[a * n + b] = straight[a * n + b] + straight[b * n + a];
      with_diagonal[a * n + b] = 2 * adjacent[a * n + b] + diagonal[a * n + b] + diagonal[b * n + a];
    }
  }
}

/* For gray images, that is the one by brightness. The others are sorted by how much
   each one adds to those before it, measured on 171 images. */
std::vector<Order> MakeOrders(const PaletteStats& s, size_t count, bool gray) {
  const auto brightness = [&](unsigned char i) {return Luma(s.color(i));};
  const auto rgb = [&](unsigned char i) {return GetRGB(s.color(i));};
  const auto alpha_brightness = [&](unsigned char i) {return s.color(i)[3] * 256 + Luma(s.color(i));};
  const auto popularity = [&](unsigned char i) {return -(double)s.count[i];};
  const Order by_brightness = SortBy(s, brightness), by_rgb = SortBy(s, rgb), by_popularity = SortBy(s, popularity);
  const Order by_bits = SortBy(s, [&](unsigned char i) {return InterleaveBits(s.color(i));});
  const size_t common = by_popularity[0], rare = by_popularity[s.n - 1];
  const size_t dark = by_brightness[0], light = by_brightness[s.n - 1];

  std::vector<Order> orders;
  const auto add = [&](const Order& order) {
    if (std::find(orders.begin(), orders.end(), order) == orders.end()) orders.push_back(order);
    if (s.transparent) {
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
  for (const Order& order : {appearance, by_rgb, by_brightness, by_popularity, by_bits}) {
    if (!add(order) || !add_reverse(order)) return orders;
  }
  for (size_t start : {common, dark, light, rare, (size_t)by_rgb[0], (size_t)by_rgb[s.n - 1]}) {
    for (int type = CHAIN_COLOR; type <= (CHAIN_COUNT | CHAIN_ADJACENT); type++) {
      if (!add(Chain(s, start, type))) return orders;
    }
  }
  return orders;
}

bool VariedOrderNeedsAlpha(unsigned number) { return kVariedOrders[number][2] != ALPHA_FIRST; }

Order MakeVariedOrder(const PaletteStats& s, unsigned number, unsigned threads) {
  const Method method = (Method)kVariedOrders[number][0];
  const Criterion criterion = (Criterion)kVariedOrders[number][1];
  const AlphaUse alpha = (AlphaUse)kVariedOrders[number][2];
  const bool reverse = kVariedOrders[number][3];
  if (method > NEAREST_ADJACENT) {
    Order order = method == GROW_ENDS ? GrowBothEnds(s, s.adjacent) : method == JOIN_CHAINS ? JoinChains(s, s.adjacent) :
                  method == PRINCIPAL_AXIS ? SortByPrincipalAxis(s) :
                  method == INTERLEAVED_BITS ? SortBy(s, [&](unsigned char i) {return InterleaveBits(s.color(i));}) :
                  GeneticOrderSearch(s, threads).Run();
    if (alpha == ALPHA_FIRST) std::stable_partition(order.begin(), order.end(), [&](unsigned char i) {return s.color(i)[3] < 255;});
    return order;
  }

  std::vector<uint64_t> keys(s.n);
  for (size_t i = 0; i < s.n; i++) keys[i] = GetKey(s.color(i), s.count[i], criterion, alpha) | i;
  if (method != SORT) PlaceNearest(s, method, alpha, reverse, &keys);
  else if (reverse) {
    for (uint64_t& key : keys) key ^= ~kLast & ~(uint64_t)255;
  }
  std::sort(keys.begin(), keys.end());
  return Order(keys.begin(), keys.end());
}

}  // namespace png
