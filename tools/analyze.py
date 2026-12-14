#!/usr/bin/env python3
"""Analyze dtmf_rt CSV logs: RT vs BASELINE statistics and figures.

Usage: analyze.py results/rt.csv results/baseline.csv [--out results/]

Produces:
  fig1_timeline.png        task timeline (release/start/end), both modes
  fig2_release_cdf.png     release-latency CDF, both modes
  fig3_period_error.png    period-error time series, both modes
  fig4_detection.png       detected digits + detection latency
  summary.txt              headline numbers (mean/p95/p99/max, misses)

All numbers come from the CSV logs of actual runs; nothing is hard-coded.
"""
import argparse
import csv
import math
import os
import re
import statistics
import sys


EXPECTED_HEADER = [
    "cycle",
    "release_ns",
    "start_ns",
    "end_ns",
    "detected",
    "expected",
    "release_latency_us",
    "exec_us",
    "detection_latency_us",
]
VALID_DTMF = frozenset("123A456B789C*0#D-")
# Fixed embedded input stream definition mirroring src/dtmf_rt.c and src/dtmf_samples.h
DTMF_TONE_FRAMES = 10
DTMF_GAP_FRAMES = 5
DTMF_SEG_FRAMES = DTMF_TONE_FRAMES + DTMF_GAP_FRAMES
DTMF_SEQUENCE = "123A567#90*"
DTMF_SEQUENCE_LEN = len(DTMF_SEQUENCE)
_INT_RE = re.compile(r"^-?[0-9]+\Z")


def expected_digit_at(cycle):
    seg = cycle // DTMF_SEG_FRAMES
    pos = cycle % DTMF_SEG_FRAMES
    if pos >= DTMF_TONE_FRAMES:
        return "-"
    return DTMF_SEQUENCE[seg % DTMF_SEQUENCE_LEN]


def _parse_int(raw, field, path, line_no):
    if raw is None or not _INT_RE.match(raw):
        sys.exit(f"{path}:{line_no}: invalid integer for {field}: {raw!r}")
    return int(raw)


def _parse_dtmf_char(raw, field, path, line_no):
    if raw is None or len(raw) != 1 or raw not in VALID_DTMF:
        sys.exit(f"{path}:{line_no}: invalid {field} symbol: {raw!r}")
    return raw


def load(path, period_us=20000):
    if period_us <= 0:
        sys.exit(f"{path}: invalid period_us {period_us}")
    period_ns = period_us * 1000
    rows = []
    onset_digit = "-"
    onset_release_ns = None
    try:
        f = open(path, encoding="utf-8", newline="")
    except OSError as exc:
        sys.exit(f"{path}: cannot open: {exc}")

    try:
        with f:
            reader = csv.reader(f)
            header = next(reader, None)
            if header != EXPECTED_HEADER:
                sys.exit(f"{path}: bad header {header}")

            for line_no, raw in enumerate(reader, start=2):
                if len(raw) != len(EXPECTED_HEADER):
                    sys.exit(
                        f"{path}:{line_no}: expected {len(EXPECTED_HEADER)} columns, "
                        f"got {len(raw)}"
                    )

                cycle = _parse_int(raw[0], "cycle", path, line_no)
                release_ns = _parse_int(raw[1], "release_ns", path, line_no)
                start_ns = _parse_int(raw[2], "start_ns", path, line_no)
                end_ns = _parse_int(raw[3], "end_ns", path, line_no)
                detected = _parse_dtmf_char(raw[4], "detected", path, line_no)
                expected = _parse_dtmf_char(raw[5], "expected", path, line_no)
                csv_release_us = _parse_int(raw[6], "release_latency_us", path, line_no)
                csv_exec_us = _parse_int(raw[7], "exec_us", path, line_no)
                csv_latency_us = _parse_int(raw[8], "detection_latency_us", path, line_no)

                row_idx = len(rows)
                if cycle != row_idx:
                    sys.exit(
                        f"{path}:{line_no}: cycle mismatch (expected {row_idx}, got {cycle})"
                    )

                ref_expected = expected_digit_at(cycle)
                if expected != ref_expected:
                    sys.exit(
                        f"{path}:{line_no}: expected symbol mismatch at cycle {cycle} "
                        f"(csv={expected!r}, reference={ref_expected!r})"
                    )

                if release_ns < 0 or start_ns < 0 or end_ns < 0:
                    sys.exit(f"{path}:{line_no}: negative timestamp")
                if not (release_ns <= start_ns <= end_ns):
                    sys.exit(
                        f"{path}:{line_no}: timestamp order violation "
                        f"(release_ns={release_ns}, start_ns={start_ns}, end_ns={end_ns})"
                    )

                if row_idx > 0:
                    prev = rows[-1]
                    if release_ns <= prev["release_ns"]:
                        sys.exit(f"{path}:{line_no}: release_ns not strictly monotonic")
                    if start_ns < prev["end_ns"]:
                        sys.exit(
                            f"{path}:{line_no}: cycle overlaps previous cycle "
                            f"(start_ns={start_ns} < prev end_ns={prev['end_ns']})"
                        )
                    expected_next_release = prev["release_ns"] + period_ns
                    if expected_next_release < prev["end_ns"]:
                        expected_next_release = prev["end_ns"] + period_ns
                    if release_ns != expected_next_release:
                        sys.exit(
                            f"{path}:{line_no}: release_ns {release_ns} violates "
                            f"period schedule (expected {expected_next_release})"
                        )

                calc_release_us = (start_ns - release_ns) // 1000
                if csv_release_us != calc_release_us:
                    sys.exit(
                        f"{path}:{line_no}: release_latency_us mismatch "
                        f"(csv={csv_release_us}, recomputed={calc_release_us})"
                    )

                calc_exec_us = (end_ns - start_ns) // 1000
                if csv_exec_us != calc_exec_us:
                    sys.exit(
                        f"{path}:{line_no}: exec_us mismatch "
                        f"(csv={csv_exec_us}, recomputed={calc_exec_us})"
                    )

                # Mirror dtmf_rt.c tone onset tracking for detection_latency_us verification.
                if expected != "-" and expected != onset_digit:
                    onset_digit = expected
                    onset_release_ns = release_ns
                if expected == "-":
                    onset_digit = "-"

                if detected == "-":
                    if csv_latency_us != -1:
                        sys.exit(
                            f"{path}:{line_no}: detected='-' requires "
                            f"detection_latency_us=-1, got {csv_latency_us}"
                        )
                    calc_latency_us = -1
                else:
                    if csv_latency_us < 0:
                        sys.exit(
                            f"{path}:{line_no}: detected={detected!r} requires "
                            f"non-negative detection_latency_us, got {csv_latency_us}"
                        )
                    if onset_release_ns is None:
                        sys.exit(
                            f"{path}:{line_no}: detected={detected!r} before any "
                            f"expected tone onset"
                        )
                    calc_latency_us = (end_ns - onset_release_ns) // 1000
                    if calc_latency_us < 0 or csv_latency_us != calc_latency_us:
                        sys.exit(
                            f"{path}:{line_no}: detection_latency_us mismatch "
                            f"(csv={csv_latency_us}, recomputed={calc_latency_us})"
                        )

                rows.append({
                    "cycle": cycle,
                    "release_ns": release_ns,
                    "start_ns": start_ns,
                    "end_ns": end_ns,
                    "detected": detected,
                    "expected": expected,
                    "release_us": calc_release_us,
                    "exec_us": calc_exec_us,
                    "latency_us": calc_latency_us,
                })
    except (OSError, UnicodeError, csv.Error) as exc:
        sys.exit(f"{path}: malformed CSV: {exc}")

    if not rows:
        sys.exit(f"{path}: no rows")
    return rows


def pct(values, q):
    if not values:
        return float("nan")
    s = sorted(values)
    k = (len(s) - 1) * q
    lo, hi = math.floor(k), math.ceil(k)
    if lo == hi:
        return s[int(k)]
    return s[lo] * (hi - k) + s[hi] * (k - lo)


def stats(name, rows, period_us):
    rel = [r["release_us"] for r in rows]
    exe = [r["exec_us"] for r in rows]
    misses = sum(1 for r in rows if r["end_ns"] > r["release_ns"] + period_us * 1000)  # completion deadline
    start_late = sum(1 for r in rows if r["start_ns"] - r["release_ns"] > period_us * 1000)
    # Period error from actual start times: scheduled releases are exact
    # by construction (absolute periodic sleep), so start-to-start
    # deviation is the meaningful jitter measure.
    perr = []
    for a, b in zip(rows, rows[1:]):
        perr.append(((b["start_ns"] - a["start_ns"]) / 1000.0) - period_us)
    lat = [r["latency_us"] for r in rows if r["latency_us"] >= 0]
    det = [r for r in rows if r["detected"] != "-"]
    correct = sum(1 for r in det if r["detected"] == r["expected"])

    # Tone-segment accuracy: counts expected tone segments, correctly detected
    # segments (recall), missed segments, and false alarms (wrong digit,
    # detection during silence gap, or duplicate report within the same segment).
    tone_segments = set()
    detected_segments = set()
    false_alarms = 0
    for r in rows:
        seg = r["cycle"] // DTMF_SEG_FRAMES
        if r["expected"] != "-":
            tone_segments.add(seg)
        if r["detected"] != "-":
            if r["expected"] != "-" and r["detected"] == r["expected"]:
                if seg in detected_segments:
                    false_alarms += 1
                else:
                    detected_segments.add(seg)
            else:
                false_alarms += 1
    expected_tones = len(tone_segments)
    correct_tones = len(detected_segments)
    missed_tones = expected_tones - correct_tones
    tone_recall = (100.0 * correct_tones / expected_tones) if expected_tones else float("nan")

    return {
        "name": name, "cycles": len(rows), "period_us": period_us,
        "rel_mean": statistics.mean(rel), "rel_p50": pct(rel, 0.50), "rel_p95": pct(rel, 0.95),
        "rel_p99": pct(rel, 0.99), "rel_max": max(rel),
        "exec_mean": statistics.mean(exe), "exec_p50": pct(exe, 0.50), "exec_p95": pct(exe, 0.95), "exec_p99": pct(exe, 0.99),
        "exec_max": max(exe), "misses": misses,
        "perr_max_pos": max(perr) if perr else 0,
        "perr_max_neg": min(perr) if perr else 0,
        "perr_p99abs": pct([abs(v) for v in perr], 0.99) if perr else 0,
        "lat_mean": statistics.mean(lat) if lat else float("nan"),
        "lat_steady_mean": statistics.mean(lat[1:]) if len(lat) > 1 else float("nan"),
        "lat_warmup": lat[0] if lat else float("nan"), "start_late": start_late,
        "lat_max": max(lat) if lat else float("nan"),
        "digits": len(det), "correct": correct,
        "accuracy": (100.0 * correct / len(det)) if det else float("nan"),
        "expected_tones": expected_tones,
        "correct_tones": correct_tones,
        "missed_tones": missed_tones,
        "false_alarms": false_alarms,
        "tone_recall": tone_recall,
        "rel": rel, "perr": perr, "rows": rows,
    }


def fmt(s):
    return (
        f"[{s['name']}] period={s['period_us']}us cycles={s['cycles']}\n"
        f"  release latency us: mean={s['rel_mean']:.1f} p50={s['rel_p50']:.1f} p95={s['rel_p95']:.1f} "
        f"p99={s['rel_p99']:.1f} max={s['rel_max']}\n"
        f"  completion deadline misses (end>release+period): {s['misses']}  start_late: {s['start_late']}\n"
        f"  period error us: max+={s['perr_max_pos']:.1f} max-={s['perr_max_neg']:.1f} "
        f"p99abs={s['perr_p99abs']:.1f}\n"
        f"  exec time us: mean={s['exec_mean']:.1f} p99={s['exec_p99']:.1f} max={s['exec_max']}\n"
        f"  output-end minus scheduled tone-onset us: mean={s['lat_mean']:.1f} steady_mean_excl_warmup={s['lat_steady_mean']:.1f} warmup_first={s['lat_warmup']} max={s['lat_max']}\n"
        f"  DTMF accuracy (tone segments): {s['correct_tones']}/{s['expected_tones']} = {s['tone_recall']:.1f}% "
        f"(expected_tones={s['expected_tones']} correct={s['correct_tones']} missed={s['missed_tones']} "
        f"false_alarms={s['false_alarms']}; report_precision={s['correct']}/{s['digits']})\n"
    )


def figures(rt, base, outdir):
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        print("matplotlib not available; skipping figures", file=sys.stderr)
        return
    os.makedirs(outdir, exist_ok=True)

    # Fig 1: timeline, first 150 cycles
    fig, axes = plt.subplots(2, 1, figsize=(10, 5), sharex=True)
    for ax, s in zip(axes, (rt, base)):
        rows = s["rows"][:150]
        t0 = rows[0]["release_ns"]
        for r in rows:
            rel = (r["release_ns"] - t0) / 1e6
            sta = (r["start_ns"] - t0) / 1e6
            end = (r["end_ns"] - t0) / 1e6
            ax.plot([rel, rel], [0, 0.3], color="gray", lw=0.7)
            ax.plot([sta, end], [0.5, 0.5], color="tab:blue", lw=2)
        ax.set_ylabel(s["name"])
        ax.set_ylim(-0.1, 0.9)
        ax.set_yticks([])
    axes[0].set_title("Task timeline: release (gray) vs execution (blue)")
    axes[1].set_xlabel("time (ms)")
    fig.tight_layout()
    fig.savefig(os.path.join(outdir, "fig1_timeline.png"), dpi=150)
    plt.close(fig)

    # Fig 2: release latency CDF
    fig, ax = plt.subplots(figsize=(8, 5))
    for s, style in ((rt, "-"), (base, "--")):
        v = sorted(s["rel"])
        y = [(i + 1) / len(v) for i in range(len(v))]
        ax.plot(v, y, style, label=s["name"])
    ax.set_xlabel("release latency (us)")
    ax.set_ylabel("CDF")
    ax.set_title("Release latency distribution")
    ax.legend()
    ax.grid(alpha=0.3)
    fig.tight_layout()
    fig.savefig(os.path.join(outdir, "fig2_release_cdf.png"), dpi=150)
    plt.close(fig)

    # Fig 3: period error series
    fig, axes = plt.subplots(2, 1, figsize=(10, 5), sharex=True)
    for ax, s in zip(axes, (rt, base)):
        ax.plot(s["perr"], lw=0.8)
        pass  # no misleading +/-period reference lines
        ax.set_ylabel(f"{s['name']} err (us)")
        ax.grid(alpha=0.3)
    axes[0].set_title("Period error per cycle (start-to-start deviation)")
    axes[1].set_xlabel("cycle")
    fig.tight_layout()
    fig.savefig(os.path.join(outdir, "fig3_period_error.png"), dpi=150)
    plt.close(fig)

    # Fig 4: detection + latency (RT)
    det = [r for r in rt["rows"] if r["detected"] != "-"]
    fig, ax = plt.subplots(figsize=(10, 4))
    ax.bar(range(len(det)), [r["latency_us"] / 1000.0 for r in det])
    ax.set_xticks(range(len(det)))
    ax.set_xticklabels([r["detected"] for r in det])
    ax.set_xlabel("detected digit (in order)")
    ax.set_ylabel("detection latency (ms)")
    ax.set_title("RT mode: detection latency per digit")
    fig.tight_layout()
    fig.savefig(os.path.join(outdir, "fig4_detection.png"), dpi=150)
    plt.close(fig)
    print(f"figures written to {outdir}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("rt_csv")
    ap.add_argument("baseline_csv")
    ap.add_argument("--period-ms", type=int, default=20)
    ap.add_argument("--out", default="results")
    args = ap.parse_args()
    if args.period_ms != 20:
        ap.error("--period-ms must be 20 (only supported period)")

    period_us = args.period_ms * 1000
    rt_rows = load(args.rt_csv, period_us)
    base_rows = load(args.baseline_csv, period_us)
    if len(rt_rows) != len(base_rows): sys.exit("RT/BASELINE row count mismatch")
    for a, b in zip(rt_rows, base_rows):
        if a["cycle"] != b["cycle"] or a["expected"] != b["expected"]:
            sys.exit("RT/BASELINE cycle/expected mismatch")
    rt = stats("RT", rt_rows, period_us)
    base = stats("BASELINE", base_rows, period_us)
    text = fmt(rt) + "\n" + fmt(base)
    print(text)
    os.makedirs(args.out, exist_ok=True)
    with open(os.path.join(args.out, "summary.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    figures(rt, base, args.out)


if __name__ == "__main__":
    main()
