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
#include <vector>

namespace png {

/* Searches for matches like zlib, but only estimates the size of the result. The data can come in
   parts, and several variants of the next part can be compared. All data together must not be
   larger than kMaxSize. */
class DeflateSize {
 public:
  /* How long to search, see deflateTune() in zlib. */
  struct Settings {
    bool lazy;  // looks for a better match at the next position before it uses one
    unsigned good, insert, nice, chain;
  };

  /* maxpart is the largest size for Try() after the end of the last Add(). */
  DeflateSize(const Settings& settings, size_t maxpart);

  /* Starts with new data. There have to be kPadding readable bytes after the end. */
  void Start(const unsigned char* data);
  /* Continues with the data up to this position. */
  void Add(size_t end);
  /* The size if the data ended here, in bits / 256. This does not change the state, so the data
     after the end of the last Add() can still change. insert has to be 258. */
  uint64_t Try(size_t end);
  /* The final size. Only Start() is possible after this. */
  uint64_t Finish(size_t end);

  enum : uint32_t { kPadding = 272, kMaxSize = 1u << 30 };

 private:
  enum { kNumLitLens = 286, kNumDists = 30 };

  struct State {
    uint32_t position;
    /* The match at the last position. */
    uint32_t length, match;
    bool pending;  // the byte at the last position has no symbol yet
    uint64_t size;  // of the finished blocks
    /* The block so far. */
    uint32_t blockstart, symbols, matches;
    int32_t blocksize;  // the part of the size that depends on the counts
    uint16_t litlens[kNumLitLens], dists[kNumDists];
  };

  void AddLiteral(unsigned char byte);
  void AddMatch(unsigned length, unsigned distance);
  void FinishBlock();
  unsigned FindLazy(uint32_t candidate, unsigned best, uint32_t end);
  void RunGreedy(uint32_t end, bool last);
  void RunLazy(uint32_t end, bool last);
  void Run(uint32_t end, bool last);

  const Settings settings_;
  uint32_t mask_;
  /* Positions continue to increase with new data, so that old entries of the tables are
     outside of the window and do not have to be removed. */
  const unsigned char* data_ = 0;  // the byte at position 0
  uint32_t start_ = 0;
  /* The last position with each hash, and the one before each position. */
  std::vector<uint32_t> head_, previous_;
  State state_;
};

}  // namespace png

#endif /* ECT_PNG_DEFLATESIZE_H_ */
