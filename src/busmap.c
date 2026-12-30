/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

#include "busmap.h"
#include "strutil.h"
#include <math.h>
#include <string.h>
#include <stdio.h>
#include "atomicfile.h"

/* Code court du statut d'arbitrage, pour le JSON / l'UI. */
static const char *bm_status(int r)
{
    switch (r) {
        case ARB_ACCEPT:              return "accept";
        case ARB_REJECT_PRIORITY:     return "reject_priority";
        case ARB_REJECT_NO_RULE:      return "no_rule";
        case ARB_REJECT_UNCONFIGURED: return "unconfigured";
        case ARB_REJECT_NOT_IN_RULE:  return "not_in_rule";
        case ARB_REJECT_UNKNOWN_SRC:  return "unknown_src";
        case ARB_IGNORED:             return "ignored";
        default:                      return "?";
    }
}

/* PGN de gestion réseau N2K, jamais arbitrés (identité non résolue dessus) :
 * ISO Request/Address Claim/Heartbeat/Product/Config Info. À exclure de la carte. */
static int is_infra_pgn(int pgn)
{
    return pgn == 59904 || pgn == 60928 || pgn == 126993 ||
           pgn == 126996 || pgn == 126998;
}

/* Relève la donnée principale du message pour l'affichage. Appelé pour chaque
 * message mais ne lit les champs qu'une fois par seconde et par source : l'UI
 * n'est publiée que toutes les 5 s, le chemin critique n'a pas à payer plus. */
static void read_value(bm_entry_t *e, const jsonl_msg_t *m, uint64_t now)
{
    const char *f[2], *s;
    if (e->vlast && now - e->vlast < BUSMAP_VALUE_MS)
        return;
    e->vlast = now ? now : 1;
    e->nv = 0;
    if (m->pgn == 126992) {                 /* heure : secondes depuis minuit */
        int hh, mm;
        double ss;
        if (jsonl_get_str(m, "Time", &s) && sscanf(s, "%d:%d:%lf", &hh, &mm, &ss) == 3)
            e->v[e->nv++] = hh * 3600 + mm * 60 + ss;
    } else if (m->pgn == 129540) {          /* satellites en vue */
        if (jsonl_list_count(m) > 0)
            e->v[e->nv++] = jsonl_list_count(m);
    } else if (arb_data_fields(m->pgn, &f[0], &f[1])) {
        /* Position tenue : une valeur absente à côté d'une présente (SOG sans
         * COG, bateau arrêté) vaut NaN, publié null. Aucune des deux : nv = 0. */
        int n = f[1] ? 2 : 1, got = 0;
        for (int i = 0; i < n; i++)
            if (jsonl_get_num(m, f[i], &e->v[i]) && isfinite(e->v[i])) got = 1;
            else e->v[i] = NAN;
        e->nv = got ? n : 0;
    }
}

void busmap_observe(busmap_t *bm, const jsonl_msg_t *m,
                    const arb_decision_t *d, uint64_t now)
{
    if (!bm || !m || !m->has_pgn || !m->has_src)
        return;
    /* On ne cartographie que les unités d'arbitrage réelles : ni les PGN
     * d'infrastructure, ni les messages exclus d'office (src<0, PGN>=262144,
     * liste [ignore]). */
    if (is_infra_pgn(m->pgn) || (d && d->result == ARB_IGNORED))
        return;
    const char *disc = (d && d->discriminant[0]) ? d->discriminant : "";

    for (int i = 0; i < bm->n; i++) {
        bm_entry_t *e = &bm->e[i];
        if (e->pgn == m->pgn && e->src == m->src && strcmp(e->disc, disc) == 0) {
            e->result = d ? (int)d->result : 0;
            e->last = now;
            if (d && d->identity)    snprintf(e->ident, sizeof e->ident, "%s", d->identity);
            if (d && d->source_name) snprintf(e->name,  sizeof e->name,  "%s", d->source_name);
            read_value(e, m, now);
            return;
        }
    }
    if (bm->n >= BUSMAP_MAX)
        return;
    bm_entry_t *e = &bm->e[bm->n++];
    memset(e, 0, sizeof *e);
    e->pgn = m->pgn;
    e->src = m->src;
    snprintf(e->disc, sizeof e->disc, "%s", disc);
    e->result = d ? (int)d->result : 0;
    e->last = now;
    if (d && d->identity)    snprintf(e->ident, sizeof e->ident, "%s", d->identity);
    if (d && d->source_name) snprintf(e->name,  sizeof e->name,  "%s", d->source_name);
    read_value(e, m, now);
}

/* Purge les entrées non vues depuis plus de BUSMAP_KEEP_MS. */
static void busmap_prune(busmap_t *bm, uint64_t now)
{
    int k = 0;
    for (int i = 0; i < bm->n; i++)
        if (now - bm->e[i].last <= BUSMAP_KEEP_MS)
            bm->e[k++] = bm->e[i];
    bm->n = k;
}

int busmap_to_json(busmap_t *bm, char *buf, size_t sz, uint64_t now)
{
    if (!bm || !buf || sz == 0)
        return -1;
    busmap_prune(bm, now);

    size_t n = 0;
    int w = snprintf(buf, sz, "{\"units\":[\n");
    if (w < 0 || (size_t)w >= sz) return -1;
    n += w;

    char done[BUSMAP_MAX];
    memset(done, 0, sizeof done);
    bool first_unit = true;

    for (int i = 0; i < bm->n; i++) {
        if (done[i])
            continue;
        int pgn = bm->e[i].pgn;
        const char *disc = bm->e[i].disc;

        char edisc[CFG_DISC_LEN * 2];
        json_escape(edisc, sizeof edisc, disc);
        w = snprintf(buf + n, sz - n, "%s{\"pgn\":%d,\"disc\":\"%s\",\"sources\":[",
                     first_unit ? "" : ",\n", pgn, edisc);
        if (w < 0 || (size_t)w >= sz - n) return -1;
        n += w;
        first_unit = false;

        bool first_src = true;
        for (int j = i; j < bm->n; j++) {
            bm_entry_t *e = &bm->e[j];
            if (done[j] || e->pgn != pgn || strcmp(e->disc, disc) != 0)
                continue;
            done[j] = 1;
            char eident[CFG_IDENT_LEN * 2], ename[CFG_NAME_LEN * 2];
            json_escape(eident, sizeof eident, e->ident);
            json_escape(ename, sizeof ename, e->name);
            int alive = (now - e->last) <= BUSMAP_ALIVE_MS;
            w = snprintf(buf + n, sz - n,
                         "%s{\"src\":%d,\"ident\":\"%s\",\"name\":\"%s\",\"alive\":%s,\"status\":\"%s\",\"v\":[",
                         first_src ? "" : ",", e->src, eident, ename,
                         alive ? "true" : "false", bm_status(e->result));
            if (w < 0 || (size_t)w >= sz - n) return -1;
            n += w;
            for (int k = 0; k < e->nv; k++) {
                const char *c = k ? "," : "";
                w = isnan(e->v[k]) ? snprintf(buf + n, sz - n, "%snull", c)
                                   : snprintf(buf + n, sz - n, "%s%.6f", c, e->v[k]);
                if (w < 0 || (size_t)w >= sz - n) return -1;
                n += w;
            }
            w = snprintf(buf + n, sz - n, "]}");
            if (w < 0 || (size_t)w >= sz - n) return -1;
            n += w;
            first_src = false;
        }
        w = snprintf(buf + n, sz - n, "]}");
        if (w < 0 || (size_t)w >= sz - n) return -1;
        n += w;
    }

    w = snprintf(buf + n, sz - n, "\n]}\n");
    if (w < 0 || (size_t)w >= sz - n) return -1;
    n += w;
    return (int)n;
}

int busmap_write(busmap_t *bm, const char *path, uint64_t now)
{
    static char buf[BUSMAP_MAX * 256 + 64];
    int len = busmap_to_json(bm, buf, sizeof buf, now);
    if (len < 0)
        return -1;

    return file_replace(path, buf, (size_t)len);
}
