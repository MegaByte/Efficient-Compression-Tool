/*
The sorting is based on sais-lite by Yuta Mori, and the tree on the lcpit matchfinder of wimlib by Eric
Biggers. See licenses/LICENSE-sais-lite.txt and licenses/LICENSE-lcpit.txt.
*/

#include "matchfinder.h"

#include <algorithm>

#include "hashchain.h"
#include "match.h"

namespace {

/*
Sorts all suffixes of a text in linear time with the algorithm of Nong, Zhang and Chan (SA-IS).

A suffix is small if it comes before the one that starts at the next symbol, and large if it comes
after it. The last one is large. If the leftmost ones of all runs of small suffixes are in the correct
order, one pass over the list finds the order of all large ones, and another one that of all small
ones: each suffix shows where the one that starts a symbol before it belongs.
*/
template <class Symbol>
class SuffixSorter {
 public:
  /* The symbols have to be less than numsymbols. order needs size entries. */
  SuffixSorter(const Symbol* text, int32_t size, int32_t numsymbols, int32_t* order)
      : text_(text), size_(size), order_(order), counts_(numsymbols), buckets_(numsymbols) {
    for (int32_t i = 0; i < size; i++) counts_[text[i]]++;
  }

  void Sort();

 private:
  /* Calls use(i) for the leftmost ones of the small suffixes, from the last to the first. */
  template <class Use> void ForLeftmost(const Use& use) const {
    bool small = false;
    for (int32_t i = size_ - 2; i >= 0; i--) {
      const bool before = small;
      small = text_[i] < text_[i + 1] || (text_[i] == text_[i + 1] && small);
      if (before && !small) use(i + 1);
    }
  }

  /* Sets the buckets to the first positions in the list for each symbol. */
  void FindStarts() {
    int32_t sum = 0;
    for (size_t i = 0; i < counts_.size(); i++) {
      buckets_[i] = sum;
      sum += counts_[i];
    }
  }
  /* The same for the end of these positions. */
  void FindEnds() {
    int32_t sum = 0;
    for (size_t i = 0; i < counts_.size(); i++) buckets_[i] = sum += counts_[i];
  }

  void SortSubstrings();
  int32_t NameSubstrings(int32_t num);
  void SortAll();

  const Symbol* const text_;
  const int32_t size_;
  int32_t* const order_;
  std::vector<int32_t> counts_;
  std::vector<int32_t> buckets_;
};

/* Sorts the leftmost suffixes, but only by the symbols up to the next one of them. The list has the
positions before them, at the end of the bucket of their symbol. In the result, they are inverted, and
all other entries are 0. */
template <class Symbol>
void SuffixSorter<Symbol>::SortSubstrings() {
  const Symbol* const text = text_;
  int32_t* const order = order_;
  int32_t* const buckets = buckets_.data();
  FindStarts();
  int32_t pos = size_ - 2;
  order[buckets[text[size_ - 1]]++] = text[pos] < text[size_ - 1] ? ~pos : pos;
  for (int32_t i = 0; i < size_; i++) {
    pos = order[i];
    if (pos > 0) {
      const Symbol symbol = text[pos];
      pos--;
      order[buckets[symbol]++] = text[pos] < symbol ? ~pos : pos;
      order[i] = 0;
    } else if (pos < 0) {
      order[i] = ~pos;
    }
  }
  FindEnds();
  for (int32_t i = size_; i--;) {
    pos = order[i];
    if (pos <= 0) continue;
    const Symbol symbol = text[pos];
    pos--;
    order[--buckets[symbol]] = text[pos] > symbol ? ~(pos + 1) : pos;
    order[i] = 0;
  }
}

/* Moves the result of SortSubstrings() to the start of the list, and gives equal ones the same name.
These start with 1, and are in the second half of the list. Returns how many names there are. */
template <class Symbol>
int32_t SuffixSorter<Symbol>::NameSubstrings(int32_t num) {
  int32_t* const order = order_;
  for (int32_t i = 0, to = 0; to < num; i++) {
    const int32_t pos = order[i];
    if (pos >= 0) continue;
    order[i] = 0;
    order[to++] = ~pos;
  }
  /* Two of them are never next to each other. */
  int32_t* const names = order + num;
  std::fill(names, order + size_, 0);
  /* Their lengths, with the first symbol of the next one. */
  int32_t next = size_ - 1;
  ForLeftmost([&](int32_t i) {
    names[i >> 1] = next - i + 1;
    next = i;
  });
  int32_t name = 0;
  int32_t last = size_;
  int32_t lastlength = 0;
  for (int32_t i = 0; i < num; i++) {
    const int32_t pos = order[i];
    const int32_t length = names[pos >> 1];
    if (length != lastlength || last + length >= size_ || !std::equal(text_ + pos, text_ + pos + length, text_ + last)) {
      name++;
      last = pos;
      lastlength = length;
    }
    names[pos >> 1] = name;
  }
  return name;
}

/* Sorts all suffixes. The leftmost small ones have to be at the end of the buckets, in the correct
order, and all other entries have to be 0. */
template <class Symbol>
void SuffixSorter<Symbol>::SortAll() {
  const Symbol* const text = text_;
  int32_t* const order = order_;
  int32_t* const buckets = buckets_.data();
  /* An entry is inverted if the suffix before it belongs to the other pass. */
  FindStarts();
  const auto add_large = [&](int32_t pos) {
    const Symbol symbol = text[pos];
    order[buckets[symbol]++] = pos && text[pos - 1] < symbol ? ~pos : pos;
  };
  add_large(size_ - 1);
  for (int32_t i = 0; i < size_; i++) {
    const int32_t pos = order[i];
    order[i] = ~pos;
    if (pos > 0) add_large(pos - 1);
  }
  FindEnds();
  for (int32_t i = size_; i--;) {
    int32_t pos = order[i];
    if (pos <= 0) {
      order[i] = ~pos;
      continue;
    }
    pos--;
    const Symbol symbol = text[pos];
    order[--buckets[symbol]] = !pos || text[pos - 1] > symbol ? ~pos : pos;
  }
}

template <class Symbol>
void SuffixSorter<Symbol>::Sort() {
  if (size_ < 2) {
    if (size_) order_[0] = 0;
    return;
  }
  int32_t* const order = order_;
  std::fill(order, order + size_, 0);
  FindEnds();
  int32_t num = 0;
  int32_t* place = 0;
  int32_t pos = 0;
  ForLeftmost([&](int32_t i) {
    /* What is before the first one in the text does not matter yet, so that one is left out. */
    if (place) *place = pos;
    place = &order[--buckets_[text_[i]]];
    pos = i - 1;
    num++;
  });
  if (num > 1) {
    SortSubstrings();
    const int32_t numnames = NameSubstrings(num);
    if (numnames < num) {
      /* Sort the text that consists of the names. */
      int32_t* const names = order + size_ - num;
      for (int32_t i = num + (size_ >> 1), to = num; i-- > num;) {
        if (order[i]) names[--to] = order[i] - 1;
      }
      SuffixSorter<int32_t>(names, num, numnames, order).Sort();
      int32_t to = num;
      ForLeftmost([&](int32_t i) {names[--to] = i;});
      for (int32_t i = 0; i < num; i++) order[i] = names[order[i]];
    }
    /* Move them to the end of their buckets. */
    std::fill(order + num, order + size_, 0);
    FindEnds();
    for (int32_t i = num; i--;) {
      pos = order[i];
      order[i] = 0;
      order[--buckets_[text_[pos]]] = pos;
    }
  } else if (num) {
    *place = pos + 1;
  }
  SortAll();
}

}  // namespace

/* Starts a part with this position. */
void TreeMatchFinder::Load(const unsigned char* start) {
  text_ = start - std::min<size_t>(start - data_, ZOPFLI_WINDOW_SIZE - 1);
  const size_t size = std::min<size_t>(end_ - text_, PART_SIZE);
  BuildTree(size);
  FindShortMatches(size);
  last_ = text_ + size == end_ ? UINT32_MAX : size - ZOPFLI_MAX_MATCH + 1;
  pos_ = 1;
  Skip(start - text_);
}

void TreeMatchFinder::BuildTree(size_t size) {
  nodes_.resize(size + 1);
  order_.resize(size + 1);
  int32_t* const order = order_.data();
  uint32_t* const nodes = nodes_.data();
  SuffixSorter<unsigned char>(text_, size, 256, order).Sort();

  /* Find how many bytes each string has in common with the one before it in the list. In the order of
  the text, this is at most one less for the next one. */
  const unsigned char* const text = text_;
  const unsigned char* const end = text + size;
  for (size_t i = 1; i < size; i++) nodes[order[i]] = order[i - 1];
  if (size) nodes[order[0]] = size;
  size_t length = 0;
  for (size_t i = 0; i < size; i++) {
    const size_t other = nodes[i];
    /* The later one of the two is closer to the end. */
    const unsigned char* const a = text + std::max(i, other);
    const unsigned char* const b = text + std::min(i, other);
    length = other == size ? 0 : GetMatch(a + length, b + length, end) - a;
    nodes[i] = length < ZOPFLI_MIN_MATCH ? 0 : std::min<size_t>(length, ZOPFLI_MAX_MATCH) << kLengthShift;
    if (length) length--;
  }

  /* Go through the list with a stack of the intervals that are open. */
  intervals_.resize(size + 1);
  Interval* const intervals = intervals_.data();
  intervals[0] = {0, 0};
  uint32_t open[ZOPFLI_MAX_MATCH + 1];
  uint32_t* top = open;
  *top = 0;
  uint32_t numintervals = 1;
  uint32_t last = size ? order[0] : 0;
  for (size_t i = 1; i <= size; i++) {
    const uint32_t next = i < size ? order[i] : 0;
    const uint32_t nextlength = i < size ? nodes[next] : 0;
    if (nextlength > (*top & ~kNumberMask)) *++top = nextlength | numintervals++;
    nodes[last] = *top;
    while (nextlength < (*top & ~kNumberMask)) {
      const uint32_t closed = *top-- & kNumberMask;
      if (nextlength > (*top & ~kNumberMask)) *++top = nextlength | numintervals++;
      intervals[closed] = {*top, 0};
    }
    last = next;
  }
}

void TreeMatchFinder::FindShortMatches(size_t size) {
  short_.resize(size + 1 + MAX_SHORT);
  unsigned lengths[MAX_SHORT] = {0};
  for (size_t i = size + 1; i < short_.size(); i++) short_[i] = ShortMatches();
  for (size_t i = size; i--;) {
    for (size_t k = 0; k < MAX_SHORT; k++) {
      const bool same = i > k && text_[i] == text_[i - k - 1];
      lengths[k] = same ? std::min(lengths[k] + 1, 255u) : 0;
      short_[i + 1].lengths[k] = lengths[k];
    }
  }
}

inline unsigned TreeMatchFinder::ShortMatches::Longest() const {
  return std::max(std::max(lengths[0], lengths[1]), std::max(lengths[2], lengths[3]));
}

/* The length of the longest match of one of the next positions with this one. */
inline unsigned TreeMatchFinder::LongestLater(uint32_t pos) const {
  const ShortMatches* const s = &short_[pos];
  return std::max(std::max(s[1].lengths[0], s[2].lengths[1]), std::max(s[3].lengths[2], s[4].lengths[3]));
}

/*
This goes from the smallest interval to the larger ones. It can stop at those with both one of the last
MAX_SHORT positions and one of the next ones: the match with the first of these is closer than any
other, and until the second one, nobody needs to know that this position was here. With runs of the same
bytes, there can be hundreds of such intervals.
*/
unsigned TreeMatchFinder::GetMatches(const unsigned char* end, uint16_t* matches) {
  if (pos_ >= last_) Load(position());
  const unsigned char* const p = position();
  const unsigned limit = std::min<size_t>(end - p, ZOPFLI_MAX_MATCH);
  const uint32_t pos = pos_++;
  Interval* const intervals = intervals_.data();
  uint32_t node = nodes_[pos - 1];
  const unsigned longest = short_[pos].Longest();
  const unsigned later = LongestLater(pos);

  struct {uint32_t length, pos;} found[ZOPFLI_MAX_MATCH + 1];
  unsigned num = 0;
  /* The closest match so far, or the last position before the window. */
  uint32_t closest = pos > ZOPFLI_WINDOW_SIZE ? pos - ZOPFLI_WINDOW_SIZE : 0;
  unsigned length;
  while ((length = node >> kLengthShift) > longest) {
    Interval& interval = intervals[node & kNumberMask];
    const uint32_t last = interval.last;
    found[num] = {length, last};
    num += last > closest;
    closest = std::max(closest, last);
    interval.last = length > later ? pos : last;
    node = interval.parent;
  }
  for (; node >> kLengthShift > later; node = intervals[node & kNumberMask].parent) intervals[node & kNumberMask].last = pos;

  unsigned best = ZOPFLI_MIN_MATCH - 1;
  unsigned numvalues = 0;
  const auto add = [&](unsigned length, unsigned dist) {
    length = std::min(length, limit);
    if (length <= best) return;
    best = length;
    matches[numvalues++] = length;
    matches[numvalues++] = dist;
  };
  if (longest > best) {
    for (unsigned k = 0; k < MAX_SHORT; k++) {
      const unsigned length = short_[pos].lengths[k];
      add(length < 255 || limit <= 255 ? length : GetMatch(p + 255, p + 254 - k, p + limit) - p, k + 1);
    }
  }
  while (num--) add(found[num].length, pos - found[num].pos);
  return numvalues;
}

void TreeMatchFinder::Skip(size_t num) {
  for (; num; num--) {
    if (pos_ >= last_) Load(position());
    const uint32_t pos = pos_++;
    const unsigned later = LongestLater(pos);
    for (uint32_t node = nodes_[pos - 1]; node >> kLengthShift > later;) {
      Interval& interval = intervals_[node & kNumberMask];
      interval.last = pos;
      node = interval.parent;
    }
  }
}

struct ChainMatchFinder::Chains {
  explicit Chains(const unsigned char* base) : chain3(base), chain4(base) {}
  HashChain<3, 15, 15> chain3;
  HashChain<4, 15, 15> chain4;
};

ChainMatchFinder::ChainMatchFinder(const unsigned char* data, const unsigned char* start)
    : chains_(new Chains(start - std::min<size_t>(start - data, ZOPFLI_WINDOW_SIZE))), position_(start) {}

ChainMatchFinder::~ChainMatchFinder() = default;

unsigned ChainMatchFinder::GetMatches(const unsigned char* end, uint16_t* matches) {
  /* How many strings to compare, and the length of a match that is good enough. */
  enum { ATTEMPTS3 = 4, ATTEMPTS = 16, GOOD_LENGTH = 32 };
  const unsigned char* const p = position_++;
  if (end - p < ZOPFLI_MIN_MATCH) return 0;
  end = p + std::min<size_t>(end - p, ZOPFLI_MAX_MATCH);

  unsigned best = ZOPFLI_MIN_MATCH - 1;
  unsigned numvalues = 0;
  const auto add = [&](const unsigned char* match, unsigned same) {
    /* Often, this continues the match of an earlier position. */
    if (p - match == dist_ && matchend_ > p + same) same = std::min(matchend_, end) - p;
    const unsigned length = GetMatch(p + same, match + same, end) - p;
    if (length <= best) return;
    best = length;
    dist_ = p - match;
    matchend_ = p + length;
    matches[numvalues++] = length;
    matches[numvalues++] = p - match;
  };

  auto& chain3 = chains_->chain3;
  chain3.InsertUpTo(p);
  const uint32_t limit = chain3.Limit(p);
  const uint32_t first3 = ECTLoadLE24(p);
  uint32_t index = chain3.Last(p);
  for (int attempts = ATTEMPTS3; index >= limit && attempts && !numvalues; attempts--) {
    const unsigned char* const match = chain3.Pointer(index);
    if (ECTLoadLE24(match) == first3) add(match, 3);
    index = chain3.Previous(index);
  }

  if (end - p < 4) return numvalues;
  auto& chain4 = chains_->chain4;
  chain4.InsertUpTo(p);
  const uint32_t first4 = ECTLoadU32(p);
  index = chain4.Last(p);
  for (int attempts = ATTEMPTS; index >= limit && attempts && best < GOOD_LENGTH && p + best < end; attempts--) {
    const unsigned char* const match = chain4.Pointer(index);
    if (match[best] == p[best] && ECTLoadU32(match) == first4) add(match, 4);
    index = chain4.Previous(index);
  }
  return numvalues;
}
