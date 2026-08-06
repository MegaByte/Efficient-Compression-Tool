Efficient Compression Tool
============================

Efficient Compression Tool (or ECT) is a C++ file optimizer.  
It supports PNG, APNG, JPEG, GZIP and ZIP files.

### Animated PNG
An APNG is optimized as an animation rather than as a still image with extra
chunks attached. ECT decodes the animation into the canvases it displays and
rebuilds it from those, re-deriving each frame's region, blend operation and
dispose operation from what actually changes between frames, dropping frames
that display nothing new, choosing one colour mode from all frames at once,
and re-encoding every frame's data stream with the same filter search and
zopfli backend it uses for still PNGs. The result is decoded and composited
again and compared against the original animation before it is allowed to
replace anything; anything it cannot reproduce exactly — an `OVER` blend with
partial alpha over partial alpha, whose result is decoder-dependent — keeps its
original layout and pixels and only has its streams recompressed. 16-bit
animations are optimized like any other, and are re-encoded as 8-bit ones when
every sample turns out to fit.

Over a 23-file, 20MB corpus of real APNGs at `-3`, this saves 30.3% where the
previous release saved 1.2%. `--strict` keeps the hidden RGB of fully
transparent pixels byte for byte and saves 24.9%. Animations are optimized at
`-2` or above; `-1` has no zopfli backend to rebuild frames with, so it uses
`-2` for them, the same way `--reuse` does.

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
To build ECT, you need to recursively clone it, just downloading isn’t enough, i. e. `git clone --recursive https://github.com/fhanau/Efficient-Compression-Tool.git`  
You may also need to install `nasm` if it is not available already.

An embedded ICC profile that *is* sRGB is replaced by the one-byte `sRGB`
chunk, which says the same thing for a few hundred bytes less. The profile is
checked for what it does rather than what it is called — its colorants and all
three tone curves have to match sRGB — because a profile can carry sRGB's exact
primaries and still render differently. `--strict` keeps the profile.

An `sRGB` chunk also makes `gAMA` and `cHRM` redundant, since a decoder that
understands it must ignore them, so those are dropped as well — but only when
they agree with sRGB. A file whose `gAMA` says something else is contradicting
itself, and dropping would quietly pick a side. `--srgb-compat` keeps them for
decoders that do not understand `sRGB`.

`-autorotate` (with `-strip`) also applies to PNGs carrying an eXIf
orientation: the pixels are turned once and the tag reset, so every viewer
agrees afterwards — support for acting on that tag in PNG is inconsistent in a
way it is not for JPEG. Turning an image changes which direction the filters
predict along, so the file size moves a few percent either way as a side
effect; measured over a sample it is ±3% per image and ~0% on average, so this
is a correctness feature rather than a compression one.

`--try-orientations[=i]` goes the other way, as an opt-in: it stores the image
whichever way up compresses smallest and records the inverse in `eXIf`, so a
viewer still shows it upright. Measured over a sample this is about −2.2%, and
up to −7.7% on one image. The eight orientations are ranked by a cheap proxy
and only the best few encoded for real (default 4, which recovers everything
trying all eight would find). It is off by default because it only displays
correctly where the viewer honours `eXIf` orientation in PNG, which is not
universal the way it is for JPEG. With `-strip` the orientation is the one
thing kept, since it is what makes the stored pixels mean the right picture.

### Testing
`make check-apng` (or `test/apng/run.sh <path-to-ect> [options]`) optimizes a
set of hand-built animations and checks each result against its input with a
compositor that shares no code with ECT, so a rewrite that changes what an
animation displays fails there. See [test/apng/README.md](test/apng/README.md).

### Command line
ECT is built with `cmake`  
```bash
mkdir build
cd build
cmake ../src
make
```

In addition, you can add the following arguments to the cmake call to turn various features on and off:  
- `-DECT_MULTITHREADING=OFF`: Turn off multithreading support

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
