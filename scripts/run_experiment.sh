#!/bin/sh
# Run the RT vs BASELINE experiment on the QNX target (QEMU guest).
# Identical conditions in both modes: same binary, same input stream,
# same period, same duration, same CPU load. Only scheduling changes.
set -eu

BIN=${BIN:-/tmp/dtmf_rt}
OUT=${OUT:-/tmp/results}
DUR=${DUR:-60}
LOAD=${LOAD:-2}
if [ -e "$OUT/COMPLETE" ] || [ -e "$OUT/rt.csv" ] || [ -e "$OUT/baseline.csv" ]; then
  echo "OUT=$OUT already has results; use a fresh OUT dir" >&2; exit 1
fi
mkdir -p "$OUT"

echo "=== RT mode (SCHED_FIFO) ==="
tracelogger -n 0 -s $((DUR + 10)) -f "$OUT/trace_rt.kev" &
TL_PID=$!
sleep 1
"$BIN" --mode rt --period-ms 20 --seconds "$DUR" --load "$LOAD" \
       --csv "$OUT/rt.csv"
kill $TL_PID 2>/dev/null || true
wait $TL_PID 2>/dev/null || true
[ -s "$OUT/trace_rt.kev" ] || { echo "trace_rt.kev missing/empty" >&2; exit 1; }

echo "=== BASELINE mode (SCHED_OTHER) ==="
tracelogger -n 0 -s $((DUR + 10)) -f "$OUT/trace_baseline.kev" &
TL_PID=$!
sleep 1
"$BIN" --mode baseline --period-ms 20 --seconds "$DUR" --load "$LOAD" \
       --csv "$OUT/baseline.csv"
kill $TL_PID 2>/dev/null || true
wait $TL_PID 2>/dev/null || true
[ -s "$OUT/trace_baseline.kev" ] || { echo "trace_baseline.kev missing/empty" >&2; exit 1; }
printf 'dur=%s load=%s period_ms=20\n' "$DUR" "$LOAD" > "$OUT/manifest.txt"
touch "$OUT/COMPLETE"

echo "logs in $OUT (rt.csv, baseline.csv, trace_rt.kev, trace_baseline.kev)"
