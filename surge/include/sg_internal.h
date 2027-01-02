#ifndef SURGE_SG_INTERNAL_H
#define SURGE_SG_INTERNAL_H

#include "surge.h"

#include <math.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "arbor.h"
#include "sh_arena.h"
#include "sh_dist.h"
#include "sh_heap.h"
#include "sh_stepfunc.h"
#include "../src/sg_time_budget.h"
#include "../src/sg_neighbor.h"
#include "../src/sg_profile_matrix.h"
#include "../src/sg_axle.h"

/* Construction method enum for pluggable heuristics */
typedef enum {
    SG_CONSTRUCT_REGRET3       = 0,  /* Existing: regret-3 fill */
    SG_CONSTRUCT_TW_SORTED     = 1,  /* Existing: TW-sorted greedy */
    SG_CONSTRUCT_SOLOMON_I1    = 2,  /* Existing: Solomon I1 sequential */
    SG_CONSTRUCT_SWEEP_CFRS    = 3,  /* Angular sweep cluster-first */
    SG_CONSTRUCT_KMEANS_TW     = 4,  /* K-means with TW dimension */
    SG_CONSTRUCT_COUNT         = 5   /* Sentinel / "try all" default */
} SGConstructMethod;

/* Segment summary for concatenation-based feasibility checks (Vidal 2012).
   Two adjacent segments can be concatenated in O(1) to form the summary for
   the combined sequence.  Phase 1 uses only the per-dimension capacity arrays
   stored externally in SGRouteSolution; the timing fields here will be used
   in Phase 2 (timing concatenation). */
typedef struct {
    /* Timing (Phase 2) */
    double duration;
    double distance;
    double time_warp;
    double earliest_start;
    double latest_start;
    double wait_time;

    /* Work/Break */
    double work_at_start;
    double work_at_end;
    double total_work;

    /* Boundary info */
    uint32_t first_request_id;
    uint32_t last_request_id;
    uint32_t first_location_id;
    uint32_t last_location_id;
    uint32_t stop_count;

    /* Multi-trip */
    uint8_t has_trip_boundary;
} SGSegSummary;

/* Constants */
#define SG_UNASSIGNED_PENALTY 10000.0
#define SG_WORST_RANDOMNESS 4.0
#define SG_SHAW_RANDOMNESS 4.0
#define SG_ROUTE_CLUSTER_RANDOMNESS 2.5
#define SG_TIME_CLUSTER_RANDOMNESS 2.0
#define SG_PD_SHAW_RANDOMNESS 3.0
#define SG_ROUTE_SHAW_RANDOMNESS 4.0
#define SG_OPERATOR_SEED_XOR 0x9E3779B97F4A7C15ULL
#define SG_DEMAND_TOLERANCE 1e-9
#define SG_NOISE_REGRET_SCALE 0.1
#define SG_CONSTRUCT_REGRET_K 3
#define SG_CONSTRUCT_DISTANCE_SECONDS 1800.0
#define SG_CONSTRUCT_FALLBACK_SECONDS 600.0
#define SG_ROUTE_OBJECTIVE_VEHICLE_WEIGHT 1000000.0
#define SG_ROUTE_OBJECTIVE_UNASSIGNED_WEIGHT 1000000000.0
#define SG_DEPOT_CAPACITY_PENALTY 50000.0
#define SG_ROUTE_MAX_REGRET_K 4
#define SG_ROUTE_MAX_INTENSIFY_PASSES 8
#define SG_ROUTE_MAX_INTENSIFY_PASSES_LARGE 6
#define SG_EJECTION_MAX_DEPTH 5
#define SG_EJECTION_BUDGET 50000
#define SG_EJECTION_BUDGET_CAP 500000
#define SG_EJECTION_REPAIR_BUDGET 5000
#define SG_EJECTION_MAX_CONSECUTIVE_FAILS 3
#define SG_STRING_L_MAX 10
#define SG_NO_VEHICLE UINT32_MAX

/* Instance feature thresholds (calibrate from Solomon-100 via --features) */
#define SG_CLUSTER_THRESHOLD   0.60  /* spatial_cv < this → clustered */
#define SG_TIGHT_TW_THRESHOLD  0.15  /* tw_tightness < this → tight TW */

/* Instance features for adaptive construction */
typedef struct {
    double tw_tightness;       /* avg(tw_width) / planning_horizon; <0.15 = tight */
    double spatial_cv;         /* coeff of variation of request distances from centroid */
    uint8_t is_clustered;      /* 1 if spatial_cv < SG_CLUSTER_THRESHOLD */
    uint8_t is_tight_tw;       /* 1 if tw_tightness < SG_TIGHT_TW_THRESHOLD */
} SGInstanceFeatures;

/* Penalty manager: constraint types for infeasible-space exploration */
typedef enum {
    SG_PENALTY_TIME_WARP,        /* TW violation: service past tw_late */
    SG_PENALTY_CAPACITY,         /* load exceeds vehicle capacity */
    SG_PENALTY_DURATION,         /* route duration exceeds max_duration */
    SG_PENALTY_RIDE_TIME,        /* PD ride time exceeds max_ride_time */
    SG_PENALTY_DISTANCE,         /* route distance exceeds max_distance */
    SG_PENALTY_TOTAL_WORK,       /* cumulative work exceeds max_total_work */
    SG_PENALTY_COUNT             /* sentinel — number of constraint types */
} SGPenaltyType;

typedef struct SGPenaltyManager SGPenaltyManager;

struct SGPenaltyManager {
    double weight[SG_PENALTY_COUNT];  /* current penalty weight per constraint */
    uint8_t enabled;                  /* 1 = infeasible search active */

    /* Strategy callbacks */
    void (*update)(SGPenaltyManager *mgr);     /* called at segment boundary */
    void (*record)(SGPenaltyManager *mgr,      /* called per evaluated solution */
                   const double violations[SG_PENALTY_COUNT]);
    void (*reset)(SGPenaltyManager *mgr);      /* reset counters between phases */

    /* Strategy-specific state (opaque to core solver) */
    void *state;
};

/* Internal types */
typedef struct {
    uint32_t total_requests;
    uint32_t num_assigned;
    uint32_t num_unassigned;

    uint32_t *assigned_ids;
    uint32_t *unassigned_ids;
    uint8_t *assigned_flags;
} SGBootstrapSolution;

/* Cached insertion evaluation for a single request (used by heap repair) */
typedef struct {
    double regret;
    double first_score;
    uint32_t vehicle_id;
    uint32_t pos;
    uint32_t pickup_pos;
    uint32_t delivery_pos;
    double route_distance;
} SGRegretEntry;

/* Move evaluation cache: caches per-(request, vehicle) insertion cost.
   Invalidated via generation counters in SGRouteSolution and penalty_gen. */
typedef struct {
    uint64_t generation;        /* sol->route_generation[v] at eval time */
    uint64_t penalty_gen;       /* cache->penalty_gen at eval time */
    double   score;             /* best insertion cost delta */
    double   route_distance;    /* new route distance if inserted */
    uint32_t pos;               /* best insertion position (delivery-only) */
    uint32_t pickup_pos;        /* best pickup position (PD) */
    uint32_t delivery_pos;      /* best delivery position (PD) */
    uint8_t  feasible;          /* 1 = at least one feasible position */
} SGInsertionCacheEntry;

typedef struct {
    SGInsertionCacheEntry *entries;  /* [num_requests * max_vehicles] flat 2D */
    uint32_t num_requests;
    uint32_t max_vehicles;
    uint64_t penalty_gen;           /* incremented when penalty weights change */
    uint64_t hits, misses;          /* per-fill counters */
    uint64_t total_hits, total_misses; /* cumulative */
} SGInsertionCache;

typedef struct {
    uint32_t request_id;
    uint32_t task_id;
    uint8_t is_pickup;
    /* Cached timing (populated by sg_route_update_timing) */
    double arrival;        /* time cursor on arrival (after travel from prev) */
    double service_start;  /* max(arrival, tw_early) */
    double depart;         /* service_start + service_seconds */
    double latest_start;   /* latest feasible service start (backward pass) */
    double forward_slack;  /* latest_start - service_start */
    double work_since_break;  /* accumulated work since last break, at departure */
    /* Multi-trip */
    uint8_t trip_start;            /* 1 = vehicle returned to depot before this stop (new trip) */
    double  trip_depot_return;     /* Time vehicle arrived back at depot (only valid when trip_start=1) */
    double  trip_depot_depart;     /* Time vehicle departed depot for this trip (only valid when trip_start=1) */
} SGRouteStop;

typedef struct {
    uint32_t after_stop_index;  /* UINT32_MAX = before first stop */
    double start_time;
    double duration;
} SGRouteBreak;

typedef struct {
    /* sg_route_stop_sequence_feasible */
    double *timing;            /* 5 * stop_cap: service_start|depart|latest_start|forward_slack|seq_arrival */
    double *load_profile;      /* (stop_cap + 1) * dim_count, NULL if dim_count==0 */
    double *dim_scratch;       /* 2 * dim_count: [min_prefix|max_prefix], NULL if dim_count==0 */
    double *pickup_depart;     /* num_requests */
    uint8_t *pickup_seen;      /* num_requests */
    /* sg_route_sequence_feasible_distance */
    SGRouteStop *feas_stops;   /* stop_cap */
    /* Candidate route for the flexible-departure insertion check; NULL when
       no vehicle has a flexible departure */
    SGRouteStop *flex_stops;   /* stop_cap */
    /* Intra-route education (sg_educate_2opt_intra, sg_educate_or_opt_intra) */
    SGRouteStop *educate_cand;  /* stop_cap */
    SGRouteStop *educate_final; /* stop_cap */
    /* Local search (2opt*, cross-exchange, or-opt) */
    uint32_t *candidate_a;     /* route_stride */
    uint32_t *candidate_b;     /* route_stride */
    /* sg_route_candidate_compat_ok */
    uint32_t *exclusion_counts; /* num_exclusion_groups, NULL if 0 */
    /* Compartment load tracking (allocated when has_compartments) */
    double *compartment_load;       /* [SG_MAX_COMPARTMENTS_PER_VEHICLE * dim_count] */
    double *compartment_min_prefix; /* [SG_MAX_COMPARTMENTS_PER_VEHICLE * dim_count] */
    double *compartment_max_prefix; /* [SG_MAX_COMPARTMENTS_PER_VEHICLE * dim_count] */
    double *cost_scale_buf;     /* [num_vehicles] for sg_compute_cost_scale */
    SHHeap *repair_heap;        /* 4-ary min-heap for lazy heap repair */
    SGRegretEntry *regret_cache; /* [num_requests] indexed by request_id */
    SGInsertionCache *insertion_cache;  /* NULL = disabled */
    uint32_t stop_capacity;     /* = num_requests * 2 */
    SHArena *arena;
} SGScratchBuffers;

typedef struct {
    SGBootstrapSolution base;
    SHArena *arena;  /* NULL = legacy malloc, non-NULL = all arrays allocated from this arena */

    uint32_t num_vehicles;
    uint32_t route_stride;
    uint32_t stop_stride;
    uint32_t vehicles_used;
    double total_distance;

    uint32_t *route_lengths;
    uint32_t *route_requests;
    uint32_t *route_stop_lengths;
    SGRouteStop *route_stops;
    uint32_t *route_stop_prev;
    uint32_t *route_stop_next;
    uint32_t *request_vehicle;
    uint32_t *request_pos;
    uint32_t *request_pickup_stop_pos;
    uint32_t *request_delivery_stop_pos;
    double *route_distance;
    double *route_duration;
    double *route_waiting;
    double *route_overtime;
    double *route_tw_penalty;
    double *route_stop_load;   /* [vehicle * stop_stride * dim_count + stop * dim_count + d] */
    double *route_depot_depart;   /* [num_vehicles] — departure time from start depot */
    double *route_depot_return;   /* [num_vehicles] — return time at end depot (0.0 for open-end/empty) */
    uint64_t *route_commodities;       /* [num_vehicles] bitset of commodity IDs on route */
    uint32_t *route_exclusion_counts;  /* [num_vehicles * num_exclusion_groups] count per group per route */

    /* Break policy metrics */
    double *route_break_time;       /* [num_vehicles] total break time on route */
    uint32_t *route_break_count;    /* [num_vehicles] number of breaks on route */
    double *route_total_work;       /* [num_vehicles] total work time on route */
    SGRouteBreak *route_breaks;     /* [num_vehicles * break_stride] break position records */
    uint32_t break_stride;          /* = stop_stride (safe upper bound) */

    /* Multi-trip */
    uint32_t *route_trip_count;          /* [num_vehicles] */
    uint8_t  *route_request_trip_start;  /* [num_vehicles * route_stride] — parallels route_requests */
    /* Reporting cache for flexible departure, built on the first
       sg_solution_get_route_stop call: [vehicle * stop_stride + stop] = waiting
       absorbed before that stop. Separately allocated, never copied, freed by
       sg_route_solution_reset, so it lives exactly as long as these stops. */
    double   *report_flex_waited;

    /* Infeasible-space exploration: constraint violations */
    double violations[SG_PENALTY_COUNT];            /* per-type totals across all routes */
    double *route_violations;                        /* [num_vehicles * SG_PENALTY_COUNT] per-route */

    /* Concatenation-based capacity segment summaries (Phase 1).
       Per-dimension prefix/suffix arrays for O(1) capacity feasibility checks.
       Layout: [vehicle * (stop_stride+1) * dim_count + stop * dim_count + d].
       Reset at trip boundaries for multi-trip vehicles. */
    double *route_seg_cap_prefix_delta;
    double *route_seg_cap_prefix_min;
    double *route_seg_cap_prefix_max;
    double *route_seg_cap_suffix_delta;
    double *route_seg_cap_suffix_min;
    double *route_seg_cap_suffix_max;

    /* Timing segment summaries (Phase 2).
       Prefix/suffix SGSegSummary arrays for O(1) timing/distance evaluation.
       Layout: [vehicle * (stop_stride+1) + stop].
       Not built for vehicles with break policies or multi-trip. */
    SGSegSummary *route_seg_prefix;
    SGSegSummary *route_seg_suffix;

    /* Move evaluation cache: monotonic counter per vehicle, bumped on any route mutation.
       Driven by a context-wide monotonic clock (route_gen_clock -> &ctx->next_route_gen)
       so sibling ALNS candidates and alternate construction solutions never collide on
       the same generation ID. Init via ++clock so cache entries at 0 always miss. */
    uint64_t *route_generation;  /* [num_vehicles] */
    uint64_t *route_gen_clock;   /* non-owning pointer to &ctx->next_route_gen; NULL if standalone */
} SGRouteSolution;

/*
 * Solver-owned bounded pool of reusable SGRouteSolution arenas.
 *
 * Ownership & lifetime invariants:
 *   1. Exclusive ownership: an SGRouteSolution enters the pool ONLY via
 *      sg_route_solution_free(sol, ctx) or sg_route_restore_from_backup_ctx(),
 *      after the caller relinquishes all live references. Under ASan, idle
 *      pooled arena buffers are poisoned so stale-pointer access traps.
 *   2. Exact layout match: every pooled entry matches pool->key (arena size,
 *      used bytes, vehicle/request/stride/dimension/commodity/exclusion counts).
 *      Any mismatch drains stale entries immediately (large -> small safety).
 *   3. Bounded retention: retains at most SG_SOL_POOL_MAX_SLOTS entries AND
 *      SG_SOL_POOL_MAX_BYTES total arena bytes during a solve; sg_scratch_free()
 *      drains the pool to 0 bytes on every solve exit path (normal, cancelled,
 *      time limit, OOM, error).
 *   4. Context isolation: sg_context_clone() and shadow_init() zero sol_pool on
 *      creation; pools are never shared across threads or contexts.
 *   5. Context destruction: sg_free() drains any remaining pooled arenas.
 */
#define SG_SOL_POOL_MAX_SLOTS 4U
#define SG_SOL_POOL_MAX_BYTES (64U * 1024U * 1024U)

typedef struct {
    size_t arena_capacity;
    size_t arena_used;
    uint32_t num_vehicles;
    uint32_t total_requests;
    uint32_t route_stride;
    uint32_t stop_stride;
    uint32_t break_stride;
    uint32_t dimension_count;
    uint32_t num_commodities;
    uint32_t num_exclusion_groups;
} SGSolutionPoolKey;

typedef struct {
    SGRouteSolution *slots[SG_SOL_POOL_MAX_SLOTS];
    uint32_t count;
    size_t bytes;
    size_t peak_bytes;
    SGSolutionPoolKey key;
    uint64_t hits;
    uint64_t misses;
    uint64_t returns_pooled;
    uint64_t returns_dropped;
} SGSolutionPool;

/*
 * Bounded transactional dirty-route undo log (savepoint stack).
 *
 * Ownership & lifecycle invariants:
 *   1. Explicit begin / touch / commit / rollback: callers must call
 *      sg_undo_touch_vehicle() BEFORE mutating any route state for vehicle v.
 *   2. Exact restoration: rollback replays dirty-vehicle snapshots in LIFO
 *      order, restores global scalars (and base/request arrays when
 *      SG_UNDO_WITH_BASE is set), clears grown tail slots to canonical
 *      sentinels, and advances route_generation[v] monotonically if it
 *      changed during the aborted trial (preventing SGInsertionCache hits
 *      against rolled-back mutations).
 *   3. Deduplication & nesting: veh_stamp[v] guarantees at most one snapshot
 *      per vehicle per transaction frame; nested frames (up to
 *      SG_UNDO_MAX_DEPTH) retain committed child snapshots until the
 *      outermost frame closes so an enclosing rollback undoes child edits.
 *   4. Bounded memory & fallback: capped at SG_UNDO_DEFAULT_MAX_BYTES
 *      (16 MiB unless overridden for testing). Outermost begin falls back
 *      transparently to sg_route_solution_copy(); mid-transaction touch
 *      failure returns 0 before mutation so rollback succeeds without
 *      allocating. sg_scratch_free() and sg_free() drain all undo storage
 *      to 0 B between solves.
 *   5. Context isolation: sg_context_clone() and shadow_init() zero undo on
 *      creation; undo logs are never shared across threads or contexts.
 */
#define SG_UNDO_MAX_DEPTH         16U
#define SG_UNDO_DEFAULT_MAX_BYTES (16U * 1024U * 1024U)
#define SG_UNDO_VEHICLES_ONLY     0U
#define SG_UNDO_WITH_BASE         1U

typedef struct {
    uint32_t vehicle_id;
    uint64_t prev_stamp;
    size_t   prev_buf_used;
    size_t   payload_off;
    size_t   payload_bytes;
    uint32_t route_len;
    uint32_t stop_len;
    uint32_t break_count;
    uint32_t trip_count;
    double   distance;
    double   duration;
    double   waiting;
    double   overtime;
    double   tw_penalty;
    double   depot_depart;
    double   depot_return;
    double   break_time;
    double   total_work;
    uint64_t commodities;
    uint64_t route_generation;
    double   route_violations[SG_PENALTY_COUNT];
    uint8_t  saved_req_meta;
} SGUndoVehEntry;

typedef struct {
    uint8_t *buf;
    size_t   buf_used;
    size_t   buf_cap;
    uint8_t *base_buf;
    size_t   base_buf_used;
    size_t   base_buf_cap;
    size_t   max_bytes; /* 0 -> SG_UNDO_DEFAULT_MAX_BYTES */

    SGUndoVehEntry *veh_entries;
    uint32_t        num_veh_entries;
    uint32_t        veh_entries_cap;

    uint64_t *veh_stamp;
    uint32_t  veh_stamp_cap;
    uint64_t  next_stamp;

    const SGRouteSolution *active_sol;
    uint32_t depth;
    uint32_t fallback_depth;
    uint32_t peak_depth;
    uint32_t max_depth; /* 0 -> SG_UNDO_MAX_DEPTH */
    uint8_t  force_fallback; /* test knob: force outermost begin to use full copy */
    uint32_t frame_flags[SG_UNDO_MAX_DEPTH];
    uint64_t frame_stamps[SG_UNDO_MAX_DEPTH];

    /* Telemetry (reset per solve in sg_scratch_init) */
    uint64_t tx_begins;
    uint64_t tx_commits;
    uint64_t tx_rollbacks;
    uint64_t tx_fallbacks;
    uint64_t veh_snapshots;
    uint64_t veh_dedup_hits;
    uint64_t bytes_copied_save;
    uint64_t bytes_copied_restore;
    size_t   peak_buf_bytes;
    size_t   peak_alloc_bytes;
} SGUndoLog;

typedef struct {
    SGRouteSolution *sol;
    SGRouteSolution *fallback;
#ifdef SG_UNDO_VERIFY
    SGRouteSolution *verify_backup;
#endif
    uint64_t stamp;
    uint64_t saved_ic_writes;
    uint32_t depth_idx;
    uint32_t flags;
    uint32_t veh_entry_mark;
    size_t   buf_mark;
    size_t   base_mark;
    size_t   base_off;
    size_t   base_bytes;
    uint32_t saved_num_assigned;
    uint32_t saved_num_unassigned;
    uint32_t saved_vehicles_used;
    double   saved_total_distance;
    double   saved_violations[SG_PENALTY_COUNT];
    uint8_t  active;
} SGUndoTx;

static inline void sg_route_generation_bump(SGRouteSolution *sol, uint32_t v) {
    if (!sol || !sol->route_generation) return;
    if (sol->route_gen_clock) {
        if (*sol->route_gen_clock < sol->route_generation[v]) {
            *sol->route_gen_clock = sol->route_generation[v];
        }
        sol->route_generation[v] = ++(*sol->route_gen_clock);
    } else {
        sol->route_generation[v]++;
    }
}

typedef struct {
    double *remaining_capacity;
    double *remaining_time_seconds;
    uint32_t *depot_vehicle_count;  /* [num_depots] — vehicles assigned to each depot during construction */
    uint64_t *construct_commodities;      /* [num_vehicles] */
    uint32_t *construct_exclusion_counts; /* [num_vehicles * num_exclusion_groups] */
} SGConstructState;

typedef struct {
    int32_t priority;
    uint32_t zone_id;
    int32_t tw_early;
    int32_t tw_late;
    uint8_t has_zone;
    uint8_t has_time_window;
} SGRequestHint;

typedef struct {
    double x;
    double y;
    int32_t tw_early;
    int32_t tw_late;
    uint32_t location_id;  /* UINT32_MAX if unset */
    uint8_t has_location;
    uint8_t has_time_window;
    uint32_t max_simultaneous;        /* 0 = unlimited (default). Max vehicles at depot at once. */
} SGDepotRecord;

typedef struct {
    double start_time;
    double *distance_matrix;  /* [num_locations^2] or NULL */
    double *duration_matrix;  /* [num_locations^2], required */
    uint32_t location_count;  /* side of both matrices; must equal num_locations */
} SGTravelTimeBracket;

typedef struct {
    double *distance_matrix;     /* [num_locations^2] or NULL (= use global) */
    double *duration_matrix;     /* [num_locations^2] or NULL (= use global) */
    uint32_t speed_profile_id;   /* 0 = none, 1..N = ctx->speed_profiles[id-1] */
    SGTravelTimeBracket *time_brackets;  /* sorted by start_time */
    uint32_t num_time_brackets;
    uint8_t has_distance_matrix;
    uint8_t has_duration_matrix;
    uint8_t has_speed_profile;
    uint8_t has_time_brackets;           /* fast-path flag */
    uint32_t matrix_location_count;      /* side of distance/duration_matrix */
} SGTravelProfile;

typedef struct {
    uint32_t start_depot_id;
    uint32_t end_depot_id;
    uint32_t start_location_id;
    uint32_t end_location_id;
    int32_t shift_early;
    int32_t shift_late;
    double *capacity;
    uint64_t qualifications;
    uint8_t has_depots;
    uint8_t has_shift_time_window;
    uint8_t has_capacity;
    uint8_t open_end;
    uint8_t open_start;
    int32_t max_duration_seconds;
    uint32_t max_tasks;              /* 0 = unlimited (default) */
    double   max_distance;           /* 0.0 = unlimited (default) */
    double fixed_cost;
    double cost_per_distance;
    double cost_per_duration;
    double cost_per_waiting;
    double cost_per_overtime;
    int32_t depot_loading_seconds;    /* 0 = instant. Time to load at start depot before departure. */
    int32_t depot_unloading_seconds;  /* 0 = instant. Time to unload at end depot after return. */

    /* Break policy */
    int32_t break_max_work_seconds;     /* 0 = disabled. Max continuous work before mandatory break. */
    int32_t break_duration_seconds;     /* Duration of each mandatory break. */
    int32_t max_total_work_seconds;     /* 0 = disabled. Max cumulative work (driving+service) per route. */
    uint8_t has_break_policy;           /* 1 if break cycle is active */
    uint8_t flexible_departure;         /* 1: may leave later than shift start to shorten duty */

    /* Multi-trip */
    uint32_t max_trips;            /* 0 = unlimited, 1 = default (no multi-trip) */
    int32_t  trip_reload_seconds;  /* Depot service time between trips */
    uint8_t  has_multi_trip;       /* 1 if max_trips != 1 */

    /* Travel profile */
    uint32_t travel_profile_id;    /* 0 = use global, 1..N = ctx->travel_profiles[id-1] */
    uint8_t  has_travel_profile;

    /* Initial vehicle load (pre-loaded cargo at shift start) */
    double *initial_load;          /* Array[dimension_count], NULL = empty */
    uint8_t has_initial_load;

    /* PD stacking policy and backhaul */
    uint8_t pd_policy;             /* SGPDPolicy cast to uint8_t; 0 = NONE */
    uint8_t backhaul;              /* 1 = linehaul stops before PD pickups */

    /* Vehicle compartments (e.g. frozen, chilled, ambient) */
    struct {
        uint32_t type_id;       /* 1-indexed compartment type, 0 = unused slot */
        double  *capacity;      /* [dim_count], NULL = unlimited. Owned. */
    } compartments[SG_MAX_COMPARTMENTS_PER_VEHICLE];
    uint8_t num_compartments;   /* 0..8 */
    SGLoadingVehicle *loading; /* owned by master; immutable in worker clones */
    SGAxleProfile *axles;
    char loading_profile_sha256[65];
} SGVehicleRecord;

typedef struct {
    SGTaskType type;
    double x;
    double y;
    int32_t tw_early;
    int32_t tw_late;
    int32_t service_seconds;
    double *demand;
    uint32_t location_id;  /* UINT32_MAX if unset */
    uint8_t has_location;
    uint8_t has_time_window;
    uint8_t has_demand;
    int32_t soft_tw_early;
    int32_t soft_tw_late;
    double tw_early_penalty;
    double tw_late_penalty;
    uint8_t has_soft_time_window;
    uint8_t num_time_windows;       /* 0 = single TW via tw_early/tw_late; >=2 = disjunct */
    SGTimeWindow *time_windows;     /* NULL when num_time_windows <= 1; sorted array when >=2 */
    uint32_t service_group;         /* 0 = none. Shared drop: see sg_shared_drop_credit() */
} SGTaskRecord;

typedef struct {
    SGRequestKind kind;
    uint32_t pickup_task_id;
    uint32_t delivery_task_id;
    uint64_t required_qualifications;
    int32_t max_ride_time_seconds;
    uint64_t *allowed_vehicles;    /* NULL = all allowed; non-NULL = whitelist bitset */
    uint64_t *forbidden_vehicles;  /* NULL = none forbidden; non-NULL = bitset */
    uint16_t allowed_vc_words;     /* allocated uint64_t words for allowed_vehicles */
    uint16_t forbidden_vc_words;   /* allocated uint64_t words for forbidden_vehicles */
    uint8_t has_pickup_task;
    uint8_t has_delivery_task;
    uint8_t has_max_ride_time;
    uint32_t commodity_id;             /* 0 = none, 1..num_commodities = type */
    uint32_t compartment_type;         /* 0 = none (vehicle overall only), 1..num_compartment_types */
    uint32_t *exclusion_group_ids;     /* NULL = no groups. Heap array. */
    uint16_t num_exclusion_groups;     /* count of groups this request belongs to */
    uint32_t setup_class_id;           /* 0 = none, 1..num_setup_classes */
    double unassigned_penalty;         /* Per-request drop penalty (0.0 = use global) */
    uint8_t has_unassigned_penalty;    /* 1 if per-request penalty is set */

    /* Inter-request precedence */
    uint32_t *precedence_before;       /* [num_prec_before] request IDs that must complete before me */
    uint16_t num_prec_before;
    uint32_t *precedence_after;        /* [num_prec_after] request IDs that must start after me */
    uint16_t num_prec_after;
    SGLoadingUnit *loading_units;
    SGAxleSignedInterval *loading_cg;
    uint32_t loading_count;
    uint8_t has_loading_units;
} SGRequestRecord;

typedef struct SGLoadingCache SGLoadingCache;
typedef struct SGLoadingV2Cache SGLoadingV2Cache;

#ifdef SG_LOADING_PROFILE
typedef struct {
    uint64_t round_calls, cache_hits, checker_calls, checker_ns;
    uint64_t insertion_calls, insertion_ns;
} SGLoadingProfile;
#endif

struct SGContext {
#ifdef SG_LOADING_PROFILE
    SGLoadingProfile loading_profile;
#endif
    uint8_t hard_loading;
    uint64_t loading_node_budget;
    const _Atomic uint8_t *parent_cancel;
    SGLoadingCache *loading_cache; /* worker-local, never shared between clones */
    SGLoadingV2Config loading_v2;
    SGLoadingV2Error loading_v2_error;
    SGLoadingV2Cache *loading_v2_cache;
    SGLoadingV2Report *loading_v2_committed_report;
    uint8_t loading_v2_has_departure;
    uint32_t loading_v2_departure_vehicle;
    double loading_v2_departure;
    SGLoadingShouldStop loading_v2_stop;
    void *loading_v2_stop_data;
    SGConfig config;
    SGDemandSignConvention demand_sign_convention;
    uint32_t dimension_count;
    uint32_t num_depots;
    uint32_t num_requests;
    uint32_t num_vehicles;
    uint32_t num_tasks;
    uint32_t zone_count;
    SGStats stats;

    SGDepotRecord *depots;
    SGRequestRecord *requests;
    SGRequestHint *request_hints;
    SGVehicleRecord *vehicles;
    SGTaskRecord *tasks;
    double *zone_distance_matrix;
    uint32_t num_locations;
    uint32_t travel_matrix_locations;  /* side of travel_*_matrix; must equal num_locations */
    double *location_coords;           /* [num_locations * 2]: x,y pairs */
    double *travel_distance_matrix;    /* [num_locations * num_locations] row-major */
    double *travel_duration_matrix;    /* [num_locations * num_locations] row-major */
    SGTravelCallback travel_callback;
    void *travel_callback_data;
    SHRng *op_rng;
    void *active_solution;  /* Temporary: set during destroy ops needing route access */
    SGRouteSolution *final_solution;  /* Retained after solve for route/stop export */
    double unassigned_weight;
    double span_cost_duration;
    double span_cost_distance;
    _Atomic uint8_t travel_prepared;
    uint8_t avoid_new_vehicles;  /* Phase 1: skip empty vehicles in repair */
    uint8_t ejection_in_repair;  /* 1 = try ejection for leftover unassigned after fill */
    int     ejection_repair_budget;  /* per-repair budget (0 = SG_EJECTION_REPAIR_BUDGET) */
    uint8_t has_depot_capacity;  /* 1 if any depot has max_simultaneous > 0 */
    uint32_t num_commodities;          /* 0 = disabled */
    uint64_t *commodity_conflicts;     /* [num_commodities] bitmask per commodity */
    uint32_t num_exclusion_groups;     /* 0 = disabled */

    /* Sequence-dependent setup times */
    uint32_t num_setup_classes;         /* 0 = disabled */
    double *setup_time_matrix;          /* [num_setup_classes * num_setup_classes], seconds */

    /* Shared drops: 1 when any task has a nonzero service_group */
    uint8_t has_service_groups;

    /* Per-operator telemetry (populated after solve) */
    SGOperatorStats *destroy_op_stats;
    SGOperatorStats *repair_op_stats;
    uint32_t num_destroy_ops;
    uint32_t num_repair_ops;

    /* Plan validation violations */
    SGViolation *violations;
    uint32_t num_violations;
    uint32_t violations_capacity;

    /* Error diagnostics */
    char last_error[256];

    /* Progress callback */
    SGProgressCallback progress_callback;
    void *progress_callback_data;
    _Atomic uint8_t cancel_requested;

    /* Pre-computed arena size for fast solution copy */
    size_t solution_arena_size;

    /* Solver-owned bounded pool of reusable solution arenas */
    SGSolutionPool sol_pool;

    /* Solver-owned bounded dirty-route transactional undo log */
    SGUndoLog undo;

    /* Pre-allocated scratch buffers (valid between sg_scratch_init/free) */
    SGScratchBuffers scratch;

    /* Context-wide monotonic clock for SGRouteSolution::route_generation[].
       Ensures distinct route states across sibling ALNS candidates and
       alternate construction solutions never share a generation ID. */
    uint64_t next_route_gen;

    /* Warm start */
    uint32_t *initial_route_vehicle_ids;
    uint32_t *initial_route_request_ids;
    uint32_t *initial_route_lengths;
    uint32_t num_initial_routes;
    uint32_t total_initial_requests;

    /* Speed profiles (time-dependent duration multipliers) */
    SHStepFunc **speed_profiles;         /* [num_speed_profiles] array of pointers */
    uint32_t num_speed_profiles;
    uint32_t global_speed_profile_id;    /* 0 = none, 1..N */
    uint8_t has_speed_profiles;          /* fast-path flag */

    /* Travel profiles (per-vehicle-type matrices) */
    SGTravelProfile *travel_profiles;    /* [num_travel_profiles] */
    uint32_t num_travel_profiles;
    uint8_t has_travel_profiles;         /* fast-path flag */

    /* Global time-indexed travel brackets */
    SGTravelTimeBracket *travel_time_brackets;  /* sorted by start_time asc */
    uint32_t num_travel_time_brackets;
    uint8_t has_travel_time_brackets;           /* fast-path flag */

    /* PD stacking policy and backhaul fast-path flags */
    uint8_t has_pd_policy;                      /* 1 if any vehicle has pd_policy != NONE */
    uint8_t has_backhaul;                       /* 1 if any vehicle has backhaul=1 */
    uint8_t has_pd_requests;                    /* 1 if any request is PICKUP_DELIVERY (set in sg_prepare_travel) */

    /* Vehicle compartments */
    uint32_t num_compartment_types;             /* counter for type IDs issued */
    uint8_t  has_compartments;                  /* 1 if any vehicle has num_compartments > 0 */

    /* Inter-request precedence */
    uint32_t num_precedences;                   /* count of precedence pairs added */
    uint8_t  has_precedence;                    /* 1 if any precedence constraints exist */

    /* Request locking for live re-optimization */
    uint8_t *request_locks;                     /* [num_requests], SGRequestLock values; NULL if none */
    uint8_t  has_committed;                     /* fast-path: 1 if any request >= COMMITTED */
    uint8_t  has_frozen;                        /* fast-path: 1 if any request == FROZEN */
    uint32_t *frozen_vehicle_map;               /* [num_requests] rid -> designated vehicle, SG_NO_VEHICLE if not frozen */

    /* Modified-vehicles bitset for education (Phase 2 only).
       Set when a vehicle receives an insertion or loses a request.
       Cleared at start of each repair call. */
    uint64_t *modified_vehicles;     /* [(num_vehicles + 63) / 64] words, NULL if not allocated */
    uint32_t  modified_vehicles_words;

    /* Generation-aware SA reheat (set by sg_parallel.c for generations > 0) */
    double gen_reheat_ratio;     /* SA T₀ multiplier (1.0 = no change) */
    double gen_cooling_stretch;  /* Cooling schedule stretch (1.0 = no change) */

    /* Construction method override (SG_CONSTRUCT_COUNT = try all, default) */
    SGConstructMethod construct_method;

    /* Tunable parameters (NULL = use hardcoded defaults) */
    SGTuneParams *tune_params;

    /* Profile × scale matrix state (deferred resolution) */
    SGProfile active_profile;    /* SG_PROFILE_COUNT = not set */
    SGScale   active_scale;      /* SG_SCALE_COUNT = auto-detect */
    uint8_t   profile_applied;   /* 1 = already resolved in this solve */

    /* Infeasible-space exploration penalty manager */
    SGPenaltyManager penalty;

    /* Convergence instrumentation */
    SGConvergenceEntry *convergence_buffer;   /* caller-owned, NULL = disabled */
    uint32_t convergence_capacity;
    uint32_t convergence_count;               /* total entries written (wraps) */
    uint32_t convergence_write_pos;           /* current write position mod capacity */
    SGConvergenceCallback convergence_callback;
    void *convergence_callback_data;
    SGSolvePhase current_phase;
    double solve_start_time;                  /* set at top of sg_solve_route_model */
    SGTimeBudget time_budget;                 /* global deadline envelope */
    SGNeighborIndex neighbor_index;            /* k-nearest for insertion pruning */

    /* Per-phase breakdown */
    SGPhaseStats phase_stats[5];              /* max 5 phases */
    uint32_t num_phase_stats;
    SGPenaltySnapshot penalty_snapshot;       /* copied before sg_penalty_free */
};

/* Invalidate all SGInsertionCache entries (e.g., on penalty mode/weight change
   or strategy boundary) without zeroing entries[]. */
static inline void sg_insertion_cache_invalidate(SGContext *ctx) {
    if (ctx && ctx->scratch.insertion_cache) {
        ctx->scratch.insertion_cache->penalty_gen++;
    }
}

/* Modified-vehicles bitset helpers (for education phase) */
static inline void sg_modified_vehicles_clear(SGContext *ctx) {
    if (ctx->modified_vehicles)
        memset(ctx->modified_vehicles, 0,
               (size_t)ctx->modified_vehicles_words * sizeof(uint64_t));
}
static inline void sg_modified_vehicles_set(SGContext *ctx, uint32_t v) {
    if (ctx->modified_vehicles)
        ctx->modified_vehicles[v >> 6] |= (1ULL << (v & 63));
}
static inline int sg_modified_vehicles_test(const SGContext *ctx, uint32_t v) {
    if (!ctx->modified_vehicles) return 0;
    return (ctx->modified_vehicles[v >> 6] >> (v & 63)) & 1;
}

/* sg_neighbor.c — k-nearest location pruning for insertion repair */
void sg_neighbor_init(SGNeighborIndex *idx, const SGContext *ctx, uint32_t k);
void sg_neighbor_free(SGNeighborIndex *idx);
int sg_neighbor_is_near(const SGNeighborIndex *idx, const SGContext *ctx,
                        uint32_t vehicle_id, uint32_t a, uint32_t b);
int sg_neighbor_vehicle_has_nearby(const SGNeighborIndex *idx, const SGContext *ctx,
                                   const SGRouteSolution *sol, uint32_t vehicle_id,
                                   uint32_t request_id);

/* sg_context.c */
void sg_set_error(SGContext *ctx, const char *fmt, ...);
void sg_clear_error(SGContext *ctx);
SGRequestHint sg_request_hint_default(void);
SGRequestRecord sg_request_record_default(void);
int sg_task_type_valid(SGTaskType type);
void sg_vehicle_records_free(SGVehicleRecord *vehicles, uint32_t count);
void sg_request_records_free(SGRequestRecord *requests, uint32_t count);
void sg_task_records_free(SGTaskRecord *tasks, uint32_t count);
int sg_config_valid(const SGConfig *config);
int sg_priority_policy_valid(SGPriorityRemovalPolicy policy);
int sg_demand_sign_convention_valid(SGDemandSignConvention convention);
void sg_zone_matrix_clear(SGContext *ctx);
int sg_task_ready_for_model(const SGTaskRecord *task);
int sg_travel_matrices_match(const SGContext *ctx);
SGStatus sg_prepare_travel(SGContext *ctx);
int sg_request_representative_location(const SGContext *ctx, uint32_t request_id,
                                        uint32_t *location_id_out);

/* Internal travel lookup functions (static inline) */

/* Select the active bracket for a given departure_time.
   Linear scan backward — optimal for 3–5 entries. */
static inline const SGTravelTimeBracket *sg_select_bracket(
    const SGTravelTimeBracket *brackets, uint32_t count,
    double departure_time)
{
    uint32_t i = count;
    while (i > 0 && brackets[i - 1].start_time > departure_time)
        --i;
    return &brackets[i > 0 ? i - 1 : 0];
}

static inline void sg_resolve_matrices(const SGContext *ctx, uint32_t vehicle_id,
                                        const double **dist_out, const double **dur_out,
                                        uint32_t *sp_id_out) {
    *dist_out = ctx->travel_distance_matrix;
    *dur_out = ctx->travel_duration_matrix;
    *sp_id_out = ctx->global_speed_profile_id;
    if (ctx->has_travel_profiles && vehicle_id != SG_NO_VEHICLE) {
        uint32_t tp_id = ctx->vehicles[vehicle_id].travel_profile_id;
        if (tp_id > 0) {
            const SGTravelProfile *tp = &ctx->travel_profiles[tp_id - 1];
            if (tp->has_distance_matrix) *dist_out = tp->distance_matrix;
            if (tp->has_duration_matrix) *dur_out = tp->duration_matrix;
            if (tp->has_speed_profile) *sp_id_out = tp->speed_profile_id;
        }
    }
}

static inline void sg_travel(const SGContext *ctx, uint32_t from_loc, uint32_t to_loc,
                              uint32_t vehicle_id, double departure_time,
                              double *dist, double *dur) {
    if (ctx->travel_callback) {
        ctx->travel_callback(from_loc, to_loc, vehicle_id, departure_time,
                             dist, dur, ctx->travel_callback_data);
        return;
    }
    {
        const double *dm = ctx->travel_distance_matrix;
        const double *tm = ctx->travel_duration_matrix;
        uint32_t sp_id = ctx->global_speed_profile_id;
        size_t idx = (size_t)from_loc * ctx->num_locations + to_loc;

        /* Global time brackets */
        if (ctx->has_travel_time_brackets) {
            const SGTravelTimeBracket *br = sg_select_bracket(
                ctx->travel_time_brackets, ctx->num_travel_time_brackets, departure_time);
            tm = br->duration_matrix;
            if (br->distance_matrix) dm = br->distance_matrix;
        }

        /* Per-vehicle override */
        if (ctx->has_travel_profiles && vehicle_id != SG_NO_VEHICLE) {
            uint32_t tp_id = ctx->vehicles[vehicle_id].travel_profile_id;
            if (tp_id > 0) {
                const SGTravelProfile *tp = &ctx->travel_profiles[tp_id - 1];
                if (tp->has_time_brackets) {
                    const SGTravelTimeBracket *br = sg_select_bracket(
                        tp->time_brackets, tp->num_time_brackets, departure_time);
                    tm = br->duration_matrix;
                    if (br->distance_matrix) dm = br->distance_matrix;
                } else {
                    if (tp->has_distance_matrix) dm = tp->distance_matrix;
                    if (tp->has_duration_matrix) tm = tp->duration_matrix;
                }
                if (tp->has_speed_profile) sp_id = tp->speed_profile_id;
            }
        }

        *dist = dm[idx];
        *dur  = tm[idx];
        if (sp_id > 0)
            *dur *= sh_step_eval(ctx->speed_profiles[sp_id - 1], departure_time);
    }
}

/* Returns 1 if vehicle has all qualifications required by the request, 0 otherwise. */
static inline int sg_vehicle_qualifies(const SGContext *ctx,
                                        uint32_t vehicle_id, uint32_t request_id) {
    uint64_t required = ctx->requests[request_id].required_qualifications;
    if (required == 0) return 1;
    return (ctx->vehicles[vehicle_id].qualifications & required) == required;
}

/* Returns 1 if vehicle is allowed for the request, 0 otherwise. */
static inline int sg_vehicle_allowed_for_request(const SGContext *ctx,
                                                  uint32_t vehicle_id, uint32_t request_id) {
    const SGRequestRecord *req = &ctx->requests[request_id];
    uint32_t word = vehicle_id >> 6;
    uint64_t bit = 1ULL << (vehicle_id & 63);
    if (req->forbidden_vehicles &&
        word < req->forbidden_vc_words &&
        (req->forbidden_vehicles[word] & bit)) {
        return 0;
    }
    if (req->allowed_vehicles) {
        if (word >= req->allowed_vc_words || !(req->allowed_vehicles[word] & bit)) {
            return 0;
        }
    }
    return 1;
}

/* THE canonical "can this vehicle serve this request" eligibility predicate
   (M1 feasibility authority): the request's qualifications are met AND the
   vehicle is on the request's allow-list / off its forbid-list. Every site that
   gated an assignment on both checks now calls this one helper so the rule lives
   in one place; the apply chokepoints (#225) are the hard backstop. */
static inline int sg_vehicle_can_serve(const SGContext *ctx,
                                       uint32_t vehicle_id, uint32_t request_id) {
    return sg_vehicle_qualifies(ctx, vehicle_id, request_id)
        && sg_vehicle_allowed_for_request(ctx, vehicle_id, request_id);
}

/* Returns 1 if request's commodity doesn't conflict with any commodity on the vehicle's route. */
static inline int sg_commodity_compatible(const SGContext *ctx, const SGRouteSolution *sol,
                                           uint32_t vehicle_id, uint32_t request_id) {
    uint32_t cid;
    uint64_t route_bits;
    if (ctx->num_commodities == 0) return 1;
    cid = ctx->requests[request_id].commodity_id;
    if (cid == 0) return 1;
    route_bits = sol->route_commodities[vehicle_id];
    if (route_bits == 0) return 1;
    return (ctx->commodity_conflicts[cid - 1] & route_bits) == 0;
}

/* Returns the index into vehicle->compartments[] for the given type, or -1 */
static inline int sg_vehicle_find_compartment(const SGVehicleRecord *veh, uint32_t type_id) {
    uint8_t i;
    for (i = 0; i < veh->num_compartments; i++) {
        if (veh->compartments[i].type_id == type_id) return (int)i;
    }
    return -1;
}

/* Returns 1 if vehicle has the compartment type required by the request (or request needs none). */
static inline int sg_compartment_compatible(const SGContext *ctx,
                                             uint32_t vehicle_id, uint32_t request_id) {
    uint32_t ct;
    if (!ctx->has_compartments) return 1;
    ct = ctx->requests[request_id].compartment_type;
    if (ct == 0) return 1;
    return sg_vehicle_find_compartment(&ctx->vehicles[vehicle_id], ct) >= 0;
}

/* Returns 1 if no exclusion group the request belongs to already has a member on the vehicle. */
static inline int sg_exclusion_compatible(const SGContext *ctx, const SGRouteSolution *sol,
                                           uint32_t vehicle_id, uint32_t request_id) {
    const SGRequestRecord *req;
    uint16_t g;
    if (ctx->num_exclusion_groups == 0) return 1;
    req = &ctx->requests[request_id];
    if (req->num_exclusion_groups == 0) return 1;
    for (g = 0; g < req->num_exclusion_groups; g++) {
        uint32_t gid = req->exclusion_group_ids[g];
        if (sol->route_exclusion_counts[(size_t)vehicle_id * ctx->num_exclusion_groups + gid] > 0) {
            return 0;
        }
    }
    return 1;
}

/* Construction-phase commodity compatibility using SGConstructState. */
static inline int sg_construct_commodity_compatible(const SGContext *ctx,
                                                     const SGConstructState *state,
                                                     uint32_t vehicle_id, uint32_t request_id) {
    uint32_t cid;
    uint64_t route_bits;
    if (ctx->num_commodities == 0) return 1;
    cid = ctx->requests[request_id].commodity_id;
    if (cid == 0) return 1;
    if (!state->construct_commodities) return 1;
    route_bits = state->construct_commodities[vehicle_id];
    if (route_bits == 0) return 1;
    return (ctx->commodity_conflicts[cid - 1] & route_bits) == 0;
}

/* Construction-phase exclusion compatibility using SGConstructState. */
static inline int sg_construct_exclusion_compatible(const SGContext *ctx,
                                                     const SGConstructState *state,
                                                     uint32_t vehicle_id, uint32_t request_id) {
    const SGRequestRecord *req;
    uint16_t g;
    if (ctx->num_exclusion_groups == 0) return 1;
    req = &ctx->requests[request_id];
    if (req->num_exclusion_groups == 0) return 1;
    if (!state->construct_exclusion_counts) return 1;
    for (g = 0; g < req->num_exclusion_groups; g++) {
        uint32_t gid = req->exclusion_group_ids[g];
        if (state->construct_exclusion_counts[(size_t)vehicle_id * ctx->num_exclusion_groups + gid] > 0) {
            return 0;
        }
    }
    return 1;
}

static inline double sg_travel_dist(const SGContext *ctx, uint32_t from_loc, uint32_t to_loc,
                                     uint32_t vehicle_id) {
    if (ctx->travel_callback) {
        double d, t;
        ctx->travel_callback(from_loc, to_loc, vehicle_id, 0.0, &d, &t,
                             ctx->travel_callback_data);
        return d;
    }
    {
        const double *dist_matrix = ctx->travel_distance_matrix;
        /* Global time brackets: use bracket[0] distance (no departure_time) */
        if (ctx->has_travel_time_brackets &&
            ctx->travel_time_brackets[0].distance_matrix) {
            dist_matrix = ctx->travel_time_brackets[0].distance_matrix;
        }
        /* Per-vehicle override */
        if (ctx->has_travel_profiles && vehicle_id != SG_NO_VEHICLE) {
            uint32_t tp_id = ctx->vehicles[vehicle_id].travel_profile_id;
            if (tp_id > 0) {
                const SGTravelProfile *tp = &ctx->travel_profiles[tp_id - 1];
                if (tp->has_time_brackets && tp->time_brackets[0].distance_matrix)
                    dist_matrix = tp->time_brackets[0].distance_matrix;
                else if (tp->has_distance_matrix)
                    dist_matrix = tp->distance_matrix;
            }
        }
        return dist_matrix[(size_t)from_loc * ctx->num_locations + to_loc];
    }
}

static inline double sg_travel_dur(const SGContext *ctx, uint32_t from_loc, uint32_t to_loc,
                                    uint32_t vehicle_id, double departure_time) {
    if (ctx->travel_callback) {
        double d, t;
        ctx->travel_callback(from_loc, to_loc, vehicle_id, departure_time, &d, &t,
                             ctx->travel_callback_data);
        return t;
    }
    {
        const double *dur_matrix = ctx->travel_duration_matrix;
        uint32_t sp_id = ctx->global_speed_profile_id;

        /* Global time brackets */
        if (ctx->has_travel_time_brackets) {
            const SGTravelTimeBracket *br = sg_select_bracket(
                ctx->travel_time_brackets, ctx->num_travel_time_brackets, departure_time);
            dur_matrix = br->duration_matrix;
        }

        /* Per-vehicle override */
        if (ctx->has_travel_profiles && vehicle_id != SG_NO_VEHICLE) {
            uint32_t tp_id = ctx->vehicles[vehicle_id].travel_profile_id;
            if (tp_id > 0) {
                const SGTravelProfile *tp = &ctx->travel_profiles[tp_id - 1];
                if (tp->has_time_brackets) {
                    const SGTravelTimeBracket *br = sg_select_bracket(
                        tp->time_brackets, tp->num_time_brackets, departure_time);
                    dur_matrix = br->duration_matrix;
                } else {
                    if (tp->has_duration_matrix) dur_matrix = tp->duration_matrix;
                }
                if (tp->has_speed_profile) sp_id = tp->speed_profile_id;
            }
        }

        {
            double dur = dur_matrix[(size_t)from_loc * ctx->num_locations + to_loc];
            if (sp_id > 0)
                dur *= sh_step_eval(ctx->speed_profiles[sp_id - 1], departure_time);
            return dur;
        }
    }
}

/* Disjunct TW helpers.
   n <= 1 fast path compiles to identical operations as current inline code. */

static inline double sg_task_snap_forward(const SGTaskRecord *task, double arrival) {
    uint8_t n = task->num_time_windows;
    if (n <= 1) {
        return arrival < (double)task->tw_early ? (double)task->tw_early : arrival;
    }
    {
        uint8_t i;
        const SGTimeWindow *w = task->time_windows;
        for (i = 0; i < n; i++) {
            if (arrival <= (double)w[i].late + 1e-9) {
                return arrival < (double)w[i].early ? (double)w[i].early : arrival;
            }
        }
        /* Past all windows — return arrival; caller's outer-bound check will reject. */
        return arrival;
    }
}

/* Late bound of the window a service that starts at `start` is in (the
   overall late bound when none contains it). */
static inline double sg_task_window_late_at(const SGTaskRecord *task, double start) {
    uint8_t n = task->num_time_windows;
    if (n <= 1) return (double)task->tw_late;
    {
        uint8_t i;
        const SGTimeWindow *w = task->time_windows;
        for (i = 0; i < n; i++) {
            if (start >= (double)w[i].early - 1e-9 && start <= (double)w[i].late + 1e-9) {
                return (double)w[i].late;
            }
        }
    }
    return (double)task->tw_late;
}

/* Flexible departure. Leaving the depot later never helps a time window; it
   only turns waiting into time not yet on duty. So the earliest-departure
   schedule is kept for every window, reload and capacity check, and only the
   duty is shortened by the delay the route can absorb:

       delay = min(total waiting, min over checkpoints of
                   (waiting before and at the checkpoint + its slack))

   where a checkpoint is a stop (slack to the late bound of the window it is
   served in), a depot departure (slack to the depot's late bound) or a depot
   return (slack to the depot's / shift's late bound). Delaying by `delay`
   moves each event by max(0, delay - waiting before it), so no checkpoint is
   passed and the final return does not move. Exact for plain travel-time
   matrices; sg_validate_model refuses the combinations where it is not.

   Every pass that decides duty feeds the same accumulator in schedule order:
   sg_flex_wait() for waiting, sg_flex_bound() for a checkpoint's slack. */
typedef struct {
    double waited;   /* waiting so far */
    double cap;      /* min over checkpoints of waiting-so-far + slack */
} SGDepartFlex;

static inline void sg_flex_init(SGDepartFlex *f) {
    f->waited = 0.0;
    f->cap = INFINITY;
}
static inline void sg_flex_wait(SGDepartFlex *f, double wait) {
    if (wait > 0.0) f->waited += wait;
}
static inline void sg_flex_bound(SGDepartFlex *f, double slack) {
    double c = f->waited + (slack > 0.0 ? slack : 0.0);
    if (c < f->cap) f->cap = c;
}
static inline double sg_flex_delay(const SGDepartFlex *f) {
    double d = f->waited < f->cap ? f->waited : f->cap;
    return d > 0.0 ? d : 0.0;
}

static inline double sg_task_snap_backward(const SGTaskRecord *task, double latest) {
    uint8_t n = task->num_time_windows;
    if (n <= 1) {
        return latest > (double)task->tw_late ? (double)task->tw_late : latest;
    }
    {
        uint8_t i;
        const SGTimeWindow *w = task->time_windows;
        for (i = n; i > 0; i--) {
            if (latest >= (double)w[i - 1].early - 1e-9) {
                return latest > (double)w[i - 1].late ? (double)w[i - 1].late : latest;
            }
        }
        /* Before all windows — return latest; caller's outer-bound check will reject. */
        return latest;
    }
}

/* Returns 1 if the request is frozen (locked to its vehicle), 0 otherwise. */
static inline int sg_request_is_frozen(const SGContext *ctx, uint32_t request_id) {
    return ctx->has_frozen && ctx->request_locks &&
           ctx->request_locks[request_id] == SG_LOCK_FROZEN;
}

/* Returns the designated vehicle for a frozen request, or SG_NO_VEHICLE. */
static inline uint32_t sg_frozen_designated_vehicle(const SGContext *ctx, uint32_t request_id) {
    if (!ctx->frozen_vehicle_map) return SG_NO_VEHICLE;
    return ctx->frozen_vehicle_map[request_id];
}

/* Setup-class time (seconds) between two consecutive stops.
   prev_request_id = UINT32_MAX means depot → no setup class → 0. */
static inline double sg_setup_class_time_between(const SGContext *ctx,
                                                 uint32_t prev_request_id,
                                                 uint32_t cur_request_id) {
    uint32_t pc, cc;
    if (ctx->num_setup_classes == 0) return 0.0;
    pc = (prev_request_id < ctx->num_requests)
         ? ctx->requests[prev_request_id].setup_class_id : 0;
    cc = (cur_request_id < ctx->num_requests)
         ? ctx->requests[cur_request_id].setup_class_id : 0;
    if (pc == 0 || cc == 0) return 0.0;
    return ctx->setup_time_matrix[(size_t)(pc - 1) * ctx->num_setup_classes + (cc - 1)];
}

/* Shared drop. Consecutive stops of one trip whose delivery tasks carry the
   same nonzero service_group are ONE drop: the unloading time is charged once,
   after the last of them, and every member's service start is the drop's
   arrival (or later if its own window opens later), checked against its own
   window. sg_validate_model() guarantees that members share one location and
   one service_seconds, are delivery-only, and that setup classes and break
   policies are absent, so the previous member's service_seconds is exactly
   what the link must give back.

   Internally every stop keeps depart = service_start + service_seconds; the
   link to a following member of the same drop carries -service_seconds. That
   keeps every evaluator that adds "depart + travel + link" exact without
   knowing about drops. Reported times are corrected in one place,
   sg_solution_get_route_stop(). Trip boundaries reset the chain (callers pass
   UINT32_MAX or skip the link), so no credit ever crosses a reload. */
static inline double sg_shared_drop_credit(const SGContext *ctx,
                                           uint32_t prev_request_id,
                                           uint32_t cur_request_id) {
    const SGRequestRecord *pr, *cr;
    const SGTaskRecord *pt, *ct;
    if (!ctx->has_service_groups) return 0.0;
    if (prev_request_id >= ctx->num_requests || cur_request_id >= ctx->num_requests) return 0.0;
    if (prev_request_id == cur_request_id) return 0.0;
    pr = &ctx->requests[prev_request_id];
    cr = &ctx->requests[cur_request_id];
    if (pr->kind != SG_REQUEST_KIND_DELIVERY_ONLY || cr->kind != SG_REQUEST_KIND_DELIVERY_ONLY) return 0.0;
    if (!pr->has_delivery_task || !cr->has_delivery_task) return 0.0;
    pt = &ctx->tasks[pr->delivery_task_id];
    ct = &ctx->tasks[cr->delivery_task_id];
    if (pt->service_group == 0 || pt->service_group != ct->service_group) return 0.0;
    /* Defence in depth for paths that skip sg_validate_model (sg_validate_plan):
       a malformed group earns no credit, which can only overstate time. */
    if (pt->location_id != ct->location_id || pt->service_seconds != ct->service_seconds) return 0.0;
    return (double)pt->service_seconds;
}

/* Time added on the link between two consecutive stops of one trip, on top of
   travel: setup-class time minus the shared-drop credit. Every timing path
   calls this, so the shared-drop rule lives here only. Negative only for a
   shared drop, where the previous stop's depart already includes the same
   service_seconds, so depart + link never moves before that stop's start. */
static inline double sg_setup_time_between(const SGContext *ctx,
                                            uint32_t prev_request_id,
                                            uint32_t cur_request_id) {
    return sg_setup_class_time_between(ctx, prev_request_id, cur_request_id)
         - sg_shared_drop_credit(ctx, prev_request_id, cur_request_id);
}

/* Tune parameter accessors: return tuned value if set, else default */
static inline double sg_tune_d(const SGContext *ctx, double field_val, double def) {
    if (ctx->tune_params && field_val != SG_TUNE_SENTINEL_D) return field_val;
    return def;
}
static inline int sg_tune_i(const SGContext *ctx, int field_val, int def) {
    if (ctx->tune_params && field_val != SG_TUNE_SENTINEL_I) return field_val;
    return def;
}

int sg_request_pd_demands_valid(const SGTaskRecord *pickup, const SGTaskRecord *delivery,
                                uint32_t dimension_count, SGDemandSignConvention convention);
int sg_delivery_task_demand_valid(const SGTaskRecord *delivery, uint32_t dimension_count,
                                  SGDemandSignConvention convention);
uint32_t sg_count_unbound_requests(const SGContext *ctx);

/* sg_solution.c */
void sg_bootstrap_solution_reset(SGBootstrapSolution *sol);
ARStatus sg_bootstrap_solution_init(SGBootstrapSolution *sol, uint32_t total_requests);
int sg_find_id(const uint32_t *ids, uint32_t count, uint32_t id);
ARStatus sg_bootstrap_assign_request(SGBootstrapSolution *sol, uint32_t id);
ARStatus sg_bootstrap_unassign_request(SGBootstrapSolution *sol, uint32_t id);
void *sg_bootstrap_copy(const void *solution, void *user_ctx);
void sg_bootstrap_free(void *solution, void *user_ctx);
double sg_bootstrap_cost(const void *solution, void *user_ctx);
int sg_bootstrap_size(const void *solution, void *user_ctx);
int sg_bootstrap_validate(const void *solution, void *user_ctx);
int sg_get_assigned_count(void *solution, void *user_ctx);
uint32_t sg_get_assigned_element(void *solution, void *user_ctx, int index);
int sg_get_removable_count(void *solution, void *user_ctx);
uint32_t sg_get_removable_element(void *solution, void *user_ctx, int index);
void sg_route_solution_reset(SGRouteSolution *sol);
ARStatus sg_route_solution_init(const SGContext *ctx, SGRouteSolution *sol);
void *sg_route_solution_copy(const void *solution, void *user_ctx);
void sg_route_solution_free(void *solution, void *user_ctx);
int sg_route_solution_validate(const void *solution, void *user_ctx);
double sg_route_solution_cost(const void *solution, void *user_ctx);
int sg_route_solution_size(const void *solution, void *user_ctx);
uint32_t *sg_route_vehicle_ptr(SGRouteSolution *sol, uint32_t vehicle_id);
const uint32_t *sg_route_vehicle_ptr_const(const SGRouteSolution *sol, uint32_t vehicle_id);
SGRouteStop *sg_route_vehicle_stop_ptr(SGRouteSolution *sol, uint32_t vehicle_id);
const SGRouteStop *sg_route_vehicle_stop_ptr_const(const SGRouteSolution *sol,
                                                    uint32_t vehicle_id);
uint32_t *sg_route_vehicle_stop_prev_ptr(SGRouteSolution *sol, uint32_t vehicle_id);
uint32_t *sg_route_vehicle_stop_next_ptr(SGRouteSolution *sol, uint32_t vehicle_id);
const uint32_t *sg_route_vehicle_stop_prev_ptr_const(const SGRouteSolution *sol,
                                                      uint32_t vehicle_id);
const uint32_t *sg_route_vehicle_stop_next_ptr_const(const SGRouteSolution *sol,
                                                      uint32_t vehicle_id);
int sg_request_emit_stops(const SGContext *ctx, uint32_t request_id,
                          SGRouteStop *stops_out, uint32_t *stop_count_out);
int sg_route_rebuild_vehicle_stop_state(const SGContext *ctx, SGRouteSolution *sol,
                                        uint32_t vehicle_id);
int sg_route_splice_stop(const SGContext *ctx, SGRouteSolution *sol,
                         uint32_t vehicle_id, uint32_t at,
                         const SGRouteStop *stop);
int sg_route_excise_stop(const SGContext *ctx, SGRouteSolution *sol,
                         uint32_t vehicle_id, uint32_t at);
double sg_route_objective_cost(uint32_t unassigned, uint32_t vehicles_used,
                               double total_distance);
int sg_route_solution_is_better(const void *candidate, const void *current_best,
                                 void *user_ctx);
void sg_scratch_init(SGContext *ctx);
void sg_scratch_free(SGContext *ctx);
void sg_solution_pool_drain(SGContext *ctx);

/* sg_undo.c */
void sg_undo_log_free(SGContext *ctx);
void sg_undo_log_reset_stats(SGContext *ctx);
int  sg_undo_begin(SGContext *ctx, SGRouteSolution *sol, uint32_t flags, SGUndoTx *tx);
int  sg_undo_touch_vehicle(SGContext *ctx, const SGRouteSolution *sol, SGUndoTx *tx,
                           uint32_t vehicle_id);
void sg_undo_commit(SGContext *ctx, SGUndoTx *tx);
void sg_undo_rollback(SGContext *ctx, SGRouteSolution *sol, SGUndoTx *tx);
int  sg_undo_solutions_equal(const SGContext *ctx, const SGRouteSolution *a,
                             const SGRouteSolution *b, int check_gen_monotonic,
                             char *diag, size_t diag_len);

/* sg_cost.c */
double sg_euclid(double ax, double ay, double bx, double by);
int32_t sg_clamp_priority(int32_t priority);
int64_t sg_abs_i64(int64_t value);
const SGRequestHint *sg_get_hint(const SGContext *ctx, uint32_t request_id);
const SGRequestRecord *sg_get_request_record(const SGContext *ctx, uint32_t request_id);
const SGTaskRecord *sg_get_task_record(const SGContext *ctx, uint32_t task_id);
int sg_request_time_midpoint(const SGContext *ctx, uint32_t request_id, int64_t *midpoint);
int sg_request_tw_width(const SGContext *ctx, uint32_t request_id, int32_t *width_out);
int sg_request_time_window_bounds(const SGContext *ctx, uint32_t request_id,
                                  int32_t *early_out, int32_t *late_out);
int sg_request_centroid(const SGContext *ctx, uint32_t request_id, double *x, double *y);
double sg_request_load_magnitude(const SGContext *ctx, uint32_t request_id);
double sg_request_priority_score(const SGContext *ctx, uint32_t request_id);
SGRequestKind sg_request_kind(const SGContext *ctx, uint32_t request_id);
double sg_request_abs_demand_at_dim(const SGContext *ctx, uint32_t request_id, uint32_t dim);
int sg_vehicle_start_end_locations(const SGContext *ctx, uint32_t vehicle_id,
                                   double *sx, double *sy, double *ex, double *ey);
double sg_vehicle_request_cost(const SGContext *ctx, uint32_t vehicle_id,
                               uint32_t request_id, double noise_scale);
int sg_request_best_k_costs(const SGContext *ctx, uint32_t request_id, int k,
                            double noise_scale, double *best_cost, double *kth_cost);
int sg_zone_distance_lookup(const SGContext *ctx, uint32_t zone_a, uint32_t zone_b,
                            double *distance);
double sg_zone_similarity(const SGContext *ctx, uint32_t zone_a, uint32_t zone_b);
double sg_priority_removal_score(const SGContext *ctx, int32_t priority);
double sg_zone_density_score(const SGContext *ctx, const SGBootstrapSolution *sol,
                             uint32_t request_id);
double sg_bootstrap_removal_cost(void *ctx, void *solution, uint32_t element_id);
double sg_route_removal_cost(void *ctx, void *solution, uint32_t element_id);
double sg_bootstrap_relatedness(void *ctx, uint32_t a, uint32_t b);
double sg_route_cluster_relatedness(void *ctx, uint32_t a, uint32_t b);
double sg_time_cluster_relatedness(void *ctx, uint32_t a, uint32_t b);
double sg_time_window_relatedness(void *ctx, uint32_t a, uint32_t b);
double sg_pd_shaw_relatedness(void *ctx, uint32_t a, uint32_t b);
double sg_route_shaw_relatedness(void *ctx, uint32_t a, uint32_t b);
double sg_criticality_removal_cost(void *ctx, void *solution, uint32_t element_id);
int sg_request_time_use_for_vehicle(const SGContext *ctx, uint32_t vehicle_id,
                                    uint32_t request_id, double *time_use_seconds);
void sg_compute_solution_route_metrics(const SGContext *ctx, const SGBootstrapSolution *sol,
                                       uint32_t *vehicles_used_out, double *total_distance_out);

/* sg_feasibility.c */
int sg_route_update_timing(const SGContext *ctx, SGRouteSolution *sol, uint32_t vehicle_id);
int sg_route_update_load(const SGContext *ctx, SGRouteSolution *sol, uint32_t vehicle_id);

/* Canonical per-DIMENSION capacity excess from a single trip's prefix-sum
   extremes (M1 feasibility authority). This is the atomic, drift-prone decision
   formula shared by every capacity check: the signed-load span rule
   (max_prefix - min_prefix) <= cap, with the first-trip initial_load branch
   checking the fixed-start lower (load must not drop below 0) and upper bounds.
   Returns the excess for one dimension (0.0 == within capacity). Callers compute
   pmin/pmax however suits them (scan a load_profile, or build a prefix inline)
   and funnel the verdict through here so the rule lives in exactly one place.
   Note: an infinite cap does NOT short-circuit the fixed-start lower bound; a
   caller that wants to skip infinite-cap dimensions entirely (e.g. the penalty
   calc) must guard with isfinite(cap) at its own call site. */
static inline double sg_cap_dim_excess(double pmin, double pmax, double cap,
                                       int fixed_start, double il) {
    if (fixed_start) {
        double excess = 0.0;
        if (il + pmin < -SG_DEMAND_TOLERANCE) {
            excess += -(il + pmin);
        }
        if (il + pmax > cap + SG_DEMAND_TOLERANCE) {
            excess += (il + pmax) - cap;
        }
        return excess;
    }
    return ((pmax - pmin) > cap + SG_DEMAND_TOLERANCE) ? (pmax - pmin) - cap : 0.0;
}

/* Canonical per-trip signed-load span capacity check (M1 feasibility authority;
   see docs/internals/surge-feasibility-authority.md). Given a load profile
   (prefix sums of demand that reset to 0 at each trip_start, so
   load_profile[lo]==0) scans the single trip occupying prefix indices [lo, hi]
   inclusive and returns the total capacity excess across dimensions
   (0.0 == feasible). Encodes the hard gate's rules exactly: per-trip
   signed-load span (max_prefix - min_prefix) <= cap, with the first-trip
   initial_load branch checking fixed-start lower/upper bounds; infinite caps
   are NOT span-skipped (an initial_load lower-bound breach is still reported).
   The single source of truth; sg_route_stop_sequence_feasible, the eject pass,
   the validator and the insertion evals' O(L) path all call this instead of
   re-deriving span math. */
double sg_cap_trip_excess(const SGContext *ctx, uint32_t vehicle_id,
                          const double *load_profile,
                          uint32_t lo, uint32_t hi, int is_first_trip);
ARStatus sg_route_apply_ranked_insertion(SGContext *ctx, SGRouteSolution *sol,
                                         uint32_t req, uint32_t vehicle_id,
                                         uint32_t pos, uint32_t pickup_pos,
                                         uint32_t delivery_pos, double route_distance);
int sg_route_eval_insertion_cached(const SGContext *ctx, const SGRouteSolution *sol,
                                   uint32_t request_id, uint32_t vehicle_id,
                                   uint32_t pos, double *score_out,
                                   double *new_route_distance_out);
int sg_route_eval_pd_best_insertion_cached(
    const SGContext *ctx, const SGRouteSolution *sol,
    uint32_t request_id, uint32_t vehicle_id,
    double *best_score_out, uint32_t *best_pickup_pos_out,
    uint32_t *best_delivery_pos_out, double *best_route_distance_out);
int sg_route_stop_sequence_feasible(const SGContext *ctx, uint32_t vehicle_id,
                                    const SGRouteStop *stops, uint32_t stop_count,
                                    double *distance_out);
/* As sg_route_stop_sequence_feasible, also reporting the shortest achievable
   duty (route duration with the best departure for a flexible-departure
   vehicle, the fixed-start duration otherwise) and whether only the
   max-duration limit was exceeded. min_duty_out may be NULL. */
int sg_route_stop_sequence_check(const SGContext *ctx, uint32_t vehicle_id,
                                 const SGRouteStop *stops, uint32_t stop_count,
                                 double *distance_out, double *min_duty_out);
int sg_route_sequence_feasible_distance(const SGContext *ctx, uint32_t vehicle_id,
                                        const uint32_t *request_ids, uint32_t request_count,
                                        double *distance_out, double *capacity_scratch);
int sg_route_eval_insertion(const SGContext *ctx, const SGRouteSolution *sol,
                            uint32_t request_id, uint32_t vehicle_id, uint32_t pos,
                            uint32_t *candidate_route, double *capacity_scratch,
                            double *score_out, double *new_route_distance_out);
void sg_loading_invalidate(SGContext *ctx);
void sg_loading_v2_report_invalidate(SGContext *ctx);
void sg_loading_v2_clear_error(SGContext *ctx);
int sg_loading_v2_apply_departure(const SGContext *ctx,uint32_t vehicle,double *time);
SGStatus sg_loading_model_validate(SGContext *ctx);
int sg_loading_stops_ok(const SGContext *ctx, uint32_t vehicle,
                       const SGRouteStop *stops, uint32_t count);
int sg_loading_insertion_ok(const SGContext *ctx, const SGRouteSolution *sol,
    uint32_t request, uint32_t vehicle, uint32_t position, int new_trip);
SGStatus sg_loading_round(const SGContext *ctx, uint32_t vehicle,
    const SGRouteStop *stops, uint32_t count, uint32_t trip,
    SGLoadingResult *result, uint32_t *requests, uint32_t *units);
ARStatus sg_route_apply_insertion_mode(const SGContext *ctx, SGRouteSolution *sol,
    uint32_t request_id, uint32_t vehicle_id, uint32_t pos,
    double new_route_distance, int new_trip);
ARStatus sg_route_apply_insertion(const SGContext *ctx, SGRouteSolution *sol,
                                  uint32_t request_id, uint32_t vehicle_id,
                                  uint32_t pos, double new_route_distance);
ARStatus sg_route_apply_pd_insertion(const SGContext *ctx, SGRouteSolution *sol,
                                     uint32_t request_id, uint32_t vehicle_id,
                                     uint32_t pickup_stop_pos, uint32_t delivery_stop_pos,
                                     double new_route_distance);
ARStatus sg_route_unassign_request(const SGContext *ctx, SGRouteSolution *sol,
                                   uint32_t request_id, double *capacity_scratch);
ARStatus sg_route_unassign_removed_requests(const SGContext *ctx, SGRouteSolution *sol,
                                            const uint32_t *removed_ids, int removed_count);
void sg_route_insert_request(uint32_t *route, uint32_t *route_len, uint32_t insert_pos,
                             uint32_t request_id);

/* sg_construct.c */
ARStatus sg_construct_state_init(const SGContext *ctx, SGConstructState *state);
void sg_construct_state_reset(SGConstructState *state);
int sg_construct_select_regret_request(const SGContext *ctx, const SGConstructState *state,
                                       const SGBootstrapSolution *sol, int regret_k,
                                       uint32_t *request_id_out, uint32_t *vehicle_id_out);
ARStatus sg_construct_initial_solution(SGContext *ctx, SGBootstrapSolution *sol);

/* sg_destroy.c */
ARStatus sg_unassign_removed_requests(SGBootstrapSolution *sol,
                                      const uint32_t *removed_ids, int removed_count);
ARStatus sg_destroy_random(void *op_ctx, void *solution, int count,
                           uint32_t *removed_ids, int *removed_count);
ARStatus sg_destroy_worst(void *op_ctx, void *solution, int count,
                          uint32_t *removed_ids, int *removed_count);
ARStatus sg_destroy_shaw(void *op_ctx, void *solution, int count,
                         uint32_t *removed_ids, int *removed_count);
ARStatus sg_destroy_criticality_worst(void *op_ctx, void *solution, int count,
                                      uint32_t *removed_ids, int *removed_count);
ARStatus sg_destroy_route_cluster(void *op_ctx, void *solution, int count,
                                  uint32_t *removed_ids, int *removed_count);
ARStatus sg_destroy_time_cluster(void *op_ctx, void *solution, int count,
                                 uint32_t *removed_ids, int *removed_count);
ARStatus sg_destroy_paired_shaw(void *op_ctx, void *solution, int count,
                                uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_random(void *op_ctx, void *solution, int count,
                                 uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_worst(void *op_ctx, void *solution, int count,
                                uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_shaw(void *op_ctx, void *solution, int count,
                               uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_criticality_worst(void *op_ctx, void *solution, int count,
                                            uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_route_cluster(void *op_ctx, void *solution, int count,
                                        uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_time_cluster(void *op_ctx, void *solution, int count,
                                       uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_route_removal(void *op_ctx, void *solution, int count,
                                        uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_time_window(void *op_ctx, void *solution, int count,
                                      uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_paired_shaw(void *op_ctx, void *solution, int count,
                                      uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_vehicle_target(void *op_ctx, void *solution, int count,
                                         uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_vehicle_empty(void *op_ctx, void *solution, int count,
                                        uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_string(void *op_ctx, void *solution, int count,
                                 uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_string_split(void *op_ctx, void *solution, int count,
                                        uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_vehicle_worst_cost(void *op_ctx, void *solution, int count,
                                              uint32_t *removed_ids, int *removed_count);
ARStatus sg_route_destroy_zone_ruin(void *op_ctx, void *solution, int count,
                                     uint32_t *removed_ids, int *removed_count);

/* sg_repair.c */
ARStatus sg_reinsert_removed_requests(SGBootstrapSolution *sol,
                                      const uint32_t *removed_ids, int removed_count);
ARStatus sg_repair_greedy_insertion(void *op_ctx, void *solution,
                                    const uint32_t *removed_ids, int removed_count);
ARStatus sg_repair_regret2(void *op_ctx, void *solution,
                           const uint32_t *removed_ids, int removed_count);
ARStatus sg_repair_regret3(void *op_ctx, void *solution,
                           const uint32_t *removed_ids, int removed_count);
ARStatus sg_repair_regret4(void *op_ctx, void *solution,
                           const uint32_t *removed_ids, int removed_count);
ARStatus sg_repair_noise_regret(void *op_ctx, void *solution,
                                const uint32_t *removed_ids, int removed_count);
ARStatus sg_repair_pair_sync(void *op_ctx, void *solution,
                             const uint32_t *removed_ids, int removed_count);
ARStatus sg_route_repair_greedy(void *op_ctx, void *solution,
                                const uint32_t *removed_ids, int removed_count);
ARStatus sg_route_repair_regret2(void *op_ctx, void *solution,
                                 const uint32_t *removed_ids, int removed_count);
ARStatus sg_route_repair_regret3(void *op_ctx, void *solution,
                                 const uint32_t *removed_ids, int removed_count);
ARStatus sg_route_repair_regret4(void *op_ctx, void *solution,
                                 const uint32_t *removed_ids, int removed_count);
ARStatus sg_route_repair_noise_regret(void *op_ctx, void *solution,
                                      const uint32_t *removed_ids, int removed_count);
ARStatus sg_route_repair_pair_sync(void *op_ctx, void *solution,
                                   const uint32_t *removed_ids, int removed_count);
ARStatus sg_route_repair_fill_greedy(SGContext *ctx, SGRouteSolution *sol, double noise_scale);
ARStatus sg_route_repair_fill_regret(SGContext *ctx, SGRouteSolution *sol,
                                     int regret_k, double noise_scale);
int sg_route_rank_insertions_for_request(SGContext *ctx, const SGRouteSolution *sol,
                                         uint32_t request_id, int regret_k,
                                         double noise_scale, double *best_score_out,
                                         double *kth_score_out, uint32_t *best_vehicle_out,
                                         uint32_t *best_pos_out,
                                         uint32_t *best_pickup_stop_pos_out,
                                         uint32_t *best_delivery_stop_pos_out,
                                         double *best_route_distance_out);

/* sg_postprocess.c */
void sg_route_educate(SGContext *ctx, SGRouteSolution *sol);
ARStatus sg_route_postprocess_reduce_vehicles(const SGContext *ctx, SGRouteSolution *sol);
ARStatus sg_route_postprocess_reduce_vehicles_relaxed(const SGContext *ctx,
                                                       SGRouteSolution *sol,
                                                       double distance_factor);
ARStatus sg_route_postprocess_ejection_reduce(const SGContext *ctx, SGRouteSolution *sol);
ARStatus sg_route_postprocess_polish_distance(const SGContext *ctx, SGRouteSolution *sol);
/* When config.hard_max_duration is set, eject requests from any route whose
 * exact duration exceeds the vehicle's max_duration until it is within the cap
 * (ejected requests go to the unassigned pool for the repair operators). The
 * greedy construction's time budget is approximate, so it can build over-cap
 * routes; this repairs them. No-op when hard_max_duration is off. */
ARStatus sg_route_postprocess_eject_over_duration(const SGContext *ctx, SGRouteSolution *sol);
/* When config.hard_capacity is set, eject requests from any trip whose demand
 * exceeds the vehicle capacity until it fits (ejected go to the unassigned
 * pool). No-op when hard_capacity is off. */
ARStatus sg_route_postprocess_eject_over_capacity(const SGContext *ctx, SGRouteSolution *sol);
/* When config.hard_time_windows is set, eject the worst-late stop from any route
 * that serves a stop past its tw_late, re-timing until none remain (ejected go to
 * the unassigned pool). No-op when hard_time_windows is off. */
ARStatus sg_route_postprocess_eject_over_tw(const SGContext *ctx, SGRouteSolution *sol);
int sg_route_try_pd_reorder_once(const SGContext *ctx, SGRouteSolution *sol);
int sg_route_try_2opt_intra_once(const SGContext *ctx, SGRouteSolution *sol);
int sg_route_try_pd_relocate_intra_once(const SGContext *ctx, SGRouteSolution *sol);
int sg_route_try_pd_relocate_once(const SGContext *ctx, SGRouteSolution *sol);
ARStatus sg_route_postprocess_intensify(const SGContext *ctx, SGRouteSolution *sol);
int sg_route_find_best_insertion_for_request(const SGContext *ctx, const SGRouteSolution *sol,
                                             uint32_t request_id, uint32_t forbidden_vehicle,
                                             uint32_t *best_vehicle_out,
                                             uint32_t *best_pos_out,
                                             uint32_t *best_pickup_pos_out,
                                             uint32_t *best_delivery_pos_out,
                                             double *best_route_distance_out);
int sg_route_find_best_insertion_no_new_vehicle(const SGContext *ctx, const SGRouteSolution *sol,
                                                uint32_t request_id,
                                                uint32_t empty_route_ok_vehicle,
                                                uint32_t *best_vehicle_out,
                                                uint32_t *best_pos_out,
                                                uint32_t *best_pickup_pos_out,
                                                uint32_t *best_delivery_pos_out,
                                                double *best_route_distance_out);
void sg_route_restore_from_backup(SGRouteSolution *sol, SGRouteSolution *backup);
void sg_route_restore_from_backup_ctx(SGContext *ctx, SGRouteSolution *sol, SGRouteSolution *backup);
int sg_try_place_with_ejection(const SGContext *ctx, SGRouteSolution *sol,
                               uint32_t req, int depth, uint32_t target_v,
                               uint8_t *chain_visited, int *budget,
                               SGBudgetProbe *time_probe);

/* sg_validate.c */
SGStatus sg_validate_plan_impl(SGContext *ctx, uint32_t num_routes, const SGPlanRoute *routes);
SGStatus sg_validate_plan_impl_with_trips(SGContext *ctx, uint32_t num_routes,
    const SGPlanRoute *routes, const uint8_t *const *trip_starts);

/* sg_penalty.c */
void sg_penalty_init_adaptive(SGPenaltyManager *mgr, double target_feasible,
                              double tolerance, double increase_factor,
                              double decrease_factor, double cost_scale);
void sg_penalty_init_progressive(SGPenaltyManager *mgr, double target_start,
                                 double target_end, double tolerance,
                                 double increase_factor, double decrease_factor,
                                 double cost_scale, uint32_t total_segments);
void sg_penalty_free(SGPenaltyManager *mgr);
int sg_solution_is_feasible(const SGRouteSolution *sol);
double sg_solution_total_violation(const SGRouteSolution *sol);

/* sg_solve.c */
void sg_adaptive_q_bounds(int num_requests, int config_q_min, int config_q_max,
                          int *q_min_out, int *q_max_out);
int sg_route_solver_eligible(const SGContext *ctx);
ARStatus sg_route_construct_solomon_i1(SGContext *ctx, SGRouteSolution *sol);
ARStatus sg_route_construct_tw_sorted(SGContext *ctx, SGRouteSolution *sol);

/* sg_concat.c — concatenation-based O(1) feasibility (capacity + timing) */
void sg_seg_concat_capacity(
    double left_delta, double left_min, double left_max,
    double right_delta, double right_min, double right_max,
    double *out_delta, double *out_min, double *out_max);
void sg_seg_init_single(const SGContext *ctx, const SGRouteStop *stop,
                        SGSegSummary *seg);
void sg_seg_concat_timing(const SGSegSummary *left, const SGSegSummary *right,
                          double link_travel_time, double link_travel_dist,
                          double link_setup_time,
                          SGSegSummary *out);
void sg_route_build_segments(const SGContext *ctx, SGRouteSolution *sol,
                              uint32_t vehicle_id);
int sg_route_check_capacity_concat(const SGContext *ctx, const SGRouteSolution *sol,
                                    uint32_t vehicle_id, uint32_t insert_stop_pos,
                                    const SGRouteStop *new_stops, uint32_t new_stop_count,
                                    uint8_t pen_enabled, double *violation_out);

/* Phase 3: O(1) concat pre-filtering for local search operators.
   Returns 1 if vehicle has valid timing segments (no break/multi-trip). */
static inline int sg_vehicle_has_timing_segments(const SGContext *ctx, uint32_t v) {
    return !ctx->vehicles[v].has_break_policy && !ctx->vehicles[v].has_multi_trip;
}

/* Build SGSegSummary for a stop sequence using a specific vehicle's travel profile.
   Used to rebuild a moved segment for the target vehicle in OR-opt/cross-exchange. */
void sg_build_segment_for_vehicle(const SGContext *ctx, const SGRouteStop *stops,
                                   uint32_t stop_count, uint32_t vehicle_id,
                                   SGSegSummary *out);

/* O(1) pre-filter for local search operators.
   Returns 1 = promising (proceed to O(L) confirmation), 0 = not applicable (fallback).
   When returning 1, *new_total_out is the estimated total distance after the move. */
int sg_concat_eval_or_opt(const SGContext *ctx, const SGRouteSolution *sol,
                           uint32_t va, uint32_t start, uint32_t k,
                           uint32_t vb, uint32_t ins,
                           double *new_total_out);
int sg_concat_eval_2opt_star(const SGContext *ctx, const SGRouteSolution *sol,
                              uint32_t va, uint32_t cut_a,
                              uint32_t vb, uint32_t cut_b,
                              double *new_total_out);
int sg_concat_eval_cross_exchange(const SGContext *ctx, const SGRouteSolution *sol,
                                   uint32_t va, uint32_t ia, uint32_t sa,
                                   uint32_t vb, uint32_t ib, uint32_t sb,
                                   double *new_total_out);
int sg_concat_eval_2opt_intra(const SGContext *ctx, const SGRouteSolution *sol,
                               uint32_t v, uint32_t rev_start, uint32_t rev_end,
                               double *new_dist_out);

/* Parent remains alive until every worker has joined. Cancellation never
 * depends on progress reporting, wall limits or physical-loading mode. */
static inline int sg_cancelled(const SGContext *ctx) {
    return atomic_load_explicit(&ctx->cancel_requested, memory_order_relaxed) ||
        (ctx->parent_cancel &&
         atomic_load_explicit(ctx->parent_cancel, memory_order_relaxed));
}

SGStatus sg_cancel_result(SGContext *ctx, SGStatus status);

/* sg_construct_cfrs.c */
uint32_t sg_estimate_min_vehicles(const SGContext *ctx);
ARStatus sg_construct_sweep_cfrs(SGContext *ctx, SGRouteSolution *sol);
ARStatus sg_construct_kmeans_tw(SGContext *ctx, SGRouteSolution *sol);
ARStatus sg_construct_by_method(SGContext *ctx, SGRouteSolution *sol, SGConstructMethod method);
void sg_compute_instance_features(const SGContext *ctx, SGInstanceFeatures *out);
uint32_t sg_cluster_tw_check(const SGContext *ctx, const uint32_t *requests,
                              uint32_t count, uint32_t vehicle_id);
ARStatus sg_construct_try_merge_routes(SGContext *ctx, SGRouteSolution *sol);
void sg_feature_strategy_order(const SGInstanceFeatures *f,
                                SGConstructMethod order[SG_CONSTRUCT_COUNT]);

#endif /* SURGE_SG_INTERNAL_H */
