#!/bin/zsh
ECT="${1:?}"; ITERS="${2:-40}"; CD="$(dirname $0)/corpus"; W="$(dirname $0)/pf"
rm -rf "$W"; mkdir -p "$W"
for f in "$CD"/*; do b="${f:t}"; cp "$f" "$W/$b"
  "$ECT" -9 --iterations=$ITERS -gzip -quiet "$W/$b" >/dev/null 2>&1 || true
  printf "  %-14s %d\n" "$b" "$(wc -c <"$W/$b.gz" 2>/dev/null || wc -c <"$W/$b")"
done
