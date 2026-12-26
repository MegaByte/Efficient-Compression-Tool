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

#include "tree.h"

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>

#include <algorithm>

#include "huffman.h"

const unsigned char kCodeLengthOrder[19] = {
  16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

void GetFixedCodeLengths(CodeLengths* lengths) {
  for (unsigned i = 0; i < kNumLitLens; i++) {
    lengths->litlens[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
  }
  for (unsigned i = 0; i < kNumDists; i++) lengths->dists[i] = 5;
}

namespace {

/* Returns the length without the zeros at the end. */
int TrimZeros(int length, const size_t* counts) {
  while (length && !counts[length - 1]) length--;
  return length;
}

/* Marks at least 5 zeros or 7 other equal counts in a row, which are good already. */
void MarkRuns(int length, const size_t* counts, bool* marks) {
  for (int start = 0, i = 1; i <= length; i++) {
    if (i < length && counts[i] == counts[start]) continue;
    if (i - start >= (counts[start] ? 7 : 5)) std::fill(marks + start, marks + i, true);
    start = i;
  }
}

/* Sets the counts from start to end to their average if there are at least 4. */
void MergeCounts(size_t* counts, int start, int end) {
  const int stride = end - start;
  if (stride < 4) return;
  size_t sum = 0;
  for (int i = start; i < end; i++) sum += counts[i];
  size_t average = (sum + stride / 2) / stride;
  if (!average && sum) average = 1;
  std::fill(counts + start, counts + end, average);
}

size_t Difference(size_t x, size_t y) { return x > y ? x - y : y - x; }

/* Makes neighbors equal if the counts are similar. */
void SmoothCounts(int length, size_t* counts) {
  bool marks[kNumLitLens] = {false};
  length = TrimZeros(length, counts);
  if (!length) return;
  MarkRuns(length, counts, marks);

  int start = 0;
  size_t limit = counts[0];
  for (int i = 0; i <= length; i++) {
    if (i < length && !marks[i] && Difference(counts[i], limit) < 4) continue;
    MergeCounts(counts, start, i);
    start = i;
    if (i < length - 3) {
      limit = (counts[i] + counts[i + 1] + counts[i + 2] + counts[i + 3] + 2) / 4;
    } else if (i < length) {
      limit = counts[i];
    }
  }
}

/* The same with a newer method, from Brotli. */
void SmoothCountsBrotli(int length, size_t* counts) {
  bool marks[kNumLitLens] = {false};
  length = TrimZeros(length, counts);
  if (!length) return;
  MarkRuns(length, counts, marks);

  /* The limit is multiplied by 256. */
  auto first_limit = [&](int i) {return 256 * (counts[i] + counts[i + 1] + counts[i + 2]) / 3 + 420;};
  int start = 0;
  size_t limit = first_limit(0);
  size_t sum = 0;
  for (int i = 0; i <= length; i++) {
    if (i == length || marks[i] || (i && marks[i - 1]) || Difference(256 * counts[i], limit) >= 1240) {
      MergeCounts(counts, start, i);
      start = i;
      sum = 0;
      if (i < length - 2) limit = first_limit(i);
      else if (i < length) limit = 256 * counts[i];
    }
    if (i < length) {
      sum += counts[i];
      const size_t stride = i - start + 1;
      if (stride >= 4) limit = (256 * sum + stride / 2) / stride + (stride == 4 ? 120 : 0);
    }
  }
}

/* Zlib 1.2.1 and older fail if there is no distance code, and some mobile phones need two.
This adds codes that are not used, which rarely needs more space. */
void AddMissingDistCodes(CodeLengths* lengths) {
  const int num = std::count_if(lengths->dists, lengths->dists + 30, [](unsigned length) {return length > 0;});
  if (num == 0) lengths->dists[0] = lengths->dists[1] = 1;
  if (num == 1) lengths->dists[lengths->dists[0] ? 1 : 0] = 1;
}

void GetValidCodeLengths(const SymbolCounts& counts, int maxbits, CodeLengths* lengths) {
  GetHuffmanCode(counts.litlens, kNumLitLens, maxbits, lengths->litlens);
  GetHuffmanCode(counts.dists, kNumDists, maxbits, lengths->dists);
  AddMissingDistCodes(lengths);
}

/* The code lengths of a block as one sequence, which is what gets encoded. */
struct LengthSequence {
  unsigned char lengths[kNumLitLens + kNumDists];
  unsigned size;
  unsigned hlit, hdist;
  /* The runs of equal lengths. */
  struct Run {
    unsigned char length;
    uint16_t count;
  } runs[kNumLitLens + kNumDists];
  unsigned numruns = 0;

  explicit LengthSequence(const CodeLengths& code) : hlit(29), hdist(29) {
    while (hlit && !code.litlens[256 + hlit]) hlit--;
    while (hdist && !code.dists[hdist]) hdist--;
    std::copy(code.litlens, code.litlens + 257 + hlit, lengths);
    std::copy(code.dists, code.dists + hdist + 1, lengths + 257 + hlit);
    size = 257 + hlit + hdist + 1;
    for (unsigned i = 0, count; i < size; i += count) {
      for (count = 1; i + count < size && lengths[i + count] == lengths[i];) count++;
      runs[numruns++] = {lengths[i], (uint16_t)count};
    }
  }
};

/* Which symbols a simple encoding of the code lengths uses. */
enum {
  USE_16 = 1,  /* 3 to 6 times the previous length */
  USE_17 = 2,  /* 3 to 10 zeros */
  USE_18 = 4,  /* 11 to 138 zeros */
  SPLIT_8 = 8,  /* 8 repetitions as 4 + 4 instead of 6 + 1 + 1 */
  SPLIT_7 = 16  /* 7 repetitions as 4 + 3 instead of 6 + 1 */
};

/* The most lengths of these symbols that GetBestTreeEncoding() remembers. */
enum { MAX_KNOWN = 64 };

/* Encodes the lengths with the longest repetitions, and calls emit(symbol, extra, times). */
template <class Emit>
void EncodeSimple(const LengthSequence& sequence, unsigned flags, const Emit& emit) {
  for (unsigned i = 0; i < sequence.numruns; i++) {
    const unsigned length = sequence.runs[i].length;
    unsigned count = sequence.runs[i].count;
    if (!length) {
      for (; flags & USE_18 && count >= 11; count -= std::min(count, 138u)) {
        emit(18, std::min(count, 138u) - 11, 1);
      }
      for (; flags & USE_17 && count >= 3; count -= std::min(count, 10u)) {
        emit(17, std::min(count, 10u) - 3, 1);
      }
    }
    if (flags & USE_16 && count >= 4) {
      emit(length, 0, 1);
      count--;
      while (count >= 3) {
        unsigned repeat = std::min(count, 6u);
        if ((count == 8 && flags & SPLIT_8) || (count == 7 && flags & SPLIT_7)) repeat = 4;
        emit(16, repeat - 3, 1);
        count -= repeat;
      }
    }
    if (count) emit(length, 0, count);
  }
}

/* Sets the lengths for the symbols that encode the lengths, and returns the size. */
size_t FinishTreeEncoding(const size_t* counts, unsigned* lengths, unsigned* hclen) {
  GetHuffmanCode(counts, 19, 7, lengths);
  *hclen = 15;
  while (*hclen && !counts[kCodeLengthOrder[*hclen + 3]]) (*hclen)--;
  size_t size = 14 + (*hclen + 4) * 3;
  for (unsigned i = 0; i < 19; i++) size += lengths[i] * counts[i];
  return size + counts[16] * 2 + counts[17] * 3 + counts[18] * 7;
}

/*
Finds the smallest encoding of the lengths if the symbols have the given prices, with the
shortest path from each position to the end.

A 16 right after a 17 or 18 repeats a zero. Apple's libcompression and the decmpfs decoder
of the macOS kernel repeat the last length before these instead. If that is not zero, the
code is invalid for them. zlib, libdeflate and ImageIO follow the standard. With
applecompat, this does not use the sequence. EncodeSimple never uses it.
*/
void FindTreeEncoding(const LengthSequence& sequence, const unsigned* prices, bool applecompat, TreeEncoding* encoding, size_t* counts) {
  enum { MAX_SIZE = kNumLitLens + kNumDists };
  struct Step {
    unsigned cost;
    unsigned char symbol;
    unsigned char length;
  };
  const unsigned size = sequence.size;
  const unsigned char* lengths = sequence.lengths;
  Step steps[MAX_SIZE + 1];  /* The best way from each position to the end. */
  steps[size].cost = 0;
  Step others[MAX_SIZE + 1];  /* The same without a 16 as the first symbol. */
  others[size].cost = 0;
  const Step* const afterzeros = applecompat ? others : steps;

  unsigned zeros = 0;
  /* The positions that an 18 can lead to and that can still be the best ones, sorted by position.
  Their costs decrease, so the last one is the best. */
  uint16_t targets[MAX_SIZE + 1];
  unsigned firsttarget = MAX_SIZE + 1;
  unsigned lasttarget = MAX_SIZE;
  for (unsigned i = size; i--;) {
    Step best = {prices[lengths[i]] + steps[i + 1].cost, lengths[i], 1};
    auto consider = [&](unsigned symbol, unsigned cost, unsigned length) {
      if (cost < best.cost) best = {cost, (unsigned char)symbol, (unsigned char)length};
    };
    zeros = lengths[i] ? 0 : std::min(zeros + 1, 138u);
    for (unsigned n = 3; n <= std::min(zeros, 10u); n++) consider(17, prices[17] + 3 + afterzeros[i + n].cost, n);
    if (zeros == 11) {
      firsttarget = MAX_SIZE + 1;
      lasttarget = MAX_SIZE;
    }
    if (zeros >= 11) {
      while (firsttarget <= lasttarget && afterzeros[targets[firsttarget]].cost >= afterzeros[i + 11].cost) firsttarget++;
      targets[--firsttarget] = i + 11;
      while (targets[lasttarget] > i + zeros) lasttarget--;
      consider(18, prices[18] + 7 + afterzeros[targets[lasttarget]].cost, targets[lasttarget] - i);
    }
    others[i] = best;
    for (unsigned n = 1; i && n <= 6 && i + n <= size && lengths[i + n - 1] == lengths[i - 1]; n++) {
      const unsigned cost = prices[16] + 2 + steps[i + n].cost;
      if (n >= 3 && (cost < best.cost || (cost == best.cost && best.symbol > 16))) best = {cost, 16, (unsigned char)n};
    }
    steps[i] = best;
  }

  std::fill(counts, counts + 19, 0);
  encoding->numsymbols = 0;
  unsigned last = 0;
  for (unsigned i = 0; i < size;) {
    const Step& step = last > 16 ? afterzeros[i] : steps[i];
    last = step.symbol;
    encoding->symbols[encoding->numsymbols] = step.symbol;
    encoding->extra[encoding->numsymbols] = step.symbol < 16 ? 0 : step.length - (step.symbol == 18 ? 11 : 3);
    encoding->numsymbols++;
    counts[step.symbol]++;
    i += step.length;
  }
}

}  // namespace

void OptimizeCountsForRle(SymbolCounts* counts) {
  SmoothCountsBrotli(kNumLitLens, counts->litlens);
  SmoothCountsBrotli(kNumDists, counts->dists);
}

size_t GetSymbolSize(const SymbolCounts& counts, const CodeLengths& lengths) {
  size_t size = 0;
  for (unsigned i = 0; i < 286; i++) size += lengths.litlens[i] * counts.litlens[i];
  for (unsigned i = 265; i < 285; i++) size += (i - 261) / 4 * counts.litlens[i];
  for (unsigned i = 0; i < 30; i++) size += (lengths.dists[i] + GetDistSymbolExtraBits(i)) * counts.dists[i];
  return size;
}

size_t GetCodeLengths(const SymbolCounts& counts, CodeLengths* lengths) {
  SymbolCounts optimized = counts;
  OptimizeCountsForRle(&optimized);
  GetValidCodeLengths(optimized, 15, lengths);
  return GetSymbolSize(counts, *lengths);
}

void GetBestCodeLengths(const SymbolCounts& counts, CodeLengths* best) {
  /* Changed counts can have a smaller encoding of the lengths, and so can a lower limit. */
  SymbolCounts variants[3] = {counts, counts, counts};
  OptimizeCountsForRle(&variants[0]);
  SmoothCounts(kNumLitLens, variants[1].litlens);
  SmoothCounts(kNumDists, variants[1].dists);

  size_t bestsize = SIZE_MAX;
  const SymbolCounts* bestvariant = 0;
  auto consider = [&](const SymbolCounts& variant, int maxbits) {
    CodeLengths lengths;
    GetValidCodeLengths(variant, maxbits, &lengths);
    const size_t size = GetSymbolSize(counts, lengths) + GetTreeSize(lengths, 2);
    if (size < bestsize) {
      bestsize = size;
      bestvariant = &variant;
      *best = lengths;
      return true;
    }
    return size == bestsize;
  };
  for (const SymbolCounts& variant : variants) consider(variant, 15);
  /* A limit that is not below the longest length changes nothing. */
  const auto longest = [&]() {
    return (int)std::max(*std::max_element(best->litlens, best->litlens + kNumLitLens), *std::max_element(best->dists, best->dists + kNumDists));
  };
  for (int maxbits = std::min(longest(), 15) - 1; maxbits > 8 && consider(*bestvariant, maxbits); maxbits--) {}
}

size_t GetTreeSize(const CodeLengths& lengths, unsigned effort) {
  static const unsigned char kFlags[] = {
    USE_16 | USE_17 | USE_18,
    0, USE_16, USE_17, USE_16 | USE_17, USE_18, USE_16 | USE_18, USE_17 | USE_18, USE_16 | SPLIT_8 | SPLIT_7,
    USE_16 | SPLIT_8, USE_16 | USE_17 | SPLIT_8, USE_16 | USE_18 | SPLIT_8, USE_16 | USE_17 | USE_18 | SPLIT_8,
    USE_16 | SPLIT_7, USE_16 | USE_17 | SPLIT_7, USE_16 | USE_18 | SPLIT_7, USE_16 | USE_17 | USE_18 | SPLIT_7,
    USE_16 | USE_17 | SPLIT_8 | SPLIT_7, USE_16 | USE_18 | SPLIT_8 | SPLIT_7, USE_16 | USE_17 | USE_18 | SPLIT_8 | SPLIT_7
  };
  const LengthSequence sequence(lengths);
  size_t best = SIZE_MAX;
  size_t counts[sizeof(kFlags)][19];
  const unsigned num = effort == 0 ? 1 : effort == 1 ? 9 : sizeof(kFlags);
  for (unsigned i = 0; i < num; i++) {
    std::fill(counts[i], counts[i] + 19, 0);
    EncodeSimple(sequence, kFlags[i], [&](unsigned symbol, unsigned, unsigned times) {counts[i][symbol] += times;});
    /* Many of them often have the same symbols. */
    if (std::any_of(counts, counts + i, [&](const size_t* other) {return std::equal(other, other + 19, counts[i]);})) continue;
    unsigned codelengths[19];
    unsigned hclen;
    best = std::min(best, FinishTreeEncoding(counts[i], codelengths, &hclen));
  }
  return best;
}

size_t GetDynamicBlockSize(const LZ77Token* tokens, size_t numtokens, unsigned effort) {
  SymbolCounts counts;
  CodeLengths lengths;
  CountSymbols(tokens, numtokens, &counts);
  const size_t size = GetCodeLengths(counts, &lengths);
  return 3 + size + GetTreeSize(lengths, effort);
}

size_t GetFixedBlockSize(const LZ77Token* tokens, size_t numtokens) {
  SymbolCounts counts;
  CodeLengths lengths;
  CountSymbols(tokens, numtokens, &counts);
  GetFixedCodeLengths(&lengths);
  return 3 + GetSymbolSize(counts, lengths);
}

void GetBestTreeEncoding(const CodeLengths& lengths, bool applecompat, bool fast, TreeEncoding* best) {
  /* The best symbols depend on their code lengths, and these on the symbols, so this
  alternates between them until nothing improves. The result depends on the start. */
  const LengthSequence sequence(lengths);
  best->size = SIZE_MAX;
  /* The prices only depend on the lengths of the symbols, and the same ones come up again and again.
  What followed from these was not smaller than the best one so far. */
  struct Known {
    unsigned lengths[19];
    unsigned next[19];
    size_t size;
  } known[MAX_KNOWN];
  unsigned numknown = 0;
  for (unsigned start = 0; start <= 10; start++) {
    /* These are most often the best ones. */
    if (fast && start != 4 && start != 7 && start != 10) continue;
    TreeEncoding encoding;
    size_t counts[19] = {0};
    encoding.hlit = sequence.hlit;
    encoding.hdist = sequence.hdist;
    encoding.numsymbols = 0;
    if (start < 10) {
      const unsigned flags = start < 8 ? start : (start == 8 ? SPLIT_8 : SPLIT_8 | SPLIT_7) | 7;
      EncodeSimple(sequence, flags, [&](unsigned symbol, unsigned extra, unsigned times) {
        counts[symbol] += times;
        for (; times; times--) {
          encoding.symbols[encoding.numsymbols] = symbol;
          encoding.extra[encoding.numsymbols++] = extra;
        }
      });
    } else {
      std::fill(counts, counts + 19, 1);
    }
    encoding.size = FinishTreeEncoding(counts, encoding.lengths, &encoding.hclen);
    if (start == 10) encoding.size = SIZE_MAX;
    if (encoding.size < best->size) *best = encoding;

    for (size_t lastsize = encoding.size;; lastsize = encoding.size) {
      const Known* const end = &known[numknown];
      const Known* const same = std::find_if((const Known*)known, end, [&](const Known& k) {return std::equal(k.lengths, k.lengths + 19, encoding.lengths);});
      if (same != end) {
        std::copy(same->next, same->next + 19, encoding.lengths);
        encoding.size = same->size;
      } else {
        Known& added = known[numknown < MAX_KNOWN ? numknown++ : MAX_KNOWN - 1];
        std::copy(encoding.lengths, encoding.lengths + 19, added.lengths);
        unsigned prices[19];
        for (unsigned i = 0; i < 19; i++) prices[i] = encoding.lengths[i] ? encoding.lengths[i] : 15;
        FindTreeEncoding(sequence, prices, applecompat, &encoding, counts);
        encoding.size = FinishTreeEncoding(counts, encoding.lengths, &encoding.hclen);
        std::copy(encoding.lengths, encoding.lengths + 19, added.next);
        added.size = encoding.size;
        if (encoding.size < best->size) *best = encoding;
      }
      if (encoding.size >= lastsize) break;
    }
  }
}
