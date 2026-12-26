//
//  encode.cpp
//  Efficient Compression Tool
//

#include "encode.h"

#include <algorithm>
#include <climits>

#include "../fastdeflate.h"
#include "../parallel.h"
#include "../zopfli/deflate.h"
#include "deflatesize.h"

namespace png {

namespace {

/* The parser is a randomized search, so runs with other seeds or settings give slightly
   different sizes, and which is smallest depends on the data. This tries several and returns
   the smallest. The seeds are fixed, so the result is reproducible. */
Bytes DeflateSeveral(const unsigned char* in, size_t size, const ZopfliOptions& options, unsigned count, unsigned threads) {
  /* Zero means the value of the mode, and the first variant changes nothing. They are sorted
     by how much they help. skipdynamic affects more than small blocks: all blocks share the
     state of the match finder. num must not be above MAX_POINTS in blocksplitter.cpp. */
  static const struct {unsigned seed, skipdynamic, num, greed, ranmod; float statweight;} kVariants[16] = {
    {0,   0, 0,   0, 0, 0.0f},
    {0, 400, 0,   0, 0, 0.0f},
    {1,   0, 0,   0, 0, 0.0f},
    {0, 800, 0,   0, 0, 0.0f},
    {2,   0, 0,   0, 0, 0.0f},
    {1, 400, 0,   0, 0, 0.0f},
    {0, 200, 0,   0, 0, 0.0f},
    {3,   0, 0,   0, 0, 0.0f},
    {0,   0, 0,   0, 0, 0.25f},
    {2, 800, 0,   0, 0, 0.0f},
    {0,   0, 0,   0, 2, 0.0f},
    {4,   0, 0,   0, 0, 0.0f},
    {0,   0, 3,   0, 0, 0.0f},
    {1, 400, 0,   0, 0, 0.75f},
    {0,   0, 0, 100, 0, 0.0f},
    {5,   0, 5,   0, 4, 0.0f},
  };
  std::vector<Bytes> results(count);
  RunJobs(count, threads, [&](size_t k) {
    const auto& variant = kVariants[k % 16];
    ZopfliOptions o(options);
    o.multithreading = 0;
    o.seed = variant.seed + k / 16 * 977;
    if (variant.skipdynamic) o.skipdynamic = variant.skipdynamic;
    if (variant.num) o.num = variant.num;
    if (variant.greed) o.greed = variant.greed;
    if (variant.ranmod) o.ranmod = variant.ranmod;
    if (variant.statweight > 0) o.statweight = variant.statweight;
    results[k] = ZopfliDeflate(o, in, size);
  });
  return *std::min_element(results.begin(), results.end(), [](const Bytes& a, const Bytes& b) {return a.size() < b.size();});
}

/* For level 1. Finds matches like zlib, and encodes them better. */
Bytes DeflateFast(Bytes* data, bool short_matches) {
  const size_t size = data->size();
  if (size > DeflateSize::kMaxSize) return FastDeflate(data->data(), size, 9);
  data->resize(size + DeflateSize::kPadding);
  const unsigned char* const in = data->data();
  LZ77Store tokens;
  /* Filtered data has fewer long matches, so the search for them takes less time. */
  DeflateSize zlib({true, 8, 258, 258, short_matches ? 128u : 256u, true, 15, 8, short_matches}, 0);
  zlib.Record(&tokens);
  zlib.Start(in);
  const size_t goal = zlib.Finish(size) / 2048;
  ZopfliOptions options;
  ZopfliInitOptions(&options, 2, 0, 1, UINT_MAX, 0, UINT_MAX);
  options.fast = 3;
  options.advanced = 0;
  /* A real search does not take long for short data, or if most of it is in long matches. For the rest, it is
     almost never necessary. */
  const bool search = size < 8192 || (size < 32768 && tokens.size() * 8 < size);
  Bytes result = ZopfliDeflate(options, in, size, std::move(tokens));
  for (unsigned level = 2; level < 10 && (result.size() > goal || (level == 2 && search)); level++) {
    ZopfliInitOptions(&options, level, 0, 1, UINT_MAX, 0, UINT_MAX);
    if (level == 2) options.fast = 3;
    const Bytes other = ZopfliDeflate(options, in, size);
    if (other.size() < result.size()) result = other;
  }
  data->resize(size);
  return result;
}

}  // namespace

bool IsExhaustive(const ECTOptions& options) {
  return options.Mode % 10000 >= 9 || options.Allfilters || options.Allfiltersbrute || options.Genetic || options.Extreme > 1 || options.palette_sort;
}

std::vector<FilterStrategy> GetAllStrategies(const ECTOptions& options, FilterStrategy exact) {
  std::vector<FilterStrategy> all = {
    FILTER_NONE, exact, FILTER_BRUTE_FORCE, FILTER_BRUTE_FORCE_ROWS, FILTER_SUB, FILTER_UP, FILTER_AVERAGE, FILTER_PAETH,
    FILTER_ENTROPY, FILTER_BIGRAMS, FILTER_INCREMENTAL, FILTER_INCREMENTAL2, FILTER_INCREMENTAL3
  };
  if (options.Allfiltersbrute) all.insert(all.end(), {FILTER_BYTES, FILTER_SUM});
  return all;
}

EncoderSettings GetEncoderSettings(const ECTOptions& options, FilterStrategy strategy, unsigned threads) {
  EncoderSettings settings;
  settings.filter.strategy = strategy;
  settings.filter.threads = threads;
  settings.filter.quiet = !options.SavingsCounter;
  if (options.Stagnations) settings.filter.genetic.stagnations = options.Stagnations;

  if (options.Mode % 10000 < 2) {
    settings.deflate = [strategy](Bytes* data) {return DeflateFast(data, strategy == FILTER_NONE);};
    return settings;
  }
  ZopfliOptions zopfli;
  ZopfliInitOptions(&zopfli, options.Mode, options.DeflateMultithreading, 1, options.Iterations, options.Stagnations, options.Ultra);
  if (IsExhaustive(options)) zopfli.fast = 0;
  const unsigned count = options.Extreme;
  settings.deflate = [=](Bytes* data) {
    return count > 1 ? DeflateSeveral(data->data(), data->size(), zopfli, count, threads) : ZopfliDeflate(zopfli, data->data(), data->size());
  };
  return settings;
}

}  // namespace png
