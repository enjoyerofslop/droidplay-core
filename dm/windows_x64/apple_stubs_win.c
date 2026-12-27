// Windows x64 stand-ins for Apple/Android-only optional hooks (cheats, capture, perf counters, ADPF).
// SPDX-License-Identifier: MIT
#include "dm.h"
#include "nvn_obj.h"
#include "build_stamp.h"

int thread_selfcounts(int type, void *buf, size_t nbytes) { (void)type; memset(buf, 0, nbytes); return -1; }
void dm_cheats_init(void) {}
void dm_cheats_present(void) {}
void dm_cheats_exit(void) {}

void nvn_cap_submit(int n, const uint64_t *handles) { (void)n; (void)handles; }
void nvn_cap_present(const tex_t *t, const int crop[4]) { (void)t; (void)crop; }
void nvn_cap_queue(uint64_t serial, int waits) { (void)serial; (void)waits; }

void dm_module_text_fixup(module_t *m) { (void)m; }
void dm_ue_dynres_tick(void) {}
const char *dm_build_commit(void) { return DM_BUILD_COMMIT; }

// Android-specific telemetry hooks called by gfx_vk.c (no-ops on desktop Windows x64)
void dm_android_hint_thread(int32_t tid) { (void)tid; }
void dm_android_place_thread(int done) { (void)done; }
void dm_android_hint_frame(uint64_t work_ns, const int32_t *tids, int n, uint64_t hold_ns, int thermal) {
    (void)work_ns; (void)tids; (void)n; (void)hold_ns; (void)thermal;
}
int dm_thermal_now(void) { return 0; }
int dm_android_suspend_signal(void) { return 0; }
