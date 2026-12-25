#!/usr/bin/env python3
"""Still-PNG test: optimize hand-made images and compare the pixels before and after.

    usage: [JOBS=4] run.py <path-to-ect>

The encoder and decoder here use only the standard library, so they share no
code with ECT. Each option set runs over every color type, bit depth and
interlacing the format allows, and over images that take special paths. A run
fails if ECT exits non-zero, writes a file that does not decode, changes a visible
pixel, or, with --strict, changes the RGB of a fully transparent one, and if it does
not find the best way to store an image with only one color.
"""
import concurrent.futures, os, random, struct, subprocess, sys, tempfile, zlib

OPTIONS = [
    ["-1"], ["-2"], ["-3"], ["-9"], ["-1", "-strip"], ["-3", "--strict"], ["-3", "-strip"],
    ["-3", "--reuse"], ["-3", "--allfilters"], ["-3", "--pal_sort=5"],
    ["-3", "--extreme=2"], ["-9", "--extreme=3"], ["-3", "--strict", "--extreme=2"],
    ["-3", "--allfilters", "--extreme=2"], ["-3", "--allfilters", "--extreme"],
    ["-1", "--allfilters"], ["-3", "--allfilters-c"], ["-2", "--try-orientations"],
    ["-2", "-strip", "--try-orientations"], ["-2", "-strip", "-autorotate"],
    ["-2", "--strict", "--allfilters-b", "--stagnations=9"], ["-2", "--genetic", "--stagnations=99"],
    ["-5", "--mt-deflate=2"], ["-7", "--mt-file"], ["-2", "--strict", "--reuse"],
]
FORMATS = [(0, 1), (0, 2), (0, 4), (0, 8), (0, 16), (2, 8), (2, 16),
           (3, 1), (3, 2), (3, 4), (3, 8), (4, 8), (4, 16), (6, 8), (6, 16)]
CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}
ADAM7 = [(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4),
         (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2)]


def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


def passes(w, h, interlaced):
    for x0, y0, dx, dy in ADAM7 if interlaced else [(0, 0, 1, 1)]:
        xs, ys = range(x0, w, dx), range(y0, h, dy)
        if xs and ys:
            yield xs, ys


def make(ct, bd, interlaced, trns, w=41, h=37):
    """Gradients, flat areas and a little noise, stored with filter 0."""
    rnd = random.Random(ct * 100 + bd)
    top, n = (1 << bd) - 1, CHANNELS[ct]
    colors = 1 << bd if ct == 3 else 0
    px = {}
    for y in range(h):
        for x in range(w):
            v = [((x * (c + 1) + y * 3) * top // 180 + (rnd.randrange(3) if x > 25 else 0)) & top
                 for c in range(n)]
            if ct in (4, 6):  # fully transparent, opaque and partial alpha
                v[-1] = 0 if x < 12 else top if y < 25 else v[-1]
            px[x, y] = v
    extra = b""
    if ct == 3:
        extra += chunk(b"PLTE", bytes(rnd.randrange(256) for _ in range(colors * 3)))
    if trns:
        extra += chunk(b"tRNS", bytes([0, 128]) if ct == 3 else
                       b"".join(struct.pack(">H", s) for s in px[20, 20]))
    return write(ct, bd, interlaced, w, h, px, extra)


def write(ct, bd, interlaced, w, h, px, extra=b""):
    raw = bytearray()
    for xs, ys in passes(w, h, interlaced):
        for y in ys:
            bits = "".join(format(s, "0%db" % bd) for x in xs for s in px[x, y])
            bits += "0" * (-len(bits) % 8)
            raw += b"\0" + int(bits, 2).to_bytes(len(bits) // 8, "big")
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, bd, ct, 0, 0, interlaced)) +
            extra + chunk(b"IDAT", zlib.compress(bytes(raw), 1)) + chunk(b"IEND", b""))


def special():
    """Images for code that the ones from make() do not reach."""
    rnd = random.Random(7)
    w, h = 60, 40
    grid = [(x, y) for y in range(h) for x in range(w)]
    colors = [[rnd.randrange(256) * 257 for _ in range(3)] for _ in range(12)]
    few = {p: colors[(p[0] // 3 + p[1] // 5) % 12] for p in grid}
    yield "few-colors-16", write(2, 16, 0, w, h, few)
    yield "few-colors-alpha-16", write(6, 16, 0, w, h, {
        p: few[p] + [[0, 65535, 30 * 257][(p[0] + p[1]) // 9 % 3]] for p in grid})
    for name, bd, partial in ("hidden-8", 8, 0), ("hidden-16", 16, 0), ("hidden-partial-16", 16, 1):
        top = (1 << bd) - 1
        yield name, write(6, bd, 0, w, h, {
            (x, y): [rnd.randrange(top + 1) for _ in range(3)] + [0] if (x // 10 + y // 10) % 2 else
                    [x * top // 60, y * top // 40, top // 3, top - partial * x] for x, y in grid})
    # Decoders ignore a profile for color in a grayscale image and the other way around
    for name, ct, space in ("icc-color", 2, b"RGB "), ("icc-gray", 0, b"GRAY"):
        profile = bytes(16) + space + b"XYZ " + bytes(200)
        yield name, write(ct, 8, 0, w, h, {(x, y): [x // 12 * 50] * CHANNELS[ct] for x, y in grid},
                          chunk(b"iCCP", b"test\0\0" + zlib.compress(profile)))
    # Smaller when stored the other way up
    yield "turned", write(2, 8, 0, w, h, {(x, y): [(x * x * 7 + c * 50) & 255 for c in range(3)] for x, y in grid})
    # Smaller with 1 bit per pixel, although the matches are the same with 8
    yield "one-color", write(2, 8, 0, 512, 512, dict.fromkeys(((x, y) for y in range(512) for x in range(512)), (200, 30, 60)))
    # With an orientation, in both byte orders
    for name, order, turned in ("tagged-6", "<", 6), ("tagged-7", ">", 7), ("tagged-8", ">", 8):
        exif = struct.pack(order + "2sHIHHHIHHI", b"II" if order == "<" else b"MM", 42, 8, 1, 0x112, 3, 1, turned, 0, 0)
        yield name, write(2, 8, 0, w, h, {(x, y): [x * 4, y * 6, (x * x + y) & 255] for x, y in grid},
                          chunk(b"eXIf", exif))


def decode(data, turn=True):
    """Returns (w, h, [(r, g, b, a)]) as displayed or as stored, with 16-bit samples.
    Raises if anything is wrong."""
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("signature")
    at, idat, plte, trns, kind, turned = 8, b"", b"", b"", b"", 1
    while kind != b"IEND":
        size, kind = struct.unpack(">I4s", data[at:at + 8])
        body = data[at + 8:at + 8 + size]
        if zlib.crc32(kind + body) != struct.unpack(">I", data[at + 8 + size:at + 12 + size])[0]:
            raise ValueError("CRC")
        at += 12 + size
        if kind == b"IHDR":
            w, h, bd, ct, _, _, interlaced = struct.unpack(">IIBBBBB", body)
        elif kind == b"PLTE":
            plte = body
        elif kind == b"tRNS":
            trns = body
        elif kind == b"eXIf" and turn:
            turned = body[18] | body[19]  # for a directory with nothing else
        elif kind == b"IDAT":
            idat += body
    raw, n, pos = zlib.decompress(idat), CHANNELS[ct], 0
    bpp, scale, out = max(1, n * bd // 8), 65535 // ((1 << bd) - 1), [None] * (w * h)
    key = None if ct == 3 or not trns else list(struct.unpack(">%dH" % (len(trns) // 2), trns))
    for xs, ys in passes(w, h, interlaced):
        rb = (len(xs) * n * bd + 7) // 8
        prev = bytearray(rb)
        for y in ys:
            f, row = raw[pos], bytearray(raw[pos + 1:pos + 1 + rb])
            if f > 4 or len(row) != rb:
                raise ValueError("scanlines")
            pos += 1 + rb
            for i in range(rb):
                a, b, c = (row[i - bpp], prev[i], prev[i - bpp]) if i >= bpp else (0, prev[i], 0)
                p = a + b - c
                paeth = min((abs(p - a), 0, a), (abs(p - b), 1, b), (abs(p - c), 2, c))[2]
                row[i] = (row[i] + (0, a, b, (a + b) // 2, paeth)[f]) & 255
            prev = row
            whole = int.from_bytes(row, "big")
            for k, x in enumerate(xs):
                s = [(whole >> (rb * 8 - (k * n + c + 1) * bd)) & ((1 << bd) - 1) for c in range(n)]
                if ct == 3:
                    i = s[0]
                    v = [q * 257 for q in plte[i * 3:i * 3 + 3]] + [trns[i] * 257 if i < len(trns) else 65535]
                    if len(v) != 4:
                        raise ValueError("palette index")
                else:
                    v = [q * scale for q in s]
                    v = (v if ct in (2, 6) else [v[0]] * 3 + v[1:]) + ([] if ct in (4, 6) else [0 if s == key else 65535])
                out[y * w + x] = tuple(v)
    if pos != len(raw):
        raise ValueError("extra scanline data")
    # Display it as the eXIf orientation says
    swap, flip_x, flip_y = turned > 4, turned in (2, 3, 7, 8), turned in (3, 4, 6, 7)
    dw, dh = (h, w) if swap else (w, h)
    shown = []
    for y in range(dh):
        for x in range(dw):
            sx, sy = (y, x) if swap else (x, y)
            shown.append(out[(h - 1 - sy if flip_y else sy) * w + (w - 1 - sx if flip_x else sx)])
    return dw, dh, shown


def compare(before, after, strict):
    try:
        got = decode(after)
    except Exception as e:
        return "does not decode: %s" % e
    if before[:2] != got[:2]:
        return "size changed"
    for a, b in zip(before[2], got[2]):
        if a != b and (strict or a[3] or b[3]):
            return "pixel changed: %s -> %s" % (a, b)
    return None


def broken_animation(interlaced):
    """An APNG whose fdAT sequence number is wrong. ECT cannot parse it as an
    animation, so the frames must be copied and stay in the format of IHDR."""
    still = make(6, 8, interlaced, 0)
    ihdr, idat = still[8:33], still[33:-12]
    fctl = lambda seq: chunk(b"fcTL", struct.pack(">IIIIIHHBB", seq, 41, 37, 0, 0, 1, 10, 0, 0))
    return (still[:8] + ihdr + chunk(b"acTL", struct.pack(">II", 2, 0)) + fctl(0) + idat +
            fctl(1) + chunk(b"fdAT", struct.pack(">I", 9) + idat[8:-4]) + still[-12:])


def animation_chunks(data):
    """IHDR and the animation chunks, which must survive unchanged."""
    at, out = 8, []
    while at < len(data):
        size, kind = struct.unpack(">I4s", data[at:at + 8])
        if kind in (b"IHDR", b"acTL", b"fcTL", b"fdAT"):
            out.append(data[at:at + 12 + size])
        at += 12 + size
    return out


def color_type(data):
    return data[25]


def all_fixtures():
    """{file name: (PNG, decoded)}"""
    pngs = {}
    for ct, bd in FORMATS:
        for interlaced in (0, 1):
            for trns in (0, 1) if ct in (0, 2, 3) else (0,):
                name = "c%d-b%02d%s%s" % (ct, bd, "-adam7" * interlaced, "-trns" * trns)
                pngs[name] = make(ct, bd, interlaced, trns)
    pngs.update(special())
    for interlaced in (0, 1):
        pngs["broken-apng" + "-adam7" * interlaced] = broken_animation(interlaced)
    return {name + ".png": (data, decode(data)) for name, data in pngs.items()}


def check(name, original, pixels, data, opts):
    """Returns what is wrong with an optimized file, or None."""
    if "tagged" in name and opts[-1] == "-strip":
        pixels = decode(original, turn=False)  # the orientation is removed like other metadata
    problem = compare(pixels, data, "--strict" in opts)
    if problem:
        return problem
    if "apng" in name and animation_chunks(data) != animation_chunks(original):
        return "animation chunks changed"
    if "icc" in name and "-strip" not in opts:
        gray = [png[25] in (0, 4) for png in (original, data)]  # the color type
        if b"iCCP" not in data or gray[0] != gray[1]:
            return "color profile lost"
    if name.startswith("one-color") and "--reuse" not in opts and len(data) > 150:
        return "is too large with %d bytes" % len(data)
    return None


def test(args):
    """Runs ECT with one set of options. Returns the problems and the sizes."""
    ect, opts, fixtures = args
    with tempfile.TemporaryDirectory() as work:
        for name, (data, _) in fixtures.items():
            with open(os.path.join(work, name), "wb") as f:
                f.write(data)
        run = subprocess.run([ect] + opts + ["-quiet", work], capture_output=True, text=True)
        problems = [] if run.returncode == 0 else ["exit code %d %s" % (run.returncode, run.stderr.strip()[:300])]
        after = 0
        for name, (original, pixels) in fixtures.items():
            with open(os.path.join(work, name), "rb") as f:
                data = f.read()
            after += len(data)
            problem = check(name, original, pixels, data, opts)
            if problem:
                problems.append("%s %s" % (name, problem))
    return problems, sum(len(d) for d, _ in fixtures.values()), after


def main():
    if len(sys.argv) != 2 or not os.access(sys.argv[1], os.X_OK):
        sys.exit(__doc__)
    fixtures = all_fixtures()
    fail = 0
    with concurrent.futures.ProcessPoolExecutor(int(os.environ.get("JOBS", 4))) as pool:
        for opts, (problems, before, after) in zip(OPTIONS, pool.map(test, [(sys.argv[1], o, fixtures) for o in OPTIONS])):
            print("%s %-32s %d files, %d -> %d bytes" % ("FAIL" if problems else "ok  ", " ".join(opts),
                                                         len(fixtures), before, after), flush=True)
            for p in problems[:8]:
                print("       " + p, flush=True)
            fail += len(problems)
    sys.exit(1 if fail else 0)


if __name__ == "__main__":
    main()
