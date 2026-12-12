#include "helper_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <sys/socket.h>

client_slot_t g_clients[MAX_CLIENTS] = {{0}};
int g_client_count = 0;

char g_log_ring[LOG_RING_CAP][LOG_ENTRY_CAP] = {{0}};
int g_log_ring_head = 0;
int g_log_ring_count = 0;

/* Non-blocking framed write helper: attempts immediate send when queue is empty,
 * buffers any short-write / EAGAIN remainder for main()'s select(wfds) drain. */
void queue_to_client_locked(client_slot_t *c, const char *data, size_t len) {
    if (!c || c->dead || len == 0) return;
    const char *p = data;
    size_t rem = len;

    if (c->outlen == 0) {
        while (rem > 0) {
            ssize_t n = send(c->fd, p, rem, 0);
            if (n > 0) {
                p += (size_t)n;
                rem -= (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            } else {
                c->dead = true;
                return;
            }
        }
    }

    if (rem > 0) {
        if (c->outlen + rem > CLIENT_OUTBUF_CAP) {
            c->dead = true;
            return;
        }
        memcpy(c->outbuf + c->outlen, p, rem);
        c->outlen += rem;
    }
}

void flush_client_outbuf_locked(client_slot_t *c) {
    if (!c || c->dead || c->outlen == 0) return;
    size_t off = 0;
    while (off < c->outlen) {
        ssize_t n = send(c->fd, c->outbuf + off, c->outlen - off, 0);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            c->dead = true;
            c->outlen = 0;
            return;
        }
    }
    if (off > 0) {
        size_t left = c->outlen - off;
        if (left > 0) memmove(c->outbuf, c->outbuf + off, left);
        c->outlen = left;
    }
}

void send_line_to_fd_locked(int fd, const char *line) {
    size_t len = strlen(line);
    for (int i = 0; i < g_client_count; i++) {
        if (g_clients[i].fd == fd && !g_clients[i].dead) {
            queue_to_client_locked(&g_clients[i], line, len);
            break;
        }
    }
}

void broadcast_line_locked(const char *line) {
    size_t len = strlen(line);
    for (int i = 0; i < g_client_count; i++) {
        if (!g_clients[i].dead) {
            queue_to_client_locked(&g_clients[i], line, len);
        }
    }
}

void emit_log(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);

    char entry[LOG_ENTRY_CAP];
    snprintf(entry, sizeof(entry), "[%02d:%02d:%02d] %s",
             lt.tm_hour, lt.tm_min, lt.tm_sec, msg);

    char line[LOG_ENTRY_CAP + 8];
    snprintf(line, sizeof(line), "LOG\t%s\n", entry);

    pthread_mutex_lock(&g_lock);
    snprintf(g_log_ring[g_log_ring_head], LOG_ENTRY_CAP, "%s", entry);
    g_log_ring_head = (g_log_ring_head + 1) % LOG_RING_CAP;
    if (g_log_ring_count < LOG_RING_CAP) g_log_ring_count++;
    broadcast_line_locked(line);
    pthread_mutex_unlock(&g_lock);
}


bool is_supported_flavor(cnwow_flavor_t flavor) {
    return (flavor == CNWOW_FLAVOR_RETAIL || flavor == CNWOW_FLAVOR_FOREVER);
}

static void accumulate_proc_state(state_bucket_t *b, const tracked_proc_t *p) {
    if (p->unsupported_flavor_skipped) return;
    b->present = true;
    if (p->non_cn_skipped) b->any_non_cn = true;
    else if (p->region_perm_denied) b->any_perm_denied = true;
    else if (p->region_unknown) b->any_region_unknown = true;
    else if (p->paused_launch) b->any_paused = true;
    else if (p->calibrating) b->any_calibrating = true;
    else if (p->need_restart) b->any_need_restart = true;
    else if (p->pin_done) {
        if (p->pin_ok && p->cvar_val_after == 0)
            b->any_verified = true;
        else if (p->pin_ok && p->cvar_val_after < 0)
            b->any_locked = true;
        else
            b->any_failed = true;
    } else if (p->pin_started) {
        b->any_pinning = true;
    }
}

static const char *resolve_bucket_state(const state_bucket_t *b, bool is_global) {
    if (!b->present) {
        return (is_global && !g_uncensor_enabled) ? "paused" : "idle";
    }
    if (b->any_calibrating) return "calibrating";
    if (b->any_pinning) return "pinning";
    if (b->any_failed) return "failed";
    if (b->any_need_restart) return "need_restart";
    if (b->any_locked) return "locked";
    if (b->any_perm_denied) return "perm_denied";
    if (b->any_region_unknown) return "region_unknown";
    if (b->any_verified && b->any_paused) return "partial";
    if (b->any_verified) return "active";
    if (b->any_paused) return "paused";
    if (b->any_non_cn) return "non_cn";
    return "idle";
}

int encode_sip_ipc_status(int sip_rc) {
    if (sip_rc == 0) return 1;  /* allowed (debugging restrictions disabled) */
    if (sip_rc > 0)  return 0;  /* confirmed restricted (EPERM) */
    return -1;                  /* detection failed / unknown */
}

void build_state_line_locked(char *buf, size_t cap) {
    int active_proc_count = 0;
    state_bucket_t all_b, forever_b, retail_b;
    memset(&all_b, 0, sizeof(all_b));
    memset(&forever_b, 0, sizeof(forever_b));
    memset(&retail_b, 0, sizeof(retail_b));
    bool any_retail_confirmed = false;
    bool any_retail_verifying = false;
    bool any_retail_unverified = false;
    bool any_retail_scanning = false;
    bool any_retail_gave_up = false;
    bool any_retail_write_failed = false;

    for (int i = 0; i < g_proc_count; i++) {
        if (g_procs[i].unsupported_flavor_skipped) continue;
        active_proc_count++;
        accumulate_proc_state(&all_b, &g_procs[i]);
        if (g_procs[i].flavor == CNWOW_FLAVOR_FOREVER) {
            accumulate_proc_state(&forever_b, &g_procs[i]);
        } else if (g_procs[i].flavor == CNWOW_FLAVOR_RETAIL) {
            accumulate_proc_state(&retail_b, &g_procs[i]);
            if (!g_procs[i].non_cn_skipped && !g_procs[i].region_perm_denied &&
                !g_procs[i].region_unknown && !g_procs[i].paused_launch &&
                !g_procs[i].need_restart && !g_procs[i].calibrating &&
                g_procs[i].bin_id_state != BIN_ID_REJECTED &&
                !(g_procs[i].bin_id_state != BIN_ID_VERIFIED && g_procs[i].pin_done && !g_procs[i].pin_ok)) {
                if (g_procs[i].retail_write_failed) {
                    any_retail_write_failed = true;
                } else if (g_procs[i].retail_patched) {
                    if (g_procs[i].retail_unverified) any_retail_unverified = true;
                    else if (g_procs[i].retail_confirmed) any_retail_confirmed = true;
                    else any_retail_verifying = true;
                } else if (g_procs[i].retail_gave_up) {
                    any_retail_gave_up = true;
                } else {
                    any_retail_scanning = true;
                }
            }
        }
    }
    bool has_game = (active_proc_count > 0);
    bool any_retail_touched = (any_retail_confirmed || any_retail_verifying || any_retail_unverified);

    const char *uncensor_state = resolve_bucket_state(&all_b, true);
    const char *forever_state  = resolve_bucket_state(&forever_b, false);
    const char *retail_state   = resolve_bucket_state(&retail_b, false);

    /* rpatch: 0=scanning, 1=confirmed_stable, 2=gave_up, 3=write_failed, 4=partial, 5=confirm_unverified, 6=written_verifying */
    int rpatch = 0;
    if (any_retail_write_failed) rpatch = 3;
    else if (any_retail_touched && (any_retail_gave_up || any_retail_scanning)) rpatch = 4;
    else if (any_retail_unverified) rpatch = 5;
    else if (any_retail_verifying) rpatch = 6;
    else if (any_retail_confirmed) rpatch = 1;
    else if (any_retail_gave_up) rpatch = 2;

    int sip_ipc = encode_sip_ipc_status(cnwow_check_sip_debug_allowed());

    snprintf(buf, cap,
             "STATE\tsip=%d\tbnet=%d\tgame=%d\tforever=%d\tretail=%d\tprocs=%d\tuncensor=%s\tfstate=%s\trstate=%s\tenabled=%d\tgear=%s\trpatch=%d\tperm=%d\n",
             sip_ipc, g_bnet_running ? 1 : 0, has_game ? 1 : 0,
             forever_b.present ? 1 : 0, retail_b.present ? 1 : 0, active_proc_count,
             uncensor_state, forever_state, retail_state,
             g_uncensor_enabled ? 1 : 0, g_fast_gear ? "fast" : "idle", rpatch,
             all_b.any_perm_denied ? 1 : 0);
}

void broadcast_state(void) {
    char line[512];
    pthread_mutex_lock(&g_lock);
    build_state_line_locked(line, sizeof(line));
    broadcast_line_locked(line);
    pthread_mutex_unlock(&g_lock);
}


void handle_client_cmd(int fd, const char *line) {
    if (strcmp(line, "ENABLED\t0") == 0 || strcmp(line, "ENABLED\t1") == 0) {
        bool next = (line[8] == '1');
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
    } else if (strcmp(line, "WAKE") == 0) {
        pthread_mutex_lock(&g_lock);
        g_wake_until = time(NULL) + 15;
        g_fast_gear = g_uncensor_enabled;
        g_watch_wake_seq++;
        pthread_cond_broadcast(&g_watch_cond);
        pthread_mutex_unlock(&g_lock);
        broadcast_state();
    } else if (strcmp(line, "PING") == 0 || strcmp(line, "STATUS") == 0) {
        char st[512];
        pthread_mutex_lock(&g_lock);
        build_state_line_locked(st, sizeof(st));
        send_line_to_fd_locked(fd, st);
        pthread_mutex_unlock(&g_lock);
    }
}


/*
 * Stateful per-connection line framer (#14):
 *  - Handles partial commands split across recv() calls without executing incomplete fragments.
 *  - Delivers multiple coalesced lines in order.
 *  - Drops overlong unterminated lines (> CLIENT_INBUF_CAP-1) cleanly until the next '\n'.
 *  - On EOF (eof == true), flushes any remaining valid non-empty trailing line.
 */
int extract_client_lines(client_slot_t *c, const char *chunk, size_t n, bool eof,
                                char out_lines[][CLIENT_INBUF_CAP], int max_lines,
                                size_t *out_consumed) {
    int count = 0;
    size_t i = 0;
    for (; i < n; i++) {
        if (count >= max_lines) break;
        char ch = chunk[i];
        if (c->in_discard) {
            if (ch == '\n') c->in_discard = false;
            continue;
        }
        if (ch == '\n') {
            while (c->inlen > 0 && c->inbuf[c->inlen - 1] == '\r') c->inlen--;
            if (c->inlen > 0) {
                memcpy(out_lines[count], c->inbuf, c->inlen);
                out_lines[count][c->inlen] = '\0';
                count++;
            }
            c->inlen = 0;
        } else {
            if (c->inlen + 1 < CLIENT_INBUF_CAP) {
                c->inbuf[c->inlen++] = ch;
            } else {
                /* Line exceeds buffer cap without '\n': discard until next newline */
                c->inlen = 0;
                c->in_discard = true;
            }
        }
    }
    if (eof && i == n && !c->in_discard && c->inlen > 0 && count < max_lines) {
        while (c->inlen > 0 && c->inbuf[c->inlen - 1] == '\r') c->inlen--;
        if (c->inlen > 0) {
            memcpy(out_lines[count], c->inbuf, c->inlen);
            out_lines[count][c->inlen] = '\0';
            count++;
        }
        c->inlen = 0;
    }
    if (out_consumed) *out_consumed = i;
    return count;
}

/* Allow root (0) and interactive macOS user accounts (UID >= 500, including enterprise AD/LDAP high UIDs),
 * while explicitly rejecting reserved unprivileged/invalid sentinel UIDs (nobody = 65534 / -2, invalid = -1). */
bool is_permitted_client_uid(uid_t euid) {
    if (euid == 0) return true;
    if (euid < 500) return false;
    if (euid == (uid_t)65534 || euid == (uid_t)-2 || euid == (uid_t)-1) return false;
    return true;
}

