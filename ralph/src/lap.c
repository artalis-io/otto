/*
 * lap.c - Linear Assignment Problem Solver
 *
 * Implementation of the Jonker-Volgenant-Castanon (JVC) algorithm.
 *
 * The algorithm has 4 phases:
 * 1. Column Reduction: Initialize column prices from minimum costs
 * 2. Reduction Transfer: Improve prices for singly-assigned rows
 * 3. Augmenting Row Reduction: Auction-style bidding (run twice)
 * 4. Augmentation: Dijkstra-based shortest path for remaining rows
 *
 * Performance optimizations:
 * - OpenMP SIMD for vectorized min-finding
 * - Aligned memory allocations for SIMD
 * - Parallel matrix operations
 */

#include "lap.h"
#include "ralph_lp.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include <stdatomic.h>

#ifdef _OPENMP
#include <omp.h>
#endif

/* Memory alignment for SIMD (64 bytes = AVX-512 cache line) */
#define LAP_ALIGNMENT 64

/* Heap threshold: use heap-based Dijkstra for n >= this value
 * The linear scan version is faster for smaller n due to:
 * - Lower constant factors
 * - Better cache utilization
 * - Simultaneous processing of columns at same distance
 * Heap is only beneficial for very large problems (n > 3000)
 */
#define LAP_HEAP_THRESHOLD 3000

/* SIMD threshold: use SIMD optimization for n >= this value */
#define LAP_SIMD_THRESHOLD 100

/* Parallel threshold: use OpenMP threading for n >= this value
 * Set very high to avoid parallel overhead - SIMD provides most benefit.
 * OpenMP thread parallelism only helps for very large problems where
 * thread creation/synchronization costs are amortized.
 */
#define LAP_PARALLEL_THRESHOLD 5000

/* Block size for cache-friendly column processing */
#define LAP_BLOCK_SIZE 64

/*
 * Process-wide default configuration settings.
 *
 * THREAD SAFETY: Access is atomic, but semantics are process-wide.
 * These defaults are copied to workspace cfg_* fields on creation.
 * The algorithm uses per-workspace config, so concurrent solves with
 * different workspaces are safe. However, changing these defaults
 * while workspaces are being created can lead to inconsistent config.
 *
 * RECOMMENDED: Set these at startup before any solving, or use
 * per-workspace configuration via RalphLapOptions for per-solve control.
 */
static atomic_int lap_parallel_enabled = 1;           /* Default parallelization setting */
static atomic_int lap_epsilon_scaling_enabled = 0;    /* Default ε-scaling setting */
static _Atomic double lap_epsilon_factor = 4.0;       /* Default ε reduction factor */

/* Integer overflow check for n*n*sizeof(type) allocations.
 * Returns 0 if safe, -1 if would overflow.
 * Checks: n*n fits in size_t, and n*n*elem_size fits in size_t.
 */
static int lap_check_size_overflow(size_t n, size_t elem_size) {
    /* Check n*n overflow */
    if (n > 0 && n > SIZE_MAX / n) {
        return -1;  /* n*n would overflow */
    }
    size_t n_squared = n * n;
    /* Check n*n*elem_size overflow */
    if (elem_size > 0 && n_squared > SIZE_MAX / elem_size) {
        return -1;  /* n*n*elem_size would overflow */
    }
    return 0;  /* Safe */
}

/* Aligned allocation helpers */
static void* lap_aligned_alloc(size_t size) {
#ifdef _WIN32
    return _aligned_malloc(size, LAP_ALIGNMENT);
#else
    void *ptr = NULL;
    if (posix_memalign(&ptr, LAP_ALIGNMENT, size) != 0) {
        return NULL;
    }
    return ptr;
#endif
}

static void lap_aligned_free(void *ptr) {
#ifdef _WIN32
    _aligned_free(ptr);
#else
    free(ptr);
#endif
}

/* ============================================================================
 * Workspace Structure (consolidated allocation)
 * ============================================================================ */

struct RalphLapWorkspace {
    int max_n;              /* Maximum problem size */

    /* Memory block (single allocation) */
    void *memory_block;
    size_t block_size;

    /* Working arrays (pointers into memory_block) */
    double *work_cost;      /* n×n working cost matrix */
    double *col_price;      /* Column dual variables (v) */
    double *row_price;      /* Row dual variables (u) */
    double *dist;           /* Shortest path distances */
    int *row_assign;        /* row_assign[i] = column assigned to row i */
    int *col_assign;        /* col_assign[j] = row assigned to column j */
    int *matches;           /* Number of times each row matches minimum */
    int *free_rows;         /* List of unassigned rows (2n capacity) */
    int *pred;              /* Predecessor row in augmenting path */
    int *col_list;          /* Columns partitioned by state */
    int *in_free_list;      /* Track which rows are in free list */

    /* Heap for Dijkstra (Phase 4) */
    int *heap;              /* Binary min-heap of column indices */
    int *heap_pos;          /* heap_pos[j] = position of column j in heap (-1 if not in heap) */

    /* Warm start state */
    int warm_start_valid;   /* 1 if warm start data is valid, 0 otherwise */
    int warm_start_n;       /* Problem size for warm start */
    double *warm_u;         /* Saved row duals for warm start */
    double *warm_v;         /* Saved column duals for warm start */
    int *warm_row_sol;      /* Saved row solution for warm start */
    int *warm_col_sol;      /* Saved column solution for warm start */

    /* Per-solve configuration (thread-safe - set before each solve) */
    int cfg_parallel;           /* Enable OpenMP parallelization */
    int cfg_epsilon_scaling;    /* Enable ε-scaling auction */
    double cfg_epsilon_factor;  /* ε reduction factor */
};

/* ============================================================================
 * Binary Heap for Dijkstra
 * ============================================================================ */

/* Swap two elements in heap and update positions */
static inline void heap_swap(int *heap, int *heap_pos, int i, int j) {
    int ci = heap[i];
    int cj = heap[j];
    heap[i] = cj;
    heap[j] = ci;
    heap_pos[ci] = j;
    heap_pos[cj] = i;
}

/* Sift up element at index i */
static inline void heap_sift_up(int *heap, int *heap_pos, const double *dist, int i) {
    while (i > 0) {
        int parent = (i - 1) / 2;
        if (dist[heap[i]] < dist[heap[parent]]) {
            heap_swap(heap, heap_pos, i, parent);
            i = parent;
        } else {
            break;
        }
    }
}

/* Sift down element at index i with heap size n */
static inline void heap_sift_down(int *heap, int *heap_pos, const double *dist, int i, int n) {
    while (1) {
        int smallest = i;
        int left = 2 * i + 1;
        int right = 2 * i + 2;

        if (left < n && dist[heap[left]] < dist[heap[smallest]]) {
            smallest = left;
        }
        if (right < n && dist[heap[right]] < dist[heap[smallest]]) {
            smallest = right;
        }

        if (smallest != i) {
            heap_swap(heap, heap_pos, i, smallest);
            i = smallest;
        } else {
            break;
        }
    }
}

/* Extract minimum from heap */
static inline int heap_pop(int *heap, int *heap_pos, const double *dist, int *heap_size) {
    int min_col = heap[0];
    heap_pos[min_col] = -1;
    (*heap_size)--;

    if (*heap_size > 0) {
        heap[0] = heap[*heap_size];
        heap_pos[heap[0]] = 0;
        heap_sift_down(heap, heap_pos, dist, 0, *heap_size);
    }

    return min_col;
}

/* Decrease key (update distance) for column in heap */
static inline void heap_decrease_key(int *heap, int *heap_pos, const double *dist, int col) {
    int pos = heap_pos[col];
    if (pos >= 0) {
        heap_sift_up(heap, heap_pos, dist, pos);
    }
}

/* ============================================================================
 * Workspace Management
 * ============================================================================ */

RalphLapWorkspace* ralph_lap_workspace_create(int max_n) {
    if (max_n <= 0) {
        return NULL;
    }

    RalphLapWorkspace *ws = (RalphLapWorkspace *)calloc(1, sizeof(RalphLapWorkspace));
    if (!ws) {
        return NULL;
    }

    ws->max_n = max_n;

    /* Calculate total memory needed with alignment padding */
    size_t n = (size_t)max_n;

    /* Check for overflow before n*n calculation */
    if (lap_check_size_overflow(n, sizeof(double)) != 0) {
        free(ws);
        return NULL;
    }
    size_t n2 = n * n;

    /* Calculate sizes with alignment for each array */
    size_t work_cost_size = ((n2 * sizeof(double) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t col_price_size = ((n * sizeof(double) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t row_price_size = ((n * sizeof(double) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t dist_size = ((n * sizeof(double) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t row_assign_size = ((n * sizeof(int) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t col_assign_size = ((n * sizeof(int) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t matches_size = ((n * sizeof(int) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t free_rows_size = ((2 * n * sizeof(int) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t pred_size = ((n * sizeof(int) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t col_list_size = ((n * sizeof(int) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t in_free_list_size = ((n * sizeof(int) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t heap_size = ((n * sizeof(int) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t heap_pos_size = ((n * sizeof(int) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    /* Warm start arrays */
    size_t warm_u_size = ((n * sizeof(double) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t warm_v_size = ((n * sizeof(double) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t warm_row_sol_size = ((n * sizeof(int) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;
    size_t warm_col_sol_size = ((n * sizeof(int) + LAP_ALIGNMENT - 1) / LAP_ALIGNMENT) * LAP_ALIGNMENT;

    ws->block_size = work_cost_size + col_price_size + row_price_size + dist_size +
                     row_assign_size + col_assign_size + matches_size + free_rows_size +
                     pred_size + col_list_size + in_free_list_size + heap_size + heap_pos_size +
                     warm_u_size + warm_v_size + warm_row_sol_size + warm_col_sol_size;

    /* Allocate single aligned block */
    ws->memory_block = lap_aligned_alloc(ws->block_size);
    if (!ws->memory_block) {
        free(ws);
        return NULL;
    }

    /* Set up pointers into the block */
    char *ptr = (char *)ws->memory_block;

    ws->work_cost = (double *)ptr; ptr += work_cost_size;
    ws->col_price = (double *)ptr; ptr += col_price_size;
    ws->row_price = (double *)ptr; ptr += row_price_size;
    ws->dist = (double *)ptr; ptr += dist_size;
    ws->row_assign = (int *)ptr; ptr += row_assign_size;
    ws->col_assign = (int *)ptr; ptr += col_assign_size;
    ws->matches = (int *)ptr; ptr += matches_size;
    ws->free_rows = (int *)ptr; ptr += free_rows_size;
    ws->pred = (int *)ptr; ptr += pred_size;
    ws->col_list = (int *)ptr; ptr += col_list_size;
    ws->in_free_list = (int *)ptr; ptr += in_free_list_size;
    ws->heap = (int *)ptr; ptr += heap_size;
    ws->heap_pos = (int *)ptr; ptr += heap_pos_size;
    /* Warm start arrays */
    ws->warm_u = (double *)ptr; ptr += warm_u_size;
    ws->warm_v = (double *)ptr; ptr += warm_v_size;
    ws->warm_row_sol = (int *)ptr; ptr += warm_row_sol_size;
    ws->warm_col_sol = (int *)ptr;

    /* Initialize warm start as invalid */
    ws->warm_start_valid = 0;
    ws->warm_start_n = 0;

    /* Initialize warm start arrays to safe values */
    memset(ws->warm_u, 0, n * sizeof(double));
    memset(ws->warm_v, 0, n * sizeof(double));
    for (size_t i = 0; i < n; i++) {
        ws->warm_row_sol[i] = RALPH_LAP_UNASSIGNED;
        ws->warm_col_sol[i] = RALPH_LAP_UNASSIGNED;
    }

    /* Initialize config with defaults (will be overwritten per-solve) */
    ws->cfg_parallel = lap_parallel_enabled;
    ws->cfg_epsilon_scaling = lap_epsilon_scaling_enabled;
    ws->cfg_epsilon_factor = lap_epsilon_factor;

    return ws;
}

void ralph_lap_workspace_free(RalphLapWorkspace *ws) {
    if (ws) {
        lap_aligned_free(ws->memory_block);
        free(ws);
    }
}

int ralph_lap_workspace_max_n(const RalphLapWorkspace *ws) {
    return ws ? ws->max_n : 0;
}

RalphLapStatus ralph_lap_warm_start(
    RalphLapWorkspace *ws,
    int n,
    const double *u,
    const double *v,
    const int *row_sol,
    const int *col_sol
) {
    if (!ws || n <= 0 || n > ws->max_n || !v) {
        return RALPH_LAP_INVALID_INPUT;
    }

    /* Store dimension */
    ws->warm_start_n = n;

    /* Copy column duals (required) */
    memcpy(ws->warm_v, v, n * sizeof(double));

    /* Copy row duals if provided */
    if (u) {
        memcpy(ws->warm_u, u, n * sizeof(double));
    } else {
        memset(ws->warm_u, 0, n * sizeof(double));
    }

    /* Copy solution if provided */
    if (row_sol && col_sol) {
        memcpy(ws->warm_row_sol, row_sol, n * sizeof(int));
        memcpy(ws->warm_col_sol, col_sol, n * sizeof(int));
    } else {
        /* Mark solution as invalid by setting to -1 */
        for (int i = 0; i < n; i++) {
            ws->warm_row_sol[i] = RALPH_LAP_UNASSIGNED;
            ws->warm_col_sol[i] = RALPH_LAP_UNASSIGNED;
        }
    }

    ws->warm_start_valid = 1;
    return RALPH_LAP_SUCCESS;
}

void ralph_lap_warm_start_clear(RalphLapWorkspace *ws) {
    if (ws) {
        ws->warm_start_valid = 0;
        ws->warm_start_n = 0;
    }
}

int ralph_lap_warm_start_valid(const RalphLapWorkspace *ws) {
    return ws ? ws->warm_start_valid : 0;
}

/* ============================================================================
 * Internal helpers
 * ============================================================================ */

/* Access cost matrix element */
#define COST(i, j) cost[(i) * n + (j)]

/* Check if value represents infinity/forbidden */
static inline int is_infinite(double val) {
    return val >= RALPH_LAP_INFINITY * 0.5;
}

/* Compare with tolerance */
static inline int approx_equal(double a, double b) {
    return fabs(a - b) < RALPH_LAP_TOLERANCE;
}

static inline int approx_less_or_equal(double a, double b) {
    return a < b || approx_equal(a, b);
}

/* ============================================================================
 * JVC Algorithm Implementation (Internal)
 * ============================================================================ */

/* Internal solver that works with a workspace */
static RalphLapStatus lap_solve_internal(
    int n,
    const double *cost,
    RalphLapObjective objective,
    int *row_sol,
    int *col_sol,
    double *u,
    double *v,
    double *total_cost,
    RalphLapWorkspace *ws
) {
    if (!ws) return RALPH_LAP_INVALID_INPUT;   /* reachable per cppcheck CTU */
    int i, j, k;
    RalphLapStatus status = RALPH_LAP_SUCCESS;

    /* Get working arrays from workspace */
    double *work_cost = ws->work_cost;
    double *col_price = ws->col_price;
    double *row_price = ws->row_price;
    double *dist = ws->dist;
    int *row_assign = ws->row_assign;
    int *col_assign = ws->col_assign;
    int *matches = ws->matches;
    int *free_rows = ws->free_rows;
    int *pred = ws->pred;
    int *col_list = ws->col_list;
    int *in_free_list = ws->in_free_list;
    int *heap = ws->heap;
    int *heap_pos = ws->heap_pos;

    /* Use heap for large problems */
    int use_heap = (n >= LAP_HEAP_THRESHOLD);

    /* Zero-initialize arrays */
    memset(col_price, 0, n * sizeof(double));
    memset(row_price, 0, n * sizeof(double));
    memset(matches, 0, n * sizeof(int));
    memset(in_free_list, 0, n * sizeof(int));

    /* Initialize assignments to unassigned */
    for (i = 0; i < n; i++) {
        row_assign[i] = RALPH_LAP_UNASSIGNED;
        col_assign[i] = RALPH_LAP_UNASSIGNED;
    }

    /* Copy cost matrix, negate if maximizing
     * IMPORTANT: Preserve INFINITY values so forbidden edges stay forbidden.
     * Guard work_cost != cost because callers (e.g. ralph_lap_solve_ex) may
     * pre-populate ws->work_cost with forbidden/qualification modifications. */
    if (objective == RALPH_LAP_MAXIMIZE) {
        for (size_t idx = 0; idx < (size_t)n * (size_t)n; idx++) {
            if (is_infinite(cost[idx])) {
                work_cost[idx] = RALPH_LAP_INFINITY;
            } else {
                work_cost[idx] = -cost[idx];
            }
        }
    } else if (work_cost != cost) {
        memcpy(work_cost, cost, (size_t)n * (size_t)n * sizeof(double));
    }

    /* ========================================================================
     * PHASE 1: Column Reduction
     * For each column, find minimum cost and use as column price.
     * Assign column to row with minimum cost if not already assigned.
     *
     * Optimization strategies:
     * - Small n: Row-major sequential scan (cache-friendly)
     * - Large n: Parallel column blocks with OpenMP
     * ======================================================================== */

    /* Temporary arrays to track min value and row per column */
    int *col_min_row = pred;  /* Reuse pred array temporarily */

    int use_parallel = ws->cfg_parallel && (n >= LAP_PARALLEL_THRESHOLD);
    int use_simd = (n >= LAP_SIMD_THRESHOLD);

    if (use_parallel) {
        /* Parallel version: process column blocks independently */
        #pragma omp parallel
        {
            #pragma omp for schedule(static)
            for (int jb = 0; jb < n; jb += LAP_BLOCK_SIZE) {
                int j_end = (jb + LAP_BLOCK_SIZE < n) ? jb + LAP_BLOCK_SIZE : n;

                /* Initialize block with first row */
                for (int jj = jb; jj < j_end; jj++) {
                    col_price[jj] = work_cost[jj];
                    col_min_row[jj] = 0;
                }

                /* Process all rows for this column block */
                for (int ii = 1; ii < n; ii++) {
                    const double *row_costs = &work_cost[ii * n];
                    for (int jj = jb; jj < j_end; jj++) {
                        if (row_costs[jj] < col_price[jj]) {
                            col_price[jj] = row_costs[jj];
                            col_min_row[jj] = ii;
                        }
                    }
                }
            }
        }
    } else {
        /* Sequential version: row-major access (cache-friendly for small n) */
        /* Initialize with first row */
        double * restrict cp = col_price;
        int * restrict cmr = col_min_row;
        const double * restrict wc = work_cost;

        #pragma omp simd
        for (j = 0; j < n; j++) {
            cp[j] = wc[j];
            cmr[j] = 0;
        }

        /* Process remaining rows with SIMD-friendly structure */
        for (i = 1; i < n; i++) {
            const double * restrict row_costs = &wc[i * n];
            /* Note: This loop has data dependencies preventing full SIMD,
             * but restrict pointers help compiler with aliasing analysis */
            for (j = 0; j < n; j++) {
                double rc = row_costs[j];
                if (rc < cp[j]) {
                    cp[j] = rc;
                    cmr[j] = i;
                }
            }
        }
    }

    /* Process columns in reverse order to assign (sequential - has dependencies) */
    for (j = n - 1; j >= 0; j--) {
        int min_row = col_min_row[j];
        matches[min_row]++;

        if (matches[min_row] == 1) {
            /* First time this row is matched - assign it */
            row_assign[min_row] = j;
            col_assign[j] = min_row;
        } else {
            /* Row already matched to another column */
            /* Check if this column is better than current */
            int cur_col = row_assign[min_row];
            if (cur_col >= 0 && col_price[j] < col_price[cur_col]) {
                /* Reassign to this column */
                col_assign[cur_col] = RALPH_LAP_UNASSIGNED;
                row_assign[min_row] = j;
                col_assign[j] = min_row;
            } else {
                col_assign[j] = RALPH_LAP_UNASSIGNED;
            }
        }
    }

    /* ========================================================================
     * PHASE 2: Reduction Transfer
     * For rows matched exactly once, compute the gap to the second-best
     * column and use it to improve column prices.
     *
     * Parallelization: Each row's reduction computation is independent.
     * Column price updates don't conflict (each singly-matched row has unique j1).
     * Free list building done separately to avoid synchronization.
     * ======================================================================== */
    int num_free = 0;

    /* Reduction transfer is sequential by construction: row i reads col_price[j]
     * for every j != j1, and rows before it have already written col_price at
     * their own j1. The loop therefore carries a dependency through col_price.
     *
     * This was an `omp parallel for` whose comment argued "each singly-matched
     * row has unique j1, so no race". That is true of the writes and says
     * nothing about the reads: while one thread writes col_price[j1], every
     * other thread reads that same element inside its inner loop. A read-write
     * data race, and the resulting price vector depended on thread scheduling.
     *
     * It was reachable in release builds -- ralph CFLAGS carry $(CC_OMP), which
     * is -fopenmp on GCC and Clang -- but no test or benchmark ever ran it: the
     * gate is n >= 5000 and the largest LAP case in the tree is n = 1000. The
     * sanitizer build hid it too, since CFLAGS_DEBUG omits CC_OMP.
     *
     * Running it serially is not a slowdown relative to what was verified: with
     * the pragma ignored the two branches compute identical values, differing
     * only in whether the free list is built in the same pass. A genuinely
     * parallel form has to read a snapshot of col_price, which yields a
     * different price vector than the sequential algorithm -- a separate change
     * with its own measurements, not a bug fix. */
    for (i = 0; i < n; i++) {
        if (matches[i] == 0) {
            /* Row not matched - add to free list */
            free_rows[num_free++] = i;
            in_free_list[i] = 1;
        } else if (matches[i] == 1) {
            /* Row matched exactly once - transfer reduction */
            int j1 = row_assign[i];
            double min_reduced = DBL_MAX;
            const double *row_costs = &work_cost[i * n];

            /* Find minimum reduced cost for columns other than j1 */
            for (j = 0; j < n; j++) {
                if (j != j1) {
                    double reduced = row_costs[j] - col_price[j];
                    if (reduced < min_reduced) {
                        min_reduced = reduced;
                    }
                }
            }

            /* Reduce column price by the gap */
            col_price[j1] -= min_reduced;
        }
    }

    /* ========================================================================
     * PHASE 3: Augmenting Row Reduction (Auction Phase)
     *
     * Two modes:
     * - Standard: Run twice for better convergence (original JVC)
     * - ε-scaling: Add epsilon to price adjustments for guaranteed progress
     *
     * For large n, we pre-compute reduced costs into dist[] array, then
     * use SIMD to find minimum. This trades memory bandwidth for SIMD gains.
     * ======================================================================== */
    int use_simd_auction = use_simd;

    /* Compute epsilon for ε-scaling mode */
    double epsilon = 0.0;
    if (ws->cfg_epsilon_scaling) {
        /* Find cost range to set epsilon */
        double max_cost = 0.0;
        for (i = 0; i < n; i++) {
            for (j = 0; j < n; j++) {
                double c = work_cost[i * n + j];
                if (c < RALPH_LAP_INFINITY * 0.5 && fabs(c) > max_cost) {
                    max_cost = fabs(c);
                }
            }
        }
        /* Small epsilon: just enough to break ties without affecting optimality
         * Use n² in denominator to make epsilon very small */
        epsilon = (max_cost > 0) ? max_cost / ((double)n * n * ws->cfg_epsilon_factor) : 1.0 / ((double)n * n * ws->cfg_epsilon_factor);
    }

    for (int loop = 0; loop < 2 && num_free > 0; loop++) {
        int k_free = 0;
        int max_iter = n * n;
        int iter = 0;

        while (k_free < num_free && iter < max_iter) {
            iter++;
            i = free_rows[k_free++];

            double u1 = DBL_MAX;
            double u2 = DBL_MAX;
            int j1 = -1, j2 = -1;
            const double *row_costs = &work_cost[i * n];

            if (use_simd_auction) {
                /*
                 * Optimized SIMD path: single pass to find min and second-min
                 * instead of three passes (compute dist[], find min, find j1/j2).
                 *
                 * Strategy: Process in blocks of 8, track per-block min/min2,
                 * then merge. This avoids the dist[] intermediate array and
                 * reduces memory bandwidth by ~2x.
                 */
                const int BLOCK = 8;
                int num_blocks = n / BLOCK;

                /* Process full blocks */
                for (int b = 0; b < num_blocks; b++) {
                    int base = b * BLOCK;
                    #pragma omp simd
                    for (int k = 0; k < BLOCK; k++) {
                        int jj = base + k;
                        double reduced = row_costs[jj] - col_price[jj];
                        if (reduced < u1) {
                            u2 = u1;
                            j2 = j1;
                            u1 = reduced;
                            j1 = jj;
                        } else if (reduced < u2) {
                            u2 = reduced;
                            j2 = jj;
                        }
                    }
                }

                /* Process remainder */
                for (j = num_blocks * BLOCK; j < n; j++) {
                    double reduced = row_costs[j] - col_price[j];
                    if (reduced < u1) {
                        u2 = u1;
                        j2 = j1;
                        u1 = reduced;
                        j1 = j;
                    } else if (reduced < u2) {
                        u2 = reduced;
                        j2 = j;
                    }
                }
            } else {
                for (j = 0; j < n; j++) {
                    double reduced = row_costs[j] - col_price[j];
                    if (reduced < u1) {
                        u2 = u1;
                        j2 = j1;
                        u1 = reduced;
                        j1 = j;
                    } else if (reduced < u2) {
                        u2 = reduced;
                        j2 = j;
                    }
                }
            }

            if (j1 < 0) {
                status = RALPH_LAP_INFEASIBLE;
                goto cleanup;
            }

            row_price[i] = u1;

            /* Price adjustment with optional epsilon for tie-breaking */
            if (u1 < u2 - RALPH_LAP_TOLERANCE - epsilon) {
                col_price[j1] = col_price[j1] - u2 + u1;
            } else if (col_assign[j1] >= 0 && j2 >= 0 && col_assign[j2] < 0) {
                /* j1 is assigned, j2 is free and within tolerance - use j2 */
                j1 = j2;
            } else if (ws->cfg_epsilon_scaling && col_assign[j1] >= 0) {
                /* ε-scaling: adjust price even in near-tie case */
                col_price[j1] = col_price[j1] - epsilon;
            }

            if (j1 < 0) {
                status = RALPH_LAP_INFEASIBLE;
                goto cleanup;
            }

            int prev_row = col_assign[j1];
            if (prev_row >= 0) {
                row_assign[prev_row] = RALPH_LAP_UNASSIGNED;
            }
            row_assign[i] = j1;
            col_assign[j1] = i;

            if (prev_row >= 0 && !in_free_list[prev_row]) {
                in_free_list[prev_row] = 1;
                if (loop == 1) {
                    free_rows[--k_free] = prev_row;
                } else {
                    free_rows[num_free++] = prev_row;
                }
            }
        }

        if (loop == 0) {
            num_free = 0;
            memset(in_free_list, 0, n * sizeof(int));
            for (i = 0; i < n; i++) {
                if (row_assign[i] == RALPH_LAP_UNASSIGNED) {
                    free_rows[num_free++] = i;
                    in_free_list[i] = 1;
                }
            }
        }
    }

    /* Count remaining free rows */
    num_free = 0;
    for (i = 0; i < n; i++) {
        if (row_assign[i] == RALPH_LAP_UNASSIGNED) {
            free_rows[num_free++] = i;
        }
    }

    /* ========================================================================
     * PHASE 4: Augmentation (Dijkstra-based shortest path)
     * For each remaining unassigned row, find shortest augmenting path.
     * Uses binary heap for O(n log n) per augmentation when n is large.
     * ======================================================================== */
    for (int f = 0; f < num_free; f++) {
        int free_row = free_rows[f];
        const double *row_costs = &work_cost[free_row * n];
        int end_col = -1;
        double min_dist = 0.0;

        /* Initialize distances and predecessors */
        #pragma omp simd
        for (j = 0; j < n; j++) {
            dist[j] = row_costs[j] - col_price[j];
            pred[j] = free_row;
        }

        if (use_heap) {
            /* ============================================================
             * HEAP-BASED DIJKSTRA (for large n)
             * O(n log n) per augmentation
             * ============================================================ */
            int heap_size = n;
            int num_scanned = 0;

            /* Build initial heap */
            for (j = 0; j < n; j++) {
                heap[j] = j;
                heap_pos[j] = j;
            }

            /* Heapify (build min-heap) */
            for (j = n / 2 - 1; j >= 0; j--) {
                heap_sift_down(heap, heap_pos, dist, j, n);
            }

            /* Process columns in order of increasing distance */
            while (heap_size > 0 && end_col < 0) {
                /* Extract minimum */
                j = heap_pop(heap, heap_pos, dist, &heap_size);
                min_dist = dist[j];
                col_list[num_scanned++] = j;

                /* Check if this is an unassigned column */
                if (col_assign[j] == RALPH_LAP_UNASSIGNED) {
                    end_col = j;
                    break;
                }

                /* Relax edges from assigned row */
                int assigned_row = col_assign[j];
                double h = work_cost[assigned_row * n + j] - col_price[j] - min_dist;
                const double *assigned_row_costs = &work_cost[assigned_row * n];

                for (k = 0; k < heap_size; k++) {
                    int jj = heap[k];
                    double new_dist = assigned_row_costs[jj] - col_price[jj] - h;

                    if (new_dist < dist[jj]) {
                        pred[jj] = assigned_row;
                        dist[jj] = new_dist;
                        heap_decrease_key(heap, heap_pos, dist, jj);
                    }
                }
            }

            /* Update column prices for all scanned columns */
            for (k = 0; k < num_scanned; k++) {
                j = col_list[k];
                col_price[j] += dist[j] - min_dist;
            }
        } else {
            /* ============================================================
             * LINEAR SCAN DIJKSTRA (for small n)
             * Lower constant factor for small problems
             * ============================================================ */
            int low = 0;    /* Start of scanned columns with min distance */
            int up = 0;     /* Start of columns not yet scanned */
            int last = -1;  /* Last scanned column */

            /* Initialize column list */
            for (j = 0; j < n; j++) {
                col_list[j] = j;
            }

            while (end_col < 0) {
                /* Find minimum distance among unscanned columns */
                if (up == low) {
                    last = low - 1;
                    min_dist = DBL_MAX;

                    for (k = up; k < n; k++) {
                        j = col_list[k];
                        double d = dist[j];
                        if (d <= min_dist) {
                            if (d < min_dist) {
                                up = low;
                                min_dist = d;
                            }
                            /* Add to current minimum set */
                            col_list[k] = col_list[up];
                            col_list[up] = j;
                            up++;
                        }
                    }

                    /* Check if any minimum column is unassigned */
                    for (k = low; k < up; k++) {
                        if (col_assign[col_list[k]] == RALPH_LAP_UNASSIGNED) {
                            end_col = col_list[k];
                            break;
                        }
                    }
                }

                if (end_col < 0) {
                    /* Relax edges from next minimum column */
                    j = col_list[low++];
                    last++;
                    int assigned_row = col_assign[j];
                    double h = work_cost[assigned_row * n + j] - col_price[j] - min_dist;

                    for (k = up; k < n; k++) {
                        int jj = col_list[k];
                        double new_dist = work_cost[assigned_row * n + jj] - col_price[jj] - h;

                        if (new_dist < dist[jj]) {
                            pred[jj] = assigned_row;
                            dist[jj] = new_dist;

                            if (approx_less_or_equal(new_dist, min_dist)) {
                                /* Found at current minimum distance */
                                if (col_assign[jj] == RALPH_LAP_UNASSIGNED) {
                                    end_col = jj;
                                    break;
                                } else {
                                    /* Add to scan list */
                                    col_list[k] = col_list[up];
                                    col_list[up] = jj;
                                    up++;
                                }
                            }
                        }
                    }
                }
            }

            /* Update column prices for all scanned columns */
            for (k = 0; k <= last; k++) {
                j = col_list[k];
                col_price[j] += dist[j] - min_dist;
            }
        }

        /* Trace back and flip assignments along augmenting path */
        int cur_row;
        do {
            cur_row = pred[end_col];
            col_assign[end_col] = cur_row;
            int prev_col = row_assign[cur_row];
            row_assign[cur_row] = end_col;
            end_col = prev_col;
        } while (cur_row != free_row);
    }

    /* ========================================================================
     * Compute outputs
     * ======================================================================== */

    /* Copy row solution */
    memcpy(row_sol, row_assign, n * sizeof(int));

    /* Copy column solution if requested */
    if (col_sol) {
        memcpy(col_sol, col_assign, n * sizeof(int));
    }

    /* Compute row prices (u) from complementary slackness */
    if (u) {
        for (i = 0; i < n; i++) {
            j = row_assign[i];
            u[i] = work_cost[i * n + j] - col_price[j];
        }
        /* Negate if we were maximizing */
        if (objective == RALPH_LAP_MAXIMIZE) {
            #pragma omp simd
            for (i = 0; i < n; i++) {
                u[i] = -u[i];
            }
        }
    }

    /* Copy column prices (v) if requested */
    if (v) {
        memcpy(v, col_price, n * sizeof(double));
        /* Negate if we were maximizing */
        if (objective == RALPH_LAP_MAXIMIZE) {
            #pragma omp simd
            for (j = 0; j < n; j++) {
                v[j] = -v[j];
            }
        }
    }

    /* Compute total cost from work_cost (un-negating for MAXIMIZE) so
     * callers passing cost == ws->work_cost get the exact original sum. */
    if (total_cost) {
        double sum = 0.0;
        #pragma omp simd reduction(+:sum)
        for (i = 0; i < n; i++) {
            int jj = row_assign[i];
            double c = work_cost[(size_t)i * (size_t)n + (size_t)jj];
            if (c < RALPH_LAP_INFINITY * 0.5) {
                sum += (objective == RALPH_LAP_MAXIMIZE) ? -c : c;
            }
        }
        *total_cost = sum;
    }

cleanup:
    /* No memory to free - workspace manages all allocations */
    (void)heap;      /* Suppress unused warning when not using heap */
    (void)heap_pos;

    return status;
}

/* ============================================================================
 * Public API Functions
 * ============================================================================ */

RalphLapStatus ralph_lap_solve(
    int n,
    const double *cost,
    RalphLapObjective objective,
    int *row_sol,
    int *col_sol,
    double *u,
    double *v,
    double *total_cost
) {
    /* Wrapper around unified API */
    RalphLapProblem prob = {
        .n = n, .m = n,
        .cost_type = RALPH_LAP_COST_DENSE,
        .dense_cost = cost,
        .objective = objective
    };
    RalphLapOptions opts = RALPH_LAP_OPTIONS_DEFAULT;
    opts.min_assignments = n;
    RalphLapResult res = {
        .row_sol = row_sol, .col_sol = col_sol,
        .u = u, .v = v, .costs = total_cost
    };
    return ralph_lap_solve_ex(&prob, &opts, &res, NULL);
}

RalphLapStatus ralph_lap_solve_with_workspace(
    int n,
    const double *cost,
    RalphLapObjective objective,
    int *row_sol,
    int *col_sol,
    double *u,
    double *v,
    double *total_cost,
    RalphLapWorkspace *ws
) {
    /* Wrapper around unified API */
    RalphLapProblem prob = {
        .n = n, .m = n,
        .cost_type = RALPH_LAP_COST_DENSE,
        .dense_cost = cost,
        .objective = objective
    };
    RalphLapOptions opts = RALPH_LAP_OPTIONS_DEFAULT;
    opts.min_assignments = n;
    RalphLapResult res = {
        .row_sol = row_sol, .col_sol = col_sol,
        .u = u, .v = v, .costs = total_cost
    };
    return ralph_lap_solve_ex(&prob, &opts, &res, ws);
}

RalphLapStatus ralph_lap_solve_warm(
    int n,
    const double *cost,
    RalphLapObjective objective,
    int *row_sol,
    int *col_sol,
    double *u,
    double *v,
    double *total_cost,
    RalphLapWorkspace *ws,
    int save_for_warm_start
) {
    if (n <= 0 || cost == NULL || row_sol == NULL || ws == NULL) {
        return RALPH_LAP_INVALID_INPUT;
    }

    if (n > ws->max_n) {
        return RALPH_LAP_INVALID_INPUT;
    }

    /* Handle trivial case */
    if (n == 1) {
        row_sol[0] = 0;
        if (col_sol) col_sol[0] = 0;
        if (u) u[0] = cost[0];
        if (v) v[0] = 0.0;
        if (total_cost) *total_cost = cost[0];
        ws->warm_start_valid = 0;  /* No benefit to warm start for n=1 */
        return RALPH_LAP_SUCCESS;
    }

    RalphLapStatus status;

    /* Check if warm start is applicable */
    int use_warm_start = ws->warm_start_valid && ws->warm_start_n == n;

    if (use_warm_start) {
        /* ================================================================
         * WARM START SOLVE
         *
         * Use saved dual variables to initialize the solver.
         * This skips most of Phase 1 work.
         * ================================================================ */
        int i, j, k;
        int num_free = 0;  /* Declared here to be visible across goto labels */

        double *work_cost = ws->work_cost;
        double *col_price = ws->col_price;
        double *row_price = ws->row_price;
        double *dist = ws->dist;
        int *row_assign = ws->row_assign;
        int *col_assign = ws->col_assign;
        int *matches = ws->matches;
        int *free_rows = ws->free_rows;
        int *pred = ws->pred;
        int *col_list = ws->col_list;
        int *in_free_list = ws->in_free_list;
        int *heap = ws->heap;
        int *heap_pos = ws->heap_pos;

        int use_heap = (n >= LAP_HEAP_THRESHOLD);

        /* Copy cost matrix, negate if maximizing (safe when cost == work_cost) */
        if (objective == RALPH_LAP_MAXIMIZE) {
            for (size_t idx = 0; idx < (size_t)n * (size_t)n; idx++) {
                if (is_infinite(cost[idx])) {
                    work_cost[idx] = RALPH_LAP_INFINITY;
                } else {
                    work_cost[idx] = -cost[idx];
                }
            }
        } else if (work_cost != cost) {
            memcpy(work_cost, cost, (size_t)n * (size_t)n * sizeof(double));
        }

        /* Initialize from warm start data */
        memcpy(col_price, ws->warm_v, n * sizeof(double));
        memset(row_price, 0, n * sizeof(double));
        memset(matches, 0, n * sizeof(int));
        memset(in_free_list, 0, n * sizeof(int));

        /* Check if we can use the saved assignment */
        int valid_assignment = 1;
        for (i = 0; i < n && valid_assignment; i++) {
            int j_saved = ws->warm_row_sol[i];
            if (j_saved < 0 || j_saved >= n) {
                valid_assignment = 0;
            } else {
                /* Check if the edge is still valid (not infinite cost) */
                if (is_infinite(work_cost[i * n + j_saved])) {
                    valid_assignment = 0;
                }
            }
        }

        if (valid_assignment) {
            /* Use saved assignment, find rows that might need repair */
            memcpy(row_assign, ws->warm_row_sol, n * sizeof(int));
            memcpy(col_assign, ws->warm_col_sol, n * sizeof(int));

            /* Check optimality for each row by comparing reduced costs */
            num_free = 0;
            for (i = 0; i < n; i++) {
                int j_cur = row_assign[i];
                double cur_reduced = work_cost[i * n + j_cur] - col_price[j_cur];

                /* Find the minimum reduced cost for this row (SIMD) */
                double min_reduced = DBL_MAX;
                const double *row_cost = &work_cost[i * n];
                #pragma omp simd reduction(min:min_reduced)
                for (j = 0; j < n; j++) {
                    double reduced = row_cost[j] - col_price[j];
                    if (reduced < min_reduced) {
                        min_reduced = reduced;
                    }
                }

                /* If current assignment is not optimal, mark row as free */
                if (cur_reduced > min_reduced + RALPH_LAP_TOLERANCE) {
                    /* Unassign this row */
                    col_assign[j_cur] = RALPH_LAP_UNASSIGNED;
                    row_assign[i] = RALPH_LAP_UNASSIGNED;
                    free_rows[num_free++] = i;
                    in_free_list[i] = 1;
                }
            }

            /* If few rows need repair, go directly to Phase 4 */
            if (num_free > 0 && num_free <= n / 4) {
                /* Skip to Phase 4 (Dijkstra augmentation) */
                goto warm_phase4;
            } else if (num_free > 0) {
                /* Too many free rows, run Phase 3 first */
                goto warm_phase3;
            }
            /* else: all rows optimal, skip to output */
            goto warm_output;
        }

        /* No valid saved assignment - initialize from scratch but with warm prices */
        for (i = 0; i < n; i++) {
            row_assign[i] = RALPH_LAP_UNASSIGNED;
            col_assign[i] = RALPH_LAP_UNASSIGNED;
        }

        /* Run a modified Phase 1 that uses warm prices as starting point */
        /* Find minimum reduced cost for each column */
        int *col_min_row = pred;
        for (j = 0; j < n; j++) col_min_row[j] = -1;

        #pragma omp simd
        for (j = 0; j < n; j++) {
            col_price[j] = ws->warm_v[j];  /* Use warm prices as base */
        }

        /* Find column minimums with warm prices */
        for (i = 0; i < n; i++) {
            const double *row_costs = &work_cost[i * n];
            for (j = 0; j < n; j++) {
                double reduced = row_costs[j] - col_price[j];
                if (col_min_row[j] < 0 || reduced < -RALPH_LAP_TOLERANCE) {
                    /* Update if this row has better reduced cost */
                    if (col_min_row[j] < 0) {
                        col_min_row[j] = i;
                    } else {
                        double prev_reduced = row_costs[col_min_row[j]] - col_price[j];
                        if (reduced < prev_reduced - RALPH_LAP_TOLERANCE) {
                            col_min_row[j] = i;
                        }
                    }
                }
            }
        }

        /* Re-run column reduction to get proper initial prices */
        for (j = 0; j < n; j++) col_min_row[j] = -1;
        memset(col_price, 0, n * sizeof(double));

        /* Initialize with first row */
        for (j = 0; j < n; j++) {
            col_price[j] = work_cost[j];
            col_min_row[j] = 0;
        }

        /* Find true column minimums */
        for (i = 1; i < n; i++) {
            const double *row_costs = &work_cost[i * n];
            for (j = 0; j < n; j++) {
                if (row_costs[j] < col_price[j]) {
                    col_price[j] = row_costs[j];
                    col_min_row[j] = i;
                }
            }
        }

        /* Assign based on column minimums */
        for (j = n - 1; j >= 0; j--) {
            int min_row = col_min_row[j];
            if (min_row < 0) continue;
            matches[min_row]++;
            if (matches[min_row] == 1) {
                row_assign[min_row] = j;
                col_assign[j] = min_row;
            } else {
                int cur_col = row_assign[min_row];
                if (cur_col >= 0 && col_price[j] < col_price[cur_col]) {
                    col_assign[cur_col] = RALPH_LAP_UNASSIGNED;
                    row_assign[min_row] = j;
                    col_assign[j] = min_row;
                } else {
                    col_assign[j] = RALPH_LAP_UNASSIGNED;
                }
            }
        }

        /* Phase 2: Reduction transfer */
        num_free = 0;
        for (i = 0; i < n; i++) {
            if (row_assign[i] == RALPH_LAP_UNASSIGNED) {
                free_rows[num_free++] = i;
                in_free_list[i] = 1;
            } else if (matches[i] == 1) {
                int j1 = row_assign[i];
                double min_reduced = DBL_MAX;
                const double *row_costs = &work_cost[i * n];
                for (j = 0; j < n; j++) {
                    if (j != j1) {
                        double reduced = row_costs[j] - col_price[j];
                        if (reduced < min_reduced) min_reduced = reduced;
                    }
                }
                col_price[j1] -= min_reduced;
            }
        }

    warm_phase3:
        /* Phase 3: Auction */
        for (int loop = 0; loop < 2 && num_free > 0; loop++) {
            int k_free = 0;
            int max_iter = n * n;
            int iter = 0;

            while (k_free < num_free && iter < max_iter) {
                iter++;
                i = free_rows[k_free++];

                double u1 = DBL_MAX, u2 = DBL_MAX;
                int j1 = -1, j2 = -1;
                const double *row_costs = &work_cost[i * n];

                for (j = 0; j < n; j++) {
                    double reduced = row_costs[j] - col_price[j];
                    if (reduced < u1) {
                        u2 = u1; j2 = j1;
                        u1 = reduced; j1 = j;
                    } else if (reduced < u2) {
                        u2 = reduced; j2 = j;
                    }
                }

                if (j1 < 0) {
                    status = RALPH_LAP_INFEASIBLE;
                    goto warm_cleanup;
                }

                row_price[i] = u1;

                if (u1 < u2 - RALPH_LAP_TOLERANCE) {
                    col_price[j1] = col_price[j1] - u2 + u1;
                } else if (col_assign[j1] >= 0 && j2 >= 0 && col_assign[j2] < 0) {
                    j1 = j2;
                }

                int prev_row = col_assign[j1];
                if (prev_row >= 0) {
                    row_assign[prev_row] = RALPH_LAP_UNASSIGNED;
                }
                row_assign[i] = j1;
                col_assign[j1] = i;

                if (prev_row >= 0 && !in_free_list[prev_row]) {
                    in_free_list[prev_row] = 1;
                    if (loop == 1) {
                        free_rows[--k_free] = prev_row;
                    } else {
                        free_rows[num_free++] = prev_row;
                    }
                }
            }

            if (loop == 0) {
                num_free = 0;
                memset(in_free_list, 0, n * sizeof(int));
                for (i = 0; i < n; i++) {
                    if (row_assign[i] == RALPH_LAP_UNASSIGNED) {
                        free_rows[num_free++] = i;
                        in_free_list[i] = 1;
                    }
                }
            }
        }

        /* Count remaining free rows */
        num_free = 0;
        for (i = 0; i < n; i++) {
            if (row_assign[i] == RALPH_LAP_UNASSIGNED) {
                free_rows[num_free++] = i;
            }
        }

    warm_phase4:
        /* Phase 4: Dijkstra augmentation */
        for (int f = 0; f < num_free; f++) {
            int free_row = free_rows[f];
            const double *row_costs = &work_cost[free_row * n];
            int end_col = -1;
            double min_dist = 0.0;

            #pragma omp simd
            for (j = 0; j < n; j++) {
                dist[j] = row_costs[j] - col_price[j];
                pred[j] = free_row;
            }

            if (use_heap) {
                int heap_size = n;
                for (j = 0; j < n; j++) {
                    heap[j] = j;
                    heap_pos[j] = j;
                }
                for (j = n / 2 - 1; j >= 0; j--) {
                    heap_sift_down(heap, heap_pos, dist, j, n);
                }

                int num_scanned = 0;
                while (heap_size > 0 && end_col < 0) {
                    j = heap_pop(heap, heap_pos, dist, &heap_size);
                    min_dist = dist[j];
                    col_list[num_scanned++] = j;

                    if (col_assign[j] == RALPH_LAP_UNASSIGNED) {
                        end_col = j;
                        break;
                    }

                    int assigned_row = col_assign[j];
                    double h = work_cost[assigned_row * n + j] - col_price[j] - min_dist;
                    const double *assigned_row_costs = &work_cost[assigned_row * n];

                    for (k = 0; k < heap_size; k++) {
                        int jj = heap[k];
                        double new_dist = assigned_row_costs[jj] - col_price[jj] - h;
                        if (new_dist < dist[jj]) {
                            pred[jj] = assigned_row;
                            dist[jj] = new_dist;
                            heap_decrease_key(heap, heap_pos, dist, jj);
                        }
                    }
                }

                for (k = 0; k < num_scanned; k++) {
                    j = col_list[k];
                    col_price[j] += dist[j] - min_dist;
                }
            } else {
                int low = 0, up = 0, last = -1;
                for (j = 0; j < n; j++) col_list[j] = j;

                while (end_col < 0) {
                    if (up == low) {
                        last = low - 1;
                        min_dist = DBL_MAX;
                        for (k = up; k < n; k++) {
                            j = col_list[k];
                            double d = dist[j];
                            if (d <= min_dist) {
                                if (d < min_dist) {
                                    up = low;
                                    min_dist = d;
                                }
                                col_list[k] = col_list[up];
                                col_list[up] = j;
                                up++;
                            }
                        }
                        for (k = low; k < up; k++) {
                            if (col_assign[col_list[k]] == RALPH_LAP_UNASSIGNED) {
                                end_col = col_list[k];
                                break;
                            }
                        }
                    }

                    if (end_col < 0) {
                        j = col_list[low++];
                        last++;
                        int assigned_row = col_assign[j];
                        double h = work_cost[assigned_row * n + j] - col_price[j] - min_dist;

                        for (k = up; k < n; k++) {
                            int jj = col_list[k];
                            double new_dist = work_cost[assigned_row * n + jj] - col_price[jj] - h;
                            if (new_dist < dist[jj]) {
                                pred[jj] = assigned_row;
                                dist[jj] = new_dist;
                                if (approx_less_or_equal(new_dist, min_dist)) {
                                    if (col_assign[jj] == RALPH_LAP_UNASSIGNED) {
                                        end_col = jj;
                                        break;
                                    } else {
                                        col_list[k] = col_list[up];
                                        col_list[up] = jj;
                                        up++;
                                    }
                                }
                            }
                        }
                    }
                }

                for (k = 0; k <= last; k++) {
                    j = col_list[k];
                    col_price[j] += dist[j] - min_dist;
                }
            }

            /* Trace back and flip assignments */
            int cur_row;
            do {
                cur_row = pred[end_col];
                col_assign[end_col] = cur_row;
                int prev_col = row_assign[cur_row];
                row_assign[cur_row] = end_col;
                end_col = prev_col;
            } while (cur_row != free_row);
        }

    warm_output:
        /* Output results */
        memcpy(row_sol, row_assign, n * sizeof(int));

        if (col_sol) {
            memcpy(col_sol, col_assign, n * sizeof(int));
        }

        if (u) {
            for (i = 0; i < n; i++) {
                j = row_assign[i];
                u[i] = work_cost[i * n + j] - col_price[j];
            }
            if (objective == RALPH_LAP_MAXIMIZE) {
                for (i = 0; i < n; i++) u[i] = -u[i];
            }
        }

        if (v) {
            memcpy(v, col_price, n * sizeof(double));
            if (objective == RALPH_LAP_MAXIMIZE) {
                for (j = 0; j < n; j++) v[j] = -v[j];
            }
        }

        if (total_cost) {
            double sum = 0.0;
            for (i = 0; i < n; i++) {
                int jj = row_assign[i];
                double c = work_cost[(size_t)i * (size_t)n + (size_t)jj];
                if (c < RALPH_LAP_INFINITY * 0.5) {
                    sum += (objective == RALPH_LAP_MAXIMIZE) ? -c : c;
                }
            }
            *total_cost = sum;
        }

        status = RALPH_LAP_SUCCESS;

    warm_cleanup:
        (void)heap;
        (void)heap_pos;

    } else {
        /* No valid warm start - do full solve */
        status = lap_solve_internal(n, cost, objective, row_sol, col_sol, u, v, total_cost, ws);
    }

    /* Save for next warm start if requested */
    if (save_for_warm_start && status == RALPH_LAP_SUCCESS) {
        /* Save INTERNAL dual variables (for the possibly-negated cost matrix).
         * These can be directly used as starting values in the next warm start.
         * Note: ws->work_cost contains the (possibly negated) costs after solve,
         * and ws->col_price contains the internal column prices.
         */
        for (int i = 0; i < n; i++) {
            int j = row_sol[i];
            /* Compute internal u from complementary slackness: u[i] = c[i,j] - v[j] */
            ws->warm_u[i] = ws->work_cost[i * n + j] - ws->col_price[j];
        }
        memcpy(ws->warm_v, ws->col_price, n * sizeof(double));

        memcpy(ws->warm_row_sol, row_sol, n * sizeof(int));
        if (col_sol) {
            memcpy(ws->warm_col_sol, col_sol, n * sizeof(int));
        } else {
            /* Reconstruct col_sol */
            for (int j = 0; j < n; j++) ws->warm_col_sol[j] = RALPH_LAP_UNASSIGNED;
            for (int i = 0; i < n; i++) {
                int j = row_sol[i];
                if (j >= 0 && j < n) ws->warm_col_sol[j] = i;
            }
        }

        ws->warm_start_n = n;
        ws->warm_start_valid = 1;
    }

    return status;
}

/* ============================================================================
 * Rectangular LAP Solver
 * ============================================================================ */

RalphLapStatus ralph_lap_solve_rect(
    int m,
    int n,
    const double *cost,
    RalphLapObjective objective,
    int *row_sol,
    int *col_sol,
    double *total_cost
) {
    /* Wrapper around unified API - handles both square and rectangular */
    RalphLapProblem prob = {
        .n = m, .m = n,  /* n = num rows (workers), m = num cols (jobs) */
        .cost_type = RALPH_LAP_COST_DENSE,
        .dense_cost = cost,
        .objective = objective
    };
    RalphLapResult res = {
        .row_sol = row_sol, .col_sol = col_sol,
        .costs = total_cost
    };
    return ralph_lap_solve_ex(&prob, NULL, &res, NULL);
}

/* ============================================================================
 * Sparse LAP Solver (Native Sparse JVC)
 * ============================================================================ */

RalphLapStatus ralph_lap_solve_sparse(
    int n,
    int nnz,
    const int *row_ptr,
    const int *col_idx,
    const double *values,
    RalphLapObjective objective,
    int *row_sol,
    int *col_sol,
    double *total_cost
) {
    if (n <= 0 || row_ptr == NULL || col_idx == NULL || values == NULL || row_sol == NULL) {
        return RALPH_LAP_INVALID_INPUT;
    }

    /* Handle trivial case */
    if (n == 1) {
        if (row_ptr[1] - row_ptr[0] == 0) {
            return RALPH_LAP_INFEASIBLE;  /* No edges from row 0 */
        }
        row_sol[0] = col_idx[row_ptr[0]];
        if (col_sol) col_sol[row_sol[0]] = 0;
        if (total_cost) *total_cost = values[row_ptr[0]];
        return RALPH_LAP_SUCCESS;
    }

    /* For very sparse problems (density < 30%), use native sparse algorithm.
     * For denser problems, the dense algorithm is faster due to better cache access. */
    double density = (double)nnz / ((double)n * n);
    if (density > 0.3) {
        /* Convert to dense - faster for denser problems */
        if (lap_check_size_overflow(n, sizeof(double)) != 0) {
            return RALPH_LAP_MEMORY_ERROR;  /* n*n would overflow */
        }
        double *cost = (double *)calloc((size_t)n * n, sizeof(double));
        if (!cost) return RALPH_LAP_MEMORY_ERROR;

        for (int i = 0; i < n * n; i++) cost[i] = RALPH_LAP_INFINITY;
        for (int i = 0; i < n; i++) {
            for (int k = row_ptr[i]; k < row_ptr[i + 1]; k++) {
                int j = col_idx[k];
                if (j >= 0 && j < n) cost[i * n + j] = values[k];
            }
        }

        RalphLapStatus status = ralph_lap_solve(n, cost, objective, row_sol, col_sol,
                                                 NULL, NULL, total_cost);
        free(cost);
        return status;
    }

    /* ========================================================================
     * Native Sparse JVC Algorithm
     * ======================================================================== */

    RalphLapStatus status = RALPH_LAP_SUCCESS;
    int i, j, k;

    /* Allocate working arrays */
    double *work_values = NULL;  /* Possibly negated costs */
    double *col_price = NULL;    /* Column dual variables */
    double *dist = NULL;         /* Shortest path distances */
    int *row_assign = NULL;      /* row_assign[i] = column assigned to row i */
    int *col_assign = NULL;      /* col_assign[j] = row assigned to column j */
    int *matches = NULL;         /* Number of times each row matches minimum */
    int *free_rows = NULL;       /* List of unassigned rows */
    int *pred = NULL;            /* Predecessor row in augmenting path */
    int *in_queue = NULL;        /* Whether column is in priority queue */
    int *in_free_list = NULL;    /* Track which rows are in free list */
    int *scanned = NULL;         /* Scanned columns in Dijkstra */

    work_values = (double *)calloc(nnz, sizeof(double));
    col_price = (double *)calloc(n, sizeof(double));
    dist = (double *)calloc(n, sizeof(double));
    row_assign = (int *)calloc(n, sizeof(int));
    col_assign = (int *)calloc(n, sizeof(int));
    matches = (int *)calloc(n, sizeof(int));
    free_rows = (int *)calloc(2 * n, sizeof(int));
    pred = (int *)calloc(n, sizeof(int));
    in_queue = (int *)calloc(n, sizeof(int));
    in_free_list = (int *)calloc(n, sizeof(int));
    scanned = (int *)calloc(n, sizeof(int));

    if (!work_values || !col_price || !dist || !row_assign || !col_assign ||
        !matches || !free_rows || !pred || !in_queue || !in_free_list || !scanned) {
        status = RALPH_LAP_MEMORY_ERROR;
        goto sparse_cleanup;
    }

    /* Initialize assignments (SIMD-friendly) */
    #pragma omp simd
    for (i = 0; i < n; i++) {
        row_assign[i] = RALPH_LAP_UNASSIGNED;
        col_assign[i] = RALPH_LAP_UNASSIGNED;
        dist[i] = RALPH_LAP_INFINITY;
    }

    /* Copy values, negate if maximizing (preserve RALPH_LAP_INFINITY sentinels) */
    if (objective == RALPH_LAP_MAXIMIZE) {
        for (k = 0; k < nnz; k++) {
            work_values[k] = is_infinite(values[k]) ? RALPH_LAP_INFINITY : -values[k];
        }
    } else {
        memcpy(work_values, values, nnz * sizeof(double));
    }

    /* ========================================================================
     * PHASE 1: Column Reduction (Sparse)
     * For each column, find minimum cost among edges to that column.
     * This matches the dense algorithm's Phase 1.
     * ======================================================================== */

    /* First pass: find minimum cost edge to each column and track which row */
    int *col_min_row = pred;  /* Reuse pred array: col_min_row[j] = row with min cost to j */
    #pragma omp simd
    for (j = 0; j < n; j++) {
        col_min_row[j] = -1;
    }

    /* Scan all edges to find column minimums */
    for (i = 0; i < n; i++) {
        if (row_ptr[i + 1] == row_ptr[i]) {
            /* Row has no edges - infeasible */
            status = RALPH_LAP_INFEASIBLE;
            goto sparse_cleanup;
        }

        for (k = row_ptr[i]; k < row_ptr[i + 1]; k++) {
            double cost = work_values[k];
            if (is_infinite(cost)) continue;
            j = col_idx[k];

            if (col_min_row[j] < 0 || cost < col_price[j]) {
                col_price[j] = cost;
                col_min_row[j] = i;
            }
        }
    }

    /* Check that all columns are reachable */
    for (j = 0; j < n; j++) {
        if (col_min_row[j] < 0) {
            /* Column has no incoming edges - infeasible */
            status = RALPH_LAP_INFEASIBLE;
            goto sparse_cleanup;
        }
    }

    /* Process columns in reverse order (matching dense algorithm) */
    for (j = n - 1; j >= 0; j--) {
        int min_row = col_min_row[j];
        matches[min_row]++;

        if (matches[min_row] == 1) {
            /* First time this row is matched - assign it */
            row_assign[min_row] = j;
            col_assign[j] = min_row;
        } else {
            /* Row already matched to another column - check if this is better */
            int cur_col = row_assign[min_row];
            if (cur_col >= 0 && col_price[j] < col_price[cur_col]) {
                /* Reassign to this column */
                col_assign[cur_col] = RALPH_LAP_UNASSIGNED;
                row_assign[min_row] = j;
                col_assign[j] = min_row;
            } else {
                col_assign[j] = RALPH_LAP_UNASSIGNED;
            }
        }
    }

    /* ========================================================================
     * PHASE 2: Reduction Transfer (Sparse)
     * ======================================================================== */
    int num_free = 0;

    for (i = 0; i < n; i++) {
        if (row_assign[i] == RALPH_LAP_UNASSIGNED) {
            free_rows[num_free++] = i;
            in_free_list[i] = 1;
        } else if (matches[i] == 1) {
            /* Row matched exactly once - transfer reduction */
            int j1 = row_assign[i];
            double min_reduced = RALPH_LAP_INFINITY;

            for (k = row_ptr[i]; k < row_ptr[i + 1]; k++) {
                if (is_infinite(work_values[k])) continue;
                j = col_idx[k];
                if (j != j1) {
                    double reduced = work_values[k] - col_price[j];
                    if (reduced < min_reduced) {
                        min_reduced = reduced;
                    }
                }
            }

            if (min_reduced < RALPH_LAP_INFINITY) {
                col_price[j1] -= min_reduced;
            }
        }
    }

    /* ========================================================================
     * PHASE 3: Augmenting Row Reduction (Sparse Auction)
     * ======================================================================== */
    for (int loop = 0; loop < 2 && num_free > 0; loop++) {
        int k_free = 0;
        int max_iter = n * n;
        int iter = 0;

        while (k_free < num_free && iter < max_iter) {
            iter++;
            i = free_rows[k_free++];

            /* Find min and second-min reduced costs among this row's edges */
            double u1 = RALPH_LAP_INFINITY, u2 = RALPH_LAP_INFINITY;
            int j1 = -1, j2 = -1;

            for (k = row_ptr[i]; k < row_ptr[i + 1]; k++) {
                if (is_infinite(work_values[k])) continue;
                j = col_idx[k];
                double reduced = work_values[k] - col_price[j];
                if (reduced < u1) {
                    u2 = u1; j2 = j1;
                    u1 = reduced; j1 = j;
                } else if (reduced < u2) {
                    u2 = reduced; j2 = j;
                }
            }

            if (j1 < 0) {
                status = RALPH_LAP_INFEASIBLE;
                goto sparse_cleanup;
            }

            /* Adjust column price */
            if (u1 < u2 - RALPH_LAP_TOLERANCE) {
                col_price[j1] = col_price[j1] - u2 + u1;
            } else if (col_assign[j1] >= 0 && j2 >= 0 && col_assign[j2] < 0) {
                j1 = j2;
            }

            /* Assign */
            int prev_row = col_assign[j1];
            if (prev_row >= 0) {
                row_assign[prev_row] = RALPH_LAP_UNASSIGNED;
            }
            row_assign[i] = j1;
            col_assign[j1] = i;

            if (prev_row >= 0 && !in_free_list[prev_row]) {
                in_free_list[prev_row] = 1;
                if (loop == 1) {
                    free_rows[--k_free] = prev_row;
                } else {
                    free_rows[num_free++] = prev_row;
                }
            }
        }

        /* Rebuild free list */
        if (loop == 0) {
            num_free = 0;
            memset(in_free_list, 0, n * sizeof(int));
            for (i = 0; i < n; i++) {
                if (row_assign[i] == RALPH_LAP_UNASSIGNED) {
                    free_rows[num_free++] = i;
                    in_free_list[i] = 1;
                }
            }
        }
    }

    /* Count remaining free rows */
    num_free = 0;
    for (i = 0; i < n; i++) {
        if (row_assign[i] == RALPH_LAP_UNASSIGNED) {
            free_rows[num_free++] = i;
        }
    }

    /* ========================================================================
     * PHASE 4: Sparse Dijkstra Augmentation
     * ======================================================================== */
    for (int f = 0; f < num_free; f++) {
        int free_row = free_rows[f];

        /* Initialize distances from free_row's edges (SIMD-friendly) */
        #pragma omp simd
        for (j = 0; j < n; j++) {
            dist[j] = RALPH_LAP_INFINITY;
            pred[j] = -1;
            in_queue[j] = 0;
        }

        for (k = row_ptr[free_row]; k < row_ptr[free_row + 1]; k++) {
            if (is_infinite(work_values[k])) continue;
            j = col_idx[k];
            dist[j] = work_values[k] - col_price[j];
            pred[j] = free_row;
            in_queue[j] = 1;
        }

        int end_col = -1;
        double min_dist = 0.0;
        int num_scanned = 0;

        /* Dijkstra's algorithm
         * in_queue states: 0 = not reached, 1 = in queue, 2 = finalized (scanned)
         */
        while (end_col < 0) {
            /* Find minimum distance column among those in queue
             * Two-pass approach for SIMD: first find min, then find index */
            min_dist = RALPH_LAP_INFINITY;
            int min_col = -1;

            /* Pass 1: Find minimum distance using SIMD reduction */
            #pragma omp simd reduction(min:min_dist)
            for (j = 0; j < n; j++) {
                double d = (in_queue[j] == 1) ? dist[j] : RALPH_LAP_INFINITY;
                if (d < min_dist) min_dist = d;
            }

            /* Pass 2: Find column with that minimum distance */
            for (j = 0; j < n; j++) {
                if (in_queue[j] == 1 && dist[j] <= min_dist + RALPH_LAP_TOLERANCE) {
                    min_col = j;
                    break;
                }
            }

            if (min_col < 0) {
                /* No more reachable columns - infeasible */
                status = RALPH_LAP_INFEASIBLE;
                goto sparse_cleanup;
            }

            /* Mark as finalized (scanned) */
            in_queue[min_col] = 2;
            scanned[num_scanned++] = min_col;

            if (col_assign[min_col] == RALPH_LAP_UNASSIGNED) {
                end_col = min_col;
                break;
            }

            /* Relax edges from assigned row */
            int assigned_row = col_assign[min_col];
            double h = 0.0;

            /* Find the edge cost from assigned_row to min_col */
            for (k = row_ptr[assigned_row]; k < row_ptr[assigned_row + 1]; k++) {
                if (col_idx[k] == min_col) {
                    h = work_values[k] - col_price[min_col] - min_dist;
                    break;
                }
            }

            /* Relax all edges from assigned_row */
            for (k = row_ptr[assigned_row]; k < row_ptr[assigned_row + 1]; k++) {
                if (is_infinite(work_values[k])) continue;
                int jj = col_idx[k];
                double new_dist = work_values[k] - col_price[jj] - h;

                /* Only update if not yet finalized and distance improves */
                if (new_dist < dist[jj] && in_queue[jj] != 2) {
                    dist[jj] = new_dist;
                    pred[jj] = assigned_row;
                    in_queue[jj] = 1;  /* Add to queue (or keep in queue) */
                }
            }
        }

        /* Update column prices for scanned columns */
        /* Note: Can't easily SIMD this due to indirect indexing via scanned[] */
        for (k = 0; k < num_scanned; k++) {
            j = scanned[k];
            col_price[j] += dist[j] - min_dist;
        }

        /* Trace back and flip assignments */
        int cur_row;
        do {
            cur_row = pred[end_col];
            col_assign[end_col] = cur_row;
            int prev_col = row_assign[cur_row];
            row_assign[cur_row] = end_col;
            end_col = prev_col;
        } while (cur_row != free_row);
    }

    /* ========================================================================
     * Output results
     * ======================================================================== */
    memcpy(row_sol, row_assign, n * sizeof(int));

    if (col_sol) {
        memcpy(col_sol, col_assign, n * sizeof(int));
    }

    if (total_cost) {
        double sum = 0.0;
        for (i = 0; i < n; i++) {
            j = row_assign[i];
            /* Find the cost of edge (i, j) */
            for (k = row_ptr[i]; k < row_ptr[i + 1]; k++) {
                if (col_idx[k] == j) {
                    sum += values[k];  /* Use original values, not negated */
                    break;
                }
            }
        }
        *total_cost = sum;
    }

sparse_cleanup:
    free(work_values);
    free(col_price);
    free(dist);
    free(row_assign);
    free(col_assign);
    free(matches);
    free(free_rows);
    free(pred);
    free(in_queue);
    free(in_free_list);
    free(scanned);

    return status;
}

/* ============================================================================
 * Verification
 * ============================================================================ */

int ralph_lap_verify(
    int n,
    const double *cost,
    const int *row_sol,
    double *cost_out
) {
    if (n <= 0 || cost == NULL || row_sol == NULL) {
        return 0;
    }

    /* Check that row_sol is a valid permutation */
    int *seen = (int *)calloc(n, sizeof(int));
    if (!seen) return 0;

    for (int i = 0; i < n; i++) {
        int j = row_sol[i];
        if (j < 0 || j >= n || seen[j]) {
            free(seen);
            return 0;
        }
        seen[j] = 1;
    }
    free(seen);

    /* Compute cost if requested */
    if (cost_out) {
        double sum = 0.0;
        for (int i = 0; i < n; i++) {
            int j = row_sol[i];
            double c = COST(i, j);
            if (!is_infinite(c)) {
                sum += c;
            }
        }
        *cost_out = sum;
    }

    return 1;
}

/* ============================================================================
 * LP-based solver (for verification)
 * ============================================================================ */

RalphLapStatus ralph_lap_solve_lp(
    int n,
    const double *cost,
    RalphLapObjective objective,
    int *row_sol,
    double *total_cost
) {
    if (n <= 0 || cost == NULL || row_sol == NULL) {
        return RALPH_LAP_INVALID_INPUT;
    }

    /* Check for integer overflow in n*n calculations */
    if (lap_check_size_overflow(n, sizeof(double)) != 0) {
        return RALPH_LAP_MEMORY_ERROR;
    }

    /* Create LP model:
     * Variables: x[i][j] for i,j in 0..n-1 (n^2 variables)
     * Objective: minimize/maximize sum c[i][j] * x[i][j]
     * Constraints:
     *   sum_j x[i][j] = 1 for all i (row assignment)
     *   sum_i x[i][j] = 1 for all j (column assignment)
     *   x[i][j] >= 0
     */

    RalphLPModel *model = ralph_lp_create();
    if (!model) {
        return RALPH_LAP_MEMORY_ERROR;
    }

    RalphLapStatus status = RALPH_LAP_SUCCESS;

    /* Set objective sense */
    ralph_lp_set_obj_sense(model, objective == RALPH_LAP_MAXIMIZE ?
                           RALPH_LP_OBJ_MAXIMIZE : RALPH_LP_OBJ_MINIMIZE);

    /* Add n^2 variables with objective coefficients from cost matrix */
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            double c = COST(i, j);
            /* Replace infinite costs with large finite value */
            if (is_infinite(c)) {
                c = RALPH_LAP_INFINITY;
            }
            ralph_lp_add_var(model, 0.0, 1.0, c, RALPH_LP_VAR_CONTINUOUS);
        }
    }

    /* Constraint arrays */
    int *indices = (int *)calloc(n, sizeof(int));
    double *values = (double *)calloc(n, sizeof(double));
    if (!indices || !values) {
        free(indices);
        free(values);
        ralph_lp_free(model);
        return RALPH_LAP_MEMORY_ERROR;
    }

    for (int k = 0; k < n; k++) {
        values[k] = 1.0;
    }

    /* Row assignment constraints: sum_j x[i][j] = 1 */
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            indices[j] = i * n + j;
        }
        ralph_lp_add_constraint(model, n, indices, values, RALPH_LP_SENSE_EQUAL, 1.0);
    }

    /* Column assignment constraints: sum_i x[i][j] = 1 */
    for (int j = 0; j < n; j++) {
        for (int i = 0; i < n; i++) {
            indices[i] = i * n + j;
        }
        ralph_lp_add_constraint(model, n, indices, values, RALPH_LP_SENSE_EQUAL, 1.0);
    }

    free(indices);
    free(values);

    /* Solve */
    ralph_lp_optimize(model);

    if (ralph_lp_get_status(model) != RALPH_LP_STATUS_OPTIMAL) {
        ralph_lp_free(model);
        return RALPH_LAP_INFEASIBLE;
    }

    /* Extract solution */
    double *x = (double *)calloc((size_t)n * n, sizeof(double));
    if (!x) {
        ralph_lp_free(model);
        return RALPH_LAP_MEMORY_ERROR;
    }

    ralph_lp_get_solution(model, x);

    /* Convert continuous solution to assignment (pick highest value in each row) */
    for (int i = 0; i < n; i++) {
        int best_j = 0;
        double best_val = x[i * n + 0];
        for (int j = 1; j < n; j++) {
            if (x[i * n + j] > best_val) {
                best_val = x[i * n + j];
                best_j = j;
            }
        }
        row_sol[i] = best_j;
    }

    /* Get total cost */
    if (total_cost) {
        *total_cost = ralph_lp_get_objval(model);
    }

    free(x);
    ralph_lp_free(model);
    return status;
}

/* ============================================================================
 * Callback-Based LAP Solver (O(n) memory)
 * ============================================================================ */

/*
 * Helper macro to get cost with objective handling.
 * For maximize, we negate non-infinite costs.
 */
static inline double lap_cost_via_callback(int i, int j,
                                           RalphLapCostFn cost_fn,
                                           void *user_data,
                                           int is_maximize) {
    double c = cost_fn(i, j, user_data);
    if (is_infinite(c)) return RALPH_LAP_INFINITY;
    return is_maximize ? -c : c;
}

#define GET_COST_CALLBACK(i, j, cost_fn, user_data, is_maximize) \
    lap_cost_via_callback((i), (j), (cost_fn), (user_data), (is_maximize))

/*
 * Internal callback-based JVC solver.
 * Uses O(n) memory instead of O(n²) by computing costs on-demand.
 */
static RalphLapStatus lap_solve_callback_internal(
    int n,
    RalphLapCostFn cost_fn,
    void *user_data,
    RalphLapObjective objective,
    int *row_sol,
    int *col_sol,
    double *u,
    double *v,
    double *total_cost,
    RalphLapWorkspace *ws
) {
    RalphLapStatus status = RALPH_LAP_SUCCESS;
    int i, j, k;
    int is_maximize = (objective == RALPH_LAP_MAXIMIZE);

    /* Use workspace arrays (but NOT work_cost - that's the whole point) */
    double *col_price = ws->col_price;
    double *row_price = ws->row_price;
    double *dist = ws->dist;
    int *row_assign = ws->row_assign;
    int *col_assign = ws->col_assign;
    int *matches = ws->matches;
    int *free_rows = ws->free_rows;
    int *pred = ws->pred;
    int *col_list = ws->col_list;
    int *in_free_list = ws->in_free_list;
    int *heap = ws->heap;
    int *heap_pos = ws->heap_pos;

    int use_heap = (n >= LAP_HEAP_THRESHOLD);

    /* Zero-initialize arrays */
    memset(col_price, 0, n * sizeof(double));
    memset(row_price, 0, n * sizeof(double));
    memset(matches, 0, n * sizeof(int));
    memset(in_free_list, 0, n * sizeof(int));

    /* Initialize assignments to unassigned */
    for (i = 0; i < n; i++) {
        row_assign[i] = RALPH_LAP_UNASSIGNED;
        col_assign[i] = RALPH_LAP_UNASSIGNED;
    }

    /* ========================================================================
     * PHASE 1: Column Reduction
     * For each column, find minimum cost and use as column price.
     * ======================================================================== */

    /* Temporary array to track min row per column */
    int *col_min_row = pred;  /* Reuse pred array temporarily */

    /* Initialize with first row */
    for (j = 0; j < n; j++) {
        col_price[j] = GET_COST_CALLBACK(0, j, cost_fn, user_data, is_maximize);
        col_min_row[j] = 0;
    }

    /* Process remaining rows */
    for (i = 1; i < n; i++) {
        for (j = 0; j < n; j++) {
            double c = GET_COST_CALLBACK(i, j, cost_fn, user_data, is_maximize);
            if (c < col_price[j]) {
                col_price[j] = c;
                col_min_row[j] = i;
            }
        }
    }

    /* Process columns in reverse order to assign */
    for (j = n - 1; j >= 0; j--) {
        int min_row = col_min_row[j];
        matches[min_row]++;

        if (matches[min_row] == 1) {
            /* First time this row is matched - assign it */
            row_assign[min_row] = j;
            col_assign[j] = min_row;
        } else {
            /* Row already matched to another column */
            int cur_col = row_assign[min_row];
            if (cur_col >= 0 && col_price[j] < col_price[cur_col]) {
                /* Reassign to this column */
                col_assign[cur_col] = RALPH_LAP_UNASSIGNED;
                row_assign[min_row] = j;
                col_assign[j] = min_row;
            } else {
                col_assign[j] = RALPH_LAP_UNASSIGNED;
            }
        }
    }

    /* ========================================================================
     * PHASE 2: Reduction Transfer
     * ======================================================================== */
    int num_free = 0;

    for (i = 0; i < n; i++) {
        if (matches[i] == 0) {
            /* Row not matched - add to free list */
            free_rows[num_free++] = i;
            in_free_list[i] = 1;
        } else if (matches[i] == 1) {
            /* Row matched exactly once - transfer reduction */
            int j1 = row_assign[i];
            double min_reduced = DBL_MAX;

            /* Find minimum reduced cost for columns other than j1 */
            for (j = 0; j < n; j++) {
                if (j != j1) {
                    double c = GET_COST_CALLBACK(i, j, cost_fn, user_data, is_maximize);
                    double reduced = c - col_price[j];
                    if (reduced < min_reduced) {
                        min_reduced = reduced;
                    }
                }
            }

            /* Reduce column price by the gap */
            col_price[j1] -= min_reduced;
        }
    }

    /* ========================================================================
     * PHASE 3: Augmenting Row Reduction (Auction Phase)
     * ======================================================================== */
    double epsilon = 0.0;
    if (ws->cfg_epsilon_scaling) {
        /* Find max cost for epsilon initialization */
        double max_cost = 0.0;
        for (i = 0; i < n && i < 100; i++) {  /* Sample first 100 rows */
            for (j = 0; j < n; j++) {
                double c = GET_COST_CALLBACK(i, j, cost_fn, user_data, is_maximize);
                if (c < RALPH_LAP_INFINITY * 0.5 && fabs(c) > max_cost) {
                    max_cost = fabs(c);
                }
            }
        }
        epsilon = max_cost / ((double)n * n * ws->cfg_epsilon_factor);
        if (epsilon < RALPH_LAP_TOLERANCE) {
            epsilon = RALPH_LAP_TOLERANCE;
        }
    }

    int num_passes = ws->cfg_epsilon_scaling ? 4 : 2;

    for (int pass = 0; pass < num_passes && num_free > 0; pass++) {
        int next_free = 0;
        k = 0;

        while (k < num_free) {
            int i0 = free_rows[k++];

            /* Find two best columns for this row */
            double u1 = DBL_MAX, u2 = DBL_MAX;
            int j1 = -1, j2 = -1;

            for (j = 0; j < n; j++) {
                double c = GET_COST_CALLBACK(i0, j, cost_fn, user_data, is_maximize);
                double reduced = c - col_price[j];

                if (reduced < u1) {
                    u2 = u1; j2 = j1;
                    u1 = reduced; j1 = j;
                } else if (reduced < u2) {
                    u2 = reduced; j2 = j;
                }
            }

            if (j1 < 0) {
                status = RALPH_LAP_INFEASIBLE;
                goto cleanup;
            }

            int i1 = col_assign[j1];

            if (u1 < u2 - epsilon) {
                /* Unique minimum - assign and update price */
                col_price[j1] -= (u2 - u1) + epsilon;
            } else if (i1 >= 0 && j2 >= 0) {
                /* Tie - try second best */
                j1 = j2;
                i1 = col_assign[j1];
            }

            /* Update assignments */
            row_assign[i0] = j1;
            col_assign[j1] = i0;

            if (i1 >= 0) {
                /* Previous occupant becomes free */
                if (u1 < u2 - epsilon) {
                    free_rows[next_free++] = i1;
                } else {
                    free_rows[k++] = i1;
                }
                row_assign[i1] = RALPH_LAP_UNASSIGNED;
            }
        }

        num_free = next_free;

        /* Reduce epsilon for next pass */
        if (ws->cfg_epsilon_scaling) {
            epsilon /= ws->cfg_epsilon_factor;
            if (epsilon < RALPH_LAP_TOLERANCE) {
                epsilon = 0.0;
            }
        }
    }

    /* Rebuild free_rows list after Phase 3 */
    num_free = 0;
    for (i = 0; i < n; i++) {
        if (row_assign[i] == RALPH_LAP_UNASSIGNED) {
            free_rows[num_free++] = i;
        }
    }

    /* ========================================================================
     * PHASE 4: Augmentation via Dijkstra
     * ======================================================================== */
    for (k = 0; k < num_free; k++) {
        int i0 = free_rows[k];

        /* Initialize distances from row i0 */
        for (j = 0; j < n; j++) {
            double c = GET_COST_CALLBACK(i0, j, cost_fn, user_data, is_maximize);
            dist[j] = c - col_price[j];
            pred[j] = i0;
            col_list[j] = j;
        }

        int lo = 0, hi = n;
        int final_j = -1;

        if (use_heap) {
            /* Heap-based Dijkstra */
            int heap_size = n;
            int num_scanned = 0;
            double min_dist = 0.0;

            /* Build initial heap */
            for (j = 0; j < n; j++) {
                heap[j] = j;
                heap_pos[j] = j;
            }

            /* Heapify (build min-heap) */
            for (j = n / 2 - 1; j >= 0; j--) {
                heap_sift_down(heap, heap_pos, dist, j, n);
            }

            /* Process columns in order of increasing distance */
            while (heap_size > 0 && final_j < 0) {
                /* Extract minimum */
                j = heap_pop(heap, heap_pos, dist, &heap_size);
                min_dist = dist[j];
                col_list[num_scanned++] = j;

                /* Check if this is an unassigned column */
                if (col_assign[j] == RALPH_LAP_UNASSIGNED) {
                    final_j = j;
                    break;
                }

                /* Relax edges from assigned row */
                int assigned_row = col_assign[j];
                double c_aj = GET_COST_CALLBACK(assigned_row, j, cost_fn, user_data, is_maximize);
                double h = c_aj - col_price[j] - min_dist;

                for (k = 0; k < heap_size; k++) {
                    int jj = heap[k];
                    double c = GET_COST_CALLBACK(assigned_row, jj, cost_fn, user_data, is_maximize);
                    double new_dist = c - col_price[jj] - h;

                    if (new_dist < dist[jj]) {
                        pred[jj] = assigned_row;
                        dist[jj] = new_dist;
                        heap_decrease_key(heap, heap_pos, dist, jj);
                    }
                }
            }

            /* Update column prices for all scanned columns */
            for (k = 0; k < num_scanned; k++) {
                j = col_list[k];
                col_price[j] += dist[j] - min_dist;
            }

            /* Augment path */
            j = final_j;
            while (j >= 0) {
                int i_pred = pred[j];
                int prev_j = (i_pred == i0) ? -1 : row_assign[i_pred];

                col_assign[j] = i_pred;
                row_assign[i_pred] = j;

                j = prev_j;
            }

            continue;  /* Skip the non-heap code below */
        } else {
            /* Linear scan Dijkstra */
            while (lo < hi) {
                /* Find minimum in [lo, hi) */
                int j_min = col_list[lo];
                double d_min = dist[j_min];
                int min_idx = lo;

                for (int idx = lo + 1; idx < hi; idx++) {
                    int jj = col_list[idx];
                    if (dist[jj] < d_min) {
                        d_min = dist[jj];
                        j_min = jj;
                        min_idx = idx;
                    }
                }

                /* Swap minimum to position lo */
                col_list[min_idx] = col_list[lo];
                col_list[lo] = j_min;
                lo++;

                int assigned_row = col_assign[j_min];
                if (assigned_row < 0) {
                    final_j = j_min;
                    break;
                }

                /* Relax edges from assigned_row */
                double c_min = GET_COST_CALLBACK(assigned_row, j_min, cost_fn, user_data, is_maximize);
                double h = c_min - col_price[j_min] - d_min;

                for (int idx = lo; idx < hi; idx++) {
                    j = col_list[idx];
                    double c = GET_COST_CALLBACK(assigned_row, j, cost_fn, user_data, is_maximize);
                    double new_dist = c - col_price[j] - h;
                    if (new_dist < dist[j]) {
                        dist[j] = new_dist;
                        pred[j] = assigned_row;
                    }
                }
            }
        }

        if (final_j < 0) {
            status = RALPH_LAP_INFEASIBLE;
            goto cleanup;
        }

        /* Update column prices */
        double d_final = dist[final_j];
        for (int idx = 0; idx < lo; idx++) {
            j = col_list[idx];
            col_price[j] += dist[j] - d_final;
        }

        /* Augment path */
        j = final_j;
        while (j >= 0) {
            int i_pred = pred[j];
            int prev_j = (i_pred == i0) ? -1 : row_assign[i_pred];

            col_assign[j] = i_pred;
            row_assign[i_pred] = j;

            j = prev_j;
        }
    }

    /* ========================================================================
     * OUTPUT
     * ======================================================================== */

    /* Copy row solution */
    memcpy(row_sol, row_assign, n * sizeof(int));

    /* Copy column solution if requested */
    if (col_sol) {
        memcpy(col_sol, col_assign, n * sizeof(int));
    }

    /* Compute row prices (u) from complementary slackness */
    if (u) {
        for (i = 0; i < n; i++) {
            j = row_assign[i];
            double c = GET_COST_CALLBACK(i, j, cost_fn, user_data, is_maximize);
            u[i] = c - col_price[j];
        }
        /* Negate if we were maximizing */
        if (is_maximize) {
            for (i = 0; i < n; i++) {
                u[i] = -u[i];
            }
        }
    }

    /* Copy column prices (v) if requested */
    if (v) {
        memcpy(v, col_price, n * sizeof(double));
        /* Negate if we were maximizing */
        if (is_maximize) {
            for (j = 0; j < n; j++) {
                v[j] = -v[j];
            }
        }
    }

    /* Compute total cost using original callback */
    if (total_cost) {
        double sum = 0.0;
        for (i = 0; i < n; i++) {
            int jj = row_assign[i];
            double c = cost_fn(i, jj, user_data);  /* Original cost, not negated */
            if (c < RALPH_LAP_INFINITY * 0.5) {
                sum += c;
            }
        }
        *total_cost = sum;
    }

cleanup:
    (void)heap;
    (void)heap_pos;

    return status;
}

#undef GET_COST_CALLBACK

/* Public API for callback-based solver */
RalphLapStatus ralph_lap_solve_callback(
    int n,
    RalphLapCostFn cost_fn,
    void *user_data,
    RalphLapObjective objective,
    int *row_sol,
    int *col_sol,
    double *u,
    double *v,
    double *total_cost
) {
    /* Wrapper around unified API */
    RalphLapProblem prob = {
        .n = n, .m = n,
        .cost_type = RALPH_LAP_COST_CALLBACK,
        .callback = {cost_fn, user_data},
        .objective = objective
    };
    RalphLapResult res = {
        .row_sol = row_sol, .col_sol = col_sol,
        .u = u, .v = v, .costs = total_cost
    };
    return ralph_lap_solve_ex(&prob, NULL, &res, NULL);
}

RalphLapStatus ralph_lap_solve_callback_with_workspace(
    int n,
    RalphLapCostFn cost_fn,
    void *user_data,
    RalphLapObjective objective,
    int *row_sol,
    int *col_sol,
    double *u,
    double *v,
    double *total_cost,
    RalphLapWorkspace *ws
) {
    /* Wrapper around unified API */
    RalphLapProblem prob = {
        .n = n, .m = n,
        .cost_type = RALPH_LAP_COST_CALLBACK,
        .callback = {cost_fn, user_data},
        .objective = objective
    };
    RalphLapResult res = {
        .row_sol = row_sol, .col_sol = col_sol,
        .u = u, .v = v, .costs = total_cost
    };
    return ralph_lap_solve_ex(&prob, NULL, &res, ws);
}

/* ============================================================================
 * k-Best Assignments (Murty's Algorithm)
 * ============================================================================ */

/*
 * Murty's algorithm finds the k best solutions by systematically partitioning
 * the solution space. Starting from the optimal solution, it creates subproblems
 * by forbidding edges and maintaining a priority queue of candidate solutions.
 */

/* Node in Murty's priority queue */
typedef struct MurtyNode {
    double priority;       /* Heap ordering key (negated for maximize) */
    double cost;           /* Actual solution cost to return */
    int *row_sol;          /* Assignment: row_sol[i] = column for row i */
    int num_excluded;      /* Number of excluded edges */
    int *excluded_rows;    /* Row indices of excluded edges */
    int *excluded_cols;    /* Column indices of excluded edges */
    /* For warm start potential */
    double *u;             /* Row dual variables from this solve */
    double *v;             /* Column dual variables from this solve */
} MurtyNode;

/* Min-heap priority queue for Murty's algorithm */
typedef struct MurtyQueue {
    MurtyNode **nodes;     /* Array of pointers to nodes */
    int size;              /* Current number of nodes */
    int capacity;          /* Maximum capacity */
} MurtyQueue;

/* Create a Murty node */
static MurtyNode* murty_node_create(int n, int max_excluded) {
    MurtyNode *node = (MurtyNode *)calloc(1, sizeof(MurtyNode));
    if (!node) return NULL;

    node->row_sol = (int *)calloc(n, sizeof(int));
    node->excluded_rows = (int *)calloc(max_excluded, sizeof(int));
    node->excluded_cols = (int *)calloc(max_excluded, sizeof(int));
    node->u = (double *)calloc(n, sizeof(double));
    node->v = (double *)calloc(n, sizeof(double));

    if (!node->row_sol || !node->excluded_rows || !node->excluded_cols ||
        !node->u || !node->v) {
        free(node->row_sol);
        free(node->excluded_rows);
        free(node->excluded_cols);
        free(node->u);
        free(node->v);
        free(node);
        return NULL;
    }

    node->priority = 0.0;
    node->cost = 0.0;
    node->num_excluded = 0;
    return node;
}

/* Free a Murty node */
static void murty_node_free(MurtyNode *node) {
    if (node) {
        free(node->row_sol);
        free(node->excluded_rows);
        free(node->excluded_cols);
        free(node->u);
        free(node->v);
        free(node);
    }
}

/* Create a Murty priority queue */
static MurtyQueue* murty_queue_create(int capacity) {
    MurtyQueue *queue = (MurtyQueue *)calloc(1, sizeof(MurtyQueue));
    if (!queue) return NULL;

    queue->nodes = (MurtyNode **)calloc(capacity, sizeof(MurtyNode *));
    if (!queue->nodes) {
        free(queue);
        return NULL;
    }

    queue->size = 0;
    queue->capacity = capacity;
    return queue;
}

/* Free a Murty queue and all its nodes */
static void murty_queue_free(MurtyQueue *queue) {
    if (queue) {
        for (int i = 0; i < queue->size; i++) {
            murty_node_free(queue->nodes[i]);
        }
        free(queue->nodes);
        free(queue);
    }
}

/* Swap nodes in heap */
static void murty_heap_swap(MurtyQueue *queue, int i, int j) {
    MurtyNode *tmp = queue->nodes[i];
    queue->nodes[i] = queue->nodes[j];
    queue->nodes[j] = tmp;
}

/* Sift up in min-heap (uses priority, not cost) */
static void murty_heap_sift_up(MurtyQueue *queue, int i) {
    while (i > 0) {
        int parent = (i - 1) / 2;
        if (queue->nodes[i]->priority < queue->nodes[parent]->priority) {
            murty_heap_swap(queue, i, parent);
            i = parent;
        } else {
            break;
        }
    }
}

/* Sift down in min-heap (uses priority, not cost) */
static void murty_heap_sift_down(MurtyQueue *queue, int i) {
    while (1) {
        int smallest = i;
        int left = 2 * i + 1;
        int right = 2 * i + 2;

        if (left < queue->size &&
            queue->nodes[left]->priority < queue->nodes[smallest]->priority) {
            smallest = left;
        }
        if (right < queue->size &&
            queue->nodes[right]->priority < queue->nodes[smallest]->priority) {
            smallest = right;
        }

        if (smallest != i) {
            murty_heap_swap(queue, i, smallest);
            i = smallest;
        } else {
            break;
        }
    }
}

/* Insert node into queue (takes ownership) */
static int murty_queue_insert(MurtyQueue *queue, MurtyNode *node) {
    if (queue->size >= queue->capacity) {
        /* Expand capacity */
        int new_capacity = queue->capacity * 2;
        MurtyNode **new_nodes = (MurtyNode **)realloc(
            queue->nodes, new_capacity * sizeof(MurtyNode *));
        if (!new_nodes) return 0;
        queue->nodes = new_nodes;
        queue->capacity = new_capacity;
    }

    queue->nodes[queue->size] = node;
    murty_heap_sift_up(queue, queue->size);
    queue->size++;
    return 1;
}

/* Extract minimum node from queue (transfers ownership) */
static MurtyNode* murty_queue_extract_min(MurtyQueue *queue) {
    if (queue->size == 0) return NULL;

    MurtyNode *min_node = queue->nodes[0];
    queue->size--;

    if (queue->size > 0) {
        queue->nodes[0] = queue->nodes[queue->size];
        murty_heap_sift_down(queue, 0);
    }

    return min_node;
}

/* Check if queue is empty */
static int murty_queue_is_empty(MurtyQueue *queue) {
    return queue->size == 0;
}

/*
 * Internal k-best solver using Murty's algorithm.
 *
 * Algorithm:
 * 1. Solve base LAP to get optimal solution
 * 2. For each edge (i, row_sol[i]) in solution, create child subproblem
 *    that includes parent's exclusions + one new exclusion
 * 3. Solve each subproblem and add to priority queue
 * 4. Extract minimum from queue, add to results
 * 5. Repeat step 2-4 until k solutions found
 */
static RalphLapStatus lap_solve_k_best_internal(
    int n,
    const double *cost,
    RalphLapObjective objective,
    int k,
    int *solutions,
    double *costs,
    int *num_found,
    RalphLapWorkspace *ws
) {
    if (n <= 0 || cost == NULL || k <= 0 || solutions == NULL ||
        costs == NULL || num_found == NULL) {
        return RALPH_LAP_INVALID_INPUT;
    }

    /* Check for integer overflow in n*n calculations */
    if (lap_check_size_overflow(n, sizeof(double)) != 0) {
        return RALPH_LAP_MEMORY_ERROR;
    }

    *num_found = 0;
    RalphLapStatus status;

    /* Working cost matrix for applying exclusions */
    double *work_cost = (double *)calloc((size_t)n * n, sizeof(double));
    if (!work_cost) {
        return RALPH_LAP_MEMORY_ERROR;
    }

    /* Maximum possible exclusions per node:
     * When fixing rows 0..i-1, we exclude (n-1) columns per row.
     * Plus 1 for the forbidden edge in row i.
     * Worst case: (n-1)*(n-1) + 1 = n² - 2n + 2 ≈ n² */
    int max_excluded = n * n;

    /* Create priority queue - initial capacity for typical usage */
    MurtyQueue *queue = murty_queue_create(k * n);
    if (!queue) {
        free(work_cost);
        return RALPH_LAP_MEMORY_ERROR;
    }

    /* Step 1: Solve base problem */
    int *row_sol = (int *)calloc(n, sizeof(int));
    int *col_sol = (int *)calloc(n, sizeof(int));
    double *u = (double *)calloc(n, sizeof(double));
    double *v = (double *)calloc(n, sizeof(double));
    double total_cost;

    if (!row_sol || !col_sol || !u || !v) {
        free(row_sol);
        free(col_sol);
        free(u);
        free(v);
        free(work_cost);
        murty_queue_free(queue);
        return RALPH_LAP_MEMORY_ERROR;
    }

    status = ralph_lap_solve_with_workspace(n, cost, objective,
                                            row_sol, col_sol, u, v, &total_cost, ws);
    if (status != RALPH_LAP_SUCCESS) {
        free(row_sol);
        free(col_sol);
        free(u);
        free(v);
        free(work_cost);
        murty_queue_free(queue);
        return status;
    }

    /* Store first solution */
    memcpy(&solutions[0], row_sol, n * sizeof(int));
    costs[0] = total_cost;
    *num_found = 1;

    if (k == 1) {
        free(row_sol);
        free(col_sol);
        free(u);
        free(v);
        free(work_cost);
        murty_queue_free(queue);
        return RALPH_LAP_SUCCESS;
    }

    /* Step 2: Create initial partition from base solution */
    /* For each row i, create subproblem excluding (i, row_sol[i])
     * but requiring all previous assignments (0..i-1) */
    for (int i = 0; i < n; i++) {
        MurtyNode *node = murty_node_create(n, max_excluded);
        if (!node) {
            free(row_sol);
            free(col_sol);
            free(u);
            free(v);
            free(work_cost);
            murty_queue_free(queue);
            return RALPH_LAP_MEMORY_ERROR;
        }

        /* Copy exclusions: require rows 0..i-1 to match base solution,
         * and forbid (i, row_sol[i]) */
        node->num_excluded = 0;

        /* For Murty's algorithm, we need cumulative exclusions:
         * - Rows 0..i-1: fixed to their base solution assignments (exclude all other columns)
         * - Row i: exclude the base solution column
         * Implementing this efficiently: we exclude (i, row_sol[i])
         * and additionally exclude all other options for rows 0..i-1 */

        /* Actually, the standard Murty partition is:
         * Subproblem i: fix rows 0..i-1 to base solution, forbid (i, base[i])
         * This is equivalent to: exclude (j, c) for all j < i where c != base[j],
         * plus exclude (i, base[i])
         *
         * More efficient approach: just store which edges to forbid */

        /* For partition i: forbid (i, row_sol[i]) and require rows < i match */
        /* We implement this by excluding:
         * - (i, row_sol[i])
         * - For each j < i: all columns except row_sol[j] */

        /* Actually, the simplest correct implementation:
         * Node i excludes (0, row_sol[0]), ..., (i-1, row_sol[i-1]) REQUIRE these
         * and excludes (i, row_sol[i]) FORBID this
         *
         * The "require" can be implemented by excluding all OTHER columns for rows 0..i-1
         */

        /* Simple approach: for row j < i, exclude all cols except row_sol[j]
         * For row i, exclude row_sol[i] */
        for (int j = 0; j < i; j++) {
            for (int c = 0; c < n; c++) {
                if (c != row_sol[j]) {
                    node->excluded_rows[node->num_excluded] = j;
                    node->excluded_cols[node->num_excluded] = c;
                    node->num_excluded++;
                }
            }
        }
        /* Forbid (i, row_sol[i]) */
        node->excluded_rows[node->num_excluded] = i;
        node->excluded_cols[node->num_excluded] = row_sol[i];
        node->num_excluded++;

        /* Apply exclusions to cost matrix */
        memcpy(work_cost, cost, n * n * sizeof(double));
        for (int e = 0; e < node->num_excluded; e++) {
            int er = node->excluded_rows[e];
            int ec = node->excluded_cols[e];
            work_cost[er * n + ec] = RALPH_LAP_INFINITY;
        }

        /* Solve subproblem */
        status = ralph_lap_solve_with_workspace(n, work_cost, objective,
                                                node->row_sol, NULL,
                                                node->u, node->v,
                                                &node->cost, ws);

        if (status == RALPH_LAP_SUCCESS) {
            /* Verify solution uses only allowed edges */
            int valid = 1;
            for (int r = 0; r < n && valid; r++) {
                int c = node->row_sol[r];
                if (c < 0 || c >= n || work_cost[r * n + c] >= RALPH_LAP_INFINITY * 0.5) {
                    valid = 0;
                }
            }

            if (valid) {
                /* Set priority for heap ordering:
                 * minimize: priority = cost (extract minimum)
                 * maximize: priority = -cost (extract maximum) */
                node->priority = (objective == RALPH_LAP_MAXIMIZE) ? -node->cost : node->cost;
                murty_queue_insert(queue, node);
            } else {
                murty_node_free(node);
            }
        } else {
            /* Infeasible subproblem - discard */
            murty_node_free(node);
        }
    }

    /* Step 3: Main loop - extract best and partition */
    while (*num_found < k && !murty_queue_is_empty(queue)) {
        MurtyNode *best = murty_queue_extract_min(queue);

        /* Store this solution */
        memcpy(&solutions[(*num_found) * n], best->row_sol, n * sizeof(int));
        costs[*num_found] = best->cost;
        (*num_found)++;

        if (*num_found >= k) {
            murty_node_free(best);
            break;
        }

        /* Partition: create children from this solution
         * Find the first "free" row (not fixed by parent's exclusions) */
        int first_free_row = 0;

        /* Determine which rows are "fixed" in best's exclusions */
        /* A row is fixed if all but one column is excluded */
        int *row_excluded_count = (int *)calloc(n, sizeof(int));
        if (!row_excluded_count) {
            murty_node_free(best);
            break;
        }

        for (int e = 0; e < best->num_excluded; e++) {
            row_excluded_count[best->excluded_rows[e]]++;
        }

        /* Row is fixed if it has n-1 exclusions (only one column allowed) */
        for (int r = 0; r < n; r++) {
            if (row_excluded_count[r] == n - 1) {
                first_free_row = r + 1;
            } else {
                break;
            }
        }
        free(row_excluded_count);

        /* Create child nodes for rows >= first_free_row */
        for (int i = first_free_row; i < n; i++) {
            MurtyNode *child = murty_node_create(n, max_excluded);
            if (!child) continue;

            /* Copy parent's exclusions */
            child->num_excluded = best->num_excluded;
            memcpy(child->excluded_rows, best->excluded_rows,
                   best->num_excluded * sizeof(int));
            memcpy(child->excluded_cols, best->excluded_cols,
                   best->num_excluded * sizeof(int));

            /* Add exclusions to fix rows first_free_row..i-1 to best's solution */
            for (int j = first_free_row; j < i; j++) {
                for (int c = 0; c < n; c++) {
                    if (c != best->row_sol[j]) {
                        child->excluded_rows[child->num_excluded] = j;
                        child->excluded_cols[child->num_excluded] = c;
                        child->num_excluded++;
                    }
                }
            }

            /* Forbid (i, best->row_sol[i]) */
            child->excluded_rows[child->num_excluded] = i;
            child->excluded_cols[child->num_excluded] = best->row_sol[i];
            child->num_excluded++;

            /* Apply exclusions */
            memcpy(work_cost, cost, n * n * sizeof(double));
            for (int e = 0; e < child->num_excluded; e++) {
                int er = child->excluded_rows[e];
                int ec = child->excluded_cols[e];
                work_cost[er * n + ec] = RALPH_LAP_INFINITY;
            }

            /* Solve */
            status = ralph_lap_solve_with_workspace(n, work_cost, objective,
                                                    child->row_sol, NULL,
                                                    child->u, child->v,
                                                    &child->cost, ws);

            if (status == RALPH_LAP_SUCCESS) {
                /* Verify solution doesn't use forbidden edges */
                int valid = 1;
                for (int r = 0; r < n && valid; r++) {
                    int c = child->row_sol[r];
                    if (c < 0 || c >= n || work_cost[r * n + c] >= RALPH_LAP_INFINITY * 0.5) {
                        valid = 0;
                    }
                }

                if (valid) {
                    /* Set priority for heap ordering:
                     * minimize: priority = cost (extract minimum)
                     * maximize: priority = -cost (extract maximum) */
                    child->priority = (objective == RALPH_LAP_MAXIMIZE) ? -child->cost : child->cost;
                    murty_queue_insert(queue, child);
                } else {
                    murty_node_free(child);
                }
            } else {
                murty_node_free(child);
            }
        }

        murty_node_free(best);
    }

    /* Cleanup */
    free(row_sol);
    free(col_sol);
    free(u);
    free(v);
    free(work_cost);
    murty_queue_free(queue);

    return (*num_found > 0) ? RALPH_LAP_SUCCESS : RALPH_LAP_INFEASIBLE;
}

/* Public API: k-best with automatic workspace */
RalphLapStatus ralph_lap_solve_k_best(
    int n,
    const double *cost,
    RalphLapObjective objective,
    int k,
    int *solutions,
    double *costs,
    int *num_found
) {
    /* Wrapper around unified API */
    RalphLapProblem prob = {
        .n = n, .m = n,
        .cost_type = RALPH_LAP_COST_DENSE,
        .dense_cost = cost,
        .objective = objective
    };
    RalphLapOptions opts = RALPH_LAP_OPTIONS_DEFAULT;
    opts.algorithm = RALPH_LAP_ALG_K_BEST;
    opts.k = k;
    RalphLapResult res = {
        .row_sol = solutions,
        .costs = costs
    };
    RalphLapStatus status = ralph_lap_solve_ex(&prob, &opts, &res, NULL);
    if (num_found) *num_found = res.num_found;
    return status;
}

/* Public API: k-best with provided workspace */
RalphLapStatus ralph_lap_solve_k_best_with_workspace(
    int n,
    const double *cost,
    RalphLapObjective objective,
    int k,
    int *solutions,
    double *costs,
    int *num_found,
    RalphLapWorkspace *ws
) {
    /* Wrapper around unified API */
    RalphLapProblem prob = {
        .n = n, .m = n,
        .cost_type = RALPH_LAP_COST_DENSE,
        .dense_cost = cost,
        .objective = objective
    };
    RalphLapOptions opts = RALPH_LAP_OPTIONS_DEFAULT;
    opts.algorithm = RALPH_LAP_ALG_K_BEST;
    opts.k = k;
    RalphLapResult res = {
        .row_sol = solutions,
        .costs = costs
    };
    RalphLapStatus status = ralph_lap_solve_ex(&prob, &opts, &res, ws);
    if (num_found) *num_found = res.num_found;
    return status;
}

/* ============================================================================
 * Runtime Configuration
 * ============================================================================ */

void ralph_lap_set_parallel(int enabled) {
    atomic_store(&lap_parallel_enabled, enabled ? 1 : 0);
}

int ralph_lap_get_parallel(void) {
    return atomic_load(&lap_parallel_enabled);
}

void ralph_lap_set_epsilon_scaling(int enabled) {
    atomic_store(&lap_epsilon_scaling_enabled, enabled ? 1 : 0);
}

int ralph_lap_get_epsilon_scaling(void) {
    return atomic_load(&lap_epsilon_scaling_enabled);
}

void ralph_lap_set_epsilon_factor(double factor) {
    if (factor > 1.0) {
        atomic_store(&lap_epsilon_factor, factor);
    }
}

double ralph_lap_get_epsilon_factor(void) {
    return atomic_load(&lap_epsilon_factor);
}

/* ============================================================================
 * Status string
 * ============================================================================ */

const char* ralph_lap_status_string(RalphLapStatus status) {
    switch (status) {
        case RALPH_LAP_SUCCESS:       return "Success";
        case RALPH_LAP_INFEASIBLE:    return "Infeasible";
        case RALPH_LAP_INVALID_INPUT: return "Invalid input";
        case RALPH_LAP_MEMORY_ERROR:  return "Memory error";
        default:                       return "Unknown status";
    }
}

/* ============================================================================
 * Unified LAP API Implementation
 * ============================================================================ */

/*
 * Apply forbidden assignments by setting costs to infinity.
 * Returns pointer to modified cost array (either original or workspace copy).
 */
static const double* apply_forbidden_dense(
    const RalphLapProblem *prob,
    const RalphLapOptions *opts,
    RalphLapWorkspace *ws
) {
    if (!opts || opts->num_forbidden == 0) {
        return prob->dense_cost;
    }

    /* Copy cost matrix to workspace and apply forbidden */
    int nm = prob->n * prob->m;
    memcpy(ws->work_cost, prob->dense_cost, nm * sizeof(double));

    for (int f = 0; f < opts->num_forbidden; f++) {
        int i = opts->forbidden_rows[f];
        int j = opts->forbidden_cols[f];
        if (i >= 0 && i < prob->n && j >= 0 && j < prob->m) {
            ws->work_cost[i * prob->m + j] = RALPH_LAP_INFINITY;
        }
    }

    return ws->work_cost;
}

/*
 * Compute penalty multiplier M for priority transformation.
 *
 * Scans only finite, non-forbidden entries (< RALPH_LAP_INFINITY * 0.5)
 * within the real (rows x cols) submatrix stored with row stride `stride`.
 * For dense padded matrices of size k x k, pass (cost, m, n, k, effective_max).
 * For sparse flat value arrays of length nnz, pass (values, 1, nnz, nnz, n).
 *
 * Returns M = (0.5 * effective_edges + 0.1) * (max_cost - min_cost) + 1.0,
 * which is objective-agnostic (negating costs for maximization preserves the
 * range).
 * - If all finite entries are identical, range == 0.0 -> returns 1.0.
 * - If no finite entries exist (empty or all-forbidden), returns 1.0 safely
 *   without producing Inf or NaN.
 *
 * Priority dominance proof:
 * - For any fixed matching cardinality r <= effective_edges <= min(m, n),
 *   two feasible matchings differ in total real cost by at most r * range
 *   (reachable via an alternating path of length r when forbidden cells or
 *   qualifications restrict assignments).
 * - Changing the priority sum by delta_p >= 1 shifts the transformed
 *   objective by 2 * M * delta_p = ((effective_edges + 0.2) * range + 2.0) *
 *   delta_p > r * range in both MINIMIZE and MAXIMIZE, strictly guaranteeing
 *   priority dominance across arbitrary alternating paths.
 */
static double compute_priority_penalty(
    const double *cost, int rows, int cols, int stride, int max_edges
) {
    if (!cost || rows <= 0 || cols <= 0 || stride < cols) return 1.0;

    int found = 0;
    double min_cost = 0.0;
    double max_cost = 0.0;

    for (int i = 0; i < rows; i++) {
        const double *row = &cost[(size_t)i * (size_t)stride];
        for (int j = 0; j < cols; j++) {
            double c = row[j];
            if (isfinite(c) && !is_infinite(c)) {
                if (!found) {
                    min_cost = c;
                    max_cost = c;
                    found = 1;
                } else {
                    if (c < min_cost) min_cost = c;
                    if (c > max_cost) max_cost = c;
                }
            }
        }
    }

    if (!found) return 1.0;

    int effective_edges = (max_edges > 0) ? max_edges : ((rows < cols) ? rows : cols);
    double range = max_cost - min_cost;
    return (0.5 * (double)effective_edges + 0.1) * range + 1.0;
}

/*
 * Compute maximum feasible bipartite matching cardinality on finite edges
 * (!is_infinite(cost[i*n + j])), capped early at `cap` (<= min(m, n)).
 *
 * Uses greedy initial matching followed by iterative BFS+DFS Hopcroft-Karp
 * augmenting paths (O(E * sqrt(V)), zero recursion stack risk).
 * Returns -1 on allocation failure.
 */
static int lap_max_feasible_cardinality(
    int m, int n, const double *cost, int cap
) {
    if (cap <= 0 || m <= 0 || n <= 0) return 0;

    int *pair_u = (int *)malloc((size_t)m * sizeof(int));
    int *pair_v = (int *)malloc((size_t)n * sizeof(int));
    int *dist   = (int *)malloc((size_t)m * sizeof(int));
    int *queue  = (int *)malloc((size_t)m * sizeof(int));
    int *stk_u  = (int *)malloc((size_t)m * sizeof(int));
    int *stk_j  = (int *)malloc((size_t)m * sizeof(int));
    int *next_j = (int *)malloc((size_t)m * sizeof(int));
    if (!pair_u || !pair_v || !dist || !queue || !stk_u || !stk_j || !next_j) {
        free(pair_u); free(pair_v); free(dist); free(queue);
        free(stk_u); free(stk_j); free(next_j);
        return -1;
    }

    for (int i = 0; i < m; i++) pair_u[i] = -1;
    for (int j = 0; j < n; j++) pair_v[j] = -1;

    int matching = 0;

    /* Fast greedy initial matching */
    for (int i = 0; i < m && matching < cap; i++) {
        const double *row = &cost[(size_t)i * (size_t)n];
        for (int j = 0; j < n; j++) {
            if (pair_v[j] < 0 && !is_infinite(row[j])) {
                pair_u[i] = j;
                pair_v[j] = i;
                matching++;
                break;
            }
        }
    }

    /* Hopcroft-Karp layered augmenting paths until matching == cap or maximal */
    while (matching < cap) {
        int qh = 0, qt = 0;
        int found_free_v = 0;
        for (int i = 0; i < m; i++) {
            if (pair_u[i] < 0) {
                dist[i] = 0;
                queue[qt++] = i;
            } else {
                dist[i] = -1;
            }
        }

        while (qh < qt) {
            int u = queue[qh++];
            const double *row = &cost[(size_t)u * (size_t)n];
            for (int v = 0; v < n; v++) {
                if (is_infinite(row[v])) continue;
                int u2 = pair_v[v];
                if (u2 < 0) {
                    found_free_v = 1;
                } else if (dist[u2] < 0) {
                    dist[u2] = dist[u] + 1;
                    queue[qt++] = u2;
                }
            }
        }

        if (!found_free_v) break;

        for (int i = 0; i < m; i++) next_j[i] = 0;

        int augmented_this_phase = 0;
        for (int start = 0; start < m && matching < cap; start++) {
            if (pair_u[start] >= 0) continue;

            /* Iterative DFS along shortest-path DAG */
            int sp = 0;
            stk_u[0] = start;
            stk_j[0] = -1;
            while (sp >= 0) {
                int u = stk_u[sp];
                const double *row = &cost[(size_t)u * (size_t)n];
                int advanced = 0;
                while (next_j[u] < n) {
                    int v = next_j[u]++;
                    if (is_infinite(row[v])) continue;
                    int u2 = pair_v[v];
                    if (u2 < 0) {
                        /* Augment along stack */
                        stk_j[sp] = v;
                        for (int s = sp; s >= 0; s--) {
                            int uu = stk_u[s];
                            int vv = stk_j[s];
                            pair_u[uu] = vv;
                            pair_v[vv] = uu;
                        }
                        matching++;
                        augmented_this_phase++;
                        sp = -1;
                        advanced = 1;
                        break;
                    } else if (dist[u2] == dist[u] + 1) {
                        stk_j[sp] = v;
                        sp++;
                        stk_u[sp] = u2;
                        stk_j[sp] = -1;
                        advanced = 1;
                        break;
                    }
                }
                if (!advanced) {
                    dist[u] = -1;  /* Dead end in this BFS layer */
                    sp--;
                }
            }
        }

        if (augmented_this_phase == 0) break;
    }

    free(pair_u); free(pair_v); free(dist); free(queue);
    free(stk_u); free(stk_j); free(next_j);
    return matching;
}

/*
 * Apply priority transformation to a dense padded cost matrix.
 *
 * For minimization:
 *   c'[i][j] = c[i][j] + M_row*(10-p_row[i]) + M_col*(10-p_col[j])
 *
 * For rectangular m×n problems padded to k×k (including cardinality bounds):
 *   - Real cells [i<m, j<n]: transform as above (forbidden sentinels preserved)
 *   - Dummy columns [i<m, j>=n]: M_row*p_row[i] (low-priority rows go here)
 *   - Dummy rows [i>=m, j<n]: M_col*p_col[j] (low-priority cols go here)
 *   - Padding [i>=m, j>=n]: untouched (RALPH_LAP_INFINITY enforces max_assignments)
 *
 * For maximization, penalties are subtracted instead of added.
 *
 * Parameters:
 *   m, n          - original problem dimensions
 *   k             - padded square dimension (k = m + n - effective_max)
 *   effective_max - real assignment count (<= min(m, n))
 *   cost          - k×k cost matrix (modified in-place)
 *   row_prio, n_row_prio - row priorities (NULL/0 to disable)
 *   col_prio, n_col_prio - column priorities (NULL/0 to disable)
 *   objective - MINIMIZE or MAXIMIZE
 */
static void apply_priorities_dense(
    int m, int n, int k, int effective_max,
    double *cost,
    const int *row_prio, int n_row_prio,
    const int *col_prio, int n_col_prio,
    RalphLapObjective objective
) {
    if ((n_row_prio == 0 || !row_prio) && (n_col_prio == 0 || !col_prio)) {
        return;  /* No priorities to apply */
    }

    /* Compute penalty M from the real m x n submatrix (row stride k) */
    double M = compute_priority_penalty(cost, m, n, k, effective_max);

    /* Sign: +1 for minimization (penalty increases cost), -1 for maximization */
    double sign = (objective == RALPH_LAP_MINIMIZE) ? 1.0 : -1.0;

    /* Apply to entire k×k matrix */
    for (int i = 0; i < k; i++) {
        /* Row penalty: 0 for priority-10, 9*M for priority-1 */
        double row_penalty = 0.0;
        if (n_row_prio > 0 && row_prio && i < m) {
            row_penalty = M * (10 - row_prio[i]);
        }

        for (int j = 0; j < k; j++) {
            /* Column penalty */
            double col_penalty = 0.0;
            if (n_col_prio > 0 && col_prio && j < n) {
                col_penalty = M * (10 - col_prio[j]);
            }

            /* Handle different regions of the padded matrix */
            if (i < m && j < n) {
                /* Real cell: apply both penalties, leaving forbidden sentinels intact */
                if (!is_infinite(cost[i * k + j])) {
                    cost[i * k + j] += sign * (row_penalty + col_penalty);
                }
            } else if (i < m && j >= n) {
                /* Dummy column (row i may be left unassigned).
                 * High-priority rows should avoid dummies (expensive).
                 * Low-priority rows should accept dummies (cheap).
                 * Use priority directly, not (10-priority). */
                double dummy_cost = (n_row_prio > 0 && row_prio) ? M * row_prio[i] : 0.0;
                cost[i * k + j] = sign * dummy_cost;
            } else if (i >= m && j < n) {
                /* Dummy row (column j may be left unassigned).
                 * High-priority columns should avoid dummies (expensive).
                 * Low-priority columns should accept dummies (cheap). */
                double dummy_cost = (n_col_prio > 0 && col_prio) ? M * col_prio[j] : 0.0;
                cost[i * k + j] = sign * dummy_cost;
            }
            /* [i>=m, j>=n] = dummy-to-dummy, leave untouched (RALPH_LAP_INFINITY) */
        }
    }
}

/*
 * Apply priority transformation to sparse CSR cost values.
 * This modifies values in-place. Only applies to square problems.
 *
 * For each entry (i, j) with value v:
 *   v' = v + sign * (M_row*(10-p_row[i]) + M_col*(10-p_col[j]))
 */
static void apply_priorities_sparse(
    int n, int nnz,
    const int *row_ptr, const int *col_idx, double *values,
    const int *row_prio, int n_row_prio,
    const int *col_prio, int n_col_prio,
    RalphLapObjective objective
) {
    if ((n_row_prio == 0 || !row_prio) && (n_col_prio == 0 || !col_prio)) {
        return;
    }

    double M = compute_priority_penalty(values, 1, nnz, nnz, n);
    double sign = (objective == RALPH_LAP_MINIMIZE) ? 1.0 : -1.0;

    for (int i = 0; i < n; i++) {
        double row_penalty = 0.0;
        if (n_row_prio > 0 && row_prio) {
            row_penalty = M * (10 - row_prio[i]);
        }

        for (int k = row_ptr[i]; k < row_ptr[i + 1]; k++) {
            if (is_infinite(values[k])) continue;
            int j = col_idx[k];
            double col_penalty = 0.0;
            if (n_col_prio > 0 && col_prio) {
                col_penalty = M * (10 - col_prio[j]);
            }
            values[k] += sign * (row_penalty + col_penalty);
        }
    }
}

/*
 * Validate priority arrays in options.
 * Returns RALPH_LAP_SUCCESS if valid, RALPH_LAP_INVALID_INPUT otherwise.
 */
static RalphLapStatus validate_priorities(
    const RalphLapOptions *opts,
    int n_rows, int n_cols
) {
    if (!opts) return RALPH_LAP_SUCCESS;

    /* Validate row priorities */
    if (opts->num_row_priorities > 0) {
        if (opts->num_row_priorities != n_rows || !opts->row_priorities) {
            return RALPH_LAP_INVALID_INPUT;
        }
        for (int i = 0; i < n_rows; i++) {
            if (opts->row_priorities[i] < 1 || opts->row_priorities[i] > 10) {
                return RALPH_LAP_INVALID_INPUT;
            }
        }
    }

    /* Validate column priorities */
    if (opts->num_col_priorities > 0) {
        if (opts->num_col_priorities != n_cols || !opts->col_priorities) {
            return RALPH_LAP_INVALID_INPUT;
        }
        for (int j = 0; j < n_cols; j++) {
            if (opts->col_priorities[j] < 1 || opts->col_priorities[j] > 10) {
                return RALPH_LAP_INVALID_INPUT;
            }
        }
    }

    return RALPH_LAP_SUCCESS;
}

/*
 * Validate cardinality bounds in options.
 * Returns RALPH_LAP_SUCCESS if valid, RALPH_LAP_INVALID_INPUT otherwise.
 */
static RalphLapStatus validate_cardinality(
    const RalphLapOptions *opts,
    int n_rows, int n_cols
) {
    if (!opts) return RALPH_LAP_SUCCESS;

    int natural_max = (n_rows < n_cols) ? n_rows : n_cols;

    if (opts->min_assignments < 0) return RALPH_LAP_INVALID_INPUT;
    if (opts->max_assignments < 0) return RALPH_LAP_INVALID_INPUT;
    if (opts->min_assignments > natural_max) return RALPH_LAP_INVALID_INPUT;
    if (opts->max_assignments > 0 && opts->max_assignments > natural_max)
        return RALPH_LAP_INVALID_INPUT;
    if (opts->max_assignments > 0 && opts->min_assignments > opts->max_assignments)
        return RALPH_LAP_INVALID_INPUT;

    return RALPH_LAP_SUCCESS;
}

/*
 * Validate qualification constraints in options.
 * Returns RALPH_LAP_SUCCESS if valid, RALPH_LAP_INVALID_INPUT otherwise.
 */
static RalphLapStatus validate_qualifications(
    const RalphLapOptions *opts,
    int n_rows, int n_cols
) {
    if (!opts || opts->num_qual_cols == 0) return RALPH_LAP_SUCCESS;

    if (!opts->qual_col_idx || !opts->qual_row_ptr || !opts->qual_rows)
        return RALPH_LAP_INVALID_INPUT;

    for (int q = 0; q < opts->num_qual_cols; q++) {
        /* Validate column index */
        if (opts->qual_col_idx[q] < 0 || opts->qual_col_idx[q] >= n_cols)
            return RALPH_LAP_INVALID_INPUT;

        /* Validate row pointer range */
        int start = opts->qual_row_ptr[q];
        int end = opts->qual_row_ptr[q + 1];
        if (start < 0 || end < start)
            return RALPH_LAP_INVALID_INPUT;

        /* Validate qualified row indices */
        for (int k = start; k < end; k++) {
            if (opts->qual_rows[k] < 0 || opts->qual_rows[k] >= n_rows)
                return RALPH_LAP_INVALID_INPUT;
        }
    }

    return RALPH_LAP_SUCCESS;
}

/*
 * Apply qualification constraints to dense cost matrix.
 * Sets cost to INFINITY for non-qualified (row, col) pairs.
 *
 * The cost array must be a mutable copy (e.g., ws->work_cost).
 */
static void apply_qualifications_dense(
    int m, int n,
    double *cost,
    const RalphLapOptions *opts
) {
    if (!opts || opts->num_qual_cols == 0) return;

    for (int q = 0; q < opts->num_qual_cols; q++) {
        int col = opts->qual_col_idx[q];
        int start = opts->qual_row_ptr[q];
        int end = opts->qual_row_ptr[q + 1];

        /* Build bitmap of qualified rows for this column */
        /* For small m, use stack; for large m, use heap */
        uint8_t stack_qual[256];
        uint8_t *qualified = (m <= 256) ? stack_qual : (uint8_t*)calloc(m, 1);
        if (m <= 256) memset(qualified, 0, m);

        for (int k = start; k < end; k++) {
            qualified[opts->qual_rows[k]] = 1;
        }

        /* Set non-qualified rows to infinity for this column */
        for (int i = 0; i < m; i++) {
            if (!qualified[i]) {
                cost[i * n + col] = RALPH_LAP_INFINITY;
            }
        }

        if (m > 256) free(qualified);
    }
}

/*
 * Internal: solve standard (single solution) LAP with unified problem/options.
 */
static RalphLapStatus lap_solve_standard_unified(
    const RalphLapProblem *prob,
    const RalphLapOptions *opts,
    RalphLapResult *result,
    RalphLapWorkspace *ws
) {
    RalphLapStatus status;
    double single_cost = 0;
    double *cost_ptr = result->costs ? result->costs : &single_cost;

    /* Validate all constraints upfront */
    status = validate_priorities(opts, prob->n, prob->m);
    if (status != RALPH_LAP_SUCCESS) return status;

    status = validate_cardinality(opts, prob->n, prob->m);
    if (status != RALPH_LAP_SUCCESS) return status;

    status = validate_qualifications(opts, prob->n, prob->m);
    if (status != RALPH_LAP_SUCCESS) return status;

    /* Check which constraints are active */
    int has_priorities = opts && (opts->num_row_priorities > 0 || opts->num_col_priorities > 0);
    int has_qualifications = opts && opts->num_qual_cols > 0;
    int has_cardinality = opts && (opts->min_assignments > 0 || opts->max_assignments > 0);

    /* Apply algorithm-level settings to workspace (thread-safe) */
    if (opts) {
        ws->cfg_epsilon_scaling = opts->epsilon_scaling;
        if (opts->epsilon_factor > 1.0) ws->cfg_epsilon_factor = opts->epsilon_factor;
        ws->cfg_parallel = opts->parallel;
    }

    /* Dispatch based on cost representation and dimensions */
    switch (prob->cost_type) {
        case RALPH_LAP_COST_DENSE: {
            int m = prob->n, n = prob->m;
            const double *cost = prob->dense_cost;
            int need_copy = 0;

            /* Apply explicit forbidden pairs once up front for both square & rectangular */
            if (opts && opts->num_forbidden > 0 && ws) {
                memcpy(ws->work_cost, cost, (size_t)m * (size_t)n * sizeof(double));
                for (int f = 0; f < opts->num_forbidden; f++) {
                    int fi = opts->forbidden_rows[f];
                    int fj = opts->forbidden_cols[f];
                    if (fi >= 0 && fi < m && fj >= 0 && fj < n) {
                        ws->work_cost[(size_t)fi * (size_t)n + (size_t)fj] = RALPH_LAP_INFINITY;
                    }
                }
                cost = ws->work_cost;
                need_copy = 1;
            }

            /* Apply qualifications once up front */
            if (has_qualifications) {
                if (!need_copy) {
                    memcpy(ws->work_cost, cost, (size_t)m * (size_t)n * sizeof(double));
                    need_copy = 1;
                }
                apply_qualifications_dense(m, n, ws->work_cost, opts);
                cost = ws->work_cost;
            }

            /* Determine requested cardinality cap and exact feasible cardinality.
             * Semantics: assign r = min(max_feasible_cardinality, requested_max)
             * valid (finite, non-forbidden, qualified) pairs; return
             * RALPH_LAP_INFEASIBLE if r < min_assignments. */
            int natural_max = (m < n) ? m : n;
            int requested_max = natural_max;
            if (has_cardinality && opts->max_assignments > 0) {
                requested_max = opts->max_assignments;
            }

            int has_infinite = 0;
            for (size_t idx = 0; idx < (size_t)m * (size_t)n; idx++) {
                if (is_infinite(cost[idx])) {
                    has_infinite = 1;
                    break;
                }
            }

            int effective_max = requested_max;
            if (has_infinite) {
                int r_max = lap_max_feasible_cardinality(m, n, cost, requested_max);
                if (r_max < 0) {
                    status = RALPH_LAP_MEMORY_ERROR;
                    break;
                }
                if (has_cardinality && opts->min_assignments > 0 && r_max < opts->min_assignments) {
                    status = RALPH_LAP_INFEASIBLE;
                    break;
                }
                effective_max = r_max;
            }

            /* Zero feasible assignments (and min_assignments == 0): return empty matching */
            if (effective_max == 0) {
                for (int i = 0; i < m; i++) result->row_sol[i] = -1;
                if (result->col_sol) {
                    for (int j = 0; j < n; j++) result->col_sol[j] = -1;
                }
                if (result->u) {
                    for (int i = 0; i < m; i++) result->u[i] = 0.0;
                }
                if (result->v) {
                    for (int j = 0; j < n; j++) result->v[j] = 0.0;
                }
                if (cost_ptr) *cost_ptr = 0.0;
                status = RALPH_LAP_SUCCESS;
                break;
            }

            if (m == n && effective_max == n) {
                /* Square dense LAP with guaranteed perfect finite matching */
                if (has_priorities) {
                    if (!need_copy) {
                        memcpy(ws->work_cost, cost, (size_t)n * (size_t)n * sizeof(double));
                        need_copy = 1;
                    }
                    apply_priorities_dense(
                        m, n, n, n, ws->work_cost,
                        opts->row_priorities, opts->num_row_priorities,
                        opts->col_priorities, opts->num_col_priorities,
                        prob->objective
                    );
                    cost = ws->work_cost;
                }

                /* Handle trivial 1x1 case (guaranteed finite since effective_max == 1) */
                if (n == 1) {
                    result->row_sol[0] = 0;
                    if (result->col_sol) result->col_sol[0] = 0;
                    if (result->u) result->u[0] = cost[0];
                    if (result->v) result->v[0] = 0.0;
                    if (result->costs) result->costs[0] = prob->dense_cost[0];
                    status = RALPH_LAP_SUCCESS;
                } else {
                    if (opts && opts->warm_start && ws) {
                        status = ralph_lap_solve_warm(
                            n, cost, prob->objective,
                            result->row_sol, result->col_sol,
                            result->u, result->v, cost_ptr, ws, 1
                        );
                    } else {
                        status = lap_solve_internal(
                            n, cost, prob->objective,
                            result->row_sol, result->col_sol,
                            result->u, result->v, cost_ptr, ws
                        );
                    }

                    /* Recalculate actual cost using original costs (not transformed) */
                    if (status == RALPH_LAP_SUCCESS && has_priorities && cost_ptr) {
                        double actual = 0;
                        for (int i = 0; i < m; i++) {
                            int j = result->row_sol[i];
                            if (j >= 0 && j < n) {
                                actual += prob->dense_cost[(size_t)i * (size_t)n + (size_t)j];
                            }
                        }
                        *cost_ptr = actual;
                    }
                }
            } else {
                /* Rectangular dense LAP (or partial matching with effective_max < min(m, n)) */
                int cardinality_excess = natural_max - effective_max;

                /* k = max(m, n) + (min(m, n) - effective_max) = m + n - effective_max */
                int k = (m > n) ? m : n;
                k += cardinality_excess;

                /* Check for overflow in k*k allocation */
                if (lap_check_size_overflow(k, sizeof(double)) != 0) {
                    status = RALPH_LAP_MEMORY_ERROR;
                    break;
                }

                double *padded_cost = (double *)calloc((size_t)k * k, sizeof(double));
                int *padded_row_sol = (int *)calloc(k, sizeof(int));

                if (!padded_cost || !padded_row_sol) {
                    free(padded_cost);
                    free(padded_row_sol);
                    status = RALPH_LAP_MEMORY_ERROR;
                } else {
                    /* Fill padded matrix.
                     * In a k x k matrix with k = m + n - effective_max, every
                     * perfect matching satisfies r = effective_max + d where r
                     * is the number of real-to-real edges and d is the number
                     * of dummy-to-dummy edges [i >= m, j >= n]. Forbidding
                     * dummy-to-dummy edges forces d = 0 -> r = effective_max
                     * unconditionally (including negative costs, MAXIMIZE, and
                     * priority penalties with p >= 6). Because effective_max
                     * was capped at lap_max_feasible_cardinality(), a finite
                     * matching of size effective_max is guaranteed to exist. */
                    for (int i = 0; i < k; i++) {
                        for (int j = 0; j < k; j++) {
                            if (i < m && j < n) {
                                padded_cost[(size_t)i * (size_t)k + (size_t)j] =
                                    cost[(size_t)i * (size_t)n + (size_t)j];
                            } else if (i >= m && j >= n) {
                                padded_cost[(size_t)i * (size_t)k + (size_t)j] = RALPH_LAP_INFINITY;
                            } else {
                                padded_cost[(size_t)i * (size_t)k + (size_t)j] = 0.0;
                            }
                        }
                    }

                    /* Apply priorities to padded matrix */
                    if (has_priorities) {
                        apply_priorities_dense(
                            m, n, k, effective_max, padded_cost,
                            opts->row_priorities, opts->num_row_priorities,
                            opts->col_priorities, opts->num_col_priorities,
                            prob->objective
                        );
                    }

                    /* Create temp workspace for padded problem */
                    RalphLapWorkspace *temp_ws = ralph_lap_workspace_create(k);
                    if (!temp_ws) {
                        free(padded_cost);
                        free(padded_row_sol);
                        status = RALPH_LAP_MEMORY_ERROR;
                    } else {
                        status = lap_solve_internal(k, padded_cost, prob->objective,
                                                    padded_row_sol, NULL, NULL, NULL,
                                                    cost_ptr, temp_ws);

                        if (status == RALPH_LAP_SUCCESS) {
                            /* Extract results for original dimensions */
                            for (int i = 0; i < m; i++) {
                                int j = padded_row_sol[i];
                                result->row_sol[i] = (j < n) ? j : -1;
                            }
                            if (result->col_sol) {
                                for (int j = 0; j < n; j++) result->col_sol[j] = -1;
                                for (int i = 0; i < m; i++) {
                                    int j = result->row_sol[i];
                                    if (j >= 0) result->col_sol[j] = i;
                                }
                            }
                            /* Recalculate actual cost (excluding dummies) */
                            if (cost_ptr) {
                                double actual = 0;
                                for (int i = 0; i < m; i++) {
                                    int j = result->row_sol[i];
                                    if (j >= 0) actual += prob->dense_cost[(size_t)i * (size_t)n + (size_t)j];
                                }
                                *cost_ptr = actual;
                            }
                        }

                        ralph_lap_workspace_free(temp_ws);
                        free(padded_cost);
                        free(padded_row_sol);
                    }
                }
            }
            break;
        }

        case RALPH_LAP_COST_SPARSE:
            /* Sparse LAP - call the sparse solver */
            /* Note: Qualifications and cardinality bounds not supported for sparse */
            if (has_qualifications || has_cardinality) {
                /* These require dense representation; could convert but not implemented */
                status = RALPH_LAP_INVALID_INPUT;
                break;
            }
            /* Note: ralph_lap_solve_sparse returns col_sol but not u/v */
            if (has_priorities) {
                /* Copy sparse values and apply priorities */
                /* Check for integer overflow before allocation */
                /* nnz is int: comparing it against a size_t converts it,
                 * so a negative value would wrap to something enormous and
                 * trip this guard by accident rather than by intent. Rejected
                 * explicitly instead, which is also what silences the
                 * sign-compare warning the wasm build surfaced. */
                if (prob->sparse.nnz < 0 ||
                    (size_t)prob->sparse.nnz > SIZE_MAX / sizeof(double)) {
                    status = RALPH_LAP_MEMORY_ERROR;
                    break;
                }
                double *mod_values = (double *)malloc(prob->sparse.nnz * sizeof(double));
                if (!mod_values) {
                    status = RALPH_LAP_MEMORY_ERROR;
                } else {
                    memcpy(mod_values, prob->sparse.values, prob->sparse.nnz * sizeof(double));
                    apply_priorities_sparse(
                        prob->n, prob->sparse.nnz,
                        prob->sparse.row_ptr, prob->sparse.col_idx, mod_values,
                        opts->row_priorities, opts->num_row_priorities,
                        opts->col_priorities, opts->num_col_priorities,
                        prob->objective
                    );
                    status = ralph_lap_solve_sparse(
                        prob->n, prob->sparse.nnz,
                        prob->sparse.row_ptr, prob->sparse.col_idx, mod_values,
                        prob->objective, result->row_sol, result->col_sol, cost_ptr
                    );
                    /* Recalculate actual cost using original values */
                    if (status == RALPH_LAP_SUCCESS && cost_ptr) {
                        double actual = 0;
                        for (int i = 0; i < prob->n; i++) {
                            int j = result->row_sol[i];
                            /* Find original cost for (i, j) in sparse format */
                            for (int kk = prob->sparse.row_ptr[i]; kk < prob->sparse.row_ptr[i + 1]; kk++) {
                                if (prob->sparse.col_idx[kk] == j) {
                                    actual += prob->sparse.values[kk];
                                    break;
                                }
                            }
                        }
                        *cost_ptr = actual;
                    }
                    free(mod_values);
                }
            } else {
                status = ralph_lap_solve_sparse(
                    prob->n, prob->sparse.nnz,
                    prob->sparse.row_ptr, prob->sparse.col_idx, prob->sparse.values,
                    prob->objective, result->row_sol, result->col_sol, cost_ptr
                );
            }
            /* u/v dual variables not available from sparse solver */
            break;

        case RALPH_LAP_COST_CALLBACK:
            /* Callback-based LAP - call internal directly */
            /* Note: Qualifications and cardinality bounds not supported for callbacks */
            if (has_qualifications || has_cardinality) {
                status = RALPH_LAP_INVALID_INPUT;
                break;
            }
            if (prob->n == 1) {
                result->row_sol[0] = 0;
                if (result->col_sol) result->col_sol[0] = 0;
                double c = prob->callback.fn(0, 0, prob->callback.user_data);
                if (result->u) result->u[0] = c;
                if (result->v) result->v[0] = 0.0;
                if (result->costs) result->costs[0] = c;
                status = RALPH_LAP_SUCCESS;
            } else {
                status = lap_solve_callback_internal(
                    prob->n, prob->callback.fn, prob->callback.user_data,
                    prob->objective, result->row_sol, result->col_sol,
                    result->u, result->v, cost_ptr, ws
                );
            }
            break;

        default:
            status = RALPH_LAP_INVALID_INPUT;
            break;
    }

    if (status == RALPH_LAP_SUCCESS) {
        result->num_found = 1;
    }

    return status;
}

/*
 * Internal: solve k-best LAP with unified problem/options.
 * Supports rectangular m×n problems by padding to square.
 */
static RalphLapStatus lap_solve_k_best_unified(
    const RalphLapProblem *prob,
    const RalphLapOptions *opts,
    RalphLapResult *result,
    RalphLapWorkspace *ws
) {
    /* opts->k is read unguarded further down while the same function tests
     * `opts && opts->num_forbidden`. k-best has no meaning without opts, so
     * the entry is the right place to settle it. */
    if (!prob || !opts || !result) return RALPH_LAP_INVALID_INPUT;
    int m = prob->n;  /* rows (workers) */
    int n = prob->m;  /* cols (jobs) */
    int is_rect = (m != n);

    /* For rectangular k-best, need m <= n */
    if (m > n) {
        return RALPH_LAP_INVALID_INPUT;
    }

    /* For rectangular, we'll pad to n×n */
    int k = n;  /* Padded dimension (same as n since m <= n) */

    const double *cost = NULL;
    double *converted_cost = NULL;
    double *padded_cost = NULL;
    RalphLapStatus status;

    switch (prob->cost_type) {
        case RALPH_LAP_COST_DENSE:
            cost = prob->dense_cost;
            break;

        case RALPH_LAP_COST_SPARSE:
            /* Convert sparse to dense for k-best */
            converted_cost = (double *)calloc((size_t)m * n, sizeof(double));
            if (!converted_cost) return RALPH_LAP_MEMORY_ERROR;

            /* Initialize all to infinity */
            for (int i = 0; i < m * n; i++) {
                converted_cost[i] = RALPH_LAP_INFINITY;
            }
            /* Fill in sparse values */
            for (int i = 0; i < m; i++) {
                for (int idx = prob->sparse.row_ptr[i]; idx < prob->sparse.row_ptr[i + 1]; idx++) {
                    int j = prob->sparse.col_idx[idx];
                    if (j >= 0 && j < n) {
                        converted_cost[i * n + j] = prob->sparse.values[idx];
                    }
                }
            }
            cost = converted_cost;
            break;

        case RALPH_LAP_COST_CALLBACK:
            /* Convert callback to dense for k-best */
            converted_cost = (double *)calloc((size_t)m * n, sizeof(double));
            if (!converted_cost) return RALPH_LAP_MEMORY_ERROR;

            for (int i = 0; i < m; i++) {
                for (int j = 0; j < n; j++) {
                    converted_cost[i * n + j] = prob->callback.fn(i, j, prob->callback.user_data);
                }
            }
            cost = converted_cost;
            break;

        default:
            return RALPH_LAP_INVALID_INPUT;
    }

    /* For rectangular, pad to square k×k */
    const double *final_cost = cost;
    if (is_rect) {
        /* Check for overflow in k*k allocation */
        if (lap_check_size_overflow(k, sizeof(double)) != 0) {
            free(converted_cost);
            return RALPH_LAP_MEMORY_ERROR;
        }
        padded_cost = (double *)calloc((size_t)k * k, sizeof(double));
        if (!padded_cost) {
            free(converted_cost);
            return RALPH_LAP_MEMORY_ERROR;
        }

        /* Fill padded matrix */
        for (int i = 0; i < k; i++) {
            for (int j = 0; j < k; j++) {
                if (i < m) {
                    /* Real row - copy cost or zero for dummy cols */
                    padded_cost[i * k + j] = cost[i * n + j];  /* j < n since k = n */
                } else {
                    /* Dummy row - zero cost */
                    padded_cost[i * k + j] = 0.0;
                }
            }
        }
        final_cost = padded_cost;

        /* Apply forbidden to padded cost */
        if (opts->num_forbidden > 0) {
            for (int f = 0; f < opts->num_forbidden; f++) {
                int i = opts->forbidden_rows[f];
                int j = opts->forbidden_cols[f];
                if (i >= 0 && i < m && j >= 0 && j < n) {
                    padded_cost[i * k + j] = RALPH_LAP_INFINITY;
                }
            }
        }
    } else {
        /* Square - apply forbidden as before */
        if (opts->num_forbidden > 0) {
            if (ws && ws->work_cost) {
                memcpy(ws->work_cost, cost, n * n * sizeof(double));
                for (int f = 0; f < opts->num_forbidden; f++) {
                    int i = opts->forbidden_rows[f];
                    int j = opts->forbidden_cols[f];
                    if (i >= 0 && i < n && j >= 0 && j < n) {
                        ws->work_cost[i * n + j] = RALPH_LAP_INFINITY;
                    }
                }
                final_cost = ws->work_cost;
            } else if (converted_cost) {
                for (int f = 0; f < opts->num_forbidden; f++) {
                    int i = opts->forbidden_rows[f];
                    int j = opts->forbidden_cols[f];
                    if (i >= 0 && i < n && j >= 0 && j < n) {
                        converted_cost[i * n + j] = RALPH_LAP_INFINITY;
                    }
                }
            }
        }
    }

    /* For rectangular, we need temporary storage for padded solutions */
    int *padded_solutions = NULL;
    double *padded_costs = NULL;
    int num_found_padded = 0;

    if (is_rect) {
        /* Allocate for padded k×k solutions - may find fewer valid solutions */
        int max_solutions = opts->k * 2;  /* Over-allocate to find enough valid ones */
        padded_solutions = (int *)calloc((size_t)max_solutions * k, sizeof(int));
        padded_costs = (double *)calloc(max_solutions, sizeof(double));
        if (!padded_solutions || !padded_costs) {
            free(padded_solutions);
            free(padded_costs);
            free(padded_cost);
            free(converted_cost);
            return RALPH_LAP_MEMORY_ERROR;
        }

        /* Solve k-best on padded problem, requesting more solutions */
        status = lap_solve_k_best_internal(
            k, final_cost, prob->objective, max_solutions,
            padded_solutions, padded_costs, &num_found_padded, ws
        );

        if (status == RALPH_LAP_SUCCESS) {
            /* Filter to valid solutions where all real rows map to real cols */
            int valid_count = 0;
            for (int s = 0; s < num_found_padded && valid_count < opts->k; s++) {
                int *sol = &padded_solutions[s * k];
                int valid = 1;

                /* Check if all real rows (0 to m-1) are assigned to real cols (0 to n-1) */
                for (int i = 0; i < m; i++) {
                    if (sol[i] < 0 || sol[i] >= n) {
                        /* This shouldn't happen since we have m <= n real cols */
                        valid = 0;
                        break;
                    }
                }

                if (valid) {
                    /* Copy valid solution (only first m assignments) */
                    for (int i = 0; i < m; i++) {
                        result->row_sol[valid_count * m + i] = sol[i];
                    }
                    /* Recompute cost using original (non-padded) costs */
                    double real_cost = 0;
                    for (int i = 0; i < m; i++) {
                        real_cost += cost[i * n + sol[i]];
                    }
                    result->costs[valid_count] = real_cost;
                    valid_count++;
                }
            }
            result->num_found = valid_count;

            if (valid_count == 0) {
                status = RALPH_LAP_INFEASIBLE;
            }
        }

        free(padded_solutions);
        free(padded_costs);
    } else {
        /* Square - call internal k-best directly */
        status = lap_solve_k_best_internal(
            n, final_cost, prob->objective, opts->k,
            result->row_sol, result->costs, &result->num_found, ws
        );
    }

    free(padded_cost);
    free(converted_cost);
    return status;
}

/*
 * Bottleneck LAP (minimax assignment)
 *
 * Finds assignment minimizing the maximum cost (or maximizing the minimum cost).
 * Uses binary search on sorted costs to find the optimal threshold.
 */

/* Comparison function for qsort */
static int compare_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db) return -1;
    if (da > db) return 1;
    return 0;
}

/*
 * Check if a perfect matching exists using only edges with cost within threshold.
 * Uses a modified LAP solve with costs set to infinity outside threshold.
 * Supports rectangular m×n problems by padding to square.
 */
static int bottleneck_matching_exists_rect(
    int m,                      /* rows (workers) */
    int n,                      /* cols (jobs) */
    const double *cost,         /* m×n cost matrix */
    RalphLapObjective objective,
    double threshold,
    int *row_sol,               /* output: m assignments */
    RalphLapWorkspace *ws
) {
    int k = (m > n) ? m : n;    /* Padded dimension */

    /* Create padded modified cost matrix in workspace */
    double *work_cost = ws->work_cost;

    /* Fill padded k×k matrix */
    for (int i = 0; i < k; i++) {
        for (int j = 0; j < k; j++) {
            if (i < m && j < n) {
                /* Real edge - apply threshold filter */
                double c = cost[i * n + j];
                if (objective == RALPH_LAP_MINIMIZE) {
                    /* Minimax: keep edges with cost <= threshold */
                    work_cost[i * k + j] = (c <= threshold + 1e-9) ? c : RALPH_LAP_INFINITY;
                } else {
                    /* Maximin: keep edges with cost >= threshold */
                    work_cost[i * k + j] = (c >= threshold - 1e-9) ? -c : RALPH_LAP_INFINITY;
                }
            } else {
                /* Dummy edge - zero cost (always allowed) */
                work_cost[i * k + j] = 0.0;
            }
        }
    }

    /* Try to find a matching on padded square */
    int *padded_sol = (int *)calloc(k, sizeof(int));
    if (!padded_sol) return 0;

    double total;
    RalphLapStatus status = lap_solve_internal(k, work_cost, RALPH_LAP_MINIMIZE,
                                                padded_sol, NULL, NULL, NULL, &total, ws);

    if (status != RALPH_LAP_SUCCESS) {
        free(padded_sol);
        return 0;
    }

    /* Check if real rows are matched to real columns with valid costs */
    int valid = 1;
    for (int i = 0; i < m; i++) {
        int j = padded_sol[i];
        if (j < 0 || j >= n) {
            /* Real row assigned to dummy column - no valid matching */
            valid = 0;
            break;
        }
        if (work_cost[i * k + j] >= RALPH_LAP_INFINITY * 0.5) {
            /* Edge was forbidden by threshold */
            valid = 0;
            break;
        }
        row_sol[i] = j;
    }

    free(padded_sol);
    return valid;
}

static RalphLapStatus lap_solve_bottleneck_unified(
    const RalphLapProblem *prob,
    const RalphLapOptions *opts,
    RalphLapResult *result,
    RalphLapWorkspace *ws
) {
    /* Currently only supports dense problems */
    if (prob->cost_type != RALPH_LAP_COST_DENSE) {
        return RALPH_LAP_INVALID_INPUT;
    }

    int m = prob->n;  /* rows (workers) */
    int n = prob->m;  /* cols (jobs) */
    const double *cost = prob->dense_cost;

    /* For bottleneck, need m <= n (more jobs than workers, or equal) */
    if (m > n) {
        return RALPH_LAP_INVALID_INPUT;
    }

    /* Apply forbidden if needed - for rectangular, copy to work_cost */
    if (opts && opts->num_forbidden > 0) {
        if (m == n) {
            cost = apply_forbidden_dense(prob, opts, ws);
        } else {
            /* Rectangular: manually apply forbidden to work area */
            memcpy(ws->work_cost, cost, m * n * sizeof(double));
            for (int f = 0; f < opts->num_forbidden; f++) {
                int i = opts->forbidden_rows[f];
                int j = opts->forbidden_cols[f];
                if (i >= 0 && i < m && j >= 0 && j < n) {
                    ws->work_cost[i * n + j] = RALPH_LAP_INFINITY;
                }
            }
            cost = ws->work_cost;
        }
    }

    /* Collect all finite costs from m×n matrix */
    double *sorted_costs = (double *)calloc((size_t)m * n, sizeof(double));
    if (!sorted_costs) return RALPH_LAP_MEMORY_ERROR;

    int num_costs = 0;
    for (int i = 0; i < m * n; i++) {
        if (cost[i] < RALPH_LAP_INFINITY * 0.5) {
            sorted_costs[num_costs++] = cost[i];
        }
    }

    if (num_costs == 0) {
        free(sorted_costs);
        return RALPH_LAP_INFEASIBLE;
    }

    /* Sort costs */
    qsort(sorted_costs, num_costs, sizeof(double), compare_double);

    /* Remove duplicates for efficiency */
    int unique_count = 1;
    for (int i = 1; i < num_costs; i++) {
        if (sorted_costs[i] > sorted_costs[unique_count - 1] + 1e-9) {
            sorted_costs[unique_count++] = sorted_costs[i];
        }
    }
    num_costs = unique_count;

    /* Binary search for optimal threshold */
    int left = 0, right = num_costs - 1;
    int best_idx = -1;

    /* For maximin: search in reverse (find maximum threshold with valid matching) */
    if (prob->objective == RALPH_LAP_MAXIMIZE) {
        /* First check if any matching exists at highest threshold */
        if (!bottleneck_matching_exists_rect(m, n, cost, prob->objective,
                                        sorted_costs[0], result->row_sol, ws)) {
            free(sorted_costs);
            return RALPH_LAP_INFEASIBLE;
        }

        while (left <= right) {
            int mid = left + (right - left) / 2;
            double threshold = sorted_costs[num_costs - 1 - mid];  /* Search from max down */

            if (bottleneck_matching_exists_rect(m, n, cost, prob->objective,
                                           threshold, result->row_sol, ws)) {
                best_idx = num_costs - 1 - mid;
                left = mid + 1;  /* Try higher minimum */
            } else {
                right = mid - 1;
            }
        }
    } else {
        /* Minimax: find minimum threshold with valid matching */
        while (left <= right) {
            int mid = left + (right - left) / 2;
            double threshold = sorted_costs[mid];

            if (bottleneck_matching_exists_rect(m, n, cost, prob->objective,
                                           threshold, result->row_sol, ws)) {
                best_idx = mid;
                right = mid - 1;  /* Try lower maximum */
            } else {
                left = mid + 1;
            }
        }
    }

    free(sorted_costs);

    if (best_idx < 0) {
        return RALPH_LAP_INFEASIBLE;
    }

    /* Compute bottleneck cost (max/min of assignment) - only real rows */
    if (result->costs) {
        double bottleneck = (prob->objective == RALPH_LAP_MAXIMIZE) ? RALPH_LAP_INFINITY : 0;
        for (int i = 0; i < m; i++) {
            int j = result->row_sol[i];
            double c = cost[i * n + j];
            if (prob->objective == RALPH_LAP_MAXIMIZE) {
                if (c < bottleneck) bottleneck = c;
            } else {
                if (c > bottleneck) bottleneck = c;
            }
        }
        result->costs[0] = bottleneck;
    }

    /* Fill col_sol if requested */
    if (result->col_sol) {
        for (int j = 0; j < n; j++) result->col_sol[j] = -1;
        for (int i = 0; i < m; i++) {
            int j = result->row_sol[i];
            if (j >= 0 && j < n) result->col_sol[j] = i;
        }
    }

    result->num_found = 1;
    return RALPH_LAP_SUCCESS;
}

/*
 * Unified LAP solve function - main entry point.
 */
RalphLapStatus ralph_lap_solve_ex(
    const RalphLapProblem *problem,
    const RalphLapOptions *options,
    RalphLapResult *result,
    RalphLapWorkspace *workspace
) {
    /* Validate inputs */
    if (!problem || !result) {
        return RALPH_LAP_INVALID_INPUT;
    }

    if (problem->n <= 0 || problem->m <= 0) {
        return RALPH_LAP_INVALID_INPUT;
    }

    if (!result->row_sol) {
        return RALPH_LAP_INVALID_INPUT;
    }

    /* Validate cost representation */
    switch (problem->cost_type) {
        case RALPH_LAP_COST_DENSE:
            if (!problem->dense_cost) return RALPH_LAP_INVALID_INPUT;
            break;
        case RALPH_LAP_COST_SPARSE:
            if (!problem->sparse.row_ptr || !problem->sparse.col_idx ||
                !problem->sparse.values) return RALPH_LAP_INVALID_INPUT;
            break;
        case RALPH_LAP_COST_CALLBACK:
            if (!problem->callback.fn) return RALPH_LAP_INVALID_INPUT;
            break;
        default:
            return RALPH_LAP_INVALID_INPUT;
    }

    /* Use default options if not provided */
    RalphLapOptions default_opts = RALPH_LAP_OPTIONS_DEFAULT;
    const RalphLapOptions *opts = options ? options : &default_opts;

    /* Handle workspace */
    RalphLapWorkspace *ws = workspace;
    int ws_allocated = 0;

    int max_dim = (problem->n > problem->m) ? problem->n : problem->m;

    if (!ws) {
        /* Always need workspace for unified API (internal solver requires it) */
        ws = ralph_lap_workspace_create(max_dim);
        if (!ws) return RALPH_LAP_MEMORY_ERROR;
        ws_allocated = 1;
    }

    if (ws && max_dim > ws->max_n) {
        if (ws_allocated) ralph_lap_workspace_free(ws);
        return RALPH_LAP_INVALID_INPUT;
    }

    /* Initialize result */
    result->status = RALPH_LAP_SUCCESS;
    result->num_found = 0;

    /* Dispatch based on algorithm */
    RalphLapStatus status;

    switch (opts->algorithm) {
        case RALPH_LAP_ALG_K_BEST:
            if (opts->k <= 0) {
                status = RALPH_LAP_INVALID_INPUT;
            } else if (opts->k == 1) {
                /* k=1 is just standard solve */
                status = lap_solve_standard_unified(problem, opts, result, ws);
            } else {
                status = lap_solve_k_best_unified(problem, opts, result, ws);
            }
            break;

        case RALPH_LAP_ALG_BOTTLENECK:
            status = lap_solve_bottleneck_unified(problem, opts, result, ws);
            break;

        case RALPH_LAP_ALG_STANDARD:
        default:
            status = lap_solve_standard_unified(problem, opts, result, ws);
            break;
    }

    result->status = status;

    if (ws_allocated) {
        ralph_lap_workspace_free(ws);
    }

    return status;
}
