#include "helper_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <pthread/qos.h>

cnwow_region_t classify_region(const char *exec_path, char *out_portal, size_t cap) {
    if (out_portal && cap > 0) out_portal[0] = '\0';
    char portal[64] = {0};
    cnwow_wtf_status_t st = cnwow_read_wtf_value_ex(exec_path, "portal", portal, sizeof(portal));
    if (st == CNWOW_WTF_PERM_DENIED) {
        return REGION_PERM_DENIED;
    }
    if (st != CNWOW_WTF_OK || portal[0] == '\0') {
        return REGION_UNKNOWN;
    }
    if (out_portal && cap > 0) snprintf(out_portal, cap, "%s", portal);
    return (strcasecmp(portal, "CN") == 0) ? REGION_CN : REGION_NON_CN;
}

void emit_perm_denied_log(pid_t pid, cnwow_flavor_t flavor) {
    emit_log("PID %d [%s]: 读取 Config.wtf 被 macOS 权限拦截（外置硬盘或受保护目录），请在「系统设置 → 隐私与安全性 → 完全磁盘访问权限」中勾选 com.cnwow.patcher.helper 后重启游戏",
             pid, cnwow_flavor_name(flavor));
}


static int real_watch_scan_processes(cnwow_proc_t *out, int max_count, bool *out_bnet_running) {
    return cnwow_scan_processes_ex(out, max_count, out_bnet_running, false, 0, true);
}

static const watch_ops_t k_real_watch_ops = {
    .scan_processes     = real_watch_scan_processes,
    .classify_region_fn = classify_region,
    .spawn_worker       = real_spawn_uncensor_worker,
};

static void init_boot_tracked_proc(
    tracked_proc_t *tp,
    const cnwow_proc_t *proc,
    bool supported,
    cnwow_region_t reg,
    uint64_t boot_ms,
    uint64_t boot_us,
    int *need_restart_cnt
) {
    uint64_t keep_id = tp->instance_id;
    memset(tp, 0, sizeof(*tp));
    tp->pid = proc->pid;
    tp->start_time_us = proc->start_time_us;
    tp->instance_id = keep_id ? keep_id : alloc_instance_id_locked();
    tp->session_gen = 1;
    tp->launch_epoch_s = (proc->start_time_us > 0)
                             ? (time_t)(proc->start_time_us / 1000000ULL)
                             : (time_t)(boot_us / 1000000ULL);
    tp->flavor = proc->flavor;
    snprintf(tp->path, sizeof(tp->path), "%s", proc->path);
    tp->cvar_val_after = -1;
    if (proc->path_unknown) {
        tp->path_unknown_boot = true;
        tp->unsupported_flavor_skipped = true;
        tp->retail_done = true;
        return;
    }
    if (!supported) {
        tp->unsupported_flavor_skipped = true;
        tp->retail_done = true;
        return;
    }
    tp->pin_started = true;
    tp->pin_done = false;
    tp->non_cn_skipped = (reg == REGION_NON_CN);
    tp->region_perm_denied = (reg == REGION_PERM_DENIED);
    tp->region_unknown = (reg == REGION_UNKNOWN);
    tp->need_restart   = (reg == REGION_CN);
    if (tp->need_restart) {
        tp->restart_reason = RESTART_REASON_ALREADY_RUNNING;
        tp->first_effect = FIRST_EFFECT_UNKNOWN;
        if (need_restart_cnt) (*need_restart_cnt)++;
    }
    uint64_t age_ms = (proc->start_time_us > 0 && boot_us > proc->start_time_us)
                          ? ((boot_us - proc->start_time_us) / 1000ULL)
                          : 0;
    tp->launch_ms = (age_ms < boot_ms) ? (boot_ms - age_ms) : 0;
    if (age_ms >= (uint64_t)RETAIL_ACTIVE_S * 1000ULL) {
        /* Already running past 2-min window: hands off, do not scan old game process */
        tp->retail_gave_up = true;
        tp->retail_done = true;
    }
}

/*
 * Single tick of the production process watcher:
 *  - While !baseline_established, retries on whole-snapshot failure (n < 0) WITHOUT establishing an empty baseline.
 *  - First valid snapshot (n >= 0) records pre-existing CN games as need_restart (and transient path-unknown
 *    candidates as path_unknown_boot placeholders) with ZERO worker dispatches.
 *  - After baseline, single-entry path_unknown keeps matching tracked instances alive (never pruned/re-dispatched),
 *    upgrades resolved path_unknown_boot entries in-place as pre-existing processes, and defers brand-new
 *    path_unknown candidates until their executable path can be read.
 */
void watch_step(
    watch_ctx_t *wctx,
    const watch_ops_t *ops,
    uint32_t *out_sleep_ms,
    uint64_t *out_seq_before_sleep
) {
    if (out_sleep_ms) *out_sleep_ms = 100u;
    if (out_seq_before_sleep) {
        pthread_mutex_lock(&g_lock);
        *out_seq_before_sleep = g_watch_wake_seq;
        pthread_mutex_unlock(&g_lock);
    }
    if (!wctx || !ops || !ops->scan_processes || !ops->classify_region_fn || !ops->spawn_worker) return;

    cnwow_proc_t cur[MAX_PROCS];
    bool bnet_now = false;
    int n = ops->scan_processes(cur, MAX_PROCS, &bnet_now);
    if (n < 0) {
        if (!wctx->scan_err_logged) {
            if (!wctx->baseline_established) {
                emit_log("警告: 启动时读取系统进程列表失败，将在下一轮重试");
            } else {
                emit_log("警告: 暂时无法读取系统进程列表，保留当前状态并继续重试");
            }
            wctx->scan_err_logged = true;
        }
        return;
    }
    wctx->scan_err_logged = false;

    if (!wctx->baseline_established) {
        uint64_t boot_ms = helper_monotonic_ms();
        uint64_t boot_us = wall_now_us();
        time_t now_s = time(NULL);

        cnwow_region_t boot_reg[MAX_PROCS];
        bool boot_supported[MAX_PROCS];
        for (int i = 0; i < n; i++) {
            if (cur[i].path_unknown) {
                boot_supported[i] = false;
                boot_reg[i] = REGION_UNKNOWN;
            } else {
                boot_supported[i] = is_supported_flavor(cur[i].flavor);
                boot_reg[i] = boot_supported[i] ? ops->classify_region_fn(cur[i].path, NULL, 0) : REGION_UNKNOWN;
            }
        }

        int boot_need_restart_cnt = 0;
        pthread_mutex_lock(&g_lock);
        g_proc_count = 0;
        g_proc_cap_exceeded = (n >= MAX_PROCS);
        g_worker_tick_seq++;
        g_watcher_last_tick_ms = helper_monotonic_ms();
        g_bnet_running = bnet_now;
        bool wake_burst = g_uncensor_enabled && (now_s < g_wake_until);
        g_fast_gear = g_uncensor_enabled && (g_bnet_running || wake_burst);
        for (int i = 0; i < n && g_proc_count < MAX_PROCS; i++) {
            tracked_proc_t *tp = &g_procs[g_proc_count++];
            init_boot_tracked_proc(tp, &cur[i], boot_supported[i], boot_reg[i],
                                   boot_ms, boot_us, &boot_need_restart_cnt);
        }
        bool is_fast = g_fast_gear;
        if (out_seq_before_sleep) *out_seq_before_sleep = g_watch_wake_seq;
        pthread_mutex_unlock(&g_lock);

        wctx->baseline_established = true;
        wctx->ms_since_heartbeat = 0;

        for (int i = 0; i < n; i++) {
            if (cur[i].path_unknown) continue;
            if (!boot_supported[i]) {
                emit_log("PID %d [%s]: 未适配客户端版本（仅支持正式服与无限服），已安全跳过",
                         cur[i].pid, cnwow_flavor_name(cur[i].flavor));
            } else if (boot_reg[i] == REGION_PERM_DENIED) {
                emit_perm_denied_log(cur[i].pid, cur[i].flavor);
            }
        }
        if (boot_need_restart_cnt > 0) {
            emit_log("检测到已有 %d 个运行中的国服游戏进程（反和谐需在游戏启动前开启本工具，请重启游戏）",
                     boot_need_restart_cnt);
        }
        broadcast_state();
        if (out_sleep_ms) *out_sleep_ms = wake_burst ? 15u : (is_fast ? 40u : 500u);
        return;
    }

    time_t now_s = time(NULL);
    bool changed = false;

    /* Step 1: Under lock, prune genuinely exited/reused PIDs, record resolved boot placeholders,
     * and collect newly launched indices (skipping transient path_unknown candidates). */
    int resolve_boot_idx[MAX_PROCS];
    int nresolve_boot = 0;
    int new_idx[MAX_PROCS];
    int nnew = 0;
    pthread_mutex_lock(&g_lock);
    if (bnet_now != g_bnet_running) {
        g_bnet_running = bnet_now;
        changed = true;
    }
    bool wake_burst = g_uncensor_enabled && (now_s < g_wake_until);
    bool fast = g_uncensor_enabled && (g_bnet_running || wake_burst);
    if (fast != g_fast_gear) {
        g_fast_gear = fast;
        changed = true;
    }

    int w = 0;
    for (int i = 0; i < g_proc_count; i++) {
        int match_j = -1;
        for (int j = 0; j < n; j++) {
            if (g_procs[i].pid == cur[j].pid &&
                g_procs[i].start_time_us == cur[j].start_time_us) {
                match_j = j;
                break;
            }
        }
        if (match_j >= 0) {
            if (g_procs[i].path_unknown_boot && !cur[match_j].path_unknown && nresolve_boot < MAX_PROCS) {
                resolve_boot_idx[nresolve_boot++] = match_j;
            }
            if (w != i) g_procs[w] = g_procs[i];
            w++;
        } else {
            if (!g_procs[i].path_unknown_boot) changed = true;
        }
    }
    g_proc_count = w;

    for (int i = 0; i < n; i++) {
        if (cur[i].path_unknown) continue;
        bool known = false;
        for (int j = 0; j < g_proc_count; j++) {
            if (g_procs[j].pid == cur[i].pid &&
                g_procs[j].start_time_us == cur[i].start_time_us) {
                known = true;
                break;
            }
        }
        if (!known && nnew < MAX_PROCS) {
            new_idx[nnew++] = i;
        }
    }
    pthread_mutex_unlock(&g_lock);

    /* Step 2: Outside lock, enforce flavor allowlist & Config.wtf portal gate for resolved boot placeholders
     * and newly launched PIDs. Fail-closed: only Retail/Forever with explicit portal="CN" are attached. */
    typedef struct {
        bool supported;
        cnwow_region_t region;
        char portal[64];
        bool spawn_failed;
    } wtf_gate_t;
    wtf_gate_t rboot_gates[MAX_PROCS];
    for (int k = 0; k < nresolve_boot; k++) {
        int i = resolve_boot_idx[k];
        memset(&rboot_gates[k], 0, sizeof(rboot_gates[k]));
        rboot_gates[k].supported = is_supported_flavor(cur[i].flavor);
        if (rboot_gates[k].supported) {
            rboot_gates[k].region = ops->classify_region_fn(cur[i].path, rboot_gates[k].portal, sizeof(rboot_gates[k].portal));
        }
    }
    wtf_gate_t gates[MAX_PROCS];
    for (int k = 0; k < nnew; k++) {
        int i = new_idx[k];
        memset(&gates[k], 0, sizeof(gates[k]));
        gates[k].supported = is_supported_flavor(cur[i].flavor);
        if (gates[k].supported) {
            gates[k].region = ops->classify_region_fn(cur[i].path, gates[k].portal, sizeof(gates[k].portal));
        }
    }

    /* Step 3: Under lock, finalize resolved boot placeholders (0 dispatches) and register/dispatch new processes */
    uint64_t now_ms = helper_monotonic_ms();
    uint64_t now_us = wall_now_us();
    int resolved_boot_need_restart_cnt = 0;
    pthread_mutex_lock(&g_lock);
    for (int k = 0; k < nresolve_boot; k++) {
        int i = resolve_boot_idx[k];
        for (int m = 0; m < g_proc_count; m++) {
            if (g_procs[m].pid == cur[i].pid &&
                g_procs[m].start_time_us == cur[i].start_time_us &&
                g_procs[m].path_unknown_boot) {
                init_boot_tracked_proc(&g_procs[m], &cur[i], rboot_gates[k].supported, rboot_gates[k].region,
                                       now_ms, now_us, &resolved_boot_need_restart_cnt);
                changed = true;
                break;
            }
        }
    }
    int dropped_new = 0;
    for (int k = 0; k < nnew; k++) {
        if (g_proc_count >= MAX_PROCS) {
            dropped_new++;
            continue;
        }
        int i = new_idx[k];
        tracked_proc_t *tp = &g_procs[g_proc_count++];
        memset(tp, 0, sizeof(*tp));
        tp->pid = cur[i].pid;
        tp->start_time_us = cur[i].start_time_us;
        tp->instance_id = alloc_instance_id_locked();
        tp->session_gen = 1;
        tp->launch_epoch_s = (cur[i].start_time_us > 0)
                                 ? (time_t)(cur[i].start_time_us / 1000000ULL)
                                 : (time_t)(now_us / 1000000ULL);
        tp->flavor = cur[i].flavor;
        snprintf(tp->path, sizeof(tp->path), "%s", cur[i].path);
        tp->cvar_val_after = -1;
        if (!gates[k].supported) {
            tp->unsupported_flavor_skipped = true;
            tp->retail_done = true;
            continue;
        }
        tp->non_cn_skipped = (gates[k].region == REGION_NON_CN);
        tp->region_perm_denied = (gates[k].region == REGION_PERM_DENIED);
        tp->region_unknown = (gates[k].region == REGION_UNKNOWN);
        tp->launch_ms = now_ms;
        tp->last_retail_scan_ms = 0;
        changed = true;

        if (gates[k].region != REGION_CN) {
            /* Non-CN or region-unknown: fail-closed, never attach or patch */
        } else if (!g_uncensor_enabled) {
            tp->paused_launch = true;
        } else {
            tp->pin_started = true;
            tp->first_effect = FIRST_EFFECT_UNKNOWN;
            if (!ops->spawn_worker(cur[i].pid, cur[i].start_time_us, cur[i].flavor, cur[i].path)) {
                revoke_tracked_session_locked(tp);
                tp->pin_done = true;
                tp->pin_ok = false;
                tp->first_effect = FIRST_EFFECT_FAILED;
                gates[k].spawn_failed = true;
            }
        }
    }
    g_proc_cap_exceeded = (n >= MAX_PROCS) || (dropped_new > 0);
    g_worker_tick_seq++;
    g_watcher_last_tick_ms = helper_monotonic_ms();
    bool is_fast = g_fast_gear;
    if (out_seq_before_sleep) *out_seq_before_sleep = g_watch_wake_seq;
    pthread_mutex_unlock(&g_lock);

    for (int k = 0; k < nresolve_boot; k++) {
        int i = resolve_boot_idx[k];
        if (!rboot_gates[k].supported) {
            emit_log("PID %d [%s]: 未适配客户端版本（仅支持正式服与无限服），已安全跳过",
                     cur[i].pid, cnwow_flavor_name(cur[i].flavor));
        } else if (rboot_gates[k].region == REGION_PERM_DENIED) {
            emit_perm_denied_log(cur[i].pid, cur[i].flavor);
        }
    }
    if (resolved_boot_need_restart_cnt > 0) {
        emit_log("检测到已有 %d 个运行中的国服游戏进程（反和谐需在游戏启动前开启本工具，请重启游戏）",
                 resolved_boot_need_restart_cnt);
    }
    for (int k = 0; k < nnew; k++) {
        int i = new_idx[k];
        if (!gates[k].supported) {
            emit_log("PID %d [%s]: 未适配客户端版本（仅支持正式服与无限服），已安全跳过",
                     cur[i].pid, cnwow_flavor_name(cur[i].flavor));
        } else if (gates[k].region == REGION_NON_CN) {
            emit_log("PID %d [%s]: 区域为 %s（非国服），已全部跳过",
                     cur[i].pid, cnwow_flavor_name(cur[i].flavor), gates[k].portal);
        } else if (gates[k].region == REGION_PERM_DENIED) {
            emit_perm_denied_log(cur[i].pid, cur[i].flavor);
        } else if (gates[k].region == REGION_UNKNOWN) {
            emit_log("PID %d [%s]: 未检测到 Config.wtf 区服配置，已安全跳过（登录一次国服后重启游戏生效）",
                     cur[i].pid, cnwow_flavor_name(cur[i].flavor));
        } else if (gates[k].spawn_failed) {
            emit_log("错误: 无法为 PID %d [%s] 启动反和谐工作线程",
                     cur[i].pid, cnwow_flavor_name(cur[i].flavor));
        }
    }

    uint32_t sleep_ms = wake_burst ? 15u : (is_fast ? 40u : 500u);
    if (changed) {
        broadcast_state();
        wctx->ms_since_heartbeat = 0;
    } else {
        wctx->ms_since_heartbeat += sleep_ms;
        if (wctx->ms_since_heartbeat >= 1000ULL) {
            broadcast_state();
            wctx->ms_since_heartbeat = 0;
        }
    }
    if (out_sleep_ms) *out_sleep_ms = sleep_ms;
}

void *watch_thread(void *arg) {
    (void)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);

    watch_ctx_t wctx;
    memset(&wctx, 0, sizeof(wctx));
    while (helper_is_running()) {
        uint32_t sleep_ms = 100u;
        uint64_t seq_before_sleep = 0;
        watch_step(&wctx, &k_real_watch_ops, &sleep_ms, &seq_before_sleep);

        struct timespec rel;
        rel.tv_sec  = (time_t)(sleep_ms / 1000u);
        rel.tv_nsec = (long)(sleep_ms % 1000u) * 1000000L;
        pthread_mutex_lock(&g_lock);
        if (helper_is_running() && (!wctx.baseline_established || g_watch_wake_seq == seq_before_sleep)) {
            pthread_cond_timedwait_relative_np(&g_watch_cond, &g_lock, &rel);
        }
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

