Efficient Compression Tool
============================

Efficient Compression Tool (or ECT) is a C++ file optimizer.  
It makes PNG, APNG, JPEG, GZIP and ZIP files smaller without changing what they contain.

```
ect -5 image.png
ect -9 -strip -recurse folder
```

`ect -help` lists all options. Levels go from `-1` (fast) to `-9` (small); the default is `-3`.
A file is only replaced if the result is smaller and decodes to the same contents. The new file
is written next to the old one first, so an interruption or a full disk does no damage.

## Formats

### PNG
ECT looks for the best color type, palette order and filters and compresses the image with its
own version of [zopfli].

- The colors of fully transparent pixels are changed if that saves space. `--strict` keeps them.
- `-strip` removes all metadata. Without it, metadata is kept, but
  - an ICC profile that is equivalent to sRGB is replaced with an `sRGB` chunk. The primaries and
    the tone curves have to match, not just the name. `--strict` keeps the profile.
  - `gAMA` and `cHRM` chunks are removed next to an `sRGB` chunk if they say the same thing.
    `--srgb-compat` keeps them for software that does not support `sRGB`.
- Files with a digital signature are left alone unless `-strip` is given.
- `-autorotate`, which needs `-strip`, turns images the way their eXIf orientation says and
  removes the orientation. Not all software supports it for PNG.
- `--try-orientations[=i]` stores images turned the way that compresses best and records in eXIf
  how to turn them back. On a sample of 56 images this saved 0.9%. Software that ignores the
  orientation will show them turned.

### Animated PNG
ECT decodes the animation and builds it again from the images that it displays. It only stores
the area that changes from one frame to the next, drops frames that change nothing, chooses one
color type for all frames, and compresses each of them like a still image. The result is decoded
and compared with the original. Animations that blend partly transparent pixels keep their
frames, as the result of that depends on the software, and are only recompressed.

On 23 animations with 20 MB in total this saves 30.4% at `-3`, or 25.1% with `--strict`.

### JPEG
The image data is stored more efficiently, but not changed. Progressive files stay progressive if
that is smaller; `-progressive` tries it for all files. More than one image in a file, as in HDR
photos, motion photos and stereo images, is supported.

### ZIP and GZIP
`-zip` optimizes an archive, including the images and archives in it, or creates one from files
and folders. This also works for formats based on ZIP, such as JAR, EPUB, DOCX and ODT.
`-gzip` optimizes `.gz` files and compresses all others to new ones.

Apple's libcompression, which CoreText and other parts of macOS and iOS use, can not decode some
valid deflate streams. `--apple-compat` does not write these, which costs a few bytes at most.
Streams in existing files are only replaced if the result is smaller.

Performance (v0.9.2)
-------------------------
All tests were run on macOS 12.5 using an Intel i7-7700HQ and clang.  
File: enwik8, 100,000,000 bytes, compressed into gzip format

|  Compressor    |  File Size   | Time       |
|  ----------    |  -----       | ---------- |
|  ECT -1        |  36,493,257  |      3.5s  |
|  gzip -9       |  36,475,811  |      5.8s  |
| [zopfli] -i1   |  35,102,371  |  1m 30.2s  |
|  ECT -2        |  35,019,440  |     14.8s  |
|  zopfli -i5    |  34,983,757  |  2m 12.0s  |
|  ECT -3        |  35,014,543  |     16.2s  |
|  zopfli -i15   |  34,966,078  |  3m 59.9s  |
|  ECT -4        |  34,963,581  |     19.8s  |
|  zopfli -i30   |  34,961,453  |  6m 30.6s  |
|  ECT -5        |  34,942,796  |     25.1s  |
|  ECT -6        |  34,943,943  |     41.9s  |
|  ECT -7        |  34,942,348  |     59.7s  |
|  ECT -8        |  34,941,125  |  2m 25.6s  |
|  ECT -9        |  34,937,781  |  3m 17.9s  |


[zopfli]: https://github.com/google/zopfli

## Building
Clone the repository with its submodules; downloading an archive of it is not enough. You need CMake
3.13 or later and a compiler with support for C++17, and on x86 also `nasm`. ECT is tested on macOS
and Ubuntu with Clang and GCC, and on Windows with MSYS2 (MinGW).

```bash
git clone --recursive https://github.com/fhanau/Efficient-Compression-Tool.git
cd Efficient-Compression-Tool
mkdir build
cd build
cmake ../src
make
```

Add `-DECT_MULTITHREADING=OFF` to the cmake call to build without support for threads.

### With Xcode
You can use cmake to generate an Xcode project.  Just add `-G Xcode` to the end of the cmake command:
```bash
mkdir build
cd build
cmake ../src -G Xcode
make
```
You will run into a slight issue in that Xcode doesn't know how to compile some of the asm files within mozjpeg.  To fix this, locate your copy of `nasm` (`/usr/local/bin/nasm` in the example) navigate to the Build Rules of the `simd` target, and add a custom rule to process source files matching `*.asm` with the following script:
```sh
/usr/local/bin/nasm "-I${PROJECT_DIR}/mozjpeg" -DMACHO -D__x86_64__ "-I${PROJECT_DIR}/mozjpeg/simd/nasm/" "-I${PROJECT_DIR}/mozjpeg/simd/x86_64/" -f macho64 -o "${BUILT_PRODUCTS_DIR}/x86_64/${INPUT_FILE_BASE}.o" "${INPUT_FILE_PATH}"
```
and set `$(BUILT_PRODUCTS_DIR)/x86_64/${INPUT_FILE_BASE}.o` as the output files.

If you are using Xcode for development and do not need maximum speed, you can also disable the asm files by adding `-DWITH_SIMD=OFF` to the cmake.

## Testing
The tests need Python 3, and most of them [Pillow](https://python-pillow.org/). They share no code
with ECT.

```bash
test/png/run.py build/ect      # PNG: all color types and many options
test/formats/run.py build/ect  # ZIP, GZIP, JPEG and how files are replaced
test/apng/run.sh build/ect     # animations, see test/apng/README.md
```

`bench/compare.py` compares the output size and the CPU cost of two or more builds.
