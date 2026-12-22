/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * strutil.h — Petites aides sur les chaînes, partagées par les modules.
 *
 * Zéro allocation : les tampons sont ceux de l'appelant, toujours terminés NUL.
 */

#ifndef N2KMUX_STRUTIL_H
#define N2KMUX_STRUTIL_H

#include <stddef.h>

/* Copie bornée, tronquée au besoin (strlcpy n'est pas portable). */
void str_copy(char *dst, size_t sz, const char *src);

/* Échappe `src` (NULL = vide) pour l'insérer dans une chaîne JSON : guillemet,
 * barre oblique inverse et saut de ligne échappés, autres caractères de
 * contrôle retirés. Un seul suffit à rendre tout le fichier illisible, et ils
 * viennent d'appareils tiers (Model ID du PGN 126996). */
void json_escape(char *dst, size_t sz, const char *src);

#endif /* N2KMUX_STRUTIL_H */
