//  main.cpp
//  Efficient Compression Tool
//  Created by Felix Hanau on 12/19/14.
//  Copyright (c) 2014-2026 Felix Hanau.

#include "main.h"
#include "apng.h"
#include "support.h"
#include "gztools.h"
#include "miniz/miniz.h"
#include <limits.h>
#include <atomic>

#ifndef NOMULTI
#include <thread>
#endif

#ifdef MP3_SUPPORTED
#include <id3/tag.h>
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
            "Version 0.9.5"
#ifdef __DATE__
            " compiled on %s\n"
#endif
            "Folder support "
#ifdef FS_SUPPORTED
            "enabled\n"
#else
            "disabled\n"
#endif

            "Losslessly optimizes GZIP, ZIP, JPEG and PNG files\n"
            "Usage: ect [Options] files"
#ifdef FS_SUPPORTED
            "/folders"
#endif
            "...\n"
            "Options:\n"
            " -1 to -9          Set compression level (Default: 3)\n"
            " -strip            Strip metadata\n"
            " -progressive      Use progressive encoding for JPEGs\n"
            " -autorotate       Automatically rotate JPEGs, when perfectly transformable,\n"
            "                   and PNGs carrying an eXIf orientation (needs -strip)\n"
            " -autorotate=force Automatically rotate JPEGs, dropping non-transformable edge blocks\n"
#ifdef FS_SUPPORTED
            " -recurse          Recursively search directories\n"
#endif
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
            " --reuse           Keep PNG filter and colortype\n"
            " --allfilters      Try all PNG filter modes\n"
            " --allfilters-b    Try all PNG filter modes, including brute force strategies\n"
            " --genetic         Try genetic algorithm filter finder\n"
            " --extreme[=i]     Race i perturbed parses per deflate and keep the smallest\n"
            "                   (default 8, max 64). Runs them in parallel: i times the\n"
            "                   CPU, but little extra wall time on an idle machine\n"
            " --pal_sort=i      Try i of the distinct PNG palette orderings (max 135, of\n"
            "                   which only 45 exist for a palette without alpha)\n"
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
#ifdef __DATE__
            ,__DATE__
#endif
            );
}

static void ECT_ReportSavings(){
    size_t localProcessedFiles = processedfiles.load(std::memory_order_seq_cst);
    size_t localBytes = bytes.load(std::memory_order_seq_cst);
    long long localSavings = savings.load(std::memory_order_seq_cst);
    if (localProcessedFiles){
        printf("Processed %zu file%s\n", localProcessedFiles, localProcessedFiles > 1 ? "s":"");
        if (localSavings < 0){
            printf("Result is bigger\n");
            return;
        }

        int bk = 0;
        int k = 0;
        double smul = localSavings;
        double bmul = localBytes;
        while (smul > 1024) {smul /= 1024; k++;}
        while (bmul > 1024) {bmul /= 1024; bk++;}
        char *counter;
        if (k == 1) {counter = (char *)"K";}
        else if (k == 2) {counter = (char *)"M";}
        else if (k == 3) {counter = (char *)"G";}
        else {counter = (char *)"";}
        char *counter2;
        if (bk == 1){counter2 = (char *)"K";}
        else if (bk == 2){counter2 = (char *)"M";}
        else if (bk == 3){counter2 = (char *)"G";}
        else {counter2 = (char *)"";}
        printf("Saved ");
        if (k == 0){printf("%0.0f", smul);}
        else{printf("%0.2f", smul);}
        printf("%sB out of ", counter);
        if (bk == 0){printf("%0.0f", bmul);}
        else{printf("%0.2f", bmul);}
        printf("%sB (%0.4f%%)\n", counter2, (100.0 * localSavings)/localBytes);}
    else {printf("No compatible files found\n");}
}

static int ECTGzip(const char * Infile, const unsigned Mode, unsigned char multithreading, long long fs, unsigned ZIP, int strict, unsigned iterations, unsigned stagnations, unsigned ultra){
    if (!fs){
      printf("%s: Compression of empty files is currently not supported\n", Infile);
      return 2;
    }
    char* gzip_name = 0;
    int isGZ = IsGzip(Infile, &gzip_name);
    if(isGZ == 2){
      if (gzip_name) {
        free(gzip_name);
      }
      return 2;
    }
    if(isGZ == 3 && strict){
      if (gzip_name) {
        free(gzip_name);
      }
      fprintf(stderr, "%s: File includes extra field or comment, can't be optimized in strict mode\n", Infile);
      return 2;
    }

    std::string out_str = ((std::string)Infile).append(ZIP ? ".zip" : isGZ ? ".tmp" : ".gz");
    const char* out_name = out_str.c_str();
    if (ZIP || !isGZ){
      if (exists(out_name)) {
        fprintf(stderr, "%s: Compressed file already exists\n", Infile);
        return 2;
      }
      if (ZopfliGzip(Infile, out_name, Mode, multithreading, ZIP, 0, Infile, iterations, stagnations, ultra)) {return 2;}
      return 1;
    }
    else {
      if (exists(out_name) || ZopfliGzip(Infile, out_name, Mode, multithreading, ZIP, 1, gzip_name, iterations, stagnations, ultra)) {
        if (gzip_name) {
          free(gzip_name);
        }
        return 2;
      }
      if (gzip_name) {
        free(gzip_name);
      }
      if (filesize(out_name) < filesize(Infile)){
        if (RenameAndReplace(out_name, Infile)) {
          unlink(out_name);
          return 2;
        }
      }
      else {
        unlink(out_name);
      }
      return 0;
    }
}

//A dSIG chunk signs the bytes of the file, so any optimization invalidates it.
//Leaving one in place beside rewritten data is the worst of the three options:
//the file still claims to be signed and no longer verifies. So a signed file is
//left alone, unless -strip was asked for -- that is the explicit request to
//drop metadata, and it takes the signature with it and optimizes the rest.
//optipng refuses signed files too, but as an error, and errors from it are no
//longer a reason to abandon a file, so the refusal has to be made here.
static bool HasDigitalSignature(const char * Infile){
    FILE* fp = fopen(Infile, "rb");
    if (!fp) {return false;}
    static const unsigned char sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    unsigned char buf[8];
    bool found = false;
    if (fread(buf, 1, 8, fp) == 8 && !memcmp(buf, sig, 8)) {
        //dSIG brackets the data, so one of the pair sits after IDAT: read the
        //whole chunk list rather than stopping at the image.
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

static unsigned char OptimizePNG(const char * Infile, const ECTOptions& Options){
    unsigned _mode = Options.Mode;
    unsigned mode = (Options.Mode % 10000) > 9 ? 9 : (Options.Mode % 10000);
    if (mode == 1 && Options.Reuse){
        mode++;
        /* _mode is what reaches ZopfliInitOptions (as png_options.Mode). If
           only the local copy is bumped, the zopfli side still sees mode 1,
           takes its "zlib is used instead" early return, and then runs
           ZopfliDeflate on a mostly-uninitialized ZopfliOptions -- a
           reproducible crash on `ect -1 --reuse`. */
        _mode = _mode - (_mode % 10000) + mode;
    }
    std::vector<unsigned char> filter_bank;
    int attempt = -1;
    unsigned quiet = !Options.SavingsCounter;

    //Thread budget shared by the two pools nested inside a single file's
    //optimization: the --allfilters trial batch and the genetic filter
    //search. Both sit inside --mt-file's per-file threads, so the machine is
    //split between the levels rather than each file claiming a full-width pool
    //(4 files x 4 trials would be 16 threads on 12 cores).
    unsigned pool = 1;
#ifndef NOMULTI
    unsigned cores = std::thread::hardware_concurrency();
    if (!cores) cores = 1;
    pool = Options.FileMultithreading ? cores / Options.FileMultithreading : cores;
    if (pool < 1) pool = 1;
#endif

    int x = 1;
    long long size = filesize(Infile);
    if(size < 0){
        printf("Can't read from %s\n", Infile);
        return 1;
    }

    if (!Options.strip && HasDigitalSignature(Infile)) {
        if (Options.SavingsCounter) {
            fprintf(stderr, "%s: digitally signed, left alone (use -strip to drop the signature and optimize)\n", Infile);
        }
        return 0;
    }

    bool animated = ECTIsAnimatedPNG(Infile);

    //-autorotate turns the pixels to match the eXIf orientation, which is worth
    //doing because support for acting on that tag in PNG is inconsistent -- the
    //same file looks upright in one viewer and sideways in another. Animations
    //are left alone: every frame and the canvas would have to turn together.
    if (Options.Autorotate && !animated) {
        PNGAutorotate(Infile);
    }

    //An animation is optimized as an animation: its frames are the file, and
    //the still path can only ever touch the default image. See apng.cpp.
    if (animated) {
        //Rewriting frames means re-encoding them, and that only exists above
        //mode 1: ZopfliInitOptions returns early below mode 2 and leaves most
        //of ZopfliOptions uninitialized. So an animation is optimized at mode
        //2, the same bump --reuse takes for the same reason. Handing it to the
        //still path instead is not an option -- that path rewrites IHDR for
        //the default image alone, which silently destroys every frame of an
        //interlaced animation.
        APNGOptions ao;
        ao.Mode = mode == 1 ? _mode - (_mode % 10000) + 2 : _mode;
        ao.palette_sort = Options.palette_sort;
        ao.strip = Options.strip;
        ao.strict = Options.Strict;
        ao.srgb_compat = Options.SRGBCompat;
        ao.allfilters = Options.Allfilters;
        ao.allfiltersbrute = Options.Allfiltersbrute;
        ao.allfilterscheap = Options.Allfilterscheap;
        ao.genetic = Options.Genetic;
        ao.reuse = Options.Reuse;
        ao.multithreading = Options.DeflateMultithreading;
        ao.quiet = quiet;
        ao.iterations = Options.Iterations;
        ao.stagnations = Options.Stagnations;
        ao.ultra = Options.Ultra;
        ao.threads = pool;
        ao.extreme = Options.Extreme;
        int res = OptimizeAPNG(Infile, ao);
        //Anything the APNG system will not touch (a malformed animation) falls
        //through to the still path, which is what handled it before.
        if (res != ECT_APNG_NOT_APNG) {
            return res == ECT_APNG_ERROR;
        }
    }
    /* A chained mode-3 pre-pass used to run here at -9, writing its result over
       the input so the real encode started from it. It was not a competing
       candidate: its only real effect was to sample the OTHER colour-mode
       threshold (state.div is 3 below -8 and 2 at -8/-9), which TryOptimize now
       evaluates directly as a candidate. Removing it is smaller and faster. */
    //Disabled as using this causes libpng warnings
    //int filter = Optipng(Options.Mode, Infile, true, Options.Strict || Options.Mode > 1);
    int filter = 0;
    if (!Options.Allfilters){
        filter = Options.Reuse ? 6 : Options.Genetic ? 14 : Optipng(mode, Infile, false, Options.Strict || mode > 1);
        //At the top mode, pick the filters by actually compressing candidate
        //rows instead of taking optipng's heuristic answer. Measured over the
        //192-file corpus, -9 sat off its own effort curve: the heuristic's
        //filter choices cost more than mode 9's extra zopfli iterations were
        //buying back. Below -9 this does not pay -- forcing it at -3 costs 2.8x
        //the time for a result that simply running -7 beats on both axes.
        //optipng still runs: its colour-type and bit-depth reductions are
        //wanted, only its filter suggestion is overridden.
        if (mode >= 9 && filter != -1 && !Options.Reuse && !Options.Genetic){
            filter = 5;
        }
    }

    if (filter == -1){
        //optipng could not read the file. That is not a reason to give up on
        //it: optipng is consulted for a filter suggestion and for colour-type
        //reductions that lodepng's auto_convert makes on its own anyway, and
        //the encoder below decodes the file independently. Anything genuinely
        //unreadable fails there too and is reported then.
        //What made this matter: libpng 1.6.58 has the position rule for hIST
        //inverted -- its table requires the chunk before PLTE when the format
        //requires it after -- so every spec-valid hIST is rejected and the
        //whole file was silently passed through untouched.
        filter = 0;
    }
    if(filter && !Options.Allfilters && Options.Allfilterscheap && !Options.Reuse){
        filter = 15;
    }
    //The genetic filter search performs best when seeded with every other
    //strategy's filter vector. --allfilters-b populates the bank from its
    //full-quality sweep; for --genetic alone, run a fast mode-2 strategy
    //sweep first so the GA does not start from random genomes. (Filter
    //selection is independent of the final deflate effort, so cheap encodes
    //yield the same seed vectors; any smaller intermediate result is kept.)
    if (filter == 14 && !Options.Allfilters && mode != 1) {
        static const unsigned char seed_strategies[] = {0, 5, 1, 2, 3, 4, 7, 8, 11, 12, 13, 9, 10};
        for (unsigned k = 0; k < sizeof(seed_strategies); k++) {
            Zopflipng(Options.strip, Infile, Options.Strict, 2, seed_strategies[k], Options.DeflateMultithreading, quiet, UINT_MAX, 0, Options.Ultra, filter_bank, ++attempt);
        }
    }
    if (mode != 1){
        if (Options.Allfilters){
            //Canonical strategy order of the --allfilters ladder; 9 and 10
            //(brute force) only run for --allfilters-b. The GA (14) is not a
            //batch trial: it must run last, seeded with the populated
            //filter_bank and the intermediate best already on disk.
            static const unsigned char all_strategies[] = {6, 0, 5, 1, 2, 3, 4, 7, 8, 11, 12, 13, 9, 10};
            unsigned n_trials = Options.Allfiltersbrute ? 14 : 12;
#ifndef NOMULTI
            unsigned trial_pool = pool > n_trials ? n_trials : pool;
            //Racing inside each trial is a second level of threads under this
            //one, so split the machine between them rather than multiplying
            //(12 trials x 16 variants would be 192 threads on 12 cores). When
            //the racing alone can fill the machine the pool collapses to 1 and
            //the sequential ladder below runs instead, which is byte-identical
            //and is already extreme-aware.
            if (Options.Extreme > 1) {
                trial_pool = pool / Options.Extreme;
                if (trial_pool < 1) trial_pool = 1;
                if (trial_pool > n_trials) trial_pool = n_trials;
            }
            if (trial_pool > 1) {
                //Parallel batch: every trial decodes the same in-memory input
                //(instead of chaining through the on-disk file) and the file
                //is written once with the smallest result. Trial deflate runs
                //single-threaded; --mt-deflate only applies when the pool
                //collapses to one thread (then the sequential ladder below
                //preserves today's behavior exactly).
                int packed[sizeof(all_strategies)];
                for (unsigned k = 0; k < n_trials; k++){
                    packed[k] = all_strategies[k] + Options.palette_sort;
                }
                x = ZopflipngBatch(Options.strip, Infile, Options.Strict, _mode, packed, n_trials, trial_pool, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, attempt + 1, Options.Extreme, Options.SRGBCompat);
                if(x < 0){
                    return 1;
                }
                attempt += n_trials;
                if (Options.Allfiltersbrute || Options.Genetic){
                    Zopflipng(Options.strip, Infile, Options.Strict, _mode, 14 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, pool, Options.Extreme, Options.SRGBCompat);
                }
                if(Options.strip && x){
                    Optipng(0, Infile, false, 0);
                }
                return 0;
            }
#endif
            (void)all_strategies; (void)n_trials;
            x = Zopflipng(Options.strip, Infile, Options.Strict, _mode, 6 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
            if(x < 0){
                return 1;
            }
            Zopflipng(Options.strip, Infile, Options.Strict, _mode, Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
            Zopflipng(Options.strip, Infile, Options.Strict, _mode, 5 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
            Zopflipng(Options.strip, Infile, Options.Strict, _mode, 1 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
            Zopflipng(Options.strip, Infile, Options.Strict, _mode, 2 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
            Zopflipng(Options.strip, Infile, Options.Strict, _mode, 3 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
            Zopflipng(Options.strip, Infile, Options.Strict, _mode, 4 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
            Zopflipng(Options.strip, Infile, Options.Strict, _mode, 7 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
            Zopflipng(Options.strip, Infile, Options.Strict, _mode, 8 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
            Zopflipng(Options.strip, Infile, Options.Strict, _mode, 11 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
            Zopflipng(Options.strip, Infile, Options.Strict, _mode, 12 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
            Zopflipng(Options.strip, Infile, Options.Strict, _mode, 13 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
            if (Options.Allfiltersbrute){
                Zopflipng(Options.strip, Infile, Options.Strict, _mode, 9 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
                Zopflipng(Options.strip, Infile, Options.Strict, _mode, 10 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, 1, Options.Extreme, Options.SRGBCompat);
                Zopflipng(Options.strip, Infile, Options.Strict, _mode, 14 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, pool, Options.Extreme, Options.SRGBCompat);
            } else if (Options.Genetic) {
                Zopflipng(Options.strip, Infile, Options.Strict, _mode, 14 + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, pool, Options.Extreme, Options.SRGBCompat);
            }
        }
        else if (mode == 9){
            Zopflipng(Options.strip, Infile, Options.Strict, _mode, filter + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, pool, Options.Extreme, Options.SRGBCompat);
        }
        else {
            x = Zopflipng(Options.strip, Infile, Options.Strict, _mode, filter + Options.palette_sort, Options.DeflateMultithreading, quiet, Options.Iterations, Options.Stagnations, Options.Ultra, filter_bank, ++attempt, pool, Options.Extreme, Options.SRGBCompat);
            if(x < 0){
                return 1;
            }
        }
    }

    if(Options.strip && x){
        Optipng(0, Infile, false, 0);
    }
    return 0;
}

static unsigned char OptimizeJPEG(const char * Infile, const ECTOptions& Options){
    size_t stsize = 0;

    int res = mozjpegtran(Options.Arithmetic, Options.Progressive && (Options.Mode > 1 || filesize(Infile) > 5000), Options.strip, Options.Autorotate, Infile, Infile, &stsize);
    if (Options.Progressive && Options.Mode > 1 && res != 2){
        if(res == 1 || (Options.Mode == 2 && stsize < 6500) || (Options.Mode == 3 && stsize < 10000) || (Options.Mode == 4 && stsize < 15000) || (Options.Mode > 4 && stsize < 20000)){
            res = mozjpegtran(Options.Arithmetic, false, Options.strip, Options.Autorotate, Infile, Infile, &stsize);
        }
    }
    return res == 2;
}

#ifdef MP3_SUPPORTED
#error MP3 code may corrupt metadata and has been disabled.
static void OptimizeMP3(const char * Infile, const ECTOptions& Options){
    ID3_Tag orig (Infile);
    size_t start = orig.Size();
    ID3_Frame* picFrame = orig.Find(ID3FID_PICTURE);
    if (picFrame)
    {
        ID3_Field* mime = picFrame->GetField(ID3FN_MIMETYPE);
        if (mime){
            char mimetxt[20];
            mime->Get(mimetxt, 19);
            ID3_Field* pic = picFrame->GetField(ID3FN_DATA);
            bool ispng = memcmp(mimetxt, "image/png", 9) == 0 || memcmp(mimetxt, "PNG", 3) == 0;
            if (pic && (memcmp(mimetxt, "image/jpeg", 10) == 0 || ispng)){
                pic->ToFile("out.jpg");
                if (ispng){
                    OptimizePNG("out.jpg", Options);
                }
                else{
                    OptimizeJPEG("out.jpg", Options);
                }
                pic->FromFile("out.jpg");
                unlink("out.jpg");
                orig.SetPadding(false);
                //orig.SetCompression(true);
                if (orig.Size() < start){
                    orig.Update();
                }
            }
        }
    }
}
#endif

unsigned fileHandler(const char * Infile, const ECTOptions& Options, int internal){
    std::string Ext = Infile;
    std::string x = Ext.substr(Ext.find_last_of(".") + 1);
    time_t t = 0;
    unsigned error = 0;

    if ((Options.PNG_ACTIVE && (x == "PNG" || x == "png")) || (Options.JPEG_ACTIVE && (x == "jpg" || x == "JPG" || x == "JPEG" || x == "jpeg")) || (Options.Gzip && !internal)){
        if(Options.keep){
            t = get_file_time(Infile);
        }
        long long size = filesize(Infile);
        if (size < 0){
            printf("%s: bad file\n", Infile);
            return 1;
        }
        int statcompressedfile = 0;
        if (size < 1200000000) {//completely random value
            if (Options.Gzip && !internal) {
                statcompressedfile = ECTGzip(Infile, Options.Mode, Options.DeflateMultithreading, size, Options.Zip, Options.Strict, Options.Iterations, Options.Stagnations, Options.Ultra);
                if (statcompressedfile == 2){
                    return 1;
                }
            } else if (x == "PNG" || x == "png") {
                error = OptimizePNG(Infile, Options);
            } else if (x == "jpg" || x == "JPG" || x == "JPEG" || x == "jpeg") {
                error = OptimizeJPEG(Infile, Options);
            }
            if(Options.SavingsCounter && !internal){
                processedfiles.fetch_add(1);
                bytes.fetch_add(size);
                if (!statcompressedfile){
                savings.fetch_add(size - filesize(Infile));
                }
                else if (statcompressedfile){
                    savings.fetch_add((size - filesize(((std::string)Infile).append(Options.Zip ? ".zip" : ".gz").c_str())));
                }
            }
        }
        else{printf("%s: File too big\n", Infile);}
        if(Options.keep && !statcompressedfile){
            set_file_time(Infile, t);
        }
    }
#ifdef MP3_SUPPORTED
    else if(x == "mp3"){
        OptimizeMP3(Infile, Options);
    }
#endif
    return error;
}

unsigned zipHandler(std::vector<int> args, const char * argv[], int files, const ECTOptions& Options, unsigned depth){
    std::string extension = ((std::string)argv[args[0]]).substr(((std::string)argv[args[0]]).find_last_of(".") + 1);
    std::string zipfilename = argv[args[0]];
    size_t local_bytes = 0;
    unsigned i = 0;
    time_t t = -1;
    if((extension=="zip" || extension=="ZIP" || IsZIP(argv[args[0]]) == 1) && !isDirectory(argv[args[0]])){
        i++;
        if(exists(argv[args[0]])){
            local_bytes += filesize(zipfilename.c_str());
            if(Options.keep){
                t = get_file_time(argv[args[0]]);
            }
        }
    } else {
        //Construct name
        if (!isDirectory(argv[args[0]])
#ifdef FS_SUPPORTED
           && std::filesystem::is_regular_file(argv[args[0]])
#endif
           ) {
            // Cut off file extension, but handle file names beginning with a dot correctly
            if(zipfilename.find_last_of(".") > zipfilename.find_last_of("/\\") + 1) {
                zipfilename = zipfilename.substr(0, zipfilename.find_last_of("."));
            }
        } else {
            // Work around relative directory names ending in '.' or '..'
            // TODO: Implement a proper file name parser and use the absolute path in all cases.
#ifndef _WIN32
            char abs_path[PATH_MAX];
            if (!realpath(argv[args[0]], abs_path)) {
#else
            char abs_path[MAX_PATH];
            if (!GetFullPathNameA(argv[args[0]], MAX_PATH, abs_path, 0)) {
#endif
                printf("Error: Could not find directory\n");
                return 1;
            }
            zipfilename = abs_path;
            if(zipfilename.back() == '/' || zipfilename.back() == '\\') {
                zipfilename.pop_back();
            }
        }
        zipfilename += ".zip";
        if(exists(zipfilename.c_str())){
            printf("Error: ZIP file for chosen file/folder already exists, but is not listed.\n");
            return 1;
        }
    }

    int error = 0;
    for(; error == 0 && i < files; i++){
        if(isDirectory(argv[args[i]])){
#ifdef FS_SUPPORTED
            std::string fold = std::filesystem::canonical(argv[args[i]]).generic_string();
            int substr = std::filesystem::path(fold).has_parent_path() ? std::filesystem::path(fold).parent_path().generic_string().length() + 1 : 0;

            std::filesystem::recursive_directory_iterator a(fold), b;
            std::vector<std::filesystem::path> paths(a, b);
            for(unsigned j = 0; j < paths.size(); j++){
                std::string newfile = paths[j].generic_string();
                const char* name = newfile.erase(0, substr).c_str();
                std::string file_string = paths[j].generic_string();
                const char* file_path = file_string.c_str();

                if(isDirectory(file_path)){
                    //Only add dir if it is empty to minimize filesize
                    if (j + 1 < paths.size()) {
                        //recursive_directory_iterator descends immediately, so a
                        //non-empty dir is followed by its first child ("dir/...")
                        std::string next = paths[j + 1].generic_string();
                        std::string prefix = file_string + "/";
                        if (next.compare(0, prefix.size(), prefix) == 0) {
                            continue;
                        }
                    }
                    if (!mz_zip_add_mem_to_archive_file_in_place(zipfilename.c_str(), (((std::string)name) + "/").c_str(), 0, 0, 0, 0, file_path)) {
                        printf("can't add directory '%s'\n", file_path);
                    }
                }
                else{
                    long long f = filesize(file_path);
                    if(f > UINT_MAX){
                        printf("%s: file too big\n", file_path);
                        continue;
                    }
                    if(f < 0){
                        printf("%s: can't read file\n", file_path);
                        continue;
                    }
                    char* file = (char*)malloc(f);
                    if(!file){
                        exit(1);
                    }
                    FILE* stream = fopen(file_path, "rb");
                    if (!stream){
                        free(file); error = 1; continue;
                    }
                    if (fread(file, 1, f, stream) != f){
                        fclose(stream); free(file); error = 1; continue;
                    }
                    fclose(stream);
                    if(!mz_zip_add_mem_to_archive_file_in_place(zipfilename.c_str(), name, file, f, 0, 0, file_path)){
                        printf("can't add file '%s'\n", file_path);
                        free(file); error = 1; continue;
                    }
                    else{
                        local_bytes += filesize(file_path);
                    }
                    free(file);
                }
            }
            if(!paths.size()){
                if (!mz_zip_add_mem_to_archive_file_in_place(zipfilename.c_str(), (fold.erase(0, substr) + "/").c_str(), 0, 0, 0, 0, argv[args[i]])) {
                    printf("can't add directory '%s'\n", argv[args[i]]);
                }
            }
#else
            printf("%s: Zipping folders is not supported\n", argv[args[i]]);
#endif
        }
        else{

            const char* fname = argv[args[i]];
            long long f = filesize(fname);
            if(f > UINT_MAX){
                printf("%s: file too big\n", fname);
                continue;
            }
            if(f < 0){
                printf("%s: can't read file\n", fname);
                continue;
            }
            char* file = (char*)malloc(f);
            if(!file){
                exit(1);
            }

            FILE * stream = fopen (fname, "rb");
            if (!stream){
                free(file); error = 1; continue;
            }
            if (fread(file, 1, f, stream) != f){
                fclose(stream); free(file); error = 1; continue;
            }

            fclose(stream);
            if (!mz_zip_add_mem_to_archive_file_in_place(zipfilename.c_str(), ((std::string)argv[args[i]]).substr(((std::string)argv[args[i]]).find_last_of("/\\") + 1).c_str(), file, f, 0, 0, argv[args[i]])
                ) {
                printf("can't add file '%s'\n", argv[0]);
                free(file); error = 1; continue;
            }
            local_bytes += filesize(argv[args[i]]);

            free(file);

        }
    }
    size_t localProcessedFiles = 0;
    error |= ReZipFile(zipfilename.c_str(), Options, &localProcessedFiles, depth);
    if(t >= 0){
        set_file_time(zipfilename.c_str(), t);
    }

    /* Only the top-level archive contributes to the totals. Nested archives
       re-enter here through Zip::RecompressFile, and counting them too made
       the report add every layer's bytes on top of the outer file's (an 8-level
       nest of a 39KB archive reported 193KB processed over 5 "files"). */
    if(!depth){
        long long newsize = filesize(zipfilename.c_str());
        processedfiles.fetch_add(localProcessedFiles);
        bytes.fetch_add(local_bytes);
        if(newsize >= 0){
            savings.fetch_add(local_bytes - newsize);
        }
    }
    return error;
}

static void multithreadFileLoop(const std::vector<std::string> &fileList, std::atomic<size_t> *pos, const ECTOptions &options, std::atomic<unsigned> *error) {
    while (true) {
        size_t nextPos = pos->fetch_add(1);
        if (nextPos >= fileList.size()) {
            break;
        }
        unsigned localError = fileHandler(fileList[nextPos].c_str(), options, 0);
        error->fetch_or(localError);
    }
}

int main(int argc, const char * argv[]) {
    std::atomic<unsigned> error(0);
    ECTOptions Options;
    Options.strip = false;
    Options.Progressive = false;
    Options.Autorotate = 0;
    Options.Mode = 3;
#ifdef FS_SUPPORTED
    Options.Recurse = false;
#endif
    Options.PNG_ACTIVE = true;
    Options.JPEG_ACTIVE = true;
    Options.Arithmetic = false;
    Options.Gzip = false;
    Options.Zip = 0;
    Options.SavingsCounter = true;
    Options.Strict = false;
    Options.DeflateMultithreading = 0;
    Options.FileMultithreading = 0;
    Options.Reuse = 0;
    Options.Allfilters = 0;
    Options.Allfiltersbrute = 0;
    Options.Allfilterscheap = 0;
    Options.palette_sort = 0;
    Options.keep = false;
    Options.Iterations = UINT_MAX;
    Options.Stagnations = 0;
    Options.Genetic = false;
    Options.Extreme = 0;
    Options.Ultra = UINT_MAX;
    std::vector<int> args;
    int files = 0;
    if (argc >= 2){
        for (int i = 1; i < argc; i++) {
            int strlen = strnlen(argv[i], 64);  //File names may be longer and are unaffected by this check
            if (strncmp(argv[i], "-", 1) != 0){
                args.push_back(i);
                files++;
            }
            else if (strncmp(argv[i], "-strip", strlen) == 0){Options.strip = true;}
            else if (strncmp(argv[i], "-progressive", strlen) == 0) {Options.Progressive = true;}
            else if (strncmp(argv[i], "-autorotate", strlen) == 0) {Options.Autorotate = 2;} //Transform only if 'perfect'
            else if (strncmp(argv[i], "-autorotate=force", strlen) == 0) {Options.Autorotate = 1;} //Always transform
            else if (argv[i][0] == '-' && isdigit(argv[i][1])) {
                int l = atoi(argv[i] + 1);
                if (!l) {
                    l = 1;
                }
                Options.Mode = l;
            }
            else if (strncmp(argv[i], "-gzip", strlen) == 0) {Options.Gzip = true;}
            else if (strncmp(argv[i], "-zip", strlen) == 0) {Options.Zip = true; Options.Gzip = true;}
            else if (strncmp(argv[i], "-help", strlen) == 0) {Usage(); return 0;}
            else if (strncmp(argv[i], "-quiet", strlen) == 0) {Options.SavingsCounter = false;}
            else if (strncmp(argv[i], "-keep", strlen) == 0) {Options.keep = true;}
            else if (strcmp(argv[i], "--disable-jpeg") == 0 || strcmp(argv[i], "--disable-jpg") == 0 ){Options.JPEG_ACTIVE = false;}
            else if (strcmp(argv[i], "--disable-png") == 0){Options.PNG_ACTIVE = false;}
#ifdef FS_SUPPORTED
            else if (strncmp(argv[i], "-recurse", strlen) == 0)  {Options.Recurse = 1;}
#endif
            else if (strcmp(argv[i], "--srgb-compat") == 0) {Options.SRGBCompat = true;}
            else if (strcmp(argv[i], "--strict") == 0) {Options.Strict = true;}
            else if (strcmp(argv[i], "--reuse") == 0) {Options.Reuse = true;}
            else if (strcmp(argv[i], "--allfilters") == 0) {Options.Allfilters = true;}
            else if (strcmp(argv[i], "--allfilters-b") == 0) {Options.Allfiltersbrute = Options.Allfilters = true;}
            else if (strcmp(argv[i], "--allfilters-c") == 0) {Options.Allfilterscheap = true;}
            else if (strcmp(argv[i], "--genetic") == 0) {Options.Genetic = true;}
            else if (strcmp(argv[i], "--extreme") == 0) {Options.Extreme = 8;}
            else if (strncmp(argv[i], "--extreme=", 10) == 0) {
                Options.Extreme = atoi(argv[i] + 10);
                if (Options.Extreme > 64) {Options.Extreme = 64;}
            }
            else if (strncmp(argv[i], "--pal_sort=", 11) == 0){
                //The trial loop enumerates order x priority x transparency x
                //direction. Orders 4-8 rank every entry outright, so priority
                //and direction cannot change their result and are skipped,
                //leaving 4*5*3*2 + 5*1*3*1 = 135 distinct palettes for an image
                //with alpha and 4*5*1*2 + 5*1*1*1 = 45 without. The old cap of
                //300 was more than twice the space that exists: everything
                //above 135 asked for palettes the enumeration cannot produce.
                Options.palette_sort = atoi(argv[i] + 11) << 8;
                if(Options.palette_sort > 135 << 8){
                    Options.palette_sort = 135 << 8;
                }
            }


#ifndef NOMULTI
            else if (strncmp(argv[i], "--mt-deflate", 12) == 0) {
                if (strncmp(argv[i], "--mt-deflate=", 13) == 0){
                    Options.DeflateMultithreading = atoi(argv[i] + 13);
                }
                else if (strcmp(argv[i], "--mt-deflate") == 0) {
                    Options.DeflateMultithreading = std::thread::hardware_concurrency();
                }
            }
            else if (strncmp(argv[i], "--mt-file", 9) == 0) {
                if (strncmp(argv[i], "--mt-file=", 10) == 0){
                    Options.FileMultithreading = atoi(argv[i] + 10);
                }
                else if (strcmp(argv[i], "--mt-file") == 0) {
                    Options.FileMultithreading = std::thread::hardware_concurrency();
                }
            }
#endif
            else if (strcmp(argv[i], "--arithmetic") == 0) {Options.Arithmetic = true;}
            else if (strncmp(argv[i], "--iterations=", 13) == 0){
                Options.Iterations = atoi(argv[i] + 13);
            }
            else if (strncmp(argv[i], "--stagnations=", 14) == 0){
                Options.Stagnations = atoi(argv[i] + 14);
                if (Options.Stagnations < 1) Options.Stagnations = 1;
            }
            else if (strncmp(argv[i], "--ultra=", 8) == 0){
                Options.Ultra = atoi(argv[i] + 8);
                if (Options.Ultra > 3) Options.Ultra = 3;
            }
            else {printf("Unknown flag: %s\n", argv[i]); return 1;}
        }
        if(Options.Autorotate > 0) {
            if (!Options.strip) {printf("Flag -autorotate requires -strip\n"); return 0;}
        }
        if(Options.Reuse){
            Options.Allfilters = 0;
        }
        if(Options.Zip && files){
            error |= zipHandler(args, argv, files, Options);
        }
        else {
            std::vector<std::string> fileList;
            for (int j = 0; j < files; j++){
#ifdef FS_SUPPORTED
                if (std::filesystem::is_regular_file(argv[args[j]])){
                    fileList.push_back(argv[args[j]]);
                }
                else if (std::filesystem::is_directory(argv[args[j]])){
                    if(Options.Recurse){std::filesystem::recursive_directory_iterator a(argv[args[j]]), b;
                        std::vector<std::filesystem::path> paths(a, b);
                        for(unsigned i = 0; i < paths.size(); i++){
                            fileList.push_back(paths[i].string());
                        }
                    }
                    else{
                        std::filesystem::directory_iterator a(argv[args[j]]), b;
                        std::vector<std::filesystem::path> paths(a, b);
                        for(unsigned i = 0; i < paths.size(); i++){
                            fileList.push_back(paths[i].string());
                        }
                    }
                }
                else{
                    error = 1;
                }
#else
                fileList.push_back(argv[args[j]]);
#endif
            }
#ifndef NOMULTI
            /* Per-file threading is byte-identical to serial and scales nearly
               linearly, so use it by default for multi-file runs. It must be
               clamped to the file count: OptimizePNG sizes the --allfilters
               trial pool as cores/FileMultithreading, so an unclamped default
               would collapse that pool to one thread on a single-file run. */
            ECTOptions RunOptions = Options;
            if (!RunOptions.FileMultithreading && fileList.size() > 1) {
                unsigned cores = std::thread::hardware_concurrency();
                if (!cores) cores = 1;
                RunOptions.FileMultithreading = cores;
            }
            if (RunOptions.FileMultithreading > fileList.size()) {
                RunOptions.FileMultithreading = fileList.size();
            }
            if (RunOptions.FileMultithreading > 1) {
                std::vector<std::thread> threads;
                std::atomic<size_t> pos(0);
                for (unsigned i = 0; i < RunOptions.FileMultithreading; i++) {
                    threads.emplace_back(multithreadFileLoop, fileList, &pos, RunOptions, &error);
                }
                for (auto &thread : threads) {
                    thread.join();
                }
            }
            else {
                for (const auto& file : fileList) {
                    error |= fileHandler(file.c_str(), Options, 0);
                }
            }
#else
            for (const auto& file : fileList) {
                error |= fileHandler(file.c_str(), Options, 0);
            }
#endif
        }

        if(!files){Usage();}

        if(Options.SavingsCounter){ECT_ReportSavings();}
    }
    else {Usage();}
    return error.load(std::memory_order_seq_cst);
}
