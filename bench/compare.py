#!/usr/bin/env python3
"""Compare ECT builds over a set of files.

    usage: compare.py [-j N] [-o "OPTIONS"]... [-v] ECT [ECT...] -- FILE_OR_DIR...

Every build optimizes a copy of every file with every option set. For each
option set the report gives the total output size, CPU cost, and how many files
came out identical, smaller or larger than with the first build. The cost is
instructions retired where the system reports them (macOS), because unlike time
it does not depend on what else is running; elsewhere it is user CPU seconds.
-v lists the files whose size changed. Exits non-zero if any run fails.
"""
import argparse, concurrent.futures, hashlib, os, re, shlex, shutil, subprocess, sys, tempfile

MAC = sys.platform == "darwin"


def cost(stderr):
    if MAC:
        m = re.search(r"(\d+)\s+instructions retired", stderr)
        return int(m[1]) / 1e9 if m else 0.0
    m = re.search(r"^user\s+([\d.]+)", stderr, re.M)
    return float(m[1]) if m else 0.0


def run(ect, opts, src, work, key):
    # Each run gets its own folder: -gzip creates a new file next to the input.
    folder = os.path.join(work, key)
    os.mkdir(folder)
    path = os.path.join(folder, os.path.basename(src))
    shutil.copyfile(src, path)
    timer = ["/usr/bin/time", "-l"] if MAC else ["/usr/bin/time", "-p"]
    p = subprocess.run(timer + [ect] + opts + ["-quiet", path], capture_output=True, text=True, errors="replace")
    gz = path + ".gz"
    with open(gz if os.path.exists(gz) else path, "rb") as f:
        data = f.read()
    shutil.rmtree(folder)
    return len(data), hashlib.sha1(data).digest(), cost(p.stderr), p.returncode


def main():
    if "--" not in sys.argv:
        sys.exit(__doc__)
    split = sys.argv.index("--")
    ap = argparse.ArgumentParser(usage=__doc__)
    ap.add_argument("-j", type=int, default=2)
    ap.add_argument("-o", action="append", default=[])
    ap.add_argument("-v", action="store_true")
    ap.add_argument("ect", nargs="+")
    a = ap.parse_args(sys.argv[1:split])
    files = []
    for arg in sys.argv[split + 1:]:
        if os.path.isdir(arg):
            files += sorted(os.path.join(d, n) for d, _, names in os.walk(arg) for n in names if not n.startswith("."))
        else:
            files.append(arg)
    ects = [os.path.abspath(e) for e in a.ect]
    opts = [shlex.split(o) for o in a.o] or [["-3"]]
    failed = 0
    with tempfile.TemporaryDirectory() as work, concurrent.futures.ThreadPoolExecutor(a.j) as pool:
        jobs = {}
        for o in range(len(opts)):
            for f in range(len(files)):
                for e in range(len(ects)):
                    jobs[o, f, e] = pool.submit(run, ects[e], opts[o], files[f], work, "%d-%d-%d" % (o, f, e))
        source = sum(os.path.getsize(f) for f in files)
        for o in range(len(opts)):
            print("%s: %d files, %d bytes" % (" ".join(opts[o]), len(files), source))
            base = [jobs[o, f, 0].result() for f in range(len(files))]
            base_size, base_cost = sum(r[0] for r in base), sum(r[2] for r in base)
            for e in range(len(ects)):
                res = [jobs[o, f, e].result() for f in range(len(files))]
                size, spent = sum(r[0] for r in res), sum(r[2] for r in res)
                bad = [files[f] for f in range(len(files)) if res[f][3]]
                failed += len(bad)
                print("  %-28s %10d %+.3f%%  cost %9.2f %+6.1f%%  same %d smaller %d larger %d%s" % (
                    ects[e][-28:], size, 100.0 * (size - base_size) / max(1, base_size),
                    spent, 100.0 * (spent - base_cost) / max(1e-9, base_cost),
                    sum(r[1] == b[1] for r, b in zip(res, base)),
                    sum(r[0] < b[0] for r, b in zip(res, base)),
                    sum(r[0] > b[0] for r, b in zip(res, base)),
                    "  FAILED %d" % len(bad) if bad else ""), flush=True)
                for f in bad:
                    print("      failed: " + f)
                if a.v and e:
                    for f in sorted(range(len(files)), key=lambda f: res[f][0] - base[f][0]):
                        if res[f][0] != base[f][0]:
                            print("      %+7d %8d  %s" % (res[f][0] - base[f][0], base[f][0], files[f]))
    sys.exit(1 if failed else 0)


main()
