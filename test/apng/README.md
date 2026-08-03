APNG tests
==========

The APNG optimizer rebuilds an animation from scratch — it re-derives every
frame's region, blend op and dispose op, drops frames, and picks one colour
mode for all of them. Its contract is that a viewer cannot tell the result from
the input. These tests check that contract, against files chosen to hit the
shapes that make it hard.

Run
---

```sh
test/apng/run.sh build/ect            # defaults to -3
test/apng/run.sh build/ect -9
test/apng/run.sh build/ect -3 --strict
```

Exits non-zero if any fixture fails to verify, or if ECT dies on a signal.
Needs Python and [Pillow](https://python-pillow.org/); it skips with a message
rather than failing if either is missing.

Why a separate compositor
-------------------------

ECT already verifies its own rewrites internally: it re-parses the file it
produced, composites it, and compares against the original before writing
anything. That catches a great deal, but it uses the same parser that wrote the
file, so it is blind to a bug that lives in the parser — it would simply
misread both sides the same way.

`compare_apng.py` is a second, independent implementation that shares no code
with the C++. It decodes both animations, composites them the way a viewer
must, and compares the sequence of displayed canvases and how long each is
shown for. Runs of frames showing an unchanged canvas are merged first, so
dropping a redundant frame counts as equal — which is a thing the optimizer is
allowed to do — while a changed pixel, a changed delay or a reordered frame
does not.

The RGB of fully transparent pixels is ignored by default, because it is not
observable and the optimizer rewrites it deliberately. `--strict-rgb` compares
it too, which is what ECT's own `--strict` promises to preserve; `run.sh`
passes it automatically when it sees `--strict`.

Fixtures
--------

`make_fixtures.py` writes each one by hand — chunks assembled directly, filter
0, one IDAT/fdAT per frame — so the inputs share no code with ECT either. They
cover: full-canvas frames, a moving sprite, each dispose op, a default image
that is not part of the animation, duplicate frames, delays that cannot be
merged without overflowing 16 bits, an `OVER` blend with partial alpha
(decoder-dependent, so the optimizer must decline to re-derive it), 16-bit
samples, a palette with `tRNS`, a greyscale colour key, Adam7 interlacing, a
single-frame animation, a 1×1 canvas, frames that erase to transparent, RGB
with no alpha at all, and ancillary chunks in all three positions.

Adding one is a few lines at the end of `make_fixtures.py`; anything it writes
into the output directory is picked up automatically.
