//
//  optimize.h
//  Efficient Compression Tool
//

#ifndef ECT_PNG_OPTIMIZE_H_
#define ECT_PNG_OPTIMIZE_H_

struct ECTOptions;

/* Makes a PNG or APNG file smaller. Prints a message and returns nonzero if there is an
   error. It is none if the file can not get smaller. */
unsigned OptimizePNG(const char* path, const ECTOptions& options);

#endif /* ECT_PNG_OPTIMIZE_H_ */
