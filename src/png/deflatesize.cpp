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
#include <mutex>

#include "../unaligned.h"
#include "../zopfli/lz77.h"
#include "../zopfli/match.h"

namespace png {

namespace {

enum { MIN_MATCH = 3, MAX_MATCH = 258, MIN_LOOKAHEAD = MAX_MATCH + MIN_MATCH + 1 };

/* The largest number of symbols in a block that is supported, which is that for memory = 8. */
enum { MAX_SYMBOLS = 16383 };

/* The size of a block with a good Huffman code is close to the entropy, which is
     n * log2(n) - sum of c * log2(c)
   bits for n symbols that occur c times each. The exact size would take longer to calculate than
   the matches of a short row, and chooses worse filters. The description of the code needs about
   kCodeSize bits for each symbol that occurs, and kHeaderSize for the rest. */
const double kCodeSize = 3.5;
const int kHeaderSize = 40;

struct Tables {
  uint32_t total[MAX_SYMBOLS + 2];  // n * log2(n) in bits / 256
  int16_t change[MAX_SYMBOLS + 1];  // how one more occurrence changes the size, without that of n
  unsigned char length_symbol[256];  // for length - 3
  unsigned char dist_symbol[512];  // for distance - 1, or that / 128 + 256
  unsigned char length_extra[29], dist_extra[30];  // the number of extra bits

  Tables() {
    double last = 0;
    total[0] = 0;
    for (unsigned n = 1; n < MAX_SYMBOLS + 2; n++) {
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

/* Gets the lengths of a Huffman code. They are the same as those of zlib, which matters because
   there can be several codes of the same size whose descriptions differ. There have to be n < 512
   counts. Returns the number of the last symbol that has a code. */
int GetCodeLengths(const uint16_t* counts, int n, int maxlength, unsigned char* lengths) {
  /* The nodes of the tree that have no parent yet. The upper bits of each are its count, and
     then its height, which decides if the counts are the same. The lower ones are its number. */
  enum { NODE_BITS = 10, HEIGHT_BITS = 5 };
  uint32_t heap[288];
  int size = 0, last = -1;
  for (int i = 0; i < n; i++) {
    lengths[i] = 0;
    if (counts[i]) {
      heap[++size] = (uint32_t)counts[i] << (NODE_BITS + HEIGHT_BITS) | i;
      last = i;
    }
  }
  /* A code has at least two symbols. */
  if (size < 2) {
    if (size) lengths[last] = 1;
    for (; size < 2; size++) lengths[last < 2 ? ++last : 0] = 1;
    return last;
  }

  const auto sift = [&](int k) {
    const uint32_t node = heap[k];
    for (int child = 2 * k; child <= size; child = 2 * k) {
      if (child < size && heap[child + 1] >> NODE_BITS <= heap[child] >> NODE_BITS) child++;
      if (node >> NODE_BITS <= heap[child] >> NODE_BITS) break;
      heap[k] = heap[child];
      k = child;
    }
    heap[k] = node;
  };
  for (int k = size / 2; k; k--) sift(k);
  uint16_t order[2 * 288], parent[2 * 288];  // the nodes, sorted by their counts
  int nodes = 0, next = n;
  while (size > 1) {
    const uint32_t a = heap[1];
    heap[1] = heap[size--];
    sift(1);
    const uint32_t b = heap[1];
    const unsigned mask = (1 << NODE_BITS) - 1, heights = (1 << HEIGHT_BITS) - 1;
    order[nodes++] = a & mask;
    order[nodes++] = b & mask;
    parent[a & mask] = parent[b & mask] = next;
    const uint32_t height = std::max(a >> NODE_BITS & heights, b >> NODE_BITS & heights) + 1;
    const uint32_t count = (a >> (NODE_BITS + HEIGHT_BITS)) + (b >> (NODE_BITS + HEIGHT_BITS));
    heap[1] = count << (NODE_BITS + HEIGHT_BITS) | height << NODE_BITS | next++;
    sift(1);
  }

  unsigned char depth[2 * 288];
  int numlengths[16] = {0};
  int overflow = 0;
  depth[next - 1] = 0;
  for (int i = nodes; i--;) {
    const int node = order[i];
    int length = depth[parent[node]] + 1;
    if (length > maxlength) {
      length = maxlength;
      overflow++;
    }
    depth[node] = length;
    if (node < n) numlengths[length]++;
  }
  if (overflow) {
    for (; overflow > 0; overflow -= 2) {
      int length = maxlength - 1;
      while (!numlengths[length]) length--;
      numlengths[length]--;
      numlengths[length + 1] += 2;
      numlengths[maxlength]--;
    }
    int i = 0;
    for (int length = maxlength; length; length--) {
      for (int k = numlengths[length]; k; i++) {
        if (order[i] >= n) continue;
        depth[order[i]] = length;
        k--;
      }
    }
  }
  for (int i = 0; i < nodes; i++) {
    if (order[i] < n) lengths[order[i]] = depth[order[i]];
  }
  return last;
}

/* Counts the symbols that describe these code lengths. */
void CountLengthSymbols(const unsigned char* lengths, int n, uint16_t* counts) {
  int before = -1;
  for (int i = 0; i < n;) {
    const int length = lengths[i];
    const int maxrun = !length ? 138 : length == before ? 6 : 7;
    int run = 1;
    while (run < maxrun && i + run < n && lengths[i + run] == length) run++;
    i += run;
    if (!length) {
      if (run < 3) counts[0] += run;
      else counts[run <= 10 ? 17 : 18]++;
    } else if (run < (length == before ? 3 : 4)) {
      counts[length] += run;
    } else {
      if (length != before) counts[length]++;
      counts[16]++;
    }
    before = length;
  }
}

/* The size of a block in bits, with the better one of a fixed and an own Huffman code. */
uint64_t GetBlockSize(uint16_t* litlens, const uint16_t* dists) {
  litlens[256] = 1;  // the end of the block
  uint64_t extra = 3;  // the type of the block, and the extra bits of the symbols
  uint64_t fixed = 0, dynamic = 0;
  for (int i = 8; i < 28; i++) extra += litlens[257 + i] * tables.length_extra[i];
  for (int i = 4; i < 30; i++) extra += dists[i] * tables.dist_extra[i];

  unsigned char lengths[286], distlengths[30];
  const int numlengths = GetCodeLengths(litlens, 286, 15, lengths) + 1;
  const int numdists = GetCodeLengths(dists, 30, 15, distlengths) + 1;
  for (int i = 0; i < 286; i++) {
    fixed += litlens[i] * (i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8);
    dynamic += litlens[i] * lengths[i];
  }
  for (int i = 0; i < 30; i++) {
    fixed += dists[i] * 5;
    dynamic += dists[i] * distlengths[i];
  }

  uint16_t counts[19] = {0};
  unsigned char codelengths[19];
  CountLengthSymbols(lengths, numlengths, counts);
  CountLengthSymbols(distlengths, numdists, counts);
  GetCodeLengths(counts, 19, 7, codelengths);
  for (int i = 0; i < 19; i++) dynamic += counts[i] * (codelengths[i] + (i < 16 ? 0 : i == 16 ? 2 : i == 17 ? 3 : 7));
  static const unsigned char kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
  int numcodes = 19;
  while (numcodes > 4 && !codelengths[kOrder[numcodes - 1]]) numcodes--;
  dynamic += 3 * numcodes + 14;
  /* zlib compares whole bytes. */
  return ((fixed + extra + 7) / 8 <= (dynamic + extra + 7) / 8 ? fixed : dynamic) + extra;
}

inline uint32_t Hash(const unsigned char* bytes) { return HashBytes(ECTLoadU32(bytes) & 0xffffff); }

}  // namespace

struct MatchTables {
  MatchTables(size_t heads, size_t size) : head(heads), previous(new uint32_t[size]), size(size) {}

  /* The last position with each hash. */
  std::vector<uint32_t> head;
  /* The position before each one with the same hash. Not initialized, as each entry is written before it
     is read. */
  std::unique_ptr<uint32_t[]> previous;
  size_t size;
  uint32_t next = 1;  // larger than all positions so far
};

namespace {

/* Tables that are not used at the moment. To allocate and clear them takes longer than the search in
   short data. */
struct UnusedTables {
  std::mutex mutex;
  std::vector<std::unique_ptr<MatchTables> > list;
};

UnusedTables& GetUnusedTables() {
  static UnusedTables unused;
  return unused;
}

std::unique_ptr<MatchTables> GetMatchTables(size_t heads, size_t size) {
  UnusedTables& unused = GetUnusedTables();
  {
    std::lock_guard<std::mutex> lock(unused.mutex);
    for (std::unique_ptr<MatchTables>& tables : unused.list) {
      if (tables->head.size() != heads || tables->size != size) continue;
      tables.swap(unused.list.back());
      std::unique_ptr<MatchTables> result = std::move(unused.list.back());
      unused.list.pop_back();
      return result;
    }
  }
  return std::unique_ptr<MatchTables>(new MatchTables(heads, size));
}

}  // namespace

DeflateSize::DeflateSize(const Settings& settings, size_t maxpart)
    : settings_(settings), window_(1u << settings.window_bits), maxdistance_(window_ - MIN_LOOKAHEAD),
      blocksymbols_((64u << settings.memory) - 1), hashmask_((128u << settings.memory) - 1) {
  /* The entries of a part that is only tried must not replace any that are still needed. */
  size_t size = window_;
  while (size < window_ + maxpart + MIN_LOOKAHEAD) size *= 2;
  tables_ = GetMatchTables(hashmask_ + 1, size);
  mask_ = size - 1;
}

DeflateSize::DeflateSize(DeflateSize&&) = default;

DeflateSize::~DeflateSize() {
  /* Larger ones are rare, and would only take memory. There are none after a move. */
  if (!tables_ || tables_->size > 1 << 16) return;
  if (data_) tables_->next = state_.position + MIN_LOOKAHEAD + 1;
  UnusedTables& unused = GetUnusedTables();
  std::lock_guard<std::mutex> lock(unused.mutex);
  unused.list.push_back(std::move(tables_));
}

void DeflateSize::Start(const unsigned char* data) {
  /* The new start is larger than all positions that are in the tables. */
  start_ = data_ ? state_.position + MIN_LOOKAHEAD + 1 : tables_->next;
  if (start_ > 1u << 31) {
    std::fill(tables_->head.begin(), tables_->head.end(), 0);
    start_ = 1;
  }
  data_ = data - start_;
  state_ = State();
  state_.position = state_.base = state_.blockstart = start_;
  state_.length = MIN_MATCH - 1;
}

template <bool kExact>
inline void DeflateSize::AddLiteral(unsigned char byte) {
  const unsigned count = state_.litlens[byte]++;
  if (!kExact) state_.blocksize += tables.change[count];
}

template <bool kExact>
inline void DeflateSize::AddMatch(unsigned length, unsigned distance) {
  distance--;
  const unsigned litlen = tables.length_symbol[length - MIN_MATCH];
  const unsigned dist = tables.dist_symbol[distance < 256 ? distance : 256 + (distance >> 7)];
  const unsigned count = state_.litlens[257 + litlen]++, distcount = state_.dists[dist]++;
  if (kExact) return;
  state_.blocksize += tables.change[count] + tables.change[distcount] + (tables.length_extra[litlen] + tables.dist_extra[dist]) * 256;
  state_.matches++;
}

template <bool kExact>
void DeflateSize::FinishBlock() {
  State& s = state_;
  /* A stored block has 4 more bytes than the data. */
  const uint64_t stored = s.position - s.blockstart + 4;
  if (kExact) {
    const uint64_t size = GetBlockSize(s.litlens, s.dists);
    /* zlib can only store data that is still in its buffer. The data starts at a full byte. */
    if (stored <= (size + 7) / 8 && s.blockstart >= s.base) s.size = (s.size + 3 + 7) / 8 * 8 + stored * 8;
    else s.size += size;
  } else {
    /* The symbol for the end of the block is not counted. */
    const uint32_t size = kHeaderSize * 256 + tables.total[s.symbols] + tables.total[s.matches] + s.blocksize +
                          SizeAboveEntropy(s.litlens, kNumLitLens, s.symbols) + SizeAboveEntropy(s.dists, kNumDists, s.matches);
    s.size += std::min<uint64_t>(size, stored * 2048);
  }
  s.blockstart = s.position;
  s.symbols = s.matches = 0;
  s.blocksize = 0;
  std::fill(s.litlens, s.litlens + kNumLitLens, 0);
  std::fill(s.dists, s.dists + kNumDists, 0);
}

/* zlib has a buffer for two windows, and drops the first one when it needs more data. */
inline void DeflateSize::MoveWindow(uint32_t position, uint32_t end) {
  const uint32_t before = position - state_.base, last = window_ + maxdistance_;
  if (before > last || (before == last && end - state_.base < 2 * window_)) state_.base += window_;
}

/* Returns the length of the longest match that is longer than best, or best if there is none. Sets
   found to its position. This
   searches for a string in the match that is rarer than its start, and follows the hash chain of
   that. */
inline unsigned DeflateSize::FindLazy(const uint32_t position, uint32_t candidate, unsigned best, uint32_t end, uint32_t* found) const {
  const uint32_t* const head = tables_->head.data();
  const uint32_t* const previous = tables_->previous.get();
  const uint32_t mask = mask_, hashmask = hashmask_;
  const unsigned char* const scan = data_ + position;
  const unsigned char* const last = data_ + std::min(end, position + MAX_MATCH);
  uint32_t limit = std::max(state_.base, position > maxdistance_ ? position - maxdistance_ : 0);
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
    const uint32_t other = head[Hash(scan + best - 2) & hashmask];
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
        *found = candidate;
        best = length;
        if (length >= nice) break;
        offset = 0;
        uint32_t next = previous[candidate & mask];
        const unsigned scanend = std::min(length - MIN_MATCH, position - candidate - 1);
        for (unsigned i = run - 3; i <= scanend; i++) {
          const uint32_t other = previous[(candidate + i) & mask];
          if (other + offset < next + i) {
            next = other;
            offset = i;
          }
        }
        const uint32_t other = head[Hash(scan + length - 2) & hashmask];
        if (other + offset < next + length - 2) {
          next = other;
          offset = length - 2;
        }
        limit += offset;
        candidate = next;
        continue;
      }
    }
    candidate = previous[candidate & mask];
  } while (candidate > limit && --chain);
  return best;
}

template <bool kExact>
void DeflateSize::RunGreedy(uint32_t end, bool last) {
  const unsigned char* const data = data_;
  uint32_t* const head = tables_->head.data();
  uint32_t* const previous = tables_->previous.get();
  const uint32_t mask = mask_, hashmask = hashmask_, maxdistance = maxdistance_;
  /* Matches can not start at the last two bytes. If more data follows, those have to wait. */
  const uint32_t matchend = end - MIN_MATCH + 1;
  const uint32_t lookahead = last ? 1 : kExact ? MIN_LOOKAHEAD : MIN_MATCH;
  uint32_t position = state_.position;
  unsigned symbolsleft = blocksymbols_ - state_.symbols;
  const auto insert = [=](uint32_t i) {
    uint32_t& h = head[Hash(data + i) & hashmask];
    const uint32_t candidate = h;
    previous[i & mask] = candidate;
    h = i;
    return candidate;
  };
  for (;;) {
    if (kExact) MoveWindow(position, end);
    if (end - position < lookahead) break;
    const uint32_t start = state_.base;
    const unsigned char* const scan = data + position;
    unsigned best = MIN_MATCH - 1;
    uint32_t candidate = 0, match = 0;
    if (position < matchend) candidate = insert(position);
    if (candidate > start && position - candidate <= maxdistance) {
      const unsigned char* const scanend = data + std::min(end, position + MAX_MATCH);
      const uint32_t limit = std::max(start, position > maxdistance ? position - maxdistance : 0);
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
      AddMatch<kExact>(best, position - match);
      const uint32_t next = position + best;
      if (best <= settings_.insert) {
        const uint32_t insertend = std::min(next, matchend);
        while (++position < insertend) insert(position);
      }
      position = next;
    } else {
      AddLiteral<kExact>(*scan);
      position++;
    }
    if (!--symbolsleft) {
      state_.position = position;
      state_.symbols = blocksymbols_;
      FinishBlock<kExact>();
      symbolsleft = blocksymbols_;
    }
  }
  state_.position = position;
  state_.symbols = blocksymbols_ - symbolsleft;
  if (last) FinishBlock<kExact>();
}

template <bool kExact>
void DeflateSize::RunLazy(uint32_t end, bool last) {
  const unsigned char* const data = data_;
  uint32_t* const head = tables_->head.data();
  uint32_t* const previous = tables_->previous.get();
  const uint32_t mask = mask_, hashmask = hashmask_, maxdistance = maxdistance_;
  const unsigned maxinsert = settings_.insert, shortest = settings_.short_matches ? MIN_MATCH : 6;
  std::vector<LZ77Token>* const tokens = kExact ? tokens_ : 0;
  /* Matches can not start at the last two bytes. If more data follows, those have to wait. */
  const uint32_t matchend = end - MIN_MATCH + 1;
  const uint32_t lookahead = last ? 1 : kExact ? MIN_LOOKAHEAD : MIN_MATCH;
  const auto insert = [=](uint32_t i) {
    uint32_t& h = head[Hash(data + i) & hashmask];
    const uint32_t candidate = h;
    previous[i & mask] = candidate;
    h = i;
    return candidate;
  };
  uint32_t position = state_.position, match = state_.match;
  unsigned length = state_.length, symbolsleft = blocksymbols_ - state_.symbols;
  bool pending = state_.pending;
  const auto finish_symbol = [&]() {
    if (--symbolsleft) return;
    state_.position = position;
    state_.symbols = blocksymbols_;
    FinishBlock<kExact>();
    symbolsleft = blocksymbols_;
  };
  for (;;) {
    if (kExact) MoveWindow(position, end);
    if (end - position < lookahead) break;
    const unsigned lastlength = length;
    const uint32_t lastmatch = match;
    length = MIN_MATCH - 1;
    if (position < matchend) {
      const uint32_t candidate = insert(position);
      if (candidate > state_.base && lastlength < maxinsert && position - candidate <= maxdistance) {
        length = FindLazy(position, candidate, lastlength, end, &match);
        if (length < shortest) length = MIN_MATCH - 1;
      }
    }
    if (lastlength >= MIN_MATCH && length <= lastlength) {
      const unsigned distance = position - 1 - lastmatch;
      AddMatch<kExact>(lastlength, distance);
      if (tokens) tokens->push_back({(uint16_t)lastlength, (uint16_t)distance});
      const uint32_t next = position + lastlength - 1;
      const uint32_t insertend = std::min(next, matchend);
      for (uint32_t i = position + 1; i < insertend; i++) insert(i);
      position = next;
      length = MIN_MATCH - 1;
      pending = false;
      finish_symbol();
    } else {
      if (pending) {
        AddLiteral<kExact>(data[position - 1]);
        if (tokens) tokens->push_back({data[position - 1], 0});
        finish_symbol();
      }
      pending = true;
      position++;
    }
  }
  state_.position = position;
  state_.match = match;
  state_.length = length;
  state_.pending = pending;
  state_.symbols = blocksymbols_ - symbolsleft;
  if (!last) return;
  if (pending) {
    AddLiteral<kExact>(data[position - 1]);
    if (tokens) tokens->push_back({data[position - 1], 0});
    state_.symbols++;
  }
  FinishBlock<kExact>();
}

void DeflateSize::Run(uint32_t end, bool last) {
  if (settings_.exact) {
    if (settings_.lazy) RunLazy<true>(end, last);
    else RunGreedy<true>(end, last);
  } else {
    if (settings_.lazy) RunLazy<false>(end, last);
    else RunGreedy<false>(end, last);
  }
}

void DeflateSize::Add(size_t end) { Run(start_ + end, false); }

uint64_t DeflateSize::Finish(size_t end) {
  Run(start_ + end, true);
  return settings_.exact ? (state_.size + 7) / 8 * 2048 : state_.size;
}

uint64_t DeflateSize::Try(size_t end) {
  const State before = state_;
  const uint64_t size = Finish(end);
  state_ = before;
  /* Remove the new positions from the table. */
  for (uint32_t i = start_ + end - MIN_MATCH; i >= before.position; i--) tables_->head[Hash(data_ + i) & hashmask_] = tables_->previous[i & mask_];
  return size;
}

}  // namespace png
