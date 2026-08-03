#!/bin/sh
# APNG optimizer test: every fixture is optimized and then checked against the
# original by an independent compositor, so a rewrite that changes what the
# animation displays fails here rather than in someone's browser.
#
#   usage: run.sh <path-to-ect> [ect options...]      (default options: -3)
#
# Exits non-zero if any fixture fails to verify, or if ECT exits on a signal.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
ect=${1:-}
if [ -z "$ect" ] || [ ! -x "$ect" ]; then
  echo "usage: $0 <path-to-ect> [ect options...]" >&2
  exit 2
fi
shift
[ $# -gt 0 ] || set -- -3

python=$(command -v python3 || command -v python || true)
if [ -z "$python" ]; then
  echo "SKIP: no python interpreter found" >&2
  exit 0
fi
if ! "$python" -c 'import PIL' 2>/dev/null; then
  echo "SKIP: the checker needs Pillow (pip install pillow)" >&2
  exit 0
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fixtures="$work/fixtures"
out="$work/out"

"$python" "$here/make_fixtures.py" "$fixtures" >/dev/null
mkdir -p "$out"
cp "$fixtures"/*.png "$out"/

fail=0
total=0
before=0
after=0
for f in "$out"/*.png; do
  name=$(basename "$f")
  a=$(wc -c < "$f")
  set +e
  "$ect" "$@" -quiet "$f" >/dev/null 2>&1
  rc=$?
  set -e
  if [ "$rc" -ge 128 ]; then
    echo "FAIL $name: ect died on signal $((rc - 128))"
    fail=$((fail + 1))
    continue
  fi
  b=$(wc -c < "$f")
  total=$((total + 1))
  before=$((before + a))
  after=$((after + b))
  # --strict promises the hidden RGB of fully transparent pixels survives, so
  # check that too rather than only what is visible.
  strictflag=
  for opt in "$@"; do
    [ "$opt" = "--strict" ] && strictflag=--strict-rgb
  done
  if ! v=$("$python" "$here/compare_apng.py" "$fixtures/$name" "$f" $strictflag 2>&1); then
    echo "FAIL $name"
    echo "$v" | sed 's/^/     /'
    fail=$((fail + 1))
  fi
done

echo "apng: $total fixtures, $before -> $after bytes, $fail failure(s) [ect $*]"
[ "$fail" -eq 0 ]
