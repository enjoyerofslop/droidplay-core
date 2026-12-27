// AAPCS64 <-> Win64 x64 host-call bridge & constructor-backed HLE/FORCE/NVN registries.
// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Bridge SVC immediate layout (16-bit SVC imm inside dynarmic):
//   0x0000 .. 0x00FF : Horizon kernel SVCs -> svc_dispatch()
//   0x3FFE           : Rewriter OBS / SPIN gate -> gate_dispatch()
//   0x4000 .. 0x7FFE : 8-byte guest bridge trampolines (`svc #(0x4000+id); ret`)
//   0x7FFF           : Host->Guest return sentinel -> HaltExecution(UserDefined1)
#define DM_X64_GATE_SVC     0x3FFEu
#define DM_X64_BRIDGE_BASE  0x4000u
#define DM_X64_SENTINEL_SVC 0x7FFFu
#define DM_X64_MAX_BRIDGES  16380u

// Adapter signature: receives host function pointer, guest GP x0..x30, guest SIMD v0..v31, and guest SP.
typedef void (*dm_x64_adapt_fn)(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp);

// Built-in generic GP adapters (0..8 GP args in x0..x7, or 9..12 GP args reading sp[0..3]).
void dm_x64_adapt_gp8(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp);
void dm_x64_adapt_gp12(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp);

// Registration called by __attribute__((constructor)) macros in hle.h / hle_table.c / hle_nvn.c.
void dm_x64_reg_hle(const char *name, void *fn);
void dm_x64_reg_force(const char *name, void *fn, const char *why);
void dm_x64_reg_nvn(const char *name, void *fn);

// Return a guest-callable 8-byte ARM64 trampoline address for a host function / unimpl stub / NVN slot.
uint64_t dm_x64_bridge_for_host(const char *name, void *fn);
uint64_t dm_x64_bridge_for_unimpl(unsigned stub_idx);
void dm_x64_nvn_tramps_init(void);

// Called from x64_jit.cpp CallSVC when swi is in [DM_X64_BRIDGE_BASE, DM_X64_SENTINEL_SVC).
void dm_x64_bridge_dispatch(uint32_t bridge_id, uint64_t *x, uint64_t (*v)[2], uint64_t sp);

// Access the active guest LR / X8 during a host bridge call (for dm_bigstack_caller / h_prepo_Send).
uint64_t dm_x64_current_lr(void);
uint64_t dm_x64_current_x8(void);

#ifdef __cplusplus
}
#endif
