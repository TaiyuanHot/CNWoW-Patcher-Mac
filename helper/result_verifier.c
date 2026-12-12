#include "helper_internal.h"

#include <string.h>

/* ---- R6 / Q5 / R13 Pure Implementation-Agnostic Verification & Set-Diff Primitives ---- */
void rv_hit_set_init(rv_hit_set_t *s, uint64_t generation) {
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->generation = generation;
}

void rv_hit_set_add(rv_hit_set_t *s, uint64_t val_addr, uint64_t desc_addr, uint32_t cur_val) {
    if (!s || val_addr == 0) return;
    for (int i = 0; i < s->count; i++) {
        if (s->items[i].val_addr == val_addr) {
            /* Same address with differing descriptor or value is an explicit content conflict */
            if ((desc_addr != 0 && s->items[i].desc_addr != 0 && s->items[i].desc_addr != desc_addr) ||
                s->items[i].cur_val != cur_val) {
                s->same_addr_conflict = true;
            } else if (desc_addr != 0 && s->items[i].desc_addr == 0) {
                s->items[i].desc_addr = desc_addr;
            }
            return;
        }
    }
    if (s->count >= RV_MAX_HITS) {
        /* R13: Never silently drop the 65th distinct hit — always mark capacity overflow */
        s->capacity_overflow = true;
        return;
    }
    s->items[s->count].val_addr = val_addr;
    s->items[s->count].desc_addr = desc_addr;
    s->items[s->count].cur_val = cur_val;
    s->count++;
}

void rv_compare_sets(const rv_hit_set_t *ref, const rv_hit_set_t *cand, rv_diff_result_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!ref || !cand) {
        out->any_overflow_or_gap = true;
        out->verdict = RV_DIFF_UNDECIDED;
        return;
    }
    out->generation_mismatch = (ref->generation != cand->generation);
    out->any_overflow_or_gap = (ref->capacity_overflow || cand->capacity_overflow ||
                                ref->node_budget_truncated || cand->node_budget_truncated ||
                                ref->capture_gap || cand->capture_gap);

    for (int i = 0; i < ref->count; i++) {
        bool matched = false;
        for (int j = 0; j < cand->count; j++) {
            if (cand->items[j].val_addr == ref->items[i].val_addr) {
                matched = true;
                out->intersection++;
                if (cand->items[j].cur_val != ref->items[i].cur_val ||
                    cand->items[j].desc_addr != ref->items[i].desc_addr) {
                    out->content_mismatch++;
                }
                break;
            }
        }
        if (!matched) out->ref_only++;
    }
    for (int j = 0; j < cand->count; j++) {
        bool matched = false;
        for (int i = 0; i < ref->count; i++) {
            if (ref->items[i].val_addr == cand->items[j].val_addr) {
                matched = true;
                break;
            }
        }
        if (!matched) out->cand_only++;
    }

    if (out->generation_mismatch) {
        out->verdict = RV_DIFF_GEN_CONFLICT;
    } else if (out->any_overflow_or_gap) {
        /* R13: Preserve already-observed ref_only/cand_only/content_mismatch counts, verdict UNDECIDED */
        out->verdict = RV_DIFF_UNDECIDED;
    } else if (ref->same_addr_conflict || cand->same_addr_conflict || out->content_mismatch > 0) {
        out->verdict = RV_DIFF_CONTENT_CONFLICT;
    } else if (out->ref_only > 0 || out->cand_only > 0) {
        out->verdict = RV_DIFF_MISMATCH;
    } else if (ref->count == 0 && cand->count == 0) {
        /* R13: Both empty without independent non-empty expectation cannot prove completeness */
        out->verdict = RV_DIFF_BOTH_EMPTY_UNPROVEN;
    } else {
        out->verdict = RV_DIFF_EXACT_MATCH;
    }
}

void rv_evaluate_contract(const rv_contract_input_t *in, rv_contract_output_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!in || !in->session_valid || in->any_conflict) {
        out->coverage = RV_COV_CONFLICT;
        out->stability = in && in->prior_confirmed ? RV_STAB_INVALIDATED : RV_STAB_UNCHECKED;
        out->allow_fallback_to_legacy = false; /* Never lower validation on revoked/conflicting session */
        out->allow_stop_waiting = false;
        out->stop_immediately = true;
        return;
    }
    if (!in->sample_complete) {
        out->coverage = RV_COV_UNDECIDED;
        out->stability = in->content_or_gen_changed ? RV_STAB_INVALIDATED : RV_STAB_PENDING;
        out->allow_fallback_to_legacy = true;
        out->allow_stop_waiting = false;
        return;
    }
    if (in->expected_set_closed && in->cand_equals_expected) {
        out->coverage = RV_COV_COMPLETE;
    } else if (in->partial_subset_seen) {
        out->coverage = RV_COV_PARTIAL;
    } else {
        out->coverage = RV_COV_UNKNOWN;
    }

    if (in->content_or_gen_changed) {
        out->stability = RV_STAB_INVALIDATED;
    } else if (out->coverage == RV_COV_COMPLETE && in->recheck_clean_same_gen) {
        out->stability = RV_STAB_CONFIRMED;
    } else if (out->coverage == RV_COV_COMPLETE || out->coverage == RV_COV_PARTIAL) {
        out->stability = RV_STAB_PENDING;
    } else {
        out->stability = RV_STAB_UNCHECKED;
    }

    out->allow_fallback_to_legacy = (out->coverage != RV_COV_COMPLETE);
    out->allow_stop_waiting = (out->coverage == RV_COV_COMPLETE &&
                               out->stability == RV_STAB_CONFIRMED &&
                               in->phase_ended_or_retriggerable);
}

bool retail_in_t2_burst(const tracked_proc_t *p, uint64_t now_ms) {
    return (p && !p->retail_patched && !p->retail_done && !p->retail_gave_up &&
            p->retail_t2_count > 0 && p->retail_t2_first_ms > 0 &&
            now_ms >= p->retail_t2_first_ms &&
            (now_ms - p->retail_t2_first_ms) < RETAIL_NEAR_T2_WINDOW_MS);
}

static void merge_retail_t2_addrs(tracked_proc_t *p, const cnwow_retail_scan_t *stats, uint64_t done_ms) {
    if (!p || !stats || stats->raw_addr_count <= 0) return;
    int limit = stats->raw_addr_count;
    if (limit > CNWOW_RETAIL_MAX_RAW_ADDRS) limit = CNWOW_RETAIL_MAX_RAW_ADDRS;
    for (int i = 0; i < limit; i++) {
        uint64_t addr = stats->raw_addrs[i];
        if (addr == 0) continue;
        bool dup = false;
        for (int j = 0; j < p->retail_t2_count; j++) {
            if (p->retail_t2_addrs[j] == addr) {
                dup = true;
                break;
            }
        }
        if (!dup && p->retail_t2_count < CNWOW_RETAIL_MAX_RAW_ADDRS) {
            p->retail_t2_addrs[p->retail_t2_count++] = addr;
            if (p->retail_t2_first_ms == 0) {
                p->retail_t2_first_ms = done_ms;
            }
        }
    }
}

retail_plan_t retail_plan_next(
    const tracked_proc_t *p,
    uint64_t now_ms,
    bool *out_urgent,
    bool *out_near_t2
) {
    if (!p || p->retail_done || p->retail_gave_up) return RETAIL_PLAN_WAIT;

    uint64_t age_ms = (now_ms >= p->launch_ms) ? (now_ms - p->launch_ms) : 0;

    if (!p->retail_patched) {
        if (age_ms >= (uint64_t)RETAIL_ACTIVE_S * 1000ULL) {
            return RETAIL_PLAN_GIVE_UP;
        }
        if (retail_in_t2_burst(p, now_ms)) {
            /* t2 raw copy appeared: scan +/-16MB every 15ms to catch short-lived t3 runtime tables,
             * with an interleaved 150ms full-heap fallback in case t3 lands in another heap zone. */
            if (out_urgent) *out_urgent = true;
            if (out_near_t2) *out_near_t2 = true;
            if (p->last_retail_full_scan_ms == 0 ||
                (now_ms >= p->last_retail_full_scan_ms &&
                 (now_ms - p->last_retail_full_scan_ms) >= RETAIL_FULL_FALLBACK_MS)) {
                return RETAIL_PLAN_SCAN_INITIAL;
            }
            if (p->last_retail_near_scan_end_ms == 0 ||
                (now_ms >= p->last_retail_near_scan_end_ms &&
                 (now_ms - p->last_retail_near_scan_end_ms) >= RETAIL_NEAR_T2_INTERVAL_MS)) {
                return RETAIL_PLAN_SCAN_NEAR_T2;
            }
            return RETAIL_PLAN_WAIT;
        }
        if (age_ms < RETAIL_FAST_WINDOW_MS) {
            /* Critical login-screen window (<10s): fast 150ms NEON scans to beat warm-start login art */
            if (out_urgent) *out_urgent = true;
            if (p->last_retail_scan_ms == 0 ||
                (now_ms >= p->last_retail_scan_ms && (now_ms - p->last_retail_scan_ms) >= 150ULL)) {
                return RETAIL_PLAN_SCAN_INITIAL;
            }
            return RETAIL_PLAN_WAIT;
        }
        /* Slow cold-boot fallback (10s..120s): low-power 3s interval */
        if (p->last_retail_scan_ms == 0 ||
            (now_ms >= p->last_retail_scan_ms && (now_ms - p->last_retail_scan_ms) >= 3000ULL)) {
            return RETAIL_PLAN_SCAN_INITIAL;
        }
        return RETAIL_PLAN_WAIT;
    }

    if (p->retail_parsed_peak < RETAIL_EXPECTED_PARSED) {
        /* 1 parsed copy seen so far: keep monitoring for staggered 2nd parsed copy (cold starts!) */
        uint64_t since_first = (p->retail_first_parsed_ms > 0 && now_ms >= p->retail_first_parsed_ms)
                                   ? (now_ms - p->retail_first_parsed_ms)
                                   : 0;
        if (since_first >= RETAIL_COMPLETION_LIMIT_MS) {
            return RETAIL_PLAN_DONE_SINGLE;
        }
        uint64_t idle_ms = (now_ms >= p->last_retail_scan_end_ms)
                               ? (now_ms - p->last_retail_scan_end_ms)
                               : 0;
        if (since_first < RETAIL_COMPLETION_FAST_MS) {
            if (out_urgent) *out_urgent = true;
            return (idle_ms >= 250ULL) ? RETAIL_PLAN_SCAN_INITIAL : RETAIL_PLAN_WAIT;
        }
        return (idle_ms >= 1000ULL) ? RETAIL_PLAN_SCAN_INITIAL : RETAIL_PLAN_WAIT;
    }

    /* >= RETAIL_EXPECTED_PARSED seen: wait for stability confirmation timer, then run confirm pass */
    if (out_urgent) *out_urgent = true;
    return (now_ms >= p->parsed_confirm_at_ms) ? RETAIL_PLAN_SCAN_CONFIRM : RETAIL_PLAN_WAIT;
}

int retail_stats_parsed_patched(const cnwow_retail_scan_t *stats) {
    if (!stats) return 0;
    if (stats->parsed_patched > 0 || stats->raw_patched > 0) {
        return stats->parsed_patched;
    }
    /* Legacy caller compatibility when only aggregate stats->patched was populated */
    if (stats->patched > 0 && stats->parsed_matched > 0) {
        return stats->patched;
    }
    return 0;
}

static int retail_stats_raw_patched(const cnwow_retail_scan_t *stats) {
    if (!stats) return 0;
    if (stats->parsed_patched > 0 || stats->raw_patched > 0) {
        return stats->raw_patched;
    }
    if (stats->patched > 0 && stats->raw_matched > 0 && stats->parsed_matched == 0) {
        return stats->patched;
    }
    return 0;
}

bool retail_finish_single_copy(tracked_proc_t *p, bool *out_broadcast) {
    if (out_broadcast) *out_broadcast = false;
    if (!p) return false;
    p->retail_done = true;
    if (p->retail_write_failed) {
        p->retail_confirmed = false;
        p->retail_coverage = RV_COV_CONFLICT;
        p->retail_stability = RV_STAB_INVALIDATED;
        return false;
    }
    if (p->retail_patched && p->retail_single_verified) {
        p->retail_confirmed = true;
        p->retail_unverified = false;
        p->retail_coverage = RV_COV_COMPLETE;
        p->retail_stability = RV_STAB_CONFIRMED;
    } else {
        p->retail_confirmed = false;
        p->retail_unverified = true;
        p->retail_coverage = p->retail_patched ? RV_COV_PARTIAL : RV_COV_UNKNOWN;
        p->retail_stability = RV_STAB_PENDING;
    }
    if (out_broadcast) *out_broadcast = true;
    return p->retail_confirmed;
}

retail_evt_t retail_apply_scan_result(
    tracked_proc_t *p,
    retail_plan_t plan,
    const cnwow_retail_scan_t *stats,
    uint64_t done_ms,
    bool *out_broadcast
) {
    if (out_broadcast) *out_broadcast = false;
    if (!p || !stats) return RETAIL_EVT_NONE;

    p->last_retail_scan_end_ms = done_ms;
    if (plan == RETAIL_PLAN_SCAN_NEAR_T2) {
        p->last_retail_near_scan_end_ms = done_ms;
    } else if (plan == RETAIL_PLAN_SCAN_INITIAL) {
        p->last_retail_full_scan_ms = done_ms;
    }
    bool was_raw_seen = p->retail_raw_seen;
    if (stats->raw_matched > 0) {
        p->retail_raw_seen = true;
    }
    merge_retail_t2_addrs(p, stats, done_ms);

    int parsed_writes = retail_stats_parsed_patched(stats);
    int raw_writes = retail_stats_raw_patched(stats);

    uint64_t since_first = (p->retail_first_parsed_ms > 0 && done_ms >= p->retail_first_parsed_ms)
                               ? (done_ms - p->retail_first_parsed_ms)
                               : 0;

    if (stats->parsed_write_failed > 0) {
        bool was_wf = p->retail_write_failed;
        p->retail_write_failed = true;
        p->retail_confirmed = false;
        p->retail_single_verified = false;
        if (plan == RETAIL_PLAN_SCAN_CONFIRM ||
            (p->retail_patched && since_first >= RETAIL_COMPLETION_LIMIT_MS)) {
            p->retail_done = true;
        }
        if (!was_wf || plan == RETAIL_PLAN_SCAN_CONFIRM) {
            if (out_broadcast) *out_broadcast = true;
            return RETAIL_EVT_WRITE_FAILED;
        }
        return RETAIL_EVT_NONE;
    }

    if (plan == RETAIL_PLAN_SCAN_CONFIRM) {
        if (stats->parsed_matched > p->retail_parsed_peak) {
            p->retail_parsed_peak = stats->parsed_matched;
        }
        bool missing_copies = (stats->parsed_matched == 0 || stats->parsed_matched < p->retail_parsed_peak);
        bool still_writing = (parsed_writes > 0);
        if (missing_copies || still_writing) {
            p->retail_confirmed = false;
            p->retail_coverage = (stats->parsed_matched > 0) ? RV_COV_PARTIAL : RV_COV_UNKNOWN;
            p->retail_stability = still_writing ? RV_STAB_INVALIDATED : RV_STAB_PENDING;
            if (since_first < RETAIL_COMPLETION_LIMIT_MS) {
                if (p->retail_write_failed && !missing_copies) {
                    p->retail_write_failed = false;
                    if (out_broadcast) *out_broadcast = true;
                }
                p->parsed_confirm_at_ms = done_ms + RETAIL_CONFIRM_DELAY_MS;
                return still_writing ? RETAIL_EVT_CONFIRM_REARMED : RETAIL_EVT_NONE;
            }
            p->retail_unverified = true;
            p->retail_done = true;
            if (out_broadcast) *out_broadcast = true;
            return RETAIL_EVT_CONFIRM_UNVERIFIED;
        }

        /* All previously observed parsed tables (>= retail_parsed_peak) are present and clean (parsed_writes == 0). */
        p->retail_write_failed = false;
        p->retail_unverified = false;
        p->retail_confirmed = true;
        p->retail_done = true;
        p->retail_coverage = RV_COV_COMPLETE;
        p->retail_stability = RV_STAB_CONFIRMED;
        if (out_broadcast) *out_broadcast = true;
        return RETAIL_EVT_CONFIRM_DONE;
    }

    if (stats->parsed_matched > 0) {
        bool was_patched = p->retail_patched;
        bool was_wf = p->retail_write_failed;
        p->retail_patched = true;
        p->retail_write_failed = false;
        p->retail_confirmed = false;
        if (p->retail_first_parsed_ms == 0) p->retail_first_parsed_ms = done_ms;
        if (stats->parsed_matched > p->retail_parsed_peak) {
            p->retail_parsed_peak = stats->parsed_matched;
        }
        p->retail_coverage = (p->retail_parsed_peak >= RETAIL_EXPECTED_PARSED) ? RV_COV_COMPLETE : RV_COV_PARTIAL;
        if (parsed_writes > 0) {
            p->retail_last_write_ms = done_ms;
            p->retail_single_verified = false;
            p->retail_stability = was_patched ? RV_STAB_INVALIDATED : RV_STAB_PENDING;
        } else if (was_patched && stats->parsed_matched >= p->retail_parsed_peak) {
            uint64_t stable_since = p->retail_last_write_ms ? p->retail_last_write_ms : p->retail_first_parsed_ms;
            if (stable_since > 0 && done_ms >= stable_since &&
                (done_ms - stable_since) >= RETAIL_CONFIRM_DELAY_MS) {
                p->retail_single_verified = true;
                p->retail_stability = RV_STAB_CONFIRMED;
            } else {
                p->retail_stability = RV_STAB_PENDING;
            }
        } else {
            p->retail_single_verified = false;
            p->retail_stability = RV_STAB_PENDING;
        }
        if (p->retail_parsed_peak >= RETAIL_EXPECTED_PARSED) {
            p->parsed_confirm_at_ms = done_ms + RETAIL_CONFIRM_DELAY_MS;
        }
        if (!was_patched) {
            if (out_broadcast) *out_broadcast = true;
            return RETAIL_EVT_FIRST_PARSED;
        }
        if (was_wf && out_broadcast) *out_broadcast = true;
        return (parsed_writes > 0) ? RETAIL_EVT_EXTRA_PARSED : RETAIL_EVT_NONE;
    }

    /* Do not clear an already-verified 1-copy proof if the login table is later unloaded on entering world;
     * any actual overwrite (parsed_writes > 0) or write failure resets retail_single_verified above. */
    if (!p->retail_patched && stats->raw_matched > 0 && (!was_raw_seen || raw_writes > 0)) {
        return RETAIL_EVT_RAW_ONLY;
    }
    return RETAIL_EVT_NONE;
}

bool retail_proc_eligible_locked(const tracked_proc_t *p) {
    return (p &&
            p->flavor == CNWOW_FLAVOR_RETAIL &&
            p->bin_id_state == BIN_ID_VERIFIED &&
            !p->session_revoked &&
            !p->paused_launch &&
            !p->need_restart &&
            !p->calibrating &&
            !p->non_cn_skipped &&
            !p->region_perm_denied &&
            !p->region_unknown &&
            !p->retail_done &&
            !p->retail_gave_up);
}

