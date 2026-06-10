#!/bin/zsh
zmodload zsh/datetime
# Benchmark ECT gzip (zopfli deflate) over the corpus.
# Usage: bench/run.sh <ect-binary> [label]
# Prints per-file compressed size and total, plus wall time.
set -e
ECT="${1:?need ect binary path}"
LABEL="${2:-run}"
CORPUS_DIR="$(dirname $0)/corpus"
WORK="$(dirname $0)/work-$LABEL"
rm -rf "$WORK"; mkdir -p "$WORK"

# Drive zopfli hard: high level + ultra + fixed iterations for determinism.
FLAGS=(-9 --ultra=3 --iterations=60 -gzip -quiet)

total=0
print -- "=== $LABEL : flags=${FLAGS[*]} ==="
start=$EPOCHREALTIME
for f in "$CORPUS_DIR"/*; do
  base="${f:t}"
  cp "$f" "$WORK/$base"
  "$ECT" "${FLAGS[@]}" "$WORK/$base" >/dev/null 2>&1 || true
  out="$WORK/$base.gz"
  if [[ -f "$out" ]]; then
    sz=$(wc -c < "$out")
  else
    sz=$(wc -c < "$WORK/$base")  # fell back / no .gz produced
  fi
  total=$(( total + sz ))
  printf "  %-16s %10d\n" "$base" "$sz"
done
end=$EPOCHREALTIME
printf "  %-16s %10d\n" "TOTAL" "$total"
printf "  %-16s %10.2fs\n" "TIME" "$(( end - start ))"
