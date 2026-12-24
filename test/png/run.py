#!/usr/bin/env python3
"""Still-PNG test: optimize hand-made images and compare the pixels before and after.

    usage: run.py <path-to-ect>

The encoder and decoder here use only the standard library, so they share no
code with ECT. Each option set runs over every colour type, bit depth and
interlacing the format allows. A run fails if ECT exits non-zero, writes a file
that does not decode, changes a visible pixel, or -- with --strict -- changes
the RGB of a fully transparent one.
"""
import os, random, struct, subprocess, sys, tempfile, zlib

OPTIONS = [
    ["-1"], ["-2"], ["-3"], ["-9"], ["-1", "-strip"], ["-3", "--strict"], ["-3", "-strip"],
    ["-3", "--reuse"], ["-3", "--allfilters"], ["-3", "--pal_sort=5"],
    ["-3", "--extreme=2"], ["-9", "--extreme=3"], ["-3", "--strict", "--extreme=2"],
    ["-3", "--allfilters", "--extreme=2"], ["-3", "--allfilters", "--extreme"],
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
    colours = 1 << bd if ct == 3 else 0
    px = {}
    for y in range(h):
        for x in range(w):
            v = [((x * (c + 1) + y * 3) * top // 180 + (rnd.randrange(3) if x > 25 else 0)) & top
                 for c in range(n)]
            if ct in (4, 6):  # fully transparent, opaque and partial alpha
                v[-1] = 0 if x < 12 else top if y < 25 else v[-1]
            px[x, y] = v
    raw = bytearray()
    for xs, ys in passes(w, h, interlaced):
        for y in ys:
            bits = "".join(format(s, "0%db" % bd) for x in xs for s in px[x, y])
            bits += "0" * (-len(bits) % 8)
            raw += b"\0" + int(bits, 2).to_bytes(len(bits) // 8, "big")
    out = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, bd, ct, 0, 0, interlaced))
    if ct == 3:
        out += chunk(b"PLTE", bytes(rnd.randrange(256) for _ in range(colours * 3)))
    if trns:
        out += chunk(b"tRNS", bytes([0, 128]) if ct == 3 else
                     b"".join(struct.pack(">H", s) for s in px[20, 20]))
    return out + chunk(b"IDAT", zlib.compress(bytes(raw), 1)) + chunk(b"IEND", b"")


def decode(data):
    """Returns (w, h, [(r, g, b, a)]) with 16-bit samples; raises if anything is wrong."""
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("signature")
    at, idat, plte, trns, kind = 8, b"", b"", b"", b""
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
    return w, h, out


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


def main():
    if len(sys.argv) != 2 or not os.access(sys.argv[1], os.X_OK):
        sys.exit(__doc__)
    fixtures = {}
    for ct, bd in FORMATS:
        for interlaced in (0, 1):
            for trns in (0, 1) if ct in (0, 2, 3) else (0,):
                name = "c%d-b%02d%s%s.png" % (ct, bd, "-adam7" * interlaced, "-trns" * trns)
                data = make(ct, bd, interlaced, trns)
                fixtures[name] = data, decode(data)
    for interlaced in (0, 1):
        data = broken_animation(interlaced)
        fixtures["broken-apng%s.png" % ("-adam7" * interlaced)] = data, decode(data)
    fail = 0
    for opts in OPTIONS:
        with tempfile.TemporaryDirectory() as work:
            for name, (data, _) in fixtures.items():
                with open(os.path.join(work, name), "wb") as f:
                    f.write(data)
            run = subprocess.run([sys.argv[1]] + opts + ["-quiet", work], capture_output=True, text=True)
            problems = [] if run.returncode == 0 else ["exit code %d %s" % (run.returncode, run.stderr.strip()[:300])]
            after = 0
            for name, (original, pixels) in fixtures.items():
                with open(os.path.join(work, name), "rb") as f:
                    data = f.read()
                after += len(data)
                problem = compare(pixels, data, "--strict" in opts)
                if not problem and "apng" in name and animation_chunks(data) != animation_chunks(original):
                    problem = "animation chunks changed"
                if problem:
                    problems.append("%s %s" % (name, problem))
        print("%s %-32s %d files, %d -> %d bytes" % ("FAIL" if problems else "ok  ", " ".join(opts), len(fixtures),
                                                     sum(len(d) for d, _ in fixtures.values()), after))
        for p in problems[:5]:
            print("       " + p)
        fail += len(problems)
    sys.exit(1 if fail else 0)


main()
