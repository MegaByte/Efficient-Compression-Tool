#ifndef FILEIO_H_
#define FILEIO_H_

#include <stdio.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <Windows.h>
#endif

class File {
 public:
  explicit File(const char* filepath);

  /* UnMap() used to be called only on the path that actually rewrote the
     file, so every archive that did not shrink (and every early abort) leaked
     its fd and mapping -- enough nested/batched archives exhausted the fd
     limit, after which entries were silently skipped. */
  ~File() {
    if (data_) UnMap();
  }

  File(const File&) = delete;
  File& operator=(const File&) = delete;

  void* GetFilePionter() const {
    return data_;
  }

  unsigned int GetSize() const {
    return size_;
  }

  bool IsOK() const {
    return data_ != nullptr;
  }

  void UnMap();
  void Write(size_t new_size, const char* filepath);

 private:
#ifdef _WIN32
  HANDLE hFile_, hMap_;
#else
  int fd_;
#endif // _WIN32
  void* data_;
  size_t size_;
};

#endif  // FILEIO_H_
