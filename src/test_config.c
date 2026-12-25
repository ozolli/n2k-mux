/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * test_config.c — Vérifie le parser INI.
 *
 * Parse une config représentative (proche de la table de conversion du bord),
 * puis contrôle : talker, résolution des sources, recherche de règles par
 * (pgn, discriminant) avec spécificité, modes min/fusion, listes [ignore].
 * Teste aussi config_load sur fichier et le signalement d'une erreur de syntaxe.
 */

#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void ok(const char *what, bool cond)
{
    if (!cond) { fprintf(stderr, "FAIL %s\n", what); failures++; }
}

static void eq_str(const char *what, const char *got, const char *want)
{
    if (!got || strcmp(got, want) != 0) {
        fprintf(stderr, "FAIL %s : attendu \"%s\", obtenu \"%s\"\n",
                what, want, got ? got : "(NULL)");
        failures++;
    }
}

static const char *INI =
    "# Config de test n2k-mux\n"
    "[output]\n"
    "talker = SD   ; talker de sortie\n"
    "\n"
    "[sources]\n"
    "SCX    = 4830123          ; Furuno SCX-20\n"
    "VER    = 917661           ; Veratron GO GPS\n"
    "DH     = 000A520AF6A0     ; DataHub PredictWind\n"
    "MAD    = MB-0001\n"
    "DST_BB = DST-BB-77\n"
    "DST_TB = DST-TB-88\n"
    "AIS    = EMTRAK-1\n"
    "\n"
    "[priority]\n"
    "129025          = SCX, VER, MAD\n"
    "127250/Magnetic = SCX, MAD\n"
    "127250/True     = SCX, MAD\n"
    "130306/Apparent = MAD\n"
    "128267          = min: DST_BB, DST_TB\n"
    "128275          = max: DST_BB, DST_TB\n"
    "130316/Sea      = DST_BB, DST_TB\n"
    "130316/Outside  = SCX\n"
    "129038          = fusion: AIS, DH\n"
    "\n"
    "[ignore]\n"
    "src = 0\n"
    "pgn = 262161, 262656\n"
    "\n"
    "[talker]\n"
    "127250 = HE\n"
    "\n"
    "[sentence]\n"
    "127250 = HDG, HDT\n";

int main(void)
{
    config_t c;

    ok("parse OK", config_parse_string(&c, INI));
    if (c.err_line)
        fprintf(stderr, "  (err ligne %d : %s)\n", c.err_line, c.err);

    /* talker */
    eq_str("talker", c.talker, "SD");

    /* sources */
    ok("nb sources = 7", c.n_sources == 7);
    eq_str("ident VER", config_source_ident(&c, "VER"), "917661");
    eq_str("ident DH",  config_source_ident(&c, "DH"),  "000A520AF6A0");
    ok("source inconnue → NULL", config_source_ident(&c, "NOPE") == NULL);

    /* règle simple, ordre de priorité préservé */
    const cfg_rule_t *r = config_rule(&c, 129025, NULL);
    ok("règle 129025 trouvée", r != NULL);
    if (r) {
        ok("129025 mode priority", r->mode == CFG_PICK_PRIORITY);
        ok("129025 3 sources", r->n_sources == 3);
        eq_str("129025[0]", r->sources[0], "SCX");
        eq_str("129025[1]", r->sources[1], "VER");
        eq_str("129025[2]", r->sources[2], "MAD");
    }

    /* discriminant : 127250/Magnetic vs /True */
    r = config_rule(&c, 127250, "Magnetic");
    eq_str("127250/Magnetic source0", r ? r->sources[0] : NULL, "SCX");
    ok("127250/Magnetic 2 sources", r && r->n_sources == 2);

    /* discriminant à préfixe : "True (ground referenced to North)" → /True */
    r = config_rule(&c, 130306, "Apparent");
    ok("130306/Apparent trouvée", r != NULL && r->n_sources == 1);
    eq_str("130306/Apparent source0", r ? r->sources[0] : NULL, "MAD");

    /* mode min (profondeur) */
    r = config_rule(&c, 128267, NULL);
    ok("128267 mode min", r && r->mode == CFG_PICK_MIN);
    ok("128267 2 DST", r && r->n_sources == 2);

    /* mode max (loch) */
    r = config_rule(&c, 128275, NULL);
    ok("128275 mode max", r && r->mode == CFG_PICK_MAX);
    ok("128275 2 DST", r && r->n_sources == 2);

    /* 130316 selon Temperature Source (préfixe) */
    r = config_rule(&c, 130316, "Sea Temperature");
    eq_str("130316/Sea source0", r ? r->sources[0] : NULL, "DST_BB");
    r = config_rule(&c, 130316, "Outside Temperature");
    eq_str("130316/Outside source0", r ? r->sources[0] : NULL, "SCX");

    /* mode fusion (AIS) */
    r = config_rule(&c, 129038, NULL);
    ok("129038 mode fusion", r && r->mode == CFG_PICK_FUSION);

    /* pgn sans règle */
    ok("pgn inconnu → NULL", config_rule(&c, 999999, NULL) == NULL);

    /* [ignore] */
    ok("ignore src 0",    config_ignore_src(&c, 0));
    ok("pas ignore src 2", !config_ignore_src(&c, 2));
    ok("ignore pgn 262161", config_ignore_pgn(&c, 262161));
    ok("ignore pgn 262656", config_ignore_pgn(&c, 262656));
    ok("pas ignore 129025", !config_ignore_pgn(&c, 129025));

    /* talker par PGN + liste blanche de phrases [sentence] */
    eq_str("talker 127250 = HE", config_talker(&c, 127250), "HE");
    eq_str("talker défaut autre PGN", config_talker(&c, 129025), "SD");
    ok("127250 HDG autorisée", config_sentence_ok(&c, 127250, "HDG"));
    ok("127250 HDT autorisée", config_sentence_ok(&c, 127250, "HDT"));
    ok("127250 HDM refusée",  !config_sentence_ok(&c, 127250, "HDM"));
    ok("PGN sans [sentence] → tout OK", config_sentence_ok(&c, 129025, "GLL"));

    /* config_load depuis un fichier temporaire */
    char path[] = "/tmp/n2kmux_test_XXXXXX";
    int fd = mkstemp(path);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "w");
    if (f) {
        fputs("[output]\ntalker = II\n[sources]\nGPS = 12345\n", f);
        fclose(f);
        config_t c2;
        ok("config_load OK", config_load(&c2, path));
        eq_str("load talker", c2.talker, "II");
        eq_str("load source GPS", config_source_ident(&c2, "GPS"), "12345");
    } else {
        fprintf(stderr, "FAIL création %s\n", path);
        failures++;
    }

    /* erreur de syntaxe signalée */
    config_t c3;
    ok("ligne sans '=' → erreur",
       !config_parse_string(&c3, "[sources]\nceci n'est pas une paire\n"));
    ok("err_line renseigné", c3.err_line == 2);

    /* lignes longues : fichier et chaîne lus À L'IDENTIQUE. Le daemon prenait la
     * suite d'un long commentaire pour une ligne nouvelle et refusait la config
     * que l'interface web venait de valider. */
    static char big[4096];
    config_t c4;
    int n = snprintf(big, sizeof big, "[sources]\nGPS = 1 ; ");
    memset(big + n, 'x', 900);
    snprintf(big + n + 900, sizeof big - (size_t)n - 900, "\nVER = 2\n");
    ok("long commentaire : chaîne", config_parse_string(&c4, big) && c4.n_sources == 2);
    f = fopen(path, "w");
    if (f) { fputs(big, f); fclose(f); }
    ok("long commentaire : fichier", config_load(&c4, path) && c4.n_sources == 2);
    n = snprintf(big, sizeof big, "[ignore]\npgn = 1");
    for (int i = 0; i < 300; i++) n += snprintf(big + n, sizeof big - (size_t)n, ", 1");
    ok("ligne de valeurs trop longue : refusée", !config_parse_string(&c4, big) && c4.err_line == 2);
    f = fopen(path, "w");
    if (f) { fputs(big, f); fclose(f); }
    ok("idem depuis un fichier", !config_load(&c4, path) && c4.err_line == 2);
    remove(path);

    /* « src = SCX » valait 0, adresse légale, ignorée sans un mot */
    ok("[ignore] : texte refusé", !config_parse_string(&c4, "[ignore]\nsrc = SCX\n"));
    ok("[ignore] : 40 valeurs", config_parse_string(&c4, "[ignore]\npgn = "
       "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,"
       "21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40\n") && config_ignore_pgn(&c4, 40));

    /* série contenant un caractère de commentaire : entre guillemets */
    ok("guillemets : lus", config_parse_string(&c4, "[sources]\nX = \"AB#1;2\"  ; note \"x\"\nY = 5\"\n"));
    eq_str("guillemets : série entière", config_source_ident(&c4, "X"), "AB#1;2");
    eq_str("guillemet isolé : littéral", config_source_ident(&c4, "Y"), "5\"");

    fprintf(stderr, "\n--- Récapitulatif ---\néchecs : %d\n", failures);
    return failures ? 1 : 0;
}
