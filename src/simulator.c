/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * simulator.c — n2k-sim : générateur de flux NMEA 2000 simulé (JSON-lines).
 *
 * Émet sur stdout le JSON façon `analyzer -json -nv` de canboat (un objet par
 * ligne) pour TOUS les PGN que n2k-mux comprend, plus les PGN d'identité
 * (60928 ISO Address Claim + 126996 Product Information) nécessaires pour que
 * l'arbitrage résolve src→identité→nom. Permet de tester toute la chaîne sans
 * matériel ni bus réel :
 *
 *   ./n2k-sim | ./n2k-mux n2k-sim.ini -v            (instruments → phrases 0183)
 *   ./n2k-sim | ./n2k-mux --ais-json n2k-sim.ini    (AIS → dédup par MMSI)
 *   ./n2k-sim --once | ./n2k-mux n2k-sim.ini        (un de chaque PGN, puis fin)
 *
 * Les valeurs varient dans le temps (sinusoïdes) pour un flux « vivant ». Les
 * sources simulées correspondent à n2k-sim.ini (mêmes Model Serial Code). Pas
 * de dépendance au reste du projet : un seul fichier, sortie texte.
 *
 * Usage : n2k-sim [--once] [--duration SEC] [--no-ais] [--tick MS]
 *                  [--control FICHIER]
 *
 * --control : pilotage À CHAUD par un petit fichier « clé = valeur », relu dès
 * que sa date de modification change (c'est ce que l'interface web écrit) :
 *
 *     enabled = 1        ; 0 = le simulateur n'émet RIEN (chaîne silencieuse)
 *     hdg     = 45       ; cap vrai, degrés          (auto = sinusoïde)
 *     stw     = 6.2      ; vitesse SURFACE, NŒUDS
 *     set     = 120      ; direction du courant (VERS laquelle il porte), degrés
 *     drift   = 1.0      ; vitesse du courant, NŒUDS
 *     twd     = 225      ; direction du vent VRAI (D'OÙ il vient), degrés
 *     tws     = 15       ; vitesse du vent VRAI, NŒUDS
 *
 * Toute clé absente ou à « auto » garde le comportement automatique.
 *
 * SIX entrées, et tout le reste en DÉCOULE :
 *   - route et vitesse fond (COG, SOG) = vecteur surface + vecteur courant ;
 *   - angle du vent vrai à l'étrave (TWA) = TWD − HDG ;
 *   - vent apparent (AWA, AWS) = vent vrai − vecteur bateau sur le fond ;
 *   - vent vrai référencé eau = vent vrai − courant, ramené à l'étrave ;
 *   - taux de giration = dérivée du CAP (nul si le cap est imposé) ;
 *   - la position s'intègre le long du COG ainsi obtenu.
 *
 * L'état déduit est publié en clair avec --state (même format), ce que
 * l'interface web affiche à côté des réglages.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <stdint.h>
#include <stdarg.h>
#include <limits.h>
#include <fcntl.h>
#include <errno.h>

#include "polar.h"
#include "atomicfile.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Adresses N2K simulées (doivent rester cohérentes avec n2k-sim.ini). */
#define SCX_SRC    4
#define VER_SRC    2
#define MAD_SRC    5
#define DSTBB_SRC 20
#define DSTTB_SRC 21
#define AIS_SRC   30
#define DH_SRC    31

static volatile sig_atomic_t g_stop = 0;
static void on_int(int s) { (void)s; g_stop = 1; }

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Horodatage ISO-ish pour le champ "timestamp" (cosmétique : le mapper lit les
 * champs Date/Time, pas celui-ci). */
static void ts_now(char *buf, size_t n)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tmv;
    gmtime_r(&ts.tv_sec, &tmv);
    /* bornage (modulo) : rassure -Wformat-truncation, sans effet pratique */
    snprintf(buf, n, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
             (tmv.tm_year + 1900) % 10000, (tmv.tm_mon + 1) % 100, tmv.tm_mday % 100,
             tmv.tm_hour % 100, tmv.tm_min % 100, tmv.tm_sec % 100,
             (int)(ts.tv_nsec / 1000000) % 1000);
}


/* --- État bateau cohérent ---------------------------------------------------
 * Position, route (COG) et cap (HDG) doivent être cohérents, sinon qtVlm dessine
 * le bateau « à reculons » (cap opposé au déplacement GPS). On intègre donc la
 * position VERS L'AVANT le long du COG, avec un cap ≈ COG (+ petite dérive). */
static struct {
    double lat, lon;   /* position courante (degrés) */
    double cog;        /* route fond (deg), CALCULÉE */
    double sog;        /* vitesse fond (m/s), CALCULÉE */
    double stw;        /* vitesse surface (m/s), ENTRÉE */
    double hdg;        /* cap vrai (deg), ENTRÉE */
    double rot;        /* taux de giration (deg/s) = dHDG/dt */
    double set;        /* direction du courant, vers laquelle il porte (deg) */
    double drift;      /* vitesse du courant (m/s) */
    double twd;        /* direction du vent VRAI, d'où il vient (deg) */
    double tws;        /* vitesse du vent vrai (m/s) */
    double twa;        /* angle du vent vrai / étrave (deg), = twd − hdg */
    double awa;        /* angle du vent apparent / étrave (deg) */
    double aws;        /* vitesse du vent apparent (m/s) */
    double twa_w;      /* vent vrai RÉFÉRENCÉ EAU : angle / étrave (deg) */
    double tws_w;      /* vent vrai référencé eau : vitesse (m/s) */
    double tws_base;   /* vent vrai de base, avant l'aléa (m/s) */
    double twd_base;   /* direction de base, avant l'aléa (deg) */
    int    stw_from_polar;  /* 1 si la vitesse surface vient de la polaire */
    double last_t;     /* horodatage du dernier pas (s) */
    int    init;
} boat;

/* --- Pilotage à chaud (--control, écrit par l'interface web) ---------------
 * Valeurs NAN = « auto » : le générateur sinusoïdal reprend la main. Les
 * vitesses sont en NŒUDS dans le fichier (unité de l'utilisateur) et converties
 * en m/s ici, comme le reste du simulateur. */
#define KN_TO_MS 0.514444

/* Point de départ du bateau simulé : 46°07'N 1°15'W, choisi pour que les
 * cibles AIS RÉELLES relayées par n2k-mux-sim-run soient à portée. */
#define SIM_LAT0 (46.0 + 7.0 / 60.0)
#define SIM_LON0 (-(1.0 + 15.0 / 60.0))

/* Scénarios d'homme à la mer (clé « mob » du fichier de pilotage) ; détaillés
 * plus bas, à mob_update(). */
#define MOB_BUTTON 1   /* bouton MOB de la table à cartes */
#define MOB_AIS    2   /* balise AIS-MOB de l'équipage qui se déclenche */

typedef struct {
    int    enabled;
    int    mob;                         /* 0 = aucun, 1 = bouton du bord, 2 = balise AIS */
    double hdg, stw, set, drift;        /* bateau et courant */
    double twd, tws;                    /* vent VRAI (TWA/AWA/AWS en découlent) */
    /* vent aléatoire (cf. wseq_t) */
    int    wind_random;                 /* 1 = aléa appliqué autour de twd/tws */
    double tws_var;                     /* amplitude TOTALE de la force, en % */
    double twd_var;                     /* amplitude TOTALE de la direction, en ° */
    double wind_period;                 /* durée typique d'une séquence, minutes */
    unsigned long seed;                 /* 0 = graine tirée de l'horloge */
    /* polaire */
    int    stw_polar;                   /* 1 = stw calculée par la polaire */
    char   polar[512];                  /* chemin complet du .pol/.csv */
    /* Centres des entrées en « auto » : « twd = auto 300 » fait varier le vent
     * AUTOUR de 300°. C'est la dernière valeur réglée, que l'interface écrit à
     * côté du mot auto pour qu'elle survive à un redémarrage. NAN = aucun. */
    double c_hdg, c_stw, c_set, c_drift, c_twd, c_tws;
} simctl_t;

/* Valeurs par défaut de l'aléa : 10 % de force (plage 0-20 %), 20° de direction, séquences
 * d'environ 10 minutes, comme on l'observe sur l'eau. */
#define CTL_INIT { 1, 0, NAN, NAN, NAN, NAN, NAN, NAN, 0, 10.0, 20.0, 10.0, 0, 0, "", \
                   NAN, NAN, NAN, NAN, NAN, NAN }

/* Base du vent quand l'aléa est actif et twd/tws laissés à « auto ». */
#define WIND_BASE_TWD   225.0
#define WIND_BASE_TWS_KN 15.0

static simctl_t g_ctl = CTL_INIT;
static const char *g_ctl_path = NULL;
static const char *g_state_path = NULL;

/* Lit « clé = valeur » ; « auto » ou clé absente → NAN. Tolérant : une ligne
 * incomprise est ignorée, un fichier illisible laisse l'état inchangé. */
static void ctl_load(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    simctl_t c = CTL_INIT;
    char line[640];
    while (fgets(line, sizeof line, f)) {
        for (char *p = line; *p; p++)
            if (*p == ';' || *p == '#') { *p = '\0'; break; }
        /* clé = valeur, la valeur allant jusqu'au bout de la ligne : un chemin
         * de polaire peut contenir des espaces (« Oceanis 46.csv »). */
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        char key[32] = "", val[600] = "";
        if (sscanf(line, " %31[A-Za-z_]", key) != 1)
            continue;
        {
            char *b = eq + 1, *e = b + strlen(b);
            while (*b == ' ' || *b == '\t') b++;
            while (e > b && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
                e--;
            snprintf(val, sizeof val, "%.*s", (int)(e - b), b);
        }
        if (!val[0])
            continue;
        for (char *p = key; *p; p++)
            if (*p >= 'A' && *p <= 'Z') *p += 32;
        /* « auto » ou « auto N » : valeur automatique, centrée sur N si donné */
        double v, vc = NAN;
        if (strncasecmp(val, "auto", 4) == 0) {
            v = NAN;
            char *end = NULL;
            double cv = strtod(val + 4, &end);
            if (end && end != val + 4 && isfinite(cv))
                vc = cv;
        } else {
            v = atof(val);
            if (!isfinite(v))        /* « inf » : vaut auto, comme « nan » */
                v = NAN;
        }
        /* les six entrées : valeur (NAN = auto) et centre de l'auto ; vitesses
         * en nœuds dans le fichier, en m/s ici */
        static const char *const IN[] = { "hdg", "stw", "set", "drift", "twd", "tws" };
        double *in[] = { &c.hdg, &c.stw, &c.set, &c.drift, &c.twd, &c.tws };
        double *ce[] = { &c.c_hdg, &c.c_stw, &c.c_set, &c.c_drift, &c.c_twd, &c.c_tws };
        int k = 0;
        while (k < 6 && strcmp(key, IN[k]) != 0)
            k++;
        if (k < 6) {
            double u = (k & 1) ? KN_TO_MS : 1.0;   /* stw, drift, tws */
            *in[k] = v * u;
            *ce[k] = vc * u;
        }
        else if (strcmp(key, "enabled") == 0)
            c.enabled = (strcmp(val, "0") && strcmp(val, "false") &&
                         strcmp(val, "off") && strcmp(val, "no"));
        else if (strcmp(key, "mob") == 0)
            c.mob = isnan(v) ? 0 : (v < 0 ? 0 : (v > MOB_AIS ? MOB_AIS : (int)v));
        else if (strcmp(key, "wind_random") == 0) c.wind_random = !isnan(v) && v != 0;
        else if (strcmp(key, "tws_var") == 0 && !isnan(v))     /* 0 à 20 % */
            c.tws_var = v < 0 ? 0 : (v > 20 ? 20 : v);
        else if (strcmp(key, "twd_var") == 0 && !isnan(v))     c.twd_var = v < 0 ? 0 : v;
        else if (strcmp(key, "wind_period") == 0 && !isnan(v)) c.wind_period = v < 0.5 ? 0.5 : v;
        else if (strcmp(key, "seed") == 0 && !isnan(v))        c.seed = (unsigned long)v;
        else if (strcmp(key, "stw_polar") == 0) c.stw_polar = !isnan(v) && v != 0;
        else if (strcmp(key, "polar") == 0 && strcmp(val, "auto") != 0
                 && strlen(val) < sizeof c.polar)       /* tronqué = autre fichier : refusé */
            memcpy(c.polar, val, strlen(val) + 1);
    }
    fclose(f);
    g_ctl = c;
}

/* Relit le fichier de contrôle si sa date ou sa taille a changé, au plus une
 * fois par tour de boucle. Retourne 1 si l'état a été rechargé. */
static int ctl_refresh(void)
{
    /* inode + date à la nanoseconde + taille. La date à la seconde ne suffisait
     * PAS : deux réglages de même longueur écrits dans la même seconde (curseur
     * déplacé vite, « hdg = 45.00 » puis « hdg = 46.00 ») passaient inaperçus.
     * L'interface écrit par rename, donc chaque version a un nouvel inode. */
    static ino_t last_ino; static struct timespec last_mt; static long last_sz = -1;
    if (!g_ctl_path)
        return 0;
    struct stat sb;
    if (stat(g_ctl_path, &sb) != 0)
        return 0;
    if (sb.st_ino == last_ino && sb.st_mtim.tv_sec == last_mt.tv_sec &&
        sb.st_mtim.tv_nsec == last_mt.tv_nsec && (long)sb.st_size == last_sz)
        return 0;
    last_ino = sb.st_ino;
    last_mt  = sb.st_mtim;
    last_sz  = (long)sb.st_size;
    ctl_load(g_ctl_path);
    return 1;
}

/* --- Hasard reproductible ----------------------------------------------------
 * splitmix64 : minuscule, sans état global caché, et surtout REPRODUCTIBLE avec
 * une graine donnée (seed), ce qui permet de tester l'aléa. */
static uint64_t g_rng;
static int      g_rng_seeded;

static double splitmix01(uint64_t *s)
{
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    return (double)(z >> 11) / 9007199254740992.0;   /* [0, 1) */
}

static double rnd01(void) { return splitmix01(&g_rng); }

static double rnd_between(double a, double b) { return a + (b - a) * rnd01(); }

/* --- Vent aléatoire par SÉQUENCES --------------------------------------------
 * Sur l'eau, le vent tient un régime puis bascule vers un autre, par séquences
 * d'une dizaine de minutes. Chaque séquence tire au hasard :
 *   - sa cible, uniformément dans l'amplitude TOTALE (±amplitude/2) ;
 *   - sa durée, entre 0,5 et 1,5 fois la période ;
 *   - la vitesse de sa transition : la bascule occupe entre 15 % et 85 % de la
 *     séquence, puis le vent tient la cible jusqu'à la séquence suivante.
 * La transition est adoucie en cosinus : ni à-coup au départ ni à l'arrivée.
 * Force et direction ont chacune leur propre suite de séquences, indépendante. */
typedef struct {
    double from, to;   /* décalage au début et à la fin de la transition */
    double t0;         /* début de la séquence (s) */
    double dur;        /* durée totale de la séquence (s) */
    double ramp;       /* durée de la transition (s) */
    int    init;
} wseq_t;

static wseq_t g_seq_tws, g_seq_twd;

/* Décalage courant d'une suite de séquences, dans [-amp/2, +amp/2]. */
static double wseq_value(wseq_t *q, double t, double amp, double period_s)
{
    double half = amp / 2.0;
    if (!q->init) {
        q->from = 0.0;            /* on part de la base, sans saut */
        q->to   = rnd_between(-half, half);
        q->t0   = t;
        q->dur  = period_s * rnd_between(0.5, 1.5);
        q->ramp = q->dur * rnd_between(0.15, 0.85);
        q->init = 1;
    }
    while (t >= q->t0 + q->dur) {  /* séquence(s) écoulée(s) : on enchaîne */
        q->from = q->to;
        q->to   = rnd_between(-half, half);
        q->t0  += q->dur;
        q->dur  = period_s * rnd_between(0.5, 1.5);
        q->ramp = q->dur * rnd_between(0.15, 0.85);
    }
    double x = (t - q->t0) / q->ramp;
    double v = (x >= 1.0) ? q->to
             : q->from + (q->to - q->from) * (1.0 - cos(M_PI * x)) / 2.0;
    /* amplitude réduite en cours de route : on reste dans la nouvelle borne */
    if (v >  half) v =  half;
    if (v < -half) v = -half;
    return v;
}

/* --- Entrées en « auto » : on repart de la dernière valeur réglée ------------
 * Avant, « auto » reprenait un centre codé en dur (225° pour le vent, 90° pour
 * le cap…) : régler le vent au 300 puis recocher « auto » le renvoyait au 225,
 * et le cap pouvait sauter de 55°. Désormais :
 *   - tant qu'une entrée est réglée, on retient sa valeur ;
 *   - au passage en auto, la sinusoïde est CENTRÉE sur cette valeur et CALÉE
 *     pour valoir exactement ce centre à l'instant de la bascule : pas de saut ;
 *   - au démarrage, faute de valeur réglée connue, le centre vient du fichier
 *     (« auto N ») puis, à défaut, de la valeur historique par défaut. */
static double norm360(double a);   /* défini plus bas */

typedef struct {
    double last;       /* dernière valeur réglée */
    int    has_last;
    double center;     /* centre de la variation automatique */
    double t0;         /* instant de la bascule en auto (phase nulle) */
    int    in_auto;
} autoin_t;

static autoin_t g_ai_hdg, g_ai_stw, g_ai_set, g_ai_drift, g_ai_twd, g_ai_tws;

/* Valeur d'une entrée. `manual` NAN = auto. Amplitude `amp`, période `period`
 * (s) ; `deriv` reçoit la dérivée (unités/s) si non NULL. */
static double input_value(autoin_t *a, double manual, double file_center,
                          double def_center, double t, double amp, double period,
                          int wrap, double *deriv)
{
    if (!isnan(manual)) {
        a->last = manual;
        a->has_last = 1;
        a->in_auto = 0;
        if (deriv) *deriv = 0.0;
        return wrap ? norm360(manual) : manual;
    }
    if (!a->in_auto) {
        a->center = a->has_last ? a->last
                  : (!isnan(file_center) ? file_center : def_center);
        a->t0 = t;
        a->in_auto = 1;
    }
    double x = (t - a->t0) / period;
    if (deriv) *deriv = amp / period * cos(x);
    double v = a->center + amp * sin(x);
    return wrap ? norm360(v) : v;
}

/* --- Polaire (rechargée quand le chemin change) --- */
static polar_t g_polar;
static char    g_polar_loaded[512];
static int     g_polar_ok;

static void polar_refresh(void)
{
    if (strcmp(g_ctl.polar, g_polar_loaded) == 0)
        return;
    snprintf(g_polar_loaded, sizeof g_polar_loaded, "%s", g_ctl.polar);
    g_polar_ok = g_ctl.polar[0] && polar_load(&g_polar, g_ctl.polar);
    if (g_ctl.polar[0] && !g_polar_ok)
        fprintf(stderr, "n2k-sim : polaire refusée (%s) : %s\n",
                g_ctl.polar, g_polar.err);
}

/* Normalise un cap dans [0, 360). */
static double norm360(double a)
{
    a = fmod(a, 360.0);              /* pas de boucle : sans fin si a est énorme */
    if (a < 0.0) a += 360.0;
    return a >= 360.0 ? 0.0 : a;     /* −1e-20 + 360 s'arrondit à 360 */
}

/* Composantes (nord, est) d'un vecteur donné par un cap et un module. */
static void vec_of(double dir_deg, double mag, double *n, double *e)
{
    double r = dir_deg * M_PI / 180.0;
    *n = mag * cos(r);
    *e = mag * sin(r);
}

/* Cap et module d'un vecteur (nord, est). */
static void dir_of(double n, double e, double *dir_deg, double *mag)
{
    *mag = sqrt(n * n + e * e);
    *dir_deg = (*mag < 1e-9) ? 0.0 : norm360(atan2(e, n) * 180.0 / M_PI);
}

/* --- Homme à la mer ---------------------------------------------------------
 * DEUX scénarios distincts, car ils ne produisent PAS la même chose sur le bus :
 *
 *   MOB_BUTTON (1) — bouton MOB de la table à cartes. Personne n'émet à l'eau :
 *     seul le PGN 127233 part, statut 1 « bouton MOB », position source 0
 *     « estimée par le bateau ».
 *   MOB_AIS (2)    — balise AIS-MOB portée par l'équipage (type MOB1) qui se
 *     déclenche. La VHF la reçoit : c'est un 129038 au MMSI 972xxxxxx, statut
 *     AIS-SART, et RIEN D'AUTRE. Le 127233 vient d'un système de surveillance
 *     MOB, que le bord n'a pas forcément : une balise qui émet ne le produit
 *     pas toute seule.
 *
 * Dans les deux cas la position est FIGÉE à l'instant du déclenchement : le
 * bateau continue sa route, le point reste là où l'homme est tombé. Changer de
 * scénario, ou repasser par 0, redéclare un MOB à la position courante. */
static struct {
    int    mode;       /* 0, MOB_BUTTON ou MOB_AIS */
    double lat, lon;
    double act_s;      /* secondes depuis minuit UTC */
    long   act_day;    /* jours depuis le 1er janvier 1970 */
    double fix_t;      /* t à partir duquel la balise a son point GNSS */
} g_mob;

/* --- Acquisition GNSS de la balise AIS-MOB ----------------------------------
 * Une balise qui se déclenche émet TOUT DE SUITE, mais son récepteur GNSS
 * part à froid : il met quelques dizaines de secondes à accrocher. Pendant ce
 * temps la balise émet SANS POSITION (sentinelles AIS : latitude 91°,
 * longitude 181°, COG 360°, SOG 102,3 nds ; Time Stamp 63 « positioning
 * system is inoperative »). C'est exactement ce qu'on veut éprouver : un
 * traceur doit afficher la cible d'alerte même sans point, et ne pas la placer
 * au large de l'Afrique. Durée tirée au hasard dans [15 s, 45 s]. */
#define MOB_FIX_MIN 15.0
#define MOB_FIX_MAX 45.0
static double g_mob_fix_forced = -1.0;   /* --mob-fix SEC : délai imposé */

/* Suite de hasard SÉPARÉE de celle du vent : le vent aléatoire doit rester
 * reproductible à la graine près, qu'un MOB soit déclaré ou non. */
static double mob_rnd01(void)
{
    static uint64_t s;
    static int seeded;
    if (!seeded) {
        s = g_ctl.seed ? (uint64_t)g_ctl.seed * 0x2545F4914F6CDD1Dull
                       : (uint64_t)now_ms();
        seeded = 1;
    }
    return splitmix01(&s);
}

/* 1 = la balise a son point GNSS et émet sa position. Sans objet pour le
 * bouton du bord : c'est le GPS du bateau qui donne le point. */
static int mob_has_fix(double t) { return t >= g_mob.fix_t; }

/* Secondes restantes avant le point GNSS de la balise (0 sinon) : publié dans
 * l'état pour que l'interface dise « position dans N s » au lieu de laisser
 * croire à une panne. */
static double mob_fix_wait(void)
{
    if (g_mob.mode != MOB_AIS)
        return 0.0;
    double r = g_mob.fix_t - boat.last_t;
    return r > 0.0 ? r : 0.0;
}

static void mob_update(double t)
{
    if (g_ctl.mob == g_mob.mode)
        return;                         /* rien de neuf : la position ne bouge pas */
    g_mob.mode = g_ctl.mob;
    if (!g_mob.mode)
        return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    g_mob.lat     = boat.lat;
    g_mob.lon     = boat.lon;
    g_mob.act_day = (long)(ts.tv_sec / 86400);
    g_mob.act_s   = (double)(ts.tv_sec % 86400) + ts.tv_nsec / 1e9;
    g_mob.fix_t   = t + (g_mob_fix_forced >= 0.0
                         ? g_mob_fix_forced
                         : MOB_FIX_MIN + (MOB_FIX_MAX - MOB_FIX_MIN) * mob_rnd01());
}

/* --- Cap en « auto » : PILOTE AU VENT -----------------------------------------
 * Cocher « auto » sur le cap ne fait plus virer le bateau en S : il TIENT LE
 * TWA qu'il avait à l'instant de la bascule, comme un pilote en mode vent. Le
 * vent tourne (aléa, sinusoïde, réglage), le cap le suit ; la route fond, la
 * vitesse polaire et tout le reste en découlent.
 *   - TWA tenu = TWD − cap de référence, figé à la bascule. Référence = dernier
 *     cap réglé ; au démarrage, le centre écrit par l'interface (« hdg = auto
 *     N ») ; à défaut, 90°. Aucun saut à la bascule.
 *   - Le cap rejoint sa consigne (TWD − TWA tenu) à HDG_RATE_MAX au plus,
 *     comme un vrai pilote : un coup de curseur de 40° sur le TWD fait virer le
 *     bateau en une douzaine de secondes au lieu de le téléporter, et la
 *     giration publiée (ROT) reste vraisemblable.
 *   - TWA = TWD − cap, le vent vrai « fond » que le simulateur publie ; c'est
 *     lui que montre l'interface. */
#define HDG_RATE_MAX 3.0   /* °/s, vitesse de virage maximale du pilote */

static struct {
    int    on;     /* pilote au vent engagé */
    double twa;    /* TWA tenu, signé (−180, 180] */
} g_hold;

static double signed180(double a) { a = norm360(a); return a > 180.0 ? a - 360.0 : a; }

static double heading_update(double dt)
{
    if (!isnan(g_ctl.hdg)) {                     /* cap RÉGLÉ */
        g_ai_hdg.last = g_ctl.hdg;
        g_ai_hdg.has_last = 1;
        g_hold.on = 0;
        boat.rot = 0.0;
        return norm360(g_ctl.hdg);
    }
    double cur = boat.hdg;
    if (!g_hold.on) {                            /* bascule en auto */
        double ref = g_ai_hdg.has_last ? g_ai_hdg.last
                   : (!isnan(g_ctl.c_hdg) ? g_ctl.c_hdg : 90.0);
        g_hold.twa = signed180(boat.twd - ref);
        g_hold.on  = 1;
        cur = norm360(ref);
    }
    double target = norm360(boat.twd - g_hold.twa);
    double err = signed180(target - cur);        /* par le plus court */
    double lim = HDG_RATE_MAX * dt;
    if (err >  lim) err =  lim;
    if (err < -lim) err = -lim;
    boat.rot = dt > 0.0 ? err / dt : 0.0;
    return norm360(cur + err);
}

static void boat_update(double t)
{
    if (!boat.init) { boat.lat = SIM_LAT0; boat.lon = SIM_LON0; boat.last_t = t; boat.init = 1; }
    double dt = t - boat.last_t;
    boat.last_t = t;
    if (dt < 0) dt = 0;

    /* --- ENTRÉES : courant (fichier de contrôle, sinon sinusoïde). Le CAP
     * vient après le vent : en « auto », il en dépend (pilote au vent). --- */
    boat.set = input_value(&g_ai_set, g_ctl.set, g_ctl.c_set, 120.0,
                           t, 10.0, 40.0, 1, NULL);
    boat.drift = input_value(&g_ai_drift, g_ctl.drift, g_ctl.c_drift, 0.5,
                             t, 0.2, 25.0, 0, NULL);
    if (boat.drift < 0) boat.drift = 0;

    /* --- VENT VRAI : entrée (direction + vitesse). Avec l'aléa, twd/tws sont
     * la BASE autour de laquelle le vent évolue par séquences ; laissés à
     * « auto », la base est fixe (225°, 15 nds) plutôt que sinusoïdale. --- */
    if (g_ctl.wind_random) {
        if (!g_rng_seeded) {
            g_rng = g_ctl.seed ? (uint64_t)g_ctl.seed : (uint64_t)now_ms();
            g_rng_seeded = 1;
        }
        /* base = valeur réglée, ou centre de l'auto (amplitude nulle : l'aléa
         * remplace la sinusoïde) ; plus de retour au 225 en recochant auto */
        boat.twd_base = input_value(&g_ai_twd, g_ctl.twd, g_ctl.c_twd, WIND_BASE_TWD,
                                    t, 0.0, 60.0, 1, NULL);
        boat.tws_base = input_value(&g_ai_tws, g_ctl.tws, g_ctl.c_tws,
                                    WIND_BASE_TWS_KN * KN_TO_MS, t, 0.0, 8.0, 0, NULL);
        double period = g_ctl.wind_period * 60.0;
        double pct = wseq_value(&g_seq_tws, t, g_ctl.tws_var, period);
        double deg = wseq_value(&g_seq_twd, t, g_ctl.twd_var, period);
        boat.tws = boat.tws_base * (1.0 + pct / 100.0);
        boat.twd = norm360(boat.twd_base + deg);
    } else {
        /* aléa coupé : on repartira d'une séquence neuve à la réactivation */
        g_seq_tws.init = g_seq_twd.init = 0;
        boat.twd = input_value(&g_ai_twd, g_ctl.twd, g_ctl.c_twd, 225.0,
                               t, 15.0, 60.0, 1, NULL);
        boat.tws = input_value(&g_ai_tws, g_ctl.tws, g_ctl.c_tws, 9.0,
                               t, 2.0, 8.0, 0, NULL);
        boat.twd_base = boat.twd;
        boat.tws_base = boat.tws;
    }
    if (boat.tws < 0) boat.tws = 0;

    /* --- CAP : réglé, ou « auto » = PILOTE AU VENT (TWA tenu). --- */
    boat.hdg = heading_update(dt);
    boat.twa = norm360(boat.twd - boat.hdg);

    /* --- VENT VRAI RÉFÉRENCÉ EAU : vent vrai moins le courant, ramené à
     * l'étrave. C'est le vent dans lequel le bateau navigue, donc celui qui
     * indexe la polaire. Il ne dépend pas de la vitesse surface : pas de boucle
     * de calcul. --- */
    double cn, ce;
    vec_of(boat.set, boat.drift, &cn, &ce);
    {
        double an, ae, dir, mag;
        vec_of(norm360(boat.twd + 180.0), boat.tws, &an, &ae);
        dir_of(an - cn, ae - ce, &dir, &mag);
        boat.twa_w = norm360(dir + 180.0 - boat.hdg);
        boat.tws_w = mag;
    }

    /* --- VITESSE SURFACE : polaire si demandée et lisible, sinon l'entrée. --- */
    polar_refresh();
    boat.stw_from_polar = g_ctl.stw_polar && g_polar_ok;
    if (boat.stw_from_polar)
        boat.stw = polar_speed(&g_polar, boat.twa_w, boat.tws_w / KN_TO_MS) * KN_TO_MS;
    else
        boat.stw = input_value(&g_ai_stw, g_ctl.stw, g_ctl.c_stw, 4.5,
                               t, 1.0, 40.0, 0, NULL);
    if (boat.stw < 0) boat.stw = 0;

    /* --- CALCULÉ : route/vitesse FOND = vecteur surface + vecteur courant. --- */
    double wn, we, gn, ge;
    vec_of(boat.hdg, boat.stw, &wn, &we);
    gn = wn + cn;
    ge = we + ce;
    dir_of(gn, ge, &boat.cog, &boat.sog);

    /* --- VENT APPARENT = vent vrai (mouvement de l'air) − vecteur bateau/fond --- */
    {
        double an, ae, dir, mag;
        vec_of(norm360(boat.twd + 180.0), boat.tws, &an, &ae);
        dir_of(an - gn, ae - ge, &dir, &mag);
        boat.awa = norm360(dir + 180.0 - boat.hdg);
        boat.aws = mag;
    }

    /* avance le long du COG (1° lat ≈ 111320 m) */
    boat.lat += (gn * dt) / 111320.0;
    boat.lon += (ge * dt) / (111320.0 * cos(boat.lat * M_PI / 180.0));

    mob_update(t);
}

/* Publie l'état DÉDUIT (--state) : même format « clé = valeur », unités de
 * l'utilisateur. L'interface web l'affiche à côté des réglages, pour qu'on voie
 * ce que le triangle donne sans lire le flux NMEA. Écriture atomique. */
static void state_write(void)
{
    if (!g_state_path)
        return;
    char buf[1024];
    int n = snprintf(buf, sizeof buf,
            "# n2k-sim : état déduit (lecture seule)\n"
            "enabled = %d\nhdg = %.1f\nstw = %.2f\ncog = %.1f\nsog = %.2f\n"
            "set = %.1f\ndrift = %.2f\ntwd = %.1f\ntws = %.2f\ntwa = %.1f\n"
            "awa = %.1f\naws = %.2f\ntwa_w = %.1f\ntws_w = %.2f\n"
            "twd_base = %.1f\ntws_base = %.2f\nwind_random = %d\n"
            "stw_polar = %d\npolar_ok = %d\nlat = %.6f\nlon = %.6f\n"
            "mob = %d\nmob_lat = %.6f\nmob_lon = %.6f\n"
            "mob_fix = %d\nmob_fix_s = %.0f\n",
            g_ctl.enabled, boat.hdg, boat.stw / KN_TO_MS, boat.cog,
            boat.sog / KN_TO_MS, boat.set, boat.drift / KN_TO_MS,
            boat.twd, boat.tws / KN_TO_MS, boat.twa, boat.awa,
            boat.aws / KN_TO_MS, boat.twa_w, boat.tws_w / KN_TO_MS,
            boat.twd_base, boat.tws_base / KN_TO_MS, g_ctl.wind_random,
            boat.stw_from_polar, g_polar_ok, boat.lat, boat.lon,
            g_mob.mode, g_mob.mode ? g_mob.lat : 0.0, g_mob.mode ? g_mob.lon : 0.0,
            g_mob.mode != MOB_AIS || mob_has_fix(boat.last_t), mob_fix_wait());
    if (n > 0 && (size_t)n < sizeof buf)
        file_replace(g_state_path, buf, (size_t)n);
}

/* ===== Émission : UNE description par PGN, DEUX sorties =======================
 * Chaque PGN est décrit une seule fois, champ par champ, dans l'ordre de la
 * trame : J() ajoute un fragment JSON (forme `analyzer -json -nv`, unités
 * « lisibles » : degrés, °C, bar ; chaque fragment commence par sa virgule),
 * B() range un champ binaire au bit près (ordre N2K, LSB d'abord ; unités SI :
 * radians, kelvin, pascals), N() fait les deux pour un champ numérique. send()
 * sort la ligne JSON (stdout) et/ou la trame (format texte actisense
 * `<ts>,prio,pgn,src,dst,len,octets…` : --actisense / --actisense-out), depuis
 * le MÊME état bateau. Avant, chaque PGN était écrit deux fois (une fonction
 * JSON, une binaire), avec deux ordonnanceurs.
 * Réservés à 1 ; « non disponible » = tous les bits à 1 (0x7FFF… si signé).
 * Fast-packet (> 8 octets : GNSS, loch, 6DOF, AIS, MOB) émis en message
 * complet, ydraw-bridge le re-fragmente. Échelles et offsets validés par
 * aller-retour dans l'analyzer canboat (-format FAST et YDWG02). */
#define OJ 1                      /* ligne JSON */
#define OB 2                      /* trame N2K */
#define R(x)   ((uint64_t)llround(x))
#define ANG(d) ((d) * M_PI / 180.0 / 1e-4)     /* degrés → unités de 1e-4 rad */

static int   g_json = 1;          /* 0 en mode --actisense : trames seules */

/* Sorties groupées par CYCLE : une écriture par cycle et par flux, au lieu
 * d'une par ligne (chacune réveillait le lecteur en aval). Chaque write() ne
 * porte que des lignes ENTIÈRES et au plus PIPE_BUF octets, taille que le
 * noyau écrit d'un bloc : n2k.fifo a DEUX écrivains (ce simulateur et la
 * branche AIS réel), et une écriture plus grande ou coupée en milieu de ligne
 * pourrait s'entremêler avec l'autre. */
typedef struct { int fd; size_t n; char b[PIPE_BUF]; } outbuf_t;
static outbuf_t g_jout = { .fd = 1 };     /* JSON (stdout) */
static outbuf_t g_bout = { .fd = -1 };    /* trames : stdout, FIFO (--actisense-out) ou rien */

static void write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return;             /* lecteur parti : SIGPIPE a déjà arrêté le simulateur */
        p += w;
        n -= (size_t)w;
    }
}

static void ob_flush(outbuf_t *o)
{
    write_all(o->fd, o->b, o->n);
    o->n = 0;
}

static void ob_put(outbuf_t *o, const char *line, size_t len)
{
    if (o->fd < 0)
        return;
    if (o->n + len > sizeof o->b)
        ob_flush(o);
    if (len > sizeof o->b) {    /* ligne hors norme : écrite seule */
        write_all(o->fd, line, len);
        return;
    }
    memcpy(o->b + o->n, line, len);
    o->n += len;
}
static char    m_j[1536];
static size_t  m_jn;
static uint8_t m_b[128];
static int     m_bit;

static void J(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(m_j + m_jn, sizeof m_j - m_jn, fmt, ap);
    va_end(ap);
    if (n > 0)
        m_jn = m_jn + (size_t)n < sizeof m_j ? m_jn + (size_t)n : sizeof m_j - 1;
}

/* Par tranches d'au plus un octet : un champ aligné de 16 bits coûte deux
 * écritures, comme l'ancien rangement par octets. Au-delà de 64 bits, la
 * valeur ne peut être que nulle (champs inconnus laissés à zéro). */
static void B(uint64_t v, int bits)
{
    while (bits > 0) {
        int off = m_bit & 7, n = 8 - off < bits ? 8 - off : bits;
        if (m_bit >> 3 < (int)sizeof m_b)
            m_b[m_bit >> 3] |= (uint8_t)((v & ((1u << n) - 1)) << off);
        v >>= n;
        m_bit += n;
        bits -= n;
    }
}

static void N(const char *name, const char *fmt, double v, int bits, double raw)
{
    J(",\"%s\":", name);
    J(fmt, v);
    B(R(raw), bits);
}

static void send(int prio, int src, int pgn, const char *desc, int out)
{
    char ts[40];
    ts_now(ts, sizeof ts);
    if ((out & OJ) && g_json) {
        char line[2048];
        int n = snprintf(line, sizeof line - 1,
                         "{\"timestamp\":\"%s\",\"prio\":%d,\"src\":%d,\"dst\":255,\"pgn\":%d,"
                         "\"description\":\"%s\",\"fields\":{%s}}",
                         ts, prio, src, pgn, desc, m_j + (m_j[0] == ','));
        if (n > (int)sizeof line - 2)
            n = (int)sizeof line - 2;
        line[n++] = '\n';
        ob_put(&g_jout, line, (size_t)n);
    }
    if ((out & OB) && g_bout.fd >= 0) {
        char line[512];
        int len = (m_bit + 7) / 8;
        int n = snprintf(line, sizeof line, "%s,%d,%d,%d,255,%d", ts, prio, pgn, src, len);
        for (int i = 0; i < len; i++)
            n += snprintf(line + n, sizeof line - (size_t)n, ",%02x", m_b[i]);
        line[n++] = '\n';
        ob_put(&g_bout, line, (size_t)n);
    }
    m_jn = 0;
    m_j[0] = '\0';
    m_bit = 0;
    memset(m_b, 0, sizeof m_b);
}

/* Date et heure de l'instant : "Date"/"Time" en JSON, jours depuis 1970 et
 * secondes du jour (1e-4 s) en binaire. 126992 et 129029. */
static void datetime(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    J(",\"Date\":\"%04d.%02d.%02d\",\"Time\":\"%02d:%02d:%02d.%02d\"",
      tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
      tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(ts.tv_nsec / 10000000));
    B((uint64_t)(ts.tv_sec / 86400), 16);
    B((uint64_t)(ts.tv_sec % 86400 * 10000 + ts.tv_nsec / 100000), 32);
}

/* --- Identité : 60928 (Unique Number) + 126996 (Model Serial Code), JSON seul.
 * Les Model Serial Code sont ceux de n2k-sim.ini. --- */
static void e_identity(double t)
{
    static const struct { int src; unsigned uniq; const char *mfg, *model, *serial; } ID[] = {
        { SCX_SRC,   2000004, "Furuno",      "SCX-20",      "SCX20-SIM"  },
        { VER_SRC,    917661, "Veratron",    "Veratron GO", "917661"     },
        { MAD_SRC,   2000005, "Madintec",    "MADBrain",    "MAD-SIM"    },
        { DSTBB_SRC, 2000020, "Airmar",      "DST810",      "DSTBB-SIM"  },
        { DSTTB_SRC, 2000021, "Airmar",      "DST810",      "DSTTB-SIM"  },
        { AIS_SRC,   2000030, "em-trak",     "B953",        "EMTRAK-SIM" },
        { DH_SRC,    2000031, "PredictWind", "DataHub",     "DH-SIM"     },
    };
    (void)t;
    for (size_t i = 0; i < sizeof ID / sizeof *ID; i++) {
        J(",\"Unique Number\":%u,\"Manufacturer Code\":\"%s\","
          "\"Device Function\":130,\"Device Class\":\"Navigation\"", ID[i].uniq, ID[i].mfg);
        send(6, ID[i].src, 60928, "ISO Address Claim", OJ);
        J(",\"NMEA 2000 Version\":2100,\"Model ID\":\"%s\","
          "\"Model Serial Code\":\"%s\",\"Model Version\":\"1.0\"", ID[i].model, ID[i].serial);
        send(6, ID[i].src, 126996, "Product Information", OJ);
    }
}

/* --- Instruments (un PGN par fonction, valeurs tirées de l'état bateau) --- */

static void e_pos(double t)          /* 129025 → GLL */
{
    (void)t;
    N("Latitude",  "%.7f", boat.lat, 32, boat.lat / 1e-7);
    N("Longitude", "%.7f", boat.lon, 32, boat.lon / 1e-7);
    send(2, SCX_SRC, 129025, "Position, Rapid Update", OJ | OB);
}

static void e_cogsog(double t)       /* 129026 → VTG */
{
    (void)t;
    B(0xff, 8);                                       /* SID */
    J(",\"COG Reference\":\"True\""); B(0xfc, 8);     /* vraie (0) + réservé */
    N("COG", "%.1f", boat.cog, 16, ANG(boat.cog));
    N("SOG", "%.2f", boat.sog, 16, boat.sog / 0.01);
    B(0xffff, 16);
    send(2, SCX_SRC, 129026, "COG & SOG, Rapid Update", OJ | OB);
}

static void e_systime(double t)      /* 126992 → ZDA */
{
    (void)t;
    B(0xff, 8);
    J(",\"Source\":\"GPS\""); B(0xf0, 8);
    datetime();
    send(3, SCX_SRC, 126992, "System Time", OJ | OB);
}

static void e_gnss(double t)         /* 129029 → GGA, RMC */
{
    (void)t;
    B(0xff, 8);
    datetime();
    N("Latitude",  "%.7f", boat.lat, 64, boat.lat / 1e-16);
    N("Longitude", "%.7f", boat.lon, 64, boat.lon / 1e-16);
    J(",\"Method\":\"GNSS fix\",\"Number of SVs\":9,\"HDOP\":0.8,"
      "\"Altitude\":12.3,\"Geoidal Separation\":47.0");
    B(R(12.3 / 1e-6), 64);           /* altitude (1e-6 m) */
    B(0x10, 8);                      /* type GPS (0) | méthode GNSS fix (1) */
    B(0xfc, 8);                      /* intégrité 0 + réservé */
    B(9, 8);                         /* satellites */
    B(80, 16);                       /* HDOP 0,8 */
    B(150, 16);                      /* PDOP 1,5 */
    B(4700, 32);                     /* séparation géoïdale 47 m */
    B(0, 8);                         /* stations de référence */
    send(3, SCX_SRC, 129029, "GNSS Position Data", OJ | OB);
}

static void e_dops(double t)         /* 129539 → GSA */
{
    (void)t;
    B(0xff, 8);
    J(",\"Desired Mode\":\"Auto\",\"Actual Mode\":\"3D\",\"HDOP\":0.8,\"VDOP\":1.2");
    B(3 | 2 << 3 | 3 << 6, 8);       /* voulu Auto (3), obtenu 3D (2), réservé */
    B(80, 16); B(120, 16); B(0x7fff, 16);   /* HDOP, VDOP, TDOP n/d */
    send(6, SCX_SRC, 129539, "GNSS DOPs", OJ | OB);
}

static void e_gsv(double t)          /* 129540 → GSV (8 sats, paginé 4/phrase) */
{
    B(0xff, 8); B(0xfc, 8); B(8, 8); /* SID, mode des résidus + réservé, sats */
    J(",\"Sats in View\":8,\"list\":[");
    for (int i = 0; i < 8; i++) {
        double el = 20 + 60.0 * fabs(sin((t + i * 7) / 40.0));
        double az = fmod(i * 45 + t * 2, 360.0);
        double sn = 30 + 12.0 * fabs(sin((t + i * 3) / 20.0));
        J("%s{\"PRN\":%d,\"Elevation\":%.0f,\"Azimuth\":%.0f,\"SNR\":%.0f}",
          i ? "," : "", i + 1, el, az, sn);
        B((uint64_t)i + 1, 8);
        B(R(ANG(el)), 16); B(R(ANG(az)), 16); B(R(sn / 0.01), 16);
        B(0x7fffffff, 32);           /* résidus n/d */
        B(0xf2, 8);                  /* statut « utilisé » + réservé */
    }
    J("]");
    send(6, SCX_SRC, 129540, "GNSS Sats in View", OJ | OB);
}

/* 127250 → HDG/HDM (magnétique, JSON seul) + HDT (vrai). Cap magnétique = vrai
 * − variation − déviation ; déviation NULLE (compas compensé) : annoncer 1,5°
 * sans l'appliquer décalait HDG de HDT. */
static void e_heading(double t)
{
    (void)t;
    J(",\"Heading\":%.1f,\"Deviation\":0.0,\"Variation\":-2.0,\"Reference\":\"Magnetic\"",
      norm360(boat.hdg + 2.0));
    send(2, SCX_SRC, 127250, "Vessel Heading", OJ);
    B(0xff, 8);
    N("Heading", "%.1f", boat.hdg, 16, ANG(boat.hdg));
    B(0, 16); B(R(ANG(-2.0)), 16);   /* déviation 0, variation 2°W */
    J(",\"Reference\":\"True\""); B(0xfc, 8);
    send(2, SCX_SRC, 127250, "Vessel Heading", OJ | OB);
}

static void e_rot(double t)          /* 127251 → ROT (deg/s, = dHDG/dt) */
{
    (void)t;
    B(0xff, 8);
    N("Rate", "%.3f", boat.rot, 32, boat.rot * M_PI / 180.0 / 3.125e-08);
    B(0xffffff, 24);
    send(2, SCX_SRC, 127251, "Rate of Turn", OJ | OB);
}

/* Gîte (roulis, deg ; positif = tribord enfoncé) tirée du vent APPARENT :
 * sous le vent, croissante avec le carré de la vitesse et la composante de
 * travers. Calée sur un CATAMARAN (CM50) : 3° par 20 nds de travers, bornée à
 * 7°, sa gîte maximale de sécurité. SURTOUT pas une sinusoïde : un logiciel qui
 * estime la dérive par la gîte (dérive ≈ K × gîte / STW²) faisait osciller la
 * direction surface de qtVlm d'un bord à l'autre, cap et vent pourtant figés. */
#define HEEL_K   0.0078  /* deg / nd² : ≈ 3° par 20 nds, 7° par 30 nds de travers */
#define HEEL_MAX 7.0     /* gîte maximale de sécurité d'un CM50 */
static double boat_roll(void)
{
    double s = sin(boat.awa * M_PI / 180.0);   /* > 0 : vent venant de tribord */
    double kn = boat.aws * 1.943844;
    double heel = HEEL_K * kn * kn * fabs(s);
    if (!(heel == heel)) return 0.0;
    if (heel > HEEL_MAX) heel = HEEL_MAX;
    return s > 0 ? -heel : heel;
}

/* 127257 → XDR (tangage/roulis). Lacet NON DISPONIBLE (0x7FFF), et SURTOUT pas
 * 0 : un lacet à 0° passe pour un cap, et qtVlm voyait le cap osciller entre
 * 127250 et 0°, d'où un courant fictif. Pas de champ Yaw en JSON non plus. */
static void e_attitude(double t)
{
    double pitch = 3.0 * sin(t / 5.0), roll = boat_roll();
    B(0xff, 8); B(0x7fff, 16);
    N("Pitch", "%.1f", pitch, 16, ANG(pitch));
    N("Roll",  "%.1f", roll,  16, ANG(roll));
    send(2, SCX_SRC, 127257, "Attitude", OJ | OB);
}

/* --- Vitesses angulaires du gyromètre (PGN 130842) --------------------------
 * Lacet = giration du bateau ; tangage = dérivée de la sinusoïde de tangage ;
 * roulis = dérivée de la gîte, calculée par différence finie (la gîte dépend du
 * vent apparent, pas d'expression analytique simple). En °/s. */
static void boat_rates(double t, double *roll_s, double *pitch_s, double *yaw_s)
{
    static double last_roll, last_t;
    static int    have;
    double roll = boat_roll();
    *pitch_s = 3.0 / 5.0 * cos(t / 5.0);        /* d/dt de 3·sin(t/5) */
    *yaw_s   = boat.rot;
    *roll_s  = (have && t > last_t) ? (roll - last_roll) / (t - last_t) : 0.0;
    last_roll = roll;
    last_t = t;
    have = 1;
}

/* 130842 Furuno « Six Degrees Of Freedom » : E, F, G = vitesses de roulis,
 * tangage, lacet en comptes de 0,001 °/s (cf. mapper.c). En-tête propriétaire :
 * fabricant (11 bits) | réservé (2) | industrie (3). A, B, C, D et I sont
 * INCONNUS : laissés à zéro plutôt que de leur inventer un contenu. Le JSON a
 * la forme de canboat 6.2.2, lacet coupé en G (16 bits faibles) + H (16 bits
 * forts signés) ; canboat récent (issue #756) sort G sur 32 bits, comme la
 * trame. Le mapper lit les deux formes. */
static void e_sixdof(double t)
{
    double rr, pr, yr;
    boat_rates(t, &rr, &pr, &yr);
    long roll = lround(rr * 1000.0), pitch = lround(pr * 1000.0), yaw = lround(yr * 1000.0);
    J(",\"Manufacturer Code\":{\"value\":1855,\"name\":\"Furuno\"},"
      "\"Industry Code\":{\"value\":4,\"name\":\"Marine Industry\"},"
      "\"A\":0,\"B\":0,\"C\":0,\"D\":0,\"E\":%ld,\"F\":%ld,\"G\":%d,\"H\":%d,\"I\":0",
      roll, pitch, (int)(int16_t)(yaw & 0xFFFF), (int)(yaw >> 16));
    B(1855 | 3 << 11 | 4 << 13, 16);
    B(0, 104);                                  /* A, B, C (32 bits), D (8) */
    B((uint64_t)roll, 32); B((uint64_t)pitch, 32); B((uint64_t)yaw, 32);
    B(0, 16);                                   /* I */
    send(2, SCX_SRC, 130842, "Furuno: Six Degrees Of Freedom Movement", OJ | OB);
}

/* 130306 → MWV/MWD. `code` : WIND_REFERENCE (0 vrai/nord, 2 apparent, 4 vrai/eau). */
static void wind1(const char *ref, int code, double speed, double angle, int out)
{
    B(0xff, 8);
    J(",\"Reference\":\"%s\"", ref);
    N("Wind Speed", "%.2f", speed, 16, speed / 0.01);
    N("Wind Angle", "%.1f", angle, 16, ANG(angle));
    B((uint64_t)code | 0xf8, 8);                /* référence + 5 bits réservés */
    B(0xffff, 16);
    send(2, MAD_SRC, 130306, "Wind Data", out);
}

/* Apparent et vrai référencé eau : des ANGLES à l'étrave. Le vrai référencé
 * nord porte une DIRECTION dans le même champ : JSON SEUL (n2k-mux en tire MWD).
 * En N2K, un récepteur qui ne distingue pas la référence verrait le vent vrai
 * sauter de l'une à l'autre ; un instrument réel publie apparent + vrai
 * relatif et le récepteur déduit la direction du cap. */
static void e_wind(double t)
{
    (void)t;
    wind1("Apparent", 2, boat.aws, boat.awa, OJ | OB);
    wind1("True (water referenced)", 4, boat.tws_w, boat.twa_w, OJ | OB);
    wind1("True (ground referenced to North)", 0, boat.tws, boat.twd, OJ);
}

static void e_setdrift(double t)     /* 129291 → VDR (courant) */
{
    (void)t;
    B(0xff, 8);
    J(",\"Set Reference\":\"True\""); B(0xfc, 8);
    N("Set",   "%.1f", boat.set,   16, ANG(boat.set));
    N("Drift", "%.2f", boat.drift, 16, boat.drift / 0.01);
    B(0xffff, 16);
    send(3, MAD_SRC, 129291, "Set & Drift, Rapid Update", OJ | OB);
}

static void e_rudder(double t)       /* 127245 → RSA */
{
    double pos = 5.0 * sin(t / 8.0);
    B(0, 8); B(0xff, 8); B(0x7fff, 16);          /* instance, ordres n/d */
    N("Position", "%.1f", pos, 16, ANG(pos));
    B(0xffff, 16);
    send(2, MAD_SRC, 127245, "Rudder", OJ | OB);
}

static void e_stw(double t)          /* 128259 → VHW (réglée, sinusoïde ou polaire) */
{
    (void)t;
    B(0xff, 8);
    N("Speed Water Referenced", "%.2f", boat.stw, 16, boat.stw / 0.01);
    B(0xffff, 16); B(0, 8); B(0xffff, 16);      /* vitesse fond n/d, type, réservé */
    send(2, MAD_SRC, 128259, "Speed", OJ | OB);
}

/* 128275 → VLW. Loch cumulé + trajet, en mètres. Les deux DST810 émettent ;
 * l'arbitre garde le MAX. Le tribord traîne ~2 NM (capteur qui décroche/sort de
 * l'eau et sous-compte). Trame : le bâbord seul. */
static void log1(int src, double log, double trip, int out)
{
    time_t s = time(NULL);
    B((uint64_t)(s / 86400), 16); B((uint64_t)(s % 86400 * 10000), 32);
    N("Log",      "%.0f", log,  32, log);
    N("Trip Log", "%.0f", trip, 32, trip);
    send(3, src, 128275, "Distance Log", out);
}

static void e_log(double t)
{
    double trip = 4.6 * t;                      /* ~9 nœuds depuis le départ */
    log1(DSTBB_SRC, 1234567.0 + trip, trip, OJ | OB);
    log1(DSTTB_SRC, 1230860.0 + trip, trip - 3707.0, OJ);
}

/* 130316 → MTW (eau, DST) | MDA (air, SCX). Trame : l'eau seule. */
static void temp1(int src, const char *what, int code, double c, int out)
{
    B(0xff, 8); B(0, 8);                        /* SID, instance */
    J(",\"Source\":\"%s\",\"Temperature Source\":\"%s\"", what, what);
    B((uint64_t)code, 8);
    N("Temperature", "%.3f", c, 24, (c + 273.15) / 0.001);
    B(0xffff, 16);
    send(5, src, 130316, "Temperature, Extended Range", out);
}

static void e_temp(double t)
{
    temp1(DSTBB_SRC, "Sea Temperature",     0, 18.0 + 0.5 * sin(t / 50.0), OJ | OB);
    temp1(SCX_SRC,   "Outside Temperature", 1, 22.0 + 1.0 * sin(t / 60.0), OJ);
}

/* 130314 → MDA (pression, bar en JSON, 0,1 Pa en trame) ; plus, en trame
 * seule, le 130311 (baromètre : température air, humidité 60 %, pression). */
static void e_press(double t)
{
    double bar = 1.0132 + 0.0010 * sin(t / 120.0);
    B(0xff, 8); B(0, 8);
    J(",\"Source\":\"Atmospheric\""); B(0, 8);
    N("Pressure", "%.4f", bar, 32, bar * 1e5 / 0.1);
    B(0xff, 8);
    send(5, SCX_SRC, 130314, "Actual Pressure", OJ | OB);
    B(0xff, 8); B(1, 8);                        /* source température : extérieur */
    B(R((22.0 + 1.0 * sin(t / 60.0) + 273.15) / 0.01), 16);
    B(R(60.0 / 0.004), 16);
    B(R(bar * 1e5 / 100.0), 16);
    send(5, SCX_SRC, 130311, "", OB);
}

static void depth1(int src, double d, int out)
{
    B(0xff, 8);
    N("Depth", "%.2f", d, 32, d / 0.01);
    J(",\"Offset\":-0.30"); B(R(-0.30 / 0.001), 16);
    B(0xff, 8);
    send(3, src, 128267, "Water Depth", out);
}

static void e_depth(double t)        /* 128267 → DPT (minimum des deux DST) */
{
    depth1(DSTBB_SRC, 10.0 + 2.0 * sin(t / 20.0), OJ | OB);
    depth1(DSTTB_SRC, 11.0 + 2.0 * sin(t / 20.0 + 1.0), OJ);
}

/* --- Homme à la mer : PGN 127233 OU balise AIS-MOB ---------------------------
 * DEUX scénarios, un bouton chacun (cf. mob_update) :
 *   - 127233 « Man Overboard Notification », le PGN normalisé d'un système MOB ;
 *   - une balise AIS-MOB : position AIS classe A (129038) au MMSI 972xxxxxx
 *     (plage réservée aux balises MOB, ITU-R M.585) et statut 14 « AIS-SART ».
 * La voie AIS a un avantage décisif : elle emprunte la chaîne AIS existante et
 * ressort donc AUSSI en 0183 sur 10110 (!AIVDM par n2kd), là où le 127233 n'a
 * pas de phrase 0183 que qtVlm sache lire. */
#define MOB_MMSI      972000001u   /* 972xxxxxx = balise MOB (ITU-R M.585) */
#define MOB_EMITTER   1u
#define OWN_MMSI      227000000u   /* MMSI du bateau simulé */

static void e_mob(double t)          /* 127233, position figée au déclenchement */
{
    (void)t;
    if (g_mob.mode != MOB_BUTTON)
        return;
    int h = (int)(g_mob.act_s / 3600) % 24, mi = (int)(g_mob.act_s / 60) % 60;
    double se = g_mob.act_s - (int)(g_mob.act_s / 60) * 60;
    time_t day = (time_t)g_mob.act_day * 86400;
    struct tm tm;
    gmtime_r(&day, &tm);
    B(0xff, 8);
    J(",\"SID\":255,\"MOB Emitter ID\":%u", MOB_EMITTER); B(MOB_EMITTER, 32);
    J(",\"Man Overboard Status\":{\"value\":1,\"name\":\"Manual on-board MOB Button Activation\"}");
    B(0xf8 | 1, 8);
    J(",\"Activation Time\":\"%02d:%02d:%06.3f\"", h, mi, se); B(R(g_mob.act_s / 0.0001), 32);
    J(",\"Position Source\":{\"value\":0,\"name\":\"Position estimated by the vessel\"}");
    B(0xf8, 8);
    J(",\"Position Date\":\"%04d.%02d.%02d\",\"Position Time\":\"%02d:%02d:%06.3f\"",
      tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, h, mi, se);
    B((uint64_t)g_mob.act_day, 16); B(R(g_mob.act_s / 0.0001), 32);
    N("Latitude",  "%.7f", g_mob.lat, 32, g_mob.lat / 1e-7);
    N("Longitude", "%.7f", g_mob.lon, 32, g_mob.lon / 1e-7);
    /* COG et SOG absents (non disponibles en trame) : l'homme ne fait pas route */
    J(",\"COG Reference\":{\"value\":0,\"name\":\"True\"}"); B(0xfc, 8);
    B(0xffffffff, 32);
    J(",\"MMSI of vessel of origin\":{\"value\":\"%u\",\"key\":true}", OWN_MMSI);
    B(OWN_MMSI, 32);
    J(",\"MOB Emitter Battery Low Status\":{\"value\":0,\"name\":\"Good\"}"); B(0xf8, 8);
    send(3, SCX_SRC, 127233, "Man Overboard Notification", OJ | OB);
}

/* Balise AIS-MOB vue par le récepteur AIS : 129038 + sa fiche statique 129809
 * (nom), et RIEN d'autre. Jeu de champs COMPLET en JSON : n2kd exige tous les
 * champs du PGN pour reconstruire le VDM (un champ manquant → message ignoré
 * en silence).
 * Les premières dizaines de secondes, son GNSS n'a pas accroché (cf.
 * mob_has_fix) : elle s'annonce quand même — c'est l'alerte qui compte. canboat
 * n'imprime pas un champ N2K « non disponible » : on OMET alors position, COG,
 * SOG et cap en JSON, exactement comme l'analyzer le ferait d'une trame réelle,
 * et n2kd met les sentinelles AIS (latitude 91°, longitude 181°, COG 360°,
 * SOG 102,3 nds, cap 511 : défauts de son aisFloat()). La trame porte
 * 0x7FFFFFFF / 0xFFFF, que l'analyzer relit en champs absents : même flux des
 * deux côtés. Time Stamp 63 « Positioning system is inoperative ». */
static void e_mob_ais(double t)
{
    if (g_mob.mode != MOB_AIS)
        return;
    int fix = mob_has_fix(t);
    J(",\"Message ID\":{\"value\":1,\"name\":\"Scheduled Class A position report\"},"
      "\"Repeat Indicator\":{\"value\":0,\"name\":\"Initial\"},"
      "\"User ID\":{\"value\":\"%u\",\"key\":true}", MOB_MMSI);
    B(1, 6); B(0, 2); B(MOB_MMSI, 32);
    if (fix) {
        J(",\"Longitude\":%.6f,\"Latitude\":%.6f", g_mob.lon, g_mob.lat);
        B(R(g_mob.lon / 1e-7), 32); B(R(g_mob.lat / 1e-7), 32);
    } else {
        B(0x7fffffff, 32); B(0x7fffffff, 32);
    }
    /* canboat n'ajoute « name » que si la valeur est dans sa table de
     * correspondance : 5 (une seconde UTC) n'y est pas, 63 y est. */
    J(",\"Position Accuracy\":{\"value\":0,\"name\":\"Low\"},"
      "\"RAIM\":{\"value\":0,\"name\":\"not in use\"},\"Time Stamp\":%s",
      fix ? "{\"value\":5}" : "{\"value\":63,\"name\":\"Positioning system is inoperative\"}");
    B(0, 2); B(fix ? 5 : 63, 6);
    if (fix) J(",\"COG\":0.0,\"SOG\":0.00");
    B(fix ? 0 : 0xffffffff, 32);                 /* COG, SOG */
    J(",\"Communication State\":\"FF FF 07\","
      "\"AIS Transceiver information\":{\"value\":0,\"name\":\"Channel A VDL reception\"}");
    B(0x7ffff, 19); B(0, 5);
    if (fix) J(",\"Heading\":0.0");
    B(fix ? 0 : 0xffff, 16);
    J(",\"Rate of Turn\":0.000,\"Nav Status\":{\"value\":14,\"name\":\"AIS-SART\"},"
      "\"Special Maneuver Indicator\":{\"value\":0,\"name\":\"Not available\"},"
      "\"Spare\":\"04\"");
    B(0, 16); B(14, 4); B(0, 2);                 /* ROT, statut, manœuvre */
    B(3, 2); B(7, 3); B(0x1f, 5); B(0xff, 8);    /* réservé, spare, réservé, séquence */
    send(4, AIS_SRC, 129038, "AIS Class A Position Report", OJ | OB);

    static const char name[20] = "MOB SIM";
    J(",\"Message ID\":{\"value\":24,\"name\":\"Static data report\"},"
      "\"Repeat Indicator\":{\"value\":0,\"name\":\"Initial\"},"
      "\"User ID\":{\"value\":\"%u\",\"key\":true},\"Name\":\"%s\","
      "\"AIS Transceiver information\":{\"value\":1,\"name\":\"Channel B VDL reception\"}",
      MOB_MMSI, name);
    B(24, 6); B(0, 2); B(MOB_MMSI, 32);
    for (int i = 0; i < 20; i++)                 /* STRING_FIX : bourrage 0xff */
        B(name[i] ? (uint8_t)name[i] : 0xff, 8);
    B(1, 5); B(7, 3); B(0xff, 8);                /* canal B, réservé, séquence */
    send(6, AIS_SRC, 129809, "AIS Class B static data (msg 24 Part A)", OJ | OB);
}

/* --- Ordonnanceur : période de chaque émetteur, en ms. Échéances ABSOLUES
 * (multiples de la période depuis le départ), donc sans dérive. --- */
static struct { void (*fn)(double); double iv; int ais; double next; } SCHED[] = {
    { e_identity, 10000, 0, 0 },     /* identité 60928/126996 (JSON) */
    { e_pos,        250, 0, 0 },     /* 129025 → GLL (Rapid Update : 4 Hz) */
    { e_cogsog,     250, 0, 0 },     /* 129026 → VTG */
    { e_systime,   1000, 0, 0 },     /* 126992 → ZDA */
    { e_gnss,      1000, 0, 0 },     /* 129029 → GGA, RMC */
    { e_dops,      2000, 0, 0 },     /* 129539 → GSA */
    { e_gsv,       5000, 0, 0 },     /* 129540 → GSV */
    { e_heading,    200, 0, 0 },     /* 127250 → HDG/HDM/HDT */
    { e_rot,        500, 0, 0 },     /* 127251 → ROT */
    { e_attitude,   200, 0, 0 },     /* 127257 → XDR */
    { e_sixdof,     200, 0, 0 },     /* 130842 → ROT/XDR (gyromètre) */
    { e_wind,       250, 0, 0 },     /* 130306 → MWV/MWD */
    { e_setdrift,  1000, 0, 0 },     /* 129291 → VDR */
    { e_rudder,     200, 0, 0 },     /* 127245 → RSA */
    { e_stw,        500, 0, 0 },     /* 128259 → VHW */
    { e_log,       2000, 0, 0 },     /* 128275 → VLW */
    { e_temp,      2000, 0, 0 },     /* 130316 → MTW/MDA */
    { e_press,     2000, 0, 0 },     /* 130314 → MDA (+ 130311 en trame) */
    { e_depth,      500, 0, 0 },     /* 128267 → DPT */
    { e_mob,       1000, 0, 0 },     /* 127233 (si déclaré) */
    { e_mob_ais,   3000, 1, 0 },     /* balise AIS-MOB (si déclarée) */
};
#define N_SCHED ((int)(sizeof SCHED / sizeof *SCHED))

/* Attend la prochaine échéance ABSOLUE de la boucle (multiple de tick depuis
 * le départ), au lieu de dormir « tick » après le traitement. Dormir un pas
 * fixe laissait dériver la boucle (pas réel 100 ms + traitement), et les PGN à
 * 250 ms partaient en fait toutes les 300 ms : 3,3 Hz au lieu de 4 Hz. */
static void sleep_until_next_tick(uint64_t start, long tick_ms)
{
    uint64_t now = now_ms();
    uint64_t k = (now - start) / (uint64_t)tick_ms + 1;
    uint64_t due = start + k * (uint64_t)tick_ms;
    if (due > now)
        usleep((useconds_t)((due - now) * 1000));
}

static void usage(const char *p)
{
    fprintf(stderr,
        "Usage : %s [--once] [--duration SEC] [--no-ais] [--tick MS]\n"
        "  --once          émet un exemplaire de chaque PGN puis s'arrête\n"
        "  --duration SEC  s'arrête après SEC secondes (0 = sans fin, défaut)\n"
        "  --no-ais        n'émet pas les PGN AIS\n"
        "  --actisense     émet des TRAMES N2K binaires (format actisense, single-frame\n"
        "                  + fast-packet GNSS/loch/AIS) à piper dans ./ydraw-bridge\n"
        "                  → YDRAW/TCP → qtVlm en N2K\n"
        "  --tick MS       période de la boucle d'émission (défaut 50 ms)\n"
        "  --control FIC   pilotage à chaud, SIX entrées : enabled, hdg, stw, set,\n"
        "                  drift, twd, tws. Relu à chaque changement du fichier ;\n"
        "                  c'est ce que l'interface web écrit. Vitesses en nœuds,\n"
        "                  angles en degrés. TWA, AWA et AWS en découlent.\n"
        "  --state FIC     publie l'état DÉDUIT (cog, sog, twa, awa, aws…) dans ce\n"
        "                  fichier, même format, pour affichage par l'interface web\n"
        "  --actisense-out FIC  émet AUSSI les trames N2K binaires (format actisense)\n"
        "                  dans FIC (typiquement un FIFO lu par ydraw-bridge), en plus\n"
        "                  du JSON sur stdout, depuis le MÊME état bateau\n"
        "  --wind-trace S  déroule S secondes de temps SIMULÉ sans attendre et imprime\n"
        "                  « t;twd;tws;stw » toutes les 10 s (réglage de l'aléa et de\n"
        "                  la polaire, tests). Utilise --control ; puis s'arrête.\n"
        "  --mob-fix SEC   délai d'acquisition GNSS de la balise AIS-MOB (défaut : tiré\n"
        "                  au hasard entre 15 et 45 s). 0 = position émise d'emblée.\n"
        "\nÉmet du JSON façon `analyzer -json` pour tous les PGN compris par\n"
        "n2k-mux + l'identité. Exemple : %s | ./n2k-mux n2k-sim.ini -v\n",
        p, p);
}

int main(int argc, char **argv)
{
    int once = 0, no_ais = 0, actisense = 0;
    double wind_trace = 0;     /* --wind-trace : secondes de temps simulé */
    const char *act_out = NULL; /* --actisense-out : trames N2K en parallèle */
    double duration = 0;       /* secondes ; 0 = sans fin */
    long tick_ms = 50;   /* 200, 250 et 500 ms en sont des multiples exacts */

    for (int i = 1; i < argc; i++) {
        if      (strcmp(argv[i], "--once") == 0)      once = 1;
        else if (strcmp(argv[i], "--no-ais") == 0)    no_ais = 1;
        else if (strcmp(argv[i], "--actisense") == 0) actisense = 1;
        else if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) duration = atof(argv[++i]);
        else if (strcmp(argv[i], "--tick") == 0 && i + 1 < argc)     tick_ms = atol(argv[++i]);
        else if (strcmp(argv[i], "--control") == 0 && i + 1 < argc)  g_ctl_path = argv[++i];
        else if (strcmp(argv[i], "--state") == 0 && i + 1 < argc)    g_state_path = argv[++i];
        else if (strcmp(argv[i], "--wind-trace") == 0 && i + 1 < argc) wind_trace = atof(argv[++i]);
        else if (strcmp(argv[i], "--mob-fix") == 0 && i + 1 < argc)  g_mob_fix_forced = atof(argv[++i]);
        else if (strcmp(argv[i], "--actisense-out") == 0 && i + 1 < argc) act_out = argv[++i];
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) { usage(argv[0]); return 0; }
        else { fprintf(stderr, "option inconnue : %s\n", argv[i]); usage(argv[0]); return 2; }
    }
    if (tick_ms < 10) tick_ms = 10;

    /* --wind-trace : pas de flux NMEA, juste la courbe du vent et de la vitesse
     * surface en temps simulé. Le vent par séquences dure des dizaines de
     * minutes : on ne va pas l'attendre en temps réel pour le régler. */
    if (wind_trace > 0) {
        ctl_refresh();
        printf("t_s;twd;tws_kn;stw_kn\n");
        for (double t = 0; t <= wind_trace; t += 10.0) {
            boat_update(t);
            printf("%.0f;%.1f;%.2f;%.2f\n", t, boat.twd, boat.tws / KN_TO_MS,
                   boat.stw / KN_TO_MS);
        }
        return 0;
    }

    signal(SIGINT, on_int);
    signal(SIGTERM, on_int);
    /* --actisense : trames N2K seules sur stdout (→ ydraw-bridge → qtVlm en N2K),
     * sans en-tête JSON. --actisense-out : second flux, TRAMES N2K, depuis le
     * même état que le JSON. Sur un FIFO, l'ouverture attend le lecteur
     * (ydraw-bridge), lancé avant. Si le lecteur meurt, l'écriture lève SIGPIPE
     * et le simulateur s'arrête : la chaîne le voit et systemd relance tout,
     * plutôt qu'un port 2700 muet. */
    if (actisense) {
        g_json = 0;
        g_bout.fd = STDOUT_FILENO;
    } else if (act_out) {
        g_bout.fd = open(act_out, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (g_bout.fd < 0) {
            fprintf(stderr, "n2k-sim : --actisense-out %s : ouverture impossible\n", act_out);
            return 1;
        }
    }

    /* En-tête analyzer (exigé par n2kd ; le parser le marque is_header). */
    static const char HEADER[] = "{\"version\":\"n2k-sim 1.0\",\"showLookupValues\":true}\n";
    if (g_json)
        ob_put(&g_jout, HEADER, sizeof HEADER - 1);

    /* --once : un exemplaire de chaque PGN, identité d'abord (sinon les premiers
     * instruments sont rejetés), avec les réglages de --control aussi. */
    uint64_t start = now_ms();
    int was_enabled = 1;
    double last_state_ms = -1e9;
    do {
        double el = (double)(now_ms() - start);     /* ms écoulées */
        if (!once && duration > 0 && el >= duration * 1000.0) break;
        double t = once ? 0.0 : el / 1000.0;         /* secondes (phase) */

        ctl_refresh();                               /* --control : relecture */
        boat_update(t);                              /* avance la position/cap */

        /* état déduit publié ~2 fois par seconde (affichage web) */
        if (once || el - last_state_ms >= 500.0) { state_write(); last_state_ms = el; }

        /* Porte « enabled » : désactivé, le simulateur n'émet RIEN. La chaîne
         * reste debout (kplex, n2kd, web) et le daemon publie un âge de dernier
         * message qui grandit — l'interface affiche FLUX MORT, ce qui est la
         * bonne lecture. À la réactivation on redonne l'en-tête analyzer, dont
         * n2kd a besoin s'il a démarré entre-temps. */
        if (!g_ctl.enabled) {
            was_enabled = 0;
            if (!once) sleep_until_next_tick(start, tick_ms);
            continue;
        }
        if (!was_enabled && g_json)
            ob_put(&g_jout, HEADER, sizeof HEADER - 1);
        was_enabled = 1;

        for (int i = 0; i < N_SCHED; i++) {
            if ((SCHED[i].ais && no_ais) || (!once && el < SCHED[i].next))
                continue;
            SCHED[i].fn(t);
            /* sans dérive : on avance l'échéance d'une période, pas « maintenant
             * + période » ; très en retard (reprise après désactivation), on recale */
            SCHED[i].next += SCHED[i].iv;
            if (SCHED[i].next < el)
                SCHED[i].next = el + SCHED[i].iv;
        }
        ob_flush(&g_jout);                           /* le cycle part d'un bloc */
        ob_flush(&g_bout);
        if (!once) sleep_until_next_tick(start, tick_ms);
    } while (!once && !g_stop);
    ob_flush(&g_jout);                               /* sortie de boucle par break/continue */
    ob_flush(&g_bout);
    return 0;
}
