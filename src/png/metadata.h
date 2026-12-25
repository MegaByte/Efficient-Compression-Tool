//
//  metadata.h
//  Efficient Compression Tool
//

#ifndef ECT_PNG_METADATA_H_
#define ECT_PNG_METADATA_H_

#include "modesearch.h"
#include "png.h"

struct ECTOptions;

namespace png {

/* Makes text and ICC profiles smaller. A profile for sRGB is replaced by an sRGB chunk. */
void OptimizeMetadata(Metadata* metadata, const ECTOptions& options);

/* The colors that an image of this type can be converted to without losing the effect of an
   ICC profile. */
ColorFamily GetColorFamily(const Metadata& metadata, ColorType type);

}  // namespace png

#endif /* ECT_PNG_METADATA_H_ */
