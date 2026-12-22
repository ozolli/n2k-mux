/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * nmea0183.c — Implémentation du générateur de phrases NMEA 0183.
 *
 * Une phrase = nmea_begin + nmea_add(spec, …) + nmea_end. La chaîne `spec`
 * décrit les champs (cf. nmea0183.h) : chaque constructeur tient en une ligne
 * au lieu d'une suite d'appels champ par champ. Chaque champ est écrit d'un
 * seul vsnprintf directement dans le tampon, borné (drapeau `ok` levé en cas
 * de dépassement). Un champ absent se traduit par une virgule seule. Le
 * checksum est le XOR des octets entre '$' et '*'.
 */

#include "nmea0183.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static void put(nmea_t *s, const char *fmt, ...)
{
    if (!s->ok)
        return;
    va_list va;
    va_start(va, fmt);
    int w = vsnprintf(s->buf + s->len, sizeof s->buf - s->len, fmt, va);
    va_end(va);
    if (w < 0 || (size_t)w >= sizeof s->buf - s->len) {
        s->ok = false;
        s->buf[s->len] = '\0';
    } else {
        s->len += (size_t)w;
    }
}

/* Écriture brute, sans formatage : virgules, caractères, chaînes. Le chemin
 * le plus fréquent ; passer par vsnprintf ici coûtait 3,5 % de CPU au daemon. */
static void raw(nmea_t *s, const char *t, size_t n)
{
    if (!s->ok)
        return;
    if (s->len + n >= sizeof s->buf) {
        s->ok = false;
        return;
    }
    memcpy(s->buf + s->len, t, n);
    s->len += n;
    s->buf[s->len] = '\0';
}

static void raw_c(nmea_t *s, int c)
{
    char t[2] = { ',', (char)c };
    raw(s, t, c ? 2 : 1);
}

void nmea_begin(nmea_t *s, const char *talker, const char *type)
{
    s->len = 0;
    s->ok  = true;
    s->buf[0] = '\0';
    raw(s, "$", 1);
    if (talker)
        raw(s, talker, strnlen(talker, 2));
    raw(s, type, strlen(type));
}

unsigned char nmea_checksum(const char *sentence)
{
    unsigned char ck = 0;
    const char *p = sentence;
    if (*p == '$' || *p == '!')
        p++;
    for (; *p && *p != '*'; p++)
        ck ^= (unsigned char)*p;
    return ck;
}

const char *nmea_end(nmea_t *s)
{
    if (!s->ok)
        return NULL;
    static const char HEX[] = "0123456789ABCDEF";
    unsigned char ck = nmea_checksum(s->buf);
    char t[5] = { '*', HEX[ck >> 4], HEX[ck & 15], '\r', '\n' };
    raw(s, t, sizeof t);
    return s->ok ? s->buf : NULL;
}

/* Réel à n décimales. Deux textes que l'arrondi fabrique sont corrigés : « -0.0 »
 * (perd son signe) et, pour un cap ou un angle, « 360.0 » (359,97° → 0.0). */
static void field_real(nmea_t *s, double v, int n, bool angle)
{
    size_t at = s->len;
    if (isnan(v)) {
        raw_c(s, 0);
        return;
    }
    put(s, ",%.*f", n, v);
    char *t = s->buf + at + 1;
    if (!s->ok)
        return;
    if (signbit(v) && v > -1.0 && !t[strspn(t, "-0.")]) {
        memmove(t, t + 1, strlen(t));
        s->len--;
    } else if (angle && v >= 359.0 && strncmp(t, "360", 3) == 0) {
        s->len = at;
        put(s, ",%.*f", n, 0.0);
    }
}

/* Angle → "d…dmm.mmmm,H" : `dw` chiffres de degrés, hémisphère `pos`/`neg`.
 * L'arrondi se fait sur l'angle ENTIER, en dix-millièmes de minute, AVANT de
 * séparer degrés et minutes. Arrondir les minutes seules sortait « 60.0000 »
 * (47,99999999° → 4760.0000 au lieu de 4800.0000), valeur invalide en 0183. */
static void field_angle(nmea_t *s, double v, int dw, char pos, char neg)
{
    if (isnan(v)) {
        raw(s, ",,", 2);
        return;
    }
    long long u = llround((v < 0 ? -v : v) * 600000.0);   /* 1e-4 minute */
    put(s, ",%0*lld%02lld.%04lld,%c", dw, u / 600000 % 1000, u % 600000 / 10000,
        u % 600000 % 10000, v >= 0 ? pos : neg);
}

/* Heure UTC → "hhmmss.ss" (ou champ vide si hh < 0). Les secondes sont
 * TRONQUÉES au centième, pas arrondies : 59,996 s donnait « 60.00 », invalide,
 * et reporter la retenue sur la minute ferait déborder l'heure et la date à
 * minuit. Un centième de moins est sans conséquence. */
static void field_time(nmea_t *s, int hh, int mm, double ss)
{
    if (hh < 0) {
        raw_c(s, 0);
        return;
    }
    long long cs = (long long)floor(ss * 100.0 + 1e-6);
    if (cs < 0)    cs = 0;
    if (cs > 5999) cs = 5999;
    put(s, ",%02d%02d%02lld.%02lld", hh % 100, mm % 100, cs / 100, cs % 100);
}

static void vadd(nmea_t *s, const char *spec, va_list *va)
{
    for (const char *p = spec; *p; p++) {
        double v;
        int n;
        switch (*p) {
        case 'f':                           /* réel, N décimales */
        case 'g':                           /* idem, angle : jamais 360 */
            v = va_arg(*va, double);
            n = p[1] - '0';
            field_real(s, v, n, *p == 'g');
            p++;
            break;
        case 'r':                           /* réel arrondi, entier sur N chiffres */
            v = va_arg(*va, double);
            n = *++p - '0';
            if (isnan(v)) raw_c(s, 0); else put(s, ",%0*d", n, (int)lround(v));
            break;
        case 'w':                           /* entier sur N chiffres */
            n = va_arg(*va, int);
            put(s, ",%0*d", *++p - '0', n);
            break;
        case 'i':
            put(s, ",%d", va_arg(*va, int));
            break;
        case 'c':                           /* caractère, 0 → vide */
            raw_c(s, va_arg(*va, int));
            break;
        case '=':                           /* caractère fixe */
            raw_c(s, *++p);
            break;
        case 's': {
            const char *t = va_arg(*va, const char *);
            raw_c(s, 0);
            if (t) raw(s, t, strlen(t));
            break;
        }
        case 'e':
            raw_c(s, 0);
            break;
        case 'E':                           /* signé → « magnitude,E|W » */
            v = va_arg(*va, double);
            if (isnan(v)) raw(s, ",,", 2); else put(s, ",%.1f,%c", v < 0 ? -v : v, v >= 0 ? 'E' : 'W');
            break;
        case 'a':
            field_angle(s, va_arg(*va, double), 2, 'N', 'S');
            break;
        case 'o':
            field_angle(s, va_arg(*va, double), 3, 'E', 'W');
            break;
        case 't': {
            int hh = va_arg(*va, int), mm = va_arg(*va, int);
            field_time(s, hh, mm, va_arg(*va, double));
            break;
        }
        case 'd': {                         /* date ddmmyy, imposée par RMC */
            int d = va_arg(*va, int), mo = va_arg(*va, int), y = va_arg(*va, int);
            /* bornage par modulo : rassure -Wformat-truncation sans changer le
             * résultat sur des dates valides */
            if (d > 0 && mo > 0 && y > 0) put(s, ",%02d%02d%02d", d % 100, mo % 100, y % 100);
            else raw_c(s, 0);
            break;
        }
        }
    }
}

void nmea_add(nmea_t *s, const char *spec, ...)
{
    va_list va;
    va_start(va, spec);
    vadd(s, spec, &va);
    va_end(va);
}

const char *nmea_fmt(nmea_t *s, const char *talker, const char *type, const char *spec, ...)
{
    va_list va;
    va_start(va, spec);
    nmea_begin(s, talker, type);
    vadd(s, spec, &va);
    va_end(va);
    return nmea_end(s);
}

/* ---- constructeurs de phrases ----
 * Statut 'A' et mode 'A' seulement si la donnée existe : annoncer « valide » sur
 * un champ vide invite le consommateur à garder une valeur qu'on n'a pas. */

const char *nmea_hdg(nmea_t *s, const char *talker,
                     double heading_mag, double deviation, double variation)
{
    return nmea_fmt(s, talker, "HDG", "g1EE", heading_mag, deviation, variation);
}

const char *nmea_hdt(nmea_t *s, const char *talker, double heading_true)
{
    return nmea_fmt(s, talker, "HDT", "g1=T", heading_true);
}

const char *nmea_hdm(nmea_t *s, const char *talker, double heading_mag)
{
    return nmea_fmt(s, talker, "HDM", "g1=M", heading_mag);
}

const char *nmea_vtg(nmea_t *s, const char *talker,
                     double cog_true, double cog_mag, double sog_knots)
{
    /* mode final : autonome, ou « non valide » si rien n'est connu */
    bool any = !isnan(cog_true) || !isnan(cog_mag) || !isnan(sog_knots);
    return nmea_fmt(s, talker, "VTG", "g1=Tg1=Mf1=Nf1=Kc", cog_true, cog_mag, sog_knots,
                    sog_knots * 1.852, any ? 'A' : 'N');
}

const char *nmea_gll(nmea_t *s, const char *talker,
                     double lat, double lon, int hh, int mm, double ss)
{
    /* statut, puis mode : autonome ou non valide */
    bool valid = !isnan(lat) && !isnan(lon);
    return nmea_fmt(s, talker, "GLL", "aotcc", lat, lon, hh, mm, ss,
                    valid ? 'A' : 'V', valid ? 'A' : 'N');
}

const char *nmea_gga(nmea_t *s, const char *talker, int hh, int mm, double ss,
                     double lat, double lon, int quality, int num_sats,
                     double hdop, double altitude, double geoidal_sep)
{
    /* les deux derniers champs (âge et station DGPS) restent vides */
    return nmea_fmt(s, talker, "GGA", "taoiw2f1f1=Mf1=Mee", hh, mm, ss, lat, lon,
                    isnan(lat) || isnan(lon) ? 0 : quality, num_sats, hdop, altitude, geoidal_sep);
}

const char *nmea_gsa(nmea_t *s, const char *talker,
                     char mode, int fix, double pdop, double hdop, double vdop)
{
    /* 12 PRN de satellites vides : le 129539 ne les porte pas */
    return nmea_fmt(s, talker, "GSA", "cieeeeeeeeeeeef1f1f1", mode, fix, pdop, hdop, vdop);
}

const char *nmea_gsv(nmea_t *s, const char *talker,
                     int total, int index, int in_view,
                     const int *prn, const double *elev,
                     const double *azim, const double *snr, int nsat)
{
    nmea_begin(s, talker, "GSV");
    nmea_add(s, "iiw2", total, index, in_view);
    for (int i = 0; i < nsat; i++)
        nmea_add(s, "w2r2r3r2", prn[i], elev[i], azim[i], snr[i]);
    return nmea_end(s);
}

const char *nmea_mwv(nmea_t *s, const char *talker,
                     double angle, char reference, double speed, char unit)
{
    return nmea_fmt(s, talker, "MWV", "g1cf1cc", angle, reference, speed, unit,
                    isnan(angle) || isnan(speed) ? 'V' : 'A');
}

const char *nmea_mwd(nmea_t *s, const char *talker,
                     double dir_true, double dir_mag, double speed_knots)
{
    return nmea_fmt(s, talker, "MWD", "g1=Tg1=Mf1=Nf1=M", dir_true, dir_mag, speed_knots,
                    speed_knots / 1.943844);
}

const char *nmea_vdr(nmea_t *s, const char *talker,
                     double dir_true, double dir_mag, double drift_knots)
{
    return nmea_fmt(s, talker, "VDR", "g1=Tg1=Mf1=N", dir_true, dir_mag, drift_knots);
}

const char *nmea_dpt(nmea_t *s, const char *talker, double depth, double offset)
{
    return nmea_fmt(s, talker, "DPT", "f1f1", depth, offset);
}

const char *nmea_mtw(nmea_t *s, const char *talker, double temp_c)
{
    return nmea_fmt(s, talker, "MTW", "f1=C", temp_c);
}

const char *nmea_rot(nmea_t *s, const char *talker, double rate)
{
    return nmea_fmt(s, talker, "ROT", "f1c", rate, isnan(rate) ? 'V' : 'A');
}

const char *nmea_rsa(nmea_t *s, const char *talker, double starboard, double port)
{
    return nmea_fmt(s, talker, "RSA", "f1cf1c", starboard, isnan(starboard) ? 'V' : 'A',
                    port, isnan(port) ? 'V' : 'A');
}

const char *nmea_vhw(nmea_t *s, const char *talker,
                     double heading_true, double heading_mag, double speed_knots)
{
    return nmea_fmt(s, talker, "VHW", "f1=Tf1=Mf1=Nf1=K", heading_true, heading_mag,
                    speed_knots, speed_knots * 1.852);
}

const char *nmea_vlw(nmea_t *s, const char *talker,
                     double total_water_nm, double trip_water_nm)
{
    /* champs sol (cumul + trajet) laissés vides : distance dans l'eau seule */
    return nmea_fmt(s, talker, "VLW", "f1=Nf1=Neeee", total_water_nm, trip_water_nm);
}

/* Aucun des axes : pas de phrase. Un "$IIXDR*hh" sans le moindre champ
 * n'apporte rien et son type n'est même pas extractible. */
const char *nmea_xdr_attitude(nmea_t *s, const char *talker,
                              double pitch, double roll)
{
    if (isnan(pitch) && isnan(roll))
        return NULL;
    nmea_begin(s, talker, "XDR");
    if (!isnan(pitch)) nmea_add(s, "=Af1=Ds", pitch, "PTCH");
    if (!isnan(roll))  nmea_add(s, "=Af1=Ds", roll, "ROLL");
    return nmea_end(s);
}

/* Type « G » (transducteur générique), unité VIDE : aucune ne convient en 0183. */
const char *nmea_xdr_rates(nmea_t *s, const char *talker,
                           double roll_rate, double pitch_rate, double yaw_rate)
{
    if (isnan(roll_rate) && isnan(pitch_rate) && isnan(yaw_rate))
        return NULL;
    static const char *ID[3] = { "RRATE", "PRATE", "YRATE" };
    const double v[3] = { roll_rate, pitch_rate, yaw_rate };
    nmea_begin(s, talker, "XDR");
    for (int i = 0; i < 3; i++)
        if (!isnan(v[i]))
            nmea_add(s, "=Gf2es", v[i], ID[i]);
    return nmea_end(s);
}

/* Pression (inHg, bar), température d'air ; le reste vide : température d'eau,
 * humidités, point de rosée, vent (directions vraie/magnétique, nœuds, m/s). */
const char *nmea_mda(nmea_t *s, const char *talker,
                     double pressure_bar, double air_temp_c)
{
    return nmea_fmt(s, talker, "MDA", "f4=If4=Bf1=Ce=Ceee=Ce=Te=Me=Ne=M",
                    pressure_bar * 29.529983,
                    pressure_bar, air_temp_c);
}

/* Dernier champ : indicateur de mode (NMEA 2.3+). */
const char *nmea_rmc(nmea_t *s, const char *talker, int hh, int mm, double ss,
                     bool valid, double lat, double lon,
                     double sog_knots, double cog_true,
                     int day, int month, int year, double variation)
{
    valid = valid && !isnan(lat) && !isnan(lon);
    return nmea_fmt(s, talker, "RMC", "tcaof1g1dEc", hh, mm, ss, valid ? 'A' : 'V',
                    lat, lon, sog_knots, cog_true, day, month, year, variation,
                    valid ? 'A' : 'N');
}

/* Fuseau local (heures, minutes) : 00,00. */
const char *nmea_zda(nmea_t *s, const char *talker,
                     int hh, int mm, double ss, int day, int month, int year)
{
    return nmea_fmt(s, talker, "ZDA", "tw2w2w4w2w2", hh, mm, ss, day, month, year, 0, 0);
}
