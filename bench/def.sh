#!/bin/zsh
zmodload zsh/datetime
ECT="${1:?}"; L="${2:-r}"; CD="$(dirname $0)/corpus"; W="$(dirname $0)/d-$L"
rm -rf "$W"; mkdir -p "$W"; t=0; s=$EPOCHREALTIME
for f in "$CD"/*; do b="${f:t}"; cp "$f" "$W/$b"
  "$ECT" -9 -gzip -quiet "$W/$b" >/dev/null 2>&1 || true
  t=$((t+$(wc -c <"$W/$b.gz" 2>/dev/null || wc -c <"$W/$b")))
done
printf "%-10s size=%d time=%.2fs\n" "$L" "$t" "$(($EPOCHREALTIME-s))"
