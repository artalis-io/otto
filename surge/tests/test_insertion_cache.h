/*
 * Deterministic regression tests for SGInsertionCache invalidation invariants
 * (Issue #274):
 *   1. Intra-route education (sg_educate_2opt_intra, sg_educate_or_opt_intra)
 *   2. Intensify operators (commit invalidates; rejected SGUndoTx does not
 *      spuriously bump route_generation)
 *   3. Penalty-mode transition (enabled=1 -> enabled=0 strict rejection)
 *   4. Cross-solution rejected-candidate collision prevention (next_route_gen)
 *   5. Multi-strategy construction isolation (sol vs alt)
 */

static SGContext *ic_build_crossing_ctx(void) {
    SGContext *ctx = sg_create();
    SGConfig cfg;
    uint32_t depot, v;
    double cap = 100.0;
    const double xs[5] = { 0.0, 10.0, 10.0,  0.0,  5.0 };
    const double ys[5] = {10.0,  0.0, 10.0,  2.0,  9.5 };
    int i;

    assert(ctx != NULL);
    sg_config_default(&cfg);
    cfg.seed = 42;
    cfg.deterministic = 1;
    cfg.use_insertion_cache = true;
    assert(sg_set_config(ctx, &cfg) == SG_STATUS_OK);

    depot = sg_add_depot(ctx);
    assert(depot != UINT32_MAX);
    assert(sg_depot_set_location(ctx, depot, 0.0, 0.0) == SG_STATUS_OK);
    assert(sg_depot_set_time_window(ctx, depot, 0, 10000) == SG_STATUS_OK);

    v = sg_add_vehicle(ctx);
    assert(v != UINT32_MAX);
    assert(sg_vehicle_set_depots(ctx, v, depot, depot) == SG_STATUS_OK);
    assert(sg_vehicle_set_shift_time_window(ctx, v, 0, 10000) == SG_STATUS_OK);
    assert(sg_vehicle_set_capacity(ctx, v, &cap, 1) == SG_STATUS_OK);

    for (i = 0; i < 5; i++) {
        uint32_t req = sg_add_request(ctx);
        uint32_t task = sg_add_task(ctx, SG_TASK_DELIVERY);
        double dem = -5.0;
        assert(req != UINT32_MAX && task != UINT32_MAX);
        assert(sg_task_set_location(ctx, task, xs[i], ys[i]) == SG_STATUS_OK);
        assert(sg_task_set_time_window(ctx, task, 0, 10000) == SG_STATUS_OK);
        assert(sg_task_set_service_seconds(ctx, task, 10) == SG_STATUS_OK);
        assert(sg_task_set_demand(ctx, task, &dem, 1) == SG_STATUS_OK);
        assert(sg_request_bind_delivery_task(ctx, req, task) == SG_STATUS_OK);
    }
    assert(sg_validate_model(ctx) == SG_STATUS_OK);
    assert(sg_prepare_travel(ctx) == SG_STATUS_OK);
    return ctx;
}

static void ic_populate_crossing_route(SGContext *ctx, SGRouteSolution *sol) {
    uint32_t r;
    assert(sg_route_solution_init(ctx, sol) == AR_STATUS_OK);
    for (r = 0; r < 4; r++) {
        double sc = 0.0, nd = 0.0;
        assert(sg_route_eval_insertion_cached(ctx, sol, r, 0, r, &sc, &nd) == 1);
        assert(sg_route_apply_insertion(ctx, sol, r, 0, r, nd) == AR_STATUS_OK);
    }
}

static void ic_assert_cached_matches_fresh(SGContext *ctx, SGRouteSolution *sol,
                                           uint32_t probe_req) {
    SGInsertionCache *ic = ctx->scratch.insertion_cache;
    double c_best = 0.0, c_kth = 0.0, c_dist = 0.0;
    double f_best = 0.0, f_kth = 0.0, f_dist = 0.0;
    uint32_t c_v = UINT32_MAX, c_p = UINT32_MAX, c_pp = UINT32_MAX, c_dp = UINT32_MAX;
    uint32_t f_v = UINT32_MAX, f_p = UINT32_MAX, f_pp = UINT32_MAX, f_dp = UINT32_MAX;
    int c_ok, f_ok;

    assert(ic != NULL);
    c_ok = sg_route_rank_insertions_for_request(ctx, sol, probe_req, 1, 0.0,
                                                &c_best, &c_kth, &c_v, &c_p,
                                                &c_pp, &c_dp, &c_dist);
    ctx->scratch.insertion_cache = NULL;
    f_ok = sg_route_rank_insertions_for_request(ctx, sol, probe_req, 1, 0.0,
                                                &f_best, &f_kth, &f_v, &f_p,
                                                &f_pp, &f_dp, &f_dist);
    ctx->scratch.insertion_cache = ic;

    assert(c_ok == f_ok);
    if (c_ok) {
        assert(c_v == f_v);
        assert(c_p == f_p);
        assert(c_pp == f_pp);
        assert(c_dp == f_dp);
        assert(fabs(c_dist - f_dist) <= 1e-9);
        assert(fabs(c_best - f_best) <= 1e-9);
    }
}

/* 1. sg_route_educate (2-opt / OR-opt) invalidates SGInsertionCache on commit */
static void test_insertion_cache_educate_invalidation(void) {
    SGContext *ctx = ic_build_crossing_ctx();
    SGRouteSolution sol;
    SGInsertionCache *ic;
    uint64_t mod_word = 1ULL;
    uint64_t gen_before, hits_before;
    double rdist_before;

    sg_scratch_init(ctx);
    ic = ctx->scratch.insertion_cache;
    assert(ic != NULL);
    ic_populate_crossing_route(ctx, &sol);

    rdist_before = sol.route_distance[0];
    gen_before = sol.route_generation[0];

    /* Populate cache for probe request 4 against pre-educate route */
    ic_assert_cached_matches_fresh(ctx, &sol, 4);

    /* Run education in Phase 2 (2-opt reverses crossing segment) */
    ctx->current_phase = SG_PHASE_2_POLISH;
    ctx->modified_vehicles = &mod_word;
    ctx->modified_vehicles_words = 1;
    sg_route_educate(ctx, &sol);
    ctx->modified_vehicles = NULL;
    ctx->modified_vehicles_words = 0;

    assert(sol.route_distance[0] < rdist_before - 1e-6);
    assert(sol.route_generation[0] > gen_before);

    /* Subsequent lookup MUST miss stale entry and match fresh uncached eval */
    hits_before = ic->hits;
    ic_assert_cached_matches_fresh(ctx, &sol, 4);
    assert(ic->hits == hits_before);

    /* Second lookup with no further mutation MUST hit */
    hits_before = ic->hits;
    ic_assert_cached_matches_fresh(ctx, &sol, 4);
    assert(ic->hits == hits_before + 1ULL);

    sg_route_solution_reset(&sol);
    sg_scratch_free(ctx);
    sg_free(ctx);
}

/* 2. sg_route_postprocess_intensify invalidates SGInsertionCache on commit,
 *    and leaves route_generation unchanged when no improving move commits. */
static void test_insertion_cache_intensify_invalidation(void) {
    /* A. Delivery route (2-opt / OR-opt / inter-route intensify) */
    {
        SGContext *ctx = ic_build_crossing_ctx();
        SGRouteSolution sol;
        SGInsertionCache *ic;
        uint64_t gen_before, gen_after_improve, hits_before;
        double rdist_before;

        sg_scratch_init(ctx);
        ic = ctx->scratch.insertion_cache;
        ic_populate_crossing_route(ctx, &sol);
        rdist_before = sol.route_distance[0];
        gen_before = sol.route_generation[0];

        /* Populate cache for probe request 4 */
        ic_assert_cached_matches_fresh(ctx, &sol, 4);

        /* First intensify improves route -> must bump route_generation[0] */
        assert(sg_route_postprocess_intensify(ctx, &sol) == AR_STATUS_OK);
        assert(sol.route_distance[0] < rdist_before - 1e-6);
        gen_after_improve = sol.route_generation[0];
        assert(gen_after_improve > gen_before);

        hits_before = ic->hits;
        ic_assert_cached_matches_fresh(ctx, &sol, 4);
        assert(ic->hits == hits_before);

        /* Second intensify on already-local-optimal route: rejected trials MUST
         * NOT spuriously bump route_generation[0], preserving valid cache hits! */
        assert(sg_route_postprocess_intensify(ctx, &sol) == AR_STATUS_OK);
        assert(sol.route_generation[0] == gen_after_improve);
        hits_before = ic->hits;
        ic_assert_cached_matches_fresh(ctx, &sol, 4);
        assert(ic->hits == hits_before + 1ULL);

        sg_route_solution_reset(&sol);
        sg_scratch_free(ctx);
        sg_free(ctx);
    }

    /* B. PD route exercising pd_relocate_intra / pd_reorder under intensify */
    {
        SGContext *ctx = sg_create();
        SGConfig cfg;
        SGRouteSolution sol;
        SGInsertionCache *ic;
        uint32_t depot, v;
        double cap = 100.0;
        uint64_t gen_before, hits_before;
        double rdist_before;

        assert(ctx != NULL);
        sg_config_default(&cfg);
        cfg.seed = 42;
        cfg.deterministic = 1;
        cfg.use_insertion_cache = true;
        assert(sg_set_config(ctx, &cfg) == SG_STATUS_OK);

        depot = sg_add_depot(ctx);
        assert(sg_depot_set_location(ctx, depot, 0.0, 0.0) == SG_STATUS_OK);
        assert(sg_depot_set_time_window(ctx, depot, 0, 10000) == SG_STATUS_OK);
        v = sg_add_vehicle(ctx);
        assert(sg_vehicle_set_depots(ctx, v, depot, depot) == SG_STATUS_OK);
        assert(sg_vehicle_set_shift_time_window(ctx, v, 0, 10000) == SG_STATUS_OK);
        assert(sg_vehicle_set_capacity(ctx, v, &cap, 1) == SG_STATUS_OK);

        /* 2 PD pairs placed in suboptimal order P0->P1->D0->D1 where swapping D0/D1
         * (pd_reorder / pd_relocate_intra) strictly shortens the route, plus 1 probe PD */
        add_pd_request(ctx, 0.0, 10.0, 0, 10000, 5, 10.0, 0.0, 0, 10000, 5, 5.0);
        add_pd_request(ctx, 2.0, 10.0, 0, 10000, 5, 10.0, 10.0, 0, 10000, 5, 5.0);
        add_pd_request(ctx, 5.0, 10.0, 0, 10000, 5,  8.0,  5.0, 0, 10000, 5, 5.0);
        assert(sg_validate_model(ctx) == SG_STATUS_OK);
        assert(sg_prepare_travel(ctx) == SG_STATUS_OK);

        sg_scratch_init(ctx);
        ic = ctx->scratch.insertion_cache;
        assert(sg_route_solution_init(ctx, &sol) == AR_STATUS_OK);
        /* Insert pair 0 at (0, 1), then pair 1 at (1, 3) -> P0(0,10), P1(2,10), D0(10,0), D1(10,10) */
        assert(sg_route_apply_pd_insertion(ctx, &sol, 0, 0, 0, 1, 0.0) == AR_STATUS_OK);
        assert(sg_route_apply_pd_insertion(ctx, &sol, 1, 0, 1, 3, 0.0) == AR_STATUS_OK);
        sg_route_update_timing(ctx, &sol, 0);
        sol.total_distance = sol.route_distance[0];

        rdist_before = sol.route_distance[0];
        gen_before = sol.route_generation[0];
        ic_assert_cached_matches_fresh(ctx, &sol, 2);

        assert(sg_route_postprocess_intensify(ctx, &sol) == AR_STATUS_OK);
        assert(sol.route_distance[0] < rdist_before - 1e-6);
        assert(sol.route_generation[0] > gen_before);

        hits_before = ic->hits;
        ic_assert_cached_matches_fresh(ctx, &sol, 2);
        assert(ic->hits == hits_before);

        sg_route_solution_reset(&sol);
        sg_scratch_free(ctx);
        sg_free(ctx);
    }
}

/* 3. Penalty-mode transition (enabled=1 -> enabled=0) invalidates penalized cache entries */
static void test_insertion_cache_penalty_transition(void) {
    SGContext *ctx = sg_create();
    SGConfig cfg;
    SGRouteSolution sol;
    SGInsertionCache *ic;
    uint32_t depot, v, r0, r1, t0, t1;
    double cap = 10.0;
    double dem0 = -8.0, dem1 = -8.0; /* total 16 > cap 10: infeasible in strict mode */
    double bs = 0.0, ks = 0.0, nd = 0.0;
    uint32_t bv = UINT32_MAX, bp = UINT32_MAX, bpp = UINT32_MAX, bdp = UINT32_MAX;
    uint64_t hits_before;

    assert(ctx != NULL);
    sg_config_default(&cfg);
    cfg.seed = 42;
    cfg.deterministic = 1;
    cfg.use_insertion_cache = true;
    assert(sg_set_config(ctx, &cfg) == SG_STATUS_OK);

    depot = sg_add_depot(ctx);
    assert(sg_depot_set_location(ctx, depot, 0.0, 0.0) == SG_STATUS_OK);
    assert(sg_depot_set_time_window(ctx, depot, 0, 10000) == SG_STATUS_OK);
    v = sg_add_vehicle(ctx);
    assert(sg_vehicle_set_depots(ctx, v, depot, depot) == SG_STATUS_OK);
    assert(sg_vehicle_set_shift_time_window(ctx, v, 0, 10000) == SG_STATUS_OK);
    assert(sg_vehicle_set_capacity(ctx, v, &cap, 1) == SG_STATUS_OK);

    r0 = sg_add_request(ctx); t0 = sg_add_task(ctx, SG_TASK_DELIVERY);
    assert(sg_task_set_location(ctx, t0, 5.0, 0.0) == SG_STATUS_OK);
    assert(sg_task_set_time_window(ctx, t0, 0, 10000) == SG_STATUS_OK);
    assert(sg_task_set_demand(ctx, t0, &dem0, 1) == SG_STATUS_OK);
    assert(sg_request_bind_delivery_task(ctx, r0, t0) == SG_STATUS_OK);

    r1 = sg_add_request(ctx); t1 = sg_add_task(ctx, SG_TASK_DELIVERY);
    assert(sg_task_set_location(ctx, t1, 10.0, 0.0) == SG_STATUS_OK);
    assert(sg_task_set_time_window(ctx, t1, 0, 10000) == SG_STATUS_OK);
    assert(sg_task_set_demand(ctx, t1, &dem1, 1) == SG_STATUS_OK);
    assert(sg_request_bind_delivery_task(ctx, r1, t1) == SG_STATUS_OK);

    assert(sg_validate_model(ctx) == SG_STATUS_OK);
    assert(sg_prepare_travel(ctx) == SG_STATUS_OK);
    sg_scratch_init(ctx);
    ic = ctx->scratch.insertion_cache;

    assert(sg_route_solution_init(ctx, &sol) == AR_STATUS_OK);
    assert(sg_route_apply_insertion(ctx, &sol, r0, v, 0, 10.0) == AR_STATUS_OK);

    /* Phase 1 penalized mode: over-capacity r1 is accepted as feasible=1 in cache */
    sg_penalty_init_adaptive(&ctx->penalty, 0.20, 0.05, 1.2, 0.85, 10.0);
    sg_insertion_cache_invalidate(ctx);
    assert(sg_route_rank_insertions_for_request(ctx, &sol, r1, 1, 0.0,
                                                &bs, &ks, &bv, &bp,
                                                &bpp, &bdp, &nd) == 1);

    /* Transition to Phase 2 strict mode: MUST invalidate cache and reject r1! */
    ctx->penalty.enabled = 0;
    sg_insertion_cache_invalidate(ctx);
    hits_before = ic->hits;
    assert(sg_route_rank_insertions_for_request(ctx, &sol, r1, 1, 0.0,
                                                &bs, &ks, &bv, &bp,
                                                &bpp, &bdp, &nd) == 0);
    assert(ic->hits == hits_before);

    sg_penalty_free(&ctx->penalty);
    sg_route_solution_reset(&sol);
    sg_scratch_free(ctx);
    sg_free(ctx);
}

/* 4. Rejected ALNS candidate mutations MUST NOT collide with subsequent sibling candidates */
static void test_insertion_cache_rejected_candidate_no_collision(void) {
    SGContext *ctx = ic_build_crossing_ctx();
    SGRouteSolution cur;
    SGRouteSolution *cand1, *cand2;
    SGInsertionCache *ic;
    uint64_t hits_before;
    uint32_t rm0 = 0, rm1 = 1;

    sg_scratch_init(ctx);
    ic = ctx->scratch.insertion_cache;
    ic_populate_crossing_route(ctx, &cur);

    /* Candidate 1: copy(cur), remove req 0, populate cache for probe req 4, then reject */
    cand1 = (SGRouteSolution *)sg_route_solution_copy(&cur, (void *)ctx);
    assert(cand1 != NULL);
    assert(sg_route_unassign_removed_requests(ctx, cand1, &rm0, 1) == AR_STATUS_OK);
    ic_assert_cached_matches_fresh(ctx, cand1, 4);
    {
        uint64_t cand1_gen = cand1->route_generation[0];
        sg_route_solution_free(cand1, (void *)ctx);

        /* Candidate 2: copy(cur), remove req 1 (different route!), must get a fresh
         * generation ID != cand1_gen and NEVER hit cand1's stale cache entry! */
        cand2 = (SGRouteSolution *)sg_route_solution_copy(&cur, (void *)ctx);
        assert(cand2 != NULL);
        assert(sg_route_unassign_removed_requests(ctx, cand2, &rm1, 1) == AR_STATUS_OK);
        assert(cand2->route_generation[0] != cand1_gen);

        hits_before = ic->hits;
        ic_assert_cached_matches_fresh(ctx, cand2, 4);
        assert(ic->hits == hits_before);
        sg_route_solution_free(cand2, (void *)ctx);
    }

    sg_route_solution_reset(&cur);
    sg_scratch_free(ctx);
    sg_free(ctx);
}

/* 5. Multi-strategy construction alt solutions get distinct generation IDs */
static void test_insertion_cache_multistrategy_alt_no_collision(void) {
    SGContext *ctx = ic_build_crossing_ctx();
    SGRouteSolution sol, alt;
    SGInsertionCache *ic;
    uint64_t hits_before;
    double sc = 0.0, nd = 0.0;

    sg_scratch_init(ctx);
    ic = ctx->scratch.insertion_cache;
    assert(sg_route_solution_init(ctx, &sol) == AR_STATUS_OK);
    assert(sg_route_solution_init(ctx, &alt) == AR_STATUS_OK);
    assert(alt.route_generation[0] != sol.route_generation[0]);

    /* Insert req 0 into sol, req 1 into alt -> both have 1 mutation, different routes */
    assert(sg_route_eval_insertion_cached(ctx, &sol, 0, 0, 0, &sc, &nd) == 1);
    assert(sg_route_apply_insertion(ctx, &sol, 0, 0, 0, nd) == AR_STATUS_OK);
    ic_assert_cached_matches_fresh(ctx, &sol, 4);

    assert(sg_route_eval_insertion_cached(ctx, &alt, 1, 0, 0, &sc, &nd) == 1);
    assert(sg_route_apply_insertion(ctx, &alt, 1, 0, 0, nd) == AR_STATUS_OK);
    assert(alt.route_generation[0] != sol.route_generation[0]);

    hits_before = ic->hits;
    ic_assert_cached_matches_fresh(ctx, &alt, 4);
    assert(ic->hits == hits_before);

    sg_route_solution_reset(&alt);
    sg_route_solution_reset(&sol);
    sg_scratch_free(ctx);
    sg_free(ctx);
}

/* 6. Cross-context route_generation monotonicity when imported solution has
 *    route_generation[v] > *route_gen_clock (e.g., clone-to-master transfer). */
static void test_insertion_cache_clock_monotonic_cross_context(void) {
    SGContext *ctx = ic_build_crossing_ctx();
    SGRouteSolution sol;
    SGUndoTx tx;
    uint64_t high_gen = 50000ULL;

    sg_scratch_init(ctx);
    ic_populate_crossing_route(ctx, &sol);

    /* Simulate solution copied from a worker clone whose clock was ahead of ctx */
    ctx->next_route_gen = 1ULL;
    sol.route_generation[0] = high_gen;
    sol.route_gen_clock = &ctx->next_route_gen;

    sg_route_generation_bump(&sol, 0);
    assert(sol.route_generation[0] == high_gen + 1ULL);
    assert(ctx->next_route_gen == high_gen + 1ULL);

    /* Same guard during cache-touched rollback (log mode & fallback mode) */
    ctx->next_route_gen = 1ULL;
    sol.route_generation[0] = high_gen + 100ULL;
    assert(sg_undo_begin(ctx, &sol, SG_UNDO_VEHICLES_ONLY, &tx) == 1);
    assert(sg_undo_touch_vehicle(ctx, &sol, &tx, 0) == 1);
    sol.route_generation[0] = high_gen + 200ULL;
    ctx->scratch.insertion_cache->misses++;
    sg_undo_rollback(ctx, &sol, &tx);
    assert(sol.route_generation[0] > high_gen + 200ULL);
    assert(ctx->next_route_gen >= sol.route_generation[0]);

    sg_route_solution_reset(&sol);
    sg_scratch_free(ctx);
    sg_free(ctx);
}
