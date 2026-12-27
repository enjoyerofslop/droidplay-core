#pragma once
#include "dm_windows_x64.h"
static inline char ***_NSGetEnviron(void) { return &environ; }
