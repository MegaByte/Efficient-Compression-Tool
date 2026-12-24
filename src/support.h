//
//  support.h
//  Efficient Compression Tool
//
//  Created by Felix Hanau on 09.04.15.
//  Copyright (c) 2015 Felix Hanau.
//

#ifndef __Efficient_Compression_Tool__support__
#define __Efficient_Compression_Tool__support__

#include <filesystem>
#include <stddef.h>
#include <string>
#include <time.h>
#include <vector>

// Returns the size of a file, or -1 if it cannot be read.
long long filesize(const char* Infile);

bool exists(const char* Infile);

bool writepermission(const char* Infile);

bool isDirectory(const char* path);

// The modification time in seconds, for file formats that store it. -1 on failure.
time_t get_file_time(const char* Infile);

/* The modification time as exact as the file system stores it, to set it again
   later. FileTime::min() stands for an unknown time, which is never set. */
typedef std::filesystem::file_time_type FileTime;
FileTime RememberFileTime(const char* path);
void RestoreFileTime(const char* path, FileTime time);

/* The functions below print a message and return nonzero or an empty string on
   failure. */

// Renames Infile over Outfile. Returns 0 on success.
int RenameAndReplace(const char* Infile, const char* Outfile);

// Reads a whole file. Returns 0 on success.
int ReadFile(const char* path, std::vector<unsigned char>* out);

/* Replaces the contents of an existing file. The data goes to a new file in the
   same folder, which is renamed over the original only once it is completely
   written, so a full disk or an interruption leaves the original intact. Follows
   symbolic links and keeps the permissions, the owner where allowed, and on
   macOS the ACL and extended attributes. Returns 0 on success. */
int ReplaceFile(const char* path, const void* data, size_t size);

/* Creates a new file with the permissions of the file |like|, or default ones if
   that is null. Never overwrites: fails if |path| exists. Returns 0 on success. */
int CreateFileLike(const char* path, const char* like, const void* data, size_t size);

/* Writes data to a new file in the system's temporary folder, readable only by
   the current user. Returns its path. */
std::string WriteTempFile(const char* suffix, const void* data, size_t size);

#endif /* defined(__Efficient_Compression_Tool__support__) */
