/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * strutil.c — Copie bornée et échappement JSON (cf. strutil.h).
 */

#include "strutil.h"

void str_copy(char *dst, size_t sz, const char *src)
{
    if (!sz)
        return;
    size_t i = 0;
    for (; src[i] && i + 1 < sz; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

void json_escape(char *dst, size_t sz, const char *src)
{
    size_t o = 0;
    for (; src && *src && o + 2 < sz; src++) {
        unsigned char c = (unsigned char)*src;
        if (c == '"' || c == '\\' || c == '\n') {
            dst[o++] = '\\';
            dst[o++] = c == '\n' ? 'n' : (char)c;
        } else if (c >= 0x20) {
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
}

const char *ini_comment(const char *b, const char *e)
{
    const char *p = b;
    while (p < e && *p != '=' && *p != ';' && *p != '#') p++;
    if (p < e && *p == '=') {
        p++;
        while (p < e && (*p == ' ' || *p == '\t')) p++;
        if (p < e && *p == '"') {              /* guillemet non refermé : littéral */
            const char *q = p + 1;
            while (q < e && *q != '"') q++;
            if (q < e) p = q + 1;
        }
    }
    for (; p < e; p++)
        if (*p == ';' || *p == '#') return p;
    return NULL;
}
