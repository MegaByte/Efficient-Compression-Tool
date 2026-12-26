//
//  deflatesize.h
//  Efficient Compression Tool
//
//  Estimates how large data gets with deflate, to compare filters.
//

#ifndef ECT_PNG_DEFLATESIZE_H_
#define ECT_PNG_DEFLATESIZE_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

struct LZ77Token;

namespace png {

struct MatchTables;

/* Searches for matches like zlib, but only calculates the size of the result. The data can come in
   parts, and several variants of the next part can be compared. All data together must not be
   larger than kMaxSize. */
class DeflateSize {
 public:
  struct Settings {
    bool lazy;  // looks for a better match at the next position before it uses one
    /* How long to search, see deflateTune() in zlib. */
    unsigned good, insert, nice, chain;
    /* Whether the size is exactly that of zlib. If not, it is based on the entropy, which is faster and
       usually better for comparing single rows. */
    bool exact = false;
    /* Like in zlib. Without exact, these are always 15 and 8. */
    unsigned window_bits = 15, memory = 8;
    /* Whether lazy matching uses matches of up to 5 bytes, like zlib without Z_FILTERED. They are
       rarely better than literals for filtered images. */
    bool short_matches = false;
  };

  /* maxpart is the largest size for Try() after the end of the last Add(). */
  DeflateSize(const Settings& settings, size_t maxpart);
  ~DeflateSize();
  DeflateSize(DeflateSize&&);

  /* Appends the literals and matches to this, for an exact size of lazy matching. */
  void Record(std::vector<LZ77Token>* tokens) { tokens_ = tokens; }

  /* Starts with new data. There have to be kPadding readable bytes after the end. */
  void Start(const unsigned char* data);
  /* Continues with the data up to this position. */
  void Add(size_t end);
  /* The size if the data ended here, in bits / 256. This does not change the state, so the data
     after the end of the last Add() can still change. insert has to be 258. For an exact size of
     lazy matching, the bytes after the end have to be 0. */
  uint64_t Try(size_t end);
  /* The final size. Only Start() is possible after this. */
  uint64_t Finish(size_t end);

  enum : uint32_t { kPadding = 272, kMaxSize = 1u << 30 };

 private:
  enum { kNumLitLens = 286, kNumDists = 30 };

  struct State {
    uint32_t position;
    uint32_t base;  // the first position in the buffer of zlib, which holds two windows
    /* The match at the last position. */
    uint32_t length, match;
    bool pending;  // the byte at the last position has no symbol yet
    uint64_t size;  // of the finished blocks, in bits if it is exact, or else in bits / 256
    /* The block so far. */
    uint32_t blockstart, symbols, matches;
    int32_t blocksize;  // the part of the size that depends on the counts
    uint16_t litlens[kNumLitLens], dists[kNumDists];
  };

  template <bool kExact> void AddLiteral(unsigned char byte);
  template <bool kExact> void AddMatch(unsigned length, unsigned distance);
  template <bool kExact> void FinishBlock();
  void MoveWindow(uint32_t position, uint32_t end);
  unsigned FindLazy(uint32_t position, uint32_t candidate, unsigned best, uint32_t end, uint32_t* match) const;
  template <bool kExact> void RunGreedy(uint32_t end, bool last);
  template <bool kExact> void RunLazy(uint32_t end, bool last);
  void Run(uint32_t end, bool last);

  std::vector<LZ77Token>* tokens_ = 0;
  const Settings settings_;
  const uint32_t window_, maxdistance_;
  const uint32_t blocksymbols_;  // the number of symbols in each block but the last
  const uint32_t hashmask_;
  uint32_t mask_;  // for previous_
  /* Positions continue to increase with new data, so that old entries of the tables are
     outside of the window and do not have to be removed. */
  const unsigned char* data_ = 0;  // the byte at position 0
  uint32_t start_ = 0;
  std::unique_ptr<MatchTables> tables_;
  State state_;
};

}  // namespace png

#endif /* ECT_PNG_DEFLATESIZE_H_ */
