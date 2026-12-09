// Phase W2.0 Spike: verify all 5 core invariants for droidplay-core's Windows 11 x64 dynarmic host:
//   1A. Pure ARM64 computation (loop + recursive stack/BL) with fastmem_pointer = 0 (1:1 host address space)
//   1B. Real ARM64 function from an actual Switch game NSO module (MOD0 -> DT_SYMTAB -> strlen/strcmp)
//   2.  System registers (tpidrro_el0, tpidr_el0, x18, cntpct_el0) + SVC #0x21 callback & register writeback
//   3.  8-byte bridge trampolines (`svc #(0x4000+id); ret`) covering >8 stack args, float args/return,
//       and re-entrant host->guest callbacks via a nested Jit with sentinel LR
//   4.  Multi-threaded dynarmic::A64::Jit with shared ExclusiveMonitor (4 pthreads x 25,000 ldaxr/stlxr)
//   5.  Windows Vectored Exception Handler (VEH) intercepting fastmem writes to PAGE_READONLY memory
//       (nvn_dirty.c write-protect tracking model) and resuming cleanly with EXCEPTION_CONTINUE_EXECUTION
//
// SPDX-License-Identifier: MIT

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <pthread.h>

#include <atomic>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/config.h>
#include <dynarmic/interface/exclusive_monitor.h>

namespace {

constexpr uint64_t kSentinelAddr = 0x0000'7FFF'FFFE'0000ULL;
constexpr uint32_t kBridgeSvcBase = 0x4000u;
constexpr uint32_t kSentinelSvc = 0x7FFFu;

// Assembled with `clang -target arm64`:
//   0x000: fn_sum(n)
//   0x024: fn_fib(n)
//   0x064: fn_sysregs(tls_val, x18_val)
//   0x098: fn_bridge_caller(bridge_gp10, bridge_float, bridge_reentrant, guest_cb)
//   0x138: fn_guest_cb(v)
//   0x140: fn_atomic_inc(ptr, count)
//   0x160: fn_write_ro(ptr, val)
static const uint32_t kSpikeCode[] = {
    0xd2800001u, 0xd2800022u, 0xeb00005fu, 0x5400008cu, 0x8b020021u, 0x91000442u,
    0x17fffffcu, 0xaa0103e0u, 0xd65f03c0u, 0xf100041fu, 0x540001cdu, 0xa9be7bfdu,
    0x910003fdu, 0xa90153f3u, 0xaa0003f3u, 0xd1000660u, 0x97fffff9u, 0xaa0003f4u,
    0xd1000a60u, 0x97fffff6u, 0x8b140000u, 0xa94153f3u, 0xa8c27bfdu, 0xd65f03c0u,
    0xd65f03c0u, 0xd53bd062u, 0xf940fc43u, 0xd51bd040u, 0xd53bd044u, 0xaa0103f2u,
    0xd53be025u, 0xaa0303e0u, 0xaa0403e1u, 0xaa0503e2u, 0xd4000421u, 0xca120020u,
    0xca030000u, 0xd65f03c0u, 0xa9bc7bfdu, 0x910003fdu, 0xa90153f3u, 0xa9025bf5u,
    0xaa0003f3u, 0xaa0103f4u, 0xaa0203f5u, 0xaa0303f6u, 0xd10043ffu, 0xd2800129u,
    0xd280014au, 0xa9002be9u, 0xd2800020u, 0xd2800041u, 0xd2800062u, 0xd2800083u,
    0xd28000a4u, 0xd28000c5u, 0xd28000e6u, 0xd2800107u, 0xd63f0260u, 0x910043ffu,
    0xf9001be0u, 0xd2824680u, 0x1e209000u, 0x1e219001u, 0xd63f0280u, 0x9e380009u,
    0xf9401beau, 0x8b09014au, 0xf9001beau, 0xaa1603e0u, 0xd28002a1u, 0xd63f02a0u,
    0xf9401beau, 0x8b000140u, 0xa9425bf5u, 0xa94153f3u, 0xa8c47bfdu, 0xd65f03c0u,
    0xd37ff800u, 0xd65f03c0u, 0xb40000e1u, 0xc85ffc02u, 0x91000442u, 0xc803fc02u,
    0x35ffffa3u, 0xd1000421u, 0xb5ffff61u, 0xd65f03c0u, 0xf9000001u, 0xf9400000u,
    0xd65f03c0u,
};

constexpr size_t kOffSum = 0x000;
constexpr size_t kOffFib = 0x024;
constexpr size_t kOffSysregs = 0x064;
constexpr size_t kOffBridgeCaller = 0x098;
constexpr size_t kOffGuestCb = 0x138;
constexpr size_t kOffAtomicInc = 0x140;
constexpr size_t kOffWriteRo = 0x160;

// 8-byte bridge trampoline: svc #(0x4000 + id); ret
struct BridgeTramp {
    uint32_t svc_insn;
    uint32_t ret_insn;
};
static BridgeTramp g_tramps[16];

static uint32_t encode_svc(uint32_t imm16) {
    return 0xd4000001u | ((imm16 & 0xffffu) << 5);
}

// Host C functions exercised via the bridge:
static uint64_t host_gp10(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                          uint64_t a8, uint64_t a9) {
    return a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7 + a8 + a9;
}

static float host_float_add(uint64_t tag, float a, float b) {
    if (tag != 0x1234u) return -999.0f;
    return a + b;
}

struct SpikeEnv;
static thread_local SpikeEnv* t_env = nullptr;

static uint64_t call_guest_reentrant(uint64_t guest_fn, uint64_t arg0);

static uint64_t host_reentrant(uint64_t guest_cb, uint64_t v) {
    uint64_t r = call_guest_reentrant(guest_cb, v);
    return r + 100u;
}

struct SpikeEnv final : public Dynarmic::A64::UserCallbacks {
    Dynarmic::A64::Jit* jit = nullptr;
    Dynarmic::ExclusiveMonitor* monitor = nullptr;
    size_t core_id = 0;
    uint64_t tpidr_el0 = 0;
    uint64_t tpidrro_el0 = 0;
    uint64_t svc21_x0 = 0;
    uint64_t svc21_x1 = 0;
    uint64_t svc21_x2 = 0;
    uint64_t cntpct_val = 0x0000'0001'2345'6789ULL;
    uint64_t fallback_mem_reads = 0;
    uint64_t fallback_mem_writes = 0;

    std::optional<std::uint32_t> MemoryReadCode(Dynarmic::A64::VAddr vaddr) override {
        if (vaddr == kSentinelAddr) {
            return encode_svc(kSentinelSvc);
        }
        uint32_t insn = 0;
        std::memcpy(&insn, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), 4);
        return insn;
    }

    uint8_t MemoryRead8(Dynarmic::A64::VAddr vaddr) override {
        fallback_mem_reads++;
        uint8_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), 1);
        return v;
    }
    uint16_t MemoryRead16(Dynarmic::A64::VAddr vaddr) override {
        fallback_mem_reads++;
        uint16_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), 2);
        return v;
    }
    uint32_t MemoryRead32(Dynarmic::A64::VAddr vaddr) override {
        fallback_mem_reads++;
        uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), 4);
        return v;
    }
    uint64_t MemoryRead64(Dynarmic::A64::VAddr vaddr) override {
        fallback_mem_reads++;
        uint64_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), 8);
        return v;
    }
    Dynarmic::A64::Vector MemoryRead128(Dynarmic::A64::VAddr vaddr) override {
        fallback_mem_reads++;
        Dynarmic::A64::Vector v{};
        std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(vaddr)), 16);
        return v;
    }

    void MemoryWrite8(Dynarmic::A64::VAddr vaddr, uint8_t value) override {
        fallback_mem_writes++;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, 1);
    }
    void MemoryWrite16(Dynarmic::A64::VAddr vaddr, uint16_t value) override {
        fallback_mem_writes++;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, 2);
    }
    void MemoryWrite32(Dynarmic::A64::VAddr vaddr, uint32_t value) override {
        fallback_mem_writes++;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, 4);
    }
    void MemoryWrite64(Dynarmic::A64::VAddr vaddr, uint64_t value) override {
        fallback_mem_writes++;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, 8);
    }
    void MemoryWrite128(Dynarmic::A64::VAddr vaddr, Dynarmic::A64::Vector value) override {
        fallback_mem_writes++;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)), &value, 16);
    }

    bool MemoryWriteExclusive8(Dynarmic::A64::VAddr vaddr, uint8_t value, uint8_t expected) override {
        auto* p = reinterpret_cast<std::atomic<uint8_t>*>(static_cast<uintptr_t>(vaddr));
        return p->compare_exchange_strong(expected, value, std::memory_order_acq_rel);
    }
    bool MemoryWriteExclusive16(Dynarmic::A64::VAddr vaddr, uint16_t value, uint16_t expected) override {
        auto* p = reinterpret_cast<std::atomic<uint16_t>*>(static_cast<uintptr_t>(vaddr));
        return p->compare_exchange_strong(expected, value, std::memory_order_acq_rel);
    }
    bool MemoryWriteExclusive32(Dynarmic::A64::VAddr vaddr, uint32_t value, uint32_t expected) override {
        auto* p = reinterpret_cast<std::atomic<uint32_t>*>(static_cast<uintptr_t>(vaddr));
        return p->compare_exchange_strong(expected, value, std::memory_order_acq_rel);
    }
    bool MemoryWriteExclusive64(Dynarmic::A64::VAddr vaddr, uint64_t value, uint64_t expected) override {
        auto* p = reinterpret_cast<std::atomic<uint64_t>*>(static_cast<uintptr_t>(vaddr));
        return p->compare_exchange_strong(expected, value, std::memory_order_acq_rel);
    }
    bool MemoryWriteExclusive128(Dynarmic::A64::VAddr vaddr, Dynarmic::A64::Vector value, Dynarmic::A64::Vector expected) override {
        return __sync_bool_compare_and_swap(
            reinterpret_cast<unsigned __int128*>(static_cast<uintptr_t>(vaddr)),
            *reinterpret_cast<unsigned __int128*>(&expected),
            *reinterpret_cast<unsigned __int128*>(&value));
    }

    void InterpreterFallback(Dynarmic::A64::VAddr pc, size_t num_instructions) override {
        std::fprintf(stderr, "FATAL: InterpreterFallback at 0x%" PRIx64 " (%zu insns)\n", pc, num_instructions);
        std::abort();
    }

    void CallSVC(uint32_t swi) override {
        if (swi == kSentinelSvc) {
            jit->HaltExecution(Dynarmic::HaltReason::UserDefined1);
            return;
        }
        if (swi == 0x21u) {
            svc21_x0 = jit->GetRegister(0);
            svc21_x1 = jit->GetRegister(1);
            svc21_x2 = jit->GetRegister(2);
            jit->SetRegister(0, 0);
            jit->SetRegister(1, 0xCAFEBABEULL);
            return;
        }
        if (swi >= kBridgeSvcBase) {
            uint32_t id = swi - kBridgeSvcBase;
            auto regs = jit->GetRegisters();
            uint64_t sp = jit->GetSP();
            if (id == 0) {
                uint64_t a8 = 0, a9 = 0;
                std::memcpy(&a8, reinterpret_cast<const void*>(static_cast<uintptr_t>(sp)), 8);
                std::memcpy(&a9, reinterpret_cast<const void*>(static_cast<uintptr_t>(sp + 8)), 8);
                uint64_t r = host_gp10(regs[0], regs[1], regs[2], regs[3],
                                       regs[4], regs[5], regs[6], regs[7], a8, a9);
                jit->SetRegister(0, r);
                return;
            }
            if (id == 1) {
                auto v0 = jit->GetVector(0);
                auto v1 = jit->GetVector(1);
                float fa = 0.0f, fb = 0.0f;
                std::memcpy(&fa, &v0[0], 4);
                std::memcpy(&fb, &v1[0], 4);
                float fr = host_float_add(regs[0], fa, fb);
                Dynarmic::A64::Vector out{0, 0};
                std::memcpy(&out[0], &fr, 4);
                jit->SetVector(0, out);
                return;
            }
            if (id == 2) {
                uint64_t r = host_reentrant(regs[0], regs[1]);
                jit->SetRegister(0, r);
                return;
            }
        }
        std::fprintf(stderr, "FATAL: unexpected SVC #0x%x\n", swi);
        std::abort();
    }

    void ExceptionRaised(Dynarmic::A64::VAddr pc, Dynarmic::A64::Exception exception) override {
        if (pc == kSentinelAddr && exception == Dynarmic::A64::Exception::NoExecuteFault) {
            jit->HaltExecution(Dynarmic::HaltReason::UserDefined1);
            return;
        }
        std::fprintf(stderr, "FATAL: ExceptionRaised(%d) at PC=0x%" PRIx64 "\n",
                     static_cast<int>(exception), pc);
        std::abort();
    }

    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return 1000000; }
    uint64_t GetCNTPCT() override { return cntpct_val; }
};

static std::unique_ptr<Dynarmic::A64::Jit> make_jit(SpikeEnv& env, size_t code_cache_bytes = 8 * 1024 * 1024) {
    Dynarmic::A64::UserConfig conf{};
    conf.callbacks = &env;
    conf.processor_id = env.core_id;
    conf.global_monitor = env.monitor;
    conf.tpidrro_el0 = &env.tpidrro_el0;
    conf.tpidr_el0 = &env.tpidr_el0;
    conf.cntfrq_el0 = 19200000;
    conf.wall_clock_cntpct = true;
    conf.enable_cycle_counting = false;
    conf.code_cache_size = code_cache_bytes;
    // Key Phase W2.0 test: fastmem_pointer = 0 (identity-mapped 48-bit user VA space!)
    conf.fastmem_pointer = static_cast<uintptr_t>(0);
    conf.fastmem_address_space_bits = 48;
    conf.silently_mirror_fastmem = true;
    conf.recompile_on_fastmem_failure = true;
    conf.fastmem_exclusive_access = false;  // use ExclusiveMonitor for exact ARM64 exclusive semantics
    auto jit = std::make_unique<Dynarmic::A64::Jit>(conf);
    env.jit = jit.get();
    return jit;
}

static uint64_t run_guest(Dynarmic::A64::Jit& jit, uint64_t fn, uint64_t sp,
                          uint64_t x0 = 0, uint64_t x1 = 0, uint64_t x2 = 0, uint64_t x3 = 0) {
    jit.SetSP(sp);
    jit.SetRegister(0, x0);
    jit.SetRegister(1, x1);
    jit.SetRegister(2, x2);
    jit.SetRegister(3, x3);
    jit.SetRegister(29, 0);
    jit.SetRegister(30, kSentinelAddr);
    jit.SetPC(fn);
    while (true) {
        auto hr = jit.Run();
        if (Has(hr, Dynarmic::HaltReason::UserDefined1)) {
            jit.ClearHalt(Dynarmic::HaltReason::UserDefined1);
            break;
        }
        std::fprintf(stderr, "FATAL: unexpected halt reason 0x%x at PC=0x%" PRIx64 "\n",
                     static_cast<unsigned>(hr), jit.GetPC());
        std::abort();
    }
    return jit.GetRegister(0);
}

static uint64_t call_guest_reentrant(uint64_t guest_fn, uint64_t arg0) {
    SpikeEnv* outer = t_env;
    SpikeEnv nested_env;
    nested_env.monitor = outer->monitor;
    nested_env.core_id = outer->core_id;
    nested_env.tpidr_el0 = outer->tpidr_el0;
    nested_env.tpidrro_el0 = outer->tpidrro_el0;
    auto nested_jit = make_jit(nested_env, 8 * 1024 * 1024);
    uint64_t nested_sp = (outer->jit->GetSP() - 256u) & ~15ull;
    t_env = &nested_env;
    uint64_t res = run_guest(*nested_jit, guest_fn, nested_sp, arg0);
    t_env = outer;
    outer->tpidr_el0 = nested_env.tpidr_el0;
    return res;
}

// ---- Test 4: Multi-threaded ExclusiveMonitor ----
struct ThreadArg {
    Dynarmic::ExclusiveMonitor* monitor;
    size_t core_id;
    uint64_t fn_addr;
    uint64_t* counter;
    uint64_t iters;
};

static void* worker_thread(void* p) {
    auto* a = static_cast<ThreadArg*>(p);
    SpikeEnv env;
    env.monitor = a->monitor;
    env.core_id = a->core_id;
    auto jit = make_jit(env, 8 * 1024 * 1024);
    alignas(16) uint8_t stack[16384];
    run_guest(*jit, a->fn_addr, reinterpret_cast<uintptr_t>(stack + sizeof(stack)),
              reinterpret_cast<uintptr_t>(a->counter), a->iters);
    return nullptr;
}

// ---- Test 5: Windows VEH write-protect dirty page hook ----
static void* g_ro_page = nullptr;
static std::atomic<int> g_veh_hits{0};

static LONG CALLBACK spike_veh(PEXCEPTION_POINTERS ep) {
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        ep->ExceptionRecord->NumberParameters >= 2 &&
        ep->ExceptionRecord->ExceptionInformation[0] == 1) {  // write violation
        uintptr_t fault_addr = ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t base = reinterpret_cast<uintptr_t>(g_ro_page);
        if (g_ro_page && fault_addr >= base && fault_addr < base + 4096u) {
            DWORD old_prot = 0;
            if (VirtualProtect(g_ro_page, 4096u, PAGE_READWRITE, &old_prot)) {
                g_veh_hits.fetch_add(1, std::memory_order_relaxed);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---- Test 1B: Real Switch NSO ELF symbol finder (MOD0 -> DT_SYMTAB) ----
struct Elf64_Sym { uint32_t st_name; uint8_t st_info, st_other; uint16_t st_shndx; uint64_t st_value, st_size; };
struct Elf64_Dyn { int64_t d_tag; uint64_t d_val; };

static bool test_real_nso_function(Dynarmic::A64::Jit& jit, uint64_t sp, const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) {
        std::printf("  [SKIP] Test 1B: NSO image not found at %s\n", path);
        return true;
    }
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0x1000) { std::fclose(f); return false; }
    std::vector<uint8_t> img(static_cast<size_t>(sz));
    if (std::fread(img.data(), 1, img.size(), f) != img.size()) { std::fclose(f); return false; }
    std::fclose(f);

    uint32_t mod0 = 0;
    std::memcpy(&mod0, img.data() + 4, 4);
    if (mod0 + 16 > img.size() || std::memcmp(img.data() + mod0, "MOD0", 4) != 0) {
        std::fprintf(stderr, "  [FAIL] Test 1B: %s has no MOD0 at +0x%x\n", path, mod0);
        return false;
    }
    int32_t dyn_rel = 0;
    std::memcpy(&dyn_rel, img.data() + mod0 + 4, 4);
    const auto* dyn = reinterpret_cast<const Elf64_Dyn*>(img.data() + mod0 + dyn_rel);
    const Elf64_Sym* symtab = nullptr;
    const char* strtab = nullptr;
    for (; dyn->d_tag != 0; ++dyn) {
        if (dyn->d_tag == 6) symtab = reinterpret_cast<const Elf64_Sym*>(img.data() + dyn->d_val);
        if (dyn->d_tag == 5) strtab = reinterpret_cast<const char*>(img.data() + dyn->d_val);
    }
    if (!symtab || !strtab) {
        std::fprintf(stderr, "  [FAIL] Test 1B: missing DT_SYMTAB/DT_STRTAB\n");
        return false;
    }
    size_t nsym = static_cast<size_t>(reinterpret_cast<const uint8_t*>(strtab) - reinterpret_cast<const uint8_t*>(symtab)) / sizeof(Elf64_Sym);
    uint64_t strlen_off = 0;
    for (size_t i = 1; i < nsym; ++i) {
        if (symtab[i].st_shndx && std::strcmp(strtab + symtab[i].st_name, "strlen") == 0) {
            strlen_off = symtab[i].st_value;
            break;
        }
    }
    if (!strlen_off) {
        std::fprintf(stderr, "  [FAIL] Test 1B: strlen symbol not found in %s (%zu syms)\n", path, nsym);
        return false;
    }
    const char* sample = "droidplay-windows-x64-dynarmic-spike";
    uint64_t got = run_guest(jit, reinterpret_cast<uintptr_t>(img.data()) + strlen_off, sp,
                             reinterpret_cast<uintptr_t>(sample));
    if (got != std::strlen(sample)) {
        std::fprintf(stderr, "  [FAIL] Test 1B: real sdk strlen returned %" PRIu64 ", expected %zu\n",
                     got, std::strlen(sample));
        return false;
    }
    std::printf("  [PASS] Test 1B: real game module sdk+0x%" PRIx64 " strlen(\"%s\") = %" PRIu64 " (from %s)\n",
                strlen_off, sample, got, path);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    std::printf("=== Windows 11 x64 dynarmic Spike (fastmem_pointer=0) ===\n");
    const uint64_t code_base = reinterpret_cast<uintptr_t>(kSpikeCode);
    alignas(16) uint8_t stack[65536];
    const uint64_t sp = reinterpret_cast<uintptr_t>(stack + sizeof(stack));

    Dynarmic::ExclusiveMonitor monitor(4);
    SpikeEnv env;
    env.monitor = &monitor;
    env.core_id = 0;
    t_env = &env;
    auto jit = make_jit(env, 16 * 1024 * 1024);

    // ---- Test 1A: Pure ARM64 compute ----
    uint64_t sum100 = run_guest(*jit, code_base + kOffSum, sp, 100);
    uint64_t fib20 = run_guest(*jit, code_base + kOffFib, sp, 20);
    if (sum100 != 5050 || fib20 != 6765) {
        std::fprintf(stderr, "  [FAIL] Test 1A: sum100=%" PRIu64 " fib20=%" PRIu64 "\n", sum100, fib20);
        return 1;
    }
    std::printf("  [PASS] Test 1A: sum(1..100)=%" PRIu64 ", fib(20)=%" PRIu64 " (fallback reads=%" PRIu64 " writes=%" PRIu64 ")\n",
                sum100, fib20, env.fallback_mem_reads, env.fallback_mem_writes);

    // ---- Test 1B: Optional real game module NSO function ----
    const char* nso_path = argc > 1 ? argv[1] : std::getenv("DM_SPIKE_NSO");
    if (nso_path && *nso_path) {
        if (!test_real_nso_function(*jit, sp, nso_path)) return 2;
    } else {
        std::printf("  [SKIP] Test 1B: pass <sdk.patched.bin> or set DM_SPIKE_NSO to test a real NSO symbol\n");
    }

    // ---- Test 2: Sysregs + SVC #0x21 ----
    alignas(16) uint8_t fake_tlr[0x200] = {};
    constexpr uint64_t kThreadObj = 0xDEAD'BEEF'1234'5678ULL;
    constexpr uint64_t kTlsVal = 0x1111'2222'3333'4444ULL;
    constexpr uint64_t kX18Val = 0x5555'6666'7777'8888ULL;
    std::memcpy(fake_tlr + 0x1f8, &kThreadObj, 8);
    env.tpidrro_el0 = reinterpret_cast<uintptr_t>(fake_tlr);
    env.tpidr_el0 = 0;

    uint64_t sys_res = run_guest(*jit, code_base + kOffSysregs, sp, kTlsVal, kX18Val);
    uint64_t expected_sys = 0xCAFEBABEULL ^ kX18Val ^ kThreadObj;
    if (sys_res != expected_sys || env.svc21_x0 != kThreadObj ||
        env.svc21_x1 != kTlsVal || env.svc21_x2 != env.cntpct_val || env.tpidr_el0 != kTlsVal) {
        std::fprintf(stderr, "  [FAIL] Test 2: sys_res=0x%" PRIx64 " exp=0x%" PRIx64 " svc=(0x%" PRIx64 ",0x%" PRIx64 ",0x%" PRIx64 ")\n",
                     sys_res, expected_sys, env.svc21_x0, env.svc21_x1, env.svc21_x2);
        return 3;
    }
    std::printf("  [PASS] Test 2: tpidrro_el0/tpidr_el0/x18/cntpct_el0 + SVC #0x21 exact\n");

    // ---- Test 3: 8-byte bridge trampolines + re-entrant host->guest callback ----
    for (uint32_t i = 0; i < 3; ++i) {
        g_tramps[i].svc_insn = encode_svc(kBridgeSvcBase + i);
        g_tramps[i].ret_insn = 0xd65f03c0u;  // ret
    }
    uint64_t bridge_res = run_guest(*jit, code_base + kOffBridgeCaller, sp,
                                    reinterpret_cast<uintptr_t>(&g_tramps[0]),
                                    reinterpret_cast<uintptr_t>(&g_tramps[1]),
                                    reinterpret_cast<uintptr_t>(&g_tramps[2]),
                                    code_base + kOffGuestCb);
    if (bridge_res != 203) {
        std::fprintf(stderr, "  [FAIL] Test 3: bridge_res=%" PRIu64 " expected 203\n", bridge_res);
        return 4;
    }
    std::printf("  [PASS] Test 3: 8-byte bridge (10-arg stack GP + float + re-entrant nested Jit callback) = %" PRIu64 "\n", bridge_res);

    // ---- Test 4: 4-thread ExclusiveMonitor ldaxr/stlxr ----
    uint64_t shared_counter = 0;
    pthread_t threads[4];
    ThreadArg targs[4];
    for (size_t i = 0; i < 4; ++i) {
        targs[i] = {&monitor, i, code_base + kOffAtomicInc, &shared_counter, 25000};
        if (pthread_create(&threads[i], nullptr, worker_thread, &targs[i]) != 0) {
            std::fprintf(stderr, "  [FAIL] Test 4: pthread_create failed\n");
            return 5;
        }
    }
    for (size_t i = 0; i < 4; ++i) pthread_join(threads[i], nullptr);
    if (shared_counter != 100000) {
        std::fprintf(stderr, "  [FAIL] Test 4: shared_counter=%" PRIu64 " expected 100000\n", shared_counter);
        return 5;
    }
    std::printf("  [PASS] Test 4: 4-thread ExclusiveMonitor ldaxr/stlxr counter = %" PRIu64 "\n", shared_counter);

    // ---- Test 5: Windows VEH fastmem PAGE_READONLY dirty-page write hook ----
    g_ro_page = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_ro_page) { std::fprintf(stderr, "  [FAIL] Test 5: VirtualAlloc failed\n"); return 6; }
    *static_cast<uint64_t*>(g_ro_page) = 0;
    DWORD old_prot = 0;
    if (!VirtualProtect(g_ro_page, 4096, PAGE_READONLY, &old_prot)) {
        std::fprintf(stderr, "  [FAIL] Test 5: VirtualProtect PAGE_READONLY failed\n");
        return 6;
    }
    PVOID veh = AddVectoredExceptionHandler(1, spike_veh);
    uint64_t pre_fallbacks = env.fallback_mem_writes;
    constexpr uint64_t kRoVal = 0x1122'3344'5566'7788ULL;
    uint64_t ro_res = run_guest(*jit, code_base + kOffWriteRo, sp,
                                reinterpret_cast<uintptr_t>(g_ro_page), kRoVal);
    RemoveVectoredExceptionHandler(veh);
    uint64_t post_fallbacks = env.fallback_mem_writes;
    uint64_t mem_val = *static_cast<uint64_t*>(g_ro_page);
    VirtualFree(g_ro_page, 0, MEM_RELEASE);
    g_ro_page = nullptr;

    if (ro_res != kRoVal || mem_val != kRoVal || g_veh_hits.load() != 1 || post_fallbacks != pre_fallbacks) {
        std::fprintf(stderr, "  [FAIL] Test 5: ro_res=0x%" PRIx64 " mem=0x%" PRIx64 " veh_hits=%d fallback_delta=%" PRIu64 "\n",
                     ro_res, mem_val, g_veh_hits.load(), post_fallbacks - pre_fallbacks);
        return 6;
    }
    std::printf("  [PASS] Test 5: VEH intercepted PAGE_READONLY fastmem write (hits=%d, fallback_writes=0, val=0x%" PRIx64 ")\n",
                g_veh_hits.load(), mem_val);

    std::printf("=== ALL WINDOWS X64 DYNARMIC SPIKE CHECKS PASSED ===\n");
    return 0;
}
