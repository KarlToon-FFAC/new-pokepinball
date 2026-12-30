/*
 * Version parsing and comparison for <major>.<minor>.<patch>[-T<rev>].
 * Used by nx_update.c and unit-tested directly.
 */
#ifndef NX_VERSION_CMP_H
#define NX_VERSION_CMP_H

#include <stdbool.h>
#include <stddef.h>

typedef struct
{
    int major;
    int minor;
    int patch;
    int trev; /* 0 when no -T<N> suffix is present; >= 1 otherwise */
} NxVersion;

static inline bool NxVersion_ReadUint(const char **p, int *out, bool allowZero)
{
    const char *s = *p;
    long val = 0;
    int digits = 0;

    while (*s >= '0' && *s <= '9')
    {
        if (digits >= 6)
            return false;
        val = val * 10 + (*s - '0');
        digits++;
        s++;
    }
    if (digits == 0 || (!allowZero && val == 0))
        return false;
    *p = s;
    *out = (int)val;
    return true;
}

/* Strict parse of "<major>.<minor>.<patch>" or "<major>.<minor>.<patch>-T<rev>" (rev >= 1). */
static inline bool NxVersion_Parse(const char *s, NxVersion *out)
{
    NxVersion v = {0, 0, 0, 0};

    if (s == NULL)
        return false;
    if (!NxVersion_ReadUint(&s, &v.major, true) || *s++ != '.')
        return false;
    if (!NxVersion_ReadUint(&s, &v.minor, true) || *s++ != '.')
        return false;
    if (!NxVersion_ReadUint(&s, &v.patch, true))
        return false;
    if (*s != 0)
    {
        if (s[0] != '-' || s[1] != 'T')
            return false;
        s += 2;
        if (!NxVersion_ReadUint(&s, &v.trev, false) || *s != 0)
            return false;
    }
    if (out != NULL)
        *out = v;
    return true;
}

/* <0 if a < b, 0 if a == b, >0 if a > b. */
static inline int NxVersion_Compare(const NxVersion *a, const NxVersion *b)
{
    if (a->major != b->major)
        return a->major < b->major ? -1 : 1;
    if (a->minor != b->minor)
        return a->minor < b->minor ? -1 : 1;
    if (a->patch != b->patch)
        return a->patch < b->patch ? -1 : 1;
    if (a->trev != b->trev)
        return a->trev < b->trev ? -1 : 1;
    return 0;
}

#endif
