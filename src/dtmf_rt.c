/*
 * Deterministic DTMF Detection on QNX Neutrino
 *
 * A traceable periodic DSP task with measured scheduling jitter and
 * detection latency. Single process:
 *   - one periodic detector thread (20 ms period; the only supported period)
 *   - each period: take one frame of pre-generated DTMF samples,
 *     run Goertzel on the 8 DTMF frequencies over a sliding window,
 *     decide the digit, record release/start/end timestamps
 *   - RT mode:       SCHED_FIFO, high priority
 *   - BASELINE mode: SCHED_OTHER, default priority
 *   - optional fixed CPU load threads (identical in both modes)
 *
 * Same code, same input, same load: only the scheduling mode changes.
 *
 * Output: live lines on stdout plus a CSV log for offline analysis.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>

#ifdef __QNXNTO__
#include <sys/neutrino.h>
#include <sys/trace.h>
#endif

#include "dtmf_samples.h"

/* ---------------- configuration ---------------- */

#define SAMPLE_RATE_HZ   8000
#define FRAME_SAMPLES    160            /* 20 ms per frame at 8 kHz */
#define WINDOW_SAMPLES   320            /* Goertzel window: 2 frames */
#define DEFAULT_PERIOD_MS 20
#define DEFAULT_SECONDS   60
#define RT_PRIORITY      60             /* QNX priorities: 1..255   */

static const double ROW_FREQ[4] = {697.0, 770.0, 852.0, 941.0};
static const double COL_FREQ[4] = {1209.0, 1336.0, 1477.0, 1633.0};
static const char KEYPAD[4][4] = {
    {'1', '2', '3', 'A'},
    {'4', '5', '6', 'B'},
    {'7', '8', '9', 'C'},
    {'*', '0', '#', 'D'}
};

/* Detection thresholds (relative, tuned on the embedded samples). */
#define MAG_THRESHOLD     0.18   /* fraction of full-scale window energy */
#define DOMINANCE_RATIO   2.0    /* best must beat second-best by this    */

/* ---------------- shared state ---------------- */

static _Atomic int g_running = 1;
static _Atomic int g_io_error = 0;

typedef struct {
    int      cycle;
    int64_t  release_ns;    /* scheduled release r_n */
    int64_t  start_ns;      /* actual start     s_n */
    int64_t  end_ns;        /* actual end       e_n */
    char     detected;      /* digit decided this cycle ('-' = none) */
    char     expected;      /* digit scheduled in the input stream   */
    int64_t  detect_latency_ns; /* output time - tone onset release  */
} cycle_record_t;

typedef struct {
    int      period_ms;
    int      seconds;
    int      rt_mode;       /* 1 = RT, 0 = BASELINE */
    int      load_threads;
    FILE    *csv;
    /* detector state */
    int16_t  window[WINDOW_SAMPLES];
    int      window_filled;
    char     last_reported;
    int      stable_count;
    char     candidate;
    int64_t  tone_onset_release_ns;
    char     onset_digit;
    long     cycles;
    long     deadline_misses;
    long     start_late;
    long     digits_correct;
    long     digits_total;
    long     trace_event_failures;
} detector_t;

/* ---------------- time helpers ---------------- */

static int64_t now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        perror("clock_gettime(CLOCK_MONOTONIC)");
        fflush(stderr);
        _exit(1); /* timestamps are the evidence; never fabricate them */
    }
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void sleep_until_ns(int64_t target_ns)
{
    struct timespec ts;
    ts.tv_sec  = (time_t)(target_ns / 1000000000LL);
    ts.tv_nsec = (long)(target_ns % 1000000000LL);
    int rc;
    do {
        rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    } while (rc == EINTR); /* absolute time: retry same target */
    if (rc != 0) {
        fprintf(stderr, "clock_nanosleep failed: %s\n", strerror(rc));
        fflush(stderr);
        _exit(1); /* a missed release must not pass as a valid cycle */
    }
}

/* ---------------- Goertzel ---------------- */

#define DTMF_PI 3.14159265358979323846

static double goertzel_mag(const int16_t *x, int n, double freq)
{
    double omega = 2.0 * DTMF_PI * freq / SAMPLE_RATE_HZ;
    double coeff = 2.0 * cos(omega);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    for (int i = 0; i < n; i++) {
        s0 = (double)x[i] / 32768.0 + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    double power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
    return power > 0.0 ? sqrt(power) / (n / 2.0) : 0.0;
}

static char detect_digit(const int16_t *window, int n)
{
    double row_mag[4], col_mag[4];
    int best_row = 0, best_col = 0;
    for (int i = 0; i < 4; i++) {
        row_mag[i] = goertzel_mag(window, n, ROW_FREQ[i]);
        col_mag[i] = goertzel_mag(window, n, COL_FREQ[i]);
        if (row_mag[i] > row_mag[best_row]) best_row = i;
        if (col_mag[i] > col_mag[best_col]) best_col = i;
    }
    double second_row = 0.0, second_col = 0.0;
    for (int i = 0; i < 4; i++) {
        if (i != best_row && row_mag[i] > second_row) second_row = row_mag[i];
        if (i != best_col && col_mag[i] > second_col) second_col = col_mag[i];
    }
    if (row_mag[best_row] < MAG_THRESHOLD || col_mag[best_col] < MAG_THRESHOLD)
        return '-';
    if (row_mag[best_row] < DOMINANCE_RATIO * second_row) return '-';
    if (col_mag[best_col] < DOMINANCE_RATIO * second_col) return '-';
    return KEYPAD[best_row][best_col];
}

/* ---------------- input stream ----------------
 * The embedded stream is a fixed sequence of digits, each tone held
 * TONE_FRAMES frames followed by GAP_FRAMES frames of silence.
 * expected_digit_at() mirrors the generator (tools/gen_samples.py).
 */
static char expected_digit_at(int frame_index)
{
    int seg = frame_index / (DTMF_TONE_FRAMES + DTMF_GAP_FRAMES);
    int pos = frame_index % (DTMF_TONE_FRAMES + DTMF_GAP_FRAMES);
    if (pos >= DTMF_TONE_FRAMES) return '-';
    return DTMF_SEQUENCE[seg % DTMF_SEQUENCE_LEN];
}

/* ---------------- load threads ---------------- */

static void *load_thread(void *arg)
{
    (void)arg;
    volatile double acc = 0.0;
    while (g_running) {
        for (int i = 0; i < 20000; i++)
            acc += sin((double)i) * cos((double)i);
        if (acc > 1e18) acc = 0.0;   /* keep the loop honest */
    }
    return NULL;
}

/* ---------------- detector thread ---------------- */

static void *detector_thread(void *arg)
{
    detector_t *d = (detector_t *)arg;
    int64_t period_ns = (int64_t)d->period_ms * 1000000LL;
    int total_cycles = (d->seconds * 1000) / d->period_ms;

    int64_t next_release = now_ns() + period_ns;

    for (int cycle = 0; cycle < total_cycles && g_running; cycle++) {
        int64_t r_n = next_release;
        sleep_until_ns(r_n);
        int64_t s_n = now_ns();

#ifdef __QNXNTO__
        if (TraceEvent((int)_NTO_TRACE_INSERTSUSEREVENT,
                       (unsigned)(_NTO_TRACE_USERFIRST + 1),
                       (unsigned)cycle,
                       (unsigned)((s_n - r_n) / 1000)) < 0) {
            d->trace_event_failures++;
        }
#endif

        /* take one frame from the embedded stream */
        const int16_t *frame =
            &DTMF_STREAM[(cycle % DTMF_STREAM_FRAMES) * FRAME_SAMPLES];
        memmove(d->window, d->window + FRAME_SAMPLES,
                (WINDOW_SAMPLES - FRAME_SAMPLES) * sizeof(int16_t));
        memcpy(d->window + (WINDOW_SAMPLES - FRAME_SAMPLES), frame,
               FRAME_SAMPLES * sizeof(int16_t));
        if (d->window_filled < WINDOW_SAMPLES) d->window_filled += FRAME_SAMPLES;

        char raw = '-';
        if (d->window_filled >= WINDOW_SAMPLES)
            raw = detect_digit(d->window, WINDOW_SAMPLES);

        /* debounce: report a digit after 2 stable cycles */
        char reported = '-';
        if (raw == d->candidate) d->stable_count++;
        else { d->candidate = raw; d->stable_count = 1; }
        if (d->candidate != '-' && d->stable_count >= 2 &&
            d->candidate != d->last_reported) {
            reported = d->candidate;
            d->last_reported = d->candidate;
        }
        if (raw == '-') d->last_reported = '-';

        int64_t e_n = now_ns();

        char expected = expected_digit_at(cycle);
        if (expected != '-' && expected != d->onset_digit) {
            d->onset_digit = expected;
            d->tone_onset_release_ns = r_n;
        }
        if (expected == '-') d->onset_digit = '-';

        int64_t latency = -1;
        if (reported != '-') {
            latency = e_n - d->tone_onset_release_ns;
            d->digits_total++;
            if (reported == expected) d->digits_correct++;
        }

        if (e_n > r_n + period_ns) d->deadline_misses++; /* completion deadline */
        if (s_n - r_n > period_ns) d->start_late++;
        d->cycles++;

        if (d->csv) {
            if (fprintf(d->csv, "%d,%lld,%lld,%lld,%c,%c,%lld,%lld,%lld\n",
                    cycle,
                    (long long)r_n, (long long)s_n, (long long)e_n,
                    reported, expected,
                    (long long)((s_n - r_n) / 1000),
                    (long long)((e_n - s_n) / 1000),
                    (long long)(latency >= 0 ? latency / 1000 : -1)) < 0) {
                g_io_error = 1; g_running = 0;
            }
        }
        if (reported != '-' || cycle % 50 == 0) {
            printf("cycle=%d detected=%c release_jitter_us=%lld "
                   "exec_us=%lld detection_latency_us=%lld\n",
                   cycle, reported,
                   (long long)((s_n - r_n) / 1000),
                   (long long)((e_n - s_n) / 1000),
                   (long long)(latency >= 0 ? latency / 1000 : -1));
            fflush(stdout);
        }

        next_release += period_ns;
        /* if we fell a full period behind, resync instead of bursting */
        if (next_release < e_n) next_release = e_n + period_ns;
    }
    g_running = 0;
    return NULL;
}

/* ---------------- thread join helpers ---------------- */

static int join_thread(pthread_t tid, const char *name, int index)
{
    int rc = pthread_join(tid, NULL);
    if (rc != 0) {
        if (index >= 0) {
            fprintf(stderr, "pthread_join(%s %d) failed: %s\n",
                    name, index, strerror(rc));
        } else {
            fprintf(stderr, "pthread_join(%s) failed: %s\n",
                    name, strerror(rc));
        }
    }
    return rc;
}

static int join_all_threads(const pthread_t *det_tid,
                            int load_started, const pthread_t *load_tids,
                            int stop_first)
{
    int join_failed = 0;

    if (stop_first) {
        g_running = 0;
    }
    if (det_tid != NULL) {
        if (join_thread(*det_tid, "detector", -1) != 0) {
            join_failed = 1;
            /* Ensure load threads (and detector if still alive) are signaled to stop. */
            g_running = 0;
        }
    } else {
        /* No detector thread will clear g_running; stop load threads before joining. */
        g_running = 0;
    }
    for (int i = 0; i < load_started; i++) {
        if (join_thread(load_tids[i], "load", i) != 0) {
            join_failed = 1;
        }
    }
    return join_failed;
}

/* ---------------- main ---------------- */

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s --mode rt|baseline [--period-ms 20] [--seconds N]\n"
        "          [--load N] [--csv FILE]\n", prog);
}

int main(int argc, char **argv)
{
    detector_t d;
    memset(&d, 0, sizeof(d));
    d.period_ms = DEFAULT_PERIOD_MS;
    d.seconds = DEFAULT_SECONDS;
    d.rt_mode = 1;
    d.load_threads = 2;
    d.last_reported = '-';
    d.candidate = '-';
    d.onset_digit = '-';
    const char *csv_path = NULL;

    int mode_seen = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--mode") && i + 1 < argc) {
            const char *m = argv[++i]; mode_seen = 1;
            if (!strcmp(m, "rt")) d.rt_mode = 1;
            else if (!strcmp(m, "baseline")) d.rt_mode = 0;
            else { fprintf(stderr, "mode must be rt or baseline\n"); return 1; }
        } else if (!strcmp(argv[i], "--period-ms") && i + 1 < argc) {
            const char *arg = argv[++i]; char *end; long v = strtol(arg, &end, 10);
            if (end == arg || *end || v != 20) { fprintf(stderr, "only --period-ms 20 is supported (frame is 20 ms)\n"); return 1; }
            d.period_ms = (int)v;
        } else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
            const char *arg = argv[++i]; char *end; long v = strtol(arg, &end, 10);
            if (end == arg || *end || v <= 0 || v > 3600) { fprintf(stderr, "seconds must be 1..3600\n"); return 1; }
            d.seconds = (int)v;
        } else if (!strcmp(argv[i], "--load") && i + 1 < argc) {
            const char *arg = argv[++i]; char *end; long v = strtol(arg, &end, 10);
            if (end == arg || *end || v < 0 || v > 8) { fprintf(stderr, "load must be 0..8\n"); return 1; }
            d.load_threads = (int)v;
        } else if (!strcmp(argv[i], "--csv") && i + 1 < argc) {
            csv_path = argv[++i];
        } else { usage(argv[0]); return 1; }
    }
    if (!mode_seen) { usage(argv[0]); return 1; }

    if (csv_path) {
        d.csv = fopen(csv_path, "w");
        if (!d.csv) { perror("csv"); return 1; }
        if (fprintf(d.csv,
            "cycle,release_ns,start_ns,end_ns,detected,expected,"
            "release_latency_us,exec_us,detection_latency_us\n") < 0) {
            perror("csv header");
            if (fclose(d.csv) != 0) perror("csv close");
            return 1;
        }
    }

    printf("mode=%s period_ms=%d seconds=%d load=%d\n",
           d.rt_mode ? "RT" : "BASELINE", d.period_ms, d.seconds,
           d.load_threads);
    fflush(stdout);

    pthread_t load_tids[8];
    int load_started = 0;
    pthread_attr_t attr;
    int attr_initialized = 0;
    pthread_t det_tid;
    int det_started = 0;
    int failed = 0;

    for (int i = 0; i < d.load_threads; i++) {
        int lrc = pthread_create(&load_tids[i], NULL, load_thread, NULL);
        if (lrc != 0) {
            fprintf(stderr, "load pthread_create %d failed: %s\n", i, strerror(lrc));
            failed = 1;
            goto cleanup;
        }
        load_started++;
    }
    printf("load_threads_started=%d\n", load_started); fflush(stdout);

    int arc = pthread_attr_init(&attr);
    if (arc != 0) {
        fprintf(stderr, "pthread_attr_init failed: %s\n", strerror(arc));
        failed = 1;
        goto cleanup;
    }
    attr_initialized = 1;

    arc = pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    if (arc != 0) {
        fprintf(stderr, "pthread_attr_setinheritsched failed: %s\n", strerror(arc));
        failed = 1;
        goto cleanup;
    }

    int want_policy = d.rt_mode ? SCHED_FIFO : SCHED_OTHER;
    int want_prio;
    {
        struct sched_param sp; memset(&sp, 0, sizeof(sp));
#ifdef __QNXNTO__
        sp.sched_priority = d.rt_mode ? RT_PRIORITY : 10; /* QNX default */
#else
        sp.sched_priority = d.rt_mode ? RT_PRIORITY : 0;  /* Linux SCHED_OTHER */
#endif
        want_prio = sp.sched_priority;
        int policy = want_policy;
        arc = pthread_attr_setschedpolicy(&attr, policy);
        if (arc != 0) {
            fprintf(stderr, "pthread_attr_setschedpolicy policy=%d failed: %s (no silent downgrade)\n",
                    policy, strerror(arc));
            failed = 1;
            goto cleanup;
        }
        arc = pthread_attr_setschedparam(&attr, &sp);
        if (arc != 0) {
            fprintf(stderr, "pthread_attr_setschedparam policy=%d prio=%d failed: %s (no silent downgrade)\n",
                    policy, sp.sched_priority, strerror(arc));
            failed = 1;
            goto cleanup;
        }
        printf("detector_sched policy=%s priority=%d\n",
               d.rt_mode ? "SCHED_FIFO" : "SCHED_OTHER", sp.sched_priority);
        fflush(stdout);
    }

    int host_fallback = 0;
    int rc = pthread_create(&det_tid, &attr, detector_thread, &d);
#ifndef __QNXNTO__
    if (rc == EPERM && d.rt_mode) {
        /* Host smoke test only: unprivileged Linux cannot SCHED_FIFO.
           On QNX this fallback does not exist; RT failure is fatal. */
        fprintf(stderr, "warning: SCHED_FIFO not permitted on host, "
                        "falling back to default scheduling (smoke test)\n");
        host_fallback = 1;
        rc = pthread_create(&det_tid, NULL, detector_thread, &d);
    }
#endif
    if (rc != 0) {
        fprintf(stderr, "pthread_create failed: %s\n", strerror(rc));
        failed = 1;
        goto cleanup;
    }
    det_started = 1;

    if (attr_initialized) {
        int drc = pthread_attr_destroy(&attr);
        attr_initialized = 0;
        if (drc != 0) {
            fprintf(stderr, "pthread_attr_destroy failed: %s\n", strerror(drc));
            failed = 1;
            goto cleanup;
        }
    }

    /* Read back what the detector thread actually got; the requested
       policy/priority alone does not prove the RT configuration ran. */
    {
        int actual_policy; struct sched_param actual;
        int grc = pthread_getschedparam(det_tid, &actual_policy, &actual);
        if (grc != 0) {
            fprintf(stderr, "pthread_getschedparam failed: %s\n", strerror(grc));
            failed = 1;
            goto cleanup;
        }
        printf("detector_sched_actual policy=%d priority=%d (requested policy=%d priority=%d)\n",
               actual_policy, actual.sched_priority, want_policy, want_prio);
        fflush(stdout);
        if (!host_fallback &&
            (actual_policy != want_policy || actual.sched_priority != want_prio)) {
            fprintf(stderr, "detector scheduling mismatch: got policy=%d prio=%d, "
                            "wanted policy=%d prio=%d; results would not be %s\n",
                    actual_policy, actual.sched_priority, want_policy, want_prio,
                    d.rt_mode ? "RT" : "BASELINE");
            failed = 1;
            goto cleanup;
        }
    }

cleanup:
    if (attr_initialized) {
        int drc = pthread_attr_destroy(&attr);
        attr_initialized = 0;
        if (drc != 0) {
            fprintf(stderr, "pthread_attr_destroy failed: %s\n", strerror(drc));
            failed = 1;
        }
    }

    int join_failed = join_all_threads(det_started ? &det_tid : NULL,
                                       load_started, load_tids, failed);
    if (join_failed) {
        fprintf(stderr, "thread join failed; refusing to close CSV or report completion\n");
        fflush(stderr);
        _exit(1);
    }

    int close_rc = 0;
    if (d.csv) {
        close_rc = fclose(d.csv);
        d.csv = NULL;
        if (close_rc != 0) {
            perror("csv close");
        }
    }

    if (failed) {
        return 1;
    }
    if (g_io_error || close_rc != 0) {
        fprintf(stderr, "CSV write/close failed; results are NOT valid\n");
        return 1;
    }
    if (d.trace_event_failures > 0) {
        fprintf(stderr, "TraceEvent failed %ld times; trace evidence is NOT valid\n",
                d.trace_event_failures);
        return 1;
    }

    printf("done cycles=%ld deadline_misses=%ld start_late=%ld digits=%ld/%ld trace_event_failures=%ld\n",
           d.cycles, d.deadline_misses, d.start_late, d.digits_correct, d.digits_total,
           d.trace_event_failures);
    fflush(stdout);
    return 0;
}
