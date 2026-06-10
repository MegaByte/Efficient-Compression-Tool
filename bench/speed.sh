#!/bin/zsh
zmodload zsh/datetime
ECT="${1:?}"; LABEL="${2:-run}"; ITERS="${3:-100}"
CD="$(dirname $0)/corpus"; WORK="$(dirname $0)/w-$LABEL"
rm -rf "$WORK"; mkdir -p "$WORK"
FLAGS=(-9 --iterations=$ITERS -gzip -quiet)
total=0; start=$EPOCHREALTIME
for f in "$CD"/*; do
  b="${f:t}"; cp "$f" "$WORK/$b"
  "$ECT" "${FLAGS[@]}" "$WORK/$b" >/dev/null 2>&1 || true
  o="$WORK/$b.gz"; [[ -f "$o" ]] && s=$(wc -c <"$o") || s=$(wc -c <"$WORK/$b")
  total=$((total+s))
done
end=$EPOCHREALTIME
printf "%-10s iters=%-4s  size=%d  time=%.2fs\n" "$LABEL" "$ITERS" "$total" "$((end-start))"
