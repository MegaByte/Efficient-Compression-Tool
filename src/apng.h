//
//  apng.h
//  Efficient Compression Tool
//
//  Full APNG optimization, see apng.cpp.
//

#ifndef ECT_APNG_H
#define ECT_APNG_H

#include <vector>
#include "lodepng/lodepng.h"
#include "main.h"

/* Encodes the pixels of one frame as a standalone PNG. The color mode is given, because
   all frames share one, so there is no auto_convert and no palette search. The rest works
   as for a still PNG.
   threads is for the genetic filter search. clean_alpha lets the filter search pick the
   hidden RGB of fully transparent pixels, if png_mode is 8-bit RGBA. predefined_filters
   is only read for LFS_PREDEFINED, LFS_GENETIC and LFS_ALL_CHEAP.
   Returns a lodepng error code. */
unsigned ECTEncodeAPNGFrame(const unsigned char* raw, size_t rawsize, unsigned w, unsigned h,
                            const LodePNGColorMode* raw_mode, const LodePNGColorMode* png_mode,
                            const ECTOptions& Options, unsigned threads, bool clean_alpha, int filter,
                            const unsigned char* predefined_filters,
                            std::vector<unsigned char>* out);

/* Compresses iCCP, zTXt and iTXt chunks again with zopfli and converts large tEXt chunks
   to zTXt, if that makes them smaller. An sRGB profile is replaced by an sRGB chunk. */
void ECTRecompressChunks(std::vector<std::vector<unsigned char> > chunks[3], const ECTOptions& Options);

/* The color types an image with this one may be converted to without losing the
   effect of an ICC profile in chunks. */
LodePNGColorFamily ECTColorFamily(const std::vector<std::vector<unsigned char> > chunks[3], unsigned colortype);

/* The palette orders to try, the most useful ones first (see kPaletteTrialOrder in
   zopflipng.cpp). k receives {order, priority, transparency, direction}. */
unsigned ECTPaletteTrialCount(void);
void ECTPaletteTrial(unsigned i, int k[4]);

enum {
  ECT_APNG_REPLACED = 0,  /* the file was rewritten, smaller */
  ECT_APNG_NOGAIN = 1,    /* nothing beat the input; the file is untouched */
  ECT_APNG_ERROR = -1,    /* the file could not be processed */
  ECT_APNG_NOT_APNG = 2   /* not an animation; the caller should fall back */
};

/* True if an acTL chunk precedes IDAT, which makes a PNG an animation. Only reads the
   headers of the chunks. */
bool ECTIsAnimatedPNG(const char* Infile);

/* threads is what this file may use, already divided by any --mt-file pool. */
int OptimizeAPNG(const char* Infile, const ECTOptions& opt, unsigned threads);

#endif /*ECT_APNG_H*/
