/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * sources.h — Publication des sources vues (pont daemon → GUI).
 *
 * Module (g, plomberie). Le daemon sérialise périodiquement le registre dans
 * un fichier JSON (par défaut /run/n2k-mux/sources.json) ; l'UI web le relit pour
 * afficher la liste des équipements vus sur le bus (adresse, identité, modèle,
 * compteur). Format : un tableau JSON, un objet par ligne (facile à relire).
 *
 * Logique testable sans affichage (testeur ./test_sources). Zéro alloc.
 */

#ifndef N2KMUX_SOURCES_H
#define N2KMUX_SOURCES_H

#include "registry.h"
#include <stddef.h>

/* Sérialise le registre en JSON dans buf. Retourne la longueur, ou -1. */
int sources_to_json(const registry_t *r, char *buf, size_t sz);

/* Écrit le JSON dans `path` de façon atomique (tmp + rename). Crée au mieux le
 * répertoire parent. Retourne 0 si OK, -1 sinon. */
int sources_write(const registry_t *r, const char *path);

#endif /* N2KMUX_SOURCES_H */
