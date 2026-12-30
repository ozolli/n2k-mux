/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * daemon.c — n2k-mux : multiplexeur NMEA 2000 → NMEA 0183.
 *
 * Filtre Unix : lit la sortie JSON-lines de `analyzer -json` sur stdin, et
 * écrit des phrases NMEA 0183 sur stdout (vers kplex). Pour chaque ligne :
 *
 *   jsonl_parse → registry_observe → arbiter_decide → mapper_map → stdout
 *
 * Chaîne de production :
 *   actisense-serial -r -s 230400 /dev/ttyNGX1 | analyzer -json | n2k-mux conf.ini | kplex
 *
 * Identités (registre) : les PGN 60928/126996 ne circulent pas en passif. Avec
 * --tx <chemin>, le daemon écrit périodiquement des ISO Request (PGN 59904) sur
 * ce chemin (typiquement un FIFO relié au stdin d'un actisense-serial en mode
 * bidirectionnel, c.-à-d. SANS -r), pour faire répondre les devices. Sans --tx,
 * le daemon reste un simple filtre (le registre se peuple si les identités
 * arrivent par un autre moyen).
 *
 * Usage : n2k-mux [config.ini] [--tx CHEMIN] [--tx-interval SEC] [--no-0183] [-v]
 *
 * Le flux 0183 sort sur stdout (vers kplex). --no-0183 désactive toute génération
 * 0183 : l'arbitrage tourne encore (registre, sources, stats, perdants).
 */

#include "jsonl.h"
#include "registry.h"
#include "config.h"
#include "arbiter.h"
#include "mapper.h"
#include "aisdedup.h"
#include "sources.h"
#include "stats.h"
#include "cansock.h"
#include "busmap.h"
#include "linereader.h"
#include "atomicfile.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <poll.h>

/* Requêtes ISO (PGN 59904) demandant 60928 puis 126996 à tous (dst=255).
 * Format actisense-serial : ,prio,pgn,src,dst,bytes,b0,b1,... (src ignoré). */
static const char *ISO_REQUESTS[] = {
    ",6,59904,0,255,3,00,ee,00\n",   /* 60928  ISO Address Claim */
    ",6,59904,0,255,3,14,f0,01\n",   /* 126996 Product Information */
};

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Reload de la config sur SIGHUP : le handler ne fait que lever un drapeau, le
 * rechargement réel se fait dans la boucle, entre deux lignes. Immédiat dans le
 * mode principal (poll est interrompu) ; en --ais-json, à la ligne suivante
 * (fgets ne l'est pas, signal() posant SA_RESTART). */
static volatile sig_atomic_t g_reload = 0;
static void on_hup(int sig) { (void)sig; g_reload = 1; }

/* Recharge `path` dans une config temporaire ; ne remplace `*cfg` QUE si le
 * parsing réussit (sinon l'ancienne config reste active). Renvoie true si rechargé. */
static bool config_reload(config_t *cfg, const char *path)
{
    if (!path) {
        fprintf(stderr, "n2k-mux : SIGHUP ignoré (aucun fichier de config)\n");
        return false;
    }
    config_t tmp;
    config_init(&tmp);
    if (!config_load(&tmp, path)) {
        fprintf(stderr, "n2k-mux : reload échoué (%s : %s ligne %d) — "
                "ancienne config conservée\n", path, tmp.err, tmp.err_line);
        return false;
    }
    *cfg = tmp;
    fprintf(stderr, "n2k-mux : config rechargée (%s)\n", path);
    return true;
}

static void emit_iso_requests(int txfd, int tx_can, int src_addr)
{
    if (txfd < 0)
        return;
    if (tx_can) {
        /* socketcan : on écrit directement les trames N2K (PEAK et autres). */
        cansock_send_iso_request(txfd, src_addr, 60928);   /* ISO Address Claim */
        cansock_send_iso_request(txfd, src_addr, 126996);  /* Product Information */
        return;
    }
    for (size_t i = 0; i < sizeof ISO_REQUESTS / sizeof *ISO_REQUESTS; i++) {
        ssize_t n = write(txfd, ISO_REQUESTS[i], strlen(ISO_REQUESTS[i]));
        (void)n;   /* best-effort : pas de lecteur / FIFO pleine → on ignore */
    }
}

/* --- Lecture des lignes : module linereader ---------------------------------
 * La boucle doit rendre la main sur INACTIVITÉ pour tenir ses tâches
 * périodiques (ISO Request, publication des sources/stats). Or fgets et poll ne
 * se marient pas : poll ne voit pas les octets déjà avalés par le tampon
 * interne de la stdio, et un flux muet bloquerait dans fgets pour toujours. */
/* Période de réveil de la boucle quand le flux est muet : assez court pour que
 * les publications restent à l'heure, assez long pour ne rien coûter. */
#define DAEMON_POLL_MS 200

/* --- Throttle de la sortie 0183 (limite de débit par type de phrase) ---
 * Clé = (PGN, type) et NON le type seul. Deux PGN différents peuvent produire
 * le même type (127257 attitude et 130842 vitesses → XDR ; 130306 Apparent et
 * True → MWV) : avec une clé par type, le producteur programmé en premier
 * rafraîchissait le compteur à chaque tour et l'autre n'était pas « ralenti »
 * mais AFFAMÉ — zéro phrase émise. Constaté le 2026-11-16 avec XDR = 1000 :
 * 6 attitudes et 0 vitesse en six secondes. Chaque producteur a donc son
 * intervalle ; le débit total d'un type est celui de [rate] × nb de producteurs. */
#define THR_MAX 32
typedef struct {
    int      pgn;       /* PGN producteur */
    char     type[4];   /* type de phrase, ex. "GSV" */
    uint64_t last;      /* dernière émission (ms) */
} thr_entry_t;
typedef struct { thr_entry_t e[THR_MAX]; int n; } throttle_t;

/* Type d'une phrase "$ttTTT,..." → les 3 caractères suivant le talker (2). */
static void sentence_type(const char *s, char out[4])
{
    out[0] = '\0';
    if (s[0] != '$' && s[0] != '!')
        return;
    /* Champ d'adresse = jusqu'à la virgule, au checksum ou à la fin de ligne ;
     * le type est ses 3 derniers caractères. Borner sur '*' et CR/LF est
     * indispensable : sur une phrase sans aucun champ, la fin de chaîne donnait
     * un « type » fabriqué à partir du checksum, CR/LF compris. */
    const char *e = s + 1;
    while (*e && *e != ',' && *e != '*' && *e != '\r' && *e != '\n')
        e++;
    size_t addr = (size_t)(e - (s + 1));
    if (addr < 3)
        return;
    const char *t = s + 1 + addr - 3;
    out[0] = t[0]; out[1] = t[1]; out[2] = t[2]; out[3] = '\0';
}

/* Une émission est-elle due ? Si oui, avance l'échéance dans *last.
 * Deux précautions, sans lesquelles une source à 1 Hz perdait une phrase sur
 * quatre sous « GLL = 1000 », sa gigue faisant arriver des messages à 995 ms :
 *   - tolérance de 10 % de l'intervalle ;
 *   - *last avance d'un intervalle ENTIER quand la source tient la cadence : la
 *     tolérance ne se cumule pas, le débit moyen reste celui demandé. */
static bool thr_due(uint64_t *last, int iv_ms, uint64_t now)
{
    uint64_t iv = (uint64_t)iv_ms, tol = iv / 10, next = *last + iv;
    if (*last && now + tol < next)
        return false;
    *last = (*last && now < next + tol) ? next : now;
    return true;
}

/* Horodatage de dernière émission d'un (PGN, type), créé au besoin. */
static uint64_t *thr_last(throttle_t *t, int pgn, const char *type)
{
    for (int i = 0; i < t->n; i++)
        if (t->e[i].pgn == pgn && strcmp(t->e[i].type, type) == 0)
            return &t->e[i].last;
    if (t->n >= THR_MAX)
        return NULL;
    thr_entry_t *e = &t->e[t->n++];
    e->pgn = pgn;
    memcpy(e->type, type, sizeof e->type);
    e->last = 0;
    return &e->last;
}

/* Écrit les phrases produites pour UN message : liste blanche [sentence], puis
 * limiteur [rate]. Le limiteur se décide à la PREMIÈRE phrase de chaque type et
 * vaut pour toute la rafale : les pages GSV passent ensemble ou pas du tout
 * (sinon la pagination serait cassée), et un type paginé ne compte qu'une fois
 * pour l'intervalle et pour les statistiques (pages suivantes : octets seuls).
 * Retourne le nombre de phrases écrites. */
static int emit_burst(const map_out_t *out, int pgn, const config_t *cfg,
                      throttle_t *thr, stats_t *st, uint64_t now)
{
    struct { char ty[4]; bool pass; } seen[MAP_MAX_SENT];
    int n_seen = 0, wrote = 0;
    for (int i = 0; i < out->n; i++) {
        const nmea_t *t = &out->s[i];
        char ty[4];
        sentence_type(t->buf, ty);
        if (ty[0] && !config_sentence_ok(cfg, pgn, ty))
            continue;
        int k = 0;
        while (k < n_seen && strcmp(seen[k].ty, ty) != 0)
            k++;
        bool first = (k == n_seen);
        if (first) {
            int iv = ty[0] ? config_rate_ms(cfg, ty) : 0;
            uint64_t *last = iv > 0 ? thr_last(thr, pgn, ty) : NULL;
            seen[k].pass = !last || thr_due(last, iv, now);
            memcpy(seen[k].ty, ty, sizeof ty);
            n_seen++;
        }
        if (!seen[k].pass)
            continue;                    /* gate fermé : on jette */
        fwrite(t->buf, 1, t->len, stdout);
        wrote++;
        if (first && ty[0]) stats_observe_out(st, ty, t->len);
        else                stats_observe_out_bytes(st, t->len);
    }
    return wrote;
}

/* --- Liste des PERDANTS (pour le filtre N2K→N2K, n2k-filter) ----------------
 * Un (pgn, src) est « perdant » s'il est rejeté par PRIORITÉ (supplanté par une
 * source plus prioritaire vivante) ou HORS-RÈGLE (source nommée mais absente de
 * la règle de ce PGN). Le daemon publie cette liste ; n2k-filter jette ces trames
 * de can0 → vcan0 (fail-open : tout le reste passe). Les autres rejets
 * (NO_RULE, UNKNOWN_SRC, UNCONFIGURED) laissent passer (prudence). */
/* Le verdict est tenu par (pgn, src, DISCRIMINANT), mais n2k-filter ne voit
 * que (pgn, src) dans l'ID CAN : il ne sait pas lire la référence d'un 130306.
 * Un (pgn, src) n'est donc publié perdant que si TOUS ses discriminants récents
 * le sont. Avant, la clé ignorait le discriminant : une source gagnante pour
 * « Apparent » mais perdante pour « True » faisait basculer l'entrée à chaque
 * message, et n2k-filter jetait par intermittence ses trames GAGNANTES. */
#define DROP_MAX         256
#define DROP_TIMEOUT_MS  8000u   /* entrée oubliée si non rafraîchie (> failover) */
#define DROP_WRITE_MS     100u   /* écart minimal entre deux écritures */
typedef struct {
    int      pgn, src;
    char     disc[CFG_DISC_LEN];
    bool     loser;              /* dernier verdict pour ce discriminant */
    uint64_t last;
} drop_entry_t;
typedef struct { drop_entry_t e[DROP_MAX]; int n; } dropset_t;

/* Retourne true si la liste publiée a pu changer : il faut alors l'écrire sans
 * attendre la période, sinon n2k-filter jetait encore pendant plusieurs
 * secondes les trames de la source de secours devenue gagnante. */
static bool dropset_update(dropset_t *ds, int pgn, int src, const char *disc,
                           arb_result_t r, uint64_t now)
{
    bool loser = (r == ARB_REJECT_PRIORITY || r == ARB_REJECT_NOT_IN_RULE);
    drop_entry_t *e = NULL, *oldest = NULL;
    for (int i = 0; i < ds->n; i++) {
        drop_entry_t *x = &ds->e[i];
        if (x->pgn == pgn && x->src == src && strcmp(x->disc, disc) == 0) { e = x; break; }
        if (!oldest || x->last < oldest->last) oldest = x;
    }
    bool changed = !e || e->loser != loser;
    if (!e) {
        /* Verdict « passe » : utile seulement si le PGN a des discriminants,
         * dont un autre peut perdre. Mémorisé même si aucun n'a encore perdu,
         * sinon la source gagnante serait publiée perdante au premier rejet. */
        if (!loser && !disc[0])
            return false;
        /* Table pleine : on évince la plus ancienne. Perdre un verdict
         * « passe » pourrait faire jeter une source gagnante ; perdre un
         * verdict ancien est sans conséquence (il aurait expiré). */
        e = (ds->n < DROP_MAX) ? &ds->e[ds->n++] : oldest;
        e->pgn = pgn;
        e->src = src;
        snprintf(e->disc, sizeof e->disc, "%s", disc);
    }
    e->loser = loser;
    e->last  = now;
    return changed;
}

/* Purge les entrées périmées puis écrit la liste (atomique tmp+rename). */
static int dropset_write(dropset_t *ds, const char *path, uint64_t now,
                         const config_t *cfg)
{
    int k = 0;
    for (int i = 0; i < ds->n; i++)
        if (now - ds->e[i].last <= DROP_TIMEOUT_MS) ds->e[k++] = ds->e[i];
    ds->n = k;

    /* au plus DROP_MAX + 3 × CFG_MAX_IGNORE lignes de 24 octets au plus */
    char buf[(DROP_MAX + 3 * CFG_MAX_IGNORE) * 24 + 256];
    int n = snprintf(buf, sizeof buf,
                     "# n2k-mux : trames N2K à jeter (n2k-filter, ydraw-bridge) — perdants\n"
                     "# (pgn src), PGN coupés (pgn -1) et sources ignorées (-1 src)\n");
    /* [ignore] vaut pour le N2K comme pour le 0183. Publié depuis la CONFIG, et
     * non d'après les messages vus : la coupure est immédiate et vaut aussi pour
     * les PGN que le daemon ne reçoit pas décodés. Avant, une source ignorée
     * n'étant pas « perdante », ses trames passaient sur vcan0 et le 2700. */
    for (int i = 0; i < cfg->n_ignore_src; i++)
        n += snprintf(buf + n, sizeof buf - (size_t)n, "-1 %d\n", cfg->ignore_src[i]);
    for (int i = 0; i < cfg->n_ignore_pgn; i++)
        n += snprintf(buf + n, sizeof buf - (size_t)n, "%d -1\n", cfg->ignore_pgn[i]);
    /* PGN désactivés en sortie N2K ([output] no_n2k), toutes sources. */
    for (int i = 0; i < cfg->n_no_n2k; i++)
        n += snprintf(buf + n, sizeof buf - (size_t)n, "%d -1\n", cfg->no_n2k_pgn[i]);
    for (int i = 0; i < ds->n; i++) {
        bool first = true, all_lose = true;
        for (int j = 0; j < ds->n; j++) {
            if (ds->e[j].pgn != ds->e[i].pgn || ds->e[j].src != ds->e[i].src)
                continue;
            if (j < i) { first = false; break; }   /* (pgn, src) déjà traité */
            if (!ds->e[j].loser) all_lose = false;
        }
        if (first && all_lose)
            n += snprintf(buf + n, sizeof buf - (size_t)n, "%d %d\n", ds->e[i].pgn, ds->e[i].src);
    }
    return file_replace(path, buf, (size_t)n);
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage : %s [config.ini] [--tx CHEMIN | --tx-can IFACE] [--src-addr N]\n"
        "        [--tx-interval SEC] [--ais-json] [-v]\n"
        "  config.ini       sources nommées, priorités, exclusions\n"
        "  --tx CHEMIN      émet des ISO Request sur CHEMIN (FIFO vers actisense-serial)\n"
        "  --tx-can IFACE   émet des ISO Request en socketcan sur IFACE (ex. can0)\n"
        "  --src-addr N     adresse source des ISO Request socketcan (défaut 0)\n"
        "  --tx-interval N  période d'émission en secondes (défaut 30)\n"
        "  --ais-json       mode filtre AIS : JSON->JSON dédupliqué par MMSI,\n"
        "                   à brancher devant n2kd (cf. fusion des sources AIS)\n"
        "  --sources CHEMIN publie les sources vues en JSON (pour la GUI)\n"
        "  --sources-interval N  période de publication en secondes (défaut 5)\n"
        "  --stats CHEMIN   publie le débit/PGN et la charge de bus estimée en JSON\n"
        "  --stats-interval N    période de publication des stats (défaut 5)\n"
        "  --losers CHEMIN  publie les trames N2K à jeter : perdants, PGN coupés, sources\n"
        "                   ignorées (pour n2k-filter et ydraw-bridge --drop)\n"
        "  --busmap CHEMIN  publie la carte (pgn/disc)->sources en JSON (pour l'UI web)\n"
        "  --no-0183        n'émet aucune phrase NMEA 0183 (arbitrage seul)\n"
        "  -v, --verbose    journalise les décisions + un résumé stats sur stderr\n",
        prog);
}

/*
 * Mode --ais-json : lit le JSON de l'analyzer, ne réémet que la ligne d'en-tête
 * et les messages AIS de la source RETENUE par MMSI (fusion em-trak > DataHub).
 * Le reste est filtré. Sortie destinée au stdin de n2kd (qui encode le VDM).
 */
/* DataHub : les AtoN virtuels (PGN 129041, ex. signalements de cétacés) portent
 * "AIS Transceiver information" = 4 ("Own information not broadcast"). n2kd
 * traduit alors le message en !AIVDO (donnée du vaisseau PROPRE), que qtVlm
 * n'affiche PAS comme cible AIS. On force la valeur à 0 (réception channel A)
 * → n2kd émet !AIVDM et l'AtoN s'affiche avec son titre complet (nom + Name
 * Extension), exactement comme le 0183 émis en direct par le DataHub.
 * n2kd encode déjà l'extension correctement ; seul ce champ bloquait l'affichage.
 * Patch en place, même longueur (un seul chiffre réécrit). Valeurs 2/3/4 =
 * "own information" → VDO ; on les ramène toutes à 0 (channel A, VDM). */
static void aton_force_vdm(char *line)
{
    char *f = strstr(line, "\"AIS Transceiver information\"");
    if (!f) return;
    char *v = strstr(f, "\"value\":");
    if (!v) return;
    v += 8;                                       /* longueur de "value": */
    while (*v == ' ') v++;
    if (*v == '2' || *v == '3' || *v == '4') *v = '0';
}

/* L'AIS 6-bit n'a QUE des majuscules : n2kd remplace les minuscules par des
 * espaces (« Grand dauphin Whale » → « G             W     »). On met le nom de
 * l'AtoN en MAJUSCULES avant n2kd pour qu'il reste lisible (les majuscules
 * conviennent à l'usage). En place, même longueur ; seul a-z → A-Z. */
static void aton_upcase_name(char *line)
{
    char *f = strstr(line, "\"AtoN Name\":\"");
    if (!f) return;
    for (char *p = f + 13; *p && *p != '"'; p++)  /* 13 = longueur de "AtoN Name":" */
        if (*p >= 'a' && *p <= 'z') *p -= 32;
}

static int run_ais_json(config_t *cfg, const char *cfg_path, int verbose)
{
    registry_t reg;
    registry_init(&reg);
    aisdedup_t dd;
    aisdedup_init(&dd, cfg, &reg);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, on_hup);

    char line[8192];
    unsigned long n_ais = 0, n_fwd = 0;

    while (fgets(line, sizeof line, stdin)) {
        uint64_t now = now_ms();

        if (g_reload) {
            g_reload = 0;
            if (config_reload(cfg, cfg_path))
                aisdedup_init(&dd, cfg, &reg);   /* repart sur les nouvelles règles */
        }
        jsonl_msg_t m;
        if (!jsonl_parse(line, &m))
            continue;
        registry_observe(&reg, &m);   /* capte les identités (60928/126996) */
        if (m.has_src)
            aisdedup_heard(&dd, m.src, now);   /* récepteur vivant, tous PGN */

        if (m.is_header) {            /* n2kd exige l'en-tête analyzer */
            fputs(line, stdout);
            if (fflush(stdout) != 0) break;
            continue;
        }
        if (!m.has_pgn || !aisdedup_is_ais(m.pgn))
            continue;                 /* non-AIS : filtré (n2k-mux gère le reste) */
        if (!config_emit_0183(cfg, m.pgn))
            continue;                 /* AIS de ce PGN coupé en 0183 ([output] no_0183) */

        n_ais++;
        uint32_t mmsi = 0;
        const char *s; double v;
        if (jsonl_get_str(&m, "User ID", &s))      mmsi = (uint32_t)strtoul(s, NULL, 10);
        else if (jsonl_get_num(&m, "User ID", &v) && v >= 0 && v <= UINT32_MAX) mmsi = (uint32_t)v;
        int src = m.has_src ? m.src : -1;

        bool fwd = (mmsi == 0 || src < 0)
                 ? true                /* indéterminé : on laisse passer */
                 : aisdedup_accept(&dd, m.pgn, mmsi, src, now);

        if (verbose && mmsi)
            fprintf(stderr, "AIS mmsi=%u src=%d pgn=%d %s\n",
                    mmsi, src, m.pgn, fwd ? "FWD" : "drop");

        if (fwd) {
            if (m.pgn == 129041) {                      /* AtoN : cf. fonctions ci-dessus */
                aton_force_vdm(line);                   /* !AIVDO → !AIVDM (cible affichée) */
                aton_upcase_name(line);                 /* minuscules → MAJUSCULES (lisible) */
            }
            fputs(line, stdout);
            if (fflush(stdout) != 0) break;
            n_fwd++;
        }
    }

    fprintf(stderr, "n2k-mux --ais-json : %lu messages AIS, %lu transmis.\n", n_ais, n_fwd);
    return 0;
}

int main(int argc, char **argv)
{
    const char *cfg_path = NULL;
    const char *tx_path  = NULL;
    const char *tx_can_if = NULL;   /* --tx-can : ISO Request en socketcan */
    unsigned    tx_src_addr = 0;    /* --src-addr : adresse source des ISO Request */
    int         tx_can = 0;         /* mode TX retenu : 1 = socketcan, 0 = FIFO texte */
    const char *sources_path = NULL;
    const char *stats_path = NULL;
    const char *losers_path = NULL;   /* --losers : liste des perdants pour n2k-filter */
    const char *busmap_path = NULL;   /* --busmap : carte (pgn/disc)→sources pour l'UI */
    unsigned    tx_interval = 30;
    unsigned    sources_interval = 5;
    unsigned    stats_interval = 5;
    int         verbose = 0;
    int         ais_json = 0;
    int         gen_0183 = 1;    /* 0 avec --no-0183 : arbitrage sans sortie 0183 */

    /* Options à valeur : chemin, ou nombre (une valeur nulle rend le défaut). */
    struct { const char *opt; const char **dst; } SOPT[] = {
        { "--sources", &sources_path }, { "--stats", &stats_path },
        { "--losers", &losers_path },   { "--busmap", &busmap_path },
        { "--tx", &tx_path },           { "--tx-can", &tx_can_if },
    };
    struct { const char *opt; unsigned *dst, dflt; } NOPT[] = {
        { "--sources-interval", &sources_interval, 5 },
        { "--stats-interval", &stats_interval, 5 },
        { "--tx-interval", &tx_interval, 30 },
        { "--src-addr", &tx_src_addr, 0 },
    };
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        bool done = false;
        for (size_t k = 0; !done && i + 1 < argc && k < sizeof SOPT / sizeof *SOPT; k++)
            if ((done = strcmp(a, SOPT[k].opt) == 0))
                *SOPT[k].dst = argv[++i];
        for (size_t k = 0; !done && i + 1 < argc && k < sizeof NOPT / sizeof *NOPT; k++)
            if ((done = strcmp(a, NOPT[k].opt) == 0)) {
                *NOPT[k].dst = (unsigned)strtoul(argv[++i], NULL, 10);
                if (*NOPT[k].dst == 0) *NOPT[k].dst = NOPT[k].dflt;
            }
        if (done)
            continue;
        if (strcmp(a, "--ais-json") == 0) {
            ais_json = 1;
        } else if (strcmp(a, "--no-0183") == 0) {
            gen_0183 = 0;
        } else if (strcmp(a, "-v") == 0 || strcmp(a, "--verbose") == 0) {
            verbose = 1;
        } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (a[0] != '-') {
            cfg_path = a;
        } else {
            fprintf(stderr, "option inconnue : %s\n", a);
            usage(argv[0]);
            return 2;
        }
    }

    config_t cfg;
    config_init(&cfg);
    if (cfg_path) {
        if (!config_load(&cfg, cfg_path)) {
            fprintf(stderr, "config : %s (ligne %d)\n", cfg.err, cfg.err_line);
            return 1;
        }
    } else {
        fprintf(stderr, "n2k-mux : aucune config fournie — aucune règle, sortie vide.\n");
    }

    if (ais_json)
        return run_ais_json(&cfg, cfg_path, verbose);

    registry_t reg;
    registry_init(&reg);
    arbiter_t arb;
    arbiter_init(&arb, &cfg, &reg);
    mapper_t mp;
    mapper_init(&mp, cfg.talker);
    throttle_t thr = {0};   /* limite de débit 0183 par type ([rate]) */
    stats_t st;
    stats_init(&st, now_ms());   /* trafic N2K / charge de bus estimée */

    /* kplex peut fermer le tube : on gère l'erreur d'écriture nous-mêmes. */
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, on_hup);   /* reload config à chaud */

    /* Canal d'émission optionnel. O_RDWR sur un FIFO : pas d'interblocage de
     * rendez-vous, pas de blocage si aucun lecteur, écriture bufferisée. */
    int txfd = -1;
    uint64_t last_tx = 0;
    uint64_t last_sources = 0;
    dropset_t drop = {0};   /* perdants de l'arbitrage (publiés pour n2k-filter) */
    bool     drop_dirty = losers_path != NULL;   /* à (ré)écrire ; dès le départ : [ignore] */
    uint64_t last_drop = 0;
    static busmap_t bm;     /* carte (pgn/disc)→sources pour l'UI (statique : ~64 Ko) */
    uint64_t last_stats = now_ms();
    if (tx_can_if) {
        /* TX socketcan : ISO Request écrites en can_frame sur l'interface CAN. */
        txfd = cansock_open(tx_can_if);
        if (txfd >= 0) {
            tx_can = 1;
            emit_iso_requests(txfd, tx_can, (int)tx_src_addr);   /* requête initiale */
            last_tx = now_ms();
        }
    } else if (tx_path) {
        txfd = open(tx_path, O_RDWR | O_NONBLOCK);
        if (txfd < 0)
            fprintf(stderr, "n2k-mux : --tx %s : %s\n", tx_path, strerror(errno));
        else {
            emit_iso_requests(txfd, tx_can, (int)tx_src_addr);   /* requête initiale */
            last_tx = now_ms();
        }
    }

    unsigned long n_lines = 0, n_accept = 0, n_sent = 0;
    bool unflushed = false;   /* phrases écrites mais pas encore vidées */
    static linereader_t lr;   /* 64 Ko : statique, pas sur la pile */

    /* Boucle pilotée par poll et NON par l'arrivée des lignes : les tâches
     * périodiques (ISO Request, publication des sources/stats/perdants) doivent
     * tourner même si le flux amont se tait sans mourir. Avec l'ancien
     * `while (fgets(...))`, un bus muet gelait toutes les publications : les
     * fichiers JSON gardaient indéfiniment les derniers débits non nuls et
     * l'interface web montrait une chaîne vivante alors que plus rien
     * n'arrivait. poll rend aussi SIGHUP immédiat (poll n'est pas redémarré). */
    for (;;) {
        uint64_t now = now_ms();

        /* Charge MESURÉE : le socket TX socketcan reçoit aussi tout le bus ;
         * on draine les trames en attente (DLC exact) à chaque tour. */
        if (tx_can) {
            int dlc;
            while (cansock_recv_dlc(txfd, &dlc))
                stats_observe_frame(&st, dlc);
        }

        if (g_reload) {
            g_reload = 0;
            if (config_reload(&cfg, cfg_path)) {
                /* ré-init des modules dépendants ; reg/thr/st = état runtime conservé */
                arbiter_init(&arb, &cfg, &reg);
                mapper_init(&mp, cfg.talker);
                drop_dirty = losers_path != NULL;    /* no_n2k, [ignore] ont pu changer */
            }
        }

        /* émission périodique des ISO Request (best-effort) */
        if (txfd >= 0 && now - last_tx >= (uint64_t)tx_interval * 1000u) {
            emit_iso_requests(txfd, tx_can, (int)tx_src_addr);
            last_tx = now;
        }

        /* publication périodique des sources vues (pour la GUI) */
        if ((sources_path || losers_path || busmap_path) &&
            now - last_sources >= (uint64_t)sources_interval * 1000u) {
            reg.now = now;
            if (sources_path) sources_write(&reg, sources_path);
            if (losers_path)  drop_dirty = true;     /* purge des entrées périmées */
            if (busmap_path)  busmap_write(&bm, busmap_path, now);
            last_sources = now;
        }

        /* perdants : dès qu'un verdict change (au plus toutes les DROP_WRITE_MS,
         * un démarrage en produisant une rafale), et à chaque période */
        if (drop_dirty && now - last_drop >= DROP_WRITE_MS) {
            dropset_write(&drop, losers_path, now, &cfg);
            drop_dirty = false;
            last_drop = now;
        }

        /* statistiques de trafic / charge de bus estimée */
        if ((stats_path || verbose) && now - last_stats >= (uint64_t)stats_interval * 1000u) {
            if (verbose) {
                double mps, fps, load, osps, obps, oload;
                stats_summary(&st, now, &mps, &fps, &load);
                stats_summary_out(&st, now, &osps, &obps, &oload);
                fprintf(stderr, "n2k-mux stats : N2K %.1f msg/s ~%.1f trames/s charge ~%.1f%% | "
                        "0183 %.1f phr/s %.0f o/s charge ~%.1f%%\n",
                        mps, fps, load, osps, obps, oload);
            }
            if (stats_path) stats_write(&st, stats_path, now);
            else            stats_reset(&st, now);
            last_stats = now;
        }

        /* Une ligne complète en attente ? Sinon on dort au plus DAEMON_POLL_MS
         * et on refait un tour, tâches périodiques comprises. */
        char *line = lr_line(&lr);
        if (!line) {
            /* Plus de ligne complète en attente : on vide la sortie AVANT de
             * dormir. Une rafale de lignes part ainsi en un seul write() au lieu
             * d'un par message (moins d'appels système, moins de réveils de
             * kplex), sans retard : rien n'attend pendant qu'on dort. */
            if (unflushed && fflush(stdout) != 0) {
                fprintf(stderr, "n2k-mux : sortie fermée (%s)\n", strerror(errno));
                break;
            }
            unflushed = false;
            if (lr.eof)
                break;
            struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
            int pr = poll(&pfd, 1, DAEMON_POLL_MS);
            if (pr > 0)
                lr_fill(&lr, STDIN_FILENO);
            continue;
        }

        jsonl_msg_t m;
        if (jsonl_parse(line, &m)) {
            n_lines++;
            reg.now = now;
            registry_observe(&reg, &m);
            if (m.has_pgn)
                stats_observe(&st, m.pgn, now);   /* tout le trafic vu (avant filtres) */

            arb_decision_t d = arbiter_decide(&arb, &m, now);
            if (d.result == ARB_ACCEPT) n_accept++;
            if (losers_path && m.has_pgn && m.has_src)
                drop_dirty |= dropset_update(&drop, m.pgn, m.src, d.discriminant, d.result, now);
            if (busmap_path)
                busmap_observe(&bm, &m, &d, now);

            if (verbose && m.has_pgn)
                fprintf(stderr, "src=%-3d pgn=%-6d %-18s %s%s\n",
                        m.has_src ? m.src : -1, m.pgn, arb_result_str(d.result),
                        d.source_name ? d.source_name : "",
                        d.discriminant[0] ? d.discriminant : "");

            map_out_t out;
            if (gen_0183 && config_emit_0183(&cfg, m.pgn)) {
                /* talker de ce PGN : deux lettres, sources de 3 octets au moins
                 * (config ou littéral "II") — sans snprintf à chaque message */
                memcpy(mp.talker, config_talker(&cfg, m.pgn), sizeof mp.talker);
                mp.talker[sizeof mp.talker - 1] = '\0';
                if (mapper_map(&mp, &m, &d, now, &out) > 0) {
                    int wrote = emit_burst(&out, m.pgn, &cfg, &thr, &st, now);
                    n_sent += (unsigned long)wrote;
                    unflushed |= wrote > 0;
                }
            }
        }
    }

    if (sources_path)
        sources_write(&reg, sources_path);   /* dernière publication à l'arrêt */
    if (losers_path)
        dropset_write(&drop, losers_path, now_ms(), &cfg);
    if (busmap_path)
        busmap_write(&bm, busmap_path, now_ms());
    if (stats_path)
        stats_write(&st, stats_path, now_ms());   /* dernière fenêtre à l'arrêt */
    if (txfd >= 0) close(txfd);
    fprintf(stderr, "n2k-mux : %lu lignes, %lu retenues, %lu phrases émises.\n",
            n_lines, n_accept, n_sent);
    return 0;
}
