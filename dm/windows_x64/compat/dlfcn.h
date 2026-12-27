#pragma once
#include "dm_windows_x64.h"
#define RTLD_LAZY 1
#define RTLD_NOW 2
#define RTLD_LOCAL 0
#define RTLD_GLOBAL 4
#define RTLD_DEFAULT ((void *)0)
typedef struct { const char *dli_fname; void *dli_fbase; const char *dli_sname; void *dli_saddr; } Dl_info;
void *dlopen(const char *path, int mode);
void *dlsym(void *handle, const char *sym);
int dlclose(void *handle);
const char *dlerror(void);
int dladdr(const void *addr, Dl_info *info);
