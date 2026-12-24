/* ZIP archives: recompresses every entry, and optimizes the images and nested
   archives among them.

   The archive is parsed completely, each entry is optimized on its own, and a
   new archive is assembled from the results. Whatever the parser does not fully
   understand (ZIP64, split or signed archives) is left alone rather than
   rewritten on a guess. */

#include "zip.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <sys/stat.h>
#include <time.h>
#ifndef NOMULTI
#include <thread>
#endif

#include "../libdeflate/libdeflate.h"
#include "../support.h"
#include "../unaligned.h"

using std::string;
using std::vector;

namespace {

const uint32_t kLocalMagic = 0x04034b50, kCentralMagic = 0x02014b50, kEndMagic = 0x06054b50;
const uint32_t kDescriptorMagic = 0x08074b50, kZip64LocatorMagic = 0x07064b50;
const size_t kLocalSize = 30, kCentralSize = 46, kEndSize = 22;

// General purpose flags
const unsigned kEncrypted = 1, kDescriptor = 8, kUTF8 = 0x800;

struct Entry {
  // The fields of the central directory record.
  uint16_t version_made = 0, version_needed = 20, flags = 0, method = 0, time = 0, date = 0;
  uint32_t crc = 0, csize = 0, usize = 0;
  uint16_t internal = 0;
  uint32_t external = 0;
  uint32_t offset = 0;  // of the local header, relative to the base offset
  string name, extra, comment;

  string local_extra;
  const uint8_t* data = nullptr;     // compressed data in the source archive
  const uint8_t* end = nullptr;      // end of the local record, with descriptor
  vector<uint8_t> packed;            // compressed data, if replaced
  bool replaced = false;
  /* Copy the local record byte for byte. Needed for encrypted entries, where
     the header takes part in the decryption. */
  bool verbatim = false;

  string path;                       // file to add, for new entries
};

struct Archive {
  const uint8_t* bytes = nullptr;
  size_t size = 0;
  size_t base = 0;                   // what the stored offsets are relative to
  size_t prefix = 0;                 // bytes before the first local header
  string comment;
  vector<Entry> entries;             // in central directory order
};

enum ParseResult {
  kParsed,
  kUnsupported,                      // valid, but not something to rewrite
  kInvalid
};

struct FreeDecompressor {
  void operator()(struct libdeflate_decompressor* d) const { libdeflate_free_decompressor(d); }
};

/* One per thread, reused across entries: allocating it per call throws away the
   table state libdeflate is designed to keep. */
struct libdeflate_decompressor* GetDecompressor() {
  static thread_local std::unique_ptr<struct libdeflate_decompressor, FreeDecompressor> d(libdeflate_alloc_decompressor());
  if (!d) exit(1);
  return d.get();
}

uint16_t Get16(const uint8_t* p) {
  return p[0] | p[1] << 8;
}

uint32_t Get32(const uint8_t* p) {
  return ECTLoadLE24(p) | (uint32_t)p[3] << 24;
}

void Put16(vector<uint8_t>* out, uint16_t v) {
  out->push_back(v & 255);
  out->push_back(v >> 8);
}

void Put32(vector<uint8_t>* out, uint32_t v) {
  Put16(out, v & 0xFFFF);
  Put16(out, v >> 16);
}

void PutBytes(vector<uint8_t>* out, const string& s) {
  out->insert(out->end(), s.begin(), s.end());
}

string GetString(const uint8_t* p, size_t n) {
  return string(reinterpret_cast<const char*>(p), n);
}

string Uppercase(string s) {
  for (char& c : s) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
  return s;
}

/* Reads the central directory described by the end record at |end|, which was
   found by searching for its magic number and may be a coincidence. */
ParseResult ParseDirectory(size_t end, Archive* a, const char** problem) {
  const uint8_t* fp = a->bytes;
  const uint8_t* p = fp + end;
  size_t count = Get16(p + 8), cd_size = Get32(p + 12), cd_offset = Get32(p + 16);
  size_t comment_len = Get16(p + 20);
  *problem = "no valid central directory";
  if (kEndSize + comment_len > a->size - end) return kInvalid;

  if (end >= 20 && Get32(p - 20) == kZip64LocatorMagic) {
    *problem = "ZIP64 archives are not supported";
    return kUnsupported;
  }
  if (Get16(p + 4) || Get16(p + 6) || Get16(p + 10) != count) {
    *problem = "split archives are not supported";
    return kUnsupported;
  }
  if (cd_size > end || cd_offset > end - cd_size) return kInvalid;

  /* The offsets may be relative to the start of the archive proper rather than
     to that of the file, if something was put in front of it. */
  size_t base = end - cd_size - cd_offset;
  if (count && Get32(fp + base + cd_offset) != kCentralMagic) base = 0;
  p = fp + base + cd_offset;
  const uint8_t* cd = p;
  const uint8_t* cd_end = p + cd_size;

  vector<Entry> entries;
  for (size_t i = 0; i < count; i++) {
    if ((size_t)(cd_end - p) < kCentralSize || Get32(p) != kCentralMagic) return kInvalid;
    size_t name_len = Get16(p + 28), extra_len = Get16(p + 30), comment = Get16(p + 32);
    if (kCentralSize + name_len + extra_len + comment > (size_t)(cd_end - p)) return kInvalid;

    Entry e;
    e.version_made = Get16(p + 4);
    e.version_needed = Get16(p + 6);
    e.flags = Get16(p + 8);
    e.method = Get16(p + 10);
    e.time = Get16(p + 12);
    e.date = Get16(p + 14);
    e.crc = Get32(p + 16);
    e.csize = Get32(p + 20);
    e.usize = Get32(p + 24);
    unsigned disk = Get16(p + 34);
    e.internal = Get16(p + 36);
    e.external = Get32(p + 38);
    e.offset = Get32(p + 42);
    e.name = GetString(p + kCentralSize, name_len);
    e.extra = GetString(p + kCentralSize + name_len, extra_len);
    e.comment = GetString(p + kCentralSize + name_len + extra_len, comment);
    p += kCentralSize + name_len + extra_len + comment;

    // All ones means that the value is in a ZIP64 extra field.
    if (e.csize == 0xFFFFFFFFu || e.usize == 0xFFFFFFFFu || e.offset == 0xFFFFFFFFu || disk == 0xFFFF) {
      *problem = "ZIP64 archives are not supported";
      return kUnsupported;
    }

    size_t room = cd - fp - base;
    if (e.offset > room || room - e.offset < kLocalSize + name_len) return kInvalid;
    const uint8_t* local = fp + base + e.offset;
    room -= e.offset + kLocalSize + name_len;
    size_t local_extra = Get16(local + 28);
    if (Get32(local) != kLocalMagic || Get16(local + 26) != name_len ||
        memcmp(local + kLocalSize, e.name.data(), name_len)) return kInvalid;
    if (local_extra > room || e.csize > room - local_extra) return kInvalid;
    e.local_extra = GetString(local + kLocalSize + name_len, local_extra);
    e.data = local + kLocalSize + name_len + local_extra;
    e.end = e.data + e.csize;

    if (Get16(local + 6) & kDescriptor) {
      // The sizes follow the data, after an optional magic number.
      size_t left = cd - e.end;
      size_t magic = left >= 4 && Get32(e.end) == kDescriptorMagic ? 4 : 0;
      if (left < magic + 12 || Get32(e.end + magic + 4) != e.csize) {
        *problem = "unreadable data descriptor";
        return kUnsupported;
      }
      e.end += magic + 12;
    } else if (Get32(local + 18) != e.csize) {
      *problem = "a local header contradicts the central directory";
      return kUnsupported;
    }
    // Method 99 is AES; its parameters are in the extra field.
    e.verbatim = ((e.flags | Get16(local + 6)) & kEncrypted) || e.method == 99 || Get16(local + 8) != e.method;
    entries.push_back(std::move(e));
  }

  if (p != cd_end) {
    // More entries than the 16-bit count can express, or a directory signature.
    *problem = "unsupported data in the central directory";
    return kUnsupported;
  }

  vector<const Entry*> order;
  for (const Entry& e : entries) order.push_back(&e);
  std::sort(order.begin(), order.end(), [](const Entry* x, const Entry* y) { return x->offset < y->offset; });
  for (size_t i = 1; i < order.size(); i++) {
    if (order[i - 1]->end > fp + base + order[i]->offset) {
      *problem = "overlapping entries";
      return kInvalid;
    }
  }

  a->base = base;
  a->prefix = order.empty() ? cd - fp : base + order[0]->offset;
  a->comment = GetString(fp + end + kEndSize, comment_len);
  a->entries.swap(entries);

  // The signature covers the whole file.
  if (cd - fp >= 16 && !memcmp(cd - 16, "APK Sig Block 42", 16)) {
    *problem = "signed APK";
    return kUnsupported;
  }
  *problem = nullptr;
  return kParsed;
}

ParseResult Parse(const uint8_t* bytes, size_t size, Archive* a, const char** problem) {
  a->bytes = bytes;
  a->size = size;
  *problem = "no central directory";
  if (size < kEndSize) return kInvalid;
  // The end record is followed by a comment of up to 65535 bytes.
  size_t last = size - kEndSize, first = last > 65535 ? last - 65535 : 0;
  for (size_t end = last + 1; end-- > first;) {
    if (Get32(bytes + end) != kEndMagic) continue;
    ParseResult r = ParseDirectory(end, a, problem);
    if (r != kInvalid) return r;
  }
  return kInvalid;
}

/* Archives with a signature over the contents of their entries: JAR and APK,
   Office documents, OpenDocument and EPUB. */
bool HasContentSignature(const Archive& a) {
  for (const Entry& e : a.entries) {
    string n = Uppercase(e.name);
    if (n.compare(0, 9, "META-INF/") == 0) {
      if (n.size() > 12 && n.compare(n.size() - 3, 3, ".SF") == 0) return true;
      if (n.find("SIGNATURES.XML") != string::npos) return true;
    }
    if (n.compare(0, 15, "_XMLSIGNATURES/") == 0) return true;
  }
  return false;
}

/* The extra fields that are not metadata: the Unicode name, and the marker that
   makes some systems recognize an executable JAR. */
string EssentialExtra(const string& extra) {
  string out;
  const uint8_t* p = reinterpret_cast<const uint8_t*>(extra.data());
  for (size_t i = 0; i + 4 <= extra.size();) {
    size_t len = 4 + Get16(p + i + 2);
    if (i + len > extra.size()) break;
    unsigned id = Get16(p + i);
    if (id == 0x7075 || id == 0xCAFE) out.append(extra, i, len);
    i += len;
  }
  return out;
}

bool OptimizeArchive(const uint8_t* bytes, size_t size, const vector<ZipInput>& inputs, const ECTOptions& Options,
                     unsigned depth, vector<uint8_t>* out, size_t* files, const char** problem, bool* error);

/* Optimizes the contents of an entry if they are an image or an archive.
   Returns true if |out| holds a smaller replacement. */
bool OptimizeMember(const uint8_t* data, size_t size, const string& name, const ECTOptions& Options, unsigned depth, vector<uint8_t>* out) {
  if (size > 4 && Get32(data) == kLocalMagic) {
    // Archives can be nested without end; what lies deeper is kept as it is.
    if (depth >= ECT_MAX_ZIP_DEPTH) return false;
    const char* problem = "";
    size_t files = 0;
    bool error = false;
    return OptimizeArchive(data, size, vector<ZipInput>(), Options, depth + 1, out, &files, &problem, &error) && out->size() < size;
  }

  size_t dot = name.find_last_of('.');
  string extension = dot == string::npos ? "" : Uppercase(name.substr(dot));
  const char* suffix = extension == ".PNG" || extension == ".APNG" ? ".png" : extension == ".JPG" || extension == ".JPEG" ? ".jpg" : nullptr;
  if (!suffix || !(suffix[1] == 'p' ? Options.PNG_ACTIVE : Options.JPEG_ACTIVE)) return false;

  string temp = WriteTempFile(suffix, data, size);
  if (temp.empty()) return false;
  bool smaller = !fileHandler(temp.c_str(), Options, 1) && (size_t)filesize(temp.c_str()) < size && !ReadFile(temp.c_str(), out) &&
                 out->size() < size;
  remove(temp.c_str());
  return smaller;
}

// Raw DEFLATE of |in|, or false if the result does not decode to it again.
bool Deflate(const uint8_t* in, size_t size, const ECTOptions& Options, vector<uint8_t>* out) {
  uint8_t* packed = nullptr;
  size_t packed_size = 0;
  ZopfliBuffer(Options.Mode, Options.DeflateMultithreading, in, size, &packed, &packed_size, Options.Iterations, Options.Stagnations, Options.Ultra);
  uint8_t* check = (uint8_t*)malloc(size ? size : 1);
  size_t check_size = 0;
  bool ok = check &&
            libdeflate_deflate_decompress(GetDecompressor(), packed, packed_size, check, size, &check_size) == LIBDEFLATE_SUCCESS &&
            check_size == size && !memcmp(check, in, size);
  if (ok) out->assign(packed, packed + packed_size);
  free(check);
  free(packed);
  return ok;
}

// Returns false if a file to be added cannot be read.
bool OptimizeEntry(Entry* e, bool keep_contents, const ECTOptions& Options, unsigned depth) {
  if (e->verbatim) return true;

  const bool added = !e->path.empty();
  const uint8_t* contents = e->data;
  size_t size = e->csize;
  uint8_t* inflated = nullptr;
  vector<uint8_t> file, smaller;

  if (added) {
    if (e->name.back() == '/') return true;
    if (ReadFile(e->path.c_str(), &file)) return false;
    if (file.size() >= 0xFFFFFFFFu) {
      fprintf(stderr, "%s: file too big\n", e->path.c_str());
      return false;
    }
    contents = file.data();
    size = file.size();
    e->crc = libdeflate_crc32(0, contents, size);
    e->usize = e->csize = size;
    e->replaced = true;
  } else if (e->method == 8) {
    if (!e->usize && !e->crc) {
      e->method = 0;
      e->csize = 0;
      e->replaced = true;
      return true;
    }
    // libdeflate and the match finder read a little past the end.
    size_t actual = 0;
    inflated = (uint8_t*)malloc((size_t)e->usize + 16);
    if (!inflated || libdeflate_deflate_decompress(GetDecompressor(), e->data, e->csize, inflated, e->usize, &actual) != LIBDEFLATE_SUCCESS ||
        actual != e->usize) {
      fprintf(stderr, "%s: can't be decompressed, entry is kept unchanged\n", e->name.c_str());
      free(inflated);
      return true;
    }
    contents = inflated;
    size = actual;
  } else if (e->method != 0) {
    return true;
  }
  if (!added && libdeflate_crc32(0, contents, size) != e->crc) {
    fprintf(stderr, "%s: wrong CRC, entry is kept unchanged\n", e->name.c_str());
    free(inflated);
    return true;
  }

  if (!keep_contents && OptimizeMember(contents, size, e->name, Options, depth, &smaller)) {
    contents = smaller.data();
    size = smaller.size();
  } else {
    smaller.clear();
  }

  /* An entry that is stored stays that way: some programs map the entries of an
     archive into memory, and EPUB requires it for its first entry. */
  bool stored = !added && e->method == 0;
  if (stored) {
    if (smaller.size()) {
      e->packed.swap(smaller);
      e->replaced = true;
    }
  } else {
    vector<uint8_t> packed;
    size_t best = added ? SIZE_MAX : e->csize;
    if (size && Deflate(contents, size, Options, &packed) && packed.size() < best && packed.size() < size) {
      e->method = 8;
      e->packed.swap(packed);
      e->replaced = true;
    } else if (size <= best) {
      e->method = 0;
      e->packed.assign(contents, contents + size);
      e->replaced = true;
    }
  }
  if (e->replaced) {
    e->crc = libdeflate_crc32(0, contents, size);
    e->usize = size;
    e->csize = e->packed.size();
  }
  free(inflated);
  return true;
}

// Fills in everything about a new entry except its contents.
bool DescribeInput(const ZipInput& input, Entry* e) {
  struct stat st;
  if (stat(input.path.c_str(), &st)) {
    fprintf(stderr, "%s: can't read file\n", input.path.c_str());
    return false;
  }
  if (input.name.size() > 0xFFFF) {
    fprintf(stderr, "%s: file name too long\n", input.path.c_str());
    return false;
  }
  e->name = input.name;
  e->path = input.path;
  bool folder = input.name.back() == '/';
#ifndef _WIN32
  e->version_made = 3 << 8 | 20;  // Unix, so that the permissions are used
  e->external = (uint32_t)st.st_mode << 16;
#else
  e->version_made = 20;
#endif
  if (folder) e->external |= 0x10;

  bool ascii = true;
  for (char c : e->name) if ((unsigned char)c >= 128) ascii = false;
#ifndef _WIN32
  if (!ascii) e->flags |= kUTF8;
#endif

  // The format covers 1980 to 2107.
  const struct tm* t = localtime(&st.st_mtime);
  if (t && t->tm_year >= 80 && t->tm_year <= 207) {
    e->date = (t->tm_year - 80) << 9 | (t->tm_mon + 1) << 5 | t->tm_mday;
    e->time = t->tm_hour << 11 | t->tm_min << 5 | t->tm_sec / 2;
  } else {
    e->date = 1 << 5 | 1;
  }
  return true;
}

void AppendHeaderFields(const Entry& e, vector<uint8_t>* out) {
  Put16(out, e.version_needed);
  Put16(out, e.flags);
  Put16(out, e.method);
  Put16(out, e.time);
  Put16(out, e.date);
  Put32(out, e.crc);
  Put32(out, e.csize);
  Put32(out, e.usize);
  Put16(out, e.name.size());
}

/* Optimizes the archive in |bytes|, which may be empty, with |inputs| added.
   Returns true if |out| holds the new archive. */
bool OptimizeArchive(const uint8_t* bytes, size_t size, const vector<ZipInput>& inputs, const ECTOptions& Options,
                     unsigned depth, vector<uint8_t>* out, size_t* files, const char** problem, bool* error) {
  Archive a;
  if (size) {
    ParseResult r = Parse(bytes, size, &a, problem);
    if (r == kUnsupported && Options.strip && !strcmp(*problem, "signed APK")) {
      r = kParsed;
      *problem = nullptr;
    }
    if (r != kParsed) {
      // Leaving an archive alone is not an error, unless it was to be extended.
      *error = r == kInvalid || inputs.size();
      return false;
    }
  }

  vector<string> names;
  for (const Entry& e : a.entries) names.push_back(e.name);
  std::sort(names.begin(), names.end());
  for (const ZipInput& input : inputs) {
    Entry e;
    if (std::binary_search(names.begin(), names.end(), input.name)) {
      fprintf(stderr, "%s: file already present in archive\n", input.name.c_str());
      *error = true;
    } else if (DescribeInput(input, &e)) {
      a.entries.push_back(std::move(e));
    } else {
      *error = true;
    }
  }
  *files += a.entries.size();
  if (a.entries.empty()) return false;
  if (a.entries.size() >= 0xFFFF) {
    *problem = "too many entries for an archive without ZIP64";
    *error = true;
    return false;
  }

  const bool keep_contents = Options.Strict || HasContentSignature(a);

  // Largest first, so that no thread is left with a big entry at the end.
  vector<size_t> order;
  for (size_t i = 0; i < a.entries.size(); i++) order.push_back(i);
  vector<long long> weight(a.entries.size());
  for (size_t i = 0; i < weight.size(); i++) {
    const Entry& e = a.entries[i];
    weight[i] = e.path.empty() ? e.usize : filesize(e.path.c_str());
  }
  std::stable_sort(order.begin(), order.end(), [&](size_t x, size_t y) { return weight[x] > weight[y]; });

  std::atomic<size_t> next(0);
  std::atomic<bool> failed(false);
  ECTOptions entry_options = Options;
  auto work = [&]() {
    for (size_t k; (k = next.fetch_add(1)) < order.size();) {
      if (!OptimizeEntry(&a.entries[order[k]], keep_contents, entry_options, depth)) failed = true;
    }
  };
#ifndef NOMULTI
  /* FileMultithreading is the number of threads at the level of files, and
     everything below divides the machine by it. A nested archive is itself one
     of those files. */
  size_t cores = std::max(1u, std::thread::hardware_concurrency());
  size_t threads = Options.FileMultithreading ? Options.FileMultithreading : cores;
  if (depth) threads = std::max<size_t>(1, cores / threads);
  threads = std::min(threads, a.entries.size());
  entry_options.FileMultithreading = depth ? std::max<unsigned>(Options.FileMultithreading, 1) * threads : threads;
  vector<std::thread> pool;
  for (size_t t = 1; t < threads; t++) pool.emplace_back(work);
  work();
  for (std::thread& t : pool) t.join();
#else
  work();
#endif
  if (failed) {
    *problem = "nothing was written";
    *error = true;
    return false;
  }

  // Local records keep their physical order, which some formats prescribe.
  for (size_t i = 0; i < order.size(); i++) order[i] = i;
  std::stable_sort(order.begin(), order.end(), [&](size_t x, size_t y) {
    const Entry &p = a.entries[x], &q = a.entries[y];
    return p.path.empty() != q.path.empty() ? p.path.empty() : p.offset < q.offset;
  });

  out->clear();
  out->reserve(size);
  out->insert(out->end(), bytes, bytes + (size ? a.prefix : 0));
  for (size_t i : order) {
    Entry& e = a.entries[i];
    size_t offset = out->size() - a.base;
    const uint8_t* record = e.data - e.local_extra.size() - e.name.size() - kLocalSize;
    e.offset = (uint32_t)offset;
    if (offset >= 0xFFFFFFFFu) break;  // reported below
    if (e.verbatim) {
      out->insert(out->end(), record, e.end);
      continue;
    }
    if (!Options.Strict) {
      e.extra = EssentialExtra(e.extra);
      e.local_extra = EssentialExtra(e.local_extra);
      e.comment.clear();
    }
    e.flags &= ~kDescriptor;  // the sizes are in the header, which saves 16 bytes
    Put32(out, kLocalMagic);
    AppendHeaderFields(e, out);
    Put16(out, e.local_extra.size());
    PutBytes(out, e.name);
    PutBytes(out, e.local_extra);
    if (e.replaced) out->insert(out->end(), e.packed.begin(), e.packed.end());
    else out->insert(out->end(), e.data, e.data + e.csize);
  }

  size_t directory = out->size();
  for (const Entry& e : a.entries) {
    Put32(out, kCentralMagic);
    Put16(out, e.version_made);
    AppendHeaderFields(e, out);
    Put16(out, e.extra.size());
    Put16(out, e.comment.size());
    Put16(out, 0);
    Put16(out, e.internal);
    Put32(out, e.external);
    Put32(out, e.offset);
    PutBytes(out, e.name);
    PutBytes(out, e.extra);
    PutBytes(out, e.comment);
  }
  if (out->size() - a.base >= 0xFFFFFFFFu) {
    *problem = "too big for an archive without ZIP64";
    *error = true;
    return false;
  }
  size_t directory_size = out->size() - directory;
  if (!Options.Strict) a.comment.clear();
  Put32(out, kEndMagic);
  Put32(out, 0);
  Put16(out, a.entries.size());
  Put16(out, a.entries.size());
  Put32(out, directory_size);
  Put32(out, directory - a.base);
  Put16(out, a.comment.size());
  PutBytes(out, a.comment);
  return true;
}

}  // namespace

bool IsZIP(const char* path) {
  FILE* stream = fopen(path, "rb");
  if (!stream) return false;
  uint8_t buf[4];
  bool zip = fread(buf, 1, 4, stream) == 4 && Get32(buf) == kLocalMagic;
  fclose(stream);
  return zip;
}

int OptimizeZip(const char* archive, bool create, const vector<ZipInput>& inputs, const ECTOptions& Options, size_t* files) {
  vector<uint8_t> in, out;
  if (!create) {
    if (ReadFile(archive, &in)) return 1;
    if (in.empty()) {
      fprintf(stderr, "%s: empty file\n", archive);
      return 1;
    }
  }
  const char* problem = nullptr;
  bool error = false;
  if (!OptimizeArchive(in.data(), in.size(), inputs, Options, 0, &out, files, &problem, &error)) {
    if (problem) fprintf(stderr, "%s: %s, left unchanged\n", archive, problem);
    return error;
  }
  if (create) return CreateFileLike(archive, nullptr, out.data(), out.size()) || error;
  if (out.size() < in.size() || inputs.size()) return ReplaceFile(archive, out.data(), out.size()) || error;
  return error;
}
