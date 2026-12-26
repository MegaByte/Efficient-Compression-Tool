//
//  filter.h
//  Efficient Compression Tool
//
//  Chooses and applies the filter types for the rows of PNG images.
//

#ifndef ECT_PNG_FILTER_H_
#define ECT_PNG_FILTER_H_

#include <climits>
#include <cstddef>

namespace png {

enum FilterStrategy {
  /* The same type for all rows. */
  FILTER_NONE, FILTER_SUB, FILTER_UP, FILTER_AVERAGE, FILTER_PAETH,
  /* The type with the smallest sum of absolute differences for each row. */
  FILTER_SUM,
  /* The same, but without a disadvantage for type 0, and it does not change hidden pixels. */
  FILTER_SUM_SIGNED,
  /* The lowest entropy. */
  FILTER_ENTROPY,
  /* The fewest different bytes. */
  FILTER_BYTES,
  /* The fewest different pairs of bytes. */
  FILTER_BIGRAMS,
  /* The smallest size after deflate, estimated by the entropy. */
  FILTER_BRUTE_FORCE,
  /* The same, together with the two rows above. */
  FILTER_BRUTE_FORCE_ROWS,
  /* Like these two, but with the exact size after deflate. On average this is a little worse, but
     for many images it is better. */
  FILTER_EXACT, FILTER_EXACT_ROWS,
  /* The smallest size after deflate as a continuation of all rows above, with three levels
     of effort. */
  FILTER_INCREMENTAL, FILTER_INCREMENTAL2, FILTER_INCREMENTAL3,
  /* The best one of these three. */
  FILTER_ALL_INCREMENTAL,
  /* Almost the better one of FILTER_ENTROPY and FILTER_BRUTE_FORCE_ROWS, but faster. */
  FILTER_FAST,
  /* The best one of these two and FILTER_BRUTE_FORCE. */
  FILTER_DEFAULT,
  /* A genetic search for the best combination of types. */
  FILTER_GENETIC,
  /* Uses the given types. */
  FILTER_GIVEN
};

struct GeneticSettings {
  unsigned population = 19;
  unsigned offspring = 5;  // in each generation
  unsigned tournament = 2;
  double crossover = 0.9;
  double mutation = 0.01;
  unsigned generations = UINT_MAX;
  unsigned stagnations = 500;  // the number of generations without progress before it ends
  /* Which of three ways to estimate the size, from 0 to 2. The best one depends on the
     image. */
  unsigned scorer = 0;
};

struct FilterSettings {
  FilterStrategy strategy = FILTER_SUM;
  /* For FILTER_GIVEN, the type of each row. For FILTER_GENETIC, the population to start
     with, one after the other. */
  const unsigned char* types = 0;
  /* For strategies that try several ones, and the genetic search. The caller has to allow for
     other threads that it runs. */
  unsigned threads = 1;
  bool quiet = true;
  GeneticSettings genetic;
};

/* The rows of an image without filters. */
struct ImageRows {
  const unsigned char* in;  // h rows of linebytes bytes
  size_t h;
  size_t linebytes;
  size_t bytewidth;  // the number of bytes per pixel, at least 1
  /* The image is 8-bit RGBA, and the color of fully transparent pixels does not matter.
     They get the color that the filter of their row predicts. */
  bool clean;
};

/* Filters the rows. out has room for h * (linebytes + 1) bytes. */
void FilterImage(const ImageRows& image, const FilterSettings& settings, unsigned char* out);

/* Random filter types to start the genetic search with. They are always the same. */
void RandomFilters(unsigned char* types, size_t n);

}  // namespace png

#endif /* ECT_PNG_FILTER_H_ */
