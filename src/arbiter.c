/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * arbiter.c — Implémentation du cœur de sélection.
 *
 * Pour chaque message : exclusions → discriminant → règle (config) →
 * résolution src→identité→nom (registre+config) → décision selon le mode,
 * avec suivi de vivacité par (règle, slot de source) pour le failover.
 */

#include "arbiter.h"
#include "strutil.h"
#include <string.h>

/* Champ porteur du discriminant pour ce PGN, ou NULL si le PGN n'en a pas. */
static const char *discriminant_of(int pgn, const jsonl_msg_t *m)
{
    const char *v = NULL;
    switch (pgn) {
        case 130306:   /* Wind Data : Apparent / True */
        case 127250:   /* Vessel Heading : Magnetic / True */
            if (jsonl_get_str(m, "Reference", &v)) return v;
            return NULL;
        case 130312:   /* Temperature (déprécié) : Sea / Outside */
        case 130316:   /* Temperature Extended Range : Sea / Outside */
            if (jsonl_get_str(m, "Temperature Source", &v)) return v;
            if (jsonl_get_str(m, "Source", &v)) return v;
            return NULL;
        default:
            return NULL;
    }
}

/* Le message porte-t-il la donnée PRINCIPALE de son PGN ? Un appareil peut
 * continuer d'émettre sans rien mesurer (GPS sans point, girouette muette) :
 * canboat omet alors les champs. Une telle source ne doit pas passer pour
 * vivante, sinon elle bloque indéfiniment le secours, qui, lui, a la donnée.
 * PGN inconnu d'ici : présumé porteur. */
static bool carries_data(const jsonl_msg_t *m)
{
    const char *a, *b, *s;
    double v;
    switch (m->pgn) {
        case 129029:                       /* « no GNSS » : position sans valeur */
            if (jsonl_get_str(m, "Method", &s) && strcasestr(s, "no GNSS"))
                return false;
            break;
        case 126992: return jsonl_get_str(m, "Time", &s);
        case 129540: return jsonl_list_count(m) > 0;
        default:     break;
    }
    if (!arb_data_fields(m->pgn, &a, &b))
        return true;
    return jsonl_get_num(m, a, &v) || (b && jsonl_get_num(m, b, &v));
}

bool arb_data_fields(int pgn, const char **pa, const char **pb)
{
    const char *a = NULL, *b = NULL;
    switch (pgn) {
        case 129029:
        case 129025: a = "Latitude";    b = "Longitude"; break;
        case 129026: a = "COG";         b = "SOG";    break;
        case 129539: a = "HDOP";                      break;
        case 127250: a = "Heading";                   break;
        case 127251: a = "Rate";                      break;
        case 127257: a = "Pitch";       b = "Roll";   break;
        case 130842: a = "G";           b = "E";      break;
        case 130306: a = "Wind Angle";  b = "Wind Speed"; break;
        case 127245: a = "Position";                  break;
        case 129291: a = "Set";         b = "Drift";  break;
        case 128259: a = "Speed Water Referenced";    break;
        case 128267: a = "Depth";                     break;
        case 128275: a = "Log";                       break;
        case 130312: a = "Actual Temperature";        break;
        case 130316: a = "Temperature";               break;
        case 130314: a = "Pressure";                  break;
        default:     return false;
    }
    *pa = a;
    *pb = b;
    return true;
}

void arbiter_init(arbiter_t *a, const config_t *cfg, const registry_t *reg)
{
    memset(a, 0, sizeof *a);
    a->cfg = cfg;
    a->reg = reg;
    a->timeout_ms = ARB_DEFAULT_TIMEOUT_MS;
}

static bool fresh(const arbiter_t *a, const arb_live_t *l, uint64_t now)
{
    return l->seen && now - l->t <= a->timeout_ms;
}

/* Index de la source retenue par une règle « priority », ou -1 : la première,
 * par priorité décroissante, à avoir publié sa DONNÉE récemment. Si aucune n'en
 * a, la première qui émet encore : ses phrases, vides et marquées invalides,
 * disent au consommateur que la donnée est perdue. */
static int live_winner(const arbiter_t *a, const cfg_rule_t *r, int ri, uint64_t now)
{
    for (int i = 0; i < r->n_sources; i++)
        if (fresh(a, &a->data[ri][i], now))
            return i;
    for (int i = 0; i < r->n_sources; i++)
        if (fresh(a, &a->any[ri][i], now))
            return i;
    return -1;
}

arb_decision_t arbiter_decide(arbiter_t *a, const jsonl_msg_t *m, uint64_t now_ms)
{
    arb_decision_t d;
    memset(&d, 0, sizeof d);

    if (!m || !m->has_pgn) { d.result = ARB_IGNORED; return d; }

    int pgn = m->pgn;
    int src = m->has_src ? m->src : -1;

    /* Exclusions d'office + [ignore]. src == 0 est une adresse NMEA 2000
     * PARFAITEMENT légale : seuls les PGN de contrôle canboat/Actisense
     * (>= 262144) justifiaient de l'écarter, et ils le sont déjà par le test
     * suivant. Un appareil qui revendique l'adresse 0 était invisible. */
    if (src < 0 || pgn >= 262144 ||
        config_ignore_src(a->cfg, src) || config_ignore_pgn(a->cfg, pgn)) {
        d.result = ARB_IGNORED;
        return d;
    }

    /* discriminant */
    const char *disc = discriminant_of(pgn, m);
    if (disc)
        str_copy(d.discriminant, sizeof d.discriminant, disc);

    /* src → identité → nom logique. Résolus D'ABORD (best-effort) pour que la
     * décision porte toujours l'identité/nom si le registre les connaît, même
     * sans règle (utile au reporting / à la carte du bus). */
    const reg_device_t *dev = registry_by_src(a->reg, src);
    if (dev && dev->ident[0]) {
        d.identity = dev->ident;
        const char *nm = config_source_name(a->cfg, dev->ident);
        if (nm) d.source_name = nm;
    }

    /* règle */
    const cfg_rule_t *r = config_rule(a->cfg, pgn, disc);
    if (!r) { d.result = ARB_REJECT_NO_RULE; return d; }
    d.rule = r;
    d.mode = config_mode_effective(pgn, r->mode);   /* min/max/fusion hors propos → priority */

    /* arbitrage proprement dit : identité puis nom requis */
    if (!d.identity)    { d.result = ARB_REJECT_UNKNOWN_SRC; return d; }
    if (!d.source_name) { d.result = ARB_REJECT_UNCONFIGURED; return d; }
    const char *name = d.source_name;

    /* slot de cette source dans la règle */
    int slot = -1;
    for (int i = 0; i < r->n_sources; i++)
        if (strcmp(r->sources[i], name) == 0) { slot = i; break; }
    if (slot < 0) { d.result = ARB_REJECT_NOT_IN_RULE; return d; }

    /* mise à jour de la vivacité */
    int ri = (int)(r - a->cfg->rules);
    a->any[ri][slot] = (arb_live_t){ now_ms, true };
    if (carries_data(m))
        a->data[ri][slot] = a->any[ri][slot];

    if (d.mode == CFG_PICK_PRIORITY) {
        int win = live_winner(a, r, ri, now_ms);
        d.result = (win == slot) ? ARB_ACCEPT : ARB_REJECT_PRIORITY;
    } else {
        /* min / fusion : toute source listée et vivante participe */
        d.result = ARB_ACCEPT;
    }
    return d;
}

const char *arbiter_current_source(const arbiter_t *a, int pgn, const char *disc,
                                   uint64_t now_ms)
{
    const cfg_rule_t *r = config_rule(a->cfg, pgn, disc);
    if (!r || config_mode_effective(pgn, r->mode) != CFG_PICK_PRIORITY)
        return NULL;
    int ri = (int)(r - a->cfg->rules);
    int win = live_winner(a, r, ri, now_ms);
    return win >= 0 ? r->sources[win] : NULL;
}

const char *arb_result_str(arb_result_t r)
{
    switch (r) {
        case ARB_ACCEPT:              return "ACCEPT";
        case ARB_REJECT_PRIORITY:     return "REJECT_PRIORITY";
        case ARB_REJECT_NO_RULE:      return "REJECT_NO_RULE";
        case ARB_REJECT_UNCONFIGURED: return "REJECT_UNCONFIGURED";
        case ARB_REJECT_NOT_IN_RULE:  return "REJECT_NOT_IN_RULE";
        case ARB_REJECT_UNKNOWN_SRC:  return "REJECT_UNKNOWN_SRC";
        case ARB_IGNORED:             return "IGNORED";
        default:                      return "?";
    }
}
