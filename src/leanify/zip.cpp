#include "zip.h"

#include <iostream>
#include <string>
#include <vector>
#include <fcntl.h>
#include <algorithm>
#ifdef _WIN32
#ifdef _MSC_VER
#define NOMINMAX
#include <io.h>
#endif
#include <Windows.h>
#else
#include <unistd.h>
#endif

#include "../miniz/miniz.h"
#include "../zlib/zlib.h"
#include "../libdeflate/libdeflate.h"
#include "../support.h"
#include "../lodepng/lodepng.h"

#if defined __GNUC__
#define PACK(...) __VA_ARGS__ __attribute__((__packed__))
#elif _MSC_VER
#define PACK(...) __pragma(pack(push, 1)) __VA_ARGS__ __pragma(pack(pop))
#endif

using std::cerr;
using std::endl;
using std::string;
using std::vector;

const uint8_t Zip::header_magic[] = { 0x50, 0x4B, 0x03, 0x04 };

/* One decompressor per thread, reused across entries: allocating one per call
   throws away the table state libdeflate is designed to keep. Thread-local
   because --mt-file runs whole archives concurrently. */
static struct libdeflate_decompressor* GetDecompressor() {
  static thread_local struct libdeflate_decompressor* d = nullptr;
  if (!d) {
    d = libdeflate_alloc_decompressor();
    if (!d) exit(1);
  }
  return d;
}

namespace {

PACK(struct LocalHeader {
  uint8_t magic[4];
  uint16_t version_needed;
  uint16_t flag;
  uint16_t compression_method;
  uint16_t last_mod_time;
  uint16_t last_mod_date;
  uint32_t crc32;
  uint32_t compressed_size;
  uint32_t uncompressed_size;
  uint16_t filename_len;
  uint16_t extra_field_len;
});

PACK(struct CDHeader {
  uint8_t magic[4] = { 0x50, 0x4B, 0x01, 0x02 };
  uint16_t version_made_by;
  uint16_t version_needed;
  uint16_t flag;
  uint16_t compression_method;
  uint16_t last_mod_time;
  uint16_t last_mod_date;
  uint32_t crc32;
  uint32_t compressed_size;
  uint32_t uncompressed_size;
  uint16_t filename_len;
  uint16_t extra_field_len;
  uint16_t comment_len;
  uint16_t disk_file_start;
  uint16_t internal_file_attributes;
  uint32_t external_file_attributes;
  uint32_t local_header_offset;
});

PACK(struct EOCD {
  uint8_t magic[4] = { 0x50, 0x4B, 0x05, 0x06 };
  uint16_t disk_num;
  uint16_t disk_cd_start;
  uint16_t num_records;
  uint16_t num_records_total;
  uint32_t cd_size;
  uint32_t cd_offset;
  uint16_t comment_len;
});

bool GetCDHeaders(const uint8_t* fp, size_t size, const EOCD& eocd, size_t zip_offset, vector<CDHeader>* out_cd_headers,
                  size_t* out_base_offset) {
  vector<CDHeader> cd_headers;
  size_t base_offset = 0;
  // Copy cd headers to vector
  const uint8_t* p_cdheader = fp + eocd.cd_offset;
  const uint8_t* cd_end = p_cdheader + eocd.cd_size;
  for (int i = 0; i < eocd.num_records; i++) {
    CDHeader cd_header;
    if (p_cdheader + sizeof(CDHeader) > cd_end){
      return false;
    }
    if (memcmp(p_cdheader, cd_header.magic, sizeof(cd_header.magic)) != 0) {
      // The offset might be relative to the first local file header instead of the beginning of the file.
      if (i != 0 || cd_end + zip_offset > fp + size ||
          memcmp(p_cdheader + zip_offset, cd_header.magic, sizeof(cd_header.magic)) != 0) {
        return false;
      }
      // This is indeed the case, set the |base_offset| to |zip_offset| and move pointer forward.
      base_offset = zip_offset;
      p_cdheader += base_offset;
      cd_end += base_offset;
    }
    memcpy(&cd_header, p_cdheader, sizeof(CDHeader));
    const uint8_t* p_local_header = fp + base_offset + cd_header.local_header_offset;

    // Check if local header magic matches.
    if (p_local_header + sizeof(LocalHeader) + cd_header.filename_len + cd_header.compressed_size > fp + size ||
        memcmp(p_local_header, Zip::header_magic, sizeof(Zip::header_magic)) != 0) {
      return false;
    }
    const LocalHeader* local_header = reinterpret_cast<const LocalHeader*>(p_local_header);
    // Check if file name matches.
    if (local_header->filename_len != cd_header.filename_len ||
        memcmp(p_local_header + sizeof(LocalHeader), p_cdheader + sizeof(CDHeader), cd_header.filename_len) != 0){
      return false;
    }

    p_cdheader += sizeof(CDHeader) + cd_header.filename_len + cd_header.extra_field_len + cd_header.comment_len;
    if (p_cdheader > cd_end){
      return false;
    }
    cd_headers.push_back(cd_header);
  }
  std::sort(cd_headers.begin(), cd_headers.end(), [](const CDHeader& a, const CDHeader& b) { return a.local_header_offset < b.local_header_offset; });
  // Check if there's any overlaps.
  for (size_t i = 1; i < cd_headers.size(); i++) {
    if (cd_headers[i - 1].local_header_offset + sizeof(LocalHeader) + cd_headers[i - 1].filename_len +
            cd_headers[i - 1].compressed_size >
        cd_headers[i].local_header_offset) {
      return false;
    }
  }

  *out_cd_headers = std::move(cd_headers);
  *out_base_offset = base_offset;
  return true;
}

}  // namespace

uint32_t Zip::RecompressFile(unsigned char* data, uint32_t size, uint32_t size_leanified, string filename, const ECTOptions& Options, unsigned depth){
  bool isZIP = size > sizeof(Zip::header_magic) && memcmp(data, Zip::header_magic, sizeof(Zip::header_magic)) == 0;

  // Cap recursion into nested zips (zip bombs nest arbitrarily deep);
  // entries beyond the cap are kept verbatim.
  if (isZIP && depth >= ECT_MAX_ZIP_DEPTH) {
    return size;
  }

  int dotpos = filename.find_last_of('.');
  if(dotpos == filename.npos){
    return size;
  }
  string extension = filename.substr(filename.find_last_of('.'));
  if(!(extension == ".PNG" || extension == ".png" || extension == ".jpg" || extension == ".jpeg" || extension == ".JPEG" || extension == ".JPG" || isZIP)){
    return size;
  }
  /* isZIP is content-detected, so the entry name (and thus extension) is
     attacker-controlled and unbounded -- it must not be memcpy'd into the
     fixed tempname buffer. The zip branch routes by content anyway. */
  if (isZIP) {
    extension = ".zip";
  }

  char tempname[32];
  memcpy(tempname, "tmpXXXXXX", 10);
#ifdef _WIN32
#ifdef _MSC_VER
  _mktemp_s(tempname, 10);
#else
  int descriptor = mkstemp(tempname);
  close(descriptor);
  //Just in case
  unlink(tempname);
#endif

  memcpy(tempname + 9, extension.c_str(), extension.length() + 1);
  if (exists(tempname)) {
    printf("Error: Can't create temp file\n");
    return size;
  }
  FILE* stream = fopen(tempname, "wb");
#else
  memcpy(tempname + 9, extension.c_str(), extension.length() + 1);

  int fd = mkstemps(tempname, extension.size());
  if (fd < 0) {
    perror("Can't create temp file");
    return size;
  }
  FILE* stream = fdopen(fd, "wb");
#endif
  fwrite(data, 1, size, stream);
  fclose(stream);

  if(isZIP){
    std::vector<int> args;
    args.push_back(0);
    const char * v[1];
    v[0] = tempname;
    zipHandler(args, v, 1, Options, depth + 1);
  } else {
    fileHandler(tempname, Options, 1);
  }
  long long new_size = filesize(tempname);

  if(new_size < size && new_size >= 0){
    stream = fopen(tempname, "rb");
    if(fread(data - size_leanified, 1, new_size, stream) < new_size){
      printf("Error: Read error\n");
    }
    else{
      size = new_size;
    }
    fclose(stream);
  }

  unlink(tempname);
  return size;
}

size_t Zip::Leanify(const ECTOptions& Options, size_t* files, int* hard_error, unsigned depth) {
  uint8_t* first_local_header = std::search(fp_, fp_ + size_, header_magic, std::end(header_magic));
  // The offset of the first local header, we should keep everything before this offset.
  size_t zip_offset = first_local_header - fp_;
  if (zip_offset == size_) {
    /* No local header at all: an archive with no entries is valid and simply
       has nothing to optimize, so this is not an error. */
    return size_;
  }
  // The offset that all the offsets in the zip file based on (relative to).
  // Should be 0 by default except when we detected that the input file has a base offset.
  size_t base_offset = 0;

  EOCD eocd;
  vector<CDHeader> cd_headers;
  uint8_t* p_end = fp_ + size_;
  // smallest possible location of EOCD if there's a 64K comment
  uint8_t* p_searchstart = std::max(fp_, p_end - 65535 - sizeof(eocd.magic));
  uint8_t* p_eocd = nullptr;
  while (true) {
    if (p_eocd != nullptr) {
      cerr << "Warning: Found EOCD at 0x" << std::hex << p_eocd - fp_ << std::dec << ", but it's invalid." << endl;
      p_end = p_eocd;
    }
    p_eocd = std::find_end(p_searchstart, p_end, eocd.magic, std::end(eocd.magic));
    if (p_eocd == p_end) {
      cerr << "EOCD not found!" << endl;
      *hard_error = 1;
      return size_;
    }

    if (p_eocd + sizeof(EOCD) > p_end){
      continue;
    }

    memcpy(&eocd, p_eocd, sizeof(EOCD));
    uint8_t* cd_end = fp_ + eocd.cd_offset + eocd.cd_size;
    if (cd_end > p_eocd){
      continue;
    }

    // Try to get all CD headers using this EOCD, if everything checks out then proceed.
    if (GetCDHeaders(fp_, size_, eocd, zip_offset, &cd_headers, &base_offset)) {
      break;
    }
  }

  // Cross-check local headers against the central directory BEFORE any
  // rewriting starts: once the copy loop has begun moving data around, a
  // bad entry could only abort mid-rewrite. (When bit 3 of the flag is set
  // the local sizes are legitimately zero and the CD is authoritative.)
  for (const CDHeader& cd_header : cd_headers) {
    const LocalHeader* local_header =
        reinterpret_cast<const LocalHeader*>(fp_ + base_offset + cd_header.local_header_offset);
    /* 0xFFFFFFFF is the zip64 "see the extra field" sentinel, not a real size,
       so it legitimately differs from the central directory. We do not parse
       zip64 extra fields, so leave such archives alone rather than failing
       them. */
    if (local_header->compressed_size == 0xFFFFFFFFu || cd_header.compressed_size == 0xFFFFFFFFu) {
      return size_;
    }
    if (!(local_header->flag & 8) && local_header->compressed_size != cd_header.compressed_size) {
      cerr << "Local header/central directory compressed size mismatch, keeping file unchanged." << endl;
      *hard_error = 1;
      return size_;
    }
  }

  uint8_t* fp_w = fp_;
  uint8_t* fp_w_base = fp_w + base_offset;
  memmove(fp_w, fp_, zip_offset);
  uint8_t* p_write = fp_w + zip_offset;
  // Local file header
  for (CDHeader& cd_header : cd_headers) {
    (*files)++;
    uint8_t* p_read = fp_ + base_offset + cd_header.local_header_offset;

    cd_header.local_header_offset = p_write - fp_w_base;

    size_t header_size = sizeof(LocalHeader) + cd_header.filename_len;
    // move header
    memmove(p_write, p_read, header_size);
    LocalHeader* local_header = reinterpret_cast<LocalHeader*>(p_write);

    // if Extra field length is not 0, then skip it and set it to 0
    if (local_header->extra_field_len) {
      p_read += local_header->extra_field_len;
      local_header->extra_field_len = 0;
    }

    if (local_header->flag & 8) {
      // set this bit to 0, we don't use data descriptor to save 16 byte
      local_header->flag &= ~8;
      cd_header.flag &= ~8;

      // Use the correct value from central directory
      local_header->crc32 = cd_header.crc32;
      local_header->compressed_size = cd_header.compressed_size;
      local_header->uncompressed_size = cd_header.uncompressed_size;
    }

    string filename(reinterpret_cast<char*>(local_header) + sizeof(LocalHeader), local_header->filename_len);

    p_read += header_size;
    p_write += header_size;

    if (p_read + local_header->compressed_size > p_end) {
      // Abort the whole rewrite: earlier entries have already been moved and
      // their offsets rewritten, so continuing (or breaking into the central
      // directory writer, as this used to do) would emit a CD referencing
      // data that was never copied. Returning size_ keeps the original file:
      // the in-memory buffer is a private (copy-on-write) mapping and the
      // caller only writes it out when the returned size shrank.
      cerr << "Compressed size too large: " << local_header->compressed_size
           << ", keeping file unchanged." << endl;
      *hard_error = 1;
      return size_;
    }

    // If the method is store, just Leanify the embedded file
    // don't try to change it to deflate, it might break some file.
    if (local_header->compression_method == 0) {
      // method is store
      if (local_header->compressed_size) {
        uint32_t new_size = Options.Strict ? local_header->compressed_size : RecompressFile(p_read, local_header->compressed_size, p_read - p_write, filename, Options, depth);
        if(new_size == local_header->compressed_size){
          memmove(p_write, p_read, local_header->compressed_size);
        }
        cd_header.crc32 = local_header->crc32 = libdeflate_crc32(0, p_write, new_size);
        cd_header.compressed_size = local_header->compressed_size = new_size;
        cd_header.uncompressed_size = local_header->uncompressed_size = new_size;
        p_write += local_header->compressed_size;
      }
      continue;
    }

    // If unsupported compression method or encrypted, just move it.
    if (local_header->compression_method != 8 || local_header->flag & 1) {
      memmove(p_write, p_read, local_header->compressed_size);
      p_write += local_header->compressed_size;
      continue;
    }

    // Switch from deflate to store for empty file.
    if (local_header->uncompressed_size == 0) {
      cd_header.compression_method = local_header->compression_method = 0;
      cd_header.compressed_size = local_header->compressed_size = 0;
      continue;
    }

    // decompress. The uncompressed size is in the header, so this is a
    // whole-buffer decode with a known output size -- libdeflate's fastest
    // shape, and ~1.2-1.5x quicker than a streaming inflate. 16 extra bytes
    // accommodate the optimized deflate match finder further down.
    size_t decompressed_size = local_header->uncompressed_size;
    uint8_t* decompress_buf = (uint8_t*)malloc(decompressed_size + 16);
    unsigned error = 1;
    if (decompress_buf) {
      size_t actual = 0;
      error = libdeflate_deflate_decompress(GetDecompressor(), p_read, local_header->compressed_size,
                                            decompress_buf, decompressed_size, &actual) != LIBDEFLATE_SUCCESS;
      if (!error) decompressed_size = actual;
    }

    if (error || decompressed_size != local_header->uncompressed_size ||
        local_header->crc32 != libdeflate_crc32(0, decompress_buf, local_header->uncompressed_size)) {
      cerr << "Decompression failed or CRC32 mismatch, skipping this file." << endl;
      free(decompress_buf);
      memmove(p_write, p_read, local_header->compressed_size);
      p_write += local_header->compressed_size;
      continue;
    }
    // Leanify uncompressed file
    uint32_t new_uncomp_size = Options.Strict ? local_header->uncompressed_size : RecompressFile(decompress_buf, decompressed_size, 0, filename, Options, depth);

    // recompress
    uint8_t* compress_buf = nullptr;
    size_t new_comp_size = 0;
    ZopfliBuffer(Options.Mode, Options.DeflateMultithreading, decompress_buf, new_uncomp_size, &compress_buf, &new_comp_size, Options.Iterations, Options.Stagnations, Options.Ultra);

    // Round-trip verification: the new deflate stream must inflate back to
    // the exact bytes whose CRC we are about to store in the entry header.
    // On mismatch, fall back to the original entry bytes below.
    bool new_stream_ok = false;
    if (new_comp_size < local_header->compressed_size &&
        !(new_uncomp_size <= new_comp_size && new_uncomp_size <= local_header->compressed_size)) {
      size_t verify_size = 0;
      uint8_t* verify_buf = (uint8_t*)malloc(new_uncomp_size ? new_uncomp_size : 1);
      unsigned verify_error = 1;
      if (verify_buf) {
        verify_error = libdeflate_deflate_decompress(GetDecompressor(), compress_buf, new_comp_size,
                                                     verify_buf, new_uncomp_size, &verify_size) != LIBDEFLATE_SUCCESS;
      }
      new_stream_ok = !verify_error && verify_size == new_uncomp_size &&
                      libdeflate_crc32(0, verify_buf, verify_size) == libdeflate_crc32(0, decompress_buf, new_uncomp_size) &&
                      memcmp(verify_buf, decompress_buf, new_uncomp_size) == 0;
      free(verify_buf);
      if (!new_stream_ok) {
        cerr << "Verification of recompressed stream failed, keeping original data for this file." << endl;
      }
    }

    // switch to store if deflate makes file larger
    if (new_uncomp_size <= new_comp_size && new_uncomp_size <= local_header->compressed_size) {
      cd_header.compression_method = local_header->compression_method = 0;
      cd_header.crc32 = local_header->crc32 = libdeflate_crc32(0, decompress_buf, new_uncomp_size);
      cd_header.compressed_size = local_header->compressed_size = new_uncomp_size;
      cd_header.uncompressed_size = local_header->uncompressed_size = new_uncomp_size;
      memcpy(p_write, decompress_buf, new_uncomp_size);
    } else if (new_comp_size < local_header->compressed_size && new_stream_ok) {
      cd_header.crc32 = local_header->crc32 = libdeflate_crc32(0, decompress_buf, new_uncomp_size);
      cd_header.compressed_size = local_header->compressed_size = new_comp_size;
      cd_header.uncompressed_size = local_header->uncompressed_size = new_uncomp_size;
      memcpy(p_write, compress_buf, new_comp_size);
    } else {
      memmove(p_write, p_read, local_header->compressed_size);
    }
    p_write += local_header->compressed_size;

    free(decompress_buf);
    free(compress_buf);  /* ZopfliBuffer allocates with realloc */
  }

  // central directory offset
  eocd.cd_offset = p_write - fp_w_base;
  for (CDHeader& cd_header : cd_headers) {
    cd_header.extra_field_len = cd_header.comment_len = 0;

    memcpy(p_write, &cd_header, sizeof(CDHeader));
    p_write += sizeof(CDHeader);
    // Copy the filename from local file header to central directory,
    // the old central directory might have been overwritten already because we sort them.
    memcpy(p_write, fp_w_base + cd_header.local_header_offset + 30, cd_header.filename_len);
    p_write += cd_header.filename_len;
  }

  // Update end of central directory record
  eocd.num_records = eocd.num_records_total = cd_headers.size();
  eocd.cd_size = p_write - fp_w_base - eocd.cd_offset;
  eocd.comment_len = 0;

  memcpy(p_write, &eocd, sizeof(EOCD));

  size_ = p_write + sizeof(EOCD) - fp_;
  return size_;
}
