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

#include "refine.h"

#include <float.h>
#include <limits.h>

#include <algorithm>
#include <functional>

#include "blocksplitter.h"
#include "treesearch.h"
#include "../parallel.h"

namespace {

/* The prices of tokens in bits. Symbols without a code are possible, but expensive. */
struct Prices {
  float literals[256];
  float lengths[ZOPFLI_MAX_MATCH + 1];
  float distsymbols[30];

  explicit Prices(const CodeLengths& code) {
    auto price = [](unsigned length) {return length ? length : 15;};
    for (unsigned i = 0; i < 256; i++) literals[i] = price(code.litlens[i]);
    for (unsigned i = ZOPFLI_MIN_MATCH; i <= ZOPFLI_MAX_MATCH; i++) {
      lengths[i] = price(code.litlens[GetLengthSymbol(i)]) + GetLengthExtraBits(i);
    }
    for (unsigned i = 0; i < 30; i++) distsymbols[i] = price(code.dists[i]) + GetDistSymbolExtraBits(i);
  }

  float Dist(unsigned dist) const { return distsymbols[GetDistSymbol(dist)]; }
  float Match(unsigned length, unsigned dist) const { return lengths[length] + Dist(dist); }
};

/* Replaces matches for which literals are cheaper. Returns false if there are none, and does not set
result then. */
bool ReplaceMatches(const unsigned char* in, size_t start, const CodeLengths& code, const LZ77Store& tokens, LZ77Store* result) {
  const Prices prices(code);
  bool changed = false;
  for (size_t i = 0; i < tokens.size(); i++) {
    const LZ77Token t = tokens[i];
    bool replace = false;
    if (t.dist && t.litlen <= 12) {
      float price = 0;
      replace = true;
      for (unsigned k = 0; k < t.litlen; k++) {
        replace &= code.litlens[in[start + k]] > 0;
        price += prices.literals[in[start + k]];
      }
      replace &= price < prices.Match(t.litlen, t.dist);
    }
    if (replace) {
      if (!changed) {
        result->reserve(tokens.size() + tokens.size() / 8);
        result->assign(tokens.begin(), tokens.begin() + i);
        changed = true;
      }
      for (unsigned k = 0; k < t.litlen; k++) result->push_back({in[start + k], 0});
    } else if (changed) {
      result->push_back(t);
    }
    start += t.length();
  }
  return changed;
}

/* The number of tokens in a run of matches with several distances that is worth a search. */
enum { MIN_RUN = 3, MAX_RUN = 6 };
/* The most distances and bytes for the search. */
enum { MAX_RUN_DISTS = 4, MAX_RUN_BYTES = 65536 };

/*
Finds the cheapest way to encode size bytes after start with literals and matches with the
given distances, and appends it to result. Returns its price.
*/
class RunSearch {
 public:
  RunSearch() {
    for (unsigned length = ZOPFLI_MIN_MATCH; length <= ZOPFLI_MAX_MATCH; length++) {
      /* All lengths with the same symbol have the same price, so only the longest one of
      each is of interest. */
      if (length == ZOPFLI_MAX_MATCH || GetLengthSymbol(length) != GetLengthSymbol(length + 1)) {
        longest_[numsymbols_++] = length;
      }
    }
  }

  float Run(const unsigned char* in, size_t start, size_t size, const Prices& prices, const uint16_t* dists,
            unsigned numdists, LZ77Store* result) {
    const unsigned char* const bytes = &in[start];
    costs_.assign(size + 1, 0);
    steps_.assign(size, {0, 0});
    unsigned extents[MAX_RUN_DISTS] = {0};  /* The longest matches at the current position. */
    float distprices[MAX_RUN_DISTS];
    for (unsigned d = 0; d < numdists; d++) distprices[d] = prices.Dist(dists[d]);

    for (size_t i = size; i--;) {
      float best = prices.literals[bytes[i]] + costs_[i + 1];
      LZ77Token step = {bytes[i], 0};
      for (unsigned d = 0; d < numdists; d++) {
        const unsigned dist = dists[d];
        const bool same = start + i >= dist && bytes[i] == in[start + i - dist];
        const unsigned extent = same ? std::min(extents[d] + 1, (unsigned)ZOPFLI_MAX_MATCH) : 0;
        extents[d] = extent;
        if (extent < ZOPFLI_MIN_MATCH) continue;
        /* Shorter matches than with the last 5 symbols do not help. */
        unsigned k = GetLengthSymbol(extent) - 257;
        for (unsigned left = 5; left; left--, k--) {
          const unsigned length = std::min(longest_[k], extent);
          const float cost = prices.lengths[length] + distprices[d] + costs_[i + length];
          if (cost < best) {
            best = cost;
            step = {(uint16_t)length, (uint16_t)dist};
          }
          if (!k) break;
        }
      }
      costs_[i] = best;
      steps_[i] = step;
    }

    for (size_t i = 0; i < size; i += steps_[i].length()) result->push_back(steps_[i]);
    return costs_[0];
  }

 private:
  unsigned longest_[29];
  unsigned numsymbols_ = 0;
  std::vector<float> costs_;
  std::vector<LZ77Token> steps_;
};

/* Encodes runs of matches in the cheapest way with the distances that they already have.
Runs for which this rarely helps are skipped, unless all is set or they have one of the
length symbols avoid1 and avoid2. Returns whether anything changed. */
bool OptimizeRuns(const unsigned char* in, size_t start, const Prices& prices, LZ77Store* tokens,
                  bool all = false, unsigned avoid1 = 0, unsigned avoid2 = 0) {
  RunSearch search;
  LZ77Store result;
  result.reserve(tokens->size());
  bool changed = false;
  const size_t numtokens = tokens->size();
  const LZ77Token* t = tokens->data();
  for (size_t i = 0; i < numtokens;) {
    if (!t[i].dist) {
      result.push_back(t[i++]);
      start++;
      continue;
    }
    uint16_t dists[MAX_RUN_DISTS];
    unsigned numdists = 0;
    size_t end = i;
    size_t size = 0;
    float price = 0;
    bool avoid = false;
    for (; end < numtokens && t[end].dist; end++) {
      size += t[end].litlen;
      price += prices.Match(t[end].litlen, t[end].dist);
      if (numdists < MAX_RUN_DISTS && std::find(dists, dists + numdists, t[end].dist) == dists + numdists) {
        dists[numdists++] = t[end].dist;
      }
      const unsigned symbol = GetLengthSymbol(t[end].litlen);
      avoid |= symbol == avoid1 || symbol == avoid2;
    }
    const size_t first = result.size();
    const bool useful = numdists > 1 && end - i >= MIN_RUN && end - i <= MAX_RUN;
    if (size <= MAX_RUN_BYTES && (useful || all || avoid) &&
        search.Run(in, start, size, prices, dists, numdists, &result) + 1e-4f < price) {
      changed = true;
    } else {
      result.resize(first);
      result.insert(result.end(), t + i, t + end);
    }
    start += size;
    i = end;
  }
  if (changed) tokens->swap(result);
  return changed;
}

/* Moves the boundary between two adjacent matches, or joins them, if that is cheaper.
Returns whether anything changed. */
bool OptimizePairs(const unsigned char* in, size_t start, const Prices& prices, LZ77Store* tokens) {
  LZ77Token* const t = tokens->data();
  bool changed = false;
  size_t last = 0;  /* The tokens up to this one are final, except for joining it. */
  size_t pos = start;
  for (size_t i = 1; i < tokens->size(); i++) {
    LZ77Token& a = t[last];
    LZ77Token& b = t[i];
    if (!a.dist || !b.dist) {
      pos += a.length();
      t[++last] = b;
      continue;
    }
    const unsigned total = a.litlen + b.litlen;
    const unsigned char* const p = &in[pos];

    /* The longest first match, and the shortest one so that the second one can start
    after it. */
    unsigned longest = a.litlen;
    while (longest < std::min<unsigned>(total, ZOPFLI_MAX_MATCH) && p[longest] == *(p + longest - a.dist)) longest++;
    unsigned shortest = a.litlen;
    while (shortest > 0 && total - (shortest - 1) <= ZOPFLI_MAX_MATCH && pos + shortest - 1 >= b.dist &&
           p[shortest - 1] == *(p + shortest - 1 - b.dist)) shortest--;

    float best = prices.Match(a.litlen, a.dist) + prices.Match(b.litlen, b.dist);
    unsigned length = a.litlen;
    unsigned joined = 0;
    const unsigned first = std::max<unsigned>(shortest, ZOPFLI_MIN_MATCH);
    for (unsigned k = first; k <= longest && k + ZOPFLI_MIN_MATCH <= total; k++) {
      const float price = prices.Match(k, a.dist) + prices.Match(total - k, b.dist);
      if (price < best) {
        best = price;
        length = k;
      }
    }
    if (total <= ZOPFLI_MAX_MATCH) {
      for (unsigned dist : {longest == total ? a.dist : 0, shortest == 0 ? b.dist : 0}) {
        if (dist && prices.Match(total, dist) < best) {
          best = prices.Match(total, dist);
          joined = dist;
        }
      }
    }
    if (joined) {
      a = {(uint16_t)total, (uint16_t)joined};
      changed = true;
      continue;
    }
    changed |= length != a.litlen;
    a.litlen = length;
    pos += length;
    t[++last] = {(uint16_t)(total - length), b.dist};
  }
  tokens->resize(tokens->empty() ? 0 : last + 1);
  return changed;
}

/* A block with some known properties. */
struct RefinedBlock {
  size_t start;
  LZ77Store tokens;
  SymbolCounts counts;
  size_t size;  /* An estimate. */
  bool changed = false;
};

class Refiner {
 public:
  Refiner(const ZopfliOptions& options, const unsigned char* in) : options_(options), in_(in) {}

  /* Estimates the size of a block with these symbols. */
  size_t GetSize(const SymbolCounts& counts) const {
    CodeLengths lengths;
    const size_t size = GetCodeLengths(counts, &lengths) + GetTreeSize(lengths, options_.searchext);
    GetFixedCodeLengths(&lengths);
    return 3 + std::min(size, GetSymbolSize(counts, lengths));
  }

  void Update(RefinedBlock* block) const {
    CountSymbols(block->tokens.data(), block->tokens.size(), &block->counts);
    block->size = GetSize(block->counts);
  }

  /* Finds the final encoding of the tokens. */
  Block Encode(size_t start, LZ77Store tokens) const;

  /* Improves the final encoding with a slower search. */
  void ImproveCode(Block* block) const;

  void Join(std::vector<RefinedBlock>* blocks) const;
  bool MoveBoundary(RefinedBlock* a, RefinedBlock* b) const;
  void OptimizeMatches(RefinedBlock* block) const;
  void Split(const RefinedBlock& block, std::vector<RefinedBlock>* result) const;
  void AvoidRareLengths(const RefinedBlock& block, Block* best) const;
  bool MoveFinalBoundary(Block* a, Block* b) const;

 private:
  const ZopfliOptions& options_;
  const unsigned char* const in_;
};

SymbolCounts Add(const SymbolCounts& a, const SymbolCounts& b) {
  SymbolCounts sum;
  for (unsigned i = 0; i < kNumLitLens; i++) sum.litlens[i] = a.litlens[i] + b.litlens[i];
  for (unsigned i = 0; i < kNumDists; i++) sum.dists[i] = a.dists[i] + b.dists[i];
  sum.litlens[256] = 1;
  return sum;
}

SymbolCounts Subtract(const SymbolCounts& a, const SymbolCounts& b) {
  SymbolCounts difference;
  for (unsigned i = 0; i < kNumLitLens; i++) difference.litlens[i] = a.litlens[i] - b.litlens[i];
  for (unsigned i = 0; i < kNumDists; i++) difference.dists[i] = a.dists[i] - b.dists[i];
  difference.litlens[256] = 1;
  return difference;
}

/* Joins neighbors if that is smaller. The block splitter only had a rough estimate of the
tokens. */
void Refiner::Join(std::vector<RefinedBlock>* blocks) const {
  for (RefinedBlock& block : *blocks) block.changed = true;
  for (bool again = true; again;) {
    again = false;
    std::vector<RefinedBlock> result;
    result.push_back(std::move((*blocks)[0]));
    for (size_t i = 1; i < blocks->size(); i++) {
      RefinedBlock& a = result.back();
      RefinedBlock& b = (*blocks)[i];
      if (a.changed || b.changed) {
        const SymbolCounts counts = Add(a.counts, b.counts);
        const size_t size = GetSize(counts);
        if (size < a.size + b.size) {
          a.tokens.insert(a.tokens.end(), b.tokens.begin(), b.tokens.end());
          a.counts = counts;
          a.size = size;
          a.changed = again = true;
          continue;
        }
      }
      result.push_back(std::move(b));
    }
    blocks->swap(result);
    if (!again) break;
  }
}

/* Moves the boundary between two neighbors to a better place. Returns whether it did. */
bool Refiner::MoveBoundary(RefinedBlock* a, RefinedBlock* b) const {
  LZ77Store tokens(a->tokens);
  tokens.insert(tokens.end(), b->tokens.begin(), b->tokens.end());
  const size_t oldsplit = a->tokens.size();
  size_t split = oldsplit;
  const SymbolCounts total = Add(a->counts, b->counts);

  size_t step = 1;
  while (step * 2 < tokens.size()) step *= 2;
  while (step) {
    bool improved = false;
    for (bool forward : {false, true}) {
      if (forward ? split + step >= tokens.size() : split <= step) continue;
      const size_t candidate = forward ? split + step : split - step;
      SymbolCounts moved, first, second;
      CountSymbols(&tokens[std::min(split, candidate)], step, &moved);
      first = forward ? Add(a->counts, moved) : Subtract(a->counts, moved);
      second = Subtract(total, first);
      const size_t size1 = GetSize(first);
      const size_t size2 = GetSize(second);
      if (size1 + size2 < a->size + b->size) {
        split = candidate;
        a->counts = first;
        a->size = size1;
        b->counts = second;
        b->size = size2;
        improved = true;
        break;
      }
    }
    if (!improved) step /= 2;
  }

  if (split == oldsplit) return false;
  a->tokens.assign(tokens.begin(), tokens.begin() + split);
  b->tokens.assign(tokens.begin() + split, tokens.end());
  b->start = a->start + GetByteSize(a->tokens.data(), split);
  return true;
}

/* Changes how runs of matches are divided if that is smaller. */
void Refiner::OptimizeMatches(RefinedBlock* block) const {
  for (int round = 0; round < 3; round++) {
    CodeLengths code;
    GetCodeLengths(block->counts, &code);
    const Prices prices(code);
    RefinedBlock changed;
    changed.start = block->start;
    changed.tokens = block->tokens;
    bool any = OptimizePairs(in_, block->start, prices, &changed.tokens);
    any |= OptimizeRuns(in_, block->start, prices, &changed.tokens);
    if (!any) return;
    Update(&changed);
    if (changed.size >= block->size) return;
    *block = std::move(changed);
  }
}

/* Splits a block where that is smaller, and appends the parts to result. */
void Refiner::Split(const RefinedBlock& block, std::vector<RefinedBlock>* result) const {
  RefinedBlock best[2];
  size_t bestsize = block.size;
  size_t bestsplit = 0;
  const std::vector<size_t> splits = SplitTokens(options_, LZ77Symbols(block.tokens.data(), block.tokens.size()));
  for (size_t split : splits) {
    SymbolCounts first;
    CountSymbols(block.tokens.data(), split, &first);
    const SymbolCounts second = Subtract(block.counts, first);
    const size_t size1 = GetSize(first);
    const size_t size2 = GetSize(second);
    if (size1 + size2 < bestsize) {
      bestsize = size1 + size2;
      bestsplit = split;
      best[0].counts = first;
      best[0].size = size1;
      best[1].counts = second;
      best[1].size = size2;
    }
  }
  if (!bestsplit) {
    result->push_back(block);
    return;
  }
  best[0].tokens.assign(block.tokens.begin(), block.tokens.begin() + bestsplit);
  best[1].tokens.assign(block.tokens.begin() + bestsplit, block.tokens.end());
  best[0].start = block.start;
  best[1].start = block.start + GetByteSize(block.tokens.data(), bestsplit);
  Split(best[0], result);
  Split(best[1], result);
}

Block Refiner::Encode(size_t start, LZ77Store tokens) const {
  Block block;
  block.start = start;
  block.tokens = std::move(tokens);
  SymbolCounts counts;
  CountSymbols(block.tokens.data(), block.tokens.size(), &counts);
  CodeLengths fixed;
  GetFixedCodeLengths(&fixed);
  const size_t fixedsize = 3 + GetSymbolSize(counts, fixed);

  GetCodeLengths(counts, &block.lengths);
  LZ77Store original, changed;
  for (unsigned i = 0; i < options_.replaceCodes; i++) {
    if (!ReplaceMatches(in_, start, block.lengths, block.tokens, &changed)) break;
    if (!i) original.swap(block.tokens);
    block.tokens.swap(changed);
    CountSymbols(block.tokens.data(), block.tokens.size(), &counts);
    GetCodeLengths(counts, &block.lengths);
  }
  if (options_.advanced) GetBestCodeLengths(counts, &block.lengths);
  GetBestTreeEncoding(block.lengths, options_.applecompat, options_.fast > 2, &block.tree);
  block.size = 3 + block.tree.size + GetSymbolSize(counts, block.lengths);

  block.fixed = fixedsize <= block.size;
  if (block.fixed) {
    block.size = fixedsize;
    if (!original.empty()) block.tokens.swap(original);
    block.lengths = fixed;
  }
  return block;
}

void Refiner::ImproveCode(Block* block) const {
  if (block->fixed || options_.advanced < 2) return;
  SymbolCounts counts;
  CountSymbols(block->tokens.data(), block->tokens.size(), &counts);
  if (ImproveCodeLengths(counts, options_.applecompat, &block->lengths, &block->tree)) {
    block->size = 3 + block->tree.size + GetSymbolSize(counts, block->lengths);
  }
}

/* Tries to do without length symbols that occur only once or twice, as this makes the
encoding of the code lengths smaller. best is the encoding of the block, and is replaced if
there is a smaller one. */
void Refiner::AvoidRareLengths(const RefinedBlock& block, Block* best) const {
  LZ77Store tokens = block.tokens;
  for (int round = 0; round < 2; round++) {
    SymbolCounts counts;
    CodeLengths code;
    CountSymbols(tokens.data(), tokens.size(), &counts);
    GetCodeLengths(counts, &code);

    /* The symbols to avoid, and at the highest level also pairs of them, and other
    changes. */
    std::vector<std::pair<unsigned, unsigned> > avoid;
    for (unsigned symbol = 257; symbol < 286 && avoid.size() < 4; symbol++) {
      if (counts.litlens[symbol] && counts.litlens[symbol] <= 2) avoid.push_back({symbol, symbol});
    }
    if (options_.searchext >= 3) {
      for (size_t i = 0, n = avoid.size(); i < n; i++) {
        for (size_t k = i + 1; k < n; k++) avoid.push_back({avoid[i].first, avoid[k].first});
      }
      avoid.push_back({0, 0});
    }

    LZ77Store besttokens;
    for (const std::pair<unsigned, unsigned>& symbols : avoid) {
      Prices prices(code);
      for (unsigned i = ZOPFLI_MIN_MATCH; i <= ZOPFLI_MAX_MATCH; i++) {
        const unsigned symbol = GetLengthSymbol(i);
        if (symbol == symbols.first || symbol == symbols.second) prices.lengths[i] = 1e9f;
      }
      LZ77Store changed = tokens;
      if (!OptimizeRuns(in_, block.start, prices, &changed, !symbols.first, symbols.first, symbols.second)) continue;
      Block encoded = Encode(block.start, changed);
      if (encoded.size < best->size) {
        *best = std::move(encoded);
        besttokens = std::move(changed);
      }
    }
    if (besttokens.empty()) return;
    tokens = std::move(besttokens);
  }
}

/* Moves the boundary between two neighbors to the best place for their codes. Returns whether
this makes them smaller. */
bool Refiner::MoveFinalBoundary(Block* a, Block* b) const {
  /* The length of the codes for a token, or 0 if there is a code missing. */
  auto price = [](const CodeLengths& code, LZ77Token t) -> int {
    if (!t.dist) return code.litlens[t.litlen];
    const unsigned length = code.litlens[GetLengthSymbol(t.litlen)];
    const unsigned dist = code.dists[GetDistSymbol(t.dist)];
    return length && dist ? length + dist : 0;
  };
  const size_t size = a->tokens.size();
  size_t split = size;
  long long best = 0;
  long long change = 0;
  for (size_t i = 0; i + 1 < b->tokens.size(); i++) {
    const int newprice = price(a->lengths, b->tokens[i]);
    if (!newprice) break;
    change += newprice - price(b->lengths, b->tokens[i]);
    if (change < best) {
      best = change;
      split = size + i + 1;
    }
  }
  change = 0;
  for (size_t i = size - 1; i > 0; i--) {
    const int newprice = price(b->lengths, a->tokens[i]);
    if (!newprice) break;
    change += newprice - price(a->lengths, a->tokens[i]);
    if (change < best) {
      best = change;
      split = i;
    }
  }
  if (split == size) return false;

  LZ77Store tokens(a->tokens);
  tokens.insert(tokens.end(), b->tokens.begin(), b->tokens.end());
  size_t start = a->start;
  for (Block* block : {a, b}) {
    /* Keep the codes unless new ones are better. */
    if (block == a) block->tokens.assign(tokens.begin(), tokens.begin() + split);
    else block->tokens.assign(tokens.begin() + split, tokens.end());
    block->start = start;
    start += GetByteSize(block->tokens.data(), block->tokens.size());
    SymbolCounts counts;
    CountSymbols(block->tokens.data(), block->tokens.size(), &counts);
    block->size = 3 + (block->fixed ? 0 : block->tree.size) + GetSymbolSize(counts, block->lengths);
    Block encoded = Encode(block->start, block->tokens);
    if (encoded.size < block->size) *block = std::move(encoded);
  }
  return true;
}

/* Calls move(i) for all i < n - 1, where i and i + 1 are neighbors, until it returns false
for all of them or maxpasses is reached. */
template <class Move> void MoveBoundaries(size_t n, unsigned threads, int maxpasses, const Move& move) {
  /* Neighbors can not be changed at the same time, so this alternates between the even and
  the odd boundaries. */
  bool moved = true;
  for (int pass = 0; pass < maxpasses && (moved || pass < 2); pass++) {
    std::vector<char> results(n);
    RunJobs(n / 2, threads, [&](size_t i) {
      const size_t k = i * 2 + pass % 2;
      results[k] = k + 1 < n && move(k);
    });
    moved = std::count(results.begin(), results.end(), 1) > 0;
  }
}

}  // namespace

void RefineBlocks(const ZopfliOptions& options, const unsigned char* in, std::vector<Block>* blocks) {
  const Refiner refiner(options, in);
  const unsigned threads = options.multithreading;
  /* For PNG, this takes too much time below -8. */
  const bool thorough = options.searchext >= 2 || (!options.isPNG && options.fast < 2);

  std::vector<RefinedBlock> refined(blocks->size());
  RunJobs(refined.size(), threads, [&](size_t i) {
    refined[i].start = (*blocks)[i].start;
    refined[i].tokens = std::move((*blocks)[i].tokens);
    if (thorough || refined.size() > 1) refiner.Update(&refined[i]);
  });
  refiner.Join(&refined);

  if (thorough) {
    MoveBoundaries(refined.size(), threads, 4, [&](size_t i) {return refiner.MoveBoundary(&refined[i], &refined[i + 1]);});
  }

  std::vector<std::vector<Block> > parts(refined.size());
  RunJobs(refined.size(), threads, [&](size_t i) {
    std::vector<RefinedBlock> split;
    if (thorough) {
      refiner.OptimizeMatches(&refined[i]);
      refiner.Split(refined[i], &split);
    } else {
      split.push_back(std::move(refined[i]));
    }
    for (RefinedBlock& block : split) {
      parts[i].push_back(refiner.Encode(block.start, thorough ? LZ77Store(block.tokens) : std::move(block.tokens)));
      if (thorough) refiner.AvoidRareLengths(block, &parts[i].back());
    }
  });
  blocks->clear();
  for (std::vector<Block>& part : parts) {
    for (Block& block : part) blocks->push_back(std::move(block));
  }

  if (options.fast) return;
  MoveBoundaries(blocks->size(), threads, 4, [&](size_t i) {return refiner.MoveFinalBoundary(&(*blocks)[i], &(*blocks)[i + 1]);});
  RunJobs(blocks->size(), threads, [&](size_t i) {refiner.ImproveCode(&(*blocks)[i]);});
}
