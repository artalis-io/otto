#include "sg_internal.h"
#include <stdio.h>

#define SG_UNDO_ALIGN8(x) (((x) + 7U) & ~(size_t)7U)

static size_t sg_undo_effective_max_bytes(const SGUndoLog *log) {
    return (log->max_bytes > 0) ? log->max_bytes : (size_t)SG_UNDO_DEFAULT_MAX_BYTES;
}

static uint32_t sg_undo_effective_max_depth(const SGUndoLog *log) {
    uint32_t limit = (log->max_depth > 0) ? log->max_depth : (uint32_t)SG_UNDO_MAX_DEPTH;
    if (limit > (uint32_t)SG_UNDO_MAX_DEPTH) {
        limit = (uint32_t)SG_UNDO_MAX_DEPTH;
    }
    return limit;
}

static void sg_undo_update_peak_alloc(SGUndoLog *log) {
    size_t cur = log->buf_cap
        + log->base_buf_cap
        + (size_t)log->veh_entries_cap * sizeof(SGUndoVehEntry)
        + (size_t)log->veh_stamp_cap * sizeof(uint64_t);
    if (cur > log->peak_alloc_bytes) {
        log->peak_alloc_bytes = cur;
    }
}

static void sg_undo_update_peak_buf(SGUndoLog *log) {
    size_t used = log->buf_used + log->base_buf_used;
    if (used > log->peak_buf_bytes) {
        log->peak_buf_bytes = used;
    }
}

static void sg_undo_update_peak_depth(SGUndoLog *log) {
    uint32_t total = log->depth + log->fallback_depth;
    if (total > log->peak_depth) {
        log->peak_depth = total;
    }
}

void sg_undo_log_free(SGContext *ctx) {
    SGUndoLog *log;
    if (!ctx) {
        return;
    }
    log = &ctx->undo;
    free(log->buf);
    free(log->base_buf);
    free(log->veh_entries);
    free(log->veh_stamp);
    log->buf = NULL;
    log->buf_used = 0;
    log->buf_cap = 0;
    log->base_buf = NULL;
    log->base_buf_used = 0;
    log->base_buf_cap = 0;
    log->veh_entries = NULL;
    log->num_veh_entries = 0;
    log->veh_entries_cap = 0;
    log->veh_stamp = NULL;
    log->veh_stamp_cap = 0;
    log->next_stamp = 0;
    log->active_sol = NULL;
    log->depth = 0;
    log->fallback_depth = 0;
    memset(log->frame_flags, 0, sizeof(log->frame_flags));
    memset(log->frame_stamps, 0, sizeof(log->frame_stamps));
}

void sg_undo_log_reset_stats(SGContext *ctx) {
    SGUndoLog *log;
    if (!ctx) {
        return;
    }
    log = &ctx->undo;
    log->tx_begins = 0;
    log->tx_commits = 0;
    log->tx_rollbacks = 0;
    log->tx_fallbacks = 0;
    log->veh_snapshots = 0;
    log->veh_dedup_hits = 0;
    log->bytes_copied_save = 0;
    log->bytes_copied_restore = 0;
    log->peak_buf_bytes = 0;
    log->peak_alloc_bytes = 0;
    log->peak_depth = 0;
}

static int sg_undo_add_size(size_t *acc, size_t add) {
    size_t aligned;
    if (add > SIZE_MAX - 7U) {
        return 0;
    }
    aligned = SG_UNDO_ALIGN8(add);
    if (*acc > SIZE_MAX - aligned) {
        return 0;
    }
    *acc += aligned;
    return 1;
}

static int sg_undo_ensure_buf(SGUndoLog *log, size_t need_veh_buf) {
    size_t limit = sg_undo_effective_max_bytes(log);
    size_t new_cap;
    size_t avail_cap;
    uint8_t *new_buf;

    if (need_veh_buf > limit || log->base_buf_used > limit - need_veh_buf) {
        return 0;
    }
    if (need_veh_buf <= log->buf_cap) {
        return 1;
    }

    avail_cap = limit - log->base_buf_used;
    new_cap = (log->buf_cap > 0) ? log->buf_cap : 8192U;
    while (new_cap < need_veh_buf) {
        if (new_cap > avail_cap / 2U) {
            new_cap = avail_cap;
            break;
        }
        new_cap *= 2U;
    }
    if (new_cap > avail_cap) {
        new_cap = avail_cap;
    }
    if (new_cap < need_veh_buf) {
        return 0;
    }

    new_buf = (uint8_t *)realloc(log->buf, new_cap);
    if (!new_buf) {
        return 0;
    }
    log->buf = new_buf;
    log->buf_cap = new_cap;
    sg_undo_update_peak_alloc(log);
    return 1;
}

static int sg_undo_ensure_base_buf(SGUndoLog *log, size_t need_base_buf) {
    size_t limit = sg_undo_effective_max_bytes(log);
    size_t new_cap;
    size_t avail_cap;
    uint8_t *new_buf;

    if (need_base_buf > limit || log->buf_used > limit - need_base_buf) {
        return 0;
    }
    if (need_base_buf <= log->base_buf_cap) {
        return 1;
    }

    avail_cap = limit - log->buf_used;
    new_cap = (log->base_buf_cap > 0) ? log->base_buf_cap : 4096U;
    while (new_cap < need_base_buf) {
        if (new_cap > avail_cap / 2U) {
            new_cap = avail_cap;
            break;
        }
        new_cap *= 2U;
    }
    if (new_cap > avail_cap) {
        new_cap = avail_cap;
    }
    if (new_cap < need_base_buf) {
        return 0;
    }

    new_buf = (uint8_t *)realloc(log->base_buf, new_cap);
    if (!new_buf) {
        return 0;
    }
    log->base_buf = new_buf;
    log->base_buf_cap = new_cap;
    sg_undo_update_peak_alloc(log);
    return 1;
}

static int sg_undo_ensure_veh_stamp(SGUndoLog *log, uint32_t num_vehicles) {
    uint64_t *new_arr;
    size_t count = (size_t)num_vehicles;
    if (num_vehicles <= log->veh_stamp_cap) {
        return 1;
    }
    if (count > SIZE_MAX / sizeof(uint64_t)) {
        return 0;
    }
    new_arr = (uint64_t *)realloc(log->veh_stamp, count * sizeof(uint64_t));
    if (!new_arr) {
        return 0;
    }
    memset(new_arr + log->veh_stamp_cap, 0,
           (size_t)(num_vehicles - log->veh_stamp_cap) * sizeof(uint64_t));
    log->veh_stamp = new_arr;
    log->veh_stamp_cap = num_vehicles;
    sg_undo_update_peak_alloc(log);
    return 1;
}

static int sg_undo_ensure_veh_entries(SGUndoLog *log, uint32_t need) {
    uint32_t new_cap;
    size_t cap_count;
    SGUndoVehEntry *new_arr;

    if (need <= log->veh_entries_cap) {
        return 1;
    }
    new_cap = (log->veh_entries_cap > 0) ? log->veh_entries_cap : 16U;
    while (new_cap < need) {
        if (new_cap > UINT32_MAX / 2U) {
            new_cap = need;
            break;
        }
        new_cap *= 2U;
    }
    cap_count = (size_t)new_cap;
    if (cap_count > SIZE_MAX / sizeof(SGUndoVehEntry)) {
        return 0;
    }
    new_arr = (SGUndoVehEntry *)realloc(log->veh_entries,
                                        cap_count * sizeof(SGUndoVehEntry));
    if (!new_arr) {
        return 0;
    }
    log->veh_entries = new_arr;
    log->veh_entries_cap = new_cap;
    sg_undo_update_peak_alloc(log);
    return 1;
}

static size_t sg_undo_compute_base_bytes(const SGRouteSolution *sol, int *ok_out) {
    size_t n = (size_t)sol->base.total_requests;
    size_t na = (size_t)sol->base.num_assigned;
    size_t nu = (size_t)sol->base.num_unassigned;
    size_t total = 0;

    *ok_out = 0;
    if (na > n || nu > n) {
        return 0;
    }
    if (n == 0) {
        *ok_out = 1;
        return 0;
    }
    if (n > SIZE_MAX / sizeof(uint32_t)) {
        return 0;
    }
    if (!sg_undo_add_size(&total, na * sizeof(uint32_t))) return 0; /* assigned_ids */
    if (!sg_undo_add_size(&total, nu * sizeof(uint32_t))) return 0; /* unassigned_ids */
    if (!sg_undo_add_size(&total, n * sizeof(uint8_t)))   return 0; /* assigned_flags */
    if (!sg_undo_add_size(&total, n * sizeof(uint32_t)))  return 0; /* request_vehicle */
    if (!sg_undo_add_size(&total, n * sizeof(uint32_t)))  return 0; /* request_pos */
    if (!sg_undo_add_size(&total, n * sizeof(uint32_t)))  return 0; /* request_pickup_stop_pos */
    if (!sg_undo_add_size(&total, n * sizeof(uint32_t)))  return 0; /* request_delivery_stop_pos */

    *ok_out = 1;
    return total;
}

static void sg_undo_save_base_payload(const SGRouteSolution *sol, uint8_t *dst) {
    size_t n = (size_t)sol->base.total_requests;
    size_t na = (size_t)sol->base.num_assigned;
    size_t nu = (size_t)sol->base.num_unassigned;
    size_t off = 0;

    if (n == 0) {
        return;
    }
    if (na > 0) {
        memcpy(dst + off, sol->base.assigned_ids, na * sizeof(uint32_t));
        off += SG_UNDO_ALIGN8(na * sizeof(uint32_t));
    }
    if (nu > 0) {
        memcpy(dst + off, sol->base.unassigned_ids, nu * sizeof(uint32_t));
        off += SG_UNDO_ALIGN8(nu * sizeof(uint32_t));
    }
    memcpy(dst + off, sol->base.assigned_flags, n * sizeof(uint8_t));
    off += SG_UNDO_ALIGN8(n * sizeof(uint8_t));
    memcpy(dst + off, sol->request_vehicle, n * sizeof(uint32_t));
    off += SG_UNDO_ALIGN8(n * sizeof(uint32_t));
    memcpy(dst + off, sol->request_pos, n * sizeof(uint32_t));
    off += SG_UNDO_ALIGN8(n * sizeof(uint32_t));
    memcpy(dst + off, sol->request_pickup_stop_pos, n * sizeof(uint32_t));
    off += SG_UNDO_ALIGN8(n * sizeof(uint32_t));
    memcpy(dst + off, sol->request_delivery_stop_pos, n * sizeof(uint32_t));
}

static void sg_undo_restore_base_payload(SGRouteSolution *sol, const uint8_t *src,
                                         uint32_t na_u32, uint32_t nu_u32) {
    size_t n = (size_t)sol->base.total_requests;
    size_t na = (size_t)na_u32;
    size_t nu = (size_t)nu_u32;
    size_t off = 0;

    if (n == 0) {
        return;
    }
    if (na > 0) {
        memcpy(sol->base.assigned_ids, src + off, na * sizeof(uint32_t));
        off += SG_UNDO_ALIGN8(na * sizeof(uint32_t));
    }
    if (nu > 0) {
        memcpy(sol->base.unassigned_ids, src + off, nu * sizeof(uint32_t));
        off += SG_UNDO_ALIGN8(nu * sizeof(uint32_t));
    }
    memcpy(sol->base.assigned_flags, src + off, n * sizeof(uint8_t));
    off += SG_UNDO_ALIGN8(n * sizeof(uint8_t));
    memcpy(sol->request_vehicle, src + off, n * sizeof(uint32_t));
    off += SG_UNDO_ALIGN8(n * sizeof(uint32_t));
    memcpy(sol->request_pos, src + off, n * sizeof(uint32_t));
    off += SG_UNDO_ALIGN8(n * sizeof(uint32_t));
    memcpy(sol->request_pickup_stop_pos, src + off, n * sizeof(uint32_t));
    off += SG_UNDO_ALIGN8(n * sizeof(uint32_t));
    memcpy(sol->request_delivery_stop_pos, src + off, n * sizeof(uint32_t));
}

static uint64_t sg_undo_ic_writes(const SGContext *ctx) {
    const SGInsertionCache *ic = ctx ? ctx->scratch.insertion_cache : NULL;
    return ic ? (ic->total_misses + ic->misses) : 0ULL;
}

static int sg_undo_try_fallback_begin(SGContext *ctx, SGRouteSolution *sol, SGUndoTx *tx) {
    SGUndoLog *log = &ctx->undo;
    uint32_t max_depth = sg_undo_effective_max_depth(log);
    SGRouteSolution *backup;

    if (log->depth + log->fallback_depth >= max_depth) {
        return 0;
    }
    backup = (SGRouteSolution *)sg_route_solution_copy(sol, (void *)ctx);
    if (!backup) {
        return 0;
    }
    tx->sol = sol;
    tx->fallback = backup;
    tx->saved_ic_writes = sg_undo_ic_writes(ctx);
    tx->active = 1;
    log->fallback_depth++;
    sg_undo_update_peak_depth(log);
    log->tx_begins++;
    log->tx_fallbacks++;
    return 1;
}

int sg_undo_begin(SGContext *ctx, SGRouteSolution *sol, uint32_t flags, SGUndoTx *tx) {
    SGUndoLog *log;
    uint32_t max_depth;
    size_t base_bytes = 0;
    size_t aligned_base_start;

    if (!tx) {
        return 0;
    }
    memset(tx, 0, sizeof(*tx));
    if (!ctx || !sol) {
        return 0;
    }

    log = &ctx->undo;
    max_depth = sg_undo_effective_max_depth(log);

    if (log->depth + log->fallback_depth >= max_depth) {
        return 0;
    }

    if (log->force_fallback && log->depth == 0) {
        return sg_undo_try_fallback_begin(ctx, sol, tx);
    }

    /* Require initialized route & bootstrap arrays; degenerate bootstrap-only
     * solutions (num_requests == 0 || num_vehicles == 0) fall back when outermost. */
    if ((sol->base.total_requests > 0 &&
         (!sol->base.assigned_ids || !sol->base.unassigned_ids || !sol->base.assigned_flags)) ||
        !sol->route_lengths || !sol->route_stop_lengths || !sol->route_requests ||
        !sol->route_request_trip_start || !sol->route_stops || !sol->route_stop_prev ||
        !sol->route_stop_next || !sol->route_breaks || !sol->route_break_count ||
        !sol->route_trip_count || !sol->route_distance || !sol->route_duration ||
        !sol->route_waiting || !sol->route_overtime || !sol->route_tw_penalty ||
        !sol->route_depot_depart || !sol->route_depot_return ||
        !sol->route_break_time || !sol->route_total_work || !sol->route_violations ||
        !sol->request_vehicle || !sol->request_pos ||
        !sol->request_pickup_stop_pos || !sol->request_delivery_stop_pos) {
        if (log->depth == 0) {
            return sg_undo_try_fallback_begin(ctx, sol, tx);
        }
        return 0;
    }

    /* Enforce single active solution and nested base-flag compatibility */
    if (log->depth > 0) {
        if (log->active_sol != sol) {
            return 0;
        }
        if ((flags & SG_UNDO_WITH_BASE) &&
            !(log->frame_flags[log->depth - 1] & SG_UNDO_WITH_BASE)) {
            return 0;
        }
    }

    if (!sg_undo_ensure_veh_stamp(log, sol->num_vehicles)) {
        if (log->depth == 0) {
            return sg_undo_try_fallback_begin(ctx, sol, tx);
        }
        return 0;
    }

    aligned_base_start = SG_UNDO_ALIGN8(log->base_buf_used);
    if (flags & SG_UNDO_WITH_BASE) {
        int size_ok = 0;
        base_bytes = sg_undo_compute_base_bytes(sol, &size_ok);
        if (!size_ok || aligned_base_start > SIZE_MAX - base_bytes ||
            !sg_undo_ensure_base_buf(log, aligned_base_start + base_bytes)) {
            if (log->depth == 0) {
                return sg_undo_try_fallback_begin(ctx, sol, tx);
            }
            return 0;
        }
    }

    /* Advance monotonic per-frame stamp (handle theoretical wraparound cleanly) */
    if (log->next_stamp == UINT64_MAX) {
        if (log->depth > 0) {
            return 0;
        }
        if (log->veh_stamp && log->veh_stamp_cap > 0) {
            memset(log->veh_stamp, 0, (size_t)log->veh_stamp_cap * sizeof(uint64_t));
        }
        log->next_stamp = 0;
    }
    log->next_stamp++;

    tx->sol = sol;
    tx->stamp = log->next_stamp;
    tx->saved_ic_writes = sg_undo_ic_writes(ctx);
    tx->depth_idx = log->depth;
    tx->flags = flags;
    tx->veh_entry_mark = log->num_veh_entries;
    tx->buf_mark = log->buf_used;
    tx->base_mark = log->base_buf_used;
    tx->base_off = aligned_base_start;
    tx->base_bytes = base_bytes;

    tx->saved_num_assigned = sol->base.num_assigned;
    tx->saved_num_unassigned = sol->base.num_unassigned;
    tx->saved_vehicles_used = sol->vehicles_used;
    tx->saved_total_distance = sol->total_distance;
    memcpy(tx->saved_violations, sol->violations, sizeof(tx->saved_violations));

    if ((flags & SG_UNDO_WITH_BASE) && base_bytes > 0) {
        sg_undo_save_base_payload(sol, log->base_buf + aligned_base_start);
        log->base_buf_used = aligned_base_start + base_bytes;
        log->bytes_copied_save += base_bytes;
        sg_undo_update_peak_buf(log);
    }

    log->active_sol = sol;
    log->frame_flags[log->depth] = flags;
    log->frame_stamps[log->depth] = tx->stamp;
    log->depth++;
    sg_undo_update_peak_depth(log);
    log->tx_begins++;
    tx->active = 1;

#ifdef SG_UNDO_VERIFY
    tx->verify_backup = (SGRouteSolution *)sg_route_solution_copy(sol, (void *)ctx);
#endif

    return 1;
}

static int sg_undo_compute_veh_payload_bytes(const SGContext *ctx,
                                             const SGRouteSolution *sol,
                                             uint32_t route_len,
                                             uint32_t stop_len,
                                             uint32_t stored_break_count,
                                             int save_req_meta,
                                             size_t *out_bytes) {
    size_t total = 0;
    size_t rl = (size_t)route_len;
    size_t sl = (size_t)stop_len;
    size_t bc = (size_t)stored_break_count;
    size_t dim = (size_t)ctx->dimension_count;
    size_t excl = (size_t)ctx->num_exclusion_groups;

    if (rl > SIZE_MAX / sizeof(uint32_t)) return 0;
    if (sl > SIZE_MAX / sizeof(SGRouteStop)) return 0;
    if (bc > SIZE_MAX / sizeof(SGRouteBreak)) return 0;

    if (rl > 0) {
        if (!sg_undo_add_size(&total, rl * sizeof(uint32_t))) return 0; /* route_requests */
        if (!sg_undo_add_size(&total, rl * sizeof(uint8_t)))  return 0; /* route_request_trip_start */
    }
    if (sl > 0) {
        if (!sg_undo_add_size(&total, sl * sizeof(SGRouteStop))) return 0; /* route_stops */
    }
    if (bc > 0) {
        if (!sg_undo_add_size(&total, bc * sizeof(SGRouteBreak))) return 0; /* route_breaks */
    }
    if (sol->route_exclusion_counts && excl > 0) {
        if (excl > SIZE_MAX / sizeof(uint32_t)) return 0;
        if (!sg_undo_add_size(&total, excl * sizeof(uint32_t))) return 0;
    }
    if (dim > 0 && sol->route_stop_load) {
        size_t cap_elems;
        size_t cap_bytes;
        if (sl + 1U > SIZE_MAX / dim) return 0;
        cap_elems = (sl + 1U) * dim;
        if (cap_elems > SIZE_MAX / sizeof(double)) return 0;
        cap_bytes = cap_elems * sizeof(double);
        if (!sg_undo_add_size(&total, cap_bytes)) return 0; /* route_stop_load */
        if (sol->route_seg_cap_prefix_delta && sol->route_seg_cap_prefix_min &&
            sol->route_seg_cap_prefix_max && sol->route_seg_cap_suffix_delta &&
            sol->route_seg_cap_suffix_min && sol->route_seg_cap_suffix_max) {
            int k;
            for (k = 0; k < 6; k++) {
                if (!sg_undo_add_size(&total, cap_bytes)) return 0;
            }
        }
    }
    if (sol->route_seg_prefix && sol->route_seg_suffix) {
        size_t seg_bytes;
        if (sl + 1U > SIZE_MAX / sizeof(SGSegSummary)) return 0;
        seg_bytes = (sl + 1U) * sizeof(SGSegSummary);
        if (!sg_undo_add_size(&total, seg_bytes)) return 0; /* route_seg_prefix */
        if (!sg_undo_add_size(&total, seg_bytes)) return 0; /* route_seg_suffix */
    }
    if (save_req_meta && rl > 0) {
        if (rl > SIZE_MAX / (4U * sizeof(uint32_t))) return 0;
        if (!sg_undo_add_size(&total, rl * 4U * sizeof(uint32_t))) return 0;
    }

    *out_bytes = total;
    return 1;
}

/* Promote an untouched outermost log transaction (depth == 1, num_veh_entries == 0)
 * to full-copy fallback when the very first touch_vehicle hits the undo byte cap.
 * Because no vehicle has been mutated yet, copying sol captures exact pre-tx state. */
static int sg_undo_promote_to_fallback(SGContext *ctx, const SGRouteSolution *sol,
                                       SGUndoTx *tx) {
    SGUndoLog *log = &ctx->undo;
    SGRouteSolution *backup;

    if (log->depth != 1U || log->num_veh_entries != 0 || tx->depth_idx != 0) {
        return 0;
    }
    backup = (SGRouteSolution *)sg_route_solution_copy(sol, (void *)ctx);
    if (!backup) {
        return 0;
    }

#ifdef SG_UNDO_VERIFY
    if (tx->verify_backup) {
        sg_route_solution_free(tx->verify_backup, (void *)ctx);
        tx->verify_backup = NULL;
    }
#endif

    log->base_buf_used = tx->base_mark;
    log->buf_used = tx->buf_mark;
    log->depth = 0;
    log->active_sol = NULL;
    log->fallback_depth++;
    sg_undo_update_peak_depth(log);
    log->tx_fallbacks++;

    tx->fallback = backup;
    return 1;
}

int sg_undo_touch_vehicle(SGContext *ctx, const SGRouteSolution *sol, SGUndoTx *tx,
                          uint32_t vehicle_id) {
    SGUndoLog *log;
    SGUndoVehEntry *e;
    uint32_t rl, sl, bc, stored_bc;
    int save_req_meta;
    size_t payload_bytes = 0;
    size_t prev_buf_used;
    size_t aligned_off;
    uint8_t *dst;
    size_t off = 0;
    size_t dim;
    size_t excl;

    if (!ctx || !sol || !tx || !tx->active || tx->sol != sol) {
        return 0;
    }
    if (tx->fallback) {
        return 1;
    }

    log = &ctx->undo;
    if (vehicle_id >= sol->num_vehicles || log->depth != tx->depth_idx + 1U) {
        return 0;
    }
    if (vehicle_id >= log->veh_stamp_cap) {
        return 0;
    }
    if (log->veh_stamp[vehicle_id] == tx->stamp) {
        log->veh_dedup_hits++;
        return 1;
    }

    rl = sol->route_lengths[vehicle_id];
    sl = sol->route_stop_lengths[vehicle_id];
    bc = sol->route_break_count[vehicle_id];
    /* sg_route_update_timing increments route_break_count unconditionally while
     * bounding writes into route_breaks[] by break_stride. Preserve exact bc
     * for scalar restoration, but clamp stored/restored slice to break_stride. */
    stored_bc = (bc < sol->break_stride) ? bc : sol->break_stride;
    if (rl > sol->route_stride || sl > sol->stop_stride) {
        return 0;
    }

    save_req_meta = ((tx->flags & SG_UNDO_WITH_BASE) == 0);
    if (!sg_undo_compute_veh_payload_bytes(ctx, sol, rl, sl, stored_bc, save_req_meta,
                                           &payload_bytes)) {
        return 0;
    }

    prev_buf_used = log->buf_used;
    aligned_off = SG_UNDO_ALIGN8(prev_buf_used);
    if (aligned_off > SIZE_MAX - payload_bytes || log->num_veh_entries == UINT32_MAX) {
        return sg_undo_promote_to_fallback(ctx, sol, tx);
    }
    if (!sg_undo_ensure_veh_entries(log, log->num_veh_entries + 1U)) {
        return sg_undo_promote_to_fallback(ctx, sol, tx);
    }
    if (payload_bytes > 0 && !sg_undo_ensure_buf(log, aligned_off + payload_bytes)) {
        return sg_undo_promote_to_fallback(ctx, sol, tx);
    }

    e = &log->veh_entries[log->num_veh_entries];
    e->vehicle_id = vehicle_id;
    e->prev_stamp = log->veh_stamp[vehicle_id];
    e->prev_buf_used = prev_buf_used;
    e->payload_off = aligned_off;
    e->payload_bytes = payload_bytes;
    e->route_len = rl;
    e->stop_len = sl;
    e->break_count = bc;
    e->trip_count = sol->route_trip_count[vehicle_id];
    e->distance = sol->route_distance[vehicle_id];
    e->duration = sol->route_duration[vehicle_id];
    e->waiting = sol->route_waiting[vehicle_id];
    e->overtime = sol->route_overtime[vehicle_id];
    e->tw_penalty = sol->route_tw_penalty[vehicle_id];
    e->depot_depart = sol->route_depot_depart[vehicle_id];
    e->depot_return = sol->route_depot_return[vehicle_id];
    e->break_time = sol->route_break_time[vehicle_id];
    e->total_work = sol->route_total_work[vehicle_id];
    e->commodities = sol->route_commodities ? sol->route_commodities[vehicle_id] : 0ULL;
    e->route_generation = sol->route_generation ? sol->route_generation[vehicle_id] : 0ULL;
    memcpy(e->route_violations,
           sol->route_violations + (size_t)vehicle_id * SG_PENALTY_COUNT,
           SG_PENALTY_COUNT * sizeof(double));
    e->saved_req_meta = (uint8_t)save_req_meta;

    dst = (payload_bytes > 0) ? (log->buf + aligned_off) : NULL;
    dim = (size_t)ctx->dimension_count;
    excl = (size_t)ctx->num_exclusion_groups;

    if (rl > 0) {
        const uint32_t *rr = sol->route_requests + (size_t)vehicle_id * (size_t)sol->route_stride;
        const uint8_t *rts = sol->route_request_trip_start + (size_t)vehicle_id * (size_t)sol->route_stride;
        memcpy(dst + off, rr, (size_t)rl * sizeof(uint32_t));
        off += SG_UNDO_ALIGN8((size_t)rl * sizeof(uint32_t));
        memcpy(dst + off, rts, (size_t)rl * sizeof(uint8_t));
        off += SG_UNDO_ALIGN8((size_t)rl * sizeof(uint8_t));
    }
    if (sl > 0) {
        const SGRouteStop *rs = sol->route_stops + (size_t)vehicle_id * (size_t)sol->stop_stride;
        memcpy(dst + off, rs, (size_t)sl * sizeof(SGRouteStop));
        off += SG_UNDO_ALIGN8((size_t)sl * sizeof(SGRouteStop));
    }
    if (stored_bc > 0) {
        const SGRouteBreak *rb = sol->route_breaks + (size_t)vehicle_id * (size_t)sol->break_stride;
        memcpy(dst + off, rb, (size_t)stored_bc * sizeof(SGRouteBreak));
        off += SG_UNDO_ALIGN8((size_t)stored_bc * sizeof(SGRouteBreak));
    }
    if (sol->route_exclusion_counts && excl > 0) {
        const uint32_t *ex = sol->route_exclusion_counts + (size_t)vehicle_id * excl;
        memcpy(dst + off, ex, excl * sizeof(uint32_t));
        off += SG_UNDO_ALIGN8(excl * sizeof(uint32_t));
    }
    if (dim > 0 && sol->route_stop_load) {
        size_t veh_stride = ((size_t)sol->stop_stride + 1U) * dim;
        size_t cap_bytes = ((size_t)sl + 1U) * dim * sizeof(double);
        size_t base_idx = (size_t)vehicle_id * veh_stride;
        memcpy(dst + off, sol->route_stop_load + base_idx, cap_bytes);
        off += SG_UNDO_ALIGN8(cap_bytes);
        if (sol->route_seg_cap_prefix_delta && sol->route_seg_cap_prefix_min &&
            sol->route_seg_cap_prefix_max && sol->route_seg_cap_suffix_delta &&
            sol->route_seg_cap_suffix_min && sol->route_seg_cap_suffix_max) {
            memcpy(dst + off, sol->route_seg_cap_prefix_delta + base_idx, cap_bytes);
            off += SG_UNDO_ALIGN8(cap_bytes);
            memcpy(dst + off, sol->route_seg_cap_prefix_min + base_idx, cap_bytes);
            off += SG_UNDO_ALIGN8(cap_bytes);
            memcpy(dst + off, sol->route_seg_cap_prefix_max + base_idx, cap_bytes);
            off += SG_UNDO_ALIGN8(cap_bytes);
            memcpy(dst + off, sol->route_seg_cap_suffix_delta + base_idx, cap_bytes);
            off += SG_UNDO_ALIGN8(cap_bytes);
            memcpy(dst + off, sol->route_seg_cap_suffix_min + base_idx, cap_bytes);
            off += SG_UNDO_ALIGN8(cap_bytes);
            memcpy(dst + off, sol->route_seg_cap_suffix_max + base_idx, cap_bytes);
            off += SG_UNDO_ALIGN8(cap_bytes);
        }
    }
    if (sol->route_seg_prefix && sol->route_seg_suffix) {
        size_t veh_seg_stride = (size_t)sol->stop_stride + 1U;
        size_t seg_bytes = ((size_t)sl + 1U) * sizeof(SGSegSummary);
        size_t base_idx = (size_t)vehicle_id * veh_seg_stride;
        memcpy(dst + off, sol->route_seg_prefix + base_idx, seg_bytes);
        off += SG_UNDO_ALIGN8(seg_bytes);
        memcpy(dst + off, sol->route_seg_suffix + base_idx, seg_bytes);
        off += SG_UNDO_ALIGN8(seg_bytes);
    }
    if (save_req_meta && rl > 0) {
        const uint32_t *rr = sol->route_requests + (size_t)vehicle_id * (size_t)sol->route_stride;
        uint32_t i;
        for (i = 0; i < rl; i++) {
            uint32_t rid = rr[i];
            uint32_t meta[4] = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
            if (rid < sol->base.total_requests) {
                meta[0] = sol->request_vehicle[rid];
                meta[1] = sol->request_pos[rid];
                meta[2] = sol->request_pickup_stop_pos[rid];
                meta[3] = sol->request_delivery_stop_pos[rid];
            }
            memcpy(dst + off, meta, sizeof(meta));
            off += sizeof(meta);
        }
    }

    log->veh_stamp[vehicle_id] = tx->stamp;
    log->num_veh_entries++;
    if (payload_bytes > 0) {
        log->buf_used = aligned_off + payload_bytes;
        log->bytes_copied_save += payload_bytes;
        sg_undo_update_peak_buf(log);
    }
    log->veh_snapshots++;
    return 1;
}

static void sg_undo_restore_veh_entry(const SGContext *ctx, SGRouteSolution *sol,
                                      const SGUndoLog *log, const SGUndoVehEntry *e,
                                      int ic_touched) {
    uint32_t v = e->vehicle_id;
    uint32_t cur_rl = sol->route_lengths[v];
    uint32_t cur_sl = sol->route_stop_lengths[v];
    uint32_t cur_bc = sol->route_break_count[v];
    uint32_t rl = e->route_len;
    uint32_t sl = e->stop_len;
    uint32_t bc = e->break_count;
    uint32_t stored_bc = (bc < sol->break_stride) ? bc : sol->break_stride;
    uint32_t cur_stored_bc = (cur_bc < sol->break_stride) ? cur_bc : sol->break_stride;
    const uint8_t *src = (e->payload_bytes > 0) ? (log->buf + e->payload_off) : NULL;
    size_t off = 0;
    size_t dim = (size_t)ctx->dimension_count;
    size_t excl = (size_t)ctx->num_exclusion_groups;
    uint32_t *rr = sol->route_requests + (size_t)v * (size_t)sol->route_stride;
    uint8_t *rts = sol->route_request_trip_start + (size_t)v * (size_t)sol->route_stride;
    SGRouteStop *rs = sol->route_stops + (size_t)v * (size_t)sol->stop_stride;
    uint32_t *sprev = sol->route_stop_prev + (size_t)v * (size_t)sol->stop_stride;
    uint32_t *snext = sol->route_stop_next + (size_t)v * (size_t)sol->stop_stride;
    SGRouteBreak *rb = sol->route_breaks + (size_t)v * (size_t)sol->break_stride;
    uint32_t i;

    /* Per-vehicle scalars */
    sol->route_lengths[v] = rl;
    sol->route_stop_lengths[v] = sl;
    sol->route_break_count[v] = bc;
    sol->route_trip_count[v] = e->trip_count;
    sol->route_distance[v] = e->distance;
    sol->route_duration[v] = e->duration;
    sol->route_waiting[v] = e->waiting;
    sol->route_overtime[v] = e->overtime;
    sol->route_tw_penalty[v] = e->tw_penalty;
    sol->route_depot_depart[v] = e->depot_depart;
    sol->route_depot_return[v] = e->depot_return;
    sol->route_break_time[v] = e->break_time;
    sol->route_total_work[v] = e->total_work;
    if (sol->route_commodities) {
        sol->route_commodities[v] = e->commodities;
    }
    /* Cache-aware route_generation restoration:
     * - If SGInsertionCache was written during the aborted trial (ic_touched),
     *   advance route_generation[v] monotonically past both current and saved
     *   values so stale cache entries from the rolled-back route can never hit.
     * - Otherwise (zero cache writes during the trial), restore exact
     *   e->route_generation so valid pre-transaction cache entries remain hits
     *   and solver trajectories stay bit-identical to full-solution backup. */
    if (sol->route_generation) {
        if (ic_touched && sol->route_generation[v] != e->route_generation) {
            uint64_t hi = (sol->route_generation[v] > e->route_generation)
                          ? sol->route_generation[v] : e->route_generation;
            if (sol->route_gen_clock) {
                if (*sol->route_gen_clock < hi) {
                    *sol->route_gen_clock = hi;
                }
                sol->route_generation[v] = ++(*sol->route_gen_clock);
            } else {
                sol->route_generation[v] = hi + 1ULL;
            }
        } else {
            sol->route_generation[v] = e->route_generation;
        }
    }
    memcpy(sol->route_violations + (size_t)v * SG_PENALTY_COUNT,
           e->route_violations, SG_PENALTY_COUNT * sizeof(double));

    /* Variable-length active slices */
    if (rl > 0) {
        memcpy(rr, src + off, (size_t)rl * sizeof(uint32_t));
        off += SG_UNDO_ALIGN8((size_t)rl * sizeof(uint32_t));
        memcpy(rts, src + off, (size_t)rl * sizeof(uint8_t));
        off += SG_UNDO_ALIGN8((size_t)rl * sizeof(uint8_t));
    }
    if (cur_rl > rl) {
        uint32_t tail = cur_rl - rl;
        memset(rr + rl, 0, (size_t)tail * sizeof(uint32_t));
        memset(rts + rl, 0, (size_t)tail * sizeof(uint8_t));
    }

    if (sl > 0) {
        memcpy(rs, src + off, (size_t)sl * sizeof(SGRouteStop));
        off += SG_UNDO_ALIGN8((size_t)sl * sizeof(SGRouteStop));
    }
    for (i = 0; i < sl; i++) {
        sprev[i] = (i == 0) ? UINT32_MAX : (i - 1U);
        snext[i] = (i + 1U < sl) ? (i + 1U) : UINT32_MAX;
    }
    if (cur_sl > sl) {
        for (i = sl; i < cur_sl; i++) {
            memset(&rs[i], 0, sizeof(rs[i]));
            rs[i].request_id = UINT32_MAX;
            rs[i].task_id = UINT32_MAX;
            sprev[i] = UINT32_MAX;
            snext[i] = UINT32_MAX;
        }
    }

    if (stored_bc > 0) {
        memcpy(rb, src + off, (size_t)stored_bc * sizeof(SGRouteBreak));
        off += SG_UNDO_ALIGN8((size_t)stored_bc * sizeof(SGRouteBreak));
    }
    if (cur_stored_bc > stored_bc) {
        memset(rb + stored_bc, 0, (size_t)(cur_stored_bc - stored_bc) * sizeof(SGRouteBreak));
    }

    if (sol->route_exclusion_counts && excl > 0) {
        memcpy(sol->route_exclusion_counts + (size_t)v * excl,
               src + off, excl * sizeof(uint32_t));
        off += SG_UNDO_ALIGN8(excl * sizeof(uint32_t));
    }

    if (dim > 0 && sol->route_stop_load) {
        size_t veh_stride = ((size_t)sol->stop_stride + 1U) * dim;
        size_t cap_bytes = ((size_t)sl + 1U) * dim * sizeof(double);
        size_t base_idx = (size_t)v * veh_stride;
        memcpy(sol->route_stop_load + base_idx, src + off, cap_bytes);
        off += SG_UNDO_ALIGN8(cap_bytes);
        if (sol->route_seg_cap_prefix_delta && sol->route_seg_cap_prefix_min &&
            sol->route_seg_cap_prefix_max && sol->route_seg_cap_suffix_delta &&
            sol->route_seg_cap_suffix_min && sol->route_seg_cap_suffix_max) {
            memcpy(sol->route_seg_cap_prefix_delta + base_idx, src + off, cap_bytes);
            off += SG_UNDO_ALIGN8(cap_bytes);
            memcpy(sol->route_seg_cap_prefix_min + base_idx, src + off, cap_bytes);
            off += SG_UNDO_ALIGN8(cap_bytes);
            memcpy(sol->route_seg_cap_prefix_max + base_idx, src + off, cap_bytes);
            off += SG_UNDO_ALIGN8(cap_bytes);
            memcpy(sol->route_seg_cap_suffix_delta + base_idx, src + off, cap_bytes);
            off += SG_UNDO_ALIGN8(cap_bytes);
            memcpy(sol->route_seg_cap_suffix_min + base_idx, src + off, cap_bytes);
            off += SG_UNDO_ALIGN8(cap_bytes);
            memcpy(sol->route_seg_cap_suffix_max + base_idx, src + off, cap_bytes);
            off += SG_UNDO_ALIGN8(cap_bytes);
        }
    }

    if (sol->route_seg_prefix && sol->route_seg_suffix) {
        size_t veh_seg_stride = (size_t)sol->stop_stride + 1U;
        size_t seg_bytes = ((size_t)sl + 1U) * sizeof(SGSegSummary);
        size_t base_idx = (size_t)v * veh_seg_stride;
        memcpy(sol->route_seg_prefix + base_idx, src + off, seg_bytes);
        off += SG_UNDO_ALIGN8(seg_bytes);
        memcpy(sol->route_seg_suffix + base_idx, src + off, seg_bytes);
        off += SG_UNDO_ALIGN8(seg_bytes);
    }

    if (e->saved_req_meta && rl > 0) {
        for (i = 0; i < rl; i++) {
            uint32_t rid = rr[i];
            uint32_t meta[4];
            memcpy(meta, src + off, sizeof(meta));
            off += sizeof(meta);
            if (rid < sol->base.total_requests) {
                sol->request_vehicle[rid] = meta[0];
                sol->request_pos[rid] = meta[1];
                sol->request_pickup_stop_pos[rid] = meta[2];
                sol->request_delivery_stop_pos[rid] = meta[3];
            }
        }
    }
}

void sg_undo_commit(SGContext *ctx, SGUndoTx *tx) {
    SGUndoLog *log;

    if (!ctx || !tx || !tx->active) {
        return;
    }
    tx->active = 0;

#ifdef SG_UNDO_VERIFY
    if (tx->verify_backup) {
        sg_route_solution_free(tx->verify_backup, (void *)ctx);
        tx->verify_backup = NULL;
    }
#endif

    log = &ctx->undo;
    if (tx->fallback) {
        sg_route_solution_free(tx->fallback, (void *)ctx);
        tx->fallback = NULL;
        if (log->fallback_depth > 0) {
            log->fallback_depth--;
        }
        log->tx_commits++;
        return;
    }

    if (log->depth == tx->depth_idx + 1U) {
        /* Always reclaim child's base snapshot immediately on commit: the
         * enclosing frame already holds its own earlier base snapshot. */
        log->base_buf_used = tx->base_mark;
        log->depth--;
        if (log->depth == 0) {
            log->num_veh_entries = 0;
            log->buf_used = 0;
            log->active_sol = NULL;
        } else {
            uint64_t parent_stamp = log->frame_stamps[log->depth - 1U];
            uint32_t k;

            /* Pop trailing redundant vehicle snapshots ONLY when the immediate
             * parent frame itself already holds an earlier snapshot of that
             * vehicle (tail->prev_stamp == parent_stamp). A grandparent stamp
             * must NOT be popped here because rolling back the immediate parent
             * needs this child's pre-mutation snapshot! */
            while (log->num_veh_entries > tx->veh_entry_mark) {
                const SGUndoVehEntry *tail = &log->veh_entries[log->num_veh_entries - 1U];
                if (tail->prev_stamp != parent_stamp) {
                    break;
                }
                log->veh_stamp[tail->vehicle_id] = tail->prev_stamp;
                log->buf_used = tail->prev_buf_used;
                log->num_veh_entries--;
            }

            /* Promote remaining child-touched vehicles' stamps to parent_stamp
             * so subsequent sibling frames see them as already protected by parent. */
            for (k = tx->veh_entry_mark; k < log->num_veh_entries; k++) {
                uint32_t vid = log->veh_entries[k].vehicle_id;
                if (vid < log->veh_stamp_cap && log->veh_stamp[vid] == tx->stamp) {
                    log->veh_stamp[vid] = parent_stamp;
                }
            }
        }
    }
    log->tx_commits++;
}

int sg_undo_solutions_equal(const SGContext *ctx, const SGRouteSolution *a,
                            const SGRouteSolution *b, int check_gen_monotonic,
                            char *diag, size_t diag_len) {
    uint32_t v;
    size_t n, nv, dim, excl;

    if (!ctx || !a || !b) {
        if (diag && diag_len > 0) snprintf(diag, diag_len, "null pointer");
        return 0;
    }
    if (a->num_vehicles != b->num_vehicles ||
        a->base.total_requests != b->base.total_requests ||
        a->base.num_assigned != b->base.num_assigned ||
        a->base.num_unassigned != b->base.num_unassigned ||
        a->vehicles_used != b->vehicles_used ||
        memcmp(&a->total_distance, &b->total_distance, sizeof(double)) != 0 ||
        memcmp(a->violations, b->violations, sizeof(a->violations)) != 0) {
        if (diag && diag_len > 0) snprintf(diag, diag_len, "global scalar mismatch");
        return 0;
    }

    /* Check optional-array presence symmetry */
    if ((a->route_commodities != NULL) != (b->route_commodities != NULL) ||
        (a->route_exclusion_counts != NULL) != (b->route_exclusion_counts != NULL) ||
        (a->route_stop_load != NULL) != (b->route_stop_load != NULL) ||
        (a->route_seg_cap_prefix_delta != NULL) != (b->route_seg_cap_prefix_delta != NULL) ||
        (a->route_seg_prefix != NULL) != (b->route_seg_prefix != NULL) ||
        (a->route_seg_suffix != NULL) != (b->route_seg_suffix != NULL) ||
        (a->route_generation != NULL) != (b->route_generation != NULL)) {
        if (diag && diag_len > 0) snprintf(diag, diag_len, "optional array presence mismatch");
        return 0;
    }

    n = (size_t)a->base.total_requests;
    nv = (size_t)a->num_vehicles;
    dim = (size_t)ctx->dimension_count;
    excl = (size_t)ctx->num_exclusion_groups;

    if (n > 0) {
        if (a->base.num_assigned > 0 &&
            memcmp(a->base.assigned_ids, b->base.assigned_ids,
                   (size_t)a->base.num_assigned * sizeof(uint32_t)) != 0) {
            if (diag && diag_len > 0) snprintf(diag, diag_len, "assigned_ids mismatch");
            return 0;
        }
        if (a->base.num_unassigned > 0 &&
            memcmp(a->base.unassigned_ids, b->base.unassigned_ids,
                   (size_t)a->base.num_unassigned * sizeof(uint32_t)) != 0) {
            if (diag && diag_len > 0) snprintf(diag, diag_len, "unassigned_ids mismatch");
            return 0;
        }
        if (memcmp(a->base.assigned_flags, b->base.assigned_flags, n) != 0 ||
            memcmp(a->request_vehicle, b->request_vehicle, n * sizeof(uint32_t)) != 0 ||
            memcmp(a->request_pos, b->request_pos, n * sizeof(uint32_t)) != 0 ||
            memcmp(a->request_pickup_stop_pos, b->request_pickup_stop_pos,
                   n * sizeof(uint32_t)) != 0 ||
            memcmp(a->request_delivery_stop_pos, b->request_delivery_stop_pos,
                   n * sizeof(uint32_t)) != 0) {
            if (diag && diag_len > 0) snprintf(diag, diag_len, "per-request array mismatch");
            return 0;
        }
    }

    if (nv > 0) {
        if (memcmp(a->route_lengths, b->route_lengths, nv * sizeof(uint32_t)) != 0 ||
            memcmp(a->route_stop_lengths, b->route_stop_lengths, nv * sizeof(uint32_t)) != 0 ||
            memcmp(a->route_break_count, b->route_break_count, nv * sizeof(uint32_t)) != 0 ||
            memcmp(a->route_trip_count, b->route_trip_count, nv * sizeof(uint32_t)) != 0 ||
            memcmp(a->route_distance, b->route_distance, nv * sizeof(double)) != 0 ||
            memcmp(a->route_duration, b->route_duration, nv * sizeof(double)) != 0 ||
            memcmp(a->route_waiting, b->route_waiting, nv * sizeof(double)) != 0 ||
            memcmp(a->route_overtime, b->route_overtime, nv * sizeof(double)) != 0 ||
            memcmp(a->route_tw_penalty, b->route_tw_penalty, nv * sizeof(double)) != 0 ||
            memcmp(a->route_depot_depart, b->route_depot_depart, nv * sizeof(double)) != 0 ||
            memcmp(a->route_depot_return, b->route_depot_return, nv * sizeof(double)) != 0 ||
            memcmp(a->route_break_time, b->route_break_time, nv * sizeof(double)) != 0 ||
            memcmp(a->route_total_work, b->route_total_work, nv * sizeof(double)) != 0 ||
            memcmp(a->route_violations, b->route_violations,
                   nv * SG_PENALTY_COUNT * sizeof(double)) != 0) {
            if (diag && diag_len > 0) snprintf(diag, diag_len, "per-vehicle scalar mismatch");
            return 0;
        }
        if (a->route_commodities &&
            memcmp(a->route_commodities, b->route_commodities, nv * sizeof(uint64_t)) != 0) {
            if (diag && diag_len > 0) snprintf(diag, diag_len, "route_commodities mismatch");
            return 0;
        }
        if (a->route_exclusion_counts && excl > 0 &&
            memcmp(a->route_exclusion_counts, b->route_exclusion_counts,
                   nv * excl * sizeof(uint32_t)) != 0) {
            if (diag && diag_len > 0) snprintf(diag, diag_len, "route_exclusion_counts mismatch");
            return 0;
        }
    }

    for (v = 0; v < a->num_vehicles; v++) {
        uint32_t rl = a->route_lengths[v];
        uint32_t sl = a->route_stop_lengths[v];
        uint32_t bc = a->route_break_count[v];
        uint32_t stored_bc = (bc < a->break_stride) ? bc : a->break_stride;

        if (check_gen_monotonic && a->route_generation &&
            a->route_generation[v] < b->route_generation[v]) {
            if (diag && diag_len > 0) {
                snprintf(diag, diag_len, "v=%u route_generation regressed", v);
            }
            return 0;
        }
        if (rl > 0) {
            size_t roff = (size_t)v * (size_t)a->route_stride;
            if (memcmp(a->route_requests + roff, b->route_requests + roff,
                       (size_t)rl * sizeof(uint32_t)) != 0 ||
                memcmp(a->route_request_trip_start + roff, b->route_request_trip_start + roff,
                       (size_t)rl * sizeof(uint8_t)) != 0) {
                if (diag && diag_len > 0) {
                    snprintf(diag, diag_len, "v=%u route_requests/trip_start mismatch", v);
                }
                return 0;
            }
        }
        if (sl > 0) {
            size_t soff = (size_t)v * (size_t)a->stop_stride;
            if (memcmp(a->route_stops + soff, b->route_stops + soff,
                       (size_t)sl * sizeof(SGRouteStop)) != 0 ||
                memcmp(a->route_stop_prev + soff, b->route_stop_prev + soff,
                       (size_t)sl * sizeof(uint32_t)) != 0 ||
                memcmp(a->route_stop_next + soff, b->route_stop_next + soff,
                       (size_t)sl * sizeof(uint32_t)) != 0) {
                if (diag && diag_len > 0) {
                    snprintf(diag, diag_len, "v=%u route_stops/prev/next mismatch", v);
                }
                return 0;
            }
        }
        if (stored_bc > 0) {
            size_t boff = (size_t)v * (size_t)a->break_stride;
            if (memcmp(a->route_breaks + boff, b->route_breaks + boff,
                       (size_t)stored_bc * sizeof(SGRouteBreak)) != 0) {
                if (diag && diag_len > 0) {
                    snprintf(diag, diag_len, "v=%u route_breaks mismatch", v);
                }
                return 0;
            }
        }
        if (dim > 0 && a->route_stop_load) {
            size_t veh_stride = ((size_t)a->stop_stride + 1U) * dim;
            size_t cap_bytes = ((size_t)sl + 1U) * dim * sizeof(double);
            size_t base_idx = (size_t)v * veh_stride;
            if (memcmp(a->route_stop_load + base_idx, b->route_stop_load + base_idx,
                       cap_bytes) != 0) {
                if (diag && diag_len > 0) {
                    snprintf(diag, diag_len, "v=%u route_stop_load mismatch", v);
                }
                return 0;
            }
            if (a->route_seg_cap_prefix_delta) {
                if (memcmp(a->route_seg_cap_prefix_delta + base_idx,
                           b->route_seg_cap_prefix_delta + base_idx, cap_bytes) != 0 ||
                    memcmp(a->route_seg_cap_prefix_min + base_idx,
                           b->route_seg_cap_prefix_min + base_idx, cap_bytes) != 0 ||
                    memcmp(a->route_seg_cap_prefix_max + base_idx,
                           b->route_seg_cap_prefix_max + base_idx, cap_bytes) != 0 ||
                    memcmp(a->route_seg_cap_suffix_delta + base_idx,
                           b->route_seg_cap_suffix_delta + base_idx, cap_bytes) != 0 ||
                    memcmp(a->route_seg_cap_suffix_min + base_idx,
                           b->route_seg_cap_suffix_min + base_idx, cap_bytes) != 0 ||
                    memcmp(a->route_seg_cap_suffix_max + base_idx,
                           b->route_seg_cap_suffix_max + base_idx, cap_bytes) != 0) {
                    if (diag && diag_len > 0) {
                        snprintf(diag, diag_len, "v=%u route_seg_cap mismatch", v);
                    }
                    return 0;
                }
            }
        }
        if (a->route_seg_prefix && a->route_seg_suffix) {
            size_t veh_seg_stride = (size_t)a->stop_stride + 1U;
            size_t seg_bytes = ((size_t)sl + 1U) * sizeof(SGSegSummary);
            size_t base_idx = (size_t)v * veh_seg_stride;
            if (memcmp(a->route_seg_prefix + base_idx, b->route_seg_prefix + base_idx,
                       seg_bytes) != 0 ||
                memcmp(a->route_seg_suffix + base_idx, b->route_seg_suffix + base_idx,
                       seg_bytes) != 0) {
                if (diag && diag_len > 0) {
                    snprintf(diag, diag_len, "v=%u route_seg_prefix/suffix mismatch", v);
                }
                return 0;
            }
        }
    }

    return 1;
}

void sg_undo_rollback(SGContext *ctx, SGRouteSolution *sol, SGUndoTx *tx) {
    SGUndoLog *log;
    uint32_t idx;
    int ic_touched;

    if (!ctx || !sol || !tx || !tx->active) {
        return;
    }
    tx->active = 0;

    log = &ctx->undo;
    ic_touched = (sg_undo_ic_writes(ctx) != tx->saved_ic_writes);
    if (tx->fallback) {
        /* Match log-mode cache-aware generation policy on fallback rollback. */
        if (ic_touched && sol->route_generation && tx->fallback->route_generation &&
            sol->num_vehicles == tx->fallback->num_vehicles) {
            uint32_t v;
            for (v = 0; v < sol->num_vehicles; v++) {
                if (sol->route_generation[v] != tx->fallback->route_generation[v]) {
                    uint64_t hi = (sol->route_generation[v] > tx->fallback->route_generation[v])
                                  ? sol->route_generation[v] : tx->fallback->route_generation[v];
                    if (tx->fallback->route_gen_clock) {
                        if (*tx->fallback->route_gen_clock < hi) {
                            *tx->fallback->route_gen_clock = hi;
                        }
                        tx->fallback->route_generation[v] = ++(*tx->fallback->route_gen_clock);
                    } else {
                        tx->fallback->route_generation[v] = hi + 1ULL;
                    }
                }
            }
        }
        sg_route_restore_from_backup_ctx(ctx, sol, tx->fallback);
        tx->fallback = NULL;
        if (log->fallback_depth > 0) {
            log->fallback_depth--;
        }
#ifdef SG_UNDO_VERIFY
        if (tx->verify_backup) {
            sg_route_solution_free(tx->verify_backup, (void *)ctx);
            tx->verify_backup = NULL;
        }
#endif
        log->tx_rollbacks++;
        return;
    }

    if (log->depth != tx->depth_idx + 1U || tx->sol != sol) {
#ifdef SG_UNDO_VERIFY
        if (tx->verify_backup) {
            sg_route_solution_free(tx->verify_backup, (void *)ctx);
            tx->verify_backup = NULL;
        }
#endif
        return;
    }

    /* Replay dirty vehicle snapshots in reverse LIFO order */
    for (idx = log->num_veh_entries; idx > tx->veh_entry_mark; idx--) {
        const SGUndoVehEntry *e = &log->veh_entries[idx - 1U];
        sg_undo_restore_veh_entry(ctx, sol, log, e, ic_touched);
        log->veh_stamp[e->vehicle_id] = e->prev_stamp;
        log->bytes_copied_restore += e->payload_bytes;
    }

    /* Restore bootstrap + per-request arrays if captured */
    if ((tx->flags & SG_UNDO_WITH_BASE) && tx->base_bytes > 0) {
        sg_undo_restore_base_payload(sol, log->base_buf + tx->base_off,
                                     tx->saved_num_assigned,
                                     tx->saved_num_unassigned);
        log->bytes_copied_restore += tx->base_bytes;
    }

    /* Restore global scalars */
    sol->base.num_assigned = tx->saved_num_assigned;
    sol->base.num_unassigned = tx->saved_num_unassigned;
    sol->vehicles_used = tx->saved_vehicles_used;
    sol->total_distance = tx->saved_total_distance;
    memcpy(sol->violations, tx->saved_violations, sizeof(sol->violations));
    if (sol->report_flex_waited) {
        free(sol->report_flex_waited);
        sol->report_flex_waited = NULL;
    }

    /* Pop transaction frame */
    log->num_veh_entries = tx->veh_entry_mark;
    log->buf_used = tx->buf_mark;
    log->base_buf_used = tx->base_mark;
    log->depth--;
    if (log->depth == 0) {
        log->active_sol = NULL;
    }
    log->tx_rollbacks++;

#ifdef SG_UNDO_VERIFY
    if (tx->verify_backup) {
        char diag[128];
        diag[0] = '\0';
        if (!sg_undo_solutions_equal(ctx, sol, tx->verify_backup, 1, diag, sizeof(diag))) {
            fprintf(stderr, "SG_UNDO_VERIFY mismatch on rollback: %s\n", diag);
            abort();
        }
        sg_route_solution_free(tx->verify_backup, (void *)ctx);
        tx->verify_backup = NULL;
    }
#endif
}
