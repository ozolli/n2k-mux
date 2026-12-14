/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/* test_linereader.c — testeur du module linereader (lecture de lignes sans
 * stdio) : découpage sur plusieurs lectures, dernière ligne sans '\n', ligne
 * plus longue que le tampon, reliquat ramené en tête. */

#include "linereader.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int failures = 0;
static void ok(const char *what, int cond)
{
    printf("%s %s\n", cond ? "ok  " : "FAIL", what);
    if (!cond) failures++;
}
static int same(const char *got, const char *want)
{
    return got && strcmp(got, want) == 0;
}
static void put(int fd, const char *s)
{
    if (write(fd, s, strlen(s)) != (ssize_t)strlen(s)) perror("write");
}

static linereader_t lr;          /* 64 Ko : statique */

int main(void)
{
    int p[2];
    if (pipe(p) != 0) { perror("pipe"); return 1; }

    /* lignes complètes + une partielle */
    put(p[1], "a\nbb\nccc");
    ok("lr_fill : octets lus", lr_fill(&lr, p[0]) == 1);
    ok("ligne 1 = a", same(lr_line(&lr), "a"));
    ok("ligne 2 = bb", same(lr_line(&lr), "bb"));
    ok("partielle : rien", lr_line(&lr) == NULL);

    /* la suite arrive : reliquat ramené en tête puis complété */
    put(p[1], "c\r\nd\n");
    ok("lr_fill (suite)", lr_fill(&lr, p[0]) == 1);
    ok("reliquat ramené en tête", lr.off == 0 && memcmp(lr.buf, "cccc", 4) == 0);
    ok("ligne 3 = cccc\\r", same(lr_line(&lr), "cccc\r"));
    ok("ligne 4 = d", same(lr_line(&lr), "d"));
    ok("plus rien", lr_line(&lr) == NULL);

    /* fin de flux : la dernière ligne sans '\n' sort quand même */
    put(p[1], "x\ny");
    close(p[1]);
    ok("lr_fill (fin)", lr_fill(&lr, p[0]) == 1);
    ok("ligne x", same(lr_line(&lr), "x"));
    ok("y attend la fin", lr_line(&lr) == NULL && !lr.eof);
    ok("lr_fill = 0 sur EOF", lr_fill(&lr, p[0]) == 0 && lr.eof);
    ok("dernière ligne y", same(lr_line(&lr), "y"));
    ok("puis NULL", lr_line(&lr) == NULL);
    close(p[0]);

    /* ligne plus longue que le tampon : coupée à LR_BUF, la suite à part */
    memset(&lr, 0, sizeof lr);
    FILE *t = tmpfile();
    if (!t) { perror("tmpfile"); return 1; }
    static char big[LR_BUF + 16];
    memset(big, 'z', sizeof big);
    big[LR_BUF + 10] = '\n';
    if (fwrite(big, 1, LR_BUF + 11, t) != LR_BUF + 11 || fflush(t) != 0) { perror("fwrite"); return 1; }
    rewind(t);
    int fd = fileno(t);
    lr_fill(&lr, fd);
    char *l = lr_line(&lr);
    ok("ligne monstre coupée à LR_BUF", l && strlen(l) == LR_BUF);
    lr_fill(&lr, fd);
    l = lr_line(&lr);
    ok("reste de la ligne (10 octets)", l && strlen(l) == 10);
    ok("puis rien", lr_line(&lr) == NULL);
    fclose(t);

    fprintf(stderr, "\n--- Récapitulatif ---\néchecs : %d\n", failures);
    return failures ? 1 : 0;
}
