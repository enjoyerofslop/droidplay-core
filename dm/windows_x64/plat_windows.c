// Windows 11 x64 platform compatibility layer for droidplay-core (dm/windows_x64).
// Implements POSIX/Darwin stand-ins declared in compat/dm_windows_x64.h using Win32 APIs.
// SPDX-License-Identifier: MIT

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <bcrypt.h>
#include <sys/resource.h>

#undef open
#undef mkdir
#undef lstat
#undef ftruncate
#undef fcntl
#undef sysconf
#undef clonefile
#undef renamex_np
#undef pthread_setname_np

#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <sys/sysctl.h>
#include "dm.h"
#include "x64_jit.h"

// ---- Thread-local ARM64 register slots (0=K18, 1=KTLS/tpidr_el0, 2=KTLR/tpidrro_el0, 3=KGATE) ----
static __thread uint64_t t_x64_slots[4];
uint64_t *dm_x64_slots_ptr(void) { return t_x64_slots; }
void *dm_slot_get(pthread_key_t k) { return k < 4 ? (void *)(uintptr_t)t_x64_slots[k] : NULL; }
void dm_slot_set(pthread_key_t k, const void *v) { if (k < 4) t_x64_slots[k] = (uint64_t)(uintptr_t)v; }
void dm_slots_thread_init(void) { dm_x64_thread_init(); }
int64_t dm_slot_keypage_value(pthread_key_t k) { return (int64_t)k * 8; }
void dm_slots_x18_restore(void) {}

// ---- Thread identity, stack bounds, CPU time, QoS ----
uint32_t dm_win_tid(void) { return (uint32_t)GetCurrentThreadId(); }
int dm_win_sched_getcpu(void) { return (int)GetCurrentProcessorNumber(); }

static __thread qos_class_t t_qos = QOS_CLASS_DEFAULT;
int dm_win_qos_set(qos_class_t q) {
    t_qos = q;
    int prio = q >= QOS_CLASS_USER_INTERACTIVE ? THREAD_PRIORITY_HIGHEST
             : q >= QOS_CLASS_USER_INITIATED ? THREAD_PRIORITY_ABOVE_NORMAL
             : q >= QOS_CLASS_DEFAULT ? THREAD_PRIORITY_NORMAL
             : q >= QOS_CLASS_UTILITY ? THREAD_PRIORITY_BELOW_NORMAL
             : THREAD_PRIORITY_LOWEST;
    SetThreadPriority(GetCurrentThread(), prio);
    return 0;
}
qos_class_t dm_win_qos_get(void) { return t_qos; }

size_t dm_win_stack_info(void **top) {
    void *gtop = NULL; size_t gsz = 0;
    if (dm_x64_main_guest_stack(&gtop, &gsz)) {
        if (top) *top = gtop;
        return gsz;
    }
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    if (top) *top = (void *)hi;
    return (size_t)(hi - lo);
}

int dm_win_set_thread_name(const char *name) {
    if (!name) return 0;
    typedef HRESULT (WINAPI *PFN_SetThreadDescription)(HANDLE, PCWSTR);
    static PFN_SetThreadDescription pfn;
    static int init;
    if (!init) {
        init = 1;
        HMODULE k = GetModuleHandleW(L"kernel32.dll");
        if (k) pfn = (PFN_SetThreadDescription)(void *)GetProcAddress(k, "SetThreadDescription");
    }
    if (!pfn) return 0;
    WCHAR wbuf[128];
    if (MultiByteToWideChar(CP_UTF8, 0, name, -1, wbuf, 128) > 0) pfn(GetCurrentThread(), wbuf);
    return 0;
}

uint64_t dm_win_thread_cpu_ns(dm_cpuclock_t c) {
    (void)c;
    FILETIME cr, ex, kn, us;
    if (!GetThreadTimes(GetCurrentThread(), &cr, &ex, &kn, &us)) return 0;
    ULARGE_INTEGER k, u;
    k.LowPart = kn.dwLowDateTime; k.HighPart = kn.dwHighDateTime;
    u.LowPart = us.dwLowDateTime; u.HighPart = us.dwHighDateTime;
    return (k.QuadPart + u.QuadPart) * 100ull;
}

// ---- Monotonic time & high-resolution wait ----
static LARGE_INTEGER g_qpc_freq;
static void qpc_init(void) {
    if (!g_qpc_freq.QuadPart) QueryPerformanceFrequency(&g_qpc_freq);
}

uint64_t mach_absolute_time(void) {
    qpc_init();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    // Avoid overflow: split seconds + remainder
    uint64_t f = (uint64_t)g_qpc_freq.QuadPart;
    uint64_t q = (uint64_t)now.QuadPart;
    return (q / f) * 1000000000ull + ((q % f) * 1000000000ull) / f;
}

uint64_t clock_gettime_nsec_np(clockid_t c) {
    if (c == CLOCK_MONOTONIC) return mach_absolute_time();
    struct timespec ts;
    if (clock_gettime(c, &ts) != 0) return mach_absolute_time();
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

kern_return_t mach_wait_until(uint64_t deadline) {
    uint64_t now = mach_absolute_time();
    if (deadline <= now) return KERN_SUCCESS;
    uint64_t rem = deadline - now;
    if (rem > 2000000ull) {
        // Use WaitableTimer with high resolution if available
        static __thread HANDLE t_timer = NULL;
        if (!t_timer) {
            t_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!t_timer) t_timer = CreateWaitableTimerW(NULL, TRUE, NULL);
        }
        if (t_timer) {
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)((rem - 500000ull) / 100ull);
            if (due.QuadPart < 0 && SetWaitableTimer(t_timer, &due, 0, NULL, NULL, FALSE)) {
                WaitForSingleObject(t_timer, INFINITE);
            }
        } else {
            Sleep((DWORD)((rem - 1000000ull) / 1000000ull));
        }
    }
    while (mach_absolute_time() < deadline) YieldProcessor();
    return KERN_SUCCESS;
}

// ---- System & environment helpers ----
int getpagesize(void) { return 4096; }

long dm_win_sysconf(int name) {
    if (name == _SC_PAGESIZE) return 4096;
    if (name == _SC_NPROCESSORS_ONLN) {
        SYSTEM_INFO si; GetSystemInfo(&si); return (long)si.dwNumberOfProcessors;
    }
    if (name == _SC_OPEN_MAX) return 4096;
    return -1;
}

int setenv(const char *name, const char *value, int overwrite) {
    if (!name || !value) return -1;
    if (!overwrite && getenv(name)) return 0;
    return _putenv_s(name, value) == 0 ? 0 : -1;
}

int unsetenv(const char *name) {
    if (!name) return -1;
    return _putenv_s(name, "") == 0 ? 0 : -1;
}

char *realpath(const char *path, char *resolved) {
    if (!path) return NULL;
    char *out = resolved ? resolved : (char *)malloc(PATH_MAX);
    if (!out) return NULL;
    if (!_fullpath(out, path, PATH_MAX)) {
        if (!resolved) free(out);
        errno = ENOENT;
        return NULL;
    }
    return out;
}

struct tm *localtime_r(const time_t *t, struct tm *out) {
    return localtime_s(out, t) == 0 ? out : NULL;
}

struct tm *gmtime_r(const time_t *t, struct tm *out) {
    return gmtime_s(out, t) == 0 ? out : NULL;
}

time_t timegm(struct tm *tm) {
    return (time_t)_mkgmtime64(tm);
}

void *memmem(const void *haystack, size_t hlen, const void *needle, size_t nlen) {
    if (!nlen) return (void *)haystack;
    if (nlen > hlen) return NULL;
    const uint8_t *h = (const uint8_t *)haystack;
    const uint8_t *n = (const uint8_t *)needle;
    size_t last = hlen - nlen;
    for (size_t i = 0; i <= last; i++) {
        if (h[i] == n[0] && memcmp(h + i, n, nlen) == 0) return (void *)(h + i);
    }
    return NULL;
}

char *strndup(const char *s, size_t n) {
    size_t l = strnlen(s, n);
    char *p = (char *)malloc(l + 1);
    if (!p) return NULL;
    memcpy(p, s, l); p[l] = 0;
    return p;
}

size_t strlcpy(char *dst, const char *src, size_t size) {
    size_t n = strlen(src);
    if (size) { size_t c = n < size - 1 ? n : size - 1; memcpy(dst, src, c); dst[c] = 0; }
    return n;
}

size_t strlcat(char *dst, const char *src, size_t size) {
    size_t dl = strnlen(dst, size);
    if (dl == size) return size + strlen(src);
    return dl + strlcpy(dst + dl, src, size - dl);
}

void arc4random_buf(void *buf, size_t n) {
    if (!n) return;
    if (BCryptGenRandom(NULL, (PUCHAR)buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        uint8_t *p = (uint8_t *)buf;
        uint64_t s = mach_absolute_time() ^ ((uint64_t)GetCurrentThreadId() << 32);
        for (size_t i = 0; i < n; i++) { s = s * 6364136223846793005ull + 1442695040888963407ull; p[i] = (uint8_t)(s >> 56); }
    }
}

uint32_t arc4random(void) {
    uint32_t v = 0; arc4random_buf(&v, sizeof v); return v;
}

// ---- File I/O (O_BINARY forced, 64-bit offsets, thread-safe pread/pwrite) ----
static pthread_mutex_t g_io_mu[64];
static pthread_once_t g_io_once = PTHREAD_ONCE_INIT;
static void io_mu_init(void) { for (int i = 0; i < 64; i++) pthread_mutex_init(&g_io_mu[i], NULL); }

int dm_win_open(const char *path, int flags, ...) {
    int mode = 0666;
    if (flags & O_CREAT) {
        va_list ap; va_start(ap, flags); mode = va_arg(ap, int); va_end(ap);
    }
    int wflags = flags | O_BINARY;
    return _open(path, wflags, mode & 0600 ? (_S_IREAD | _S_IWRITE) : _S_IREAD);
}

ssize_t pread(int fd, void *buf, size_t count, int64_t offset) {
    if (fd < 0 || offset < 0) { errno = EINVAL; return -1; }
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    pthread_once(&g_io_once, io_mu_init);
    pthread_mutex_t *mu = &g_io_mu[(unsigned)fd & 63u];
    pthread_mutex_lock(mu);
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0;
    while (done < count) {
        DWORD chunk = (count - done) > 0x40000000u ? 0x40000000u : (DWORD)(count - done);
        OVERLAPPED ov; memset(&ov, 0, sizeof ov);
        uint64_t pos = (uint64_t)offset + done;
        ov.Offset = (DWORD)(pos & 0xffffffffu);
        ov.OffsetHigh = (DWORD)(pos >> 32);
        DWORD got = 0;
        if (!ReadFile(h, dst + done, chunk, &got, &ov)) {
            DWORD err = GetLastError();
            if (err == ERROR_HANDLE_EOF) break;
            pthread_mutex_unlock(mu);
            errno = EIO;
            return done ? (ssize_t)done : -1;
        }
        if (got == 0) break;
        done += got;
    }
    pthread_mutex_unlock(mu);
    return (ssize_t)done;
}

ssize_t pwrite(int fd, const void *buf, size_t count, int64_t offset) {
    if (fd < 0 || offset < 0) { errno = EINVAL; return -1; }
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    pthread_once(&g_io_once, io_mu_init);
    pthread_mutex_t *mu = &g_io_mu[(unsigned)fd & 63u];
    pthread_mutex_lock(mu);
    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0;
    while (done < count) {
        DWORD chunk = (count - done) > 0x40000000u ? 0x40000000u : (DWORD)(count - done);
        OVERLAPPED ov; memset(&ov, 0, sizeof ov);
        uint64_t pos = (uint64_t)offset + done;
        ov.Offset = (DWORD)(pos & 0xffffffffu);
        ov.OffsetHigh = (DWORD)(pos >> 32);
        DWORD put = 0;
        if (!WriteFile(h, src + done, chunk, &put, &ov)) {
            pthread_mutex_unlock(mu);
            errno = EIO;
            return done ? (ssize_t)done : -1;
        }
        if (put == 0) break;
        done += put;
    }
    pthread_mutex_unlock(mu);
    return (ssize_t)done;
}

int fsync(int fd) { return _commit(fd); }
int dm_win_ftruncate(int fd, int64_t length) { return _chsize_s(fd, length) == 0 ? 0 : -1; }
int dm_win_lstat(const char *path, struct stat *st) { return stat(path, st); }

int dm_win_fcntl(int fd, int cmd, ...) {
    if (cmd == F_FULLFSYNC) return _commit(fd);
    if (cmd == F_DUPFD_CLOEXEC) return _dup(fd);
    if (cmd == F_GETPATH) {
        va_list ap; va_start(ap, cmd); char *out = va_arg(ap, char *); va_end(ap);
        HANDLE h = (HANDLE)_get_osfhandle(fd);
        if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
        DWORD n = GetFinalPathNameByHandleA(h, out, PATH_MAX - 1, FILE_NAME_NORMALIZED);
        if (!n || n >= PATH_MAX) { errno = EBADF; return -1; }
        if (strncmp(out, "\\\\?\\", 4) == 0) memmove(out, out + 4, strlen(out + 4) + 1);
        return 0;
    }
    if (cmd == F_GETFL || cmd == F_SETFL || cmd == F_GETFD || cmd == F_SETFD) return 0;
    return 0;
}

// Recursive file/directory copy (stand-in for Darwin clonefile)
static int copy_file_plain(const char *src, const char *dst) {
    return CopyFileA(src, dst, FALSE) ? 0 : -1;
}

int dm_win_clonefile(const char *src, const char *dst, int flags) {
    (void)flags;
    struct stat st;
    if (stat(src, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return copy_file_plain(src, dst);
    if (_mkdir(dst) != 0 && errno != EEXIST) return -1;
    DIR *d = opendir(src);
    if (!d) return -1;
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char s[PATH_MAX], t[PATH_MAX];
        snprintf(s, sizeof s, "%s/%s", src, de->d_name);
        snprintf(t, sizeof t, "%s/%s", dst, de->d_name);
        if (dm_win_clonefile(s, t, 0) != 0) { rc = -1; break; }
    }
    closedir(d);
    return rc;
}

int dm_win_swap_by_renames(const char *from, const char *to) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s.swap", to);
    if (rename(to, tmp) != 0) return -1;
    if (rename(from, to) != 0) { rename(tmp, to); return -1; }
    if (rename(tmp, from) != 0) {
        // 'to' now holds the new save safely; leave 'tmp' for next recovery if rename back fails
        return 0;
    }
    return 0;
}

void dm_win_swap_recover(const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s.swap", path);
    struct stat st;
    if (stat(tmp, &st) == 0 && stat(path, &st) != 0) rename(tmp, path);
}

int dm_win_renamex_np(const char *from, const char *to, unsigned flags) {
    if (flags & RENAME_SWAP) return dm_win_swap_by_renames(from, to);
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
}

// ---- Virtual memory: mmap / munmap / mprotect / madvise / mincore ----
#define VMA_MAX 1024
typedef struct {
    uintptr_t base;
    size_t len;
    HANDLE mapping;
    int is_file;
} vma_t;
static vma_t g_vma[VMA_MAX];
static int g_nvma;
static pthread_mutex_t g_vma_mu = PTHREAD_MUTEX_INITIALIZER;

static DWORD prot_to_win(int prot) {
    int r = prot & PROT_READ, w = prot & PROT_WRITE, x = prot & PROT_EXEC;
    if (x) return w ? PAGE_EXECUTE_READWRITE : (r ? PAGE_EXECUTE_READ : PAGE_EXECUTE);
    if (w) return PAGE_READWRITE;
    if (r) return PAGE_READONLY;
    return PAGE_NOACCESS;
}

static void vma_add(uintptr_t base, size_t len, HANDLE mapping, int is_file) {
    pthread_mutex_lock(&g_vma_mu);
    if (g_nvma < VMA_MAX) g_vma[g_nvma++] = (vma_t){base, len, mapping, is_file};
    pthread_mutex_unlock(&g_vma_mu);
}

static int vma_find_containing(uintptr_t addr, size_t len, vma_t *out) {
    pthread_mutex_lock(&g_vma_mu);
    for (int i = 0; i < g_nvma; i++) {
        if (addr >= g_vma[i].base && addr + len <= g_vma[i].base + g_vma[i].len) {
            if (out) *out = g_vma[i];
            pthread_mutex_unlock(&g_vma_mu);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_vma_mu);
    return 0;
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t offset) {
    if (!len) { errno = EINVAL; return MAP_FAILED; }
    size_t alen = (len + 4095u) & ~(size_t)4095u;
    DWORD wp = prot_to_win(prot);

    if (fd >= 0 && !(flags & MAP_ANONYMOUS)) {
        HANDLE hf = (HANDLE)_get_osfhandle(fd);
        if (hf == INVALID_HANDLE_VALUE) { errno = EBADF; return MAP_FAILED; }
        DWORD fprot = (prot & PROT_WRITE) ? PAGE_READWRITE : PAGE_READONLY;
        DWORD access = (prot & PROT_WRITE)
            ? ((flags & MAP_PRIVATE) ? FILE_MAP_COPY : FILE_MAP_WRITE)
            : FILE_MAP_READ;
        HANDLE hm = CreateFileMappingW(hf, NULL, fprot, 0, 0, NULL);
        if (!hm) { errno = ENOMEM; return MAP_FAILED; }
        void *p = MapViewOfFileEx(hm, access, (DWORD)((uint64_t)offset >> 32),
                                  (DWORD)((uint64_t)offset & 0xffffffffu), len,
                                  (flags & MAP_FIXED) ? addr : NULL);
        if (!p) { CloseHandle(hm); errno = ENOMEM; return MAP_FAILED; }
        vma_add((uintptr_t)p, alen, hm, 1);
        return p;
    }

    if ((flags & MAP_FIXED) && addr) {
        uintptr_t a = (uintptr_t)addr;
        vma_t v;
        if (vma_find_containing(a, alen, &v) && !v.is_file) {
            if (prot == PROT_NONE) {
                VirtualFree((void *)a, alen, MEM_DECOMMIT);
                return (void *)a;
            }
            // POSIX MAP_FIXED anonymous guarantees zero-filled fresh pages if already committed
            MEMORY_BASIC_INFORMATION mbi;
            if (VirtualQuery((void *)a, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
                VirtualFree((void *)a, alen, MEM_DECOMMIT);
            }
            if (!VirtualAlloc((void *)a, alen, MEM_COMMIT, wp)) { errno = ENOMEM; return MAP_FAILED; }
            return (void *)a;
        }
        DWORD atype = (prot == PROT_NONE) ? MEM_RESERVE : (MEM_RESERVE | MEM_COMMIT);
        void *p = VirtualAlloc(addr, alen, atype, wp);
        if (!p) { errno = ENOMEM; return MAP_FAILED; }
        vma_add((uintptr_t)p, alen, NULL, 0);
        return p;
    }

    DWORD atype = (prot == PROT_NONE) ? MEM_RESERVE : (MEM_RESERVE | MEM_COMMIT);
    void *p = VirtualAlloc(NULL, alen, atype, wp);
    if (!p) { errno = ENOMEM; return MAP_FAILED; }
    vma_add((uintptr_t)p, alen, NULL, 0);
    return p;
}

int mprotect(void *addr, size_t len, int prot) {
    if (!len) return 0;
    uintptr_t lo = (uintptr_t)addr & ~(uintptr_t)4095u;
    uintptr_t hi = ((uintptr_t)addr + len + 4095u) & ~(uintptr_t)4095u;
    DWORD wp = prot_to_win(prot);
    uintptr_t cur = lo;
    while (cur < hi) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)cur, &mbi, sizeof mbi)) { errno = ENOMEM; return -1; }
        uintptr_t seg_end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (seg_end > hi) seg_end = hi;
        size_t seg_len = seg_end - cur;
        if (mbi.State == MEM_RESERVE) {
            if (prot != PROT_NONE) {
                if (!VirtualAlloc((LPVOID)cur, seg_len, MEM_COMMIT, wp)) { errno = ENOMEM; return -1; }
            }
        } else if (mbi.State == MEM_COMMIT) {
            DWORD old = 0;
            if (!VirtualProtect((LPVOID)cur, seg_len, wp, &old)) { errno = EACCES; return -1; }
        } else {
            errno = ENOMEM;
            return -1;
        }
        cur = seg_end;
    }
    return 0;
}

int munmap(void *addr, size_t len) {
    if (!addr || !len) return 0;
    uintptr_t a = (uintptr_t)addr;
    size_t alen = (len + 4095u) & ~(size_t)4095u;
    pthread_mutex_lock(&g_vma_mu);
    for (int i = 0; i < g_nvma; i++) {
        if (g_vma[i].base == a && alen >= g_vma[i].len) {
            vma_t v = g_vma[i];
            g_vma[i] = g_vma[--g_nvma];
            pthread_mutex_unlock(&g_vma_mu);
            if (v.is_file) { UnmapViewOfFile((LPCVOID)v.base); if (v.mapping) CloseHandle(v.mapping); }
            else VirtualFree((LPVOID)v.base, 0, MEM_RELEASE);
            return 0;
        }
        if (a >= g_vma[i].base && a + alen <= g_vma[i].base + g_vma[i].len && !g_vma[i].is_file) {
            pthread_mutex_unlock(&g_vma_mu);
            VirtualFree((LPVOID)a, alen, MEM_DECOMMIT);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_vma_mu);
    VirtualFree((LPVOID)a, 0, MEM_RELEASE);
    return 0;
}

int madvise(void *addr, size_t len, int advice) {
    if ((advice == MADV_DONTNEED || advice == MADV_FREE) && addr && len) {
        (void)VirtualAlloc(addr, len, MEM_RESET, PAGE_READWRITE);
    }
    return 0;
}

int dm_win_getrusage(int who, struct rusage *ru) {
    (void)who;
    if (!ru) return -1;
    memset(ru, 0, sizeof *ru);
    FILETIME ct, et, kt, ut;
    if (GetProcessTimes(GetCurrentProcess(), &ct, &et, &kt, &ut)) {
        uint64_t k = (((uint64_t)kt.dwHighDateTime << 32) | kt.dwLowDateTime) / 10ull;
        uint64_t u = (((uint64_t)ut.dwHighDateTime << 32) | ut.dwLowDateTime) / 10ull;
        ru->ru_stime.tv_sec = (long)(k / 1000000ull);
        ru->ru_stime.tv_usec = (long)(k % 1000000ull);
        ru->ru_utime.tv_sec = (long)(u / 1000000ull);
        ru->ru_utime.tv_usec = (long)(u % 1000000ull);
    }
    return 0;
}

int mincore(void *addr, size_t len, unsigned char *vec) {
    size_t n = (len + 4095u) / 4096u;
    memset(vec, MINCORE_INCORE, n);
    (void)addr;
    return 0;
}

// ---- Mach VM & Task/Thread queries ----
kern_return_t vm_read_overwrite(mach_port_t task, vm_address_t addr, vm_size_t size, vm_address_t data, vm_size_t *out) {
    (void)task;
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)addr, (LPVOID)data, (SIZE_T)size, &got)) {
        if (out) *out = 0;
        return KERN_FAILURE;
    }
    if (out) *out = (vm_size_t)got;
    return got == size ? KERN_SUCCESS : KERN_FAILURE;
}

kern_return_t vm_allocate(mach_port_t task, vm_address_t *addr, vm_size_t size, int flags) {
    (void)task; (void)flags;
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return KERN_FAILURE;
    *addr = (vm_address_t)p;
    return KERN_SUCCESS;
}

kern_return_t vm_deallocate(mach_port_t task, vm_address_t addr, vm_size_t size) {
    (void)task;
    return munmap((void *)addr, size) == 0 ? KERN_SUCCESS : KERN_FAILURE;
}

kern_return_t vm_region_64(mach_port_t t, vm_address_t *a, vm_size_t *s, int f, vm_region_info_t info, mach_msg_type_number_t *n, mach_port_t *o) {
    (void)t; (void)f; (void)n;
    if (o) *o = 0;
    MEMORY_BASIC_INFORMATION mbi;
    uintptr_t cur = (uintptr_t)*a;
    for (int iter = 0; iter < 64; iter++) {
        if (!VirtualQuery((LPCVOID)cur, &mbi, sizeof mbi)) return KERN_FAILURE;
        if (mbi.State == MEM_COMMIT) {
            *a = (vm_address_t)mbi.BaseAddress;
            *s = (vm_size_t)mbi.RegionSize;
            vm_region_basic_info_data_64_t *bi = (vm_region_basic_info_data_64_t *)info;
            if (bi) {
                vm_prot_t p = 0;
                DWORD pr = mbi.Protect & 0xff;
                if (pr == PAGE_READONLY || pr == PAGE_READWRITE || pr == PAGE_WRITECOPY ||
                    pr == PAGE_EXECUTE_READ || pr == PAGE_EXECUTE_READWRITE || pr == PAGE_EXECUTE_WRITECOPY) p |= VM_PROT_READ;
                if (pr == PAGE_READWRITE || pr == PAGE_WRITECOPY || pr == PAGE_EXECUTE_READWRITE || pr == PAGE_EXECUTE_WRITECOPY) p |= VM_PROT_WRITE;
                if (pr == PAGE_EXECUTE || pr == PAGE_EXECUTE_READ || pr == PAGE_EXECUTE_READWRITE || pr == PAGE_EXECUTE_WRITECOPY) p |= VM_PROT_EXECUTE;
                bi->protection = bi->max_protection = p;
            }
            return KERN_SUCCESS;
        }
        cur = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return KERN_FAILURE;
}

kern_return_t thread_info(mach_port_t t, int flavor, thread_info_t out, mach_msg_type_number_t *n) {
    if (flavor != THREAD_BASIC_INFO || !out) return KERN_INVALID_ARGUMENT;
    thread_basic_info_data_t *bi = (thread_basic_info_data_t *)(void *)out;
    memset(bi, 0, sizeof *bi);
    uint64_t ns = (t == dm_win_tid()) ? dm_win_thread_cpu_ns(t) : 0;
    bi->user_time.seconds = (int)(ns / 1000000000ull);
    bi->user_time.microseconds = (int)((ns % 1000000000ull) / 1000ull);
    bi->run_state = TH_STATE_RUNNING;
    if (n) *n = THREAD_BASIC_INFO_COUNT;
    return KERN_SUCCESS;
}

kern_return_t task_info(mach_port_t t, int flavor, task_info_t out, mach_msg_type_number_t *n) {
    (void)t; (void)n;
    if (flavor != TASK_VM_INFO || !out) return KERN_FAILURE;
    PROCESS_MEMORY_COUNTERS_EX pmc;
    memset(&pmc, 0, sizeof pmc);
    pmc.cb = sizeof pmc;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof pmc)) return KERN_FAILURE;
    task_vm_info_data_t *vi = (task_vm_info_data_t *)(void *)out;
    vi->virtual_size = pmc.PrivateUsage;
    vi->resident_size = vi->phys_footprint = pmc.WorkingSetSize;
    vi->resident_size_peak = pmc.PeakWorkingSetSize;
    return KERN_SUCCESS;
}

kern_return_t dm_win_rt_declare(mach_port_t t, uint64_t period_ns, uint64_t comp_ns) {
    (void)t; (void)period_ns; (void)comp_ns; return KERN_FAILURE;
}
int dm_win_rt_declared(mach_port_t t, uint64_t *period_ns, uint64_t *comp_ns) {
    (void)t; (void)period_ns; (void)comp_ns; return 0;
}

int dm_win_sysctl(int *mib, unsigned n, void *out, size_t *outn, void *in, size_t inn) {
    (void)in; (void)inn;
    if (n == 4 && mib[0] == CTL_KERN && mib[1] == KERN_PROC && mib[2] == KERN_PROC_PID && out && outn && *outn >= sizeof(struct kinfo_proc)) {
        struct kinfo_proc *kp = (struct kinfo_proc *)out;
        memset(kp, 0, sizeof *kp);
        struct timeval tv; gettimeofday(&tv, NULL);
        kp->kp_proc.p_starttime = tv;
        *outn = sizeof *kp;
        return 0;
    }
    errno = ENOENT;
    return -1;
}

// ---- dlopen / dlsym / dladdr ----
void *dlopen(const char *path, int mode) {
    (void)mode;
    if (!path) return (void *)GetModuleHandleA(NULL);
    return (void *)LoadLibraryA(path);
}
void *dlsym(void *handle, const char *sym) {
    HMODULE m = handle ? (HMODULE)handle : GetModuleHandleA(NULL);
    return (void *)GetProcAddress(m, sym);
}
int dlclose(void *handle) {
    return handle ? (FreeLibrary((HMODULE)handle) ? 0 : -1) : 0;
}
const char *dlerror(void) { return "win32 LoadLibrary/GetProcAddress error"; }
int dladdr(const void *addr, Dl_info *info) {
    if (!info) return 0;
    memset(info, 0, sizeof *info);
    HMODULE m = NULL;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)addr, &m)) {
        info->dli_fbase = (void *)m;
        info->dli_saddr = (void *)addr;
        info->dli_sname = "host_fn";
        return 1;
    }
    return 0;
}

// ---- libdispatch stand-in (counting semaphores + global async queue) ----
dispatch_time_t dispatch_time(dispatch_time_t when, int64_t delta) {
    if (when == DISPATCH_TIME_FOREVER) return DISPATCH_TIME_FOREVER;
    uint64_t base = when == DISPATCH_TIME_NOW ? mach_absolute_time() : when;
    if (delta < 0 && (uint64_t)(-delta) >= base) return 0;
    return base + (uint64_t)delta;
}
dispatch_semaphore_t dispatch_semaphore_create(long value) {
    dispatch_semaphore_t s = (dispatch_semaphore_t)calloc(1, sizeof *s);
    if (!s) return NULL;
    pthread_mutex_init(&s->m, NULL);
    pthread_cond_init(&s->c, NULL);
    s->v = value;
    return s;
}
long dispatch_semaphore_signal(dispatch_semaphore_t s) {
    pthread_mutex_lock(&s->m);
    s->v++;
    long woken = s->v <= 0 ? 1 : 0;
    pthread_cond_signal(&s->c);
    pthread_mutex_unlock(&s->m);
    return woken;
}
long dispatch_semaphore_wait(dispatch_semaphore_t s, dispatch_time_t timeout) {
    pthread_mutex_lock(&s->m);
    while (s->v <= 0) {
        if (timeout == DISPATCH_TIME_FOREVER) {
            pthread_cond_wait(&s->c, &s->m);
        } else {
            uint64_t now = mach_absolute_time();
            if (timeout <= now) { pthread_mutex_unlock(&s->m); return 1; }
            uint64_t rem = timeout - now;
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += (time_t)(rem / 1000000000ull);
            ts.tv_nsec += (long)(rem % 1000000000ull);
            if (ts.tv_nsec >= 1000000000l) { ts.tv_sec++; ts.tv_nsec -= 1000000000l; }
            if (pthread_cond_timedwait(&s->c, &s->m, &ts) == ETIMEDOUT && s->v <= 0) {
                pthread_mutex_unlock(&s->m); return 1;
            }
        }
    }
    s->v--;
    pthread_mutex_unlock(&s->m);
    return 0;
}
void dispatch_release(void *o) {
    dispatch_semaphore_t s = (dispatch_semaphore_t)o;
    if (!s) return;
    pthread_mutex_destroy(&s->m); pthread_cond_destroy(&s->c); free(s);
}
struct dm_dispatch_queue { long qos; };
static struct dm_dispatch_queue g_global_q[6];
dispatch_queue_t dispatch_get_global_queue(long qos, unsigned long flags) {
    (void)flags;
    long i = qos >= QOS_CLASS_USER_INTERACTIVE ? 0 : qos >= QOS_CLASS_USER_INITIATED ? 1 : qos >= QOS_CLASS_DEFAULT ? 2 : qos >= QOS_CLASS_UTILITY ? 3 : qos ? 4 : 5;
    g_global_q[i].qos = qos;
    return &g_global_q[i];
}
typedef struct { void *ctx; void (*work)(void *); long qos; } dm_async_item;
static void *dm_async_main(void *p) {
    dm_async_item it = *(dm_async_item *)p; free(p);
    if (it.qos) dm_win_qos_set((qos_class_t)it.qos);
    it.work(it.ctx); return NULL;
}
void dispatch_async_f(dispatch_queue_t q, void *ctx, void (*work)(void *)) {
    dm_async_item *it = (dm_async_item *)malloc(sizeof *it); pthread_t th;
    if (!it) { work(ctx); return; }
    *it = (dm_async_item){ctx, work, q ? q->qos : 0};
    if (pthread_create(&th, NULL, dm_async_main, it)) { free(it); work(ctx); return; }
    pthread_detach(th);
}

// ---- Stable mergesort (from plat_android.c) ----
int mergesort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *)) {
    if (n < 2 || !size) return 0;
    char *a = (char *)base, *t = (char *)malloc(n * size);
    if (!t) { errno = ENOMEM; return -1; }
    for (size_t w = 1; w < n; w *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * w) {
            size_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n, i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                if (cmp(a + j * size, a + i * size) < 0) memcpy(t + k++ * size, a + j++ * size, size);
                else memcpy(t + k++ * size, a + i++ * size, size);
            }
            if (i < mid) { memcpy(t + k * size, a + i * size, (mid - i) * size); k += mid - i; }
            if (j < hi) memcpy(t + k * size, a + j * size, (hi - j) * size);
        }
        memcpy(a, t, n * size);
    }
    free(t); return 0;
}

// ---- SHA-256 (FIPS 180-4, from plat_android.c) ----
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha_block(uint32_t h[8], const uint8_t *p) {
    uint32_t w[64], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) w[i] = w[i - 16] + (ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7] + (ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10));
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = k + (ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}
int CC_SHA256_Init(CC_SHA256_CTX *c) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(c->h, iv, sizeof iv); c->len = 0; c->n = 0; return 1;
}
int CC_SHA256_Update(CC_SHA256_CTX *c, const void *d, CC_LONG n) {
    const uint8_t *p = (const uint8_t *)d; c->len += n;
    while (n) {
        uint32_t k = 64 - c->n < n ? 64 - c->n : n;
        memcpy(c->buf + c->n, p, k); c->n += k; p += k; n -= k;
        if (c->n == 64) { sha_block(c->h, c->buf); c->n = 0; }
    }
    return 1;
}
int CC_SHA256_Final(unsigned char *md, CC_SHA256_CTX *c) {
    uint64_t bits = c->len * 8; uint8_t pad = 0x80, z = 0;
    CC_SHA256_Update(c, &pad, 1);
    while (c->n != 56) CC_SHA256_Update(c, &z, 1);
    uint8_t lb[8]; for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - 8 * i));
    CC_SHA256_Update(c, lb, 8);
    for (int i = 0; i < 8; i++) { md[4 * i] = (uint8_t)(c->h[i] >> 24); md[4 * i + 1] = (uint8_t)(c->h[i] >> 16); md[4 * i + 2] = (uint8_t)(c->h[i] >> 8); md[4 * i + 3] = (uint8_t)c->h[i]; }
    return 1;
}
unsigned char *CC_SHA256(const void *d, CC_LONG n, unsigned char *md) { CC_SHA256_CTX c; CC_SHA256_Init(&c); CC_SHA256_Update(&c, d, n); CC_SHA256_Final(md, &c); return md; }

// ---- CFMutableDictionary with pointer keys (from plat_android.c) ----
struct dm_cfdict { const void **k, **v; size_t cap, n, used; };
#define CF_TOMB ((const void *)1)
static size_t cf_h(const void *k, size_t cap) { uint64_t x = (uint64_t)(uintptr_t)k * 0x9E3779B97F4A7C15ull; return (size_t)(x >> 17) & (cap - 1); }
CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef a, CFIndex cap, const void *kcb, const void *vcb) {
    (void)a; (void)cap; (void)kcb; (void)vcb;
    struct dm_cfdict *d = (struct dm_cfdict *)calloc(1, sizeof *d);
    d->cap = 64; d->k = (const void **)calloc(d->cap, sizeof *d->k); d->v = (const void **)calloc(d->cap, sizeof *d->v);
    return d;
}
static const void **cf_slot(struct dm_cfdict *d, const void *k, int insert) {
    const void **tomb = NULL;
    for (size_t i = cf_h(k, d->cap);; i = (i + 1) & (d->cap - 1)) {
        if (d->k[i] == k) return &d->k[i];
        if (d->k[i] == CF_TOMB) { if (!tomb) tomb = &d->k[i]; continue; }
        if (!d->k[i]) return insert ? (tomb ? tomb : &d->k[i]) : NULL;
    }
}
static void cf_grow(struct dm_cfdict *d) {
    const void **ok = d->k, **ov = d->v; size_t oc = d->cap;
    d->cap *= 2; d->k = (const void **)calloc(d->cap, sizeof *d->k); d->v = (const void **)calloc(d->cap, sizeof *d->v); d->used = d->n;
    for (size_t i = 0; i < oc; i++) if (ok[i] && ok[i] != CF_TOMB) { const void **s = cf_slot(d, ok[i], 1); *s = ok[i]; d->v[s - d->k] = ov[i]; }
    free(ok); free(ov);
}
const void *CFDictionaryGetValue(CFDictionaryRef d, const void *k) { const void **s = cf_slot(d, k, 0); return s ? d->v[s - d->k] : NULL; }
void CFDictionarySetValue(CFMutableDictionaryRef d, const void *k, const void *v) {
    if ((d->used + 1) * 4 > d->cap * 3) cf_grow(d);
    const void **s = cf_slot(d, k, 1);
    if (*s != k) { if (!*s) d->used++; *s = k; d->n++; }
    d->v[s - d->k] = v;
}
void CFDictionaryRemoveValue(CFMutableDictionaryRef d, const void *k) { const void **s = cf_slot(d, k, 0); if (s) { *s = CF_TOMB; d->v[s - d->k] = NULL; d->n--; } }
CFIndex CFDictionaryGetCount(CFDictionaryRef d) { return (CFIndex)d->n; }
void CFRelease(CFTypeRef o) { struct dm_cfdict *d = (struct dm_cfdict *)o; if (d) { free(d->k); free(d->v); free(d); } }

// ---- Windows Vectored Exception Handler (VEH) for nvn_dirty write-protect & crash diagnostics ----
static int (*g_veh_fault_hook)(void *addr, int is_write, void *uc);
extern void dm_win_crash_report(uint32_t code, void *addr, int is_write, uint64_t host_rip);
static LONG CALLBACK dm_win_veh(PEXCEPTION_POINTERS ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        int is_write = ep->ExceptionRecord->ExceptionInformation[0] == 1;
        void *addr = (void *)(uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
        if (g_veh_fault_hook && g_veh_fault_hook(addr, is_write, NULL)) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG WINAPI dm_win_unhandled(PEXCEPTION_POINTERS ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    void *addr = ep->ExceptionRecord->NumberParameters >= 2
        ? (void *)(uintptr_t)ep->ExceptionRecord->ExceptionInformation[1]
        : ep->ExceptionRecord->ExceptionAddress;
    int is_write = (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        ? (ep->ExceptionRecord->ExceptionInformation[0] == 1) : 0;
    uint64_t rip = ep->ContextRecord ? ep->ContextRecord->Rip : 0;
    dm_win_crash_report((uint32_t)code, addr, is_write, rip);
    return EXCEPTION_EXECUTE_HANDLER;
}

void dm_win_install_veh(int (*fault_fn)(void *addr, int is_write, void *uc)) {
    static int installed;
    g_veh_fault_hook = fault_fn;
    if (!installed) {
        installed = 1;
        AddVectoredExceptionHandler(1, dm_win_veh);
        SetUnhandledExceptionFilter(dm_win_unhandled);
    }
}

const struct mach_header_64 _mh_execute_header = { 0xfeedfacfu };
