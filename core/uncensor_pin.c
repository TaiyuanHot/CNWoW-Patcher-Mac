#include "core_internal.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <stdatomic.h>
#include <pthread/qos.h>
#include <mach/mach_vm.h>
#include <mach/mach_error.h>

/*
 * R8 Clock Contract (macOS Darwin CLOCK_MONOTONIC):
 *  - Timeout origin (`start_ms`): captured right before Phase 1 starts (after task attach,
 *    base resolution, live Mach-O UUID verification, and remap setup).
 *  - System sleep: macOS CLOCK_MONOTONIC continues advancing during system sleep. Waking
 *    past `hard_end_ms` / `guard_end_ms` exits immediately and releases the task port;
 *    waking inside the budget triggers an immediate liveness & memory re-check.
 *  - Time-driven checks: deadline & liveness checks are gated strictly by monotonic elapsed
 *    time rather than high iteration counts so changing loop-body latency never stretches
 *    timeout/liveness intervals. Note: check cadence is a polling interval, not a hard
 *    real-time worst-case bound under OS scheduler preemption.
 */
static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static uint64_t thread_cpu_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0ULL;
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static bool pin_task_read_adapter(void *ctx, uint64_t addr, void *buf, size_t len) {
    if (!ctx) return false;
    return cnwow_vm_read(*(const mach_port_t *)ctx, addr, buf, len);
}

static size_t read_cvar_prefix_with_reader(
    cnwow_vm_read_fn_t read_fn,
    void *read_ctx,
    uint64_t addr,
    uint8_t *buf,
    size_t cap,
    uint64_t *io_vm_reads
) {
    if (!read_fn || !cnwow_int_is_valid_user_ptr(addr) || cap == 0) return 0;
    if (io_vm_reads) (*io_vm_reads)++;
    if (read_fn(read_ctx, addr, buf, cap)) return cap;
    /* Fallback: if [addr, addr + cap) crosses into an unmapped next page, read up to page end */
    uint64_t page_sz = (uint64_t)vm_page_size;
    if (page_sz == 0) page_sz = 16384ULL;
    uint64_t page_rem = page_sz - (addr & (page_sz - 1ULL));
    if (page_rem < cap && page_rem >= 0x20ULL) {
        if (io_vm_reads) (*io_vm_reads)++;
        if (read_fn(read_ctx, addr, buf, (size_t)page_rem)) {
            return (size_t)page_rem;
        }
    }
    return 0;
}

static bool is_ident_byte(uint8_t b) {
    return (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') ||
           (b >= '0' && b <= '9') || b == '_';
}

/*
 * Verify that `cptr` actually points to the `overrideArchive` Console::CVar object
 * before reading/writing its fields: checks both inline ASCII name inside cptr[0..0x400)
 * (Retail/Forever inline SSO/char buffer, e.g. +0x88) and out-of-line `const char *`
 * pointers inside cptr[0..0x200).
 * R48: Every underlying VM read call (initial prefix, page-boundary retry, and each
 * out-of-line pointer dereference) increments `io_vm_reads` 1:1.
 */
bool cnwow_cvar_verify_override_with_reader(
    cnwow_vm_read_fn_t read_fn,
    void *read_ctx,
    uint64_t cptr,
    uint64_t *io_vm_reads
) {
    if (!read_fn || !cnwow_int_is_valid_user_ptr(cptr)) return false;

    uint8_t buf[0x400];
    size_t got = read_cvar_prefix_with_reader(read_fn, read_ctx, cptr, buf, sizeof(buf), io_vm_reads);
    if (got < 0x18) return false;

    static const char kName[] = "overrideArchive";
    const size_t kNameLen = sizeof(kName) - 1; /* 15 */
    for (size_t i = 0; i + kNameLen <= got; i++) {
        if (buf[i] == 'o' &&
            (i == 0 || !is_ident_byte(buf[i - 1])) &&
            memcmp(buf + i, kName, kNameLen) == 0 &&
            (i + kNameLen == got || buf[i + kNameLen] == '\0')) {
            return true;
        }
    }

    size_t ptr_end = (got < 0x200) ? got : 0x200;
    ptr_end &= ~(size_t)7;
    for (size_t off = 0; off < ptr_end; off += 8) {
        uint64_t p = 0;
        memcpy(&p, buf + off, sizeof(p));
        /* Valid 64-bit macOS user-space addresses always lie above the 4 GB __PAGEZERO */
        if (p < 0x100000000ULL || p >= 0x0001000000000000ULL) continue;
        bool dup = false;
        for (size_t prev = 0; prev < off; prev += 8) {
            uint64_t q = 0;
            memcpy(&q, buf + prev, sizeof(q));
            if (q == p) { dup = true; break; }
        }
        if (dup) continue;
        char sbuf[16];
        if (io_vm_reads) (*io_vm_reads)++;
        if (read_fn(read_ctx, p, sbuf, sizeof(sbuf)) &&
            memcmp(sbuf, "overrideArchive\0", 16) == 0) {
            return true;
        }
    }

    return false;
}

static bool cvar_obj_is_override_archive(mach_port_t task, uint64_t cptr, uint64_t *io_vm_reads) {
    return cnwow_cvar_verify_override_with_reader(pin_task_read_adapter, &task, cptr, io_vm_reads);
}

/*
 * Retail 12.x / Forever 1.60.x Console::CVar stores:
 *   +0x10: float value (0.0f = 0x00000000 or 1.0f = 0x3F800000)
 *   +0x14: int32 value (0 or 1)
 * Validating +0x10 alongside +0x14 is critical on macOS ARM64 because 64-bit Mach-O
 * pointers (0x00000001_xxxxxxxx) also have upper 32-bit word == 1; refusing writes
 * whenever +0x10/+0x14 does not match a boolean CVar pair prevents startup crashes if
 * a future WoW build changes the Console::CVar struct layout.
 */
static bool is_valid_cvar_bool_pair(uint32_t fbits, uint32_t ival) {
    if (ival > 1u) return false;
    return (fbits == 0x00000000u || fbits == 0x3F800000u);
}

typedef enum {
    CVAR_GUARD_UNVERIFIED = 0, /* cptr is not yet a verified overrideArchive CVar */
    CVAR_GUARD_ALREADY_0  = 1, /* verified CVar, [cptr+0x14] is already 0 (skip write) */
    CVAR_GUARD_ZEROED     = 2, /* verified CVar, validated 1 -> wrote 0 */
    CVAR_GUARD_MISMATCH   = 3, /* verified CVar, but +0x10/+0x14 unexpected (refused write) */
} cvar_guard_res_t;

static cvar_guard_res_t try_zero_cvar_val(
    mach_port_t task,
    uint64_t cptr,
    uint64_t *verified_cptr,
    uint64_t *io_vm_reads
) {
    if (!cnwow_int_is_valid_user_ptr(cptr)) {
        return CVAR_GUARD_UNVERIFIED;
    }
    if (!verified_cptr || *verified_cptr != cptr) {
        if (!cvar_obj_is_override_archive(task, cptr, io_vm_reads)) {
            return CVAR_GUARD_UNVERIFIED;
        }
        if (verified_cptr) *verified_cptr = cptr;
    }

    uint32_t pair[2] = {0, 0};
    if (io_vm_reads) (*io_vm_reads)++;
    if (!cnwow_vm_read(task, cptr + 0x10ULL, pair, sizeof(pair))) {
        return CVAR_GUARD_MISMATCH;
    }
    if (!is_valid_cvar_bool_pair(pair[0], pair[1])) {
        return CVAR_GUARD_MISMATCH;
    }
    if (pair[0] == 0u && pair[1] == 0u) {
        return CVAR_GUARD_ALREADY_0;
    }

    uint64_t zero64 = 0ULL;
    if (mach_vm_write(task, (mach_vm_address_t)(cptr + 0x10ULL),
                      (vm_offset_t)(uintptr_t)&zero64, sizeof(zero64)) == KERN_SUCCESS) {
        return CVAR_GUARD_ZEROED;
    }
    return CVAR_GUARD_MISMATCH;
}

uint64_t cnwow_resolve_cvar_slot_addr(uint64_t base, const cnwow_binary_info_t *bin, uint64_t cvar_ptr_rva) {
    /* 0 represents an omitted optional CVar* slot (e.g. legacy 2-column offsets.tsv cache) */
    if (!bin || !bin->valid || base == 0 || cvar_ptr_rva == 0) return 0;
    /* 64-bit natural alignment required for both remapped _Atomic uint64_t loads and VM reads */
    if ((cvar_ptr_rva & 7ULL) != 0 || (base & 7ULL) != 0) return 0;
    /* Overflow-free __DATA bounds and address representability check */
    if (bin->data_rva_end < bin->data_rva_start ||
        (bin->data_rva_end - bin->data_rva_start) < 8ULL) {
        return 0;
    }
    if (cvar_ptr_rva < bin->data_rva_start || cvar_ptr_rva > bin->data_rva_end - 8ULL) {
        return 0;
    }
    if (UINT64_MAX - base < cvar_ptr_rva || UINT64_MAX - (base + cvar_ptr_rva) < 8ULL) {
        return 0;
    }
    return base + cvar_ptr_rva;
}

int32_t cnwow_int_read_cvar_int_value_at_slot(mach_port_t task, uint64_t cvar_slot_addr) {
    if (cvar_slot_addr == 0) return -1;
    uint64_t ptr = 0;
    if (!cnwow_vm_read(task, cvar_slot_addr, &ptr, sizeof(ptr))) {
        return -1;
    }
    if (!cvar_obj_is_override_archive(task, ptr, NULL)) {
        return -1;
    }
    uint32_t pair[2] = {0, 0};
    if (!cnwow_vm_read(task, ptr + 0x10ULL, pair, sizeof(pair))) {
        return -1;
    }
    if (!is_valid_cvar_bool_pair(pair[0], pair[1])) {
        return -1;
    }
    if (pair[1] == 0u && pair[0] != 0u) {
        return 1; /* float/int split (1.0f / 0) is NOT cleanly zeroed */
    }
    return (int32_t)pair[1];
}

static bool is_running_flag(const volatile sig_atomic_t *flag) {
    return !flag || __atomic_load_n(flag, __ATOMIC_RELAXED) != 0;
}

bool cnwow_pin_uncensor_inst_ex(
    pid_t pid,
    uint64_t expected_start_us,
    const cnwow_binary_info_t *bin,
    uint64_t rva,
    uint64_t cvar_ptr_rva,
    uint32_t duration_ms,
    uint32_t guard_total_ms,
    const volatile sig_atomic_t *running_flag,
    cnwow_pin_phase1_cb_t on_phase1,
    void *cb_ctx,
    cnwow_pin_report_t *report
) {
    memset(report, 0, sizeof(*report));
    report->cvar_val_after = -1;

    /* Elevate this worker thread to P-core interactive QoS so launchd daemon throttling never stalls us */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    /* Hard safety guardrail: NEVER write outside __DATA or without a valid image UUID */
    if (!bin || !bin->valid || !bin->uuid_str[0]) {
        snprintf(report->error, sizeof(report->error), "无效的二进制段或 UUID 信息，拒绝写入");
        if (on_phase1) on_phase1(report, cb_ctx);
        return false;
    }
    if (rva < bin->data_rva_start || rva >= bin->data_rva_end) {
        snprintf(report->error, sizeof(report->error),
                 "安全拦截: RVA 0x%llX 超出 __DATA 段范围 [0x%llX, 0x%llX)",
                 (unsigned long long)rva,
                 (unsigned long long)bin->data_rva_start,
                 (unsigned long long)bin->data_rva_end);
        if (on_phase1) on_phase1(report, cb_ctx);
        return false;
    }
    if (expected_start_us != 0 && !cnwow_verify_proc_start_us(pid, expected_start_us)) {
        report->identity_fail = CNWOW_ID_FAIL_MISMATCH;
        snprintf(report->error, sizeof(report->error), "目标进程实例已退出或 PID 已复用，已中止操作");
        if (on_phase1) on_phase1(report, cb_ctx);
        return false;
    }

    mach_port_t task = MACH_PORT_NULL;
    kern_return_t kr = cnwow_attach_task(pid, &task);
    if (kr != KERN_SUCCESS || task == MACH_PORT_NULL) {
        report->last_kr = kr;
        report->identity_fail = (expected_start_us != 0 && !cnwow_verify_proc_start_us(pid, expected_start_us))
                                    ? CNWOW_ID_FAIL_MISMATCH
                                    : CNWOW_ID_FAIL_UNREADABLE;
        snprintf(report->error, sizeof(report->error),
                 "task_for_pid(%d) 失败: %s (kr=%d)", pid, mach_error_string(kr), kr);
        if (on_phase1) on_phase1(report, cb_ctx);
        return false;
    }
    if (expected_start_us != 0 && !cnwow_verify_proc_start_us(pid, expected_start_us)) {
        mach_port_deallocate(mach_task_self(), task);
        report->identity_fail = CNWOW_ID_FAIL_MISMATCH;
        snprintf(report->error, sizeof(report->error), "目标进程实例已退出或 PID 已复用，已中止操作");
        if (on_phase1) on_phase1(report, cb_ctx);
        return false;
    }

    uint64_t base = 0;
    char method[64] = {0};
    uint64_t wait_end = monotonic_ms() + 5000ULL;
    while (!base && monotonic_ms() < wait_end && is_running_flag(running_flag)) {
        if (cnwow_get_main_base(task, &base, method, sizeof(method))) break;
        usleep(1000);
    }

    if (!base) {
        mach_port_deallocate(mach_task_self(), task);
        report->identity_fail = (expected_start_us != 0 && !cnwow_verify_proc_start_us(pid, expected_start_us))
                                    ? CNWOW_ID_FAIL_MISMATCH
                                    : CNWOW_ID_FAIL_UNREADABLE;
        snprintf(report->error, sizeof(report->error), "等待 5 秒仍未获取到进程 %d 的 __TEXT 基址", pid);
        if (on_phase1) on_phase1(report, cb_ctx);
        return false;
    }

    /* Confirm running in-memory Mach-O UUID & segment bounds match bin BEFORE any read/write/remap */
    {
        cnwow_binary_info_t live_bin;
        char id_err[192] = {0};
        if (!cnwow_inspect_binary_from_task(task, base, bin->binary_path, false, &live_bin, id_err, sizeof(id_err))) {
            mach_port_deallocate(mach_task_self(), task);
            report->identity_fail = CNWOW_ID_FAIL_UNREADABLE;
            snprintf(report->error, sizeof(report->error), "%s",
                     id_err[0] ? id_err : "无法读取运行中客户端镜像身份，已安全中止写入");
            if (on_phase1) on_phase1(report, cb_ctx);
            return false;
        }
        if (!cnwow_verify_running_binary_identity(bin, &live_bin, id_err, sizeof(id_err))) {
            mach_port_deallocate(mach_task_self(), task);
            report->identity_fail = CNWOW_ID_FAIL_MISMATCH;
            snprintf(report->error, sizeof(report->error), "%s",
                     id_err[0] ? id_err : "运行中客户端镜像身份不符，已安全中止写入");
            if (on_phase1) on_phase1(report, cb_ctx);
            return false;
        }
    }

    if (UINT64_MAX - base < rva || UINT64_MAX - (base + rva) < 1ULL) {
        mach_port_deallocate(mach_task_self(), task);
        snprintf(report->error, sizeof(report->error), "目标地址越界溢出，已中止写入");
        if (on_phase1) on_phase1(report, cb_ctx);
        return false;
    }
    uint64_t target_addr = base + rva;
    uint64_t cvar_slot_addr = cnwow_resolve_cvar_slot_addr(base, bin, cvar_ptr_rva);
    report->base = base;
    report->target_addr = target_addr;

    uint8_t init_val = 0;
    if (cnwow_vm_read(task, target_addr, &init_val, 1)) {
        report->first_seen_val = init_val;
    }

    /*
     * Step 1: Fault in the target's private physical RAM page BEFORE remapping!
     * __common (S_ZEROFILL) starts on the shared zero page; a single 1-byte mach_vm_write
     * to target_addr materializes WoW's private writable physical page so mach_vm_remap
     * (copy=FALSE) shares the exact same physical RAM page with zero COW split.
     *
     * R7: NEVER write to cvar_slot_addr (not even a zero fault-in) because a concurrent
     * target write to cvar_slot_addr between read and write causes lost-update/pointer
     * corruption. Only include cvar_slot_addr in the remap when it shares target_addr's
     * already-materialized page; otherwise read cvar_slot_addr strictly read-only via VM read.
     */
    uint8_t zero = 0;
    kern_return_t fkr = mach_vm_write(task, (mach_vm_address_t)target_addr, (vm_offset_t)(uintptr_t)&zero, 1);
    if (fkr == KERN_SUCCESS) {
        report->default_zero_writes++;
        report->writes_ok++;
    }

    uint64_t page_mask = ~((uint64_t)vm_page_size - 1ULL);
    bool cvar_same_page = (cvar_slot_addr != 0 &&
                           ((cvar_slot_addr & page_mask) == (target_addr & page_mask)));
    uint64_t map_start = target_addr & page_mask;
    uint64_t map_size  = (uint64_t)vm_page_size;

    mach_vm_address_t local_addr = 0;
    vm_prot_t cur_prot = 0, max_prot = 0;
    bool remapped = false;
    if (map_size > 0 && map_size <= 4 * (uint64_t)vm_page_size) {
        kern_return_t rkr = mach_vm_remap(
            mach_task_self(),
            &local_addr,
            (mach_vm_size_t)map_size,
            0,
            VM_FLAGS_ANYWHERE,
            task,
            (mach_vm_address_t)map_start,
            FALSE, /* shared physical memory, NOT a copy */
            &cur_prot,
            &max_prot,
            VM_INHERIT_NONE
        );
        if (rkr == KERN_SUCCESS &&
            local_addr != 0 &&
            (cur_prot & (VM_PROT_READ | VM_PROT_WRITE)) == (VM_PROT_READ | VM_PROT_WRITE)) {
            remapped = true;
            report->used_remap = true;
        } else if (local_addr != 0) {
            mach_vm_deallocate(mach_task_self(), local_addr, (mach_vm_size_t)map_size);
            local_addr = 0;
        }
    }

    uint64_t start_ms = monotonic_ms();
    uint64_t cpu_start_us = thread_cpu_us();
    uint64_t max_wait_ms = (duration_ms < 8000u) ? 8000ULL : (uint64_t)duration_ms;
    uint64_t hard_end_ms = start_ms + max_wait_ms;

    _Atomic uint8_t *default_ptr = NULL;
    _Atomic uint64_t *cvar_slot_ptr = NULL;
    uint64_t verified_cptr = 0;

    if (remapped) {
        /*
         * Phase 1 — Startup Nanosecond Pin (2B throttled CVar* governance + zero dirty-store waste):
         * - Polls WoW's physical __DATA page directly (~2 ns/iter) with ZERO periodic no-op writes
         *   (writes ONLY on initial pin and actual non-zero flips, preventing cache-line ping-pong).
         * - Detects brand-new overrideArchive CVar* immediately (nanosecond reaction on same-page slot),
         *   verifies object ownership + bool pair, and zeroes [CVar* + 0x14].
         * - Once verified, re-checks [CVar* + 0x14] on a time-driven 2ms cadence (or immediately on
         *   any default_ptr flip / pointer change), cutting kernel mach_vm_read syscalls by >99.9%.
         */
        default_ptr = (_Atomic uint8_t *)(uintptr_t)(local_addr + (target_addr - map_start));
        cvar_slot_ptr = cvar_same_page
            ? (_Atomic uint64_t *)(uintptr_t)(local_addr + (cvar_slot_addr - map_start))
            : NULL;

        /* Pre-fault our local remapped ARM64 PTE as RW BEFORE the spin loop begins (matches v2.4.7 / 3011),
         * avoiding any first-write fault latency during WoW's nanosecond CVar startup window while keeping
         * R48 strict 1:1 accounting (writes_ok == default_zero_writes + cvar_zero_writes). */
        atomic_store_explicit(default_ptr, 0, memory_order_release);
        report->default_zero_writes++;
        report->writes_ok++;

        bool saw_cvar = false;
        uint64_t last_unverified_cptr = 0;
        uint64_t next_cvar_verify_ms = 0;
        uint64_t next_verified_cvar_ms = 0;
        uint64_t next_cross_page_ms = 0;
        bool cross_page_read_once = false;
        uint64_t post_cvar_end_ms = hard_end_ms;
        uint64_t iters = 0;
        bool cvar_checked_once = false;

        uint64_t next_liveness_ms = start_ms + 100ULL;
        uint64_t last_clock_ms = start_ms;

        while (is_running_flag(running_flag)) {
            bool default_flipped = false;
            uint8_t v = atomic_load_explicit(default_ptr, memory_order_acquire);
            if (v != 0) {
                atomic_store_explicit(default_ptr, 0, memory_order_release);
                report->saw_nonzero_cnt++;
                report->default_zero_writes++;
                report->writes_ok++;
                default_flipped = true;
            }

            if (cvar_slot_ptr ||
                (cvar_slot_addr != 0 &&
                 (default_flipped || !cross_page_read_once || last_clock_ms >= next_cross_page_ms))) {
                uint64_t cptr = 0;
                if (cvar_slot_ptr) {
                    cptr = atomic_load_explicit(cvar_slot_ptr, memory_order_acquire);
                } else {
                    cross_page_read_once = true;
                    report->cvar_vm_reads++;
                    (void)cnwow_vm_read(task, cvar_slot_addr, &cptr, sizeof(cptr));
                    next_cross_page_ms = last_clock_ms + (saw_cvar ? CNWOW_PIN_CVAR_POLL_MS : CNWOW_PIN_CROSS_PAGE_POLL_MS);
                }
                if (cnwow_int_is_valid_user_ptr(cptr)) {
                    bool do_check = false;
                    if (cptr == verified_cptr) {
                        if (!cvar_checked_once || default_flipped || last_clock_ms >= next_verified_cvar_ms) {
                            do_check = true;
                        }
                    } else if (cptr != last_unverified_cptr) {
                        /* Brand-new pointer: verify immediately */
                        do_check = true;
                    } else if (last_clock_ms >= next_cvar_verify_ms) {
                        /* Retry same unverified pointer every 20ms (time-driven) */
                        do_check = true;
                    }

                    if (do_check) {
                        cvar_checked_once = true;
                        cvar_guard_res_t gres = try_zero_cvar_val(task, cptr, &verified_cptr, &report->cvar_vm_reads);
                        uint64_t now_chk = monotonic_ms();
                        last_clock_ms = now_chk;
                        if (gres == CVAR_GUARD_UNVERIFIED) {
                            last_unverified_cptr = cptr;
                            next_cvar_verify_ms = now_chk + 20ULL;
                        } else {
                            last_unverified_cptr = 0;
                            next_verified_cvar_ms = now_chk + CNWOW_PIN_CVAR_POLL_MS;
                            if (!saw_cvar) {
                                saw_cvar = true;
                                report->cvar_init_ms = now_chk - start_ms;
                                /* Stay active 350ms past CVar creation so StartupService completes */
                                post_cvar_end_ms = now_chk + 350ULL;
                                if (post_cvar_end_ms > hard_end_ms) post_cvar_end_ms = hard_end_ms;
                            }
                            if (gres == CVAR_GUARD_ZEROED) {
                                report->writes_ok++;
                                report->cvar_zero_writes++;
                            }
                        }
                    }
                }
            }

            iters++;
            /* R8: Sample monotonic clock in small bounded batches (64 iters) so deadline
             * & liveness checks remain time-driven independent of loop-body latency. */
            if ((iters & 63ULL) == 0) {
                uint64_t now = monotonic_ms();
                bool wake_jump = (now > last_clock_ms && (now - last_clock_ms) > 200ULL);
                last_clock_ms = now;
                if (now >= post_cvar_end_ms || now >= hard_end_ms) break;
                if (now >= next_liveness_ms || wake_jump) {
                    next_liveness_ms = now + 100ULL;
                    if (kill(pid, 0) != 0 && errno == ESRCH) {
                        break;
                    }
                }
            }
        }
        report->phase1_iters = iters;
    } else {
        /* Fallback: zero-sleep tight mach_vm_write loop (time-driven deadline & liveness) */
        uint64_t end_ms = start_ms + (uint64_t)duration_ms;
        uint64_t next_liveness_ms = start_ms + 100ULL;
        uint64_t iters = 0;
        while (is_running_flag(running_flag)) {
            if ((iters & 15ULL) == 0) {
                uint64_t now = monotonic_ms();
                if (now >= end_ms) break;
                if (now >= next_liveness_ms) {
                    next_liveness_ms = now + 100ULL;
                    if (kill(pid, 0) != 0 && errno == ESRCH) break;
                }
            }
            iters++;

            kern_return_t wkr = mach_vm_write(task, (mach_vm_address_t)target_addr, (vm_offset_t)(uintptr_t)&zero, 1);
            if (wkr == KERN_SUCCESS) {
                report->default_zero_writes++;
                report->writes_ok++;
            } else {
                report->writes_fail++;
                report->last_kr = wkr;
                if (wkr == MACH_SEND_INVALID_DEST || wkr == KERN_INVALID_TASK || wkr == KERN_TERMINATED) {
                    break;
                }
                usleep(500);
            }
        }
        report->phase1_iters = iters;
    }

    report->elapsed_ms = monotonic_ms() - start_ms;
    {
        uint64_t cpu_end_us = thread_cpu_us();
        report->phase1_cpu_us = (cpu_end_us >= cpu_start_us) ? (cpu_end_us - cpu_start_us) : 0ULL;
    }

    uint8_t after_val = 0;
    if (cnwow_vm_read(task, target_addr, &after_val, 1)) {
        report->last_seen_val = after_val;
    }
    report->cvar_val_after = cnwow_int_read_cvar_int_value_at_slot(task, cvar_slot_addr);
    report->ok = (report->writes_ok > 0);
    if (!report->ok) {
        snprintf(report->error, sizeof(report->error),
                 "mach_vm_write 全部失败 (last kr=%d: %s)", report->last_kr, mach_error_string(report->last_kr));
    }

    /* Immediately report Phase 1 completion so UI turns green in <1s */
    if (on_phase1) on_phase1(report, cb_ctx);

    /*
     * Phase 2 — Low-Power Login/Hotfix Re-Registration Guard (up to guard_total_ms, e.g. 20s):
     * Drops to E-core UTILITY QoS and checks shared physical RAM + CVar* once every 50ms (~0.00% CPU).
     * Catches both default-byte resets AND direct [CVar* + 0x14] mutations during login/hotfix.
     * Releases task port and mapping immediately on window end or target exit.
     */
    if (report->ok && guard_total_ms > 0 && is_running_flag(running_flag)) {
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
        uint64_t guard_end_ms = start_ms + (uint64_t)guard_total_ms;
        uint64_t prev_guard_ms = monotonic_ms();
        uint64_t next_liveness_ms = prev_guard_ms + 1000ULL;
        while (is_running_flag(running_flag)) {
            uint64_t now_before = monotonic_ms();
            if (now_before >= guard_end_ms) break;
            uint64_t rem_ms = guard_end_ms - now_before;
            usleep((rem_ms < 50ULL) ? (useconds_t)(rem_ms * 1000ULL) : 50000u);
            if (!is_running_flag(running_flag)) break;
            uint64_t now_after = monotonic_ms();
            bool wake_jump = (now_after > prev_guard_ms && (now_after - prev_guard_ms) > 200ULL);
            prev_guard_ms = now_after;
            if (now_after >= guard_end_ms) break;
            if (now_after >= next_liveness_ms || wake_jump) {
                next_liveness_ms = now_after + 1000ULL;
                if (kill(pid, 0) != 0 && errno == ESRCH) break;
            }
            bool default_reset = false;
            if (remapped && default_ptr) {
                uint8_t v = atomic_load_explicit(default_ptr, memory_order_acquire);
                if (v != 0) {
                    atomic_store_explicit(default_ptr, 0, memory_order_release);
                    report->late_intercepts++;
                    report->default_zero_writes++;
                    report->writes_ok++;
                    default_reset = true;
                }
            } else {
                uint8_t v = 0;
                if (!cnwow_vm_read(task, target_addr, &v, 1)) break;
                if (v != 0) {
                    if (mach_vm_write(task, (mach_vm_address_t)target_addr, (vm_offset_t)(uintptr_t)&zero, 1) == KERN_SUCCESS) {
                        report->late_intercepts++;
                        report->default_zero_writes++;
                        report->writes_ok++;
                        default_reset = true;
                    }
                }
            }

            if (cvar_slot_ptr || cvar_slot_addr != 0) {
                uint64_t cptr = 0;
                if (cvar_slot_ptr) {
                    cptr = atomic_load_explicit(cvar_slot_ptr, memory_order_acquire);
                } else {
                    report->cvar_vm_reads++;
                    if (!cnwow_vm_read(task, cvar_slot_addr, &cptr, sizeof(cptr))) {
                        cptr = 0;
                    }
                }
                if (cnwow_int_is_valid_user_ptr(cptr) &&
                    try_zero_cvar_val(task, cptr, &verified_cptr, &report->cvar_vm_reads) == CVAR_GUARD_ZEROED) {
                    report->writes_ok++;
                    report->cvar_zero_writes++;
                    if (!default_reset) {
                        report->late_intercepts++;
                    }
                }
            }
        }
    }

    if (remapped && local_addr != 0) {
        mach_vm_deallocate(mach_task_self(), local_addr, (mach_vm_size_t)map_size);
    }
    mach_port_deallocate(mach_task_self(), task);
    return report->ok;
}

bool cnwow_pin_uncensor_ex(
    pid_t pid,
    const cnwow_binary_info_t *bin,
    uint64_t rva,
    uint64_t cvar_ptr_rva,
    uint32_t duration_ms,
    uint32_t guard_total_ms,
    const volatile sig_atomic_t *running_flag,
    cnwow_pin_phase1_cb_t on_phase1,
    void *cb_ctx,
    cnwow_pin_report_t *report
) {
    return cnwow_pin_uncensor_inst_ex(
        pid, 0, bin, rva, cvar_ptr_rva, duration_ms, guard_total_ms,
        running_flag, on_phase1, cb_ctx, report
    );
}

bool cnwow_pin_uncensor(
    pid_t pid,
    const cnwow_binary_info_t *bin,
    uint64_t rva,
    uint64_t cvar_ptr_rva,
    uint32_t duration_ms,
    cnwow_pin_report_t *report
) {
    return cnwow_pin_uncensor_ex(pid, bin, rva, cvar_ptr_rva, duration_ms, 0, NULL, NULL, NULL, report);
}
