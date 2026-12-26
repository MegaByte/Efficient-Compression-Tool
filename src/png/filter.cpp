//
//  filter.cpp
//  Efficient Compression Tool
//
//  Based on the filter strategies of LodePNG and ZopfliPNG by Lode Vandevenne.
//

#include "filter.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <numeric>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../libdeflate/libdeflate.h"
#include "../parallel.h"
#include "../unaligned.h"
#include "deflatesize.h"

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__ARM_NEON) && defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace png {

namespace {

/* Only uses 8 bits, so that the compiler can work on many bytes at once. If a and b are on the same side of c,
   their sum is farther away from c than each of them, so the result is never c. */
inline unsigned char Paeth(unsigned char a, unsigned char b, unsigned char c) {
  const unsigned char pa = b > c ? b - c : c - b;
  const unsigned char pb = a > c ? a - c : c - a;
  const unsigned char difference = pa > pb ? pa - pb : pb - pa;
  const unsigned char pc = (a > c) == (b > c) ? 255 : difference;
  const unsigned char nearest = pb < pa ? b : a;
  return pc < (pb < pa ? pb : pa) ? c : nearest;
}

/* The sum of the smaller one of x and flip - x for all bytes x, where flip is 255 or 256. */
uint64_t SumDifferences(const unsigned char* bytes, size_t size, bool signedbytes) {
  uint64_t sum = 0;
  size_t i = 0;
#if defined(__SSE2__) || defined(_M_X64)
  const __m128i zero = _mm_setzero_si128(), flip = signedbytes ? zero : _mm_set1_epi8(-1);
  __m128i sums = zero;
  for (; size - i >= 16; i += 16) {
    const __m128i x = _mm_loadu_si128((const __m128i*)(bytes + i));
    sums = _mm_add_epi64(sums, _mm_sad_epu8(_mm_min_epu8(x, _mm_sub_epi8(flip, x)), zero));
  }
  uint64_t parts[2];
  _mm_storeu_si128((__m128i*)parts, sums);
  sum = parts[0] + parts[1];
#elif defined(__ARM_NEON) && defined(__aarch64__)
  const uint8x16_t flip = vdupq_n_u8(signedbytes ? 0 : 255);
  while (size - i >= 16) {
    /* So many that the sums of 16 bits can not overflow. */
    uint16x8_t sums = vdupq_n_u16(0);
    for (const size_t end = i + std::min<size_t>((size - i) / 16, 128) * 16; i < end; i += 16) {
      const uint8x16_t x = vld1q_u8(bytes + i);
      sums = vpadalq_u8(sums, vminq_u8(x, vsubq_u8(flip, x)));
    }
    sum += vaddlvq_u16(sums);
  }
#endif
  for (; i < size; i++) {
    const unsigned char other = (signedbytes ? 0 : 255) - bytes[i];
    sum += std::min(bytes[i], other);
  }
  return sum;
}

/* Filters one row. prev is the row above, or 0 for the first one. */
void FilterRow(unsigned char* out, const unsigned char* row, const unsigned char* prev, size_t size, size_t bytewidth, unsigned type) {
  const size_t first = std::min(bytewidth, size);
  switch (type) {
    case 0:
      memcpy(out, row, size);
      break;
    case 1:
      memcpy(out, row, first);
      for (size_t i = first; i < size; i++) out[i] = row[i] - row[i - bytewidth];
      break;
    case 2:
      if (!prev) memcpy(out, row, size);
      else for (size_t i = 0; i < size; i++) out[i] = row[i] - prev[i];
      break;
    case 3:
      if (!prev) {
        memcpy(out, row, first);
        for (size_t i = first; i < size; i++) out[i] = row[i] - (row[i - bytewidth] >> 1);
      } else {
        for (size_t i = 0; i < first; i++) out[i] = row[i] - (prev[i] >> 1);
        for (size_t i = first; i < size; i++) out[i] = row[i] - ((row[i - bytewidth] + prev[i]) >> 1);
      }
      break;
    default:
      if (!prev) {
        FilterRow(out, row, prev, size, bytewidth, 1);
      } else {
        for (size_t i = 0; i < first; i++) out[i] = row[i] - prev[i];
        for (size_t i = first; i < size; i++) out[i] = row[i] - Paeth(row[i - bytewidth], prev[i], prev[i - bytewidth]);
      }
  }
}

/* Sets the color of fully transparent pixels to what the filter predicts. For types 1 and 4,
this does not improve the compression. */
void CleanRow(unsigned char* row, const unsigned char* prev, size_t size, unsigned type) {
  if (!type || (type == 2 && !prev)) {
    for (size_t i = 0; i < size; i += 4) {
      const uint32_t pixel = ECTLoadU32(&row[i]);
      ECTStoreU32(&row[i], row[i + 3] ? pixel : 0);
    }
  } else if (type == 2) {
    for (size_t i = 0; i < size; i += 4) {
      if (row[i + 3]) continue;
      memcpy(&row[i], &prev[i], 3);
    }
  } else if (type == 3) {
    for (size_t i = 0; i < size; i += 4) {
      if (row[i + 3]) continue;
      for (size_t k = i; k < i + 3; k++) row[k] = ((i ? row[k - 4] : 0) + (prev ? prev[k] : 0)) / 2;
    }
  }
}

/* Filters rows one after the other. */
class RowFilter {
 public:
  explicit RowFilter(const ImageRows& image)
      : image_(image), cleaned_(image.clean ? 6 * image.linebytes : 0) {}

  /* Filters the next row, and writes the type before it. */
  void Filter(unsigned type, unsigned char* out) {
    const unsigned char* row = image_.in + y_ * image_.linebytes;
    if (image_.clean) {
      unsigned char* copy = &cleaned_[type * image_.linebytes];
      memcpy(copy, row, image_.linebytes);
      CleanRow(copy, prev_, image_.linebytes, type);
      row = copy;
    }
    out[0] = type;
    FilterRow(out + 1, row, prev_, image_.linebytes, image_.bytewidth, type);
  }

  /* Goes to the next row. type is the one that this row uses. */
  void Next(unsigned type) {
    if (image_.clean) {
      unsigned char* copy = &cleaned_[5 * image_.linebytes];
      memcpy(copy, &cleaned_[type * image_.linebytes], image_.linebytes);
      prev_ = copy;
    } else {
      prev_ = image_.in + y_ * image_.linebytes;
    }
    y_++;
  }

 private:
  const ImageRows& image_;
  /* The current row for each type, and the row before it. */
  std::vector<unsigned char> cleaned_;
  const unsigned char* prev_ = 0;
  size_t y_ = 0;
};

/* Filters the image with these types. */
void ApplyFilters(const ImageRows& image, const unsigned char* types, unsigned char* out) {
  RowFilter filter(image);
  for (size_t y = 0; y < image.h; y++, out += image.linebytes + 1) {
    filter.Filter(types[y], out);
    filter.Next(types[y]);
  }
}

/* Uses the type with the lowest score for each row. rater has the functions
Score(row, size), where a row starts with its type, and Use(row, size) for the best one. */
template <class Rater>
void ChooseFilters(const ImageRows& image, unsigned char* out, Rater&& rater) {
  const size_t size = image.linebytes + 1;
  std::vector<unsigned char> rows(5 * size);
  RowFilter filter(image);
  for (size_t y = 0; y < image.h; y++, out += size) {
    unsigned best = 0;
    double bestscore = HUGE_VAL;
    for (unsigned i = 0; i < 5; i++) {
      const unsigned type = Rater::kLastFirst ? 4 - i : i;
      unsigned char* row = &rows[type * size];
      filter.Filter(type, row);
      const double score = rater.Score(row, size);
      if (score < bestscore) {
        bestscore = score;
        best = type;
      }
    }
    memcpy(out, &rows[best * size], size);
    filter.Next(best);
    rater.Use(out, size);
  }
}

/* The base of the raters that only look at one row. */
struct RowRater {
  enum { kLastFirst = 0 };
  void Use(const unsigned char*, size_t) {}
};

/* The sum of the absolute differences. */
template <bool kSigned>
struct SumRater : RowRater {
  double Score(const unsigned char* row, size_t size) const {
    /* The values of type 0 are not differences, so they count as unsigned. It is almost never
    chosen because of this, but that is justified. */
    if (kSigned || row[0]) return SumDifferences(row + 1, size - 1, kSigned);
    return std::accumulate(row + 1, row + size, (uint64_t)0);
  }
};

/* The number of different bytes. */
struct BytesRater : RowRater {
  double Score(const unsigned char* row, size_t size) const {
    unsigned char occurs[256] = {0};
    for (size_t i = 0; i < size; i++) occurs[row[i]] = 1;
    return std::count(occurs, occurs + 256, 1);
  }
};

/* The number of different pairs of bytes. The type counts as a pair by itself. */
class BigramsRater : public RowRater {
 public:
  double Score(const unsigned char* row, size_t size) {
    if (!++number_) {
      std::fill(last_.begin(), last_.end(), 0);
      number_ = 1;
    }
    unsigned count = 0;
    for (size_t i = 2; i < size; i++) {
      unsigned& last = last_[row[i - 1] << 8 | row[i]];
      count += last != number_;
      last = number_;
    }
    return count + (last_[row[0]] != number_);
  }

 private:
  /* The number of the last row in which each pair occurred. */
  std::vector<unsigned> last_ = std::vector<unsigned>(65536);
  unsigned number_ = 0;
};

/* Counts how often each byte occurs. Several tables are faster if bytes repeat. */
void CountBytes(const unsigned char* bytes, size_t size, uint32_t* counts) {
  std::fill(counts, counts + 256, 0);
  size_t i = 0;
  if (size < 512) {
    for (; i < size; i++) counts[bytes[i]]++;
    return;
  }
  uint32_t parts[3][256] = {{0}};
  for (; size - i >= 8; i += 8) {
    const uint64_t x = ECTLoadU64(bytes + i);
    counts[x & 255]++;
    parts[0][x >> 8 & 255]++;
    parts[1][x >> 16 & 255]++;
    parts[2][x >> 24 & 255]++;
    counts[x >> 32 & 255]++;
    parts[0][x >> 40 & 255]++;
    parts[1][x >> 48 & 255]++;
    parts[2][x >> 56]++;
  }
  for (; i < size; i++) counts[bytes[i]]++;
  for (i = 0; i < 256; i++) counts[i] += parts[0][i] + parts[1][i] + parts[2][i];
}

/* The entropy of the bytes. */
class EntropyRater : public RowRater {
 public:
  explicit EntropyRater(size_t size) : bits_(size + 1) {
    for (size_t i = 1; i <= size; i++) {
      const float probability = i / (float)size;
      bits_[i] = std::log2(1 / probability) * probability;
    }
  }
  double Score(const unsigned char* row, size_t size) const {
    uint32_t counts[256];
    CountBytes(row, size, counts);
    float sum = 0;
    for (uint32_t count : counts) sum += bits_[count];
    return sum;
  }

 private:
  std::vector<float> bits_;  /* The size of all bytes that occur this often, relative to the row. */
};

/* The window that is large enough for all data, if possible. */
unsigned WindowBits(size_t size) {
  unsigned bits = 9;
  while (bits < 15 && size >> bits) bits++;
  return bits;
}

/* The size after deflate, together with some rows above. How well a row compresses mostly
depends on how well it matches them, so with them this finds better types for most images. But
for some, it only finds types that are good for the next rows, and not for the whole image. */
class DeflateRater {
 public:
  enum { kLastFirst = 0 };

  /* chain is how many positions to compare for a match, without exact. */
  DeflateRater(size_t size, unsigned numrows, bool exact, unsigned chain = 100)
      : above_(numrows * size), buffer_(above_ + size + DeflateSize::kPadding),
        size_(exact ? DeflateSize::Settings{false, 0, 258, 258, 550, true, WindowBits(above_ + size), 3}
                    : DeflateSize::Settings{false, 0, 258, 258, chain}, size) {}

  double Score(const unsigned char* row, size_t size) {
    memcpy(&buffer_[filled_], row, size);
    if (!filled_) {
      size_.Start(buffer_.data());
      return size_.Finish(size);
    }
    if (!row[0]) {
      size_.Start(buffer_.data());
      size_.Add(filled_);
    }
    return size_.Try(filled_ + size);
  }
  void Use(const unsigned char* row, size_t size) {
    memcpy(&buffer_[filled_], row, size);
    filled_ += size;
    if (filled_ > above_) {
      memmove(&buffer_[0], &buffer_[size], above_);
      filled_ = above_;
    }
  }

 private:
  const size_t above_;
  std::vector<unsigned char> buffer_;  /* The rows above. */
  size_t filled_ = 0;
  DeflateSize size_;
};

/* The size after deflate, as a continuation of all rows above. */
class IncrementalRater {
 public:
  /* Type 0 is the most likely one, and was compared last. */
  enum { kLastFirst = 1 };

  IncrementalRater(const ImageRows& image, FilterStrategy strategy)
      : buffer_(image.h * (image.linebytes + 1) + DeflateSize::kPadding),
        size_({strategy == FILTER_INCREMENTAL3, 16, 258, 258,
               strategy == FILTER_INCREMENTAL ? 200u : strategy == FILTER_INCREMENTAL2 ? 1100u : 4096u,
               true, WindowBits(image.h * (image.linebytes + 1)), 8}, image.linebytes + 1) {
    size_.Start(buffer_.data());
  }
  double Score(const unsigned char* row, size_t size) {
    memcpy(&buffer_[filled_], row, size);
    return size_.Try(filled_ + size);
  }
  void Use(const unsigned char* row, size_t size) {
    memcpy(&buffer_[filled_], row, size);
    filled_ += size;
    size_.Add(filled_);
  }

 private:
  std::vector<unsigned char> buffer_;  /* The rows above. */
  size_t filled_ = 0;
  DeflateSize size_;
};

/* Three ways to estimate the size of a filtered image. Which one ranks best depends on the image.
   Short chains are good enough for this. But it has to search for matches: with the entropy or the
   sum of absolute differences, the genetic search finds nothing better than the other strategies. */
DeflateSize::Settings GetImageSettings(unsigned scorer, size_t size) {
  static const DeflateSize::Settings kSettings[3] = {{false, 0, 258, 258, 32, true}, {false, 0, 258, 258, 200, true}, {false, 0, 64, 64, 8, true}};
  DeflateSize::Settings settings(kSettings[scorer]);
  settings.window_bits = WindowBits(size);
  return settings;
}

/* xorshift+ */
class Random {
 public:
  uint64_t Next() {
    uint64_t x = state_[0];
    const uint64_t y = state_[1];
    state_[0] = y;
    x ^= x << 23;
    state_[1] = x ^ y ^ (x >> 17) ^ (y >> 26);
    return state_[1] + y;
  }
  /* Returns a number between 0 and 1. */
  double NextDouble() { return (double)Next() / (double)UINT64_MAX; }
  /* Returns whether something with this probability happens. */
  bool Happens(double probability) { return NextDouble() < probability; }

 private:
  uint64_t state_[2] = {1, 2};
};

std::atomic<bool> interrupted(false);

void HandleInterrupt(int) { interrupted.store(true); }

/* While one of these exists, Ctrl+C ends the genetic searches instead of the program. */
class InterruptHandler {
 public:
  InterruptHandler() {
    std::lock_guard<std::mutex> lock(mutex());
    if (count()++) return;
    interrupted.store(false);
    previous() = std::signal(SIGINT, HandleInterrupt);
  }
  ~InterruptHandler() {
    std::lock_guard<std::mutex> lock(mutex());
    if (!--count()) std::signal(SIGINT, previous());
  }

 private:
  typedef void (*Handler)(int);
  static std::mutex& mutex() { static std::mutex m; return m; }
  static int& count() { static int c = 0; return c; }
  static Handler& previous() { static Handler p = SIG_DFL; return p; }
};

/* Looks for better filters by mutation and recombination. */
class GeneticSearch {
 public:
  GeneticSearch(const ImageRows& image, const FilterSettings& settings);

  /* Returns the best filter types. */
  std::vector<unsigned char> Run();

 private:
  typedef std::vector<unsigned char> Genome;

  struct Individual {
    Genome genome;
    size_t size;
  };

  /* Scoring takes nearly all of the time, so several threads do it. */
  struct Worker {
    Worker(size_t size, const DeflateSize::Settings& settings) : buffer(size + DeflateSize::kPadding), estimate(settings, 0) {}
    std::vector<unsigned char> buffer;
    DeflateSize estimate;
  };

  void Score(const std::vector<unsigned>& indexes);
  const Genome& SelectParent();
  void MakeChild(Genome* child);
  Genome TryAll();

  const ImageRows& image_;
  const FilterSettings& settings_;
  const size_t outsize_;
  std::vector<Individual> population_;
  std::vector<unsigned> ranking_;  /* From the smallest to the largest. */
  size_t totalsize_ = 0;
  std::vector<Worker> workers_;
  Random random_;

  /* The scores of earlier genomes. Many of them come up again, especially for images with
  few rows. The memory use is limited because the genomes of tall images are long. */
  enum { MAX_KNOWN = 64 << 20 };
  std::unordered_map<std::string, size_t> known_;
  size_t knownbytes_ = 0;
  std::mutex mutex_;
};

GeneticSearch::GeneticSearch(const ImageRows& image, const FilterSettings& settings)
    : image_(image), settings_(settings), outsize_(image.h * (image.linebytes + 1)),
      population_(std::max(settings.genetic.population, 2u)) {
  const unsigned char* initial = settings.types;
  for (Individual& individual : population_) {
    individual.genome.resize(image.h);
    if (initial) {
      std::copy(initial, initial + image.h, individual.genome.begin());
      initial += image.h;
    } else {
      for (unsigned char& type : individual.genome) type = random_.Next() % 5;
    }
  }
  /* More threads than children would only help once, for the initial population. */
  const unsigned threads = std::min(settings.threads, std::max(settings.genetic.offspring, 2u));
  workers_.reserve(std::max(threads, 1u));
  while (workers_.size() < workers_.capacity()) workers_.emplace_back(outsize_, GetImageSettings(settings.genetic.scorer, outsize_));
}

/* Sets the sizes of these individuals. */
void GeneticSearch::Score(const std::vector<unsigned>& indexes) {
  std::atomic<size_t> next(0);
  RunJobs(workers_.size(), workers_.size(), [&](size_t w) {
    Worker& worker = workers_[w];
    for (size_t i; (i = next.fetch_add(1)) < indexes.size();) {
      Individual& individual = population_[indexes[i]];
      const std::string key(individual.genome.begin(), individual.genome.end());
      {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = known_.find(key);
        if (found != known_.end()) {
          individual.size = found->second;
          continue;
        }
      }
      ApplyFilters(image_, individual.genome.data(), worker.buffer.data());
      worker.estimate.Start(worker.buffer.data());
      individual.size = worker.estimate.Finish(outsize_) / 2048;
      std::lock_guard<std::mutex> lock(mutex_);
      if (knownbytes_ + key.size() <= MAX_KNOWN && known_.emplace(key, individual.size).second) knownbytes_ += key.size();
    }
  });
}

/* Better ones are more likely. */
const GeneticSearch::Genome& GeneticSearch::SelectParent() {
  size_t selection = SIZE_MAX;
  for (unsigned i = 0; i < settings_.genetic.tournament; i++) {
    selection = std::min(selection, (size_t)(random_.NextDouble() * totalsize_));
  }
  size_t sum = 0;
  for (unsigned index : ranking_) {
    sum += population_[index].size;
    if (sum > selection) return population_[index].genome;
  }
  return population_[ranking_.back()].genome;
}

/* Replaces the genome of a child, which can be a parent at the same time. */
void GeneticSearch::MakeChild(Genome* child) {
  const Genome& parent1 = SelectParent();
  const Genome& parent2 = SelectParent();
  const size_t h = image_.h;
  if (random_.Happens(settings_.genetic.crossover)) {
    /* The second parent replaces a part in the middle. */
    size_t begin = random_.Next() % h;
    size_t end = random_.Next() % h;
    if (begin > end) std::swap(begin, end);
    if (child != &parent1) {
      std::copy(parent1.begin(), parent1.begin() + begin, child->begin());
      std::copy(parent1.begin() + end, parent1.end(), child->begin() + end);
    }
    if (child != &parent2) std::copy(parent2.begin() + begin, parent2.begin() + end, child->begin() + begin);
  } else {
    const Genome& parent = random_.Next() & 1 ? parent1 : parent2;
    if (child != &parent) *child = parent;
  }
  for (unsigned char& type : *child) {
    if (random_.Happens(settings_.genetic.mutation)) type = random_.Next() % 5;
  }
}

/* Tries all combinations. */
GeneticSearch::Genome GeneticSearch::TryAll() {
  Genome genome(image_.h);
  Genome best;
  size_t bestsize = SIZE_MAX;
  std::vector<unsigned char> out(outsize_);
  struct libdeflate_compressor* compressor = libdeflate_alloc_compressor(3);
  if (!compressor) exit(1);
  std::vector<unsigned char> packed(libdeflate_deflate_compress_bound(compressor, outsize_));
  for (bool more = true; more;) {
    ApplyFilters(image_, genome.data(), out.data());
    const size_t size = libdeflate_deflate_compress(compressor, out.data(), outsize_, packed.data(), packed.size());
    if (size < bestsize) {
      bestsize = size;
      best = genome;
    }
    more = false;
    for (size_t i = genome.size(); i-- && !more;) {
      genome[i] = (genome[i] + 1) % 5;
      more = genome[i];
    }
  }
  libdeflate_free_compressor(compressor);
  return best;
}

GeneticSearch::Genome GeneticSearch::Run() {
  const unsigned stagnations = settings_.genetic.stagnations;
  const bool quiet = settings_.quiet;
  if (image_.h * std::log2(5) < std::log2((double)population_.size() * stagnations)) return TryAll();

  if (!quiet) {
    printf("Genetic filtering has been enabled, which may take a long time to finish.\n"
           "The current generation and number of bytes are displayed. Genetic filtering\n"
           "will stop after %u generations without progress, or by pressing Ctrl+C.\n", stagnations);
  }
  const InterruptHandler handler;
  for (unsigned i = 0; i < population_.size(); i++) ranking_.push_back(i);
  Score(ranking_);
  for (const Individual& individual : population_) totalsize_ += individual.size;

  auto sort = [&]() {
    std::stable_sort(ranking_.begin(), ranking_.end(), [&](unsigned a, unsigned b) {return population_[a].size < population_[b].size;});
  };
  /* The children replace the worst individuals, so the best one always survives. */
  const unsigned numchildren = std::min<size_t>(settings_.genetic.offspring, population_.size() - 1);
  size_t bestsize = SIZE_MAX;
  unsigned since = 0;
  for (unsigned generation = 0;; generation++) {
    sort();
    const size_t size = population_[ranking_[0]].size;
    if (size < bestsize) {
      bestsize = size;
      since = 0;
      if (!quiet) {
        printf("Generation %u: %zu bytes\n", generation, bestsize);
        fflush(stdout);
      }
    } else {
      since++;
    }
    if (since >= stagnations || generation == settings_.genetic.generations) break;
    if (interrupted.load()) {
      if (!quiet) printf("Received SIGINT, stopping\n");
      break;
    }

    /* The children are made one after the other, as a child can be a parent of the next
    ones. They are scored together afterwards, so until then the size is that of the
    individual that they replace. */
    std::vector<unsigned> children;
    for (unsigned i = 0; i < numchildren; i++) {
      children.push_back(ranking_[ranking_.size() - 1 - i]);
      MakeChild(&population_[children.back()].genome);
    }
    for (unsigned child : children) totalsize_ -= population_[child].size;
    Score(children);
    for (unsigned child : children) totalsize_ += population_[child].size;
  }
  return population_[ranking_[0]].genome;
}

/* Uses the strategy with the smallest size for the whole image. scorer is how to get that. */
void UseBest(const ImageRows& image, const FilterSettings& settings, const std::vector<FilterStrategy>& strategies, const DeflateSize::Settings& scorer, unsigned char* out) {
  const size_t size = image.h * (image.linebytes + 1);
  std::vector<unsigned char> best;
  std::pair<uint64_t, size_t> bestsize(UINT64_MAX, 0);  // with the index, so that ties do not depend on the order
  std::mutex mutex;
  RunJobs(strategies.size(), settings.threads, [&](size_t i) {
    std::vector<unsigned char> filtered(size + DeflateSize::kPadding);
    FilterSettings single(settings);
    single.strategy = strategies[i];
    FilterImage(image, single, filtered.data());
    DeflateSize estimate(scorer, 0);
    estimate.Start(filtered.data());
    const std::pair<uint64_t, size_t> result(estimate.Finish(size), i);
    std::lock_guard<std::mutex> lock(mutex);
    if (result < bestsize) {
      bestsize = result;
      best.swap(filtered);
    }
  });
  std::copy(best.begin(), best.begin() + size, out);
}

/* Compares the entropy of rows of the same size, faster than EntropyRater. */
class QuickEntropy {
 public:
  explicit QuickEntropy(size_t size) : sums_(size + 1) {
    double last = 0;
    for (size_t n = 1; n <= size; n++) {
      const double value = n * std::log2((double)n);
      sums_[n] = sums_[n - 1] + (uint32_t)((value - last) * 256 + 0.5);
      last = value;
    }
  }

  /* The entropy is n * log2(n) - sum of c * log2(c) for n bytes that occur c times each. This returns
     the sum, so the largest result is the best one. */
  uint64_t Score(const unsigned char* row, size_t size) const {
    uint32_t counts[256];
    CountBytes(row, size, counts);
    uint64_t sum = 0;
    for (uint32_t count : counts) sum += sums_[count];
    return sum;
  }

 private:
  std::vector<uint64_t> sums_;  // c * log2(c)
};

/* Like the better one of FILTER_BRUTE_FORCE_ROWS and FILTER_ENTROPY, but the first one only compares
   the types that the second one ranks best. */
void FilterFast(const ImageRows& image, unsigned char* out) {
  const unsigned kTypes = 3;  // how many to compare
  const size_t size = image.linebytes + 1, total = image.h * size;
  std::vector<unsigned char> rows(5 * size), entropy(total + DeflateSize::kPadding), deflate(total + DeflateSize::kPadding);
  RowFilter filter(image), entropyfilter(image);
  const QuickEntropy quick(size);
  DeflateRater rater(size, 2, false, 12);
  typedef std::pair<uint64_t, unsigned> Ranked;
  Ranked ranking[5];
  const auto rank = [&](RowFilter* filter) {
    for (unsigned type = 0; type < 5; type++) {
      filter->Filter(type, &rows[type * size]);
      ranking[type] = {~quick.Score(&rows[type * size], size), type};
    }
    std::sort(ranking, ranking + 5);
  };
  for (size_t y = 0; y < image.h; y++) {
    if (image.clean) {
      /* The colors of hidden pixels depend on the types so far, which are not the same for both. */
      rank(&entropyfilter);
      entropyfilter.Next(ranking[0].second);
      memcpy(&entropy[y * size], &rows[ranking[0].second * size], size);
    }
    rank(&filter);
    if (!image.clean) memcpy(&entropy[y * size], &rows[ranking[0].second * size], size);

    /* The rater needs type 0 first. */
    Ranked* const none = std::find_if(ranking, ranking + 5, [](const Ranked& r) {return !r.second;});
    std::rotate(ranking, none, none + 1);
    std::pair<double, unsigned> best(HUGE_VAL, 0);
    for (unsigned i = 0; i < kTypes; i++) {
      const unsigned type = ranking[i].second;
      best = std::min(best, {rater.Score(&rows[type * size], size), type});
    }
    unsigned char* const row = &deflate[y * size];
    memcpy(row, &rows[best.second * size], size);
    filter.Next(best.second);
    rater.Use(row, size);
  }

  DeflateSize estimate({false, 0, 258, 258, 32}, 0);
  estimate.Start(entropy.data());
  const uint64_t entropysize = estimate.Finish(total);
  estimate.Start(deflate.data());
  const std::vector<unsigned char>& best = estimate.Finish(total) <= entropysize ? deflate : entropy;
  std::copy(best.begin(), best.begin() + total, out);
}

}  // namespace

void FilterImage(const ImageRows& image, const FilterSettings& settings, unsigned char* out) {
  FilterStrategy strategy = settings.strategy;
  if (!image.h || !image.linebytes) return;
  /* The strategies that search for matches can not handle this. */
  if (strategy > FILTER_BIGRAMS && strategy != FILTER_GIVEN && image.h * (image.linebytes + 1) > DeflateSize::kMaxSize) strategy = FILTER_ENTROPY;
  switch (strategy) {
    case FILTER_NONE: case FILTER_SUB: case FILTER_UP: case FILTER_AVERAGE: case FILTER_PAETH: {
      /* CleanHiddenPixels() already knows the type, and also looks at the pixels that follow. */
      ImageRows rows(image);
      rows.clean = false;
      ApplyFilters(rows, std::vector<unsigned char>(image.h, (unsigned char)strategy).data(), out);
      break;
    }
    case FILTER_GIVEN:
      ApplyFilters(image, settings.types, out);
      break;
    case FILTER_SUM:
      ChooseFilters(image, out, SumRater<false>());
      break;
    case FILTER_SUM_SIGNED: {
      ImageRows rows(image);
      rows.clean = false;
      ChooseFilters(rows, out, SumRater<true>());
      break;
    }
    case FILTER_BYTES:
      ChooseFilters(image, out, BytesRater());
      break;
    case FILTER_BIGRAMS:
      ChooseFilters(image, out, BigramsRater());
      break;
    case FILTER_ENTROPY:
      ChooseFilters(image, out, EntropyRater(image.linebytes + 1));
      break;
    case FILTER_BRUTE_FORCE:
      ChooseFilters(image, out, DeflateRater(image.linebytes + 1, 0, false));
      break;
    case FILTER_BRUTE_FORCE_ROWS:
      ChooseFilters(image, out, DeflateRater(image.linebytes + 1, 2, false));
      break;
    case FILTER_EXACT:
      ChooseFilters(image, out, DeflateRater(image.linebytes + 1, 0, true));
      break;
    case FILTER_EXACT_ROWS:
      ChooseFilters(image, out, DeflateRater(image.linebytes + 1, 2, true));
      break;
    case FILTER_INCREMENTAL: case FILTER_INCREMENTAL2: case FILTER_INCREMENTAL3:
      ChooseFilters(image, out, IncrementalRater(image, strategy));
      break;
    case FILTER_ALL_INCREMENTAL:
      UseBest(image, settings, {FILTER_INCREMENTAL, FILTER_INCREMENTAL2, FILTER_INCREMENTAL3},
              GetImageSettings(0, image.h * (image.linebytes + 1)), out);
      break;
    case FILTER_FAST:
      FilterFast(image, out);
      break;
    case FILTER_DEFAULT:
      UseBest(image, settings, {FILTER_BRUTE_FORCE, FILTER_BRUTE_FORCE_ROWS, FILTER_ENTROPY}, {false, 0, 258, 258, 32}, out);
      break;
    case FILTER_GENETIC:
      ApplyFilters(image, GeneticSearch(image, settings).Run().data(), out);
      break;
  }
}

void RandomFilters(unsigned char* types, size_t n) {
  Random random;
  for (size_t i = 0; i < n; i++) types[i] = random.Next() % 5;
}

}  // namespace png
