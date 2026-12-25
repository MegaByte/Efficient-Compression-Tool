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

#include "../main.h"
#include "../parallel.h"
#include "../support.h"
#include "animation.h"
#include "encode.h"
#include "hidden.h"
#include "metadata.h"
#include "orientation.h"

namespace png {

namespace {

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
    unsigned scorer;  // for the genetic search, see GeneticSettings
    Bytes filtered;  // what to compress, once it is known
    Bytes result;
  };

  bool Fail(const char* message) const {
    fprintf(stderr, "%s: %s\n", name_, message);
    return false;
  }
  /* Whether the color of hidden pixels can change. */
  bool Clean(FilterStrategy strategy) const { return hidden_ && !options_.Strict && !frames_ && strategy != FILTER_GIVEN; }
  void ReadMetadata();
  void RankModes();
  void AddTrial(FilterStrategy strategy, const ColorMode& mode) { trials_.push_back({strategy, mode, 0, {}, {}}); }
  void AddTrials(FilterStrategy strategy);
  void AddBestTrials(size_t max, size_t limit, bool orders);
  void Run(Trial* trial, const ECTOptions& options, unsigned threads) const;
  void RunAll(const ECTOptions& options, bool again);
  void RunRace();
  void RunTrials();
  void RunSortedTrials();
  void AddGeneticTrials();
  bool Verify(const Bytes& result) const;

  const char* name_;
  const Bytes& png_;
  const ECTOptions& options_;
  const unsigned threads_;
  const unsigned level_;

  Header header_;
  unsigned depth_;     // of the decoded pixels
  Bytes pixels_;       // RGBA
  Bytes filters_;      // the filter types of the file
  Bytes population_;   // the filter types that the genetic search starts with
  bool frames_;        // whether there are frames of an animation
  bool hidden_;        // whether there are fully transparent pixels
  Metadata metadata_;
  std::vector<RankedMode> ranked_;
  std::vector<Trial> trials_;
  Bytes best_;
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

void StillImage::RankModes() {
  ModeSearch search;
  search.family = GetColorFamily(metadata_, header_.mode.type);
  if (frames_) search.fixed = &header_.mode;
  search.orders = std::max(level_ < 3 ? 8u : level_ < 5 ? 16u : 32u, options_.palette_sort);
  search.threads = threads_;
  Bytes cleaned;
  if (Clean(FILTER_SUB)) {
    cleaned = pixels_;
    CleanHiddenPixels(&cleaned, depth_, header_.w, header_.h, FILTER_SUB);
  }
  ranked_ = RankColorModes(cleaned.empty() ? pixels_.data() : cleaned.data(), header_.w, header_.h, depth_, search);
}

/* Adds trials for the best color modes with this filter strategy. */
void StillImage::AddTrials(FilterStrategy strategy) {
  if (strategy == FILTER_GIVEN || frames_) return AddTrial(strategy, header_.mode);
  /* The ranking shows which modes are good with and without filters. */
  size_t left = std::max(options_.palette_sort, 1u);
  for (const RankedMode& ranked : ranked_) {
    if (left && (strategy == FILTER_GENETIC || ranked.filtered == (strategy != FILTER_NONE))) {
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
  const FilterStrategy strategy = options_.Allfilterscheap ? FILTER_ALL_INCREMENTAL : level_ < 2 ? FILTER_ENTROPY : FILTER_DEFAULT;
  for (const RankedMode* ranked : best) AddTrial(ranked->filtered ? strategy : FILTER_NONE, ranked->mode);
}

void StillImage::Run(Trial* trial, const ECTOptions& options, unsigned threads) const {
  const FilterStrategy strategy = trial->strategy;
  EncoderSettings settings = GetEncoderSettings(options, strategy, threads);
  Header header(header_);
  header.interlaced = frames_ && header_.interlaced;
  header.mode = trial->mode;
  if (trial->filtered.empty()) {
    settings.filter.genetic.scorer = trial->scorer;
    settings.filter.types = strategy == FILTER_GENETIC ? population_.data() : filters_.data();
    const bool clean = Clean(strategy);
    Bytes cleaned;
    if (clean) {
      cleaned = pixels_;
      CleanHiddenPixels(&cleaned, depth_, header_.w, header_.h, strategy <= FILTER_PAETH ? strategy : FILTER_SUB);
    }
    trial->filtered = FilterPixels(clean ? cleaned.data() : pixels_.data(), ColorMode(RGBA, depth_), header, settings.filter, clean);
  }
  const Bytes& filtered = trial->filtered;
  trial->result = MakeFile(header, MakeZlib(settings.deflate(filtered.data(), filtered.size()), filtered.data(), filtered.size()));
}

/* Runs all trials. again is whether they run another time. */
void StillImage::RunAll(const ECTOptions& options, bool again) {
  /* The genetic search uses all threads itself. */
  const unsigned workers = trials_[0].strategy == FILTER_GENETIC ? 1 : std::min<size_t>(threads_, trials_.size());
  ECTOptions single(options);
  if (workers > 1) single.DeflateMultithreading = 0;
  RunJobs(trials_.size(), workers, [&](size_t i) {
    Run(&trials_[i], single, threads_ / workers);
    if (!again) Bytes().swap(trials_[i].filtered);
  });
}

/* Encodes the most promising color modes with little effort, and only keeps the best trial. This
   saves more than a higher effort for one mode. */
void StillImage::RunRace() {
  const size_t limit = ranked_[0].size + ranked_[0].size / 32;
  if (options_.Allfilters) AddBestTrials(8, limit, true);
  else AddBestTrials(level_ < 2 ? 1 : level_ < 8 ? 3 : level_ < 9 ? 5 : 8, limit, level_ > 5);
  if (trials_.size() < 2) return;
  ECTOptions options(options_);
  options.Mode = 3;
  options.Iterations = 1;
  options.Extreme = 0;
  RunAll(options, true);
  std::stable_sort(trials_.begin(), trials_.end(), [](const Trial& a, const Trial& b) {return a.result.size() < b.result.size();});
  /* These sizes are better than the estimates. */
  std::vector<RankedMode> raced;
  for (const Trial& trial : trials_) raced.push_back({trial.mode, trial.strategy != FILTER_NONE, trial.result.size()});
  ranked_.insert(ranked_.begin(), raced.begin(), raced.end());
  trials_.resize(1);
}

/* Runs all trials and updates the best result. */
void StillImage::RunTrials() {
  RunAll(options_, false);
  for (const Trial& trial : trials_) {
    if (best_.empty() || trial.result.size() < best_.size()) best_ = trial.result;
  }
}

/* Like RunTrials(), but stops when several trials in a row are not better, as the most promising
   ones come first. */
void StillImage::RunSortedTrials() {
  const size_t kStep = 16;
  std::vector<Trial> all;
  all.swap(trials_);
  for (size_t i = 0; i < all.size(); i += kStep) {
    const size_t before = best_.size();
    trials_.assign(all.begin() + i, all.begin() + std::min(i + kStep, all.size()));
    RunTrials();
    if (before && best_.size() == before) return;
  }
}

/* Adds a genetic search that starts with the filter types of the results so far, and random
   ones. */
void StillImage::AddGeneticTrials() {
  std::vector<const Bytes*> sources = {&best_};
  for (const Trial& trial : trials_) sources.push_back(&trial.result);
  const size_t size = GeneticSettings().population * header_.h;
  for (const Bytes* source : sources) {
    Header header;
    Bytes pixels, types;
    if (population_.size() < size && !Decode(*source, &header, &pixels, &types)) population_.insert(population_.end(), types.begin(), types.end());
  }
  const size_t used = population_.size();
  population_.resize(size);
  RandomFilters(population_.data() + used, size - used);

  trials_.clear();
  /* Which of the three ways to estimate the size works best depends on the image. */
  for (unsigned scorer = 0; scorer < 3; scorer++) {
    const size_t first = trials_.size();
    AddTrials(FILTER_GENETIC);
    for (size_t i = first; i < trials_.size(); i++) trials_[i].scorer = scorer;
  }
}

/* Decodes the result and compares it with the original. */
bool StillImage::Verify(const Bytes& result) const {
  Header header;
  Bytes pixels;
  if (DecodeRGBA(result, depth_, &header, &pixels) || header.w != header_.w || header.h != header_.h) return false;
  if (pixels == pixels_) return true;
  if (options_.Strict || frames_) return false;
  const size_t pixel = depth_ / 2, alpha = pixel / 4 * 3;
  for (size_t i = 0; i < pixels.size(); i += pixel) {
    const unsigned char* a = &pixels_[i];
    const unsigned char* b = &pixels[i];
    if (memcmp(a, b, pixel) && (a[alpha] || a[pixel - 1] || b[alpha] || b[pixel - 1])) return false;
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
  depth_ = header_.mode.depth == 16 ? 16 : 8;
  const ColorMode raw(RGBA, depth_);
  pixels_.resize(header_.h * raw.RowBytes(header_.w));
  Convert(stored.data(), header_.mode, pixels_.data(), raw, header_.w, header_.h);
  Bytes().swap(stored);
  hidden_ = HasHiddenPixels(pixels_, depth_);
  ReadMetadata();

  if (options_.Reuse) {
    AddTrials(FILTER_GIVEN);
    RunTrials();
  } else {
    RankModes();
    if (options_.Allfilters) {
      if (!options_.palette_sort) RunRace();
      trials_.clear();
      AddTrials(FILTER_GIVEN);
      for (FilterStrategy strategy : GetAllStrategies(options_)) AddTrials(strategy);
      RunTrials();
      if (options_.Allfiltersbrute || options_.Genetic) {
        AddGeneticTrials();
        RunTrials();
      }
    } else if (options_.palette_sort) {
      AddBestTrials(options_.palette_sort, SIZE_MAX, true);
      RunSortedTrials();
    } else {
      RunRace();
      RunTrials();
    }
  }

  /* The image data of the original is smaller if a stronger encoder made the file. */
  Bytes idat;
  for (const Chunk& chunk : ReadChunks(png_)) {
    if (chunk.Is("IDAT")) idat.insert(idat.end(), chunk.data, chunk.data + chunk.size);
  }
  const Bytes kept = MakeFile(header_, idat);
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

unsigned OptimizePNG(const char* path, const ECTOptions& options) {
  using namespace png;
  Bytes original;
  if (ReadFile(path, &original)) return 1;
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
