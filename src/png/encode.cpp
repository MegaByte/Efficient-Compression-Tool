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

/* For level 1. Finds matches like zlib, and encodes them better. The result is never larger than that
   of zlib. */
Bytes DeflateFast(const unsigned char* in, size_t size, bool short_matches) {
  if (size > DeflateSize::kMaxSize) return FastDeflate(in, size, 9);
  Bytes padded(size + DeflateSize::kPadding);
  std::copy(in, in + size, padded.begin());
  LZ77Store tokens;
  DeflateSize zlib({true, 16, 258, 258, 1024, true, 15, 8, short_matches}, 0);
  zlib.Record(&tokens);
  zlib.Start(padded.data());
  const size_t goal = zlib.Finish(size) / 2048;
  ZopfliOptions options;
  ZopfliInitOptions(&options, 2, 0, 1, UINT_MAX, 0, UINT_MAX);
  Bytes result = ZopfliDeflate(options, in, size, tokens);
  /* A real search does not take long for short data. For more data, it is almost never necessary. */
  for (unsigned level = 2; level < 10 && (result.size() > goal || (level == 2 && size < 32768)); level++) {
    ZopfliInitOptions(&options, level, 0, 1, UINT_MAX, 0, UINT_MAX);
    const Bytes other = ZopfliDeflate(options, in, size);
    if (other.size() < result.size()) result = other;
  }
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
    settings.deflate = [strategy](const unsigned char* in, size_t size) {return DeflateFast(in, size, strategy == FILTER_NONE);};
    return settings;
  }
  ZopfliOptions zopfli;
  ZopfliInitOptions(&zopfli, options.Mode, options.DeflateMultithreading, 1, options.Iterations, options.Stagnations, options.Ultra);
  if (IsExhaustive(options)) zopfli.fast = 0;
  const unsigned count = options.Extreme;
  settings.deflate = [=](const unsigned char* in, size_t size) {
    return count > 1 ? DeflateSeveral(in, size, zopfli, count, threads) : ZopfliDeflate(zopfli, in, size);
  };
  return settings;
}

}  // namespace png
