/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/* test_droplist.c — testeur du module droplist : jokers, lignes abîmées,
 * relecture à chaud, fichier absent. */

#include "droplist.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int failures = 0;
static void ok(const char *what, int cond)
{
    printf("%s %s\n", cond ? "ok  " : "FAIL", what);
    if (!cond) failures++;
}

/* Remplace le fichier comme le daemon : temporaire puis rename. */
static void put(const char *path, const char *text)
{
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f || fputs(text, f) < 0 || fclose(f) != 0 || rename(tmp, path) != 0)
        perror("put");
}

int main(void)
{
    char dir[] = "/tmp/test_droplist.XXXXXX", path[64];
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    snprintf(path, sizeof path, "%s/losers.txt", dir);
    static droplist_t dl;

    droplist_init(&dl, NULL);
    ok("sans fichier demandé : rien à relire", !droplist_poll(&dl, 1000));
    ok("sans fichier demandé : tout passe", !droplist_has(&dl, 129025, 4));

    droplist_init(&dl, path);
    ok("fichier absent : rien à relire", !droplist_poll(&dl, 1000));
    ok("fichier absent : tout passe", !droplist_has(&dl, 129025, 4));

    put(path, "# en-tête\n129025 11\n129029 -1\n-1 5\n-1 -1\nabîmée\n42\n");
    ok("avant la période : pas de relecture", !droplist_poll(&dl, 1100));
    ok("chargée", droplist_poll(&dl, 1200) && dl.n == 3);
    ok("perdant jeté", droplist_has(&dl, 129025, 11));
    ok("même PGN, autre source : passe", !droplist_has(&dl, 129025, 4));
    ok("autre PGN de la source perdante : passe", !droplist_has(&dl, 127250, 11));
    ok("PGN coupé : toutes les sources", droplist_has(&dl, 129029, 4) &&
                                         droplist_has(&dl, 129029, 11));
    ok("source ignorée : tous ses PGN", droplist_has(&dl, 130306, 5) &&
                                        droplist_has(&dl, 60928, 5));
    ok("« -1 -1 » refusé : le reste passe", !droplist_has(&dl, 128267, 20));
    ok("inchangé : pas de relecture", !droplist_poll(&dl, 1400));

    put(path, "129025 11\n");
    ok("remplacé : relu", droplist_poll(&dl, 1600) && dl.n == 1);
    ok("source rétablie", !droplist_has(&dl, 130306, 5));

    unlink(path);
    ok("fichier disparu : la liste en place reste",
       !droplist_poll(&dl, 1800) && droplist_has(&dl, 129025, 11));

    rmdir(dir);
    printf("\n%d échec(s)\n", failures);
    return failures ? 1 : 0;
}
