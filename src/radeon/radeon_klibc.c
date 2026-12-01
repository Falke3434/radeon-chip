/*
 * radeon_klibc.c -- the few C library functions radeon.chip needs, without
 * newlib.
 *
 * The chip is linked -mcrt=newlib -nostartfiles but has no newlib runtime
 * (INewlib): any newlib function it pulls in fails the link.  atom.c calls memset,
 * strlen and strncmp, and GCC may emit memcpy/memmove/memset for structure
 * copies and clears.  Defining them here keeps the linker from taking
 * libc.a's.
 *
 * Must be compiled with -fno-tree-loop-distribute-patterns (as all chip
 * sources are), or GCC turns these loops back into calls to themselves.
 * Not part of the shell tool, which uses the real newlib.
 */
#include <stddef.h>

void *memset(void *s, int c, size_t n)
{
    unsigned char *p = (unsigned char *)s;
    while (n--) *p++ = (unsigned char)c;
    return s;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else if (d > s) {
        d += n; s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    for (; n; n--, x++, y++)
        if (*x != *y) return (int)*x - (int)*y;
    return 0;
}

size_t strlen(const char *s)
{
    const char *p = s;
    while (*p) p++;
    return (size_t)(p - s);
}

/* atom_parse() compares the ROM signatures with strncmp */
int strncmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        if (*a != *b) return (int)(unsigned char)*a - (int)(unsigned char)*b;
        if (!*a) return 0;
    }
    return 0;
}
