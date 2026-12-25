/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * aisdedup.h — Déduplication/fusion AIS par MMSI (mode --ais-json du daemon).
 *
 * Deux récepteurs AIS (em-trak + DataHub) voient en partie les MÊMES navires
 * (même MMSI) → sans filtrage, chaque cible apparaîtrait en double dans qtVlm.
 * Ce module, en amont de n2kd (qui encode le VDM), ne laisse passer qu'UNE
 * source par MMSI : la plus prioritaire (ordre de la règle [priority] en mode
 * fusion, ex. "129039 = fusion: AIS, DH" → em-trak avant DataHub) parmi celles
 * vues récemment. Une source vue seule fournit donc ses cibles (union) ; quand
 * deux sources voient une cible, la prioritaire gagne ; si elle se tait au-delà
 * du timeout, l'autre prend le relais.
 *
 * Travaille au niveau JSON (le MMSI = champ "User ID" est en clair), pas au
 * niveau VDM. Stockage fixe, zéro allocation dynamique.
 */

#ifndef N2KMUX_AISDEDUP_H
#define N2KMUX_AISDEDUP_H

#include "config.h"
#include "registry.h"
#include <stdint.h>
#include <stdbool.h>

#define AIS_MAX_OBS         2048      /* (MMSI, src) suivis simultanément */
/* Délais de bascule par cible, un par famille de messages. Un délai unique de
 * 10 min (cadence statique) valait aussi pour les positions : un em-trak éteint
 * privait qtVlm des positions du DataHub pendant 10 minutes. */
#define AIS_POS_TIMEOUT     200000u   /* position : > 3 min, cadence au mouillage */
#define AIS_STATIC_TIMEOUT  600000u   /* fiche statique et reste : > 6 min */
/* Récepteur muet, TOUS PGN confondus : il perd aussitôt sa priorité sur toutes
 * ses cibles. À tort (récepteur vivant mais silencieux), sans dommage : la cible
 * passe par l'autre source, sous le même MMSI. */
#define AIS_RX_TIMEOUT       30000u

/* Familles de messages, suivies séparément : recevoir la fiche statique d'une
 * cible ne prouve pas qu'on reçoit sa position. */
typedef enum { AIS_KIND_POS = 0, AIS_KIND_STATIC, AIS_KIND_OTHER, AIS_KINDS } ais_kind_t;

typedef struct {
    uint32_t mmsi;
    int      src;
    uint64_t t;             /* dernier passage, toutes familles (ms) */
    uint64_t tk[AIS_KINDS]; /* dernier passage par famille (ms) */
    bool     has[AIS_KINDS];
    bool     used;
} ais_obs_t;

typedef struct {
    const config_t   *cfg;
    const registry_t *reg;
    unsigned          timeout_ms[AIS_KINDS];
    uint64_t          rx[256];     /* dernier message de chaque adresse, tous PGN */
    ais_obs_t         obs[AIS_MAX_OBS];
} aisdedup_t;

void aisdedup_init(aisdedup_t *a, const config_t *cfg, const registry_t *reg);

/* Impose un même délai de bascule à toutes les familles (0 = défauts). */
void aisdedup_set_timeout(aisdedup_t *a, unsigned timeout_ms);

/* Signale un message quelconque (AIS ou non) de l'adresse `src` : le récepteur
 * est vivant. À appeler pour tout le flux. */
void aisdedup_heard(aisdedup_t *a, int src, uint64_t now);

/* true si ce PGN est un message AIS (à dédupliquer). */
bool aisdedup_is_ais(int pgn);

/*
 * Enregistre (mmsi, src) à l'instant now et retourne true si cette source est
 * la source RETENUE pour ce MMSI (donc à transmettre), false sinon.
 */
bool aisdedup_accept(aisdedup_t *a, int pgn, uint32_t mmsi, int src, uint64_t now);

#endif /* N2KMUX_AISDEDUP_H */
