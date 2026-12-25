//
//  main.h
//  Efficient Compression Tool
//
//  Created by Felix Hanau on 02.01.15.
//

#ifndef ECT_MAIN_H_
#define ECT_MAIN_H_

#include <cstdio>
#include <cstdlib>
#include <string>
#include <cstring>
#include <cstdint>
#include <vector>
#include <climits>

#include <filesystem>

struct ECTOptions{
  unsigned Mode = 3;
  /* With how many color types and palette orders to encode a PNG (0 for the default). */
  unsigned palette_sort = 0;
  bool strip = false;
  bool Progressive = false;
  unsigned Autorotate = 0;
  bool JPEG_ACTIVE = true;
  bool PNG_ACTIVE = true;
  bool SavingsCounter = true;
  bool Strict = false;
  /* Keep the gAMA and cHRM an sRGB chunk makes redundant, for decoders that
     do not understand sRGB. */
  bool SRGBCompat = false;
  /* Only write gzip and ZIP data that the decoder of macOS and iOS can read. */
  bool AppleCompat = false;
  /* How many orientations to encode for real when looking for the one that
     compresses smallest. 0 disables. */
  unsigned TryOrientations = 0;
  bool Arithmetic = false;
  bool Gzip = false;
  bool Zip = false;
  bool Reuse = false;
  bool Allfilters = false;
  bool Allfiltersbrute = false;
  bool Allfilterscheap = false;
  bool Genetic = false;
  //Number of differently-seeded parses raced per deflate (0/1 = one attempt).
  unsigned Extreme = 0;
  bool Recurse = false;
  unsigned DeflateMultithreading = 0;
  unsigned FileMultithreading = 0;
  bool keep = false;
  unsigned Iterations = UINT_MAX;
  unsigned Stagnations = 0;
  unsigned Ultra = UINT_MAX;
};

/* How many threads a file may use. Those that are processed at the same time share the
   machine. */
unsigned GetThreadsPerFile(const ECTOptions& Options);
/* Returns 0 on success, including when the file could not be made smaller. */
int OptimizeJPEG(const char* Infile, const ECTOptions& Options);
/* Compresses to a raw deflate stream. */
std::vector<unsigned char> CompressData(const unsigned char* in, size_t size, const ECTOptions& Options);
/* Archives nested deeper than this inside each other are kept as they are,
   because there is no limit to how deep they can be nested. */
#define ECT_MAX_ZIP_DEPTH 4
/* Optimizes one file. internal is set for temporary files that hold an entry of
   an archive, which do not count for the statistics. */
unsigned fileHandler(const char * Infile, const ECTOptions& Options, int internal);

#endif /* ECT_MAIN_H_ */
