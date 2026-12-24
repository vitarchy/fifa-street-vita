/* libc pieces the VitaSDK's newlib does not provide. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <malloc.h>
#include <ctype.h>
#include <errno.h>
#include <fnmatch.h>

int posix_memalign(void **out, size_t align, size_t size)
{
    void *p = memalign(align, size ? size : 1);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}

/* '*', '?' and '[...]' (with '!' / '^' negation and ranges); FNM_CASEFOLD
 * honoured, other flags ignored -- enough for directory enumeration. */
static int fold(int c, int flags) { return (flags & FNM_CASEFOLD) ? tolower(c) : c; }

int fnmatch(const char *pat, const char *s, int flags)
{
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') pat++;
            if (!*pat) return 0;
            for (; *s; s++)
                if (fnmatch(pat, s, flags) == 0) return 0;
            return FNM_NOMATCH;
        }
        if (!*s) return FNM_NOMATCH;
        if (*pat == '?') { pat++; s++; continue; }
        if (*pat == '[') {
            const char *p = pat + 1;
            int neg = 0, hit = 0, c = fold((unsigned char)*s, flags);
            if (*p == '!' || *p == '^') { neg = 1; p++; }
            while (*p && *p != ']') {
                int lo = fold((unsigned char)*p, flags), hi = lo;
                if (p[1] == '-' && p[2] && p[2] != ']') { hi = fold((unsigned char)p[2], flags); p += 2; }
                if (c >= lo && c <= hi) hit = 1;
                p++;
            }
            if (*p != ']') return FNM_NOMATCH;
            if (hit == neg) return FNM_NOMATCH;
            pat = p + 1; s++;
            continue;
        }
        if (fold((unsigned char)*pat, flags) != fold((unsigned char)*s, flags))
            return FNM_NOMATCH;
        pat++; s++;
    }
    return *s ? FNM_NOMATCH : 0;
}

// vita-elf-create writes its tables (~4 KB) between the code and the data, which starts at the next 64 KB: when the
// code ends too near that line it fails with "segment 1 overlaps". This moves the end past it: another size if it fails again
__attribute__((used, retain)) const char vita_elf_room[0x2000] = { 1 };
