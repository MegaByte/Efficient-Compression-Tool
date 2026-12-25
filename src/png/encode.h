//
//  encode.h
//  Efficient Compression Tool
//
//  How the options of ECT affect the encoding of images.
//

#ifndef ECT_PNG_ENCODE_H_
#define ECT_PNG_ENCODE_H_

#include <vector>

#include "../main.h"
#include "png.h"

namespace png {

/* Whether the options ask for the smallest files, no matter how long it takes. Then no file may become
   larger than with earlier versions of ECT, so everything that they tried is tried as well. */
bool IsExhaustive(const ECTOptions& options);

/* The filter strategies for --allfilters. exact is FILTER_EXACT or FILTER_EXACT_ROWS. */
std::vector<FilterStrategy> GetAllStrategies(const ECTOptions& options, FilterStrategy exact);

/* threads is for the genetic filter search and for trying several parses. */
EncoderSettings GetEncoderSettings(const ECTOptions& options, FilterStrategy strategy, unsigned threads);

}  // namespace png

#endif /* ECT_PNG_ENCODE_H_ */
