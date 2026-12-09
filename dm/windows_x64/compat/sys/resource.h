#pragma once
#include "dm_windows_x64.h"
#include <sys/time.h>

typedef uint64_t rlim_t;
typedef uint32_t id_t;
struct rlimit { rlim_t rlim_cur, rlim_max; };
#define RLIMIT_NOFILE 7
#define PRIO_PROCESS 0
#define RUSAGE_SELF 0
struct rusage {
    struct timeval ru_utime;
    struct timeval ru_stime;
    long ru_maxrss;
};
int dm_win_getrusage(int who, struct rusage *ru);
#define getrusage dm_win_getrusage

static inline int getrlimit(int r, struct rlimit *rl) { (void)r; rl->rlim_cur = 4096; rl->rlim_max = 8192; return 0; }
static inline int setrlimit(int r, const struct rlimit *rl) { (void)r; (void)rl; return 0; }
static inline int setpriority(int which, int who, int prio) { (void)which; (void)who; (void)prio; return 0; }
