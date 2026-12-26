/* SPDX-License-Identifier: GPL-3.0-or-later
 * nocrt string.h: the game DLL is built on the player's PC without Visual Studio or the Windows SDK (RELEASE_PLAN.md);
 * runtime/nocrt/nocrt.c has the few functions the generated code really calls (memcpy, memset); the rest are compiler
 * builtins that are inlined, or unused. */
#ifndef NOCRT_STRING_H
#define NOCRT_STRING_H
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
#ifdef __cplusplus
}
#endif
#endif
