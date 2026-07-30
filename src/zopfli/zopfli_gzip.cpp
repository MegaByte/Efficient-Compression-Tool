/*
Copyright 2013 Google Inc. All Rights Reserved.
Copyright 2015 Mr_KrzYch00. All Rights Reserved.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.

Author: lode.vandevenne@gmail.com (Lode Vandevenne)
Author: jyrki.alakuijala@gmail.com (Jyrki Alakuijala)
*/

#include <cstdio>
#include <sys/stat.h>

#include "zopfli.h"
#include "../zlib/zlib.h"
#include "deflate.h"
#include "zopfli.h"
#include "zlib_container.h"
#include "../main.h"
#include <time.h>

#define ZOPFLI_APPEND_DATA(/* T */ value, /* T** */ data, /* size_t* */ size) {\
(*data)[(*size)] = (value);\
(*size)++;\
}

/* zlib's crc32 takes an unsigned length; feed it in 1GB chunks so inputs
   larger than UINT_MAX are checksummed correctly. */
static unsigned long CRC32Chunked(const unsigned char* in, size_t insize) {
  unsigned long crc = crc32(0L, 0, 0);
  while (insize) {
    unsigned chunk = insize > (1u << 30) ? (1u << 30) : (unsigned)insize;
    crc = crc32(crc, in, chunk);
    in += chunk;
    insize -= chunk;
  }
  return crc;
}

static void ZopfliZipCompress(unsigned mode, unsigned multithreading,
                              const unsigned char* in, size_t insize, time_t time, std::string name,
                              unsigned char** out, size_t* outsize,
                              unsigned iterations, unsigned stagnations, unsigned ultra) {
  static const unsigned char filePKh[10]     = { 80, 75,  3,  4, 20,  0,  2,  0,  8,  0};
  static const unsigned char CDIRPKh[12]     = { 80, 75,  1,  2, 20,  0, 20,  0,  2,  0,  8,  0};
  static const unsigned char CDIRPKs[12]     = {  0,  0,  0,  0,  0,  0,  0,  0, 32,  0,  0,  0};
  static const unsigned char EndCDIRPKh[12]  = { 80, 75,  5,  6,  0,  0,  0,  0,  1,  0,  1,  0};

  unsigned long crcvalue = CRC32Chunked(in, insize);
  unsigned long i;
  std::string infilename = name.substr(name.find_last_of('/') + 1);
  size_t max = infilename.size();
  *out = (unsigned char*)realloc(*out, 200);

  struct tm* times = localtime(&time);
  unsigned long dostime = times->tm_year < 80 ? 0x00210000 : times->tm_year > 207 ? 0xFF9FBF7D : (
                            (times->tm_year - 80) << 25 | (times->tm_mon + 1) << 21 | times->tm_mday << 16
                            | times->tm_hour << 11 | times->tm_min << 5 | times->tm_sec >> 1
                          );

  /* File PK STATIC DATA + CM */

  for(i=0;i<sizeof(filePKh);++i) ZOPFLI_APPEND_DATA(filePKh[i],out,outsize);

  /* MS-DOS TIME */
  for(i=0;i<4;++i) ZOPFLI_APPEND_DATA((dostime >> (i*8)) % 256, out, outsize);

  /* CRC */
  for(i=0;i<4;++i) ZOPFLI_APPEND_DATA((crcvalue >> (i*8)) % 256, out, outsize);

  /* OSIZE NOT KNOWN YET - WILL UPDATE AFTER COMPRESSION */
  for(i=0;i<4;++i) ZOPFLI_APPEND_DATA(0, out, outsize);

  /* ISIZE */
  for(i=0;i<4;++i) ZOPFLI_APPEND_DATA((insize >> (i*8)) % 256, out, outsize);

  /* FNLENGTH */
  for(i=0;i<2;++i) ZOPFLI_APPEND_DATA((max >> (i*8)) % 256, out, outsize);

  /* NO EXTRA FLAGS */
  for(i=0;i<2;++i) ZOPFLI_APPEND_DATA(0, out, outsize);

  /* FILENAME */
  for(i=0;i<max;++i) ZOPFLI_APPEND_DATA(infilename[i], out, outsize);
  unsigned long rawdeflsize = *outsize;

  ZopfliBuffer(mode, multithreading, in, insize, out, outsize, iterations, stagnations, ultra);
  *out = (unsigned char*)realloc(*out, 200 + *outsize);

  rawdeflsize = *outsize - rawdeflsize;

  /* C-DIR PK HEADER STATIC DATA */
  unsigned long cdirsize = *outsize;
  for(i=0;i<sizeof(CDIRPKh);++i) ZOPFLI_APPEND_DATA(CDIRPKh[i],out,outsize);

  /* MS-DOS TIME, CRC, OSIZE, ISIZE FROM */

  for(i=0;i<4;++i) ZOPFLI_APPEND_DATA((dostime >> (i*8)) % 256, out, outsize);

  /* CRC */
  for(i=0;i<4;++i) ZOPFLI_APPEND_DATA((crcvalue >> (i*8)) % 256,out,outsize);

  /* OSIZE + UPDATE IN PK HEADER */
  for(i=0;i<4;++i) ZOPFLI_APPEND_DATA((rawdeflsize >> (i*8)) % 256,out,outsize);
  for(i=0;i<4;++i) (*out)[18+i]=(rawdeflsize >> (i*8)) % 256;

  /* ISIZE */
  for(i=0;i<25;i+=8) ZOPFLI_APPEND_DATA((insize >> i) % 256,out,outsize);

  /* FILENAME LENGTH */
  for(i=0;i<2;++i) ZOPFLI_APPEND_DATA((max >> (i*8)) % 256,out,outsize);

  /* C-DIR STATIC DATA */
  for(i=0;i<sizeof(CDIRPKs);++i) ZOPFLI_APPEND_DATA(CDIRPKs[i],out,outsize);

  /* FilePK offset in ZIP file */
  for(i=0;i<4;++i) ZOPFLI_APPEND_DATA(0,out,outsize);
  unsigned long cdiroffset= rawdeflsize + 30 + max;

  /* FILENAME */
  for(i=0; i<max;++i) ZOPFLI_APPEND_DATA(infilename[i],out,outsize);
  cdirsize = *outsize - cdirsize;

  /* END C-DIR PK STATIC DATA + TOTAL FILES (ALWAYS 1) */
  for(i=0;i<sizeof(EndCDIRPKh);++i) ZOPFLI_APPEND_DATA(EndCDIRPKh[i],out,outsize);

  /* C-DIR SIZE */
  for(i=0;i<4;++i) ZOPFLI_APPEND_DATA((cdirsize >> (i*8)) % 256,out, outsize);

  /* C-DIR OFFSET */
  for(i=0;i<4;++i) ZOPFLI_APPEND_DATA((cdiroffset >> (i*8)) % 256,out, outsize);

  /* NO COMMENTS IN END C-DIR */
  for(i=0;i<2;++i) ZOPFLI_APPEND_DATA(0, out, outsize);
}

/*
Compresses the data according to the gzip specification.
*/
static void ZopfliGzipCompress(unsigned mode, unsigned multithreading,
                        const unsigned char* in, size_t insize, time_t time,
                        unsigned char** out, size_t* outsize, unsigned iterations,
                        unsigned stagnations, unsigned ultra, std::string name = "") {
  unsigned crcvalue = (unsigned)CRC32Chunked(in, insize);

  unsigned char has_name = name != "";
  std::string infile_str = name.substr(name.find_last_of('/') + 1);
  unsigned name_size = infile_str.length() + 1;
  const char* infilename = infile_str.c_str();

  (*out) = (unsigned char*)malloc(20);
  (*out)[*outsize] = 31; (*outsize)++;            /* ID1 */
  (*out)[*outsize] = 139; (*outsize)++;           /* ID2 */
  (*out)[*outsize] = 8; (*outsize)++;             /* CM  */
  (*out)[*outsize] = has_name << 3; (*outsize)++; /* FLG */

  /* MTIME */
  *(unsigned*)(&(*out)[*outsize]) = time & UINT_MAX; (*outsize) += 4;

  (*out)[*outsize] = 2; (*outsize)++;  /* XFL, 2 indicates best compression. */
  (*out)[*outsize] = 3; (*outsize)++;  /* OS follows Unix conventions. */

  if (has_name) {
    (*out) = (unsigned char*)realloc(*out, 20 + name_size);
    memcpy((&(*out)[*outsize]), infilename, name_size);
    (*outsize) += name_size;
  }

  //Use zlib-based compression
  if (mode == 1) {
    z_stream stream;
    stream.zalloc = 0;
    stream.zfree = 0;
    stream.opaque = 0;

    int err = deflateInit2(&stream, 9, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY);
    if (err != Z_OK) exit(EXIT_FAILURE);

    stream.next_in = (z_const unsigned char *)in;
    stream.avail_in = insize;
    stream.avail_out = deflateBound(&stream, insize);
    (*out) = (unsigned char*)realloc(*out, (*outsize) + deflateBound(&stream, insize) + 8);
    stream.next_out = &((*out)[*outsize]);

    deflate(&stream, Z_FINISH);
    deflateEnd(&stream);
    (*outsize) += stream.total_out;
  }
  else {
    ZopfliBuffer(mode, multithreading, in, insize, out, outsize, iterations, stagnations, ultra);
    (*out) = (unsigned char*)realloc(*out, *outsize + 8);
  }

  /* CRC */
  *(unsigned*)(&(*out)[*outsize]) = crcvalue; (*outsize) += 4;

  /* ISIZE is the input size mod 2^32; "% UINT_MAX" would be mod 2^32-1. */
  *(unsigned*)(&(*out)[*outsize]) = (unsigned)(insize & 0xFFFFFFFFu); (*outsize) += 4;
}

static void LoadFile(const char* filename, unsigned char** out, long long* outsize);

/*
 Decompresses all gzip members of a file into *out. Unlike gzread (which
 silently stops at the end of the last gzip member, so trailing non-gzip
 bytes would be lost when the file is replaced), this accounts for every
 input byte: trailing garbage is detected and reported via *outsize_p = -2
 so the caller can refuse to optimize the file.
 */
static void LoadGzip(const char* filename, unsigned char** out, long long* outsize_p) {
#define GZIP_READ_SIZE 65536
  *out = 0;
  unsigned char* comp = 0;
  long long compsize = -1;
  LoadFile(filename, &comp, &compsize);
  /* Callers gate file size at ~1.2GB, but stay safe: avail_in is 32-bit. */
  if (compsize < 0 || (unsigned long long)compsize > 0x7FFFFFFFull) {
    free(comp);
    *outsize_p = -1;
    return;
  }

  z_stream stream;
  memset(&stream, 0, sizeof(stream));
  if (inflateInit2(&stream, 15 + 16) != Z_OK) {
    free(comp);
    *outsize_p = -1;
    return;
  }
  stream.next_in = comp;
  stream.avail_in = (unsigned)compsize;

  size_t alloc_size = GZIP_READ_SIZE;
  size_t out_size = 0;
  *out = (unsigned char*)malloc(alloc_size + 16);
  long long result = -1;
  if (!*out) {
    fprintf(stderr, "%s: out of memory\n", filename);
    goto cleanup;
  }
  while (1) {
    if (alloc_size - out_size < GZIP_READ_SIZE) {
      alloc_size *= 2;
      unsigned char* grown = (unsigned char*)realloc(*out, alloc_size + 16);
      if (!grown) {
        fprintf(stderr, "%s: out of memory\n", filename);
        goto cleanup;
      }
      *out = grown;
    }
    stream.next_out = (*out) + out_size;
    stream.avail_out = GZIP_READ_SIZE;
    int err = inflate(&stream, Z_NO_FLUSH);
    out_size += GZIP_READ_SIZE - stream.avail_out;
    if (err == Z_STREAM_END) {
      if (stream.avail_in == 0) {
        result = (long long)out_size;  /* every input byte consumed */
        break;
      }
      /* Data left after a complete member: either another concatenated gzip
         member (continue) or trailing garbage (refuse to optimize). */
      if (stream.avail_in >= 2 && stream.next_in[0] == 31 && stream.next_in[1] == 139) {
        if (inflateReset(&stream) != Z_OK) {
          fprintf(stderr, "%s: gzip decompression error\n", filename);
          break;
        }
        continue;
      }
      /* gzip(1) ignores trailing NUL padding (block-aligned pipelines produce
         it routinely), so treat an all-zero tail as end of data rather than
         refusing the file. */
      {
        unsigned z = 0;
        while (z < stream.avail_in && stream.next_in[z] == 0) z++;
        if (z == stream.avail_in) {
          result = (long long)out_size;
          break;
        }
      }
      fprintf(stderr, "%s: warning: trailing data after end of gzip stream, file will not be optimized\n", filename);
      result = -2;
      break;
    }
    if (err != Z_OK) {  /* corrupt or truncated stream */
      fprintf(stderr, "%s: gzip decompression error\n", filename);
      break;
    }
  }
cleanup:
  inflateEnd(&stream);
  free(comp);
  if (result < 0) {
    free(*out);
    *out = 0;
  }
  *outsize_p = result;
}

/*
 Loads a file into a memory array.
 */
static void LoadFile(const char* filename,
                     unsigned char** out, long long* outsize) {
  FILE* file = fopen(filename, "rb");
  if (!file) {*outsize = -1; return;}

  fseek(file , 0 , SEEK_END);
  *outsize = ftell(file);
  rewind(file);

  *out = (unsigned char*)malloc(*outsize + 16);
  if (!*out && *outsize){
    exit(1);
  }
  if (*outsize) {
    size_t testsize = fread(*out, 1, *outsize, file);
    if ((long long)testsize != *outsize) {
      /* It could be a directory */
      free(*out);
      *out = 0;
      *outsize = -1;
    }
  }

  fclose(file);
}

/*
 Round-trip verification: inflate the just-produced compressed stream and
 check that it reproduces the original input bytes exactly. window_bits
 follows zlib's inflateInit2 convention (15 + 16 = gzip wrapper, which also
 makes zlib verify the stored CRC32/ISIZE trailer; -15 = raw deflate).
 Returns 1 if the stream decodes to exactly the original data, else 0.
 */
static int VerifyCompressedStream(const unsigned char* comp, size_t compsize,
                                  int window_bits,
                                  const unsigned char* orig, size_t origsize) {
  z_stream stream;
  memset(&stream, 0, sizeof(stream));
  if (inflateInit2(&stream, window_bits) != Z_OK) return 0;

  static const size_t CHUNK = 1 << 24;
  unsigned char* buf = (unsigned char*)malloc(CHUNK);
  if (!buf) {
    inflateEnd(&stream);
    return 0;
  }
  size_t in_pos = 0;
  size_t out_pos = 0;
  int ok = 0;
  while (1) {
    if (stream.avail_in == 0 && in_pos < compsize) {
      size_t take = compsize - in_pos > CHUNK ? CHUNK : compsize - in_pos;
      stream.next_in = (z_const unsigned char*)(comp + in_pos);
      stream.avail_in = (unsigned)take;
      in_pos += take;
    }
    stream.next_out = buf;
    stream.avail_out = (unsigned)CHUNK;
    int err = inflate(&stream, Z_NO_FLUSH);
    size_t produced = CHUNK - stream.avail_out;
    if (produced) {
      if (out_pos + produced > origsize || memcmp(orig + out_pos, buf, produced) != 0) {
        break;
      }
      out_pos += produced;
    }
    if (err == Z_STREAM_END) {
      ok = out_pos == origsize;
      break;
    }
    if (err != Z_OK) {
      /* Z_BUF_ERROR just means "give me more input" as long as input is left */
      if (err == Z_BUF_ERROR && (stream.avail_in || in_pos < compsize)) continue;
      break;
    }
  }
  free(buf);
  inflateEnd(&stream);
  return ok;
}

/*
 Saves a file from a memory array, overwriting the file if it existed.
 */
/* Returns 0 on success. A short write must be reported: the caller renames
   this file over the original, so a silent truncation is data loss. */
static int SaveFile(const char* filename,
                    const unsigned char* in, size_t insize) {
  FILE* file = fopen(filename, "wb");
  if (!file){
    fprintf(stderr, "Can't write to file %s\n", filename);
    return 1;
  }
  if (fwrite((char*)in, 1, insize, file) != insize){
    fprintf(stderr, "Can't write to file %s\n", filename);
    fclose(file);
    return 1;
  }
  if (fclose(file)){
    fprintf(stderr, "Can't write to file %s\n", filename);
    return 1;
  }
  return 0;
}

/*
 outfilename: filename to write output to, or 0 to write to stdout instead
 */
int ZopfliGzip(const char* infilename, const char* outfilename, unsigned mode, unsigned multithreading, unsigned ZIP, unsigned char isGZ, const char* gzip_name, unsigned iterations, unsigned stagnations, unsigned ultra) {
  unsigned char* in;
  long long insize = -1;
  unsigned char* out = 0;
  size_t outsize = 0;

  if (isGZ) {
    LoadGzip(infilename, &in, &insize);
  }
  else {
    LoadFile(infilename, &in, &insize);
  }
  if (insize < 0) {
    /* -2: LoadGzip already printed a specific warning (trailing data). */
    if (insize != -2) {
      fprintf(stderr, "Invalid file: %s\n", infilename);
    }
    return EXIT_FAILURE;
  }

  struct stat st;
  stat(infilename, &st);
  time_t time = st.st_mtime;
  if (!ZIP) {
    ZopfliGzipCompress(mode, multithreading, in, insize, time, &out, &outsize, iterations, stagnations, ultra, (std::string)(gzip_name ? gzip_name : ""));
  }
  else {
    ZopfliZipCompress(mode, multithreading, in, insize, time, infilename, &out, &outsize, iterations, stagnations, ultra);
  }

  /* Round-trip verification before anything is written to disk: the produced
     stream must decode back to the exact input bytes (for gzip, zlib's
     wrapper mode additionally checks the stored CRC32/ISIZE trailer). */
  int verified;
  if (!ZIP) {
    verified = VerifyCompressedStream(out, outsize, 15 + 16, in, insize);
  }
  else {
    /* Raw deflate data starts after the 30-byte local header + filename. */
    size_t data_offset = 0;
    if (outsize > 30) {
      data_offset = 30 + (size_t)(out[26] | (out[27] << 8));
    }
    verified = data_offset && outsize > data_offset &&
               VerifyCompressedStream(out + data_offset, outsize - data_offset, -15, in, insize);
  }
  free(in);
  if (!verified) {
    fprintf(stderr, "%s: verification of compressed data failed, keeping original file\n", infilename);
    free(out);
    return EXIT_FAILURE;
  }

  if (SaveFile(outfilename, out, outsize)) {
    free(out);
    remove(outfilename);
    return EXIT_FAILURE;
  }

  free(out);
  return EXIT_SUCCESS;
}

void ZopfliBuffer(unsigned mode, unsigned multithreading, const unsigned char* in, size_t insize, unsigned char** out, size_t* outsize, unsigned iterations, unsigned stagnations, unsigned ultra) {
  /* ZopfliInitOptions leaves most fields uninitialized for mode < 2 ("zlib is
     used instead"), but the ZIP entry recompressor calls this for every mode --
     running ZopfliDeflate on those options is UB. Honor the mode-1 contract
     here with a raw zlib deflate instead. */
  if (mode < 2) {
    z_stream stream;
    stream.zalloc = 0;
    stream.zfree = 0;
    stream.opaque = 0;
    if (deflateInit2(&stream, 9, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) exit(EXIT_FAILURE);
    size_t bound = deflateBound(&stream, insize);
    *out = (unsigned char*)realloc(*out, *outsize + bound);
    if (!*out) exit(EXIT_FAILURE);
    stream.next_in = (z_const unsigned char*)in;
    stream.avail_in = insize;
    stream.next_out = &((*out)[*outsize]);
    stream.avail_out = bound;
    deflate(&stream, Z_FINISH);
    deflateEnd(&stream);
    (*outsize) += stream.total_out;
    return;
  }
  ZopfliOptions options;
  ZopfliInitOptions(&options, mode, multithreading, 0, iterations, stagnations, ultra);
  unsigned char bp = 0;
  ZopfliDeflate(&options, 1, in, insize, &bp, out, outsize);
}

