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

/* Changes the color of the fully transparent pixels. All get the same one if that allows to use a
   color key, or if there are up to maxcolors <= 256 colors then, as a palette is possible. If not,
   they get colors for which the filter type (0 to 4) leaves small values. keep_gray prevents that the
   color for the key is the only one that is not a shade of gray. */
void CleanHiddenPixels(Bytes* pixels, unsigned depth, size_t w, size_t h, unsigned type, size_t maxcolors, bool keep_gray);

/* Makes all fully transparent pixels black. */
void ClearHiddenPixels(Bytes* pixels, unsigned depth);

}  // namespace png

#endif /* ECT_PNG_HIDDEN_H_ */
