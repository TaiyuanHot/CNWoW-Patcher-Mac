#include "helper_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>

offset_entry_t g_offsets[MAX_OFFSETS] = {{0}};
int g_offset_count = 0;
bool g_cache_load_degraded = false;
bool g_cache_dirty = false;
sidecar_offset_entry_t g_sidecar_offsets[MAX_OFFSETS] = {{0}};
int g_sidecar_count = 0;
bool g_sidecar_load_degraded = false;
static uint64_t g_offset_epoch = 0;
static uint64_t g_cache_flushed_epoch = 0;
static pthread_cond_t g_cache_io_cond = PTHREAD_COND_INITIALIZER;
static bool g_cache_io_busy = false;

uid_t default_cache_required_uid(void) {
    return (geteuid() == 0) ? (uid_t)0 : geteuid();
}

static bool resolve_cache_filename_in_dir(const char *dir, const char *path, char *out_name, size_t cap) {
    if (!dir || !dir[0] || !path || !path[0] || !out_name || cap == 0) return false;
    size_t dlen = strlen(dir);
    while (dlen > 1 && dir[dlen - 1] == '/') dlen--;
    if (strncmp(path, dir, dlen) != 0 || path[dlen] != '/') return false;
    const char *name = path + dlen + 1;
    while (*name == '/') name++;
    if (!name[0] || strchr(name, '/') != NULL) return false;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return false;
    int n = snprintf(out_name, cap, "%s", name);
    return (n > 0 && (size_t)n < cap);
}

/*
 * Open and verify the cache directory without ever following a terminal symlink or mutating
 * an already-existing anomalous path (symlink, non-directory, wrong owner, or unsafe mode).
 */
static int open_verified_cache_dir(
    const char *dir,
    bool create_if_missing,
    uid_t required_uid,
    bool *out_missing
) {
    if (out_missing) *out_missing = false;
    if (!dir || !dir[0]) return -1;

    struct stat lst;
    if (lstat(dir, &lst) != 0) {
        if (errno != ENOENT) return -1;
        if (!create_if_missing) {
            if (out_missing) *out_missing = true;
            return -1;
        }
        if (mkdir(dir, 0755) == 0) {
            int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (dfd < 0) return -1;
            struct stat st;
            if (fstat(dfd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != required_uid) {
                close(dfd);
                return -1;
            }
            if (required_uid == 0 && geteuid() == 0) {
                if (fchown(dfd, 0, 0) != 0) {
                    close(dfd);
                    return -1;
                }
            }
            if (fchmod(dfd, 0755) != 0) {
                close(dfd);
                return -1;
            }
            return dfd;
        }
        if (errno != EEXIST) return -1;
        if (lstat(dir, &lst) != 0) return -1;
    }

    /* Existing path: NEVER chown/chmod; strictly verify type, identity, owner & mode */
    if (!S_ISDIR(lst.st_mode)) return -1;

    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) return -1;

    struct stat st;
    if (fstat(dfd, &st) != 0 ||
        !S_ISDIR(st.st_mode) ||
        st.st_dev != lst.st_dev ||
        st.st_ino != lst.st_ino ||
        st.st_uid != required_uid ||
        (st.st_mode & (S_IWGRP | S_IWOTH)) != 0 ||
        (st.st_mode & S_IRWXU) != S_IRWXU) {
        close(dfd);
        return -1;
    }
    return dfd;
}

bool atomic_write_file_in_dir(
    const char *dir,
    const char *path,
    const char *content,
    size_t len,
    uid_t required_uid
) {
    char filename[128];
    if (!resolve_cache_filename_in_dir(dir, path, filename, sizeof(filename))) return false;

    int dfd = open_verified_cache_dir(dir, true, required_uid, NULL);
    if (dfd < 0) return false;

    struct stat dst_st;
    if (fstatat(dfd, filename, &dst_st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(dst_st.st_mode) ||
            dst_st.st_uid != required_uid ||
            (dst_st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
            close(dfd);
            return false;
        }
    } else if (errno != ENOENT) {
        close(dfd);
        return false;
    }

    char tmp_name[192];
    int n = snprintf(tmp_name, sizeof(tmp_name), "%s.tmp.%d", filename, (int)getpid());
    if (n <= 0 || (size_t)n >= sizeof(tmp_name)) {
        close(dfd);
        return false;
    }

    struct stat tmp_st;
    if (fstatat(dfd, tmp_name, &tmp_st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(tmp_st.st_mode) || tmp_st.st_uid != required_uid ||
            unlinkat(dfd, tmp_name, 0) != 0) {
            close(dfd);
            return false;
        }
    } else if (errno != ENOENT) {
        close(dfd);
        return false;
    }

    int fd = openat(dfd, tmp_name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        close(dfd);
        return false;
    }

    bool ok = true;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, content + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += (size_t)w;
    }
    if (ok && required_uid == 0 && geteuid() == 0) {
        if (fchown(fd, 0, 0) != 0) ok = false;
    }
    if (ok && fchmod(fd, 0644) != 0) ok = false;
    if (ok && fsync(fd) != 0) ok = false;
    if (close(fd) != 0) ok = false;

    if (!ok) {
        (void)unlinkat(dfd, tmp_name, 0);
        close(dfd);
        return false;
    }
    if (renameat(dfd, tmp_name, dfd, filename) != 0) {
        (void)unlinkat(dfd, tmp_name, 0);
        close(dfd);
        return false;
    }
    close(dfd);
    return true;
}

/* ---- Offset cache (UUID -> uncensor_rva, cvar_ptr_rva) in root-owned /Library/Application Support ---- */
bool add_offset_locked(const char *uuid, uint64_t uncensor_rva, uint64_t cvar_ptr_rva, bool *out_evicted) {
    if (out_evicted) *out_evicted = false;
    if (!uuid || !uuid[0] || uncensor_rva == 0) return false;
    for (int i = 0; i < g_offset_count; i++) {
        if (strcmp(g_offsets[i].uuid, uuid) == 0) {
            if (g_offsets[i].uncensor_rva != uncensor_rva) {
                return false; /* primary RVA conflict: preserve original record and reject */
            }
            if (cvar_ptr_rva != 0) {
                if (g_offsets[i].cvar_ptr_rva != 0 && g_offsets[i].cvar_ptr_rva != cvar_ptr_rva) {
                    return false; /* auxiliary cvar_ptr_rva conflict: preserve original record and reject */
                }
                g_offsets[i].cvar_ptr_rva = cvar_ptr_rva;
            }
            return true;
        }
    }
    if (g_offset_count >= MAX_OFFSETS) {
        /* Evict oldest dynamic entry while preserving built-in entries [0..BUILTIN_OFFSETS-1] */
        if (BUILTIN_OFFSETS >= MAX_OFFSETS) return false;
        memmove(&g_offsets[BUILTIN_OFFSETS], &g_offsets[BUILTIN_OFFSETS + 1],
                sizeof(g_offsets[0]) * (size_t)(MAX_OFFSETS - BUILTIN_OFFSETS - 1));
        g_offset_count = MAX_OFFSETS - 1;
        if (out_evicted) *out_evicted = true;
    }
    snprintf(g_offsets[g_offset_count].uuid, sizeof(g_offsets[0].uuid), "%s", uuid);
    g_offsets[g_offset_count].uncensor_rva = uncensor_rva;
    g_offsets[g_offset_count].cvar_ptr_rva = cvar_ptr_rva;
    g_offset_count++;
    return true;
}

bool lookup_offset_locked(const char *uuid, uint64_t *out_rva, uint64_t *out_cvar_ptr) {
    for (int i = 0; i < g_offset_count; i++) {
        if (strcmp(g_offsets[i].uuid, uuid) == 0) {
            *out_rva = g_offsets[i].uncensor_rva;
            *out_cvar_ptr = g_offsets[i].cvar_ptr_rva;
            return true;
        }
    }
    return false;
}

static bool is_builtin_offset_uuid_locked(const char *uuid) {
    int bn = g_offset_count < BUILTIN_OFFSETS ? g_offset_count : BUILTIN_OFFSETS;
    for (int i = 0; i < bn; i++) {
        if (strcmp(g_offsets[i].uuid, uuid) == 0) return true;
    }
    return false;
}

static bool parse_strict_hex_u64(const char *s, uint64_t *out) {
    if (!s || !s[0] || !out) return false;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    if (!s[0]) return false;
    uint64_t val = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        uint64_t d = 0;
        if (*p >= '0' && *p <= '9') d = (uint64_t)(*p - '0');
        else if (*p >= 'a' && *p <= 'f') d = (uint64_t)(*p - 'a' + 10);
        else if (*p >= 'A' && *p <= 'F') d = (uint64_t)(*p - 'A' + 10);
        else return false;
        if (val > (UINT64_MAX >> 4)) return false;
        val = (val << 4) | d;
    }
    *out = val;
    return true;
}

void parse_offset_line_into_stage(
    const char *line,
    offset_entry_t *staged,
    int *inout_count
) {
    if (!line || !staged || !inout_count) return;
    const char *t1 = strchr(line, '\t');
    if (!t1) return;

    size_t ulen = (size_t)(t1 - line);
    if (ulen == 0 || ulen >= 40) return;
    for (size_t i = 0; i < ulen; i++) {
        if (isspace((unsigned char)line[i])) return;
    }
    char uuid[40];
    memcpy(uuid, line, ulen);
    uuid[ulen] = '\0';

    const char *col2 = t1 + 1;
    const char *t2 = strchr(col2, '\t');
    uint64_t rva = 0, cptr = 0;

    if (!t2) {
        /* Valid legacy 2-column format: UUID\t<hex_rva> */
        if (!parse_strict_hex_u64(col2, &rva) || rva == 0) return;
        cptr = 0;
    } else {
        /* 3-column format: reject extra tabs, empty/malformed 3rd column, or trailing junk */
        if (strchr(t2 + 1, '\t') != NULL) return;
        size_t len2 = (size_t)(t2 - col2);
        if (len2 == 0 || len2 >= 32) return;
        char tok2[32];
        memcpy(tok2, col2, len2);
        tok2[len2] = '\0';
        if (!parse_strict_hex_u64(tok2, &rva) || rva == 0) return;
        if (!parse_strict_hex_u64(t2 + 1, &cptr)) return;
    }

    for (int i = 0; i < *inout_count; i++) {
        if (strcmp(staged[i].uuid, uuid) == 0) {
            if (staged[i].uncensor_rva != rva) {
                return; /* primary RVA conflict in duplicate line: preserve original, ignore conflict */
            }
            if (cptr != 0) {
                if (staged[i].cvar_ptr_rva != 0 && staged[i].cvar_ptr_rva != cptr) {
                    return; /* auxiliary cvar_ptr_rva conflict: preserve original, ignore conflict */
                }
                staged[i].cvar_ptr_rva = cptr;
            }
            return;
        }
    }
    if (*inout_count >= MAX_OFFSETS) {
        memmove(&staged[0], &staged[1], sizeof(staged[0]) * (size_t)(MAX_OFFSETS - 1));
        *inout_count = MAX_OFFSETS - 1;
    }
    snprintf(staged[*inout_count].uuid, sizeof(staged[0].uuid), "%s", uuid);
    staged[*inout_count].uncensor_rva = rva;
    staged[*inout_count].cvar_ptr_rva = cptr;
    (*inout_count)++;
}

cache_load_status_t read_offsets_stage_from_dir(
    const char *dir,
    const char *path,
    uid_t required_uid,
    cache_read_fn_t read_fn,
    offset_entry_t *out_staged,
    int *out_count
) {
    *out_count = 0;
    char filename[128];
    if (!resolve_cache_filename_in_dir(dir, path, filename, sizeof(filename))) {
        return CACHE_LOAD_FAILED;
    }

    bool dir_missing = false;
    int dfd = open_verified_cache_dir(dir, false, required_uid, &dir_missing);
    if (dfd < 0) {
        return dir_missing ? CACHE_LOAD_MISSING : CACHE_LOAD_FAILED;
    }

    int fd = openat(dfd, filename, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        int e = errno;
        close(dfd);
        return (e == ENOENT) ? CACHE_LOAD_MISSING : CACHE_LOAD_FAILED;
    }

    struct stat fst;
    if (fstat(fd, &fst) != 0 ||
        !S_ISREG(fst.st_mode) ||
        fst.st_uid != required_uid ||
        (fst.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        close(fd);
        close(dfd);
        return CACHE_LOAD_FAILED;
    }

    cache_read_fn_t rfn = read_fn ? read_fn : read;
    char rbuf[512] = {0};
    char lbuf[256] = {0};
    size_t lpos = 0;
    bool line_invalid = false;
    bool read_err = false;

    while (true) {
        ssize_t nr = rfn(fd, rbuf, sizeof(rbuf));
        if (nr < 0) {
            if (errno == EINTR) continue;
            read_err = true;
            break;
        }
        if (nr == 0) break;

        for (ssize_t i = 0; i < nr; i++) {
            char ch = rbuf[i];
            if (ch == '\n') {
                if (!line_invalid && lpos > 0) {
                    if (lbuf[lpos - 1] == '\r') lpos--;
                    lbuf[lpos] = '\0';
                    parse_offset_line_into_stage(lbuf, out_staged, out_count);
                }
                lpos = 0;
                line_invalid = false;
            } else if (!line_invalid) {
                if (ch == '\0') {
                    /* Embedded NUL in physical text row: discard entire row until '\n' (or EOF) */
                    line_invalid = true;
                } else if (lpos + 1 < sizeof(lbuf)) {
                    lbuf[lpos++] = ch;
                } else {
                    line_invalid = true;
                }
            }
        }
    }

    close(fd);
    close(dfd);

    if (read_err) {
        *out_count = 0;
        return CACHE_LOAD_FAILED;
    }
    if (!line_invalid && lpos > 0) {
        if (lbuf[lpos - 1] == '\r') lpos--;
        lbuf[lpos] = '\0';
        parse_offset_line_into_stage(lbuf, out_staged, out_count);
    }
    return CACHE_LOAD_OK;
}

static size_t format_offsets_tsv_locked(char *buf, size_t cap) {
    size_t pos = 0;
    for (int i = 0; i < g_offset_count; i++) {
        int n = snprintf(buf + pos, cap - pos, "%s\t0x%llX\t0x%llX\n",
                         g_offsets[i].uuid,
                         (unsigned long long)g_offsets[i].uncensor_rva,
                         (unsigned long long)g_offsets[i].cvar_ptr_rva);
        if (n < 0 || (size_t)n >= cap - pos) return (size_t)-1;
        pos += (size_t)n;
    }
    return pos;
}

static void cache_io_acquire(void) {
    pthread_mutex_lock(&g_lock);
    while (g_cache_io_busy) {
        pthread_cond_wait(&g_cache_io_cond, &g_lock);
    }
    g_cache_io_busy = true;
    pthread_mutex_unlock(&g_lock);
}

static void cache_io_release(void) {
    pthread_mutex_lock(&g_lock);
    g_cache_io_busy = false;
    pthread_cond_broadcast(&g_cache_io_cond);
    pthread_mutex_unlock(&g_lock);
}

/*
 * Unified production cache merge + serialized snapshot/publish entrypoint (R7 P2 #1 & P3 #10):
 *  - Serializes cache disk I/O via g_cache_io_busy (condvar) so g_lock is NEVER held across disk I/O
 *    (IPC stays unblocked), while guaranteeing snapshot generation and atomic publish happen in identical
 *    order so a slower older snapshot can never overwrite a newer concurrent calibration.
 *  - On degraded-cache recovery, merges disk + in-memory records and keeps g_cache_dirty=true until a clean
 *    atomic write succeeds, so recovered disk hits never drop in-memory calibrations made during read failure.
 */
typedef struct {
    char uuid[40];
    uint64_t disk_rva;
    uint64_t disk_cptr;
    uint64_t sess_rva;
    uint64_t sess_cptr;
} recovery_conflict_t;


bool sync_and_persist_offsets_checked(
    const char *dir,
    const char *path,
    uid_t required_uid,
    cache_read_fn_t read_fn,
    cache_write_fn_t write_fn,
    bool add_entry,
    const char *uuid,
    uint64_t uncensor_rva,
    uint64_t cvar_ptr_rva,
    cache_pre_commit_fn_t pre_commit_check_locked,
    void *pre_commit_ctx,
    cache_sync_result_t *out_res
) {
    cache_sync_result_t local_res;
    memset(&local_res, 0, sizeof(local_res));

    cache_write_fn_t wfn = write_fn ? write_fn : atomic_write_file_in_dir;
    bool persisted = false;

    cache_io_acquire();

    bool need_disk_reload = false;
    pthread_mutex_lock(&g_lock);
    need_disk_reload = g_cache_load_degraded;
    pthread_mutex_unlock(&g_lock);

    offset_entry_t disk_staged[MAX_OFFSETS];
    int ndisk = 0;
    cache_load_status_t rst = CACHE_LOAD_OK;
    if (need_disk_reload) {
        rst = read_offsets_stage_from_dir(dir, path, required_uid, read_fn, disk_staged, &ndisk);
    }

    char save_buf[MAX_OFFSETS * 96];
    size_t save_len = 0;
    uint64_t snap_epoch = 0;
    bool should_write = false;
    bool already_clean = false;
    recovery_conflict_t recovery_conflicts[MAX_OFFSETS];
    int recovery_conflict_cnt = 0;
    int recovery_evicted_cnt = 0;
    bool did_disk_reload_ok = false;

    pthread_mutex_lock(&g_lock);
    if (need_disk_reload && g_cache_load_degraded && rst != CACHE_LOAD_FAILED) {
        offset_entry_t session_dyn[MAX_OFFSETS];
        int nsession = 0;
        int bn = g_offset_count < BUILTIN_OFFSETS ? g_offset_count : BUILTIN_OFFSETS;
        for (int i = bn; i < g_offset_count; i++) {
            session_dyn[nsession++] = g_offsets[i];
        }
        g_offset_count = bn;
        if (rst == CACHE_LOAD_OK) {
            did_disk_reload_ok = true;
            for (int i = 0; i < ndisk; i++) {
                if (!is_builtin_offset_uuid_locked(disk_staged[i].uuid)) {
                    (void)add_offset_locked(disk_staged[i].uuid, disk_staged[i].uncensor_rva,
                                            disk_staged[i].cvar_ptr_rva, NULL);
                }
            }
        }
        /* Two-phase recovery merge against immutable pre-eviction disk_staged[] (04b):
         *  - Pass 1: judge ALL same-UUID conflicts & legacy 2-col complements against disk_staged[]
         *    BEFORE any new session entry can evict the oldest disk entry at capacity (MAX_OFFSETS).
         *  - Pass 2: insert genuinely new session UUIDs (not present in disk_staged[]) under normal
         *    FIFO capacity eviction, logging capacity evictions separately from conflict rejections. */
        bool sess_in_disk[MAX_OFFSETS];
        memset(sess_in_disk, 0, sizeof(sess_in_disk));
        bool recovery_changed = false;

        for (int i = 0; i < nsession; i++) {
            if (is_builtin_offset_uuid_locked(session_dyn[i].uuid)) {
                sess_in_disk[i] = true;
                continue;
            }
            if (!did_disk_reload_ok) continue;
            int disk_idx = -1;
            for (int d = 0; d < ndisk; d++) {
                if (strcmp(disk_staged[d].uuid, session_dyn[i].uuid) == 0) {
                    disk_idx = d;
                    break;
                }
            }
            if (disk_idx < 0) continue;
            sess_in_disk[i] = true;
            const offset_entry_t *de = &disk_staged[disk_idx];
            bool conflict = (de->uncensor_rva != session_dyn[i].uncensor_rva) ||
                            (session_dyn[i].cvar_ptr_rva != 0 && de->cvar_ptr_rva != 0 &&
                             de->cvar_ptr_rva != session_dyn[i].cvar_ptr_rva);
            if (conflict) {
                if (recovery_conflict_cnt < MAX_OFFSETS) {
                    recovery_conflict_t *rc = &recovery_conflicts[recovery_conflict_cnt++];
                    snprintf(rc->uuid, sizeof(rc->uuid), "%s", session_dyn[i].uuid);
                    rc->disk_rva  = de->uncensor_rva;
                    rc->disk_cptr = de->cvar_ptr_rva;
                    rc->sess_rva  = session_dyn[i].uncensor_rva;
                    rc->sess_cptr = session_dyn[i].cvar_ptr_rva;
                }
                continue;
            }
            /* Compatible with authoritative disk entry: update in-place only if still resident
             * (zero evictions), marking recovery_changed when complementing a legacy 2-col row. */
            uint64_t cur_rva = 0, cur_cptr = 0;
            if (lookup_offset_locked(session_dyn[i].uuid, &cur_rva, &cur_cptr)) {
                if (add_offset_locked(session_dyn[i].uuid, session_dyn[i].uncensor_rva,
                                      session_dyn[i].cvar_ptr_rva, NULL) &&
                    cur_cptr == 0 && session_dyn[i].cvar_ptr_rva != 0) {
                    recovery_changed = true;
                }
            }
        }

        for (int i = 0; i < nsession; i++) {
            if (sess_in_disk[i] || is_builtin_offset_uuid_locked(session_dyn[i].uuid)) continue;
            bool ev = false;
            if (add_offset_locked(session_dyn[i].uuid, session_dyn[i].uncensor_rva,
                                  session_dyn[i].cvar_ptr_rva, &ev)) {
                recovery_changed = true;
                if (ev) recovery_evicted_cnt++;
            }
        }

        g_cache_load_degraded = false;
        if (recovery_changed || rst == CACHE_LOAD_MISSING) {
            g_offset_epoch++;
            g_cache_dirty = true;
        } else {
            /* Recovered in-memory table matches disk authoritatively (any conflicting session entries
             * were discarded in favor of disk): avoid a redundant disk rewrite. */
            g_cache_dirty = false;
            g_cache_flushed_epoch = g_offset_epoch;
        }
    }

    bool add_ok = true;
    bool conflict_rejected = false;
    bool commit_aborted = false;
    if (add_entry) {
        /* C45 (R20): Re-verify caller eligibility INSIDE g_lock right before mutating g_offsets
         * or formatting/scheduling disk write (closes revocation during disk-read recovery). */
        if (pre_commit_check_locked && !pre_commit_check_locked(pre_commit_ctx)) {
            add_ok = false;
            commit_aborted = true;
        } else {
            bool disk_snap_conflict = false;
            if (did_disk_reload_ok && uuid && uuid[0] && uncensor_rva != 0) {
                for (int d = 0; d < ndisk; d++) {
                    if (strcmp(disk_staged[d].uuid, uuid) == 0) {
                        if (disk_staged[d].uncensor_rva != uncensor_rva ||
                            (cvar_ptr_rva != 0 && disk_staged[d].cvar_ptr_rva != 0 &&
                             disk_staged[d].cvar_ptr_rva != cvar_ptr_rva)) {
                            disk_snap_conflict = true;
                        }
                        break;
                    }
                }
            }
            if (disk_snap_conflict) {
                add_ok = false;
                conflict_rejected = true;
            } else {
                add_ok = add_offset_locked(uuid, uncensor_rva, cvar_ptr_rva, &local_res.evicted_old);
                if (add_ok) {
                    g_offset_epoch++;
                    g_cache_dirty = true;
                } else if (uuid && uuid[0] && uncensor_rva != 0) {
                    conflict_rejected = true;
                }
            }
        }
    }
    local_res.entry_accepted = add_ok;
    local_res.entry_conflict = conflict_rejected;
    local_res.commit_aborted = commit_aborted;

    if (add_ok && !g_cache_load_degraded) {
        if (g_cache_dirty || g_cache_flushed_epoch < g_offset_epoch) {
            save_len = format_offsets_tsv_locked(save_buf, sizeof(save_buf));
            if (save_len != (size_t)-1) {
                snap_epoch = g_offset_epoch;
                should_write = true;
            }
        } else {
            already_clean = true;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (recovery_conflict_cnt > 0) {
        local_res.recovery_conflict = true;
        for (int i = 0; i < recovery_conflict_cnt; i++) {
            emit_log("警告: 缓存恢复时发现同 UUID 会话记录冲突 (UUID %.8s…, 保留磁盘 RVA=0x%llX/0x%llX, 舍弃会话 RVA=0x%llX/0x%llX)",
                     recovery_conflicts[i].uuid,
                     (unsigned long long)recovery_conflicts[i].disk_rva,
                     (unsigned long long)recovery_conflicts[i].disk_cptr,
                     (unsigned long long)recovery_conflicts[i].sess_rva,
                     (unsigned long long)recovery_conflicts[i].sess_cptr);
        }
    }
    if (recovery_evicted_cnt > 0) {
        emit_log("提示: 缓存恢复合并新记录时已达容量上限 (%d 条)，按容量策略淘汰 %d 条最旧记录",
                 MAX_OFFSETS, recovery_evicted_cnt);
    }
    if (conflict_rejected) {
        emit_log("警告: 拒绝写入冲突的同 UUID 偏移记录 (UUID %.8s…, 新 RVA=0x%llX/0x%llX)，已保留原记录",
                 uuid, (unsigned long long)uncensor_rva, (unsigned long long)cvar_ptr_rva);
    }

    if (should_write) {
        if (wfn(dir, path, save_buf, save_len, required_uid)) {
            pthread_mutex_lock(&g_lock);
            g_cache_flushed_epoch = snap_epoch;
            if (g_offset_epoch == snap_epoch) {
                g_cache_dirty = false;
            }
            pthread_mutex_unlock(&g_lock);
            persisted = true;
            local_res.wrote_disk = true;
        }
    } else if (already_clean) {
        persisted = true;
    }
    local_res.persisted = persisted;
    if (out_res) *out_res = local_res;

    cache_io_release();
    return persisted;
}

bool sync_and_persist_offsets_detailed(
    const char *dir,
    const char *path,
    uid_t required_uid,
    cache_read_fn_t read_fn,
    cache_write_fn_t write_fn,
    bool add_entry,
    const char *uuid,
    uint64_t uncensor_rva,
    uint64_t cvar_ptr_rva,
    cache_sync_result_t *out_res
) {
    return sync_and_persist_offsets_checked(
        dir, path, required_uid, read_fn, write_fn,
        add_entry, uuid, uncensor_rva, cvar_ptr_rva,
        NULL, NULL, out_res
    );
}

bool sync_and_persist_offsets_full(
    const char *dir,
    const char *path,
    uid_t required_uid,
    cache_read_fn_t read_fn,
    cache_write_fn_t write_fn,
    bool add_entry,
    const char *uuid,
    uint64_t uncensor_rva,
    uint64_t cvar_ptr_rva,
    bool *out_evicted,
    bool *out_wrote_disk,
    bool *out_recovery_conflict
) {
    cache_sync_result_t res;
    bool ok = sync_and_persist_offsets_detailed(
        dir, path, required_uid, read_fn, write_fn,
        add_entry, uuid, uncensor_rva, cvar_ptr_rva, &res
    );
    if (out_evicted) *out_evicted = res.evicted_old;
    if (out_wrote_disk) *out_wrote_disk = res.wrote_disk;
    if (out_recovery_conflict) *out_recovery_conflict = res.recovery_conflict;
    return ok;
}

bool sync_and_persist_offsets_ex(
    const char *dir,
    const char *path,
    uid_t required_uid,
    cache_read_fn_t read_fn,
    cache_write_fn_t write_fn,
    bool add_entry,
    const char *uuid,
    uint64_t uncensor_rva,
    uint64_t cvar_ptr_rva,
    bool *out_evicted,
    bool *out_wrote_disk
) {
    return sync_and_persist_offsets_full(
        dir, path, required_uid, read_fn, write_fn,
        add_entry, uuid, uncensor_rva, cvar_ptr_rva,
        out_evicted, out_wrote_disk, NULL
    );
}

cache_load_status_t load_offsets_at_ex(
    const char *dir,
    const char *path,
    uid_t required_uid,
    cache_read_fn_t read_fn,
    bool *out_save_ok
) {
    cache_io_acquire();

    offset_entry_t staged[MAX_OFFSETS];
    int nstaged = 0;
    cache_load_status_t st = read_offsets_stage_from_dir(dir, path, required_uid, read_fn, staged, &nstaged);

    char init_buf[MAX_OFFSETS * 96];
    size_t init_len = 0;
    bool need_init_write = false;

    pthread_mutex_lock(&g_lock);
    g_offset_count = 0;
    g_cache_load_degraded = false;
    g_cache_dirty = false;
    g_offset_epoch = 0;
    g_cache_flushed_epoch = 0;
    /* Built-in verified entries (arm64) */
    (void)add_offset_locked("E95BF3DF-2B77-32EF-A9BB-E6FE867B8D70", 0x6326BD8ULL, 0x6326B20ULL, NULL); /* WoW Forever 1.60.1.71309 */
    (void)add_offset_locked("5289A0CD-ACD6-3AF0-82C4-2528928A1C50", 0x632EBD8ULL, 0x632EB20ULL, NULL); /* WoW Forever 1.60.1.71346 */
    (void)add_offset_locked("6EB15B05-7B92-3E76-8213-395F6D31C1EC", 0x63716B8ULL, 0x6371600ULL, NULL); /* WoW Retail  12.1.7.71401 */
    (void)add_offset_locked("2457A31A-0036-32BA-AB04-B7F5F5FB60D1", 0x63616B8ULL, 0x6361600ULL, NULL); /* WoW Retail  12.1.7.71423 */
    (void)add_offset_locked("863CD6B9-BFFF-3B08-B3AC-7621CD2620C8", 0x57DF1B8ULL, 0x57DF100ULL, NULL); /* WoW Classic MoP 5.5.4.71317 (runtime refdump, verified in game) */

    if (st == CACHE_LOAD_OK) {
        for (int i = 0; i < nstaged; i++) {
            if (!is_builtin_offset_uuid_locked(staged[i].uuid)) {
                (void)add_offset_locked(staged[i].uuid, staged[i].uncensor_rva, staged[i].cvar_ptr_rva, NULL);
            }
        }
    } else if (st == CACHE_LOAD_MISSING) {
        init_len = format_offsets_tsv_locked(init_buf, sizeof(init_buf));
        need_init_write = (init_len != (size_t)-1);
    } else {
        g_cache_load_degraded = true;
    }
    pthread_mutex_unlock(&g_lock);

    bool save_ok = true;
    if (st == CACHE_LOAD_MISSING) {
        save_ok = need_init_write && atomic_write_file_in_dir(dir, path, init_buf, init_len, required_uid);
        if (!save_ok) {
            pthread_mutex_lock(&g_lock);
            g_cache_dirty = true;
            pthread_mutex_unlock(&g_lock);
        }
    } else if (st == CACHE_LOAD_FAILED) {
        save_ok = false;
    }

    cache_io_release();
    if (out_save_ok) *out_save_ok = save_ok;
    return st;
}

void load_offsets(void) {
    bool save_ok = true;
    cache_load_status_t st = load_offsets_at_ex(
        CACHE_DIR, CACHE_FILE, default_cache_required_uid(), NULL, &save_ok
    );
    if (st == CACHE_LOAD_FAILED) {
        emit_log("警告: 偏移缓存目录或文件校验/读取失败，已保留原文件且暂不覆盖 (%s)", CACHE_FILE);
    } else if (!save_ok) {
        emit_log("警告: 偏移缓存文件初始化写入失败 (%s)", CACHE_FILE);
    }
    /* Load optional R5 v3 sidecar independently: missing/corrupt sidecar never degrades main table */
    cache_load_status_t sst = load_sidecar_at_ex(
        CACHE_DIR, SIDECAR_FILE, default_cache_required_uid(), NULL
    );
    if (sst == CACHE_LOAD_FAILED) {
        emit_log("提示: 扩展偏移附表读取校验失败，已自动忽略并降级使用主表 (%s)", SIDECAR_FILE);
    }
}

/* ---- R5 Version- & Content-Bound Sidecar Cache (offsets_v3.tsv) ----
 * Format (strictly 6 tab-separated columns):
 *   v3\t<UUID>\t<bound_uncensor_rva>\t<bound_cvar_ptr_rva>\t<cxa_guard_rva>\t<locale_db_rva>
 * Invariants:
 *   - Main offsets.tsv stays strictly 3-column v2.4.7-compatible for rollback safety.
 *   - Sidecar records are valid ONLY when schema_ver == SIDECAR_SCHEMA_VER AND the main
 *     table contains the exact same (uuid, bound_uncensor_rva, bound_cvar_ptr_rva).
 *   - Built-in sidecar records (indices [0..BUILTIN_SIDECAR_OFFSETS)) can never be
 *     overwritten or evicted by disk data.
 */
static bool is_builtin_sidecar_uuid_locked(const char *uuid) {
    if (!uuid) return false;
    int lim = (g_sidecar_count < BUILTIN_SIDECAR_OFFSETS) ? g_sidecar_count : BUILTIN_SIDECAR_OFFSETS;
    for (int i = 0; i < lim; i++) {
        if (strcmp(g_sidecar_offsets[i].uuid, uuid) == 0) return true;
    }
    return false;
}

static bool main_has_exact_binding_locked(const char *uuid, uint64_t urva, uint64_t cptr) {
    if (!uuid || !uuid[0] || urva == 0) return false;
    for (int i = 0; i < g_offset_count; i++) {
        if (strcmp(g_offsets[i].uuid, uuid) == 0) {
            return (g_offsets[i].uncensor_rva == urva && g_offsets[i].cvar_ptr_rva == cptr);
        }
    }
    return false;
}

void parse_sidecar_line_into_stage(
    const char *line,
    sidecar_offset_entry_t *staged,
    int *inout_count
) {
    if (!line || !staged || !inout_count) return;
    /* Column 1: exact schema marker "v3" */
    const char *t1 = strchr(line, '\t');
    if (!t1 || (size_t)(t1 - line) != 2 || memcmp(line, "v3", 2) != 0) return;

    /* Column 2: UUID */
    const char *c2 = t1 + 1;
    const char *t2 = strchr(c2, '\t');
    if (!t2) return;
    size_t ulen = (size_t)(t2 - c2);
    if (ulen == 0 || ulen >= 40) return;
    for (size_t i = 0; i < ulen; i++) {
        if (isspace((unsigned char)c2[i])) return;
    }
    char uuid[40];
    memcpy(uuid, c2, ulen);
    uuid[ulen] = '\0';

    /* Columns 3..6: 4 strict hex uint64 fields, zero extra tabs */
    const char *p = t2 + 1;
    uint64_t vals[4] = {0, 0, 0, 0};
    for (int col = 0; col < 4; col++) {
        const char *nt = strchr(p, '\t');
        if (col < 3) {
            if (!nt) return;
            size_t tlen = (size_t)(nt - p);
            if (tlen == 0 || tlen >= 32) return;
            char tok[32];
            memcpy(tok, p, tlen);
            tok[tlen] = '\0';
            if (!parse_strict_hex_u64(tok, &vals[col])) return;
            p = nt + 1;
        } else {
            if (nt != NULL) return; /* reject extra columns */
            if (!parse_strict_hex_u64(p, &vals[col])) return;
        }
    }
    if (vals[0] == 0) return; /* bound_uncensor_rva must be non-zero */

    for (int i = 0; i < *inout_count; i++) {
        if (strcmp(staged[i].uuid, uuid) == 0) {
            /* Duplicate UUID in sidecar: ignore conflicting/duplicate trailing line */
            return;
        }
    }
    if (*inout_count >= MAX_OFFSETS) {
        memmove(&staged[0], &staged[1], sizeof(staged[0]) * (size_t)(MAX_OFFSETS - 1));
        *inout_count = MAX_OFFSETS - 1;
    }
    sidecar_offset_entry_t *dst = &staged[*inout_count];
    memset(dst, 0, sizeof(*dst));
    dst->schema_ver = SIDECAR_SCHEMA_VER;
    snprintf(dst->uuid, sizeof(dst->uuid), "%s", uuid);
    dst->bound_uncensor_rva = vals[0];
    dst->bound_cvar_ptr_rva = vals[1];
    dst->cxa_guard_rva      = vals[2];
    dst->locale_db_rva      = vals[3];
    (*inout_count)++;
}

cache_load_status_t read_sidecar_stage_from_dir(
    const char *dir,
    const char *path,
    uid_t required_uid,
    cache_read_fn_t read_fn,
    sidecar_offset_entry_t *out_staged,
    int *out_count
) {
    if (!out_staged || !out_count) return CACHE_LOAD_FAILED;
    *out_count = 0;
    char filename[128];
    if (!resolve_cache_filename_in_dir(dir, path, filename, sizeof(filename))) {
        return CACHE_LOAD_FAILED;
    }

    bool dir_missing = false;
    int dfd = open_verified_cache_dir(dir, false, required_uid, &dir_missing);
    if (dfd < 0) {
        return dir_missing ? CACHE_LOAD_MISSING : CACHE_LOAD_FAILED;
    }

    int fd = openat(dfd, filename, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    int open_err = errno;
    close(dfd);
    if (fd < 0) {
        return (open_err == ENOENT) ? CACHE_LOAD_MISSING : CACHE_LOAD_FAILED;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != required_uid ||
        (st.st_mode & (S_IWGRP | S_IWOTH)) != 0 || st.st_size > 256 * 1024) {
        close(fd);
        return CACHE_LOAD_FAILED;
    }

    char rbuf[4096];
    char lbuf[256];
    size_t llen = 0;
    bool line_overflow = false;
    for (;;) {
        ssize_t n = read_fn ? read_fn(fd, rbuf, sizeof(rbuf)) : read(fd, rbuf, sizeof(rbuf));
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            *out_count = 0;
            return CACHE_LOAD_FAILED;
        }
        if (n == 0) break;
        for (ssize_t i = 0; i < n; i++) {
            char ch = rbuf[i];
            if (ch == '\0') {
                /* Fail-closed on embedded NUL corruption (mirroring 07 main-cache rule) */
                close(fd);
                *out_count = 0;
                return CACHE_LOAD_FAILED;
            }
            if (ch == '\n') {
                if (!line_overflow) {
                    while (llen > 0 && lbuf[llen - 1] == '\r') llen--;
                    lbuf[llen] = '\0';
                    parse_sidecar_line_into_stage(lbuf, out_staged, out_count);
                }
                llen = 0;
                line_overflow = false;
            } else if (!line_overflow) {
                if (llen + 1 < sizeof(lbuf)) {
                    lbuf[llen++] = ch;
                } else {
                    line_overflow = true;
                }
            }
        }
    }
    close(fd);
    if (!line_overflow && llen > 0) {
        while (llen > 0 && lbuf[llen - 1] == '\r') llen--;
        lbuf[llen] = '\0';
        parse_sidecar_line_into_stage(lbuf, out_staged, out_count);
    }
    return CACHE_LOAD_OK;
}

bool add_sidecar_offset_locked(const sidecar_offset_entry_t *entry, bool *out_evicted) {
    if (out_evicted) *out_evicted = false;
    if (!entry || entry->schema_ver != SIDECAR_SCHEMA_VER ||
        !entry->uuid[0] || entry->bound_uncensor_rva == 0) {
        return false;
    }
    for (int i = 0; i < g_sidecar_count; i++) {
        if (strcmp(g_sidecar_offsets[i].uuid, entry->uuid) == 0) {
            /* Built-in sidecar records can never be altered or overridden */
            if (i < BUILTIN_SIDECAR_OFFSETS) {
                return (g_sidecar_offsets[i].bound_uncensor_rva == entry->bound_uncensor_rva &&
                        g_sidecar_offsets[i].bound_cvar_ptr_rva == entry->bound_cvar_ptr_rva &&
                        g_sidecar_offsets[i].cxa_guard_rva == entry->cxa_guard_rva &&
                        g_sidecar_offsets[i].locale_db_rva == entry->locale_db_rva);
            }
            /* Dynamic entry: replace when re-binding to current main entry */
            g_sidecar_offsets[i] = *entry;
            return true;
        }
    }
    if (g_sidecar_count >= MAX_OFFSETS) {
        int evict_idx = BUILTIN_SIDECAR_OFFSETS;
        if (evict_idx >= g_sidecar_count) return false;
        memmove(&g_sidecar_offsets[evict_idx],
                &g_sidecar_offsets[evict_idx + 1],
                sizeof(g_sidecar_offsets[0]) * (size_t)(g_sidecar_count - evict_idx - 1));
        g_sidecar_count--;
        if (out_evicted) *out_evicted = true;
    }
    g_sidecar_offsets[g_sidecar_count++] = *entry;
    return true;
}

int prune_orphan_sidecar_locked(void) {
    int removed = 0;
    int w = 0;
    for (int i = 0; i < g_sidecar_count; i++) {
        bool keep = (i < BUILTIN_SIDECAR_OFFSETS) ||
                    main_has_exact_binding_locked(g_sidecar_offsets[i].uuid,
                                                  g_sidecar_offsets[i].bound_uncensor_rva,
                                                  g_sidecar_offsets[i].bound_cvar_ptr_rva);
        if (keep) {
            if (w != i) g_sidecar_offsets[w] = g_sidecar_offsets[i];
            w++;
        } else {
            removed++;
        }
    }
    g_sidecar_count = w;
    return removed;
}

sidecar_match_status_t lookup_sidecar_for_main_locked(
    const char *uuid,
    uint64_t main_uncensor_rva,
    uint64_t main_cvar_ptr_rva,
    sidecar_offset_entry_t *out
) {
    if (out) memset(out, 0, sizeof(*out));
    if (!uuid || !uuid[0] || main_uncensor_rva == 0) return SIDECAR_MATCH_NO_MAIN;
    if (!main_has_exact_binding_locked(uuid, main_uncensor_rva, main_cvar_ptr_rva)) {
        return SIDECAR_MATCH_NO_MAIN;
    }
    for (int i = 0; i < g_sidecar_count; i++) {
        if (strcmp(g_sidecar_offsets[i].uuid, uuid) == 0) {
            if (g_sidecar_offsets[i].schema_ver == SIDECAR_SCHEMA_VER &&
                g_sidecar_offsets[i].bound_uncensor_rva == main_uncensor_rva &&
                g_sidecar_offsets[i].bound_cvar_ptr_rva == main_cvar_ptr_rva) {
                if (out) *out = g_sidecar_offsets[i];
                return SIDECAR_MATCH_VALID;
            }
            return SIDECAR_MATCH_STALE;
        }
    }
    return SIDECAR_MATCH_MISSING;
}

static size_t format_sidecar_tsv_locked(char *buf, size_t cap) {
    size_t pos = 0;
    for (int i = 0; i < g_sidecar_count; i++) {
        int n = snprintf(buf + pos, cap - pos,
                         "v%u\t%s\t%llX\t%llX\t%llX\t%llX\n",
                         g_sidecar_offsets[i].schema_ver,
                         g_sidecar_offsets[i].uuid,
                         (unsigned long long)g_sidecar_offsets[i].bound_uncensor_rva,
                         (unsigned long long)g_sidecar_offsets[i].bound_cvar_ptr_rva,
                         (unsigned long long)g_sidecar_offsets[i].cxa_guard_rva,
                         (unsigned long long)g_sidecar_offsets[i].locale_db_rva);
        if (n < 0 || (size_t)n >= cap - pos) return (size_t)-1;
        pos += (size_t)n;
    }
    return pos;
}

static void load_builtin_sidecar_locked(void) {
    g_sidecar_count = 0;
    sidecar_offset_entry_t b_forever = {
        SIDECAR_SCHEMA_VER, "5289A0CD-ACD6-3AF0-82C4-2528928A1C50",
        0x632EBD8ULL, 0x632EB20ULL, 0x632EAF0ULL, 0ULL, false, SIDECAR_CLEAR_NONE
    };
    sidecar_offset_entry_t b_retail = {
        SIDECAR_SCHEMA_VER, "2457A31A-0036-32BA-AB04-B7F5F5FB60D1",
        0x63616B8ULL, 0x6361600ULL, 0x63615D0ULL, 0x3D68668ULL, false, SIDECAR_CLEAR_NONE
    };
    (void)add_sidecar_offset_locked(&b_forever, NULL);
    (void)add_sidecar_offset_locked(&b_retail, NULL);
}

static bool has_dirty_in_mem_sidecar_locked(const char *uuid) {
    for (int i = BUILTIN_SIDECAR_OFFSETS; i < g_sidecar_count; i++) {
        if (strcmp(g_sidecar_offsets[i].uuid, uuid) == 0) {
            return g_sidecar_offsets[i].dirty_in_mem &&
                   main_has_exact_binding_locked(g_sidecar_offsets[i].uuid,
                                                 g_sidecar_offsets[i].bound_uncensor_rva,
                                                 g_sidecar_offsets[i].bound_cvar_ptr_rva);
        }
    }
    return false;
}

cache_load_status_t load_sidecar_at_ex(
    const char *dir,
    const char *path,
    uid_t required_uid,
    cache_read_fn_t read_fn
) {
    cache_io_acquire();

    sidecar_offset_entry_t staged[MAX_OFFSETS];
    int nstaged = 0;
    cache_load_status_t st = read_sidecar_stage_from_dir(dir, path, required_uid, read_fn, staged, &nstaged);

    pthread_mutex_lock(&g_lock);
    g_sidecar_load_degraded = (st == CACHE_LOAD_FAILED);
    load_builtin_sidecar_locked();
    if (st == CACHE_LOAD_OK) {
        for (int i = 0; i < nstaged; i++) {
            if (is_builtin_sidecar_uuid_locked(staged[i].uuid)) continue;
            /* Keep all valid-schema disk entries in table so lookup_sidecar_for_main_locked
             * can distinguish SIDECAR_MATCH_STALE vs SIDECAR_MATCH_MISSING; orphans are pruned on persist. */
            (void)add_sidecar_offset_locked(&staged[i], NULL);
        }
    }
    pthread_mutex_unlock(&g_lock);

    cache_io_release();
    return st;
}

bool sync_and_persist_sidecar_merged_ex(
    const char *dir,
    const char *path,
    uid_t required_uid,
    cache_read_fn_t read_fn,
    cache_write_fn_t write_fn,
    const sidecar_offset_entry_t *opt_add,
    uint32_t clear_mask,
    bool *out_accepted,
    bool *out_evicted
) {
    if (out_accepted) *out_accepted = false;
    if (out_evicted) *out_evicted = false;

    cache_io_acquire();

    /* R22: if initial sidecar load degraded (e.g. EIO), attempt recovery read before any overwrite;
     * if disk is still unreadable, keep valid opt_add in memory only and refuse to clobber disk! */
    pthread_mutex_lock(&g_lock);
    bool was_degraded = g_sidecar_load_degraded;
    pthread_mutex_unlock(&g_lock);

    sidecar_offset_entry_t rec_staged[MAX_OFFSETS];
    int nrec = 0;
    bool disk_still_degraded = false;
    if (was_degraded) {
        cache_load_status_t rst = read_sidecar_stage_from_dir(dir, path, required_uid, read_fn, rec_staged, &nrec);
        if (rst == CACHE_LOAD_FAILED) {
            disk_still_degraded = true;
        }
    }

    bool accepted = true;
    bool evicted = false;
    char out_buf[MAX_OFFSETS * 160];
    size_t out_len = 0;

    pthread_mutex_lock(&g_lock);
    if (was_degraded && !disk_still_degraded) {
        for (int i = 0; i < nrec; i++) {
            if (is_builtin_sidecar_uuid_locked(rec_staged[i].uuid)) continue;
            if (!main_has_exact_binding_locked(rec_staged[i].uuid,
                                               rec_staged[i].bound_uncensor_rva,
                                               rec_staged[i].bound_cvar_ptr_rva)) {
                continue;
            }
            /* R22: Never let an older disk entry clobber a newer value accepted in memory during EIO!
             * R46/R53: If a dirty in-memory entry shares the exact same binding, merge any missing
             * non-zero fields from disk UNLESS the field was explicitly cleared during EIO. */
            if (has_dirty_in_mem_sidecar_locked(rec_staged[i].uuid)) {
                for (int j = 0; j < g_sidecar_count; j++) {
                    if (strcmp(g_sidecar_offsets[j].uuid, rec_staged[i].uuid) == 0 &&
                        g_sidecar_offsets[j].schema_ver == SIDECAR_SCHEMA_VER &&
                        g_sidecar_offsets[j].bound_uncensor_rva == rec_staged[i].bound_uncensor_rva &&
                        g_sidecar_offsets[j].bound_cvar_ptr_rva == rec_staged[i].bound_cvar_ptr_rva) {
                        if (g_sidecar_offsets[j].cxa_guard_rva == 0ULL &&
                            !(g_sidecar_offsets[j].dirty_clear_mask & SIDECAR_CLEAR_CXA_GUARD) &&
                            rec_staged[i].cxa_guard_rva != 0ULL) {
                            g_sidecar_offsets[j].cxa_guard_rva = rec_staged[i].cxa_guard_rva;
                        }
                        if (g_sidecar_offsets[j].locale_db_rva == 0ULL &&
                            !(g_sidecar_offsets[j].dirty_clear_mask & SIDECAR_CLEAR_LOCALE_DB) &&
                            rec_staged[i].locale_db_rva != 0ULL) {
                            g_sidecar_offsets[j].locale_db_rva = rec_staged[i].locale_db_rva;
                        }
                        break;
                    }
                }
                continue;
            }
            sidecar_offset_entry_t clean_disk = rec_staged[i];
            clean_disk.dirty_in_mem = false;
            clean_disk.dirty_clear_mask = SIDECAR_CLEAR_NONE;
            (void)add_sidecar_offset_locked(&clean_disk, NULL);
        }
        g_sidecar_load_degraded = false;
    }
    (void)prune_orphan_sidecar_locked();
    if (opt_add) {
        if (opt_add->schema_ver != SIDECAR_SCHEMA_VER ||
            !main_has_exact_binding_locked(opt_add->uuid, opt_add->bound_uncensor_rva, opt_add->bound_cvar_ptr_rva)) {
            accepted = false;
        } else {
            sidecar_offset_entry_t to_store = *opt_add;
            /* R46/R53: After final recovery & exact main-binding check, preserve existing non-zero fields
             * for the EXACT same (uuid, bound_uncensor_rva, bound_cvar_ptr_rva) unless explicitly cleared,
             * and retain explicit clear intent across EIO until disk recovers. Changed bindings NEVER inherit. */
            uint32_t prior_clear_mask = SIDECAR_CLEAR_NONE;
            sidecar_offset_entry_t existing;
            if (lookup_sidecar_for_main_locked(opt_add->uuid,
                                               opt_add->bound_uncensor_rva,
                                               opt_add->bound_cvar_ptr_rva,
                                               &existing) == SIDECAR_MATCH_VALID) {
                prior_clear_mask = existing.dirty_clear_mask;
                if (to_store.cxa_guard_rva == 0ULL && !(clear_mask & SIDECAR_CLEAR_CXA_GUARD)) {
                    to_store.cxa_guard_rva = existing.cxa_guard_rva;
                }
                if (to_store.locale_db_rva == 0ULL && !(clear_mask & SIDECAR_CLEAR_LOCALE_DB)) {
                    to_store.locale_db_rva = existing.locale_db_rva;
                }
            }
            uint32_t next_clear_mask = prior_clear_mask | clear_mask;
            if (to_store.cxa_guard_rva != 0ULL) next_clear_mask &= ~SIDECAR_CLEAR_CXA_GUARD;
            if (to_store.locale_db_rva != 0ULL) next_clear_mask &= ~SIDECAR_CLEAR_LOCALE_DB;
            to_store.dirty_in_mem = disk_still_degraded;
            to_store.dirty_clear_mask = disk_still_degraded ? next_clear_mask : SIDECAR_CLEAR_NONE;
            accepted = add_sidecar_offset_locked(&to_store, &evicted);
        }
    }
    if (accepted && !disk_still_degraded) {
        out_len = format_sidecar_tsv_locked(out_buf, sizeof(out_buf));
    }
    pthread_mutex_unlock(&g_lock);

    bool wrote = false;
    if (accepted && !disk_still_degraded && out_len != (size_t)-1) {
        wrote = write_fn
            ? write_fn(dir, path, out_buf, out_len, required_uid)
            : atomic_write_file_in_dir(dir, path, out_buf, out_len, required_uid);
        if (wrote) {
            pthread_mutex_lock(&g_lock);
            for (int i = 0; i < g_sidecar_count; i++) {
                g_sidecar_offsets[i].dirty_in_mem = false;
                g_sidecar_offsets[i].dirty_clear_mask = SIDECAR_CLEAR_NONE;
            }
            pthread_mutex_unlock(&g_lock);
        }
    }

    cache_io_release();
    if (out_accepted) *out_accepted = accepted;
    if (out_evicted) *out_evicted = evicted;
    return wrote;
}

bool sync_and_persist_sidecar_at_ex(
    const char *dir,
    const char *path,
    uid_t required_uid,
    cache_read_fn_t read_fn,
    cache_write_fn_t write_fn,
    const sidecar_offset_entry_t *opt_add,
    bool *out_accepted,
    bool *out_evicted
) {
    return sync_and_persist_sidecar_merged_ex(
        dir, path, required_uid, read_fn, write_fn, opt_add, SIDECAR_CLEAR_NONE, out_accepted, out_evicted);
}

bool persist_sidecar_at_ex(
    const char *dir,
    const char *path,
    uid_t required_uid,
    cache_write_fn_t write_fn,
    const sidecar_offset_entry_t *opt_add,
    bool *out_accepted,
    bool *out_evicted
) {
    return sync_and_persist_sidecar_at_ex(dir, path, required_uid, NULL, write_fn, opt_add, out_accepted, out_evicted);
}

