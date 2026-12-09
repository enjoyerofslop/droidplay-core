#pragma once
#include "dm_windows_x64.h"
#define WNOHANG 1
static inline pid_t waitpid(pid_t pid, int *status, int options) { (void)pid; (void)status; (void)options; return -1; }
