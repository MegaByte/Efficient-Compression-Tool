//
//  support.cpp
//  Efficient Compression Tool
//
//  Created by Felix Hanau on 09.04.15.
//  Copyright (c) 2015 Felix Hanau.
//

#include "support.h"
#include <atomic>
#include <errno.h>
#include <filesystem>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <Windows.h>
#include <io.h>
#include <process.h>
#undef ReplaceFile
#else
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <copyfile.h>
#include <sys/acl.h>
#include <sys/xattr.h>
#endif

long long filesize(const char* Infile) {
#ifdef _WIN32
    struct _stat64 stats;
    if (_stat64(Infile, &stats) != 0) {return -1;}
#else
    struct stat stats;
    if (stat(Infile, &stats) != 0) {return -1;}
#endif
    return stats.st_size;
}

bool exists(const char* Infile) {
    struct stat stats;
    return stat(Infile, &stats) == 0;
}

bool writepermission(const char* Infile) {
#ifdef _WIN32
    return !_access(Infile, 2);
#else
    return !access(Infile, W_OK);
#endif
}

int RenameAndReplace(const char* Infile, const char* Outfile) {
#ifdef _WIN32
    if (!MoveFileExA(Infile, Outfile, MOVEFILE_REPLACE_EXISTING)) {
        fprintf(stderr, "%s: replace failed (error %lu)\n", Outfile, GetLastError());
#else
    if (rename(Infile, Outfile)) {
        fprintf(stderr, "%s: replace failed: %s\n", Outfile, strerror(errno));
#endif
        return 1;
    }
    return 0;
}

bool isDirectory(const char* path) {
    struct stat sb;
    return !stat(path, &sb) && (sb.st_mode & S_IFMT) == S_IFDIR;
}

time_t get_file_time(const char* Infile) {
    struct stat stats;
    if (stat(Infile, &stats)) {
        fprintf(stderr, "%s: Could not get time\n", Infile);
        return -1;
    }
    return stats.st_mtime;
}

FileTime RememberFileTime(const char* path) {
    std::error_code ec;
    const FileTime time = std::filesystem::last_write_time(path, ec);
    if (ec) {
        fprintf(stderr, "%s: Could not get time\n", path);
        return FileTime::min();
    }
    return time;
}

void RestoreFileTime(const char* path, FileTime time) {
    if (time == FileTime::min()) {return;}
    std::error_code ec;
    std::filesystem::last_write_time(path, time, ec);
    if (ec) {
        fprintf(stderr, "%s: Could not set time\n", path);
    }
}

int ReadFile(const char* path, std::vector<unsigned char>* out) {
    long long size = filesize(path);
    FILE* fp = size < 0 ? 0 : fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "%s: can't open for reading: %s\n", path, strerror(errno));
        return 1;
    }
    out->resize((size_t)size);
    size_t got = size ? fread(out->data(), 1, (size_t)size, fp) : 0;
    fclose(fp);
    if (got != (size_t)size) {
        fprintf(stderr, "%s: can't read file\n", path);
        return 1;
    }
    return 0;
}

// Unique within the machine for as long as the process runs.
static std::string UniqueSuffix() {
    static std::atomic<unsigned> counter(0);
#ifdef _WIN32
    unsigned long pid = (unsigned long)_getpid();
#else
    unsigned long pid = (unsigned long)getpid();
#endif
    char buf[48];
    snprintf(buf, sizeof(buf), ".ect%lx-%x", pid, counter.fetch_add(1));
    return buf;
}

#ifdef __APPLE__
/* Copies the extended attributes and the access control list. copyfile() takes a lot of time, and most
   files have none, or only the short one that the system adds to new files. */
static void CopyAttributes(const char* from, const char* to, int to_fd) {
    static const char kProvenance[] = "com.apple.provenance";
    char names[128], value[128];
    const ssize_t size = listxattr(from, names, sizeof(names), 0);
    bool simple = !size || (size == sizeof(kProvenance) && !memcmp(names, kProvenance, sizeof(kProvenance)));
    if (simple) {
        errno = 0;
        acl_t acl = acl_get_file(from, ACL_TYPE_EXTENDED);
        simple = !acl && errno == ENOENT;
        if (acl) {acl_free(acl);}
    }
    if (simple && size) {
        const ssize_t length = getxattr(from, kProvenance, value, sizeof(value), 0, 0);
        simple = length >= 0 && !fsetxattr(to_fd, kProvenance, value, length, 0, 0);
    }
    if (!simple) {copyfile(from, to, 0, COPYFILE_ACL | COPYFILE_XATTR);}
}
#endif

/* Writes a file that must not exist yet, and removes it again if anything goes
   wrong. With |like| set it takes over the attributes of that file, otherwise
   mode is applied unless it is negative. */
static int WriteNewFile(const std::string& path, const char* like, int mode, bool attributes, const void* data, size_t size) {
    FILE* fp = fopen(path.c_str(), "wbx");
    if (!fp) {
        fprintf(stderr, "%s: can't open for writing: %s\n", path.c_str(), strerror(errno));
        return 1;
    }
#ifndef _WIN32
    /* Before any data is written, so that it is never readable by more users
       than the original was. */
    struct stat st;
    if (like && !stat(like, &st)) {
        if (attributes && (st.st_uid != geteuid() || st.st_gid != getegid())) {
            if (fchown(fileno(fp), st.st_uid, st.st_gid)) {/* only root may give files away */}
        }
        mode = st.st_mode & 07777;
    }
    struct stat created;
    if (mode >= 0 && (fstat(fileno(fp), &created) || (created.st_mode & 07777) != (mode_t)mode) &&
        fchmod(fileno(fp), (mode_t)mode)) {/* not every file system has modes */}
#ifdef __APPLE__
    if (like && attributes) {CopyAttributes(like, path.c_str(), fileno(fp));}
#endif
#endif
    bool failed = size && fwrite(data, 1, size, fp) != size;
    int error = errno;
    if (fclose(fp)) {
        if (!failed) {error = errno;}
        failed = true;
    }
    if (failed) {
        fprintf(stderr, "%s: can't write: %s\n", path.c_str(), strerror(error));
        remove(path.c_str());
        return 1;
    }
    return 0;
}

int ReplaceFile(const char* path, const void* data, size_t size) {
    std::error_code ec;
    std::string target = std::filesystem::canonical(path, ec).string();
    if (ec) {target = path;}
    /* Renaming only needs write access to the folder, but a read-only file is
       not meant to change. */
    if (!writepermission(target.c_str())) {
        fprintf(stderr, "%s: can't open for writing: %s\n", path, strerror(errno));
        return 1;
    }
    std::string temp = target + UniqueSuffix() + ".tmp";
    if (WriteNewFile(temp, target.c_str(), -1, true, data, size)) {return 1;}
    if (RenameAndReplace(temp.c_str(), target.c_str())) {
        remove(temp.c_str());
        return 1;
    }
    return 0;
}

int CreateFileLike(const char* path, const char* like, const void* data, size_t size) {
    return WriteNewFile(path, like, -1, false, data, size);
}

std::string WriteTempFile(const char* suffix, const void* data, size_t size) {
    std::error_code ec;
    std::filesystem::path folder = std::filesystem::temp_directory_path(ec);
    if (ec) {folder = ".";}
    /* The process ID alone would let a leftover from an earlier run get in the
       way, so step over names that are taken. */
    for (int attempt = 0; attempt < 100; attempt++) {
        std::string path = (folder / ("ect" + UniqueSuffix() + suffix)).string();
        if (exists(path.c_str())) {continue;}
        if (!WriteNewFile(path, 0, 0600, false, data, size)) {return path;}
        break;
    }
    return "";
}
