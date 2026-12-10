#ifndef STRING_H
#define STRING_H

#include "PR/ultratypes.h"

#ifndef memcpy
void *memcpy(void *dst, const void *src, size_t size);
#endif
size_t strlen(const char *str);
char *strchr(const char *str, int ch);

#endif
