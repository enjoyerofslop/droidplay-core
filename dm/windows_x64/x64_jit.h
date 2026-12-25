// C interface to the per-thread dynarmic A64->x64 JIT runtime.
// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Opaque per-thread JIT context handle (stored on thr_t or TLS).
typedef struct dm_x64_ctx dm_x64_ctx_t;

// Initialize/destroy the calling thread's dynarmic JIT and slot pointers (KTLS/KTLR).
void dm_x64_thread_init(void);
void dm_x64_thread_fini(void);
dm_x64_ctx_t *dm_x64_current_ctx(void);

// Slot storage backing dm_slot_get / dm_slot_set on Windows x64:
//   0 = K18, 1 = KTLS (dynarmic tpidr_el0), 2 = KTLR (dynarmic tpidrro_el0), 3 = KGATE.
uint64_t *dm_x64_slots_ptr(void);

// Start a newly spawned Horizon guest thread (returns cleanly when guest exits via svcExitThread).
void dm_x64_thread_enter(uint64_t entry, uint64_t arg, uint64_t stack_top);
void dm_x64_thread_exit(void);

// Host -> Guest synchronous call (supports re-entry from inside CallSVC via a nested Jit).
// Passes args[0..min(nargs,8)-1] in x0..x7 and args[8..nargs-1] on the guest stack (8-byte slots).
// If x8_in != 0, loads x8 before entry (for AAPCS64 indirect struct return).
// If x1_out != NULL, receives x1 on return (for 16-byte struct return in x0:x1).
uint64_t dm_x64_call_guest_ex(uint64_t fn, const uint64_t *args, int nargs,
                              uint64_t x8_in, uint64_t *x1_out);

uint64_t dm_x64_call_guest(uint64_t fn, int nargs,
                           uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7);

static inline uint64_t dm_x64_call0(const void *fn) {
    return dm_x64_call_guest_ex((uint64_t)(uintptr_t)fn, NULL, 0, 0, NULL);
}
static inline uint64_t dm_x64_call1(const void *fn, uint64_t a0) {
    uint64_t a[1] = {a0}; return dm_x64_call_guest_ex((uint64_t)(uintptr_t)fn, a, 1, 0, NULL);
}
static inline uint64_t dm_x64_call2(const void *fn, uint64_t a0, uint64_t a1) {
    uint64_t a[2] = {a0, a1}; return dm_x64_call_guest_ex((uint64_t)(uintptr_t)fn, a, 2, 0, NULL);
}
static inline uint64_t dm_x64_call3(const void *fn, uint64_t a0, uint64_t a1, uint64_t a2) {
    uint64_t a[3] = {a0, a1, a2}; return dm_x64_call_guest_ex((uint64_t)(uintptr_t)fn, a, 3, 0, NULL);
}
static inline uint64_t dm_x64_call4(const void *fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    uint64_t a[4] = {a0, a1, a2, a3}; return dm_x64_call_guest_ex((uint64_t)(uintptr_t)fn, a, 4, 0, NULL);
}
static inline uint64_t dm_x64_call5(const void *fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    uint64_t a[5] = {a0, a1, a2, a3, a4}; return dm_x64_call_guest_ex((uint64_t)(uintptr_t)fn, a, 5, 0, NULL);
}
static inline uint64_t dm_x64_call6(const void *fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    uint64_t a[6] = {a0, a1, a2, a3, a4, a5}; return dm_x64_call_guest_ex((uint64_t)(uintptr_t)fn, a, 6, 0, NULL);
}
static inline uint64_t dm_x64_call7(const void *fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
    uint64_t a[7] = {a0, a1, a2, a3, a4, a5, a6}; return dm_x64_call_guest_ex((uint64_t)(uintptr_t)fn, a, 7, 0, NULL);
}
static inline uint64_t dm_x64_call8(const void *fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    uint64_t a[8] = {a0, a1, a2, a3, a4, a5, a6, a7}; return dm_x64_call_guest_ex((uint64_t)(uintptr_t)fn, a, 8, 0, NULL);
}
static inline uint64_t dm_x64_call_n(const void *fn, const uint64_t *args, int nargs) {
    return dm_x64_call_guest_ex((uint64_t)(uintptr_t)fn, args, nargs, 0, NULL);
}
static inline uint64_t dm_x64_call_x8(const void *fn, void *x8_out, const uint64_t *args, int nargs) {
    return dm_x64_call_guest_ex((uint64_t)(uintptr_t)fn, args, nargs, (uint64_t)(uintptr_t)x8_out, NULL);
}
static inline uint64_t dm_x64_call_pair(const void *fn, uint64_t *x1_out, const uint64_t *args, int nargs) {
    return dm_x64_call_guest_ex((uint64_t)(uintptr_t)fn, args, nargs, 0, x1_out);
}

// Re-entrant float/struct guest calls if ever needed, plus JIT cache invalidation & thread pause/context.
void dm_x64_icache_invalidate(void *addr, size_t len);
void dm_x64_request_halt(dm_x64_ctx_t *ctx);
void dm_x64_clear_halt(dm_x64_ctx_t *ctx);
// Snapshot guest registers into Horizon svc::ThreadContext (0x320 bytes layout in hle_thread.c).
int dm_x64_snapshot_context(dm_x64_ctx_t *ctx, void *hz_ctx_out);
// Pause / resume callback hooks for hle_thread.c SetThreadActivity on x64.
void dm_x64_check_pause_point(void);

// Current guest PC / SP / FP / LR for diagnostics & crash logs.
uint64_t dm_x64_current_pc(void);
uint64_t dm_x64_current_sp(void);
uint64_t dm_x64_current_fp(void);
int dm_x64_main_guest_stack(void **top_out, size_t *size_out);

#ifdef __cplusplus
}
#endif
