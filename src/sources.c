/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * sources.c — Sérialisation des sources vues (JSON).
 *
 * Format : un tableau JSON, un objet device par ligne, p.ex.
 *   [
 *   {"src":2,"ident":"917661","mfg":"","model":"veratron GO GPS","serial":"917661","seen":132}
 *   ]
 */

#include "sources.h"
#include "strutil.h"
#include <string.h>
#include <stdio.h>
#include "atomicfile.h"

int sources_to_json(const registry_t *r, char *buf, size_t sz)
{
    if (!r || !buf || sz == 0)
        return -1;
    size_t n = 0;
    int w = snprintf(buf, sz, "[\n");
    if (w < 0 || (size_t)w >= sz) return -1;
    n += w;

    bool first = true;
    for (int i = 0; i < r->n; i++) {
        const reg_device_t *d = &r->dev[i];
        if (!d->used)
            continue;
        char emfg[REG_MFG_LEN * 2], emodel[REG_MODEL_LEN * 2], eserial[REG_SERIAL_LEN * 2], eident[REG_IDENT_LEN * 2];
        json_escape(eident, sizeof eident, d->ident);
        json_escape(emfg, sizeof emfg, d->mfg);
        json_escape(emodel, sizeof emodel, d->model);
        json_escape(eserial, sizeof eserial, d->serial);
        w = snprintf(buf + n, sz - n,
                     "%s{\"src\":%d,\"ident\":\"%s\",\"mfg\":\"%s\",\"model\":\"%s\",\"serial\":\"%s\",\"seen\":%lu,\"age_s\":%lu,\"pgns\":[",
                     first ? "" : ",", d->src, eident, emfg, emodel, eserial, d->seen,
                     (unsigned long)((r->now - d->last) / 1000u));
        if (w < 0 || (size_t)w >= sz - n) return -1;
        n += w;
        for (int j = 0; j < d->n_pgns; j++) {
            w = snprintf(buf + n, sz - n, "%s{\"pgn\":%d,\"count\":%lu}",
                         j ? "," : "", d->pgns[j].pgn, d->pgns[j].count);
            if (w < 0 || (size_t)w >= sz - n) return -1;
            n += w;
        }
        w = snprintf(buf + n, sz - n, "]}\n");
        if (w < 0 || (size_t)w >= sz - n) return -1;
        n += w;
        first = false;
    }
    w = snprintf(buf + n, sz - n, "]\n");
    if (w < 0 || (size_t)w >= sz - n) return -1;
    n += w;
    return (int)n;
}

int sources_write(const registry_t *r, const char *path)
{
    /* base ~150 o + jusqu'à REG_MAX_PGNS entrées (~24 o) par device. */
    char buf[REG_MAX_DEVICES * 1280 + 16];
    int len = sources_to_json(r, buf, sizeof buf);
    if (len < 0)
        return -1;

    return file_replace(path, buf, (size_t)len);
}
