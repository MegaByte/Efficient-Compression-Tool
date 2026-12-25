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

/* The filter strategies for --allfilters. */
std::vector<FilterStrategy> GetAllStrategies(const ECTOptions& options);

/* threads is for the genetic filter search and for trying several parses. */
EncoderSettings GetEncoderSettings(const ECTOptions& options, FilterStrategy strategy, unsigned threads);

}  // namespace png

#endif /* ECT_PNG_ENCODE_H_ */
