//
//  hidden.h
//  Efficient Compression Tool
//
//  The color of fully transparent pixels is never visible, so it can be changed to one
//  that compresses better.
//

#ifndef ECT_PNG_HIDDEN_H_
#define ECT_PNG_HIDDEN_H_

#include "color.h"

namespace png {

/* Whether RGBA pixels with this depth contain fully transparent ones. */
bool HasHiddenPixels(const Bytes& pixels, unsigned depth);

/* Changes the color of the fully transparent pixels. If neither a color key nor a palette
   can be used, they get colors for which the filter type (0 to 4) leaves small values. */
void CleanHiddenPixels(Bytes* pixels, unsigned depth, size_t w, size_t h, unsigned type);

}  // namespace png

#endif /* ECT_PNG_HIDDEN_H_ */
