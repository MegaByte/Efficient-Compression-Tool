//
//  encode.cpp
//  Efficient Compression Tool
//

#include "encode.h"

#include <algorithm>

#include "../fastdeflate.h"
#include "../parallel.h"
#include "../zopfli/deflate.h"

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

}  // namespace

std::vector<FilterStrategy> GetAllStrategies(const ECTOptions& options) {
  std::vector<FilterStrategy> all = {
    FILTER_NONE, FILTER_BRUTE_FORCE, FILTER_BRUTE_FORCE_ROWS, FILTER_SUB, FILTER_UP, FILTER_AVERAGE, FILTER_PAETH,
    FILTER_ENTROPY, FILTER_BIGRAMS, FILTER_INCREMENTAL, FILTER_INCREMENTAL2, FILTER_INCREMENTAL3
  };
  if (options.Allfiltersbrute) all.insert(all.end(), {FILTER_BYTES, FILTER_SUM});
  return all;
}

EncoderSettings GetEncoderSettings(const ECTOptions& options, FilterStrategy strategy, unsigned threads) {
  const unsigned level = options.Mode % 10000;
  EncoderSettings settings;
  settings.filter.strategy = strategy;
  settings.filter.threads = threads;
  settings.filter.quiet = !options.SavingsCounter;
  if (options.Stagnations) settings.filter.genetic.stagnations = options.Stagnations;

  if (level < 2) {
    /* The highest level takes too long for large images. */
    settings.deflate = [](const unsigned char* in, size_t size) {return FastDeflate(in, size, size < 65536 ? 12 : 9);};
    return settings;
  }
  ZopfliOptions zopfli;
  ZopfliInitOptions(&zopfli, options.Mode, options.DeflateMultithreading, 1, options.Iterations, options.Stagnations, options.Ultra);
  const unsigned count = options.Extreme;
  settings.deflate = [=](const unsigned char* in, size_t size) {
    return count > 1 ? DeflateSeveral(in, size, zopfli, count, threads) : ZopfliDeflate(zopfli, in, size);
  };
  return settings;
}

}  // namespace png
