//
//  optimize.cpp
//  Efficient Compression Tool
//
//  Tries several ways to encode an image and keeps the smallest result.
//

#include "optimize.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>

#include "../fastdeflate.h"
#include "../main.h"
#include "../parallel.h"
#include "../support.h"
#include "../unaligned.h"
#include "animation.h"
#include "deflatesize.h"
#include "encode.h"
#include "hidden.h"
#include "metadata.h"
#include "modesearch.h"
#include "orientation.h"
#include "paletteorder.h"

namespace png {

namespace {

/* Identifies data, so that it does not have to be kept. It has 128 bits, so in practice this is never
   the same for different data. */
struct Fingerprint {
  explicit Fingerprint(const Bytes& data) : a(data.size()), b(~a) {
    size_t i = 0;
    for (; data.size() - i >= 8; i += 8) Add(ECTLoadU64(&data[i]));
    for (; i < data.size(); i++) Add(data[i]);
  }
  bool operator<(const Fingerprint& other) const { return a < other.a || (a == other.a && b < other.b); }

 private:
  void Add(uint64_t value) {
    a = (a ^ value) * 0x9e3779b97f4a7c15u;
    a ^= a >> 32;
    b = (b + value) * 0xd6e8feb86659fd93u;
    b ^= b >> 29;
  }

  uint64_t a, b;
};

/* The size of a zlib stream from zlib. */
size_t GetZlibSize(Bytes* data, const DeflateSize::Settings& settings) {
  const size_t size = data->size();
  if (size > DeflateSize::kMaxSize) return SIZE_MAX / 2;
  data->resize(size + DeflateSize::kPadding);
  DeflateSize zlib(settings, 0);
  zlib.Start(data->data());
  const size_t result = zlib.Finish(size) / 2048 + 6;
  data->resize(size);
  return result;
}

/* Returns the highest index of a pixel, for an image with a palette. */
unsigned GetLastIndex(const Bytes& pixels, const Header& header) {
  const unsigned depth = header.mode.depth;
  const size_t rowbytes = header.mode.RowBytes(header.w);
  if (depth == 8) return *std::max_element(pixels.begin(), pixels.end());
  unsigned last = 0;
  for (size_t y = 0; y < header.h; y++) {
    const unsigned char* row = &pixels[y * rowbytes];
    for (size_t bit = 0; bit < (size_t)header.w * depth; bit += depth) {
      last = std::max(last, row[bit / 8] >> (8 - depth - bit % 8) & ((1u << depth) - 1));
    }
  }
  return last;
}

/* Optimizes a file that shows a single image. */
class StillImage {
 public:
  StillImage(const char* name, const Bytes& png, const ECTOptions& options, unsigned threads)
      : name_(name), png_(png), options_(options), threads_(threads), level_(std::min(options.Mode % 10000, 9u)) {}

  /* Returns false if there is an error. */
  bool Optimize(Bytes* result);

 private:
  /* One way to encode the image. */
  struct Trial {
    FilterStrategy strategy;
    ColorMode mode;
    Bytes filtered;  // what to compress, once it is known
    size_t size;     // the estimated size of the file without metadata
  };
  /* The smallest result with a filter strategy. */
  struct Usual {
    size_t size;  // without metadata
    ColorMode mode;
    Bytes types;  // the filter types, if the image is not interlaced
  };

  bool Fail(const char* message) const {
    fprintf(stderr, "%s: %s\n", name_, message);
    return false;
  }
  /* Whether the color of hidden pixels can change. */
  bool Clean(FilterStrategy strategy) const { return hidden_ && !options_.Strict && !frames_ && strategy != FILTER_GIVEN; }
  void ReadMetadata();
  Pixels GetPixels(FilterStrategy strategy, Bytes* cleaned) const;
  void RankModes();
  void AddTrial(FilterStrategy strategy, const ColorMode& mode) { trials_.push_back({strategy, mode, {}, 0}); }
  void AddTrials(FilterStrategy strategy);
  void AddBestTrials(size_t max, size_t limit, bool orders);
  void AddFilterTrials();
  void AddSmallTrials();
  FilterStrategy GetUsualStrategy() const;
  Header GetHeader(const ColorMode& mode) const;
  Bytes Filter(const Pixels& pixels, FilterStrategy strategy, const ColorMode& mode, unsigned scorer, unsigned threads) const;
  size_t Estimate(const Trial& trial);
  size_t Encode(Trial* trial, const ECTOptions& options, unsigned threads);
  void RunRace();
  ColorMode GetSimilarMode(const Pixels& pixels, bool cleared) const;
  size_t GetQuickSize(const Pixels& pixels, Trial* trial) const;
  void RunFastTrials();
  void RunTrials();
  void AddSortedTrials();
  Usual RunUsualModes(FilterStrategy strategy, unsigned scorer, const ECTOptions& options, unsigned threads, std::vector<ColorMode>* modes = 0);
  void RunUsualTrials();
  void RunGeneticTrials();
  Bytes GetKept() const;
  bool Verify(const Bytes& result) const;

  const char* name_;
  const Bytes& png_;
  ECTOptions options_;
  unsigned threads_;
  const unsigned level_;

  Header header_;
  unsigned depth_;     // of the decoded pixels
  /* In RGBA. Empty for a file with a palette, unless it is thorough. */
  Bytes pixels_;
  /* The same with up to 256 colors, see Pixels. Files with a palette have these from the start, and
     others after the ranking. */
  Bytes indexes_;
  ColorMode colors_;       // empty if only the cleaned ones are known
  ColorMode cleancolors_;  // with another color for hidden pixels
  Bytes filters_;      // the filter types of the file
  unsigned lastindex_ = 0;  // the highest index of a pixel, if the file has a palette
  bool unusual_;       // whether the file has a color profile, or something that is often wrong
  Bytes population_;   // the filter types that the genetic search starts with
  bool frames_;        // whether there are frames of an animation
  bool thorough_;      // whether to encode many trials, instead of the ones with the best estimates
  bool small_;         // whether better estimates for more trials do not take long, if it is not thorough
  bool hidden_;        // whether there are fully transparent pixels
  bool reduced_ = false;  // whether 8 bits per sample are enough, although the file has 16
  Metadata metadata_;
  Bytes cleaned_;      // the result of GetPixels() for most filter strategies, if it is not pixels_
  ColorStats stats_;   // the colors of these pixels
  std::vector<RankedMode> ranked_;
  ColorMode filemode_;  // that of the file, if the ranking includes it
  std::vector<Trial> trials_;

  struct Known {
    size_t estimate = 0;   // of the compressed size, or 0 if there is none
    size_t sizes[2] = {};  // without and with --mt-deflate, or 0 if it was not compressed
  };
  std::mutex mutex_;  // for the following
  std::map<Fingerprint, Known> known_;
  size_t estimate_ = SIZE_MAX;  // the smallest one of a file
  Bytes best_;
  ColorMode bestmode_;
};

/* Reads the chunks that belong in the result. */
void StillImage::ReadMetadata() {
  metadata_.Read(png_);
  if (!options_.strip) {
    OptimizeMetadata(&metadata_, options_);
    return;
  }
  /* Without these, an animation would become a still image. */
  for (Metadata::List& list : metadata_.lists) {
    list.erase(std::remove_if(list.begin(), list.end(), [](const StoredChunk& chunk) {
      return !chunk.Is("acTL") && !chunk.Is("fcTL") && !chunk.Is("fdAT");
    }), list.end());
  }
}

/* Returns the pixels to encode with this filter strategy. If hidden ones have to change, the result
   is in cleaned. */
Pixels StillImage::GetPixels(FilterStrategy strategy, Bytes* cleaned) const {
  const bool clean = Clean(strategy);
  const ColorMode& colors = clean ? cleancolors_ : colors_;
  if (!colors.palette.empty()) return {indexes_.data(), colors};
  const ColorMode raw(RGBA, depth_);
  if (!clean) return {pixels_.data(), raw};
  if (strategy > FILTER_PAETH) strategy = FILTER_SUB;
  if (strategy == FILTER_SUB && !cleaned_.empty()) return {cleaned_.data(), raw};
  *cleaned = pixels_;
  CleanHiddenPixels(cleaned, depth_, header_.w, header_.h, strategy, 256, true);
  return {cleaned->data(), raw};
}

void StillImage::RankModes() {
  ModeSearch search;
  search.family = GetColorFamily(metadata_, header_.mode.type);
  if (frames_) search.fixed = &header_.mode;
  if (thorough_) {
    search.orders = std::max(level_ < 3 ? 8u : level_ < 5 ? 16u : 32u, options_.palette_sort);
  } else if (level_ < 2) {
    search.orders = 4;
    search.colorpixels = 16;
    search.maxpixels = 16000;
  } else {
    search.orders = level_ > 4 ? 32 : small_ ? 16 : 8;
    search.maxpixels = level_ < 5 ? 50000 : 100000;
  }
  search.threads = threads_;
  search.stats = &stats_;
  if (level_ < 2 && header_.mode.type == PALETTE && !frames_) {
    /* Also try the order of the file. */
    filemode_ = GetSimilarMode(GetPixels(FILTER_SUB, 0), false);
    const Bytes& colors = cleancolors_.palette;
    for (size_t i = 0; i < colors.size() && Clean(FILTER_SUB); i += 4) {
      if (colors[i + 3]) continue;
      for (size_t k = 0; k < filemode_.palette.size(); k += 4) {
        if (!filemode_.palette[k + 3]) memcpy(&filemode_.palette[k], &colors[i], 4);
      }
      break;
    }
    if (filemode_.type == PALETTE) search.known = &filemode_;
  }
  Bytes cleaned, indexes;
  search.indexes = &indexes;
  ranked_ = RankColorModes(GetPixels(FILTER_SUB, &cleaned), header_.w, header_.h, search);
  if (indexes_.empty() && !indexes.empty()) {
    indexes_.swap(indexes);
    cleancolors_ = ColorMode(PALETTE, 8);
    cleancolors_.palette = stats_.palette;
    if (!Clean(FILTER_SUB)) colors_ = cleancolors_;
  } else if (indexes_.empty()) {
    cleaned_.swap(cleaned);
  }
}

/* Adds trials for the best color modes with this filter strategy. */
void StillImage::AddTrials(FilterStrategy strategy) {
  if (frames_) return AddTrial(strategy, header_.mode);
  /* The ranking shows which modes are good with and without filters. */
  size_t left = std::max(options_.palette_sort, 1u);
  for (const RankedMode& ranked : ranked_) {
    if (left && ranked.filtered == (strategy != FILTER_NONE)) {
      AddTrial(strategy, ranked.mode);
      left--;
    }
  }
}

/* Adds up to max trials for what the ranking estimates to be the smallest, and not larger than
   limit. The best one of each color type comes first, as different types are harder to compare
   by estimates than the orders of one palette. Without orders, it is the only one. */
void StillImage::AddBestTrials(size_t max, size_t limit, bool orders) {
  std::vector<const RankedMode*> best, others;
  for (const RankedMode& ranked : ranked_) {
    if (ranked.size > limit) break;
    const bool known = std::any_of(best.begin(), best.end(), [&](const RankedMode* other) {return other->mode.type == ranked.mode.type;});
    (known ? others : best).push_back(&ranked);
  }
  if (orders) best.insert(best.end(), others.begin(), others.end());
  if (best.size() > max) best.resize(max);
  for (const RankedMode* ranked : best) AddTrial(ranked->filtered ? GetUsualStrategy() : FILTER_NONE, ranked->mode);
}

/* Adds trials for the color type of the first one. The ranking only uses simple filters, so it is
   not always right about whether they help. */
void StillImage::AddFilterTrials() {
  const ColorMode mode = trials_[0].mode;
  const bool filtered = trials_[0].strategy != FILTER_NONE;
  /* It often overestimates how much filters help, for example with noise, and even more with palettes. */
  const size_t limit = ranked_[0].size + ranked_[0].size / 20 * (!filtered ? 1 : mode.type == PALETTE ? 10 : 5);
  for (const RankedMode& ranked : ranked_) {
    if (ranked.filtered == filtered || ranked.mode.type != mode.type) continue;
    if (ranked.size <= limit) AddTrial(filtered ? FILTER_NONE : GetUsualStrategy(), ranked.mode);
    break;
  }
  if (filtered && level_ > 3 && !options_.Allfilterscheap) AddTrial(FILTER_INCREMENTAL, mode);
}

/* Adds trials for a small image. With less data, the size of the palette matters more, and the ranking
   is less reliable. */
void StillImage::AddSmallTrials() {
  const RankedMode& first = ranked_[0];
  AddBestTrials(2, first.size + first.size / 7, false);
  AddFilterTrials();
  const auto direct = [](const auto& t) {return t.mode.type != PALETTE;};
  if (first.mode.NumColors() * 16 > first.size && std::none_of(trials_.begin(), trials_.end(), direct)) {
    const auto ranked = std::find_if(ranked_.begin(), ranked_.end(), direct);
    if (ranked != ranked_.end()) AddTrial(ranked->filtered ? GetUsualStrategy() : FILTER_NONE, ranked->mode);
  }
  /* Instead of FILTER_FAST, compare its parts and two others with better estimates. */
  std::vector<Trial> trials;
  trials.swap(trials_);
  for (const Trial& trial : trials) {
    if (trial.strategy != FILTER_FAST) {
      AddTrial(trial.strategy, trial.mode);
      continue;
    }
    for (FilterStrategy strategy : {FILTER_ENTROPY, FILTER_BIGRAMS, FILTER_BRUTE_FORCE, FILTER_BRUTE_FORCE_ROWS}) AddTrial(strategy, trial.mode);
  }
}

/* The filter strategy for images that are better with filters. */
FilterStrategy StillImage::GetUsualStrategy() const {
  if (options_.Allfilterscheap) return FILTER_ALL_INCREMENTAL;
  return level_ < 2 ? FILTER_SUM_SIGNED : thorough_ ? FILTER_DEFAULT : FILTER_FAST;
}

Header StillImage::GetHeader(const ColorMode& mode) const {
  Header header(header_);
  header.interlaced = frames_ && header_.interlaced;
  header.mode = mode;
  return header;
}

/* Returns the data to compress. scorer is for the genetic search, see GeneticSettings. */
Bytes StillImage::Filter(const Pixels& pixels, FilterStrategy strategy, const ColorMode& mode, unsigned scorer, unsigned threads) const {
  FilterSettings settings = GetEncoderSettings(options_, strategy, threads).filter;
  settings.genetic.scorer = scorer;
  settings.types = strategy == FILTER_GENETIC ? population_.data() : filters_.data();
  return FilterPixels(pixels.data, pixels.mode, GetHeader(mode), settings, Clean(strategy));
}

/* Returns the approximate size of the file with this data. */
size_t StillImage::Estimate(const Trial& trial) {
  const Bytes& filtered = trial.filtered;
  const Fingerprint fingerprint(filtered);
  const size_t rest = MakeFile(GetHeader(trial.mode), {}).size();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto known = known_.find(fingerprint);
    if (known != known_.end() && known->second.estimate) return known->second.estimate + rest;
  }
  /* Below 7, the difference between data with and without filters can be very wrong. */
  const int level = thorough_ || small_ || level_ > 5 ? 9 : 7;
  const size_t size = MakeZlib(FastDeflate(filtered.data(), filtered.size(), level), filtered.data(), filtered.size()).size();
  std::lock_guard<std::mutex> lock(mutex_);
  known_[fingerprint].estimate = size;
  estimate_ = std::min(estimate_, size + rest);
  return size + rest;
}

/* Compresses the data with the final settings, and updates the best result. Different strategies
   often lead to the same data, which is only compressed once. Returns the size of the file. */
size_t StillImage::Encode(Trial* trial, const ECTOptions& options, unsigned threads) {
  Bytes& filtered = trial->filtered;
  const Header header = GetHeader(trial->mode);
  const Fingerprint fingerprint(filtered);
  /* With threads, the blocks are independent of each other, so the result is another one. */
  const bool independent = options.DeflateMultithreading > 1;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto known = known_.find(fingerprint);
    if (known != known_.end() && known->second.sizes[independent]) {
      const size_t size = known->second.sizes[independent] + MakeFile(header, {}).size();
      if (size >= best_.size()) return size;
    }
  }
  const Bytes deflated = GetEncoderSettings(options, trial->strategy, threads).deflate(&filtered);
  const Bytes idat = MakeZlib(deflated, filtered.data(), filtered.size());
  Bytes result = MakeFile(header, idat);
  const size_t size = result.size();
  std::lock_guard<std::mutex> lock(mutex_);
  known_[fingerprint].sizes[independent] = idat.size();
  /* The order in which threads finish must not matter. */
  if (best_.empty() || size < best_.size() || (size == best_.size() && result < best_)) {
    best_.swap(result);
    bestmode_ = trial->mode;
  }
  return size;
}

/* Estimates the sizes for the most promising color modes and filters, and only keeps the best trials. */
void StillImage::RunRace() {
  const size_t limit = ranked_[0].size + ranked_[0].size / 32;
  if (options_.Allfilters) {
    AddBestTrials(8, limit, true);
  } else if (thorough_) {
    AddBestTrials(level_ < 8 ? 3 : level_ < 9 ? 5 : 8, limit, level_ > 5);
  } else if (small_) {
    AddSmallTrials();
  } else {
    AddBestTrials(1, limit, level_ > 5);
    AddFilterTrials();
  }
  if (!thorough_ && trials_.size() == 1) return;
  RunJobs(trials_.size(), threads_, [&](size_t i) {
    Trial& trial = trials_[i];
    Bytes cleaned;
    trial.filtered = Filter(GetPixels(trial.strategy, &cleaned), trial.strategy, trial.mode, 0, 1);
    trial.size = Estimate(trial);
  });
  std::stable_sort(trials_.begin(), trials_.end(), [](const Trial& a, const Trial& b) {return a.size < b.size;});
  /* These sizes are better than those of the ranking. */
  std::vector<RankedMode> raced;
  for (const Trial& trial : trials_) raced.push_back({trial.mode, trial.strategy != FILTER_NONE, trial.size});
  ranked_.insert(ranked_.begin(), raced.begin(), raced.end());
  if (small_) {
    /* Different strategies often have the same result. */
    const auto same = [](const Trial& a, const Trial& b) {return a.size == b.size && a.mode == b.mode;};
    trials_.erase(std::unique(trials_.begin(), trials_.end(), same), trials_.end());
  }
  trials_.resize(std::min<size_t>(trials_.size(), small_ ? 2 : !thorough_ || level_ < 6 ? 1 : 3));
}

/* Returns the color mode that is closest to that of the file. cleared is whether hidden pixels are black. */
ColorMode StillImage::GetSimilarMode(const Pixels& pixels, bool cleared) const {
  if (frames_) return header_.mode;
  /* Without hidden pixels, the ranking had the same colors. */
  const ColorStats stats = !Clean(FILTER_NONE) && !ranked_.empty() ? stats_ : GetColorStats(pixels, (size_t)header_.w * header_.h);
  ColorMode mode = GetSimpleMode(stats, header_.w, header_.h, 3, GetColorFamily(metadata_, header_.mode.type));
  if (mode.type != PALETTE) return mode;
  if (header_.mode.type == PALETTE) {
    /* Keep the order. */
    mode.palette = header_.mode.palette;
    mode.palette.resize((lastindex_ + 1) * 4);
    for (size_t i = 0; i < mode.palette.size() && cleared; i += 4) {
      if (!mode.palette[i + 3]) memset(&mode.palette[i], 0, 4);
    }
    const size_t n = mode.NumColors();
    mode.depth = n <= 2 ? 1 : n <= 4 ? 2 : n <= 16 ? 4 : 8;
    return mode;
  }
  /* By alpha, red, green and blue. */
  std::set<Bytes> sorted;
  for (size_t i = 0; i < stats.palette.size(); i += 4) {
    const unsigned char* color = &stats.palette[i];
    sorted.insert({color[3], color[0], color[1], color[2]});
  }
  mode.palette.clear();
  for (const Bytes& color : sorted) mode.palette.insert(mode.palette.end(), {color[1], color[2], color[3], color[0]});
  return mode;
}

/* Returns the size of the image data from zlib, and sets trial.filtered. This does not take long, but
   shows whether filters help. */
size_t StillImage::GetQuickSize(const Pixels& pixels, Trial* trial) const {
  trial->filtered = Filter(pixels, trial->strategy, trial->mode, 0, threads_);
  if (level_ == 2) return GetZlibSize(&trial->filtered, {false, 4, 6, 32, 32, true, 15, 8, true});
  return GetZlibSize(&trial->filtered, {true, 8, 16, 32, level_ > 1 ? 32u : 8u, true, 15, 8, level_ > 1 || trial->strategy == FILTER_NONE});
}

/* Encodes the best trial, or the color mode that is closest to that of the file. The ranking is only a
   rough estimate, so it can miss that the file is good already. */
void StillImage::RunFastTrials() {
  const bool clear = Clean(FILTER_NONE);
  Bytes cleared;
  Pixels pixels;
  if (clear && indexes_.empty()) {
    cleared = pixels_;
    ClearHiddenPixels(&cleared, depth_);
    pixels = {cleared.data(), ColorMode(RGBA, depth_)};
  } else {
    pixels = GetPixels(FILTER_NONE, &cleared);
    if (clear) ClearHiddenPixels(&pixels.mode.palette, 8);
  }
  const ColorMode mode = GetSimilarMode(pixels, clear);
  size_t sizes[2] = {SIZE_MAX, SIZE_MAX};
  for (const RankedMode& ranked : ranked_) sizes[ranked.filtered] = std::min(sizes[ranked.filtered], ranked.size);
  const auto likely = [&](bool filtered) {
    /* With larger differences, the ranking is almost always right about whether filters help. For a
       palette, it often overestimates that. */
    if (sizes[filtered] / 40 * (mode.type == PALETTE && !filtered ? 32 : 35) > sizes[!filtered]) return false;
    /* This is also the case for the order of the palette. */
    return filemode_.type != PALETTE || filtered != ranked_[0].filtered || std::none_of(ranked_.begin(), ranked_.end(), [&](const RankedMode& ranked) {
      return ranked.mode == filemode_ && ranked.filtered == filtered && ranked.size - ranked.size / 32 > ranked_[0].size;
    });
  };

  std::vector<Trial> trials;
  if (likely(false)) trials.push_back({FILTER_NONE, mode, {}, 0});
  if (likely(true)) trials.push_back({FILTER_SUM_SIGNED, mode, {}, 0});
  const size_t similar = trials.size();
  AddBestTrials(1, SIZE_MAX, false);
  const auto same = [&](const Trial& trial) {return trial.strategy == trials_[0].strategy && trial.mode == trials_[0].mode;};
  if (std::none_of(trials.begin(), trials.end(), same)) trials.push_back(trials_[0]);
  trials_.clear();
  size_t best = 0;
  RunJobs(trials.size(), threads_, [&](size_t i) {
    Trial& trial = trials[i];
    Bytes cleaned;
    const Pixels& source = i < similar ? pixels : GetPixels(trial.strategy, &cleaned);
    if (trials.size() > 1) trial.size = GetQuickSize(source, &trial) + MakeFile(GetHeader(trial.mode), {}).size();
    else trial.filtered = Filter(source, trial.strategy, trial.mode, 0, threads_);
  });
  for (size_t i = 1; i < trials.size(); i++) {
    /* Small differences to the ranked one can be wrong. */
    if (trials[i].size + (i < similar ? 0 : trials[i].size / 200) < trials[best].size) best = i;
  }
  Encode(&trials[best], options_, threads_);
}

/* Adds trials for the best palettes of the ranking. Stops when the estimates for several in a row are
   not better, as the most promising ones come first. */
void StillImage::AddSortedTrials() {
  const size_t kStep = 16;
  std::vector<Trial> found, all;
  found.swap(trials_);
  AddBestTrials(options_.palette_sort, SIZE_MAX, true);
  all.swap(trials_);
  for (size_t i = 0; i < all.size(); i += kStep) {
    const size_t before = estimate_, n = std::min(kStep, all.size() - i);
    RunJobs(n, threads_, [&](size_t k) {
      Trial& trial = all[i + k];
      Bytes cleaned;
      trial.filtered = Filter(GetPixels(trial.strategy, &cleaned), trial.strategy, trial.mode, 0, 1);
      trial.size = Estimate(trial);
    });
    const auto best = std::min_element(all.begin() + i, all.begin() + i + n, [](const Trial& a, const Trial& b) {return a.size < b.size;});
    found.push_back(*best);
    for (size_t k = 0; k < n; k++) Bytes().swap(all[i + k].filtered);
    if (estimate_ >= before) break;
  }
  trials_.swap(found);
}

/* Encodes the trials with the smallest estimates, unless there was something better before. */
void StillImage::RunTrials() {
  unsigned workers = std::min<size_t>(threads_, trials_.size());
  const bool compare = trials_.size() > 1 || !best_.empty();
  RunJobs(trials_.size(), workers, [&](size_t i) {
    Trial& trial = trials_[i];
    Bytes cleaned;
    if (trial.filtered.empty()) trial.filtered = Filter(GetPixels(trial.strategy, &cleaned), trial.strategy, trial.mode, 0, threads_ / workers);
    if (compare) trial.size = Estimate(trial);
  });
  if (compare) {
    const size_t limit = estimate_ + estimate_ * (small_ ? 50 : level_ < 4 ? 0 : level_ < 6 ? 2 : level_ < 8 ? 5 : 10) / 1000;
    trials_.erase(std::remove_if(trials_.begin(), trials_.end(), [&](const Trial& trial) {return trial.size > limit;}), trials_.end());
  }
  workers = std::min<size_t>(threads_, trials_.size());
  ECTOptions options(options_);
  if (workers > 1) options.DeflateMultithreading = 0;
  RunJobs(trials_.size(), workers, [&](size_t i) {Encode(&trials_[i], options, threads_ / workers);});
  trials_.clear();
}

/* Encodes the image with a filter strategy, and with the color mode that simple rules choose. Then
   tries what is sometimes better: other orders of the palette, 8 bits per pixel, and no palette.
   The estimates for the ranking are not always right, so this makes sure that such a result is
   found. It never skips anything because of an estimate, see IsExhaustive().
   Appends the color modes to modes. */
StillImage::Usual StillImage::RunUsualModes(FilterStrategy strategy, unsigned scorer, const ECTOptions& options, unsigned threads, std::vector<ColorMode>* modes) {
  const size_t w = header_.w, h = header_.h, numpixels = w * h;
  Bytes cleaned;
  if (Clean(strategy)) {
    cleaned = pixels_;
    const size_t maxcolors = numpixels < 24 ? 0 : std::min<size_t>(256, (numpixels / 2 - 12) / 4);
    CleanHiddenPixels(&cleaned, depth_, w, h, strategy <= FILTER_PAETH ? strategy : FILTER_SUB, maxcolors, false);
  }
  const Pixels pixels = {cleaned.empty() ? pixels_.data() : cleaned.data(), ColorMode(RGBA, depth_)};
  Usual best = {SIZE_MAX, {}, {}};
  /* Returns whether this is the smallest result. */
  const auto update = [&](const Trial& trial, size_t size) {
    if (modes) modes->push_back(trial.mode);
    if (size >= best.size) return false;
    best = {size, trial.mode, {}};
    for (size_t i = 0; i < trial.filtered.size() && !GetHeader(trial.mode).interlaced; i += trial.mode.RowBytes(w) + 1) best.types.push_back(trial.filtered[i]);
    return true;
  };
  const auto run = [&](const ColorMode& mode) {
    Trial trial = {strategy, mode, Filter(pixels, strategy, mode, scorer, threads), 0};
    Estimate(trial);
    const size_t size = Encode(&trial, options, threads);
    update(trial, size);
  };
  if (strategy == FILTER_GIVEN || frames_) {
    run(header_.mode);
    return best;
  }

  const ColorFamily family = GetColorFamily(metadata_, header_.mode.type);
  const ColorStats stats = GetColorStats(pixels, numpixels);
  const ColorMode simple = GetSimpleMode(stats, w, h, options_.Mode == 2 ? 6 : options_.Mode < 8 ? 3 : 2, family);
  run(simple);
  if (simple.type != PALETTE) return best;

  /* Another order rarely helps if there is no alpha. */
  size_t count = options_.palette_sort ? options_.palette_sort : !stats.transparent ? 0 : level_ < 8 ? 1 : 3;
  ColorMode wide(simple);
  wide.depth = 8;
  if (count && stats.numcolors > 1) {
    Bytes indexes(numpixels);
    Convert(pixels.data, pixels.mode, indexes.data(), wide, w, h);
    const PaletteStats palette(wide, indexes.data(), w, h);
    std::vector<unsigned> numbers;
    for (unsigned i = 0; i < kNumVariedOrders && numbers.size() < count; i++) {
      if (stats.transparent || !VariedOrderNeedsAlpha(i)) numbers.push_back(i);
    }
    /* The best ones come first, so it is pointless to go on after this many without a gain. */
    const size_t kMaxWithoutGain = 15;
    std::set<Order> tried;
    for (size_t i = 0, without = 0; i < numbers.size() && without < kMaxWithoutGain;) {
      const size_t step = std::min(kMaxWithoutGain - without, numbers.size() - i);
      const unsigned workers = strategy == FILTER_GENETIC ? 1 : std::min<size_t>(threads, step);
      /* Not less than 2 threads, because that would change the result. */
      ECTOptions shared(options);
      if (workers > 1) shared.DeflateMultithreading = std::min(shared.DeflateMultithreading, 2u);
      std::vector<Trial> trials(step, {strategy, ColorMode(PALETTE, simple.depth), {}, 0});
      std::vector<size_t> sizes(step, SIZE_MAX);
      std::vector<Order> orders(step);
      RunJobs(step, workers, [&](size_t k) {orders[k] = MakeVariedOrder(palette, numbers[i + k], threads / workers);});
      for (size_t k = 0; k < step; k++) {
        if (!tried.insert(orders[k]).second) orders[k].clear();
      }
      RunJobs(step, workers, [&](size_t k) {
        Trial& trial = trials[k];
        if (orders[k].empty()) return;
        for (unsigned char color : orders[k]) trial.mode.palette.insert(trial.mode.palette.end(), palette.color(color), palette.color(color) + 4);
        trial.filtered = Filter(pixels, strategy, trial.mode, scorer, threads / workers);
        Estimate(trial);
        sizes[k] = Encode(&trial, shared, threads / workers);
      });
      for (size_t k = 0; k < step; k++) without = update(trials[k], sizes[k]) ? 0 : without + 1;
      i += step;
    }
  }

  /* With less than 8 bits per pixel there is less data, but filters and matches work on whole
     bytes. */
  if (simple.depth < 8) run(wide);

  /* For very small files, the size of the palette matters. */
  const size_t n = stats.numcolors, colorbytes = (n + 2) * 40;
  if (best.size < 3800 && numpixels < 100000 && ((n + 2) * 390 + 370 > numpixels || n > 170) && (colorbytes > best.size || n > 180) &&
      (colorbytes / 2 > best.size || n < 24) &&
      (options_.Mode > 2 || (best.size < 3400 && numpixels < 20000 && (colorbytes * 7 / 20 > best.size || n < 64)))) {
    const bool gray = !stats.colored && family != NOT_GRAY;
    run(ColorMode(gray ? stats.transparent ? GRAY_ALPHA : GRAY : stats.transparent ? RGBA : RGB, 8));
  }
  return best;
}

/* Runs RunUsualModes() for the filter strategies that are usually good. */
void StillImage::RunUsualTrials() {
  const FilterStrategy exact = level_ < 8 ? FILTER_EXACT : FILTER_EXACT_ROWS;
  std::vector<FilterStrategy> strategies, rejected;
  if (options_.Allfilters) {
    strategies = {FILTER_GIVEN, FILTER_NONE, exact, FILTER_SUB, FILTER_UP, FILTER_AVERAGE, FILTER_PAETH, FILTER_ENTROPY, FILTER_BIGRAMS,
                  FILTER_INCREMENTAL, FILTER_INCREMENTAL2, FILTER_INCREMENTAL3};
    if (options_.Allfiltersbrute) strategies.insert(strategies.end(), {FILTER_BYTES, FILTER_SUM});
  } else {
    /* Whether filters help. Earlier versions of ECT made the same test, and only encoded what was
       better. With another color type than that of the file, theirs could be different, so then it
       only counts if the difference is large. */
    const Pixels pixels = {pixels_.data(), ColorMode(RGBA, depth_)};
    const ColorMode mode = GetSimilarMode(pixels, false);
    Trial plain = {FILTER_NONE, mode, {}, 0}, filtered = {FILTER_SUM_SIGNED, mode, {}, 0};
    const size_t plainsize = GetQuickSize(pixels, &plain), filteredsize = GetQuickSize(pixels, &filtered);
    const bool same = mode.type == header_.mode.type;
    const auto larger = [same](size_t a, size_t b) {return a > (same ? b : b + b / 4 + 500);};
    const bool use_plain = unusual_ || !larger(plainsize, filteredsize);
    const bool use_filter = unusual_ || (same ? larger(plainsize, filteredsize) : !larger(filteredsize, plainsize));
    const FilterStrategy filter = options_.Allfilterscheap ? FILTER_ALL_INCREMENTAL : level_ == 2 ? FILTER_BIGRAMS : exact;
    (use_plain ? strategies : rejected).push_back(FILTER_NONE);
    (use_filter ? strategies : rejected).push_back(filter);
    /* At level 9, it is worth the time to be sure. */
    if (use_plain && (level_ == 9 || unusual_) && (filter != exact || !use_filter)) {
      strategies.push_back(exact);
      if (filter == exact) rejected.clear();
    }
  }
  /* With few strategies, it is better to use the threads for the parts of an image. */
  unsigned workers = 1;
  std::vector<ECTOptions> variants(1, options_);
  if (options_.Allfilters) {
    workers = std::min<size_t>(threads_, strategies.size());
    if (workers > 1) variants[0].DeflateMultithreading = 0;
  } else if ((level_ == 9 || unusual_) && strategies.size() > 1 && threads_ > 1 && options_.DeflateMultithreading > 1) {
    /* Earlier versions of ECT only used --mt-deflate for these if one of the strategies was
       clearly better. It changes the result, so try both. */
    workers = 2;
    variants.push_back(options_);
    variants[1].DeflateMultithreading = 0;
  }
  const size_t count = strategies.size();
  std::vector<Usual> results(count * variants.size());
  RunJobs(results.size(), workers, [&](size_t i) {results[i] = RunUsualModes(strategies[i % count], 0, variants[i / count], threads_ / workers);});

  /* The genetic search starts with the best filter types so far. */
  const Usual& best = *std::min_element(results.begin(), results.end(), [](const Usual& a, const Usual& b) {return a.size < b.size;});
  const bool smaller = best.size <= GetKept().size() && metadata_.AddTo(best_).size() < png_.size();
  population_ = smaller ? best.types : filters_;
  reduced_ = smaller && depth_ == 16 && best.mode.depth <= 8;
  for (const Usual& result : results) population_.insert(population_.end(), result.types.begin(), result.types.end());
  /* These are only encoded if they look better. */
  for (FilterStrategy strategy : rejected) AddTrial(strategy, best.mode);
}

/* Runs genetic searches that start with the filter types of the usual trials, and random ones. */
void StillImage::RunGeneticTrials() {
  const size_t size = GeneticSettings().population * header_.h;
  const size_t used = std::min(population_.size(), size);
  population_.resize(size);
  RandomFilters(population_.data() + used, size - used);
  const ColorMode mode = bestmode_;
  /* With 8 bits per sample, hidden pixels can get better colors. */
  Bytes pixels;
  if (reduced_) {
    pixels.resize(pixels_.size() / 2);
    Convert(pixels_.data(), ColorMode(RGBA, 16), pixels.data(), ColorMode(RGBA, 8), header_.w, header_.h);
    pixels.swap(pixels_);
    cleaned_.clear();
    indexes_.clear();
    colors_ = cleancolors_ = ColorMode();
    depth_ = 8;
  }
  /* Which of the three ways to estimate the size works best depends on the image. */
  for (unsigned scorer = 0; scorer < 3; scorer++) {
    std::vector<ColorMode> modes;
    RunUsualModes(FILTER_GENETIC, scorer, options_, threads_, &modes);
    if (!Clean(FILTER_GENETIC) && std::count(modes.begin(), modes.end(), mode)) continue;
    Bytes cleaned;
    Trial trial = {FILTER_GENETIC, mode, Filter(GetPixels(FILTER_GENETIC, &cleaned), FILTER_GENETIC, mode, scorer, threads_), 0};
    Encode(&trial, options_, threads_);
  }
  if (reduced_) {
    pixels.swap(pixels_);
    depth_ = 16;
  }
}

/* Returns the file with its image data, but without metadata. */
Bytes StillImage::GetKept() const {
  Bytes idat;
  for (const Chunk& chunk : ReadChunks(png_)) {
    if (chunk.Is("IDAT")) idat.insert(idat.end(), chunk.data, chunk.data + chunk.size);
  }
  return MakeFile(header_, idat);
}

/* Decodes the result and compares it with the original. */
bool StillImage::Verify(const Bytes& result) const {
  Header header;
  Bytes stored;
  if (Decode(result, &header, &stored) || header.w != header_.w || header.h != header_.h) return false;
  const ColorMode raw(RGBA, depth_);
  const size_t storedbytes = header.mode.RowBytes(header.w), rowbytes = raw.RowBytes(header.w);
  const size_t pixel = depth_ / 2, alpha = pixel / 4 * 3;
  /* Some rows at a time, so that the pixels stay in the cache. */
  const size_t step = 65536 / rowbytes + 1;
  Bytes pixels(step * rowbytes), original(pixels_.empty() ? pixels.size() : 0);
  for (size_t y = 0; y < header.h; y += step) {
    const size_t rows = std::min(step, header.h - y);
    if (pixels_.empty()) Convert(&indexes_[y * header.w], colors_, original.data(), raw, header.w, rows);
    const unsigned char* const before = pixels_.empty() ? original.data() : &pixels_[y * rowbytes];
    Convert(&stored[y * storedbytes], header.mode, pixels.data(), raw, header.w, rows);
    if (!memcmp(before, pixels.data(), rows * rowbytes)) continue;
    if (options_.Strict || frames_) return false;
    for (size_t i = 0; i < rows * rowbytes; i += pixel) {
      const unsigned char* a = before + i;
      const unsigned char* b = &pixels[i];
      if (memcmp(a, b, pixel) && (a[alpha] || a[pixel - 1] || b[alpha] || b[pixel - 1])) return false;
    }
  }
  return true;
}

bool StillImage::Optimize(Bytes* result) {
  Bytes stored;
  if (const char* error = Decode(png_, &header_, &stored, &filters_)) return Fail(error);
  /* The frames of an animation use the color mode of the file, and may be drawn on top of
     this image. So the mode, interlacing and hidden pixels have to stay as they are. Files
     without acTL can have frames too, which repair tools and lenient decoders use. */
  frames_ = HasChunk(png_, "acTL") || HasChunk(png_, "fcTL") || HasChunk(png_, "fdAT");
  if (header_.mode.type == PALETTE) lastindex_ = GetLastIndex(stored, header_);
  unusual_ = HasChunk(png_, "iCCP") || (header_.mode.type == PALETTE && lastindex_ >= header_.mode.NumColors());
  for (const char* chunk : {"bKGD", "hIST", "sBIT"}) unusual_ |= HasChunk(png_, chunk);
  thorough_ = IsExhaustive(options_);
  /* To start threads would take longer than what they do. */
  if (level_ < 2 && (size_t)header_.w * header_.h < 32768) threads_ = 1;
  small_ = !thorough_ && level_ > 1 && (size_t)header_.w * header_.h <= 16384;
  depth_ = header_.mode.depth == 16 ? 16 : 8;
  const ColorMode raw(RGBA, depth_);
  if (header_.mode.type == PALETTE) {
    ReadIndexed(stored.data(), header_.mode, header_.w, header_.h, &indexes_, &colors_);
    hidden_ = HasHiddenPixels(colors_.palette, 8);
    cleancolors_ = colors_;
    if (hidden_) CleanHiddenPixels(&cleancolors_.palette, 8, colors_.NumColors(), 1, FILTER_SUB, 256, true);
  }
  if (header_.mode.type != PALETTE || thorough_) {
    pixels_.resize(header_.h * raw.RowBytes(header_.w));
    Convert(stored.data(), header_.mode, pixels_.data(), raw, header_.w, header_.h);
    hidden_ = HasHiddenPixels(pixels_, depth_);
  }
  Bytes().swap(stored);
  ReadMetadata();

  if (options_.Reuse) {
    AddTrial(FILTER_GIVEN, header_.mode);
    RunTrials();
  } else if (level_ < 2) {
    RankModes();
    RunFastTrials();
  } else {
    RankModes();
    RunRace();
    if (options_.palette_sort && !options_.Allfilters) AddSortedTrials();
    if (options_.Allfilters) {
      for (FilterStrategy strategy : GetAllStrategies(options_, level_ < 8 ? FILTER_EXACT : FILTER_EXACT_ROWS)) AddTrials(strategy);
    }
    if (thorough_) RunUsualTrials();
    RunTrials();
    if (options_.Allfiltersbrute || options_.Genetic) RunGeneticTrials();
  }

  /* The image data of the original is smaller if a stronger encoder made the file. */
  const Bytes kept = GetKept();
  if (kept.size() < best_.size()) best_ = kept;
  *result = metadata_.AddTo(best_);
  if (!Verify(*result)) return Fail("the optimized file does not decode to the original image, so it is not used");
  if (result->size() >= png_.size()) *result = png_;
  return true;
}

/* Makes a file smaller. The result is the file itself if that is not possible. Returns false
   if there is an error. */
bool OptimizeImage(const char* name, const Bytes& png, const ECTOptions& options, unsigned threads, Bytes* result) {
  switch (OptimizeAnimation(name, png, options, threads, result)) {
    case ANIMATION_OPTIMIZED: return true;
    case ANIMATION_ERROR: return false;
    default: return StillImage(name, png, options, threads).Optimize(result);
  }
}

}  // namespace

}  // namespace png

unsigned OptimizePNG(const char* path, const ECTOptions& given) {
  using namespace png;
  Bytes original;
  if (ReadFile(path, &original)) return 1;
  ECTOptions options(given);
  /* Level 1 only tries a few ways to encode an image, which is not what options that take longer ask
     for. For animations, that would be the smallest part of the work. */
  const unsigned level = options.Mode % 10000;
  if (level < 2 && (options.Reuse || options.Allfilters || options.Allfilterscheap || options.Genetic || options.Extreme > 1 ||
                    options.palette_sort || HasChunk(original, "acTL"))) {
    options.Mode += 2 - level;
  }
  /* A signature becomes invalid with any change of the file. */
  if (!options.strip && HasChunk(original, "dSIG")) {
    if (options.SavingsCounter) {
      fprintf(stderr, "%s: digitally signed, left alone (use -strip to drop the signature and optimize)\n", path);
    }
    return 0;
  }

  const unsigned threads = GetThreadsPerFile(options);
  Bytes input(original);
  OrientedImage image;
  if (options.Autorotate && image.Read(input) && image.orientation() != 1) {
    const Bytes turned = image.Turn(image.orientation());
    if (!turned.empty()) input = turned;
  }

  Bytes best;
  bool ok = OptimizeImage(path, input, options, threads, &best);
  if (!ok) best = input;
  /* The estimate for the ranking rarely finds the best orientation, but it is usually among
     the first four. */
  unsigned tried = 0;
  if (ok && options.TryOrientations && image.Read(input)) {
    /* -strip removes the orientation, but the image is wrong without it. */
    const auto add_orientation = [&](const Bytes& before, Bytes* png) {
      if (options.strip && GetOrientation(before) != 1) *png = AddOrientation(*png, GetOrientation(before));
    };
    add_orientation(input, &best);
    for (unsigned turn : image.Rank(threads)) {
      if (turn == 1 || tried >= options.TryOrientations) continue;
      tried++;
      const Bytes turned = image.Turn(turn);
      Bytes result;
      if (turned.empty() || !OptimizeImage(path, turned, options, threads, &result)) continue;
      add_orientation(turned, &result);
      if (result.size() < best.size()) best.swap(result);
    }
  }
  if (best != original && ReplaceFile(path, best.data(), best.size())) return 1;
  return !ok;
}
