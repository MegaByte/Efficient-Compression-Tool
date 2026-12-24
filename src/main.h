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

/* Turns the pixels to match the file's eXIf orientation and resets the tag.
   Returns 0 if it rotated, 1 if there was nothing to do, -1 on error. */
int PNGAutorotate(const char* Infile);
/* Writes Infile turned by transform t, tagged so it still displays the same
   way, and orders the eight transforms cheapest-looking first. */
struct PNGOrientCtx;
/* Loads, decodes and ranks once; NULL for files the feature must leave alone
   (animated, undecodable, unreadable). */
PNGOrientCtx* PNGOrientOpen(const char* Infile, unsigned* order);
int PNGWriteOriented(PNGOrientCtx* ctx, const char* Outfile, unsigned t, unsigned* final_tag);
void PNGOrientClose(PNGOrientCtx* ctx);
/* Puts the orientation back on a file -strip has just cleaned. */
int PNGSetOrientation(const char* Infile, unsigned tag);
int Optipng(unsigned level, const char * Infile, bool force_no_palette, unsigned clean_alpha);
/* threads is the budget for the genetic filter search (filter 14); every other
   strategy is single threaded here and ignores it. */
int Zopflipng(bool strip, const char * Infile, bool strict, unsigned Mode, int filter, unsigned multithreading, unsigned quiet, unsigned iterations, unsigned stagnations, unsigned ultra, std::vector<unsigned char>& filter_bank, int filter_index, unsigned threads = 1, unsigned extreme = 0, bool srgb_compat = false);
#ifndef NOMULTI
int ZopflipngBatch(bool strip, const char * Infile, bool strict, unsigned Mode, const int* trial_filters, unsigned n_trials, unsigned threads, unsigned multithreading, unsigned quiet, unsigned iterations, unsigned stagnations, unsigned ultra, std::vector<unsigned char>& filter_bank, int first_filter_index, unsigned extreme = 0, bool srgb_compat = false);
#endif
/* Returns 0 on success, including when the file could not be made smaller. */
int OptimizeJPEG(const char* Infile, const ECTOptions& Options);
/* Appends the raw DEFLATE stream of in to *out, which is reallocated. Needs a
   few readable bytes after the end of in. */
void ZopfliBuffer(unsigned mode, unsigned multithreading, const unsigned char* in, size_t insize, unsigned char** out, size_t* outsize, unsigned iterations, unsigned stagnations, unsigned ultra);
/* Archives nested deeper than this inside each other are kept as they are,
   because there is no limit to how deep they can be nested. */
#define ECT_MAX_ZIP_DEPTH 4
/* Optimizes one file. internal is set for temporary files that hold an entry of
   an archive, which do not count for the statistics. */
unsigned fileHandler(const char * Infile, const ECTOptions& Options, int internal);

#endif /* ECT_MAIN_H_ */
