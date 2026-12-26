//
//  huffman.cpp
//  Efficient Compression Tool
//

#include "huffman.h"

#include <assert.h>
#include <stdint.h>

#include <algorithm>

namespace {

enum { MAX_SYMBOLS = 288, MAX_BITS = 15 };

/* A count in the upper bits, and the symbol. */
typedef uint64_t CountedSymbol;
uint64_t Count(CountedSymbol symbol) { return symbol >> 9; }
unsigned Symbol(CountedSymbol symbol) { return symbol & 511; }

/* The usual algorithm for n >= 2 symbols that are sorted by their counts. Returns false if a
length is above the limit. */
bool GetUnlimitedCode(const CountedSymbol* symbols, unsigned n, unsigned maxbits, unsigned* lengths) {
  /* The inner nodes. Their counts increase in the order of their creation, so the next one to
  use is always the first that is left. If counts are equal, nodes go before symbols. */
  uint64_t counts[MAX_SYMBOLS - 1];
  uint16_t parents[MAX_SYMBOLS - 1];
  uint16_t symbolparents[MAX_SYMBOLS];
  unsigned symbol = 0;
  unsigned node = 0;
  for (unsigned i = 0; i < n - 1; i++) {
    counts[i] = 0;
    for (int k = 0; k < 2; k++) {
      if (symbol < n && (node == i || Count(symbols[symbol]) < counts[node])) {
        counts[i] += Count(symbols[symbol]);
        symbolparents[symbol++] = i;
      } else {
        counts[i] += counts[node];
        parents[node++] = i;
      }
    }
  }

  unsigned char depths[MAX_SYMBOLS - 1];
  depths[n - 2] = 0;
  for (unsigned i = n - 2; i--;) {
    depths[i] = depths[parents[i]] + 1;
    if (depths[i] >= maxbits) return false;
  }
  for (unsigned i = 0; i < n; i++) lengths[Symbol(symbols[i])] = depths[symbolparents[i]] + 1;
  return true;
}

/* The package-merge algorithm of Larmore and Hirschberg. */
void GetLimitedCode(const CountedSymbol* symbols, unsigned n, unsigned maxbits, unsigned* lengths) {
  /* The list for each length has all symbols, and packages of two entries of the previous
  list, sorted by their counts. */
  uint64_t counts[2][2 * MAX_SYMBOLS];
  bool ispackage[MAX_BITS][2 * MAX_SYMBOLS];
  unsigned size = 0;
  for (unsigned bits = 0; bits < maxbits; bits++) {
    const uint64_t* const previous = counts[~bits & 1];
    uint64_t* const current = counts[bits & 1];
    const unsigned numpackages = size / 2;
    unsigned symbol = 0;
    unsigned package = 0;
    for (size = 0; symbol < n || package < numpackages; size++) {
      const uint64_t sum = package < numpackages ? previous[2 * package] + previous[2 * package + 1] : UINT64_MAX;
      ispackage[bits][size] = symbol == n || sum <= Count(symbols[symbol]);
      if (ispackage[bits][size]) package++;
      else symbol++;
      current[size] = ispackage[bits][size] ? sum : Count(symbols[symbol - 1]);
    }
  }

  /* The solution are the first 2 * n - 2 entries of the last list. The length of a symbol is
  the number of lists from which it is used. */
  for (unsigned i = 0; i < n; i++) lengths[Symbol(symbols[i])] = 0;
  unsigned used = 2 * n - 2;
  for (unsigned bits = maxbits; bits--;) {
    const unsigned numpackages = std::count(ispackage[bits], ispackage[bits] + used, true);
    for (unsigned i = 0; i < used - numpackages; i++) lengths[Symbol(symbols[i])]++;
    used = 2 * numpackages;
  }
}

/* Sorts symbols that are in the order of their numbers by their counts. */
void SortByCount(CountedSymbol* symbols, unsigned n) {
  uint64_t all = 0;
  for (unsigned i = 0; i < n; i++) all |= symbols[i];
  CountedSymbol buffer[MAX_SYMBOLS];
  CountedSymbol* from = symbols;
  CountedSymbol* to = buffer;
  for (unsigned shift = 9; shift < 64 && all >> shift; shift += 8) {
    uint16_t starts[256] = {0};
    for (unsigned i = 0; i < n; i++) starts[from[i] >> shift & 255]++;
    unsigned start = 0;
    for (uint16_t& s : starts) {
      const unsigned size = s;
      s = start;
      start += size;
    }
    for (unsigned i = 0; i < n; i++) to[starts[from[i] >> shift & 255]++] = from[i];
    std::swap(from, to);
  }
  if (from != symbols) std::copy(from, from + n, symbols);
}

}  // namespace

void GetHuffmanCode(const size_t* counts, unsigned n, unsigned maxbits, unsigned* lengths) {
  CountedSymbol symbols[MAX_SYMBOLS];
  unsigned numsymbols = 0;
  assert(n <= MAX_SYMBOLS && maxbits <= MAX_BITS);
  for (unsigned i = 0; i < n; i++) {
    lengths[i] = 0;
    if (counts[i]) symbols[numsymbols++] = (uint64_t)counts[i] << 9 | i;
  }
  assert(numsymbols <= 1u << maxbits);
  if (numsymbols == 1) lengths[Symbol(symbols[0])] = 1;
  if (numsymbols < 2) return;
  if (numsymbols < 64) std::sort(symbols, symbols + numsymbols);
  else SortByCount(symbols, numsymbols);
  if (!GetUnlimitedCode(symbols, numsymbols, maxbits, lengths)) GetLimitedCode(symbols, numsymbols, maxbits, lengths);
}
