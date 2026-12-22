/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/*
 * canfilter.c — Filtre N2K→N2K par frame-passthrough (socketcan).
 *
 * Lit les trames CAN brutes d'une interface d'entrée (déf. can0, le bus réel via
 * le PEAK PCAN-USB) et réémet sur une interface de sortie (déf. vcan0, CAN
 * virtuel) UNIQUEMENT les trames retenues par l'arbitrage. Zéro ré-encodage : on
 * recopie la struct can_frame telle quelle (pas de décodage→ré-encodage canboat).
 *
 * La DÉCISION (qui gagne pour chaque PGN) est calculée ailleurs (n2k-mux, couche
 * canboat), qui publie la liste des PERDANTS dans un fichier (--drop), relu ici à
 * chaud. Sans --drop : simple miroir de l'entrée vers la sortie.
 *
 * PGN et adresse source se lisent dans l'ID CAN 29 bits de CHAQUE trame (même les
 * fragments fast-packet), donc le filtrage est trame par trame, sans réassemblage :
 * tous les fragments d'un message portent le même (pgn, src) dans leur ID, qtVlm
 * réassemble en aval.
 *
 * Zéro allocation dynamique. Un thread, un flux ; la lecture se réveille au
 * moins une fois par seconde, bus muet compris.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <linux/can.h>
#include <linux/can/raw.h>

#include "cansock.h"
#include "ydraw.h"
#include "netout.h"

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

/* --- Liste des perdants à jeter (publiée par n2k-mux --losers) ------------- */
#define FDROP_MAX 512           /* > DROP_MAX + CFG_MAX_IGNORE du daemon */
#define DROP_CHECK_MS 200       /* période de surveillance du fichier */
typedef struct { int pgn, src; } fdrop_t;

/* (Re)charge le fichier « pgn src » (lignes # ignorées). Retourne le nombre lu. */
static int drop_load(const char *path, fdrop_t *set, int max)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int n = 0;
    char line[128];
    while (n < max && fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        int pgn, src;
        if (sscanf(line, "%d %d", &pgn, &src) == 2) {
            set[n].pgn = pgn; set[n].src = src; n++;
        }
    }
    fclose(f);
    return n;
}

/* Le fichier a-t-il changé depuis le dernier appel ? Inode et date à la
 * nanoseconde : à la seconde près, une seconde écriture rapprochée passait
 * inaperçue. */
static int drop_changed(const char *path)
{
    static ino_t ino;
    static struct timespec mt;
    struct stat sb;
    if (stat(path, &sb) != 0 ||
        (sb.st_ino == ino && sb.st_mtim.tv_sec == mt.tv_sec && sb.st_mtim.tv_nsec == mt.tv_nsec))
        return 0;
    ino = sb.st_ino;
    mt  = sb.st_mtim;
    return 1;
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int drop_has(const fdrop_t *set, int n, int pgn, int src)
{
    for (int i = 0; i < n; i++)
        if (set[i].pgn == pgn && (set[i].src == src || set[i].src == -1))
            return 1;   /* src -1 = wildcard : PGN coupé en N2K (no_n2k) */
    return 0;
}

int main(int argc, char **argv)
{
    const char *in_if = "can0", *out_if = "vcan0", *drop_path = NULL;
    int ydraw_port = 0;
    int verbose = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--in") && i + 1 < argc)            in_if = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc)      out_if = argv[++i];
        else if (!strcmp(argv[i], "--drop") && i + 1 < argc)     drop_path = argv[++i];
        else if (!strcmp(argv[i], "--ydraw-port") && i + 1 < argc) ydraw_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-v"))                         verbose = 1;
        else {
            fprintf(stderr,
                "usage : %s [--in IFACE] [--out IFACE] [--drop FICHIER] [--ydraw-port N] [-v]\n"
                "  défauts : --in can0 --out vcan0\n"
                "  --drop       : fichier des perdants (pgn src) publié par n2k-mux --losers\n"
                "  --ydraw-port : sert aussi le flux arbitré en YDRAW/TCP (ex. 2700, qtVlm réseau)\n",
                argv[0]);
            return 2;
        }
    }

    /* sigaction SANS SA_RESTART, que signal() pose : la lecture reprenait après
     * le signal, et sur un bus muet le filtre ne s'arrêtait jamais (systemd
     * attendait 90 s avant de le tuer). */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int rx = cansock_open(in_if);
    if (rx < 0) return 1;
    int tx = cansock_open(out_if);
    if (tx < 0) { close(rx); return 1; }
    /* Réveil chaque seconde sur bus muet : un signal arrivé juste AVANT la
     * lecture ne l'interrompt pas. Le socket de sortie n'est jamais lu : aucun
     * filtre, donc aucune trame à empiler. */
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(rx, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(tx, SOL_CAN_RAW, CAN_RAW_FILTER, NULL, 0);

    /* Liste des perdants (rechargée à chaud quand le fichier change). */
    fdrop_t dset[FDROP_MAX];
    int dn = 0;
    uint64_t last_check = 0;

    /* Serveur YDRAW/TCP optionnel : diffuse le flux arbitré en réseau (qtVlm). */
    netout_t no;
    int have_net = 0;
    if (ydraw_port > 0) {
        if (netout_open(&no, ydraw_port) == 0) {
            have_net = 1;
        } else {
            /* FATAL, pas un simple avertissement : on continuait sans servir le
             * port, et qtVlm restait sans N2K réseau jusqu'au redémarrage
             * suivant. En sortant, la chaîne est relancée par systemd et
             * reprend le port une fois libéré. */
            fprintf(stderr, "canfilter : YDRAW/TCP port %d indisponible : %s\n",
                    ydraw_port, strerror(errno));
            close(rx);
            close(tx);
            return 1;
        }
    }

    fprintf(stderr, "canfilter : %s → %s%s%s, Ctrl-C pour arrêter.\n",
            in_if, out_if,
            drop_path ? " (arbitré)" : " (miroir)",
            have_net ? " + YDRAW/TCP" : "");

    unsigned long n_in = 0, n_out = 0, n_drop = 0;
    while (!g_stop) {
        struct can_frame f;
        ssize_t r = read(rx, &f, sizeof f);
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                if (have_net) netout_accept_tick(&no);
                continue;
            }
            fprintf(stderr, "canfilter : read %s : %s\n", in_if, strerror(errno));
            break;
        }
        if (r != (ssize_t)sizeof f) continue;   /* trame CAN FD ignorée ici */
        n_in++;

        /* Recharge la liste des perdants si le fichier a changé. */
        if (drop_path) {
            uint64_t now = now_ms();
            if (now - last_check >= DROP_CHECK_MS) {
                last_check = now;
                if (drop_changed(drop_path))
                    dn = drop_load(drop_path, dset, FDROP_MAX);
            }
        }

        /* Arbitrage : on jette les (pgn, src) perdants ; tout le reste passe. */
        if (dn > 0) {
            int prio, pgn, src, dst;
            ydraw_decode_id(f.can_id & CAN_EFF_MASK, &prio, &pgn, &src, &dst);
            if (drop_has(dset, dn, pgn, src)) {
                n_drop++;
                continue;
            }
        }

        ssize_t w = write(tx, &f, sizeof f);
        if (w == (ssize_t)sizeof f) n_out++;

        /* Même trame arbitrée, servie en YDRAW/TCP (qtVlm réseau). Chaque trame
         * CAN devient une ligne YDRAW ; qtVlm réassemble le fast-packet. */
        if (have_net) {
            netout_accept_tick(&no);
            char yd[YDRAW_MAX_LEN];
            int m = ydraw_format(yd, sizeof yd, f.can_id & CAN_EFF_MASK,
                                 f.data, f.can_dlc, ydraw_tod_ms_now());
            if (m > 0) netout_broadcast(&no, yd, (size_t)m);
        }

        if (verbose && (n_in % 500) == 0)
            fprintf(stderr, "  %lu lues / %lu réémises / %lu jetées\n",
                    n_in, n_out, n_drop);
    }

    fprintf(stderr, "canfilter : %lu trames lues, %lu réémises, %lu jetées.\n",
            n_in, n_out, n_drop);
    if (have_net) netout_close(&no);
    close(rx);
    close(tx);
    return 0;
}
