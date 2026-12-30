/* strndup for the Windows build of uam (Mesa uses it); the vendored library stays untouched. */
#pragma once
#include <stdlib.h>
#include <string.h>
static inline __attribute__((unused)) char* mgs_strndup(const char* s, size_t n)
{
    size_t l = strnlen(s, n); char* r = (char*)malloc(l + 1);
    if (r) { memcpy(r, s, l); r[l] = 0; }
    return r;
}
#define strndup mgs_strndup
