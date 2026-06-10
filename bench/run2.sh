#!/bin/zsh
zmodload zsh/datetime
# Moderate-iteration benchmark: exercises the blocksplitter exhaustive-search
# gate (active when 8 < numiterations <= 30). Compares two binaries.
# Usage: bench/run2.sh <ect-binary> <label> <iterations>
ECT="${1:?need ect}"; LABEL="${2:-run}"; ITERS="${3:-20}"
CORPUS_DIR="$(dirname $0)/corpus"
WORK="$(dirname $0)/work-$LABEL"
rm -rf "$WORK"; mkdir -p "$WORK"
FLAGS=(-9 --iterations=$ITERS -gzip -quiet)
total=0
print -- "=== $LABEL : flags=${FLAGS[*]} ==="
start=$EPOCHREALTIME
for f in "$CORPUS_DIR"/*; do
  base="${f:t}"; cp "$f" "$WORK/$base"
  "$ECT" "${FLAGS[@]}" "$WORK/$base" >/dev/null 2>&1 || true
  out="$WORK/$base.gz"
  [[ -f "$out" ]] && sz=$(wc -c < "$out") || sz=$(wc -c < "$WORK/$base")
  total=$(( total + sz ))
  printf "  %-16s %10d\n" "$base" "$sz"
done
end=$EPOCHREALTIME
printf "  %-16s %10d\n" "TOTAL" "$total"
printf "  %-16s %10.2fs\n" "TIME" "$(( end - start ))"
