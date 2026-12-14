#ifndef CNWOW_CORE_INTERNAL_H
#define CNWOW_CORE_INTERNAL_H

#include "mach_patcher.h"

/*
 * Internal module boundaries for core/ (strict one-way layered architecture):
 *
 *   Layer 0 — core/proc_macho.c
 *     SIP check, flavor detection, Config.wtf streaming parser, process discovery,
 *     disk & live-memory Mach-O parsing/identity gate, and Mach VM base I/O.
 *     MUST NOT depend on arm64_calibrate.c, uncensor_pin.c, or retail_locale.c.
 *
 *   Layer 1a — core/arm64_calibrate.c (strictly READ-ONLY)
 *     ARM64 instruction decoding, stack-canary & cross-function constructor proof,
 *     and overrideArchive auto-calibration.
 *     MUST NOT perform any memory writes (no mach_vm_write / mach_vm_remap).
 *
 *   Layer 1b — core/uncensor_pin.c
 *     CVar* ownership/value guards, mach_vm_remap shared-RAM direct write,
 *     and 20s Phase-2 uncensor guard loop.
 *     MUST NOT include ARM64 calibration or Retail DB2 scanning logic.
 *
 *   Layer 1c — core/retail_locale.c
 *     Retail (_retail_) 12.0 pure macOS-native g_LocaleDB direct pointer engine
 *     (zero NEON, zero full-heap scanning, zero mach_vm_region/mach_vm_remap).
 *     MUST NOT reference ARM64 calibration or CVar* uncensor state.
 *
 * Keep this internal header minimal so compiler visibility enforces module isolation.
 */

/* 64-bit macOS (arm64) enforces a 4 GB __PAGEZERO segment (0x0 .. 0x100000000).
 * No valid user-space Mach-O or heap pointer can ever exist below 0x100000000ULL;
 * using macOS's native 4 GB floor excludes 32-bit scalar fields such as IEEE-754
 * float load_factor 1.0f (0x000000003F800000) inside Retail g_LocaleDB. */
static inline bool cnwow_int_is_valid_user_ptr(uint64_t ptr) {
    return (ptr >= 0x100000000ULL && ptr < 0x0001000000000000ULL && (ptr & 7ULL) == 0ULL);
}

/* Read & validate current integer value of overrideArchive CVar* at cvar_slot_addr (-1 if invalid). */
int32_t cnwow_int_read_cvar_int_value_at_slot(mach_port_t task, uint64_t cvar_slot_addr);

#endif /* CNWOW_CORE_INTERNAL_H */
