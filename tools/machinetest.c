#define _GNU_SOURCE
/*
 * machinetest - assertions over the latch, the state machine and the config.
 *
 * Includes evtrill.c and stubs only the uinput writes, so it exercises
 * the daemon's own state machine rather than a copy. Depths are fed one
 * sample at a time exactly as analog_drain feeds them.
 *
 *   build:  cmake --build build --target machinetest
 *   run:    ./build/machinetest
 */
#include <libevdev/libevdev.h>
#include <libevdev/libevdev-uinput.h>

static void test_emit(unsigned type, unsigned code, int value);
#define libevdev_uinput_write_event(d, t, c, v) test_emit((t), (c), (v))

#define main evtrill_main
#include "evtrill.c"
#undef main

/* The codes the log names v1..v4: pair 0's keys, then pair 1's. A pair's
 * keys are re-emitted under their own codes, so these are the keys each case
 * configures - case U swaps in its own and puts these back. */
#define VCODES_DEFAULT { KEY_Z, KEY_X, KEY_A, KEY_S }
static int vcode[4] = VCODES_DEFAULT;

static char log_buf[512];
static int  fails;

/* What the kernel's input core would be holding for v1/v2. Writes that do
 * not change it are dropped there and never reach the game, so the harness
 * drops them too: every assertion below is about what a player actually
 * gets, not about what the daemon happened to write. */
static int held_out[4];

/* Counted here rather than by sampling held_out between reports: a handover
 * onto an already-down key cycles it (release then press) WITHIN one report,
 * so its rising edge is invisible to anything that only looks at the state
 * afterwards. That is the note case H is about, so the counter has to see
 * every transition as it is written. */
static unsigned notes_out;

static unsigned repeats_out;

static void test_emit(unsigned type, unsigned code, int value) {
    if (type != EV_KEY) return;                    /* ignore SYN */
    int k = 0;
    while (k < 4 && vcode[k] != (int)code)
        k++;
    if (k == 4)
        return;                         /* passthrough, not a pair key */
    /* Autorepeat is not a transition: the kernel forwards value 2 to
     * userspace and leaves the key down. Counting it separately keeps it out
     * of the press/release log while still letting a test assert it was
     * forwarded at all, which is the whole point while independent. */
    if (value == 2) { repeats_out++; return; }
    if (held_out[k] == value) return;                /* no-change: dropped */
    held_out[k] = value;
    if (value) notes_out++;
    size_t n = strlen(log_buf);
    /* Logged by the key's own name without its prefix: KEY_Z -> "Z". */
    const char *nm = libevdev_event_code_get_name(EV_KEY, code);
    snprintf(log_buf + n, sizeof log_buf - n, "%s%s%c",
             n ? " " : "", nm ? nm + 4 : "?", value ? '+' : '-');
}

static void reset_log(void) { log_buf[0] = '\0'; }

static void expect_log(const char *what, const char *want) {
    if (strcmp(log_buf, want) != 0) {
        printf("  FAIL %-48s emitted [%s] want [%s]\n", what, log_buf, want);
        fails++;
    } else {
        printf("  ok   %-48s [%s]\n", what, want[0] ? want : "nothing");
    }
}

static void expect_int(const char *what, int got, int want) {
    if (got != want) {
        printf("  FAIL %-48s got %d want %d\n", what, got, want);
        fails++;
    } else {
        printf("  ok   %-48s\n", what);
    }
}

static oid_config_t cfg;
static analog_pair_t ad;   /* pair 0, the one every case before T drives */

/* One analog report, exactly as analog_drain processes it. */
static void sample(float d0, float d1) {
    float d[2] = { d0, d1 };
    reset_log();
    analog_report(&ad, &cfg, d, 0);
}

/* One analog report at a given time, for the latch debounce (case Q).
 * Every other case passes 0 and runs with the debounce off, which is what
 * keeps them the instantaneous test they were written against. */
static void sample_at(double ms, float d0, float d1) {
    float d[2] = { d0, d1 };
    reset_log();
    analog_report(&ad, &cfg, d, (uint64_t)(ms * 1e6));
}

/* ---------------------------------------------------------------------- *
 * analog_drain, driven by real encoded reports over a pipe.
 *
 * Everything above calls analog_key_feed / analog_latch_update /
 * analog_machine_edge directly, and so does tools/replay.c. That leaves
 * analog_drain - the read, the decode, and the depth rebuild that feeds all
 * three - as the one link in the analog chain nothing exercises, which is
 * exactly where a daemon that disagrees with replay would have to differ.
 * Case M closes that hole by running one gesture down both paths and
 * demanding the same output.
 *
 * A v2 report is 16 four-byte slots, [pad, key, packed, value], with the
 * 10-bit depth split across `value` and the top two bits of `packed`; a key
 * at rest is ABSENT rather than zero, which is the property analog_drain
 * rebuilds each frame from. Writes are 64 bytes, well under PIPE_BUF, so
 * each read() lifts exactly one report the way it does from hidraw.
 * ---------------------------------------------------------------------- */
static void encode_v2n(unsigned char *b, const uint16_t *usage,
                       const float *depth, int nkeys, float travel) {
    int slot = 0;
    memset(b, 0, ANALOG_V2_REPORT);
    for (int k = 0; k < nkeys; k++) {
        if (depth[k] <= 0.0f) continue;          /* at rest: not reported */
        unsigned v10 = (unsigned)(depth[k] / travel * 1023.0f + 0.5f);
        if (v10 > 1023) v10 = 1023;
        b[slot * 4 + 1] = (unsigned char)(usage[k] & 0xFF);
        b[slot * 4 + 2] = (unsigned char)((v10 & 0x03) << 6);
        b[slot * 4 + 3] = (unsigned char)(v10 >> 2);
        slot++;
    }
}

static void encode_v2(unsigned char *b, const uint16_t *usage,
                      const float *depth, float travel) {
    encode_v2n(b, usage, depth, 2, travel);
}

static void fresh(void) {
    memset(&ad, 0, sizeof ad);
    memset(held_out, 0, sizeof held_out);
    notes_out  = 0;
    reset_log();
}

/* ---------------------------------------------------------------------- *
 * The state machine on its own (cases O and P).
 *
 * Everything above reaches machine_apply through the analog front-end, which
 * only ever runs it independent or as the trill and never sends autorepeat.
 * These call it directly, the way process_event does for the digital path.
 * ---------------------------------------------------------------------- */
static oid_config_t dcfg;
static machine_t ds;

static void dfresh(int mode) {
    memset(&dcfg, 0, sizeof dcfg);
    memset(&ds, 0, sizeof ds);
    dcfg.n_pairs      = 1;
    dcfg.pair[0].mode = mode;
    dcfg.pair[0].k1   = KEY_Z;
    dcfg.pair[0].k2   = KEY_X;
    memset(held_out, 0, sizeof held_out);
    notes_out  = 0;
    repeats_out  = 0;
    reset_log();
}

/* One physical key edge: k == 0 is k1, k == 1 is k2. */
static void dkey(int k, int value) {
    reset_log();
    machine_apply(&ds, k == 0, value, dcfg.pair[0].mode, &dcfg.pair[0]);
}

/* Press-then-release, for the common "tap a key on its own" shape. */
static void dtap(int k) {
    reset_log();
    machine_apply(&ds, k == 0, 1, dcfg.pair[0].mode, &dcfg.pair[0]);
    machine_apply(&ds, k == 0, 0, dcfg.pair[0].mode, &dcfg.pair[0]);
}


/* ---------------------------------------------------------------------- *
 * Calibration (case Y): a synthetic rock whose notes are even at exactly
 * one backplate_mm, fed to the guided takes report by report.
 * ---------------------------------------------------------------------- */

typedef struct {
    float  even[2];         /* the backplate_mm it is even at */
    double ms_per_mm;       /* how slowly a finger lifts and lands */
    double jitter_ms;       /* wobble */
    int    late_k2;         /* ms added to every k2 landing */
    int    hover_ms;        /* ms added to every landing */
    int    cycles;
    float  rest;            /* depth of a resting finger, where a lift ends */
    float  shy_mm;          /* how far short of full travel a plant stops */
} rock_t;

static double rock_clock_ms;

/* One key's depth at `ms`, lifting at up[] and landing at dn[]. */
static float rock_depth(const rock_t *r, int k, double ms, const double *up,
                        const double *dn, int n) {
    float d = 4.0f - r->shy_mm;
    for (int i = 0; i < n; i++) {
        double lift = (ms - up[i]) / r->ms_per_mm + (double)r->even[k];
        double land = (dn[i] - ms) / r->ms_per_mm + (double)r->even[k];
        double off  = lift < land ? lift : land;
        if (off > 0 && 4.0f - (float)off < d)
            d = 4.0f - (float)off;
    }
    return d < r->rest ? r->rest : d;
}

/* Plant, rock at 400ms a cycle, lift off. Returns calib_feed's verdict. */
static int rock_take(calib_t *c, const rock_t *r) {
    double up[2][64], dn[2][64], t = 200;
    static unsigned seed = 1;       /* no two takes wobble alike */
    for (int i = 0; i < r->cycles * 4; i++, t += 100) {
        seed = seed * 1103515245u + 12345u;
        double at = t + r->jitter_ms * (((seed >> 16) % 201) / 100.0 - 1.0);
        int    k  = i % 4 / 2;
        if (i % 2) dn[k][i / 4] = at + r->hover_ms + (k ? r->late_k2 : 0);
        else       up[k][i / 4] = at;
    }
    int n = r->cycles;
    for (int k = 0; k < 2; k++) {       /* the lift-off */
        up[k][n] = t + 20 * k;
        dn[k][n] = 1e9;
    }
    int done = 0;
    for (double ms = 0; ms < t + 300 && !done; ms++) {
        float mm[2];
        for (int k = 0; k < 2; k++)
            mm[k] = rock_depth(r, k, ms, up[k], dn[k], n + 1);
        done = calib_feed(c, mm, (uint64_t)((rock_clock_ms + ms) * 1e6));
    }
    rock_clock_ms += t + 1000;
    return done;
}

static void expect_near(const char *what, float got, float want, float tol) {
    int ok = fabsf(got - want) <= tol;
    printf("  %s %-48s %.2f\n", ok ? "ok  " : "FAIL", what, (double)got);
    fails += !ok;
}

int main(void) {
    g_log_quiet = 1;   /* the assertions are the output; not the latch log */
    memset(&cfg, 0, sizeof cfg);
    cfg.n_pairs      = 1;
    cfg.pair[0].mode = MODE_ANALOG;
    cfg.pair[0].k1   = KEY_Z;
    cfg.pair[0].k2   = KEY_X;
    /* The daemon defaults, so the numbers here are the ones a player sees:
     * backplate at 3.80mm (95% of travel), latch disarms at 1.00mm. */
    cfg.analog.travel_mm     = 4.00f;
    cfg.analog.actuation_mm  = 1.00f;
    cfg.analog.rt_enabled    = 1;
    cfg.analog.rt_press_mm   = 0.30f;
    cfg.analog.rt_release_mm = 0.30f;
    cfg.analog.backplate_mm[0] = 0.20f;      /* backplate at 3.80mm */
    cfg.analog.backplate_mm[1] = 0.20f;
    /* No separate armed profile exists any more: while the latch is armed the
     * backplate is the switch and no rapid trigger runs. */
    analog_config_resolve(&cfg.analog);    /* release_mm follows actuation */

    /* ------------------------------------------------------------------ *
     * The feature exists to keep alt-tapping out of the trill. Cases A
     * and B are therefore the ones that matter most; everything after
     * them is about behaving correctly once a rock has actually started.
     * ------------------------------------------------------------------ */

    puts("A. alt-tapping never arms it - strokes clear of each other");
    fresh();
    sample(4.00f, 0.00f);
    expect_log("k1 taps", "Z+");
    sample(0.00f, 0.00f);
    expect_log("k1 leaves", "Z-");
    sample(0.00f, 4.00f);
    expect_log("k2 taps", "X+");
    sample(0.00f, 0.00f);
    expect_log("k2 leaves", "X-");
    expect_int("  never armed", ad.armed, 0);

    puts("B. alt-tapping never arms it - strokes OVERLAPPING (the headline)");
    /* This is the shape that makes a plain trill misfire: k2 actuates
     * while k1 is still emitting-pressed, so the trill steals, and then
     * k1's release is answered by re-pressing v1 - a note nobody struck.
     * Under the latch, k1 never reaches the backplate at the same instant k2
     * does, so the whole exchange stays in MODE_INDEPENDENT and the k1 release is
     * just a release. */
    fresh();
    sample(4.00f, 0.00f);
    expect_log("k1 bottoms", "Z+");
    sample(3.85f, 1.20f);
    expect_log("k2 actuates while k1 is still pressed", "X+");
    expect_int("  both keys down (independent)", held_out[0] + held_out[1], 2);
    expect_int("  still not armed", ad.armed, 0);
    sample(3.20f, 3.85f);
    expect_log("k1 lifts: a plain release, NOT a fallback", "Z-");
    sample(0.50f, 3.85f);
    expect_log("k1 gone", "");
    expect_int("  never armed", ad.armed, 0);

    puts("C. planting both keys on the backplate arms it, silently");
    fresh();
    sample(3.85f, 0.00f);
    expect_log("k1 planted", "Z+");
    sample(3.85f, 2.00f);
    expect_log("k2 pressed but not yet down", "X+");
    sample(3.85f, 3.85f);
    expect_log("k2 reaches the backplate: arms, v1 steps aside", "Z-");
    expect_int("  armed", ad.armed, 1);
    expect_int("  exactly one key held", held_out[0] + held_out[1], 1);

    puts("D. while armed, the backplate IS the switch - leaving it is a note");
    /* No rapid trigger runs here and no reversal distance is consulted: the
     * only line that means anything while armed is the backplate. */
    sample(3.85f, 3.60f);
    expect_log("k2 lifts off the backplate: one note, onto v1", "X- Z+");

    puts("E. rocking: one note per crossing, alternating");
    sample(3.85f, 3.85f);
    expect_log("k2 returns to the backplate", "Z- X+");
    sample(3.60f, 3.85f);
    expect_log("k1 lifts", "X- Z+");

    puts("F. a finger lifting CLEAR does not disarm - the other is still planted");
    /* The regression this rule exists for, from
     * tests/rock_5burst_3strokes_5notes.csv. The old rule disarmed as soon as
     * either key passed actuation, so a finger lifted clear mid-burst tore
     * the latch down while the other finger was still on the backplate - and the
     * next note then fired under the independent rules at actuation instead of
     * at the backplate. Two thresholds inside one burst is jitter. */
    sample(0.90f, 3.85f);
    expect_log("k1 past actuation - the old rule disarmed here", "");
    expect_int("  still armed: k2 never left the backplate", ad.armed, 1);
    expect_int("  and its key is still held", held_out[0], 1);
    sample(0.00f, 3.85f);
    expect_log("k1 lifted clear off the switch entirely", "");
    expect_int("  still armed", ad.armed, 1);

    puts("G. and its return lands at the BACKPLATE, not at actuation");
    sample(1.50f, 3.85f);
    expect_log("k1 back past actuation: no note here", "");
    sample(3.70f, 3.85f);
    expect_log("still short of the backplate: still nothing", "");
    sample(3.85f, 3.85f);
    expect_log("reaches the backplate - the note lands there", "Z- X+");

    puts("H. disarms only when BOTH are off the backplate, and releases only");
    sample(3.60f, 3.60f);
    expect_log("both leave the backplate", "X-");
    expect_int("  disarmed", ad.armed, 0);
    expect_int("  nothing left held", held_out[0] + held_out[1], 0);
    /* Both keys are now PARKED: live cleared, rt_extreme still at 3.60. The
     * independent rules judge against actuation_mm (1.00) from here, so a key
     * sitting this deep is exactly where a broken handoff shows up - clear
     * rt_extreme too and rule 3 reads 3.60mm as a fresh actuation and presses
     * a finger that is on its way up. Hold them there for a sample to prove
     * it does not, then bring one back down to prove it still can. */
    sample(3.60f, 3.60f);
    expect_log("held well down after the disarm: no fresh actuation", "");
    sample(3.85f, 3.60f);
    expect_log("k1 bottoms out again: recovers on a real stroke", "Z+");

    puts("I. plant, plant, rock: two strokes, three notes");
    /* The count tests/rock_triple_2strokes_3notes.csv is named for. */
    fresh();
    {
        static const float rock[][2] = {
            { 2.00f, 0.00f }, { 3.85f, 0.00f },   /* plant k1  */
            { 3.85f, 2.00f }, { 3.85f, 3.85f },   /* plant k2 -> arms */
            { 3.60f, 3.85f },                     /* rock: k1 leaves the backplate */
            { 0.00f, 3.85f }, { 0.00f, 0.00f },   /* lift out */
        };
        for (size_t i = 0; i < sizeof rock / sizeof rock[0]; i++)
            sample(rock[i][0], rock[i][1]);
        expect_int("three notes from two strokes",
                   (int)notes_out, 3);
    }

    puts("J. a slider held through a full lift, ending when both leave");
    /* circle, circle, slider, circle. The hold has to survive one finger
     * coming clear off the switch, end when the planted finger lifts, and
     * NOT emit a phantom press for the finger that is on its way up. */
    fresh();
    sample(3.85f, 0.00f);
    expect_log("circle 1", "Z+");
    sample(3.85f, 2.00f);
    expect_log("circle 2", "X+");
    sample(3.85f, 3.85f);
    expect_log("both plant: arms", "Z-");
    sample(3.60f, 3.85f);
    expect_log("k1 leaves the backplate: the slider's note", "X- Z+");
    sample(0.00f, 3.85f);
    expect_log("k1 lifts clear - the hold must survive", "");
    expect_int("  v1 still holding the slider", held_out[0], 1);
    sample(0.00f, 3.60f);
    expect_log("k2 lifts at the end of the track: slider ends", "Z-");
    expect_int("  disarmed", ad.armed, 0);
    sample(1.50f, 0.00f);
    expect_log("the final circle, tapped at actuation", "Z+");

    puts("K. a hard stroke short of the backplate never arms it");
    fresh();
    sample(3.50f, 0.00f);
    expect_log("k1 pressed hard, 87.5% of travel", "Z+");
    sample(3.50f, 3.50f);
    expect_log("k2 too - still short of 3.80", "X+");
    expect_int("  not armed", ad.armed, 0);

    puts("L. while armed, depth short of the backplate never makes a note");
    /* What the old two-profile rule was protecting, now structural. An
     * earlier design ran a second rapid-trigger profile while armed and
     * picked between the two by the latch; a rock that overshot re-pressed
     * after a reversal distance instead of at the backplate, so the note landed
     * early on exactly the rocks that went high. With the backplate as the
     * only line, amplitude cannot reach the decision at all - there is
     * nothing left to select between. */
    fresh();
    sample(3.85f, 0.00f);
    expect_log("k1 planted", "Z+");
    sample(3.85f, 2.00f);
    expect_log("k2 pressed", "X+");
    sample(3.85f, 3.85f);
    expect_log("arms", "Z-");
    sample(3.85f, 3.60f);
    expect_log("k2 leaves the backplate: note", "X- Z+");
    sample(3.85f, 2.00f);
    expect_log("k2 travels far further up: no second note", "");
    sample(3.85f, 3.70f);
    expect_log("and back down, still short of the backplate: nothing", "");
    sample(3.85f, 3.85f);
    expect_log("reaches the backplate - the note lands there, not before",
               "Z- X+");

    puts("M. analog_drain agrees with the direct calls, report for report");
    {
        /* One gesture, two paths: the direct calls every other case (and
         * replay) makes, then the same depths encoded as hardware reports
         * and pushed through analog_drain. Any divergence here is a daemon
         * that does not do what replay predicts. */
        static const float gesture[][2] = {
            { 0.00f, 0.00f }, { 2.00f, 0.00f }, { 3.85f, 0.00f },
            { 3.85f, 2.00f }, { 3.85f, 3.85f },            /* arms */
            { 3.85f, 3.20f }, { 3.85f, 3.82f },            /* rock */
            { 3.20f, 3.85f }, { 3.85f, 3.85f },
            { 0.00f, 3.85f }, { 0.00f, 0.00f },            /* lift out */
        };
        size_t nstep = sizeof gesture / sizeof gesture[0];
        char   direct[512] = "", drained[512] = "";

        unsigned arm_direct = 0, arm_drain = 0;

        fresh();
        for (size_t i = 0; i < nstep; i++) {
            int was = ad.armed;
            sample(gesture[i][0], gesture[i][1]);
            if (!was && ad.armed) arm_direct++;
            size_t n = strlen(direct);
            snprintf(direct + n, sizeof direct - n, "%s%s",
                     n && log_buf[0] ? "|" : "", log_buf);
        }

        int fd[2];
        if (pipe(fd) != 0) {
            printf("  FAIL %-48s pipe: %s\n", "pipe for the drain path",
                   strerror(errno));
            fails++;
        } else {
            analog_dev_t dd;
            memset(&dd, 0, sizeof dd);
            dd.kind = EP_ANALOG;
            dd.fd   = fd[0];
            dd.fmt  = ANALOG_FMT_V2;
            dd.n_pairs          = 1;
            dd.pair[0].usage[0] = 0x1d;    /* KEY_Z */
            dd.pair[0].usage[1] = 0x1b;    /* KEY_X */
            snprintf(dd.path, sizeof dd.path, "pipe");
            fcntl(fd[0], F_SETFL, O_NONBLOCK);
            held_out[0] = held_out[1] = 0;

            for (size_t i = 0; i < nstep; i++) {
                unsigned char rep[ANALOG_V2_REPORT];
                float         d[2] = { gesture[i][0], gesture[i][1] };
                encode_v2(rep, dd.pair[0].usage, d, cfg.analog.travel_mm);
                reset_log();
                if (write(fd[1], rep, sizeof rep) != (ssize_t)sizeof rep) {
                    printf("  FAIL short write to the drain pipe\n");
                    fails++;
                    break;
                }
                int was = dd.pair[0].armed;
                analog_drain(&dd, &cfg);
                if (!was && dd.pair[0].armed) arm_drain++;
                size_t n = strlen(drained);
                snprintf(drained + n, sizeof drained - n, "%s%s",
                         n && log_buf[0] ? "|" : "", log_buf);
            }
            close(fd[0]);
            close(fd[1]);

            if (strcmp(direct, drained) != 0) {
                printf("  FAIL %-48s\n    direct [%s]\n    drain  [%s]\n",
                       "same output either way", direct, drained);
                fails++;
            } else {
                printf("  ok   %-48s [%s]\n",
                       "same output either way", direct);
            }
            /* Compare the two paths against the EXPECTED count, not just
             * against each other: a regression that made the latch
             * unarmable would break both identically and still pass an
             * equivalence-only check, quietly reducing this case to a test
             * of being independent. */
            expect_int("  direct path armed exactly once", (int)arm_direct, 1);
            expect_int("  drain path armed exactly once", (int)arm_drain, 1);
            expect_int("  and both ended disarmed",
                       dd.pair[0].armed | ad.armed, 0);
        }
    }

    puts("N. the key that plants SECOND keeps its key down - the newest stroke wins");
    /* Arming has to drop one of two held keys, and it keeps the most recently
     * pressed one. Not cosmetic: the second key presses at actuation_mm and
     * the latch arms when it reaches the BACKPLATE, so only the travel
     * between those two thresholds separates its key-down from the arming
     * release - 19ms and 24ms in tests/rock_5burst and tests/rock_triple.
     * Keep the first-planted key instead and you emit a key-up 19ms after the
     * key-down a note just landed on, short enough for a game to miss the
     * press outright. The older key has been down an order of magnitude
     * longer (101ms, 116ms) and costs nothing to release.
     *
     * Since the redesign this no longer affects whether a note lands - every
     * handover is real either way - but it still decides which key
     * leads a burst, so it must stay deterministic. */
    fresh();
    sample(3.85f, 0.00f);
    expect_log("k1 plants first", "Z+");
    sample(3.85f, 2.00f);
    expect_log("k2 pressed second", "X+");
    sample(3.85f, 3.85f);
    expect_log("arms: the OLDER key steps aside", "Z-");
    expect_int("  the newer one keeps it", held_out[1], 1);

    /* Mirrored. Nothing privileges k1 over k2 anywhere in this path - the
     * rule is "planted second", not "k2". */
    fresh();
    sample(0.00f, 3.85f);
    expect_log("k2 plants first", "X+");
    sample(2.00f, 3.85f);
    expect_log("k1 pressed second", "Z+");
    sample(3.85f, 3.85f);
    expect_log("arms: again the older one steps aside", "X-");
    expect_int("  and again the newer keeps it", held_out[0], 1);

    puts("O. the digital core: trill and last on k1/k2");
    dfresh(MODE_TRILL);
    dtap(0);
    expect_log("k1 tapped alone", "Z+ Z-");
    dtap(0);
    expect_log("k1 again - same key", "Z+ Z-");
    dtap(1);
    expect_log("k2 tapped alone", "X+ X-");

    dfresh(MODE_TRILL);
    dtap(1);
    expect_log("k2 pressed FIRST emits v2", "X+ X-");

    dfresh(MODE_TRILL);
    dkey(0, 1); expect_log("k1 down", "Z+");
    dkey(1, 1); expect_log("k2 down: the trill steals", "Z- X+");
    dkey(0, 0); expect_log("k1 up: the trill falls back", "X- Z+");
    dkey(1, 0); expect_log("k2 up: last key released", "Z-");

    /* last has no coverage anywhere else, so pin the one branch that
     * distinguishes it: S_RELEASE reverts only for the ACTIVE key. */
    dfresh(MODE_LAST);
    dkey(0, 1); expect_log("last: k1 down", "Z+");
    dkey(1, 1); expect_log("  k2 down steals", "Z- X+");
    dkey(0, 0); expect_log("  releasing the SUPPRESSED key does nothing", "");
    dkey(1, 0); expect_log("  releasing the active key releases", "X-");

    dfresh(MODE_LAST);
    dkey(0, 1); expect_log("last: k1 down", "Z+");
    dkey(1, 1); expect_log("  k2 down steals", "Z- X+");
    dkey(1, 0); expect_log("  releasing the ACTIVE key reverts", "X- Z+");
    dkey(0, 0); expect_log("  last key released", "Z-");

    puts("P. autorepeat: forwarded while independent, dropped by the trill");
    /* independent forwards autorepeat to v1/v2 verbatim and always has. The
     * state-machine modes drop it inside machine_apply. */
    dfresh(MODE_INDEPENDENT);
    dkey(0, 1); expect_log("k1 down", "Z+");
    dkey(0, 2);
    expect_log("k1 autorepeat: not a press", "");
    expect_int("  but it IS forwarded while independent", (int)repeats_out, 1);
    expect_int("  and k1 is still tracked as held", ds.k1, 1);
    dkey(0, 0); expect_log("k1 up", "Z-");

    dfresh(MODE_TRILL);
    dkey(0, 1); expect_log("k1 down", "Z+");
    dkey(0, 2); expect_log("autorepeat is dropped by the trill", "");
    expect_int("  not forwarded either", (int)repeats_out, 0);
    expect_int("  and k1 is still tracked as held", ds.k1, 1);
    dkey(0, 0); expect_log("k1 up", "Z-");

    /* independent is one-to-one: both keys down together. */
    dfresh(MODE_INDEPENDENT);
    dkey(0, 1); expect_log("independent: k1 down", "Z+");
    dkey(1, 1); expect_log("  k2 down - no stealing", "X+");
    dkey(0, 0); expect_log("  k1 up", "Z-");
    dkey(1, 0); expect_log("  k2 up", "X-");

    puts("Q. latch_debounce_ms: both must STAY planted before it arms");
    /* A 2B, or two hard alt-taps, grazing the backplate in one report are an
     * instant; a rock plants and stays. Until the debounce runs out the
     * pair is independent, so the only cost is that the trill
     * engages later - nothing here may press on arming. */
    cfg.analog.latch_debounce_ms = 10.0f;
    fresh();
    sample_at(0.0, 3.85f, 0.00f);
    expect_log("k1 planted", "Z+");
    sample_at(1.0, 3.85f, 3.85f);
    expect_log("k2 slams onto the backplate", "X+");
    expect_int("  not armed on first contact", ad.armed, 0);
    sample_at(2.0, 0.00f, 0.00f);
    expect_log("both leave: a hard double tap", "Z- X-");
    expect_int("  never armed", ad.armed, 0);

    fresh();
    sample_at(10.0, 3.85f, 0.00f);
    expect_log("k1 planted", "Z+");
    sample_at(11.0, 3.85f, 3.85f);
    expect_log("k2 planted", "X+");
    sample_at(16.0, 3.85f, 3.85f);
    expect_int("  5ms in: still pending", ad.armed, 0);
    sample_at(17.0, 3.85f, 3.00f);
    expect_log("k2 leaves the backplate mid-window", "X-");
    sample_at(19.0, 3.85f, 3.85f);
    expect_log("k2 back down: window restarts", "X+");
    sample_at(28.0, 3.85f, 3.85f);
    expect_int("  9ms after the restart: still pending", ad.armed, 0);
    sample_at(29.0, 3.85f, 3.85f);
    expect_log("10ms planted: arms, v1 steps aside", "Z-");
    expect_int("  armed", ad.armed, 1);
    sample_at(30.0, 3.85f, 3.60f);
    expect_log("rocking works as before", "X- Z+");
    sample_at(31.0, 0.00f, 0.00f);
    expect_log("both leave: disarm is NOT debounced", "Z-");
    expect_int("  disarmed", ad.armed, 0);
    cfg.analog.latch_debounce_ms = 0.0f;

    puts("R. latch_debounce_ms runs out on the CLOCK, not on the next report");
    /* The board reports on change: two planted, still fingers send
     * nothing. Case Q feeds a report every millisecond, which the hardware
     * does not do; here the plant goes quiet and only the timer is left to
     * end the window (issue #12). */
    cfg.analog.latch_debounce_ms = 30.0f;
    uint64_t dl = 0;
    fresh();
    sample_at(0.0, 3.85f, 0.00f);
    expect_log("k1 planted", "Z+");
    sample_at(5.0, 3.85f, 3.85f);
    expect_log("k2 planted, then silence", "X+");
    expect_int("  a deadline is running", analog_latch_deadline(&ad, &cfg, &dl), 1);
    expect_int("  at plant + 30ms", (int)(dl / 1000000ull), 35);
    reset_log();
    analog_latch_tick(&ad, &cfg, 34000000ull);
    expect_int("  timer early by 1ms: still pending", ad.armed, 0);
    analog_latch_tick(&ad, &cfg, 35000000ull);
    expect_log("timer at the deadline arms it, v1 steps aside", "Z-");
    expect_int("  armed with no report", ad.armed, 1);
    expect_int("  and the deadline is gone", analog_latch_deadline(&ad, &cfg, &dl), 0);
    sample_at(200.0, 3.85f, 3.00f);
    expect_log("the first lift of the rock is a note", "X- Z+");
    sample_at(210.0, 0.00f, 0.00f);
    expect_log("both leave: disarm", "Z-");
    expect_int("  disarmed", ad.armed, 0);

    /* No timer serviced before the next report - the tools, or an epoll
     * batch that drains the board before the timer. The window ran out
     * before this report, so the report must already run under the
     * trill; judging the lift first would cancel the plant and lose the
     * rock, which is the original defect. */
    fresh();
    sample_at(0.0, 3.85f, 0.00f);
    sample_at(5.0, 3.85f, 3.85f);
    sample_at(200.0, 3.85f, 3.00f);
    expect_log("lift after the window: arms first, then the note", "Z- X- Z+");
    expect_int("  armed", ad.armed, 1);

    /* A key leaving the backplate ends the window: nothing for the timer. */
    fresh();
    sample_at(0.0, 3.85f, 3.85f);
    sample_at(10.0, 3.85f, 3.00f);
    expect_int("  one key left: no deadline",
               analog_latch_deadline(&ad, &cfg, &dl), 0);
    analog_latch_tick(&ad, &cfg, 100000000ull);
    expect_int("  and a late tick does not arm", ad.armed, 0);

    /* A tick exactly ON the deadline arms, for a value that is not exact
     * in a float too. replay fires its tick there; with the deadline
     * truncated and the test in floating point this came up short. */
    cfg.analog.latch_debounce_ms = 33.3f;
    fresh();
    sample_at(5.0, 3.85f, 3.85f);
    expect_int("33.3ms: a deadline is running",
               analog_latch_deadline(&ad, &cfg, &dl), 1);
    analog_latch_tick(&ad, &cfg, dl - 1);
    expect_int("  1ns early: still pending", ad.armed, 0);
    analog_latch_tick(&ad, &cfg, dl);
    expect_int("  on the deadline: armed", ad.armed, 1);
    cfg.analog.latch_debounce_ms = 0.0f;

    /* Debounce off: arming is instantaneous, so nothing ever waits. */
    fresh();
    sample_at(0.0, 3.85f, 3.85f);
    expect_int("debounce 0 arms on the report", ad.armed, 1);
    expect_int("  and never asks for a timer",
               analog_latch_deadline(&ad, &cfg, &dl), 0);

    puts("S. arm_on_report: the rule from before the timer, for old traces");
    /* replay sets this on a trace recorded by a daemon that had no debounce
     * timer, and it has to reproduce that daemon's defect exactly - the
     * point is what the virtual keyboard DID in that session, not what
     * they should have done. These are case R's first two gestures with the
     * opposite outcomes. */
    cfg.analog.latch_debounce_ms = 30.0f;
    fresh();
    ad.arm_on_report = 1;
    sample_at(0.0, 3.85f, 0.00f);
    sample_at(5.0, 3.85f, 3.85f);
    expect_int("planted, then silence: no deadline to wait for",
               analog_latch_deadline(&ad, &cfg, &dl), 0);
    reset_log();
    analog_latch_tick(&ad, &cfg, 100000000ull);
    expect_log("a tick long after the window does nothing", "");
    expect_int("  not armed", ad.armed, 0);
    sample_at(200.0, 3.85f, 3.00f);
    expect_log("the first lift is a plain release: the rock never armed",
               "X-");
    expect_int("  still not armed", ad.armed, 0);

    /* It could still arm, but only from a report that found both keys on
     * the backplate after the window - so late, and stamped on that report. */
    fresh();
    ad.arm_on_report = 1;
    sample_at(0.0, 3.85f, 0.00f);
    sample_at(5.0, 3.85f, 3.85f);
    sample_at(34.0, 3.85f, 3.86f);
    expect_int("a report inside the window: still pending", ad.armed, 0);
    sample_at(72.0, 3.85f, 3.87f);
    expect_log("a report after it, both still planted: arms there", "Z-");
    expect_int("  armed", ad.armed, 1);
    sample_at(200.0, 3.85f, 3.00f);
    expect_log("  and rides as usual from then on", "X- Z+");

    /* The flag lives on the device, and a fresh one does not have it. */
    fresh();
    sample_at(0.0, 3.85f, 0.00f);
    sample_at(5.0, 3.85f, 3.85f);
    expect_int("a fresh device is back on the timer",
               analog_latch_deadline(&ad, &cfg, &dl), 1);
    cfg.analog.latch_debounce_ms = 0.0f;

    /* ------------------------------------------------------------------ *
     * Pairs (W, X, Y). Everything above runs one pair, which is the
     * regression gate; these are about two pairs being two machines that
     * never see each other. The taiko shape: dons on one pair, kats on the
     * other.
     * ------------------------------------------------------------------ */
    {
        oid_config_t pc;
        memset(&pc, 0, sizeof pc);
        pc.analog    = cfg.analog;
        pc.n_pairs   = 2;
        pc.pair[0]   = (keypair_t){ .k1 = KEY_Z, .k2 = KEY_X,
                                    .mode = MODE_ANALOG,
                                    .hid_k1 = -1, .hid_k2 = -1 };
        pc.pair[1]   = (keypair_t){ .k1 = KEY_A, .k2 = KEY_S,
                                    .mode = MODE_ANALOG,
                                    .hid_k1 = -1, .hid_k2 = -1 };

        int fd[2];
        if (pipe(fd) != 0) {
            printf("  FAIL pipe for case T: %s\n", strerror(errno));
            fails++;
            goto skip_t;
        }
        fcntl(fd[0], F_SETFL, O_NONBLOCK);
        analog_dev_t bd;
        memset(&bd, 0, sizeof bd);
        bd.kind    = EP_ANALOG;
        bd.fd      = fd[0];
        bd.fmt     = ANALOG_FMT_V2;
        bd.n_pairs = 2;
        bd.pair[0].idx = 0;
        bd.pair[1].idx = 1;
        static const uint16_t usage4[4] = { 0x1d, 0x1b, 0x04, 0x16 };
        memcpy(bd.pair[0].usage, usage4,     sizeof bd.pair[0].usage);
        memcpy(bd.pair[1].usage, usage4 + 2, sizeof bd.pair[1].usage);
        snprintf(bd.path, sizeof bd.path, "pipe");

        /* One hardware report carrying all four keys, through the real
         * read/decode/dispatch path. */
        #define BOARD(t, a, b, c, d) do {                                   \
            float dd4[4] = { a, b, c, d };                                  \
            unsigned char rep[ANALOG_V2_REPORT];                            \
            encode_v2n(rep, usage4, dd4, 4, pc.analog.travel_mm);           \
            reset_log();                                                    \
            if (write(fd[1], rep, sizeof rep) != (ssize_t)sizeof rep) {     \
                printf("  FAIL short write\n"); fails++;                    \
            }                                                               \
            analog_drain(&bd, &pc);                                         \
            (void)(t);                                                      \
        } while (0)

        puts("T. two analog pairs on one board: two latches, never one");
        memset(held_out, 0, sizeof held_out);
        BOARD(0, 3.85f, 0.00f, 0.00f, 0.00f);
        expect_log("pair 0 k1 plants", "Z+");
        BOARD(0, 3.85f, 3.85f, 0.00f, 0.00f);
        expect_log("pair 0 k2 slams down: arms, trills to it", "Z- X+");
        expect_int("  pair 0 armed", bd.pair[0].armed, 1);
        expect_int("  pair 1 untouched", bd.pair[1].armed, 0);
        BOARD(0, 3.85f, 3.85f, 2.00f, 0.00f);
        expect_log("pair 1 taps while pair 0 rides", "A+");
        BOARD(0, 3.85f, 3.85f, 0.00f, 0.00f);
        expect_log("  and lifts: a plain release", "A-");
        BOARD(0, 3.85f, 3.85f, 3.20f, 3.85f);
        expect_log("pair 1 overlaps short of the backplate: independent",
                   "A+ S+");
        expect_int("  pair 1 still not armed", bd.pair[1].armed, 0);
        BOARD(0, 3.85f, 3.60f, 3.20f, 3.85f);
        expect_log("pair 0 rocks under it: one note, pair 0 only", "X- Z+");
        BOARD(0, 3.85f, 3.60f, 0.00f, 0.00f);
        expect_log("pair 1 releases both", "A- S-");

        /* A 2B (taiko's big note): both keys of one colour slammed onto the backplate in
         * ONE report and released together. With no debounce it arms, and
         * it arms before either press edge has been routed - so the
         * reconciliation presses the survivor itself, and the other key's
         * press and the trill's release of it land in the same report: a
         * ZERO-LENGTH press. Still two notes, never three, but one of them
         * is a down/up a game may not see. This is why taiko wants a
         * debounce; the next block is the same strike with one. */
        BOARD(0, 3.85f, 3.60f, 3.85f, 3.85f);
        expect_log("big note, no debounce: arms, one press is zero-length",
                   "S+ A+ A-");
        BOARD(0, 3.85f, 3.60f, 0.00f, 0.00f);
        expect_log("  both lift together: one release, no phantom", "S-");
        expect_int("  pair 1 disarmed", bd.pair[1].armed, 0);
        expect_int("  pair 0 never noticed", bd.pair[0].armed, 1);

        BOARD(0, 0.00f, 0.00f, 0.00f, 0.00f);
        expect_log("pair 0 leaves the backplate: pair 0 disarms", "Z-");

        /* The same big note under a debounce: the strike is an instant, so
         * the window never runs out, the pair stays independent, and
         * both notes are ordinary presses and releases. */
        pc.analog.latch_debounce_ms = 30.0f;
        {
            float b0[2] = { 0.00f, 0.00f }, b1[2] = { 3.85f, 3.85f },
                  b2[2] = { 0.00f, 0.00f };
            reset_log();
            analog_report(&bd.pair[1], &pc, b1, 100000000ull);
            analog_report(&bd.pair[0], &pc, b0, 100000000ull);
            expect_log("big note, 30ms debounce: two plain presses",
                       "A+ S+");
            reset_log();
            analog_report(&bd.pair[1], &pc, b2, 112000000ull);
            expect_log("  released 12ms later: two plain releases",
                       "A- S-");
            expect_int("  never armed", bd.pair[1].armed, 0);
        }
        pc.analog.latch_debounce_ms = 0.0f;
        expect_int("  nothing held anywhere",
                   held_out[0] + held_out[1] + held_out[2] + held_out[3], 0);

        /* The shared timer: two plants pending at once, one deadline each,
         * and the timerfd follows the EARLIER. A tick arms only the pair
         * whose window has run out. */
        pc.analog.latch_debounce_ms = 30.0f;
        uint64_t wdl = 0;
        float a0[2] = { 3.85f, 3.85f }, a1[2] = { 3.85f, 3.85f };
        memset(held_out, 0, sizeof held_out);
        analog_report(&bd.pair[1], &pc, a1, 10000000ull);
        analog_report(&bd.pair[0], &pc, a0, 20000000ull);
        expect_int("two plants pending: one deadline",
                   analog_dev_deadline(&bd, &pc, &wdl), 1);
        expect_int("  it is pair 1's, the earlier (40ms)",
                   (int)(wdl / 1000000ull), 40);
        reset_log();
        analog_dev_tick(&bd, &pc, wdl);
        expect_int("  the tick arms pair 1", bd.pair[1].armed, 1);
        expect_int("  and not pair 0, 10ms short", bd.pair[0].armed, 0);
        expect_int("  the timer moves on to pair 0's (50ms)",
                   analog_dev_deadline(&bd, &pc, &wdl) &&
                   wdl / 1000000ull == 50, 1);
        analog_dev_tick(&bd, &pc, wdl);
        expect_int("  which arms pair 0 in turn", bd.pair[0].armed, 1);
        expect_int("  and nothing is left to wait for",
                   analog_dev_deadline(&bd, &pc, &wdl), 0);
        #undef BOARD
        close(fd[0]);
        close(fd[1]);
    }
skip_t:

    puts("U. two digital pairs: separate machines, and a mixed board");
    {
        oid_config_t pc;
        memset(&pc, 0, sizeof pc);
        pc.n_pairs = 2;
        pc.pair[0] = (keypair_t){ .k1 = KEY_D, .k2 = KEY_F,
                                  .mode = MODE_TRILL };
        pc.pair[1] = (keypair_t){ .k1 = KEY_J, .k2 = KEY_K,
                                  .mode = MODE_TRILL };
        const int xcodes[4] = { KEY_D, KEY_F, KEY_J, KEY_K };
        memcpy(vcode, xcodes, sizeof vcode);
        input_dev_t in;
        memset(&in, 0, sizeof in);
        memset(held_out, 0, sizeof held_out);
        #define KEY(c, v) do {                                              \
            struct input_event ie = { .type = EV_KEY, .code = (c),          \
                                      .value = (v) };                       \
            reset_log();                                                    \
            process_event(&in, &ie, &pc);                                   \
        } while (0)

        KEY(KEY_D, 1); expect_log("pair 0 k1 down", "D+");
        KEY(KEY_J, 1); expect_log("pair 1 k1 down: no stealing across pairs",
                                  "J+");
        KEY(KEY_F, 1); expect_log("pair 0 k2: trills inside pair 0 only",
                                  "D- F+");
        expect_int("  pair 1's key still held", held_out[2], 1);
        KEY(KEY_D, 0); expect_log("pair 0 k1 up: pair 0 falls back", "F- D+");
        KEY(KEY_J, 0); expect_log("pair 1 k1 up: just a release", "J-");
        KEY(KEY_F, 0); KEY(KEY_K, 1);
        expect_log("pair 1 k2 alone", "K+");
        KEY(KEY_K, 0);
        KEY(KEY_A, 1); expect_log("a key in no pair passes through", "");

        /* Mixed board: dons analog, kats digital trill. On the analog
         * board only the analog pair's digital copies are dropped - the
         * digital pair has nobody else to drive it. */
        pc.pair[0].mode = MODE_ANALOG;
        memset(&in, 0, sizeof in);
        in.analog = 1;
        memset(held_out, 0, sizeof held_out);
        KEY(KEY_D, 1); expect_log("analog pair's digital copy: dropped", "");
        KEY(KEY_J, 1); expect_log("digital pair on the same board: driven",
                                  "J+");
        KEY(KEY_K, 1); expect_log("  and trills", "J- K+");
        KEY(KEY_J, 0); KEY(KEY_K, 0); KEY(KEY_D, 0);

        /* release_stuck on a dying device covers every pair. */
        memset(&in, 0, sizeof in);
        pc.pair[0].mode = MODE_TRILL;
        memset(held_out, 0, sizeof held_out);
        KEY(KEY_D, 1); KEY(KEY_K, 1);
        reset_log();
        for (int p = 0; p < pc.n_pairs; p++)
            release_stuck(&in.machine[p], &pc.pair[p]);
        expect_log("device dies holding both pairs: both released",
                   "D- K-");
        #undef KEY
        const int dcodes[4] = VCODES_DEFAULT;
        memcpy(vcode, dcodes, sizeof vcode);
    }

    puts("V. config: a closed schema, and pairs share nothing");
    {
        /* `msg` must appear in what a refusal logs, so a case cannot pass
         * by being refused for some unrelated reason. */
        #define PAIR_FJ "  - {keys: [KEY_F, KEY_J]}\n"
        static const struct { const char *what, *yaml; int ok, n;
                              const char *msg; } cf[] = {
            { "one pair, with its mode and a hid override",
              "pairs:\n  - {keys: [KEY_Z, KEY_X], mode: analog, "
              "hid: [0x1d, auto]}\n", 1, 1, NULL },
            { "two pairs, mode defaulted from the top",
              "mode: last\npairs:\n"
              "  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "  - {keys: [KEY_D, KEY_K]}\n", 1, 2, NULL },
            { "no pairs: is refused - there is no built-in pair",
              "mode: trill\n", 0, 0, "'pairs' is required" },
            { "a typo at the root is refused",
              "pair:\n" PAIR_FJ, 0, 0, "unknown key 'pair'" },
            { "the old socd: field is just an unknown key",
              "socd: toggle\npairs:\n" PAIR_FJ, 0, 0,
              "unknown key 'socd'" },
            { "the old keys: block is just an unknown key",
              "keys: {k1: KEY_Z, k2: KEY_X}\npairs:\n" PAIR_FJ, 0, 0,
              "unknown key 'keys'" },
            { "an old audio: block is just an unknown key",
              "audio: {enabled: true}\npairs:\n" PAIR_FJ, 0, 0,
              "unknown key 'audio'" },
            { "the old k1/v1 spelling on a pair is refused",
              "pairs:\n  - {k1: KEY_F, k2: KEY_J, v1: KEY_1, v2: KEY_2}\n",
              0, 0, "unknown key 'pairs[0].k1'" },
            { "an old mode name is refused, synonyms included",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: toggle}\n", 0, 0,
              "'pairs[0].mode' must be" },
            { "'off' is not a mode any more",
              "mode: off\npairs:\n" PAIR_FJ, 0, 0, "'mode' must be" },
            { "keys must be exactly two",
              "pairs:\n  - {keys: [KEY_F, KEY_J, KEY_K]}\n", 0, 0,
              "'pairs[0].keys' must be a list of two keys" },
            { "an unknown key under analog is refused",
              "pairs:\n" PAIR_FJ "analog: {gate: true}\n", 0, 0,
              "unknown key 'analog.gate'" },
            { "an unknown key under rapid_trigger is refused",
              "pairs:\n" PAIR_FJ "analog: {rapid_trigger: "
              "{deep_press_mm: 1}}\n", 0, 0,
              "unknown key 'analog.rapid_trigger.deep_press_mm'" },
            { "backplate_mm belongs to analog, not rapid_trigger",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "analog: {backplate_mm: 0.15}\n", 1, 1, NULL },
            { "the old rapid_trigger.bottom_out_mm is refused",
              "pairs:\n" PAIR_FJ "analog: {rapid_trigger: "
              "{bottom_out_mm: 0.2}}\n", 0, 0,
              "unknown key 'analog.rapid_trigger.bottom_out_mm'" },
            { "an unknown key under uinput is refused",
              "pairs:\n" PAIR_FJ "uinput: {nmae: x}\n", 0, 0,
              "unknown key 'uinput.nmae'" },
            { "a key given twice is refused",
              "mode: last\nmode: trill\npairs:\n" PAIR_FJ, 0, 0,
              "'mode' is given more than once" },
            { "both keys of a pair the same is refused",
              "pairs:\n  - {keys: [KEY_F, KEY_F]}\n", 0, 0,
              "both keys are the same key" },
            { "a key in two pairs is refused",
              "pairs:\n" PAIR_FJ "  - {keys: [KEY_J, KEY_K]}\n", 0, 0,
              "share a key" },
            { "one hid override in two pairs is refused",
              "pairs:\n"
              "  - {keys: [KEY_F, KEY_J], hid: [9, auto]}\n"
              "  - {keys: [KEY_D, KEY_K], hid: [auto, 9]}\n",
              0, 0, "both override a key to hid 0x09" },
            { "hid usage 0 is refused",
              "pairs:\n  - {keys: [KEY_F, KEY_J], hid: [0, auto]}\n", 0, 0,
              "'pairs[0].hid' must be" },
            { "a pair entry without keys is refused",
              "pairs:\n  - {mode: last}\n", 0, 0,
              "'pairs[0].keys' is required" },
            { "conditional_actuation_mm between actuation and backplate is accepted",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "analog: {actuation_mm: 0.2, conditional_actuation_mm: 2.0, "
              "backplate_mm: 0.5}\n", 1, 1, NULL },
            { "conditional_actuation_mm equal to backplate is accepted",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "analog: {travel_mm: 4.0, actuation_mm: 0.2, "
              "conditional_actuation_mm: 3.25, backplate_mm: 0.75}\n",
              1, 1, NULL },
            { "conditional_actuation_mm shallower than actuation_mm is refused",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "analog: {actuation_mm: 1.0, conditional_actuation_mm: 0.5}\n",
              0, 0, "must be at least actuation_mm" },
            { "conditional_actuation_mm deeper than backplate is refused",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "analog: {travel_mm: 4.0, actuation_mm: 0.2, "
              "conditional_actuation_mm: 3.5, backplate_mm: 0.75}\n",
              0, 0, "must not exceed the backplate" },
            { "backplate_mm accepts [k1, k2]",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "analog: {travel_mm: 4.0, actuation_mm: 1.0, "
              "backplate_mm: [0.15, 0.35]}\n", 1, 1, NULL },
            { "backplate_mm list must have two entries (too short)",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "analog: {backplate_mm: [0.15]}\n",
              0, 0, "list of two non-negative numbers" },
            { "backplate_mm list must have two entries (too long)",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "analog: {backplate_mm: [0.15, 0.2, 0.25]}\n",
              0, 0, "list of two non-negative numbers" },
            { "backplate_mm list with negative value is refused",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "analog: {backplate_mm: [0.15, -0.1]}\n",
              0, 0, "list of two non-negative numbers" },
            { "backplate_mm list with zero k2 is refused",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "analog: {backplate_mm: [0.15, 0]}\n",
              0, 0, "'analog.backplate_mm' (k2) must be greater than 0" },
            { "backplate_mm list with k2 >= travel_mm is refused",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "analog: {travel_mm: 4.0, backplate_mm: [0.15, 4.0]}\n",
              0, 0, "'analog.backplate_mm' (k2)" },
            { "actuation_mm past k2 backplate is refused",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "analog: {travel_mm: 4.0, actuation_mm: 3.5, "
              "backplate_mm: [0.2, 0.75]}\n",
              0, 0, "backplate (k2)" },
            { "conditional_actuation_mm past k2 backplate is refused",
              "pairs:\n  - {keys: [KEY_F, KEY_J], mode: analog}\n"
              "analog: {travel_mm: 4.0, actuation_mm: 0.2, "
              "conditional_actuation_mm: 3.5, backplate_mm: [0.2, 0.75]}\n",
              0, 0, "must not exceed the backplate (k2)" },
        };
        #undef PAIR_FJ
        char path[] = "/tmp/machinetest-XXXXXX";
        char errp[] = "/tmp/machinetest-err-XXXXXX";
        int  tfd = mkstemp(path);
        int  efd = mkstemp(errp);
        for (size_t i = 0; tfd >= 0 && efd >= 0 &&
                           i < sizeof cf / sizeof cf[0]; i++) {
            /* ftruncate leaves the offset where it was; rewind, or the next
             * log lands past a run of NULs and reads back as empty. */
            if (ftruncate(tfd, 0) != 0 || ftruncate(efd, 0) != 0 ||
                lseek(efd, 0, SEEK_SET) != 0 ||
                pwrite(tfd, cf[i].yaml, strlen(cf[i].yaml), 0) < 0) {
                printf("  FAIL could not write %s\n", path);
                fails++;
                break;
            }
            oid_config_t yc;
            config_init(&yc);
            g_log_quiet = 1;
            fflush(stderr);
            int saved = dup(2);
            dup2(efd, 2);                /* capture what the refusal says */
            int rc = load_config(path, &yc);
            fflush(stderr);
            dup2(saved, 2);
            close(saved);
            expect_int(cf[i].what, rc == 0, cf[i].ok);
            if (cf[i].msg) {
                char buf[2048] = "";
                ssize_t got = pread(efd, buf, sizeof buf - 1, 0);
                buf[got > 0 ? got : 0] = '\0';
                if (!strstr(buf, cf[i].msg)) {
                    printf("  FAIL   says \"%s\", logged: %s\n",
                           cf[i].msg, buf);
                    fails++;
                }
            }
            if (rc == 0 && cf[i].ok) {
                expect_int("  pair count", yc.n_pairs, cf[i].n);
                if (i == 0)
                    expect_int("  mode and hid on the pair",
                               yc.pair[0].hid_k1 == 0x1d &&
                               yc.pair[0].hid_k2 == -1 &&
                               yc.pair[0].mode == MODE_ANALOG, 1);
                if (i == 1)
                    expect_int("  per-pair mode, and the default",
                               yc.pair[0].mode == MODE_ANALOG &&
                               yc.pair[1].mode == MODE_LAST, 1);
                if (strcmp(cf[i].what, "backplate_mm accepts [k1, k2]") == 0)
                    expect_int("  k1/k2 backplate values parsed",
                               yc.analog.backplate_mm[0] == 0.15f &&
                               yc.analog.backplate_mm[1] == 0.35f, 1);
                config_free(&yc);
            }
        }
        if (tfd >= 0) { close(tfd); unlink(path); }
        if (efd >= 0) { close(efd); unlink(errp); }
    }

    puts("W. conditional actuation: deeper actuation while the other key is live on the backplate");
    {
        analog_config_t saved_analog = cfg.analog;
        cfg.analog.travel_mm                = 4.00f;
        cfg.analog.actuation_mm             = 0.20f;
        cfg.analog.conditional_actuation_mm = 2.00f;
        cfg.analog.backplate_mm[0]          = 0.75f; /* backplate at 3.25mm */
        cfg.analog.backplate_mm[1]          = 0.75f;
        cfg.analog.latch_debounce_ms        = 0.0f;
        cfg.analog.rt_enabled               = 1;
        cfg.analog.rt_press_mm              = 0.05f;
        cfg.analog.rt_release_mm            = 0.35f;
        analog_config_resolve(&cfg.analog);

        /* 1. Mid-travel overlap: k1 is live but not on the backplate, so k2
         * still uses shallow actuation. */
        fresh();
        sample(1.50f, 0.00f);
        expect_log("k1 actuates mid-travel", "Z+");
        sample(1.50f, 0.50f);
        expect_log("k2 actuates shallow while k1 is off the backplate", "X+");
        expect_int("  both down, not armed", ad.armed, 0);

        /* 2. Same-report 2B: pre-report live snapshot keeps k1/k2 symmetric. */
        fresh();
        sample(3.50f, 0.50f);
        expect_log("same-report 2B: both actuate shallow", "Z+ X+");

        /* 3. Plant into a rock: k1 live on the backplate holds k2 until
         * conditional_actuation_mm, then planting arms cleanly. */
        fresh();
        sample(4.00f, 0.00f);
        expect_log("k1 planted on backplate", "Z+");
        sample(4.00f, 0.50f);
        expect_log("k2 past actuation_mm does not fire yet", "");
        sample(4.00f, 1.90f);
        expect_log("k2 just below conditional_actuation_mm still silent", "");
        sample(4.00f, 2.00f);
        expect_log("k2 crosses conditional_actuation_mm", "X+");
        sample(4.00f, 3.25f);
        expect_log("k2 reaches backplate: latch arms, k1 releases", "Z-");
        expect_int("  armed", ad.armed, 1);

        /* 4. Rapid-trigger release clears conditional actuation before k1
         * leaves the backplate (backplate 3.25mm < rt release at 3.65mm). */
        fresh();
        sample(4.00f, 0.00f);
        expect_log("k1 bottoms", "Z+");
        sample(3.60f, 0.00f);
        expect_log("k1 rapid-trigger releases while still on backplate", "Z-");
        sample(3.50f, 0.50f);
        expect_log("k2 actuates shallow once k1 is no longer live", "X+");

        /* 5. Conditional actuation right at the backplate with 0 debounce:
         * k2 actuates and arms on the same report without losing note 2. */
        cfg.analog.conditional_actuation_mm = 3.25f;
        fresh();
        sample(4.00f, 0.00f);
        expect_log("k1 planted (cond == backplate)", "Z+");
        sample(4.00f, 3.00f);
        expect_log("k2 below backplate silent", "");
        sample(4.00f, 3.25f);
        expect_log("k2 hits backplate: arms and fires note 2", "Z- X+");
        expect_int("  armed", ad.armed, 1);

        /* 6. Rule 2 (rapid-trigger re-press after disarm parking) also honors
         * conditional_actuation_mm. */
        cfg.analog.conditional_actuation_mm = 2.00f;
        sample(2.00f, 2.00f);
        expect_log("disarm off backplate parks both keys in rule 2", "X-");
        expect_int("  disarmed", ad.armed, 0);
        sample(1.00f, 1.00f);
        expect_log("both descend to trough while parked", "");
        sample(4.00f, 1.00f);
        expect_log("k1 re-presses onto backplate", "Z+");
        sample(4.00f, 1.50f);
        expect_log("k2 reversal past press_mm below cond stays silent", "");
        sample(4.00f, 2.00f);
        expect_log("k2 reversal reaching cond fires", "X+");

        cfg.analog = saved_analog;
    }

    puts("X. asymmetric backplate_mm: separate k1 and k2 backplate lines");
    {
        analog_config_t saved_analog = cfg.analog;
        cfg.analog.travel_mm                = 4.00f;
        cfg.analog.actuation_mm             = 1.00f;
        cfg.analog.conditional_actuation_mm = 0.00f;
        cfg.analog.backplate_mm[0]          = 0.10f; /* k1 backplate at 3.90mm */
        cfg.analog.backplate_mm[1]          = 0.50f; /* k2 backplate at 3.50mm */
        cfg.analog.latch_debounce_ms        = 0.0f;
        cfg.analog.rt_enabled               = 1;
        cfg.analog.rt_press_mm              = 0.50f;
        cfg.analog.rt_release_mm            = 0.30f;
        analog_config_resolve(&cfg.analog);

        /* 1. Arming requires each key on its OWN backplate. */
        fresh();
        sample(3.70f, 3.60f);
        expect_log("k1 short of 3.90, k2 past 3.50: both actuate, no arm",
                   "Z+ X+");
        expect_int("  not armed", ad.armed, 0);
        sample(3.90f, 3.40f);
        expect_log("k1 reaches 3.90, k2 drops below 3.50: still no arm", "");
        expect_int("  still not armed", ad.armed, 0);
        sample(3.90f, 3.50f);
        expect_log("both reach their own backplates: arms silently", "Z-");
        expect_int("  armed", ad.armed, 1);

        /* 2. Armed rocking switches each key at its own backplate. */
        sample(3.85f, 3.55f);
        expect_log("k1 leaves 3.90 while k2 stays past 3.50: note", "X- Z+");
        sample(3.90f, 3.55f);
        expect_log("k1 returns to 3.90: note", "Z- X+");
        sample(3.90f, 3.50f);
        expect_log("k2 stays on 3.50 (below k1's 3.90): no note", "");
        sample(3.90f, 3.45f);
        expect_log("k2 leaves 3.50: note", "X- Z+");
        sample(3.90f, 3.50f);
        expect_log("k2 returns to 3.50: note", "Z- X+");

        /* 3. Disarming waits until BOTH leave their respective backplates. */
        sample(3.80f, 3.55f);
        expect_log("k1 leaves 3.90, k2 still on 3.50: note, stays armed",
                   "X- Z+");
        expect_int("  still armed", ad.armed, 1);
        sample(3.80f, 3.45f);
        expect_log("k2 leaves 3.50 too: disarms, release only", "Z-");
        expect_int("  disarmed", ad.armed, 0);
        expect_int("  nothing held", held_out[0] + held_out[1], 0);

        /* 4. Independent bottom-out re-press uses each key's own backplate.
         * Both keys are parked from the disarm above (k1=3.80, k2=3.45) with
         * rt_press_mm=0.50, so a small downward move only re-presses when it
         * reaches that key's backplate. */
        sample(3.88f, 3.45f);
        expect_log("k1 at 3.88 (past k2's 3.50, short of 3.90): silent", "");
        sample(3.90f, 3.45f);
        expect_log("k1 reaches 3.90: bottom-out re-press", "Z+");
        sample(3.90f, 3.50f);
        expect_log("k2 reaches 3.50: bottom-out re-press and arms", "Z- X+");
        expect_int("  armed again", ad.armed, 1);

        /* 5. Conditional actuation checks whether the OTHER key is on its own
         * backplate. */
        cfg.analog.actuation_mm             = 0.20f;
        cfg.analog.conditional_actuation_mm = 2.00f;
        analog_config_resolve(&cfg.analog);

        fresh();
        sample(3.70f, 0.00f);
        expect_log("k1 at 3.70 (short of 3.90)", "Z+");
        sample(3.70f, 0.50f);
        expect_log("k2 actuates shallow while k1 is off its backplate", "X+");

        fresh();
        sample(0.00f, 3.55f);
        expect_log("k2 planted on its 3.50 backplate", "X+");
        sample(0.50f, 3.55f);
        expect_log("k1 past actuation_mm held back by k2 on backplate", "");
        sample(2.00f, 3.55f);
        expect_log("k1 crosses conditional_actuation_mm", "Z+");
        sample(3.90f, 3.55f);
        expect_log("k1 reaches 3.90: arms, k2 releases", "X-");
        expect_int("  armed", ad.armed, 1);

        cfg.analog = saved_analog;
    }

    puts("Y. calibration: guided takes to an even backplate_mm");
    {
        analog_config_t saved_analog = cfg.analog;
        cfg.analog.travel_mm                = 4.00f;
        cfg.analog.actuation_mm             = 0.20f;
        cfg.analog.conditional_actuation_mm = 0.00f;
        cfg.analog.latch_debounce_ms        = 30.0f;
        analog_config_resolve(&cfg.analog);
        float   *bp = cfg.analog.backplate_mm;
        calib_t  c;
        rock_t   r = { { 0.30f, 0.80f }, 12, 6, 0, 0, 20, 0, 0 };

        /* 1. An uneven setting: three agreeing takes find the even one. */
        bp[0] = bp[1] = 0.10f;
        calib_init(&c, &cfg, 0);
        expect_int("one take is not enough", rock_take(&c, &r), 0);
        expect_int("nor two", rock_take(&c, &r), 0);
        expect_int("three that agree are", rock_take(&c, &r), 1);
        expect_int("  they agree", c.res.agree, 1);
        expect_int("  recommended as evener", c.res.verdict, ROCK_EVENER);
        expect_near("  k1 near 0.30", c.res.mm[0], 0.30f, 0.15f);
        expect_near("  k2 near 0.80", c.res.mm[1], 0.80f, 0.15f);
        calib_free(&c);

        /* 2. Already there: nothing to change. */
        bp[0] = 0.25f; bp[1] = 0.75f;
        calib_init(&c, &cfg, 0);
        for (int i = 0; i < 3; i++) rock_take(&c, &r);
        expect_int("an even, small setting is kept", c.res.verdict, ROCK_KEEP);
        expect_near("  k1 unchanged", c.res.mm[0], 0.25f, 0);
        calib_free(&c);

        /* 3. Same rhythm on smaller backplates: worth changing for the feel.
         * Fast fingers make the width matter little to the rhythm. */
        rock_t quick = { { 0.30f, 0.30f }, 0.2, 6, 0, 0, 20, 0, 0 };
        bp[0] = 1.43f; bp[1] = 0.67f;
        calib_init(&c, &cfg, 0);
        for (int i = 0; i < 3; i++) rock_take(&c, &quick);
        expect_int("a wide setting shrinks when the rhythm holds",
                   c.res.verdict, ROCK_SMALLER);
        expect_int("  neither key got wider",
                   c.res.mm[0] <= bp[0] && c.res.mm[1] <= bp[1], 1);
        calib_free(&c);

        /* 4. What does not count as a take. */
        bp[0] = bp[1] = 0.10f;
        calib_init(&c, &cfg, 0);
        rock_t shorty = r, wobbly = r, odd = r, resting = r;
        shorty.cycles     = 5;    /* four whole ones */
        wobbly.jitter_ms  = 30;
        odd.late_k2       = 25;
        resting.rest      = 0.50f;
        rock_take(&c, &shorty);
        expect_int("a short rock is not a take", c.n_takes, 0);
        rock_take(&c, &wobbly);
        expect_int("a wobbly one is", c.n_takes, 1);
        expect_int("  but is not solved from", c.res.n_good, 0);
        rock_take(&c, &resting);
        expect_int("fingers left resting on the keys still end it",
                   c.res.n_good, 1);
        rock_take(&c, &odd);
        expect_int("two that agree and one that strays: not done",
                   rock_take(&c, &r), 0);
        expect_int("  not agreed", c.res.agree, 0);
        expect_int("a third that agrees outvotes the stray",
                   rock_take(&c, &r), 1);
        expect_int("  which is left out", c.res.n_good - c.res.n_used, 1);
        expect_near("  k2 near 0.80", c.res.mm[1], 0.80f, 0.15f);
        calib_free(&c);

        /* 5. Fingers that hover: even only at a pair nobody should play on.
         * The answer keeps the split between the keys and stays off the
         * widest pair, instead of stopping at [max, max]. */
        rock_t hover = { { 1.30f, 1.70f }, 12, 6, 0, 0, 20, 0, 0 };
        bp[0] = bp[1] = 0.10f;
        calib_init(&c, &cfg, 0);
        for (int i = 0; i < 3; i++) rock_take(&c, &hover);
        expect_int("hovering is not chased to the widest pair", c.res.at_max,
                   0);
        expect_int("  the pair stays moderate",
                   c.res.mm[0] + c.res.mm[1] < 1.8f, 1);
        expect_near("  the split survives", c.res.mm[1] - c.res.mm[0], 0.40f,
                    0.20f);
        calib_free(&c);

        /* 6. Steady, but in close pairs: k1 lands just before k2 lifts and
         * the other way round. No backplate evens that, so it is no take. */
        rock_t pairs = r;
        pairs.hover_ms = 50;
        calib_init(&c, &cfg, 0);
        rock_take(&c, &pairs);
        expect_int("a steady rock no backplate can even is not solved from",
                   c.n_takes == 1 && c.res.n_good == 0, 1);
        expect_int("  there is still an answer, the starting point",
                   c.res.verdict, ROCK_DEFAULT);
        expect_near("  k1 at 10% of travel", c.res.mm[0], 0.40f, 0.001f);
        int over = 0;
        for (int i = 1; i < CALIB_MAX_TAKES; i++) over = rock_take(&c, &pairs);
        expect_int("  and it does not ask forever", over, 1);
        calib_free(&c);

        /* 7. Wobbly takes: an estimate, marked as one, that leans the way
         * the takes do without going far from the starting point. */
        rock_t rough = r;
        rough.even[0]   = 0.10f;
        rough.even[1]   = 1.10f;
        rough.jitter_ms = 30;
        calib_init(&c, &cfg, 0);
        for (int i = 0; i < 3; i++) rock_take(&c, &rough);
        expect_int("wobbly takes give a rough estimate", c.res.verdict,
                   ROCK_ROUGH);
        expect_int("  not a confident one", c.res.agree, 0);
        expect_int("  leaning towards k2", c.res.mm[1] > c.res.mm[0], 1);
        expect_int("  within reason", c.res.mm[0] >= 0.10f &&
                   c.res.mm[1] <= 1.10f, 1);
        calib_free(&c);

        /* 8. A backplate the player does not reach loses the strokes. */
        rock_t shy = r;
        shy.shy_mm = 0.10f;
        bp[0] = bp[1] = 0.05f;
        calib_init(&c, &cfg, 0);
        for (int i = 0; i < 3; i++) rock_take(&c, &shy);
        expect_int("a backplate out of reach is found out", c.res.verdict,
                   ROCK_STROKES);
        expect_int("  and the answer is in reach",
                   c.res.mm[0] >= 0.10f && c.res.mm[1] >= 0.10f, 1);
        calib_free(&c);
        expect_int("nothing leaked to the virtual keyboard", g_no_output, 0);

        cfg.analog = saved_analog;
    }

    printf("\n%s\n", fails ? "FAILURES ABOVE" : "all assertions passed");
    return fails ? 1 : 0;
}
