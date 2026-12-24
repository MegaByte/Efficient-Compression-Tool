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
  //Number of palette orders to try (0 for the default)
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

/* Turns the pixels to match the eXIf orientation and resets the tag. Returns 0 if
   it did, 1 if there was nothing to do, -1 on error. */
int PNGAutorotate(const char* Infile);
/* An image to try different orientations of. */
struct PNGOrientCtx;
/* Reads Infile, and stores its orientation in tag and the eight orientations in
   order, the most promising first. Returns NULL if the file has to be left alone
   (animated or unreadable). */
PNGOrientCtx* PNGOrientOpen(const char* Infile, unsigned* order, unsigned* tag, unsigned threads);
/* Writes the image turned by orientation t to a temporary file, with the eXIf
   orientation final_tag that makes it display as before. Returns 0 on success. */
int PNGWriteOriented(PNGOrientCtx* ctx, unsigned t, unsigned* final_tag, std::string* tempfile);
void PNGOrientClose(PNGOrientCtx* ctx);
/* Adds an eXIf orientation to a file without eXIf. Returns 0 if it did, 1 if there
   was nothing to do, -1 on error. */
int PNGSetOrientation(const char* Infile, unsigned tag);
int Optipng(unsigned level, const char * Infile, bool force_no_palette, unsigned clean_alpha);
/* Replaces Infile with resultpng if that has the same pixels as origpng.
   ignore_hidden allows different colors where both are fully transparent.
   Returns 0 if the file was replaced, -1 if it was left as it was. */
int VerifyAndReplace(const char* Infile, const std::vector<unsigned char>& origpng, const std::vector<unsigned char>& resultpng, bool ignore_hidden);
/* Encodes Infile with each of the filter strategies (see LodePNGFilterStrategy)
   and replaces it with the smallest result. preselect drops those that lose a
   quick comparison. The genetic search (14) has to be on its own. It starts from
   the contents of filter_bank, to which the other strategies add their filters.
   Returns 0 if the file was replaced, 1 if nothing was smaller, -1 on error. */
int Zopflipng(const char* Infile, const ECTOptions& Options, const std::vector<int>& strategies, bool preselect, unsigned threads, std::vector<unsigned char>& filter_bank);
/* Removes the metadata and keeps the image data as it is. Returns like Zopflipng. */
int StripPNG(const char* Infile, const ECTOptions& Options);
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
