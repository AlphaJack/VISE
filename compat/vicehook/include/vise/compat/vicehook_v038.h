#pragma once
#include "vicehook_v030.h"

#ifndef VH_KEY_CONSOLE
#define VH_KEY_CONSOLE 0
#define VH_KEY_RELOAD 1
#define VH_KEY_COUNT 2
#endif
VH_API BOOL gravitySet(HMODULE module, float strength);
VH_API BOOL gravityReset(HMODULE module);
VH_API float gravityGet(void);
VH_API int getHookKeyName(int which, char* out, int cap);
VH_API int getHookKeyDefault(int which);
VH_API BOOL resetHookKeys(void);
VH_API void passHookKeys(int ms);
