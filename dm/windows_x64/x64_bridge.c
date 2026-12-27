// AAPCS64 <-> Win64 x64 call bridge, constructor-backed HLE/FORCE/NVN registries,
// and 8-byte guest ARM64 bridge trampoline table (`svc #(0x4000+id); ret`).
// SPDX-License-Identifier: MIT

#include "dm.h"
#include "hle.h"
#include "nvn_count.h"
#include "x64_bridge.h"

#include <math.h>
#include <stdatomic.h>

// ---- Constructor-populated registries backing dm_win_section() ----
#define MAX_HLE_REG   512
#define MAX_FORCE_REG 2048
#define MAX_NVN_REG   1024

typedef struct { const char *name; void *fn; } nvn_impl_ent;

static hle_ent       g_hle_reg[MAX_HLE_REG];
static unsigned      g_nhle_reg;
static hle_force_ent g_force_reg[MAX_FORCE_REG];
static unsigned      g_nforce_reg;
static nvn_impl_ent  g_nvn_reg[MAX_NVN_REG];
static unsigned      g_nnvn_reg;

void dm_x64_reg_hle(const char *name, void *fn) {
    if (g_nhle_reg >= MAX_HLE_REG) die("dm_x64_reg_hle overflow");
    g_hle_reg[g_nhle_reg++] = (hle_ent){name, fn};
}

void dm_x64_reg_force(const char *name, void *fn, const char *why) {
    if (g_nforce_reg >= MAX_FORCE_REG) die("dm_x64_reg_force overflow");
    g_force_reg[g_nforce_reg++] = (hle_force_ent){name, fn, why};
}

void dm_x64_reg_nvn(const char *name, void *fn) {
    if (g_nnvn_reg >= MAX_NVN_REG) die("dm_x64_reg_nvn overflow");
    g_nvn_reg[g_nnvn_reg++] = (nvn_impl_ent){name, fn};
}

const void *dm_win_section(const char *name, unsigned long *size) {
    if (!strcmp(name, "swhle")) { *size = (unsigned long)(g_nhle_reg * sizeof(hle_ent)); return g_hle_reg; }
    if (!strcmp(name, "swforce")) { *size = (unsigned long)(g_nforce_reg * sizeof(hle_force_ent)); return g_force_reg; }
    if (!strcmp(name, "swnvn")) { *size = (unsigned long)(g_nnvn_reg * sizeof(nvn_impl_ent)); return g_nvn_reg; }
    *size = 0;
    return NULL;
}

// ---- Current bridge call metadata (per thread) ----
static __thread uint64_t t_bridge_lr;
static __thread uint64_t t_bridge_x8;
uint64_t dm_x64_current_lr(void) { return t_bridge_lr; }
uint64_t dm_x64_current_x8(void) { return t_bridge_x8; }

// ---- Generic GP adapters ----
typedef uint64_t (*gp8_fn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*gp12_fn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t, uint64_t);

void dm_x64_adapt_gp8(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) {
    (void)v; (void)sp;
    x[0] = ((gp8_fn)fn)(x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7]);
}

void dm_x64_adapt_gp12(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) {
    (void)v;
    uint64_t s[4] = {0, 0, 0, 0};
    memcpy(s, (const void *)(uintptr_t)sp, sizeof s);
    x[0] = ((gp12_fn)fn)(x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7], s[0], s[1], s[2], s[3]);
}

// ---- Float / double / small-struct adapters for HLE & libc ----
static inline float  vget_f32(uint64_t (*v)[2], int i) { float f; memcpy(&f, &v[i][0], 4); return f; }
static inline double vget_f64(uint64_t (*v)[2], int i) { double d; memcpy(&d, &v[i][0], 8); return d; }
static inline void   vset_f32(uint64_t (*v)[2], float f) { v[0][0] = 0; v[0][1] = 0; memcpy(&v[0][0], &f, 4); }
static inline void   vset_f64(uint64_t (*v)[2], double d) { v[0][0] = 0; v[0][1] = 0; memcpy(&v[0][0], &d, 8); }

// libc math / string-to-float adapters
static void adapt_d_p(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)sp; vset_f64(v, ((double (*)(uint64_t))fn)(x[0])); }
static void adapt_d_pp(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)sp; vset_f64(v, ((double (*)(uint64_t, uint64_t))fn)(x[0], x[1])); }
static void adapt_f_pp(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)sp; vset_f32(v, ((float (*)(uint64_t, uint64_t))fn)(x[0], x[1])); }
static void adapt_f_f(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)x; (void)sp; vset_f32(v, ((float (*)(float))fn)(vget_f32(v, 0))); }
static void adapt_f_ff(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)x; (void)sp; vset_f32(v, ((float (*)(float, float))fn)(vget_f32(v, 0), vget_f32(v, 1))); }
static void adapt_f_fi(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)sp; vset_f32(v, ((float (*)(float, int))fn)(vget_f32(v, 0), (int)x[0])); }
static void adapt_f_fp(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)sp; vset_f32(v, ((float (*)(float, void *))fn)(vget_f32(v, 0), (void *)(uintptr_t)x[0])); }
static void adapt_d_d(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)x; (void)sp; vset_f64(v, ((double (*)(double))fn)(vget_f64(v, 0))); }
static void adapt_d_dd(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)x; (void)sp; vset_f64(v, ((double (*)(double, double))fn)(vget_f64(v, 0), vget_f64(v, 1))); }
static void adapt_d_di(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)sp; vset_f64(v, ((double (*)(double, int))fn)(vget_f64(v, 0), (int)x[0])); }
static void adapt_d_dp(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)sp; vset_f64(v, ((double (*)(double, void *))fn)(vget_f64(v, 0), (void *)(uintptr_t)x[0])); }
static void adapt_l_f(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)sp; x[0] = (uint64_t)((long (*)(float))fn)(vget_f32(v, 0)); }

// HLE float & small-struct adapters
static void adapt_f_void(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)x; (void)sp; vset_f32(v, ((float (*)(void))fn)()); }
static void adapt_f_p(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)sp; vset_f32(v, ((float (*)(uint64_t))fn)(x[0])); }
static void adapt_v_pf(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)sp; ((void (*)(uint64_t, float))fn)(x[0], vget_f32(v, 0)); }
static void adapt_v_pfi64(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)sp; ((void (*)(uint64_t, float, int64_t))fn)(x[0], vget_f32(v, 0), (int64_t)x[1]); }
static void adapt_v_pff(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)sp; ((void (*)(uint64_t, float, float))fn)(x[0], vget_f32(v, 0), vget_f32(v, 1)); }
static void adapt_v_ff(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)x; (void)sp; ((void (*)(float, float))fn)(vget_f32(v, 0), vget_f32(v, 1)); }
static void adapt_v_ffff(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)x; (void)sp; ((void (*)(float, float, float, float))fn)(vget_f32(v, 0), vget_f32(v, 1), vget_f32(v, 2), vget_f32(v, 3)); }
static void adapt_u32_pfff(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) { (void)sp; x[0] = ((uint32_t (*)(uint64_t, float, float, float))fn)(x[0], vget_f32(v, 0), vget_f32(v, 1), vget_f32(v, 2)); }

// Struct-returning / struct-value HLE adapters:
typedef struct { int64_t a, b, c; } adapt_s24_t;
typedef struct { uint64_t a, b, c, d; } adapt_s32_t;
typedef struct { uint64_t a, b; } adapt_s16_t;
typedef struct { int32_t a, b, c; } adapt_s12_t;

// 24-byte struct returned via x8 on AAPCS64 (os_stats: (void*, bool))
static void adapt_s24_pb(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) {
    (void)v; (void)sp;
    adapt_s24_t r = ((adapt_s24_t (*)(uint64_t, bool))fn)(x[0], (x[1] & 1) != 0);
    if (x[8]) memcpy((void *)(uintptr_t)x[8], &r, sizeof r);
}
// 24-byte struct returned via x8 on AAPCS64 (cv_pref: (u64, u64, u32, u32))
static void adapt_s24_4gp(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) {
    (void)v; (void)sp;
    adapt_s24_t r = ((adapt_s24_t (*)(uint64_t, uint64_t, uint32_t, uint32_t))fn)(x[0], x[1], (uint32_t)x[2], (uint32_t)x[3]);
    if (x[8]) memcpy((void *)(uintptr_t)x[8], &r, sizeof r);
}
// 32-byte struct returned via x8 on AAPCS64 (jit_info: (void*))
static void adapt_s32_p(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) {
    (void)v; (void)sp;
    adapt_s32_t r = ((adapt_s32_t (*)(uint64_t))fn)(x[0]);
    if (x[8]) memcpy((void *)(uintptr_t)x[8], &r, sizeof r);
}
// 12-byte struct returned in x0:x1 on AAPCS64 (os_format: (const void*))
static void adapt_s12_p(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) {
    (void)v; (void)sp;
    adapt_s12_t r = ((adapt_s12_t (*)(uint64_t))fn)(x[0]);
    x[0] = 0; x[1] = 0;
    memcpy(&x[0], &r, sizeof r);
}
// 16-byte struct returned in x0:x1 on AAPCS64 (chat_uid_t: (void))
static void adapt_s16_void(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) {
    (void)v; (void)sp;
    adapt_s16_t r = ((adapt_s16_t (*)(void))fn)();
    x[0] = r.a; x[1] = r.b;
}
// 16-byte struct passed by value in x2:x3 on AAPCS64 (h_cv_*rel: (void*, uint32_t, cv_sync))
static void adapt_v_pu32s16(void *fn, uint64_t *x, uint64_t (*v)[2], uint64_t sp) {
    (void)v; (void)sp;
    adapt_s16_t s = {x[2], x[3]};
    ((void (*)(uint64_t, uint32_t, adapt_s16_t))fn)(x[0], (uint32_t)x[1], s);
}

static dm_x64_adapt_fn pick_hle_adapter(const char *name) {
    if (!name) return dm_x64_adapt_gp8;
    // libc math / float conversions (hle_table.c)
    if (!strcmp(name, "atof")) return adapt_d_p;
    if (!strcmp(name, "strtod")) return adapt_d_pp;
    if (!strcmp(name, "strtof")) return adapt_f_pp;
    if (!strcmp(name, "sqrtf") || !strcmp(name, "cbrtf") || !strcmp(name, "expf") || !strcmp(name, "acosf") ||
        !strcmp(name, "cosf") || !strcmp(name, "sinf") || !strcmp(name, "atanf") || !strcmp(name, "tanf") ||
        !strcmp(name, "asinf") || !strcmp(name, "logf") || !strcmp(name, "log10f") || !strcmp(name, "exp2f") ||
        !strcmp(name, "log2f")) return adapt_f_f;
    if (!strcmp(name, "atan2f") || !strcmp(name, "fmodf") || !strcmp(name, "powf")) return adapt_f_ff;
    if (!strcmp(name, "ldexpf")) return adapt_f_fi;
    if (!strcmp(name, "modff")) return adapt_f_fp;
    if (!strcmp(name, "cos") || !strcmp(name, "sin") || !strcmp(name, "log10") || !strcmp(name, "log") ||
        !strcmp(name, "exp2") || !strcmp(name, "log2")) return adapt_d_d;
    if (!strcmp(name, "pow") || !strcmp(name, "atan2")) return adapt_d_dd;
    if (!strcmp(name, "ldexp")) return adapt_d_di;
    if (!strcmp(name, "frexp")) return adapt_d_dp;
    if (!strcmp(name, "lroundf")) return adapt_l_f;

    // HLE float / small-struct functions
    if (!strcmp(name, "_ZN2nn2vi39SetLayerNextHdrAdjustableBezierMetadataEPNS0_5LayerEfff")) return adapt_u32_pfff;
    if (!strcmp(name, "_ZN2nn5audio17SetAudioOutVolumeEPNS0_8AudioOutEf") ||
        !strcmp(name, "_ZN2nn5audio26SetAudioDeviceOutputVolumeEPKNS0_15AudioDeviceNameEf")) return adapt_v_pf;
    if (!strcmp(name, "_ZN2nn5audio17GetAudioOutVolumeEPKNS0_8AudioOutE") ||
        !strcmp(name, "_ZN2nn5audio18GetInputStreamGainEPKNS0_15InputStreamTypeE") ||
        !strcmp(name, "_ZN2nn5audio26GetAudioDeviceOutputVolumeEPKNS0_15AudioDeviceNameE")) return adapt_f_p;
    if (!strcmp(name, "_ZN2nn5audio19SetOutputStreamGainEPNS0_16OutputStreamTypeEfNS_8TimeSpanE") ||
        !strcmp(name, "_ZN2nn5audio18SetInputStreamGainEPNS0_15InputStreamTypeEfNS_8TimeSpanE")) return adapt_v_pfi64;
    if (!strcmp(name, "_ZN2nn5audio25GetOutputStreamStatisticsEPNS0_16OutputStreamTypeEb") ||
        !strcmp(name, "_ZN2nn5audio24GetInputStreamStatisticsEPNS0_15InputStreamTypeEb")) return adapt_s24_pb;
    if (!strcmp(name, "_ZN2nn5audio20GetInputStreamFormatEPKNS0_15InputStreamTypeE")) return adapt_s12_p;
    if (!strcmp(name, "_ZN2nn3hid25GetMousePointerSpeedScaleEv")) return adapt_f_void;
    if (!strcmp(name, "_ZN2nn3hid21RestrictNmousePointerEffff")) return adapt_v_ffff;
    if (!strcmp(name, "_ZN2nn3hid32SetSixAxisSensorFusionParametersERKNS0_19SixAxisSensorHandleEff")) return adapt_v_pff;
    if (!strcmp(name, "_ZN2nn2oe24SetExpectedVolumeBalanceEff")) return adapt_v_ff;
    if (!strcmp(name, "_ZN2nn3jit21GetJitEnvironmentInfoENS0_9JitHandleE")) return adapt_s32_p;
    if (!strcmp(name, "_ZN2nn4chat14GetChattingUidEv")) return adapt_s16_void;
    if (strstr(name, "MakeDecodeImagePreference")) return adapt_s24_4gp;
    if (strstr(name, "ReleaseDecoderOutputBuffer") || strstr(name, "ReleaseH264DecoderOutputBuffer") ||
        strstr(name, "ReleaseVp8DecoderOutputBuffer") || strstr(name, "ReleaseVp9DecoderOutputBuffer") ||
        strstr(name, "ReleaseAv1DecoderOutputBuffer")) return adapt_v_pu32s16;

    // 9..12 GP arg functions
    if (!strcmp(name, "_ZN2nn5audio16OpenOutputStreamEPNS0_16OutputStreamTypeEPNS_2os11SystemEventEPvmRKNS0_15AudioDeviceNameERKNS0_12StreamFormatEiiNS_4util10BitFlagSetILi32ENS0_16OutputStreamFlagEEE") ||
        !strcmp(name, "_ZN2nn5codec40InitializeHardwareOpusMultiStreamDecoderEPNS0_34HardwareOpusMultiStreamDecoderTypeEiiiiPKhPvmi") ||
        !strcmp(name, "_ZN2nn5codec36InitializeHardwareOpusDecoderManagerEPNS0_30HardwareOpusDecoderManagerTypeEPNS_2os15SystemEventTypeEiiNS_8TimeSpanEiiPvm") ||
        !strcmp(name, "_ZN2nn3jit12GenerateCodeEPNS0_9CodeRangeES2_NS0_9JitHandleEmPKvmRKS1_S7_S5_mPvm") ||
        strstr(name, "ReadDecoderOutputImage") ||
        strstr(name, "DecoderOutputBufferProperties") ||
        (strstr(name, "Initialize") && strstr(name, "Decoder"))) {
        return dm_x64_adapt_gp12;
    }

    return dm_x64_adapt_gp8;
}

// ---- 8-byte guest-callable ARM64 bridge trampoline table ----
typedef struct { uint32_t svc_insn; uint32_t ret_insn; } x64_tramp_t;
enum { BR_HOST = 1, BR_UNIMPL = 2, BR_NVN_FAST = 3, BR_NVN_COUNT = 4 };
typedef struct {
    uint8_t kind;
    uint32_t arg;         // unimpl stub index or NVN slot index
    void *fn;             // host C function (for BR_HOST)
    dm_x64_adapt_fn adapt;
} bridge_slot_t;

static x64_tramp_t g_tramps[DM_X64_MAX_BRIDGES];
static bridge_slot_t g_slots[DM_X64_MAX_BRIDGES];
static uint32_t g_nbridge;
static pthread_mutex_t g_br_mu = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t encode_svc(uint32_t imm16) { return 0xd4000001u | ((imm16 & 0xffffu) << 5); }

static uint32_t alloc_bridge(uint8_t kind, uint32_t arg, void *fn, dm_x64_adapt_fn adapt) {
    if (g_nbridge >= DM_X64_MAX_BRIDGES) die("x64 bridge table overflow (%u)", g_nbridge);
    uint32_t id = g_nbridge++;
    g_tramps[id].svc_insn = encode_svc(DM_X64_BRIDGE_BASE + id);
    g_tramps[id].ret_insn = 0xd65f03c0u;  // ARM64 ret
    g_slots[id] = (bridge_slot_t){kind, arg, fn, adapt};
    return id;
}

uint64_t dm_x64_bridge_for_host(const char *name, void *fn) {
    pthread_mutex_lock(&g_br_mu);
    // Deduplicate identical (fn, adapter) pairs so the same host symbol shares one guest address
    dm_x64_adapt_fn adapt = pick_hle_adapter(name);
    for (uint32_t i = 0; i < g_nbridge; i++) {
        if (g_slots[i].kind == BR_HOST && g_slots[i].fn == fn && g_slots[i].adapt == adapt) {
            pthread_mutex_unlock(&g_br_mu);
            return (uint64_t)(uintptr_t)&g_tramps[i];
        }
    }
    uint32_t id = alloc_bridge(BR_HOST, 0, fn, adapt);
    pthread_mutex_unlock(&g_br_mu);
    return (uint64_t)(uintptr_t)&g_tramps[id];
}

uint64_t dm_x64_bridge_for_unimpl(unsigned stub_idx) {
    pthread_mutex_lock(&g_br_mu);
    for (uint32_t i = 0; i < g_nbridge; i++) {
        if (g_slots[i].kind == BR_UNIMPL && g_slots[i].arg == stub_idx) {
            pthread_mutex_unlock(&g_br_mu);
            return (uint64_t)(uintptr_t)&g_tramps[i];
        }
    }
    uint32_t id = alloc_bridge(BR_UNIMPL, stub_idx, NULL, NULL);
    pthread_mutex_unlock(&g_br_mu);
    return (uint64_t)(uintptr_t)&g_tramps[id];
}

// ---- NVN bridge integration ----
typedef struct { _Atomic uint64_t cnt; void *fn; } nvn_slot_t;
extern nvn_slot_t nvn_slot[NVN_NFUNC];
extern void *nvn_thunk[NVN_NFUNC], *nvn_thunk_fast[NVN_NFUNC];
extern void *nvn_big_real[NVN_NFUNC], *nvn_real[NVN_NFUNC];
extern _Atomic uint64_t nvn_prof_ticks[NVN_NFUNC];
extern const dm_x64_adapt_fn dm_x64_nvn_adapters[NVN_NFUNC];
uint64_t nvn_unimpl_c(nvn_slot_t *slot, uint64_t x0, uint64_t x1, uint64_t x2);
uint64_t unimpl_c(unsigned idx, uint64_t *regs);

// Sentinel functions matching hle_nvn.c externs (never executed as ARM64 directly)
void nvn_unimpl_entry(void) {}
void nvn_prof_entry(void) {}
void nvn_big_entry(void) {}

// Stub symbols referenced by hle.c / thread.c on ARM64
uint64_t unimpl_stubs[4096];
uint64_t dm_gate_top[1024] __attribute__((aligned(4096)));
const uint8_t dm_gate_stubs[16 * 1024];

__attribute__((constructor(102)))
void dm_x64_nvn_tramps_init(void) {
    static int done;
    if (done) return;
    done = 1;
    pthread_mutex_lock(&g_br_mu);
    for (uint32_t i = 0; i < NVN_NFUNC; i++) {
        uint32_t id_fast = alloc_bridge(BR_NVN_FAST, i, NULL, dm_x64_nvn_adapters[i]);
        uint32_t id_cnt  = alloc_bridge(BR_NVN_COUNT, i, NULL, dm_x64_nvn_adapters[i]);
        nvn_thunk_fast[i] = &g_tramps[id_fast];
        nvn_thunk[i] = &g_tramps[id_cnt];
    }
    pthread_mutex_unlock(&g_br_mu);
}

void dm_x64_bridge_dispatch(uint32_t bridge_id, uint64_t *x, uint64_t (*v)[2], uint64_t sp) {
    if (bridge_id >= g_nbridge) die("invalid x64 bridge_id %u", bridge_id);
    uint64_t prev_lr = t_bridge_lr, prev_x8 = t_bridge_x8;
    t_bridge_lr = x[30];
    t_bridge_x8 = x[8];

    const bridge_slot_t *s = &g_slots[bridge_id];
    switch (s->kind) {
    case BR_HOST:
        s->adapt(s->fn, x, v, sp);
        break;
    case BR_UNIMPL:
        x[0] = unimpl_c(s->arg, x);
        break;
    case BR_NVN_FAST:
    case BR_NVN_COUNT: {
        uint32_t i = s->arg;
        if (s->kind == BR_NVN_COUNT) atomic_fetch_add_explicit(&nvn_slot[i].cnt, 1, memory_order_relaxed);
        void *fn = nvn_slot[i].fn;
        int prof = 0;
        if (fn == (void *)nvn_prof_entry) { fn = nvn_real[i]; prof = 1; }
        if (fn == (void *)nvn_big_entry) fn = nvn_big_real[i];
        if (!fn || fn == (void *)nvn_unimpl_entry) {
            x[0] = nvn_unimpl_c(&nvn_slot[i], x[0], x[1], x[2]);
        } else {
            uint64_t t0 = prof ? mach_absolute_time() : 0;
            s->adapt(fn, x, v, sp);
            if (prof) atomic_fetch_add_explicit(&nvn_prof_ticks[i], mach_absolute_time() - t0, memory_order_relaxed);
        }
        break;
    }
    default:
        die("corrupt x64 bridge kind %u", s->kind);
    }

    t_bridge_lr = prev_lr;
    t_bridge_x8 = prev_x8;
}
