//
//  animation.h
//  Efficient Compression Tool
//

#ifndef ECT_PNG_ANIMATION_H_
#define ECT_PNG_ANIMATION_H_

#include "../main.h"
#include "color.h"

namespace png {

enum AnimationResult { ANIMATION_OPTIMIZED, ANIMATION_ERROR, NOT_ANIMATED };

/* Makes an APNG file smaller, see animation.cpp. *result is the file itself if that is not
   possible. If this returns NOT_ANIMATED, the file is a still image or not a valid animation,
   and has to be handled as a still image. threads is how many this file may use. */
AnimationResult OptimizeAnimation(const char* name, const Bytes& png, const ECTOptions& options, unsigned threads, Bytes* result);

}  // namespace png

#endif /* ECT_PNG_ANIMATION_H_ */
