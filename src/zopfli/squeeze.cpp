/*
Copyright 2011 Google Inc. All Rights Reserved.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.

Author: lode.vandevenne@gmail.com (Lode Vandevenne)
Author: jyrki.alakuijala@gmail.com (Jyrki Alakuijala)
*/

/*Modified by Felix Hanau*/

#include "squeeze.h"

#include <float.h>
#include <limits.h>
#include <math.h>

#include <algorithm>
#include <memory>

#include "hashchain.h"
#include "huffman.h"
#include "match.h"
#include "tree.h"

#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__AVX2__)
#include <immintrin.h>
#elif defined(__SSE4_1__)
#include <smmintrin.h>
#endif

namespace {

/*
Tries to reach the positions from first to last after costs[0] with one match, where
cost has everything except the price of the length. Sets the costs and the steps (length
and shifted distance) if this is cheaper than before. The vector code has the same
results as the plain loop.
This is where the parser spends most of its time.
*/
inline void RelaxRange(float* costs, unsigned* steps, const float* lengthprices,
                              unsigned first, unsigned last, float cost, unsigned dist) {
  unsigned c = first;
  /* The stores are skipped if nothing improves, which is the case for more than 98% of
  the vectors. */
#if defined(__aarch64__)
  if (last >= c + 3) {
    const float32x4_t vcost = vdupq_n_f32(cost);
    const uint32x4_t vdist = vdupq_n_u32(dist);
    const uint32x4_t lane = {0u, 1u, 2u, 3u};
    for (; c + 3 <= last; c += 4) {
      float32x4_t new_ = vaddq_f32(vcost, vld1q_f32(&lengthprices[c]));
      float32x4_t old = vld1q_f32(&costs[c]);
      uint32x4_t less = vcltq_f32(new_, old);
      if (vmaxvq_u32(less)) {
        uint32x4_t step = vaddq_u32(vdist, vaddq_u32(vdupq_n_u32(c), lane));
        vst1q_f32(&costs[c], vbslq_f32(less, new_, old));
        vst1q_u32(&steps[c], vbslq_u32(less, step, vld1q_u32(&steps[c])));
      }
    }
  }
#elif defined(__AVX2__)
  if (last >= c + 7) {
    const __m256 vcost = _mm256_set1_ps(cost);
    const __m256i vdist = _mm256_set1_epi32((int)dist);
    const __m256i lane = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
    for (; c + 7 <= last; c += 8) {
      __m256 new_ = _mm256_add_ps(vcost, _mm256_loadu_ps(&lengthprices[c]));
      __m256 old = _mm256_loadu_ps(&costs[c]);
      __m256 less = _mm256_cmp_ps(new_, old, _CMP_LT_OQ);
      if (_mm256_movemask_ps(less)) {
        __m256i* sp = (__m256i*)&steps[c];
        __m256i step = _mm256_add_epi32(vdist, _mm256_add_epi32(_mm256_set1_epi32((int)c), lane));
        _mm256_storeu_ps(&costs[c], _mm256_blendv_ps(old, new_, less));
        _mm256_storeu_si256(sp, _mm256_blendv_epi8(_mm256_loadu_si256(sp), step, _mm256_castps_si256(less)));
      }
    }
  }
#elif defined(__SSE4_1__)
  if (last >= c + 3) {
    const __m128 vcost = _mm_set1_ps(cost);
    const __m128i vdist = _mm_set1_epi32((int)dist);
    const __m128i lane = _mm_setr_epi32(0, 1, 2, 3);
    for (; c + 3 <= last; c += 4) {
      __m128 new_ = _mm_add_ps(vcost, _mm_loadu_ps(&lengthprices[c]));
      __m128 old = _mm_loadu_ps(&costs[c]);
      __m128 less = _mm_cmplt_ps(new_, old);
      if (_mm_movemask_ps(less)) {
        __m128i* sp = (__m128i*)&steps[c];
        __m128i step = _mm_add_epi32(vdist, _mm_add_epi32(_mm_set1_epi32((int)c), lane));
        _mm_storeu_ps(&costs[c], _mm_blendv_ps(old, new_, less));
        _mm_storeu_si128(sp, _mm_blendv_epi8(_mm_loadu_si128(sp), step, _mm_castps_si128(less)));
      }
    }
  }
#endif
  for (; c <= last; c++) {
    float x = cost + lengthprices[c];
    if (x < costs[c]) {
      costs[c] = x;
      steps[c] = c + dist;
    }
  }
}

/* The same for a single length. */
inline void Relax(float* costs, unsigned* steps, const float* lengthprices, unsigned length, float cost, unsigned dist) {
  const float x = cost + lengthprices[length];
  if (x < costs[length]) {
    costs[length] = x;
    steps[length] = length + dist;
  }
}

/* The most matches that FindAllMatches returns: one for each of the 30 distance symbols,
and 10 more because after an improvement for a symbol >= 20, the end of its distances
(1537..32769) takes the place of the next symbols. */
enum { MAX_ALL_MATCHES = 48 };

typedef HashChain<3, 15, 15> Chain3;

/* Finds the longest matches of all distance symbols. Returns their number. */
int FindAllMatches(Chain3* chain, const unsigned char* p, const unsigned char* end, LZ77Token* matches) {
  if (end - p < ZOPFLI_MIN_MATCH) return 0;
  chain->InsertUpTo(p);
  const uint32_t limit = chain->Limit(p);
  int num = 0;
  unsigned lastsymbol = 30;
  unsigned skipuntil = 0;
  for (uint32_t index = chain->Last(p); index >= limit; index = chain->Previous(index)) {
    const unsigned char* match = chain->Pointer(index);
    const unsigned dist = p - match;
    const unsigned symbol = dist < skipuntil ? skipuntil : GetDistSymbol(dist);
    const bool same = symbol == lastsymbol;
    if (same) {
      const unsigned length = matches[num - 1].litlen;
      if (p + length == end || ECTLoadU32(&p[length - 3]) != ECTLoadU32(&match[length - 3])) continue;
    }
    const unsigned length = GetMatch(p, match, end) - p;
    if (length < ZOPFLI_MIN_MATCH) continue;
    if (!same) {
      if (num == MAX_ALL_MATCHES) break;  /* Impossible, see above. */
      matches[num++] = {(uint16_t)length, (uint16_t)dist};
      lastsymbol = symbol;
    } else if (length > matches[num - 1].litlen) {
      matches[num - 1] = {(uint16_t)length, (uint16_t)dist};
      skipuntil = symbol >= 20 ? symbol < 30 ? GetDistSymbolEnd(symbol) : ZOPFLI_WINDOW_SIZE + 1 : 0;
    }
  }
  return num;
}

/* Prices in bits. */
struct Prices {
  float literals[256];
  float lengths[ZOPFLI_MAX_MATCH + 1];
  /* For each length, the next one for which a longer match costs more, which can be itself. */
  uint16_t ends[ZOPFLI_MAX_MATCH + 2];
  std::vector<float> dists = std::vector<float>(ZOPFLI_WINDOW_SIZE);

  /* Sets them from the lengths of the symbols. */
  template <class T> void Set(const T* litlens, const T* distlengths) {
    for (unsigned i = 0; i < 256; i++) literals[i] = litlens[i];
    for (unsigned i = ZOPFLI_MIN_MATCH; i <= ZOPFLI_MAX_MATCH; i++) {
      lengths[i] = (float)litlens[GetLengthSymbol(i)] + GetLengthExtraBits(i);
    }
    ends[ZOPFLI_MAX_MATCH + 1] = ends[ZOPFLI_MAX_MATCH] = ZOPFLI_MAX_MATCH;
    for (unsigned i = ZOPFLI_MAX_MATCH - 1; i >= ZOPFLI_MIN_MATCH; i--) ends[i] = lengths[i + 1] > lengths[i] ? i : ends[i + 1];
    unsigned i = 1;
    for (unsigned symbol = 0; symbol < 30; symbol++) {
      const float price = (float)distlengths[symbol] + GetDistSymbolExtraBits(symbol);
      const unsigned end = std::min<unsigned>(GetDistSymbolEnd(symbol), ZOPFLI_WINDOW_SIZE);
      for (; i < end; i++) dists[i] = price;
    }
  }
};

/* The matches are sorted by length and by distance. Removes those for which there is a
longer one with the same distance symbol, as they are of no use for any prices. */
int RemoveUselessMatches(uint16_t* matches, int numvalues) {
  int size = 0;
  for (int i = 0; i < numvalues; i += 2) {
    if (i + 2 < numvalues && GetDistSymbol(matches[i + 1]) == GetDistSymbol(matches[i + 3])) continue;
    matches[size++] = matches[i];
    matches[size++] = matches[i + 1];
  }
  return size;
}

/* The size of the symbols with these statistics, without extra bits. */
double GetPrice(const SymbolCounts& counts, const SymbolStats& stats) {
  double price = 0;
  for (unsigned i = 0; i < kNumLitLens; i++) price += (double)counts.litlens[i] * stats.litlens[i];
  for (unsigned i = 0; i < kNumDists; i++) price += (double)counts.dists[i] * stats.dists[i];
  return price;
}

/* Finds the cheapest way to encode a block, possibly several times with other prices. */
class Parser {
 public:
  /* With storematches, the first run stores the matches for the next ones. */
  Parser(const ZopfliOptions& options, const unsigned char* in, size_t start, size_t end, bool storematches, ParserState* state)
      : in_(in), start_(start), end_(end), storematches_(storematches), fast_(options.fast > 3), state_(state),
        costs_(end - start + 1), steps_(end - start + 1), matches_(storematches ? end - start + MAX_VALUES : MAX_VALUES) {}

  /* Finds the cheapest tokens for these lengths of the symbols. */
  template <class T> LZ77Store Run(const T* litlens, const T* dists) {
    prices_.Set(litlens, dists);
    FindSteps();
    return FollowSteps();
  }

  /* The same for a Huffman code, and considers the matches with all distance symbols. */
  LZ77Store RunWithAllMatches(const CodeLengths& code) {
    FindStepsWithAllMatches(code);
    return FollowSteps();
  }

 private:
  /* The most values that a position can have in matches_. */
  enum { MAX_VALUES = (ZOPFLI_MAX_MATCH - ZOPFLI_MIN_MATCH + 1) * 2 + 1 };
  /* The longest match for RelaxShort(). */
  enum { SHORT_MATCH = 12 };

  static unsigned MatchStep(unsigned length, unsigned dist) { return length | dist << 9; }
  static unsigned LiteralStep(unsigned char literal) { return 1 | (unsigned)literal << 24; }

  MatchFinder* StartMatchFinder();
  void FindSteps();
  void RelaxShort(const uint16_t* matches, int numvalues, float* costs, unsigned* steps) const;
  void FindStepsWithAllMatches(const CodeLengths& code);
  LZ77Store FollowSteps();

  const unsigned char* const in_;
  const size_t start_;
  const size_t end_;
  const bool storematches_;
  const bool fast_;
  ParserState* const state_;
  std::unique_ptr<MatchFinder> finder_;  /* Without a state. */
  bool stored_ = false;

  /* For each position in the block, the lowest price to get there, and the last step on the
  way. */
  std::vector<float> costs_;
  std::vector<unsigned> steps_;

  /* For each position, the amount of values, and a length and a distance for each match. */
  std::vector<uint16_t> matches_;

  Prices prices_;
};

/* Returns a match finder for the start of the block. */
MatchFinder* Parser::StartMatchFinder() {
  std::unique_ptr<MatchFinder>& finder = state_ ? state_->finder : finder_;
  if (!finder || finder->position() != &in_[start_]) {
    if (fast_) finder.reset(new ChainMatchFinder(in_, &in_[start_]));
    else finder.reset(new TreeMatchFinder(in_, &in_[start_], state_ ? state_->end : &in_[end_]));
  }
  return finder.get();
}

/* Uses the matches at a position, for which costs and steps are, if none of them is long. This does not
have any branches that are hard to predict. */
inline void Parser::RelaxShort(const uint16_t* matches, int numvalues, float* costs, unsigned* steps) const {
  const float* const prices = prices_.dists.data();
  const uint16_t* match = matches + numvalues - 2;
  const float cost = costs[0];
  float distprice = FLT_MAX;
  unsigned dist = 0;
  for (unsigned length = match[0]; length >= ZOPFLI_MIN_MATCH; length--) {
    const float price = prices[match[1]];
    dist = price < distprice ? match[1] : dist;
    distprice = price < distprice ? price : distprice;
    const float old = costs[length];
    const unsigned oldstep = steps[length];
    const float x = cost + distprice + prices_.lengths[length];
    costs[length] = x < old ? x : old;
    steps[length] = x < old ? MatchStep(length, dist) : oldstep;
    const uint16_t* const shorter = match - 2 * (match != matches);
    match = shorter[0] >= length - 1 ? shorter : match;
  }
}

/* Finds the cheapest way to the end of the block with the current prices. */
void Parser::FindSteps() {
  const unsigned char* const in = in_;
  const size_t end = end_;
  float* const costs = costs_.data();
  unsigned* const steps = steps_.data();
  const float* const lengthprices = prices_.lengths;
  const bool find = !stored_;
  MatchFinder* const finder = find ? StartMatchFinder() : 0;
  size_t matchpos = 0;
  bool longrun = false;  /* The previous position had a match of the maximum length with distance 1. */

  /* The cost of a position, and for each of its matches the length and the lowest price of a
  distance for that length. */
  struct Position {
    int nummatches = 0;
    float cost = 0;
    unsigned lengths[ZOPFLI_MAX_MATCH];
    float distprices[ZOPFLI_MAX_MATCH];
  } positions[2];
  Position* previous = &positions[0];
  Position* current = &positions[1];

  costs[0] = 0;
  std::fill(costs_.begin() + 1, costs_.end(), FLT_MAX);

  for (size_t i = start_; i < end; i++) {
    size_t j = i - start_;

    if (costs[j] >= 65536) {
      /* Keep the costs small, as floats have only 24 significant bits. */
      const float base = costs[j];
      for (size_t k = j; k <= j + ZOPFLI_MAX_MATCH && k <= end - start_; k++) costs[k] -= base;
      previous->nummatches = 0;
    }

    if (longrun) {
      /* If more than ZOPFLI_MAX_MATCH equal bytes follow, only use the longest matches. */
      const unsigned char* runend = GetMatch(&in[i], &in[i - 1], &in[end]);
      if (runend >= &in[i] + ZOPFLI_MAX_MATCH) {
        const size_t count = runend - &in[i] - ZOPFLI_MAX_MATCH + 1;
        const float price = lengthprices[ZOPFLI_MAX_MATCH] + prices_.dists[1];
        for (const size_t stop = j + count; j < stop; j++) {
          costs[j + ZOPFLI_MAX_MATCH] = costs[j] + price;
          steps[j + ZOPFLI_MAX_MATCH] = MatchStep(ZOPFLI_MAX_MATCH, 1);
        }
        /* Nothing is stored for these positions. */
        if (find) finder->Skip(count);
        i += count;
        previous->nummatches = 0;
      }
    }

    if (matches_.size() < matchpos + MAX_VALUES && find) matches_.resize(matches_.size() * 2);
    uint16_t* const matches = &matches_[matchpos + 1];
    int numvalues = find ? finder->GetMatches(&in[end], matches) : matches_[matchpos];
    longrun = false;

    if (find) numvalues = RemoveUselessMatches(matches, numvalues);
    if (!numvalues) {
      previous->nummatches = 0;
    } else if (matches[numvalues - 2] <= SHORT_MATCH) {
      RelaxShort(matches, numvalues, costs + j, steps + j);
      previous->nummatches = 0;
    } else {
      longrun = matches[0] == ZOPFLI_MAX_MATCH && matches[1] == 1;

      /* A match can also be used for a shorter length, and a longer match can have a
      cheaper distance. */
      float* const distprices = current->distprices;
      unsigned dists[ZOPFLI_MAX_MATCH];
      float distprice = FLT_MAX;
      unsigned dist = 0;
      const int nummatches = numvalues / 2;
      for (int k = nummatches - 1; k >= 0; k--) {
        const float price = prices_.dists[matches[2 * k + 1]];
        if (price < distprice) {
          distprice = price;
          dist = matches[2 * k + 1];
        }
        distprices[k] = distprice;
        dists[k] = dist;
      }
      unsigned first = ZOPFLI_MIN_MATCH;
      int longer = costs[j] >= previous->cost ? 0 : previous->nummatches;
      for (int k = 0; k < nummatches; k++) {
        const unsigned last = matches[2 * k];
        const float cost = costs[j] + distprices[k];
        /* Often, the previous position could reach the same ones, with matches that are longer by one
        byte. If these do not cost more, only the lengths with a lower price than the next one can
        be better. For few lengths, it is not worth it to look at them separately. */
        while (longer < previous->nummatches && previous->lengths[longer] < std::min<unsigned>(last + 1, ZOPFLI_MAX_MATCH)) longer++;
        if (longer < previous->nummatches && previous->distprices[longer] <= distprices[k] && last - first >= 8) {
          for (unsigned c = prices_.ends[first]; c < last; c = prices_.ends[c + 1]) Relax(costs + j, steps + j, lengthprices, c, cost, dists[k] << 9);
          Relax(costs + j, steps + j, lengthprices, last, cost, dists[k] << 9);
        } else {
          RelaxRange(costs + j, steps + j, lengthprices, first, last, cost, dists[k] << 9);
        }
        current->lengths[k] = last;
        first = last + 1;
      }
      current->nummatches = nummatches;
      current->cost = costs[j];
      std::swap(current, previous);
    }
    if (find && storematches_) matches_[matchpos] = numvalues;
    if (storematches_) matchpos += numvalues + 1;

    const float cost = costs[j] + prices_.literals[in[i]];
    if (cost < costs[j + 1]) {
      costs[j + 1] = cost;
      steps[j + 1] = LiteralStep(in[i]);
    }
  }

  stored_ = storematches_;
}

void Parser::FindStepsWithAllMatches(const CodeLengths& code) {
  std::vector<unsigned> costs(end_ - start_ + 1, UINT_MAX);
  std::unique_ptr<Chain3> chain(new Chain3(&in_[start_ > ZOPFLI_WINDOW_SIZE ? start_ - ZOPFLI_WINDOW_SIZE : 0]));

  /* Symbols without a code are possible, but expensive. */
  auto price = [](unsigned length) {return length ? length : 15;};
  unsigned lengthprices[ZOPFLI_MAX_MATCH + 1];
  for (unsigned i = ZOPFLI_MIN_MATCH; i <= ZOPFLI_MAX_MATCH; i++) {
    lengthprices[i] = price(code.litlens[GetLengthSymbol(i)]) + GetLengthExtraBits(i);
  }

  costs[0] = 0;
  for (size_t i = start_; i < end_; i++) {
    const size_t j = i - start_;
    LZ77Token matches[MAX_ALL_MATCHES];
    const int num = FindAllMatches(chain.get(), &in_[i], &in_[std::min(end_, i + ZOPFLI_MAX_MATCH)], matches);
    for (int k = 0; k < num; k++) {
      const unsigned dist = matches[k].dist;
      const unsigned cost = costs[j] + price(code.dists[GetDistSymbol(dist)]) + GetDistExtraBits(dist);
      for (unsigned length = ZOPFLI_MIN_MATCH; length <= matches[k].litlen; length++) {
        if (cost + lengthprices[length] < costs[j + length]) {
          costs[j + length] = cost + lengthprices[length];
          steps_[j + length] = MatchStep(length, dist);
        }
      }
    }
    const unsigned cost = costs[j] + price(code.litlens[in_[i]]);
    if (cost < costs[j + 1]) {
      costs[j + 1] = cost;
      steps_[j + 1] = LiteralStep(in_[i]);
    }
  }
}

/* Returns the tokens on the way to the end of the block. */
LZ77Store Parser::FollowSteps() {
  /* Move the steps to the end of the array, in the correct order. Each one goes back at
  least one position, so this only overwrites those that are already done. */
  size_t first = steps_.size();
  for (size_t pos = steps_.size() - 1; pos;) {
    const unsigned step = steps_[pos];
    pos -= step & 511;
    steps_[--first] = step;
  }

  LZ77Store store(steps_.size() - first);
  for (size_t i = 0; i < store.size(); i++) {
    const unsigned step = steps_[first + i];
    const unsigned length = step & 511;
    if (length == 1) store[i] = {(uint16_t)(step >> 24), 0};
    else store[i] = {(uint16_t)length, (uint16_t)(step >> 9)};
  }
  return store;
}

void CalculateEntropy(const size_t* counts, unsigned n, float* lengths) {
  size_t sum = 0;
  for (unsigned i = 0; i < n; i++) sum += counts[i];
  const float log2sum = log2f(sum ? sum : n);
  for (unsigned i = 0; i < n; i++) {
    /* A symbol that does not occur gets the same price as one that occurs once, because it
    would be used if the price matters. */
    if (counts[i]) lengths[i] = std::max(0.0f, log2sum - log2f(counts[i]));
    else lengths[i] = log2sum > 10 && n < 50 ? 10 : log2sum;
  }
}

/* George Marsaglia's "multiply with carry" generator. */
class Random {
 public:
  explicit Random(unsigned seed) : w_(1 + seed * 2654435761u), z_(2 + seed * 1013904223u) {
    if (!w_) w_ = 1;
    if (!z_) z_ = 2;
  }
  unsigned Next() {
    z_ = 36969 * (z_ & 65535) + (z_ >> 16);
    w_ = 18000 * (w_ & 65535) + (w_ >> 16);
    return (z_ << 16) + w_;
  }
  /* Replaces one of rate counts by another one. */
  void Shuffle(size_t* counts, unsigned n, unsigned rate) {
    for (unsigned i = 0; i < n; i++) {
      if ((Next() >> 4) % rate == 0) counts[i] = counts[Next() % n];
    }
  }

 private:
  unsigned w_, z_;
};

/* Adds the counts of other, multiplied by weight. */
void AddCounts(const SymbolCounts& other, float weight, SymbolCounts* counts) {
  for (unsigned i = 0; i < kNumLitLens; i++) counts->litlens[i] += (size_t)(other.litlens[i] * weight);
  for (unsigned i = 0; i < kNumDists; i++) counts->dists[i] += (size_t)(other.dists[i] * weight);
  counts->litlens[256] = 1;
}

/* Compensates for the inaccuracy of the first statistics of PNG data. */
void AdjustPNGStatistics(SymbolStats* stats, size_t blocksize, float longlengths) {
  float* const litlens = stats->litlens;
  float* const dists = stats->dists;
  for (unsigned i = 0; i < 256; i++) {
    litlens[i] -= .2;
    if (blocksize < 1000) litlens[i] -= .2;
  }
  litlens[0] -= 1.2;
  litlens[1] -= .4;
  litlens[255] -= .5;
  litlens[257] -= .8;
  litlens[258] += .3;
  litlens[272] += 1.2;
  litlens[282] += .2;
  litlens[283] += .2;
  litlens[284] += .4;
  litlens[285] += .3;
  for (unsigned i = 270; i < 286; i++) litlens[i] += longlengths;
  dists[0] -= 1.5;
  dists[3] -= 1.4;
  for (unsigned i = 0; i < 286; i++) litlens[i] = std::min(std::max(litlens[i], 1.0f), 15.0f);
  for (unsigned i = 0; i < 30; i++) dists[i] = std::min(std::max(dists[i], 1.0f), 15.0f);
}

/* Uses the lengths of the Huffman codes for the counts. A symbol without a code keeps its
length. */
void UseCodeLengths(const SymbolCounts& counts, SymbolStats* stats) {
  SymbolCounts optimized = counts;
  unsigned litlens[kNumLitLens];
  unsigned dists[kNumDists];
  OptimizeCountsForRle(&optimized);
  GetHuffmanCode(optimized.litlens, kNumLitLens, 15, litlens);
  GetHuffmanCode(optimized.dists, kNumDists, 15, dists);
  for (unsigned i = 0; i < 286; i++) {
    if (litlens[i]) stats->litlens[i] = litlens[i];
  }
  for (unsigned i = 0; i < 30; i++) {
    if (dists[i]) stats->dists[i] = dists[i];
  }
}

/* The best result so far. */
struct Best {
  LZ77Store store;
  size_t size = SIZE_MAX;

  /* Returns whether the other one is smaller, and then uses it. */
  bool Update(LZ77Store&& other, size_t othersize) {
    if (othersize >= size) return false;
    store = std::move(other);
    size = othersize;
    return true;
  }
};

/* Improves the result with the exact lengths of the Huffman codes. */
void RunUltra(const ZopfliOptions& options, Parser* parser, Best* best) {
  SymbolStats stats;
  for (;;) {
    const size_t lastsize = best->size;
    CountSymbols(best->store.data(), best->store.size(), &stats.counts);
    CalculateStatistics(&stats);
    UseCodeLengths(stats.counts, &stats);
    LZ77Store store = parser->Run(stats.litlens, stats.dists);
    const size_t size = GetDynamicBlockSize(store.data(), store.size(), options.searchext);
    if (!best->Update(std::move(store), size)) break;
    if (options.numiterations < 16 || (options.numiterations < 30 && lastsize - best->size < 80)) return;
  }
  for (bool again = options.ultra >= 2; again;) {
    CodeLengths code;
    CountSymbols(best->store.data(), best->store.size(), &stats.counts);
    GetCodeLengths(stats.counts, &code);
    LZ77Store store = parser->RunWithAllMatches(code);
    const size_t size = GetDynamicBlockSize(store.data(), store.size(), options.searchext);
    again = best->Update(std::move(store), size) && options.ultra >= 3;
  }
}

}  // namespace

void CalculateStatistics(SymbolStats* stats) {
  CalculateEntropy(stats->counts.litlens, kNumLitLens, stats->litlens);
  CalculateEntropy(stats->counts.dists, kNumDists, stats->dists);
}

LZ77Store OptimalParse(const ZopfliOptions& options, const unsigned char* in, size_t start, size_t end,
                       const SymbolStats& initialstats, ParserState* state) {
  const int numiterations = options.numiterations;
  SymbolStats stats = initialstats;
  /* The fixed code can be better for few symbols. */
  const bool storematches = numiterations > 1 || end - start < (size_t)options.trystatic * ZOPFLI_MAX_MATCH;
  Parser parser(options, in, start, end, storematches, state);
  const auto finish = [&](LZ77Store&& store) {
    if (store.size() < options.trystatic) {
      CodeLengths code;
      GetFixedCodeLengths(&code);
      LZ77Store fixed = parser.Run(code.litlens, code.dists);
      if (GetFixedBlockSize(fixed.data(), fixed.size()) <= GetDynamicBlockSize(store.data(), store.size(), options.searchext)) return fixed;
    }
    return std::move(store);
  };

  if (numiterations == 1) {
    if (options.isPNG) AdjustPNGStatistics(&stats, end - start, .35f);
    if (state && state->hasstats) {
      const SymbolStats& previous = state->stats;
      for (unsigned i = 0; i < kNumLitLens; i++) stats.litlens[i] = stats.litlens[i] * .8f + previous.litlens[i] * .2f;
      for (unsigned i = 0; i < kNumDists; i++) stats.dists[i] = stats.dists[i] * .8f + previous.dists[i] * .2f;
    }
    LZ77Store store = parser.Run(stats.litlens, stats.dists);
    if (state) {
      CountSymbols(store.data(), store.size(), &state->stats.counts);
      CalculateStatistics(&state->stats);
      state->hasstats = true;
    }
    return finish(std::move(store));
  }

  if (options.reuse_costmodel && state && state->hasstats) stats = state->stats;
  if (options.isPNG && numiterations < 9) AdjustPNGStatistics(&stats, end - start, .4f);

  Random random(options.seed);
  Best best;
  SymbolStats beststats, laststats;
  size_t lastsize = 0;
  int stagnations = 0;
  bool randomized = false;
  SymbolStats keptstats;
  bool kept = false;

  /* Each run uses the statistics of the previous one. */
  for (int i = 1; i <= numiterations && stagnations < options.numstagnations; i++) {
    if ((i == numiterations - 1 && numiterations > 5) || i == 5 || i == 9 || i == 30) {
      UseCodeLengths(beststats.counts, &stats);
    }
    LZ77Store store = parser.Run(stats.litlens, stats.dists);

    laststats = stats;
    CountSymbols(store.data(), store.size(), &stats.counts);
    CalculateStatistics(&stats);
    const size_t size = GetDynamicBlockSize(store.data(), store.size(), options.searchext);
    if (best.Update(std::move(store), size)) {
      beststats = laststats;
      stagnations = 0;
    } else if (numiterations < 6) {
      break;
    } else {
      stagnations++;
    }
    if (options.fast > 1 && options.isPNG && GetPrice(stats.counts, laststats) < GetPrice(stats.counts, stats) * 1.01) break;

    if (i == 4) {
      keptstats = beststats;
      kept = true;
    }
    /* Mixing in the previous statistics makes it converge slower but better. For data
    that is not PNG, it is only good after the first randomization. */
    if (options.isPNG || randomized) {
      AddCounts(laststats.counts, options.statweight, &stats.counts);
      CalculateStatistics(&stats);
    }
    if (i > 6 && size == lastsize) {
      stats = beststats;
      random.Shuffle(stats.counts.litlens, kNumLitLens, options.ranmod);
      random.Shuffle(stats.counts.dists, kNumDists, options.ranmod);
      stats.counts.litlens[256] = 1;
      CalculateStatistics(&stats);
      randomized = true;
    }
    lastsize = size;
  }

  if (options.ultra) RunUltra(options, &parser, &best);
  if (state) {
    state->stats = kept ? keptstats : beststats;
    state->hasstats = true;
  }
  return finish(std::move(best.store));
}

LZ77Store OptimalParseFixed(const ZopfliOptions& options, const unsigned char* in, size_t start, size_t end, ParserState* state) {
  CodeLengths code;
  GetFixedCodeLengths(&code);
  return Parser(options, in, start, end, false, state).Run(code.litlens, code.dists);
}
