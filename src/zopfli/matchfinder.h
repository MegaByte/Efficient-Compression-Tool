/* Two match finders: one with a sorted list of all strings, and a faster one with hash chains. */

#ifndef ZOPFLI_MATCHFINDER_H_
#define ZOPFLI_MATCHFINDER_H_

#include <stddef.h>
#include <stdint.h>

#include <memory>
#include <vector>

#include "util.h"

/* Finds the matches at one position after the other. */
class MatchFinder {
 public:
  virtual ~MatchFinder() = default;

  virtual const unsigned char* position() const = 0;

  /* Stores the matches at this position with increasing length and distance, as pairs of these. They
  do not go beyond end. Returns the number of values, and goes to the next position. */
  virtual unsigned GetMatches(const unsigned char* end, uint16_t* matches) = 0;

  /* Goes to a later position. */
  virtual void Skip(size_t num) = 0;
};

/*
Finds the closest match of each length, except where a longer one is as close.

It sorts all strings in a part of the data at once, up to their end. Strings that start with the same
bytes are next to each other then, so for each start that several strings share there is an interval
in the list. These intervals are nested, and form a tree. The intervals that contain a string are its
matches: the shared bytes are the length, and the last string so far in the interval is the closest
one.
*/
class TreeMatchFinder : public MatchFinder {
 public:
  /* Starts with the matches at start. They can be in the last ZOPFLI_WINDOW_SIZE - 1 bytes, but not
  before the start of the data. */
  TreeMatchFinder(const unsigned char* data, const unsigned char* start, const unsigned char* end)
      : data_(data), end_(end) { Load(start); }

  const unsigned char* position() const override { return text_ + pos_ - 1; }
  unsigned GetMatches(const unsigned char* end, uint16_t* matches) override;
  void Skip(size_t num) override;

 private:
  /* A node of the tree is the length of an interval in the upper bits, and its number in the others. */
  enum : uint32_t { kLengthShift = 23, kNumberMask = (1u << kLengthShift) - 1 };
  /* The size of a part, which includes the window before it. */
  enum { PART_SIZE = 1 << 18 };
  /* Matches with distances up to this one are found without the tree. */
  enum { MAX_SHORT = 4 };

  struct Interval {
    uint32_t parent;  /* The node of the interval that contains it. */
    uint32_t last;  /* The last position in it so far. */
  };
  /* The lengths of the matches with short distances, up to 255. */
  struct ShortMatches {
    unsigned char lengths[MAX_SHORT];
    unsigned Longest() const;
  };

  void Load(const unsigned char* start);
  void BuildTree(size_t size);
  void FindShortMatches(size_t size);
  unsigned LongestLater(uint32_t pos) const;

  const unsigned char* const data_;
  const unsigned char* const end_;
  const unsigned char* text_;  /* The start of this part. */
  /* The position in the part. They start with 1, because 0 means that there is none. */
  uint32_t pos_;
  uint32_t last_;  /* The first position for which the next part is necessary. */

  std::vector<Interval> intervals_;
  std::vector<uint32_t> nodes_;  /* For each position, the smallest interval with it. */
  std::vector<int32_t> order_;  /* The list. */
  std::vector<ShortMatches> short_;
};

/* Only compares the last few strings with the same first bytes. */
class ChainMatchFinder : public MatchFinder {
 public:
  /* Starts with the matches at start, which can be as far away as those of the other one. */
  ChainMatchFinder(const unsigned char* data, const unsigned char* start);
  ~ChainMatchFinder() override;

  const unsigned char* position() const override { return position_; }
  unsigned GetMatches(const unsigned char* end, uint16_t* matches) override;
  void Skip(size_t num) override { position_ += num; }

 private:
  struct Chains;

  const std::unique_ptr<Chains> chains_;
  const unsigned char* position_;
  /* The last match. */
  ptrdiff_t dist_ = 0;
  const unsigned char* matchend_ = 0;
};

#endif  /* ZOPFLI_MATCHFINDER_H_ */
