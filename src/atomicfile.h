/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * atomicfile.h — Remplacement ATOMIQUE d'un fichier : temporaire « path.tmp »
 * puis rename. Un lecteur (UI web, n2k-filter, daemon relisant sa config) ne
 * voit jamais un fichier à moitié écrit, et un échec d'écriture laisse
 * l'ancienne version intacte. Partagé par le daemon (sources, stats, busmap,
 * perdants), l'interface web (config, pilotage) et le simulateur (état).
 */

#ifndef N2KMUX_ATOMICFILE_H
#define N2KMUX_ATOMICFILE_H

#include <stddef.h>

/* Écrit buf[0..len) dans `path` (mode 0644). Le répertoire parent est créé au
 * mieux (un seul niveau) : le fichier peut être le premier à y être écrit.
 * 0 si ok, -1 sinon (temporaire supprimé, `path` inchangé). */
int file_replace(const char *path, const void *buf, size_t len);

#endif /* N2KMUX_ATOMICFILE_H */
