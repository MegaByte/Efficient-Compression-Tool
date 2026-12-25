//
//  orientation.h
//  Efficient Compression Tool
//
//  Support for the eXIf orientation in PNG files is inconsistent: a file can be
//  upright in one viewer and sideways in another. --autorotate turns the pixels
//  and resets the tag, so that all viewers agree. --try-orientations does the
//  opposite. PNG filters predict from the left and from above, so an image can
//  be smaller if it is stored turned.
//

#ifndef ECT_PNG_ORIENTATION_H_
#define ECT_PNG_ORIENTATION_H_

#include <vector>

#include "png.h"

namespace png {

/* An image that can be stored in all eight orientations. These have the numbers of the
   Exif standard: 1 is upright, and the others are how a viewer has to turn the image. */
class OrientedImage {
 public:
  /* Returns false if the file can not be turned, because it is animated or damaged. */
  bool Read(const Bytes& png);

  /* What the file says. */
  unsigned orientation() const { return orientation_; }

  /* The ways to turn the pixels, with the most promising ones first. The number is what a
     viewer would do for this orientation. */
  std::vector<unsigned> Rank(unsigned threads) const;

  /* Makes a file with turned pixels, and an orientation that makes it look as before. It is
     not optimized. Returns nothing if this is not possible. */
  Bytes Turn(unsigned turn) const;

 private:
  Bytes GetPixels(unsigned turn, Header* header) const;

  Metadata metadata_;
  unsigned orientation_;
  Header header_;
  unsigned depth_;
  Bytes pixels_;  // RGBA
};

/* Adds the orientation to a file without Exif data. Returns nothing if it has some. */
Bytes AddOrientation(const Bytes& png, unsigned orientation);

unsigned GetOrientation(const Bytes& png);

}  // namespace png

#endif /* ECT_PNG_ORIENTATION_H_ */
