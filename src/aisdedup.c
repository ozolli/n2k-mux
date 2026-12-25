/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * aisdedup.c — Implémentation de la fusion/dédup AIS par MMSI.
 *
 * Pour chaque (MMSI, src) on mémorise le dernier passage de chaque famille de
 * messages (position, statique, autre). Le « gagnant » d'un MMSI = la source de
 * meilleur rang parmi celles qui ont fourni CETTE famille récemment et dont le
 * récepteur parle encore. Le rang vient de la règle [priority] fusion du PGN (résolu via
 * registre src→identité puis config identité→nom) ; à défaut (identité non
 * encore résolue), repli stable par adresse source.
 */

#include "aisdedup.h"
#include <string.h>
#include <limits.h>

void aisdedup_init(aisdedup_t *a, const config_t *cfg, const registry_t *reg)
{
    memset(a, 0, sizeof *a);
    a->cfg = cfg;
    a->reg = reg;
    aisdedup_set_timeout(a, 0);
}

void aisdedup_set_timeout(aisdedup_t *a, unsigned timeout_ms)
{
    a->timeout_ms[AIS_KIND_POS]    = timeout_ms ? timeout_ms : AIS_POS_TIMEOUT;
    a->timeout_ms[AIS_KIND_STATIC] = timeout_ms ? timeout_ms : AIS_STATIC_TIMEOUT;
    a->timeout_ms[AIS_KIND_OTHER]  = timeout_ms ? timeout_ms : AIS_STATIC_TIMEOUT;
}

static ais_kind_t kind_of(int pgn)
{
    switch (pgn) {
        case 129038: case 129039: case 129040:   /* Classe A, B, B étendue */
        case 129041: case 129793: case 129798:   /* AtoN, station de base, SAR */
            return AIS_KIND_POS;
        case 129794: case 129809: case 129810:
            return AIS_KIND_STATIC;
        default:
            return AIS_KIND_OTHER;
    }
}

void aisdedup_heard(aisdedup_t *a, int src, uint64_t now)
{
    if (src >= 0 && src < 256)
        a->rx[src] = now;
}

static bool rx_alive(const aisdedup_t *a, int src, uint64_t now)
{
    return src < 0 || src >= 256 || now - a->rx[src] <= AIS_RX_TIMEOUT;
}

bool aisdedup_is_ais(int pgn)
{
    return config_pgn_is_ais(pgn);   /* liste unique, partagée avec l'arbitre */
}

/* Rang de priorité d'une source pour ce PGN (plus petit = prioritaire). */
static int rank_of(const aisdedup_t *a, int pgn, int src)
{
    const char *ident = registry_ident(a->reg, src);
    const char *name  = ident ? config_source_name(a->cfg, ident) : NULL;
    const cfg_rule_t *r = config_rule(a->cfg, pgn, NULL);
    /* L'ordre de la règle vaut quel que soit son mode : en « priority », le
     * repli par adresse donnait la main à l'adresse la plus basse. */
    if (name && r) {
        for (int i = 0; i < r->n_sources; i++)
            if (strcmp(r->sources[i], name) == 0)
                return i;
    }
    /* repli : sources non configurées après les configurées, ordre stable */
    return 1000 + (src & 0xff);
}

bool aisdedup_accept(aisdedup_t *a, int pgn, uint32_t mmsi, int src, uint64_t now)
{
    ais_kind_t k = kind_of(pgn);
    aisdedup_heard(a, src, now);

    /* enregistre/rafraîchit (mmsi, src) ; sinon réutilise un slot libre, sinon
     * évince le plus ancien */
    ais_obs_t *slot = NULL, *freeslot = NULL, *oldest = NULL;
    for (int i = 0; i < AIS_MAX_OBS; i++) {
        ais_obs_t *o = &a->obs[i];
        if (o->used && o->mmsi == mmsi && o->src == src) { slot = o; break; }
        if (!o->used) { if (!freeslot) freeslot = o; }
        else if (!oldest || o->t < oldest->t) oldest = o;
    }
    if (!slot) {
        slot = freeslot ? freeslot : oldest;
        memset(slot, 0, sizeof *slot);
    }
    slot->used = true;
    slot->mmsi = mmsi;
    slot->src  = src;
    slot->t    = now;
    slot->tk[k]  = now;
    slot->has[k] = true;

    /* gagnant : meilleur rang parmi les sources vivantes de ce MMSI, pour cette
     * famille de messages */
    int best_src = src, best_rank = INT_MAX;
    for (int i = 0; i < AIS_MAX_OBS; i++) {
        ais_obs_t *o = &a->obs[i];
        if (!o->used || o->mmsi != mmsi) continue;
        if (!o->has[k] || now - o->tk[k] > a->timeout_ms[k]) continue;
        if (!rx_alive(a, o->src, now)) continue;
        int r = rank_of(a, pgn, o->src);
        if (r < best_rank || (r == best_rank && o->src < best_src)) {
            best_rank = r;
            best_src  = o->src;
        }
    }
    return src == best_src;
}
