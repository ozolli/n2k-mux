/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * web.c — n2k-mux-web : interface de gestion web (État, Données, Appareils, Simulateur).
 *
 * Mini serveur HTTP zéro-dépendance (C11) servant une SPA + des points d'API :
 *   GET  /              → page unique (src/web_page.html, embarquée en gzip)
 *   GET  /favicon.ico   → icône (src/favicon.ico, embarquée), sans authentification
 *   GET  /api/sources   → relaie sources.json (produit par le daemon)
 *   GET  /api/stats     → relaie stats.json
 *   GET  /api/config    → contenu brut de l'INI
 *   POST /api/validate  → valide un INI (config_parse_string) → {ok,err,line}
 *   POST /api/config    → valide PUIS écrit l'INI, puis lance le reload
 *
 * Le daemon relit sa config sur SIGHUP : « Enregistrer » écrit le fichier et
 * exécute la commande de reload (--reload-cmd, ex. "pkill -HUP -x n2k-mux") —
 * pas de root ni de systemctl restart nécessaires.
 *
 * Mono-client séquentiel (outil d'admin, un utilisateur) : accept → lit la
 * requête → répond → ferme. Sockets avec timeout. Zéro allocation dynamique
 * (tampons fixes), cohérent avec le reste du projet. Réutilise le module config.
 *
 * Usage : n2k-mux-web [config.ini] [--sources P] [--stats P]
 *                     [--port N] [--bind ADDR] [--reload-cmd CMD]
 */

#include "config.h"
#include "inimerge.h"
#include "polar.h"
#include "sha256.h"
#include "atomicfile.h"
#include "strutil.h"

#include <dirent.h>
#include <math.h>
#include <poll.h>
#include <time.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <strings.h>

#define REQ_MAX   65536   /* requête (en-têtes + corps INI) */
#define WEB_MAX_PENDING 32 /* connexions acceptées en attente de leur requête */
#define WEB_IDLE_MS  10000 /* connexion muette fermée au-delà */
#define WEB_PART_MS   2000 /* requête commencée : durée admise pour la finir */
#define WEB_BODY_MS   5000 /* corps d'un gros POST (client déjà admis) */
#define AUTH_MAX_FAILS   5 /* mots de passe faux admis de suite, par adresse */
#define AUTH_LOCK_MS 30000 /* refus ensuite */
#define FILE_MAX  98304   /* > sources.json au pire (64 appareils) ; fichier servi / INI lu */

static const char *g_cfg_path    = NULL;
static const char *g_sources_path = "/run/n2k-mux/sources.json";
static const char *g_stats_path   = "/run/n2k-mux/stats.json";
static const char *g_busmap_path  = "/run/n2k-mux/busmap.json";
static const char *g_reload_cmd  = NULL;
/* Simulateur : fichier de pilotage relu à chaud par n2k-sim --control, et
 * commandes OPTIONNELLES de démarrage/arrêt de la chaîne simulée. Sans ces
 * commandes, la bascule ne fait que réduire le simulateur au silence (ce qui
 * suffit si la chaîne simulée tourne déjà). */
static const char *g_sim_path    = "/etc/n2k-mux/sim.ctl";
/* État DÉDUIT publié par n2k-sim --state : éphémère, donc dans /run. */
static const char *g_sim_state   = "/run/n2k-mux/sim.state";
/* Config d'arbitrage de la chaîne SIMULÉE : quand le simulateur tourne, c'est
 * elle que l'interface lit et écrit, jamais celle du bord. */
static const char *g_sim_cfg     = "/etc/n2k-mux/n2k-sim.ini";
/* Dossier des polaires proposées (.pol / .csv). Défaut : celui de qtVlm de
 * l'utilisateur qui lance le serveur, $HOME/.qtVlm/polar (V MAJUSCULE). */
static char        g_polar_dir[512] = "";
static const char *g_sim_start   = NULL;
static const char *g_sim_stop    = NULL;
#define AUTH_RAW_MAX 256                   /* longueur max acceptée de "user:pass" */
static const char *g_auth        = NULL;   /* "user:pass" attendu (NULL = pas d'auth) */
/* --trust-ip : adresses IPv4 admises SANS mot de passe, avec tous les droits.
 * Pour un écran du bord sans clavier (MFD) qui ne peut pas taper le mot de
 * passe. La confiance repose sur l'adresse SEULE : un appareil du LAN qui la
 * prendrait aurait les mêmes droits. */
#define TRUST_MAX 8
static struct in_addr g_trust[TRUST_MAX];
static int            g_ntrust = 0;
static char        g_auth_b64[352];        /* base64 du credential (>= 4*ceil(256/3)+1) */
/* Session : cookie n2k_auth = HMAC-SHA256(secret serveur, "user:pass"), en
 * hexadécimal. Le secret vit dans un fichier 0600 (--secret, défaut
 * $STATE_DIRECTORY/web_secret) : les cookies survivent aux redémarrages et
 * deviennent invalides dès que le mot de passe change. Supprimer ce fichier
 * déconnecte tous les appareils. */
static const char *g_secret_path = NULL;
static char        g_token[2 * SHA256_LEN + 1] = "";
#define SESSION_MAX_AGE 31536000           /* un an, en secondes */

/* --- Page unique : src/web_page.html, compressée en gzip AU BUILD (gzip -9n)
 * et embarquée en tableau d'octets par le Makefile (build/web_page.h,
 * PAGE_GZ). Servie telle quelle avec Content-Encoding: gzip : 49 Ko de page
 * deviennent 17 Ko dans le binaire ET sur le réseau. Tous les navigateurs
 * acceptent gzip ; un client qui ne le décode pas (curl sans --compressed)
 * reçoit des octets compressés. --- */
#include "web_page.h"
/* Icône de l'onglet : src/favicon.ico (scripts/make_favicon.py), embarquée par
 * le Makefile (build/favicon.h, FAVICON). Servie sans authentification : la page
 * de connexion l'affiche aussi, et elle ne dit rien du bord. */
#include "favicon.h"

/* Page de connexion : remplace le popup HTTP Basic du navigateur. Langue et
 * thème repris du localStorage de la page principale (même origine). Erreur
 * signalée par ?e=1 (identifiants) ou ?e=2 (trop de tentatives). Champs nommés
 * pour les gestionnaires de mots de passe. */
static const char LOGIN[] =
"<!DOCTYPE html><html lang='fr'><head><meta charset='utf-8'>\n"
"<meta name='viewport' content='width=device-width,initial-scale=1'>\n"
"<title>n2k-mux</title>\n"
"<link rel='icon' href='/favicon.ico'>\n"
"<style>\n"
":root{--bg:#0f1216;--fg:#d8dee5;--panel:#161b22;--border:#2a313a;--muted:#8b949e;--accent:#58a6ff;--inbg:#0b0e12;--active:#1f6feb;--errfg:#ff7b72}\n"
"body.light{--bg:#fff;--fg:#1b2430;--panel:#f3f5f8;--border:#cfd8e3;--muted:#5b6675;--accent:#0b62d6;--inbg:#fff;--errfg:#b42318}\n"
"*{box-sizing:border-box}body{margin:0;font:16px/1.45 system-ui,sans-serif;background:var(--bg);color:var(--fg);display:flex;min-height:100vh;align-items:center;justify-content:center;padding:0 16px}\n"
"form{background:var(--panel);border:1px solid var(--border);border-radius:10px;padding:1.6em 1.8em;width:min(100%,340px)}\n"
"h1{margin:0 0 .8em;font-size:1.25em;color:var(--accent)}\n"
"label{display:block;font-size:.85em;color:var(--muted);margin:.7em 0 .25em}\n"
"input{width:100%;padding:.5em .6em;background:var(--inbg);color:var(--fg);border:1px solid var(--border);border-radius:6px;font-size:1em}\n"
"button{margin-top:1.2em;width:100%;padding:.6em;background:var(--active);color:#fff;border:0;border-radius:6px;font-size:1em;cursor:pointer}\n"
"#err{color:var(--errfg);font-size:.85em;margin-top:.8em;min-height:1.2em}\n"
"</style></head><body>\n"
"<form method='post' action='/login'>\n"
"<h1>n2k-mux</h1>\n"
"<label for='u' id='lu'>Utilisateur</label><input id='u' name='user' autocomplete='username' autocapitalize='none' autofocus required>\n"
"<label for='p' id='lp'>Mot de passe</label><input id='p' name='pass' type='password' autocomplete='current-password' required>\n"
"<button id='bt'>Se connecter</button><div id='err'></div></form>\n"
"<script>\n"
"const g=id=>document.getElementById(id);let lang='fr',theme='dark';\n"
"try{lang=localStorage.getItem('lang')||'';theme=localStorage.getItem('theme')||'';}catch(e){}\n"
"if(!lang)lang=(navigator.language||'fr').toLowerCase().startsWith('fr')?'fr':'en';\n"
"if(!theme)theme=(window.matchMedia&&matchMedia('(prefers-color-scheme: light)').matches)?'light':'dark';\n"
"document.body.classList.toggle('light',theme==='light');document.documentElement.lang=lang;\n"
"const E={fr:{u:'Utilisateur',p:'Mot de passe',b:'Se connecter',e1:'Identifiants incorrects.',e2:'Trop de tentatives : réessayez dans 30 s.'},\n"
"en:{u:'User',p:'Password',b:'Sign in',e1:'Wrong credentials.',e2:'Too many attempts: retry in 30 s.'}}[lang]||{};\n"
"if(E.u){g('lu').textContent=E.u;g('lp').textContent=E.p;g('bt').textContent=E.b;}\n"
"const q=new URLSearchParams(location.search).get('e');if(q&&E.e1)g('err').textContent=q==='2'?E.e2:E.e1;\n"
"</script></body></html>\n";

/* --- E/S fichier (sans alloc) --- */
static int read_file(const char *path, char *buf, size_t cap, size_t *len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    size_t n = 0;
    ssize_t r;
    while (n < cap - 1 && (r = read(fd, buf + n, cap - 1 - n)) > 0) n += (size_t)r;
    close(fd);
    buf[n] = '\0';
    if (len) *len = n;
    return 0;
}

/* Copie `path` en `path`.bak. L'éditeur régénère l'INI ENTIER depuis les
 * structures parsées : commentaires et mise en page de la version précédente
 * sont perdus, d'où cette sauvegarde systématique avant écrasement.
 * Best-effort : l'absence de fichier source n'est pas une erreur. */
static void backup_file(const char *path)
{
    static char buf[FILE_MAX];
    size_t len = 0;
    if (read_file(path, buf, sizeof buf, &len) != 0 || len == 0)
        return;
    char bak[576];
    snprintf(bak, sizeof bak, "%s.bak", path);
    (void)file_replace(bak, buf, len);
}


/* --- HTTP --- */
static void send_resp(int fd, int code, const char *status, const char *ctype,
                      const char *body, size_t len)
{
    char hdr[256];
    int h = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
        code, status, ctype, len);
    if (h > 0) { ssize_t w = write(fd, hdr, (size_t)h); (void)w; }
    if (body && len) { ssize_t w = write(fd, body, len); (void)w; }
}

static void send_text(int fd, int code, const char *status, const char *ctype,
                      const char *body)
{
    send_resp(fd, code, status, ctype, body, strlen(body));
}

#define TF(x) ((x) ? "true" : "false")

/* Tampon de sortie borné : ap() ajoute au format printf et RETIENT un
 * débordement (ok = 0) ; send_out() répond alors 500 plutôt qu'un JSON coupé. */
typedef struct { char *p; size_t cap, n; int ok; } out_t;
#define OUT(name, buf) out_t name = { buf, sizeof buf, 0, 1 }

static void ap(out_t *o, const char *fmt, ...)
{
    if (!o->ok)
        return;
    va_list va;
    va_start(va, fmt);
    int w = vsnprintf(o->p + o->n, o->cap - o->n, fmt, va);
    va_end(va);
    if (w < 0 || (size_t)w >= o->cap - o->n)
        o->ok = 0;
    else
        o->n += (size_t)w;
}

static void send_out(int fd, const out_t *o)
{
    if (o->ok)
        send_resp(fd, 200, "OK", "application/json", o->p, o->n);
    else
        send_text(fd, 500, "Error", "application/json", "{}");
}

/* Courte réponse JSON (200), formatée. */
static void send_jsonf(int fd, const char *fmt, ...)
{
    char b[512];
    va_list va;
    va_start(va, fmt);
    vsnprintf(b, sizeof b, fmt, va);
    va_end(va);
    send_text(fd, 200, "OK", "application/json", b);
}

/* base64 standard de `in` (terminée NUL) dans `out`. */
static void b64encode(const char *in, char *out, size_t cap)
{
    static const char T[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = strlen(in), i = 0, o = 0;
    while (i < n && o + 4 < cap) {
        unsigned v = (unsigned char)in[i++] << 16; int rem = 1;
        if (i < n) { v |= (unsigned char)in[i++] << 8; rem = 2; }
        if (i < n) { v |= (unsigned char)in[i++];      rem = 3; }
        out[o++] = T[(v >> 18) & 63];
        out[o++] = T[(v >> 12) & 63];
        out[o++] = rem >= 2 ? T[(v >> 6) & 63] : '=';
        out[o++] = rem >= 3 ? T[v & 63]        : '=';
    }
    out[o] = '\0';
}

/* Comparaison à temps constant (évite le timing-oracle sur le mot de passe). */
static int ct_eq(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b), n = la < lb ? la : lb;
    unsigned d = (unsigned)(la ^ lb);
    for (size_t i = 0; i < n; i++) d |= (unsigned)(a[i] ^ b[i]);
    return d == 0;
}

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* recv() jusqu'à l'échéance ABSOLUE `end` (passée : seulement ce qui est déjà
 * arrivé). Un délai par lecture ne suffisait pas : un client envoyant un octet
 * de temps en temps le relançait sans fin, et le serveur, séquentiel, ne servait
 * plus personne. */
static ssize_t recv_until(int fd, char *buf, size_t sz, long long end)
{
    long long left = end - now_ms();
    struct pollfd p = { .fd = fd, .events = POLLIN, .revents = 0 };
    if (poll(&p, 1, left > 0 ? (int)left : 0) <= 0)
        return -1;
    return recv(fd, buf, sz, 0);
}

/* Anti-force-brute, commun au formulaire et à HTTP Basic : après AUTH_MAX_FAILS
 * échecs de suite, l'adresse est refusée AUTH_LOCK_MS. Tenu PAR ADRESSE : un
 * appareil du réseau ne peut pas verrouiller les autres. Table pleine : la plus
 * ancienne entrée cède la place. */
typedef struct { in_addr_t ip; int fails; long long t; } authfail_t;
static authfail_t g_fail[16];

static in_addr_t peer_ip(int fd)
{
    struct sockaddr_in p; socklen_t l = sizeof p;
    if (getpeername(fd, (struct sockaddr *)&p, &l) != 0 || p.sin_family != AF_INET)
        return 0;
    return p.sin_addr.s_addr;
}

static authfail_t *auth_entry(in_addr_t ip)
{
    for (size_t i = 0; i < sizeof g_fail / sizeof *g_fail; i++)
        if (g_fail[i].fails && g_fail[i].ip == ip)
            return &g_fail[i];
    return NULL;
}

static int auth_locked(in_addr_t ip)
{
    authfail_t *e = auth_entry(ip);
    if (!e || e->fails < AUTH_MAX_FAILS)
        return 0;
    if (now_ms() - e->t < AUTH_LOCK_MS)
        return 1;
    e->fails = 0;
    return 0;
}

static void auth_result(in_addr_t ip, int good)
{
    authfail_t *e = auth_entry(ip);
    if (good) {
        if (e) e->fails = 0;
        return;
    }
    if (!e) {
        e = &g_fail[0];
        for (size_t i = 0; i < sizeof g_fail / sizeof *g_fail; i++) {
            if (!g_fail[i].fails) { e = &g_fail[i]; break; }
            if (g_fail[i].t < e->t) e = &g_fail[i];
        }
        e->ip = ip;
        e->fails = 0;
    }
    e->fails++;
    e->t = now_ms();
}

/* 401 SANS en-tête WWW-Authenticate : c'est lui qui fait ouvrir le popup
 * d'identification du navigateur. La page renvoie alors vers la connexion. */
static void send_401(int fd)
{
    send_text(fd, 401, "Unauthorized", "application/json", "{\"ok\":false,\"err\":\"auth\"}");
}

/* Requête authentifiée ? (Authorization: Basic <base64> == g_auth_b64). */
static int authed(int fd, const char *req)
{
    if (!g_auth) return 1;                 /* auth désactivée */
    /* Cookie de session posé par la page de connexion (dans l'en-tête Cookie). */
    const char *end = strstr(req, "\r\n\r\n");
    const char *c = strcasestr(req, "\r\nCookie:");
    if (c && g_token[0] && (!end || c < end)) {
        const char *eol = strstr(c + 2, "\r\n");
        for (const char *t = c + 9; t && (!eol || t < eol); ) {
            while (*t == ' ' || *t == ';') t++;
            if (strncmp(t, "n2k_auth=", 9) == 0) {
                char tok[80]; size_t i = 0;
                t += 9;
                while (t[i] && t[i] != ';' && t[i] != '\r' && t[i] != ' ' && i < sizeof tok - 1) {
                    tok[i] = t[i]; i++;
                }
                tok[i] = '\0';
                if (ct_eq(tok, g_token)) return 1;
                break;
            }
            t = strchr(t, ';');
        }
    }
    /* Sinon HTTP Basic : curl -u et les scripts. Même limite d'essais que le
     * formulaire, sans quoi elle se contournait par ici. */
    const char *h = strcasestr(req, "Authorization:");
    if (!h) return 0;
    const char *b = strcasestr(h, "Basic ");
    if (!b) return 0;
    b += 6;
    char tok[sizeof g_auth_b64]; size_t i = 0;
    while (b[i] && b[i] != '\r' && b[i] != '\n' && b[i] != ' ' && i < sizeof tok - 1) {
        tok[i] = b[i]; i++;
    }
    tok[i] = '\0';
    in_addr_t ip = peer_ip(fd);
    if (auth_locked(ip)) return 0;
    int good = ct_eq(tok, g_auth_b64);
    auth_result(ip, good);
    return good;
}

/* Nom d'hôte de la requête local ? Adresse IP, localhost, nom sans point
 * (o3nav) ou en .local/.lan/.home.arpa/.internal/.localhost : des noms qui ne
 * s'achètent pas. Sans ce contrôle, une page piégée ouverte DANS le navigateur
 * d'un appareil de confiance, servie par un domaine public qui se résout
 * ensuite vers ce serveur (DNS rebinding), serait « de même origine » et
 * hériterait de la confiance accordée à l'adresse de l'appareil. */
static int host_local(const char *req)
{
    const char *end = strstr(req, "\r\n\r\n");
    const char *h = strcasestr(req, "\r\nHost:");
    if (!h || (end && h > end)) return 1;      /* sans Host : pas un navigateur */
    h += 7;
    while (*h == ' ' || *h == '\t') h++;
    char host[256]; size_t n = 0;
    while (h[n] && h[n] != '\r' && h[n] != '\n' && h[n] != ' ' && n < sizeof host - 1) {
        host[n] = h[n]; n++;
    }
    host[n] = '\0';
    if (host[0] == '[') return 1;              /* IPv6 littérale */
    char *c = strchr(host, ':');
    if (c) *c = '\0';
    if (host[strspn(host, "0123456789.")] == '\0' || !strchr(host, '.')) return 1;
    if (strcasecmp(host, "localhost") == 0) return 1;
    static const char *const ok[] = { ".localhost", ".local", ".lan", ".home.arpa", ".internal" };
    size_t l = strlen(host);
    for (size_t i = 0; i < sizeof ok / sizeof *ok; i++) {
        size_t k = strlen(ok[i]);
        if (l > k && strcasecmp(host + l - k, ok[i]) == 0) return 1;
    }
    return 0;
}

/* Requête d'une adresse de confiance (--trust-ip), sous un nom d'hôte local ? */
static int trusted(int fd, const char *req)
{
    if (g_ntrust == 0) return 0;
    in_addr_t ip = peer_ip(fd);
    for (int i = 0; ip && i < g_ntrust; i++)
        if (ip == g_trust[i].s_addr) return host_local(req);
    return 0;
}

/* Liste « a.b.c.d,e.f.g.h » (virgules ou espaces) → g_trust. Vide : aucune. */
static int parse_trust(const char *list)
{
    char buf[256];
    if (strlen(list) >= sizeof buf) {
        fprintf(stderr, "--trust-ip : liste trop longue\n"); return 0;
    }
    snprintf(buf, sizeof buf, "%s", list);
    for (char *t = strtok(buf, ", \t"); t; t = strtok(NULL, ", \t")) {
        if (g_ntrust >= TRUST_MAX) {
            fprintf(stderr, "--trust-ip : %d adresses au plus\n", TRUST_MAX); return 0;
        }
        if (inet_pton(AF_INET, t, &g_trust[g_ntrust]) != 1) {
            fprintf(stderr, "--trust-ip : adresse IPv4 invalide : %s\n", t); return 0;
        }
        g_ntrust++;
    }
    return 1;
}

/* Relaie un fichier JSON ; {} si absent (le daemon ne l'a pas encore écrit). */
static void serve_json_file(int fd, const char *path)
{
    static char buf[FILE_MAX];
    size_t len = 0;
    if (read_file(path, buf, sizeof buf, &len) == 0 && len > 0)
        send_resp(fd, 200, "OK", "application/json", buf, len);
    else
        send_text(fd, 200, "OK", "application/json", "{}");
}

static const char *mode_str(cfg_mode_t m)
{
    switch (m) {
        case CFG_PICK_MIN:    return "min";
        case CFG_PICK_MAX:    return "max";
        case CFG_PICK_FUSION: return "fusion";
        default:              return "priority";
    }
}

/* --- Simulateur ------------------------------------------------------------
 * Le fichier de pilotage est un simple « clé = valeur » (cf. n2k-sim
 * --control) : l'UI l'envoie tel quel, on le valide puis on l'écrit. Pas de
 * parser JSON côté serveur, et le simulateur lit le même format. */

/* Les SIX réglages du simulateur. TWA, AWA et AWS n'en font pas partie : ils
 * sont calculés à partir de ceux-là et publiés dans le fichier d'état. */
static const char *SIM_KEYS[] = {
    "hdg", "stw", "set", "drift", "twd", "tws"
};
#define SIM_NKEYS ((int)(sizeof SIM_KEYS / sizeof *SIM_KEYS))

/* Grandeurs publiées par --state (état déduit, lecture seule). */
static const char *SIM_STATE_KEYS[] = {
    "hdg", "stw", "cog", "sog", "set", "drift",
    "twd", "tws", "twa", "awa", "aws", "twa_w", "tws_w",
    "twd_base", "tws_base", "wind_random", "stw_polar", "polar_ok", "lat", "lon",
    "mob", "mob_lat", "mob_lon", "mob_fix", "mob_fix_s"
};
#define SIM_NSTATE ((int)(sizeof SIM_STATE_KEYS / sizeof *SIM_STATE_KEYS))


/* Lit la valeur TEXTE d'une clé (jusqu'en fin de ligne, espaces rognés). */
static int sim_get_str(const char *text, const char *key, char *out, size_t sz)
{
    size_t kl = strlen(key);
    for (const char *p = text; *p; ) {
        while (*p == ' ' || *p == '\t') p++;
        const char *eol = p;
        while (*eol && *eol != '\n') eol++;
        if (strncasecmp(p, key, kl) == 0) {
            const char *q = p + kl;
            while (*q == ' ' || *q == '\t') q++;
            if (*q == '=') {
                q++;
                while (*q == ' ' || *q == '\t') q++;
                const char *e = eol;
                while (e > q && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
                snprintf(out, sz, "%.*s", (int)(e - q), q);
                return 1;
            }
        }
        p = *eol ? eol + 1 : eol;
    }
    return 0;
}

/* Valeur NUMÉRIQUE d'une clé : 1 si présente et numérique, 0 si absente ou
 * « auto ». */
static int sim_get(const char *text, const char *key, double *out)
{
    char val[64], *end;
    if (!sim_get_str(text, key, val, sizeof val) || strncasecmp(val, "auto", 4) == 0)
        return 0;
    double v = strtod(val, &end);
    if (end == val || !isfinite(v))        /* « nan » et « inf » se lisent aussi */
        return 0;
    *out = v;
    return 1;
}

/* « clé = auto N » : retourne 1 et le centre N. « auto » seul ou valeur
 * numérique : 0. Le centre est la dernière valeur réglée avant de recocher
 * « auto » ; le simulateur fait varier l'entrée autour de lui. */
static int sim_get_auto_center(const char *text, const char *key, double *out)
{
    char val[64];
    if (!sim_get_str(text, key, val, sizeof val) || strncasecmp(val, "auto", 4) != 0)
        return 0;
    char *end = NULL;
    double v = strtod(val + 4, &end);
    if (!end || end == val + 4 || !isfinite(v))
        return 0;
    *out = v;
    return 1;
}

static double clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

/* Bornes d'un réglage : un cap tourne sur 0-360, une vitesse va de 0 à 100 nds.
 * fmod et non une boucle de soustractions, sans fin sur une valeur énorme. */
static double sim_bound(const char *key, double v)
{
    if (strcmp(key, "hdg") == 0 || strcmp(key, "set") == 0 || strcmp(key, "twd") == 0) {
        v = fmod(v, 360);
        return v < 0 ? v + 360 : v;
    }
    return clampd(v, 0, 100);
}


/* Réglages hors des six entrées : vent aléatoire (amplitudes TOTALES : force
 * en %, direction en degrés ; durée des séquences en minutes), scénario
 * d'homme à la mer (0-2) et vitesse par la polaire. */
typedef struct { int wr, mob, sp; double tv, dv, wp; } simopt_t;

static simopt_t sim_opts(const char *t)
{
    simopt_t o = { 0, 0, 0, 10.0, 20.0, 10.0 };
    double v;
    if (sim_get(t, "wind_random", &v)) o.wr = v != 0;
    if (sim_get(t, "mob", &v) && (int)v >= 0 && (int)v <= 2) o.mob = (int)v;
    if (sim_get(t, "stw_polar", &v))   o.sp = v != 0;
    if (sim_get(t, "tws_var", &v))     o.tv = v;
    if (sim_get(t, "twd_var", &v))     o.dv = v;
    if (sim_get(t, "wind_period", &v)) o.wp = v;
    return o;
}

/* Nom de fichier seul (après le dernier '/'). */
static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

/* Une polaire proposée : nom SANS chemin, filtré par extension, présent dans
 * le dossier des polaires et lisible comme polaire de vitesse. C'est la seule
 * porte d'entrée d'un chemin dans le fichier de pilotage : pas de « ../ ». */
static int polar_name_valid(const char *name, char *path, size_t sz)
{
    if (!name[0] || strchr(name, '/') || !polar_name_ok(name) || !g_polar_dir[0])
        return 0;
    snprintf(path, sz, "%s/%s", g_polar_dir, name);
    static polar_t p;
    return polar_load(&p, path);
}

static int cmp_names(const void *a, const void *b)
{
    return strcasecmp((const char *)a, (const char *)b);
}

/* GET /api/polars : polaires du dossier, triées, avec leur étendue. Un fichier
 * qui porte la bonne extension mais ne se lit pas est listé avec son erreur,
 * pour qu'on comprenne pourquoi il n'est pas choisissable. */
static void serve_polars(int fd)
{
    static char names[256][256];
    int n = 0;
    DIR *d = g_polar_dir[0] ? opendir(g_polar_dir) : NULL;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && n < 256)
            if (polar_name_ok(e->d_name))
                snprintf(names[n++], sizeof names[0], "%s", e->d_name);
        closedir(d);
    }
    qsort(names, (size_t)n, sizeof names[0], cmp_names);

    static char out[65536];
    OUT(o, out);
    char edir[1024];
    json_escape(edir, sizeof edir, g_polar_dir);
    ap(&o, "{\"dir\":\"%s\",\"found\":%s,\"polars\":[", edir, TF(d));
    static polar_t p;
    for (int i = 0; i < n && o.cap - o.n > 1024; i++) {   /* sinon : liste tronquée */
        char path[1024], ename[512], eerr[400];
        int pl = snprintf(path, sizeof path, "%s/%s", g_polar_dir, names[i]);
        int ok = (pl > 0 && (size_t)pl < sizeof path) && polar_load(&p, path);
        if (!ok && pl >= (int)sizeof path)
            snprintf(p.err, sizeof p.err, "chemin trop long");
        json_escape(ename, sizeof ename, names[i]);
        json_escape(eerr, sizeof eerr, p.err);
        if (ok)
            ap(&o, "%s{\"name\":\"%s\",\"ok\":true,\"tws_max\":%.0f,\"max_speed\":%.2f}",
               i ? "," : "", ename, p.tws[p.n_tws - 1], p.max_speed);
        else
            ap(&o, "%s{\"name\":\"%s\",\"ok\":false,\"err\":\"%s\"}", i ? "," : "", ename, eerr);
    }
    ap(&o, "]}");
    send_out(fd, &o);
}

/* La chaîne simulée tourne-t-elle ? Le simulateur réécrit son fichier d'état
 * deux fois par seconde, même muet, et systemd efface /run/n2k-mux quand
 * l'unité s'arrête : un fichier récent vaut simulateur en marche. C'est l'état
 * RÉEL, que la bascule de l'interface doit montrer — pas la clé enabled du
 * fichier de pilotage, qui ne dit rien de la chaîne démarrée ou non. */
#define SIM_ALIVE_S 5
static int sim_running(void)
{
    struct stat st;
    if (stat(g_sim_state, &st) != 0)
        return 0;
    time_t now = time(NULL);
    return st.st_mtime <= now + 1 && now - st.st_mtime <= SIM_ALIVE_S;
}

/* Un réglage fait en mode simulé ne doit JAMAIS toucher la config réelle : la
 * config lue et écrite est celle de la chaîne qui tourne. La page renvoie avec
 * son POST la chaîne reçue de /api/rules (X-N2K-Chain) ; si elle a changé
 * depuis (bascule entre-temps) ou manque (page d'une version précédente), rien
 * n'est écrit. */
static const char *chain_name(int sim) { return sim ? "sim" : "real"; }
static const char *chain_cfg(int sim)  { return sim ? g_sim_cfg : g_cfg_path; }

/* GET /api/sim : état courant du pilotage, en JSON (null = automatique). */
static void serve_sim(int fd)
{
    static char buf[4096], sbuf[4096], out[2048];
    if (read_file(g_sim_path, buf, sizeof buf, NULL) != 0)
        buf[0] = '\0';
    if (read_file(g_sim_state, sbuf, sizeof sbuf, NULL) != 0)
        sbuf[0] = '\0';
    double v, c;
    OUT(o, out);
    ap(&o, "{\"enabled\":%s,\"can_start\":%s,\"can_stop\":%s,\"running\":%s",
       TF(sim_get(buf, "enabled", &v) ? v != 0 : 1), TF(g_sim_start && g_sim_start[0]),
       TF(g_sim_stop && g_sim_stop[0]), TF(sim_running()));
    for (int i = 0; i < SIM_NKEYS; i++) {
        const char *k = SIM_KEYS[i];
        if (sim_get(buf, k, &v))
            ap(&o, ",\"%s\":%.2f", k, v);
        else if (sim_get_auto_center(buf, k, &c))   /* en auto : null + le centre du curseur */
            ap(&o, ",\"%s\":null,\"%s_c\":%.2f", k, k, c);
        else
            ap(&o, ",\"%s\":null", k);
    }
    simopt_t so = sim_opts(buf);
    char ppath[600] = "", pname[520];
    sim_get_str(buf, "polar", ppath, sizeof ppath);
    json_escape(pname, sizeof pname, base_name(ppath));
    ap(&o, ",\"wind_random\":%s,\"tws_var\":%.1f,\"twd_var\":%.1f,\"wind_period\":%.1f,"
       "\"stw_polar\":%s,\"polar\":\"%s\",\"mob\":%d,\"state\":{",
       TF(so.wr), so.tv, so.dv, so.wp, TF(so.sp), pname, so.mob);
    /* état déduit, tel que le simulateur le calcule (vide s'il ne tourne pas).
     * Latitudes et longitudes au millionième de degré : deux décimales (500 m)
     * ne valent rien pour un point MOB. */
    for (int i = 0, first = 1; i < SIM_NSTATE; i++) {
        const char *k = SIM_STATE_KEYS[i];
        size_t kl = strlen(k);
        if (!sim_get(sbuf, k, &v))
            continue;
        int geo = kl >= 3 && (strcmp(k + kl - 3, "lat") == 0 || strcmp(k + kl - 3, "lon") == 0);
        ap(&o, geo ? "%s\"%s\":%.6f" : "%s\"%s\":%.2f", first ? "" : ",", k, v);
        first = 0;
    }
    ap(&o, "}}");
    send_out(fd, &o);
}

/* POST /api/sim : le corps est le fichier de pilotage. On n'accepte que les
 * clés connues et des valeurs numériques ou « auto », puis on réécrit le
 * fichier proprement (temporaire + rename) — le simulateur le relit seul. */
static void handle_sim_post(int fd, const char *body)
{
    double v, c;
    int enabled   = sim_get(body, "enabled", &v) ? (v != 0) : 1;
    int has_start = g_sim_start && g_sim_start[0];
    int has_stop  = g_sim_stop && g_sim_stop[0];
    int running   = sim_running();

    /* Avec une commande d'arrêt, « désactiver » bascule la CHAÎNE (retour au
     * réseau réel) et le simulateur reste parlant dans le fichier : l'unité
     * redémarrée plus tard, à la main ou par l'interface, ne doit pas repartir
     * muette. Sans commande, la bascule ne peut que le rendre muet. */
    static char text[2048];
    OUT(o, text);
    ap(&o, "# n2k-sim : pilotage écrit par l'interface web\n"
           "# vitesses en nœuds, caps en degrés, « auto » = variation auto (cap : pilote au vent)\n"
           "enabled = %d\n", enabled || has_stop);
    for (int i = 0; i < SIM_NKEYS; i++) {
        const char *k = SIM_KEYS[i];
        if (sim_get(body, k, &v))
            ap(&o, "%s = %.2f\n", k, sim_bound(k, v));
        else if (sim_get_auto_center(body, k, &c))
            /* auto AUTOUR de la dernière valeur réglée : écrite pour survivre à
             * un redémarrage du simulateur */
            ap(&o, "%s = auto %.2f\n", k, sim_bound(k, c));
        else
            ap(&o, "%s = auto\n", k);
    }
    /* vent aléatoire borné pour rester physique : force 0-20 %, direction
     * 0-180°, séquences de 30 s à 4 h */
    simopt_t so = sim_opts(body);
    ap(&o, "wind_random = %d\ntws_var = %.1f\ntwd_var = %.1f\nwind_period = %.1f\nmob = %d\n",
       so.wr, clampd(so.tv, 0, 20), clampd(so.dv, 0, 180), clampd(so.wp, 0.5, 240), so.mob);

    /* Polaire : l'UI envoie un NOM ; on ne l'accepte que s'il désigne une
     * polaire lisible du dossier, et on écrit le chemin complet. Sans polaire,
     * pas de vitesse par la polaire. */
    char pname[256] = "", ppath[800] = "";
    sim_get_str(body, "polar", pname, sizeof pname);
    if (pname[0] && strcmp(pname, "auto") != 0 &&
        !polar_name_valid(pname, ppath, sizeof ppath)) {
        char e[300];
        json_escape(e, sizeof e, pname);
        send_jsonf(fd, "{\"ok\":false,\"err\":\"polaire refusée : %s\"}", e);
        return;
    }
    ap(&o, "stw_polar = %d\n%s%s%s", so.sp && ppath[0],
       ppath[0] ? "polar = " : "", ppath, ppath[0] ? "\n" : "");
    /* Graine de l'aléa : absente de l'interface, posée à la main dans le
     * fichier. Reprise de l'ancien, sinon chaque réglage l'effaçait. */
    static char old[4096];
    char seed[32];
    if (sim_get_str(body, "seed", seed, sizeof seed) ||
        (read_file(g_sim_path, old, sizeof old, NULL) == 0 &&
         sim_get_str(old, "seed", seed, sizeof seed)))
        ap(&o, "seed = %lu\n", strtoul(seed, NULL, 10));
    if (!o.ok) {
        send_text(fd, 500, "Error", "application/json", "{}");
        return;
    }
    if (file_replace(g_sim_path, text, o.n) != 0) {
        send_jsonf(fd, "{\"ok\":false,\"err\":\"écriture impossible (%s)\"}", strerror(errno));
        return;
    }

    /* Commandes de chaîne, si configurées, et SEULEMENT si l'état demandé
     * diffère de l'état réel : chaque réglage déplacé repasse par ce POST, et
     * ne doit pas relancer une bascule à chaque coup de curseur. */
    const char *cmd = enabled && has_start && !running ? g_sim_start
                    : !enabled && has_stop && running  ? g_sim_stop : NULL;
    int ran = cmd ? (system(cmd) == 0 ? 1 : -1) : 0;
    send_jsonf(fd, "{\"ok\":true,\"enabled\":%s,\"running\":%s,\"cmd\":%d}",
               TF(enabled), TF(running), ran);
}

static void ap_ints(out_t *o, const char *pre, const int *v, int n)
{
    ap(o, "%s", pre);
    for (int i = 0; i < n; i++)
        ap(o, "%s%d", i ? "," : "", v[i]);
}

/* GET /api/rules : la config courante (INI parsée) en JSON structuré, pour
 * l'éditeur d'arbitrage. Une seule source de vérité : le parser C. */
static void serve_rules(int fd)
{
    config_t c;
    static char buf[32768];
    int sim = sim_running();
    const char *cfg_path = chain_cfg(sim);
    OUT(o, buf);
    config_init(&c);
    if (cfg_path && !config_load(&c, cfg_path) && access(cfg_path, F_OK) == 0) {
        /* Fichier présent mais refusé : une ERREUR, pas des règles vides, que
         * la page enregistrerait à la place de la config. Fichier absent :
         * config vide, qu'elle peut créer. */
        char msg[sizeof c.err * 2];
        json_escape(msg, sizeof msg, c.err);
        ap(&o, "{\"ok\":false,\"line\":%d,\"err\":\"%s\"}", c.err_line, msg);
        send_text(fd, 500, "Error", "application/json", buf);
        return;
    }
    char e[CFG_IDENT_LEN * 2];
    json_escape(e, sizeof e, c.talker);
    ap(&o, "{\"chain\":\"%s\",\"talker\":\"%s\",\"sources\":[", chain_name(sim), e);
    for (int i = 0; i < c.n_sources; i++) {
        json_escape(e, sizeof e, c.sources[i].name);  ap(&o, "%s{\"name\":\"%s\",", i ? "," : "", e);
        json_escape(e, sizeof e, c.sources[i].ident); ap(&o, "\"ident\":\"%s\"}", e);
    }
    ap(&o, "],\"rules\":[");
    for (int i = 0; i < c.n_rules; i++) {
        const cfg_rule_t *r = &c.rules[i];
        json_escape(e, sizeof e, r->discriminant);
        ap(&o, "%s{\"pgn\":%d,\"disc\":\"%s\",\"mode\":\"%s\",\"sources\":[",
            i ? "," : "", r->pgn, e, mode_str(r->mode));
        for (int j = 0; j < r->n_sources; j++) {
            json_escape(e, sizeof e, r->sources[j]); ap(&o, "%s\"%s\"", j ? "," : "", e);
        }
        ap(&o, "]}");
    }
    ap(&o, "],\"rates\":[");
    for (int i = 0; i < c.n_rates; i++) {
        json_escape(e, sizeof e, c.rates[i].type);
        ap(&o, "%s{\"type\":\"%s\",\"ms\":%d}", i ? "," : "", e, c.rates[i].min_interval_ms);
    }
    ap_ints(&o, "],\"ignore\":{\"src\":[", c.ignore_src, c.n_ignore_src);
    ap_ints(&o, "],\"pgn\":[", c.ignore_pgn, c.n_ignore_pgn);
    ap_ints(&o, "]},\"no_n2k\":[", c.no_n2k_pgn, c.n_no_n2k);
    ap_ints(&o, "],\"no_0183\":[", c.no_0183_pgn, c.n_no_0183);
    ap(&o, "],\"talkers\":[");
    for (int i = 0; i < c.n_talkers; i++) {
        json_escape(e, sizeof e, c.talkers[i].talker);
        ap(&o, "%s{\"pgn\":%d,\"tk\":\"%s\"}", i ? "," : "", c.talkers[i].pgn, e);
    }
    /* Listes blanches de phrases [sentence], regroupées par PGN. */
    ap(&o, "],\"sentences\":[");
    {
        int first = 1;
        for (int i = 0; i < c.n_sentences; i++) {
            int pgn = c.sentences[i].pgn, seen = 0;
            for (int j = 0; j < i; j++)
                if (c.sentences[j].pgn == pgn) { seen = 1; break; }
            if (seen) continue;
            ap(&o, "%s{\"pgn\":%d,\"types\":[", first ? "" : ",", pgn);
            first = 0;
            int nt = 0;
            for (int j = 0; j < c.n_sentences; j++) {
                if (c.sentences[j].pgn != pgn) continue;
                json_escape(e, sizeof e, c.sentences[j].type);
                ap(&o, "%s\"%s\"", nt ? "," : "", e);
                nt++;
            }
            ap(&o, "]}");
        }
    }
    ap(&o, "]}");
    send_out(fd, &o);
}

/* POST /api/validate (cfg_path NULL, write_it 0) et /api/config : `body` = texte
 * INI, fusionné dans `cfg_path`. */
static void handle_config_post(int fd, char *body, int write_it, const char *cfg_path)
{
    config_t cfg;
    config_init(&cfg);
    bool ok = config_parse_string(&cfg, body);

    char esc[256];
    json_escape(esc, sizeof esc, ok ? "" : cfg.err);

    int reloaded = 0;
    if (ok && write_it) {
        /* L'éditeur envoie un INI régénéré, sans commentaires. On le FUSIONNE
         * dans le fichier existant pour n'y changer que les valeurs et garder
         * commentaires, ordre et alignement. Si la fusion déborde ou si son
         * résultat ne se relit pas, on écrit le contenu régénéré tel quel :
         * l'édition de l'utilisateur ne doit jamais être perdue. */
        const char *to_write = body;
        size_t      to_len   = strlen(body);
        static char oldbuf[FILE_MAX], merged[FILE_MAX];
        size_t      oldlen = 0;
        if (cfg_path &&
            read_file(cfg_path, oldbuf, sizeof oldbuf, &oldlen) == 0 && oldlen > 0) {
            int mn = ini_merge(oldbuf, body, merged, sizeof merged);
            if (mn > 0) {
                config_t chk;
                config_init(&chk);
                if (config_parse_string(&chk, merged)) {
                    to_write = merged;
                    to_len   = (size_t)mn;
                }
            }
        }
        if (cfg_path)
            backup_file(cfg_path);   /* .bak : filet en cas de fusion imparfaite */
        if (!cfg_path || file_replace(cfg_path, to_write, to_len) != 0) {
            send_jsonf(fd, "{\"ok\":false,\"line\":0,\"err\":\"écriture impossible (%s)\"}",
                       cfg_path ? strerror(errno) : "aucun fichier");
            return;
        }
        if (g_reload_cmd && g_reload_cmd[0]) {
            int rc = system(g_reload_cmd);
            reloaded = (rc == 0);
        }
    }

    char out[512];
    snprintf(out, sizeof out, "{\"ok\":%s,\"line\":%d,\"err\":\"%s\",\"reload\":%s}",
             TF(ok), ok ? 0 : cfg.err_line, esc, TF(reloaded));
    send_text(fd, ok ? 200 : 400, ok ? "OK" : "Bad Request",
              "application/json", out);
}

/* POST /api/config : écrit la config de la chaîne en marche, si c'est bien celle
 * que la page éditait (cf. chain_cfg). `chain` = valeur de X-N2K-Chain ou NULL. */
static void handle_config_save(int fd, char *body, const char *chain)
{
    int sim = sim_running();
    const char *want = chain_name(sim);
    size_t n = strlen(want);
    if (chain) chain += strspn(chain, " \t");
    if (!chain || strncmp(chain, want, n) != 0 || !strchr("\r\n \t", chain[n])) {
        char out[160];
        snprintf(out, sizeof out, "{\"ok\":false,\"line\":0,\"chain\":\"%s\","
                 "\"err\":\"chaîne différente de celle de la page, rien n'est écrit\"}", want);
        send_text(fd, 409, "Conflict", "application/json", out);
        return;
    }
    handle_config_post(fd, body, 1, chain_cfg(sim));
}

/* 303 vers `loc`, avec éventuellement un Set-Cookie. */
static void send_redirect(int fd, const char *loc, const char *cookie)
{
    char h[512];
    int n = snprintf(h, sizeof h,
        "HTTP/1.1 303 See Other\r\nLocation: %s\r\n%s%s%s"
        "Content-Length: 0\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
        loc, cookie ? "Set-Cookie: " : "", cookie ? cookie : "", cookie ? "\r\n" : "");
    if (n > 0) { ssize_t w = write(fd, h, (size_t)n); (void)w; }
}

/* Valeur d'un champ de formulaire urlencodé (jusqu'au '&'), décodée. */
static void form_get(const char *body, const char *key, char *out, size_t sz)
{
    size_t kl = strlen(key), o = 0;
    out[0] = '\0';
    for (const char *p = body; p && *p; ) {
        if (strncmp(p, key, kl) == 0 && p[kl] == '=') {
            for (p += kl + 1; *p && *p != '&' && o + 1 < sz; p++) {
                if (*p == '+') out[o++] = ' ';
                else if (*p == '%' && p[1] && p[2]) {
                    char hx[3] = { p[1], p[2], 0 };
                    out[o++] = (char)strtol(hx, NULL, 16);
                    p += 2;
                } else out[o++] = *p;
            }
            out[o] = '\0';
            return;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
}

/* POST /login (formulaire user/pass). Anti-force-brute NON bloquant (cf.
 * auth_locked) : un sleep gèlerait la boucle poll() et l'interface pour tout le
 * monde. */
static void handle_login(int fd, const char *body)
{
    in_addr_t ip = peer_ip(fd);
    if (auth_locked(ip)) { send_redirect(fd, "/?e=2", NULL); return; }

    char u[128], p[AUTH_RAW_MAX + 1], cred[AUTH_RAW_MAX + 130];
    form_get(body, "user", u, sizeof u);
    form_get(body, "pass", p, sizeof p);
    snprintf(cred, sizeof cred, "%s:%s", u, p);

    int good = g_auth && g_token[0] && ct_eq(cred, g_auth);
    auth_result(ip, good);
    if (good) {
        char ck[200];
        snprintf(ck, sizeof ck, "n2k_auth=%s; Path=/; Max-Age=%d; HttpOnly; SameSite=Strict",
                 g_token, SESSION_MAX_AGE);
        send_redirect(fd, "/", ck);
    } else {
        send_redirect(fd, "/?e=1", NULL);
    }
}

/* Jeton de session = HMAC-SHA256(secret, "user:pass"). Secret de 32 octets
 * aléatoires, conservé en hexadécimal dans g_secret_path (0600) ; tiré et
 * enregistré au premier démarrage. Faute de pouvoir l'enregistrer, un secret en
 * mémoire sert quand même (reconnexion à chaque redémarrage). */
static int init_session_token(void)
{
    char secret[2 * 32 + 2] = "";
    FILE *f = fopen(g_secret_path, "r");
    if (f) {
        if (!fgets(secret, sizeof secret, f)) secret[0] = '\0';
        fclose(f);
        secret[strcspn(secret, "\r\n")] = '\0';
    }
    if (strlen(secret) < 64) {
        unsigned char rnd[32];
        int ok = 0, ufd = open("/dev/urandom", O_RDONLY);
        if (ufd >= 0) { ok = (read(ufd, rnd, sizeof rnd) == (ssize_t)sizeof rnd); close(ufd); }
        if (!ok) { fprintf(stderr, "n2k-mux-web : /dev/urandom illisible\n"); return 0; }
        for (int i = 0; i < 32; i++) snprintf(secret + 2 * i, 3, "%02x", rnd[i]);
        char dir[512];
        snprintf(dir, sizeof dir, "%s", g_secret_path);
        char *sl = strrchr(dir, '/');
        if (sl && sl != dir) { *sl = '\0'; mkdir(dir, 0700); }
        int wfd = open(g_secret_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (wfd >= 0) { ssize_t w = write(wfd, secret, 64); (void)w; close(wfd); }
        else fprintf(stderr, "n2k-mux-web : secret non enregistré (%s : %s) — "
                     "reconnexion à chaque redémarrage\n", g_secret_path, strerror(errno));
    }
    uint8_t mac[SHA256_LEN];
    hmac_sha256(secret, strlen(secret), g_auth, strlen(g_auth), mac);
    sha256_hex(mac, g_token);
    return 1;
}

/* Sert une requête. `late` : le client a épuisé son temps (cf. main), on répond
 * avec ce qui est arrivé, sans plus attendre. */
static void handle_client(int fd, int late)
{
    static char req[REQ_MAX];
    size_t n = 0;
    ssize_t r;
    long long end = now_ms();
    /* Lit les en-têtes (jusqu'à \r\n\r\n), déjà arrivés (cf. req_ready). */
    while (n < sizeof req - 1) {
        r = recv_until(fd, req + n, sizeof req - 1 - n, end);
        if (r <= 0) break;
        n += (size_t)r;
        req[n] = '\0';
        if (strstr(req, "\r\n\r\n")) break;
    }
    if (n == 0) return;
    req[n] = '\0';

    char method[8] = "", path[256] = "";
    sscanf(req, "%7s %255s", method, path);

    /* Accès : cookie de session posé par la page de connexion, HTTP Basic
     * (curl -u, scripts) ou adresse de confiance (--trust-ip). Sans l'un des
     * trois, la page principale est remplacée par la page de connexion et
     * l'API répond 401. */
    int is_page  = strcmp(path, "/") == 0 || strncmp(path, "/?", 2) == 0;
    int is_login = strcmp(method, "POST") == 0 && strcmp(path, "/login") == 0;
    if (strcmp(path, "/logout") == 0) {
        send_redirect(fd, "/", "n2k_auth=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict");
        return;
    }
    if (strcmp(method, "GET") == 0 && strcmp(path, "/favicon.ico") == 0) {
        send_resp(fd, 200, "OK", "image/x-icon", (const char *)FAVICON, sizeof FAVICON);
        return;
    }
    if (!is_login && !authed(fd, req) && !trusted(fd, req)) {
        if (strcmp(method, "GET") == 0 && is_page)
            send_resp(fd, 200, "OK", "text/html; charset=utf-8", LOGIN, sizeof LOGIN - 1);
        else
            send_401(fd);
        return;
    }

    char *hdr_end = strstr(req, "\r\n\r\n");
    char *body = hdr_end ? hdr_end + 4 : NULL;

    if (strcmp(method, "POST") == 0) {
        if (!body) { send_text(fd, 400, "Bad Request", "text/plain", "400\n"); return; }
        /* Anti-CSRF : un POST doit porter l'en-tête X-N2K-Mux, que la page
         * ajoute à ses fetch. Un formulaire ou une requête « simple » envoyés
         * depuis un AUTRE site ne peuvent pas le poser (le navigateur exigerait
         * une pré-requête OPTIONS, que ce serveur ne valide pas). Sans lui, une
         * page ouverte sur une tablette du bord pouvait réécrire la config ou
         * basculer la chaîne sur le simulateur, l'identifiant HTTP Basic étant
         * déjà mémorisé par le navigateur. */
        /* Le formulaire de connexion en est dispensé : c'est un envoi de
         * formulaire classique, et il ne fait rien sans le bon mot de passe. */
        const char *xh = strcasestr(req, "\r\nX-N2K-Mux:");
        if (!is_login && (!xh || xh > hdr_end)) {
            send_text(fd, 403, "Forbidden", "text/plain", "403 : en-tête X-N2K-Mux requis\n");
            return;
        }
        /* Corps COMPLET exigé. Avant, un corps coupé (lien lent, coupure au-delà
         * du délai de lecture) était validé puis ÉCRIT tel quel : une règle
         * pouvait perdre des sources sans le moindre message. */
        const char *cl = strcasestr(req, "\r\nContent-Length:");
        if (!cl || cl > hdr_end) {
            send_text(fd, 411, "Length Required", "text/plain", "411\n");
            return;
        }
        size_t want = (size_t)strtoul(cl + 17, NULL, 10);
        size_t room = sizeof req - 1 - (size_t)(body - req);
        if (want > (is_login ? 1024 : room)) {
            send_text(fd, 413, "Payload Too Large", "text/plain", "413\n");
            return;
        }
        size_t have = n - (size_t)(body - req);
        end = now_ms() + (late ? 0 : WEB_BODY_MS);
        while (have < want) {
            r = recv_until(fd, req + n, sizeof req - 1 - n, end);
            if (r <= 0) break;
            n += (size_t)r; have += (size_t)r;
        }
        req[n] = '\0';
        if (have < want) {
            send_text(fd, 400, "Bad Request", "text/plain", "400 : corps incomplet\n");
            return;
        }
        body[want] = '\0';
        if (is_login) { handle_login(fd, body); return; }
    }

    if (strcmp(method, "GET") == 0) {
        if (is_page)
            /* l'en-tête Content-Encoding passe dans le type (même ligne d'en-têtes) */
            send_resp(fd, 200, "OK", "text/html; charset=utf-8\r\nContent-Encoding: gzip",
                      (const char *)PAGE_GZ, sizeof PAGE_GZ);
        else if (strcmp(path, "/api/auth") == 0)
            send_jsonf(fd, "{\"auth\":%s}", TF(g_auth));
        else if (strcmp(path, "/api/sources") == 0)
            serve_json_file(fd, g_sources_path);
        else if (strcmp(path, "/api/stats") == 0)
            serve_json_file(fd, g_stats_path);
        else if (strcmp(path, "/api/busmap") == 0)
            serve_json_file(fd, g_busmap_path);
        else if (strcmp(path, "/api/rules") == 0)
            serve_rules(fd);
        else if (strcmp(path, "/api/sim") == 0)
            serve_sim(fd);
        else if (strcmp(path, "/api/polars") == 0)
            serve_polars(fd);
        else if (strcmp(path, "/api/config") == 0) {
            static char buf[FILE_MAX]; size_t len = 0;
            const char *cfg_path = chain_cfg(sim_running());
            if (cfg_path && read_file(cfg_path, buf, sizeof buf, &len) == 0)
                send_resp(fd, 200, "OK", "text/plain; charset=utf-8", buf, len);
            else
                send_text(fd, 200, "OK", "text/plain; charset=utf-8", "");
        } else
            send_text(fd, 404, "Not Found", "text/plain", "404\n");
    } else if (strcmp(method, "POST") == 0 && body) {
        if (strcmp(path, "/api/validate") == 0)
            handle_config_post(fd, body, 0, NULL);
        else if (strcmp(path, "/api/config") == 0) {
            const char *ch = strcasestr(req, "\r\nX-N2K-Chain:");
            handle_config_save(fd, body, ch && ch < body ? ch + 14 : NULL);
        }
        else if (strcmp(path, "/api/sim") == 0)
            handle_sim_post(fd, body);
        else
            send_text(fd, 404, "Not Found", "text/plain", "404\n");
    } else {
        send_text(fd, 400, "Bad Request", "text/plain", "400\n");
    }
}

/* Requête entièrement arrivée (en-têtes et corps annoncé) ? Lecture sans
 * consommer (MSG_PEEK). Une requête partielle attend dans la table de main() au
 * lieu d'occuper le serveur ; au-delà de PEEK_MAX, on la traite sans attendre,
 * handle_client borne la suite. Fermeture ou erreur : prête, donc refermée. */
#define PEEK_MAX 16384
static int req_ready(int fd)
{
    static char b[PEEK_MAX + 1];
    ssize_t r = recv(fd, b, PEEK_MAX, MSG_PEEK | MSG_DONTWAIT);
    if (r <= 0)
        return r == 0 || (errno != EAGAIN && errno != EINTR);
    if (r == PEEK_MAX)
        return 1;
    b[r] = '\0';
    const char *h = strstr(b, "\r\n\r\n");
    const char *cl = h ? strcasestr(b, "\r\nContent-Length:") : NULL;
    return h && (!cl || cl > h ||
                 strtoul(cl + 17, NULL, 10) <= (unsigned long)(b + r - (h + 4)));
}

int main(int argc, char **argv)
{
    const char *bind_addr = "127.0.0.1", *port_s = "8080", *polar_dir = NULL;
    const char *trust_s = NULL;
    int allow_anon = 0;   /* --allow-anonymous : écoute réseau sans auth, assumée */
    const struct { const char *opt; const char **dst; } OPT[] = {
        { "--sources", &g_sources_path }, { "--stats", &g_stats_path },
        { "--busmap", &g_busmap_path },   { "--port", &port_s },
        { "--bind", &bind_addr },         { "--reload-cmd", &g_reload_cmd },
        { "--auth", &g_auth },            { "--secret", &g_secret_path },
        { "--sim-control", &g_sim_path }, { "--sim-state", &g_sim_state },
        { "--sim-config", &g_sim_cfg },
        { "--polar-dir", &polar_dir },    { "--sim-start", &g_sim_start },
        { "--sim-stop", &g_sim_stop },    { "--trust-ip", &trust_s },
    };

    for (int i = 1; i < argc; i++) {
        size_t k = 0;
        while (k < sizeof OPT / sizeof *OPT && (strcmp(argv[i], OPT[k].opt) != 0 || i + 1 >= argc))
            k++;
        if (k < sizeof OPT / sizeof *OPT) { *OPT[k].dst = argv[++i]; continue; }
        if (strcmp(argv[i], "--allow-anonymous") == 0) allow_anon = 1;
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            fprintf(stderr,
                "Usage : %s [config.ini] [--sources P] [--stats P] [--busmap P]\n"
                "          [--port N] [--bind ADDR] [--reload-cmd CMD] [--auth user:pass]\n"
                "  config.ini    fichier INI édité par l'interface\n"
                "  --busmap P    carte (pgn/disc)->sources pour les onglets État et Données\n"
                "  --port N      port d'écoute (défaut 8080)\n"
                "  --bind ADDR   adresse d'écoute (défaut 127.0.0.1 ; 0.0.0.0 = LAN)\n"
                "  --reload-cmd  commande lancée après sauvegarde (ex. \"pkill -HUP -x n2k-mux\")\n"
                "  --auth        exige une authentification HTTP Basic (user:pass)\n"
                "                (ou variable d'environnement N2K_MUX_WEB_AUTH)\n"
                "  --allow-anonymous  autorise l'écoute réseau SANS authentification\n"
                "  --trust-ip IP,...  adresses IPv4 admises SANS mot de passe, avec tous\n"
                "                les droits (écran du bord sans clavier) ; nom d'hôte\n"
                "                local exigé (anti DNS rebinding). Ou variable\n"
                "                d'environnement N2K_MUX_WEB_TRUST_IP\n"
                "  --secret F         secret du cookie de session (0600, créé au besoin ;\n"
                "                défaut $STATE_DIRECTORY/web_secret, sinon /var/lib/n2k-mux)\n"
                "  --sim-control P    fichier de pilotage du simulateur\n"
                "                (défaut /etc/n2k-mux/sim.ctl ; cf. n2k-sim --control)\n"
                "  --sim-config P     config éditée quand la chaîne simulée tourne\n"
                "                (défaut /etc/n2k-mux/n2k-sim.ini) ; config.ini n'est\n"
                "                alors ni lue ni écrite\n"
                "  --polar-dir D      dossier des polaires proposées (.pol/.csv)\n"
                "                (défaut $HOME/.qtVlm/polar)\n"
                "  --sim-state P      état déduit publié par n2k-sim --state\n"
                "                (défaut /run/n2k-mux/sim.state ; affiché par l'UI)\n"
                "  --sim-start CMD    commande lançant la chaîne simulée (optionnel)\n"
                "  --sim-stop CMD     commande arrêtant la chaîne simulée (optionnel)\n",
                argv[0]);
            return 0;
        } else if (argv[i][0] != '-') g_cfg_path = argv[i];
        else { fprintf(stderr, "option inconnue : %s\n", argv[i]); return 2; }
    }

    int port = atoi(port_s);
    if (polar_dir && polar_dir[0])
        snprintf(g_polar_dir, sizeof g_polar_dir, "%s", polar_dir);
    else {
        const char *home = getenv("HOME");
        if (home && home[0])
            snprintf(g_polar_dir, sizeof g_polar_dir, "%s/.qtVlm/polar", home);
    }

    if (!trust_s) trust_s = getenv("N2K_MUX_WEB_TRUST_IP");
    if (trust_s && !parse_trust(trust_s)) return 2;

    /* Le credential peut venir de l'environnement plutôt que de la ligne de
     * commande : argv est lisible par tout utilisateur local via /proc. */
    if (!g_auth) {
        const char *env = getenv("N2K_MUX_WEB_AUTH");
        if (env && env[0]) g_auth = env;
    }
    if (g_auth) {
        if (!strchr(g_auth, ':')) {
            fprintf(stderr, "--auth attend le format user:pass\n"); return 2;
        }
        if (strlen(g_auth) > AUTH_RAW_MAX) {
            fprintf(stderr, "--auth : credential trop long (max %d caractères)\n",
                    AUTH_RAW_MAX); return 2;
        }
        b64encode(g_auth, g_auth_b64, sizeof g_auth_b64);
        /* Secret du cookie de session : --secret, sinon le StateDirectory
         * fourni par systemd, sinon /var/lib/n2k-mux. */
        static char secret_path[576];
        if (!g_secret_path) {
            const char *sd = getenv("STATE_DIRECTORY");
            snprintf(secret_path, sizeof secret_path, "%s/web_secret",
                     (sd && sd[0]) ? sd : "/var/lib/n2k-mux");
            g_secret_path = secret_path;
        }
        if (!init_session_token()) return 1;
    }

    /* L'interface ÉCRIT la config et lance la commande de reload : l'exposer
     * hors de la boucle locale sans authentification donne ce pouvoir à tout le
     * réseau. On refuse, sauf demande explicite (--allow-anonymous). */
    if (!g_auth && !allow_anon && strncmp(bind_addr, "127.", 4) != 0 &&
        strcmp(bind_addr, "::1") != 0 && strcmp(bind_addr, "localhost") != 0) {
        fprintf(stderr,
            "n2k-mux-web : refus d'écouter sur %s sans authentification.\n"
            "  Poser WEB_AUTH=user:pass dans /etc/default/n2k-mux (ou --auth user:pass),\n"
            "  ou --bind 127.0.0.1, ou --allow-anonymous pour assumer le risque.\n",
            bind_addr);
        return 2;
    }

    signal(SIGPIPE, SIG_IGN);

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, bind_addr, &a.sin_addr) != 1) {
        fprintf(stderr, "adresse invalide : %s\n", bind_addr); return 2;
    }
    if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0) { perror("bind"); return 1; }
    if (listen(ls, 8) != 0) { perror("listen"); return 1; }

    fprintf(stderr, "n2k-mux-web : http://%s:%d/  (config: %s, auth: %s)\n",
            bind_addr, port, g_cfg_path ? g_cfg_path : "(aucune)",
            g_auth ? "oui" : "non");
    for (int i = 0; i < g_ntrust; i++) {
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &g_trust[i], ip, sizeof ip);
        fprintf(stderr, "n2k-mux-web : adresse de confiance, sans mot de passe : %s\n", ip);
    }

    /* Boucle par poll : une connexion acceptée est mise EN ATTENTE et n'est
     * servie que lorsque sa requête arrive. L'ancien accept → recv bloquant
     * servait les clients dans l'ordre d'arrivée : une connexion ouverte à vide
     * — ce que font les navigateurs par anticipation — gelait toutes les autres
     * requêtes jusqu'au délai de lecture (mesuré : ~2 s par requête suivante).
     * Le traitement reste séquentiel, mais plus rien n'attend un client muet. */
    struct { int fd; int partial; long long t; } pend[WEB_MAX_PENDING];
    int np = 0;
    for (;;) {
        int npart = 0;
        struct pollfd pfd[1 + WEB_MAX_PENDING];
        pfd[0].fd = ls; pfd[0].events = POLLIN; pfd[0].revents = 0;
        for (int i = 0; i < np; i++) {
            pfd[1 + i].fd = pend[i].fd;
            /* requête partielle : ses octets déjà là réveilleraient poll sans
             * fin ; on y revient toutes les 10 ms */
            pfd[1 + i].events = pend[i].partial ? POLLRDHUP : POLLIN;
            npart += pend[i].partial;
            pfd[1 + i].revents = 0;
        }
        int r = poll(pfd, (nfds_t)(1 + np), npart ? 10 : 1000);
        if (r < 0) { if (errno == EINTR) continue; break; }

        long long now = now_ms();

        /* Clients prêts (requête arrivée, ou fermeture) → servis ; clients
         * muets trop longtemps → fermés. Parcours à rebours : on retire en
         * remontant le dernier, déjà examiné. */
        for (int i = np - 1; i >= 0; i--) {
            int re = pfd[1 + i].revents, was = pend[i].partial;
            int ready = (re || was) && req_ready(pend[i].fd);
            pend[i].partial = (re || was) && !ready;
            if (pend[i].partial && !was)
                pend[i].t = now;               /* début de la requête */
            /* incomplète et le client a raccroché, ou traîne trop */
            int late = pend[i].partial && ((re & (POLLRDHUP | POLLERR | POLLHUP)) ||
                                           now - pend[i].t > WEB_PART_MS);
            if (ready || late || now - pend[i].t > WEB_IDLE_MS) {
                if (ready || late)
                    handle_client(pend[i].fd, late);
                close(pend[i].fd);
                pend[i] = pend[--np];
            }
        }

        if (pfd[0].revents & POLLIN) {
            int fd = accept(ls, NULL, NULL);
            if (fd >= 0) {
                /* Une fois la requête commencée, le reste (corps POST) doit
                 * suivre vite : délai court sur la lecture et l'écriture. */
                struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
                setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
                if (np < WEB_MAX_PENDING) {
                    pend[np].fd = fd;
                    pend[np].t  = now;
                    pend[np].partial = 0;
                    np++;
                } else {
                    close(fd);          /* table pleine : refus net */
                }
            }
        }
    }
    for (int i = 0; i < np; i++)
        close(pend[i].fd);
    close(ls);
    return 0;
}
