/*
 * Deterministic ownership, lifecycle, bounded-retention, heterogeneous-workload,
 * cancellation, OOM, and thread-isolation tests for SGSolutionPool.
 * Included by test_surge.c so every test runs under test, test-asan,
 * test-concat-verify, tsan, and ftlc-check.sh.
 */

static void test_solution_pool_recycle_and_drain_on_solve(void) {
    SGContext *ctx = make_config(200, 42);
    uint32_t depot;
    uint32_t i;

    add_depot_with_location(ctx, &depot, 0, 0);
    for (i = 0; i < 4; i++) {
        add_vehicle_with_depot(ctx, depot, 0, 86400, 100);
    }
    for (i = 0; i < 20; i++) {
        double x = (double)((i * 17U) % 80U) + 5.0;
        double y = (double)((i * 31U) % 80U) + 5.0;
        add_delivery_request(ctx, x, y, 0, 86400, 30, -5.0);
    }

    assert(sg_solve(ctx) == SG_STATUS_OK);
    assert(sg_get_unassigned(ctx) == 0);
    /* Pool must have actively recycled arenas during solve */
    assert(ctx->sol_pool.hits > 0);
    assert(ctx->sol_pool.returns_pooled > 0);
    assert(ctx->sol_pool.peak_bytes > 0);
    assert(ctx->sol_pool.peak_bytes <= SG_SOL_POOL_MAX_BYTES);
    /* Zero bytes retained between solves after sg_scratch_free */
    assert(ctx->sol_pool.count == 0);
    assert(ctx->sol_pool.bytes == 0);

    /* Repeat solve on same context: deterministic, zero retained afterward */
    {
        double dist1 = sg_get_total_distance(ctx);
        uint32_t veh1 = sg_get_used_vehicle_count(ctx);
        assert(sg_solve(ctx) == SG_STATUS_OK);
        assert(sg_get_used_vehicle_count(ctx) == veh1);
        assert(fabs(sg_get_total_distance(ctx) - dist1) < 1e-9);
        assert(ctx->sol_pool.count == 0);
        assert(ctx->sol_pool.bytes == 0);
    }

    sg_free(ctx);
}

static void test_solution_pool_ownership_and_restore_transfer(void) {
    SGContext *ctx = make_config(50, 7);
    uint32_t depot;
    uint32_t i;
    SGRouteSolution *sol;
    SGRouteSolution *backup;
    SGRouteSolution *reused;
    SHArena *expected_arena;
    double orig_dist;

    add_depot_with_location(ctx, &depot, 0, 0);
    add_vehicle_with_depot(ctx, depot, 0, 86400, 100);
    add_vehicle_with_depot(ctx, depot, 0, 86400, 100);
    for (i = 0; i < 8; i++) {
        add_delivery_request(ctx, (double)(i + 1) * 10.0, (double)(i % 3) * 5.0,
                             0, 86400, 10, -5.0);
    }

    assert(sg_validate_model(ctx) == SG_STATUS_OK);
    assert(sg_prepare_travel(ctx) == SG_STATUS_OK);
    sg_scratch_init(ctx);

    sol = (SGRouteSolution *)calloc(1, sizeof(*sol));
    assert(sol != NULL);
    assert(sg_route_solution_init(ctx, sol) == AR_STATUS_OK);
    for (i = 0; i < 8; i++) {
        uint32_t v = i % 2U;
        assert(sg_route_apply_insertion(ctx, sol, i, v, sol->route_lengths[v], 0.0) == AR_STATUS_OK);
    }
    {
        double total_d = 0.0;
        uint32_t v;
        for (v = 0; v < 2U; v++) {
            double rd = 0.0;
            assert(sg_route_stop_sequence_feasible(ctx, v,
                sg_route_vehicle_stop_ptr_const(sol, v), sol->route_stop_lengths[v], &rd) == 1);
            sol->route_distance[v] = rd;
            total_d += rd;
            sg_route_update_timing(ctx, sol, v);
        }
        sol->total_distance = total_d;
    }
    assert(sg_route_solution_validate(sol, ctx) == 1);
    orig_dist = sol->total_distance;

    /* Copy -> mutate sol -> attach non-arena report_flex_waited sidecar -> restore */
    backup = (SGRouteSolution *)sg_route_solution_copy(sol, (void *)ctx);
    assert(backup != NULL);
    assert(ctx->sol_pool.misses == 1);
    assert(ctx->sol_pool.hits == 0);
    assert(backup->arena != sol->arena);

    sol->report_flex_waited = (double *)calloc(4, sizeof(double));
    assert(sol->report_flex_waited != NULL);
    sol->total_distance += 1234.5;
    expected_arena = sol->arena;

    /* Restore must transfer backup into *sol and pool sol's discarded arena (freeing sidecar) */
    sg_route_restore_from_backup_ctx(ctx, sol, backup);
    assert(fabs(sol->total_distance - orig_dist) < 1e-9);
    assert(sol->report_flex_waited == NULL);
    assert(sol->arena != expected_arena);
    assert(ctx->sol_pool.count == 1);
    assert(ctx->sol_pool.bytes == ctx->solution_arena_size);
    assert(sg_route_solution_validate(sol, ctx) == 1);

    /* Defensive negative check: self-restore is a safe no-op */
    sg_route_restore_from_backup_ctx(ctx, sol, sol);
    assert(ctx->sol_pool.count == 1);
    assert(sg_route_solution_validate(sol, ctx) == 1);

    /* Defensive negative check: duplicate-return guard ignores already-pooled slot */
    {
        SGRouteSolution *already_pooled = ctx->sol_pool.slots[0];
        sg_route_solution_free(already_pooled, (void *)ctx);
        assert(ctx->sol_pool.count == 1);
    }

    /* Next copy must hit the pool, reuse expected_arena, preserve alignment, and stay valid */
    reused = (SGRouteSolution *)sg_route_solution_copy(sol, (void *)ctx);
    assert(reused != NULL);
    assert(ctx->sol_pool.hits == 1);
    assert(ctx->sol_pool.count == 0);
    assert(ctx->sol_pool.bytes == 0);
    assert(reused->arena == expected_arena);
    assert(reused->report_flex_waited == NULL);
    assert(((uintptr_t)reused->route_stops % SH_ARENA_ALIGN) == 0);
    assert(((uintptr_t)reused->route_distance % SH_ARENA_ALIGN) == 0);
    assert(((uintptr_t)reused->route_generation % SH_ARENA_ALIGN) == 0);
    assert(sg_route_solution_validate(reused, ctx) == 1);
    assert(fabs(reused->total_distance - orig_dist) < 1e-9);

    /* NULL user_ctx frees directly without pooling */
    sg_route_solution_free(reused, NULL);
    assert(ctx->sol_pool.count == 0);
    assert(ctx->sol_pool.bytes == 0);

    /* Legacy NULL-ctx restore transfers ownership and frees without pooling */
    backup = (SGRouteSolution *)sg_route_solution_copy(sol, (void *)ctx);
    assert(backup != NULL);
    sg_route_restore_from_backup(sol, backup);
    assert(ctx->sol_pool.count == 0);
    assert(sg_route_solution_validate(sol, ctx) == 1);

    /* Free sol into pool, then verify sg_free() releases every pooled arena cleanly */
    sg_route_solution_free(sol, (void *)ctx);
    assert(ctx->sol_pool.count == 1);
    assert(ctx->sol_pool.bytes == ctx->solution_arena_size);
    sg_free(ctx);
}

static void test_solution_pool_bounds_and_heterogeneous_eviction(void) {
    /* Part 1: Slot cap (SG_SOL_POOL_MAX_SLOTS = 4) */
    {
        SGContext *ctx = make_config(20, 11);
        uint32_t depot;
        uint32_t i;
        SGRouteSolution *copies[8];
        SGRouteSolution *base;

        add_depot_with_location(ctx, &depot, 0, 0);
        add_vehicle_with_depot(ctx, depot, 0, 86400, 100);
        for (i = 0; i < 6; i++) {
            add_delivery_request(ctx, (double)(i + 1) * 5.0, 0.0, 0, 86400, 10, -2.0);
        }
        assert(sg_validate_model(ctx) == SG_STATUS_OK);
        assert(sg_prepare_travel(ctx) == SG_STATUS_OK);

        base = (SGRouteSolution *)calloc(1, sizeof(*base));
        assert(base != NULL);
        assert(sg_route_solution_init(ctx, base) == AR_STATUS_OK);

        for (i = 0; i < 8; i++) {
            copies[i] = (SGRouteSolution *)sg_route_solution_copy(base, (void *)ctx);
            assert(copies[i] != NULL);
        }
        for (i = 0; i < 8; i++) {
            sg_route_solution_free(copies[i], (void *)ctx);
        }
        assert(ctx->sol_pool.count == SG_SOL_POOL_MAX_SLOTS);
        assert(ctx->sol_pool.bytes == (size_t)SG_SOL_POOL_MAX_SLOTS * ctx->solution_arena_size);
        assert(ctx->sol_pool.returns_pooled == SG_SOL_POOL_MAX_SLOTS);
        assert(ctx->sol_pool.returns_dropped == 8U - SG_SOL_POOL_MAX_SLOTS);

        sg_route_solution_free(base, NULL);
        sg_free(ctx);
    }

    /* Part 2: Heterogeneous workload — large problem followed by repeated small problems
     * on the same SGContext must evict oversized pooled arenas immediately and never
     * retain large arenas across small solves. */
    {
        SGContext *ctx_large = make_config(40, 13);
        SGContext *ctx_small = make_config(40, 13);
        uint32_t depot_l, depot_s;
        uint32_t i;
        SGRouteSolution *large_sol;
        SGRouteSolution *small_sol;
        size_t large_arena_sz;
        size_t small_arena_sz;

        add_depot_with_location(ctx_large, &depot_l, 0, 0);
        for (i = 0; i < 12; i++) add_vehicle_with_depot(ctx_large, depot_l, 0, 86400, 100);
        for (i = 0; i < 60; i++) {
            add_delivery_request(ctx_large, (double)(i % 15) * 5.0, (double)(i / 15) * 5.0,
                                 0, 86400, 10, -2.0);
        }
        assert(sg_validate_model(ctx_large) == SG_STATUS_OK);
        assert(sg_prepare_travel(ctx_large) == SG_STATUS_OK);

        large_sol = (SGRouteSolution *)calloc(1, sizeof(*large_sol));
        assert(large_sol != NULL);
        assert(sg_route_solution_init(ctx_large, large_sol) == AR_STATUS_OK);
        large_arena_sz = ctx_large->solution_arena_size;
        assert(large_arena_sz > 0);

        /* Pool 2 large arenas on ctx_large */
        {
            SGRouteSolution *lc1 = (SGRouteSolution *)sg_route_solution_copy(large_sol, (void *)ctx_large);
            SGRouteSolution *lc2 = (SGRouteSolution *)sg_route_solution_copy(large_sol, (void *)ctx_large);
            assert(lc1 && lc2);
            sg_route_solution_free(lc1, (void *)ctx_large);
            sg_route_solution_free(lc2, (void *)ctx_large);
            assert(ctx_large->sol_pool.count == 2);
            assert(ctx_large->sol_pool.bytes == 2U * large_arena_sz);
        }

        /* Now prepare a much smaller solution layout and copy through ctx_large
         * (simulating heterogeneous reuse without manual drain). */
        add_depot_with_location(ctx_small, &depot_s, 0, 0);
        add_vehicle_with_depot(ctx_small, depot_s, 0, 86400, 100);
        for (i = 0; i < 4; i++) {
            add_delivery_request(ctx_small, (double)(i + 1) * 5.0, 1.0, 0, 86400, 10, -2.0);
        }
        assert(sg_validate_model(ctx_small) == SG_STATUS_OK);
        assert(sg_prepare_travel(ctx_small) == SG_STATUS_OK);

        small_sol = (SGRouteSolution *)calloc(1, sizeof(*small_sol));
        assert(small_sol != NULL);
        assert(sg_route_solution_init(ctx_small, small_sol) == AR_STATUS_OK);
        small_arena_sz = ctx_small->solution_arena_size;
        assert(small_arena_sz < large_arena_sz);

        /* Key mismatch on copy MUST immediately evict the 2 large arenas when
         * the context switches to the smaller layout (large -> small transition). */
        {
            uint32_t saved_nv = ctx_large->num_vehicles;
            uint32_t saved_nr = ctx_large->num_requests;
            size_t saved_asz = ctx_large->solution_arena_size;
            ctx_large->num_vehicles = ctx_small->num_vehicles;
            ctx_large->num_requests = ctx_small->num_requests;
            ctx_large->solution_arena_size = small_arena_sz;

            SGRouteSolution *sc = (SGRouteSolution *)sg_route_solution_copy(small_sol, (void *)ctx_large);
            assert(sc != NULL);
            assert(ctx_large->sol_pool.count == 0);
            assert(ctx_large->sol_pool.bytes == 0);
            assert(sg_route_solution_validate(sc, ctx_small) == 1);
            sg_route_solution_free(sc, (void *)ctx_large);
            assert(ctx_large->sol_pool.count == 1);
            assert(ctx_large->sol_pool.bytes == small_arena_sz);
            sg_solution_pool_drain(ctx_large);
            assert(ctx_large->sol_pool.count == 0);
            assert(ctx_large->sol_pool.bytes == 0);

            ctx_large->num_vehicles = saved_nv;
            ctx_large->num_requests = saved_nr;
            ctx_large->solution_arena_size = saved_asz;
        }

        /* Solve a large instance then verify zero bytes remain retained */
        assert(sg_solve(ctx_large) == SG_STATUS_OK);
        assert(ctx_large->sol_pool.count == 0);
        assert(ctx_large->sol_pool.bytes == 0);

        /* Repeated small solves on ctx_small keep peak_bytes tiny and retained == 0 */
        for (i = 0; i < 5; i++) {
            assert(sg_solve(ctx_small) == SG_STATUS_OK);
            assert(ctx_small->sol_pool.count == 0);
            assert(ctx_small->sol_pool.bytes == 0);
            assert(ctx_small->sol_pool.peak_bytes <= (size_t)SG_SOL_POOL_MAX_SLOTS * small_arena_sz);
            assert(ctx_small->sol_pool.peak_bytes < large_arena_sz);
        }

        sg_route_solution_free(large_sol, NULL);
        sg_route_solution_free(small_sol, NULL);
        sg_free(ctx_large);
        sg_free(ctx_small);
    }

    /* Part 3: Hard byte cap — cumulative bytes cannot exceed SG_SOL_POOL_MAX_BYTES,
     * and full-pool restore releases discarded arena directly without leaking. */
    {
        SGContext *ctx = make_config(10, 17);
        uint32_t depot;
        SGRouteSolution stack_sol;
        SGRouteSolution *backup;
        size_t saved_bytes;

        add_depot_with_location(ctx, &depot, 0, 0);
        add_vehicle_with_depot(ctx, depot, 0, 86400, 100);
        add_delivery_request(ctx, 10.0, 0.0, 0, 86400, 10, -2.0);
        assert(sg_validate_model(ctx) == SG_STATUS_OK);
        assert(sg_prepare_travel(ctx) == SG_STATUS_OK);

        assert(sg_route_solution_init(ctx, &stack_sol) == AR_STATUS_OK);
        backup = (SGRouteSolution *)sg_route_solution_copy(&stack_sol, (void *)ctx);
        assert(backup != NULL);

        /* Simulate pool already at byte budget without forging arena->capacity */
        saved_bytes = ctx->sol_pool.bytes;
        ctx->sol_pool.bytes = SG_SOL_POOL_MAX_BYTES;
        sg_route_restore_from_backup_ctx(ctx, &stack_sol, backup);
        assert(ctx->sol_pool.count == 0);
        assert(ctx->sol_pool.returns_dropped == 1);
        ctx->sol_pool.bytes = saved_bytes;

        /* Also verify ASan-clean restore when pool is at slot capacity */
        {
            uint32_t j;
            SGRouteSolution *fill[SG_SOL_POOL_MAX_SLOTS];
            for (j = 0; j < SG_SOL_POOL_MAX_SLOTS; j++) {
                fill[j] = (SGRouteSolution *)sg_route_solution_copy(&stack_sol, (void *)ctx);
                assert(fill[j] != NULL);
            }
            backup = (SGRouteSolution *)sg_route_solution_copy(&stack_sol, (void *)ctx);
            assert(backup != NULL);
            for (j = 0; j < SG_SOL_POOL_MAX_SLOTS; j++) {
                sg_route_solution_free(fill[j], (void *)ctx);
            }
            assert(ctx->sol_pool.count == SG_SOL_POOL_MAX_SLOTS);
            sg_route_restore_from_backup_ctx(ctx, &stack_sol, backup);
            assert(ctx->sol_pool.count == SG_SOL_POOL_MAX_SLOTS);
            assert(ctx->sol_pool.returns_dropped == 2);
        }

        sg_route_solution_reset(&stack_sol);
        sg_free(ctx);
    }

    /* Part 4: Regression test for sg_route_try_2opt_intra_once continuing scan
     * after sg_route_restore_from_backup_ctx (distance shorter, waiting cost higher). */
    {
        SGContext *ctx = make_config(20, 31);
        uint32_t depot;
        uint32_t v0;
        SGRouteSolution sol;
        uint32_t i;

        add_depot_with_location(ctx, &depot, 0, 0);
        add_vehicle_with_depot(ctx, depot, 0, 86400, 100);
        v0 = 0;
        assert(sg_vehicle_set_waiting_cost(ctx, v0, 1000.0) == SG_STATUS_OK);

        /* Craft route where reversing [1..2] shortens distance (0->30->10->40 vs 0->10->30->40)
         * but forces large waiting at stop x=10 due to late TW opening, triggering
         * restore-and-continue under ASan arena poisoning. */
        add_delivery_request(ctx, 10.0, 0.0, 0, 86400, 10, -1.0);
        add_delivery_request(ctx, 30.0, 0.0, 0, 86400, 10, -1.0);
        add_delivery_request(ctx, 12.0, 0.0, 5000, 86400, 10, -1.0);
        add_delivery_request(ctx, 40.0, 0.0, 0, 86400, 10, -1.0);

        assert(sg_validate_model(ctx) == SG_STATUS_OK);
        assert(sg_prepare_travel(ctx) == SG_STATUS_OK);
        sg_scratch_init(ctx);
        assert(sg_route_solution_init(ctx, &sol) == AR_STATUS_OK);

        {
            uint32_t order[4] = {0, 1, 2, 3};
            double exact_d = 0.0;
            for (i = 0; i < 4; i++) {
                assert(sg_route_apply_insertion(ctx, &sol, order[i], 0, i, 0.0) == AR_STATUS_OK);
            }
            assert(sg_route_stop_sequence_feasible(ctx, 0,
                sg_route_vehicle_stop_ptr_const(&sol, 0), sol.route_stop_lengths[0], &exact_d) == 1);
            sol.route_distance[0] = exact_d;
            sol.total_distance = exact_d;
            sg_route_update_timing(ctx, &sol, 0);
        }

        /* Must run cleanly without ASan use-after-poison when restoring mid-scan */
        (void)sg_route_postprocess_intensify(ctx, &sol);
        assert(sg_route_solution_validate(&sol, ctx) == 1);
        sg_route_solution_reset(&sol);
        sg_scratch_free(ctx);
        assert(ctx->sol_pool.count == 0);
        assert(ctx->sol_pool.bytes == 0);
        sg_free(ctx);
    }
}

static int pool_cancel_progress_cb(const SGStats *st, void *ud) {
    SGContext *ctx = (SGContext *)ud;
    if (st && st->iterations >= 5) {
        sg_cancel(ctx);
        return 1;
    }
    return 0;
}

static void test_solution_pool_cancel_and_oom_cleanup(void) {
    /* Part 1: Mid-solve cancellation drains pool to 0 bytes */
    {
        SGContext *ctx = make_config(500, 19);
        uint32_t depot;
        uint32_t i;

        add_depot_with_location(ctx, &depot, 0, 0);
        for (i = 0; i < 3; i++) add_vehicle_with_depot(ctx, depot, 0, 86400, 100);
        for (i = 0; i < 15; i++) {
            add_delivery_request(ctx, (double)(i * 7U % 50U) + 5.0,
                                 (double)(i * 11U % 50U) + 5.0, 0, 86400, 10, -5.0);
        }
        sg_set_progress_callback(ctx, pool_cancel_progress_cb, ctx);
        (void)sg_solve(ctx);
        assert(ctx->sol_pool.count == 0);
        assert(ctx->sol_pool.bytes == 0);
        sg_free(ctx);
    }

    /* Part 2: Defensive negative checks on copy / insufficient arena size / NULL args
     * preserve pool invariants and never overflow or leak. */
    {
        SGContext *ctx = make_config(10, 23);
        uint32_t depot;
        SGRouteSolution *sol;
        SGRouteSolution *fallback_copy;

        add_depot_with_location(ctx, &depot, 0, 0);
        add_vehicle_with_depot(ctx, depot, 0, 86400, 100);
        add_delivery_request(ctx, 10.0, 0.0, 0, 86400, 10, -2.0);
        assert(sg_validate_model(ctx) == SG_STATUS_OK);
        assert(sg_prepare_travel(ctx) == SG_STATUS_OK);

        sol = (SGRouteSolution *)calloc(1, sizeof(*sol));
        assert(sol != NULL);
        assert(sg_route_solution_init(ctx, sol) == AR_STATUS_OK);

        /* NULL argument guards */
        assert(sg_route_solution_copy(NULL, (void *)ctx) == NULL);
        assert(sg_route_solution_copy(sol, NULL) == NULL);

        /* Undersized solution_arena_size must NOT overflow buffer; falls back safely,
         * recomputes solution_arena_size via sg_route_solution_init, and remains valid. */
        ctx->solution_arena_size = 16U;
        fallback_copy = (SGRouteSolution *)sg_route_solution_copy(sol, (void *)ctx);
        assert(fallback_copy != NULL);
        assert(ctx->solution_arena_size > 16U);
        assert(sg_route_solution_validate(fallback_copy, ctx) == 1);
        assert(ctx->sol_pool.count == 0);
        assert(ctx->sol_pool.bytes == 0);
        sg_route_solution_free(fallback_copy, (void *)ctx);
        assert(ctx->sol_pool.count == 1);
        assert(ctx->sol_pool.bytes == ctx->solution_arena_size);
        sg_solution_pool_drain(ctx);
        assert(ctx->sol_pool.count == 0);
        assert(ctx->sol_pool.bytes == 0);

        sg_route_solution_free(sol, NULL);
        sg_free(ctx);
    }
}

#ifdef SG_HAS_THREADS
static void test_solution_pool_parallel_clone_isolation(void) {
    SGContext *ctx = make_config(100, 29);
    uint32_t depot;
    uint32_t i;
    SGPopulationConfig pop_cfg;

    add_depot_with_location(ctx, &depot, 0, 0);
    for (i = 0; i < 3; i++) add_vehicle_with_depot(ctx, depot, 0, 86400, 100);
    for (i = 0; i < 16; i++) {
        add_delivery_request(ctx, (double)(i * 13U % 60U) + 5.0,
                             (double)(i * 19U % 60U) + 5.0, 0, 86400, 15, -5.0);
    }

    assert(sg_solve_parallel(ctx, 2) == SG_STATUS_OK);
    assert(sg_get_unassigned(ctx) == 0);
    assert(ctx->sol_pool.count == 0);
    assert(ctx->sol_pool.bytes == 0);

    memset(&pop_cfg, 0, sizeof(pop_cfg));
    pop_cfg.num_threads = 2;
    pop_cfg.population_size = 4;
    pop_cfg.num_generations = 2;
    assert(sg_solve_population(ctx, &pop_cfg) == SG_STATUS_OK);
    assert(sg_get_unassigned(ctx) == 0);
    assert(ctx->sol_pool.count == 0);
    assert(ctx->sol_pool.bytes == 0);

    sg_free(ctx);
}
#endif
