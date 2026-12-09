#pragma once
#include "dm_windows_x64.h"
typedef int posix_spawn_file_actions_t;
typedef int posix_spawnattr_t;
static inline int posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa,
                              const posix_spawnattr_t *attr, char *const argv[], char *const envp[]) {
    (void)pid; (void)path; (void)fa; (void)attr; (void)argv; (void)envp; return ENOSYS;
}
