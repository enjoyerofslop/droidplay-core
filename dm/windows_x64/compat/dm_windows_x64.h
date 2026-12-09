// Windows 11 x64 (llvm-mingw UCRT, x86_64-w64-mingw32) stand-ins for the Darwin/POSIX interfaces
// the shared droidplay-core host (dm/host, dm/gfx) uses. Force-included into every C source built
// for Windows x64 (-include dm_windows_x64.h). Never includes <windows.h> to avoid Win32 macro
// pollution in shared host code.
// SPDX-License-Identifier: MIT
#pragma once

#ifndef _WIN32
#error "dm_windows_x64.h is for Windows x64 builds only"
#endif

#ifndef DM_X64
#define DM_X64 1
#endif
#ifndef DM_WINDOWS_X64
#define DM_WINDOWS_X64 1
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <direct.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define TARGET_OS_IPHONE 0
#define TARGET_OS_OSX 0
#define TARGET_OS_MAC 0
#define TARGET_OS_ANDROID 0
#define TARGET_OS_WINDOWS_X64 1

typedef int boolean_t;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef MAXPATHLEN
#define MAXPATHLEN PATH_MAX
#endif
#ifndef NAME_MAX
#define NAME_MAX 255
#endif
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif

// ---- Windows UCRT file I/O & POSIX compatibility ----
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif
#ifndef O_EVTONLY
#define O_EVTONLY O_RDONLY
#endif

int dm_win_open(const char *path, int flags, ...);
#define open dm_win_open

static inline int dm_win_mkdir(const char *path, int mode) { (void)mode; return _mkdir(path); }
#define mkdir(p, m) dm_win_mkdir((p), (m))

ssize_t pread(int fd, void *buf, size_t count, int64_t offset);
ssize_t pwrite(int fd, const void *buf, size_t count, int64_t offset);
int fsync(int fd);
int dm_win_ftruncate(int fd, int64_t length);
#define ftruncate dm_win_ftruncate
int dm_win_lstat(const char *path, struct stat *st);
#define lstat dm_win_lstat
static inline int fchmod(int fd, int mode) { (void)fd; (void)mode; return 0; }
static inline int pipe(int fds[2]) { return _pipe(fds, 65536, O_BINARY); }
static inline void flockfile(FILE *f) { _lock_file(f); }
static inline void funlockfile(FILE *f) { _unlock_file(f); }

#ifndef S_ISLNK
#define S_ISLNK(m) 0
#endif

// stat timestamp compatibility (save_sync.c reads st_mtimespec.tv_sec)
// Provide helper struct via macro only if not already a struct field; save_sync.c accesses st->st_mtimespec.tv_sec.
// Wait: MinGW's struct stat has time_t st_mtime (not timespec), so we patch save_sync.c or wrap cleanly.
#ifndef DM_WIN_NO_STAT_TIMESPEC_HELPER
static inline struct timespec dm_stat_ts(time_t t) { struct timespec ts = {t, 0}; return ts; }
#endif

// fcntl commands
#ifndef F_GETFL
#define F_GETFL 3
#define F_SETFL 4
#endif
#ifndef F_GETFD
#define F_GETFD 1
#define F_SETFD 2
#define FD_CLOEXEC 1
#endif
#define F_GETPATH 0x7d01
#define F_FULLFSYNC 0x7d02
#define F_DUPFD_CLOEXEC 0x7d03
int dm_win_fcntl(int fd, int cmd, ...);
#define fcntl dm_win_fcntl

// File system extras
#define XATTR_NOFOLLOW 1
#ifndef ENOATTR
#define ENOATTR ENOENT
#endif
#ifndef ENODATA
#define ENODATA ENOENT
#endif
#ifndef RENAME_SWAP
#define RENAME_SWAP 2
#endif
int dm_win_clonefile(const char *src, const char *dst, int flags);
int dm_win_renamex_np(const char *from, const char *to, unsigned flags);
int dm_win_swap_by_renames(const char *from, const char *to);
void dm_win_swap_recover(const char *path);
#define clonefile dm_win_clonefile
#define renamex_np dm_win_renamex_np
#define dm_android_swap_recover dm_win_swap_recover
#define dm_android_swap_by_renames dm_win_swap_by_renames
static inline ssize_t getxattr(const char *p, const char *n, void *v, size_t s, uint32_t pos, int opt) {
    (void)p; (void)n; (void)v; (void)s; (void)pos; (void)opt; errno = ENOATTR; return -1;
}
static inline int setxattr(const char *p, const char *n, const void *v, size_t s, uint32_t pos, int opt) {
    (void)p; (void)n; (void)v; (void)s; (void)pos; (void)opt; errno = ENOTSUP; return -1;
}
static inline int removexattr(const char *p, const char *n, int opt) {
    (void)p; (void)n; (void)opt; errno = ENOATTR; return -1;
}

// Environment & time helpers
int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);
char *realpath(const char *path, char *resolved);
struct tm *localtime_r(const time_t *t, struct tm *out);
struct tm *gmtime_r(const time_t *t, struct tm *out);
time_t timegm(struct tm *tm);
int getpagesize(void);
long dm_win_sysconf(int name);
#ifndef _SC_PAGESIZE
#define _SC_PAGESIZE 30
#endif
#ifndef _SC_NPROCESSORS_ONLN
#define _SC_NPROCESSORS_ONLN 84
#endif
#ifndef _SC_OPEN_MAX
#define _SC_OPEN_MAX 4
#endif
#ifndef _SC_PHYS_PAGES
#define _SC_PHYS_PAGES 85
#endif
#define sysconf dm_win_sysconf

// Strings & sorting & random
void *memmem(const void *haystack, size_t hlen, const void *needle, size_t nlen);
char *strndup(const char *s, size_t n);
size_t strlcpy(char *dst, const char *src, size_t size);
size_t strlcat(char *dst, const char *src, size_t size);
int mergesort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *));
uint32_t arc4random(void);
void arc4random_buf(void *buf, size_t n);

// ---- Memory mapping (VirtualAlloc / VirtualProtect / MapViewOfFile in plat_windows.c) ----
#define PROT_NONE  0x0
#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4
#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20
#define MAP_ANON      MAP_ANONYMOUS
#define MAP_NORESERVE 0x40
#define MAP_JIT       0
#define MAP_FAILED    ((void *)(intptr_t)-1)
#define MADV_FREE     5
#define MADV_DONTNEED 4
#define MADV_WILLNEED 3
#define MINCORE_INCORE 1

void *mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t offset);
int munmap(void *addr, size_t len);
int mprotect(void *addr, size_t len, int prot);
int madvise(void *addr, size_t len, int advice);
int mincore(void *addr, size_t len, unsigned char *vec);

// ---- Signals (minimal definitions; real faults & pause use VEH + dynarmic HaltExecution) ----
#ifndef SIGBUS
#define SIGBUS 10
#endif
#ifndef SIGTRAP
#define SIGTRAP 5
#endif
#ifndef SIGALRM
#define SIGALRM 14
#endif
#ifndef SIGUSR1
#define SIGUSR1 30
#endif
#ifndef SIGUSR2
#define SIGUSR2 31
#endif
#ifndef SIGPIPE
#define SIGPIPE 13
#endif
#ifndef SA_SIGINFO
#define SA_SIGINFO 0x0040
#define SA_ONSTACK 0x0001
#define SA_RESTART 0x0002
#endif
#ifndef SIG_BLOCK
#define SIG_BLOCK 0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2
#endif
#ifndef _SIGSET_T_DEFINED
#define _SIGSET_T_DEFINED
typedef uint64_t dm_sigset_t;
#define sigset_t dm_sigset_t
#endif
typedef struct { int si_signo, si_errno, si_code; void *si_addr; } siginfo_t;
struct sigaction {
    union { void (*sa_handler)(int); void (*sa_sigaction)(int, siginfo_t *, void *); };
    sigset_t sa_mask;
    int sa_flags;
};
typedef struct { void *ss_sp; int ss_flags; size_t ss_size; } stack_t;
#ifndef SIGSTKSZ
#define SIGSTKSZ 65536
#endif
#ifndef SS_DISABLE
#define SS_DISABLE 2
#endif
#ifndef S_ISSOCK
#define S_ISSOCK(m) 0
#endif
static inline int ftrylockfile(FILE *f) { _lock_file(f); return 0; }
static inline int futimens(int fd, const struct timespec ts[2]) { (void)fd; (void)ts; return 0; }
static inline int sigwait(const sigset_t *set, int *sig) { (void)set; (void)sig; for (;;) usleep(1000000); return -1; }
static inline int asprintf(char **ret, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt); va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); return -1; }
    *ret = (char *)malloc((size_t)n + 1);
    if (!*ret) { va_end(ap2); return -1; }
    vsnprintf(*ret, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    return n;
}
static inline ssize_t getline(char **lineptr, size_t *n, FILE *stream) {
    if (!lineptr || !n || !stream) return -1;
    if (!*lineptr || *n < 64) { *n = 256; *lineptr = (char *)realloc(*lineptr, *n); if (!*lineptr) return -1; }
    size_t len = 0; int c;
    while ((c = fgetc(stream)) != EOF) {
        if (len + 2 > *n) { size_t nn = *n * 2; char *p = (char *)realloc(*lineptr, nn); if (!p) return -1; *lineptr = p; *n = nn; }
        (*lineptr)[len++] = (char)c;
        if (c == '\n') break;
    }
    if (len == 0) return -1;
    (*lineptr)[len] = '\0';
    return (ssize_t)len;
}
static inline int sigemptyset(sigset_t *s) { *s = 0; return 0; }
static inline int sigfillset(sigset_t *s) { *s = ~0ull; return 0; }
static inline int sigaddset(sigset_t *s, int sig) { if (sig > 0 && sig < 64) *s |= 1ull << sig; return 0; }
static inline int sigaction(int sig, const struct sigaction *act, struct sigaction *old) { (void)sig; (void)act; (void)old; return 0; }
static inline int sigaltstack(const stack_t *ss, stack_t *oss) { (void)ss; (void)oss; return 0; }
static inline unsigned alarm(unsigned s) { (void)s; return 0; }
static inline int pause(void) { for (;;) usleep(100000); return -1; }

// ---- Mach VM, threads, time, QoS ----
typedef int kern_return_t;
typedef uint32_t mach_port_t, thread_act_t, mach_msg_type_number_t, vm_prot_t, vm_inherit_t;
typedef uintptr_t vm_address_t, vm_size_t, mach_vm_address_t, mach_vm_size_t, vm_offset_t;
#define vm_page_size ((vm_size_t)getpagesize())
typedef thread_act_t *thread_act_array_t;
typedef int *thread_state_t, *thread_info_t, *vm_region_info_t, *task_info_t;
#define KERN_SUCCESS 0
#define KERN_FAILURE 5
#define KERN_INVALID_ARGUMENT 4
#define VM_PROT_READ 1
#define VM_PROT_WRITE 2
#define VM_PROT_EXECUTE 4
#define VM_FLAGS_ANYWHERE 1
#define VM_FLAGS_FIXED 0
#define VM_FLAGS_OVERWRITE 0x4000
#define VM_INHERIT_NONE 2
#define MACH_PORT_NULL 0
#define ARM_THREAD_STATE64 6
#define ARM_THREAD_STATE64_COUNT 68
#define THREAD_BASIC_INFO 3
#define THREAD_BASIC_INFO_COUNT 10
#define THREAD_EXTENDED_INFO 5
#define THREAD_EXTENDED_INFO_COUNT 40
#define VM_REGION_BASIC_INFO_64 9
#define VM_REGION_BASIC_INFO_COUNT_64 9
#define TASK_VM_INFO 22
#define TASK_VM_INFO_COUNT 87
#define TASK_POWER_INFO_V2 26
#define TASK_POWER_INFO_V2_COUNT 30
#define TH_STATE_RUNNING 1
#define TH_STATE_STOPPED 2
#define TH_STATE_WAITING 3
#define TH_STATE_UNINTERRUPTIBLE 4
#define TH_STATE_HALTED 5

uint32_t dm_win_tid(void);
#define gettid dm_win_tid
int dm_win_sched_getcpu(void);
#define sched_getcpu dm_win_sched_getcpu
static inline mach_port_t mach_task_self(void) { return 0; }
static inline mach_port_t mach_thread_self(void) { return dm_win_tid(); }
static inline kern_return_t mach_port_deallocate(mach_port_t t, mach_port_t p) { (void)t; (void)p; return KERN_SUCCESS; }
kern_return_t vm_read_overwrite(mach_port_t task, vm_address_t addr, vm_size_t size, vm_address_t data, vm_size_t *out);
kern_return_t vm_allocate(mach_port_t task, vm_address_t *addr, vm_size_t size, int flags);
kern_return_t vm_deallocate(mach_port_t task, vm_address_t addr, vm_size_t size);
typedef struct { vm_prot_t protection, max_protection; } vm_region_basic_info_data_64_t;
kern_return_t vm_region_64(mach_port_t t, vm_address_t *a, vm_size_t *s, int f, vm_region_info_t i, mach_msg_type_number_t *n, mach_port_t *o);
#define mach_vm_region(t, a, s, f, i, n, o) vm_region_64(t, (vm_address_t *)(a), (vm_size_t *)(s), f, i, n, o)
typedef struct { struct { int seconds, microseconds; } user_time, system_time; int cpu_usage, policy, run_state, flags, suspend_count, sleep_time; } thread_basic_info_data_t;
typedef struct { uint64_t pth_user_time, pth_system_time; int32_t pth_cpu_usage, pth_policy, pth_run_state, pth_flags, pth_sleep_time, pth_curpri, pth_priority, pth_maxpriority; char pth_name[64]; } thread_extended_info_data_t;
kern_return_t thread_info(mach_port_t t, int flavor, thread_info_t out, mach_msg_type_number_t *n);
typedef struct { uint64_t virtual_size, resident_size, resident_size_peak, phys_footprint; } task_vm_info_data_t;
typedef struct { struct { uint64_t total_user, total_system, task_interrupt_wakeups, task_platform_idle_wakeups; } cpu_energy;
                 struct { uint64_t task_gpu_utilisation; } gpu_energy; uint64_t task_ptime, task_energy; } task_power_info_v2_data_t;
kern_return_t task_info(mach_port_t t, int flavor, task_info_t out, mach_msg_type_number_t *n);
static inline kern_return_t mach_vm_remap(mach_port_t t, mach_vm_address_t *a, mach_vm_size_t s, mach_vm_size_t m, int f, mach_port_t st, mach_vm_address_t sa, boolean_t c, vm_prot_t *cur, vm_prot_t *max, vm_inherit_t i) {
    (void)t; (void)a; (void)s; (void)m; (void)f; (void)st; (void)sa; (void)c; (void)cur; (void)max; (void)i; return KERN_FAILURE;
}
static inline kern_return_t vm_remap(mach_port_t t, vm_address_t *to, vm_size_t size, vm_address_t mask, int flags, mach_port_t st, vm_address_t from, boolean_t copy,
                                     vm_prot_t *cur, vm_prot_t *max, vm_inherit_t inh) {
    (void)t; (void)to; (void)size; (void)mask; (void)flags; (void)st; (void)from; (void)copy; (void)cur; (void)max; (void)inh;
    return KERN_FAILURE;
}
static inline int getdtablesize(void) { return 4096; }
static inline int sysctlbyname(const char *n, void *o, size_t *on, const void *i, size_t in) { (void)n; (void)o; (void)on; (void)i; (void)in; errno = ENOENT; return -1; }
static inline kern_return_t thread_suspend(mach_port_t t) { (void)t; return KERN_FAILURE; }
static inline kern_return_t thread_resume(mach_port_t t) { (void)t; return KERN_FAILURE; }
static inline kern_return_t thread_get_state(mach_port_t t, int flavor, thread_state_t s, mach_msg_type_number_t *n) { (void)t; (void)flavor; (void)s; (void)n; return KERN_FAILURE; }
static inline kern_return_t task_threads(mach_port_t t, thread_act_array_t *a, mach_msg_type_number_t *n) { (void)t; *a = NULL; *n = 0; return KERN_FAILURE; }

struct __darwin_arm_thread_state64 { uint64_t __x[29], __fp, __lr, __sp, __pc; uint32_t __cpsr, __pad; };
typedef struct __darwin_arm_thread_state64 _STRUCT_ARM_THREAD_STATE64, arm_thread_state64_t;
typedef struct { uint32_t __fpsr, __fpcr; __uint128_t __v[32]; } _STRUCT_ARM_NEON_STATE64;
#define __darwin_arm_thread_state64_get_pc(s) ((s).__pc)
#define __darwin_arm_thread_state64_get_lr(s) ((s).__lr)
#define __darwin_arm_thread_state64_get_sp(s) ((s).__sp)
#define __darwin_arm_thread_state64_get_fp(s) ((s).__fp)
typedef struct { struct __darwin_arm_thread_state64 ss; _STRUCT_ARM_NEON_STATE64 ns; uint64_t esr; } dm_win_ucontext_t;
typedef dm_win_ucontext_t ucontext_t;
#define DM_SS(uc) ((uc)->ss)
#define DM_NS(uc) ((uc)->ns)
#define DM_UC_ESR(uc) ((uc)->esr)

// Thread CPU time & monotonic clock
typedef uint64_t dm_cpuclock_t;
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t;
static inline void mach_timebase_info(mach_timebase_info_data_t *t) { t->numer = 1; t->denom = 1; }
uint64_t mach_absolute_time(void);
kern_return_t mach_wait_until(uint64_t deadline);
#ifndef CLOCK_UPTIME_RAW
#define CLOCK_UPTIME_RAW CLOCK_MONOTONIC
#endif
uint64_t clock_gettime_nsec_np(clockid_t c);
#define NSEC_PER_SEC 1000000000ull
#define NSEC_PER_MSEC 1000000ull
#define NSEC_PER_USEC 1000ull
#define USEC_PER_SEC 1000000ull

// Instruction cache (notifies dynarmic to invalidate JIT cache range)
void dm_x64_icache_invalidate(void *p, size_t n);
static inline void sys_icache_invalidate(void *p, size_t n) { dm_x64_icache_invalidate(p, n); }
static inline void sys_dcache_flush(void *p, size_t n) { (void)p; (void)n; }
static inline void pthread_jit_write_protect_np(int enabled) { (void)enabled; }

// QoS & pthread Darwin helpers
typedef enum { QOS_CLASS_USER_INTERACTIVE = 0x21, QOS_CLASS_USER_INITIATED = 0x19, QOS_CLASS_DEFAULT = 0x15, QOS_CLASS_UTILITY = 0x11,
               QOS_CLASS_BACKGROUND = 0x09, QOS_CLASS_UNSPECIFIED = 0 } qos_class_t;
int dm_win_qos_set(qos_class_t q);
qos_class_t dm_win_qos_get(void);
static inline int pthread_set_qos_class_self_np(qos_class_t q, int rel) { (void)rel; return dm_win_qos_set(q); }
static inline int pthread_get_qos_class_np(pthread_t t, qos_class_t *q, int *rel) { (void)t; if (q) *q = dm_win_qos_get(); if (rel) *rel = 0; return 0; }
typedef void *pthread_override_t;
static inline pthread_override_t pthread_override_qos_class_start_np(pthread_t t, qos_class_t q, int rel) { (void)t; (void)q; (void)rel; return NULL; }
static inline int pthread_override_qos_class_end_np(pthread_override_t o) { (void)o; return 0; }
static inline mach_port_t pthread_mach_thread_np(pthread_t t) { (void)t; return dm_win_tid(); }
size_t dm_win_stack_info(void **top);
static inline void *pthread_get_stackaddr_np(pthread_t t) { (void)t; void *top = NULL; dm_win_stack_info(&top); return top; }
static inline size_t pthread_get_stacksize_np(pthread_t t) { (void)t; void *top = NULL; return dm_win_stack_info(&top); }
int dm_win_set_thread_name(const char *name);
static inline int dm_setname_self(const char *n) { return dm_win_set_thread_name(n); }
static inline int dm_setname_two(pthread_t t, const char *n) { (void)t; return dm_win_set_thread_name(n); }
#define pthread_setname_np(...) DM_SETNAME_PICK(__VA_ARGS__, dm_setname_two, dm_setname_self)(__VA_ARGS__)
#define DM_SETNAME_PICK(a, b, f, ...) f
static inline int pthread_threadid_np(pthread_t t, uint64_t *id) { (void)t; *id = (uint64_t)dm_win_tid(); return 0; }
#ifdef pthread_getcpuclockid
#undef pthread_getcpuclockid
#endif
static inline int pthread_getcpuclockid(pthread_t t, dm_cpuclock_t *cid) { (void)t; *cid = (dm_cpuclock_t)dm_win_tid(); return 0; }
uint64_t dm_win_thread_cpu_ns(dm_cpuclock_t c);

// malloc zones (16-byte aligned as on Darwin)
static inline size_t malloc_size(const void *p) { return p ? _msize((void *)p) : 0; }
static inline size_t malloc_good_size(size_t n) { return (n + 15) & ~(size_t)15; }
typedef struct malloc_zone { int unused; } malloc_zone_t;
static inline malloc_zone_t *malloc_create_zone(size_t a, unsigned f) { (void)a; (void)f; static malloc_zone_t z; return &z; }
static inline void malloc_set_zone_name(malloc_zone_t *z, const char *n) { (void)z; (void)n; }
static inline void *malloc_zone_malloc(malloc_zone_t *z, size_t n) { (void)z; return _aligned_malloc(n ? n : 16, 16); }
static inline void *malloc_zone_memalign(malloc_zone_t *z, size_t a, size_t n) { (void)z; return _aligned_malloc(n ? n : 16, a < 16 ? 16 : a); }
static inline void *malloc_zone_realloc(malloc_zone_t *z, void *p, size_t n) { (void)z; return _aligned_realloc(p, n ? n : 16, 16); }
static inline void malloc_zone_free(malloc_zone_t *z, void *p) { (void)z; _aligned_free(p); }

// ---- Sections: on Windows x64, HLE/FORCE/NVN tables register via constructor arrays ----
#define DM_SECT(name) ".dm_" name
const void *dm_win_section(const char *name, unsigned long *size);
struct mach_header_64 { uint32_t magic; };
extern const struct mach_header_64 _mh_execute_header;
static inline const uint8_t *getsectiondata(const struct mach_header_64 *mh, const char *seg, const char *sect, unsigned long *size) {
    (void)mh; (void)seg; return (const uint8_t *)dm_win_section(sect, size);
}
