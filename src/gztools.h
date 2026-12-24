//
//  gztools.h
//  Efficient Compression Tool
//
//  Created by Felix Hanau on 08.05.15.
//  Copyright (c) 2015 Felix Hanau. All rights reserved.
//

#ifndef __Efficient_Compression_Tool__gztools__
#define __Efficient_Compression_Tool__gztools__

#include "main.h"

enum GzipResult {
  GZIP_OPTIMIZED,  // the file was a gzip file, and is now as small as ECT can make it
  GZIP_CREATED,    // the file was compressed to a new file with ".gz" appended
  GZIP_FAILED
};

GzipResult OptimizeGzip(const char* Infile, const ECTOptions& Options);

#endif /* defined(__Efficient_Compression_Tool__gztools__) */
