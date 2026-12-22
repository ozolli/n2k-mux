/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * nmea0183.h — Générateur de phrases NMEA 0183 (+ checksum).
 *
 * Module (c). Deux couches :
 *   1. Noyau : assemblage d'une phrase "$ttSSS,champ,champ,...*hh\r\n",
 *      calcul du checksum XOR, formateurs de champs (flottants, lat/lon,
 *      heure, entiers zéro-paddés).
 *   2. Constructeurs de phrases prêts à l'emploi pour la table de conversion
 *      PGN → 0183 (HDG, HDT, HDM, VTG, GLL, MWV, DPT, MTW, ROT, RSA, VHW,
 *      XDR, MDA, ZDA).
 *
 * Comme le reste du projet : zéro allocation dynamique. L'appelant fournit un
 * `nmea_t` (buffer fixe). Les constructeurs retournent un pointeur vers la
 * phrase complète (terminée par CRLF, prête à écrire sur le flux 0183) ou NULL
 * en cas de dépassement.
 *
 * Convention "valeur absente" : passer NMEA_NA (NaN) pour un champ flottant
 * laisse ce champ vide dans la phrase. Pour l'heure, hh < 0 = champ vide.
 * Variation/déviation : valeur SIGNÉE, Est positif → magnitude + 'E'/'W'.
 */

#ifndef N2KMUX_NMEA0183_H
#define N2KMUX_NMEA0183_H

#include <stdbool.h>
#include <stddef.h>
#include <math.h>

/* Phrase 0183 standard : 82 octets max (CRLF inclus). Marge de sécurité. */
#define NMEA_MAX_LEN   100

/* Sentinelle "champ flottant absent". */
#define NMEA_NA        ((double)NAN)

/* Talker par défaut (qtVlm ignore le talker ; II = Integrated Instruments). */
#define NMEA_TALKER    "II"

/* Phrase en cours de construction (fournie par l'appelant). */
typedef struct {
    char   buf[NMEA_MAX_LEN];
    size_t len;     /* longueur courante (avant *hh\r\n) */
    bool   ok;      /* false si un dépassement a eu lieu */
} nmea_t;

/* ---- Noyau ---- */

/* Démarre une phrase : "$" + talker (2 car.) + type. Réinitialise s. */
void nmea_begin(nmea_t *s, const char *talker, const char *type);

/* Ajoute des champs (chacun préfixé d'une virgule), décrits par `spec`, un
 * code par champ, les valeurs suivant dans l'ordre :
 *   fN  réel (double) à N décimales ; NaN → champ vide ; jamais « -0.0 »
 *   gN  comme fN, pour un cap ou un angle : l'arrondi à 360 donne 0
 *   rN  réel (double) arrondi, en entier sur N chiffres ; NaN → vide
 *   wN  entier (int) sur N chiffres          i  entier (int)
 *   c   caractère (int ; 0 → vide)           =x caractère fixe x (sans valeur)
 *   s   chaîne (NULL → vide)                 e  champ vide (sans valeur)
 *   E   réel signé (double) → « magnitude,E|W » à 1 décimale ; NaN → « ,, »
 *   a   latitude « ddmm.mmmm,N|S »,  o  longitude « dddmm.mmmm,E|W » (double)
 *   t   heure « hhmmss.ss » (int hh, int mm, double ss) ; hh < 0 → vide
 *   d   date « ddmmyy » (int jour, mois, année) ; une valeur ≤ 0 → vide */
void nmea_add(nmea_t *s, const char *spec, ...);

/* nmea_begin + nmea_add + nmea_end : une phrase complète, ou NULL. */
const char *nmea_fmt(nmea_t *s, const char *talker, const char *type, const char *spec, ...);

/* Termine la phrase : ajoute "*hh\r\n". Retourne s->buf, ou NULL si dépassement. */
const char *nmea_end(nmea_t *s);

/* Checksum XOR des octets entre '$' (exclu) et '*'/fin (exclu). */
unsigned char nmea_checksum(const char *sentence);

/* ---- Constructeurs de phrases (retournent s->buf complet, ou NULL) ---- */

/* Cap : magnétique + déviation + variation (signées, Est +). */
const char *nmea_hdg(nmea_t *s, const char *talker,
                     double heading_mag, double deviation, double variation);
/* Cap vrai / cap magnétique seuls. */
const char *nmea_hdt(nmea_t *s, const char *talker, double heading_true);
const char *nmea_hdm(nmea_t *s, const char *talker, double heading_mag);

/* Route/vitesse fond : COG vrai, COG magnétique, SOG (nœuds). km/h calculé. */
const char *nmea_vtg(nmea_t *s, const char *talker,
                     double cog_true, double cog_mag, double sog_knots);

/* Position : lat/lon en degrés décimaux (Nord/Est +), heure UTC. */
const char *nmea_gll(nmea_t *s, const char *talker,
                     double lat, double lon, int hh, int mm, double ss);

/* Position GNSS complète : heure UTC, lat/lon, qualité de fix (0/1/2),
 * nb satellites, HDOP, altitude (m), séparation géoïdale (m). */
const char *nmea_gga(nmea_t *s, const char *talker, int hh, int mm, double ss,
                     double lat, double lon, int quality, int num_sats,
                     double hdop, double altitude, double geoidal_sep);

/* DOP & satellites actifs : mode 'A'/'M', type de fix (1/2/3), puis PDOP/HDOP/
 * VDOP. Les 12 champs de PRN sont laissés vides (non portés par le PGN 129539). */
const char *nmea_gsa(nmea_t *s, const char *talker,
                     char mode, int fix, double pdop, double hdop, double vdop);

/* Satellites en vue (une phrase d'une page) : total de phrases, index (1-based),
 * nb total de satellites en vue, puis `nsat` (1..4) quadruplets
 * PRN / élévation (deg) / azimut (deg) / SNR (dB). Champs NaN → vides. */
const char *nmea_gsv(nmea_t *s, const char *talker,
                     int total, int index, int in_view,
                     const int *prn, const double *elev,
                     const double *azim, const double *snr, int nsat);

/* Vent : angle (deg), reference 'R' (apparent) ou 'T' (vrai), vitesse,
 * unite 'N' (nœuds) / 'K' (km/h) / 'M' (m/s). */
const char *nmea_mwv(nmea_t *s, const char *talker,
                     double angle, char reference, double speed, char unit);

/* Direction/vitesse du vent vrai/sol : direction vraie et/ou magnétique (deg)
 * + vitesse (nœuds, m/s calculée). Une direction NMEA_NA laisse son champ vide :
 * le PGN 130306 porte soit l'une soit l'autre selon sa référence. */
const char *nmea_mwd(nmea_t *s, const char *talker,
                     double dir_true, double dir_mag, double speed_knots);

/* Courant (set & drift) : direction du courant vraie + magnétique (deg) +
 * vitesse (nœuds). Une seule des deux directions est en général connue ;
 * l'autre, NMEA_NA, laisse son champ vide. */
const char *nmea_vdr(nmea_t *s, const char *talker,
                     double dir_true, double dir_mag, double drift_knots);

/* Profondeur sous capteur (m) + offset capteur→surface/quille (m). */
const char *nmea_dpt(nmea_t *s, const char *talker, double depth, double offset);

/* Température eau (°C). */
const char *nmea_mtw(nmea_t *s, const char *talker, double temp_c);

/* Taux de giration (deg/min, tribord +). */
const char *nmea_rot(nmea_t *s, const char *talker, double rate);

/* Angle de barre : tribord + bâbord (deg). Bâbord NMEA_NA → champ vide. */
const char *nmea_rsa(nmea_t *s, const char *talker, double starboard, double port);

/* Vitesse/cap surface : cap vrai, cap mag, vitesse surface (nœuds). */
const char *nmea_vhw(nmea_t *s, const char *talker,
                     double heading_true, double heading_mag, double speed_knots);

/* Distance parcourue dans l'eau : cumul + trajet depuis reset (milles
 * nautiques). Les deux champs sol restent vides (NMEA <3.0, water only). */
const char *nmea_vlw(nmea_t *s, const char *talker,
                     double total_water_nm, double trip_water_nm);

/* XDR attitude : pitch + roll (deg). Chaque champ NMEA_NA est omis. */
const char *nmea_xdr_attitude(nmea_t *s, const char *talker,
                              double pitch, double roll);

/* XDR vitesses angulaires (roulis, tangage, lacet) en DEGRÉS PAR SECONDE,
 * une phrase, trois quadruplets. Type « G » (générique) et unité VIDE : la
 * norme 0183 n'a pas de code d'unité pour une vitesse angulaire, et annoncer
 * « D » (degrés) serait faux. Identifiants RRATE / PRATE / YRATE. Chaque champ
 * NMEA_NA est omis ; aucune phrase si les trois manquent. */
const char *nmea_xdr_rates(nmea_t *s, const char *talker,
                           double roll_rate, double pitch_rate, double yaw_rate);

/* Composite météo : pression (bar, inHg calculé) + température air (°C). */
const char *nmea_mda(nmea_t *s, const char *talker,
                     double pressure_bar, double air_temp_c);

/* Position/vitesse/route recommandées (la phrase la plus consommée) : heure,
 * validité, lat/lon, SOG (nœuds), COG vrai, date, variation magnétique signée
 * (Est +), indicateur de mode. `valid` false → statut 'V' et mode 'N'. */
const char *nmea_rmc(nmea_t *s, const char *talker, int hh, int mm, double ss,
                     bool valid, double lat, double lon,
                     double sog_knots, double cog_true,
                     int day, int month, int year, double variation);

/* Date/heure UTC. */
const char *nmea_zda(nmea_t *s, const char *talker,
                     int hh, int mm, double ss, int day, int month, int year);

#endif /* N2KMUX_NMEA0183_H */
