/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * droplist.h — Liste des trames N2K à jeter, publiée par n2k-mux --losers.
 *
 * Une ligne « pgn src » par entrée, -1 valant « tous » :
 *   129025 11    perdant de l'arbitrage : ce PGN de cette source
 *   129025 -1    PGN coupé pour toutes les sources (no_n2k, [ignore] pgn)
 *   -1 4         source coupée pour tous ses PGN ([ignore] src)
 * Lue par n2k-filter (chaîne socketcan) et ydraw-bridge (chaîne simulée), qui
 * appliquent ainsi la même règle sur le N2K. FAIL-OPEN : ce qui n'est pas listé
 * passe, et sans fichier tout passe. Zéro allocation.
 */

#ifndef N2KMUX_DROPLIST_H
#define N2KMUX_DROPLIST_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#define DROPLIST_MAX      512   /* > DROP_MAX + 3 × CFG_MAX_IGNORE du daemon */
#define DROPLIST_CHECK_MS 200   /* période de surveillance du fichier */

typedef struct {
    const char     *path;       /* NULL = pas de filtrage */
    struct { int pgn, src; } e[DROPLIST_MAX];
    int             n;
    uint64_t        last_check;
    ino_t           ino;        /* version chargée */
    struct timespec mt;
} droplist_t;

/* Liste vide, à charger depuis `path` (NULL = aucune). */
void droplist_init(droplist_t *dl, const char *path);

/* Relit le fichier s'il a changé, au plus toutes les DROPLIST_CHECK_MS : peut
 * être appelée à chaque trame. true si la liste a été rechargée. */
bool droplist_poll(droplist_t *dl, uint64_t now_ms);

/* Cette trame est-elle à jeter ? */
bool droplist_has(const droplist_t *dl, int pgn, int src);

#endif /* N2KMUX_DROPLIST_H */
