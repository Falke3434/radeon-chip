/* SPDX-License-Identifier: MIT */
#ifndef RCHIP_LIBRARY_VERSION_H
#define RCHIP_LIBRARY_VERSION_H
#include <stddef.h>
#include <string.h>

/* Match only the named library's $VER string, not a dependency's name. */
static inline unsigned char rchip_ver_lower(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + 'a' - 'A') : c;
}
static inline int rchip_ver_digit(unsigned char c) { return c >= '0' && c <= '9'; }
static inline int rchip_ver_space(unsigned char c) { return c == ' ' || c == '\t'; }
static inline int rchip_library_version(const unsigned char *data, size_t n,
                                        const char *name, unsigned *major, unsigned *minor)
{
    size_t i, len = strlen(name);
    for (i = 0; i + 5 <= n; ++i) {
        size_t p, j; unsigned a = 0, b = 0;
        if (memcmp(data+i, "$VER:", 5)) continue;
        p = i+5;
        while (p<n && rchip_ver_space(data[p])) ++p;
        if (len >= n-p) continue;
        for (j=0; j<len && rchip_ver_lower(data[p+j]) == rchip_ver_lower((unsigned char)name[j]); ++j) {}
        if (j != len) continue;
        p += len;
        if (!rchip_ver_space(data[p])) continue;
        while (p<n && rchip_ver_space(data[p])) ++p;
        if (p==n || !rchip_ver_digit(data[p])) continue;
        while (p<n && rchip_ver_digit(data[p]) && a<=65535u) a=a*10u+data[p++]-'0';
        if (a>65535u || p==n || data[p++]!='.') continue;
        if (p==n || !rchip_ver_digit(data[p])) continue;
        while (p<n && rchip_ver_digit(data[p]) && b<=65535u) b=b*10u+data[p++]-'0';
        if (b>65535u || p==n || (data[p]!=0 && !rchip_ver_space(data[p]) && data[p]!='(' && data[p]!='\r' && data[p]!='\n')) continue;
        *major=a; *minor=b; return 1;
    }
    return 0;
}
#endif
