//  main.cpp
//  Efficient Compression Tool
//  Created by Felix Hanau on 12/19/14.
//  Copyright (c) 2014-2026 Felix Hanau.

#include "main.h"
#include "apng.h"
#include "support.h"
#include "gztools.h"
#include "parallel.h"
#include "leanify/zip.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <climits>

#ifndef NOMULTI
#include <thread>
#endif

#ifdef _WIN32
#include <Windows.h>
#else
#include <unistd.h>
#endif

static std::atomic<size_t> processedfiles;
static std::atomic<size_t> bytes;
static std::atomic<long long> savings;

static void Usage() {
    printf (
            "Efficient Compression Tool\n"
            "(c) 2014-2026 Felix Hanau.\n"
            "Version " ECT_VERSION
#ifdef __DATE__
            " compiled on " __DATE__
#endif
            "\n"
            "Losslessly optimizes GZIP, ZIP, JPEG and PNG files\n"
            "Usage: ect [Options] [--] files/folders...\n"
            "Options:\n"
            " -1 to -9          Set compression level (Default: 3)\n"
            " -strip            Strip metadata\n"
            " -progressive      Use progressive encoding for JPEGs\n"
            " -autorotate       Automatically rotate JPEGs, when perfectly transformable,\n"
            "                   and PNGs carrying an eXIf orientation (needs -strip)\n"
            " -autorotate=force Automatically rotate JPEGs, dropping non-transformable edge blocks\n"
            " -recurse          Recursively search directories\n"
            " -zip              Compress file(s) with ZIP algorithm\n"
            " -gzip             Compress file(s) with GZIP algorithm\n"
            " -quiet            Print only error messages\n"
            " -help             Print this help\n"
            " -keep             Keep modification time\n"
            "Advanced Options:\n"
            " --disable-png     Disable PNG optimization\n"
            " --disable-jpg     Disable JPEG optimization\n"
            " --strict          Enable strict losslessness\n"
            " --srgb-compat     Keep the gAMA/cHRM chunks an sRGB chunk makes redundant,\n"
            "                   for decoders that do not understand sRGB\n"
            " --apple-compat    Avoid valid but rare codes in GZIP and ZIP files that\n"
            "                   libcompression of macOS and iOS can not decode\n"
            " --try-orientations[=i]\n"
            "                   Store PNGs turned the way that compresses best and record in\n"
            "                   eXIf how to turn them back. Tries i of 7 ways (default 4).\n"
            "                   Not all viewers support the eXIf orientation of a PNG\n"
            " --reuse           Keep PNG filter and colortype\n"
            " --allfilters-c    Try a few fast PNG filter modes\n"
            " --allfilters      Try all PNG filter modes\n"
            " --allfilters-b    Try all PNG filter modes, including brute force strategies\n"
            " --genetic         Try all PNG filter modes, then a genetic algorithm filter finder\n"
            " --extreme[=i]     Compress PNG data i times with varied settings, in parallel,\n"
            "                   and keep the smallest result (default 8, max 64)\n"
            " --pal_sort=i      Try i ways to sort PNG palettes (max 135)\n"
            " --ultra=i         Ultra level (0-3)\n"
#ifndef NOMULTI
            " --mt-deflate      Use per block multithreading in Deflate\n"
            " --mt-deflate=i    Use per block multithreading in Deflate with i threads\n"
            " --mt-file         Use per file multithreading\n"
            " --mt-file=i       Use per file multithreading with i threads\n"
#endif
            //" --arithmetic   Use arithmetic encoding for JPEGs, incompatible with most software\n"
            " --iterations=i    Absolute maximum number of iterations (overrides compression level)\n"
            " --stagnations=i   Number of iterations without improvement\n"
            );
}

static std::string FormatSize(double size){
    static const char* const units[] = {"B", "KB", "MB", "GB", "TB"};
    int unit = 0;
    while (size >= 1024 && unit < 4) {size /= 1024; unit++;}
    char text[32];
    snprintf(text, sizeof(text), unit ? "%0.2f%s" : "%0.0f%s", size, units[unit]);
    return text;
}

static void ECT_ReportSavings(){
    const size_t files = processedfiles.load();
    const size_t before = bytes.load();
    const long long saved = savings.load();
    if (!files) {
        printf("No compatible files found\n");
        return;
    }
    printf("Processed %zu file%s\n", files, files > 1 ? "s" : "");
    if (saved < 0) {
        printf("Result is bigger\n");
    } else {
        printf("Saved %s out of %s (%0.4f%%)\n", FormatSize(saved).c_str(), FormatSize(before).c_str(), before ? 100.0 * saved / before : 0.0);
    }
}

//A dSIG chunk signs the bytes of the file, so any change makes the signature
//invalid. Signed files are left alone, unless -strip was given, which removes the
//signature.
static bool HasDigitalSignature(const char * Infile){
    FILE* fp = fopen(Infile, "rb");
    if (!fp) {return false;}
    static const unsigned char sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    unsigned char buf[8];
    bool found = false;
    if (fread(buf, 1, 8, fp) == 8 && !memcmp(buf, sig, 8)) {
        while (fread(buf, 1, 8, fp) == 8) {
            if (!memcmp(buf + 4, "dSIG", 4)) {found = true; break;}
            if (!memcmp(buf + 4, "IEND", 4)) {break;}
            unsigned len = ((unsigned)buf[0] << 24) | ((unsigned)buf[1] << 16) | ((unsigned)buf[2] << 8) | buf[3];
            if (len > 0x7fffffffu || fseek(fp, (long)len + 4, SEEK_CUR)) {break;}
        }
    }
    fclose(fp);
    return found;
}

//The files that are processed at the same time share the machine.
static unsigned ThreadsPerFile(const ECTOptions& Options){
#ifdef NOMULTI
    return 1;
#else
    return std::max(std::thread::hardware_concurrency() / std::max(Options.FileMultithreading, 1u), 1u);
#endif
}

static unsigned OptimizePNGOnce(const char * Infile, const ECTOptions& GivenOptions){
    ECTOptions Options = GivenOptions;
    unsigned mode = std::min(Options.Mode % 10000, 9u);
    const auto raise_mode = [&]() {
        Options.Mode += 2 - mode;
        mode = 2;
    };
    //Level 1 is optipng, which has none of these.
    if (mode == 1 && (Options.Reuse || Options.Allfilters || Options.Allfilterscheap || Options.Extreme > 1 || Options.palette_sort)) {
        raise_mode();
    }

    const unsigned threads = ThreadsPerFile(Options);

    if (ECTIsAnimatedPNG(Infile)) {
        //The frames have to be encoded again, which optipng can't do. It would
        //also rewrite IHDR for the default image alone, which breaks the frames.
        if (mode == 1) {raise_mode();}
        const int res = OptimizeAPNG(Infile, Options, threads);
        //A malformed animation is handled like a still image with extra chunks.
        if (res != ECT_APNG_NOT_APNG) {
            return res == ECT_APNG_ERROR;
        }
    }

    if (mode == 1) {
        if (Optipng(1, Infile, false, Options.Strict) >= 0) {
            return Options.strip && StripPNG(Infile, Options) < 0;
        }
        //optipng gives up at any warning from libpng.
        raise_mode();
    }

    std::vector<int> strategies;
    if (Options.Reuse) {
        strategies = {LFS_PREDEFINED};
    } else if (Options.Allfilters) {
        strategies = {LFS_PREDEFINED, LFS_ZERO, LFS_BRUTE_FORCE, LFS_SUB, LFS_UP, LFS_AVG, LFS_PAETH, LFS_ENTROPY,
                      LFS_DISTINCT_BIGRAMS, LFS_INCREMENTAL, LFS_INCREMENTAL2, LFS_INCREMENTAL3};
        if (Options.Allfiltersbrute) {
            strategies.insert(strategies.end(), {LFS_DISTINCT_BYTES, LFS_MINSUM});
        }
    } else {
        //Compresses the image unfiltered and filtered with zlib, and returns 0
        //or the filter to use. Which filter depends on the level: 11 above
        //level 3, which is worse than 5 at every mode.
        int filter = Optipng(std::min(mode, 3u), Infile, false, 1);
        if (filter && Options.Allfilterscheap) {
            filter = LFS_ALL_CHEAP;
        }
        if (filter < 0) {
            //There is no answer if libpng has any warning about the file.
            strategies = {LFS_ZERO, LFS_BRUTE_FORCE};
        } else if (!filter && mode == 9) {
            //It is often wrong about images that are better unfiltered at its
            //own, low effort.
            strategies = {LFS_ZERO, LFS_BRUTE_FORCE};
        } else {
            strategies = {filter};
        }
    }

    std::vector<unsigned char> filter_bank;
    unsigned error = Zopflipng(Infile, Options, strategies, !Options.Allfilters, threads, filter_bank) < 0;
    //The genetic search starts from the filters found so far.
    if (!error && (Options.Allfiltersbrute || Options.Genetic)) {
        error = Zopflipng(Infile, Options, {LFS_GENETIC}, false, threads, filter_bank) < 0;
    }
    return error;
}

//With --try-orientations, the image is also stored in other orientations, with an
//eXIf orientation that makes it display as before. The estimate they are sorted by
//rarely finds the best one, but it is usually among the first four.
static unsigned OptimizePNG(const char * Infile, const ECTOptions& Options){
    if (filesize(Infile) < 0) {
        fprintf(stderr, "%s: can't read file\n", Infile);
        return 1;
    }
    if (!Options.strip && HasDigitalSignature(Infile)) {
        if (Options.SavingsCounter) {
            fprintf(stderr, "%s: digitally signed, left alone (use -strip to drop the signature and optimize)\n", Infile);
        }
        return 0;
    }

    if (Options.Autorotate) {
        PNGAutorotate(Infile);
    }
    unsigned order[8];
    unsigned original_tag = 1;
    PNGOrientCtx* ctx = Options.TryOrientations ? PNGOrientOpen(Infile, order, &original_tag, ThreadsPerFile(Options)) : 0;
    if (!ctx) {
        return OptimizePNGOnce(Infile, Options);
    }
    //-strip removes the eXIf chunk, but the image is wrong without the tag.
    const auto optimize = [&](const char* file, unsigned tag) {
        return !OptimizePNGOnce(file, Options) && !(Options.strip && PNGSetOrientation(file, tag) < 0);
    };
    std::vector<unsigned char> best;
    unsigned tried = 0;
    for (unsigned i = 0; i < 8 && tried < Options.TryOrientations; i++) {
        //The original orientation comes last.
        if (order[i] == 1) {continue;}
        tried++;
        unsigned tag = 1;
        std::string temp;
        if (PNGWriteOriented(ctx, order[i], &tag, &temp)) {continue;}
        std::vector<unsigned char> result;
        if (optimize(temp.c_str(), tag) && !ReadFile(temp.c_str(), &result) && (best.empty() || result.size() < best.size())) {
            best.swap(result);
        }
        remove(temp.c_str());
    }
    PNGOrientClose(ctx);
    const bool ok = optimize(Infile, original_tag);
    if (!best.empty() && (long long)best.size() < filesize(Infile)) {
        return ReplaceFile(Infile, best.data(), best.size());
    }
    return !ok;
}

enum FileType {TYPE_OTHER, TYPE_PNG, TYPE_JPEG};

static FileType GetFileType(const std::string& path){
    std::string x = path.substr(path.find_last_of(".") + 1);
    for (char& c : x) {c = (char)tolower((unsigned char)c);}
    if (x == "png" || x == "apng") {return TYPE_PNG;}
    if (x == "jpg" || x == "jpeg") {return TYPE_JPEG;}
    return TYPE_OTHER;
}

//Whether there is anything to do for a file.
static bool IsHandled(const std::string& path, const ECTOptions& Options){
    if (Options.Gzip) {return true;}
    const FileType type = GetFileType(path);
    return (type == TYPE_PNG && Options.PNG_ACTIVE) || (type == TYPE_JPEG && Options.JPEG_ACTIVE);
}

unsigned fileHandler(const char * Infile, const ECTOptions& Options, int internal){
    const FileType type = GetFileType(Infile);
    const bool gzip = Options.Gzip && !internal;

    const long long size = filesize(Infile);
    if (size < 0) {
        fprintf(stderr, "%s: bad file\n", Infile);
        return 1;
    }
    //Every format is processed in memory, in several copies.
    if (size >= 1200000000) {
        fprintf(stderr, "%s: File too big\n", Infile);
        return 1;
    }
    const FileTime time = Options.keep ? RememberFileTime(Infile) : FileTime::min();

    unsigned error = 0;
    std::string result = Infile;
    if (gzip) {
        GzipResult res = OptimizeGzip(Infile, Options);
        if (res == GZIP_FAILED) {return 1;}
        if (res == GZIP_CREATED) {result += ".gz";}
    } else if (type == TYPE_PNG) {
        error = OptimizePNG(Infile, Options);
    } else {
        error = OptimizeJPEG(Infile, Options);
    }

    if (Options.SavingsCounter && !internal) {
        processedfiles.fetch_add(1);
        bytes.fetch_add(size);
        savings.fetch_add(size - filesize(result.c_str()));
    }
    RestoreFileTime(result.c_str(), time);
    return error;
}

//Lists the files in a folder, and in those below it if recurse is set. Folders
//that cannot be read are reported and skipped. Sorted, because the order in
//which a file system returns its entries is arbitrary.
static bool ListFolder(const std::string& folder, bool recurse, std::vector<std::filesystem::path>* paths){
    namespace fs = std::filesystem;
    std::error_code ec;
    if (recurse) {
        fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
        while (!ec && it != end) {
            paths->push_back(it->path());
            it.increment(ec);
        }
    } else {
        fs::directory_iterator it(folder, ec), end;
        while (!ec && it != end) {
            paths->push_back(it->path());
            it.increment(ec);
        }
    }
    std::sort(paths->begin(), paths->end());
    if (ec) {
        fprintf(stderr, "%s: %s\n", folder.c_str(), ec.message().c_str());
        return false;
    }
    return true;
}

//Adds files and folders to the first argument if that is a ZIP archive,
//otherwise to a new archive named after it, and optimizes the archive.
static unsigned zipHandler(const std::vector<std::string>& args, const ECTOptions& Options){
    namespace fs = std::filesystem;
    std::error_code ec;
    std::string archive = args[0];
    std::string extension = archive.substr(archive.find_last_of(".") + 1);
    const bool existing = !isDirectory(archive.c_str()) && (extension == "zip" || extension == "ZIP" || IsZIP(archive.c_str()));
    if (existing) {
        if (!exists(archive.c_str())) {
            fprintf(stderr, "%s: can't read file\n", archive.c_str());
            return 1;
        }
    } else {
        if (fs::is_regular_file(archive, ec)) {
            //Cut off the extension, but handle names beginning with a dot
            size_t slash = archive.find_last_of("/\\"), dot = archive.find_last_of(".");
            if (dot != std::string::npos && dot > (slash == std::string::npos ? 0 : slash + 1)) {
                archive.erase(dot);
            }
        } else {
            //Resolve names like "." and ".."
            archive = fs::canonical(archive, ec).string();
            if (ec) {
                fprintf(stderr, "%s: %s\n", args[0].c_str(), ec.message().c_str());
                return 1;
            }
        }
        archive += ".zip";
        if (exists(archive.c_str())) {
            fprintf(stderr, "Error: ZIP file for chosen file/folder already exists, but is not listed.\n");
            return 1;
        }
    }

    unsigned error = 0;
    std::vector<ZipInput> inputs;
    for (size_t i = existing; i < args.size(); i++) {
        if (!isDirectory(args[i].c_str())) {
            inputs.push_back({args[i], args[i].substr(args[i].find_last_of("/\\") + 1)});
            continue;
        }
        const fs::path folder = fs::canonical(args[i], ec);
        std::vector<fs::path> paths;
        if (ec || !ListFolder(folder.string(), true, &paths)) {
            error = 1;
        }
        paths.push_back(folder);
        const size_t parent = folder.parent_path().generic_string().length();
        for (const fs::path& path : paths) {
            std::string file = path.string(), name = path.generic_string().substr(parent);
            name.erase(0, name.find_first_not_of('/'));
            if (fs::is_directory(path, ec)) {
                //The folders of files exist implicitly
                if (!fs::is_empty(path, ec) || ec || name.empty()) {continue;}
                name += "/";
            } else if (!fs::is_regular_file(path, ec)) {
                fprintf(stderr, "%s: not a regular file, skipped\n", file.c_str());
                continue;
            }
            inputs.push_back({file, name});
        }
    }
    if (!existing && inputs.empty()) {
        return 1;
    }

    long long before = existing ? filesize(archive.c_str()) : 0;
    for (const ZipInput& input : inputs) {
        if (input.name.back() != '/') {before += std::max(0ll, filesize(input.path.c_str()));}
    }
    const FileTime time = existing && Options.keep ? RememberFileTime(archive.c_str()) : FileTime::min();
    size_t entries = 0;
    error |= OptimizeZip(archive.c_str(), !existing, inputs, Options, &entries);
    RestoreFileTime(archive.c_str(), time);
    const long long after = filesize(archive.c_str());
    if (after >= 0) {
        processedfiles.fetch_add(entries);
        bytes.fetch_add(before);
        savings.fetch_add(before - after);
    }
    return error;
}

//Short options can be abbreviated.
static bool IsFlag(const char* arg, const char* flag){
    const size_t length = strlen(arg);
    return length > 1 && !strncmp(arg, flag, length);
}

//Whether arg is "name=...", which is then stored in value.
static bool HasValue(const char* arg, const char* name, const char** value){
    const size_t length = strlen(name);
    if (strncmp(arg, name, length) || arg[length] != '=') {return false;}
    *value = arg + length + 1;
    return true;
}

//Parses a number of at least min. Bigger ones than max are set to that.
static bool ParseNumber(const char* text, unsigned min, unsigned max, unsigned* number){
    if (!*text || strspn(text, "0123456789") != strlen(text)) {return false;}
    const unsigned long long value = strtoull(text, nullptr, 10);
    if (value < min) {return false;}
    *number = (unsigned)std::min(value, (unsigned long long)max);
    return true;
}

//Parses the command line. Returns false after printing a message if there is
//something wrong with it.
static bool ParseArguments(int argc, const char * argv[], ECTOptions& Options, std::vector<std::string>& files){
    const unsigned max_threads = 256;
    bool options_ended = false;
    for (int i = 1; i < argc; i++) {
        const char* arg = argv[i];
        const char* value;
        bool valid = true;
        if (options_ended || arg[0] != '-') {files.push_back(arg);}
        else if (!strcmp(arg, "--")) {options_ended = true;}
        else if (isdigit((unsigned char)arg[1])) {
            valid = ParseNumber(arg + 1, 0, UINT_MAX, &Options.Mode);
            if (!Options.Mode) {Options.Mode = 1;}
            valid &= Options.Mode % 10000 != 0;
        }
        else if (IsFlag(arg, "-strip")) {Options.strip = true;}
        else if (IsFlag(arg, "-progressive")) {Options.Progressive = true;}
        else if (IsFlag(arg, "-autorotate")) {Options.Autorotate = 2;} //Transform only if 'perfect'
        else if (IsFlag(arg, "-autorotate=force")) {Options.Autorotate = 1;} //Always transform
        else if (IsFlag(arg, "-gzip")) {Options.Gzip = true;}
        else if (IsFlag(arg, "-zip")) {Options.Zip = true; Options.Gzip = true;}
        else if (IsFlag(arg, "-quiet")) {Options.SavingsCounter = false;}
        else if (IsFlag(arg, "-keep")) {Options.keep = true;}
        else if (IsFlag(arg, "-recurse")) {Options.Recurse = true;}
        else if (!strcmp(arg, "--disable-jpeg") || !strcmp(arg, "--disable-jpg")) {Options.JPEG_ACTIVE = false;}
        else if (!strcmp(arg, "--disable-png")) {Options.PNG_ACTIVE = false;}
        else if (!strcmp(arg, "--srgb-compat")) {Options.SRGBCompat = true;}
        else if (!strcmp(arg, "--apple-compat")) {Options.AppleCompat = true;}
        else if (!strcmp(arg, "--strict")) {Options.Strict = true;}
        else if (!strcmp(arg, "--reuse")) {Options.Reuse = true;}
        else if (!strcmp(arg, "--allfilters")) {Options.Allfilters = true;}
        else if (!strcmp(arg, "--allfilters-b")) {Options.Allfiltersbrute = Options.Allfilters = true;}
        else if (!strcmp(arg, "--allfilters-c")) {Options.Allfilterscheap = true;}
        else if (!strcmp(arg, "--genetic")) {Options.Genetic = Options.Allfilters = true;}
        else if (!strcmp(arg, "--arithmetic")) {Options.Arithmetic = true;}
        else if (!strcmp(arg, "--try-orientations")) {Options.TryOrientations = 4;}
        else if (!strcmp(arg, "--extreme")) {Options.Extreme = 8;}
        else if (HasValue(arg, "--try-orientations", &value)) {valid = ParseNumber(value, 0, 7, &Options.TryOrientations);}
        else if (HasValue(arg, "--extreme", &value)) {valid = ParseNumber(value, 0, 64, &Options.Extreme);}
        //4 sort orders x 5 priorities x 3 ways to treat transparency x 2
        //directions, and 5 orders that only depend on the transparency
        else if (HasValue(arg, "--pal_sort", &value)) {valid = ParseNumber(value, 0, 135, &Options.palette_sort);}
        else if (HasValue(arg, "--iterations", &value)) {valid = ParseNumber(value, 1, INT_MAX, &Options.Iterations);}
        else if (HasValue(arg, "--stagnations", &value)) {valid = ParseNumber(value, 1, INT_MAX, &Options.Stagnations);}
        else if (HasValue(arg, "--ultra", &value)) {valid = ParseNumber(value, 0, 3, &Options.Ultra);}
#ifndef NOMULTI
        else if (!strcmp(arg, "--mt-deflate")) {Options.DeflateMultithreading = std::thread::hardware_concurrency();}
        else if (!strcmp(arg, "--mt-file")) {Options.FileMultithreading = std::thread::hardware_concurrency();}
        else if (HasValue(arg, "--mt-deflate", &value)) {valid = ParseNumber(value, 0, max_threads, &Options.DeflateMultithreading);}
        else if (HasValue(arg, "--mt-file", &value)) {valid = ParseNumber(value, 0, max_threads, &Options.FileMultithreading);}
#endif
        else {
            fprintf(stderr, "Unknown flag: %s\n", arg);
            return false;
        }
        if (!valid) {
            fprintf(stderr, "Invalid number: %s\n", arg);
            return false;
        }
    }
    if (Options.Autorotate && !Options.strip) {
        fprintf(stderr, "Flag -autorotate requires -strip\n");
        return false;
    }
    if (Options.TryOrientations && Options.Autorotate) {
        fprintf(stderr, "Flag --try-orientations cannot be used with -autorotate: one writes an\n"
                        "orientation and the other removes it\n");
        return false;
    }
    if (Options.TryOrientations && Options.Strict) {
        fprintf(stderr, "Flag --try-orientations cannot be used with --strict: not all viewers\n"
                        "support the eXIf orientation of a PNG\n");
        return false;
    }
    if (Options.Reuse) {
        Options.Allfilters = Options.Allfiltersbrute = Options.Genetic = false;
    }
    return true;
}

//Lists the files to optimize. Returns false if some of them can't be read.
static bool ListFiles(const std::vector<std::string>& args, const ECTOptions& Options, std::vector<std::string>* files){
    bool ok = true;
    for (const std::string& arg : args) {
        if (isDirectory(arg.c_str())) {
            std::vector<std::filesystem::path> paths;
            ok &= ListFolder(arg, Options.Recurse, &paths);
            for (const std::filesystem::path& path : paths) {
                std::error_code ec;
                if (IsHandled(path.string(), Options) && std::filesystem::is_regular_file(path, ec)) {files->push_back(path.string());}
            }
        } else if (!exists(arg.c_str())) {
            fprintf(stderr, "%s: can't read file\n", arg.c_str());
            ok = false;
        } else if (IsHandled(arg, Options)) {
            files->push_back(arg);
        }
    }
    return ok;
}

int main(int argc, const char * argv[]) {
    for (int i = 1; i < argc && strcmp(argv[i], "--"); i++) {
        if (IsFlag(argv[i], "-help") || !strcmp(argv[i], "--help")) {
            Usage();
            return 0;
        }
    }
    ECTOptions Options;
    std::vector<std::string> args;
    if (!ParseArguments(argc, argv, Options, args)) {
        return 1;
    }
    if (args.empty()) {
        Usage();
        return 0;
    }

    std::atomic<unsigned> error(0);
    if (Options.Zip) {
        error = zipHandler(args, Options);
    } else {
        std::vector<std::string> files;
        error = !ListFiles(args, Options, &files);
        //Files are the best unit to run in parallel, as every one of them
        //contains steps that use a single thread.
#ifndef NOMULTI
        if (!Options.FileMultithreading) {
            Options.FileMultithreading = std::max(std::thread::hardware_concurrency(), 1u);
        }
#endif
        //A file gets its share of the threads, so this has to be exact.
        Options.FileMultithreading = (unsigned)std::min((size_t)Options.FileMultithreading, files.size());
        RunJobs(files.size(), Options.FileMultithreading, [&](size_t i) {
            error |= fileHandler(files[i].c_str(), Options, 0);
        });
    }
    if (Options.SavingsCounter) {ECT_ReportSavings();}
    return error;
}
