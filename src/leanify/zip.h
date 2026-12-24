#ifndef FORMATS_ZIP_H_
#define FORMATS_ZIP_H_

#include "../main.h"

// A file or folder to add to an archive.
struct ZipInput {
  std::string path;  // on disk
  std::string name;  // in the archive; folders end in '/'
};

// True if the file starts with a ZIP local file header.
bool IsZIP(const char* path);

/* Optimizes the ZIP archive |archive|, after adding |inputs| to it. If |create|
   is set the archive does not exist yet. Entries are processed in parallel; the
   result does not depend on the number of threads. The archive is written once,
   at the end, and only if it got smaller or something was added. Adds the number
   of entries to *files. Returns 0 on success. */
int OptimizeZip(const char* archive, bool create, const std::vector<ZipInput>& inputs, const ECTOptions& Options, size_t* files);

#endif  // FORMATS_ZIP_H_
