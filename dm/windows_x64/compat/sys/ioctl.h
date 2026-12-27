#pragma once
#include "dm_windows_x64.h"
static inline int ioctl(int fd, unsigned long req, ...) { (void)fd; (void)req; errno = ENOTTY; return -1; }
