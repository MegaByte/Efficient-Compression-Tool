//
//  deflatesize.cpp
//  Efficient Compression Tool
//
//  Based on zlib by Jean-loup Gailly and Mark Adler, and on fast_zlib by Konstantin Nosov.
//  See licenses/LICENSE-zlib.txt and licenses/LICENSE-fast_zlib.txt.
//

#include "deflatesize.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "../unaligned.h"
#include "../zopfli/match.h"

namespace png {

namespace {

enum { MIN_MATCH = 3, MAX_MATCH = 258, MIN_LOOKAHEAD = MAX_MATCH + MIN_MATCH + 1 };

enum { BLOCK_SYMBOLS = 16383, HASH_BITS = 15, WINDOW = 32768, MAX_DISTANCE = WINDOW - MIN_LOOKAHEAD };

/* The size of a block with a good Huffman code is close to the entropy, which is
     n * log2(n) - sum of c * log2(c)
   bits for n symbols that occur c times each. The exact size would take longer to calculate than
   the matches of a short row, and chooses worse filters. The description of the code needs about
   kCodeSize bits for each symbol that occurs, and kHeaderSize for the rest. */
const double kCodeSize = 3.5;
const int kHeaderSize = 40;

struct Tables {
  uint32_t total[BLOCK_SYMBOLS + 2];  // n * log2(n) in bits / 256
  int16_t change[BLOCK_SYMBOLS + 1];  // how one more occurrence changes the size, without that of n
  unsigned char length_symbol[256];  // for length - 3
  unsigned char dist_symbol[512];  // for distance - 1, or that / 128 + 256
  unsigned char length_extra[29], dist_extra[30];  // the number of extra bits

  Tables() {
    double last = 0;
    total[0] = 0;
    for (unsigned n = 1; n < BLOCK_SYMBOLS + 2; n++) {
      const double value = n * std::log2((double)n);
      total[n] = (uint32_t)(value * 256 + 0.5);
      change[n - 1] = (int16_t)std::lround((n == 1 ? kCodeSize : last - value) * 256);
      last = value;
    }
    for (unsigned symbol = 0, i = 0; symbol < 28; symbol++) {
      length_extra[symbol] = symbol < 8 ? 0 : symbol / 4 - 1;
      for (unsigned k = 0; k < 1u << length_extra[symbol]; k++) length_symbol[i++] = symbol;
    }
    length_symbol[255] = 28;
    length_extra[28] = 0;
    for (unsigned symbol = 0, i = 0; symbol < 30; symbol++) {
      dist_extra[symbol] = symbol < 4 ? 0 : symbol / 2 - 1;
      for (unsigned k = 0; k < 1u << dist_extra[symbol]; k++, i++) dist_symbol[i < 256 ? i : 256 + (i >> 7)] = symbol;
    }
  }
};
const Tables tables;

/* A code needs at least 1 bit for each symbol, but the entropy is smaller than that if one symbol
   makes up most of a block, down to 0 if it is the only one. This is the difference for n symbols
   with these counts. */
uint32_t SizeAboveEntropy(const uint16_t* counts, size_t kinds, uint32_t n) {
  uint32_t most = 0;
  for (size_t i = 0; i < kinds; i++) most = std::max<uint32_t>(most, counts[i]);
  return most * 2 <= n ? 0 : n * 256 + tables.total[most] + tables.total[n - most] - tables.total[n];
}

inline uint32_t Hash(const unsigned char* bytes) {
  return HashBytes(ECTLoadU32(bytes) & 0xffffff) & ((1 << HASH_BITS) - 1);
}

}  // namespace

DeflateSize::DeflateSize(const Settings& settings, size_t maxpart)
    : settings_(settings), head_(1 << HASH_BITS) {
  /* The entries of a part that is only tried must not replace any that are still needed. */
  size_t size = WINDOW;
  while (size < WINDOW + maxpart) size *= 2;
  previous_.resize(size);
  mask_ = size - 1;
}

void DeflateSize::Start(const unsigned char* data) {
  /* The new start is larger than all positions that are in the tables. */
  start_ = data_ ? state_.position + MIN_LOOKAHEAD + 1 : 1;
  if (start_ > 1u << 31) {
    std::fill(head_.begin(), head_.end(), 0);
    start_ = 1;
  }
  data_ = data - start_;
  state_ = State();
  state_.position = state_.blockstart = start_;
  state_.length = MIN_MATCH - 1;
}

inline void DeflateSize::AddLiteral(unsigned char byte) {
  state_.blocksize += tables.change[state_.litlens[byte]++];
}

inline void DeflateSize::AddMatch(unsigned length, unsigned distance) {
  distance--;
  const unsigned litlen = tables.length_symbol[length - MIN_MATCH];
  const unsigned dist = tables.dist_symbol[distance < 256 ? distance : 256 + (distance >> 7)];
  state_.blocksize += tables.change[state_.litlens[257 + litlen]++] + tables.change[state_.dists[dist]++] +
                      (tables.length_extra[litlen] + tables.dist_extra[dist]) * 256;
  state_.matches++;
}

void DeflateSize::FinishBlock() {
  State& s = state_;
  /* The symbol for the end of the block is not counted. */
  const uint32_t size = kHeaderSize * 256 + tables.total[s.symbols] + tables.total[s.matches] + s.blocksize +
                        SizeAboveEntropy(s.litlens, kNumLitLens, s.symbols) + SizeAboveEntropy(s.dists, kNumDists, s.matches);
  /* A stored block has 4 more bytes than the data. */
  s.size += std::min<uint64_t>(size, (s.position - s.blockstart + 4) * (uint64_t)2048);
  s.blockstart = s.position;
  s.symbols = s.matches = 0;
  s.blocksize = 0;
  std::fill(s.litlens, s.litlens + kNumLitLens, 0);
  std::fill(s.dists, s.dists + kNumDists, 0);
}

/* Returns the length of the longest match that is longer than best, or best if there is none. This
   searches for a string in the match that is rarer than its start, and follows the hash chain of
   that. */
unsigned DeflateSize::FindLazy(uint32_t candidate, unsigned best, uint32_t end) {
  const uint32_t position = state_.position;
  const unsigned char* const scan = data_ + position;
  const unsigned char* const last = data_ + std::min(end, position + MAX_MATCH);
  uint32_t limit = std::max(start_, position > MAX_DISTANCE ? position - MAX_DISTANCE : 0);
  const unsigned nice = std::min(settings_.nice, end - position);
  unsigned chain = settings_.chain >= 256 ? settings_.chain * 3 / 4 : settings_.chain;
  if (best >= settings_.good) chain /= 4;
  const uint64_t start = ECTLoadU64(scan);

  /* A run of the same byte has the same hash everywhere. */
  unsigned run = 4;
  if ((uint32_t)start == ECTLoadU32(scan + 1)) {
    while (run < 252 && ECTLoadU64(scan + run) == ECTLoadU64(scan + run + 1)) run += 8;
    if (ECTLoadU32(scan + run) == ECTLoadU32(scan + run + 1)) run += 4;
  }

  uint32_t offset = 0;
  if (best >= MIN_MATCH) {
    const uint32_t other = head_[Hash(scan + best - 2)];
    if (other < candidate) {
      offset = best - 2;
      if (other <= limit + offset) return best;
      candidate = other;
      limit += offset;
    }
  }
  do {
    const unsigned char* match = data_ + candidate - offset;
    bool possible;
    if (best >= 7) possible = ECTLoadU64(match) == start && ECTLoadU64(match + best - 7) == ECTLoadU64(scan + best - 7);
    else if (best >= 3) possible = ECTLoadU32(match) == (uint32_t)start && ECTLoadU32(match + best - 3) == ECTLoadU32(scan + best - 3);
    else possible = (ECTLoadU32(match) & 0xffffff) == ((uint32_t)start & 0xffffff);
    if (possible) {
      const unsigned length = GetMatch(scan + MIN_MATCH, match + MIN_MATCH, last) - scan;
      if (length > best) {
        candidate -= offset;
        limit -= offset;
        state_.match = candidate;
        best = length;
        if (length >= nice) break;
        offset = 0;
        uint32_t next = previous_[candidate & mask_];
        const unsigned scanend = std::min(length - MIN_MATCH, position - candidate - 1);
        for (unsigned i = run - 3; i <= scanend; i++) {
          const uint32_t other = previous_[(candidate + i) & mask_];
          if (other + offset < next + i) {
            next = other;
            offset = i;
          }
        }
        const uint32_t other = head_[Hash(scan + length - 2)];
        if (other + offset < next + length - 2) {
          next = other;
          offset = length - 2;
        }
        limit += offset;
        candidate = next;
        continue;
      }
    }
    candidate = previous_[candidate & mask_];
  } while (candidate > limit && --chain);
  return best;
}

void DeflateSize::RunGreedy(uint32_t end, bool last) {
  const unsigned char* const data = data_;
  uint32_t* const head = head_.data();
  uint32_t* const previous = previous_.data();
  const uint32_t mask = mask_, start = start_;
  /* Matches can not start at the last two bytes. If more data follows, those have to wait. */
  const uint32_t matchend = end - MIN_MATCH + 1;
  const uint32_t runend = last ? end : matchend;
  uint32_t position = state_.position;
  unsigned symbolsleft = BLOCK_SYMBOLS - state_.symbols;
  const auto insert = [=](uint32_t i) {
    uint32_t& h = head[Hash(data + i)];
    const uint32_t candidate = h;
    previous[i & mask] = candidate;
    h = i;
    return candidate;
  };
  while (position < runend) {
    const unsigned char* const scan = data + position;
    unsigned best = MIN_MATCH - 1;
    uint32_t candidate = 0, match = 0;
    if (position < matchend) candidate = insert(position);
    if (candidate > start && position - candidate <= MAX_DISTANCE) {
      const unsigned char* const scanend = data + std::min(end, position + MAX_MATCH);
      const uint32_t limit = std::max(start, position > MAX_DISTANCE ? position - MAX_DISTANCE : 0);
      const unsigned nice = std::min(settings_.nice, end - position);
      const uint32_t first = ECTLoadU32(scan) << 8;
      unsigned chain = settings_.chain;
      do {
        const unsigned char* other = data + candidate;
        if (other[best] == scan[best] && ECTLoadU32(other) << 8 == first) {
          const unsigned length = GetMatch(scan + MIN_MATCH, other + MIN_MATCH, scanend) - scan;
          if (length > best) {
            best = length;
            match = candidate;
            if (length >= nice) break;
          }
        }
        candidate = previous[candidate & mask];
      } while (candidate > limit && --chain);
    }
    if (best >= MIN_MATCH) {
      AddMatch(best, position - match);
      const uint32_t next = position + best;
      if (best <= settings_.insert) {
        const uint32_t insertend = std::min(next, matchend);
        while (++position < insertend) insert(position);
      }
      position = next;
    } else {
      AddLiteral(*scan);
      position++;
    }
    if (!--symbolsleft) {
      state_.position = position;
      state_.symbols = BLOCK_SYMBOLS;
      FinishBlock();
      symbolsleft = BLOCK_SYMBOLS - state_.symbols;
    }
  }
  state_.position = position;
  state_.symbols = BLOCK_SYMBOLS - symbolsleft;
  if (last) FinishBlock();
}

void DeflateSize::RunLazy(uint32_t end, bool last) {
  State& s = state_;
  const unsigned char* const data = data_;
  uint32_t* const head = head_.data();
  uint32_t* const previous = previous_.data();
  const uint32_t mask = mask_;
  /* Matches can not start at the last two bytes. If more data follows, those have to wait. */
  const uint32_t matchend = end - MIN_MATCH + 1;
  const uint32_t runend = last ? end : matchend;
  const auto insert = [=](uint32_t i) {
    uint32_t& h = head[Hash(data + i)];
    const uint32_t candidate = h;
    previous[i & mask] = candidate;
    h = i;
    return candidate;
  };
  while (s.position < runend) {
    const unsigned lastlength = s.length;
    const uint32_t lastmatch = s.match;
    s.length = MIN_MATCH - 1;
    if (s.position < matchend) {
      const uint32_t candidate = insert(s.position);
      if (candidate > start_ && lastlength < settings_.insert && s.position - candidate <= MAX_DISTANCE) {
        s.length = FindLazy(candidate, lastlength, end);
        /* Short matches are rarely better than literals for filtered images. */
        if (s.length <= 5) s.length = MIN_MATCH - 1;
      }
    }
    if (lastlength >= MIN_MATCH && s.length <= lastlength) {
      AddMatch(lastlength, s.position - 1 - lastmatch);
      const uint32_t next = s.position + lastlength - 1;
      const uint32_t insertend = std::min(next, matchend);
      for (uint32_t i = s.position + 1; i < insertend; i++) insert(i);
      s.position = next;
      s.length = MIN_MATCH - 1;
      s.pending = false;
      if (++s.symbols == BLOCK_SYMBOLS) FinishBlock();
    } else {
      if (s.pending) {
        AddLiteral(data[s.position - 1]);
        if (++s.symbols == BLOCK_SYMBOLS) FinishBlock();
      }
      s.pending = true;
      s.position++;
    }
  }
  if (!last) return;
  if (s.pending) {
    AddLiteral(data[s.position - 1]);
    s.symbols++;
  }
  FinishBlock();
}

void DeflateSize::Run(uint32_t end, bool last) {
  if (settings_.lazy) RunLazy(end, last);
  else RunGreedy(end, last);
}

void DeflateSize::Add(size_t end) { Run(start_ + end, false); }

uint64_t DeflateSize::Finish(size_t end) {
  Run(start_ + end, true);
  return state_.size;
}

uint64_t DeflateSize::Try(size_t end) {
  const State before = state_;
  const uint64_t size = Finish(end);
  state_ = before;
  /* Remove the new positions from the table. */
  for (uint32_t i = start_ + end - MIN_MATCH; i >= before.position; i--) head_[Hash(data_ + i)] = previous_[i & mask_];
  return size;
}

}  // namespace png
