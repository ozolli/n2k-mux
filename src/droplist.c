/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

#include "droplist.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

void droplist_init(droplist_t *dl, const char *path)
{
    memset(dl, 0, sizeof *dl);
    dl->path = path;
}

bool droplist_poll(droplist_t *dl, uint64_t now_ms)
{
    if (!dl->path || now_ms - dl->last_check < DROPLIST_CHECK_MS)
        return false;
    dl->last_check = now_ms;

    /* Inode et date à la nanoseconde : à la seconde près, une seconde écriture
     * rapprochée passait inaperçue. Fichier absent : la liste en place reste. */
    struct stat sb;
    if (stat(dl->path, &sb) != 0 ||
        (sb.st_ino == dl->ino && sb.st_mtim.tv_sec == dl->mt.tv_sec &&
         sb.st_mtim.tv_nsec == dl->mt.tv_nsec))
        return false;
    FILE *f = fopen(dl->path, "r");
    if (!f)
        return false;
    dl->ino = sb.st_ino;
    dl->mt  = sb.st_mtim;

    char line[128];
    dl->n = 0;
    while (dl->n < DROPLIST_MAX && fgets(line, sizeof line, f)) {
        int pgn, src;
        /* « -1 -1 » jetterait TOUT : jamais publié, donc ligne abîmée. */
        if (line[0] == '#' || sscanf(line, "%d %d", &pgn, &src) != 2 ||
            (pgn == -1 && src == -1))
            continue;
        dl->e[dl->n].pgn = pgn;
        dl->e[dl->n].src = src;
        dl->n++;
    }
    fclose(f);
    return true;
}

bool droplist_has(const droplist_t *dl, int pgn, int src)
{
    for (int i = 0; i < dl->n; i++)
        if ((dl->e[i].pgn == pgn || dl->e[i].pgn == -1) &&
            (dl->e[i].src == src || dl->e[i].src == -1))
            return true;
    return false;
}
