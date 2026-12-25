/*
 * trace.h - load a `-T` trace and run it through the real analog state
 * machine. Shared by replay and rocksolve.
 *
 * This includes evtrill.c directly and stubs only the uinput writes, so
 * every decision is made by the same code the daemon runs. Include it first:
 * evtrill.c needs _GNU_SOURCE ahead of any system header.
 */
#ifndef EVTRILL_TOOLS_TRACE_H
#define EVTRILL_TOOLS_TRACE_H

#define _GNU_SOURCE
#include <math.h>

#include <libevdev/libevdev.h>
#include <libevdev/libevdev-uinput.h>

static void replay_emit(unsigned type, unsigned code, int value);
#define libevdev_uinput_write_event(d, t, c, v) replay_emit((t), (c), (v))

#define main evtrill_main
#include "evtrill.c"
#undef main

/* ------------------------------------------------------------------------ */
/* trace                                                                     */
/* ------------------------------------------------------------------------ */

typedef struct {
    long long us;
    float     mm[2];
} frame_t;

typedef struct {
    frame_t *f;
    size_t   n, cap;
    float    travel_mm;   /* from the trace header, 0 if absent */
    /* The thresholds the trace was played under, from its `# analog` line.
     * Only trusted when every one of them was there: a partial set would
     * mix recorded values with config_init's defaults. */
    analog_config_t rec;
    int      rec_seen;    /* bitmask of REC_* keys found */
    char     rec_path[4096];
    /* The `-T` header's clock anchors; 0 when absent, as in the corpus. */
    long long t0_mono_ns, t0_real_ns;
    /* `# latch_arm=deadline`: the daemon that played this had the debounce
     * timer. 0 for every trace recorded before it did - absence is a known
     * value here, the same way it is for a late-added threshold. */
    int      arm_deadline;
} trace_t;

/* `alias` is the name a field went by in older traces: bottom_out_mm sat
 * under rapid_trigger until it was renamed for the backplate it defines. */
static const struct {
    const char *key; size_t off; int is_int; const char *alias;
} rec_keys[] = {
    { "travel_mm",                   offsetof(analog_config_t, travel_mm),        0, NULL },
    { "actuation_mm",                offsetof(analog_config_t, actuation_mm),     0, NULL },
    { "rapid_trigger.enabled",       offsetof(analog_config_t, rt_enabled),       1, NULL },
    { "rapid_trigger.press_mm",      offsetof(analog_config_t, rt_press_mm),      0, NULL },
    { "rapid_trigger.release_mm",    offsetof(analog_config_t, rt_release_mm),    0, NULL },
    { "backplate_mm",                offsetof(analog_config_t, backplate_mm[0]),  0,
      "rapid_trigger.bottom_out_mm" },
    /* Added after the `# analog` line was. Everything below REC_REQUIRED is
     * OPTIONAL: a trace recorded before the field existed played under its
     * default, so absence is a known value rather than a gap, and treating
     * it as one would discard every older trace's recorded thresholds. */
    { "latch_debounce_ms",           offsetof(analog_config_t, latch_debounce_ms), 0, NULL },
    { "conditional_actuation_mm",    offsetof(analog_config_t, conditional_actuation_mm), 0, NULL },
    { "backplate_k1_mm",             offsetof(analog_config_t, backplate_mm[0]),  0, NULL },
    { "backplate_k2_mm",             offsetof(analog_config_t, backplate_mm[1]),  0, NULL },
};
#define N_REC_KEYS   (sizeof(rec_keys) / sizeof(rec_keys[0]))
#define REC_REQUIRED ((1 << 6) - 1)
#define REC_BP       5
#define REC_BP_K1    8
#define REC_BP_K2    9

/* `# analog k=v k=v ...`. Unknown keys are skipped, so a later -T can
 * record more without breaking this reader. */
static void trace_parse_analog(char *line, trace_t *tr) {
    char *save = NULL;
    for (char *tok = strtok_r(line, " \t\r\n", &save); tok;
         tok = strtok_r(NULL, " \t\r\n", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = '\0';
        for (size_t i = 0; i < N_REC_KEYS; i++) {
            if (strcmp(tok, rec_keys[i].key) &&
                (!rec_keys[i].alias || strcmp(tok, rec_keys[i].alias)))
                continue;
            if (i == REC_BP && (tr->rec_seen & (1 << REC_BP_K1))) {
                tr->rec_seen |= 1 << i;
                continue;
            }
            char *field = (char *)&tr->rec + rec_keys[i].off;
            if (rec_keys[i].is_int)
                *(int *)field = atoi(eq + 1);
            else
                *(float *)field = strtof(eq + 1, NULL);
            tr->rec_seen |= 1 << i;
        }
    }
    /* Symmetric and pre-asymmetry traces omit backplate_k2_mm; copy k1 so
     * both keys replay under the recorded scalar backplate_mm. */
    if ((tr->rec_seen & (1 << REC_BP)) && !(tr->rec_seen & (1 << REC_BP_K2)))
        tr->rec.backplate_mm[1] = tr->rec.backplate_mm[0];
}

static int trace_load(const char *path, trace_t *tr) {
    FILE *fp = strcmp(path, "-") ? fopen(path, "r") : stdin;
    if (!fp) {
        fprintf(stderr, "replay: %s: %s\n", path, strerror(errno));
        return -1;
    }
    char line[1024];
    memset(tr, 0, sizeof(*tr));

    while (fgets(line, sizeof(line), fp)) {
        if (line[0] == '#') {
            sscanf(line, "# travel_mm=%f", &tr->travel_mm);
            sscanf(line, "# t0_monotonic_ns=%lld", &tr->t0_mono_ns);
            sscanf(line, "# t0_realtime_ns=%lld", &tr->t0_real_ns);
            if (!strncmp(line, "# latch_arm=deadline", 20) &&
                strchr("\r\n", line[20]))
                tr->arm_deadline = 1;
            if (!strncmp(line, "# analog ", 9))
                trace_parse_analog(line + 9, tr);
            else if (!strncmp(line, "# config_path=", 14)) {
                snprintf(tr->rec_path, sizeof(tr->rec_path), "%s", line + 14);
                tr->rec_path[strcspn(tr->rec_path, "\r\n")] = '\0';
            }
            continue;
        }
        long long us;
        float     a, b;
        if (sscanf(line, "%lld,%f,%f", &us, &a, &b) != 3)
            continue;                       /* header row, blank, junk */
        if (tr->n == tr->cap) {
            size_t cap = tr->cap ? tr->cap * 2 : 4096;
            frame_t *g = realloc(tr->f, cap * sizeof(*g));
            if (!g) { fprintf(stderr, "replay: oom\n"); return -1; }
            tr->f = g;
            tr->cap = cap;
        }
        tr->f[tr->n].us    = us;
        tr->f[tr->n].mm[0] = a;
        tr->f[tr->n].mm[1] = b;
        tr->n++;
    }
    if (fp != stdin) fclose(fp);
    if (!tr->n) {
        fprintf(stderr, "replay: %s: no frames\n", path);
        return -1;
    }
    return 0;
}

/* Did the trace record every threshold it was played under? */
static int trace_recorded(const trace_t *tr) {
    return (tr->rec_seen & REC_REQUIRED) == REC_REQUIRED;
}

/* Put the trace's recorded thresholds into `cfg`. Everything replay_run
 * reads is in the recorded set, so no config file is needed. */
static void trace_apply_recorded(const trace_t *tr, oid_config_t *cfg) {
    for (size_t i = 0; i < N_REC_KEYS; i++)
        memcpy((char *)&cfg->analog + rec_keys[i].off,
               (const char *)&tr->rec + rec_keys[i].off,
               rec_keys[i].is_int ? sizeof(int) : sizeof(float));
    analog_config_resolve(&cfg->analog);
}

/* ------------------------------------------------------------------------ */
/* one pass over the trace, through the daemon's own functions               */
/* ------------------------------------------------------------------------ */

typedef struct {
    unsigned  arms;
    unsigned  notes;            /* key-downs the kernel passes on */
    unsigned  dropped;          /* no-change writes the kernel swallows */
    long long first_arm_us;
} run_t;

static run_t      g_run;
static int        g_verbose;
static long long  g_now_us;
/* Judge the debounce on reports alone, as a daemon with no timer did. Set
 * once in main() and copied onto every pass's device, the sweep's included. */
static int        g_arm_on_report;

/* -e: the event stream. NULL when not asked for, and during the sweep, whose
 * passes are hypotheticals rather than the session. */
static FILE               *g_events;
static const analog_pair_t *g_ad;         /* the pass in progress */
static int                 g_logged_armed;
static long long           g_origin_us;   /* the trace's first report */

/* Log the latch if it moved since the last row. analog_latch_set flips
 * `armed` BEFORE it writes the reconciling releases, so calling this ahead of
 * each write puts the latch row first - the releases are its consequence and
 * read that way. It runs again after every report for a flip that wrote
 * nothing. Hooked here rather than in evtrill.c: the field is the truth,
 * and the daemon needs no knowledge of this tool. */
static void events_latch_sync(void) {
    if (!g_events || !g_ad || g_ad->armed == g_logged_armed)
        return;
    g_logged_armed = g_ad->armed;
    fprintf(g_events, "%lld,armed,%d\n", g_now_us - g_origin_us,
            g_logged_armed);
}

/* Called for every note, after the kernel's filter. NULL when not asked for.
 * The hook reads the time from g_now_us and the pair from g_ad, whose machine
 * already holds the edge that made the note. */
static void (*g_on_note)(void);

/* The virtual keyboard as the REST OF THE SYSTEM sees it, not as the daemon
 * writes it.
 *
 * A write to /dev/uinput is not an event. It goes through the kernel's
 * input_handle_event(), which for EV_KEY drops any 0/1 whose value already
 * matches the key's current state - only autorepeat (2) bypasses that. The
 * daemon leans on this on purpose: machine_apply's S_RELEASE/S_PRESS arm writes
 * an up/down pair unconditionally, and analog_machine_edge documents that when
 * the dipping key is the one whose note stepped aside as the latch armed,
 * BOTH halves land on keys already in that state and the kernel eats them.
 * That is called out there as "the common case, not a corner" - it is every
 * lift out of a rock on one side.
 *
 * Counting raw writes therefore over-reports notes against what a reader of
 * the virtual keyboard actually receives, and it over-reports them precisely in
 * the gesture this branch exists for. So mirror the filter here: replay is
 * only worth anything if its number is the number you could have measured off
 * the device. */
static unsigned char g_vkey[KEY_MAX + 1];

static void replay_emit(unsigned type, unsigned code, int value) {
    if (type != EV_KEY || code > KEY_MAX)
        return;
    events_latch_sync();
    if (value == 2)                     /* autorepeat bypasses the state test */
        return;
    if (!!g_vkey[code] == !!value) {    /* no change: the kernel drops it */
        g_run.dropped++;
        return;
    }
    g_vkey[code] = value ? 1 : 0;
    if (value) {
        g_run.notes++;
        if (g_on_note)
            g_on_note();
    }
    /* After the filter, so the stream is what the device delivered. */
    if (g_events) {
        const char *nm = libevdev_event_code_get_name(EV_KEY, code);
        if (nm)
            fprintf(g_events, "%lld,%s,%d\n", g_now_us - g_origin_us, nm,
                    value ? 1 : 0);
        else
            fprintf(g_events, "%lld,%u,%d\n", g_now_us - g_origin_us, code,
                    value ? 1 : 0);
    }
}

static void replay_run(const trace_t *tr, const oid_config_t *cfg,
                       run_t *out) {
    /* One pair - the one -T records - since a trace is two keys wide. */
    analog_pair_t ad;
    memset(&ad, 0, sizeof(ad));
    ad.idx           = cfg_trace_pair(cfg);
    ad.arm_on_report = g_arm_on_report;
    memset(&g_run, 0, sizeof(g_run));
    memset(g_vkey, 0, sizeof(g_vkey));   /* the sweep re-runs this pass */
    g_run.first_arm_us = -1;
    g_log_quiet = 1;                     /* -v lists the latches instead */
    g_ad          = &ad;
    g_logged_armed = 0;
    g_origin_us   = tr->f[0].us;

    for (size_t i = 0; i < tr->n; i++) {
        int   was = ad.armed;

        /* The daemon's latch-debounce timer. The board reports on change, so
         * a still plant leaves a gap in the trace and the daemon arms from a
         * timerfd inside it; fire it at its deadline here so the arm lands
         * at the same time it would live. analog_report would arm anyway
         * when the next report arrives, but stamped late. Under
         * `arm_on_report` there is never a deadline and this is skipped:
         * that daemon had no timer to fire. */
        uint64_t dl;
        if (analog_latch_deadline(&ad, cfg, &dl) &&
            dl <= (uint64_t)tr->f[i].us * 1000ull) {
            g_now_us = (long long)(dl / 1000ull);
            analog_latch_tick(&ad, cfg, dl);
            events_latch_sync();
            if (ad.armed) {
                long long at = g_now_us - tr->f[0].us;
                g_run.arms++;
                if (g_run.first_arm_us < 0)
                    g_run.first_arm_us = at;
                if (g_verbose)
                    printf("  latched at %8.3fs   (debounce timer, no report)\n",
                           at / 1e6);
            }
            was = ad.armed;
        }
        g_now_us = tr->f[i].us;

        /* The daemon's own per-report path, not a restatement of it - the
         * ordering inside analog_report is load-bearing and a copy here
         * would be free to drift while still passing replay's own checks. */
        float depth[2] = { tr->f[i].mm[0], tr->f[i].mm[1] };
        /* The trace's own timestamp, so the placement path sees real
         * inter-report spacing rather than a synthetic constant. */
        analog_report(&ad, cfg, depth, (uint64_t)tr->f[i].us * 1000ull);
        events_latch_sync();

        if (!was && ad.armed) {
            /* From the first report, not from `us` = 0: an anchored trace
             * counts `us` from the header's t0, a little before that. */
            long long at = tr->f[i].us - tr->f[0].us;
            g_run.arms++;
            if (g_run.first_arm_us < 0)
                g_run.first_arm_us = at;
            if (g_verbose)
                printf("  latched at %8.3fs   k1=%.2fmm  k2=%.2fmm\n",
                       at / 1e6, (double)tr->f[i].mm[0],
                       (double)tr->f[i].mm[1]);
        }
    }
    g_log_quiet = 0;
    g_ad = NULL;
    *out = g_run;
}

#endif
