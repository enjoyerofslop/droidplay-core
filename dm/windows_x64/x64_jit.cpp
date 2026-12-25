// Per-thread dynarmic A64->x64 JIT runtime, re-entrant nested Jit pool,
// Horizon SVC / OBS / Bridge CallSVC dispatcher, and GC thread pause/context bridge.
// SPDX-License-Identifier: MIT

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <array>
#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/config.h>
#include <dynarmic/interface/exclusive_monitor.h>

#include "x64_bridge.h"
#include "x64_jit.h"

extern "C" {
uint64_t svc_dispatch(int num, uint64_t *regs, uint64_t orig_addr);
uint64_t gate_dispatch(uint64_t ret_addr, uint64_t *regs);
void thr_svc_enter(uint64_t *regs, uint64_t pc);
void thr_svc_leave(void);
void guest_clock_read_wait(void);
uint64_t guest_ticks(void);
int dm_sdk_ounce(void);
void dm_thread_returned(void);
}

namespace {

constexpr uint64_t kSentinelAddr = 0x0000'7FFF'FFFE'0000ULL;
constexpr size_t kMaxCores = 128;

static uint32_t encode_svc(uint32_t imm16) {
    return 0xd4000001u | ((imm16 & 0xffffu) << 5);
}

static std::mutex g_jit_mu;
static std::unique_ptr<Dynarmic::ExclusiveMonitor> g_monitor;
static std::atomic<size_t> g_next_core{0};

struct dm_x64_ctx_impl;
static std::vector<dm_x64_ctx_impl*> g_active_ctxs;

// Horizon svc::ThreadContext (arm64, 0x320 bytes -- matches hle_thread.c hz_ctx_t)
struct HzCtx {
    uint64_t r[29], fp, lr, sp, pc;
    uint32_t pstate, pad;
    uint64_t v[32][2];
    uint32_t fpcr, fpsr;
    uint64_t tpidr;
};
static_assert(sizeof(HzCtx) == 0x320, "HzCtx size mismatch");

struct X64Callbacks final : public Dynarmic::A64::UserCallbacks {
    Dynarmic::A64::Jit* jit = nullptr;
    uint64_t* slots = nullptr;  // 0=K18, 1=KTLS, 2=KTLR, 3=KGATE

    std::optional<uint32_t> MemoryReadCode(Dynarmic::A64::VAddr vaddr) override {
        if (vaddr == kSentinelAddr) return encode_svc(DM_X64_SENTINEL_SVC);
        if (vaddr < 0x10000ull || (vaddr & 3ull)) return std::nullopt;
        uint32_t insn = 0;
        std::memcpy(&insn, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), 4);
        return insn;
    }

    uint8_t MemoryRead8(Dynarmic::A64::VAddr vaddr) override {
        uint8_t v = 0; std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), 1); return v;
    }
    uint16_t MemoryRead16(Dynarmic::A64::VAddr vaddr) override {
        uint16_t v = 0; std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), 2); return v;
    }
    uint32_t MemoryRead32(Dynarmic::A64::VAddr vaddr) override {
        uint32_t v = 0; std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), 4); return v;
    }
    uint64_t MemoryRead64(Dynarmic::A64::VAddr vaddr) override {
        uint64_t v = 0; std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), 8); return v;
    }
    Dynarmic::A64::Vector MemoryRead128(Dynarmic::A64::VAddr vaddr) override {
        Dynarmic::A64::Vector v{}; std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), 16); return v;
    }

    void MemoryWrite8(Dynarmic::A64::VAddr vaddr, uint8_t value) override {
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, 1);
    }
    void MemoryWrite16(Dynarmic::A64::VAddr vaddr, uint16_t value) override {
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, 2);
    }
    void MemoryWrite32(Dynarmic::A64::VAddr vaddr, uint32_t value) override {
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, 4);
    }
    void MemoryWrite64(Dynarmic::A64::VAddr vaddr, uint64_t value) override {
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, 8);
    }
    void MemoryWrite128(Dynarmic::A64::VAddr vaddr, Dynarmic::A64::Vector value) override {
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, 16);
    }

    bool MemoryWriteExclusive8(Dynarmic::A64::VAddr vaddr, uint8_t value, uint8_t expected) override {
        return reinterpret_cast<std::atomic<uint8_t>*>(static_cast<uintptr_t>(vaddr))
            ->compare_exchange_strong(expected, value, std::memory_order_acq_rel);
    }
    bool MemoryWriteExclusive16(Dynarmic::A64::VAddr vaddr, uint16_t value, uint16_t expected) override {
        return reinterpret_cast<std::atomic<uint16_t>*>(static_cast<uintptr_t>(vaddr))
            ->compare_exchange_strong(expected, value, std::memory_order_acq_rel);
    }
    bool MemoryWriteExclusive32(Dynarmic::A64::VAddr vaddr, uint32_t value, uint32_t expected) override {
        return reinterpret_cast<std::atomic<uint32_t>*>(static_cast<uintptr_t>(vaddr))
            ->compare_exchange_strong(expected, value, std::memory_order_acq_rel);
    }
    bool MemoryWriteExclusive64(Dynarmic::A64::VAddr vaddr, uint64_t value, uint64_t expected) override {
        return reinterpret_cast<std::atomic<uint64_t>*>(static_cast<uintptr_t>(vaddr))
            ->compare_exchange_strong(expected, value, std::memory_order_acq_rel);
    }
    bool MemoryWriteExclusive128(Dynarmic::A64::VAddr vaddr, Dynarmic::A64::Vector value, Dynarmic::A64::Vector expected) override {
        return __sync_bool_compare_and_swap(
            reinterpret_cast<unsigned __int128*>(static_cast<uintptr_t>(vaddr)),
            *reinterpret_cast<unsigned __int128*>(&expected),
            *reinterpret_cast<unsigned __int128*>(&value));
    }

    void InterpreterFallback(Dynarmic::A64::VAddr pc, size_t num_instructions) override {
        for (size_t i = 0; i < num_instructions; ++i) {
            uint32_t w = MemoryRead32(pc);
            // Handle mrs xN, cntvct_el0 (0xD53BE040 | Rt) if an unrewritten module executes it
            if ((w & 0xFFFFFFE0u) == 0xD53BE040u) {
                uint32_t rt = w & 31u;
                uint64_t t = GetCNTPCT();
                if (rt < 31u) jit->SetRegister(rt, t);
                pc += 4;
                jit->SetPC(pc);
                continue;
            }
            // Handle mrs xN, midr_el1 / revidr_el1 / id_* safely as 0
            if ((w & 0xFFF00000u) == 0xD5300000u) {
                uint32_t rt = w & 31u;
                if (rt < 31u) jit->SetRegister(rt, 0);
                pc += 4;
                jit->SetPC(pc);
                continue;
            }
            std::fprintf(stderr, "[dm] FATAL x64 InterpreterFallback at pc=0x%" PRIx64 " insn=0x%08x\n", pc, w);
            std::fflush(stderr);
            std::abort();
        }
    }

    void CallSVC(uint32_t swi) override {
        if (swi == DM_X64_SENTINEL_SVC) {
            jit->HaltExecution(Dynarmic::HaltReason::UserDefined1);
            return;
        }
        if (swi >= DM_X64_BRIDGE_BASE) {
            auto x = jit->GetRegisters();
            auto v = jit->GetVectors();
            uint64_t sp = jit->GetSP();
            // Keep K18 slot synced with guest x18 in case any host code inspects dm_slot_get(g_key18)
            slots[0] = x[18];
            uint64_t v_raw[32][2];
            std::memcpy(v_raw, v.data(), sizeof v_raw);
            dm_x64_bridge_dispatch(swi - DM_X64_BRIDGE_BASE, x.data(), v_raw, sp);
            jit->SetRegisters(x);
            std::memcpy(v.data(), v_raw, sizeof v_raw);
            jit->SetVectors(v);
            return;
        }

        // Build 800-byte entry.S-compatible register frame so svc_dispatch / gate_dispatch /
        // hle_thread.c ctx_fill / hle_svc.c guest_caller work identically to ARM64!
        // Layout (entry.S):
        //   +0   (regs[0..30]): x0..x30
        //   +256 (regs[32..95]): q0..q31
        //   +768 (regs[96]): nzcv / pstate
        //   +776 (regs[97]): fpsr
        //   +784 (regs[98]): fpcr
        //   +792 (regs[99]): pointer to [saved_fp, saved_lr] (for guest_caller)
        alignas(16) uint64_t frame[100] = {};
        auto x = jit->GetRegisters();
        auto v = jit->GetVectors();
        uint64_t sp = jit->GetSP();
        uint64_t pc = jit->GetPC();  // already advanced past the svc instruction
        slots[0] = x[18];

        std::memcpy(frame, x.data(), 31 * sizeof(uint64_t));
        std::memcpy(frame + 32, v.data(), 32 * 16);
        frame[96] = jit->GetPstate();
        frame[97] = jit->GetFpsr();
        frame[98] = jit->GetFpcr();
        uint64_t fake_pushed[2] = { x[29], x[30] };
        frame[99] = reinterpret_cast<uintptr_t>(fake_pushed);

        if (swi == DM_X64_GATE_SVC) {
            gate_dispatch(pc, frame);
        } else {
            thr_svc_enter(frame, pc - 4);
            svc_dispatch(static_cast<int>(swi), frame, pc - 4);
            thr_svc_leave();
        }

        // Write modified x0..x29 back (preserve x30 unless gate_dispatch/svc modified it? Wait: entry.S
        // restores x0..x28 and keeps x29/x30 untouched; OBS_STDALLOC_INIT modifies x2, SVC writes x0..x8).
        for (size_t i = 0; i < 29; ++i) x[i] = frame[i];
        jit->SetRegisters(x);
        jit->SetSP(sp);
        slots[0] = x[18];
    }

    void ExceptionRaised(Dynarmic::A64::VAddr pc, Dynarmic::A64::Exception exception) override {
        if (exception == Dynarmic::A64::Exception::Yield ||
            exception == Dynarmic::A64::Exception::WaitForEvent ||
            exception == Dynarmic::A64::Exception::WaitForInterrupt ||
            exception == Dynarmic::A64::Exception::SendEvent ||
            exception == Dynarmic::A64::Exception::SendEventLocal) {
            SwitchToThread();
            return;
        }
        std::fprintf(stderr, "[dm] FATAL x64 ExceptionRaised(%d) at pc=0x%" PRIx64 " lr=0x%" PRIx64 " sp=0x%" PRIx64 "\n",
                     static_cast<int>(exception), pc, jit->GetRegister(30), jit->GetSP());
        std::fflush(stderr);
        std::abort();
    }

    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return 1000000; }
    uint64_t GetCNTPCT() override {
        guest_clock_read_wait();
        return guest_ticks();
    }
};

static Dynarmic::ExclusiveMonitor* get_monitor() {
    std::lock_guard<std::mutex> lk(g_jit_mu);
    if (!g_monitor) g_monitor = std::make_unique<Dynarmic::ExclusiveMonitor>(kMaxCores);
    return g_monitor.get();
}

static std::unique_ptr<Dynarmic::A64::Jit> create_jit(X64Callbacks& cb, size_t core_id, size_t cache_mb) {
    Dynarmic::A64::UserConfig conf{};
    conf.callbacks = &cb;
    conf.processor_id = core_id % kMaxCores;
    conf.global_monitor = get_monitor();
    conf.tpidr_el0 = &cb.slots[1];
    conf.tpidrro_el0 = &cb.slots[2];
    conf.cntfrq_el0 = dm_sdk_ounce() ? 31250000u : 19200000u;
    conf.wall_clock_cntpct = true;
    conf.enable_cycle_counting = false;
    conf.code_cache_size = cache_mb * 1024 * 1024;
    conf.fastmem_pointer = static_cast<uintptr_t>(0);
    conf.fastmem_address_space_bits = 48;
    conf.silently_mirror_fastmem = true;
    conf.recompile_on_fastmem_failure = true;
    conf.fastmem_exclusive_access = false;
    auto jit = std::make_unique<Dynarmic::A64::Jit>(conf);
    cb.jit = jit.get();
    return jit;
}

struct dm_x64_ctx_impl {
    size_t core_id = 0;
    X64Callbacks cb;
    std::unique_ptr<Dynarmic::A64::Jit> jit;
    // Page-aligned 2 MiB guest stack for the host main thread (Horizon svcQueryMemory requires 4 KiB alignment)
    uint8_t* main_guest_stack = nullptr;
    size_t main_guest_stack_size = 0;
    uint64_t main_guest_sp = 0;
    ~dm_x64_ctx_impl() { if (main_guest_stack) VirtualFree(main_guest_stack, 0, MEM_RELEASE); }
    // Active nested JIT during re-entrant host->guest calls
    Dynarmic::A64::Jit* active_jit = nullptr;
    std::atomic<bool> in_guest{false};
    bool thread_exited = false;
};

// Pool of reusable nested Jits for re-entrant host->guest calls (CreateSystemEvent, IsMounted, etc.)
struct NestedJit {
    size_t core_id = 0;
    X64Callbacks cb;
    std::unique_ptr<Dynarmic::A64::Jit> jit;
    uint64_t dummy_slots[4] = {};
};
static std::mutex g_nest_mu;
static std::vector<std::unique_ptr<NestedJit>> g_nest_pool;

static std::unique_ptr<NestedJit> borrow_nested(uint64_t* slots) {
    std::unique_ptr<NestedJit> nj;
    {
        std::lock_guard<std::mutex> lk(g_nest_mu);
        if (!g_nest_pool.empty()) {
            nj = std::move(g_nest_pool.back());
            g_nest_pool.pop_back();
        }
    }
    if (!nj) {
        nj = std::make_unique<NestedJit>();
        nj->core_id = g_next_core.fetch_add(1);
        nj->cb.slots = nj->dummy_slots;
        nj->jit = create_jit(nj->cb, nj->core_id, 16);
    }
    // Note: dynarmic bakes conf.tpidr_el0 / tpidrro_el0 pointers into JIT code at construction time,
    // so we copy slots[1..2] into nj->dummy_slots before Run() and copy back after!
    nj->dummy_slots[0] = slots[0];
    nj->dummy_slots[1] = slots[1];
    nj->dummy_slots[2] = slots[2];
    nj->dummy_slots[3] = slots[3];
    return nj;
}

static void return_nested(std::unique_ptr<NestedJit> nj, uint64_t* slots) {
    slots[0] = nj->dummy_slots[0];
    slots[1] = nj->dummy_slots[1];
    // tpidrro_el0 is read-only for guest
    std::lock_guard<std::mutex> lk(g_nest_mu);
    if (g_nest_pool.size() < 8) g_nest_pool.push_back(std::move(nj));
}

static thread_local std::unique_ptr<dm_x64_ctx_impl> t_ctx;

static void run_loop(dm_x64_ctx_impl* ctx, Dynarmic::A64::Jit& jit, bool stop_on_sentinel) {
    Dynarmic::A64::Jit* prev_active = ctx->active_jit;
    ctx->active_jit = &jit;
    ctx->in_guest.store(true, std::memory_order_release);
    for (;;) {
        auto hr = jit.Run();
        if (Has(hr, Dynarmic::HaltReason::UserDefined3)) {
            jit.ClearHalt(Dynarmic::HaltReason::UserDefined3);
            break;
        }
        if (stop_on_sentinel && Has(hr, Dynarmic::HaltReason::UserDefined1)) {
            jit.ClearHalt(Dynarmic::HaltReason::UserDefined1);
            break;
        }
        if (Has(hr, Dynarmic::HaltReason::UserDefined2)) {
            jit.ClearHalt(Dynarmic::HaltReason::UserDefined2);
            ctx->in_guest.store(false, std::memory_order_release);
            dm_x64_check_pause_point();
            ctx->in_guest.store(true, std::memory_order_release);
            continue;
        }
        if (Has(hr, Dynarmic::HaltReason::CacheInvalidation)) {
            jit.ClearHalt(Dynarmic::HaltReason::CacheInvalidation);
            continue;
        }
        if (hr == Dynarmic::HaltReason::Step) continue;
        std::fprintf(stderr, "[dm] FATAL x64 unexpected HaltReason=0x%x pc=0x%" PRIx64 "\n",
                     static_cast<unsigned>(hr), jit.GetPC());
        std::fflush(stderr);
        std::abort();
    }
    ctx->in_guest.store(false, std::memory_order_release);
    ctx->active_jit = prev_active;
}

}  // namespace

extern "C" {

void dm_x64_thread_init(void) {
    if (t_ctx) return;
    auto ctx = std::make_unique<dm_x64_ctx_impl>();
    ctx->core_id = g_next_core.fetch_add(1);
    ctx->cb.slots = dm_x64_slots_ptr();
    ctx->jit = create_jit(ctx->cb, ctx->core_id, 64);
    {
        std::lock_guard<std::mutex> lk(g_jit_mu);
        g_active_ctxs.push_back(ctx.get());
    }
    t_ctx = std::move(ctx);
}

void dm_x64_thread_fini(void) {
    if (!t_ctx) return;
    dm_x64_ctx_impl* raw = t_ctx.get();
    {
        std::lock_guard<std::mutex> lk(g_jit_mu);
        for (size_t i = 0; i < g_active_ctxs.size(); ++i) {
            if (g_active_ctxs[i] == raw) {
                g_active_ctxs[i] = g_active_ctxs.back();
                g_active_ctxs.pop_back();
                break;
            }
        }
    }
    t_ctx.reset();
}

dm_x64_ctx_t* dm_x64_current_ctx(void) {
    if (!t_ctx) dm_x64_thread_init();
    return reinterpret_cast<dm_x64_ctx_t*>(t_ctx.get());
}

void dm_x64_thread_exit(void) {
    if (!t_ctx) return;
    t_ctx->thread_exited = true;
    auto* j = t_ctx->active_jit ? t_ctx->active_jit : t_ctx->jit.get();
    if (j) j->HaltExecution(Dynarmic::HaltReason::UserDefined3);
}

void dm_x64_thread_enter(uint64_t entry, uint64_t arg, uint64_t stack_top) {
    if (!t_ctx) dm_x64_thread_init();
    auto* ctx = t_ctx.get();
    ctx->thread_exited = false;
    auto& jit = *ctx->jit;
    jit.Reset();
    jit.SetRegister(0, arg);
    jit.SetRegister(18, ctx->cb.slots[0]);
    jit.SetRegister(29, 0);
    jit.SetRegister(30, kSentinelAddr);
    jit.SetSP(stack_top & ~15ull);
    jit.SetPC(entry);
    run_loop(ctx, jit, true);
    if (ctx->thread_exited) {
        dm_x64_thread_fini();
        return;
    }
    dm_thread_returned();
}

static uint64_t ensure_main_stack(dm_x64_ctx_impl* ctx) {
    if (!ctx->main_guest_stack) {
        ctx->main_guest_stack_size = 8 * 1024 * 1024;
        ctx->main_guest_stack = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, ctx->main_guest_stack_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!ctx->main_guest_stack) std::abort();
        ctx->main_guest_sp = (reinterpret_cast<uintptr_t>(ctx->main_guest_stack + ctx->main_guest_stack_size) - 64u) & ~15ull;
    }
    return ctx->main_guest_sp;
}

static uint64_t push_stack_args(uint64_t sp, const uint64_t* args, int nargs) {
    if (nargs <= 8) return sp & ~15ull;
    int extra = nargs - 8;
    size_t bytes = (static_cast<size_t>(extra) * 8u + 15u) & ~15ull;
    sp = (sp - bytes) & ~15ull;
    uint64_t* dst = reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(sp));
    for (int i = 0; i < extra; ++i) dst[i] = args[8 + i];
    return sp;
}

uint64_t dm_x64_call_guest_ex(uint64_t fn, const uint64_t* args, int nargs,
                              uint64_t x8_in, uint64_t* x1_out) {
    if (!t_ctx) dm_x64_thread_init();
    auto* ctx = t_ctx.get();

    if (!ctx->jit->IsExecuting()) {
        auto& jit = *ctx->jit;
        uint64_t sp = push_stack_args(ensure_main_stack(ctx), args, nargs);
        jit.SetSP(sp);
        for (int i = 0; i < nargs && i < 8; ++i) jit.SetRegister(static_cast<size_t>(i), args[i]);
        if (x8_in) jit.SetRegister(8, x8_in);
        jit.SetRegister(18, ctx->cb.slots[0]);
        jit.SetRegister(29, 0);
        jit.SetRegister(30, kSentinelAddr);
        jit.SetPC(fn);
        run_loop(ctx, jit, true);
        ctx->cb.slots[0] = jit.GetRegister(18);
        if (x1_out) *x1_out = jit.GetRegister(1);
        return jit.GetRegister(0);
    }

    // Re-entrant host->guest call from inside CallSVC! Borrow a nested Jit.
    auto* outer_jit = ctx->active_jit ? ctx->active_jit : ctx->jit.get();
    auto nj = borrow_nested(ctx->cb.slots);
    auto& jit = *nj->jit;
    jit.Reset();
    uint64_t nested_sp = push_stack_args((outer_jit->GetSP() - 512u) & ~15ull, args, nargs);
    jit.SetSP(nested_sp);
    for (int i = 0; i < nargs && i < 8; ++i) jit.SetRegister(static_cast<size_t>(i), args[i]);
    if (x8_in) jit.SetRegister(8, x8_in);
    jit.SetRegister(18, outer_jit->GetRegister(18));
    jit.SetRegister(29, outer_jit->GetRegister(29));
    jit.SetRegister(30, kSentinelAddr);
    jit.SetPC(fn);
    run_loop(ctx, jit, true);
    uint64_t ret = jit.GetRegister(0);
    if (x1_out) *x1_out = jit.GetRegister(1);
    outer_jit->SetRegister(18, jit.GetRegister(18));
    return_nested(std::move(nj), ctx->cb.slots);
    return ret;
}

uint64_t dm_x64_call_guest(uint64_t fn, int nargs,
                           uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    uint64_t args[8] = {a0, a1, a2, a3, a4, a5, a6, a7};
    return dm_x64_call_guest_ex(fn, args, nargs, 0, nullptr);
}

void dm_x64_icache_invalidate(void* addr, size_t len) {
    if (!addr || !len) return;
    uint64_t a = reinterpret_cast<uintptr_t>(addr);
    std::lock_guard<std::mutex> lk(g_jit_mu);
    for (auto* ctx : g_active_ctxs) {
        if (ctx && ctx->jit) ctx->jit->InvalidateCacheRange(a, len);
    }
}

void dm_x64_request_halt(dm_x64_ctx_t* c) {
    if (!c) return;
    auto* ctx = reinterpret_cast<dm_x64_ctx_impl*>(c);
    auto* j = ctx->active_jit ? ctx->active_jit : ctx->jit.get();
    if (j) j->HaltExecution(Dynarmic::HaltReason::UserDefined2);
}

void dm_x64_clear_halt(dm_x64_ctx_t* c) {
    if (!c) return;
    auto* ctx = reinterpret_cast<dm_x64_ctx_impl*>(c);
    auto* j = ctx->active_jit ? ctx->active_jit : ctx->jit.get();
    if (j) j->ClearHalt(Dynarmic::HaltReason::UserDefined2);
}

int dm_x64_snapshot_context(dm_x64_ctx_t* c, void* hz_ctx_out) {
    if (!c || !hz_ctx_out) return 0;
    auto* ctx = reinterpret_cast<dm_x64_ctx_impl*>(c);
    auto* j = ctx->active_jit ? ctx->active_jit : ctx->jit.get();
    if (!j) return 0;
    HzCtx o{};
    auto x = j->GetRegisters();
    auto v = j->GetVectors();
    for (size_t i = 0; i < 29; ++i) o.r[i] = x[i];
    o.fp = x[29];
    o.lr = x[30];
    o.sp = j->GetSP();
    o.pc = j->GetPC();
    o.pstate = j->GetPstate();
    std::memcpy(o.v, v.data(), sizeof o.v);
    o.fpcr = j->GetFpcr();
    o.fpsr = j->GetFpsr();
    o.tpidr = ctx->cb.slots ? ctx->cb.slots[1] : 0;
    std::memcpy(hz_ctx_out, &o, sizeof o);
    return 1;
}

uint64_t dm_x64_current_pc(void) {
    if (!t_ctx) return 0;
    auto* j = t_ctx->active_jit ? t_ctx->active_jit : t_ctx->jit.get();
    return j ? j->GetPC() : 0;
}
uint64_t dm_x64_current_sp(void) {
    if (!t_ctx) return 0;
    auto* j = t_ctx->active_jit ? t_ctx->active_jit : t_ctx->jit.get();
    return j ? j->GetSP() : 0;
}
uint64_t dm_x64_current_fp(void) {
    if (!t_ctx) return 0;
    auto* j = t_ctx->active_jit ? t_ctx->active_jit : t_ctx->jit.get();
    return j ? j->GetRegister(29) : 0;
}

int dm_x64_main_guest_stack(void** top_out, size_t* size_out) {
    if (!t_ctx || !t_ctx->main_guest_stack) return 0;
    if (top_out) *top_out = t_ctx->main_guest_stack + t_ctx->main_guest_stack_size;
    if (size_out) *size_out = t_ctx->main_guest_stack_size;
    return 1;
}

}  // extern "C"
