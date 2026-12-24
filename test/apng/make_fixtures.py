#!/usr/bin/env python3
"""Writes the APNG test files, one for each case that the optimizer has to handle.

This shares no code with ECT or compare_apng.py. All rows have filter type 0, and
each frame is a single IDAT or fdAT chunk.

    usage: make_fixtures.py <output-directory>
"""
import os, struct, sys, zlib, random

SIG = b'\x89PNG\r\n\x1a\n'


def chunk(typ, data):
    t = typ.encode('latin1')
    return struct.pack('>I', len(data)) + t + data + struct.pack('>I', zlib.crc32(t + data) & 0xffffffff)


def raw_to_idat(rows):
    """rows: list of bytes, one per scanline, already in the target sample format."""
    return zlib.compress(b''.join(b'\0' + r for r in rows), 9)


def rgba_rows(pix, w, h, ct, bd):
    """pix: flat RGBA8 bytes -> scanlines in color type ct / bit depth bd."""
    rows = []
    for y in range(h):
        line = bytearray()
        for x in range(w):
            r, g, b, a = pix[(y * w + x) * 4:(y * w + x) * 4 + 4]
            if ct == 6 and bd == 8:
                line += bytes((r, g, b, a))
            elif ct == 6 and bd == 16:
                line += struct.pack('>HHHH', r * 257, g * 257, b * 257, a * 257)
            elif ct == 2:
                line += bytes((r, g, b))
            elif ct == 0:
                line += bytes((r,))
            elif ct == 4:
                line += bytes((r, a))
            else:
                raise ValueError(ct)
        rows.append(bytes(line))
    return rows


def pal_rows(idx, w, h):
    return [bytes(idx[y * w:(y + 1) * w]) for y in range(h)]


class Builder:
    def __init__(self, w, h, ct=6, bd=8, interlace=0, plays=0, plte=None, trns=None):
        self.w, self.h, self.ct, self.bd, self.il = w, h, ct, bd, interlace
        self.plays = plays
        self.plte, self.trns = plte, trns
        self.frames = []       # (x,y,w,h,idat,dn,dd,dispose,blend)
        self.still = None      # separate default image (hidden)
        self.extra = []        # (location, chunk bytes)

    def add(self, x, y, w, h, idat, dn=1, dd=10, dispose=0, blend=0):
        self.frames.append((x, y, w, h, idat, dn, dd, dispose, blend))

    def build(self, path):
        out = bytearray(SIG)
        out += chunk('IHDR', struct.pack('>IIBBBBB', self.w, self.h, self.bd, self.ct, 0, 0, self.il))
        out += chunk('acTL', struct.pack('>II', len(self.frames), self.plays))
        for loc, c in self.extra:
            if loc == 0:
                out += c
        if self.plte is not None:
            out += chunk('PLTE', self.plte)
        if self.trns is not None:
            out += chunk('tRNS', self.trns)
        for loc, c in self.extra:
            if loc == 1:
                out += c
        seq = 0
        if self.still is not None:
            out += chunk('IDAT', self.still)
        for i, (x, y, w, h, idat, dn, dd, dispose, blend) in enumerate(self.frames):
            out += chunk('fcTL', struct.pack('>IIIIIHHBB', seq, w, h, x, y, dn, dd, dispose, blend))
            seq += 1
            if i == 0 and self.still is None:
                out += chunk('IDAT', idat)
            else:
                out += chunk('fdAT', struct.pack('>I', seq) + idat)
                seq += 1
        for loc, c in self.extra:
            if loc == 2:
                out += c
        out += chunk('IEND', b'')
        open(path, 'wb').write(bytes(out))


def solid(w, h, rgba):
    return bytes(rgba) * (w * h)


def gradient(w, h, seed, alpha=255):
    random.seed(seed)
    p = bytearray()
    for y in range(h):
        for x in range(w):
            p += bytes(((x * 3 + seed * 7) % 256, (y * 5 + seed * 11) % 256,
                        (x + y + seed) % 256, alpha))
    return bytes(p)


def paste(base, w, h, sub, sw, sh, x, y):
    b = bytearray(base)
    for r in range(sh):
        o = ((y + r) * w + x) * 4
        b[o:o + sw * 4] = sub[r * sw * 4:(r + 1) * sw * 4]
    return bytes(b)


def enc(pix, w, h, ct=6, bd=8):
    return raw_to_idat(rgba_rows(pix, w, h, ct, bd))


ADAM7 = [(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4),
         (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2)]


def adam7_idat(pix, w, h):
    """Adam7-interlaced RGBA8 scanlines, filter 0 throughout."""
    data = bytearray()
    for xs, ys, xstep, ystep in ADAM7:
        pw = (w - xs + xstep - 1) // xstep
        ph = (h - ys + ystep - 1) // ystep
        if pw <= 0 or ph <= 0:
            continue
        for py in range(ph):
            data.append(0)
            y = ys + py * ystep
            for px in range(pw):
                x = xs + px * xstep
                data += pix[(y * w + x) * 4:(y * w + x) * 4 + 4]
    return zlib.compress(bytes(data), 9)


def main(outdir):
    os.makedirs(outdir, exist_ok=True)
    W = H = 64

    # 1. Four full-canvas frames, SOURCE / DISPOSE_NONE.
    b = Builder(W, H)
    for i in range(4):
        b.add(0, 0, W, H, enc(gradient(W, H, i), W, H))
    b.build(f'{outdir}/basic.png')

    # 2. A small opaque sprite moving over a static background.
    bg = gradient(W, H, 0)
    b = Builder(W, H)
    b.add(0, 0, W, H, enc(bg, W, H))
    for i in range(1, 6):
        sp = solid(8, 8, (255, 0, 0, 255))
        cur = paste(bg, W, H, sp, 8, 8, i * 6, i * 4)
        b.add(0, 0, W, H, enc(cur, W, H))       # full-canvas SOURCE
    b.build(f'{outdir}/sprite.png')

    # 3. DISPOSE_BACKGROUND: a sprite that clears itself each frame.
    b = Builder(W, H)
    blank = solid(W, H, (0, 0, 0, 0))
    b.add(0, 0, W, H, enc(blank, W, H), dispose=1)
    for i in range(1, 5):
        sp = solid(10, 10, (0, 255, 0, 255))
        b.add(i * 5, i * 5, 10, 10, enc(sp, 10, 10), dispose=1, blend=0)
    b.build(f'{outdir}/dispose_bg.png')

    # 4. DISPOSE_PREVIOUS over a fixed background.
    b = Builder(W, H)
    b.add(0, 0, W, H, enc(bg, W, H))
    for i in range(1, 5):
        sp = solid(12, 12, (0, 0, 255, 255))
        b.add(i * 4, 20, 12, 12, enc(sp, 12, 12), dispose=2)
    b.build(f'{outdir}/dispose_prev.png')

    # 5. Default image is not part of the animation.
    b = Builder(W, H)
    b.still = enc(gradient(W, H, 99), W, H)
    for i in range(3):
        b.add(0, 0, W, H, enc(gradient(W, H, i), W, H))
    b.build(f'{outdir}/hidden_still.png')

    # 6. Duplicate consecutive frames: should be merged and their delays added.
    b = Builder(W, H)
    f0, f1 = gradient(W, H, 1), gradient(W, H, 2)
    for pix, dn in ((f0, 5), (f0, 7), (f0, 3), (f1, 4), (f1, 6)):
        b.add(0, 0, W, H, enc(pix, W, H), dn=dn, dd=100)
    b.build(f'{outdir}/dupframes.png')

    # 7. OVER with partial alpha: decoders round differently, so frames must be kept.
    b = Builder(W, H)
    b.add(0, 0, W, H, enc(gradient(W, H, 3), W, H))
    b.add(0, 0, W, H, enc(gradient(W, H, 4, alpha=128), W, H), blend=1)
    b.build(f'{outdir}/partial_over.png')

    # 8. 16 bit per channel.
    b = Builder(W, H, bd=16)
    for i in range(3):
        b.add(0, 0, W, H, enc(gradient(W, H, i), W, H, 6, 16))
    b.build(f'{outdir}/bit16.png')

    # 9. Palette with a tRNS entry.
    pal = b''.join(bytes((i * 8 % 256, i * 5 % 256, i * 3 % 256)) for i in range(16))
    b = Builder(W, H, ct=3, bd=8, plte=pal, trns=bytes([0, 255] + [255] * 14))
    for i in range(4):
        idx = bytes(((x + y + i * 3) % 16) for y in range(H) for x in range(W))
        b.add(0, 0, W, H, raw_to_idat(pal_rows(idx, W, H)))
    b.build(f'{outdir}/palette.png')

    # 10. Grayscale with a tRNS color key.
    b = Builder(W, H, ct=0, bd=8, trns=struct.pack('>H', 0))
    for i in range(3):
        b.add(0, 0, W, H, enc(gradient(W, H, i), W, H, 0, 8))
    b.build(f'{outdir}/grey_key.png')

    # 11. Single frame animation.
    b = Builder(W, H, plays=3)
    b.add(0, 0, W, H, enc(gradient(W, H, 7), W, H))
    b.build(f'{outdir}/single.png')

    # 12. Every frame identical.
    b = Builder(W, H)
    same = gradient(W, H, 5)
    for i in range(6):
        b.add(0, 0, W, H, enc(same, W, H), dn=1, dd=10)
    b.build(f'{outdir}/allsame.png')

    # 13. Delay denominators that do not divide, and delay_den == 0 (means 100).
    b = Builder(W, H)
    b.add(0, 0, W, H, enc(gradient(W, H, 1), W, H), dn=1, dd=3)
    b.add(0, 0, W, H, enc(gradient(W, H, 1), W, H), dn=1, dd=7)
    b.add(0, 0, W, H, enc(gradient(W, H, 2), W, H), dn=17, dd=0)
    b.add(0, 0, W, H, enc(gradient(W, H, 2), W, H), dn=65535, dd=65535)
    b.build(f'{outdir}/delays.png')

    # 14. Ancillary chunks in all three locations.
    b = Builder(W, H)
    b.extra = [(0, chunk('tEXt', b'Author\0somebody with a reasonably long value here')),
               (1, chunk('tEXt', b'Comment\0between PLTE and IDAT')),
               (2, chunk('tEXt', b'Note\0after IDAT'))]
    for i in range(3):
        b.add(0, 0, W, H, enc(gradient(W, H, i), W, H))
    b.build(f'{outdir}/ancillary.png')

    # 14b. Ancillary chunks that get smaller: a long tEXt that should become zTXt,
    # and a badly compressed zTXt.
    long_text = (b'Description\0' + (b'the quick brown fox jumps over the lazy dog. ' * 40))
    poor = zlib.compressobj(1)
    body = (b'ICC-ish profile payload ' * 200)
    ztxt = b'Comment\0\0' + poor.compress(body) + poor.flush()
    b = Builder(W, H)
    b.extra = [(0, chunk('tEXt', long_text)), (1, chunk('zTXt', ztxt))]
    for i in range(3):
        b.add(0, 0, W, H, enc(gradient(W, H, i), W, H))
    b.build(f'{outdir}/ancillary_big.png')

    # 15. Interlaced (Adam7).
    b = Builder(W, H, interlace=1)
    for i in range(3):
        b.add(0, 0, W, H, adam7_idat(gradient(W, H, i), W, H))
    b.build(f'{outdir}/interlaced.png')

    # 15a. Interlaced, with one color for each pass, so that the data gets larger without
    # interlacing. Partial alpha makes ECT keep the frames.
    b = Builder(W, H, interlace=1)
    rnd = random.Random(15)
    for i in range(3):
        pix = bytearray(W * H * 4)
        for xs, ys, xstep, ystep in ADAM7:
            color = bytes(rnd.randrange(256) for _ in range(4))
            for y in range(ys, H, ystep):
                for x in range(xs, W, xstep):
                    pix[(y * W + x) * 4:(y * W + x) * 4 + 4] = color
        b.add(0, 0, W, H, adam7_idat(pix, W, H), blend=1 if i else 0)
    b.extra = [(0, chunk('tEXt', b'Comment\0' + b'compress me ' * 200))]
    b.build(f'{outdir}/interlaced_flat.png')

    # 15b. Delays that cannot be merged without overflowing 16 bits.
    b = Builder(W, H)
    same = gradient(W, H, 8)
    b.add(0, 0, W, H, enc(same, W, H), dn=65535, dd=1)
    b.add(0, 0, W, H, enc(same, W, H), dn=65535, dd=1)
    b.add(0, 0, W, H, enc(same, W, H), dn=65535, dd=1)
    b.build(f'{outdir}/bigdelay.png')

    # 15c. An sRGB ICC profile: should be replaced by an sRGB chunk without any
    # effect on the animation.
    srgb = None
    for cand in ('/System/Library/ColorSync/Profiles/sRGB Profile.icc',
                 '/usr/share/color/icc/sRGB.icc'):
        if os.path.exists(cand):
            srgb = open(cand, 'rb').read()
            break
    if srgb:
        b = Builder(W, H)
        b.extra = [(0, chunk('iCCP', b'icc\0\0' + zlib.compress(srgb, 9)))]
        for i in range(3):
            b.add(0, 0, W, H, enc(gradient(W, H, i), W, H))
        b.build(f'{outdir}/iccp_srgb.png')

    # 16. 1x1 canvas.
    b = Builder(1, 1)
    for i in range(3):
        b.add(0, 0, 1, 1, enc(bytes((i * 80, 0, 0, 255)), 1, 1))
    b.build(f'{outdir}/tiny.png')

    # 17. Frames that make pixels transparent, which OVER cannot do.
    b = Builder(W, H)
    b.add(0, 0, W, H, enc(solid(W, H, (10, 200, 30, 255)), W, H))
    half = bytearray(solid(W, H, (10, 200, 30, 255)))
    for i in range(0, W * H // 2):
        half[i * 4 + 3] = 0
    b.add(0, 0, W, H, enc(bytes(half), W, H))
    b.add(0, 0, W, H, enc(solid(W, H, (10, 200, 30, 255)), W, H))
    b.build(f'{outdir}/erase.png')

    # 18. Truecolor without alpha.
    b = Builder(W, H, ct=2)
    for i in range(4):
        b.add(0, 0, W, H, enc(gradient(W, H, i), W, H, 2, 8))
    b.build(f'{outdir}/rgb.png')

    print('wrote', len(os.listdir(outdir)), 'files to', outdir)


if __name__ == '__main__':
    main(sys.argv[1])
