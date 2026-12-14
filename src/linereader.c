/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/* linereader.c — cf. linereader.h. */

#include "linereader.h"
#include <string.h>
#include <unistd.h>

/* Ramène le reliquat (une ligne partielle) en tête, puis lit ce qui est
 * disponible. 1 si des octets sont arrivés, 0 sur EOF, -1 si rien à lire pour
 * l'instant ou erreur transitoire. */
int lr_fill(linereader_t *lr, int fd)
{
    lr->len -= lr->off;
    memmove(lr->buf, lr->buf + lr->off, lr->len);
    lr->off = 0;
    if (lr->len >= LR_BUF)
        return -1;                       /* tampon plein : vider d'abord */
    ssize_t r = read(fd, lr->buf + lr->len, LR_BUF - lr->len);
    if (r > 0) { lr->len += (size_t)r; return 1; }
    if (r == 0) { lr->eof = true; return 0; }
    return -1;                           /* EAGAIN / EINTR */
}

/* Prochaine ligne complète, terminée NUL ('\n' retiré), ou NULL. Lue EN PLACE :
 * ni copie ni décalage du tampon par ligne — décaler les 64 Ko à chaque ligne
 * extraite coûtait le cinquième du CPU du daemon ; le reliquat n'est ramené en
 * tête qu'avant une lecture. Une ligne plus longue que le tampon est coupée.
 * En fin de flux, le reliquat sans '\n' sort. */
char *lr_line(linereader_t *lr)
{
    char  *p  = lr->buf + lr->off;
    size_t n  = lr->len - lr->off;
    char  *nl = memchr(p, '\n', n);
    if (nl)
        n = (size_t)(nl - p) + 1;
    else if (n < LR_BUF && !(lr->eof && n > 0))
        return NULL;
    lr->off += n;
    p[nl ? n - 1 : n] = '\0';
    return p;
}
