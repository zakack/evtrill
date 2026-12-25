/*
 * rocksolve - find the `backplate_mm: [k1, k2]` that makes a rock even.
 * A prototype: it works on saved traces and only prints.
 *
 * A rock is a cycle of four notes, and so of four gaps:
 *
 *   k1 up    k1 lifts off the backplate  -> k1 lands
 *   k1 down  k1 lands                    -> k2 lifts
 *   k2 up    k2 lifts                    -> k2 lands
 *   k2 down  k2 lands                    -> k1 lifts
 *
 * A wider backplate makes its key leave later and arrive earlier, which
 * shortens that key's "up" gap and lengthens the "down" gaps on either side.
 * An even rock is four equal gaps.
 *
 * Traces are recorded without hearing the notes, so no single cycle is
 * trusted. Each gap is measured against its own cycle's length, which takes
 * the tempo out, and what is left splits in two:
 *
 *   bias    the average over cycles: the same gap long every time. This is
 *           what a backplate can correct, and what the solver minimises.
 *   wobble  the spread around that average. No threshold removes it; it says
 *           how far the bias can be trusted, and past a limit the take is
 *           skipped.
 *
 * A take is one armed stretch, plant to lift-off, so a trace can hold many.
 * Every candidate is a full pass through the daemon's own state machine, and
 * has to reproduce the same strokes as the thresholds the trace was played
 * under. The plant and the final lift-off are not part of the rhythm and are
 * left out.
 *
 *   build:  cmake --build build --target rocksolve
 *   usage:  ./build/rocksolve [-c CONFIG] [-m MM] [-w PCT] TRACE.csv...
 */
#include "trace.h"

#define STEP_MM     0.05f
#define MIN_CYCLES  3       /* fewer cannot tell bias from wobble */
#define MIN_GAIN    0.01    /* of a gap; a smaller gain is not worth a change */
#define WANT_TAKES  3       /* good takes before a suggestion is more than
                             * provisional */

/* ------------------------------------------------------------------------ */
/* notes of the armed stretches                                              */
/* ------------------------------------------------------------------------ */

/* What made the note. Consecutive slots are consecutive notes of a rock, and
 * a gap is named by the slot that opens it. */
enum { K1_LIFT, K1_LAND, K2_LIFT, K2_LAND, N_SLOTS };

typedef struct {
    long long us;
    int       slot;
    int       stretch;      /* which armed stretch it belongs to */
} note_t;

static note_t *g_note;
static size_t  g_n_notes, g_cap_notes;
static int     g_stretch;
static int     g_down[2];   /* the keys, as of the last note */

static void on_note(void) {
    int now[2] = { g_ad->machine.k1, g_ad->machine.k2 };
    if (!g_ad->armed) {     /* an independent stroke: any rock is over */
        g_stretch++;
        g_down[0] = g_down[1] = 1;      /* arming is a plant */
        return;
    }
    int key = now[0] != g_down[0] ? 0 : 1;
    if (g_n_notes == g_cap_notes) {
        size_t  cap = g_cap_notes ? g_cap_notes * 2 : 1024;
        note_t *v   = realloc(g_note, cap * sizeof(*v));
        if (!v) {
            fprintf(stderr, "rocksolve: out of memory\n");
            exit(EXIT_FAILURE);
        }
        g_note      = v;
        g_cap_notes = cap;
    }
    g_note[g_n_notes++] = (note_t){
        .us      = g_now_us,
        .slot    = key * 2 + (now[key] ? 1 : 0),
        .stretch = g_stretch,
    };
    g_down[0] = now[0];
    g_down[1] = now[1];
}

static void collect(const trace_t *tr, const oid_config_t *cfg) {
    run_t r;
    g_n_notes = 0;
    g_stretch = 0;
    g_down[0] = g_down[1] = 1;
    replay_run(tr, cfg, &r);
}

/* How many notes from `i` keep the rock's order within one stretch. */
static size_t rock_len(size_t i) {
    size_t n = 1;
    while (i + n < g_n_notes && g_note[i + n].stretch == g_note[i].stretch &&
           g_note[i + n].slot == (g_note[i].slot + (int)n) % N_SLOTS)
        n++;
    return n;
}

/* ------------------------------------------------------------------------ */
/* takes                                                                     */
/* ------------------------------------------------------------------------ */

/* Gaps of one take under one candidate, as fractions of an even gap: 0.1 is
 * 10% too long. Sums, so takes pool by adding. */
typedef struct {
    int    ok;              /* the candidate kept every stroke */
    int    n;               /* cycles */
    double sum[N_SLOTS];
    double ss[N_SLOTS];     /* squared deviations from the take's own mean */
    double us;              /* total length */
} fit_t;

typedef struct {
    const char         *path;
    const trace_t      *tr;
    const oid_config_t *cfg;
    long long           start_us;   /* the first lift, as played */
    int                 first_slot;
    int                 cycles;
    fit_t               now;        /* as played */
    fit_t              *grid;       /* per candidate */
    int                 good;
} take_t;

static fit_t fit_from(size_t i, int cycles) {
    fit_t f = { .ok = 1, .n = cycles };
    double m[N_SLOTS] = { 0 };
    for (int c = 0; c < cycles; c++) {
        const note_t *v   = &g_note[i + (size_t)c * N_SLOTS];
        double        len = (double)(v[N_SLOTS].us - v[0].us);
        f.us += len;
        for (int s = 0; s < N_SLOTS; s++) {
            double x = (double)(v[s + 1].us - v[s].us) * N_SLOTS / len - 1.0;
            int    k = v[s].slot;
            double d = x - m[k];        /* Welford */
            m[k]    += d / (c + 1);
            f.ss[k] += d * (x - m[k]);
            f.sum[k] += x;
        }
    }
    return f;
}

/* Measure the same strokes of `t` in the pass just collected. */
static fit_t fit_take(const take_t *t) {
    fit_t     none = { 0 };
    long long near = (long long)(t->now.us / t->cycles / N_SLOTS);
    for (size_t i = 0; i < g_n_notes; i++) {
        if (g_note[i].slot != t->first_slot ||
            llabs(g_note[i].us - t->start_us) > near)
            continue;
        if (rock_len(i) < (size_t)t->cycles * N_SLOTS + 1)
            continue;
        return fit_from(i, t->cycles);
    }
    return none;
}

static double wobble(const fit_t *f) {
    double s = 0;
    for (int k = 0; k < N_SLOTS; k++) s += f->ss[k];
    return sqrt(s / N_SLOTS / (f->n - 1));
}

static double bias(const fit_t *f) {
    double s = 0;
    for (int k = 0; k < N_SLOTS; k++)
        s += (f->sum[k] / f->n) * (f->sum[k] / f->n);
    return sqrt(s / N_SLOTS);
}

/* Both together: what the player hears. */
static double unevenness(const fit_t *f) {
    double s = 0;
    for (int k = 0; k < N_SLOTS; k++)
        s += f->ss[k] + f->sum[k] * f->sum[k] / f->n;
    return sqrt(s / N_SLOTS / f->n);
}

static void fit_add(fit_t *a, const fit_t *b) {
    a->ok = a->ok && b->ok;
    a->n  += b->n;
    a->us += b->us;
    for (int k = 0; k < N_SLOTS; k++) {
        /* Between-take spread counts too, or takes that disagree would look
         * as certain as takes that do not. */
        if (a->n > b->n) {
            double na = a->n - b->n, d = b->sum[k] / b->n - a->sum[k] / na;
            a->ss[k] += d * d * na * b->n / a->n;
        }
        a->ss[k]  += b->ss[k];
        a->sum[k] += b->sum[k];
    }
}

/* Candidate `g` over every good take, or as played for g < 0. */
static fit_t pool(const take_t *t, size_t n, long g) {
    fit_t f = { .ok = 1 };
    for (size_t i = 0; i < n; i++)
        if (t[i].good)
            fit_add(&f, g < 0 ? &t[i].now : &t[i].grid[g]);
    return f;
}

/* ------------------------------------------------------------------------ */
/* solving                                                                   */
/* ------------------------------------------------------------------------ */

static void cand_mm(long g, int side, float mm[2]) {
    mm[0] = STEP_MM * (float)(g / side + 1);
    mm[1] = STEP_MM * (float)(g % side + 1);
}

/* The smallest pair whose bias cannot be told apart from the best one's.
 *
 * The optimum is flat, so chasing the exact minimum fits the wobble. The
 * wobble also says how finely these cycles can measure a bias at all (its
 * standard error), and within that the smaller backplate wins: a wide one is
 * easier for alt-tapping to reach. Returns -1 when no candidate keeps every
 * stroke. `limit` is the largest bias that still counts as best. */
static long solve(const take_t *t, size_t n, int side, double *limit) {
    long   total = (long)side * side, best = -1, pick = -1;
    double lo = 0;
    for (long g = 0; g < total; g++) {
        fit_t f = pool(t, n, g);
        if (f.ok && (best < 0 || bias(&f) < lo)) { best = g; lo = bias(&f); }
    }
    if (best < 0)
        return -1;
    fit_t  b  = pool(t, n, best);
    double se = wobble(&b) / sqrt(b.n);
    *limit = sqrt(lo * lo + se * se);

    double pick_bias = 0;
    int    pick_size = 0;
    for (long g = 0; g < total; g++) {
        fit_t f = pool(t, n, g);
        if (!f.ok || bias(&f) > *limit)
            continue;
        int size = (int)(g / side + g % side);
        if (pick < 0 || size < pick_size ||
            (size == pick_size && bias(&f) < pick_bias)) {
            pick = g; pick_size = size; pick_bias = bias(&f);
        }
    }
    return pick;
}

static void print_fit(const char *label, const fit_t *f) {
    printf("  %-14s", label);
    for (int k = 0; k < N_SLOTS; k++)
        printf("  %+6.1f%%", 100.0 * f->sum[k] / f->n);
    printf("   %5.1f%%  %5.1f%%\n", 100.0 * bias(f), 100.0 * unevenness(f));
}

/* ------------------------------------------------------------------------ */

static int usage(const char *prog) {
    fprintf(stderr,
            "usage: %s [-c CONFIG] [-m MM] [-w PCT] TRACE.csv...\n"
            "  -c  thresholds for traces that record none (default: the\n"
            "      installed config); a trace that has its own keeps them\n"
            "  -m  widest backplate to consider (default 1.0)\n"
            "  -w  skip takes that wobble more than this (default 12)\n", prog);
    return EXIT_FAILURE;
}

static int parse_pos(const char *s, double *out) {
    char *end;
    *out = strtod(s, &end);
    return end != s && !*end && isfinite(*out) && *out > 0;
}

/* Find the takes in a trace as it was played. Returns the new count. */
static size_t find_takes(take_t **takes, size_t n, const char *path,
                         const trace_t *tr, const oid_config_t *cfg) {
    size_t before = n;
    collect(tr, cfg);
    for (size_t i = 0; i < g_n_notes;) {
        size_t len = rock_len(i), end = i + len;
        /* The lift with nothing after it is the player letting go. */
        if (g_note[end - 1].slot == K1_LIFT || g_note[end - 1].slot == K2_LIFT)
            len--;
        int cycles = len ? (int)((len - 1) / N_SLOTS) : 0;
        if (cycles >= MIN_CYCLES) {
            take_t *v = realloc(*takes, (n + 1) * sizeof(*v));
            if (!v) {
                fprintf(stderr, "rocksolve: out of memory\n");
                exit(EXIT_FAILURE);
            }
            *takes = v;
            v[n++] = (take_t){
                .path = path, .tr = tr, .cfg = cfg,
                .start_us = g_note[i].us, .first_slot = g_note[i].slot,
                .cycles = cycles, .now = fit_from(i, cycles),
            };
        }
        i = end;
    }
    if (n == before)
        printf("%s: no rock of %d cycles or more\n", path, MIN_CYCLES);
    return n;
}

int main(int argc, char **argv) {
    const char *config_path = NULL;
    double      max_mm = 1.0, max_wobble = 12.0;
    int         opt;

    while ((opt = getopt(argc, argv, "c:m:w:")) != -1) {
        switch (opt) {
            case 'c': config_path = optarg; break;
            case 'm': if (!parse_pos(optarg, &max_mm)) return usage(argv[0]);
                      break;
            case 'w': if (!parse_pos(optarg, &max_wobble)) return usage(argv[0]);
                      break;
            default:  return usage(argv[0]);
        }
    }
    if (optind >= argc)
        return usage(argv[0]);
    max_wobble /= 100.0;

    size_t        n_tr  = (size_t)(argc - optind);
    trace_t      *tr    = calloc(n_tr, sizeof(*tr));
    oid_config_t *cfg   = calloc(n_tr, sizeof(*cfg));
    take_t       *t     = NULL;
    size_t        n     = 0;
    float         room  = (float)max_mm;
    if (!tr || !cfg) {
        fprintf(stderr, "rocksolve: out of memory\n");
        return EXIT_FAILURE;
    }

    g_on_note = on_note;
    for (size_t i = 0; i < n_tr; i++) {
        const char *path = argv[optind + (int)i];
        if (trace_load(path, &tr[i]) != 0)
            return EXIT_FAILURE;
        config_init(&cfg[i]);
        if (trace_recorded(&tr[i]))
            trace_apply_recorded(&tr[i], &cfg[i]);
        else if (load_config(config_path ? config_path : default_config_path(),
                             &cfg[i]) != 0)
            return EXIT_FAILURE;
        /* The machine trills an armed pair whatever the config's mode is
         * called, except under last. */
        cfg[i].pair[cfg_trace_pair(&cfg[i])].mode = MODE_ANALOG;
        /* Candidates stay inside what analog_config_check accepts. */
        const analog_config_t *a = &cfg[i].analog;
        room = fminf(room, a->travel_mm - fmaxf(a->actuation_mm + STEP_MM,
                                                a->conditional_actuation_mm));
        n = find_takes(&t, n, path, &tr[i], &cfg[i]);
    }
    if (!n)
        return EXIT_FAILURE;

    int side = (int)(room / STEP_MM + 0.001f);
    if (side < 1) {
        fprintf(stderr, "rocksolve: no backplate under %.2fmm to try\n",
                (double)room);
        return EXIT_FAILURE;
    }
    long total = (long)side * side;
    for (size_t i = 0; i < n; i++)
        if (!(t[i].grid = calloc((size_t)total, sizeof(fit_t)))) {
            fprintf(stderr, "rocksolve: out of memory\n");
            return EXIT_FAILURE;
        }
    for (size_t i = 0; i < n; i++) {
        if (i && t[i].tr == t[i - 1].tr)
            continue;                   /* one pass covers all its takes */
        oid_config_t c = *t[i].cfg;
        for (long g = 0; g < total; g++) {
            cand_mm(g, side, c.analog.backplate_mm);
            collect(t[i].tr, &c);
            for (size_t j = i; j < n && t[j].tr == t[i].tr; j++)
                t[j].grid[g] = fit_take(&t[j]);
        }
    }

    /* Each take alone. */
    size_t n_good = 0;
    int    same = 1;                    /* all good takes played the same */
    const float *now = NULL;
    double limit;
    printf("take    bpm  cycles  wobble  bias as played  solved alone\n");
    for (size_t i = 0; i < n; i++) {
        take_t one = t[i];
        float  mm[2];
        one.good = 1;
        long g = solve(&one, 1, side, &limit);
        t[i].good = g >= 0 && wobble(&t[i].now) <= max_wobble;
        printf("%4zu  %5.0f  %6d  %5.1f%%  %13.1f%%  ", i + 1,
               60e6 * t[i].cycles / t[i].now.us, t[i].cycles,
               100.0 * wobble(&t[i].now), 100.0 * bias(&t[i].now));
        if (g < 0) {
            printf("none keeps every stroke, skipped");
        } else {
            cand_mm(g, side, mm);
            printf("[%.2f, %.2f]%s", (double)mm[0], (double)mm[1],
                   t[i].good ? "" : "  too uneven, skipped");
        }
        printf("  %s\n", t[i].path);
        if (t[i].good) {
            const float *bp = t[i].cfg->analog.backplate_mm;
            if (now && (now[0] != bp[0] || now[1] != bp[1])) same = 0;
            now = bp;
            n_good++;
        }
    }
    if (!n_good) {
        printf("\nNo take is even enough to solve from. Record again, with a "
               "metronome if that helps.\n");
        return EXIT_FAILURE;
    }

    /* All good takes together. */
    long g = solve(t, n, side, &limit);
    if (g < 0) {
        printf("\nNo candidate keeps every stroke of all the good takes.\n");
        return EXIT_FAILURE;
    }
    float mm[2];
    cand_mm(g, side, mm);
    fit_t was = pool(t, n, -1), will = pool(t, n, g);

    printf("\n%zu good take%s, %d cycles. Each gap against an even one:\n",
           n_good, n_good == 1 ? "" : "s", will.n);
    printf("  %-14s  %7s  %7s  %7s  %7s   %6s  %6s\n", "",
           "k1 up", "k1 down", "k2 up", "k2 down", "bias", "uneven");
    print_fit("as played", &was);
    char label[32];
    snprintf(label, sizeof(label), "[%.2f, %.2f]", (double)mm[0], (double)mm[1]);
    print_fit(label, &will);
    printf("  On this many cycles, any bias under %.1f%% is as good as the best.\n",
           100.0 * limit);

    if (same && (bias(&was) <= limit ||
                 bias(&was) - bias(&will) < MIN_GAIN)) {
        printf("\nNothing measurably better than the thresholds these were "
               "played under. Keep them.\n");
    } else {
        printf("\n  backplate_mm: [%.2f, %.2f]\n", (double)mm[0], (double)mm[1]);
        if (g / side == side - 1 || g % side == side - 1)
            printf("\nThat is the widest backplate allowed (-m), so the best "
                   "may lie beyond it.\n");
    }
    if (n_good < WANT_TAKES)
        printf("\nProvisional: %d good takes make a solid answer.\n",
               WANT_TAKES);

    for (size_t i = 0; i < n; i++) free(t[i].grid);
    for (size_t i = 0; i < n_tr; i++) {
        free(tr[i].f);
        config_free(&cfg[i]);
    }
    free(t); free(tr); free(cfg); free(g_note);
    return EXIT_SUCCESS;
}
