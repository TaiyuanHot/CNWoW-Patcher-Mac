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
        out->verdict = RV_DIFF_UNDECIDED;
    } else if (ref->same_addr_conflict || cand->same_addr_conflict || out->content_mismatch > 0) {
        out->verdict = RV_DIFF_CONTENT_CONFLICT;
    } else if (out->ref_only > 0 || out->cand_only > 0) {
        out->verdict = RV_DIFF_MISMATCH;
    } else if (ref->count == 0 && cand->count == 0) {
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
        out->allow_fallback_to_legacy = false;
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

/* ---- Pure macOS-Native Retail g_LocaleDB Direct State Machine ---- */
retail_plan_t retail_plan_next(
    const tracked_proc_t *p,
    uint64_t now_ms,
    bool *out_urgent
) {
    if (!p || p->retail_done || p->retail_gave_up) return RETAIL_PLAN_WAIT;

    uint64_t age_ms = (now_ms >= p->launch_ms) ? (now_ms - p->launch_ms) : 0ULL;

    /* Missing sidecar anchor -> one-time ~20ms on-demand g_LocaleDB self-heal */
    if (p->retail_locale_db_rva == 0ULL) {
        if (p->retail_anchor_attempted) return RETAIL_PLAN_GIVE_UP;
        if (out_urgent) *out_urgent = true;
        return RETAIL_PLAN_RESOLVE_ANCHOR;
    }

    if (!p->retail_patched) {
        if (age_ms >= (uint64_t)RETAIL_ACTIVE_S * 1000ULL) {
            return RETAIL_PLAN_GIVE_UP;
        }
        uint64_t interval_ms = (age_ms < RETAIL_FAST_WINDOW_MS)
                                   ? RETAIL_FAST_INTERVAL_MS
                                   : RETAIL_SLOW_INTERVAL_MS;
        if (age_ms < RETAIL_FAST_WINDOW_MS && out_urgent) *out_urgent = true;
        if (p->last_retail_scan_ms == 0 ||
            (now_ms >= p->last_retail_scan_ms && (now_ms - p->last_retail_scan_ms) >= interval_ms)) {
            return RETAIL_PLAN_PATCH;
        }
        return RETAIL_PLAN_WAIT;
    }

    /* Direct patch succeeded: wait +1.5s then run a single ~18us stability confirmation pass */
    if (out_urgent) *out_urgent = true;
    return (now_ms >= p->retail_confirm_at_ms) ? RETAIL_PLAN_CONFIRM : RETAIL_PLAN_WAIT;
}

retail_evt_t retail_apply_direct_result(
    tracked_proc_t *p,
    retail_plan_t plan,
    const cnwow_retail_direct_t *res,
    uint64_t done_ms,
    bool *out_broadcast
) {
    if (out_broadcast) *out_broadcast = false;
    if (!p || !res) return RETAIL_EVT_NONE;

    uint64_t since_first = (p->retail_first_match_ms > 0 && done_ms >= p->retail_first_match_ms)
                               ? (done_ms - p->retail_first_match_ms)
                               : 0ULL;

    /* Hard fail-closed on write error or R13 same-address content conflict */
    if (res->write_failed > 0 || res->conflict) {
        bool was_wf = p->retail_write_failed;
        p->retail_write_failed = true;
        p->retail_confirmed = false;
        p->retail_coverage = RV_COV_CONFLICT;
        p->retail_stability = RV_STAB_INVALIDATED;
        if (plan == RETAIL_PLAN_CONFIRM ||
            (p->retail_patched && since_first >= RETAIL_STABILITY_LIMIT_MS)) {
            p->retail_done = true;
        }
        if (!was_wf || plan == RETAIL_PLAN_CONFIRM) {
            if (out_broadcast) *out_broadcast = true;
            return RETAIL_EVT_WRITE_FAILED;
        }
        return RETAIL_EVT_NONE;
    }

    if (plan == RETAIL_PLAN_CONFIRM) {
        bool incomplete = (res->capture_gap || res->truncated);
        bool clean_stable = (!incomplete && res->matched > 0 &&
                             res->patched == 0 && res->already_target == res->matched);
        if (clean_stable) {
            p->retail_write_failed = false;
            p->retail_unverified = false;
            p->retail_confirmed = true;
            p->retail_done = true;
            p->retail_coverage = RV_COV_COMPLETE;
            p->retail_stability = RV_STAB_CONFIRMED;
            if (out_broadcast) *out_broadcast = true;
            return RETAIL_EVT_CONFIRM_DONE;
        }

        p->retail_confirmed = false;
        p->retail_coverage = incomplete ? RV_COV_UNDECIDED : (res->matched > 0 ? RV_COV_COMPLETE : RV_COV_UNKNOWN);
        p->retail_stability = (res->patched > 0) ? RV_STAB_INVALIDATED : RV_STAB_PENDING;
        if (since_first < RETAIL_STABILITY_LIMIT_MS) {
            p->retail_confirm_at_ms = done_ms + RETAIL_CONFIRM_DELAY_MS;
            return (res->patched > 0) ? RETAIL_EVT_CONFIRM_REARMED : RETAIL_EVT_NONE;
        }
        p->retail_unverified = true;
        p->retail_done = true;
        if (out_broadcast) *out_broadcast = true;
        return RETAIL_EVT_CONFIRM_UNVERIFIED;
    }

    /* RETAIL_PLAN_PATCH */
    if (res->matched > 0 && !res->capture_gap) {
        bool was_patched = p->retail_patched;
        p->retail_patched = true;
        p->retail_write_failed = false;
        p->retail_confirmed = false;
        if (p->retail_first_match_ms == 0) p->retail_first_match_ms = done_ms;
        p->retail_confirm_at_ms = done_ms + RETAIL_CONFIRM_DELAY_MS;
        p->retail_coverage = res->truncated ? RV_COV_UNDECIDED : RV_COV_COMPLETE;
        p->retail_stability = RV_STAB_PENDING;
        if (!was_patched) {
            if (out_broadcast) *out_broadcast = true;
            return RETAIL_EVT_PATCHED;
        }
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
