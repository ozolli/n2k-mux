/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * test_sources.c — Vérifie l'aller-retour registre → JSON → vue (logique pure).
 */

#include "jsonl.h"
#include "registry.h"
#include "sources.h"
#include <stdio.h>
#include <string.h>

static int failures = 0;

static void ok(const char *what, int cond)
{
    if (!cond) { fprintf(stderr, "FAIL %s\n", what); failures++; }
}

static void reg_add(registry_t *r, int src, const char *serial, const char *model)
{
    char line[256];
    snprintf(line, sizeof line,
             "{\"src\":%d,\"pgn\":126996,\"fields\":{\"Model Serial Code\":\"%s\",\"Model ID\":\"%s\"}}",
             src, serial, model);
    jsonl_msg_t m;
    if (jsonl_parse(line, &m)) registry_observe(r, &m);
}

int main(void)
{
    registry_t reg;
    registry_init(&reg);
    reg_add(&reg, 2, "917661", "veratron GO GPS Module");
    reg_add(&reg, 178, "000A520AF6A0", "RDS Sender NMEAD");
    /* un trafic supplémentaire pour incrémenter seen */
    jsonl_msg_t m;
    if (jsonl_parse("{\"src\":2,\"pgn\":129025,\"fields\":{\"Latitude\":47.5}}", &m))
        registry_observe(&reg, &m);

    const char *path = "/tmp/n2kmux_sources_test.json";
    ok("write", sources_write(&reg, path) == 0);

    char buf[4096];
    FILE *f = fopen(path, "r");
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) fclose(f);
    buf[n] = '\0';
    ok("src 2 : identité, modèle, 2 messages",
       strstr(buf, "{\"src\":2,\"ident\":\"917661\",\"mfg\":\"\",\"model\":\"veratron GO GPS Module\","
                   "\"serial\":\"917661\",\"seen\":2,\"age_s\":0,") != NULL);
    ok("src 2 : PGN comptés",
       strstr(buf, "\"pgns\":[{\"pgn\":126996,\"count\":1},{\"pgn\":129025,\"count\":1}]") != NULL);
    ok("src 178 : identité", strstr(buf, "{\"src\":178,\"ident\":\"000A520AF6A0\"") != NULL);

    /* Ancienneté : horloge du registre tenue par l'appelant (daemon). */
    reg.now = 100000;
    reg_add(&reg, 178, "000A520AF6A0", "RDS Sender NMEAD");
    reg.now = 190500;
    ok("âge du dernier message", sources_to_json(&reg, buf, sizeof buf) > 0 &&
       strstr(buf, "\"seen\":2,\"age_s\":190,") && strstr(buf, "\"seen\":2,\"age_s\":90,"));

    /* Texte d'un appareil tiers : guillemet, tabulation et saut de ligne ne
     * doivent pas casser le JSON (un seul rendait tout le fichier illisible). */
    registry_t rx;
    registry_init(&rx);
    reg_add(&rx, 9, "S\\\"1", "a\\nb\\tc");
    ok("échappement JSON", sources_to_json(&rx, buf, sizeof buf) > 0 &&
       strstr(buf, "\"ident\":\"S\\\"1\"") && strstr(buf, "\"model\":\"a\\nbc\""));

    /* affiche le JSON produit pour contrôle visuel */
    if (sources_to_json(&reg, buf, sizeof buf) > 0)
        fputs(buf, stdout);

    fprintf(stderr, "\n--- Récapitulatif ---\néchecs : %d\n", failures);
    return failures ? 1 : 0;
}
