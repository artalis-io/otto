/*
 * Deterministic tests for bounded transactional dirty-route undo (SGUndoLog / SGUndoTx).
 * Included directly into surge/tests/test_surge.c.
 */

static SGContext *dirty_undo_build_vrptw_ctx(uint32_t num_req, uint32_t num_veh,
                                             int max_iter, uint64_t seed,
                                             int with_extras) {
    SGContext *ctx = make_config(max_iter, seed);
    uint32_t depot, i, v;
    uint32_t c1 = 0, c2 = 0, c3 = 0, eg1 = 0, eg2 = 0;
    double dims[2];

    if (with_extras) {
        assert(sg_set_dimension_count(ctx, 2) == SG_STATUS_OK);
        assert(sg_add_commodity(ctx, &c1) == SG_STATUS_OK);
        assert(sg_add_commodity(ctx, &c2) == SG_STATUS_OK);
        assert(sg_add_commodity(ctx, &c3) == SG_STATUS_OK);
        assert(sg_commodity_set_conflict(ctx, c1, c2) == SG_STATUS_OK);
        assert(sg_add_exclusion_group(ctx, &eg1) == SG_STATUS_OK);
        assert(sg_add_exclusion_group(ctx, &eg2) == SG_STATUS_OK);
    }
    add_depot_with_location(ctx, &depot, 25.0, 25.0);

    for (v = 0; v < num_veh; v++) {
        uint32_t vid = sg_add_vehicle(ctx);
        assert(vid != UINT32_MAX);
        assert(sg_vehicle_set_depots(ctx, vid, depot, depot) == SG_STATUS_OK);
        assert(sg_vehicle_set_shift_time_window(ctx, vid, 0, 10000) == SG_STATUS_OK);
        if (with_extras) {
            dims[0] = 60.0;
            dims[1] = 80.0;
            assert(sg_vehicle_set_capacity(ctx, vid, dims, 2) == SG_STATUS_OK);
            assert(sg_vehicle_set_break_policy(ctx, vid, 400, 30) == SG_STATUS_OK);
            assert(sg_vehicle_set_max_total_work(ctx, vid, 5000) == SG_STATUS_OK);
        } else {
            double cap = 60.0;
            assert(sg_vehicle_set_capacity(ctx, vid, &cap, 1) == SG_STATUS_OK);
        }
    }

    for (i = 0; i < num_req; i++) {
        uint32_t req = sg_add_request(ctx);
        uint32_t task = sg_add_task(ctx, SG_TASK_DELIVERY);
        double angle = (double)i * 0.41;
        double radius = 6.0 + (double)(i % 5) * 4.0;
        double x = 25.0 + radius * cos(angle);
        double y = 25.0 + radius * sin(angle);
        int32_t tw_e = (int32_t)((i % 6) * 40);
        int32_t tw_l = tw_e + 1200;

        assert(sg_task_set_location(ctx, task, x, y) == SG_STATUS_OK);
        assert(sg_task_set_time_window(ctx, task, tw_e, tw_l) == SG_STATUS_OK);
        assert(sg_task_set_service_seconds(ctx, task, 20) == SG_STATUS_OK);
        if (with_extras) {
            dims[0] = -(5.0 + (double)(i % 4) * 2.0);
            dims[1] = -(4.0 + (double)(i % 3) * 3.0);
            assert(sg_task_set_demand(ctx, task, dims, 2) == SG_STATUS_OK);
        } else {
            double dem = -(5.0 + (double)(i % 4) * 2.0);
            assert(sg_task_set_demand(ctx, task, &dem, 1) == SG_STATUS_OK);
        }
        assert(sg_request_bind_delivery_task(ctx, req, task) == SG_STATUS_OK);
        if (with_extras) {
            uint32_t cid = (i % 3 == 0) ? c1 : ((i % 3 == 1) ? c2 : c3);
            assert(sg_request_set_commodity(ctx, req, cid) == SG_STATUS_OK);
            if (i < 2) {
                assert(sg_request_add_exclusion_group(ctx, req, eg1) == SG_STATUS_OK);
            } else if (i < 4) {
                assert(sg_request_add_exclusion_group(ctx, req, eg2) == SG_STATUS_OK);
            }
        }
    }

    assert(sg_validate_model(ctx) == SG_STATUS_OK);
    return ctx;
}

static SGContext *dirty_undo_build_pdptw_ctx(uint32_t num_pairs, uint32_t num_veh,
                                             int max_iter, uint64_t seed) {
    SGContext *ctx = make_config(max_iter, seed);
    uint32_t depot, i, v;

    add_depot_with_location(ctx, &depot, 20.0, 20.0);
    for (v = 0; v < num_veh; v++) {
        add_vehicle_with_depot(ctx, depot, 0, 12000, 80.0);
    }
    for (i = 0; i < num_pairs; i++) {
        double a = (double)i * 0.55;
        double px = 20.0 + (5.0 + (double)(i % 4) * 3.0) * cos(a);
        double py = 20.0 + (5.0 + (double)(i % 4) * 3.0) * sin(a);
        double dx = 20.0 + (6.0 + (double)((i + 2) % 4) * 3.0) * cos(a + 0.35);
        double dy = 20.0 + (6.0 + (double)((i + 2) % 4) * 3.0) * sin(a + 0.35);
        int32_t pe = (int32_t)((i % 5) * 30);
        add_pd_request(ctx, px, py, pe, pe + 1500, 15,
                       dx, dy, pe + 20, pe + 2500, 15,
                       6.0 + (double)(i % 3) * 2.0);
    }
    assert(sg_validate_model(ctx) == SG_STATUS_OK);
    return ctx;
}

static uint64_t dirty_undo_hash_solution(SGContext *ctx) {
    uint64_t h = 14695981039346656037ULL;
    uint32_t rc = sg_solution_get_route_count(ctx);
    uint32_t ri;
    h ^= (uint64_t)rc;
    h *= 1099511628211ULL;
    for (ri = 0; ri < rc; ri++) {
        uint32_t vid = sg_solution_get_route_vehicle_id(ctx, ri);
        uint32_t sc = sg_solution_get_route_stop_count(ctx, ri);
        uint32_t si;
        h ^= (uint64_t)vid + 0x9e3779b97f4a7c15ULL;
        h *= 1099511628211ULL;
        h ^= (uint64_t)sc;
        h *= 1099511628211ULL;
        for (si = 0; si < sc; si++) {
            SGSolutionStop stop;
            assert(sg_solution_get_route_stop(ctx, ri, si, &stop) == SG_STATUS_OK);
            h ^= (uint64_t)stop.request_id;
            h *= 1099511628211ULL;
            h ^= (uint64_t)stop.task_id;
            h *= 1099511628211ULL;
        }
    }
    return h;
}

static void dirty_undo_assert_drained(const SGContext *ctx) {
    assert(ctx->undo.depth == 0);
    assert(ctx->undo.fallback_depth == 0);
    assert(ctx->undo.buf == NULL);
    assert(ctx->undo.buf_used == 0);
    assert(ctx->undo.buf_cap == 0);
    assert(ctx->undo.base_buf == NULL);
    assert(ctx->undo.base_buf_used == 0);
    assert(ctx->undo.base_buf_cap == 0);
    assert(ctx->undo.veh_entries == NULL);
    assert(ctx->undo.num_veh_entries == 0);
    assert(ctx->undo.veh_entries_cap == 0);
    assert(ctx->undo.veh_stamp == NULL);
    assert(ctx->undo.veh_stamp_cap == 0);
    assert(ctx->undo.active_sol == NULL);
    assert(ctx->sol_pool.count == 0);
    assert(ctx->sol_pool.bytes == 0);
}

/* Populate a multi-route feasible SGRouteSolution directly for unit tests. */
static void dirty_undo_make_populated_solution(SGContext *ctx, SGRouteSolution *sol) {
    uint32_t r;
    assert(sg_route_solution_init(ctx, sol) == AR_STATUS_OK);
    for (r = 0; r < ctx->num_requests; r++) {
        uint32_t best_v = UINT32_MAX, best_pos = UINT32_MAX;
        uint32_t best_pp = UINT32_MAX, best_dp = UINT32_MAX;
        double best_dist = 0.0;
        if (sg_route_find_best_insertion_for_request(ctx, sol, r, UINT32_MAX,
                                                     &best_v, &best_pos,
                                                     &best_pp, &best_dp, &best_dist)) {
            if (best_pp != UINT32_MAX && best_dp != UINT32_MAX) {
                assert(sg_route_apply_pd_insertion(ctx, sol, r, best_v, best_pp,
                                                   best_dp, best_dist) == AR_STATUS_OK);
            } else {
                assert(sg_route_apply_insertion(ctx, sol, r, best_v, best_pos,
                                                best_dist) == AR_STATUS_OK);
            }
        }
    }
    assert(sol->base.num_assigned >= 6);
    assert(sol->vehicles_used >= 2);
}

/* 1. Successful commit, exact rollback, unassigned/base ordering, empty-route restoration */
static void test_dirty_undo_commit_and_exact_rollback(void) {
    SGContext *ctx = dirty_undo_build_vrptw_ctx(14, 4, 20, 101, 1);
    SGRouteSolution sol;
    SGRouteSolution *ref;
    SGUndoTx tx;
    char diag[128];
    uint32_t v0 = UINT32_MAX, v1 = UINT32_MAX, v;
    uint32_t req_move;

    sg_scratch_init(ctx);
    dirty_undo_make_populated_solution(ctx, &sol);

    for (v = 0; v < sol.num_vehicles; v++) {
        if (sol.route_lengths[v] > 0) {
            if (v0 == UINT32_MAX) v0 = v;
            else if (v1 == UINT32_MAX) { v1 = v; break; }
        }
    }
    assert(v0 != UINT32_MAX && v1 != UINT32_MAX);

    /* A. Exact rollback with SG_UNDO_WITH_BASE (including emptying v0 completely!) */
    ref = (SGRouteSolution *)sg_route_solution_copy(&sol, (void *)ctx);
    assert(ref != NULL);

    /* Attach a dummy report_flex_waited sidecar to confirm rollback cleans it */
    sol.report_flex_waited = (double *)calloc(1, sizeof(double));
    assert(sol.report_flex_waited != NULL);

    assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx) == 1);
    assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v0) == 1);
    assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v1) == 1);

    /* Unassign EVERY request from v0 (empties v0 to stop_len == 0) */
    {
        uint32_t len0 = sol.route_lengths[v0];
        uint32_t *ids = (uint32_t *)malloc((size_t)len0 * sizeof(uint32_t));
        assert(ids != NULL);
        memcpy(ids, sg_route_vehicle_ptr_const(&sol, v0), (size_t)len0 * sizeof(uint32_t));
        assert(sg_route_unassign_removed_requests(ctx, &sol, ids, (int)len0) == AR_STATUS_OK);
        assert(sol.route_lengths[v0] == 0);
        assert(sol.base.num_unassigned == ref->base.num_unassigned + len0);
        /* Also insert first unassigned request into v1 if feasible (grows v1 tail!) */
        {
            double sc = 0.0, nd = 0.0;
            uint32_t p;
            for (p = 0; p <= sol.route_lengths[v1]; p++) {
                if (sg_route_eval_insertion_cached(ctx, &sol, ids[0], v1, p, &sc, &nd)) {
                    assert(sg_route_apply_insertion(ctx, &sol, ids[0], v1, p, nd) == AR_STATUS_OK);
                    break;
                }
            }
        }
        free(ids);
    }

    sg_undo_rollback(ctx, &sol, &tx);
    assert(sol.report_flex_waited == NULL);
    assert(ctx->undo.depth == 0);
    assert(ctx->undo.buf_used == 0);
    assert(ctx->undo.num_veh_entries == 0);
    assert(sg_undo_solutions_equal(ctx, &sol, ref, 1, diag, sizeof(diag)) == 1);
    assert(sg_route_solution_validate(&sol, (void *)ctx) == 1);
    sg_route_solution_free(ref, (void *)ctx);

    /* B. SG_UNDO_VEHICLES_ONLY cross-vehicle request swap + trip_start rollback */
    {
        uint32_t r0 = sg_route_vehicle_ptr_const(&sol, v0)[0];
        uint32_t r1 = sg_route_vehicle_ptr_const(&sol, v1)[0];
        ref = (SGRouteSolution *)sg_route_solution_copy(&sol, (void *)ctx);
        assert(ref != NULL);

        assert(sg_undo_begin(ctx, &sol, SG_UNDO_VEHICLES_ONLY, &tx) == 1);
        assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v0) == 1);
        assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v1) == 1);
        /* Swap first requests between v0 and v1 + flip trip_start & request metadata */
        sg_route_vehicle_ptr(&sol, v0)[0] = r1;
        sg_route_vehicle_ptr(&sol, v1)[0] = r0;
        sol.route_request_trip_start[(size_t)v0 * sol.route_stride] = 1;
        sol.request_vehicle[r0] = v1;
        sol.request_pos[r0] = 0;
        sol.request_vehicle[r1] = v0;
        sol.request_pos[r1] = 0;
        sg_undo_rollback(ctx, &sol, &tx);

        assert(sg_undo_solutions_equal(ctx, &sol, ref, 1, diag, sizeof(diag)) == 1);
        assert(sg_route_solution_validate(&sol, (void *)ctx) == 1);
        sg_route_solution_free(ref, (void *)ctx);
    }

    /* C. Successful commit preserves mutation and clears undo working state */
    req_move = sg_route_vehicle_ptr_const(&sol, v0)[0];
    assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx) == 1);
    assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v0) == 1);
    assert(sg_route_unassign_removed_requests(ctx, &sol, &req_move, 1) == AR_STATUS_OK);
    sg_undo_commit(ctx, &tx);
    assert(ctx->undo.depth == 0);
    assert(ctx->undo.buf_used == 0);
    assert(ctx->undo.num_veh_entries == 0);
    assert(sol.base.assigned_flags[req_move] == 0);
    assert(sg_route_solution_validate(&sol, (void *)ctx) == 1);

    sg_route_solution_reset(&sol);
    sg_scratch_free(ctx);
    dirty_undo_assert_drained(ctx);
    sg_free(ctx);
}

/* 2. Repeated mutation of same route (dedup) & dynamic multi-route dirty-set expansion */
static void test_dirty_undo_dedup_and_dynamic_expansion(void) {
    SGContext *ctx = dirty_undo_build_vrptw_ctx(16, 4, 20, 202, 0);
    SGRouteSolution sol;
    SGRouteSolution *ref;
    SGUndoTx tx;
    char diag[128];
    uint32_t v;
    uint64_t snaps_before, dedups_before;

    sg_scratch_init(ctx);
    dirty_undo_make_populated_solution(ctx, &sol);
    ref = (SGRouteSolution *)sg_route_solution_copy(&sol, (void *)ctx);
    assert(ref != NULL);

    snaps_before = ctx->undo.veh_snapshots;
    dedups_before = ctx->undo.veh_dedup_hits;

    assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx) == 1);

    /* Touch every vehicle twice, mutating vehicle 0 multiple times in sequence */
    for (v = 0; v < sol.num_vehicles; v++) {
        assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v) == 1);
        assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v) == 1);
        if (sol.route_lengths[v] > 0) {
            uint32_t r0 = sg_route_vehicle_ptr_const(&sol, v)[0];
            assert(sg_route_unassign_removed_requests(ctx, &sol, &r0, 1) == AR_STATUS_OK);
            /* Re-touch after mutation: must deduplicate and preserve original snapshot */
            assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v) == 1);
            if (sol.route_lengths[v] > 0) {
                uint32_t r1 = sg_route_vehicle_ptr_const(&sol, v)[0];
                assert(sg_route_unassign_removed_requests(ctx, &sol, &r1, 1) == AR_STATUS_OK);
            }
        }
    }

    assert(ctx->undo.veh_snapshots == snaps_before + sol.num_vehicles);
    assert(ctx->undo.veh_dedup_hits >= dedups_before + sol.num_vehicles);

    sg_undo_rollback(ctx, &sol, &tx);
    assert(sg_undo_solutions_equal(ctx, &sol, ref, 1, diag, sizeof(diag)) == 1);

    sg_route_solution_free(ref, (void *)ctx);
    sg_route_solution_reset(&sol);
    sg_scratch_free(ctx);
    dirty_undo_assert_drained(ctx);
    sg_free(ctx);
}

/* 3. Nested savepoints: inner rollback, inner commit + outer rollback, depth & flag guards */
static void test_dirty_undo_nested_savepoints(void) {
    SGContext *ctx = dirty_undo_build_vrptw_ctx(14, 4, 20, 303, 0);
    SGRouteSolution sol;
    SGRouteSolution *ref_outer, *ref_after_v0;
    SGUndoTx tx0, tx1, tx2;
    char diag[128];
    uint32_t v0 = UINT32_MAX, v1 = UINT32_MAX, v;
    uint32_t r0, r1;

    sg_scratch_init(ctx);
    dirty_undo_make_populated_solution(ctx, &sol);
    for (v = 0; v < sol.num_vehicles; v++) {
        if (sol.route_lengths[v] >= 2) {
            if (v0 == UINT32_MAX) v0 = v;
            else if (v1 == UINT32_MAX) { v1 = v; break; }
        }
    }
    assert(v0 != UINT32_MAX && v1 != UINT32_MAX);

    ref_outer = (SGRouteSolution *)sg_route_solution_copy(&sol, (void *)ctx);
    assert(ref_outer != NULL);

    /* Outer tx0 mutates v0 */
    assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx0) == 1);
    assert(ctx->undo.depth == 1);
    assert(sg_undo_touch_vehicle(ctx, &sol, &tx0, v0) == 1);
    r0 = sg_route_vehicle_ptr_const(&sol, v0)[0];
    assert(sg_route_unassign_removed_requests(ctx, &sol, &r0, 1) == AR_STATUS_OK);

    ref_after_v0 = (SGRouteSolution *)sg_route_solution_copy(&sol, (void *)ctx);
    assert(ref_after_v0 != NULL);

    /* Inner tx1 mutates v0 AND v1, then rolls back -> must match ref_after_v0 */
    assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx1) == 1);
    assert(ctx->undo.depth == 2);
    assert(sg_undo_touch_vehicle(ctx, &sol, &tx1, v0) == 1);
    assert(sg_undo_touch_vehicle(ctx, &sol, &tx1, v1) == 1);
    r1 = sg_route_vehicle_ptr_const(&sol, v1)[0];
    assert(sg_route_unassign_removed_requests(ctx, &sol, &r1, 1) == AR_STATUS_OK);
    sg_undo_rollback(ctx, &sol, &tx1);
    assert(ctx->undo.depth == 1);
    assert(sg_undo_solutions_equal(ctx, &sol, ref_after_v0, 1, diag, sizeof(diag)) == 1);

    /* 3-level nested commit regression (review round 2):
     * tx0 already touched v0 (state S1 = ref_after_v0). Open tx1 WITHOUT touching v0,
     * open tx2 inside tx1, touch & mutate v0 (S1 -> S2), commit tx2 into tx1, then
     * roll back tx1 -> v0 MUST restore to S1 (not stay at S2!). */
    {
        SGUndoTx tx_mid, tx_grandchild;
        assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx_mid) == 1);
        assert(ctx->undo.depth == 2);
        assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx_grandchild) == 1);
        assert(ctx->undo.depth == 3);
        assert(sg_undo_touch_vehicle(ctx, &sol, &tx_grandchild, v0) == 1);
        if (sol.route_lengths[v0] > 0) {
            uint32_t r_extra = sg_route_vehicle_ptr_const(&sol, v0)[0];
            assert(sg_route_unassign_removed_requests(ctx, &sol, &r_extra, 1) == AR_STATUS_OK);
        }
        sg_undo_commit(ctx, &tx_grandchild);
        assert(ctx->undo.depth == 2);
        sg_undo_rollback(ctx, &sol, &tx_mid);
        assert(ctx->undo.depth == 1);
        assert(sg_undo_solutions_equal(ctx, &sol, ref_after_v0, 1, diag, sizeof(diag)) == 1);
    }

    /* Inner tx2 mutates v1 and COMMITS into still-open outer tx0 */
    assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx2) == 1);
    assert(sg_undo_touch_vehicle(ctx, &sol, &tx2, v1) == 1);
    r1 = sg_route_vehicle_ptr_const(&sol, v1)[0];
    assert(sg_route_unassign_removed_requests(ctx, &sol, &r1, 1) == AR_STATUS_OK);
    sg_undo_commit(ctx, &tx2);
    assert(ctx->undo.depth == 1);
    assert(sol.base.assigned_flags[r1] == 0);

    /* Enforce max_depth: set max_depth = 1 -> nested begin must cleanly fail (return 0) */
    ctx->undo.max_depth = 1;
    assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx1) == 0);
    assert(ctx->undo.depth == 1);
    ctx->undo.max_depth = 0;

    /* Nested child commits MUST reclaim base_buf_used in O(1) and compact
     * trailing redundant vehicle snapshots instead of leaking into log->buf. */
    {
        size_t base_before = ctx->undo.base_buf_used;
        size_t veh_before = ctx->undo.buf_used;
        uint32_t entries_before = ctx->undo.num_veh_entries;
        int rep;
        for (rep = 0; rep < 8; rep++) {
            assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx2) == 1);
            assert(sg_undo_touch_vehicle(ctx, &sol, &tx2, v0) == 1);
            sg_undo_commit(ctx, &tx2);
        }
        assert(ctx->undo.base_buf_used == base_before);
        assert(ctx->undo.buf_used == veh_before);
        assert(ctx->undo.num_veh_entries == entries_before);
    }

    /* Outer rollback MUST undo both committed inner tx2 (v1) AND outer tx0 (v0) */
    sg_undo_rollback(ctx, &sol, &tx0);
    assert(ctx->undo.depth == 0);
    assert(sg_undo_solutions_equal(ctx, &sol, ref_outer, 1, diag, sizeof(diag)) == 1);

    /* Enforce base-flag invariant: nested WITH_BASE inside VEHICLES_ONLY must fail */
    assert(sg_undo_begin(ctx, &sol, SG_UNDO_VEHICLES_ONLY, &tx0) == 1);
    assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx1) == 0);
    sg_undo_rollback(ctx, &sol, &tx0);

    sg_route_solution_free(ref_after_v0, (void *)ctx);
    sg_route_solution_free(ref_outer, (void *)ctx);
    sg_route_solution_reset(&sol);
    sg_scratch_free(ctx);
    dirty_undo_assert_drained(ctx);
    sg_free(ctx);
}

/* 4. OOM / byte-cap handling: outermost fallback AND mid-tx touch_vehicle failure */
static void test_dirty_undo_oom_cap_and_fallback(void) {
    SGContext *ctx = dirty_undo_build_vrptw_ctx(12, 3, 20, 404, 0);
    SGRouteSolution sol;
    SGRouteSolution *ref;
    SGUndoTx tx;
    char diag[128];
    uint32_t v0 = UINT32_MAX, v1 = UINT32_MAX, v;
    size_t used_after_v0;

    sg_scratch_init(ctx);
    dirty_undo_make_populated_solution(ctx, &sol);
    for (v = 0; v < sol.num_vehicles; v++) {
        if (sol.route_lengths[v] > 0) {
            if (v0 == UINT32_MAX) v0 = v;
            else if (v1 == UINT32_MAX) { v1 = v; break; }
        }
    }
    assert(v0 != UINT32_MAX && v1 != UINT32_MAX);
    ref = (SGRouteSolution *)sg_route_solution_copy(&sol, (void *)ctx);
    assert(ref != NULL);

    /* A. Outermost begin with tiny max_bytes falls back transparently to full copy */
    ctx->undo.max_bytes = 16;
    assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx) == 1);
    assert(tx.fallback != NULL);
    assert(ctx->undo.tx_fallbacks == 1);
    {
        uint32_t r0 = sg_route_vehicle_ptr_const(&sol, v0)[0];
        assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v0) == 1);
        assert(sg_route_unassign_removed_requests(ctx, &sol, &r0, 1) == AR_STATUS_OK);
    }
    sg_undo_rollback(ctx, &sol, &tx);
    assert(sg_undo_solutions_equal(ctx, &sol, ref, 1, diag, sizeof(diag)) == 1);

    /* B. First-touch cap boundary (base_bytes <= max_bytes < base_bytes + veh_bytes):
     *    outermost begin succeeds, first touch transparently promotes to full-copy fallback! */
    sg_undo_log_free(ctx);
    {
        size_t boundary_cap = (size_t)sol.base.total_requests * 24U + 64U;
        uint64_t fb_before = ctx->undo.tx_fallbacks;
        ctx->undo.max_bytes = boundary_cap;
        assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx) == 1);
        assert(tx.fallback == NULL);
        assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v0) == 1);
        assert(tx.fallback != NULL);
        assert(ctx->undo.tx_fallbacks == fb_before + 1U);
        assert(ctx->undo.depth == 0);
        assert(ctx->undo.fallback_depth == 1U);
        {
            uint32_t r0 = sg_route_vehicle_ptr_const(&sol, v0)[0];
            assert(sg_route_unassign_removed_requests(ctx, &sol, &r0, 1) == AR_STATUS_OK);
        }
        sg_undo_rollback(ctx, &sol, &tx);
        assert(ctx->undo.fallback_depth == 0);
        assert(sg_undo_solutions_equal(ctx, &sol, ref, 1, diag, sizeof(diag)) == 1);
    }

    /* C. Mid-transaction touch_vehicle hitting cap after v0 is already mutated:
     *    fails cleanly before mutating v1, and rollback restores v0 with zero allocation. */
    sg_undo_log_free(ctx);
    ctx->undo.max_bytes = 0;
    assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx) == 1);
    assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v0) == 1);
    used_after_v0 = ctx->undo.buf_used + ctx->undo.base_buf_used;
    assert(used_after_v0 > 0);
    {
        uint32_t r0 = sg_route_vehicle_ptr_const(&sol, v0)[0];
        assert(sg_route_unassign_removed_requests(ctx, &sol, &r0, 1) == AR_STATUS_OK);
    }
    /* Tighten cap to exact current used bytes so touching v1 must fail cleanly */
    ctx->undo.max_bytes = used_after_v0;
    assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v1) == 0);
    /* Rollback succeeds with zero allocation and restores v0 bit-for-bit */
    sg_undo_rollback(ctx, &sol, &tx);
    assert(sg_undo_solutions_equal(ctx, &sol, ref, 1, diag, sizeof(diag)) == 1);
    ctx->undo.max_bytes = 0;

    /* D. Unclamped route_break_count[v] > break_stride MUST NOT overflow/over-read
     *    on touch, grow, rollback, or sg_undo_solutions_equal (regression for review #1). */
    {
        uint32_t orig_bc = sol.route_break_count[v0];
        SGRouteSolution *ref_brk;

        /* Case 1: route already has break_count > break_stride at touch time */
        sol.route_break_count[v0] = sol.break_stride + 5U;
        ref_brk = (SGRouteSolution *)sg_route_solution_copy(&sol, (void *)ctx);
        assert(ref_brk != NULL);
        assert(sg_undo_begin(ctx, &sol, SG_UNDO_VEHICLES_ONLY, &tx) == 1);
        assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v0) == 1);
        sol.route_break_count[v0] = sol.break_stride + 12U;
        sg_undo_rollback(ctx, &sol, &tx);
        assert(sol.route_break_count[v0] == sol.break_stride + 5U);
        assert(sg_undo_solutions_equal(ctx, &sol, ref_brk, 1, diag, sizeof(diag)) == 1);
        sg_route_solution_free(ref_brk, (void *)ctx);

        /* Case 2: break_count starts <= break_stride and grows > break_stride during trial */
        sol.route_break_count[v0] = orig_bc;
        ref_brk = (SGRouteSolution *)sg_route_solution_copy(&sol, (void *)ctx);
        assert(ref_brk != NULL);
        assert(sg_undo_begin(ctx, &sol, SG_UNDO_VEHICLES_ONLY, &tx) == 1);
        assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v0) == 1);
        sol.route_break_count[v0] = sol.break_stride + 9U;
        sg_undo_rollback(ctx, &sol, &tx);
        assert(sol.route_break_count[v0] == orig_bc);
        assert(sg_undo_solutions_equal(ctx, &sol, ref_brk, 1, diag, sizeof(diag)) == 1);
        sg_route_solution_free(ref_brk, (void *)ctx);
    }

    sg_route_solution_free(ref, (void *)ctx);
    sg_route_solution_reset(&sol);
    sg_scratch_free(ctx);
    dirty_undo_assert_drained(ctx);
    sg_free(ctx);
}

/* 5. Objective, feasibility cache (SGInsertionCache) & monotonic route_generation */
static void test_dirty_undo_generation_and_cache_invalidation(void) {
    SGContext *ctx = dirty_undo_build_vrptw_ctx(12, 3, 20, 505, 0);
    SGRouteSolution sol;
    SGUndoTx tx;
    uint32_t v0 = UINT32_MAX, v;
    uint64_t gen_before, gen_mutated;
    double cost_before;

    ctx->config.use_insertion_cache = true;
    sg_scratch_init(ctx);
    assert(ctx->scratch.insertion_cache != NULL);
    dirty_undo_make_populated_solution(ctx, &sol);

    for (v = 0; v < sol.num_vehicles; v++) {
        if (sol.route_lengths[v] > 0) { v0 = v; break; }
    }
    assert(v0 != UINT32_MAX);
    gen_before = sol.route_generation[v0];
    cost_before = sg_route_solution_cost(&sol, (void *)ctx);

    /* Case A: No SGInsertionCache write during trial -> exact generation restored
     * so valid pre-transaction cache entries remain hits (bit-identical RNG). */
    assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx) == 1);
    assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v0) == 1);
    {
        uint32_t r0 = sg_route_vehicle_ptr_const(&sol, v0)[0];
        assert(sg_route_unassign_removed_requests(ctx, &sol, &r0, 1) == AR_STATUS_OK);
        assert(sol.route_generation[v0] > gen_before);
    }
    sg_undo_rollback(ctx, &sol, &tx);
    assert(sol.route_generation[v0] == gen_before);

    /* Case B: SGInsertionCache written during aborted trial (ic->misses++) ->
     * generation MUST advance strictly past gen_mutated to invalidate poisoned entries. */
    assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx) == 1);
    assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v0) == 1);
    {
        uint32_t r0 = sg_route_vehicle_ptr_const(&sol, v0)[0];
        SGInsertionCache *ic = ctx->scratch.insertion_cache;
        SGInsertionCacheEntry *ce;

        assert(sg_route_unassign_removed_requests(ctx, &sol, &r0, 1) == AR_STATUS_OK);
        gen_mutated = sol.route_generation[v0];
        assert(gen_mutated > gen_before);

        /* Poison SGInsertionCache at the mutated generation to simulate a cache write
         * performed during the aborted trial. */
        ce = &ic->entries[(size_t)r0 * ic->max_vehicles + v0];
        ce->generation = gen_mutated;
        ce->penalty_gen = ic->penalty_gen;
        ce->score = -99999.0;
        ce->feasible = 1;
        ic->misses++;
    }

    sg_undo_rollback(ctx, &sol, &tx);

    /* Generation MUST advance strictly past gen_mutated so the poisoned cache
     * entry from the rolled-back route can NEVER collide on reuse! */
    assert(sol.route_generation[v0] > gen_mutated);
    assert(fabs(sg_route_solution_cost(&sol, (void *)ctx) - cost_before) <= 1e-12);
    assert(sg_route_solution_validate(&sol, (void *)ctx) == 1);

    /* Case C: Repeat in fallback mode (force_fallback = 1) with cache write:
     * fallback rollback MUST also advance route_generation[v0] strictly past gen_mutated. */
    gen_before = sol.route_generation[v0];
    ctx->undo.force_fallback = 1;
    assert(sg_undo_begin(ctx, &sol, SG_UNDO_WITH_BASE, &tx) == 1);
    assert(tx.fallback != NULL);
    assert(sg_undo_touch_vehicle(ctx, &sol, &tx, v0) == 1);
    {
        uint32_t r0 = sg_route_vehicle_ptr_const(&sol, v0)[0];
        assert(sg_route_unassign_removed_requests(ctx, &sol, &r0, 1) == AR_STATUS_OK);
        gen_mutated = sol.route_generation[v0];
        assert(gen_mutated > gen_before);
        ctx->scratch.insertion_cache->misses++;
    }
    sg_undo_rollback(ctx, &sol, &tx);
    ctx->undo.force_fallback = 0;
    assert(sol.route_generation[v0] > gen_mutated);
    assert(fabs(sg_route_solution_cost(&sol, (void *)ctx) - cost_before) <= 1e-12);
    assert(sg_route_solution_validate(&sol, (void *)ctx) == 1);

    sg_route_solution_reset(&sol);
    sg_scratch_free(ctx);
    dirty_undo_assert_drained(ctx);
    sg_free(ctx);
}

/* 6. End-to-end differential equivalence: dirty-route undo vs full-backup fallback */
static void test_dirty_undo_ls_differential_vrptw_and_pdptw(void) {
    /* A. VRPTW with multi-dim capacity, breaks, commodities, exclusions */
    {
        SGContext *ctx_undo = dirty_undo_build_vrptw_ctx(24, 6, 120, 606, 1);
        SGContext *ctx_full = dirty_undo_build_vrptw_ctx(24, 6, 120, 606, 1);
        ctx_full->undo.force_fallback = 1;

        assert(sg_solve(ctx_undo) == SG_STATUS_OK);
        assert(sg_solve(ctx_full) == SG_STATUS_OK);

        assert(ctx_undo->undo.tx_begins > 0);
        assert(ctx_undo->undo.veh_snapshots > 0);
        assert(ctx_undo->undo.tx_fallbacks == 0);
        assert(ctx_full->undo.tx_fallbacks > 0);
        assert(ctx_full->undo.veh_snapshots == 0);

        assert(sg_get_unassigned(ctx_undo) == sg_get_unassigned(ctx_full));
        assert(sg_get_used_vehicle_count(ctx_undo) == sg_get_used_vehicle_count(ctx_full));
        assert(fabs(sg_get_total_distance(ctx_undo) - sg_get_total_distance(ctx_full)) <= 1e-12);
        assert(dirty_undo_hash_solution(ctx_undo) == dirty_undo_hash_solution(ctx_full));

        dirty_undo_assert_drained(ctx_undo);
        dirty_undo_assert_drained(ctx_full);
        sg_free(ctx_undo);
        sg_free(ctx_full);
    }

    /* B. PDPTW exercising PD-aware local search (2opt_intra, pd_relocate*, pd_reorder) */
    {
        SGContext *ctx_undo = dirty_undo_build_pdptw_ctx(14, 5, 120, 707);
        SGContext *ctx_full = dirty_undo_build_pdptw_ctx(14, 5, 120, 707);
        ctx_full->undo.force_fallback = 1;

        assert(sg_solve(ctx_undo) == SG_STATUS_OK);
        assert(sg_solve(ctx_full) == SG_STATUS_OK);

        assert(ctx_undo->undo.tx_begins > 0);
        assert(ctx_undo->undo.tx_fallbacks == 0);
        assert(sg_get_unassigned(ctx_undo) == sg_get_unassigned(ctx_full));
        assert(sg_get_used_vehicle_count(ctx_undo) == sg_get_used_vehicle_count(ctx_full));
        assert(fabs(sg_get_total_distance(ctx_undo) - sg_get_total_distance(ctx_full)) <= 1e-12);
        assert(dirty_undo_hash_solution(ctx_undo) == dirty_undo_hash_solution(ctx_full));

        dirty_undo_assert_drained(ctx_undo);
        dirty_undo_assert_drained(ctx_full);
        sg_free(ctx_undo);
        sg_free(ctx_full);
    }
}

/* 7. Cancellation during solve leaves 0 B retained in undo log & pool */
static int dirty_undo_cancel_cb(const SGStats *stats, void *user_data) {
    SGContext *ctx = (SGContext *)user_data;
    if (stats && stats->iterations >= 5) {
        sg_cancel(ctx);
        return 0;
    }
    return 1;
}

static void test_dirty_undo_cancel_and_zero_retention(void) {
    SGContext *ctx = dirty_undo_build_vrptw_ctx(20, 5, 500, 808, 0);
    SGStatus st;

    assert(sg_set_progress_callback(ctx, dirty_undo_cancel_cb, ctx) == SG_STATUS_OK);
    st = sg_solve(ctx);
    assert(st == SG_STATUS_LIMIT || st == SG_STATUS_OK);
    dirty_undo_assert_drained(ctx);
    sg_free(ctx);
}

#ifdef SG_HAS_THREADS
/* 8. Context cloning & parallel execution isolation (TSan-safe) */
static void test_dirty_undo_parallel_clone_isolation(void) {
    SGContext *ctx = dirty_undo_build_vrptw_ctx(24, 6, 80, 909, 0);
    SGPopulationConfig pop_cfg;

    assert(sg_solve_parallel(ctx, 2) == SG_STATUS_OK);
    assert(sg_get_unassigned(ctx) == 0);
    dirty_undo_assert_drained(ctx);

    memset(&pop_cfg, 0, sizeof(pop_cfg));
    pop_cfg.num_threads = 2;
    pop_cfg.population_size = 4;
    pop_cfg.num_generations = 2;
    assert(sg_solve_population(ctx, &pop_cfg) == SG_STATUS_OK);
    assert(sg_get_unassigned(ctx) == 0);
    dirty_undo_assert_drained(ctx);
    sg_free(ctx);
}
#endif

/* 9. Ejection-chain rollback & differential equivalence (multi-depth chains) */
static void test_dirty_undo_ejection_chain_rollback(void) {
    SGContext *ctx_undo = dirty_undo_build_vrptw_ctx(22, 6, 40, 1001, 0);
    SGContext *ctx_full = dirty_undo_build_vrptw_ctx(22, 6, 40, 1001, 0);
    SGRouteSolution sol_undo, sol_full;
    char diag[128];
    uint32_t v;

    /* Set positive fixed cost so ejection_reduce attempts vehicle elimination */
    for (v = 0; v < 6; v++) {
        assert(sg_vehicle_set_costs(ctx_undo, v, 500.0, 1.0, 0.0) == SG_STATUS_OK);
        assert(sg_vehicle_set_costs(ctx_full, v, 500.0, 1.0, 0.0) == SG_STATUS_OK);
    }

    ctx_full->undo.force_fallback = 1;
    sg_scratch_init(ctx_undo);
    sg_scratch_init(ctx_full);
    dirty_undo_make_populated_solution(ctx_undo, &sol_undo);
    dirty_undo_make_populated_solution(ctx_full, &sol_full);

    assert(sg_route_postprocess_ejection_reduce(ctx_undo, &sol_undo) == AR_STATUS_OK);
    assert(sg_route_postprocess_ejection_reduce(ctx_full, &sol_full) == AR_STATUS_OK);

    assert(ctx_undo->undo.tx_begins > 0);
    assert(ctx_undo->undo.tx_rollbacks > 0);
    assert(ctx_undo->undo.veh_snapshots > 0);
    assert(ctx_undo->undo.peak_depth >= 2U);
    assert(ctx_undo->undo.tx_fallbacks == 0);
    assert(ctx_undo->undo.depth == 0);
    assert(ctx_undo->undo.buf_used == 0);
    assert(ctx_undo->undo.base_buf_used == 0);
    assert(ctx_full->undo.tx_fallbacks > 0);

    assert(sg_undo_solutions_equal(ctx_undo, &sol_undo, &sol_full, 0, diag, sizeof(diag)) == 1);
    assert(sg_route_solution_validate(&sol_undo, (void *)ctx_undo) == 1);

    sg_route_solution_reset(&sol_undo);
    sg_route_solution_reset(&sol_full);
    sg_scratch_free(ctx_undo);
    sg_scratch_free(ctx_full);
    dirty_undo_assert_drained(ctx_undo);
    dirty_undo_assert_drained(ctx_full);
    sg_free(ctx_undo);
    sg_free(ctx_full);
}

/* 10. Vehicle reduction (strict + relaxed, pair + single) differential equivalence */
static void test_dirty_undo_vehicle_reduction_differential(void) {
    SGContext *ctx_undo = dirty_undo_build_vrptw_ctx(20, 6, 40, 1102, 1);
    SGContext *ctx_full = dirty_undo_build_vrptw_ctx(20, 6, 40, 1102, 1);
    SGRouteSolution sol_undo, sol_full;
    char diag[128];
    uint32_t v;

    for (v = 0; v < 6; v++) {
        assert(sg_vehicle_set_costs(ctx_undo, v, 500.0, 1.0, 0.0) == SG_STATUS_OK);
        assert(sg_vehicle_set_costs(ctx_full, v, 500.0, 1.0, 0.0) == SG_STATUS_OK);
    }

    ctx_full->undo.force_fallback = 1;
    sg_scratch_init(ctx_undo);
    sg_scratch_init(ctx_full);
    dirty_undo_make_populated_solution(ctx_undo, &sol_undo);
    dirty_undo_make_populated_solution(ctx_full, &sol_full);

    assert(sg_route_postprocess_reduce_vehicles(ctx_undo, &sol_undo) == AR_STATUS_OK);
    assert(sg_route_postprocess_reduce_vehicles(ctx_full, &sol_full) == AR_STATUS_OK);
    assert(sg_undo_solutions_equal(ctx_undo, &sol_undo, &sol_full, 0, diag, sizeof(diag)) == 1);

    assert(sg_route_postprocess_reduce_vehicles_relaxed(ctx_undo, &sol_undo, 1.35) == AR_STATUS_OK);
    assert(sg_route_postprocess_reduce_vehicles_relaxed(ctx_full, &sol_full, 1.35) == AR_STATUS_OK);
    assert(sg_undo_solutions_equal(ctx_undo, &sol_undo, &sol_full, 0, diag, sizeof(diag)) == 1);

    assert(ctx_undo->undo.tx_begins > 0);
    assert(ctx_undo->undo.tx_fallbacks == 0);
    assert(ctx_undo->undo.depth == 0);
    assert(sg_route_solution_validate(&sol_undo, (void *)ctx_undo) == 1);

    sg_route_solution_reset(&sol_undo);
    sg_route_solution_reset(&sol_full);
    sg_scratch_free(ctx_undo);
    sg_scratch_free(ctx_full);
    dirty_undo_assert_drained(ctx_undo);
    dirty_undo_assert_drained(ctx_full);
    sg_free(ctx_undo);
    sg_free(ctx_full);
}

/* 11. Ejection-chain behavior under tight undo byte-cap & depth-cap (no corruption) */
static void test_dirty_undo_ejection_oom_and_depth_cap(void) {
    SGContext *ctx = dirty_undo_build_vrptw_ctx(18, 5, 40, 1203, 0);
    SGRouteSolution sol;
    uint32_t v;

    for (v = 0; v < 5; v++) {
        assert(sg_vehicle_set_costs(ctx, v, 500.0, 1.0, 0.0) == SG_STATUS_OK);
    }

    sg_scratch_init(ctx);
    dirty_undo_make_populated_solution(ctx, &sol);

    /* Force tight depth limit (2): nested ejection chains beyond depth 2 refuse
     * cleanly and roll back without corrupting solution or outer transaction. */
    ctx->undo.max_depth = 2;
    assert(sg_route_postprocess_ejection_reduce(ctx, &sol) == AR_STATUS_OK);
    assert(ctx->undo.depth == 0);
    assert(ctx->undo.buf_used == 0);
    assert(sg_route_solution_validate(&sol, (void *)ctx) == 1);
    ctx->undo.max_depth = 0;

    /* Force tiny byte cap (64 B): outermost frames fall back cleanly to full copy. */
    sg_undo_log_free(ctx);
    ctx->undo.max_bytes = 64;
    assert(sg_route_postprocess_ejection_reduce(ctx, &sol) == AR_STATUS_OK);
    assert(ctx->undo.depth == 0);
    assert(ctx->undo.fallback_depth == 0);
    assert(ctx->undo.tx_fallbacks > 0);
    assert(sg_route_solution_validate(&sol, (void *)ctx) == 1);

    /* Force boundary cap [base_bytes, base_bytes + veh_bytes): begin succeeds in
     * log mode and first touch transparently promotes to full-copy fallback (review #5). */
    sg_undo_log_free(ctx);
    {
        uint64_t fb_before = ctx->undo.tx_fallbacks;
        ctx->undo.max_bytes = (size_t)sol.base.total_requests * 24U + 64U;
        assert(sg_route_postprocess_ejection_reduce(ctx, &sol) == AR_STATUS_OK);
        assert(ctx->undo.depth == 0);
        assert(ctx->undo.fallback_depth == 0);
        assert(ctx->undo.tx_fallbacks > fb_before);
        assert(sg_route_solution_validate(&sol, (void *)ctx) == 1);
    }

    /* Force mid-chain cap (~base + 1-2 vehicles): outer tx succeeds in log mode,
     * deeper nested chains hit cap cleanly without corrupting outer rollback. */
    sg_undo_log_free(ctx);
    ctx->undo.max_bytes = 8192U;
    assert(sg_route_postprocess_ejection_reduce(ctx, &sol) == AR_STATUS_OK);
    assert(ctx->undo.depth == 0);
    assert(ctx->undo.fallback_depth == 0);
    assert(sg_route_solution_validate(&sol, (void *)ctx) == 1);
    ctx->undo.max_bytes = 0;

    sg_route_solution_reset(&sol);
    sg_scratch_free(ctx);
    dirty_undo_assert_drained(ctx);
    sg_free(ctx);
}

/* 12. sg_repair_ejection_fallback + SGInsertionCache + noise-regret differential (review #2 & #6) */
static void test_dirty_undo_repair_ejection_fallback_cache_noise(void) {
    /* Tight-capacity multi-vehicle VRPTW with insertion cache enabled so repair
     * invokes sg_repair_ejection_fallback + noise-regret across ALNS iterations. */
    SGContext *ctx_undo = dirty_undo_build_vrptw_ctx(28, 5, 160, 1304, 0);
    SGContext *ctx_full = dirty_undo_build_vrptw_ctx(28, 5, 160, 1304, 0);
    uint32_t v;

    for (v = 0; v < 5; v++) {
        double tight_cap = 48.0;
        assert(sg_vehicle_set_capacity(ctx_undo, v, &tight_cap, 1) == SG_STATUS_OK);
        assert(sg_vehicle_set_capacity(ctx_full, v, &tight_cap, 1) == SG_STATUS_OK);
        assert(sg_vehicle_set_costs(ctx_undo, v, 200.0, 1.0, 0.0) == SG_STATUS_OK);
        assert(sg_vehicle_set_costs(ctx_full, v, 200.0, 1.0, 0.0) == SG_STATUS_OK);
    }

    ctx_undo->config.use_insertion_cache = true;
    ctx_full->config.use_insertion_cache = true;
    ctx_full->undo.force_fallback = 1;
    assert(sg_validate_model(ctx_undo) == SG_STATUS_OK);
    assert(sg_validate_model(ctx_full) == SG_STATUS_OK);

    {
        SGStatus st_u = sg_solve(ctx_undo);
        SGStatus st_f = sg_solve(ctx_full);
        assert(st_u == SG_STATUS_OK);
        assert(st_f == SG_STATUS_OK);
    }

    assert(ctx_undo->undo.tx_begins > 0);
    assert(ctx_undo->undo.tx_rollbacks > 0);
    assert(ctx_undo->undo.peak_depth >= 2U);
    assert(ctx_undo->undo.tx_fallbacks == 0);
    assert(ctx_full->undo.tx_fallbacks > 0);

    assert(sg_get_unassigned(ctx_undo) == sg_get_unassigned(ctx_full));
    assert(sg_get_used_vehicle_count(ctx_undo) == sg_get_used_vehicle_count(ctx_full));
    assert(fabs(sg_get_total_distance(ctx_undo) - sg_get_total_distance(ctx_full)) <= 1e-12);
    assert(dirty_undo_hash_solution(ctx_undo) == dirty_undo_hash_solution(ctx_full));

    dirty_undo_assert_drained(ctx_undo);
    dirty_undo_assert_drained(ctx_full);
    sg_free(ctx_undo);
    sg_free(ctx_full);
}
