//
//  treesearch.cpp
//  Efficient Compression Tool
//

#include "treesearch.h"

#include <math.h>
#include <stdint.h>

#include <algorithm>
#include <memory>
#include <vector>

namespace {

/* The smallest of the values in a window that moves towards 0. */
class MinWindow {
 public:
  void Clear() { begin_ = end_ = 0; }
  /* Adds a value, whose position is below that of all others, and removes those above last. */
  double Move(unsigned position, double value, unsigned last) {
    while (end_ > begin_ && values_[end_ - 1] >= value) end_--;
    positions_[end_] = position;
    values_[end_++] = value;
    while (positions_[begin_] > last) begin_++;
    return values_[begin_];
  }

 private:
  unsigned begin_ = 0;
  unsigned end_ = 0;
  unsigned positions_[kNumLitLens + kNumDists];
  double values_[kNumLitLens + kNumDists];
};

/*
Finds the best code lengths for given lengths of the symbols that encode them. Choosing both
together is an idea from Columbo by Andrew C.E. Dent.

The lengths are chosen one after the other. A choice depends on the previous length, because
symbol 16 repeats it, and on the share of the codes that is left: a code of length n takes
1 / 2^n of them, and nothing may be left at the end. There are too many combinations to try
them all, but nearly all of them can be ruled out:

If each code has to pay for its share instead, only the previous length matters, so the best
choices for this are easy to find. Without the amount that a complete code pays, their cost
is a lower bound for the original problem, whatever the price is. With the right price, it is
only a few bits too low.
*/
class TreeSearch {
 public:
  /* Looks for lengths for which the size of the symbols, without extra bits, and of the
  symbols of the encoded lengths is below the limit. These have the same number of lengths
  and the same code as the given encoding. */
  bool Find(const SymbolCounts& counts, const TreeEncoding& encoding, size_t limit, CodeLengths* result);

 private:
  enum { MAX_POSITIONS = kNumLitLens + kNumDists, NUM_LENGTHS = 16, MAX_STATES = 60000 };

  /* A symbol of the encoded lengths. */
  struct Step {
    double bound;  /* The lower bound for its cost and that of everything after it. */
    unsigned cost;
    unsigned char length;
    unsigned char count;  /* How many lengths it stands for. */
  };

  /* A way to choose the lengths before a position. */
  struct State {
    unsigned cost;
    unsigned share;  /* What is left for the codes of the current alphabet. */
    int previous;  /* The state before the last symbol. */
    unsigned char length;  /* The previous length. */
    unsigned char count;  /* How many lengths the last symbol stands for. */

    /* Only the cheapest state with the same share and length is of interest. */
    uint64_t Kind() const { return share << 4 | length; }
    uint64_t Key() const { return Kind() << 32 | cost; }
  };

  /* The lower bound for the cost from a position to the end after a length. */
  typedef double Bounds[MAX_POSITIONS + 1][NUM_LENGTHS];

  unsigned Share(unsigned length) const { return length ? all_ >> length : 0; }
  bool IsDist(unsigned position) const { return position >= numlitlens_; }

  double Relax(const double* shareprices, Bounds& bounds, double* excess);
  double FindBounds(double limit);
  void FindSteps(unsigned i, double slack);
  int Search(double bound, double limit);
  void Add(unsigned i, const State& state, int index, const Step& step);

  unsigned numlitlens_;
  unsigned size_;
  /* The lengths of the symbols 0 to 18, which are 0 for those that can not be used. */
  const unsigned* prices_;
  unsigned maxlength_;
  unsigned all_;  /* The share of all codes of an alphabet together. */

  size_t counts_[MAX_POSITIONS];
  size_t sums_[MAX_POSITIONS + 1];  /* The sum of the counts before each position. */
  unsigned unused_[MAX_POSITIONS + 1];  /* The number of unused symbols in a row. */

  Bounds bounds_;
  MinWindow window17_;
  MinWindow window18_;
  double shareprices_[2];
  std::vector<Step> steps_;  /* Those that do not depend on the previous length. */
  std::vector<Step> repeats_[NUM_LENGTHS];  /* Symbol 16 for each previous length. */
  std::vector<State> states_;
  std::vector<State> next_[MAX_POSITIONS + 1];
  size_t numadded_;
};

/* Sets the bounds for some prices of a full share of the two alphabets. excess is how much
more than that the choices for the lowest cost use. Returns the bound for everything. */
double TreeSearch::Relax(const double* shareprices, Bounds& bounds, double* excess) {
  /* The price for a symbol with each length and for its length, and only the share of it. */
  double prices[2][NUM_LENGTHS];
  double lengthprices[2][NUM_LENGTHS];
  for (unsigned length = 0; length < NUM_LENGTHS; length++) {
    const bool valid = length && prices_[length];
    for (int k = 0; k < 2; k++) {
      lengthprices[k][length] = shareprices[k] * Share(length) / all_;
      prices[k][length] = valid ? prices_[length] + lengthprices[k][length] : HUGE_VAL;
    }
  }
  /* The number of lengths after a position that symbol 16 can stand for. */
  auto maxrepeat = [&](unsigned i, unsigned length) {return std::min(length ? size_ - i : unused_[i], 6u);};

  std::fill(bounds[size_], bounds[size_] + NUM_LENGTHS, 0);
  window17_.Clear();
  window18_.Clear();
  for (unsigned i = size_; i--;) {
    double costs[NUM_LENGTHS];
    const double* own = prices[IsDist(i)];
    const double count = counts_[i];
    for (unsigned length = 0; length < NUM_LENGTHS; length++) costs[length] = own[length] + count * length + bounds[i + 1][length];
    double best = *std::min_element(costs, costs + NUM_LENGTHS);
    if (!unused_[i]) {
      window17_.Clear();
      window18_.Clear();
    } else {
      if (prices_[0]) best = std::min(best, prices_[0] + bounds[i + 1][0]);
      if (unused_[i] >= 3 && prices_[17]) best = std::min(best, prices_[17] + 3 + window17_.Move(i + 3, bounds[i + 3][0], i + 10));
      if (unused_[i] >= 11 && prices_[18]) best = std::min(best, prices_[18] + 7 + window18_.Move(i + 11, bounds[i + 11][0], i + 138));
    }

    std::fill(costs, costs + NUM_LENGTHS, best);
    if (i && prices_[16]) {
      const double zero = costs[0];
      for (unsigned n = 3; n <= maxrepeat(i, 1); n++) {
        const double numfirst = IsDist(i) ? 0 : std::min(n, numlitlens_ - i);
        const double numsecond = n - numfirst;
        const double sum = sums_[i + n] - sums_[i];
        const double price = prices_[16] + 2;
        for (unsigned length = 0; length < NUM_LENGTHS; length++) {
          const double cost = price + sum * length + lengthprices[0][length] * numfirst + lengthprices[1][length] * numsecond + bounds[i + n][length];
          costs[length] = cost < costs[length] ? cost : costs[length];
        }
      }
      /* Only unused symbols can have the length 0. */
      costs[0] = zero;
      for (unsigned n = 3; n <= maxrepeat(i, 0); n++) costs[0] = std::min(costs[0], prices_[16] + 2 + bounds[i + n][0]);
    }
    std::copy(costs, costs + NUM_LENGTHS, bounds[i]);
  }

  /* Follow the best choices. */
  excess[0] = excess[1] = -1;
  unsigned previous = 0;
  for (unsigned i = 0; i < size_;) {
    double best = HUGE_VAL;
    unsigned bestlength = 0;
    unsigned bestcount = 1;
    auto consider = [&](unsigned length, unsigned n, double cost) {
      if (cost >= best) return;
      best = cost;
      bestlength = length;
      bestcount = n;
    };
    for (unsigned length = 1; length <= maxlength_; length++) {
      consider(length, 1, prices[IsDist(i)][length] + (double)counts_[i] * length + bounds[i + 1][length]);
    }
    if (unused_[i] && prices_[0]) consider(0, 1, prices_[0] + bounds[i + 1][0]);
    for (unsigned n = 3; prices_[17] && n <= std::min(unused_[i], 10u); n++) consider(0, n, prices_[17] + 3 + bounds[i + n][0]);
    for (unsigned n = 11; prices_[18] && n <= std::min(unused_[i], 138u); n++) consider(0, n, prices_[18] + 7 + bounds[i + n][0]);
    for (unsigned n = 3; i && prices_[16] && n <= maxrepeat(i, previous); n++) {
      const unsigned numfirst = IsDist(i) ? 0 : std::min(n, numlitlens_ - i);
      consider(previous, n, prices_[16] + 2 + (double)(sums_[i + n] - sums_[i]) * previous + lengthprices[0][previous] * numfirst +
               lengthprices[1][previous] * (n - numfirst) + bounds[i + n][previous]);
    }
    previous = bestlength;
    for (unsigned n = bestcount; n; n--) excess[IsDist(i++)] += (double)Share(bestlength) / all_;
  }
  return bounds[0][0] - shareprices[0] - shareprices[1];
}

/* Looks for the prices with the highest bound. Stops early if it is not below the limit. */
double TreeSearch::FindBounds(double limit) {
  /* With these prices, the best lengths would be the entropy if they were not integers. */
  double shareprices[2] = {
    sums_[numlitlens_] / log(2.0), std::max<double>(sums_[size_] - sums_[numlitlens_], 1) / log(2.0)
  };
  double best = -1;
  double factor = 0.25;
  Bounds bounds;
  for (int i = 0; i < 10; i++, factor *= 0.8) {
    double excess[2];
    const double bound = Relax(shareprices, bounds, excess);
    if (bound > best) {
      best = bound;
      std::copy(&bounds[0][0], &bounds[size_][NUM_LENGTHS], &bounds_[0][0]);
      std::copy(shareprices, shareprices + 2, shareprices_);
    }
    if (best >= limit || (!excess[0] && !excess[1])) break;
    for (int k = 0; k < 2; k++) shareprices[k] *= 1 + factor * std::max(-1.0, std::min(1.0, 4 * excess[k]));
  }
  return best;
}

/* Finds the symbols for the lengths from i on whose bounds are not above the lowest one by more
than the slack. */
void TreeSearch::FindSteps(unsigned i, double slack) {
  double lowest = HUGE_VAL;
  steps_.clear();
  auto add = [&](std::vector<Step>* steps, unsigned length, unsigned n, unsigned cost) {
    const unsigned numfirst = IsDist(i) ? 0 : std::min(n, numlitlens_ - i);
    const double share = (double)Share(length) / all_;
    const double total = cost + share * (shareprices_[0] * numfirst + shareprices_[1] * (n - numfirst)) + bounds_[i + n][length];
    if (total > lowest + slack) return;
    if (steps == &steps_) lowest = std::min(lowest, total);
    steps->push_back({total, cost, (unsigned char)length, (unsigned char)n});
  };
  for (unsigned length = 1; length <= maxlength_; length++) {
    if (prices_[length]) add(&steps_, length, 1, prices_[length] + counts_[i] * length);
  }
  if (unused_[i] && prices_[0]) add(&steps_, 0, 1, prices_[0]);
  for (unsigned n = 3; prices_[17] && n <= std::min(unused_[i], 10u); n++) add(&steps_, 0, n, prices_[17] + 3);
  for (unsigned n = 11; prices_[18] && n <= std::min(unused_[i], 138u); n++) add(&steps_, 0, n, prices_[18] + 7);
  std::sort(steps_.begin(), steps_.end(), [](const Step& a, const Step& b) {return a.bound < b.bound;});

  for (unsigned length = 0; length <= maxlength_; length++) {
    repeats_[length].clear();
    if (!i || !prices_[16] || !prices_[length]) continue;
    const unsigned max = std::min(length ? size_ - i : unused_[i], 6u);
    for (unsigned n = 3; n <= max; n++) add(&repeats_[length], length, n, prices_[16] + 2 + (sums_[i + n] - sums_[i]) * length);
  }
}

/* Adds the state after a step from i if the codes that are left are enough. */
void TreeSearch::Add(unsigned i, const State& state, int index, const Step& step) {
  const unsigned end = i + step.count;
  const unsigned share = Share(step.length);
  unsigned left = state.share;
  unsigned n = step.count;
  if (i < numlitlens_ && end >= numlitlens_) {
    /* This has to use all codes of the first alphabet. */
    const unsigned numfirst = numlitlens_ - i;
    if (share * numfirst != left) return;
    n -= numfirst;
    left = all_;
  }
  if (share * n > left) return;
  left -= share * n;
  if (end == size_ && left) return;
  next_[end].push_back({state.cost + step.cost, left, index, step.length, step.count});
  numadded_++;
}

/* Returns the cheapest state at the end if its cost is below the limit, otherwise -1. */
int TreeSearch::Search(double bound, double limit) {
  states_.clear();
  numadded_ = 0;
  for (unsigned i = 0; i <= size_; i++) next_[i].clear();
  next_[0].push_back({0, all_, -1, 0, 0});

  for (unsigned i = 0; i < size_; i++) {
    std::vector<State>& candidates = next_[i];
    if (candidates.empty()) continue;
    std::sort(candidates.begin(), candidates.end(), [](const State& a, const State& b) {return a.Key() < b.Key();});
    candidates.erase(std::unique(candidates.begin(), candidates.end(), [](const State& a, const State& b) {return a.Kind() == b.Kind();}),
                     candidates.end());
    FindSteps(i, limit - bound);

    for (size_t k = 0; k < candidates.size();) {
      const unsigned share = candidates[k].share;
      /* The bounds of the steps contain what they pay for their share. */
      const double paid = shareprices_[IsDist(i)] * share / all_ + (IsDist(i) ? 0 : shareprices_[1]);
      unsigned cheapest = states_.size();
      for (; k < candidates.size() && candidates[k].share == share; k++) {
        const unsigned index = states_.size();
        states_.push_back(candidates[k]);
        const State state = states_.back();
        if (state.cost < states_[cheapest].cost) cheapest = index;
        for (const Step& step : repeats_[state.length]) {
          if (state.cost + step.bound - paid < limit) Add(i, state, index, step);
        }
      }
      /* The previous length only matters for symbol 16. */
      const State state = states_[cheapest];
      for (const Step& step : steps_) {
        if (state.cost + step.bound - paid >= limit) break;
        Add(i, state, cheapest, step);
      }
      if (numadded_ > MAX_STATES * 4 || states_.size() > MAX_STATES) return -1;
    }
  }

  int best = -1;
  for (const State& state : next_[size_]) {
    if (best >= 0 && state.cost >= states_[best].cost) continue;
    best = states_.size();
    states_.push_back(state);
  }
  return best;
}

bool TreeSearch::Find(const SymbolCounts& counts, const TreeEncoding& encoding, size_t limit, CodeLengths* result) {
  const unsigned numdists = 1 + encoding.hdist;
  numlitlens_ = 257 + encoding.hlit;
  size_ = numlitlens_ + numdists;
  prices_ = encoding.lengths;
  maxlength_ = 0;
  for (unsigned length = 1; length < NUM_LENGTHS; length++) {
    if (prices_[length]) maxlength_ = length;
  }
  if (!maxlength_) return false;
  all_ = 1u << maxlength_;
  std::copy(counts.litlens, counts.litlens + numlitlens_, counts_);
  std::copy(counts.dists, counts.dists + numdists, counts_ + numlitlens_);
  sums_[0] = 0;
  for (unsigned i = 0; i < size_; i++) sums_[i + 1] = sums_[i] + counts_[i];
  unused_[size_] = 0;
  for (unsigned i = size_; i--;) unused_[i] = counts_[i] ? 0 : unused_[i + 1] + 1;

  /* Allows for the inaccuracy of the bounds. */
  const double max = (double)limit - 0.99;
  const double bound = FindBounds(max);
  if (bound >= max) return false;

  /* The search is much faster with a low limit, so start with one just above the bound. */
  int state = -1;
  for (double slack = 3; state < 0; slack *= 2) {
    const double current = std::min(bound + slack, max);
    state = Search(bound, current);
    if (current == max || numadded_ > MAX_STATES * 4 || states_.size() > MAX_STATES) break;
  }
  if (state < 0) return false;

  *result = CodeLengths();
  for (unsigned i = size_; state >= 0; state = states_[state].previous) {
    for (unsigned n = states_[state].count; n; n--) {
      i--;
      (IsDist(i) ? &result->dists[i - numlitlens_] : &result->litlens[i])[0] = states_[state].length;
    }
  }
  return true;
}

}  // namespace

bool ImproveCodeLengths(const SymbolCounts& counts, bool applecompat, CodeLengths* lengths, TreeEncoding* tree) {
  const size_t extrabits = GetSymbolSize(counts, CodeLengths());
  size_t best = GetSymbolSize(counts, *lengths) + tree->size;
  size_t lastsize = 0;
  bool improved = false;
  TreeEncoding encoding = *tree;
  const std::unique_ptr<TreeSearch> search(new TreeSearch);
  /* The best lengths depend on the code that encodes them, which depends on the lengths. A
  result that is not smaller can still lead to one that is. */
  for (int round = 0; round < 4; round++) {
    const size_t rest = 14 + (encoding.hclen + 4) * 3 + extrabits;
    const size_t limit = best + 1;
    CodeLengths next;
    if (limit <= rest || !search->Find(counts, encoding, limit - rest, &next)) break;
    GetBestTreeEncoding(next, applecompat, false, &encoding);
    const size_t size = GetSymbolSize(counts, next) + encoding.size;
    if (size == lastsize) break;
    lastsize = size;
    if (size < best) {
      best = size;
      *lengths = next;
      *tree = encoding;
      improved = true;
    }
  }
  return improved;
}
