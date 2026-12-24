//
//  gztools.cpp
//  Efficient Compression Tool
//
//  Created by Felix Hanau on 08.05.15.
//  Copyright (c) 2015 Felix Hanau. All rights reserved.
//

#include "gztools.h"
#include "fastdeflate.h"
#include "libdeflate/libdeflate.h"
#include "support.h"
#include "unaligned.h"
#include "zopfli/deflate.h"
#include <algorithm>

typedef std::vector<unsigned char> Bytes;

std::vector<unsigned char> CompressData(const unsigned char* in, size_t size, const ECTOptions& Options) {
  if (Options.Mode < 2) return FastDeflate(in, size, 6);
  ZopfliOptions options;
  ZopfliInitOptions(&options, Options.Mode, Options.DeflateMultithreading, 0, Options.Iterations, Options.Stagnations, Options.Ultra);
  if (Options.AppleCompat) options.applecompat = 1;
  return ZopfliDeflate(options, in, size);
}

struct GzipHeader {
  uint32_t mtime = 0;
  unsigned char os = 3;     // Unix
  std::string name;
  bool has_name = false;
  bool has_extra = false, has_comment = false;
  bool random_access = false;
};

// GzipHeader flags
enum {kFHCRC = 2, kFExtra = 4, kFName = 8, kFComment = 16, kFReserved = 0xE0};

static bool IsGzip(const unsigned char* p, size_t size) {
  return size >= 3 && p[0] == 31 && p[1] == 139 && p[2] == 8;
}

// Returns false if the header is truncated or uses undefined flags.
static bool ParseGzipHeader(const Bytes& in, GzipHeader* header) {
  if (in.size() < 10 || (in[3] & kFReserved)) return false;
  unsigned flags = in[3];
  header->mtime = in[4] | in[5] << 8 | in[6] << 16 | (uint32_t)in[7] << 24;
  header->os = in[9];
  size_t pos = 10;
  if (flags & kFExtra) {
    if (in.size() - pos < 2) return false;
    size_t end = pos + 2 + (in[pos] | in[pos + 1] << 8);
    if (end > in.size()) return false;
    header->has_extra = true;
    for (pos += 2; pos + 4 <= end; pos += 4 + (in[pos + 2] | in[pos + 3] << 8)) {
      if ((in[pos] == 'B' && in[pos + 1] == 'C') || (in[pos] == 'R' && in[pos + 1] == 'A')) header->random_access = true;
    }
    pos = end;
  }
  if (flags & kFName) {
    const void* end = memchr(in.data() + pos, 0, in.size() - pos);
    if (!end) return false;
    size_t length = (const unsigned char*)end - in.data() - pos;
    header->name.assign((const char*)in.data() + pos, length);
    header->has_name = true;
  }
  header->has_comment = flags & kFComment;
  return true;
}

/* Decompresses all members of a gzip file. Accounts for every input byte, so
   that data after the last member is noticed instead of being lost. |out| gets
   16 bytes of padding, which the match finder may read. */
static bool Gunzip(const char* Infile, const Bytes& in, Bytes* out, size_t* outsize) {
  struct libdeflate_decompressor* d = libdeflate_alloc_decompressor();
  if (!d) exit(1);
  size_t pos = 0, size = 0;
  const char* problem = 0;
  /* The last field is the size of the last member modulo 2^32, which is the
     exact answer for nearly every file. Do not trust it beyond the format's
     maximum ratio. */
  uint64_t hint = in.size() < 18 ? 0 : in[in.size() - 4] | in[in.size() - 3] << 8 | in[in.size() - 2] << 16 | (uint64_t)in[in.size() - 1] << 24;
  out->resize((size_t)std::min<uint64_t>(hint, (uint64_t)in.size() * 1032) + 16);
  while (!problem && pos < in.size()) {
    if (!IsGzip(in.data() + pos, in.size() - pos)) {
      // gzip ignores zero padding at the end, which some tools produce.
      if (std::all_of(in.begin() + pos, in.end(), [](unsigned char c) {return c == 0;})) break;
      problem = "data after the end of the gzip stream";
      break;
    }
    size_t used = 0, written = 0;
    switch (libdeflate_gzip_decompress_ex(d, in.data() + pos, in.size() - pos, out->data() + size, out->size() - 16 - size, &used, &written)) {
      case LIBDEFLATE_SUCCESS:
        pos += used;
        size += written;
        break;
      case LIBDEFLATE_INSUFFICIENT_SPACE:
        if (out->size() > SIZE_MAX / 2) {problem = "too big";}
        else {out->resize(out->size() * 2 + 65536);}
        break;
      default:
        problem = "corrupt gzip data";
    }
  }
  libdeflate_free_decompressor(d);
  if (problem) {
    fprintf(stderr, "%s: %s, file will not be optimized\n", Infile, problem);
    return false;
  }
  out->resize(size + 16);
  *outsize = size;
  return true;
}

GzipResult OptimizeGzip(const char* Infile, const ECTOptions& Options) {
  Bytes file, inflated;
  if (ReadFile(Infile, &file)) return GZIP_FAILED;
  if (file.empty()) {
    fprintf(stderr, "%s: Compression of empty files is currently not supported\n", Infile);
    return GZIP_FAILED;
  }

  GzipHeader header;
  size_t size = file.size();
  const bool gzip = IsGzip(file.data(), file.size());
  if (gzip) {
    if (!ParseGzipHeader(file, &header)) {
      fprintf(stderr, "%s: unsupported gzip header\n", Infile);
      return GZIP_FAILED;
    }
    if (Options.Strict && (header.has_extra || header.has_comment)) {
      fprintf(stderr, "%s: File includes extra field or comment, can't be optimized in strict mode\n", Infile);
      return GZIP_FAILED;
    }
    /* BGZF (used by BAM and VCF) and dictzip split the data into small blocks
       that can be read on their own. One long stream would be much smaller but
       useless to the programs that need this. */
    if (header.random_access && !Options.strip) {
      fprintf(stderr, "%s: gzip file with random access, left alone (use -strip to optimize it anyway)\n", Infile);
      return GZIP_OPTIMIZED;
    }
    if (!Gunzip(Infile, file, &inflated, &size)) return GZIP_FAILED;
  } else {
    header.mtime = (uint32_t)get_file_time(Infile);
    std::string name = Infile;
    header.name = name.substr(name.find_last_of("/\\") + 1);
    header.has_name = true;
    file.resize(size + 16);
    inflated.swap(file);
  }

  Bytes packed = {31, 139, 8, (unsigned char)(header.has_name ? kFName : 0), 0, 0, 0, 0, 2 /* slowest compression */, header.os};
  ECTStoreLE32(&packed[4], header.mtime);
  if (header.has_name) packed.insert(packed.end(), header.name.c_str(), header.name.c_str() + header.name.size() + 1);
  const Bytes compressed = CompressData(inflated.data(), size, Options);
  packed.insert(packed.end(), compressed.begin(), compressed.end());
  packed.resize(packed.size() + 8);
  ECTStoreLE32(&packed[packed.size() - 8], libdeflate_crc32(0, inflated.data(), size));
  ECTStoreLE32(&packed[packed.size() - 4], (uint32_t)size);

  GzipResult result = GZIP_FAILED;
  Bytes check;
  size_t checksize = 0;
  if (!Gunzip(Infile, packed, &check, &checksize) || checksize != size || memcmp(check.data(), inflated.data(), size)) {
    fprintf(stderr, "%s: verification of compressed data failed, keeping original file\n", Infile);
  } else if (!gzip) {
    std::string outname = std::string(Infile) + ".gz";
    if (!CreateFileLike(outname.c_str(), Infile, packed.data(), packed.size())) result = GZIP_CREATED;
  } else if (packed.size() >= file.size() || !ReplaceFile(Infile, packed.data(), packed.size())) {
    result = GZIP_OPTIMIZED;
  }
  return result;
}
