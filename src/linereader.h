/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * linereader.h — Lecture de lignes sur un descripteur, SANS la stdio.
 *
 * Deux usages que fgets ne permet pas :
 *   - savoir qu'aucune ligne complète n'attend (lr_line rend NULL) : on peut
 *     alors vider une sortie groupée AVANT de dormir, sans ajouter de retard ;
 *   - se marier avec poll : la stdio avale des octets que poll ne voit plus.
 * Zéro allocation : le tampon est dans la structure (64 Ko, à mettre en
 * statique plutôt que sur la pile). Utilisé par n2k-mux et ydraw-bridge.
 */

#ifndef N2KMUX_LINEREADER_H
#define N2KMUX_LINEREADER_H

#include <stdbool.h>
#include <stddef.h>

#define LR_BUF 65536
typedef struct {
    char   buf[LR_BUF + 1];  /* +1 : NUL d'une ligne qui remplit tout le tampon */
    size_t off, len;         /* octets non encore consommés : buf[off..len) */
    bool   eof;
} linereader_t;

/* Ramène le reliquat en tête puis lit ce qui est disponible sur `fd`.
 * 1 si des octets sont arrivés, 0 sur EOF, -1 sinon (EAGAIN, EINTR, erreur,
 * ou tampon plein — lr_line rend alors la ligne coupée). */
int lr_fill(linereader_t *lr, int fd);

/* Prochaine ligne complète, terminée NUL ('\n' retiré), lue EN PLACE dans le
 * tampon (valide jusqu'au prochain lr_fill), ou NULL si aucune n'attend. Une
 * ligne plus longue que le tampon est coupée ; en fin de flux, le reliquat
 * sans '\n' sort. Structure à zéro au départ. */
char *lr_line(linereader_t *lr);

#endif /* N2KMUX_LINEREADER_H */
