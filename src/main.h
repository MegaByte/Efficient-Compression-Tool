//
//  main.h
//  Efficient Compression Tool
//
//  Created by Felix Hanau on 02.01.15.
//

#include <cstdio>
#include <cstdlib>
#include <string>
#include <cstring>
#include <cstdint>
#include <vector>
#include <climits>

/* Folder input uses std::filesystem and requires C++17. */
#define FS_SUPPORTED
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
#ifdef FS_SUPPORTED
  bool Recurse = false;
#endif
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
int mozjpegtran (bool arithmetic, bool progressive, bool strip, unsigned autorotate, const char * Infile, const char * Outfile, size_t* stripped_outsize);
int ZopfliGzip(const char* filename, const char* outname, unsigned mode, unsigned multithreading, unsigned ZIP, unsigned char isGZ, const char* gzip_name, unsigned iterations, unsigned stagnations, unsigned ultra);
void ZopfliBuffer(unsigned mode, unsigned multithreading, const unsigned char* in, size_t insize, unsigned char** out, size_t* outsize, unsigned iterations, unsigned stagnations, unsigned ultra);
// Maximum nesting depth for recursive optimization of zips inside zips; the
// zipHandler -> ReZipFile -> Zip::Leanify -> Zip::RecompressFile -> zipHandler
// cycle is otherwise unbounded (zip bombs). Entries nested deeper are copied
// verbatim. The depth is passed by value through the call chain, so it is
// safe under --mt-file threading.
#define ECT_MAX_ZIP_DEPTH 4
unsigned fileHandler(const char * Infile, const ECTOptions& Options, int internal);
unsigned zipHandler(std::vector<int> args, const char * argv[], int files, const ECTOptions& Options, unsigned depth = 0);
// Returns 0 on success, nonzero if the zip container could not be processed at all.
int ReZipFile(const char* file_path, const ECTOptions& Options, size_t* files, unsigned depth = 0);
