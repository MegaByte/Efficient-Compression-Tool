APNG tests
==========

ECT builds an animation again from what it displays: it changes the area and the
blend and dispose operations of frames, drops some of them and chooses a new color
type. These tests check that the result still displays the same, with files that
make this difficult.

```sh
test/apng/run.sh build/ect            # at -3
test/apng/run.sh build/ect -9
test/apng/run.sh build/ect -3 --strict
```

Fails if one of the animations does not match or if ECT crashes. Needs Python and
[Pillow](https://python-pillow.org/), and exits with 77 without them.

`compare_apng.py` decodes both animations, composites them like a viewer, and
compares the images and how long each of them is shown. It shares no code with ECT,
which also checks its results, but with the parser that it wrote them with. Frames
that show the same image are merged first, because ECT may do that. The colors of
fully transparent pixels are only compared with `--strict-rgb`, which `run.sh` passes
on if it is given `--strict`.

`make_fixtures.py` writes the test files. They cover moving sprites, all dispose
operations, a default image that is not part of the animation, duplicate frames,
delays that cannot be added up in 16 bits, blending with partial alpha, 16-bit
samples, palettes, transparent colors, interlacing, tiny images and metadata. Add new
ones at its end; `run.sh` finds them by itself.
