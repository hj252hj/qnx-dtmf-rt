#!/usr/bin/env python3
"""Unit and regression tests for tools/analyze.py CSV validation."""

import os
import subprocess
import sys
import tempfile
import unittest

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(TOOLS_DIR)
ANALYZE_PY = os.path.join(TOOLS_DIR, "analyze.py")
RESULTS_DIR = os.path.join(REPO_ROOT, "results")

if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

import analyze  # noqa: E402


HEADER = (
    "cycle,release_ns,start_ns,end_ns,detected,expected,"
    "release_latency_us,exec_us,detection_latency_us"
)
PERIOD_NS = 20_000_000


def make_valid_rows(overrun_cycle=None, n_cycles=60, detect_overrides=None):
    """Build a valid CSV matching dtmf_rt.c invariants and the fixed input stream.

    Default 60 cycles covers 4 complete segments: '1' (0..14), '2' (15..29),
    '3' (30..44), and 'A' (45..59), matching DTMF_SEQUENCE="123A567#90*".
    """
    rows = []
    t0 = 1_000_000_000
    next_rel = t0
    onset_digit = "-"
    onset_rel = None

    for cycle in range(n_cycles):
        rel = next_rel
        sta = rel + 500_000
        if overrun_cycle == cycle:
            end = rel + PERIOD_NS + 2_000_000
        else:
            end = sta + 100_000

        exp = analyze.expected_digit_at(cycle)
        seg = cycle // analyze.DTMF_SEG_FRAMES
        pos = cycle % analyze.DTMF_SEG_FRAMES

        if detect_overrides is not None and cycle in detect_overrides:
            det = detect_overrides[cycle]
        elif (seg == 0 and pos == 2) or (seg > 0 and pos == 1):
            det = exp
        else:
            det = "-"

        if exp != "-" and exp != onset_digit:
            onset_digit = exp
            onset_rel = rel
        if exp == "-":
            onset_digit = "-"

        rel_us = (sta - rel) // 1000
        exe_us = (end - sta) // 1000
        lat_us = -1 if det == "-" else (end - onset_rel) // 1000

        rows.append([
            str(cycle),
            str(rel),
            str(sta),
            str(end),
            det,
            exp,
            str(rel_us),
            str(exe_us),
            str(lat_us),
        ])

        next_rel = rel + PERIOD_NS
        if next_rel < end:
            next_rel = end + PERIOD_NS

    return rows


def write_csv(path, rows, header=HEADER):
    lines = []
    if header is not None:
        lines.append(header)
    for row in rows:
        if isinstance(row, str):
            lines.append(row)
        else:
            lines.append(",".join(row))
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + ("\n" if lines else ""))


class AnalyzeValidationTest(unittest.TestCase):
    def setUp(self):
        self.tmpdir = tempfile.TemporaryDirectory()

    def tearDown(self):
        self.tmpdir.cleanup()

    def _run_cli(self, rt_path, base_path, extra_args=None):
        out_dir = os.path.join(self.tmpdir.name, "out")
        cmd = [sys.executable, ANALYZE_PY, rt_path, base_path, "--out", out_dir]
        if extra_args:
            cmd.extend(extra_args)
        proc = subprocess.run(cmd, capture_output=True, text=True)
        return proc, out_dir

    def _assert_rejected(self, rt_rows, base_rows=None, header=HEADER,
                         expected_err="", extra_args=None):
        rt_path = os.path.join(self.tmpdir.name, "rt.csv")
        base_path = os.path.join(self.tmpdir.name, "baseline.csv")
        write_csv(rt_path, rt_rows, header=header)
        write_csv(base_path, make_valid_rows() if base_rows is None else base_rows)
        proc, out_dir = self._run_cli(rt_path, base_path, extra_args=extra_args)
        self.assertNotEqual(
            proc.returncode, 0,
            f"Expected non-zero exit, got 0. stdout={proc.stdout!r} stderr={proc.stderr!r}",
        )
        self.assertFalse(
            os.path.exists(os.path.join(out_dir, "summary.txt")),
            "summary.txt must not be written when CSV validation fails",
        )
        if expected_err:
            self.assertIn(expected_err, proc.stderr)

    def test_real_results_regression_identical_summary(self):
        rt_csv = os.path.join(RESULTS_DIR, "rt.csv")
        base_csv = os.path.join(RESULTS_DIR, "baseline.csv")
        ref_summary = os.path.join(RESULTS_DIR, "summary.txt")

        proc, out_dir = self._run_cli(rt_csv, base_csv)
        self.assertEqual(proc.returncode, 0, f"stderr={proc.stderr}")

        with open(ref_summary, "rb") as f:
            expected_bytes = f.read()
        with open(os.path.join(out_dir, "summary.txt"), "rb") as f:
            actual_bytes = f.read()
        self.assertEqual(actual_bytes, expected_bytes)

    def test_valid_synthetic_and_deadline_miss_resync(self):
        rt_path = os.path.join(self.tmpdir.name, "rt.csv")
        base_path = os.path.join(self.tmpdir.name, "baseline.csv")
        write_csv(rt_path, make_valid_rows())
        write_csv(base_path, make_valid_rows(overrun_cycle=1))

        proc, out_dir = self._run_cli(rt_path, base_path)
        self.assertEqual(proc.returncode, 0, f"stderr={proc.stderr}")
        self.assertTrue(os.path.exists(os.path.join(out_dir, "summary.txt")))

        base_rows = analyze.load(base_path)
        s = analyze.stats("BASELINE", base_rows, 20000)
        self.assertEqual(s["misses"], 1)
        self.assertEqual(s["digits"], 4)
        self.assertEqual(s["correct"], 4)
        self.assertEqual(s["expected_tones"], 4)
        self.assertEqual(s["correct_tones"], 4)
        self.assertEqual(s["missed_tones"], 0)
        self.assertEqual(s["false_alarms"], 0)

    def test_tone_segment_accuracy_counts_misses_and_false_alarms(self):
        # Segment 0 ('1'): detected twice (cycles 2 & 5 -> 1 correct + 1 duplicate false alarm)
        # Segment 1 ('2'): missed (cycle 16 overridden to '-')
        # Gap cycle 12: false alarm ('9')
        # Segments 2 ('3') & 3 ('A'): detected normally -> total 3/4 correct, 1 missed, 2 false alarms
        overrides = {5: "1", 12: "9", 16: "-"}
        rows = make_valid_rows(detect_overrides=overrides)
        rt_path = os.path.join(self.tmpdir.name, "rt.csv")
        write_csv(rt_path, rows)
        loaded = analyze.load(rt_path)
        s = analyze.stats("RT", loaded, 20000)
        self.assertEqual(s["expected_tones"], 4)
        self.assertEqual(s["correct_tones"], 3)
        self.assertEqual(s["missed_tones"], 1)
        self.assertEqual(s["false_alarms"], 2)
        self.assertAlmostEqual(s["tone_recall"], 75.0)
        rendered = analyze.fmt(s)
        self.assertIn("expected_tones=4 correct=3 missed=1 false_alarms=2", rendered)

    def test_reject_coordinated_rt_and_baseline_A_to_B_tamper(self):
        # Claude adversarial vector: rewrite all 'A' expected+detected -> 'B' in BOTH CSVs.
        rt_rows = make_valid_rows()
        base_rows = make_valid_rows()
        for rows in (rt_rows, base_rows):
            for r in rows:
                if r[5] == "A":
                    r[5] = "B"
                if r[4] == "A":
                    r[4] = "B"
        self._assert_rejected(
            rt_rows,
            base_rows=base_rows,
            expected_err="expected symbol mismatch",
        )

    def test_reject_single_expected_tamper(self):
        rows = make_valid_rows()
        rows[0][5] = "2"  # valid DTMF char, but cycle 0 must be '1'
        self._assert_rejected(rows, expected_err="expected symbol mismatch")

    def test_reject_tone_gap_boundary_misalignment(self):
        # Case A: shorten tone from 10 frames to 9 (cycle 9 becomes '-')
        rows_short = make_valid_rows()
        rows_short[9][5] = "-"
        self._assert_rejected(rows_short, expected_err="expected symbol mismatch")

        # Case B: extend tone into gap (cycle 10 becomes '1')
        rows_long = make_valid_rows()
        rows_long[10][5] = "1"
        self._assert_rejected(rows_long, expected_err="expected symbol mismatch")

    def test_reject_sequence_order_shift(self):
        # Shift segment 1 (cycles 15..24) from '2' to '3' and update cycle 16 detected to '3'.
        rows = make_valid_rows()
        for c in range(15, 25):
            rows[c][5] = "3"
        rows[16][4] = "3"
        self._assert_rejected(rows, expected_err="expected symbol mismatch")

    def test_reject_quoted_trailing_newline_integer(self):
        rows = make_valid_rows()
        rows[0][6] = '"500\n"'
        self._assert_rejected(rows, expected_err="invalid integer")

    def test_reject_binary_corrupted_csv_cleanly(self):
        rt_path = os.path.join(self.tmpdir.name, "bin.csv")
        base_path = os.path.join(self.tmpdir.name, "baseline.csv")
        with open(rt_path, "wb") as f:
            f.write(b"\xff\xfe\x00corrupted_binary\n")
        write_csv(base_path, make_valid_rows())
        proc, out_dir = self._run_cli(rt_path, base_path)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("malformed CSV", proc.stderr)
        self.assertNotIn("Traceback", proc.stderr)
        self.assertFalse(os.path.exists(os.path.join(out_dir, "summary.txt")))

    def test_reject_bad_header(self):
        self._assert_rejected(
            make_valid_rows(),
            header=HEADER.replace("exec_us", "wrong_col"),
            expected_err="bad header",
        )

    def test_reject_empty_file(self):
        self._assert_rejected([], header=None, expected_err="bad header")

    def test_reject_header_only_no_rows(self):
        self._assert_rejected([], expected_err="no rows")

    def test_reject_missing_column(self):
        rows = make_valid_rows()
        rows[1] = rows[1][:-1]
        self._assert_rejected(rows, expected_err="expected 9 columns")

    def test_reject_extra_column(self):
        rows = make_valid_rows()
        rows[1].append("999")
        self._assert_rejected(rows, expected_err="expected 9 columns")

    def test_reject_blank_line_in_body(self):
        rows = make_valid_rows()
        rows.insert(2, "")
        self._assert_rejected(rows, expected_err="expected 9 columns")

    def test_reject_empty_numeric_field(self):
        rows = make_valid_rows()
        rows[0][6] = ""
        self._assert_rejected(rows, expected_err="invalid integer")

    def test_reject_non_strict_integer_formats(self):
        for bad_val in ("500.0", "500 ", " 500", "5_00", "+500", "abc"):
            with self.subTest(bad_val=bad_val):
                rows = make_valid_rows()
                rows[0][6] = bad_val
                self._assert_rejected(rows, expected_err="invalid integer")

    def test_reject_cycle_gap(self):
        rows = make_valid_rows()
        rows[2][0] = "3"
        self._assert_rejected(rows, expected_err="cycle mismatch")

    def test_reject_invalid_detected_symbol(self):
        for bad_sym in ("X", "", "12", "a"):
            with self.subTest(bad_sym=bad_sym):
                rows = make_valid_rows()
                rows[2][4] = bad_sym
                self._assert_rejected(rows, expected_err="invalid detected")

    def test_reject_invalid_expected_symbol(self):
        for bad_sym in ("Z", "", "12", "e", " "):
            with self.subTest(bad_sym=bad_sym):
                rows = make_valid_rows()
                rows[0][5] = bad_sym
                self._assert_rejected(rows, expected_err="invalid expected")

    def test_reject_negative_timestamp(self):
        rows = make_valid_rows()
        rows[0][1] = "-1000"
        self._assert_rejected(rows, expected_err="negative timestamp")

    def test_reject_start_before_release(self):
        rows = make_valid_rows()
        rel = int(rows[1][1])
        rows[1][2] = str(rel - 1)
        self._assert_rejected(rows, expected_err="timestamp order violation")

    def test_reject_end_before_start(self):
        rows = make_valid_rows()
        sta = int(rows[1][2])
        rows[1][3] = str(sta - 1)
        self._assert_rejected(rows, expected_err="timestamp order violation")

    def test_reject_non_monotonic_release(self):
        rows = make_valid_rows()
        rows[1][1] = rows[0][1]
        self._assert_rejected(rows, expected_err="not strictly monotonic")

    def test_reject_overlapping_cycles(self):
        rows = make_valid_rows()
        c0_sta = int(rows[0][2])
        c1_sta = int(rows[1][2])
        new_c0_end = c1_sta + 10_000
        rows[0][3] = str(new_c0_end)
        rows[0][7] = str((new_c0_end - c0_sta) // 1000)
        self._assert_rejected(rows, expected_err="overlaps previous cycle")

    def test_reject_period_schedule_shift(self):
        rows = make_valid_rows()
        new_rel = int(rows[0][1]) + PERIOD_NS + 1_000_000
        new_sta = new_rel + 500_000
        new_end = new_sta + 100_000
        rows[1][1] = str(new_rel)
        rows[1][2] = str(new_sta)
        rows[1][3] = str(new_end)
        rows[1][6] = str((new_sta - new_rel) // 1000)
        rows[1][7] = str((new_end - new_sta) // 1000)
        self._assert_rejected(rows, expected_err="violates period schedule")

    def test_reject_missing_resync_after_deadline_overrun(self):
        rows = make_valid_rows(overrun_cycle=0)
        c0_end = int(rows[0][3])
        bad_rel = int(rows[0][1]) + PERIOD_NS
        bad_sta = c0_end + 100_000
        bad_end = bad_sta + 100_000
        rows[1][1] = str(bad_rel)
        rows[1][2] = str(bad_sta)
        rows[1][3] = str(bad_end)
        rows[1][6] = str((bad_sta - bad_rel) // 1000)
        rows[1][7] = str((bad_end - bad_sta) // 1000)
        self._assert_rejected(rows, expected_err="violates period schedule")

    def test_reject_tampered_release_latency_us(self):
        rows = make_valid_rows()
        rows[1][6] = str(int(rows[1][6]) - 1)
        self._assert_rejected(rows, expected_err="release_latency_us mismatch")

    def test_reject_tampered_exec_us(self):
        rows = make_valid_rows()
        rows[1][7] = str(int(rows[1][7]) + 1)
        self._assert_rejected(rows, expected_err="exec_us mismatch")

    def test_reject_tampered_detection_latency_us(self):
        rows = make_valid_rows()
        rows[2][8] = str(int(rows[2][8]) - 10)
        self._assert_rejected(rows, expected_err="detection_latency_us mismatch")

    def test_reject_dash_detected_with_non_minus_one_latency(self):
        rows = make_valid_rows()
        rows[0][8] = "0"
        self._assert_rejected(rows, expected_err="requires detection_latency_us=-1")

    def test_reject_digit_detected_with_minus_one_latency(self):
        rows = make_valid_rows()
        rows[2][8] = "-1"
        self._assert_rejected(rows, expected_err="requires non-negative detection_latency_us")

    def test_reject_digit_detected_with_negative_latency_below_minus_one(self):
        rows = make_valid_rows()
        rows[2][8] = "-2"
        self._assert_rejected(rows, expected_err="requires non-negative detection_latency_us")

    def test_reject_detection_before_any_tone_onset(self):
        rows = make_valid_rows()
        rows[0][5] = "-"
        rows[0][4] = "1"
        rows[0][8] = "600"
        self._assert_rejected(rows, expected_err="expected symbol mismatch")

    def test_reject_row_count_mismatch(self):
        self._assert_rejected(
            make_valid_rows()[:-1],
            base_rows=make_valid_rows(),
            expected_err="row count mismatch",
        )

    def test_reject_expected_mismatch_between_rt_and_baseline(self):
        base_rows = make_valid_rows()
        base_rows[4][5] = "3"
        self._assert_rejected(
            make_valid_rows(),
            base_rows=base_rows,
            expected_err="expected symbol mismatch",
        )

    def test_reject_unsupported_period_ms(self):
        self._assert_rejected(
            make_valid_rows(),
            extra_args=["--period-ms", "10"],
            expected_err="--period-ms must be 20",
        )

    def test_reject_missing_input_file(self):
        missing = os.path.join(self.tmpdir.name, "does_not_exist.csv")
        base_path = os.path.join(self.tmpdir.name, "baseline.csv")
        write_csv(base_path, make_valid_rows())
        proc, out_dir = self._run_cli(missing, base_path)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("cannot open", proc.stderr)
        self.assertFalse(os.path.exists(os.path.join(out_dir, "summary.txt")))


if __name__ == "__main__":
    unittest.main(verbosity=2)
