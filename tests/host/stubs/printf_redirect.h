/* 通过 -include printf_redirect.h 强制把所有源文件里的 printf 重定向到 Sim_Printf */
#include <stdio.h>
#undef printf
#define printf Sim_Printf
