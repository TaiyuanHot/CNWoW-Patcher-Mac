#include "../core/mach_patcher.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <time.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/types.h>

#define HELPER_VER       "1.12.0"
#define SOCK_PATH        "/tmp/cnwow-patcher.sock"
#define PID_PATH         "/tmp/cnwow-patcher.pid"
#define CACHE_DIR        "/Library/Application Support/CN-WoW Patcher"
#define CACHE_FILE       "/Library/Application Support/CN-WoW Patcher/offsets.tsv"
#define LEGACY_CACHE_DIR "/Users/Shared/CN-WoW Patcher"
#define LEGACY_CACHE     "/Users/Shared/CN-WoW Patcher/offsets.tsv"

#define MAX_CLIENTS      8
#define MAX_PROCS        16
#define MAX_OFFSETS      64
#define PIN_WINDOW_MS    3500
#define RETAIL_SETTLE_S  15

typedef struct {
    char uuid[40];
    uint64_t uncensor_rva;
    uint64_t cvar_ptr_rva;
} offset_entry_t;

typedef struct {
    pid_t pid;
    cnwow_flavor_t flavor;
    char path[4096];
    bool pin_started;
    bool pin_done;
    bool pin_ok;
    int32_t cvar_val_after;     /* 0 = verified active, >0 = missed, -1 = unknown */
    bool calibrating;
    bool need_restart;
    bool paused_launch;         /* launched while anti-censorship was paused */
    /* Retail locale patching */
    int target_exp;
    time_t settle_until;
    bool retail_patched;
} tracked_proc_t;

static volatile sig_atomic_t g_running = 1;
static bool g_daemon_mode = false;
static pid_t g_parent_pid = 0;
static uid_t g_allowed_uid = (uid_t)-1;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_watch_cond = PTHREAD_COND_INITIALIZER;
static uint64_t g_watch_wake_seq = 0;
static int g_clients[MAX_CLIENTS];
static int g_client_count = 0;

static offset_entry_t g_offsets[MAX_OFFSETS];
static int g_offset_count = 0;

static tracked_proc_t g_procs[MAX_PROCS];
static int g_proc_count = 0;

static bool g_bnet_running = false;
static bool g_uncensor_enabled = true;
static bool g_fast_gear = false;
static time_t g_wake_until = 0;

static bool g_chaos_on = false;
static int g_chaos_fixed = 0;   /* 0 = random, 1..12 = fixed version */
static int g_last_exp = 11;

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void broadcast_line_locked(const char *line) {
    size_t len = strlen(line);
    int w = 0;
    for (int i = 0; i < g_client_count; i++) {
        int fd = g_clients[i];
        ssize_t n = send(fd, line, len, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            g_clients[w++] = fd;
        } else if (n < 0) {
            close(fd);
        } else {
            g_clients[w++] = fd;
        }
    }
    g_client_count = w;
}

static void emit_log(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);

    char line[600];
    snprintf(line, sizeof(line), "LOG\t[%02d:%02d:%02d] %s\n",
             lt.tm_hour, lt.tm_min, lt.tm_sec, msg);

    pthread_mutex_lock(&g_lock);
    broadcast_line_locked(line);
    pthread_mutex_unlock(&g_lock);
}

static void build_state_line_locked(char *buf, size_t cap) {
    bool has_game = (g_proc_count > 0);
    bool has_forever = false;
    bool has_retail = false;
    bool has_classic = false;
    const char *uncensor_state = "idle";

    bool any_active = false;
    bool any_pinning = false;
    bool any_calibrating = false;
    bool any_need_restart = false;
    bool any_failed = false;
    bool any_paused = false;

    for (int i = 0; i < g_proc_count; i++) {
        if (g_procs[i].flavor == CNWOW_FLAVOR_FOREVER) has_forever = true;
        if (g_procs[i].flavor == CNWOW_FLAVOR_RETAIL)  has_retail  = true;
        if (g_procs[i].flavor == CNWOW_FLAVOR_CLASSIC) has_classic = true;
        if (g_procs[i].paused_launch) any_paused = true;
        else if (g_procs[i].calibrating) any_calibrating = true;
        else if (g_procs[i].need_restart) any_need_restart = true;
        else if (g_procs[i].pin_done) {
            if (g_procs[i].pin_ok && (g_procs[i].cvar_val_after == 0 || g_procs[i].cvar_val_after < 0))
                any_active = true;
            else
                any_failed = true;
        } else if (g_procs[i].pin_started) {
            any_pinning = true;
        }
    }

    if (!g_uncensor_enabled && !has_game) uncensor_state = "paused";
    else if (any_calibrating) uncensor_state = "calibrating";
    else if (any_pinning) uncensor_state = "pinning";
    else if (any_active) uncensor_state = "active";
    else if (any_paused) uncensor_state = "paused";
    else if (any_need_restart) uncensor_state = "need_restart";
    else if (any_failed) uncensor_state = "failed";

    int sip_ok = (cnwow_check_sip_debug_allowed() == 0) ? 1 : 0;

    snprintf(buf, cap,
             "STATE\tsip=%d\tbnet=%d\tgame=%d\tforever=%d\tretail=%d\tclassic=%d\tprocs=%d\tuncensor=%s\texp=%d\tchaos=%d\tfixed=%d\tenabled=%d\tgear=%s\n",
             sip_ok, g_bnet_running ? 1 : 0, has_game ? 1 : 0,
             has_forever ? 1 : 0, has_retail ? 1 : 0, has_classic ? 1 : 0, g_proc_count,
             uncensor_state, g_last_exp, g_chaos_on ? 1 : 0, g_chaos_fixed,
             g_uncensor_enabled ? 1 : 0, g_fast_gear ? "fast" : "idle");
}

static void broadcast_state(void) {
    char line[512];
    pthread_mutex_lock(&g_lock);
    build_state_line_locked(line, sizeof(line));
    broadcast_line_locked(line);
    pthread_mutex_unlock(&g_lock);
}

/* ---- Offset cache (UUID -> uncensor_rva, cvar_ptr_rva) in root-owned /Library/Application Support ---- */
static void add_offset_locked(const char *uuid, uint64_t uncensor_rva, uint64_t cvar_ptr_rva) {
    for (int i = 0; i < g_offset_count; i++) {
        if (strcmp(g_offsets[i].uuid, uuid) == 0) {
            g_offsets[i].uncensor_rva = uncensor_rva;
            g_offsets[i].cvar_ptr_rva = cvar_ptr_rva;
            return;
        }
    }
    if (g_offset_count < MAX_OFFSETS) {
        snprintf(g_offsets[g_offset_count].uuid, sizeof(g_offsets[0].uuid), "%s", uuid);
        g_offsets[g_offset_count].uncensor_rva = uncensor_rva;
        g_offsets[g_offset_count].cvar_ptr_rva = cvar_ptr_rva;
        g_offset_count++;
    }
}

static bool lookup_offset_locked(const char *uuid, uint64_t *out_rva, uint64_t *out_cvar_ptr) {
    for (int i = 0; i < g_offset_count; i++) {
        if (strcmp(g_offsets[i].uuid, uuid) == 0) {
            *out_rva = g_offsets[i].uncensor_rva;
            *out_cvar_ptr = g_offsets[i].cvar_ptr_rva;
            return true;
        }
    }
    return false;
}

static void save_offsets_locked(void) {
    mkdir(CACHE_DIR, 0755);
    chown(CACHE_DIR, 0, 0);
    chmod(CACHE_DIR, 0755);

    FILE *fp = fopen(CACHE_FILE, "w");
    if (!fp) return;
    for (int i = 0; i < g_offset_count; i++) {
        fprintf(fp, "%s\t0x%llX\t0x%llX\n",
                g_offsets[i].uuid,
                (unsigned long long)g_offsets[i].uncensor_rva,
                (unsigned long long)g_offsets[i].cvar_ptr_rva);
    }
    fclose(fp);
    chown(CACHE_FILE, 0, 0);
    chmod(CACHE_FILE, 0644);
}

static void load_offsets_from_file_locked(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char uuid[40] = {0};
        unsigned long long rva = 0, cptr = 0;
        if (sscanf(line, "%39s\t%llx\t%llx", uuid, &rva, &cptr) >= 2 && rva > 0) {
            add_offset_locked(uuid, (uint64_t)rva, (uint64_t)cptr);
        }
    }
    fclose(fp);
}

static void load_offsets(void) {
    pthread_mutex_lock(&g_lock);
    /* Built-in verified entry: WoW Forever 1.60.1.71309 (arm64) */
    add_offset_locked("E95BF3DF-2B77-32EF-A9BB-E6FE867B8D70", 0x6326BD8ULL, 0x6326B20ULL);
    /* 怀旧服 MoP Classic 5.5.4.71317 (arm64)：由运行时 refdump 推导，obj=0x57DF0F0 + 0xC8 */
    add_offset_locked("863CD6B9-BFFF-3B08-B3AC-7621CD2620C8", 0x57DF1B8ULL, 0x57DF100ULL);

    /* Migrate legacy world-writable /Users/Shared cache into root-owned /Library/Application Support */
    bool had_legacy = (access(LEGACY_CACHE, R_OK) == 0);
    if (had_legacy) {
        load_offsets_from_file_locked(LEGACY_CACHE);
    }
    load_offsets_from_file_locked(CACHE_FILE);
    save_offsets_locked();
    if (had_legacy) {
        unlink(LEGACY_CACHE);
        rmdir(LEGACY_CACHE_DIR);
    }
    pthread_mutex_unlock(&g_lock);
}

static int pick_target_expansion_locked(void) {
    if (!g_chaos_on) return 11;
    if (g_chaos_fixed >= 1 && g_chaos_fixed <= 12) return g_chaos_fixed - 1;
    return (int)(arc4random_uniform(12));
}

/* ---- Per-PID Anti-Censorship Worker Thread ---- */
typedef struct {
    pid_t pid;
    cnwow_flavor_t flavor;
    char path[4096];
} worker_arg_t;

static void *uncensor_worker(void *arg) {
    worker_arg_t *wa = (worker_arg_t *)arg;
    pid_t pid = wa->pid;
    cnwow_flavor_t flavor = wa->flavor;
    char path[4096];
    snprintf(path, sizeof(path), "%s", wa->path);
    free(wa);

    cnwow_binary_info_t bin;
    char err[256] = {0};
    if (!cnwow_inspect_binary(path, &bin, err, sizeof(err))) {
        emit_log("PID %d 二进制解析失败: %s", pid, err);
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < g_proc_count; i++) {
            if (g_procs[i].pid == pid) { g_procs[i].pin_done = true; g_procs[i].pin_ok = false; }
        }
        pthread_mutex_unlock(&g_lock);
        broadcast_state();
        return NULL;
    }

    uint64_t rva = 0, cvar_ptr_rva = 0;
    pthread_mutex_lock(&g_lock);
    bool cached = lookup_offset_locked(bin.uuid_str, &rva, &cvar_ptr_rva);
    pthread_mutex_unlock(&g_lock);

    if (!cached) {
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < g_proc_count; i++) {
            if (g_procs[i].pid == pid) g_procs[i].calibrating = true;
        }
        pthread_mutex_unlock(&g_lock);
        broadcast_state();
        emit_log("检测到新版本 [%s] (UUID %.8s…)，正在自动校准反和谐偏移…",
                 cnwow_flavor_name(flavor), bin.uuid_str);

        /* Wait for runtime __text decryption and retry up to 30s */
        bool cal_ok = false;
        cnwow_calibration_t cal;
        memset(&cal, 0, sizeof(cal));
        /* 怀旧服代码段解密较慢（8 秒时可能只解密了一部分），最多等 30 秒 */
        for (int attempt = 0; attempt < 60 && g_running; attempt++) {
            usleep(500000);
            mach_port_t task = MACH_PORT_NULL;
            if (cnwow_attach_task(pid, &task) != KERN_SUCCESS || task == MACH_PORT_NULL) continue;
            uint64_t base = 0;
            char m[32] = {0};
            if (cnwow_get_main_base(task, &base, m, sizeof(m))) {
                if (cnwow_auto_calibrate(task, base, &bin, &cal)) {
                    cal_ok = true;
                    mach_port_deallocate(mach_task_self(), task);
                    break;
                }
            }
            mach_port_deallocate(mach_task_self(), task);
        }

        pthread_mutex_lock(&g_lock);
        if (cal_ok) {
            add_offset_locked(bin.uuid_str, cal.uncensor_rva, cal.cvar_ptr_rva);
            save_offsets_locked();
            for (int i = 0; i < g_proc_count; i++) {
                if (g_procs[i].pid == pid) {
                    g_procs[i].calibrating = false;
                    g_procs[i].need_restart = true;
                }
            }
        } else {
            for (int i = 0; i < g_proc_count; i++) {
                if (g_procs[i].pid == pid) {
                    g_procs[i].calibrating = false;
                    g_procs[i].pin_done = true;
                    g_procs[i].pin_ok = false;
                }
            }
        }
        pthread_mutex_unlock(&g_lock);

        if (cal_ok) {
            emit_log("新版本校准成功! RVA=0x%llX (已自动缓存)，请重启一次游戏即可立即生效",
                     (unsigned long long)cal.uncensor_rva);
        } else {
            emit_log("新版本自动校准失败: %s", cal.error[0] ? cal.error : "未知错误");
        }
        broadcast_state();
        return NULL;
    }

    cnwow_pin_report_t rep;
    bool ok = cnwow_pin_uncensor(pid, &bin, rva, cvar_ptr_rva, PIN_WINDOW_MS, &rep);

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_proc_count; i++) {
        if (g_procs[i].pid == pid) {
            g_procs[i].pin_done = true;
            g_procs[i].pin_ok = ok;
            g_procs[i].cvar_val_after = rep.cvar_val_after;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (ok) {
        const char *mode_str = rep.used_remap ? "共享内存直写" : "内核直写";
        if (rep.cvar_val_after == 0) {
            emit_log("反和谐已生效 [%s] (PID %d, %s, 拦截=%llu次, 耗时=%llums, RVA 0x%llX, overrideArchive=0 已验证)",
                     cnwow_flavor_name(flavor), pid, mode_str,
                     (unsigned long long)rep.saw_nonzero_cnt,
                     (unsigned long long)rep.elapsed_ms,
                     (unsigned long long)rva);
        } else if (rep.cvar_val_after > 0) {
            emit_log("警告: 反和谐锁定后游戏 CVar 值仍为 %d (PID %d, %s, 拦截=%llu次, 耗时=%llums)，请重开一次",
                     rep.cvar_val_after, pid, mode_str,
                     (unsigned long long)rep.saw_nonzero_cnt,
                     (unsigned long long)rep.elapsed_ms);
        } else {
            emit_log("反和谐已锁定 [%s] (PID %d, %s, 耗时=%llums, RVA 0x%llX)",
                     cnwow_flavor_name(flavor), pid, mode_str,
                     (unsigned long long)rep.elapsed_ms,
                     (unsigned long long)rva);
        }
    } else {
        emit_log("反和谐失败 (PID %d): %s", pid, rep.error);
    }

    broadcast_state();
    return NULL;
}

/* ---- Adaptive Low-Power Process Watcher (1 sysctl per tick; 15ms active / 500ms standby) ---- */
static void *watch_thread(void *arg) {
    (void)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);

    cnwow_proc_t boot_procs[MAX_PROCS];
    bool boot_bnet = false;
    int nb = cnwow_scan_processes(boot_procs, MAX_PROCS, &boot_bnet);
    pthread_mutex_lock(&g_lock);
    g_bnet_running = boot_bnet;
    for (int i = 0; i < nb && g_proc_count < MAX_PROCS; i++) {
        tracked_proc_t *tp = &g_procs[g_proc_count++];
        memset(tp, 0, sizeof(*tp));
        tp->pid = boot_procs[i].pid;
        tp->flavor = boot_procs[i].flavor;
        snprintf(tp->path, sizeof(tp->path), "%s", boot_procs[i].path);
        tp->pin_started = true;
        tp->pin_done = false;
        tp->need_restart = true;
        tp->cvar_val_after = -1;
        tp->target_exp = pick_target_expansion_locked();
        tp->settle_until = time(NULL) + RETAIL_SETTLE_S;
    }
    pthread_mutex_unlock(&g_lock);
    if (nb > 0) {
        emit_log("检测到已有 %d 个运行中的游戏进程（反和谐需在游戏启动前开启本工具，请重启游戏）", nb);
    }

    uint64_t ms_since_heartbeat = 0;
    while (g_running) {
        if (!g_daemon_mode && g_parent_pid > 1) {
            if (kill(g_parent_pid, 0) != 0 && errno == ESRCH) {
                g_running = 0;
                break;
            }
        }

        cnwow_proc_t cur[MAX_PROCS];
        bool bnet_now = false;
        int n = cnwow_scan_processes(cur, MAX_PROCS, &bnet_now);
        time_t now_s = time(NULL);
        bool changed = false;

        pthread_mutex_lock(&g_lock);
        if (bnet_now != g_bnet_running) {
            g_bnet_running = bnet_now;
            changed = true;
        }
        bool fast = g_uncensor_enabled && (g_bnet_running || now_s < g_wake_until);
        if (fast != g_fast_gear) {
            g_fast_gear = fast;
            changed = true;
        }

        /* Prune exited PIDs */
        int w = 0;
        for (int i = 0; i < g_proc_count; i++) {
            bool alive = false;
            for (int j = 0; j < n; j++) {
                if (g_procs[i].pid == cur[j].pid) { alive = true; break; }
            }
            if (alive) {
                if (w != i) g_procs[w] = g_procs[i];
                w++;
            } else {
                changed = true;
            }
        }
        g_proc_count = w;

        /* Detect newly launched WoW PIDs */
        for (int i = 0; i < n; i++) {
            bool known = false;
            for (int j = 0; j < g_proc_count; j++) {
                if (g_procs[j].pid == cur[i].pid) { known = true; break; }
            }
            if (!known && g_proc_count < MAX_PROCS) {
                tracked_proc_t *tp = &g_procs[g_proc_count++];
                memset(tp, 0, sizeof(*tp));
                tp->pid = cur[i].pid;
                tp->flavor = cur[i].flavor;
                snprintf(tp->path, sizeof(tp->path), "%s", cur[i].path);
                tp->cvar_val_after = -1;
                tp->target_exp = pick_target_expansion_locked();
                tp->settle_until = now_s + RETAIL_SETTLE_S;
                if (tp->flavor == CNWOW_FLAVOR_RETAIL) g_last_exp = tp->target_exp;
                changed = true;

                if (!g_uncensor_enabled) {
                    tp->paused_launch = true;
                } else {
                    tp->pin_started = true;
                    worker_arg_t *wa = (worker_arg_t *)malloc(sizeof(worker_arg_t));
                    if (wa) {
                        wa->pid = cur[i].pid;
                        wa->flavor = cur[i].flavor;
                        snprintf(wa->path, sizeof(wa->path), "%s", cur[i].path);
                        pthread_t th;
                        if (pthread_create(&th, NULL, uncensor_worker, wa) == 0) {
                            pthread_detach(th);
                        } else {
                            free(wa);
                        }
                    }
                }
            }
        }
        bool is_fast = g_fast_gear;
        uint64_t seq_before_sleep = g_watch_wake_seq;
        pthread_mutex_unlock(&g_lock);

        uint32_t sleep_ms = is_fast ? 15u : 500u;
        if (changed) {
            broadcast_state();
            ms_since_heartbeat = 0;
        } else {
            ms_since_heartbeat += sleep_ms;
            if (ms_since_heartbeat >= 1000ULL) {
                broadcast_state();
                ms_since_heartbeat = 0;
            }
        }

        /* Condition-variable sleep: wakes in <0.1ms on WAKE / ENABLED / QUIT instead of waiting out 500ms */
        struct timespec rel;
        rel.tv_sec  = (time_t)(sleep_ms / 1000u);
        rel.tv_nsec = (long)(sleep_ms % 1000u) * 1000000L;
        pthread_mutex_lock(&g_lock);
        if (g_running && g_watch_wake_seq == seq_before_sleep) {
            pthread_cond_timedwait_relative_np(&g_watch_cond, &g_lock, &rel);
        }
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

/* ---- Retail (_retail_) Loading Screen Patcher Thread ---- */
static void *retail_thread(void *arg) {
    (void)arg;
    while (g_running) {
        pid_t todo_pid[MAX_PROCS];
        int todo_target[MAX_PROCS];
        int ntodo = 0;
        time_t now = time(NULL);

        pthread_mutex_lock(&g_lock);
        if (g_uncensor_enabled) {
            for (int i = 0; i < g_proc_count; i++) {
                if (g_procs[i].flavor != CNWOW_FLAVOR_RETAIL || g_procs[i].paused_launch) continue;
                if (!g_procs[i].retail_patched || now < g_procs[i].settle_until) {
                    todo_pid[ntodo] = g_procs[i].pid;
                    todo_target[ntodo] = g_procs[i].target_exp;
                    ntodo++;
                }
            }
        }
        pthread_mutex_unlock(&g_lock);

        for (int i = 0; i < ntodo && g_running; i++) {
            int patched = cnwow_patch_retail_locale(todo_pid[i], todo_target[i]);
            if (patched > 0) {
                bool first_time = false;
                pthread_mutex_lock(&g_lock);
                for (int j = 0; j < g_proc_count; j++) {
                    if (g_procs[j].pid == todo_pid[i]) {
                        if (!g_procs[j].retail_patched) first_time = true;
                        g_procs[j].retail_patched = true;
                        g_last_exp = todo_target[i];
                    }
                }
                pthread_mutex_unlock(&g_lock);
                emit_log("正式服载入界面 (PID %d): 已修改 %d 处 → %d.0",
                         todo_pid[i], patched, todo_target[i] + 1);
                if (first_time) {
                    if (todo_target[i] == 6) emit_log("你中奖了！扎昆守护着你！");
                    else if (todo_target[i] == 2) emit_log("龙飞走了，堡垒化了…");
                    else if (todo_target[i] == 1) emit_log("光源远征了…");
                }
                broadcast_state();
            }
        }
        usleep(500000);
    }
    return NULL;
}

static void handle_client_cmd(int fd, const char *line) {
    if (strncmp(line, "MODE\t", 5) == 0) {
        int ch = 0, fx = 0;
        if (sscanf(line + 5, "%d\t%d", &ch, &fx) == 2) {
            pthread_mutex_lock(&g_lock);
            g_chaos_on = (ch != 0);
            g_chaos_fixed = fx;
            pthread_mutex_unlock(&g_lock);
            broadcast_state();
        }
    } else if (strncmp(line, "ENABLED\t", 8) == 0) {
        int en = 1;
        if (sscanf(line + 8, "%d", &en) == 1) {
            bool next = (en != 0);
            bool changed = false;
            pthread_mutex_lock(&g_lock);
            if (g_uncensor_enabled != next) {
                g_uncensor_enabled = next;
                changed = true;
                g_watch_wake_seq++;
                pthread_cond_broadcast(&g_watch_cond);
            }
            pthread_mutex_unlock(&g_lock);
            if (changed) {
                emit_log(next ? "反和谐已启用（后续新启动的游戏将自动生效）"
                              : "反和谐已暂停（后续新启动的游戏将保持原版，不会介入）");
                broadcast_state();
            }
        }
    } else if (strncmp(line, "WAKE", 4) == 0) {
        pthread_mutex_lock(&g_lock);
        g_wake_until = time(NULL) + 15;
        g_fast_gear = g_uncensor_enabled;
        g_watch_wake_seq++;
        pthread_cond_broadcast(&g_watch_cond);
        pthread_mutex_unlock(&g_lock);
        broadcast_state();
    } else if (strncmp(line, "PING", 4) == 0) {
        char st[512];
        pthread_mutex_lock(&g_lock);
        build_state_line_locked(st, sizeof(st));
        send(fd, st, strlen(st), 0);
        pthread_mutex_unlock(&g_lock);
    } else if (strncmp(line, "QUIT", 4) == 0) {
        if (!g_daemon_mode) {
            g_running = 0;
            pthread_mutex_lock(&g_lock);
            g_watch_wake_seq++;
            pthread_cond_broadcast(&g_watch_cond);
            pthread_mutex_unlock(&g_lock);
        }
    }
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--daemon") == 0) {
            g_daemon_mode = true;
        } else if (strcmp(argv[i], "--parent-pid") == 0 && i + 1 < argc) {
            g_parent_pid = (pid_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--uid") == 0 && i + 1 < argc) {
            g_allowed_uid = (uid_t)strtoul(argv[++i], NULL, 10);
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    if (geteuid() != 0) {
        fprintf(stderr, "cnwow-helper must run as root\n");
        return 1;
    }

    /* Enforce single instance: cleanly stop any previous cnwow-helper */
    {
        FILE *pf = fopen(PID_PATH, "r");
        if (pf) {
            int old_pid = 0;
            if (fscanf(pf, "%d", &old_pid) == 1 && old_pid > 1 && old_pid != (int)getpid()) {
                kill((pid_t)old_pid, SIGTERM);
                for (int w = 0; w < 20; w++) {
                    if (kill((pid_t)old_pid, 0) != 0 && errno == ESRCH) break;
                    usleep(25000);
                }
            }
            fclose(pf);
        }
        pf = fopen(PID_PATH, "w");
        if (pf) {
            fprintf(pf, "%d\n", (int)getpid());
            fclose(pf);
            chmod(PID_PATH, 0644);
        }
    }

    load_offsets();

    unlink(SOCK_PATH);
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) {
        perror("socket");
        return 1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", SOCK_PATH);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("bind");
        close(srv);
        return 1;
    }
    chmod(SOCK_PATH, 0666);
    if (listen(srv, 8) != 0) {
        perror("listen");
        close(srv);
        unlink(SOCK_PATH);
        return 1;
    }
    fcntl(srv, F_SETFL, O_NONBLOCK);

    pthread_t th_watch, th_retail;
    pthread_create(&th_watch, NULL, watch_thread, NULL);
    pthread_create(&th_retail, NULL, retail_thread, NULL);

    while (g_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(srv, &rfds);
        int maxfd = srv;

        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < g_client_count; i++) {
            FD_SET(g_clients[i], &rfds);
            if (g_clients[i] > maxfd) maxfd = g_clients[i];
        }
        pthread_mutex_unlock(&g_lock);

        struct timeval tv = { 0, 200000 };
        int r = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (r <= 0) continue;

        if (FD_ISSET(srv, &rfds)) {
            int cfd = accept(srv, NULL, NULL);
            if (cfd >= 0) {
                bool permit = false;
                uid_t euid = (uid_t)-1;
                gid_t egid = (gid_t)-1;
                if (getpeereid(cfd, &euid, &egid) == 0) {
                    if (g_allowed_uid != (uid_t)-1) {
                        permit = (euid == g_allowed_uid || euid == 0);
                    } else {
                        /* Daemon mode: allow root or standard macOS interactive user accounts (UID >= 500) */
                        permit = (euid == 0 || euid >= 500);
                    }
                }
                if (!permit) {
                    close(cfd);
                } else {
                    fcntl(cfd, F_SETFL, O_NONBLOCK);
                    char ready[160], st[512];
                    int sip_ok = (cnwow_check_sip_debug_allowed() == 0) ? 1 : 0;
                    pthread_mutex_lock(&g_lock);
                    snprintf(ready, sizeof(ready), "READY\t%d\t%d\t%d\t%s\t%d\n",
                             (int)getpid(), sip_ok, g_daemon_mode ? 1 : 0, HELPER_VER,
                             g_uncensor_enabled ? 1 : 0);
                    if (g_client_count < MAX_CLIENTS) {
                        int nosig = 1;
                        setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
                        g_clients[g_client_count++] = cfd;
                        send(cfd, ready, strlen(ready), 0);
                        build_state_line_locked(st, sizeof(st));
                        send(cfd, st, strlen(st), 0);
                    } else {
                        close(cfd);
                    }
                    pthread_mutex_unlock(&g_lock);
                }
            }
        }

        int cur_fds[MAX_CLIENTS];
        int ncur = 0;
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < g_client_count; i++) cur_fds[ncur++] = g_clients[i];
        pthread_mutex_unlock(&g_lock);

        for (int i = 0; i < ncur; i++) {
            int fd = cur_fds[i];
            if (!FD_ISSET(fd, &rfds)) continue;
            char buf[512];
            ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
            if (n <= 0) {
                pthread_mutex_lock(&g_lock);
                int w = 0;
                for (int k = 0; k < g_client_count; k++) {
                    if (g_clients[k] != fd) g_clients[w++] = g_clients[k];
                }
                g_client_count = w;
                pthread_mutex_unlock(&g_lock);
                close(fd);
            } else {
                buf[n] = '\0';
                char *saveptr = NULL;
                for (char *tok = strtok_r(buf, "\n", &saveptr); tok; tok = strtok_r(NULL, "\n", &saveptr)) {
                    handle_client_cmd(fd, tok);
                }
            }
        }
    }

    pthread_mutex_lock(&g_lock);
    g_watch_wake_seq++;
    pthread_cond_broadcast(&g_watch_cond);
    pthread_mutex_unlock(&g_lock);

    pthread_join(th_watch, NULL);
    pthread_join(th_retail, NULL);

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_client_count; i++) close(g_clients[i]);
    g_client_count = 0;
    pthread_mutex_unlock(&g_lock);

    close(srv);
    /* 只在 PID 文件仍是自己时才清理 socket / PID 文件：
     * 被新实例（如刚安装的免密后台服务）SIGTERM 时，旧实例退出得比新实例 bind 晚，
     * 无条件 unlink 会删掉新实例的 socket，导致 App 永远连不上、每次都要输密码。 */
    bool still_owner = false;
    FILE *pf = fopen(PID_PATH, "r");
    if (pf) {
        int cur = 0;
        if (fscanf(pf, "%d", &cur) == 1 && cur == (int)getpid()) still_owner = true;
        fclose(pf);
    }
    if (still_owner) {
        unlink(SOCK_PATH);
        unlink(PID_PATH);
    }
    return 0;
}
