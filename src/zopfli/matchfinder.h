/* A match finder with binary trees.
2009-04-22 : Igor Pavlov : Public domain */

/*Modified by Felix Hanau*/

#ifndef ZOPFLI_MATCHFINDER_H_
#define ZOPFLI_MATCHFINDER_H_

#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <vector>

#include "match.h"
#include "util.h"

/*
Finds matches of increasing length and distance. For each hash of 3 bytes, the positions in
the window are in a binary tree that is sorted by the bytes that follow them, with the last
one at the root.

Matches are stored as pairs of a length and a distance. The functions to find them return
the number of these values, and go to the next position.
*/
class MatchFinder {
 public:
  MatchFinder(const unsigned char* start, const unsigned char* end) : p_(start), end_(end), nodes_(kHashSize + 2 * ZOPFLI_WINDOW_SIZE) {}

  const unsigned char* position() const { return p_; }

  /* Changes the end, but not to an earlier position. */
  void set_end(const unsigned char* end) { end_ = end; }

  unsigned GetMatches(uint16_t* matches) {
    const size_t left = end_ - p_;
    if (left < ZOPFLI_MIN_MATCH) return 0;
    return Search<true>(std::min<size_t>(left, ZOPFLI_MAX_MATCH), 0, matches);
  }

  /* The same if there is a match of the maximum length with the distance dist. */
  unsigned GetMatchesUpTo(unsigned dist, uint16_t* matches) { return Search<true>(ZOPFLI_MAX_MATCH, dist, matches); }

  /* The same if there is a match with distance 1, and more than ZOPFLI_MAX_MATCH bytes are left. */
  unsigned GetMatchesInRun(uint16_t* matches);

  /* Goes to a later position. */
  void Skip(size_t num) {
    for (; num; num--) {
      const size_t left = end_ - p_;
      if (left < ZOPFLI_MIN_MATCH) Next();
      else Search<false>(std::min<size_t>(left, ZOPFLI_MAX_MATCH), 0, 0);
    }
  }

  /* The same if all of the positions have a match of the maximum length with distance 1. */
  void SkipInRun(size_t num) {
    if (num > ZOPFLI_WINDOW_SIZE) {
      /* Only the last position is in the window. */
      *this = MatchFinder(p_ + num - 1, end_);
      Skip(1);
      return;
    }
    uint32_t* const root = Root();
    for (; num; num--) {
      *root = pos_;
      const uint32_t* const previous = Node(pos_ - 1);
      std::copy(previous, previous + 2, Node(pos_));
      Next();
    }
  }

 private:
  enum { kHashLog = 15, kHashSize = 1 << kHashLog };

  void Next() {
    p_++;
    pos_++;
  }

  /* The last position with the same hash. */
  uint32_t* Root() { return &nodes_[HashBytes(ECTLoadLE24(p_)) >> (32 - kHashLog)]; }

  /* The positions with bytes that are smaller, and larger, than those of pos. */
  uint32_t* Node(uint32_t pos) { return &nodes_[kHashSize + 2 * (pos & ZOPFLI_WINDOW_MASK)]; }

  template <bool store> unsigned Search(unsigned limit, unsigned lastdist, uint16_t* matches);

  const unsigned char* p_;
  const unsigned char* end_;
  /* The number of p_. Starting with this number makes 0 a position outside of the window. */
  uint32_t pos_ = ZOPFLI_WINDOW_SIZE;
  /* The last position for each hash, and then the nodes. */
  std::vector<uint32_t> nodes_;
};

/*
Adds the current position as the new root, and divides the tree into smaller and larger
strings on the way. Finds matches up to the length limit, and only up to lastdist unless it
is 0.
*/
template <bool store>
inline unsigned MatchFinder::Search(unsigned limit, unsigned lastdist, uint16_t* matches) {
  const unsigned char* const p = p_;
  const uint32_t pos = pos_;
  uint32_t* const root = Root();
  uint32_t match = *root;
  *root = pos;
  /* Where to put the next smaller and larger string, and how many bytes of the last ones
  are equal. All of the strings that are left have at least the smaller number. */
  uint32_t* smaller = Node(pos);
  uint32_t* larger = smaller + 1;
  unsigned smallerlength = 0;
  unsigned largerlength = 0;
  unsigned best = ZOPFLI_MIN_MATCH - 1;
  unsigned numvalues = 0;

  for (;;) {
    const unsigned dist = pos - match;
    if (dist >= ZOPFLI_WINDOW_SIZE) {
      *smaller = *larger = 0;
      break;
    }
    uint32_t* const node = Node(match);
    const unsigned char* const other = p - dist;
    unsigned length = std::min(smallerlength, largerlength);
    if (store && dist == lastdist) {
      length = limit;
    } else if (other[length] == p[length]) {
      length++;
      if (length < limit && other[length] == p[length]) length = GetMatch(&p[length], &other[length], p + limit) - p;
    }
    if (store && length > best) {
      best = length;
      matches[numvalues++] = length;
      matches[numvalues++] = dist;
    }
    if (length == limit) {
      *smaller = node[0];
      *larger = node[1];
      break;
    }
    if (other[length] < p[length]) {
      *smaller = match;
      smaller = &node[1];
      match = *smaller;
      smallerlength = length;
    } else {
      *larger = match;
      larger = &node[0];
      match = *larger;
      largerlength = length;
    }
  }
  Next();
  return numvalues;
}

/* Like Search, but fast for trees that consist of long runs of the same byte. */
inline unsigned MatchFinder::GetMatchesInRun(uint16_t* matches) {
  enum { LIMIT = ZOPFLI_MAX_MATCH };
  const unsigned char* const p = p_;
  const uint32_t pos = pos_;
  uint32_t* const root = Root();
  uint32_t match = *root;
  *root = pos;
  uint32_t* smaller = Node(pos);
  uint32_t* larger = smaller + 1;
  unsigned smallerlength = 0;
  unsigned largerlength = 0;
  unsigned numvalues = 0;

  const unsigned runlength = GetMatch(p, p - 1, p + LIMIT) - p;
  unsigned best = runlength;
  const uint64_t run = p[0] * 0x0101010101010101ULL;
  /* The first position in the window, and 8 bytes for reading. */
  const unsigned char* const windowstart = p - std::min<uint32_t>(pos - ZOPFLI_WINDOW_SIZE, ZOPFLI_WINDOW_SIZE - 1) + 8;

  for (bool first = true;; first = false) {
    const unsigned dist = pos - match;
    if (dist >= ZOPFLI_WINDOW_SIZE) {
      *smaller = *larger = 0;
      break;
    }
    uint32_t* const node = Node(match);
    const unsigned char* const other = p - dist;
    unsigned length = std::min(smallerlength, largerlength);
    if (first) {
      length = runlength;
    } else if (other[length] == p[length]) {
      length++;
      if (length < LIMIT && other[length] == p[length]) length = GetMatch(&p[length], &other[length], p + LIMIT) - p;
    }
    if (first || length > best) {
      best = length;
      matches[numvalues++] = length;
      matches[numvalues++] = dist;
    }
    if (length == LIMIT) {
      *smaller = node[0];
      *larger = node[1];
      break;
    }

    /* If the same run is before the other position, the ones in it have the same order. */
    uint32_t last = match;
    const bool issmaller = other[length] < p[length];
    if (!first && length < runlength) {
      const unsigned char* const start = std::max(windowstart, other - (runlength - length));
      const unsigned char* q = other;
      while (q > start && ECTLoadU64(q - 8) == run) q -= 8;
      last -= std::min<unsigned>(other - q, runlength - 1 - length);
    }
    if (issmaller) {
      do {
        *smaller = match;
        smaller = &Node(match)[1];
        match = *smaller;
        smallerlength = length++;
      } while (match >= last);
    } else {
      do {
        *larger = match;
        larger = &Node(match)[0];
        match = *larger;
        largerlength = length++;
      } while (match >= last);
    }
  }
  Next();
  return numvalues;
}

#endif  /* ZOPFLI_MATCHFINDER_H_ */
