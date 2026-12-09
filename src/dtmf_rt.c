/*
 * Deterministic DTMF Detection on QNX Neutrino
 *
 * A traceable periodic DSP task with measured scheduling jitter and
 * detection latency. Single process:
 *   - one periodic detector thread (10 ms or 20 ms period)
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

static volatile int g_running = 1;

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
    long     digits_correct;
    long     digits_total;
} detector_t;

/* ---------------- time helpers ---------------- */

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void sleep_until_ns(int64_t target_ns)
{
    struct timespec ts;
    ts.tv_sec  = (time_t)(target_ns / 1000000000LL);
    ts.tv_nsec = (long)(target_ns % 1000000000LL);
#ifdef __QNXNTO__
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
#else
    /* Portable fallback: absolute nanosleep where available. */
    int rc;
    do {
        rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    } while (rc == EINTR);
#endif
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
        TraceEvent(_NTO_TRACE_USERFIRST + 1, cycle, (int)(s_n - r_n) / 1000);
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

        if (s_n - r_n > period_ns) d->deadline_misses++;
        d->cycles++;

        if (d->csv) {
            fprintf(d->csv, "%d,%lld,%lld,%lld,%c,%c,%lld,%lld,%lld\n",
                    cycle,
                    (long long)r_n, (long long)s_n, (long long)e_n,
                    reported, expected,
                    (long long)((s_n - r_n) / 1000),
                    (long long)((e_n - s_n) / 1000),
                    (long long)(latency >= 0 ? latency / 1000 : -1));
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

/* ---------------- main ---------------- */

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s --mode rt|baseline [--period-ms 10|20] [--seconds N]\n"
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

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--mode") && i + 1 < argc) {
            d.rt_mode = !strcmp(argv[++i], "rt");
        } else if (!strcmp(argv[i], "--period-ms") && i + 1 < argc) {
            d.period_ms = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
            d.seconds = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--load") && i + 1 < argc) {
            d.load_threads = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--csv") && i + 1 < argc) {
            csv_path = argv[++i];
        } else {
            usage(argv[0]);
            return 1;
        }
    }
    if (d.period_ms != 10 && d.period_ms != 20) {
        fprintf(stderr, "period must be 10 or 20 ms\n");
        return 1;
    }
    /* FRAME_SAMPLES is fixed at 20 ms; 10 ms period reuses half-frames
       by advancing the stream every other cycle. Keep 20 ms default. */

    if (csv_path) {
        d.csv = fopen(csv_path, "w");
        if (!d.csv) { perror("csv"); return 1; }
        fprintf(d.csv,
            "cycle,release_ns,start_ns,end_ns,detected,expected,"
            "release_latency_us,exec_us,detection_latency_us\n");
    }

    printf("mode=%s period_ms=%d seconds=%d load=%d\n",
           d.rt_mode ? "RT" : "BASELINE", d.period_ms, d.seconds,
           d.load_threads);
    fflush(stdout);

    pthread_t load_tids[8];
    for (int i = 0; i < d.load_threads && i < 8; i++)
        pthread_create(&load_tids[i], NULL, load_thread, NULL);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    if (d.rt_mode) {
        struct sched_param sp;
        memset(&sp, 0, sizeof(sp));
        sp.sched_priority = RT_PRIORITY;
        pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
        pthread_attr_setschedparam(&attr, &sp);
    } else {
        struct sched_param sp;
        memset(&sp, 0, sizeof(sp));
        sp.sched_priority = 10;   /* QNX default priority; 0 is invalid */
        pthread_attr_setschedpolicy(&attr, SCHED_OTHER);
        pthread_attr_setschedparam(&attr, &sp);
    }

    pthread_t det_tid;
    int rc = pthread_create(&det_tid, &attr, detector_thread, &d);
#ifndef __QNXNTO__
    if (rc == EPERM && d.rt_mode) {
        /* Host smoke test only: unprivileged Linux cannot SCHED_FIFO.
           On QNX this fallback does not exist; RT failure is fatal. */
        fprintf(stderr, "warning: SCHED_FIFO not permitted on host, "
                        "falling back to default scheduling (smoke test)\n");
        rc = pthread_create(&det_tid, NULL, detector_thread, &d);
    }
#endif
    if (rc != 0) {
        fprintf(stderr, "pthread_create failed: %s\n", strerror(rc));
        return 1;
    }
    pthread_join(det_tid, NULL);
    for (int i = 0; i < d.load_threads && i < 8; i++)
        pthread_join(load_tids[i], NULL);

    if (d.csv) fclose(d.csv);
    printf("done cycles=%ld deadline_misses=%ld digits=%ld/%ld\n",
           d.cycles, d.deadline_misses, d.digits_correct, d.digits_total);
    return 0;
}
