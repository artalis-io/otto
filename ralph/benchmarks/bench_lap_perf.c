/*
 * bench_lap_perf.c - Performance benchmarks for LAP solver optimizations
 *
 * Measures JVC solver performance across problem sizes and compares with LP.
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lap.h"
#include "sh_pal.h"

/* High-resolution monotonic timing */
static double get_time_ms(void) {
    return (double)sh_monotonic_ns() * 1e-6;
}

/* Portable deterministic SplitMix64 PRNG */
static uint64_t splitmix64_next(uint64_t *state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static double splitmix64_unit(uint64_t *state) {
    return (double)(splitmix64_next(state) >> 11) * (1.0 / 9007199254740992.0);
}

/* Problem generators */
static void generate_random(int n, double *cost, uint64_t seed) {
    uint64_t rng = seed;
    for (int i = 0; i < n * n; i++) {
        cost[i] = (double)(splitmix64_next(&rng) % 10000ULL) / 100.0;
    }
}

static void generate_geometric(int n, double *cost, uint64_t seed) {
    uint64_t rng = seed;
    double *x = malloc((size_t)n * sizeof(double));
    double *y = malloc((size_t)n * sizeof(double));
    if (!x || !y) {
        free(x);
        free(y);
        return;
    }

    for (int i = 0; i < n; i++) {
        x[i] = splitmix64_unit(&rng) * 100.0;
        y[i] = splitmix64_unit(&rng) * 100.0;
    }

    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            double dx = x[i] - x[j];
            double dy = y[i] - y[j];
            cost[i * n + j] = sqrt(dx * dx + dy * dy);
        }
    }

    free(x);
    free(y);
}

/* Benchmark runner */
typedef struct {
    double min_ms;
    double max_ms;
    double avg_ms;
    double total_cost;
    int valid;
} BenchResult;

static BenchResult bench_jvc(int n, double *cost, int warmup, int trials) {
    BenchResult result = {1e9, 0.0, 0.0, 0.0, 1};
    int *row_sol = malloc((size_t)n * sizeof(int));
    if (!row_sol || trials <= 0) {
        free(row_sol);
        result.min_ms = 0.0;
        result.valid = 0;
        return result;
    }
    double cost_val = 0.0;

    /* Warmup */
    for (int i = 0; i < warmup; i++) {
        ralph_lap_solve(n, cost, RALPH_LAP_MINIMIZE, row_sol, NULL, NULL, NULL, NULL);
    }

    /* Timed runs */
    double total = 0.0;
    int completed = 0;
    for (int i = 0; i < trials; i++) {
        double start = get_time_ms();
        RalphLapStatus status = ralph_lap_solve(n, cost, RALPH_LAP_MINIMIZE,
                                                 row_sol, NULL, NULL, NULL, &cost_val);
        double elapsed = get_time_ms() - start;

        if (status != RALPH_LAP_SUCCESS) {
            result.valid = 0;
            break;
        }

        total += elapsed;
        completed++;
        if (elapsed < result.min_ms) result.min_ms = elapsed;
        if (elapsed > result.max_ms) result.max_ms = elapsed;
    }

    if (completed > 0) {
        result.avg_ms = total / (double)completed;
        result.total_cost = cost_val;
    } else {
        result.min_ms = 0.0;
        result.avg_ms = 0.0;
        result.total_cost = 0.0;
    }

    /* Verify solution */
    if (result.valid && completed > 0) {
        result.valid = ralph_lap_verify(n, cost, row_sol, NULL);
    } else {
        result.valid = 0;
    }

    free(row_sol);
    return result;
}

static BenchResult bench_lp(int n, double *cost, int trials) {
    BenchResult result = {1e9, 0.0, 0.0, 0.0, 1};
    int *row_sol = malloc((size_t)n * sizeof(int));
    if (!row_sol || trials <= 0) {
        free(row_sol);
        result.min_ms = 0.0;
        result.valid = 0;
        return result;
    }
    double cost_val = 0.0;

    /* LP is slow, fewer trials */
    double total = 0.0;
    int completed = 0;
    for (int i = 0; i < trials; i++) {
        double start = get_time_ms();
        RalphLapStatus status = ralph_lap_solve_lp(n, cost, RALPH_LAP_MINIMIZE,
                                                    row_sol, &cost_val);
        double elapsed = get_time_ms() - start;

        if (status != RALPH_LAP_SUCCESS) {
            result.valid = 0;
            break;
        }

        total += elapsed;
        completed++;
        if (elapsed < result.min_ms) result.min_ms = elapsed;
        if (elapsed > result.max_ms) result.max_ms = elapsed;
    }

    if (completed > 0) {
        result.avg_ms = total / (double)completed;
        result.total_cost = cost_val;
    } else {
        result.min_ms = 0.0;
        result.avg_ms = 0.0;
        result.total_cost = 0.0;
        result.valid = 0;
    }

    free(row_sol);
    return result;
}

/* Print results */
static void print_header(void) {
    printf("┌────────┬─────────────────────────────────────┬─────────────────────┬──────────┐\n");
    printf("│  Size  │         JVC (ms)                    │      LP (ms)        │ Speedup  │\n");
    printf("│        │   min      avg      max    valid    │   avg      valid    │          │\n");
    printf("├────────┼─────────────────────────────────────┼─────────────────────┼──────────┤\n");
}

static void print_row(int n, BenchResult jvc, BenchResult lp, int skip_lp) {
    if (skip_lp) {
        printf("│ %6d │ %7.3f %8.3f %8.3f   %s   │       N/A           │    N/A   │\n",
               n, jvc.min_ms, jvc.avg_ms, jvc.max_ms, jvc.valid ? "✓" : "✗");
    } else if (jvc.valid && lp.valid && jvc.avg_ms > 0.0) {
        double speedup = lp.avg_ms / jvc.avg_ms;
        printf("│ %6d │ %7.3f %8.3f %8.3f   %s   │ %9.2f   %s   │ %6.1fx  │\n",
               n, jvc.min_ms, jvc.avg_ms, jvc.max_ms, jvc.valid ? "✓" : "✗",
               lp.avg_ms, lp.valid ? "✓" : "✗", speedup);
    } else {
        printf("│ %6d │ %7.3f %8.3f %8.3f   %s   │ %9.2f   %s   │    N/A   │\n",
               n, jvc.min_ms, jvc.avg_ms, jvc.max_ms, jvc.valid ? "✓" : "✗",
               lp.avg_ms, lp.valid ? "✓" : "✗");
    }
}

static void print_footer(void) {
    printf("└────────┴─────────────────────────────────────┴─────────────────────┴──────────┘\n");
}

/* Main benchmark */
int main(int argc, char *argv[]) {
    int quick_mode = (argc > 1 && strcmp(argv[1], "--quick") == 0);

    printf("\n");
    printf("╔═══════════════════════════════════════════════════════════════════════════════╗\n");
    printf("║                     Ralph LAP Performance Benchmark                            ║\n");
    printf("║                     JVC Algorithm vs LP Solver                                 ║\n");
    printf("╚═══════════════════════════════════════════════════════════════════════════════╝\n\n");

    /* Size scaling benchmark */
    printf("=== Random Cost Matrix (seed=42) ===\n\n");
    print_header();

    int sizes[] = {50, 100, 200, 300, 500, 750, 1000, 1500, 2000};
    int num_sizes = quick_mode ? 5 : 9;
    int lp_max_size = 50;  /* LP is too slow beyond this */

    for (int s = 0; s < num_sizes; s++) {
        int n = sizes[s];
        double *cost = malloc((size_t)n * (size_t)n * sizeof(double));
        if (!cost) return 1;
        generate_random(n, cost, 42);

        int warmup = (n <= 500) ? 3 : 1;
        int trials = (n <= 200) ? 10 : (n <= 500) ? 5 : 3;

        BenchResult jvc = bench_jvc(n, cost, warmup, trials);

        int skip_lp = (n > lp_max_size);
        BenchResult lp = {0};
        if (!skip_lp) {
            lp = bench_lp(n, cost, 3);
        }

        print_row(n, jvc, lp, skip_lp);

        free(cost);
    }

    print_footer();

    /* Problem type comparison */
    printf("\n=== Problem Type Comparison (n=200) ===\n\n");
    printf("┌──────────────────┬─────────────────────────────────────┬──────────┐\n");
    printf("│  Problem Type    │         JVC (ms)                    │  Cost    │\n");
    printf("│                  │   min      avg      max    valid    │          │\n");
    printf("├──────────────────┼─────────────────────────────────────┼──────────┤\n");

    int n = 200;
    double *cost = malloc((size_t)n * (size_t)n * sizeof(double));
    if (!cost) return 1;

    /* Random */
    generate_random(n, cost, 123);
    BenchResult r = bench_jvc(n, cost, 3, 10);
    printf("│ Random           │ %7.3f %8.3f %8.3f   %s   │ %8.2f │\n",
           r.min_ms, r.avg_ms, r.max_ms, r.valid ? "✓" : "✗", r.total_cost);

    /* Geometric */
    generate_geometric(n, cost, 123);
    r = bench_jvc(n, cost, 3, 10);
    printf("│ Geometric        │ %7.3f %8.3f %8.3f   %s   │ %8.2f │\n",
           r.min_ms, r.avg_ms, r.max_ms, r.valid ? "✓" : "✗", r.total_cost);

    printf("└──────────────────┴─────────────────────────────────────┴──────────┘\n");

    free(cost);

    /* Large problem scaling */
    if (!quick_mode) {
        printf("\n=== Large Problem Scaling (JVC only) ===\n\n");
        printf("┌────────┬─────────────────────────────────────┬──────────────┐\n");
        printf("│  Size  │         JVC (ms)                    │  Throughput  │\n");
        printf("│   n    │   min      avg      max    valid    │  (Mops/sec)  │\n");
        printf("├────────┼─────────────────────────────────────┼──────────────┤\n");

        int large_sizes[] = {1000, 2000, 3000, 4000, 5000};
        for (int s = 0; s < 5; s++) {
            int ln = large_sizes[s];
            double *lcost = malloc((size_t)ln * (size_t)ln * sizeof(double));
            if (!lcost) return 1;
            generate_random(ln, lcost, 42);

            BenchResult lr = bench_jvc(ln, lcost, 1, 3);
            double ops = (double)ln * ln * ln;  /* O(n^3) operations */
            double mops = (lr.avg_ms > 0.0) ? (ops / (lr.avg_ms * 1000.0)) : 0.0;

            printf("│ %6d │ %7.2f %8.2f %8.2f   %s   │ %10.1f   │\n",
                   ln, lr.min_ms, lr.avg_ms, lr.max_ms, lr.valid ? "✓" : "✗", mops);

            free(lcost);
        }

        printf("└────────┴─────────────────────────────────────┴──────────────┘\n");
    }

    printf("\n");
    return 0;
}
