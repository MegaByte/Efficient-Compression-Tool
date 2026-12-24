#!/usr/bin/env python3
"""Tests for ZIP, gzip and JPEG files.

    usage: run.py <path-to-ect> [name...]

Each function below named test_* gets an empty folder, runs ECT in it, and
raises if something is wrong. Names on the command line select tests by
substring. The JPEG tests need Pillow and are skipped without it; everything
else uses only the standard library.
"""
import concurrent.futures, ctypes, gzip, io, os, stat, struct, subprocess, sys, tempfile, traceback, zipfile, zlib

try:
    from PIL import Image, ImageChops
except ImportError:
    Image = None

ECT = None
POSIX = os.name == "posix"


class Skip(Exception):
    pass


def ect(folder, *args, expect=0, limit=None):
    """Runs ECT. |limit| is the biggest file it may write, to imitate a full disk."""
    def restrict():
        import resource, signal
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        resource.setrlimit(resource.RLIMIT_FSIZE, (limit, limit))
    p = subprocess.run([ECT] + list(args), cwd=folder, capture_output=True, text=True, errors="replace",
                       preexec_fn=restrict if limit else None)
    if expect is not None:
        assert p.returncode == expect, "exit code %d, expected %d\n%s%s" % (p.returncode, expect, p.stdout, p.stderr)
    leftovers = [n for n in os.listdir(folder) if ".tmp" in n or n.startswith("tmp")]
    assert not leftovers, "temporary files left: %s" % leftovers
    return p


def write(folder, name, data):
    path = os.path.join(folder, name)
    with open(path, "wb") as f:
        f.write(data)
    return path


def read(path):
    with open(path, "rb") as f:
        return f.read()


def text(n=4000):
    return b" ".join(b"%d %s" % (i * i % 997, b"word" * (i % 3)) for i in range(n))


def png(w=60, h=40, seed=1):
    rows = b"".join(b"\0" + bytes((x * seed + y * c) & 255 for x in range(w) for c in (1, 2, 3)) for y in range(h))
    chunk = lambda k, d: struct.pack(">I", len(d)) + k + d + struct.pack(">I", zlib.crc32(k + d))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(rows, 1)) + chunk(b"IEND", b""))


def make_zip(entries, comment=b"", stream=False):
    """entries: (name, data, method). |stream| writes data descriptors."""
    class Unseekable(io.BytesIO):
        def seekable(self): return False
        def seek(self, *a): raise OSError
        def tell(self): raise OSError
    f = Unseekable() if stream else io.BytesIO()
    with zipfile.ZipFile(f, "w") as z:
        for name, data, method in entries:
            info = zipfile.ZipInfo(name, (2020, 2, 3, 4, 5, 6))
            info.compress_type = method
            info.external_attr = 0o100640 << 16
            z.writestr(info, data, compresslevel=1)
        z.comment = comment
    return f.getvalue()


def contents(data):
    with zipfile.ZipFile(io.BytesIO(data)) as z:
        assert z.testzip() is None
        return {i.filename: z.read(i) for i in z.infolist()}


def raw_entry(name, payload, method=0, flags=0, extra=b"", crc=0, size=None, descriptor=b""):
    """A local record and its directory record (without the offset at the end)."""
    size = len(payload) if size is None else size
    fields = (method, 0, 33, crc, len(payload), size)
    zero = (method, 0, 33, 0, 0, 0) if flags & 8 else fields
    local = struct.pack("<IHHHHHIIIHH", 0x04034b50, 20, flags, *zero, len(name), len(extra)) + name + extra + payload + descriptor
    return local, struct.pack("<IHHHHHHIIIHHHHHI", 0x02014b50, 20, 20, flags, *fields, len(name), len(extra), 0, 0, 0, 0), name + extra


def assemble(records, prefix=b"", relative=False, before_directory=b"", count=None):
    out, directory = bytearray(prefix), b""
    base = len(prefix) if relative else 0
    for local, head, tail in records:
        directory += head + struct.pack("<I", len(out) - base) + tail
        out += local
    out += before_directory
    n = len(records) if count is None else count
    end = struct.pack("<IHHHHIIH", 0x06054b50, 0, 0, n, n, len(directory), len(out) - base, 0)
    return bytes(out) + directory + end


def deflated(name, data):
    c = zlib.compressobj(1, zlib.DEFLATED, -15)
    return raw_entry(name, c.compress(data) + c.flush(), 8, crc=zlib.crc32(data), size=len(data))


# ---- ZIP ----

def test_zip_contents(d):
    entries = [("mimetype", b"application/epub+zip", 0), ("a.txt", text(), 8), ("empty", b"", 8), ("dir/", b"", 0),
               ("dir/stored.txt", text(500), 0), ("p.png", png(), 8), ("q.PNG", png(seed=3), 0)]
    for stream in (False, True):
        original = make_zip(entries, b"comment", stream)
        path = write(d, "a.zip", original)
        ect(d, "-3", "-zip", "a.zip")
        result = read(path)
        assert len(result) < len(original)
        got = contents(result)
        assert list(got) == [e[0] for e in entries], "order changed"
        for name, data, _ in entries:
            if name.lower().endswith(".png"):
                assert len(got[name]) < len(data) and got[name][:8] == data[:8]
            else:
                assert got[name] == data, name
        with zipfile.ZipFile(path) as z:
            assert z.infolist()[0].compress_type == 0 and result[30:38] == b"mimetype"
            assert z.getinfo("a.txt").external_attr == 0o100640 << 16
            assert z.getinfo("a.txt").date_time == (2020, 2, 3, 4, 5, 6)


def test_zip_strict_keeps_metadata(d):
    data = text()
    extra = b"UT\x05\x00\x01" + struct.pack("<I", 1234567890)
    f = io.BytesIO()
    with zipfile.ZipFile(f, "w") as z:
        info = zipfile.ZipInfo("a.txt", (2020, 1, 1, 0, 0, 0))
        info.extra, info.comment, info.compress_type = extra, b"entry comment", 8
        z.writestr(info, data, compresslevel=1)
        z.writestr("p.png", png())
        z.comment = b"archive comment"
    path = write(d, "a.zip", f.getvalue())
    ect(d, "-3", "-zip", "--strict", "a.zip")
    assert len(read(path)) < len(f.getvalue())
    assert contents(read(path)) == contents(f.getvalue())
    with zipfile.ZipFile(path) as z:
        info = z.getinfo("a.txt")
        assert (z.comment, info.comment, info.extra) == (b"archive comment", b"entry comment", extra)


def test_zip_keeps_unicode_name_field(d):
    extra = struct.pack("<HHBI", 0x7075, 8, 1, zlib.crc32(b"x?")) + b"x\xc3\xa9"
    c = zlib.compressobj(1, zlib.DEFLATED, -15)
    payload = c.compress(text()) + c.flush()
    path = write(d, "a.zip", assemble([raw_entry(b"x?", payload, 8, 0, extra, zlib.crc32(text()), len(text()))]))
    ect(d, "-zip", "a.zip")
    with zipfile.ZipFile(path) as z:
        assert z.infolist()[0].extra == extra


def test_zip_encrypted_entries_are_untouched(d):
    secret = os.urandom(500)
    descriptor = struct.pack("<IIII", 0x08074b50, 77, len(secret), 600)
    records = [raw_entry(b"zipcrypto", secret, 8, 9, b"", 77, 600, descriptor),
               raw_entry(b"stored", secret, 0, 1, b"", 99, 488),
               raw_entry(b"aes", secret, 99, 1, struct.pack("<HHHHBH", 0x9901, 7, 2, 0x4541, 3, 8), 0, 900),
               deflated(b"plain.txt", text())]
    path = write(d, "a.zip", assemble(records))
    ect(d, "-zip", "a.zip")
    result = read(path)
    for local, head, tail in records[:3]:
        assert local in result and head in result, "encrypted entry changed"
    assert len(result) < len(assemble(records))
    with zipfile.ZipFile(path) as z:
        assert z.read("plain.txt") == text()


def test_zip_more_entries_than_the_count(d):
    records = [raw_entry(b"%x" % i, b"") for i in range(65600)]
    original = assemble(records + [], count=0xFFFF)
    path = write(d, "a.zip", original)
    ect(d, "-zip", "a.zip")
    assert read(path) == original


def test_zip_prefix(d):
    stub = b"#!stub PK\x03\x04 PK\x05\x06 looks like an archive" + b"\0" * 100
    for relative in (False, True):
        path = write(d, "a.zip", assemble([deflated(b"a.txt", text()), deflated(b"b.txt", text(900))], stub, relative))
        before = len(read(path))
        ect(d, "-zip", "a.zip")
        result = read(path)
        assert result.startswith(stub) and len(result) < before
        assert contents(result) == {"a.txt": text(), "b.txt": text(900)}


def test_zip_malformed(d):
    good = assemble([deflated(b"a.txt", text()), deflated(b"b.txt", text(900))])
    end = len(good) - 22
    directory = struct.unpack("<I", good[-6:-2])[0]
    bad = {"empty": b"", "short": b"PK\x03\x04", "truncated": good[:end - 10], "cut": good[:len(good) // 2]}
    # a name that runs past the directory, a wrong offset, a wrong local size
    bad["name"] = good[:directory + 28] + b"\xff\xff" + good[directory + 30:]
    bad["offset"] = good[:directory + 42] + b"\x07" + good[directory + 43:]
    bad["overlap"] = good[:directory + 51 + 42] + b"\0\0\0\0" + good[directory + 51 + 46:]
    for name, data in bad.items():
        path = write(d, name + ".zip", data)
        p = ect(d, "-zip", name + ".zip", expect=None)
        assert p.returncode == 1, "%s: exit code %d" % (name, p.returncode)
        assert read(path) == data, name
    # A valid archive without entries is fine.
    write(d, "none.zip", assemble([]))
    ect(d, "-zip", "none.zip")


def test_zip_keeps_wrong_crc(d):
    local, head, tail = raw_entry(b"a.png", png(), crc=12345)
    path = write(d, "a.zip", assemble([(local, head, tail), deflated(b"b.txt", text())]))
    ect(d, "-zip", "a.zip")
    with zipfile.ZipFile(path) as z:
        assert z.getinfo("a.png").CRC == 12345


def test_zip_signed(d):
    image = png()
    path = write(d, "a.jar", make_zip([("META-INF/MANIFEST.MF", text(100), 8), ("META-INF/CERT.SF", text(100), 8), ("p.png", image, 8)]))
    ect(d, "-zip", "a.jar")
    assert contents(read(path))["p.png"] == image
    apk = assemble([deflated(b"a.txt", text())], before_directory=b"\0" * 100 + b"APK Sig Block 42")
    path = write(d, "a.apk", apk)
    ect(d, "-zip", "a.apk")
    assert read(path) == apk
    ect(d, "-zip", "-strip", "a.apk")
    assert len(read(path)) < len(apk) and contents(read(path)) == {"a.txt": text()}


def test_zip_nested_and_threads(d):
    inner = make_zip([("t%d.txt" % i, text(300 + i), 8) for i in range(6)] + [("i.png", png(), 0)])
    original = make_zip([("inner.zip", inner, 0), ("other.jar", inner, 8)] + [("%d.png" % i, png(seed=i + 1), 8) for i in range(8)])
    results = []
    for threads in ("--mt-file=1", "--mt-file=3", "-2"):
        path = write(d, "a.zip", original)
        ect(d, "-2", "-zip", threads, "a.zip")
        results.append(read(path))
    assert results[0] == results[1] == results[2], "result depends on the number of threads"
    got = contents(results[0])
    assert len(got["inner.zip"]) < len(inner)
    assert contents(got["inner.zip"])["t3.txt"] == text(303)


def test_zip_create_and_add(d):
    os.makedirs(os.path.join(d, "f", "sub", "nothing"))
    write(d, "f/run.sh", text(200))
    write(d, "f/sub/p.png", png())
    write(d, "f/empty", b"")
    write(d, "f/sub/h\u00e9.txt" if POSIX else "f/sub/h.txt", text(90))
    os.chmod(os.path.join(d, "f", "run.sh"), 0o755)
    ect(d, "-zip", "f")
    path = os.path.join(d, "f.zip")
    got = contents(read(path))
    assert set(got) == {"f/run.sh", "f/sub/p.png", "f/empty", "f/sub/h\u00e9.txt" if POSIX else "f/sub/h.txt", "f/sub/nothing/"}, got.keys()
    assert got["f/run.sh"] == text(200)
    if POSIX:
        with zipfile.ZipFile(path) as z:
            assert stat.S_IMODE(z.getinfo("f/run.sh").external_attr >> 16) == 0o755
    ect(d, "-zip", "f", expect=1)  # never overwrites
    write(d, "more.txt", text(70))
    ect(d, "-zip", "f.zip", "more.txt")
    now = contents(read(path))
    assert now["more.txt"] == text(70) and {k: now[k] for k in got} == got
    ect(d, "-zip", "f.zip", "more.txt", expect=1)  # already present
    assert contents(read(path)) == now


def test_unreadable_folder(d):
    if not POSIX or os.geteuid() == 0:
        raise Skip("needs an ordinary POSIX user")
    os.makedirs(os.path.join(d, "f", "secret"))
    path = write(d, "f/p.png", png())
    os.chmod(os.path.join(d, "f", "secret"), 0)
    try:
        ect(d, "-recurse", "f", expect=None)
        assert len(read(path)) < len(png())
    finally:
        os.chmod(os.path.join(d, "f", "secret"), 0o700)


# ---- gzip ----

def member(data, flags=0, mtime=0, os_byte=3, extra=b""):
    c = zlib.compressobj(1, zlib.DEFLATED, -15)
    return (struct.pack("<BBBBIBB", 31, 139, 8, flags, mtime, 0, os_byte) + extra + c.compress(data) + c.flush() +
            struct.pack("<II", zlib.crc32(data), len(data)))


def test_gzip_header(d):
    data = text()
    path = write(d, "a.gz", member(data, 8, 0, 255, b"name.txt\0"))
    ect(d, "-gzip", "a.gz")
    result = read(path)
    assert gzip.decompress(result) == data and len(result) < len(member(data))
    assert result[:10] == struct.pack("<BBBBIBB", 31, 139, 8, 8, 0, 2, 255), "header changed"
    assert result[10:19] == b"name.txt\0"
    path = write(d, "b.gz", member(data, 0, 1234567890))
    ect(d, "-gzip", "b.gz")
    assert struct.unpack("<I", read(path)[4:8])[0] == 1234567890 and read(path)[3] == 0


def test_gzip_members_and_tail(d):
    data = text()
    path = write(d, "a.gz", member(data) + member(b"more") + member(b"") + b"\0" * 512)
    ect(d, "-gzip", "a.gz")
    assert gzip.decompress(read(path)) == data + b"more"
    for name, bad in {"tail": member(data) + b"tail", "cut": member(data)[:-9], "crc": member(data)[:-8] + b"\0" * 8,
                      "head": b"\x1f\x8b\x08\x04\0\0\0\0\0\0\xff\xff"}.items():
        path = write(d, name + ".gz", bad)
        ect(d, "-gzip", name + ".gz", expect=1)
        assert read(path) == bad, name


def test_gzip_random_access(d):
    blocks = b"".join(member(text(500), 4, extra=struct.pack("<HBBHH", 6, 66, 67, 2, 0)) for _ in range(3))
    path = write(d, "a.vcf.gz", blocks)
    ect(d, "-gzip", "a.vcf.gz")
    assert read(path) == blocks
    ect(d, "-gzip", "-strip", "a.vcf.gz")
    assert len(read(path)) < len(blocks) and gzip.decompress(read(path)) == text(500) * 3


def test_gzip_create(d):
    data = text()
    for mode in ("-1", "-2", "-9"):
        path = write(d, "a.txt", data)
        if POSIX:
            os.chmod(path, 0o600)
        os.utime(path, (1500000000, 1500000000))
        ect(d, mode, "-gzip", "a.txt")
        out = os.path.join(d, "a.txt.gz")
        assert gzip.decompress(read(out)) == data and read(path) == data
        assert struct.unpack("<I", read(out)[4:8])[0] == 1500000000
        if POSIX:
            assert stat.S_IMODE(os.stat(out).st_mode) == 0o600
        ect(d, "-gzip", "a.txt", expect=1)  # never overwrites
        os.remove(out)
    write(d, "tiny", b"x")
    ect(d, "-gzip", "tiny")
    assert gzip.decompress(read(os.path.join(d, "tiny.gz"))) == b"x"


def repeats_after_zeros(stream):
    """Whether the code lengths of the first deflate block have a 16 right after a 17 or 18."""
    bits, position = int.from_bytes(stream[:400], "little"), 3
    if bits >> 1 & 3 != 2:
        return False

    def take(n):
        nonlocal position
        position += n
        return bits >> (position - n) & ((1 << n) - 1)
    hlit, hdist, hclen = take(5), take(5), take(4)
    lengths = [0] * 19
    for symbol in (16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15)[:hclen + 4]:
        lengths[symbol] = take(3)
    codes, code = {}, 0
    for length in range(1, 8):
        for symbol in range(19):
            if lengths[symbol] == length:
                codes[length, code] = symbol
                code += 1
        code <<= 1
    done = last = 0
    while done < hlit + hdist + 258:
        length = code = 0
        while (length, code) not in codes:
            length, code = length + 1, code << 1 | take(1)
        symbol = codes[length, code]
        if symbol == 16 and last > 16:
            return True
        done += 1 if symbol < 16 else 3 + take(2) if symbol == 16 else 3 + take(3) if symbol == 17 else 11 + take(7)
        last = symbol
    return False


def test_apple_compat(d):
    samples = [" ".join("%s%d" % (chr(65 + i * k % (20 + k % 30)), i * k % 89) for i in range(100 + 7 * k)).encode() for k in range(1, 100)]
    for k, sample in enumerate(samples):
        write(d, "%d.txt" % k, sample)
    found = {}
    for option in ([], ["--apple-compat"]):
        ect(d, "-3", "-gzip", *option, ".")
        streams = [read(os.path.join(d, "%d.txt.gz" % k)) for k in range(len(samples))]
        assert [gzip.decompress(s) for s in streams] == samples
        streams = [s[s.index(b"\0", 10) + 1:-8] for s in streams]  # without the header with the name
        found[len(option)] = sum(map(repeats_after_zeros, streams))
        if option and sys.platform == "darwin":
            decode = ctypes.CDLL("/usr/lib/libcompression.dylib").compression_decode_buffer
            decode.restype, decode.argtypes = ctypes.c_size_t, [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_int]
            for stream, sample in zip(streams, samples):
                out = ctypes.create_string_buffer(len(sample) + 1)
                assert decode(out, len(out), stream, len(stream), None, 0x205) == len(sample) and out.raw[:-1] == sample
        for k in range(len(samples)):
            os.remove(os.path.join(d, "%d.txt.gz" % k))
    assert found[0] and not found[1], "samples with a 16 after a 17 or 18: %s" % found


# ---- files in general ----

def test_attributes_and_links(d):
    if not POSIX:
        raise Skip("needs POSIX permissions")
    files = {"a.gz": member(text()), "a.zip": make_zip([("a.txt", text(), 8)]), "a.png": png()}
    if Image:
        files["a.jpg"] = jpeg()
    for name, data in files.items():
        path = write(d, name, data)
        os.chmod(path, 0o600)
        modified = 1600000000123456000
        os.utime(path, ns=(modified, modified))
        os.symlink(name, os.path.join(d, "link-" + name))
        ect(d, "-keep", *{"a.gz": ["-gzip"], "a.zip": ["-zip"]}.get(name, []), "link-" + name)
        assert os.path.islink(os.path.join(d, "link-" + name)), name
        assert len(read(path)) < len(data), "%s: target not updated" % name
        assert stat.S_IMODE(os.stat(path).st_mode) == 0o600, "%s: permissions changed" % name
        assert os.stat(path).st_mtime_ns == modified, "%s: time changed" % name


def test_full_disk(d):
    if not POSIX:
        raise Skip("needs setrlimit")
    noise = os.urandom(30000)
    files = {"a.gz": member(noise + text(9000)), "a.zip": make_zip([("n", noise, 0), ("a.txt", text(9000), 8)]), "a.png": png(300, 300)}
    if Image:
        files["a.jpg"] = jpeg(600, 500)
    for name, data in files.items():
        path = write(d, name, data)
        ect(d, *{"a.gz": ["-gzip"], "a.zip": ["-zip"]}.get(name, []), name, limit=300, expect=1)
        assert read(path) == data, "%s was damaged" % name


# ---- JPEG ----

def picture(w=200, h=136, mode="RGB"):
    im = Image.new("RGB", (w, h))
    im.putdata([((x * 5 + y) % 256, (x * y // 50) % 256, (x ^ y) % 256) for y in range(h) for x in range(w)])
    return im.convert(mode)


def jpeg(w=200, h=136, mode="RGB", **options):
    f = io.BytesIO()
    picture(w, h, mode).save(f, "JPEG", **dict({"quality": 85}, **options))
    return f.getvalue()


def same_picture(a, b):
    a, b = Image.open(io.BytesIO(a)), Image.open(io.BytesIO(b))
    return a.size == b.size and a.mode == b.mode and a.tobytes() == b.tobytes()


def need_pillow():
    if not Image:
        raise Skip("needs Pillow")


def segment(marker, data):
    return struct.pack(">BBH", 255, marker, len(data) + 2) + data


def test_jpeg_layouts(d):
    need_pillow()
    for mode in ("RGB", "L", "CMYK"):
        for progressive in (False, True):
            for options in ([], ["-progressive"], ["-strip"], ["--strict"]):
                data = jpeg(mode=mode, progressive=progressive, subsampling=0 if mode == "L" else 2)
                path = write(d, "a.jpg", data)
                ect(d, *options, "a.jpg")
                result = read(path)
                assert len(result) < len(data) and same_picture(result, data), (mode, progressive, options)
                if not progressive and not options and mode == "RGB":
                    assert result.count(b"\xff\xda") == 1, "became progressive or multi-scan"


def test_jpeg_metadata(d):
    need_pillow()
    exif, icc = b"Exif\0\0II*\0\x08\0\0\0\0\0\0\0\0\0", b"not really a profile"
    data = jpeg(exif=exif, icc_profile=icc, comment=b"hello")
    path = write(d, "a.jpg", data)
    ect(d, "a.jpg")
    im = Image.open(path)
    assert im.info["exif"] == exif and im.info["icc_profile"] == icc and im.info["comment"] == b"hello"


def test_jpeg_trailing_images(d):
    need_pillow()
    second = jpeg(100, 80)
    data = jpeg() + second + b"trailer"
    path = write(d, "a.jpg", data)
    ect(d, "a.jpg")
    result = read(path)
    assert result.endswith(second + b"trailer") and len(result) < len(data)
    assert same_picture(result, data)
    ect(d, "-strip", "a.jpg")
    assert second not in read(path)

    # A multi-picture index has to follow the images it points to.
    for order in "<>":
        def index(size, offset):
            entries = struct.pack(order + "IIIHH", 0x030000, size, 0, 0, 0) + struct.pack(order + "IIIHH", 0, len(second), offset, 0, 0)
            head = (b"II*\0" if order == "<" else b"MM\0*") + struct.pack(order + "IH", 8, 2)
            tags = struct.pack(order + "HHI", 0xB001, 4, 1) + struct.pack(order + "I", 2)
            tags += struct.pack(order + "HHII", 0xB002, 7, 32, 38)
            return segment(0xE2, b"MPF\0" + head + tags + struct.pack(order + "I", 0) + entries)
        plain = jpeg()
        size = len(plain) + len(index(0, 0))
        data = plain[:2] + index(size, size - 10) + plain[2:] + second
        path = write(d, "m.jpg", data)
        ect(d, "m.jpg")
        result = read(path)
        base = result.index(b"MPF\0") + 4
        entries = result[base + 38:base + 70]
        first_size = struct.unpack(order + "I", entries[4:8])[0]
        length, offset = struct.unpack(order + "II", entries[20:28])
        assert result[base + offset:base + offset + length] == second, "index points elsewhere"
        assert first_size == len(result) - len(second) and len(result) < len(data)


def test_jpeg_errors_do_not_stop_the_run(d):
    need_pillow()
    os.mkdir(os.path.join(d, "f"))
    write(d, "f/a-empty.jpg", b"")
    write(d, "f/b-png.jpg", png())
    write(d, "f/c-cut.jpg", jpeg()[:300])
    path = write(d, "f/z.jpg", jpeg())
    for threads in ("--mt-file=1", "--mt-file=4"):
        write(d, "f/z.jpg", jpeg())
        ect(d, threads, "f", expect=1)
        assert len(read(path)) < len(jpeg())


def test_jpeg_autorotate(d):
    need_pillow()
    exif = b"Exif\0\0MM\0*\0\0\0\x08\0\x01\x01\x12\0\x03\0\0\0\x01\0\x06\0\0\0\0\0\0"
    xmp = b"http://ns.adobe.com/xap/1.0/\0<x/>"
    plain = jpeg(160, 96, progressive=True, optimize=True)
    data = plain[:2] + segment(0xE1, xmp) + segment(0xE1, exif) + plain[2:]
    path = write(d, "a.jpg", data)
    ect(d, "-strip", "-autorotate", "a.jpg")
    result = Image.open(path)
    assert result.size == (96, 160), "not rotated"
    expected = Image.open(io.BytesIO(plain)).convert("RGB").transpose(Image.Transpose.ROTATE_270)
    assert max(hi for _, hi in ImageChops.difference(expected, result.convert("RGB")).getextrema()) < 40


def main():
    global ECT
    if len(sys.argv) < 2 or not os.access(sys.argv[1], os.X_OK):
        sys.exit(__doc__)
    ECT = os.path.abspath(sys.argv[1])
    tests = [(n, f) for n, f in sorted(globals().items()) if n.startswith("test_") and (len(sys.argv) < 3 or any(a in n for a in sys.argv[2:]))]

    def run(test):
        with tempfile.TemporaryDirectory() as folder:
            try:
                test[1](folder)
                return "ok  ", ""
            except Skip as e:
                return "skip", str(e)
            except Exception:
                return "FAIL", traceback.format_exc()

    failed = 0
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        for (name, _), (result, detail) in zip(tests, pool.map(run, tests)):
            print(result, name, detail, flush=True)
            failed += result == "FAIL"
    print("%d tests, %d failed" % (len(tests), failed))
    sys.exit(1 if failed else 0)


main()
