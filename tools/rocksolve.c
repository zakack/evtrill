#define _GNU_SOURCE
/*
 * rocksolve - find the `backplate_mm: [k1, k2]` that makes a rock even, from
 * saved traces.
 *
 * The offline face of `evtrill -C`: the same solver (see Calibration in
 * evtrill.c), fed from files. A trace can hold many takes; both keys coming
 * up past half travel separates them. Unlike -C it answers from whatever it
 * is given, and says when that is too little.
 *
 *   build:  cmake --build build --target rocksolve
 *   usage:  ./build/rocksolve [-c CONFIG] [-m MM] TRACE.csv...
 */
#include "trace.h"

static int usage(const char *prog) {
    fprintf(stderr,
            "usage: %s [-c CONFIG] [-m MM] TRACE.csv...\n"
            "  -c  thresholds for traces that record none (default: the\n"
            "      installed config); a trace that has its own keeps them\n"
            "  -m  widest backplate to consider (default %.1f)\n", prog,
            (double)ROCK_MAX_MM);
    return EXIT_FAILURE;
}

static void print_fit(const char *label, const rock_fit_t *f) {
    printf("  %-14s", label);
    for (int k = 0; k < ROCK_SLOTS; k++)
        printf("  %+6.1f%%", 100.0 * f->sum[k] / f->n);
    printf("   %5.1f%%  %5.1f%%\n", 100.0 * rock_bias(f),
           100.0 * rock_uneven(f));
}

int main(int argc, char **argv) {
    const char *config_path = NULL;
    float       max_mm = ROCK_MAX_MM;
    int         opt;

    while ((opt = getopt(argc, argv, "c:m:")) != -1) {
        char *end;
        switch (opt) {
            case 'c': config_path = optarg; break;
            case 'm': max_mm = strtof(optarg, &end);
                      if (end == optarg || *end || !(max_mm > 0.0f))
                          return usage(argv[0]);
                      break;
            default:  return usage(argv[0]);
        }
    }
    if (optind >= argc)
        return usage(argv[0]);

    size_t        n_tr = (size_t)(argc - optind);
    trace_t      *tr   = calloc(n_tr, sizeof(*tr));
    oid_config_t *cfg  = calloc(n_tr, sizeof(*cfg));
    rock_report_t **rep = calloc(n_tr, sizeof(*rep));
    if (!tr || !cfg || !rep) {
        fprintf(stderr, "rocksolve: out of memory\n");
        return EXIT_FAILURE;
    }

    /* Candidates are shared, so they have to fit every trace's thresholds. */
    int side = INT_MAX;
    for (size_t i = 0; i < n_tr; i++) {
        if (trace_load(argv[optind + (int)i], &tr[i]) != 0)
            return EXIT_FAILURE;
        config_init(&cfg[i]);
        if (trace_recorded(&tr[i]))
            trace_apply_recorded(&tr[i], &cfg[i]);
        else if (load_config(config_path ? config_path : default_config_path(),
                             &cfg[i]) != 0)
            return EXIT_FAILURE;
        int s = rock_side(&cfg[i].analog, max_mm);
        if (s < side) side = s;
    }
    if (side < 1) {
        fprintf(stderr, "rocksolve: these thresholds leave no backplate to "
                        "try\n");
        return EXIT_FAILURE;
    }

    rock_take_t *t = NULL;
    size_t       n = 0, cap = 0;
    printf("take    bpm  cycles  wobble   bias\n");
    for (size_t i = 0; i < n_tr; i++) {
        const char *path  = argv[optind + (int)i];
        size_t      found = n;
        if (!(rep[i] = calloc(tr[i].n, sizeof(**rep)))) {
            fprintf(stderr, "rocksolve: out of memory\n");
            return EXIT_FAILURE;
        }
        for (size_t j = 0; j < tr[i].n; j++)
            rep[i][j] = (rock_report_t){ (uint64_t)tr[i].f[j].us * 1000ull,
                                         { tr[i].f[j].mm[0], tr[i].f[j].mm[1] } };
        for (size_t a = 0, b; a < tr[i].n; a = b + 1) {
            for (b = a; b < tr[i].n && !rock_off(rep[i][b].mm, &cfg[i].analog);)
                b++;
            if (b == a)
                continue;
            t = rock_grow(t, n, &cap, sizeof(*t));
            if (rock_take_init(&t[n], &rep[i][a], b - a, &cfg[i], side) <
                ROCK_MIN_CYCLES)
                continue;
            n++;
            printf("%4zu  %5.0f  %6d  %5.1f%%  %4.1f%%  %s  %s\n", n,
                   60e9 / t[n - 1].cycle_ns, t[n - 1].cycles,
                   100.0 * t[n - 1].wobble, 100.0 * t[n - 1].bias,
                   t[n - 1].good ? "good" : "too uneven, skipped", path);
        }
        if (n == found)
            printf("  --    no rock of %d cycles or more  %s\n",
                   ROCK_MIN_CYCLES, path);
    }

    rock_result_t r;
    int           rc = rock_solve(t, n, side, &r);
    if (rc != 0) {
        printf(r.n_good ? "\nNo backplate keeps every stroke of the good "
                          "takes.\n"
                        : "\nNo take is even enough to solve from.\n");
    } else {
        printf("\nEach gap against an even one, over %d cycles from %d "
               "take%s:\n", r.will.n, r.n_used, r.n_used == 1 ? "" : "s");
        printf("  %-14s  %7s  %7s  %7s  %7s   %6s  %6s\n", "",
               "k1 up", "k1 down", "k2 up", "k2 down", "bias", "uneven");
        if (r.was.ok)
            print_fit("as played", &r.was);
        if (r.verdict != ROCK_KEEP) {
            char label[32];
            snprintf(label, sizeof(label), "[%.2f, %.2f]", (double)r.mm[0],
                     (double)r.mm[1]);
            print_fit(label, &r.will);
        }
        printf("  On this many cycles, any bias under %.1f%% is as good as "
               "the best.\n\n", 100.0 * r.limit);
        rock_print_verdict(&r);
        for (size_t i = 0; i < n; i++)
            if (t[i].good && !t[i].used)
                printf("Take %zu does not match the others and was left "
                       "out.\n", i + 1);
        if (r.n_good < ROCK_WANT_TAKES)
            printf("Provisional: %d good takes make a solid answer.\n",
                   ROCK_WANT_TAKES);
        else if (!r.agree)
            printf("Provisional: these takes do not agree with each other.\n");
    }

    for (size_t i = 0; i < n; i++) free(t[i].grid);
    for (size_t i = 0; i < n_tr; i++) {
        free(rep[i]);
        free(tr[i].f);
        config_free(&cfg[i]);
    }
    free(t); free(tr); free(cfg); free(rep);
    return rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
