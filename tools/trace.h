/*
 * trace.h - load a `-T` trace, for the tools that read them.
 *
 * Brings in evtrill.c itself, so what the tools run is the daemon's own code.
 * A tool that wants the virtual keyboard's output stubs
 * libevdev_uinput_write_event before including this.
 */
#ifndef EVTRILL_TOOLS_TRACE_H
#define EVTRILL_TOOLS_TRACE_H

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

#endif
