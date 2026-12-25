#pragma once
#include "dm_windows_x64.h"
struct statfs { uint64_t f_bsize, f_blocks, f_bfree, f_bavail; char f_fstypename[16]; };
static inline int statfs(const char *path, struct statfs *buf) {
    (void)path; memset(buf, 0, sizeof *buf); buf->f_bsize = 4096; buf->f_bavail = buf->f_bfree = buf->f_blocks = 16ULL * 1024 * 1024; return 0;
}
static inline int fstatfs(int fd, struct statfs *buf) { (void)fd; return statfs(".", buf); }
