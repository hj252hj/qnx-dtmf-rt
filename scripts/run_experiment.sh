#!/bin/sh
# Run the RT vs BASELINE experiment on the QNX target (QEMU guest).
# Identical conditions in both modes: same binary, same input stream,
# same period, same duration, same CPU load. Only scheduling changes.
set -eu

BIN=${BIN:-/tmp/dtmf_rt}
OUT=${OUT:-/tmp/results}
DUR=${DUR:-60}
LOAD=${LOAD:-2}

case "$DUR" in ''|*[!0-9]*) echo "invalid DUR=$DUR" >&2; exit 1 ;; esac
[ "$DUR" -ge 1 ] && [ "$DUR" -le 3600 ] || { echo "DUR must be 1..3600 (got $DUR)" >&2; exit 1; }
case "$LOAD" in ''|*[!0-9]*) echo "invalid LOAD=$LOAD" >&2; exit 1 ;; esac
[ "$LOAD" -ge 0 ] && [ "$LOAD" -le 8 ] || { echo "LOAD must be 0..8 (got $LOAD)" >&2; exit 1; }

TL_LIMIT=$((DUR + 10))
EXPECTED_CYCLES=$((DUR * 50))
EXPECTED_CSV_LINES=$((EXPECTED_CYCLES + 1))

if [ -e "$OUT/COMPLETE" ] || [ -e "$OUT/rt.csv" ] || [ -e "$OUT/baseline.csv" ] || [ -e "$OUT/trace_rt.kev" ] || [ -e "$OUT/trace_baseline.kev" ] || [ -e "$OUT/manifest.txt" ]; then
  echo "OUT=$OUT already has results; use a fresh OUT dir" >&2; exit 1
fi
mkdir -p "$OUT"
TL_PID=""
MODE_LOG="/tmp/dtmf_mode.$$.log"

cleanup_tl() {
  if [ -n "$TL_PID" ]; then
    kill "$TL_PID" 2>/dev/null || true
    wait "$TL_PID" 2>/dev/null || true
    TL_PID=""
  fi
  rm -f "$MODE_LOG"
}
trap cleanup_tl EXIT
trap 'cleanup_tl; exit 130' INT
trap 'cleanup_tl; exit 143' TERM

# Stop tracelogger and fail if it died before we signalled it or exited abnormally.
stop_tl() {
  kill_rc=0
  kill "$TL_PID" 2>/dev/null || kill_rc=$?
  wait_rc=0
  wait "$TL_PID" 2>/dev/null || wait_rc=$?
  TL_PID=""
  if [ "$kill_rc" -ne 0 ]; then
    echo "tracelogger exited before stop_tl (kill_rc=$kill_rc wait_rc=$wait_rc)" >&2
    return 1
  fi
  case "$wait_rc" in
    0|129|130|143) ;;
    *) echo "tracelogger exited abnormally rc=$wait_rc" >&2; return 1 ;;
  esac
}

utc_epoch() {
  date -u +%s
}

utc_iso() {
  date -u +%Y-%m-%dT%H:%M:%SZ
}

file_bytes() {
  wc -c < "$1" | tr -d ' \t\r\n'
}

file_lines() {
  wc -l < "$1" | tr -d ' \t\r\n'
}

# Verify detector done line reports expected cycles and trace_event_failures=0.
verify_mode_done() {
  mode_label=$1
  log_file=$2
  done_line=$(grep '^done ' "$log_file" | tail -n 1 || true)
  if [ -z "$done_line" ]; then
    echo "$mode_label: missing done line; refusing to accept run" >&2
    return 1
  fi
  case " $done_line " in
    *" cycles=$EXPECTED_CYCLES "*) ;;
    *)
      echo "$mode_label: unexpected cycle count in done line: $done_line (expected cycles=$EXPECTED_CYCLES)" >&2
      return 1
      ;;
  esac
  case " $done_line " in
    *" trace_event_failures=0 "*) ;;
    *)
      echo "$mode_label: non-zero or missing trace_event_failures in done line: $done_line" >&2
      return 1
      ;;
  esac
}

# Assert CSV line count, non-empty trace, and elapsed duration coverage.
assert_mode_manifest() {
  mode_label=$1
  csv_file=$2
  trace_file=$3
  csv_lines=$4
  trace_bytes=$5
  det_elapsed=$6
  tl_elapsed=$7
  max_det_elapsed=$((DUR + 5))

  [ -s "$csv_file" ] || { echo "$mode_label: $csv_file missing/empty" >&2; return 1; }
  [ "$csv_lines" -eq "$EXPECTED_CSV_LINES" ] || {
    echo "$mode_label: csv lines=$csv_lines, expected $EXPECTED_CSV_LINES" >&2
    return 1
  }
  [ -s "$trace_file" ] || { echo "$mode_label: $trace_file missing/empty" >&2; return 1; }
  [ "$trace_bytes" -gt 0 ] || { echo "$mode_label: trace_bytes=$trace_bytes must be > 0" >&2; return 1; }
  [ "$det_elapsed" -ge "$DUR" ] && [ "$det_elapsed" -le "$max_det_elapsed" ] || {
    echo "$mode_label: det_elapsed_s=$det_elapsed outside [$DUR, $max_det_elapsed]" >&2
    return 1
  }
  [ "$tl_elapsed" -ge "$det_elapsed" ] || {
    echo "$mode_label: tl_elapsed_s=$tl_elapsed < det_elapsed_s=$det_elapsed" >&2
    return 1
  }
}

echo "=== RT mode (SCHED_FIFO) ==="
RT_TL_START_S=$(utc_epoch)
RT_TL_START_UTC=$(utc_iso)
tracelogger -n 0 -s "$TL_LIMIT" -f "$OUT/trace_rt.kev" &
TL_PID=$!
sleep 1
RT_DET_START_S=$(utc_epoch)
RT_DET_START_UTC=$(utc_iso)
bin_rc=0
"$BIN" --mode rt --period-ms 20 --seconds "$DUR" --load "$LOAD" \
       --csv "$OUT/rt.csv" > "$MODE_LOG" || bin_rc=$?
cat "$MODE_LOG"
if [ "$bin_rc" -ne 0 ]; then
  echo "RT mode binary failed rc=$bin_rc" >&2
  exit "$bin_rc"
fi
RT_DET_END_S=$(utc_epoch)
RT_DET_END_UTC=$(utc_iso)
stop_tl
RT_TL_END_S=$(utc_epoch)
RT_TL_END_UTC=$(utc_iso)
verify_mode_done "RT" "$MODE_LOG"
RT_DET_ELAPSED_S=$((RT_DET_END_S - RT_DET_START_S))
RT_TL_ELAPSED_S=$((RT_TL_END_S - RT_TL_START_S))
RT_TRACE_BYTES=$(file_bytes "$OUT/trace_rt.kev")
RT_CSV_LINES=$(file_lines "$OUT/rt.csv")
assert_mode_manifest "RT" "$OUT/rt.csv" "$OUT/trace_rt.kev" \
  "$RT_CSV_LINES" "$RT_TRACE_BYTES" "$RT_DET_ELAPSED_S" "$RT_TL_ELAPSED_S"

echo "=== BASELINE mode (SCHED_OTHER) ==="
BASE_TL_START_S=$(utc_epoch)
BASE_TL_START_UTC=$(utc_iso)
tracelogger -n 0 -s "$TL_LIMIT" -f "$OUT/trace_baseline.kev" &
TL_PID=$!
sleep 1
BASE_DET_START_S=$(utc_epoch)
BASE_DET_START_UTC=$(utc_iso)
bin_rc=0
"$BIN" --mode baseline --period-ms 20 --seconds "$DUR" --load "$LOAD" \
       --csv "$OUT/baseline.csv" > "$MODE_LOG" || bin_rc=$?
cat "$MODE_LOG"
if [ "$bin_rc" -ne 0 ]; then
  echo "BASELINE mode binary failed rc=$bin_rc" >&2
  exit "$bin_rc"
fi
BASE_DET_END_S=$(utc_epoch)
BASE_DET_END_UTC=$(utc_iso)
stop_tl
BASE_TL_END_S=$(utc_epoch)
BASE_TL_END_UTC=$(utc_iso)
verify_mode_done "BASELINE" "$MODE_LOG"
BASE_DET_ELAPSED_S=$((BASE_DET_END_S - BASE_DET_START_S))
BASE_TL_ELAPSED_S=$((BASE_TL_END_S - BASE_TL_START_S))
BASE_TRACE_BYTES=$(file_bytes "$OUT/trace_baseline.kev")
BASE_CSV_LINES=$(file_lines "$OUT/baseline.csv")
assert_mode_manifest "BASELINE" "$OUT/baseline.csv" "$OUT/trace_baseline.kev" \
  "$BASE_CSV_LINES" "$BASE_TRACE_BYTES" "$BASE_DET_ELAPSED_S" "$BASE_TL_ELAPSED_S"

cat > "$OUT/manifest.txt" <<EOF
dur=$DUR
load=$LOAD
period_ms=20
tracelogger_limit_s=$TL_LIMIT
rt_tl_start_utc=$RT_TL_START_UTC
rt_det_start_utc=$RT_DET_START_UTC
rt_det_end_utc=$RT_DET_END_UTC
rt_tl_end_utc=$RT_TL_END_UTC
rt_det_elapsed_s=$RT_DET_ELAPSED_S
rt_tl_elapsed_s=$RT_TL_ELAPSED_S
rt_trace_bytes=$RT_TRACE_BYTES
rt_csv_lines=$RT_CSV_LINES
rt_trace_event_failures=0
baseline_tl_start_utc=$BASE_TL_START_UTC
baseline_det_start_utc=$BASE_DET_START_UTC
baseline_det_end_utc=$BASE_DET_END_UTC
baseline_tl_end_utc=$BASE_TL_END_UTC
baseline_det_elapsed_s=$BASE_DET_ELAPSED_S
baseline_tl_elapsed_s=$BASE_TL_ELAPSED_S
baseline_trace_bytes=$BASE_TRACE_BYTES
baseline_csv_lines=$BASE_CSV_LINES
baseline_trace_event_failures=0
EOF
touch "$OUT/COMPLETE"

echo "logs in $OUT (rt.csv, baseline.csv, trace_rt.kev, trace_baseline.kev, manifest.txt)"
