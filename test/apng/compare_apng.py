#!/usr/bin/env python3
"""Independent APNG compositor, used to check the optimizer's output.

Decodes an APNG the way a viewer must and compares the (canvas, delay) display
sequence of two files. It shares no code with the C++ implementation under
test, which is the point: the optimizer verifies its own work internally with
its own parser, and that cannot catch a bug living in the parser.

Runs of frames displaying an unchanged canvas are merged, with their delays
summed, before comparing -- so dropping a redundant frame reads as equal rather
than as a difference, which is exactly what the optimizer is allowed to do.

By default the RGB of fully transparent pixels is ignored, since it is not
observable and the optimizer is free to rewrite it. --strict-rgb compares it
too, which is what ECT's own --strict promises to preserve.

    usage: compare_apng.py <original.png> <optimized.png> [--strict-rgb]

Exit 0 if the animations are indistinguishable, 1 otherwise.
"""
import struct, sys, io, zlib
from PIL import Image

DISPOSE_NONE, DISPOSE_BACKGROUND, DISPOSE_PREVIOUS = 0, 1, 2
BLEND_SOURCE, BLEND_OVER = 0, 1


def chunks(b):
    if b[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError('not a PNG')
    i = 8
    while i + 8 <= len(b):
        ln = struct.unpack('>I', b[i:i + 4])[0]
        typ = b[i + 4:i + 8]
        if i + 12 + ln > len(b):
            raise ValueError('truncated chunk')
        data = b[i + 8:i + 8 + ln]
        want = zlib.crc32(typ + data) & 0xffffffff
        got = struct.unpack('>I', b[i + 8 + ln:i + 12 + ln])[0]
        if want != got:
            raise ValueError('bad CRC on %s' % typ.decode('latin1'))
        yield typ.decode('latin1'), data
        i += 12 + ln


def build_chunk(typ, data):
    t = typ.encode('latin1')
    return struct.pack('>I', len(data)) + t + data + struct.pack('>I', zlib.crc32(t + data) & 0xffffffff)


class Frame:
    __slots__ = ('w', 'h', 'x', 'y', 'dn', 'dd', 'dispose', 'blend', 'data')


def parse(path):
    b = open(path, 'rb').read()
    ihdr = None
    plte = trns = None
    num_plays = 0
    frames = []
    idat = []
    seen_idat = False
    default_in_anim = False
    cur = None
    seqs = []
    for typ, data in chunks(b):
        if typ == 'IHDR':
            ihdr = data
        elif typ == 'PLTE':
            plte = data
        elif typ == 'tRNS':
            trns = data
        elif typ == 'acTL':
            _, num_plays = struct.unpack('>II', data)
        elif typ == 'fcTL':
            seq, fw, fh, fx, fy, dn, dd, do, bo = struct.unpack('>IIIIIHHBB', data)
            seqs.append(seq)
            f = Frame()
            f.w, f.h, f.x, f.y = fw, fh, fx, fy
            f.dn, f.dd = dn, (dd if dd else 100)
            f.dispose, f.blend = do, bo
            f.data = []
            if not seen_idat:
                default_in_anim = True
            frames.append(f)
            cur = f
        elif typ == 'fdAT':
            seqs.append(struct.unpack('>I', data[:4])[0])
            if cur is None:
                raise ValueError('fdAT before any fcTL')
            cur.data.append(data[4:])
        elif typ == 'IDAT':
            seen_idat = True
            idat.append(data)
            if default_in_anim and cur is not None and not cur.data:
                cur.data = idat  # frame 0 shares the default image
    if seqs != list(range(len(seqs))):
        raise ValueError('sequence numbers not 0..n-1 in order: %r' % seqs[:10])
    return ihdr, plte, trns, frames, num_plays, default_in_anim, b''.join(idat)


def decode_sub(ihdr, plte, trns, w, h, data):
    """Decode one frame's data stream as a standalone PNG of size w*h."""
    hdr = struct.pack('>II', w, h) + ihdr[8:]
    png = b'\x89PNG\r\n\x1a\n' + build_chunk('IHDR', hdr)
    if plte is not None:
        png += build_chunk('PLTE', plte)
    if trns is not None:
        png += build_chunk('tRNS', trns)
    png += build_chunk('IDAT', b''.join(data)) + build_chunk('IEND', b'')
    return Image.open(io.BytesIO(png)).convert('RGBA').tobytes()


def over(dst, src, cw, x, y, w, h):
    """APNG OVER composite of a w*h RGBA sub-image at (x,y) onto dst."""
    for row in range(h):
        do = ((y + row) * cw + x) * 4
        so = row * w * 4
        for col in range(w):
            d, s = do + col * 4, so + col * 4
            sa = src[s + 3]
            if sa == 255:
                dst[d:d + 4] = src[s:s + 4]
            elif sa == 0:
                pass
            else:
                da = dst[d + 3]
                if da == 0:
                    dst[d:d + 4] = src[s:s + 4]
                else:
                    oa = sa + da * (255 - sa) // 255
                    for c in range(3):
                        dst[d + c] = (src[s + c] * sa + dst[d + c] * da * (255 - sa) // 255) // oa
                    dst[d + 3] = oa


def source(dst, src, cw, x, y, w, h):
    for row in range(h):
        do = ((y + row) * cw + x) * 4
        so = row * w * 4
        dst[do:do + w * 4] = src[so:so + w * 4]


def display_sequence(path):
    """Returns (list of (canvas_bytes, delay_num, delay_den), num_plays, w, h)."""
    ihdr, plte, trns, frames, plays, default_in_anim, idat = parse(path)
    cw, ch = struct.unpack('>II', ihdr[:8])
    canvas = bytearray(cw * ch * 4)
    out = []
    for i, f in enumerate(frames):
        sub = decode_sub(ihdr, plte, trns, f.w, f.h, f.data)
        saved = bytes(canvas) if f.dispose == DISPOSE_PREVIOUS else None
        if f.blend == BLEND_OVER and not (i == 0 and default_in_anim):
            over(canvas, sub, cw, f.x, f.y, f.w, f.h)
        else:
            source(canvas, sub, cw, f.x, f.y, f.w, f.h)
        out.append((bytes(canvas), f.dn, f.dd))
        if f.dispose == DISPOSE_BACKGROUND or (i == 0 and f.dispose == DISPOSE_PREVIOUS):
            for row in range(f.h):
                o = ((f.y + row) * cw + f.x) * 4
                canvas[o:o + f.w * 4] = b'\0' * (f.w * 4)
        elif f.dispose == DISPOSE_PREVIOUS:
            canvas = bytearray(saved)
    return out, plays, cw, ch


def canonical(seq, strict_rgb):
    """Merge consecutive identical canvases, summing delays; drop invisible RGB."""
    norm = []
    for canvas, dn, dd in seq:
        if not strict_rgb:
            c = bytearray(canvas)
            for i in range(3, len(c), 4):
                if c[i] == 0:
                    c[i - 3:i] = b'\0\0\0'
            canvas = bytes(c)
        if norm and norm[-1][0] == canvas:
            pn, pd = norm[-1][1], norm[-1][2]
            n, d = pn * dd + dn * pd, pd * dd
            g = 1
            a, b = n, d
            while b:
                a, b = b, a % b
            g = a or 1
            norm[-1] = (canvas, n // g, d // g)
        else:
            g, a, b = 1, dn, dd
            while b:
                a, b = b, a % b
            g = a or 1
            norm.append((canvas, dn // g, dd // g))
    return norm


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    strict = '--strict-rgb' in sys.argv
    if len(args) != 2:
        print(__doc__.strip())
        return 2
    a, b = args[0], args[1]
    try:
        sa, pa, wa, ha = display_sequence(a)
    except Exception as e:
        print('UNREADABLE %s: %s' % (a, e))
        return 1
    try:
        sb, pb, wb, hb = display_sequence(b)
    except Exception as e:
        print('UNREADABLE %s: %s' % (b, e))
        return 1
    errs = []
    if (wa, ha) != (wb, hb):
        errs.append('canvas size %dx%d vs %dx%d' % (wa, ha, wb, hb))
    if pa != pb:
        errs.append('num_plays %d vs %d' % (pa, pb))
    ca, cb = canonical(sa, strict), canonical(sb, strict)
    if len(ca) != len(cb):
        errs.append('display steps %d vs %d (raw frames %d vs %d)' % (len(ca), len(cb), len(sa), len(sb)))
    for i, (x, y) in enumerate(zip(ca, cb)):
        if x[0] != y[0]:
            n = sum(1 for j in range(0, len(x[0]), 4) if x[0][j:j + 4] != y[0][j:j + 4])
            errs.append('step %d: %d/%d pixels differ' % (i, n, wa * ha))
        if x[1] * y[2] != y[1] * x[2]:
            errs.append('step %d: delay %d/%d vs %d/%d' % (i, x[1], x[2], y[1], y[2]))
        if len(errs) > 6:
            break
    if errs:
        print('MISMATCH %s vs %s' % (a, b))
        for e in errs[:8]:
            print('  ' + e)
        return 1
    print('OK %s == %s (%d display steps, %d/%d raw frames)' % (a, b, len(ca), len(sa), len(sb)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
