/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * stats.h — Statistiques de trafic NMEA 2000 (débit + charge de bus estimée).
 *
 * Le daemon est EN AVAL de `analyzer -json` : il voit des messages PGN déjà
 * réassemblés, pas les trames CAN brutes. La charge du bus est donc ESTIMÉE :
 *   - on compte les messages par PGN (exact) ;
 *   - on estime le nombre de trames CAN par message (1 si single-frame, sinon
 *     fast-packet : 1 + ceil((octets-6)/7), via une table compacte des PGN
 *     fast-packet courants ; défaut = 1 trame) ;
 *   - charge ≈ trames/s × ~130 bits / 250000 bit/s.
 * Précision typique de l'ordre de ±15 % ; pour une mesure exacte il faudrait
 * compter les trames brutes en amont d'`analyzer`.
 *
 * Fenêtre glissante : les débits sont calculés sur l'intervalle écoulé depuis
 * le dernier reset (stats_reset / stats_write). zéro allocation dynamique.
 */

#ifndef N2KMUX_STATS_H
#define N2KMUX_STATS_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define STATS_MAX_PGNS        128
#define STATS_MAX_TYPES        48      /* types de phrases 0183 distincts */
#define STATS_BUS_BPS         250000   /* NMEA 2000 : 250 kbit/s */
#define STATS_BITS_PER_FRAME  130      /* trame CAN étendue ~130 bits (approx) */
/* Charge MESURÉE : bits sur le fil d'une trame CAN 2.0B = SOF..EOF (64) + données
 * (8×DLC) + IFS (3). Nominal hors bit-stuffing (qui ajoute ~0-15 % réels). */
#define STATS_CAN_FRAME_OVERHEAD 67
/* Référence de la jauge 0183 : liaison série rapide (0183-HS). À 4800 bauds, un
 * bateau équipé affichait toujours 100 %, alors que la sortie est en TCP. */
#define STATS_0183_REF_BAUD   38400

typedef struct {
    int           pgn;
    unsigned long count;   /* messages dans la fenêtre courante */
    unsigned long total;   /* messages depuis le début */
} stats_pgn_t;

typedef struct {
    char          type[4]; /* type de phrase 0183, ex. "GLL" */
    unsigned long count;   /* phrases dans la fenêtre courante */
    unsigned long total;
} stats_type_t;

typedef struct {
    uint64_t      window_start;        /* début de la fenêtre (ms) */
    uint64_t      started;             /* démarrage : publié en âge (up_s) */
    /* Dernier message reçu, toutes sources confondues. Horodatage ABSOLU : il
     * survit aux resets de fenêtre. Publié en âge dans le JSON, pour qu'un
     * consommateur distingue « chaîne vivante à 0 msg/s » de « chaîne morte ». */
    uint64_t      last_msg;
    bool          have_msg;

    /* entrée NMEA 2000 */
    unsigned long msgs;                /* messages dans la fenêtre */
    unsigned long frames;              /* trames CAN estimées dans la fenêtre */
    /* charge MESURÉE : alimentée par les vraies trames CAN (socketcan). Si
     * meas_frames > 0, la charge/fréquence trames est exacte plutôt qu'estimée. */
    unsigned long      meas_frames;    /* trames CAN exactes dans la fenêtre */
    unsigned long long meas_bits;      /* bits sur le bus (67 + 8×DLC par trame) */
    stats_pgn_t   pgns[STATS_MAX_PGNS];
    int           n_pgns;

    /* sortie NMEA 0183 (après throttle) */
    unsigned long out_sent;            /* phrases émises dans la fenêtre */
    unsigned long out_bytes;           /* octets émis dans la fenêtre */
    stats_type_t  types[STATS_MAX_TYPES];
    int           n_types;
} stats_t;

/* Réinitialise tout (y compris les totaux). */
void stats_init(stats_t *s, uint64_t now);

/* Réinitialise la fenêtre (garde les totaux par PGN). */
void stats_reset(stats_t *s, uint64_t now);

/* Enregistre un message d'un PGN (trames estimées en interne). `now` sert à
 * horodater le dernier message reçu (détection de flux mort). */
void stats_observe(stats_t *s, int pgn, uint64_t now);

/* Âge du dernier message reçu, en secondes. -1 si aucun message depuis le
 * démarrage. Sert à détecter un flux mort (le débit seul ne suffit pas : une
 * fenêtre sans message et une chaîne coupée donnent tous deux 0 msg/s). */
double stats_last_msg_age_s(const stats_t *s, uint64_t now);

/* Enregistre une trame CAN RÉELLE (DLC exact) pour la charge mesurée. À appeler
 * depuis une source socketcan ; bascule la charge d'« estimée » à « mesurée ». */
void stats_observe_frame(stats_t *s, int dlc);

/* Enregistre une phrase 0183 émise (type "GLL"… + nb d'octets). */
void stats_observe_out(stats_t *s, const char *type, size_t bytes);

/* Bande passante seule : compte la phrase pour la charge 0183 mais SANS
 * incrémenter le compteur du type. À utiliser pour les pages supplémentaires
 * d'une rafale paginée (pages 2..N d'un GSV) → l'intervalle par type reflète
 * la rafale et non chaque page. */
void stats_observe_out_bytes(stats_t *s, size_t bytes);

/* Nombre de trames CAN estimé pour un PGN (1 par défaut / single-frame). */
int  stats_frames_for(int pgn);

/* Débits N2K de la fenêtre courante (sans reset). Tout pointeur peut être NULL. */
void stats_summary(const stats_t *s, uint64_t now,
                   double *msg_per_s, double *frames_per_s, double *load_pct);

/* Débits 0183 de la fenêtre (sans reset). Charge = % d'une liaison à
 * STATS_0183_REF_BAUD ; l'AIS, ajouté en aval par n2kd et kplex, n'y est pas. */
void stats_summary_out(const stats_t *s, uint64_t now,
                       double *sent_per_s, double *bytes_per_s, double *load_pct);

/* Sérialise l'état en JSON (sans reset). Retourne la longueur, ou -1. */
int  stats_to_json(const stats_t *s, char *buf, size_t sz, uint64_t now);

/* Écrit le JSON dans `path` de façon atomique (tmp+rename) PUIS reset la
 * fenêtre. Crée au mieux le répertoire parent. Retourne 0 / -1. */
int  stats_write(stats_t *s, const char *path, uint64_t now);

#endif /* N2KMUX_STATS_H */
