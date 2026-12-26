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

#include "blocksplitter.h"

#include <assert.h>

#include <algorithm>
#include <cmath>

#include "tree.h"

namespace {

/* The logarithms of small numbers, which are the most frequent ones. */
struct Logarithms {
  enum { SIZE = 4096 };
  float log[SIZE];
  float product[SIZE];  /* n * log2(n) */

  Logarithms() {
    log[0] = product[0] = 0;
    for (unsigned i = 1; i < SIZE; i++) {
      log[i] = log2f(i);
      product[i] = i * log[i];
    }
  }
};

/* Estimates the size of a block in bits. This is much faster than to make the codes, and almost as good to
compare blocks. */
size_t EstimateBlockSize(const SymbolCounts& counts) {
  static const Logarithms table;
  const auto get_log = [](size_t n) {return n < Logarithms::SIZE ? table.log[n] : log2f(n);};
  const auto get_product = [](size_t n) {return n < Logarithms::SIZE ? table.product[n] : n * log2f(n);};
  float size = 0;
  /* About what is left for the header after the encoding of the code lengths. */
  unsigned header = 60;
  int last = -1;
  unsigned repeats = 0;
  const auto add = [&](const size_t* c, unsigned n) {
    size_t total = 0;
    for (unsigned i = 0; i < n; i++) total += c[i];
    if (!total) return;
    const float logtotal = get_log(total);
    /* Symbols need as many bits as in the entropy, and their code lengths about 4 bits, but less if they
    are 0 or the same as the last ones. */
    float sum = 0;
    for (unsigned i = 0; i < n; i++) {
      int length = 0;
      if (c[i]) {
        sum += get_product(c[i]);
        length = std::max(1, (int)(logtotal - get_log(c[i]) + 0.5f));
      }
      if (length != last) {
        last = length;
        repeats = 0;
        header += length ? 4 : 3;
      } else if (++repeats <= 3) {
        header += repeats == 3 ? 2 : length ? 3 : 2;
      }
    }
    size += total * logtotal - sum;
  };
  add(counts.litlens, kNumLitLens);
  add(counts.dists, kNumDists);
  for (unsigned i = 265; i < 285; i++) size += (i - 261) / 4 * counts.litlens[i];
  for (unsigned i = 4; i < 30; i++) size += (i / 2 - 1) * counts.dists[i];
  return (size_t)size + header;
}

/* Finds the best place to split a range of tokens. */
class RangeSplitter {
 public:
  RangeSplitter(const ZopfliOptions& options, const LZ77Symbols& symbols, size_t start, size_t end)
      : options_(options), symbols_(symbols), start_(start), end_(end), middle_(end - (end - start) / 2) {
    symbols_.Count(start_, end_, &total_);
    symbols_.Count(start_, middle_, &firsthalf_);
  }

  /* Returns where to split, or start if that does not help. */
  size_t Find() const;

 private:
  size_t BlockSize(const SymbolCounts& counts) const {
    if (options_.fast > 2) return EstimateBlockSize(counts);
    CodeLengths lengths;
    const size_t size = GetCodeLengths(counts, &lengths);
    return 3 + size + GetTreeSize(lengths, options_.searchext & 2);
  }

  /* The size of both blocks if the second one starts at split. */
  size_t SplitSize(size_t split) const;

  const ZopfliOptions& options_;
  const LZ77Symbols& symbols_;
  const size_t start_;
  const size_t end_;
  const size_t middle_;
  SymbolCounts total_;
  SymbolCounts firsthalf_;
};

/* Sets result to a + b or a - b. */
template <class Op> void Combine(const SymbolCounts& a, const SymbolCounts& b, const Op& op, SymbolCounts* result) {
  for (unsigned i = 0; i < kNumLitLens; i++) result->litlens[i] = op(a.litlens[i], b.litlens[i]);
  for (unsigned i = 0; i < kNumDists; i++) result->dists[i] = op(a.dists[i], b.dists[i]);
  result->litlens[256] = 1;
}

size_t RangeSplitter::SplitSize(size_t split) const {
  /* Count the symbols between split and the closest of the start, the middle and the end. */
  SymbolCounts first, second;
  if (split - start_ <= middle_ - std::min(middle_, split) || split == start_) {
    symbols_.Count(start_, split, &first);
  } else if (end_ - split < split - std::min(middle_, split)) {
    symbols_.Count(split, end_, &second);
    Combine(total_, second, std::minus<size_t>(), &first);
    return BlockSize(first) + BlockSize(second);
  } else if (split < middle_) {
    symbols_.Count(split, middle_, &second);
    Combine(firsthalf_, second, std::minus<size_t>(), &first);
  } else {
    symbols_.Count(middle_, split, &second);
    Combine(firsthalf_, second, std::plus<size_t>(), &first);
  }
  Combine(total_, first, std::minus<size_t>(), &second);
  return BlockSize(first) + BlockSize(second);
}

size_t RangeSplitter::Find() const {
  enum { MAX_POINTS = 9 };
  const unsigned num = options_.num;
  assert(num <= MAX_POINTS);

  /* Repeatedly compare some points in the range, and continue around the best one. */
  size_t from = start_ + 1;
  size_t to = end_;
  const size_t range = to - from;
  size_t best = from;
  size_t bestsize = SIZE_MAX;
  size_t lastsize = SIZE_MAX;
  bool first = true;
  while (to - from > num) {
    if (num == 3 && range > 600 && to - from <= range / 100) break;
    if (options_.fast > 2 && to - from <= std::max<size_t>(range / 16, 64)) break;
    size_t points[MAX_POINTS];
    size_t sizes[MAX_POINTS];
    const size_t known = best;
    for (unsigned i = 0; i < num; i++) {
      points[i] = from + (i + 1) * ((to - from) / (num + 1));
      /* The best point is about in the middle, and close enough to it for 3 points. */
      const bool reuse = points[i] == known || (num == 3 && i == 1 && !first);
      sizes[i] = reuse ? bestsize : SplitSize(points[i]);
    }
    first = false;
    const unsigned k = std::min_element(sizes, sizes + num) - sizes;
    bestsize = sizes[k];
    if (bestsize > lastsize) break;
    if (k + 1 < num) to = points[k + 1];
    if (k > 0) from = points[k - 1];
    best = points[k];
    lastsize = bestsize;
  }
  if (to - from <= num && options_.numiterations > 8) {
    for (size_t i = from; i < to; i++) {
      const size_t size = SplitSize(i);
      if (size < bestsize) {
        bestsize = size;
        best = i;
      }
    }
  }
  return BlockSize(total_) <= bestsize ? start_ : best;
}

}  // namespace

std::vector<size_t> SplitTokens(const ZopfliOptions& options, const LZ77Symbols& symbols) {
  std::vector<size_t> splits;
  /* The parts that are left to split. */
  std::vector<std::pair<size_t, size_t> > ranges;
  ranges.push_back({0, symbols.size()});
  while (!ranges.empty()) {
    const std::pair<size_t, size_t> range = ranges.back();
    ranges.pop_back();
    if (range.second - range.first < 2) continue;
    const size_t split = RangeSplitter(options, symbols, range.first, range.second).Find();
    if (split <= range.first + 1) continue;
    splits.push_back(split);
    ranges.push_back({split, range.second});
    ranges.push_back({range.first, split});
  }
  std::sort(splits.begin(), splits.end());
  return splits;
}

std::vector<InputBlock> SplitInput(const ZopfliOptions& options, const LZ77Symbols& symbols, size_t start, size_t end) {
  std::vector<size_t> splits;
  if (end - start >= options.noblocksplit) splits = SplitTokens(options, symbols);
  splits.push_back(symbols.size());

  std::vector<InputBlock> blocks;
  size_t token = 0;
  for (size_t split : splits) {
    blocks.emplace_back();
    InputBlock& block = blocks.back();
    symbols.Count(token, split, &block.stats.counts);
    CalculateStatistics(&block.stats);
    block.start = start;
    for (; token < split; token++) start += symbols.length(token);
    block.end = start;
  }
  assert(start == end);
  return blocks;
}
