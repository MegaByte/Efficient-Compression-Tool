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
    unsigned scorer;  // for the genetic search, see GeneticSettings
    std::vector<ColorMode> modes;  // to choose from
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
  void AddTrial(FilterStrategy strategy);
  void Preselect();
  void Run(Trial* trial, unsigned threads, bool deflate_threads) const;
  void RunTrials();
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

void StillImage::AddTrial(FilterStrategy strategy) {
  Trial trial = {strategy, 0, {}, {}};
  if (strategy == FILTER_GIVEN || frames_) {
    trial.modes.push_back(header_.mode);
  } else {
    /* The ranking shows which modes are good with and without filters. */
    const size_t max = std::max(options_.palette_sort, 1u);
    for (const RankedMode& ranked : ranked_) {
      if (trial.modes.size() < max && (strategy == FILTER_GENETIC || ranked.filtered == (strategy != FILTER_NONE))) trial.modes.push_back(ranked.mode);
    }
  }
  trials_.push_back(trial);
}

/* Removes the one with filters or the one without if it is unlikely to be smaller. */
void StillImage::Preselect() {
  size_t best[2] = {SIZE_MAX, SIZE_MAX};
  for (const RankedMode& ranked : ranked_) best[ranked.filtered] = std::min(best[ranked.filtered], ranked.size);
  const size_t smallest = std::min(best[0], best[1]);
  /* If the difference is small, only the real encoder can tell. */
  const size_t limit = level_ >= 9 ? smallest + smallest / 100 : smallest;
  if (limit == smallest && best[0] == best[1]) best[1]++;
  trials_.erase(std::remove_if(trials_.begin(), trials_.end(), [&](const Trial& t) {return best[t.strategy != FILTER_NONE] > limit;}), trials_.end());
}

void StillImage::Run(Trial* trial, unsigned threads, bool deflate_threads) const {
  const FilterStrategy strategy = trial->strategy;
  ECTOptions options(options_);
  if (!deflate_threads) options.DeflateMultithreading = 0;
  EncoderSettings settings = GetEncoderSettings(options, strategy, threads);
  settings.filter.genetic.scorer = trial->scorer;
  settings.filter.types = strategy == FILTER_GENETIC ? population_.data() : filters_.data();
  settings.clean = Clean(strategy);
  Bytes cleaned;
  if (settings.clean) {
    cleaned = pixels_;
    CleanHiddenPixels(&cleaned, depth_, header_.w, header_.h, strategy <= FILTER_PAETH ? strategy : FILTER_SUB);
  }
  Header header(header_);
  header.interlaced = frames_ && header_.interlaced;
  for (const ColorMode& mode : trial->modes) {
    header.mode = mode;
    const Bytes& pixels = settings.clean ? cleaned : pixels_;
    const Bytes result = MakeFile(header, EncodeImage(pixels.data(), ColorMode(RGBA, depth_), header, settings));
    if (trial->result.empty() || result.size() < trial->result.size()) trial->result = result;
  }
}

/* Runs all trials and updates the best result. */
void StillImage::RunTrials() {
  /* The slowest one goes first. */
  std::vector<Trial*> order;
  for (Trial& trial : trials_) order.push_back(&trial);
  std::stable_partition(order.begin(), order.end(), [](const Trial* t) {return t->strategy == FILTER_DEFAULT;});
  /* The genetic search uses all threads itself. */
  const unsigned workers = trials_[0].strategy == FILTER_GENETIC ? 1 : std::min<size_t>(threads_, trials_.size());
  RunJobs(order.size(), workers, [&](size_t i) {Run(order[i], threads_ / workers, workers == 1);});
  for (const Trial& trial : trials_) {
    if (best_.empty() || trial.result.size() < best_.size()) best_ = trial.result;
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
    AddTrial(FILTER_GENETIC);
    trials_.back().scorer = scorer;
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
    AddTrial(FILTER_GIVEN);
  } else {
    RankModes();
    if (options_.Allfilters) {
      AddTrial(FILTER_GIVEN);
      for (FilterStrategy strategy : GetAllStrategies(options_)) AddTrial(strategy);
    } else {
      AddTrial(FILTER_NONE);
      AddTrial(options_.Allfilterscheap ? FILTER_ALL_INCREMENTAL : level_ == 1 ? FILTER_ENTROPY : FILTER_DEFAULT);
      Preselect();
    }
  }
  RunTrials();
  if (!options_.Reuse && (options_.Allfiltersbrute || options_.Genetic)) {
    AddGeneticTrials();
    RunTrials();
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
