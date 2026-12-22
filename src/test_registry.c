/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * test_registry.c — Construit le registre à partir d'un flux `analyzer -json`
 * et affiche la table src → identité résolue.
 *
 * Usage :
 *   cat samples/xxx.raw | rel/.../analyzer -json | ./test_registry
 *
 * Affiche un enregistrement par device (triés par adresse, puis les détachés),
 * et un récapitulatif sur stderr. Sert à vérifier la résolution d'identité
 * (60928 + 126996) et le suivi des changements d'adresse sur capture réelle.
 */

#include "jsonl.h"
#include "registry.h"
#include <stdio.h>
#include <string.h>

static void print_dev(const reg_device_t *d)
{
    char addr[12], uniq[24];
    if (d->src >= 0)
        snprintf(addr, sizeof addr, "%d", d->src);
    else
        snprintf(addr, sizeof addr, "--");
    if (d->has_unique)
        snprintf(uniq, sizeof uniq, "%lu", (unsigned long)d->unique);
    else
        snprintf(uniq, sizeof uniq, "-");

    printf("src=%-4s ident=%-18s mfg=%-16s model=%-16s serial=%-14s unique=%-9s seen=%lu\n",
           addr,
           d->ident[0]  ? d->ident  : "(?)",
           d->mfg[0]    ? d->mfg    : "-",
           d->model[0]  ? d->model  : "-",
           d->serial[0] ? d->serial : "-",
           uniq,
           d->seen);
}

static void claim(registry_t *r, int src, double unique, const char *mfg)
{
    char l[256];
    jsonl_msg_t m;
    snprintf(l, sizeof l, "{\"src\":%d,\"pgn\":60928,\"fields\":{\"Unique Number\":%.0f,"
             "\"Manufacturer Code\":\"%s\"}}", src, unique, mfg);
    if (jsonl_parse(l, &m)) registry_observe(r, &m);
}

static void product(registry_t *r, int src, const char *serial)
{
    char l[256];
    jsonl_msg_t m;
    snprintf(l, sizeof l, "{\"src\":%d,\"pgn\":126996,\"fields\":{\"Model Serial Code\":\"%s\"}}", src, serial);
    if (jsonl_parse(l, &m)) registry_observe(r, &m);
}

/* Vérifications sans entrée ; retourne le nombre d'échecs. */
static int selftest(void)
{
    static registry_t r;
    int bad = 0;
    #define CHK(what, cond) do { if (!(cond)) { bad++; fprintf(stderr, "FAIL %s\n", what); } } while (0)

    /* Même Unique Number chez deux fabricants : deux appareils. */
    registry_init(&r);
    for (int i = 0; i < 100; i++) {
        claim(&r, 10, 777, "Furuno"); product(&r, 10, "F1");
        claim(&r, 11, 777, "Garmin"); product(&r, 11, "G1");
    }
    CHK("deux fabricants, même numéro", r.n == 2 &&
        registry_ident(&r, 10) && strcmp(registry_ident(&r, 10), "F1") == 0 &&
        registry_ident(&r, 11) && strcmp(registry_ident(&r, 11), "G1") == 0);

    /* Un appareil qui change d'adresse garde son identité. */
    claim(&r, 42, 777, "Furuno");
    CHK("identité suivie", registry_ident(&r, 42) && strcmp(registry_ident(&r, 42), "F1") == 0 &&
        !registry_by_src(&r, 10));

    /* Table jamais épuisée par les changements d'adresse et d'appareil. */
    registry_init(&r);
    for (int i = 0; i < 1000; i++)
        claim(&r, 20, 1000 + i, "X");
    product(&r, 21, "NEUF");
    CHK("table recyclée", registry_ident(&r, 21) && strcmp(registry_ident(&r, 21), "NEUF") == 0 &&
        registry_by_src(&r, 20) != NULL);

    /* Hors plage : ignoré (le cast serait indéfini). */
    claim(&r, 30, 1e12, "X");
    claim(&r, 31, -5, "X");
    CHK("Unique Number hors plage", registry_by_src(&r, 30) && !registry_by_src(&r, 30)->has_unique &&
        !registry_by_src(&r, 31)->has_unique);
    return bad;
}

int main(void)
{
    if (selftest())
        return 1;

    registry_t reg;
    registry_init(&reg);

    char line[8192];
    unsigned long n_lines = 0, n_ok = 0, n_fail = 0;

    while (fgets(line, sizeof line, stdin)) {
        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\n' || *p == '\0') continue;

        n_lines++;
        jsonl_msg_t m;
        if (!jsonl_parse(line, &m)) { n_fail++; continue; }
        n_ok++;
        registry_observe(&reg, &m);
    }

    printf("=== Registre des équipements (src -> identité stable) ===\n");
    for (int s = 0; s < 256; s++) {
        const reg_device_t *d = registry_by_src(&reg, s);
        if (d)
            print_dev(d);
    }
    /* devices connus mais détachés de toute adresse (évincés) */
    for (int i = 0; i < reg.n; i++)
        if (reg.dev[i].used && reg.dev[i].src == N2K_ADDR_NULL)
            print_dev(&reg.dev[i]);

    fprintf(stderr,
        "\n--- Récapitulatif ---\n"
        "lignes non vides : %lu\n"
        "  parsées OK     : %lu\n"
        "  échecs parse   : %lu\n"
        "devices connus   : %d\n",
        n_lines, n_ok, n_fail, reg.n);

    return n_fail > 0 ? 1 : 0;
}
