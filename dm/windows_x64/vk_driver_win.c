// Windows 11 x64 Vulkan loader & start-record backend for dm/android/gfx_vk.c.
// Dynamically loads vulkan-1.dll and populates VKB_FNS_GLOBAL / VKB_FNS.
// SPDX-License-Identifier: MIT

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "dm.h"
#include "gfx_vk.h"

#define VKB_DEF(f) PFN_##f f;
VKB_FNS_GLOBAL(VKB_DEF)
VKB_FNS(VKB_DEF)
#undef VKB_DEF

static HMODULE g_vk_dll;
static PFN_vkGetInstanceProcAddr g_gipa;

void vk_driver_dirs(const char *ext, const char *internal) { (void)ext; (void)internal; }
const char *vk_driver_name(void) { return NULL; }
int vk_driver_fail(const char *step) { (void)step; return 0; }
int vk_driver_fallback(const char *why) { (void)why; return 0; }
void vk_driver_game(const char *dir, const char *id) { (void)dir; (void)id; }
void vk_driver_ok(void) {}
void vk_driver_lost(VkResult r) { (void)r; }
const char *vk_driver_note(int *warn) { if (warn) *warn = 0; return NULL; }
int vk_fp_host(void) { return 0; }

const char *vk_result_str(VkResult r) {
    switch (r) {
#define VKR(x) case x: return #x;
        VKR(VK_SUCCESS) VKR(VK_INCOMPLETE) VKR(VK_SUBOPTIMAL_KHR)
        VKR(VK_ERROR_OUT_OF_HOST_MEMORY) VKR(VK_ERROR_OUT_OF_DEVICE_MEMORY)
        VKR(VK_ERROR_INITIALIZATION_FAILED) VKR(VK_ERROR_DEVICE_LOST)
        VKR(VK_ERROR_LAYER_NOT_PRESENT) VKR(VK_ERROR_EXTENSION_NOT_PRESENT)
        VKR(VK_ERROR_FEATURE_NOT_PRESENT) VKR(VK_ERROR_INCOMPATIBLE_DRIVER)
        VKR(VK_ERROR_TOO_MANY_OBJECTS) VKR(VK_ERROR_FORMAT_NOT_SUPPORTED)
        VKR(VK_ERROR_UNKNOWN) VKR(VK_ERROR_SURFACE_LOST_KHR)
        VKR(VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) VKR(VK_ERROR_OUT_OF_DATE_KHR)
#undef VKR
        default: {
            static _Thread_local char buf[32];
            snprintf(buf, sizeof buf, "VkResult %d", (int)r);
            return buf;
        }
    }
}

#define VKB_LOAD_GLOBAL(f) f = (PFN_##f)g_gipa(NULL, #f);
int vk_driver_load(void) {
    if (!g_vk_dll) g_vk_dll = LoadLibraryA("vulkan-1.dll");
    if (!g_vk_dll) {
        LOG("[RED] [vk] no Vulkan: LoadLibraryA(vulkan-1.dll) failed (err=%lu)",
            (unsigned long)GetLastError());
        return 0;
    }
    g_gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(g_vk_dll, "vkGetInstanceProcAddr");
    if (!g_gipa) {
        LOG("[RED] [vk] no Vulkan: vulkan-1.dll has no vkGetInstanceProcAddr");
        return 0;
    }
    VKB_FNS_GLOBAL(VKB_LOAD_GLOBAL)
    if (!vkCreateInstance || !vkEnumerateInstanceExtensionProperties) {
        LOG("[RED] [vk] no Vulkan: vkGetInstanceProcAddr returned NULL for vkCreateInstance");
        return 0;
    }
    return 1;
}
#undef VKB_LOAD_GLOBAL

#define VKB_LOAD(f) f = (PFN_##f)g_gipa(inst, #f);
void vk_driver_instance(VkInstance inst) {
    if (!g_gipa) return;
    VKB_FNS(VKB_LOAD)
}
#undef VKB_LOAD

// ---------------- Start record (games/<title ID>/vk_start.txt) ----------------
enum { VK_START_KEYS = 4 };
static pthread_mutex_t g_vs_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_vs_path[700], g_vs_gpu[256], g_vs_keys[VK_START_KEYS][48], g_vs_lost[48];
static int g_vs_id, g_vs_nk;
static long long g_vs_time;
static _Atomic unsigned g_vs_failed;
static _Atomic int g_vs_dirty;
static uint64_t g_vs_last_ns;

static void vs_cat(char *b, size_t n, size_t *k, const char *fmt, const char *s) {
    if (*k + 1 >= n) return;
    int w = snprintf(b + *k, n - *k, fmt, s);
    if (w > 0) *k = *k + (size_t)w >= n ? n - 1 : *k + (size_t)w;
}

static void vs_write(void) {
    char b[1400], path[sizeof g_vs_path], num[64];
    size_t k = 0;
    pthread_mutex_lock(&g_vs_mu);
    if (!g_vs_path[0] || !g_vs_time) {
        pthread_mutex_unlock(&g_vs_mu);
        return;
    }
    atomic_store(&g_vs_dirty, 0);
    vs_cat(b, sizeof b, &k, "driver=%s\n", "system");
    snprintf(num, sizeof num, "%d", g_vs_id);
    vs_cat(b, sizeof b, &k, "driver_id=%s\n", num);
    vs_cat(b, sizeof b, &k, "gpu=%s\n", g_vs_gpu);
    snprintf(num, sizeof num, "%u", atomic_load(&g_vs_failed));
    vs_cat(b, sizeof b, &k, "pipelines_failed=%s\nfailed_shaders=", num);
    for (int i = 0; i < g_vs_nk; i++) vs_cat(b, sizeof b, &k, i ? ",%s" : "%s", g_vs_keys[i]);
    vs_cat(b, sizeof b, &k, "\ndevice_lost=%s\n", g_vs_lost);
    snprintf(num, sizeof num, "%lld", g_vs_time);
    vs_cat(b, sizeof b, &k, "time=%s\n", num);
    snprintf(path, sizeof path, "%s", g_vs_path);
    pthread_mutex_unlock(&g_vs_mu);

    char tmp[sizeof path + 32];
    snprintf(tmp, sizeof tmp, "%s.%lu.new", path, (unsigned long)GetCurrentThreadId());
    FILE *fp = fopen(tmp, "wb");
    if (!fp) return;
    size_t nw = fwrite(b, 1, k, fp);
    int rc = fclose(fp);
    if (nw != k || rc != 0 || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileA(tmp);
    }
}

void vk_start_game(const char *dir) {
    if (!dir || !*dir) return;
    pthread_mutex_lock(&g_vs_mu);
    snprintf(g_vs_path, sizeof g_vs_path, "%s/vk_start.txt", dir);
    pthread_mutex_unlock(&g_vs_mu);
    DeleteFileA(g_vs_path);
}

void vk_start_device(const char *gpu, int driver_id) {
    pthread_mutex_lock(&g_vs_mu);
    snprintf(g_vs_gpu, sizeof g_vs_gpu, "%s", gpu ? gpu : "");
    g_vs_id = driver_id;
    atomic_store(&g_vs_failed, 0);
    g_vs_nk = 0;
    g_vs_lost[0] = 0;
    g_vs_time = (long long)time(NULL);
    pthread_mutex_unlock(&g_vs_mu);
    vs_write();
}

void vk_start_pipe_failed(const char *a, const char *b) {
    atomic_fetch_add(&g_vs_failed, 1);
    char key[sizeof *g_vs_keys];
    snprintf(key, sizeof key, "%s%s%s", a ? a : "-", b ? "+" : "", b ? b : "");
    pthread_mutex_lock(&g_vs_mu);
    int seen = 0;
    for (int i = 0; i < g_vs_nk && !seen; i++) seen = !strcmp(g_vs_keys[i], key);
    if (!seen && g_vs_nk < VK_START_KEYS) memcpy(g_vs_keys[g_vs_nk++], key, sizeof key);
    pthread_mutex_unlock(&g_vs_mu);
    atomic_store(&g_vs_dirty, 1);
}

void vk_start_lost(VkResult r) {
    pthread_mutex_lock(&g_vs_mu);
    snprintf(g_vs_lost, sizeof g_vs_lost, "%s", vk_result_str(r));
    pthread_mutex_unlock(&g_vs_mu);
    vs_write();
}

void vk_start_tick(void) {
    if (!atomic_load(&g_vs_dirty)) return;
    uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    if (now - g_vs_last_ns < 2000000000ull) return;
    g_vs_last_ns = now;
    vs_write();
}
