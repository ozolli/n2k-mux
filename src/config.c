/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * config.c — Implémentation du parser INI.
 *
 * Un seul passage ligne par ligne, avec un état "section courante". Chaque
 * ligne est nettoyée (commentaire ôté, espaces rognés) puis interprétée selon
 * la section. Tolérant aux sections/clés inconnues ; signale en revanche les
 * lignes franchement malformées et les débordements de table (err/err_line).
 */

#include "config.h"
#include "strutil.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

enum { SEC_NONE = 0, SEC_OUTPUT, SEC_SOURCES, SEC_PRIORITY, SEC_IGNORE, SEC_RATE, SEC_TALKER, SEC_SENTENCE, SEC_OTHER };

/* Rogne espaces de début/fin (en place). Retourne le début utile. */
static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = '\0';
    return s;
}

static int section_of(const char *n)
{
    if (strcasecmp(n, "output") == 0)   return SEC_OUTPUT;
    if (strcasecmp(n, "sources") == 0)  return SEC_SOURCES;
    if (strcasecmp(n, "priority") == 0 || strcasecmp(n, "priorities") == 0 ||
        strcasecmp(n, "priorites") == 0) return SEC_PRIORITY;
    if (strcasecmp(n, "ignore") == 0)   return SEC_IGNORE;
    if (strcasecmp(n, "rate") == 0 || strcasecmp(n, "rates") == 0) return SEC_RATE;
    if (strcasecmp(n, "talker") == 0 || strcasecmp(n, "talkers") == 0) return SEC_TALKER;
    if (strcasecmp(n, "sentence") == 0 || strcasecmp(n, "sentences") == 0) return SEC_SENTENCE;
    return SEC_OTHER;
}

static bool fail(config_t *c, int lineno, const char *msg)
{
    snprintf(c->err, sizeof c->err, "%s", msg);
    c->err_line = lineno;
    return false;
}

static bool add_source(config_t *c, int lineno, const char *name, const char *ident)
{
    if (c->n_sources >= CFG_MAX_SOURCES)
        return fail(c, lineno, "trop de sources ([sources])");
    cfg_source_t *s = &c->sources[c->n_sources++];
    str_copy(s->name, sizeof s->name, name);
    str_copy(s->ident, sizeof s->ident, ident);
    return true;
}

/* Ajoute la liste d'entiers `val` (séparés par virgules) dans dst[]. */
static bool add_int_list(config_t *c, int lineno, char *val, int *dst, int *n, int max)
{
    char *save = NULL;
    for (char *tok = strtok_r(val, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *t = trim(tok);
        if (!*t) continue;
        if (*n >= max)
            return fail(c, lineno, "trop de valeurs dans la liste");
        /* un texte vaudrait 0, or l'adresse 0 est légale : elle serait ignorée */
        char *end;
        long v = strtol(t, &end, 10);
        if (end == t)
            return fail(c, lineno, "nombre attendu dans la liste");
        dst[(*n)++] = (int)v;
    }
    return true;
}

static bool add_rate(config_t *c, int lineno, const char *type, const char *val)
{
    if (c->n_rates >= CFG_MAX_RATES)
        return fail(c, lineno, "trop d'entrées ([rate])");
    int ms = (int)strtol(val, NULL, 10);
    if (ms < 0)
        return fail(c, lineno, "intervalle négatif ([rate])");
    cfg_rate_t *r = &c->rates[c->n_rates++];
    str_copy(r->type, sizeof r->type, type);
    r->min_interval_ms = ms;
    return true;
}

static bool add_talker(config_t *c, int lineno, const char *key, const char *val)
{
    if (c->n_talkers >= CFG_MAX_TALKERS)
        return fail(c, lineno, "trop d'entrées ([talker])");
    int pgn = (int)strtol(key, NULL, 10);
    if (pgn <= 0)
        return fail(c, lineno, "PGN invalide ([talker])");
    c->talkers[c->n_talkers].pgn = pgn;
    str_copy(c->talkers[c->n_talkers].talker, sizeof c->talkers[0].talker, val);
    c->n_talkers++;
    return true;
}

/* [sentence] pgn = TYPE,...  → ajoute un (pgn,type) par type listé. */
static bool add_sentence(config_t *c, int lineno, const char *key, char *val)
{
    int pgn = (int)strtol(key, NULL, 10);
    if (pgn <= 0)
        return fail(c, lineno, "PGN invalide ([sentence])");
    char *save = NULL;
    for (char *tok = strtok_r(val, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *t = trim(tok);
        if (!*t) continue;
        if (c->n_sentences >= CFG_MAX_SENTENCES)
            return fail(c, lineno, "trop d'entrées ([sentence])");
        c->sentences[c->n_sentences].pgn = pgn;
        str_copy(c->sentences[c->n_sentences].type, sizeof c->sentences[0].type, t);
        c->n_sentences++;
    }
    return true;
}

static bool add_rule(config_t *c, int lineno, char *key, char *val)
{
    if (c->n_rules >= CFG_MAX_RULES)
        return fail(c, lineno, "trop de règles ([priority])");
    cfg_rule_t *r = &c->rules[c->n_rules];
    memset(r, 0, sizeof *r);

    /* clé : pgn [ '/' discriminant ] */
    char *slash = strchr(key, '/');
    if (slash) {
        *slash = '\0';
        str_copy(r->discriminant, sizeof r->discriminant, trim(slash + 1));
    }
    char *pk = trim(key);
    r->pgn = (int)strtol(pk, NULL, 10);
    if (r->pgn <= 0)
        return fail(c, lineno, "PGN invalide dans [priority]");

    /* valeur : [ mode ':' ] liste de sources */
    r->mode = CFG_PICK_PRIORITY;
    char *list = val;
    char *colon = strchr(val, ':');
    if (colon) {
        *colon = '\0';
        char *m = trim(val);
        if (strcasecmp(m, "min") == 0)            r->mode = CFG_PICK_MIN;
        else if (strcasecmp(m, "max") == 0)       r->mode = CFG_PICK_MAX;
        else if (strcasecmp(m, "fusion") == 0)    r->mode = CFG_PICK_FUSION;
        else if (strcasecmp(m, "priority") == 0)  r->mode = CFG_PICK_PRIORITY;
        else return fail(c, lineno, "mode inconnu (attendu min/max/fusion/priority)");
        list = colon + 1;
    }

    char *save = NULL;
    for (char *tok = strtok_r(list, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *name = trim(tok);
        if (!*name) continue;
        if (r->n_sources >= CFG_MAX_PRIO)
            return fail(c, lineno, "trop de sources dans une règle");
        str_copy(r->sources[r->n_sources++], CFG_NAME_LEN, name);
    }
    if (r->n_sources == 0)
        return fail(c, lineno, "règle sans source");

    c->n_rules++;
    return true;
}

/* Longueur utile d'une ligne. Au-delà, le texte est coupé : sans effet dans un
 * commentaire, refusé ailleurs (la valeur serait tronquée en silence). */
#define LINE_LEN 512

/* Traite une ligne (modifiable). Retourne false sur erreur fatale. */
static bool feed(config_t *c, int *section, char *line, int lineno)
{
    /* couper le commentaire */
    size_t len = strlen(line);
    const char *cm = ini_comment(line, line + len);
    char *p = line + (cm ? (size_t)(cm - line) : len);
    if (!*p && p - line == LINE_LEN - 1 && p[-1] != '\n')
        return fail(c, lineno, "ligne trop longue (510 caractères au plus)");
    *p = '\0';

    char *s = trim(line);
    if (!*s)
        return true;            /* ligne vide */

    if (*s == '[') {
        char *end = strchr(s, ']');
        if (!end)
            return fail(c, lineno, "section non terminée (']' manquant)");
        *end = '\0';
        *section = section_of(trim(s + 1));
        return true;
    }

    char *eq = strchr(s, '=');
    if (!eq)
        return fail(c, lineno, "ligne sans '='");
    *eq = '\0';
    char *key = trim(s);
    char *val = trim(eq + 1);
    if (!*key)
        return fail(c, lineno, "clé vide");
    /* « "AB#12" » : guillemets ôtés, contenu gardé tel quel */
    size_t vl = strlen(val);
    if (vl >= 2 && val[0] == '"' && val[vl - 1] == '"') {
        val[vl - 1] = '\0';
        val++;
    }

    switch (*section) {
        case SEC_OUTPUT:
            if (strcasecmp(key, "talker") == 0)
                str_copy(c->talker, sizeof c->talker, val);
            else if (strcasecmp(key, "no_n2k") == 0)
                return add_int_list(c, lineno, val, c->no_n2k_pgn,
                                    &c->n_no_n2k, CFG_MAX_IGNORE);
            else if (strcasecmp(key, "no_0183") == 0)
                return add_int_list(c, lineno, val, c->no_0183_pgn,
                                    &c->n_no_0183, CFG_MAX_IGNORE);
            return true;
        case SEC_SOURCES:
            return add_source(c, lineno, key, val);
        case SEC_PRIORITY:
            return add_rule(c, lineno, key, val);
        case SEC_IGNORE:
            if (strcasecmp(key, "src") == 0)
                return add_int_list(c, lineno, val, c->ignore_src,
                                    &c->n_ignore_src, CFG_MAX_IGNORE);
            if (strcasecmp(key, "pgn") == 0)
                return add_int_list(c, lineno, val, c->ignore_pgn,
                                    &c->n_ignore_pgn, CFG_MAX_IGNORE);
            return true;        /* clé inconnue dans [ignore] : ignorée */
        case SEC_RATE:
            return add_rate(c, lineno, key, val);
        case SEC_TALKER:
            return add_talker(c, lineno, key, val);
        case SEC_SENTENCE:
            return add_sentence(c, lineno, key, val);
        default:
            return true;        /* section inconnue : ignorée */
    }
}

void config_init(config_t *c)
{
    memset(c, 0, sizeof *c);
    str_copy(c->talker, sizeof c->talker, "II");
}

bool config_load(config_t *c, const char *path)
{
    config_init(c);
    FILE *f = fopen(path, "r");
    if (!f) {
        snprintf(c->err, sizeof c->err, "ouverture impossible : %s", path);
        return false;
    }
    char line[LINE_LEN];
    int section = SEC_NONE, lineno = 0;
    bool ok = true;
    while (fgets(line, sizeof line, f)) {
        lineno++;
        /* Ligne plus longue que le tampon : le reste est jeté, comme dans
         * config_parse_string. Avant, il passait pour une ligne nouvelle : un
         * long commentaire, validé par l'interface web, bloquait le daemon. */
        if (!strchr(line, '\n'))
            for (int ch; (ch = getc(f)) != EOF && ch != '\n'; )
                ;
        if (!feed(c, &section, line, lineno)) { ok = false; break; }
    }
    fclose(f);
    return ok;
}

bool config_parse_string(config_t *c, const char *text)
{
    config_init(c);
    int section = SEC_NONE, lineno = 0;
    char line[LINE_LEN];
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = '\0';
        lineno++;
        if (!feed(c, &section, line, lineno))
            return false;
        if (!nl) break;
        p = nl + 1;
    }
    return true;
}

const char *config_source_ident(const config_t *c, const char *name)
{
    if (!name) return NULL;
    for (int i = 0; i < c->n_sources; i++)
        if (strcmp(c->sources[i].name, name) == 0)
            return c->sources[i].ident;
    return NULL;
}

const char *config_source_name(const config_t *c, const char *ident)
{
    if (!ident || !ident[0]) return NULL;
    for (int i = 0; i < c->n_sources; i++)
        if (strcmp(c->sources[i].ident, ident) == 0)
            return c->sources[i].name;
    return NULL;
}

const cfg_rule_t *config_rule(const config_t *c, int pgn, const char *disc)
{
    const cfg_rule_t *generic = NULL;
    const cfg_rule_t *best = NULL;
    size_t best_len = 0;

    for (int i = 0; i < c->n_rules; i++) {
        const cfg_rule_t *r = &c->rules[i];
        if (r->pgn != pgn)
            continue;
        if (r->discriminant[0] == '\0') {
            if (!generic) generic = r;       /* règle « pour tout » */
            continue;
        }
        /* règle à discriminant : doit préfixer la valeur observée */
        if (disc && *disc) {
            size_t dl = strlen(r->discriminant);
            if (strncasecmp(r->discriminant, disc, dl) == 0 && dl > best_len) {
                best = r;
                best_len = dl;               /* on garde la plus spécifique */
            }
        }
    }
    return best ? best : generic;
}

static bool in_list(const int *a, int n, int v)
{
    for (int i = 0; i < n; i++)
        if (a[i] == v) return true;
    return false;
}

bool config_ignore_src(const config_t *c, int src)
{
    return in_list(c->ignore_src, c->n_ignore_src, src);
}

bool config_ignore_pgn(const config_t *c, int pgn)
{
    return in_list(c->ignore_pgn, c->n_ignore_pgn, pgn);
}

bool config_emit_0183(const config_t *c, int pgn)
{
    return !in_list(c->no_0183_pgn, c->n_no_0183, pgn);
}

int config_rate_ms(const config_t *c, const char *type)
{
    if (!type) return 0;
    for (int i = 0; i < c->n_rates; i++)
        if (strcasecmp(c->rates[i].type, type) == 0)
            return c->rates[i].min_interval_ms;
    return 0;
}

const char *config_talker(const config_t *c, int pgn)
{
    for (int i = 0; i < c->n_talkers; i++)
        if (c->talkers[i].pgn == pgn && c->talkers[i].talker[0])
            return c->talkers[i].talker;
    return c->talker[0] ? c->talker : "II";
}

bool config_pgn_is_ais(int pgn)
{
    switch (pgn) {
        case 129038: case 129039: case 129040: case 129041:
        case 129793: case 129794:
        case 129795: case 129796: case 129797: case 129798:
        case 129801: case 129802: case 129809: case 129810:
            return true;
        default:
            return false;
    }
}

cfg_mode_t config_mode_effective(int pgn, cfg_mode_t mode)
{
    switch (mode) {
        case CFG_PICK_MIN:    return pgn == 128267 ? mode : CFG_PICK_PRIORITY;
        case CFG_PICK_MAX:    return pgn == 128275 ? mode : CFG_PICK_PRIORITY;
        case CFG_PICK_FUSION: return config_pgn_is_ais(pgn) ? mode : CFG_PICK_PRIORITY;
        default:              return CFG_PICK_PRIORITY;
    }
}

bool config_sentence_ok(const config_t *c, int pgn, const char *type)
{
    bool has = false;
    for (int i = 0; i < c->n_sentences; i++) {
        if (c->sentences[i].pgn != pgn) continue;
        has = true;
        if (strcasecmp(c->sentences[i].type, type) == 0) return true;
    }
    return !has;   /* aucune liste pour ce PGN → tout autorisé */
}
