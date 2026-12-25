/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * jsonl.c — Implémentation du parser de lignes JSON canboat.
 *
 * Approche : un seul passage de gauche à droite. On ne construit pas d'arbre ;
 * on extrait les clés de premier niveau qui nous intéressent et on aplatit
 * le sous-objet "fields". Le parsing est tolérant : tout ce qui n'est pas
 * reconnu est ignoré sans faire échouer la ligne entière.
 */

#include "jsonl.h"
#include <string.h>
#include <stdlib.h>

/* Avance p au-delà des espaces. */
static const char *skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    return p;
}

/*
 * Lit une chaîne JSON entre guillemets. p doit pointer sur le '"' ouvrant.
 * Copie le contenu déséchappé dans dst (taille dstsz, toujours terminé NUL).
 * Retourne le pointeur juste après le '"' fermant, ou NULL si malformé.
 */
static const char *parse_string(const char *p, char *dst, size_t dstsz)
{
    if (*p != '"')
        return NULL;
    p++;
    size_t i = 0;
    while (*p && *p != '"') {
        char c = *p;
        if (c == '\\' && p[1]) {
            p++;
            switch (*p) {
                case 'n':  c = '\n'; break;
                case 't':  c = '\t'; break;
                case 'r':  c = '\r'; break;
                case '"':  c = '"';  break;
                case '\\': c = '\\'; break;
                case '/':  c = '/';  break;
                /* \uXXXX : on ne gère pas l'unicode complet ici ; on saute
                 * les 4 hex et on insère '?' (les champs canboat qui nous
                 * intéressent sont ASCII). */
                case 'u':
                    if (p[1] && p[2] && p[3] && p[4]) p += 4;
                    c = '?';
                    break;
                default:   c = *p;   break;
            }
        }
        if (i + 1 < dstsz)
            dst[i++] = c;
        p++;
    }
    if (*p != '"')
        return NULL;       /* chaîne non terminée */
    dst[i] = '\0';
    return p + 1;
}

/*
 * Saute une valeur JSON quelconque (nombre, chaîne, objet, tableau, bool, null)
 * sans l'interpréter. Sert à passer par-dessus ce qu'on ne veut pas lire.
 * Retourne le pointeur juste après la valeur, ou NULL si malformé.
 */
static const char *skip_value(const char *p)
{
    p = skip_ws(p);
    if (*p == '"') {
        /* chaîne : sauter en gérant les échappements */
        p++;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1]) p++;
            p++;
        }
        return (*p == '"') ? p + 1 : NULL;
    }
    if (*p == '{' || *p == '[') {
        char open = *p, close = (open == '{') ? '}' : ']';
        int depth = 0;
        bool in_str = false;
        while (*p) {
            if (in_str) {
                if (*p == '\\' && p[1]) { p += 2; continue; }
                if (*p == '"') in_str = false;
            } else {
                if (*p == '"') in_str = true;
                else if (*p == open)  depth++;
                else if (*p == close) { depth--; if (depth == 0) return p + 1; }
            }
            p++;
        }
        return NULL;       /* objet/tableau non terminé */
    }
    /* nombre, true, false, null : avancer jusqu'au séparateur */
    while (*p && *p != ',' && *p != '}' && *p != ']')
        p++;
    return p;
}

/* Saute un caractère INATTENDU là où l'on attend une clé ou un élément (un ']'
 * ou un '}' parasite dans une ligne corrompue). skip_value n'avance pas sur un
 * délimiteur : sans cette garantie de progression, la boucle appelante tournait
 * sur place pour toujours, daemon vivant mais figé à 100 % de CPU. */
static const char *skip_junk(const char *p)
{
    const char *q = skip_value(p);
    return (q == p && *p) ? p + 1 : q;
}

static const char *parse_list(const char *p, jsonl_msg_t *out);

/*
 * Lit une valeur de champ et remplit f->type/num/str.
 * Gère : nombre, chaîne, objet {"value":N,"name":"S"} (name/value).
 * Les tableaux et les autres objets sont sautés (champ NULL).
 * Retourne le pointeur après la valeur, ou NULL si malformé.
 */
static const char *parse_field_value(const char *p, jsonl_field_t *f)
{
    p = skip_ws(p);

    if (*p == '"') {
        f->type = JSONL_STR;
        return parse_string(p, f->str, sizeof f->str);
    }

    if (*p == '{') {
        /* Cas name/value : on cherche "value" (num) et "name" (str). */
        const char *q = p + 1;
        bool got = false;
        while (*q) {
            q = skip_ws(q);
            if (*q == '}') { q++; break; }
            if (*q == ',') { q++; continue; }
            if (*q != '"') { if (!(q = skip_junk(q))) return NULL; continue; }
            char k[24];
            q = parse_string(q, k, sizeof k);
            if (!q) return NULL;
            q = skip_ws(q);
            if (*q != ':') return NULL;
            q = skip_ws(q + 1);
            if (strcmp(k, "value") == 0) {
                /* "value" peut être un nombre OU une chaîne (ex. canboat encode
                 * les identifiants type MMSI en {"value":"227211160","key":true}).
                 * Dans le cas chaîne : la stocker dans str ET en tirer le nombre,
                 * sinon le champ resterait num=0 / str="" (dédup AIS cassée). */
                if (*q == '"') {
                    q = parse_string(q, f->str, sizeof f->str);
                    if (!q) return NULL;
                    f->num = strtod(f->str, NULL);
                } else {
                    f->num = strtod(q, NULL);
                    q = skip_value(q);
                }
                got = true;
            } else if (strcmp(k, "name") == 0) {
                q = parse_string(q, f->str, sizeof f->str);
                got = true;
            } else {
                q = skip_value(q);
            }
            if (!q) return NULL;
        }
        /* Si pas de structure name/value reconnue, dégrader proprement. */
        f->type = got ? JSONL_NV : JSONL_NULL;
        return q;
    }

    if (*p == '[')                 /* tableau : non interprété, champ NULL */
        return skip_value(p);

    /* nombre / true / false / null */
    const char *end = p;
    while (*end && *end != ',' && *end != '}' && *end != ']' &&
           *end != ' ' && *end != '\t' && *end != '\r' && *end != '\n')
        end++;
    size_t len = (size_t)(end - p);
    if (len == 0 || (len == 4 && strncmp(p, "null", 4) == 0))
        return end;                /* champ NULL */
    f->type = JSONL_NUM;
    f->num  = (len == 4 && strncmp(p, "true", 4) == 0)  ? 1
            : (len == 5 && strncmp(p, "false", 5) == 0) ? 0
            : strtod(p, NULL);
    size_t n = len < sizeof f->str - 1 ? len : sizeof f->str - 1;
    memcpy(f->str, p, n);          /* texte brut : « true », « 12.5 »… */
    f->str[n] = '\0';
    return end;
}

/* Lit un objet {"clé": valeur, …} (p sur le '{') dans f[0..cap), *n champs.
 * Au-delà de `cap`, les champs sont lus puis oubliés. Si `m` est donné, le
 * tableau "list" (ex. satellites du 129540) est capté dans m->list au lieu
 * d'un champ. Chaque champ est écrit EN PLACE, sans remise à zéro du message
 * entier ni copie : c'est ce qui coûtait le plus cher au daemon. */
static const char *parse_object(const char *p, jsonl_field_t *f, int cap, int *n,
                                jsonl_msg_t *m)
{
    *n = 0;
    if (*p != '{')
        return NULL;
    p++;
    while (*p) {
        p = skip_ws(p);
        if (*p == '}') return p + 1;
        if (*p == ',') { p++; continue; }
        if (*p != '"') { if (!(p = skip_junk(p))) return NULL; continue; }

        jsonl_field_t spare, *t = *n < cap ? &f[*n] : &spare;
        t->type   = JSONL_NULL;
        t->num    = 0;
        t->str[0] = '\0';
        p = parse_string(p, t->key, sizeof t->key);
        if (!p) return NULL;
        p = skip_ws(p);
        if (*p != ':') return NULL;
        p = skip_ws(p + 1);

        if (m && *p == '[' && strcmp(t->key, "list") == 0) {
            p = parse_list(p, m);
        } else {
            p = parse_field_value(p, t);
            if (t != &spare) ++*n;
        }
        if (!p) return NULL;
    }
    return p;           /* objet non terminé : ligne refusée par jsonl_parse */
}

/* Parse un tableau "list":[{..},{..}]. p pointe sur le '[' ouvrant. */
static const char *parse_list(const char *p, jsonl_msg_t *out)
{
    p++;
    while (*p) {
        p = skip_ws(p);
        if (*p == ']') return p + 1;
        if (*p == ',') { p++; continue; }
        if (*p == '{' && out->n_list < JSONL_MAX_LIST) {
            jsonl_listitem_t *it = &out->list[out->n_list];
            p = parse_object(p, it->f, JSONL_LIST_FIELDS, &it->n, NULL);
            if (p) out->n_list++;
        } else {
            p = skip_junk(p);  /* dépassement ou élément non-objet : ignoré */
        }
        if (!p) return NULL;
    }
    return p;
}

static const char *parse_int(const char *p, int *v, bool *has)
{
    *v   = (int)strtol(p, NULL, 10);
    *has = true;
    return skip_value(p);
}

bool jsonl_parse(const char *line, jsonl_msg_t *out)
{
    if (!line || !out)
        return false;

    /* Seuls les en-têtes sont remis à zéro : les champs au-delà de n_fields
     * (et de n_list) ne sont jamais lus. Un memset des 49 Ko du message à
     * chaque ligne coûtait le quart du CPU du daemon. */
    out->has_src = out->has_pgn = out->has_prio = out->has_dst = false;
    out->src = out->pgn = out->prio = out->dst = -1;
    out->timestamp[0] = out->description[0] = '\0';
    out->n_fields = out->n_list = 0;
    out->is_header = false;

    const char *p = skip_ws(line);
    if (*p != '{')
        return false;          /* pas un objet JSON */
    p++;
    bool closed = false;

    while (*p) {
        p = skip_ws(p);
        if (*p == '}') { closed = true; break; }
        if (*p == ',') { p++; continue; }
        if (*p != '"') { if (!(p = skip_junk(p))) return false; continue; }

        char key[JSONL_KEY_LEN];
        p = parse_string(p, key, sizeof key);
        if (!p) return false;
        p = skip_ws(p);
        if (*p != ':') return false;
        p = skip_ws(p + 1);

        if      (strcmp(key, "src") == 0)  p = parse_int(p, &out->src,  &out->has_src);
        else if (strcmp(key, "pgn") == 0)  p = parse_int(p, &out->pgn,  &out->has_pgn);
        else if (strcmp(key, "prio") == 0) p = parse_int(p, &out->prio, &out->has_prio);
        else if (strcmp(key, "dst") == 0)  p = parse_int(p, &out->dst,  &out->has_dst);
        else if (strcmp(key, "timestamp") == 0)
            p = parse_string(p, out->timestamp, sizeof out->timestamp);
        else if (strcmp(key, "description") == 0)
            p = parse_string(p, out->description, sizeof out->description);
        else if (strcmp(key, "fields") == 0)
            p = parse_object(p, out->fields, JSONL_MAX_FIELDS, &out->n_fields, out);
        else {
            if (strcmp(key, "version") == 0)
                out->is_header = true;
            p = skip_value(p);
        }
        if (!p) return false;
    }

    /* Objet jamais refermé : ligne COUPÉE (amont mort en pleine écriture). Son
     * dernier nombre peut l'être aussi, « 12.5 » lu « 1 » : une profondeur ou
     * une position fausse serait sortie avec un checksum valide. */
    if (!closed)
        return false;

    /* Une ligne utile a soit un pgn, soit c'est l'en-tête version. */
    return out->is_header || out->has_pgn;
}

/* Recherche linéaire d'une clé dans un jeu de champs. */
static const jsonl_field_t *find(const jsonl_field_t *f, int n, const char *key)
{
    for (int i = 0; key && i < n; i++)
        if (strcmp(f[i].key, key) == 0)
            return &f[i];
    return NULL;
}

/* Valeur numérique (NUM ou NV) / texte (STR ou NV) d'un champ trouvé. */
static bool as_num(const jsonl_field_t *f, double *out)
{
    if (!f || (f->type != JSONL_NUM && f->type != JSONL_NV))
        return false;
    if (out) *out = f->num;
    return true;
}

static bool as_str(const jsonl_field_t *f, const char **out)
{
    if (!f || (f->type != JSONL_STR && f->type != JSONL_NV))
        return false;
    if (out) *out = f->str;
    return true;
}

const jsonl_field_t *jsonl_get(const jsonl_msg_t *m, const char *key)
{
    return m ? find(m->fields, m->n_fields, key) : NULL;
}

bool jsonl_get_num(const jsonl_msg_t *m, const char *key, double *out)
{
    return as_num(jsonl_get(m, key), out);
}

bool jsonl_get_str(const jsonl_msg_t *m, const char *key, const char **out)
{
    return as_str(jsonl_get(m, key), out);
}

int jsonl_list_count(const jsonl_msg_t *m)
{
    return m ? m->n_list : 0;
}

const jsonl_field_t *jsonl_list_get(const jsonl_msg_t *m, int idx, const char *key)
{
    if (!m || idx < 0 || idx >= m->n_list)
        return NULL;
    return find(m->list[idx].f, m->list[idx].n, key);
}

bool jsonl_list_get_num(const jsonl_msg_t *m, int idx, const char *key, double *out)
{
    return as_num(jsonl_list_get(m, idx, key), out);
}
