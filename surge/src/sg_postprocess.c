#include "sg_internal.h"

/* Check that a candidate request array is valid on vehicle_id: no commodity
 * conflicts or exclusion violations, and every request is allowed on and
 * qualifies for the vehicle.  The eligibility check is what stops inter-route
 * moves (2-opt*, OR-opt, cross-exchange) from relocating a request onto a
 * vehicle its allowed_vehicles whitelist / qualification mask forbids -- those
 * operators validate only capacity and time, so without this they leak. */
static int sg_route_candidate_compat_ok(const SGContext *ctx, uint32_t vehicle_id,
                                         const uint32_t *requests, uint32_t len) {
    {
        uint32_t i;
        for (i = 0; i < len; i++) {
            uint32_t rid = requests[i];
            if (rid >= ctx->num_requests) continue;
            if (!sg_vehicle_can_serve(ctx, vehicle_id, rid)) return 0;
        }
    }
    if (ctx->num_commodities > 0) {
        uint64_t bits = 0;
        uint32_t i;
        for (i = 0; i < len; i++) {
            uint32_t cid = ctx->requests[requests[i]].commodity_id;
            if (cid > 0) {
                if (ctx->commodity_conflicts[cid - 1] & bits) {
                    return 0;
                }
                bits |= (1ULL << (cid - 1));
            }
        }
    }
    if (ctx->num_exclusion_groups > 0) {
        uint32_t *counts;
        uint32_t i;
        int ok = 1;
        int use_scratch = 0;
        if (ctx->scratch.exclusion_counts) {
            use_scratch = 1;
            counts = ctx->scratch.exclusion_counts;
            memset(counts, 0, (size_t)ctx->num_exclusion_groups * sizeof(uint32_t));
        } else {
            counts = (uint32_t *)calloc(ctx->num_exclusion_groups, sizeof(uint32_t));
            if (!counts) return 1; /* conservative: assume OK if OOM */
        }
        for (i = 0; i < len && ok; i++) {
            const SGRequestRecord *req = &ctx->requests[requests[i]];
            uint16_t g;
            for (g = 0; g < req->num_exclusion_groups && ok; g++) {
                uint32_t gid = req->exclusion_group_ids[g];
                counts[gid]++;
                if (counts[gid] > 1) {
                    ok = 0;
                }
            }
        }
        if (!use_scratch) free(counts);
        return ok;
    }
    return 1;
}

/* Recompute route_commodities and route_exclusion_counts for a vehicle from its request list. */
static void sg_route_recompute_compat_tracking(const SGContext *ctx,
                                                SGRouteSolution *sol, uint32_t v) {
    const uint32_t *route = sg_route_vehicle_ptr_const(sol, v);
    uint32_t len = sol->route_lengths[v];
    uint32_t i;
    if (sol->route_commodities) {
        uint64_t bits = 0;
        for (i = 0; i < len; i++) {
            uint32_t cid = ctx->requests[route[i]].commodity_id;
            if (cid > 0) {
                bits |= (1ULL << (cid - 1));
            }
        }
        sol->route_commodities[v] = bits;
    }
    if (sol->route_exclusion_counts && ctx->num_exclusion_groups > 0) {
        memset(&sol->route_exclusion_counts[(size_t)v * ctx->num_exclusion_groups], 0,
               (size_t)ctx->num_exclusion_groups * sizeof(uint32_t));
        for (i = 0; i < len; i++) {
            const SGRequestRecord *req = &ctx->requests[route[i]];
            uint16_t g;
            for (g = 0; g < req->num_exclusion_groups; g++) {
                uint32_t gid = req->exclusion_group_ids[g];
                sol->route_exclusion_counts[(size_t)v * ctx->num_exclusion_groups + gid]++;
            }
        }
    }
}

/* ──────────────────────────────────────────────────────────────────────────
 * S27a Education: intra-route 2-opt + OR-opt on a single vehicle.
 * Called after repair in Phase 2 to improve route quality inside the ALNS loop.
 * ────────────────────────────────────────────────────────────────────────── */

/* Per-vehicle 2-opt intra: try all (i,j) reversals, apply first improving. */
static int sg_educate_2opt_intra(const SGContext *ctx, SGRouteSolution *sol, uint32_t v) {
    uint32_t stop_len = sol->route_stop_lengths[v];
    const SGRouteStop *stops = sg_route_vehicle_stop_ptr_const(sol, v);
    SGRouteStop *candidate;
    int heap_cand = 0;
    uint32_t i, j, k;

    if (stop_len < 4) return 0;

    if (ctx->scratch.educate_cand && stop_len <= ctx->scratch.stop_capacity) {
        candidate = ctx->scratch.educate_cand;
    } else {
        size_t stop_count = (size_t)stop_len;
        if (stop_count > SIZE_MAX / sizeof(SGRouteStop)) return 0;
        candidate = (SGRouteStop *)malloc(stop_count * sizeof(SGRouteStop));
        if (!candidate) return 0;
        heap_cand = 1;
    }

    for (i = 0; i + 2 < stop_len && !sg_cancelled(ctx); i++) {
        for (j = i + 2; j < stop_len; j++) {
            double new_dist = 0.0;

            /* PD safety: check reversal doesn't violate pickup-before-delivery */
            if (ctx->has_pd_requests) {
                int pd_safe = 1;
                for (k = i + 1; k <= j && pd_safe; k++) {
                    uint32_t req = stops[k].request_id;
                    if (ctx->requests[req].kind == SG_REQUEST_KIND_PICKUP_DELIVERY) {
                        uint32_t pp = sol->request_pickup_stop_pos[req];
                        uint32_t dp = sol->request_delivery_stop_pos[req];
                        uint32_t new_pp = pp, new_dp = dp;
                        if (pp >= i + 1 && pp <= j) new_pp = i + 1 + (j - pp);
                        if (dp >= i + 1 && dp <= j) new_dp = i + 1 + (j - dp);
                        if (new_pp >= new_dp) pd_safe = 0;
                    }
                }
                if (!pd_safe) continue;
            }

            /* O(1) concat pre-filter */
            {
                double concat_dist;
                if (sg_concat_eval_2opt_intra(ctx, sol, v, i + 1, j, &concat_dist) &&
                    concat_dist >= sol->route_distance[v] - 1e-9) {
                    continue;
                }
            }

            /* Build candidate: stops[0..i] + reverse(stops[i+1..j]) + stops[j+1..end] */
            memcpy(candidate, stops, (size_t)(i + 1) * sizeof(SGRouteStop));
            for (k = i + 1; k <= j; k++)
                candidate[k] = stops[i + 1 + (j - k)];
            if (j + 1 < stop_len)
                memcpy(&candidate[j + 1], &stops[j + 1],
                       (size_t)(stop_len - j - 1) * sizeof(SGRouteStop));

            if (!sg_route_stop_sequence_feasible(ctx, v, candidate, stop_len, &new_dist))
                continue;
            if (new_dist >= sol->route_distance[v] - 1e-9)
                continue;

            /* Apply: copy stops, update positions and timing */
            memcpy(sg_route_vehicle_stop_ptr(sol, v), candidate,
                   (size_t)stop_len * sizeof(SGRouteStop));
            for (k = 0; k < stop_len; k++) {
                uint32_t req = candidate[k].request_id;
                if (candidate[k].is_pickup)
                    sol->request_pickup_stop_pos[req] = k;
                else
                    sol->request_delivery_stop_pos[req] = k;
            }
            sol->total_distance += (new_dist - sol->route_distance[v]);
            sol->route_distance[v] = new_dist;
            sg_route_update_timing(ctx, sol, v);

            if (heap_cand) free(candidate);
            return 1;
        }
    }

    if (heap_cand) free(candidate);
    return 0;
}

/* Per-vehicle OR-opt intra: relocate 1-3 consecutive stops within the same route. */
static int sg_educate_or_opt_intra(const SGContext *ctx, SGRouteSolution *sol, uint32_t v) {
    uint32_t stop_len = sol->route_stop_lengths[v];
    const SGRouteStop *stops;
    SGRouteStop *candidate;
    SGRouteStop *final_cand;
    int heap_buf = 0;
    int seg_k;

    if (stop_len < 3) return 0;

    if (ctx->scratch.educate_cand && ctx->scratch.educate_final &&
        stop_len <= ctx->scratch.stop_capacity) {
        candidate = ctx->scratch.educate_cand;
        final_cand = ctx->scratch.educate_final;
    } else {
        size_t stop_count = (size_t)stop_len;
        if (stop_count > SIZE_MAX / (2U * sizeof(SGRouteStop))) return 0;
        candidate = (SGRouteStop *)malloc(stop_count * 2U * sizeof(SGRouteStop));
        if (!candidate) return 0;
        final_cand = candidate + stop_len;
        heap_buf = 1;
    }

    stops = sg_route_vehicle_stop_ptr_const(sol, v);

    for (seg_k = 1; seg_k <= 3 && (uint32_t)seg_k < stop_len; seg_k++) {
        uint32_t start;
        for (start = 0; start + (uint32_t)seg_k <= stop_len; start++) {
            uint32_t ins;

            /* Build route without segment: stops minus stops[start..start+seg_k) */
            uint32_t reduced_len = stop_len - (uint32_t)seg_k;

            for (ins = 0; ins <= reduced_len; ins++) {
                double new_dist = 0.0;
                uint32_t r, dst;

                /* Skip identity move */
                if (ins == start || ins == start + 1) continue;
                /* Adjust insertion position for the gap */
                uint32_t adj_ins = (ins > start) ? ins + (uint32_t)seg_k : ins;
                if (adj_ins == start) continue;

                /* Build candidate: remove segment, then insert at position */
                dst = 0;
                for (r = 0; r < stop_len; r++) {
                    if (r >= start && r < start + (uint32_t)seg_k) continue;
                    candidate[dst++] = stops[r];
                }
                /* Insert segment at ins using hoisted final_cand buffer */
                if (ins > 0)
                    memcpy(final_cand, candidate, (size_t)ins * sizeof(SGRouteStop));
                memcpy(&final_cand[ins], &stops[start],
                       (size_t)seg_k * sizeof(SGRouteStop));
                if (ins < reduced_len)
                    memcpy(&final_cand[ins + seg_k], &candidate[ins],
                           (size_t)(reduced_len - ins) * sizeof(SGRouteStop));

                if (!sg_route_stop_sequence_feasible(ctx, v, final_cand, stop_len, &new_dist) ||
                    new_dist >= sol->route_distance[v] - 1e-9) {
                    continue;
                }

                /* Apply */
                memcpy(sg_route_vehicle_stop_ptr(sol, v), final_cand,
                       (size_t)stop_len * sizeof(SGRouteStop));
                for (r = 0; r < stop_len; r++) {
                    uint32_t req = final_cand[r].request_id;
                    if (final_cand[r].is_pickup)
                        sol->request_pickup_stop_pos[req] = r;
                    else
                        sol->request_delivery_stop_pos[req] = r;
                }
                sol->total_distance += (new_dist - sol->route_distance[v]);
                sol->route_distance[v] = new_dist;
                sg_route_update_timing(ctx, sol, v);

                if (heap_buf) free(candidate);
                return 1;
            }
        }
    }

    if (heap_buf) free(candidate);
    return 0;
}

/* Education: run intra-route LS on modified vehicles only (Phase 2). */
void sg_route_educate(SGContext *ctx, SGRouteSolution *sol) {
    uint32_t v;

    if (!ctx || !sol) return;
    if (ctx->current_phase != SG_PHASE_2_POLISH) return;
    if (!ctx->modified_vehicles) return;

    for (v = 0; v < sol->num_vehicles && !sg_cancelled(ctx); v++) {
        if (!sg_modified_vehicles_test(ctx, v)) continue;
        if (sol->route_stop_lengths[v] < 3) continue;

        /* Single pass: try 2-opt, then OR-opt */
        if (!sg_educate_2opt_intra(ctx, sol, v))
            sg_educate_or_opt_intra(ctx, sol, v);
    }
}

static ARStatus sg_route_try_eliminate_vehicle(const SGContext *ctx,
                                               SGRouteSolution *sol,
                                               uint32_t vehicle_id,
                                               const SGTimeBudget *tb,
                                               SGUndoTx *tx) {
    uint32_t route_len;
    uint32_t *removed_requests = NULL;
    ARStatus status = AR_STATUS_OK;
    uint32_t i;

    if (!ctx || !sol || vehicle_id >= sol->num_vehicles) {
        return AR_STATUS_INVALID_ARG;
    }

    route_len = sol->route_lengths[vehicle_id];
    if (route_len == 0) {
        return AR_STATUS_OK;
    }

    if (tx && !sg_undo_touch_vehicle((SGContext *)ctx, sol, tx, vehicle_id)) {
        return AR_STATUS_OUT_OF_MEMORY;
    }

    removed_requests = (uint32_t *)malloc((size_t)route_len * sizeof(uint32_t));
    if (!removed_requests) {
        return AR_STATUS_OUT_OF_MEMORY;
    }
    memcpy(removed_requests, sg_route_vehicle_ptr_const(sol, vehicle_id),
           (size_t)route_len * sizeof(uint32_t));

    /* Insert tighter windows first to reduce dead-end reinsertion failures. */
    for (i = 1; i < route_len; i++) {
        uint32_t key = removed_requests[i];
        int32_t key_width = INT32_MAX;
        uint32_t j = i;
        (void)sg_request_tw_width(ctx, key, &key_width);

        while (j > 0) {
            uint32_t prev = removed_requests[j - 1];
            int32_t prev_width = INT32_MAX;
            (void)sg_request_tw_width(ctx, prev, &prev_width);
            if (prev_width < key_width ||
                (prev_width == key_width && prev <= key)) {
                break;
            }
            removed_requests[j] = prev;
            j--;
        }
        removed_requests[j] = key;
    }

    status = sg_route_unassign_removed_requests(ctx, sol, removed_requests, (int)route_len);
    if (status != AR_STATUS_OK) {
        free(removed_requests);
        return status;
    }

    {
        SGBudgetProbe probe;
        sg_budget_probe_init(&probe, tb, SG_BUDGET_PROBE_INTERVAL);

        for (i = 0; i < route_len; i++) {
            uint32_t request_id = removed_requests[i];
            uint32_t best_vehicle = UINT32_MAX;
            uint32_t best_pos = UINT32_MAX;
            uint32_t best_pickup_pos = UINT32_MAX;
            uint32_t best_delivery_pos = UINT32_MAX;
            double best_route_distance = 0.0;

            if (sg_budget_probe_expired(&probe)) {
                free(removed_requests);
                return AR_STATUS_LIMIT;
            }
            if (!sg_route_find_best_insertion_for_request(ctx, sol, request_id, vehicle_id,
                                                          &best_vehicle, &best_pos,
                                                          &best_pickup_pos, &best_delivery_pos,
                                                          &best_route_distance)) {
                free(removed_requests);
                return AR_STATUS_LIMIT;
            }
            if (tx && !sg_undo_touch_vehicle((SGContext *)ctx, sol, tx, best_vehicle)) {
                free(removed_requests);
                return AR_STATUS_OUT_OF_MEMORY;
            }
            if (best_pickup_pos != UINT32_MAX && best_delivery_pos != UINT32_MAX) {
                status = sg_route_apply_pd_insertion(ctx, sol, request_id, best_vehicle,
                                                      best_pickup_pos, best_delivery_pos,
                                                      best_route_distance);
            } else {
                status = sg_route_apply_insertion(ctx, sol, request_id, best_vehicle, best_pos,
                                                  best_route_distance);
            }
            if (status != AR_STATUS_OK) {
                free(removed_requests);
                return status;
            }
        }
    }

    free(removed_requests);
    return sol->route_lengths[vehicle_id] == 0 ? AR_STATUS_OK : AR_STATUS_LIMIT;
}

static int sg_route_try_exchange_once(const SGContext *ctx, SGRouteSolution *sol) {
    uint32_t count;
    uint32_t *requests = NULL;
    uint32_t i;
    uint32_t j;
    int improved = 0;

    if (!ctx || !sol) {
        return 0;
    }
    count = sol->base.num_assigned;
    if (count < 2) {
        return 0;
    }

    requests = (uint32_t *)malloc((size_t)count * sizeof(uint32_t));
    if (!requests) {
        return 0;
    }
    memcpy(requests, sol->base.assigned_ids, (size_t)count * sizeof(uint32_t));

    for (i = 0; i < count && !improved; i++) {
        uint32_t req_a = requests[i];
        if (req_a >= sol->base.total_requests || !sol->base.assigned_flags[req_a]) {
            continue;
        }

        for (j = i + 1; j < count; j++) {
            uint32_t req_b = requests[j];
            uint32_t ids[2];
            uint32_t vehicle_a;
            uint32_t vehicle_b;
            uint32_t best_vehicle_a = UINT32_MAX;
            uint32_t best_pos_a = UINT32_MAX;
            uint32_t best_vehicle_b = UINT32_MAX;
            uint32_t best_pos_b = UINT32_MAX;
            double best_dist_a = 0.0;
            double best_dist_b = 0.0;
            double before_cost;
            SGUndoTx tx;
            ARStatus status;

            if (req_b >= sol->base.total_requests || !sol->base.assigned_flags[req_b]) {
                continue;
            }

            vehicle_a = sol->request_vehicle[req_a];
            vehicle_b = sol->request_vehicle[req_b];
            if (vehicle_a >= sol->num_vehicles || vehicle_b >= sol->num_vehicles) {
                continue;
            }

            /* Skip if either request is frozen — re-insertion can't guarantee
             * the frozen request stays on its assigned vehicle */
            if (sg_request_is_frozen(ctx, req_a) || sg_request_is_frozen(ctx, req_b)) {
                continue;
            }

            /* Neighbor pruning: skip inter-route exchange if neither request
             * has nearby stops on the other vehicle */
            if (vehicle_a != vehicle_b && ctx->neighbor_index.neighbors) {
                if (!sg_neighbor_vehicle_has_nearby(&ctx->neighbor_index, ctx,
                                                     sol, vehicle_b, req_a) &&
                    !sg_neighbor_vehicle_has_nearby(&ctx->neighbor_index, ctx,
                                                     sol, vehicle_a, req_b))
                    continue;
            }

            if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_WITH_BASE, &tx)) {
                continue;
            }
            before_cost = sg_route_solution_cost(sol, (void *)ctx);
            if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, vehicle_a) ||
                !sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, vehicle_b)) {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                continue;
            }

            ids[0] = req_a;
            ids[1] = req_b;
            status = sg_route_unassign_removed_requests(ctx, sol, ids, 2);
            if (status != AR_STATUS_OK) {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                continue;
            }

            {
                uint32_t pickup_pos_a = UINT32_MAX, delivery_pos_a = UINT32_MAX;
                uint32_t pickup_pos_b = UINT32_MAX, delivery_pos_b = UINT32_MAX;

                if (!sg_route_find_best_insertion_no_new_vehicle(ctx, sol, req_a, vehicle_b,
                                                                 &best_vehicle_a, &best_pos_a,
                                                                 &pickup_pos_a, &delivery_pos_a,
                                                                 &best_dist_a)) {
                    sg_undo_rollback((SGContext *)ctx, sol, &tx);
                    continue;
                }
                if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, best_vehicle_a)) {
                    sg_undo_rollback((SGContext *)ctx, sol, &tx);
                    continue;
                }
                if (pickup_pos_a != UINT32_MAX && delivery_pos_a != UINT32_MAX) {
                    status = sg_route_apply_pd_insertion(ctx, sol, req_a, best_vehicle_a,
                                                         pickup_pos_a, delivery_pos_a, best_dist_a);
                } else {
                    status = sg_route_apply_insertion(ctx, sol, req_a, best_vehicle_a,
                                                      best_pos_a, best_dist_a);
                }
                if (status != AR_STATUS_OK) {
                    sg_undo_rollback((SGContext *)ctx, sol, &tx);
                    continue;
                }

                if (!sg_route_find_best_insertion_no_new_vehicle(ctx, sol, req_b, vehicle_a,
                                                                 &best_vehicle_b, &best_pos_b,
                                                                 &pickup_pos_b, &delivery_pos_b,
                                                                 &best_dist_b)) {
                    sg_undo_rollback((SGContext *)ctx, sol, &tx);
                    continue;
                }
                if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, best_vehicle_b)) {
                    sg_undo_rollback((SGContext *)ctx, sol, &tx);
                    continue;
                }
                if (pickup_pos_b != UINT32_MAX && delivery_pos_b != UINT32_MAX) {
                    status = sg_route_apply_pd_insertion(ctx, sol, req_b, best_vehicle_b,
                                                         pickup_pos_b, delivery_pos_b, best_dist_b);
                } else {
                    status = sg_route_apply_insertion(ctx, sol, req_b, best_vehicle_b,
                                                      best_pos_b, best_dist_b);
                }
            }
            if (status != AR_STATUS_OK) {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                continue;
            }

            if (sol->base.num_unassigned == 0 &&
                sg_route_solution_cost(sol, (void *)ctx) < before_cost - 1e-9) {
                sg_undo_commit((SGContext *)ctx, &tx);
                improved = 1;
                break;
            }

            sg_undo_rollback((SGContext *)ctx, sol, &tx);
        }
    }

    free(requests);
    return improved;
}

static int sg_route_try_2opt_star_once(const SGContext *ctx, SGRouteSolution *sol) {
    uint32_t *candidate_a = NULL;
    uint32_t *candidate_b = NULL;
    uint32_t va;
    int improved = 0;
    int use_scratch = 0;

    if (!ctx || !sol || sol->num_vehicles < 2 || sol->route_stride == 0) {
        return 0;
    }

    if (ctx->scratch.candidate_a) {
        use_scratch = 1;
        candidate_a = ctx->scratch.candidate_a;
        candidate_b = ctx->scratch.candidate_b;
    } else {
        candidate_a = (uint32_t *)malloc((size_t)sol->route_stride * sizeof(uint32_t));
        candidate_b = (uint32_t *)malloc((size_t)sol->route_stride * sizeof(uint32_t));
        if (!candidate_a || !candidate_b) {
            free(candidate_a);
            free(candidate_b);
            return 0;
        }
    }

    for (va = 0; va < sol->num_vehicles && !improved; va++) {
        uint32_t vb;
        uint32_t len_a = sol->route_lengths[va];
        if (len_a < 2) {
            continue;
        }

        for (vb = va + 1; vb < sol->num_vehicles; vb++) {
            uint32_t len_b = sol->route_lengths[vb];
            const uint32_t *route_a;
            const uint32_t *route_b;
            uint32_t cut_a;
            if (len_b < 2) {
                continue;
            }

            /* Neighbor pruning: skip vehicle pair if no stops on route_a
             * are near any stop on route_b */
            if (ctx->neighbor_index.neighbors) {
                const uint32_t *ra = sg_route_vehicle_ptr_const(sol, va);
                int pair_near = 0;
                uint32_t si;
                for (si = 0; si < len_a && !pair_near; si++) {
                    if (sg_neighbor_vehicle_has_nearby(&ctx->neighbor_index, ctx,
                                                        sol, vb, ra[si]))
                        pair_near = 1;
                }
                if (!pair_near) continue;
            }

            route_a = sg_route_vehicle_ptr_const(sol, va);
            route_b = sg_route_vehicle_ptr_const(sol, vb);

            for (cut_a = 1; cut_a < len_a && !improved; cut_a++) {
                uint32_t cut_b;
                for (cut_b = 1; cut_b < len_b; cut_b++) {
                    uint32_t new_len_a = cut_a + (len_b - cut_b);
                    uint32_t new_len_b = cut_b + (len_a - cut_a);
                    double new_dist_a = 0.0;
                    double new_dist_b = 0.0;
                    double new_total;
                    uint32_t r;

                    if (new_len_a > sol->route_stride || new_len_b > sol->route_stride) {
                        continue;
                    }

                    /* Skip if any frozen request would change vehicle */
                    if (ctx->has_frozen) {
                        int frozen_conflict = 0;
                        uint32_t fi;
                        for (fi = cut_a; fi < len_a && !frozen_conflict; fi++) {
                            if (sg_request_is_frozen(ctx, route_a[fi])) frozen_conflict = 1;
                        }
                        for (fi = cut_b; fi < len_b && !frozen_conflict; fi++) {
                            if (sg_request_is_frozen(ctx, route_b[fi])) frozen_conflict = 1;
                        }
                        if (frozen_conflict) continue;
                    }

                    /* O(1) concat pre-filter: skip if distance can't improve */
                    {
                        double concat_total;
                        if (sg_concat_eval_2opt_star(ctx, sol, va, cut_a, vb, cut_b,
                                                      &concat_total) &&
                            concat_total >= sol->total_distance - 1e-9) {
                            continue;
                        }
                    }

                    memcpy(candidate_a, route_a, (size_t)cut_a * sizeof(uint32_t));
                    memcpy(&candidate_a[cut_a], &route_b[cut_b],
                           (size_t)(len_b - cut_b) * sizeof(uint32_t));
                    memcpy(candidate_b, route_b, (size_t)cut_b * sizeof(uint32_t));
                    memcpy(&candidate_b[cut_b], &route_a[cut_a],
                           (size_t)(len_a - cut_a) * sizeof(uint32_t));

                    if (!sg_route_candidate_compat_ok(ctx, va, candidate_a, new_len_a) ||
                        !sg_route_candidate_compat_ok(ctx, vb, candidate_b, new_len_b)) {
                        continue;
                    }
                    if (!sg_route_sequence_feasible_distance(ctx, va, candidate_a, new_len_a,
                                                             &new_dist_a, NULL) ||
                        !sg_route_sequence_feasible_distance(ctx, vb, candidate_b, new_len_b,
                                                             &new_dist_b, NULL)) {
                        continue;
                    }

                    new_total = sol->total_distance - sol->route_distance[va] -
                                sol->route_distance[vb] + new_dist_a + new_dist_b;
                    if (new_total >= sol->total_distance - 1e-9) {
                        continue;
                    }

                    {
                        SGUndoTx tx;
                        if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_VEHICLES_ONLY, &tx)) {
                            continue;
                        }
                        if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, va) ||
                            !sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, vb)) {
                            sg_undo_rollback((SGContext *)ctx, sol, &tx);
                            continue;
                        }

                        memcpy(sg_route_vehicle_ptr(sol, va), candidate_a,
                               (size_t)new_len_a * sizeof(uint32_t));
                        memcpy(sg_route_vehicle_ptr(sol, vb), candidate_b,
                               (size_t)new_len_b * sizeof(uint32_t));
                        sol->route_lengths[va] = new_len_a;
                        sol->route_lengths[vb] = new_len_b;

                        for (r = 0; r < sol->base.total_requests; r++) {
                            if (sol->request_vehicle[r] == va || sol->request_vehicle[r] == vb) {
                                sol->request_vehicle[r] = UINT32_MAX;
                                sol->request_pos[r] = UINT32_MAX;
                                sol->request_pickup_stop_pos[r] = UINT32_MAX;
                                sol->request_delivery_stop_pos[r] = UINT32_MAX;
                            }
                        }

                        for (r = 0; r < new_len_a; r++) {
                            uint32_t req = candidate_a[r];
                            sol->request_vehicle[req] = va;
                            sol->request_pos[req] = r;
                        }
                        for (r = 0; r < new_len_b; r++) {
                            uint32_t req = candidate_b[r];
                            sol->request_vehicle[req] = vb;
                            sol->request_pos[req] = r;
                        }

                        if (!sg_route_rebuild_vehicle_stop_state(ctx, sol, va) ||
                            !sg_route_rebuild_vehicle_stop_state(ctx, sol, vb)) {
                            sg_undo_rollback((SGContext *)ctx, sol, &tx);
                            route_a = sg_route_vehicle_ptr_const(sol, va);
                            route_b = sg_route_vehicle_ptr_const(sol, vb);
                            continue;
                        }

                        sg_route_update_timing(ctx, sol, va);
                        sg_route_update_timing(ctx, sol, vb);
                        sg_route_update_load(ctx, sol, va);
                        sg_route_update_load(ctx, sol, vb);
                        sg_route_recompute_compat_tracking(ctx, sol, va);
                        sg_route_recompute_compat_tracking(ctx, sol, vb);
                        sol->total_distance = new_total;
                        sg_undo_commit((SGContext *)ctx, &tx);
                        improved = 1;
                        break;
                    }
                }
            }
        }
    }

    if (!use_scratch) { free(candidate_a); free(candidate_b); }
    return improved;
}

static int sg_route_try_or_opt_once(const SGContext *ctx, SGRouteSolution *sol) {
    uint32_t *candidate_src = NULL;
    uint32_t *candidate_dst = NULL;
    uint32_t va;
    int improved = 0;
    int use_scratch = 0;

    if (!ctx || !sol || sol->route_stride == 0) {
        return 0;
    }

    if (ctx->scratch.candidate_a) {
        use_scratch = 1;
        candidate_src = ctx->scratch.candidate_a;
        candidate_dst = ctx->scratch.candidate_b;
    } else {
        candidate_src = (uint32_t *)malloc((size_t)sol->route_stride * sizeof(uint32_t));
        candidate_dst = (uint32_t *)malloc((size_t)sol->route_stride * sizeof(uint32_t));
        if (!candidate_src || !candidate_dst) {
            free(candidate_src);
            free(candidate_dst);
            return 0;
        }
    }

    for (va = 0; va < sol->num_vehicles && !improved; va++) {
        uint32_t len_a = sol->route_lengths[va];
        const uint32_t *route_a;
        int k;

        if (len_a < 2) {
            continue;
        }
        route_a = sg_route_vehicle_ptr_const(sol, va);

        for (k = 3; k >= 1 && !improved; k--) {
            uint32_t start;

            if ((uint32_t)k > len_a) {
                continue;
            }

            for (start = 0; start + (uint32_t)k <= len_a && !improved; start++) {
                uint32_t src_len = len_a - (uint32_t)k;
                double src_dist = 0.0;
                uint32_t vb;

                /* Build source route (route_a without segment) */
                if (start > 0) {
                    memcpy(candidate_src, route_a,
                           (size_t)start * sizeof(uint32_t));
                }
                if (start + (uint32_t)k < len_a) {
                    memcpy(&candidate_src[start], &route_a[start + k],
                           (size_t)(len_a - start - (uint32_t)k) * sizeof(uint32_t));
                }

                /* Check source feasibility */
                if (src_len > 0) {
                    if (!sg_route_sequence_feasible_distance(
                            ctx, va, candidate_src, src_len, &src_dist, NULL)) {
                        continue;
                    }
                }

                /* Skip segment with frozen requests for cross-vehicle moves */
                {
                    int has_frozen_in_seg = 0;
                    if (ctx->has_frozen) {
                        uint32_t fi;
                        for (fi = start; fi < start + (uint32_t)k; fi++) {
                            if (sg_request_is_frozen(ctx, route_a[fi])) {
                                has_frozen_in_seg = 1;
                                break;
                            }
                        }
                    }

                /* Try each target vehicle */
                for (vb = 0; vb < sol->num_vehicles && !improved; vb++) {
                    uint32_t len_b;
                    const uint32_t *route_b_base;
                    uint32_t ins;

                    /* Don't create new routes on empty vehicles */
                    if (va != vb && sol->route_lengths[vb] == 0) {
                        continue;
                    }

                    /* Skip cross-vehicle if segment has frozen requests */
                    if (va != vb && has_frozen_in_seg) {
                        continue;
                    }

                    /* Neighbor pruning: skip inter-route OR-opt if no request
                     * in the segment is near any stop on the target vehicle */
                    if (va != vb && ctx->neighbor_index.neighbors) {
                        int any_near = 0;
                        uint32_t si;
                        for (si = start; si < start + (uint32_t)k && !any_near; si++) {
                            if (sg_neighbor_vehicle_has_nearby(&ctx->neighbor_index, ctx,
                                                                sol, vb, route_a[si]))
                                any_near = 1;
                        }
                        if (!any_near) continue;
                    }

                    if (va == vb) {
                        len_b = src_len;
                        route_b_base = candidate_src;
                    } else {
                        len_b = sol->route_lengths[vb];
                        route_b_base = sg_route_vehicle_ptr_const(sol, vb);
                    }

                    for (ins = 0; ins <= len_b; ins++) {
                        uint32_t dst_len = len_b + (uint32_t)k;
                        double dst_dist = 0.0;
                        double new_total;

                        if (dst_len > sol->route_stride) {
                            continue;
                        }

                        /* Skip identity move (intra-route, same position) */
                        if (va == vb && ins == start) {
                            continue;
                        }

                        /* O(1) concat pre-filter for inter-vehicle OR-opt */
                        if (va != vb) {
                            double concat_total;
                            if (sg_concat_eval_or_opt(ctx, sol, va, start, (uint32_t)k,
                                                       vb, ins, &concat_total) &&
                                concat_total >= sol->total_distance - 1e-9) {
                                continue;
                            }
                        }

                        /* Build destination route */
                        if (ins > 0) {
                            memcpy(candidate_dst, route_b_base,
                                   (size_t)ins * sizeof(uint32_t));
                        }
                        memcpy(&candidate_dst[ins], &route_a[start],
                               (size_t)k * sizeof(uint32_t));
                        if (ins < len_b) {
                            memcpy(&candidate_dst[ins + k], &route_b_base[ins],
                                   (size_t)(len_b - ins) * sizeof(uint32_t));
                        }

                        if (va != vb &&
                            !sg_route_candidate_compat_ok(ctx, vb, candidate_dst, dst_len)) {
                            continue;
                        }
                        if (!sg_route_sequence_feasible_distance(
                                ctx, vb, candidate_dst, dst_len, &dst_dist, NULL)) {
                            continue;
                        }

                        /* Compute improvement */
                        if (va == vb) {
                            new_total = sol->total_distance
                                        - sol->route_distance[va] + dst_dist;
                        } else {
                            new_total = sol->total_distance
                                        - sol->route_distance[va]
                                        - sol->route_distance[vb]
                                        + src_dist + dst_dist;
                        }

                        if (new_total >= sol->total_distance - 1e-9) {
                            continue;
                        }

                        /* Apply the move */
                        {
                            SGUndoTx tx;
                            uint32_t r;

                            if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_VEHICLES_ONLY, &tx)) {
                                continue;
                            }
                            if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, va) ||
                                (va != vb &&
                                 !sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, vb))) {
                                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                                continue;
                            }

                            if (va == vb) {
                                memcpy(sg_route_vehicle_ptr(sol, va), candidate_dst,
                                       (size_t)dst_len * sizeof(uint32_t));
                                sol->route_lengths[va] = dst_len;
                            } else {
                                memcpy(sg_route_vehicle_ptr(sol, va), candidate_src,
                                       (size_t)src_len * sizeof(uint32_t));
                                sol->route_lengths[va] = src_len;
                                memcpy(sg_route_vehicle_ptr(sol, vb), candidate_dst,
                                       (size_t)dst_len * sizeof(uint32_t));
                                sol->route_lengths[vb] = dst_len;
                            }

                            /* Update request-vehicle mapping */
                            for (r = 0; r < sol->base.total_requests; r++) {
                                if (sol->request_vehicle[r] == va ||
                                    (va != vb && sol->request_vehicle[r] == vb)) {
                                    sol->request_vehicle[r] = UINT32_MAX;
                                    sol->request_pos[r] = UINT32_MAX;
                                    sol->request_pickup_stop_pos[r] = UINT32_MAX;
                                    sol->request_delivery_stop_pos[r] = UINT32_MAX;
                                }
                            }

                            if (va == vb) {
                                for (r = 0; r < dst_len; r++) {
                                    sol->request_vehicle[candidate_dst[r]] = va;
                                    sol->request_pos[candidate_dst[r]] = r;
                                }
                            } else {
                                for (r = 0; r < src_len; r++) {
                                    sol->request_vehicle[candidate_src[r]] = va;
                                    sol->request_pos[candidate_src[r]] = r;
                                }
                                for (r = 0; r < dst_len; r++) {
                                    sol->request_vehicle[candidate_dst[r]] = vb;
                                    sol->request_pos[candidate_dst[r]] = r;
                                }
                            }

                            /* Rebuild stop state */
                            if (!sg_route_rebuild_vehicle_stop_state(ctx, sol, va) ||
                                (va != vb &&
                                 !sg_route_rebuild_vehicle_stop_state(ctx, sol, vb))) {
                                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                                route_a = sg_route_vehicle_ptr_const(sol, va);
                                route_b_base = (va == vb) ? candidate_src : sg_route_vehicle_ptr_const(sol, vb);
                                continue;
                            }

                            sg_route_update_timing(ctx, sol, va);
                            sg_route_update_load(ctx, sol, va);
                            if (va != vb) {
                                sg_route_update_timing(ctx, sol, vb);
                                sg_route_update_load(ctx, sol, vb);
                            }
                            sg_route_recompute_compat_tracking(ctx, sol, va);
                            if (va != vb) {
                                sg_route_recompute_compat_tracking(ctx, sol, vb);
                            }

                            /* Update distances */
                            if (va == vb) {
                                sol->route_distance[va] = dst_dist;
                            } else {
                                sol->route_distance[va] = src_dist;
                                sol->route_distance[vb] = dst_dist;
                            }
                            sol->total_distance = new_total;

                            /* Update vehicles_used */
                            {
                                uint32_t v, used = 0;
                                for (v = 0; v < sol->num_vehicles; v++) {
                                    if (sol->route_lengths[v] > 0) {
                                        used++;
                                    }
                                }
                                sol->vehicles_used = used;
                            }

                            sg_undo_commit((SGContext *)ctx, &tx);
                            improved = 1;
                            break;
                        }
                    }
                }
                } /* close has_frozen_in_seg block */
            }
        }
    }

    if (!use_scratch) { free(candidate_src); free(candidate_dst); }
    return improved;
}

static int sg_route_try_cross_exchange_once(const SGContext *ctx, SGRouteSolution *sol) {
    uint32_t *candidate_a = NULL;
    uint32_t *candidate_b = NULL;
    uint32_t va;
    int improved = 0;
    int use_scratch = 0;

    if (!ctx || !sol || sol->num_vehicles < 2 || sol->route_stride == 0) {
        return 0;
    }

    if (ctx->scratch.candidate_a) {
        use_scratch = 1;
        candidate_a = ctx->scratch.candidate_a;
        candidate_b = ctx->scratch.candidate_b;
    } else {
        candidate_a = (uint32_t *)malloc((size_t)sol->route_stride * sizeof(uint32_t));
        candidate_b = (uint32_t *)malloc((size_t)sol->route_stride * sizeof(uint32_t));
        if (!candidate_a || !candidate_b) {
            free(candidate_a);
            free(candidate_b);
            return 0;
        }
    }

    for (va = 0; va < sol->num_vehicles && !improved; va++) {
        uint32_t vb;
        uint32_t len_a = sol->route_lengths[va];
        if (len_a == 0) {
            continue;
        }

        for (vb = va + 1; vb < sol->num_vehicles && !improved; vb++) {
            uint32_t len_b = sol->route_lengths[vb];
            const uint32_t *route_a;
            const uint32_t *route_b;
            int sa;

            if (len_b == 0) {
                continue;
            }

            /* Neighbor pruning: skip vehicle pair if no stops on route_a
             * are near any stop on route_b */
            if (ctx->neighbor_index.neighbors) {
                const uint32_t *ra_tmp = sg_route_vehicle_ptr_const(sol, va);
                int pair_near = 0;
                uint32_t si;
                for (si = 0; si < len_a && !pair_near; si++) {
                    if (sg_neighbor_vehicle_has_nearby(&ctx->neighbor_index, ctx,
                                                        sol, vb, ra_tmp[si]))
                        pair_near = 1;
                }
                if (!pair_near) continue;
            }

            route_a = sg_route_vehicle_ptr_const(sol, va);
            route_b = sg_route_vehicle_ptr_const(sol, vb);

            for (sa = 1; sa <= 3 && !improved; sa++) {
                int sb;
                if ((uint32_t)sa > len_a) {
                    break;
                }

                for (sb = 1; sb <= 3 && !improved; sb++) {
                    uint32_t ia;
                    if ((uint32_t)sb > len_b) {
                        break;
                    }

                    for (ia = 0; ia + (uint32_t)sa <= len_a && !improved; ia++) {
                        uint32_t ib;

                        /* Skip if any frozen request in route_a segment */
                        if (ctx->has_frozen) {
                            int frozen_a = 0;
                            uint32_t fi;
                            for (fi = ia; fi < ia + (uint32_t)sa; fi++) {
                                if (sg_request_is_frozen(ctx, route_a[fi])) { frozen_a = 1; break; }
                            }
                            if (frozen_a) continue;
                        }

                        for (ib = 0; ib + (uint32_t)sb <= len_b; ib++) {
                            uint32_t new_len_a = len_a - (uint32_t)sa + (uint32_t)sb;
                            uint32_t new_len_b = len_b - (uint32_t)sb + (uint32_t)sa;
                            double new_dist_a = 0.0;
                            double new_dist_b = 0.0;
                            double new_total;

                            /* Skip identity swap (same size at same positions on same route
                               is impossible since va < vb, but skip sa==sb same content). */
                            if (sa == sb && ia == ib && va == vb) {
                                continue;
                            }

                            /* Skip if any frozen request in route_b segment */
                            if (ctx->has_frozen) {
                                int frozen_b = 0;
                                uint32_t fi;
                                for (fi = ib; fi < ib + (uint32_t)sb; fi++) {
                                    if (sg_request_is_frozen(ctx, route_b[fi])) { frozen_b = 1; break; }
                                }
                                if (frozen_b) continue;
                            }

                            if (new_len_a > sol->route_stride ||
                                new_len_b > sol->route_stride) {
                                continue;
                            }

                            /* O(1) concat pre-filter: skip if distance can't improve */
                            {
                                double concat_total;
                                if (sg_concat_eval_cross_exchange(ctx, sol, va, ia, (uint32_t)sa,
                                                                   vb, ib, (uint32_t)sb,
                                                                   &concat_total) &&
                                    concat_total >= sol->total_distance - 1e-9) {
                                    continue;
                                }
                            }

                            /* Build candidate A: A[0..ia-1] + B[ib..ib+sb-1] + A[ia+sa..end] */
                            if (ia > 0) {
                                memcpy(candidate_a, route_a,
                                       (size_t)ia * sizeof(uint32_t));
                            }
                            memcpy(&candidate_a[ia], &route_b[ib],
                                   (size_t)sb * sizeof(uint32_t));
                            if (ia + (uint32_t)sa < len_a) {
                                memcpy(&candidate_a[ia + (uint32_t)sb],
                                       &route_a[ia + (uint32_t)sa],
                                       (size_t)(len_a - ia - (uint32_t)sa) * sizeof(uint32_t));
                            }

                            /* Build candidate B: B[0..ib-1] + A[ia..ia+sa-1] + B[ib+sb..end] */
                            if (ib > 0) {
                                memcpy(candidate_b, route_b,
                                       (size_t)ib * sizeof(uint32_t));
                            }
                            memcpy(&candidate_b[ib], &route_a[ia],
                                   (size_t)sa * sizeof(uint32_t));
                            if (ib + (uint32_t)sb < len_b) {
                                memcpy(&candidate_b[ib + (uint32_t)sa],
                                       &route_b[ib + (uint32_t)sb],
                                       (size_t)(len_b - ib - (uint32_t)sb) * sizeof(uint32_t));
                            }

                            if (!sg_route_candidate_compat_ok(ctx, va, candidate_a, new_len_a) ||
                                !sg_route_candidate_compat_ok(ctx, vb, candidate_b, new_len_b)) {
                                continue;
                            }
                            if (!sg_route_sequence_feasible_distance(
                                    ctx, va, candidate_a, new_len_a,
                                    &new_dist_a, NULL) ||
                                !sg_route_sequence_feasible_distance(
                                    ctx, vb, candidate_b, new_len_b,
                                    &new_dist_b, NULL)) {
                                continue;
                            }

                            new_total = sol->total_distance
                                        - sol->route_distance[va]
                                        - sol->route_distance[vb]
                                        + new_dist_a + new_dist_b;
                            if (new_total >= sol->total_distance - 1e-9) {
                                continue;
                            }

                            /* Apply the move */
                            {
                                SGUndoTx tx;
                                uint32_t r;

                                if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_VEHICLES_ONLY, &tx)) {
                                    continue;
                                }
                                if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, va) ||
                                    !sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, vb)) {
                                    sg_undo_rollback((SGContext *)ctx, sol, &tx);
                                    continue;
                                }

                                memcpy(sg_route_vehicle_ptr(sol, va), candidate_a,
                                       (size_t)new_len_a * sizeof(uint32_t));
                                memcpy(sg_route_vehicle_ptr(sol, vb), candidate_b,
                                       (size_t)new_len_b * sizeof(uint32_t));
                                sol->route_lengths[va] = new_len_a;
                                sol->route_lengths[vb] = new_len_b;

                                for (r = 0; r < sol->base.total_requests; r++) {
                                    if (sol->request_vehicle[r] == va ||
                                        sol->request_vehicle[r] == vb) {
                                        sol->request_vehicle[r] = UINT32_MAX;
                                        sol->request_pos[r] = UINT32_MAX;
                                        sol->request_pickup_stop_pos[r] = UINT32_MAX;
                                        sol->request_delivery_stop_pos[r] = UINT32_MAX;
                                    }
                                }

                                for (r = 0; r < new_len_a; r++) {
                                    uint32_t req = candidate_a[r];
                                    sol->request_vehicle[req] = va;
                                    sol->request_pos[req] = r;
                                }
                                for (r = 0; r < new_len_b; r++) {
                                    uint32_t req = candidate_b[r];
                                    sol->request_vehicle[req] = vb;
                                    sol->request_pos[req] = r;
                                }

                                if (!sg_route_rebuild_vehicle_stop_state(ctx, sol, va) ||
                                    !sg_route_rebuild_vehicle_stop_state(ctx, sol, vb)) {
                                    sg_undo_rollback((SGContext *)ctx, sol, &tx);
                                    route_a = sg_route_vehicle_ptr_const(sol, va);
                                    route_b = sg_route_vehicle_ptr_const(sol, vb);
                                    continue;
                                }

                                sg_route_update_timing(ctx, sol, va);
                                sg_route_update_timing(ctx, sol, vb);
                                sg_route_update_load(ctx, sol, va);
                                sg_route_update_load(ctx, sol, vb);
                                sg_route_recompute_compat_tracking(ctx, sol, va);
                                sg_route_recompute_compat_tracking(ctx, sol, vb);
                                sol->route_distance[va] = new_dist_a;
                                sol->route_distance[vb] = new_dist_b;
                                sol->total_distance = new_total;

                                sg_undo_commit((SGContext *)ctx, &tx);
                                improved = 1;
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    if (!use_scratch) { free(candidate_a); free(candidate_b); }
    return improved;
}

void sg_route_restore_from_backup_ctx(SGContext *ctx, SGRouteSolution *sol,
                                      SGRouteSolution *backup) {
    if (!sol || !backup || sol == backup) {
        return;
    }
    /* Defensive guard: never destroy or pool an arena still referenced by sol */
    if (sol->arena && sol->arena == backup->arena) {
        if (sol->report_flex_waited &&
            sol->report_flex_waited != backup->report_flex_waited) {
            free(sol->report_flex_waited);
        }
        *sol = *backup;
        free(backup);
        return;
    }
    if (ctx && sol->arena && ctx->solution_arena_size > 0 &&
        sol->arena->capacity == ctx->solution_arena_size) {
        /* Transfer backup ownership to *sol and return discarded arena to pool */
        SGRouteSolution tmp = *sol;
        *sol = *backup;
        *backup = tmp;
        sg_route_solution_free(backup, (void *)ctx);
        return;
    }
    sg_route_solution_reset(sol);
    *sol = *backup;
    free(backup);
}

void sg_route_restore_from_backup(SGRouteSolution *sol, SGRouteSolution *backup) {
    sg_route_restore_from_backup_ctx(NULL, sol, backup);
}

int sg_route_find_best_insertion_for_request(const SGContext *ctx,
                                             const SGRouteSolution *sol,
                                             uint32_t request_id,
                                             uint32_t forbidden_vehicle,
                                             uint32_t *best_vehicle_out,
                                             uint32_t *best_pos_out,
                                             uint32_t *best_pickup_pos_out,
                                             uint32_t *best_delivery_pos_out,
                                             double *best_route_distance_out) {
    double best_score = INFINITY;
    uint32_t v;
    int found = 0;
    int is_pd;

    if (!ctx || !sol || !best_vehicle_out || !best_pos_out ||
        !best_pickup_pos_out || !best_delivery_pos_out ||
        !best_route_distance_out || request_id >= sol->base.total_requests) {
        return 0;
    }

    is_pd = (ctx->requests[request_id].kind == SG_REQUEST_KIND_PICKUP_DELIVERY);

    for (v = 0; v < sol->num_vehicles; v++) {
        if (v == forbidden_vehicle) {
            continue;
        }

        if (is_pd) {
            double score = 0.0;
            uint32_t pickup_pos = UINT32_MAX;
            uint32_t delivery_pos = UINT32_MAX;
            double new_route_distance = 0.0;

            if (!sg_route_eval_pd_best_insertion_cached(ctx, sol, request_id, v,
                                                         &score, &pickup_pos,
                                                         &delivery_pos,
                                                         &new_route_distance)) {
                continue;
            }

            if (!found || score < best_score ||
                (fabs(score - best_score) <= 1e-9 && v < *best_vehicle_out)) {
                found = 1;
                best_score = score;
                *best_vehicle_out = v;
                *best_pos_out = UINT32_MAX;
                *best_pickup_pos_out = pickup_pos;
                *best_delivery_pos_out = delivery_pos;
                *best_route_distance_out = new_route_distance;
            }
        } else {
            uint32_t len = sol->route_lengths[v];
            uint32_t pos;
            for (pos = 0; pos <= len; pos++) {
                double score = 0.0;
                double new_route_distance = 0.0;
                if (!sg_route_eval_insertion_cached(ctx, sol, request_id, v, pos,
                                                    &score, &new_route_distance)) {
                    continue;
                }

                if (!found || score < best_score ||
                    (fabs(score - best_score) <= 1e-9 && v < *best_vehicle_out) ||
                    (fabs(score - best_score) <= 1e-9 && v == *best_vehicle_out &&
                     pos < *best_pos_out)) {
                    found = 1;
                    best_score = score;
                    *best_vehicle_out = v;
                    *best_pos_out = pos;
                    *best_pickup_pos_out = UINT32_MAX;
                    *best_delivery_pos_out = UINT32_MAX;
                    *best_route_distance_out = new_route_distance;
                }
            }
        }
    }

    return found;
}

int sg_route_find_best_insertion_no_new_vehicle(const SGContext *ctx,
                                                const SGRouteSolution *sol,
                                                uint32_t request_id,
                                                uint32_t empty_route_ok_vehicle,
                                                uint32_t *best_vehicle_out,
                                                uint32_t *best_pos_out,
                                                uint32_t *best_pickup_pos_out,
                                                uint32_t *best_delivery_pos_out,
                                                double *best_route_distance_out) {
    double best_score = INFINITY;
    uint32_t v;
    int found = 0;
    int is_pd;

    if (!ctx || !sol || !best_vehicle_out || !best_pos_out ||
        !best_pickup_pos_out || !best_delivery_pos_out ||
        !best_route_distance_out || request_id >= sol->base.total_requests) {
        return 0;
    }

    is_pd = (ctx->requests[request_id].kind == SG_REQUEST_KIND_PICKUP_DELIVERY);

    for (v = 0; v < sol->num_vehicles; v++) {
        uint32_t len = sol->route_lengths[v];
        if (len == 0 && v != empty_route_ok_vehicle) {
            continue;
        }

        if (is_pd) {
            double score = 0.0;
            uint32_t pickup_pos = UINT32_MAX;
            uint32_t delivery_pos = UINT32_MAX;
            double new_route_distance = 0.0;

            if (!sg_route_eval_pd_best_insertion_cached(ctx, sol, request_id, v,
                                                         &score, &pickup_pos,
                                                         &delivery_pos,
                                                         &new_route_distance)) {
                continue;
            }

            if (!found || score < best_score ||
                (fabs(score - best_score) <= 1e-9 && v < *best_vehicle_out)) {
                found = 1;
                best_score = score;
                *best_vehicle_out = v;
                *best_pos_out = UINT32_MAX;
                *best_pickup_pos_out = pickup_pos;
                *best_delivery_pos_out = delivery_pos;
                *best_route_distance_out = new_route_distance;
            }
        } else {
            uint32_t pos;
            for (pos = 0; pos <= len; pos++) {
                double score = 0.0;
                double new_route_distance = 0.0;
                if (!sg_route_eval_insertion_cached(ctx, sol, request_id, v, pos,
                                                    &score, &new_route_distance)) {
                    continue;
                }

                if (!found || score < best_score ||
                    (fabs(score - best_score) <= 1e-9 && v < *best_vehicle_out) ||
                    (fabs(score - best_score) <= 1e-9 && v == *best_vehicle_out &&
                     pos < *best_pos_out)) {
                    found = 1;
                    best_score = score;
                    *best_vehicle_out = v;
                    *best_pos_out = pos;
                    *best_pickup_pos_out = UINT32_MAX;
                    *best_delivery_pos_out = UINT32_MAX;
                    *best_route_distance_out = new_route_distance;
                }
            }
        }
    }

    return found;
}

static ARStatus sg_route_try_eliminate_two_vehicles(const SGContext *ctx,
                                                     SGRouteSolution *sol,
                                                     uint32_t vehicle_a,
                                                     uint32_t vehicle_b,
                                                     const SGTimeBudget *tb,
                                                     SGUndoTx *tx) {
    uint32_t len_a, len_b, total_len;
    uint32_t *removed = NULL;
    ARStatus status = AR_STATUS_OK;
    uint32_t i;

    if (!ctx || !sol || vehicle_a >= sol->num_vehicles ||
        vehicle_b >= sol->num_vehicles || vehicle_a == vehicle_b) {
        return AR_STATUS_INVALID_ARG;
    }

    len_a = sol->route_lengths[vehicle_a];
    len_b = sol->route_lengths[vehicle_b];
    total_len = len_a + len_b;
    if (total_len == 0) {
        return AR_STATUS_OK;
    }

    if (tx && (!sg_undo_touch_vehicle((SGContext *)ctx, sol, tx, vehicle_a) ||
               !sg_undo_touch_vehicle((SGContext *)ctx, sol, tx, vehicle_b))) {
        return AR_STATUS_OUT_OF_MEMORY;
    }

    removed = (uint32_t *)malloc((size_t)total_len * sizeof(uint32_t));
    if (!removed) {
        return AR_STATUS_OUT_OF_MEMORY;
    }
    memcpy(removed, sg_route_vehicle_ptr_const(sol, vehicle_a),
           (size_t)len_a * sizeof(uint32_t));
    memcpy(removed + len_a, sg_route_vehicle_ptr_const(sol, vehicle_b),
           (size_t)len_b * sizeof(uint32_t));

    /* Sort by TW width ascending, then TW early ascending, then request ID. */
    for (i = 1; i < total_len; i++) {
        uint32_t key = removed[i];
        int32_t key_width = INT32_MAX;
        int32_t key_early = INT32_MAX;
        int32_t key_late = 0;
        uint32_t j = i;
        (void)sg_request_tw_width(ctx, key, &key_width);
        (void)sg_request_time_window_bounds(ctx, key, &key_early, &key_late);

        while (j > 0) {
            uint32_t prev = removed[j - 1];
            int32_t prev_width = INT32_MAX;
            int32_t prev_early = INT32_MAX;
            int32_t prev_late = 0;
            (void)sg_request_tw_width(ctx, prev, &prev_width);
            (void)sg_request_time_window_bounds(ctx, prev, &prev_early, &prev_late);
            if (prev_width < key_width ||
                (prev_width == key_width && prev_early < key_early) ||
                (prev_width == key_width && prev_early == key_early && prev <= key)) {
                break;
            }
            removed[j] = prev;
            j--;
        }
        removed[j] = key;
    }

    status = sg_route_unassign_removed_requests(ctx, sol, removed, (int)total_len);
    if (status != AR_STATUS_OK) {
        free(removed);
        return status;
    }

    {
        SGBudgetProbe probe;
        sg_budget_probe_init(&probe, tb, SG_BUDGET_PROBE_INTERVAL);

        for (i = 0; i < total_len; i++) {
            uint32_t request_id = removed[i];
            uint32_t best_vehicle = UINT32_MAX;
            uint32_t best_pos = UINT32_MAX;
            uint32_t best_pickup_pos = UINT32_MAX;
            uint32_t best_delivery_pos = UINT32_MAX;
            double best_route_distance = 0.0;

            if (sg_budget_probe_expired(&probe)) {
                free(removed);
                return AR_STATUS_LIMIT;
            }
            if (!sg_route_find_best_insertion_no_new_vehicle(ctx, sol, request_id, UINT32_MAX,
                                                              &best_vehicle, &best_pos,
                                                              &best_pickup_pos, &best_delivery_pos,
                                                              &best_route_distance)) {
                free(removed);
                return AR_STATUS_LIMIT;
            }
            if (tx && !sg_undo_touch_vehicle((SGContext *)ctx, sol, tx, best_vehicle)) {
                free(removed);
                return AR_STATUS_OUT_OF_MEMORY;
            }
            if (best_pickup_pos != UINT32_MAX && best_delivery_pos != UINT32_MAX) {
                status = sg_route_apply_pd_insertion(ctx, sol, request_id, best_vehicle,
                                                      best_pickup_pos, best_delivery_pos,
                                                      best_route_distance);
            } else {
                status = sg_route_apply_insertion(ctx, sol, request_id, best_vehicle, best_pos,
                                                  best_route_distance);
            }
            if (status != AR_STATUS_OK) {
                free(removed);
                return status;
            }
        }
    }

    free(removed);
    return (sol->route_lengths[vehicle_a] == 0 && sol->route_lengths[vehicle_b] == 0)
           ? AR_STATUS_OK : AR_STATUS_LIMIT;
}

ARStatus sg_route_postprocess_reduce_vehicles(const SGContext *ctx,
                                              SGRouteSolution *sol) {
    if (ctx && sg_cancelled(ctx)) return AR_STATUS_OK;
    uint8_t *tried = NULL;
    int improved = 1;

    if (!ctx || !sol) {
        return AR_STATUS_INVALID_ARG;
    }

    /* Skip vehicle reduction when no vehicle has positive fixed cost —
       there is no cost incentive to consolidate routes. */
    {
        int has_fixed = 0;
        uint32_t vi;
        for (vi = 0; vi < ctx->num_vehicles; vi++) {
            if (ctx->vehicles[vi].fixed_cost > 1e-9) {
                has_fixed = 1;
                break;
            }
        }
        if (!has_fixed) {
            return AR_STATUS_OK;
        }
    }

    if (sol->num_vehicles > 0) {
        tried = (uint8_t *)malloc((size_t)sol->num_vehicles * sizeof(uint8_t));
        if (!tried) {
            return AR_STATUS_OUT_OF_MEMORY;
        }
    }

    /* Phase 1: pair elimination — remove two vehicles simultaneously. */
    improved = 1;
    while (improved) {
        SGBudgetProbe pair_probe;
        improved = 0;
        if (sg_time_budget_expired(&ctx->time_budget, sg_monotonic_seconds())) break;
        if (tried && sol->num_vehicles > 0) {
            memset(tried, 0, (size_t)sol->num_vehicles * sizeof(uint8_t));
        }
        sg_budget_probe_init(&pair_probe, &ctx->time_budget, SG_BUDGET_PROBE_INTERVAL);

        for (;;) {
            uint32_t v1 = UINT32_MAX, v2 = UINT32_MAX;
            uint32_t len1 = UINT32_MAX, len2 = UINT32_MAX;
            uint32_t v;
            SGUndoTx tx;
            uint32_t before_vehicles_used;
            double before_cost;
            double max_distance_after;
            ARStatus status;

            if (sg_budget_probe_expired(&pair_probe)) break;

            /* Find two smallest non-empty, non-tried vehicles (skip frozen). */
            for (v = 0; v < sol->num_vehicles; v++) {
                uint32_t len = sol->route_lengths[v];
                if ((tried && tried[v]) || len == 0) {
                    continue;
                }
                /* Never try to eliminate a vehicle that has frozen requests */
                if (ctx->has_frozen) {
                    const uint32_t *rv = sg_route_vehicle_ptr_const(sol, v);
                    uint32_t fi;
                    int has_frozen_req = 0;
                    for (fi = 0; fi < len; fi++) {
                        if (sg_request_is_frozen(ctx, rv[fi])) { has_frozen_req = 1; break; }
                    }
                    if (has_frozen_req) continue;
                }
                if (len < len1 || (len == len1 && (v1 == UINT32_MAX || v < v1))) {
                    v2 = v1; len2 = len1;
                    v1 = v;  len1 = len;
                } else if (len < len2 || (len == len2 && (v2 == UINT32_MAX || v < v2))) {
                    v2 = v;  len2 = len;
                }
            }

            if (v1 == UINT32_MAX || v2 == UINT32_MAX) {
                break;
            }

            if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_WITH_BASE, &tx)) {
                free(tried);
                return AR_STATUS_OUT_OF_MEMORY;
            }
            before_vehicles_used = sol->vehicles_used;
            before_cost = sg_route_solution_cost(sol, (void *)ctx);
            max_distance_after = sol->total_distance * 1.12 + 50.0;

            status = sg_route_try_eliminate_two_vehicles(ctx, sol, v1, v2,
                                                          &ctx->time_budget, &tx);
            if (status == AR_STATUS_OK &&
                sol->vehicles_used + 2 == before_vehicles_used &&
                sol->total_distance <= max_distance_after &&
                sg_route_solution_cost(sol, (void *)ctx) < before_cost - 1e-9) {
                sg_undo_commit((SGContext *)ctx, &tx);
                improved = 1;
                break;
            }

            sg_undo_rollback((SGContext *)ctx, sol, &tx);
            if (tried) {
                tried[v1] = 1;
            }
        }
    }

    /* Phase 2: single-vehicle elimination (existing logic). */
    improved = 1;
    while (improved) {
        SGBudgetProbe single_probe;
        uint32_t attempts = 0;
        improved = 0;
        if (sg_time_budget_expired(&ctx->time_budget, sg_monotonic_seconds())) break;
        if (tried && sol->num_vehicles > 0) {
            memset(tried, 0, (size_t)sol->num_vehicles * sizeof(uint8_t));
        }
        sg_budget_probe_init(&single_probe, &ctx->time_budget, SG_BUDGET_PROBE_INTERVAL);

        while (attempts < sol->num_vehicles) {
            uint32_t selected_vehicle = UINT32_MAX;
            uint32_t selected_len = UINT32_MAX;
            uint32_t v;
            SGUndoTx tx;
            uint32_t before_vehicles_used;
            double before_cost;
            double max_distance_after;
            ARStatus status;

            if (sg_budget_probe_expired(&single_probe)) break;

            for (v = 0; v < sol->num_vehicles; v++) {
                uint32_t len = sol->route_lengths[v];
                if ((tried && tried[v]) || len == 0) {
                    continue;
                }
                /* Never try to eliminate a vehicle that has frozen requests */
                if (ctx->has_frozen) {
                    const uint32_t *rv = sg_route_vehicle_ptr_const(sol, v);
                    uint32_t fi;
                    int has_frozen_req = 0;
                    for (fi = 0; fi < len; fi++) {
                        if (sg_request_is_frozen(ctx, rv[fi])) { has_frozen_req = 1; break; }
                    }
                    if (has_frozen_req) continue;
                }
                if (len < selected_len ||
                    (len == selected_len && (selected_vehicle == UINT32_MAX || v < selected_vehicle))) {
                    selected_len = len;
                    selected_vehicle = v;
                }
            }

            if (selected_vehicle == UINT32_MAX) {
                break;
            }
            if (tried) {
                tried[selected_vehicle] = 1;
            }
            attempts++;

            if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_WITH_BASE, &tx)) {
                free(tried);
                return AR_STATUS_OUT_OF_MEMORY;
            }
            before_vehicles_used = sol->vehicles_used;
            before_cost = sg_route_solution_cost(sol, (void *)ctx);
            max_distance_after = sol->total_distance * 1.12 + 50.0;

            status = sg_route_try_eliminate_vehicle(ctx, sol, selected_vehicle,
                                                     &ctx->time_budget, &tx);
            if (status == AR_STATUS_OK &&
                sol->vehicles_used + 1 == before_vehicles_used &&
                sol->total_distance <= max_distance_after &&
                sg_route_solution_cost(sol, (void *)ctx) < before_cost - 1e-9) {
                sg_undo_commit((SGContext *)ctx, &tx);
                improved = 1;
                break;
            }

            sg_undo_rollback((SGContext *)ctx, sol, &tx);
        }
    }

    free(tried);
    return AR_STATUS_OK;
}

ARStatus sg_route_postprocess_reduce_vehicles_relaxed(const SGContext *ctx,
                                                       SGRouteSolution *sol,
                                                       double distance_factor) {
    if (ctx && sg_cancelled(ctx)) return AR_STATUS_OK;
    uint8_t *tried = NULL;
    int improved = 1;

    if (!ctx || !sol || distance_factor < 1.0) {
        return AR_STATUS_INVALID_ARG;
    }

    /* Skip when no vehicle has positive fixed cost */
    {
        int has_fixed = 0;
        uint32_t vi;
        for (vi = 0; vi < ctx->num_vehicles; vi++) {
            if (ctx->vehicles[vi].fixed_cost > 1e-9) {
                has_fixed = 1;
                break;
            }
        }
        if (!has_fixed) {
            return AR_STATUS_OK;
        }
    }

    if (sol->num_vehicles > 0) {
        tried = (uint8_t *)malloc((size_t)sol->num_vehicles * sizeof(uint8_t));
        if (!tried) {
            return AR_STATUS_OUT_OF_MEMORY;
        }
    }

    /* Pair elimination with relaxed distance slack */
    improved = 1;
    while (improved) {
        SGBudgetProbe pair_probe;
        improved = 0;
        if (sg_time_budget_expired(&ctx->time_budget, sg_monotonic_seconds())) break;
        if (tried && sol->num_vehicles > 0) {
            memset(tried, 0, (size_t)sol->num_vehicles * sizeof(uint8_t));
        }
        sg_budget_probe_init(&pair_probe, &ctx->time_budget, SG_BUDGET_PROBE_INTERVAL);

        for (;;) {
            uint32_t v1 = UINT32_MAX, v2 = UINT32_MAX;
            uint32_t len1 = UINT32_MAX, len2 = UINT32_MAX;
            uint32_t v;
            SGUndoTx tx;
            uint32_t before_vehicles_used;
            double before_cost;
            double max_distance_after;
            ARStatus status;

            if (sg_budget_probe_expired(&pair_probe)) break;

            for (v = 0; v < sol->num_vehicles; v++) {
                uint32_t len = sol->route_lengths[v];
                if ((tried && tried[v]) || len == 0) continue;
                if (ctx->has_frozen) {
                    const uint32_t *rv = sg_route_vehicle_ptr_const(sol, v);
                    uint32_t fi;
                    int has_frozen_req = 0;
                    for (fi = 0; fi < len; fi++) {
                        if (sg_request_is_frozen(ctx, rv[fi])) { has_frozen_req = 1; break; }
                    }
                    if (has_frozen_req) continue;
                }
                if (len < len1 || (len == len1 && (v1 == UINT32_MAX || v < v1))) {
                    v2 = v1; len2 = len1;
                    v1 = v;  len1 = len;
                } else if (len < len2 || (len == len2 && (v2 == UINT32_MAX || v < v2))) {
                    v2 = v;  len2 = len;
                }
            }

            if (v1 == UINT32_MAX || v2 == UINT32_MAX) break;

            if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_WITH_BASE, &tx)) {
                free(tried);
                return AR_STATUS_OUT_OF_MEMORY;
            }
            before_vehicles_used = sol->vehicles_used;
            before_cost = sg_route_solution_cost(sol, (void *)ctx);
            max_distance_after = sol->total_distance * distance_factor + 50.0;

            status = sg_route_try_eliminate_two_vehicles(ctx, sol, v1, v2,
                                                          &ctx->time_budget, &tx);
            if (status == AR_STATUS_OK &&
                sol->vehicles_used + 2 == before_vehicles_used &&
                sol->total_distance <= max_distance_after &&
                sg_route_solution_cost(sol, (void *)ctx) < before_cost - 1e-9) {
                sg_undo_commit((SGContext *)ctx, &tx);
                improved = 1;
                break;
            }

            sg_undo_rollback((SGContext *)ctx, sol, &tx);
            if (tried) tried[v1] = 1;
        }
    }

    /* Single-vehicle elimination with relaxed distance slack */
    improved = 1;
    while (improved) {
        SGBudgetProbe single_probe;
        uint32_t attempts = 0;
        improved = 0;
        if (sg_time_budget_expired(&ctx->time_budget, sg_monotonic_seconds())) break;
        if (tried && sol->num_vehicles > 0) {
            memset(tried, 0, (size_t)sol->num_vehicles * sizeof(uint8_t));
        }
        sg_budget_probe_init(&single_probe, &ctx->time_budget, SG_BUDGET_PROBE_INTERVAL);

        while (attempts < sol->num_vehicles) {
            uint32_t selected_vehicle = UINT32_MAX;
            uint32_t selected_len = UINT32_MAX;
            uint32_t v;
            SGUndoTx tx;
            uint32_t before_vehicles_used;
            double before_cost;
            double max_distance_after;
            ARStatus status;

            if (sg_budget_probe_expired(&single_probe)) break;

            for (v = 0; v < sol->num_vehicles; v++) {
                uint32_t len = sol->route_lengths[v];
                if ((tried && tried[v]) || len == 0) continue;
                if (ctx->has_frozen) {
                    const uint32_t *rv = sg_route_vehicle_ptr_const(sol, v);
                    uint32_t fi;
                    int has_frozen_req = 0;
                    for (fi = 0; fi < len; fi++) {
                        if (sg_request_is_frozen(ctx, rv[fi])) { has_frozen_req = 1; break; }
                    }
                    if (has_frozen_req) continue;
                }
                if (len < selected_len ||
                    (len == selected_len && (selected_vehicle == UINT32_MAX || v < selected_vehicle))) {
                    selected_len = len;
                    selected_vehicle = v;
                }
            }

            if (selected_vehicle == UINT32_MAX) break;
            if (tried) tried[selected_vehicle] = 1;
            attempts++;

            if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_WITH_BASE, &tx)) {
                free(tried);
                return AR_STATUS_OUT_OF_MEMORY;
            }
            before_vehicles_used = sol->vehicles_used;
            before_cost = sg_route_solution_cost(sol, (void *)ctx);
            max_distance_after = sol->total_distance * distance_factor + 50.0;

            status = sg_route_try_eliminate_vehicle(ctx, sol, selected_vehicle,
                                                     &ctx->time_budget, &tx);
            if (status == AR_STATUS_OK &&
                sol->vehicles_used + 1 == before_vehicles_used &&
                sol->total_distance <= max_distance_after &&
                sg_route_solution_cost(sol, (void *)ctx) < before_cost - 1e-9) {
                sg_undo_commit((SGContext *)ctx, &tx);
                improved = 1;
                break;
            }

            sg_undo_rollback((SGContext *)ctx, sol, &tx);
        }
    }

    free(tried);
    return AR_STATUS_OK;
}

int sg_try_place_with_ejection(const SGContext *ctx, SGRouteSolution *sol,
                               uint32_t req, int depth, uint32_t target_v,
                               uint8_t *chain_visited, int *budget,
                               SGBudgetProbe *time_probe) {
    /* Step 0: Check wall-clock time budget (amortized). */
    if (sg_cancelled(ctx) || (time_probe && sg_budget_probe_expired(time_probe))) {
        return 0;
    }

    /* Step 1: Direct insertion (no new vehicle).
     * Guarded by a savepoint tx so both:
     *   (a) enclosing undo transactions (ejection_reduce / repair_ejection_fallback /
     *       outer ejection recursion) capture best_v's pre-mutation state, and
     *   (b) a partial apply failure cannot leak a dirty solution on fallthrough. */
    {
        uint32_t best_v = UINT32_MAX, best_pos = UINT32_MAX;
        uint32_t best_pp = UINT32_MAX, best_dp = UINT32_MAX;
        double best_dist = 0.0;

        if (sg_route_find_best_insertion_no_new_vehicle(ctx, sol, req, UINT32_MAX,
                                                        &best_v, &best_pos,
                                                        &best_pp, &best_dp,
                                                        &best_dist)) {
            SGUndoTx step1_tx;
            if (sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_WITH_BASE, &step1_tx)) {
                if (sg_undo_touch_vehicle((SGContext *)ctx, sol, &step1_tx, best_v)) {
                    ARStatus s;
                    if (best_pp != UINT32_MAX && best_dp != UINT32_MAX) {
                        s = sg_route_apply_pd_insertion(ctx, sol, req, best_v,
                                                        best_pp, best_dp, best_dist);
                    } else {
                        s = sg_route_apply_insertion(ctx, sol, req, best_v,
                                                     best_pos, best_dist);
                    }
                    if (s == AR_STATUS_OK) {
                        sg_undo_commit((SGContext *)ctx, &step1_tx);
                        return 1;
                    }
                }
                sg_undo_rollback((SGContext *)ctx, sol, &step1_tx);
            }
        }
    }

    /* Step 2: If no depth remaining or budget exhausted, give up. */
    if (depth <= 0 || (budget && *budget <= 0)) {
        return 0;
    }

    /* Step 3: Ejection scan — try ejecting one request from each vehicle. */
    {
        int32_t req_width = INT32_MAX;
        uint32_t vp;
        (void)sg_request_tw_width(ctx, req, &req_width);

        for (vp = 0; vp < sol->num_vehicles; vp++) {
            uint32_t vp_len = sol->route_lengths[vp];
            uint32_t *vp_requests_snapshot = NULL;
            uint32_t si;

            if (vp_len == 0 || vp == target_v) {
                continue;
            }

            /* Snapshot the route since unassignment modifies it. */
            vp_requests_snapshot = (uint32_t *)malloc((size_t)vp_len * sizeof(uint32_t));
            if (!vp_requests_snapshot) {
                continue;
            }
            memcpy(vp_requests_snapshot, sg_route_vehicle_ptr_const(sol, vp),
                   (size_t)vp_len * sizeof(uint32_t));

            for (si = 0; si < vp_len; si++) {
                uint32_t eject_req = vp_requests_snapshot[si];
                int32_t eject_width = INT32_MAX;
                SGUndoTx chain_tx;
                ARStatus cs;
                int r_fits = 0;

                if (chain_visited[eject_req]) {
                    continue;
                }

                /* Never eject frozen requests — they must stay on their vehicle */
                if (ctx->has_frozen && sg_request_is_frozen(ctx, eject_req)) {
                    continue;
                }

                /* Budget accounting: decrement and bail if exhausted. */
                if (budget) {
                    (*budget)--;
                    if (*budget <= 0) {
                        free(vp_requests_snapshot);
                        return 0;
                    }
                }

                /* Pruning: skip if ejected request has tighter TW (harder to reinsert). */
                (void)sg_request_tw_width(ctx, eject_req, &eject_width);
                if (eject_width < req_width) {
                    continue;
                }

                if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_WITH_BASE, &chain_tx)) {
                    continue;
                }
                if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &chain_tx, vp)) {
                    sg_undo_rollback((SGContext *)ctx, sol, &chain_tx);
                    continue;
                }

                /* Eject request from V'. */
                cs = sg_route_unassign_removed_requests(ctx, sol, &eject_req, 1);
                if (cs != AR_STATUS_OK) {
                    sg_undo_rollback((SGContext *)ctx, sol, &chain_tx);
                    continue;
                }

                /* Try inserting req into V'. */
                {
                    int is_pd = (ctx->requests[req].kind == SG_REQUEST_KIND_PICKUP_DELIVERY);
                    if (is_pd) {
                        double score;
                        uint32_t ins_pp = UINT32_MAX, ins_dp = UINT32_MAX;
                        double ins_dist = 0.0;
                        if (sg_route_eval_pd_best_insertion_cached(
                                ctx, sol, req, vp, &score,
                                &ins_pp, &ins_dp, &ins_dist)) {
                            cs = sg_route_apply_pd_insertion(
                                ctx, sol, req, vp, ins_pp, ins_dp, ins_dist);
                            if (cs == AR_STATUS_OK) {
                                r_fits = 1;
                            }
                        }
                    } else {
                        uint32_t p;
                        uint32_t cur_len = sol->route_lengths[vp];
                        double best_sc = INFINITY;
                        uint32_t ins_pos = UINT32_MAX;
                        double ins_dist = 0.0;
                        for (p = 0; p <= cur_len; p++) {
                            double sc = 0.0, nd = 0.0;
                            if (sg_route_eval_insertion_cached(
                                    ctx, sol, req, vp, p, &sc, &nd)) {
                                if (sc < best_sc) {
                                    best_sc = sc;
                                    ins_pos = p;
                                    ins_dist = nd;
                                }
                            }
                        }
                        if (ins_pos != UINT32_MAX) {
                            cs = sg_route_apply_insertion(
                                ctx, sol, req, vp, ins_pos, ins_dist);
                            if (cs == AR_STATUS_OK) {
                                r_fits = 1;
                            }
                        }
                    }
                }

                if (r_fits) {
                    /* Recursively place the ejected request. */
                    chain_visited[eject_req] = 1;
                    if (sg_try_place_with_ejection(ctx, sol, eject_req, depth - 1,
                                                    target_v, chain_visited, budget,
                                                    time_probe)) {
                        chain_visited[eject_req] = 0;
                        sg_undo_commit((SGContext *)ctx, &chain_tx);
                        free(vp_requests_snapshot);
                        return 1;
                    }
                    chain_visited[eject_req] = 0;
                }

                /* Chain failed — restore. */
                sg_undo_rollback((SGContext *)ctx, sol, &chain_tx);
            }

            free(vp_requests_snapshot);
        }
    }

    return 0;
}

ARStatus sg_route_postprocess_eject_over_duration(const SGContext *ctx, SGRouteSolution *sol) {
    uint32_t v;

    if (!ctx || !sol) {
        return AR_STATUS_INVALID_ARG;
    }
    /* Only enforce when the caller asked for hard max_duration. The greedy
     * construction uses an approximate per-request time budget, so it can admit
     * routes whose exact duration exceeds max_duration; eject stops until each
     * offending route is within its cap. Ejected requests land in the unassigned
     * pool and are re-placed by the (hard) repair operators, or left dropped. */
    if (!ctx->config.hard_max_duration) {
        return AR_STATUS_OK;
    }

    for (v = 0; v < ctx->num_vehicles; v++) {
        double md = (double)ctx->vehicles[v].max_duration_seconds;
        if (md <= 0.0) {
            continue;
        }
        sg_route_update_timing((SGContext *)ctx, sol, v);
        while (sol->route_duration && sol->route_duration[v] > md + 1e-6 &&
               sol->route_lengths[v] > 0) {
            const uint32_t *reqs = sg_route_vehicle_ptr_const(sol, v);
            uint32_t n = sol->route_lengths[v];
            uint32_t k, worst = reqs[n - 1];
            double worst_tu = -1.0;
            /* Eject the request with the largest isolated time_use (the farthest
             * / heaviest stop) -- the biggest single duration contributor.
             * Placement of the ejected requests is re-optimized downstream. */
            for (k = 0; k < n; k++) {
                double tu = 0.0;
                if (sg_request_time_use_for_vehicle(ctx, v, reqs[k], &tu) && tu > worst_tu) {
                    worst_tu = tu;
                    worst = reqs[k];
                }
            }
            if (sg_route_unassign_request(ctx, sol, worst, NULL) != AR_STATUS_OK) {
                break;
            }
            sg_route_update_timing((SGContext *)ctx, sol, v);
            sg_route_update_load((SGContext *)ctx, sol, v);
        }
    }
    return AR_STATUS_OK;
}

ARStatus sg_route_postprocess_eject_over_capacity(const SGContext *ctx, SGRouteSolution *sol) {
    uint32_t v, d, dim;

    if (!ctx || !sol) {
        return AR_STATUS_INVALID_ARG;
    }
    if (!ctx->config.hard_capacity || ctx->dimension_count == 0) {
        return AR_STATUS_OK;
    }
    dim = ctx->dimension_count;

    /* For each vehicle, walk its trips (delimited by trip_start); if a trip's
     * per-dimension load exceeds capacity, eject the request in that trip with
     * the largest demand in the worst-overflowing dimension, then recompute.
     * Ejected requests go to the unassigned pool for the (hard) repair operators.
     * Guards any path (construction / concat / multi-trip) that admitted an
     * over-capacity route despite the hard accept-path check. */
    for (v = 0; v < ctx->num_vehicles; v++) {
        const SGVehicleRecord *veh = &ctx->vehicles[v];
        int progress = 1;
        if (!veh->has_capacity || !veh->capacity) {
            continue;
        }
        while (progress) {
            const SGRouteStop *stops = sg_route_vehicle_stop_ptr_const(sol, v);
            uint32_t n = sol->route_stop_lengths[v];
            uint32_t s, ts = 0, eject_req = UINT32_MAX;
            progress = 0;
            if (n == 0) break;
            for (s = 1; s <= n; s++) {
                if (s == n || stops[s].trip_start) {   /* trip = [ts, s) */
                    uint32_t k;
                    int over_d = -1;
                    double over_amt = 0.0;
                    int first_trip = (ts == 0);
                    /* Capacity is the signed-load SPAN (max running prefix - min
                     * running prefix) over the trip, not the net demand sum:
                     * pickups raise the load and deliveries lower it, so a mixed
                     * PD + delivery-only trip can exceed capacity while its net
                     * sum stays small or negative. We build each dimension's
                     * prefix extremes over the trip and funnel the verdict through
                     * sg_cap_dim_excess -- the one canonical capacity formula the
                     * hard gate uses -- so this safety net detects exactly what
                     * the validator rejects (M1 feasibility authority). */
                    for (d = 0; d < dim; d++) {
                        double cap = veh->capacity[d];
                        double pref = 0.0, mn = 0.0, mx = 0.0, excess;
                        int fixed = (first_trip && veh->has_initial_load &&
                                     veh->initial_load);
                        double il = fixed ? veh->initial_load[d] : 0.0;
                        for (k = ts; k < s; k++) {
                            const SGTaskRecord *t = &ctx->tasks[stops[k].task_id];
                            double dm = (t->has_demand && t->demand) ? t->demand[d] : 0.0;
                            pref += dm;
                            if (pref < mn) mn = pref;
                            if (pref > mx) mx = pref;
                        }
                        excess = sg_cap_dim_excess(mn, mx, cap, fixed, il);
                        if (excess > over_amt) { over_amt = excess; over_d = (int)d; }
                    }
                    if (over_d >= 0) {
                        /* Eject the largest-magnitude contributor in the worst
                         * dimension (abs: a pickup raises the span as much as a
                         * delivery lowers it). */
                        double best = -1.0;
                        eject_req = stops[ts].request_id;
                        for (k = ts; k < s; k++) {
                            const SGTaskRecord *t = &ctx->tasks[stops[k].task_id];
                            double dm = (t->has_demand && t->demand) ? fabs(t->demand[over_d]) : 0.0;
                            if (dm > best) { best = dm; eject_req = stops[k].request_id; }
                        }
                        progress = 1;
                        break;
                    }
                    ts = s;
                }
            }
            if (progress && eject_req != UINT32_MAX) {
                if (sg_route_unassign_request(ctx, sol, eject_req, NULL) != AR_STATUS_OK) {
                    progress = 0;
                } else {
                    sg_route_update_timing((SGContext *)ctx, sol, v);
                    sg_route_update_load((SGContext *)ctx, sol, v);
                }
            }
        }
    }
    return AR_STATUS_OK;
}

ARStatus sg_route_postprocess_eject_over_tw(const SGContext *ctx, SGRouteSolution *sol) {
    uint32_t v;

    if (!ctx || !sol) {
        return AR_STATUS_INVALID_ARG;
    }
    /* Only enforce when the caller asked for hard time windows. The insertion
     * accept path rejects late placements, but greedy construction uses an
     * approximate time budget and can seat a stop whose exact service_start is
     * past its tw_late; eject the worst-late stop, re-time (downstream shifts
     * earlier), and repeat until no route serves any stop late. Ejected requests
     * go to the unassigned pool for the (hard) repair operators, or stay dropped
     * if they can't be placed on time anywhere. */
    if (!ctx->config.hard_time_windows) {
        return AR_STATUS_OK;
    }

    for (v = 0; v < ctx->num_vehicles; v++) {
        int progress = 1;
        while (progress) {
            const SGRouteStop *stops;
            uint32_t n, s, eject_req = UINT32_MAX;
            double worst_late = 1.0;   /* >1s past tw_late = a real violation */
            progress = 0;
            sg_route_update_timing((SGContext *)ctx, sol, v);
            stops = sg_route_vehicle_stop_ptr_const(sol, v);
            n = sol->route_stop_lengths[v];
            for (s = 0; s < n; s++) {
                const SGTaskRecord *t = &ctx->tasks[stops[s].task_id];
                if (t->has_time_window) {
                    double late = stops[s].service_start - (double)t->tw_late;
                    if (late > worst_late) {
                        worst_late = late;
                        eject_req = stops[s].request_id;
                    }
                }
            }
            if (eject_req != UINT32_MAX) {
                if (sg_route_unassign_request(ctx, sol, eject_req, NULL) != AR_STATUS_OK) {
                    break;
                }
                sg_route_update_timing((SGContext *)ctx, sol, v);
                sg_route_update_load((SGContext *)ctx, sol, v);
                progress = 1;
            }
        }
    }
    return AR_STATUS_OK;
}

ARStatus sg_route_postprocess_ejection_reduce(const SGContext *ctx, SGRouteSolution *sol) {
    if (ctx && sg_cancelled(ctx)) return AR_STATUS_OK;
    int restarted;
    uint8_t *chain_visited = NULL;

    if (!ctx || !sol) {
        return AR_STATUS_INVALID_ARG;
    }

    /* Skip ejection-based reduction when no vehicle has positive fixed cost. */
    {
        int has_fixed = 0;
        uint32_t vi;
        for (vi = 0; vi < ctx->num_vehicles; vi++) {
            if (ctx->vehicles[vi].fixed_cost > 1e-9) {
                has_fixed = 1;
                break;
            }
        }
        if (!has_fixed) {
            return AR_STATUS_OK;
        }
    }

    if (sol->base.total_requests > 0) {
        chain_visited = (uint8_t *)malloc((size_t)sol->base.total_requests * sizeof(uint8_t));
        if (!chain_visited) {
            return AR_STATUS_OUT_OF_MEMORY;
        }
    }

    restarted = 1;
    while (restarted) {
        uint32_t *vehicle_order = NULL;
        uint32_t num_nonempty = 0;
        uint32_t v, vi;

        restarted = 0;
        if (sg_time_budget_expired(&ctx->time_budget, sg_monotonic_seconds())) break;

        /* Build list of non-empty vehicles sorted by route length ascending. */
        vehicle_order = (uint32_t *)malloc((size_t)sol->num_vehicles * sizeof(uint32_t));
        if (!vehicle_order) {
            free(chain_visited);
            return AR_STATUS_OUT_OF_MEMORY;
        }
        for (v = 0; v < sol->num_vehicles; v++) {
            if (sol->route_lengths[v] == 0) continue;
            /* Skip vehicles with frozen requests */
            if (ctx->has_frozen) {
                const uint32_t *rv = sg_route_vehicle_ptr_const(sol, v);
                uint32_t fi;
                int has_frozen_req = 0;
                for (fi = 0; fi < sol->route_lengths[v]; fi++) {
                    if (sg_request_is_frozen(ctx, rv[fi])) { has_frozen_req = 1; break; }
                }
                if (has_frozen_req) continue;
            }
            vehicle_order[num_nonempty++] = v;
        }
        /* Insertion sort by route_length ascending, then vehicle ID ascending. */
        for (vi = 1; vi < num_nonempty; vi++) {
            uint32_t key = vehicle_order[vi];
            uint32_t key_len = sol->route_lengths[key];
            uint32_t j = vi;
            while (j > 0) {
                uint32_t prev = vehicle_order[j - 1];
                uint32_t prev_len = sol->route_lengths[prev];
                if (prev_len < key_len || (prev_len == key_len && prev <= key)) {
                    break;
                }
                vehicle_order[j] = prev;
                j--;
            }
            vehicle_order[j] = key;
        }

        {
        uint32_t consecutive_fails = 0;
        for (vi = 0; vi < num_nonempty && !restarted; vi++) {
            uint32_t target_v = vehicle_order[vi];
            uint32_t route_len = sol->route_lengths[target_v];
            if (sg_time_budget_expired(&ctx->time_budget, sg_monotonic_seconds())) break;
            uint32_t *requests = NULL;
            SGUndoTx tx;
            double before_cost;
            uint32_t ri;
            int all_placed = 1;

            if (route_len == 0) {
                continue;
            }

            /* Collect and sort requests by TW width ascending (tightest first). */
            requests = (uint32_t *)malloc((size_t)route_len * sizeof(uint32_t));
            if (!requests) {
                free(vehicle_order);
                free(chain_visited);
                return AR_STATUS_OUT_OF_MEMORY;
            }
            memcpy(requests, sg_route_vehicle_ptr_const(sol, target_v),
                   (size_t)route_len * sizeof(uint32_t));

            for (ri = 1; ri < route_len; ri++) {
                uint32_t key = requests[ri];
                int32_t key_width = INT32_MAX;
                uint32_t j = ri;
                (void)sg_request_tw_width(ctx, key, &key_width);
                while (j > 0) {
                    uint32_t prev = requests[j - 1];
                    int32_t prev_width = INT32_MAX;
                    (void)sg_request_tw_width(ctx, prev, &prev_width);
                    if (prev_width < key_width ||
                        (prev_width == key_width && prev <= key)) {
                        break;
                    }
                    requests[j] = prev;
                    j--;
                }
                requests[j] = key;
            }

            if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_WITH_BASE, &tx)) {
                free(requests);
                free(vehicle_order);
                free(chain_visited);
                return AR_STATUS_OUT_OF_MEMORY;
            }
            before_cost = sg_route_solution_cost(sol, (void *)ctx);
            if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, target_v)) {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                free(requests);
                continue;
            }

            /* Unassign all requests from target vehicle. */
            {
                ARStatus status = sg_route_unassign_removed_requests(ctx, sol, requests,
                                                                      (int)route_len);
                if (status != AR_STATUS_OK) {
                    sg_undo_rollback((SGContext *)ctx, sol, &tx);
                    free(requests);
                    continue;
                }
            }

            /* Try to place each request via direct insertion or ejection chain. */
            {
                int ejection_budget = SG_EJECTION_BUDGET;
                SGBudgetProbe eject_probe;
                {
                    int scaled = (int)ctx->num_requests * (int)sol->vehicles_used * 100;
                    if (scaled > ejection_budget) ejection_budget = scaled;
                    if (ejection_budget > SG_EJECTION_BUDGET_CAP) ejection_budget = SG_EJECTION_BUDGET_CAP;
                }
                sg_budget_probe_init(&eject_probe, &ctx->time_budget, SG_BUDGET_PROBE_INTERVAL);
            for (ri = 0; ri < route_len; ri++) {
                uint32_t req = requests[ri];

                if (sg_budget_probe_expired(&eject_probe)) {
                    all_placed = 0;
                    break;
                }

                if (chain_visited) {
                    memset(chain_visited, 0,
                           (size_t)sol->base.total_requests * sizeof(uint8_t));
                    chain_visited[req] = 1;
                }

                if (!sg_try_place_with_ejection(ctx, sol, req, SG_EJECTION_MAX_DEPTH,
                                                 target_v, chain_visited,
                                                 &ejection_budget, &eject_probe)) {
                    all_placed = 0;
                    break;
                }

                if (chain_visited) {
                    chain_visited[req] = 0;
                }
            }
            }

            /* Done with the snapshot. Freed here rather than after the decision
             * below, because that block can break out of the vehicle loop on
             * SG_EJECTION_MAX_CONSECUTIVE_FAILS and skip the free entirely. */
            free(requests);
            requests = NULL;

            if (all_placed && sol->route_lengths[target_v] == 0 &&
                sg_route_solution_cost(sol, (void *)ctx) < before_cost - 1e-9) {
                /* Vehicle eliminated. */
                sg_undo_commit((SGContext *)ctx, &tx);
                restarted = 1;
                consecutive_fails = 0;
            } else {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                consecutive_fails++;
                if (consecutive_fails >= SG_EJECTION_MAX_CONSECUTIVE_FAILS) break;
            }

        }
        }

        free(vehicle_order);
    }

    free(chain_visited);
    return AR_STATUS_OK;
}

ARStatus sg_route_postprocess_polish_distance(const SGContext *ctx,
                                              SGRouteSolution *sol) {
    if (ctx && sg_cancelled(ctx)) return AR_STATUS_OK;
    uint32_t max_vehicles;
    uint32_t pass;

    if (!ctx || !sol) {
        return AR_STATUS_INVALID_ARG;
    }
    if (sol->base.num_assigned == 0) {
        return AR_STATUS_OK;
    }

    max_vehicles = sol->vehicles_used;
    for (pass = 0; pass < 3; pass++) {
        uint32_t count = sol->base.num_assigned;
        uint32_t *requests;
        uint32_t sweep_count;
        uint32_t i;
        int improved = 0;

        if (sg_time_budget_expired(&ctx->time_budget, sg_monotonic_seconds())) break;
        if (count == 0) {
            break;
        }
        requests = (uint32_t *)malloc((size_t)count * sizeof(uint32_t));
        if (!requests) {
            return AR_STATUS_OUT_OF_MEMORY;
        }
        memcpy(requests, sol->base.assigned_ids, (size_t)count * sizeof(uint32_t));

        /* For large instances, sort by removal cost descending and cap sweep
           at 200 requests per pass.  Most misplaced customers are tried first. */
        sweep_count = count;
        if (count > 200) {
            double *costs = (double *)malloc((size_t)count * sizeof(double));
            if (costs) {
                uint32_t j, k;
                for (j = 0; j < count; j++)
                    costs[j] = sg_route_removal_cost((void *)ctx, (void *)sol, requests[j]);
                /* Selection-sort top-200 by descending cost (simple, O(200*n)) */
                for (j = 0; j < 200 && j < count; j++) {
                    uint32_t best_idx = j;
                    for (k = j + 1; k < count; k++) {
                        if (costs[k] > costs[best_idx])
                            best_idx = k;
                    }
                    if (best_idx != j) {
                        double tc = costs[j]; costs[j] = costs[best_idx]; costs[best_idx] = tc;
                        uint32_t tr = requests[j]; requests[j] = requests[best_idx]; requests[best_idx] = tr;
                    }
                }
                free(costs);
                sweep_count = 200;
            }
        }

        for (i = 0; i < sweep_count; i++) {
            uint32_t request_id = requests[i];
            uint32_t original_vehicle;
            SGUndoTx tx;
            double before_cost;
            ARStatus status;
            uint32_t best_vehicle = UINT32_MAX;
            uint32_t best_pos = UINT32_MAX;
            uint32_t best_pickup_pos = UINT32_MAX;
            uint32_t best_delivery_pos = UINT32_MAX;
            double best_route_distance = 0.0;

            if (sg_time_budget_expired(&ctx->time_budget, sg_monotonic_seconds())) break;
            if (request_id >= sol->base.total_requests || !sol->base.assigned_flags[request_id]) {
                continue;
            }
            /* Never relocate frozen requests — they must stay on their vehicle */
            if (sg_request_is_frozen(ctx, request_id)) {
                continue;
            }

            original_vehicle = sol->request_vehicle[request_id];
            if (original_vehicle >= sol->num_vehicles) {
                continue;
            }
            if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_WITH_BASE, &tx)) {
                free(requests);
                return AR_STATUS_OUT_OF_MEMORY;
            }
            before_cost = sg_route_solution_cost(sol, (void *)ctx);
            if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, original_vehicle)) {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                continue;
            }

            status = sg_route_unassign_removed_requests(ctx, sol, &request_id, 1);
            if (status != AR_STATUS_OK) {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                continue;
            }

            if (!sg_route_find_best_insertion_no_new_vehicle(ctx, sol, request_id,
                                                             original_vehicle,
                                                             &best_vehicle, &best_pos,
                                                             &best_pickup_pos, &best_delivery_pos,
                                                             &best_route_distance)) {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                continue;
            }

            if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, best_vehicle)) {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                continue;
            }

            if (best_pickup_pos != UINT32_MAX && best_delivery_pos != UINT32_MAX) {
                status = sg_route_apply_pd_insertion(ctx, sol, request_id, best_vehicle,
                                                      best_pickup_pos, best_delivery_pos,
                                                      best_route_distance);
            } else {
                status = sg_route_apply_insertion(ctx, sol, request_id, best_vehicle, best_pos,
                                                  best_route_distance);
            }
            if (status != AR_STATUS_OK) {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                continue;
            }

            if (sol->base.num_unassigned != 0 ||
                sol->vehicles_used > max_vehicles ||
                sg_route_solution_cost(sol, (void *)ctx) >= before_cost - 1e-9) {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                continue;
            }

            if (sol->vehicles_used < max_vehicles) {
                max_vehicles = sol->vehicles_used;
            }
            sg_undo_commit((SGContext *)ctx, &tx);
            improved = 1;
        }

        free(requests);
        if (!improved) {
            break;
        }
    }

    return AR_STATUS_OK;
}

/* ──────────────────────────────────────────────────────────────────────────
 * Phase S20: PD-Aware Local Search Operators
 * ────────────────────────────────────────────────────────────────────────── */

/*
 * Intra-route 2-opt: reverse a contiguous subsequence of stops within a
 * single route.  Classic TSP improvement move.  First-improvement exit.
 *
 * For PD instances: pre-checks that reversal doesn't violate pickup-before-
 * delivery ordering.  For delivery-only: uses O(1) concat pre-filter to
 * skip non-improving candidates cheaply.
 */
int sg_route_try_2opt_intra_once(const SGContext *ctx, SGRouteSolution *sol) {
    uint32_t v;
    int improved = 0;
    SGRouteStop *candidate = NULL;
    SGBudgetProbe probe;

    if (!ctx || !sol) return 0;

    candidate = (SGRouteStop *)malloc((size_t)sol->stop_stride * sizeof(SGRouteStop));
    if (!candidate) return 0;

    sg_budget_probe_init(&probe, &ctx->time_budget, SG_BUDGET_PROBE_INTERVAL);

    for (v = 0; v < sol->num_vehicles && !improved; v++) {
        uint32_t stop_len = sol->route_stop_lengths[v];
        const SGRouteStop *stops;
        uint32_t i;

        if (stop_len < 4) continue;
        stops = sg_route_vehicle_stop_ptr_const(sol, v);

        for (i = 0; i + 2 < stop_len && !improved; i++) {
            uint32_t j;

            for (j = i + 2; j < stop_len; j++) {
                double new_dist = 0.0;
                uint32_t k;

                if (sg_budget_probe_expired(&probe)) goto done_2opt;

                /* PD safety: verify reversal of [i+1..j] keeps pickup before delivery */
                if (ctx->has_pd_requests) {
                    int pd_safe = 1;
                    for (k = i + 1; k <= j && pd_safe; k++) {
                        uint32_t req = stops[k].request_id;
                        if (ctx->requests[req].kind == SG_REQUEST_KIND_PICKUP_DELIVERY) {
                            uint32_t pp = sol->request_pickup_stop_pos[req];
                            uint32_t dp = sol->request_delivery_stop_pos[req];
                            uint32_t new_pp = pp, new_dp = dp;

                            if (pp >= i + 1 && pp <= j) new_pp = i + 1 + (j - pp);
                            if (dp >= i + 1 && dp <= j) new_dp = i + 1 + (j - dp);

                            if (new_pp >= new_dp) pd_safe = 0;
                        }
                    }
                    if (!pd_safe) continue;
                }

                /* O(1) concat pre-filter (delivery-only instances) */
                {
                    double concat_dist;
                    if (sg_concat_eval_2opt_intra(ctx, sol, v, i + 1, j, &concat_dist) &&
                        concat_dist >= sol->route_distance[v] - 1e-9) {
                        continue;
                    }
                }

                /* Build candidate: stops[0..i] + reverse(stops[i+1..j]) + stops[j+1..end] */
                memcpy(candidate, stops, (size_t)(i + 1) * sizeof(SGRouteStop));
                for (k = i + 1; k <= j; k++) {
                    candidate[k] = stops[i + 1 + (j - k)];
                }
                if (j + 1 < stop_len) {
                    memcpy(&candidate[j + 1], &stops[j + 1],
                           (size_t)(stop_len - j - 1) * sizeof(SGRouteStop));
                }

                /* Feasibility check */
                if (!sg_route_stop_sequence_feasible(ctx, v, candidate, stop_len, &new_dist)) {
                    continue;
                }

                /* Distance improvement check */
                if (new_dist >= sol->route_distance[v] - 1e-9) {
                    continue;
                }

                /* Apply the move */
                {
                    SGUndoTx tx;
                    double before_cost;
                    double old_dist_v;

                    if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_VEHICLES_ONLY, &tx)) continue;
                    before_cost = sg_route_solution_cost(sol, (void *)ctx);
                    old_dist_v = sol->route_distance[v];
                    if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, v)) {
                        sg_undo_rollback((SGContext *)ctx, sol, &tx);
                        continue;
                    }

                    /* Copy reversed stops into solution */
                    memcpy(sg_route_vehicle_stop_ptr(sol, v), candidate,
                           (size_t)stop_len * sizeof(SGRouteStop));

                    /* Update request stop positions */
                    for (k = 0; k < stop_len; k++) {
                        uint32_t req = candidate[k].request_id;
                        if (candidate[k].is_pickup) {
                            sol->request_pickup_stop_pos[req] = k;
                        } else {
                            sol->request_delivery_stop_pos[req] = k;
                        }
                    }

                    /* Update timing and distance */
                    sg_route_update_timing(ctx, sol, v);
                    sol->total_distance = sol->total_distance
                                          - old_dist_v
                                          + sol->route_distance[v];

                    if (sg_route_solution_cost(sol, (void *)ctx) < before_cost - 1e-9) {
                        sg_undo_commit((SGContext *)ctx, &tx);
                        improved = 1;
                        break;
                    } else {
                        sg_undo_rollback((SGContext *)ctx, sol, &tx);
                        stops = sg_route_vehicle_stop_ptr_const(sol, v);
                    }
                }
            }
        }
    }

done_2opt:
    free(candidate);
    return improved;
}

/*
 * PD-pair intra-route relocate: excise a PD pair's pickup and delivery stops,
 * then try reinserting at every feasible (pickup_pos, delivery_pos) within the
 * same route.  Finds the distance-optimal intra-route placement.
 */
int sg_route_try_pd_relocate_intra_once(const SGContext *ctx, SGRouteSolution *sol) {
    uint32_t v;
    int improved = 0;
    SGRouteStop *reduced = NULL;
    SGRouteStop *candidate = NULL;
    SGBudgetProbe probe;

    if (!ctx || !sol || !ctx->has_pd_requests) return 0;

    reduced   = (SGRouteStop *)malloc((size_t)sol->stop_stride * sizeof(SGRouteStop));
    candidate = (SGRouteStop *)malloc((size_t)sol->stop_stride * sizeof(SGRouteStop));
    if (!reduced || !candidate) {
        free(reduced);
        free(candidate);
        return 0;
    }

    sg_budget_probe_init(&probe, &ctx->time_budget, SG_BUDGET_PROBE_INTERVAL);

    for (v = 0; v < sol->num_vehicles && !improved; v++) {
        uint32_t stop_len = sol->route_stop_lengths[v];
        uint32_t route_len = sol->route_lengths[v];
        const uint32_t *route;
        uint32_t ri;

        if (stop_len < 4) continue;
        route = sg_route_vehicle_ptr_const(sol, v);

        for (ri = 0; ri < route_len && !improved; ri++) {
            uint32_t req;

            /* Re-acquire the route pointer every iteration.
             * sg_route_restore_from_backup below does `*sol = *backup`, which
             * replaces the solution arena wholesale, so a pointer taken before
             * a rejected move dangles on the next iteration. `stops` was already
             * re-fetched per iteration; `route` was hoisted out of the loop and
             * was not. The restore reverts to a copy taken before the move, so
             * route_len itself is unchanged -- only the storage moves. */
            route = sg_route_vehicle_ptr_const(sol, v);
            req = route[ri];
            uint32_t pp, dp;
            SGRouteStop pickup_stop, delivery_stop;
            uint32_t reduced_len;
            uint32_t new_pp, new_dp;
            double best_dist;
            uint32_t best_pp, best_dp;
            int found_better = 0;
            const SGRouteStop *stops;

            if (ctx->requests[req].kind != SG_REQUEST_KIND_PICKUP_DELIVERY) continue;
            if (sg_budget_probe_expired(&probe)) goto done_pd_intra;

            stops = sg_route_vehicle_stop_ptr_const(sol, v);
            pp = sol->request_pickup_stop_pos[req];
            dp = sol->request_delivery_stop_pos[req];
            pickup_stop = stops[pp];
            delivery_stop = stops[dp];

            /* Build reduced stop array: all stops except pp and dp */
            {
                uint32_t wi = 0, si;
                for (si = 0; si < stop_len; si++) {
                    if (si != pp && si != dp) {
                        reduced[wi++] = stops[si];
                    }
                }
                reduced_len = wi;
            }

            best_dist = sol->route_distance[v];
            best_pp = pp;
            best_dp = dp;

            /* Try all (new_pp, new_dp) placements in reduced array */
            for (new_pp = 0; new_pp <= reduced_len; new_pp++) {
                for (new_dp = new_pp + 1; new_dp <= reduced_len + 1; new_dp++) {
                    double cand_dist = 0.0;
                    uint32_t wi = 0, si;

                    if (sg_budget_probe_expired(&probe)) goto done_pd_intra;

                    /* Build candidate: reduced with pickup at new_pp, delivery at new_dp */
                    for (si = 0; si < reduced_len + 2; si++) {
                        if (si == new_pp) {
                            candidate[wi++] = pickup_stop;
                        } else if (si == new_dp) {
                            candidate[wi++] = delivery_stop;
                        } else {
                            uint32_t idx = si;
                            if (si > new_dp) idx -= 2;
                            else if (si > new_pp) idx -= 1;
                            candidate[wi++] = reduced[idx];
                        }
                    }

                    if (!sg_route_stop_sequence_feasible(ctx, v, candidate,
                                                          reduced_len + 2, &cand_dist)) {
                        continue;
                    }

                    if (cand_dist < best_dist - 1e-9) {
                        best_dist = cand_dist;
                        best_pp = new_pp;
                        best_dp = new_dp;
                        found_better = 1;
                    }
                }
            }

            if (found_better) {
                /* Apply the best placement */
                SGUndoTx tx;
                double before_cost;
                double old_dist_v;
                uint32_t wi = 0, si, k;

                if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_VEHICLES_ONLY, &tx)) continue;
                before_cost = sg_route_solution_cost(sol, (void *)ctx);
                old_dist_v = sol->route_distance[v];
                if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, v)) {
                    sg_undo_rollback((SGContext *)ctx, sol, &tx);
                    continue;
                }

                /* Build best candidate */
                for (si = 0; si < reduced_len + 2; si++) {
                    if (si == best_pp) {
                        candidate[wi++] = pickup_stop;
                    } else if (si == best_dp) {
                        candidate[wi++] = delivery_stop;
                    } else {
                        uint32_t idx = si;
                        if (si > best_dp) idx -= 2;
                        else if (si > best_pp) idx -= 1;
                        candidate[wi++] = reduced[idx];
                    }
                }

                memcpy(sg_route_vehicle_stop_ptr(sol, v), candidate,
                       (size_t)stop_len * sizeof(SGRouteStop));

                /* Update request stop positions */
                for (k = 0; k < stop_len; k++) {
                    uint32_t r = candidate[k].request_id;
                    if (candidate[k].is_pickup) {
                        sol->request_pickup_stop_pos[r] = k;
                    } else {
                        sol->request_delivery_stop_pos[r] = k;
                    }
                }

                sg_route_update_timing(ctx, sol, v);
                sol->total_distance = sol->total_distance
                                      - old_dist_v
                                      + sol->route_distance[v];

                if (sg_route_solution_cost(sol, (void *)ctx) < before_cost - 1e-9) {
                    sg_undo_commit((SGContext *)ctx, &tx);
                    improved = 1;
                } else {
                    sg_undo_rollback((SGContext *)ctx, sol, &tx);
                }
            }
        }
    }

done_pd_intra:
    free(reduced);
    free(candidate);
    return improved;
}

/*
 * PD-pair inter-route relocate: move a PD pair from one route to the best
 * interleaved positions on another route.  Uses the cached PD insertion
 * evaluator and neighbor index for efficiency.
 */
int sg_route_try_pd_relocate_once(const SGContext *ctx, SGRouteSolution *sol) {
    uint32_t count;
    uint32_t *requests = NULL;
    uint32_t i;
    int improved = 0;
    SGBudgetProbe probe;

    if (!ctx || !sol || !ctx->has_pd_requests) return 0;
    if (sol->num_vehicles < 2) return 0;

    count = sol->base.num_assigned;
    if (count == 0) return 0;

    requests = (uint32_t *)malloc((size_t)count * sizeof(uint32_t));
    if (!requests) return 0;
    memcpy(requests, sol->base.assigned_ids, (size_t)count * sizeof(uint32_t));

    sg_budget_probe_init(&probe, &ctx->time_budget, SG_BUDGET_PROBE_INTERVAL);

    for (i = 0; i < count && !improved; i++) {
        uint32_t req = requests[i];
        uint32_t va;
        SGUndoTx tx;
        double before_cost;
        ARStatus status;
        uint32_t best_vb = UINT32_MAX;
        uint32_t best_pp = UINT32_MAX, best_dp = UINT32_MAX;
        double best_route_dist = 0.0;
        double best_total = 0.0;
        int found = 0;

        if (req >= sol->base.total_requests || !sol->base.assigned_flags[req]) continue;
        if (ctx->requests[req].kind != SG_REQUEST_KIND_PICKUP_DELIVERY) continue;
        if (sg_request_is_frozen(ctx, req)) continue;
        if (sg_budget_probe_expired(&probe)) break;

        va = sol->request_vehicle[req];
        if (va >= sol->num_vehicles) continue;

        if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_WITH_BASE, &tx)) continue;
        before_cost = sg_route_solution_cost(sol, (void *)ctx);
        if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, va)) {
            sg_undo_rollback((SGContext *)ctx, sol, &tx);
            continue;
        }

        /* Remove request from source vehicle */
        status = sg_route_unassign_removed_requests(ctx, sol, &req, 1);
        if (status != AR_STATUS_OK) {
            sg_undo_rollback((SGContext *)ctx, sol, &tx);
            continue;
        }

        /* Evaluate best insertion on each target vehicle */
        {
            uint32_t vb;
            for (vb = 0; vb < sol->num_vehicles; vb++) {
                double score = 0.0;
                uint32_t ins_pp = UINT32_MAX, ins_dp = UINT32_MAX;
                double ins_route_dist = 0.0;
                double new_total;

                if (vb == va) continue;
                if (sol->route_lengths[vb] == 0) continue;

                /* Neighbor pruning */
                if (ctx->neighbor_index.neighbors) {
                    if (!sg_neighbor_vehicle_has_nearby(&ctx->neighbor_index, ctx,
                                                         sol, vb, req))
                        continue;
                }

                if (!sg_route_eval_pd_best_insertion_cached(ctx, sol, req, vb,
                                                              &score, &ins_pp,
                                                              &ins_dp, &ins_route_dist)) {
                    continue;
                }

                new_total = sol->total_distance
                            - sol->route_distance[vb] + ins_route_dist;

                if (!found || new_total < best_total - 1e-9) {
                    found = 1;
                    best_vb = vb;
                    best_pp = ins_pp;
                    best_dp = ins_dp;
                    best_route_dist = ins_route_dist;
                    best_total = new_total;
                }
            }
        }

        if (found) {
            if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, best_vb)) {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                continue;
            }
            status = sg_route_apply_pd_insertion(ctx, sol, req, best_vb,
                                                  best_pp, best_dp,
                                                  best_route_dist);
            if (status == AR_STATUS_OK &&
                sol->base.num_unassigned == 0 &&
                sg_route_solution_cost(sol, (void *)ctx) < before_cost - 1e-9) {
                sg_undo_commit((SGContext *)ctx, &tx);
                improved = 1;
            } else {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
            }
        } else {
            sg_undo_rollback((SGContext *)ctx, sol, &tx);
        }
    }

    free(requests);
    return improved;
}

int sg_route_try_pd_reorder_once(const SGContext *ctx, SGRouteSolution *sol) {
    uint32_t v;
    int improved = 0;

    if (!ctx || !sol) {
        return 0;
    }

    for (v = 0; v < sol->num_vehicles && !improved; v++) {
        uint32_t stop_len = sol->route_stop_lengths[v];
        uint32_t i;

        if (stop_len < 4) {
            continue;
        }

        for (i = 0; i + 1 < stop_len && !improved; i++) {
            SGRouteStop *stops = sg_route_vehicle_stop_ptr(sol, v);
            SGRouteStop tmp;
            uint32_t req_i, req_i1;
            uint32_t pickup_pos_i, pickup_pos_i1;
            SGUndoTx tx;
            double before_cost;
            double new_dist = 0.0;

            /* Only swap adjacent deliveries from different requests */
            if (stops[i].is_pickup || stops[i + 1].is_pickup) {
                continue;
            }
            req_i = stops[i].request_id;
            req_i1 = stops[i + 1].request_id;
            if (req_i == req_i1) {
                continue;
            }

            /* Check PD precedence: both pickups must be before position i */
            pickup_pos_i = sol->request_pickup_stop_pos[req_i];
            pickup_pos_i1 = sol->request_pickup_stop_pos[req_i1];
            if (pickup_pos_i >= i || pickup_pos_i1 >= i) {
                continue;
            }

            /* Trial-swap and check feasibility before taking an undo snapshot */
            tmp = stops[i];
            stops[i] = stops[i + 1];
            stops[i + 1] = tmp;
            if (!sg_route_stop_sequence_feasible(ctx, v, stops, stop_len, &new_dist)) {
                tmp = stops[i];
                stops[i] = stops[i + 1];
                stops[i + 1] = tmp;
                continue;
            }
            /* Restore pre-swap order so snapshot captures clean pre-mutation state */
            tmp = stops[i];
            stops[i] = stops[i + 1];
            stops[i + 1] = tmp;

            if (!sg_undo_begin((SGContext *)ctx, sol, SG_UNDO_VEHICLES_ONLY, &tx)) {
                continue;
            }
            before_cost = sg_route_solution_cost(sol, (void *)ctx);
            if (!sg_undo_touch_vehicle((SGContext *)ctx, sol, &tx, v)) {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
                continue;
            }

            /* Apply the two-stop swap */
            stops = sg_route_vehicle_stop_ptr(sol, v);
            tmp = stops[i];
            stops[i] = stops[i + 1];
            stops[i + 1] = tmp;

            /* Apply: update indices, timing, and distances */
            sol->request_delivery_stop_pos[req_i] = i + 1;
            sol->request_delivery_stop_pos[req_i1] = i;
            {
                double old_dist_v = sol->route_distance[v];
                sg_route_update_timing(ctx, sol, v);
                sol->total_distance = sol->total_distance - old_dist_v + sol->route_distance[v];
            }

            if (sg_route_solution_cost(sol, (void *)ctx) < before_cost - 1e-9) {
                sg_undo_commit((SGContext *)ctx, &tx);
                improved = 1;
            } else {
                sg_undo_rollback((SGContext *)ctx, sol, &tx);
            }
        }
    }

    return improved;
}


ARStatus sg_route_postprocess_intensify(const SGContext *ctx, SGRouteSolution *sol) {
    if (ctx && sg_cancelled(ctx)) return AR_STATUS_OK;
    uint32_t pass;
    uint32_t max_passes;

    if (!ctx || !sol) {
        return AR_STATUS_INVALID_ARG;
    }

    max_passes = SG_ROUTE_MAX_INTENSIFY_PASSES;
    if (ctx->num_requests > 200)
        max_passes = SG_ROUTE_MAX_INTENSIFY_PASSES_LARGE;

    for (pass = 0; pass < max_passes; pass++) {
        int improved = 0;
        if (sg_time_budget_expired(&ctx->time_budget, sg_monotonic_seconds())) break;

        /* Intra-route (cheapest) */
        if (sg_route_try_2opt_intra_once(ctx, sol)) {
            improved = 1;
        }
        if (sg_route_try_or_opt_once(ctx, sol)) {
            improved = 1;
        }

        /* Inter-route */
        if (sg_route_try_exchange_once(ctx, sol)) {
            improved = 1;
        }
        if (sg_route_try_2opt_star_once(ctx, sol)) {
            improved = 1;
        }
        if (sg_route_try_cross_exchange_once(ctx, sol)) {
            improved = 1;
        }

        /* PD-specific (gated by has_pd_requests) */
        if (ctx->has_pd_requests) {
            if (sg_route_try_pd_relocate_intra_once(ctx, sol)) {
                improved = 1;
            }
            if (sg_route_try_pd_relocate_once(ctx, sol)) {
                improved = 1;
            }
        }
        if (sg_route_try_pd_reorder_once(ctx, sol)) {
            improved = 1;
        }

        if (!improved) {
            break;
        }
    }

    return AR_STATUS_OK;
}
