# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

`n2k-mux` is a C11 NMEA 2000 multiplexer daemon, built up module by module. It is
designed to consume the JSON-lines output of canboat's `analyzer -json` (one JSON
object per line) and process NMEA 2000 messages.

Modules (a)–(g) are implemented (parser → registry → nmea0183 → config → arbiter
→ daemon → web), plus des modules de service : `inimerge` (fusion INI sans perte
de commentaires, utilisé par l'UI web), `atomicfile` (`file_replace` : écriture
temporaire + rename, partagée par le daemon, l'UI web et le simulateur ; le
répertoire parent n'est créé que s'il manque), `linereader` (lecture de lignes
sans stdio : sait qu'aucune ligne n'attend, utilisé par n2k-mux et
ydraw-bridge), `droplist` (trames N2K à jeter publiées par `--losers`, lue par
n2k-filter et ydraw-bridge ; testeur ./test_droplist), `polar` (polaires qtVlm + interpolation,
utilisé par le simulateur et l'UI web) `netout`/`ydraw` (flux N2K réseau) et `strutil` (copie bornée et
échappement JSON, communs à tous). The final binary `n2k-mux` runs the full
pipeline and is validated live on the bench. Each module ships its own test
harness (`test_*`). The Makefile and source comments are written incrementally
("livrés au fur et à mesure").

**Source comments and Makefile targets are written in French.** Match that
convention when editing existing files.

## Build & test

```sh
make            # builds the n2k-mux binary + all test harnesses
make test       # builds everything, then runs ALL the tests (one exit code)
make debug      # rebuilds with sanitizers (UB + memory), then runs the tests
make n2k-mux    # build just the daemon (final binary)
make test_jsonl # build a single harness (test_registry, test_nmea0183, test_config, test_arbiter, test_mapper)
make clean      # remove build/, n2k-mux, and the test binaries
```

Objects land in `build/`; the linked binary `test_jsonl` is written to the repo
root. Override the compiler/flags via `make CC=clang` or `make CFLAGS=...`
(defaults: `-O2 -flto -ffunction-sections -fdata-sections -Wall -Wextra -std=c11
-D_GNU_SOURCE`, LDFLAGS `-flto -Wl,--gc-sections`).

**Taille du code compilé** (2026-12-14, à la demande : « réduire le code compilé
sans ralentir ni consommer plus ») : LTO + sections + `--gc-sections` éliminent le
code mort à l'édition de liens, à vitesse égale. `-Os` gagnait davantage mais
rendait n2k-mux 20 % plus lent (900 000 messages : 2,0 s contre 1,68 s de CPU) :
REFUSÉ. `make install` strippe les binaires installés (`install -s`), ceux du
dépôt gardent leurs symboles. Tout changement du chemin critique du daemon se
mesure (`samples/n2k-sim.jsonl` répété 20 000 fois, CPU via rusage) et se
vérifie par une sortie 0183 IDENTIQUE octet pour octet (config sans `[rate]`,
dont le limiteur dépend de l'horloge). Résultat : code (text) des cinq binaires
232 628 → 176 636 octets (−24 %), binaires installés 315 712 → 229 600 (−27 %).
Un objectif de −40 % n'est PAS atteignable sans ralentir : le reste du code est
de la logique, pas de la redondance.

**CPU du daemon** (même jour, même banc de mesure) : 1,66 s → 0,78 s (−53 %), sortie
identique. Le profil (gprof statique, libc comprise) montrait la moitié du temps
dans memset/memcpy : `jsonl_parse` remettait à zéro les 49 Ko du message à chaque
ligne (désormais : en-têtes seulement, champs écrits EN PLACE, rien n'est lu
au-delà de n_fields/n_list), et `lr_line` décalait le tampon de 64 Ko après
chaque ligne (désormais : lecture en place, reliquat ramené en tête seulement
avant un read). Puis un write() par message : la sortie n'est plus vidée qu'au
moment où aucune ligne complète n'attend, juste avant de dormir (même latence,
rafale en un seul write, moins de réveils de kplex). Le mapper écrit chaque
phrase directement dans sa case de sortie (`map_out_t.s[]` = `nmea_t`, longueur
connue, plus de recopie ni de strlen). n2k-filter et ydraw-bridge tentaient un
accept() à CHAQUE trame : `netout_accept_tick` le limite à 5 par seconde.

**Énergie de la chaîne** (2026-12-14, mesure par processus sur le banc, CPU et
réveils via /proc sur 60 s) : la chaîne simulée prenait ~45 ms de CPU par
seconde, surtout en RÉVEILS et appels système (chaque processus d'un pipeline
se réveille à chaque ligne), plus en calcul. Corrigé :
- branche AIS réel (n2k-mux-sim-run) : filtre CAN dans le NOYAU (`candump
  can0,ID:MASQUE,…`, construit depuis AISRE, vérifié par `make test`) — seules
  les trames AIS + identités (126996, 60928) réveillent ses six processus ;
  vérifié 30 s sur le bus réel : exactement les trames AIS du flux complet,
  PGN par PGN. L'AIS fait ~60 % des trames du bus : −40 % sur cette branche ;
- ydraw-bridge : trames d'une même lecture envoyées en UN envoi par client
  (sendto 2 938 → 348 en 20 s, deux clients), clients acceptés avant chaque
  lot. Lecture par linereader : le lot part dès que l'entrée est épuisée,
  sans retard ajouté. Flux YDRAW identique trame pour trame ;
- n2k-sim : une écriture par CYCLE et par flux au lieu d'une par ligne
  (write 1 120 → 188 en 10 s), en lignes ENTIÈRES et ≤ PIPE_BUF par write :
  n2k.fifo a deux écrivains (simulateur + AIS réel), une écriture plus grande
  ou coupée pourrait s'entremêler ;
- kplex : diffusion UDP 255.255.255.255 coupée dans kplex.conf.example (elle
  réveillait tous les appareils du LAN ; rien ne lisait l'UDP, tout est en TCP).
Écartés après mesure : pré-filtre des PGN dans --ais-json (l'analyse ne coûte
plus que ~0,06 ms/s, le reste est du réveil) ; regroupement dans n2k-filter (sur
le bus réel les trames arrivent une à une, grouper = retarder).

Run the parser test harness by piping JSONL into it (it reads stdin):

```sh
cat samples/xxx.raw | .../analyzer -json | ./test_jsonl            # one summary line per message
cat samples/xxx.raw | .../analyzer -json | ./test_jsonl --fields  # also dump every field + inferred type
```

It prints a recap to stderr (lines seen / parsed / failed) and **exits non-zero
if any line failed to parse** — usable as a regression check against real captures.

### `make test` — suite complète (scripts/run-tests.sh)

Un seul point d'entrée, un seul code de sortie. Trois étages :
1. les testeurs unitaires de chaque module (`test_*`) ;
2. la non-régression du parser sur **toutes** les captures de `samples/*.jsonl`
   (une seule ligne non parsée fait échouer la suite) ;
3. un bout-en-bout `n2k-sim --once | n2k-mux n2k-sim.ini` avec vérification du
   **checksum XOR de chaque phrase** émise et présence des phrases clés.

`samples/` contient `n2k-sim.jsonl` (un exemplaire de chaque PGN). Déposer une
capture réelle (`analyzer -json -nv` du bord) dans ce dossier l'ajoute
automatiquement à la suite — voir `samples/README.md` (attention : dépôt public,
pas de position ni de MMSI de tiers).

`make debug` reconstruit TOUT avec `-fsanitize=undefined,address` puis relance la
suite. C'est ce qui attrape les fautes invisibles en `-O2` : le cast de NaN vers
int qui sortait un entier aberrant dans une GGA ne se voyait qu'à `-O0`. Les
binaires instrumentés remplacent ceux du build normal (`make clean && make` pour
revenir).

### Simulateur `n2k-sim` (banc sans matériel)

`make n2k-sim` construit `./n2k-sim`, un générateur de flux NMEA 2000 simulé :
il émet sur stdout du JSON façon `analyzer -json -nv` (un objet par ligne) pour
**tous les PGN que n2k-mux comprend** + les PGN d'identité (60928 + 126996, sans
lesquels l'arbitrage ne résout pas src→identité→nom). Valeurs sinusoïdales dans
le temps (flux « vivant »). Source `src/simulator.c`, qui ne dépend que du
module `polar` (lecture des polaires).

```sh
./n2k-sim | ./n2k-mux n2k-sim.ini -v           # instruments → phrases 0183
./n2k-sim | ./n2k-mux --ais-json n2k-sim.ini   # AIS → dédup par MMSI
./n2k-sim --once | ./n2k-mux n2k-sim.ini       # un exemplaire de chaque PGN, puis fin
```

**Pilotage à chaud — `--control FICHIER`** : un fichier « clé = valeur » relu dès
que sa date change. SIX ENTRÉES, celles que vit l'équipage :

```
enabled = 1     ; 0 = le simulateur n'émet RIEN (chaîne debout, flux mort)
hdg     = 45    ; cap vrai, degrés           (auto = pilote au vent)
stw     = 6.0   ; vitesse SURFACE, NŒUDS
set     = 120   ; direction du courant (VERS laquelle il porte), degrés
drift   = 1.0   ; vitesse du courant, NŒUDS
twd     = 225   ; direction du vent VRAI (d'où il vient), degrés
tws     = 20    ; vitesse du vent VRAI, NŒUDS
```

TWA, AWA et AWS ne sont PAS des entrées (une clé twa/awa/aws est ignorée) : ce
sont des valeurs CALCULÉES à partir des six ci-dessus.

**Cap en « auto » = PILOTE AU VENT** (2026-11-23, à la demande ; remplace le
virage en S ±55°/70 s) : le bateau TIENT le TWA (TWD − cap) qu'il avait à la
bascule, référence = dernier cap réglé, sinon le centre « hdg = auto N », sinon
90° ; aucun saut. Le cap rejoint sa consigne TWD − TWA tenu à 3 °/s au plus
(HDG_RATE_MAX) : un saut de vent de 40° se négocie en ~13 s, et la ROT publiée
est ce virage. Le cap est donc calculé APRÈS le vent dans boat_update
(heading_update). L'UI étiquette alors le cap « pilote au vent » et le TWA
« tenu », et décocher « auto » (sur toute entrée) repart de la valeur COURANTE
de l'état publié, plus du centre d'avant. Testé par `make test` (TWA tenu à 180°
vent tournant, virage progressif sur saut de vent).

**« auto » repart de la dernière valeur réglée** (autres entrées) : `twd = auto 300` fait varier
le vent AUTOUR de 300°. Au passage manuel → auto, la sinusoïde est centrée sur la
dernière valeur réglée et calée pour valoir exactement ce centre à l'instant de
la bascule : aucun saut. L'interface écrit ce centre à côté du mot `auto`, pour
qu'il survive à un redémarrage ; sans centre connu, on reprend les valeurs
historiques (cap 90, courant 120° / 0,5 m/s, vent 225° / 9 m/s, STW 4,5 m/s). Avec
le vent aléatoire, ce centre sert de base. Défaut corrigé le 2026-09-14 : recocher
« auto » renvoyait le vent au 225 et pouvait faire sauter le cap de 55°.

DÉDUIT par le simulateur : route et vitesse fond (COG, SOG) = vecteur surface +
vecteur courant ; TWA = TWD − HDG ; vent apparent (AWA, AWS) = vent vrai −
vecteur bateau sur le fond ; le vent vrai référencé eau (vent vrai − courant,
ramené à l'étrave) ; la giration = dérivée du CAP, nulle si le cap est imposé ;
la position, intégrée le long du COG obtenu. Le
130306 sort en trois exemplaires en JSON (Apparent, True water referenced, True
ground referenced to North) → MWV(R), MWV(T) et MWD ; en trames N2K (port 2700)
seulement DEUX, apparent + vrai référencé eau. La trame « ground referenced to
North » porte une DIRECTION dans le champ Wind Angle, là où les autres portent un
angle à l'étrave : un récepteur qui ne distingue pas la référence voyait le vent
vrai sauter. De même, l'attitude 127257 publie un lacet NON DISPONIBLE (0x7FFF),
jamais 0 : un lacet à 0° passait pour un cap, et qtVlm (connecté au 2700) voyait
le cap osciller et un courant fictif (constaté le 2026-09-14). En 0183, HDG
annonce une déviation nulle, cohérente avec HDT (une déviation de 1,5° annoncée
mais non appliquée décalait les deux de 1,5°).

**Homme à la mer** — clé `mob` du même fichier, DEUX scénarios distincts
(deux boutons dans l'onglet Simulateur), car ils ne produisent PAS la même
chose sur le bus :
  - `mob = 1` **bouton MOB de la table à cartes** : le **PGN 127233** SEUL
    (statut 1 « bouton MOB », source de position 0 « estimée par le bateau »,
    COG/SOG absents, MMSI du bord 227000000, 1 Hz). Personne n'émet à l'eau.
  - `mob = 2` **balise AIS-MOB de l'équipage** (type MOB1) qui se déclenche :
    la VHF la reçoit, donc un **129038** au MMSI **972000001** — plage
    972xxxxxx réservée aux balises MOB, ITU-R M.585 — statut de navigation
    **14 « AIS-SART »**, plus sa fiche statique (129809, « MOB SIM »), et RIEN
    d'autre. Pas de 127233 : il vient d'un système de surveillance MOB, que le
    bord n'a pas forcément ; une balise qui émet ne le produit pas toute seule.
    (Mélanger les deux, comme la 1re version le faisait, racontait deux
    histoires contradictoires — corrigé le 2026-11-18.)
Dans les deux cas la position est FIGÉE à l'instant du déclenchement : le
bateau continue sa route, le point reste là où l'homme est tombé, ce qui est
tout l'intérêt pour un essai de récupération. Changer de scénario, ou repasser
par 0, redéclare un MOB à la position courante.
La voie AIS a un avantage : elle emprunte la chaîne AIS existante et ressort
donc AUSSI en 0183 sur 10110 (!AIVDM encodé par n2kd, vérifié), là où le 127233
n'a pas de phrase 0183 que qtVlm sache lire — il n'est donc PAS converti,
seulement relayé en N2K sur le 2700. `--no-ais` coupe la balise, pas le 127233.
**Acquisition GNSS de la balise** (2026-11-18) : comme une vraie, elle émet
TOUT DE SUITE mais son GNSS part à froid ; pendant un délai tiré au hasard dans
[15 s, 45 s] (suite de hasard propre, graine `seed` : reproductible, et sans
toucher à la suite du vent), le 129038 sort SANS Latitude/Longitude/COG/SOG/
Heading — champs omis, comme canboat omet un champ N2K non disponible — et
Time Stamp 63 « Positioning system is inoperative ». n2kd met alors ses valeurs
par défaut, qui sont les sentinelles AIS : lat 91°, lon 181°, SOG 1023, COG 360,
cap 511 (vérifié en décodant le !AIVDM). Les trames N2K (`--actisense`) portent
0x7FFFFFFF / 0xFFFF et l'analyzer les relit en champs absents : même flux des
deux côtés. Le nom (129809) part dès le début. `--mob-fix SEC` impose le délai
(0 = position d'emblée ; sert aux tests). L'état publie `mob_fix` (0/1) et
`mob_fix_s` (secondes restantes) : l'UI affiche « balise sans point GNSS ».
L'état publié ajoute `mob` (le scénario), `mob_lat`, `mob_lon` ; l'API web sort
les latitudes et longitudes au MILLIONIÈME de degré (deux décimales valaient
500 m, inutilisable pour un point MOB).

**Vent aléatoire** — clés du même fichier :

```
wind_random = 1     ; l'aléa s'applique autour de twd/tws, devenus la BASE
tws_var     = 10    ; amplitude TOTALE de la force, 0 à 20 % de la base (10 → ±5 %)
twd_var     = 20    ; amplitude TOTALE de la direction, en degrés (20 → ±10°)
wind_period = 10    ; durée typique d'une séquence, en MINUTES
seed        = 7     ; graine (0 ou absente = horloge) : aléa reproductible
```

Modèle par SÉQUENCES, comme sur l'eau : chaque séquence tire une cible uniforme
dans l'amplitude, une durée entre 0,5 et 1,5 fois la période, et une durée de
transition entre 15 % et 85 % de la séquence ; la bascule est adoucie en
cosinus, puis le vent tient la cible jusqu'à la séquence suivante. Force et
direction ont chacune leur suite indépendante. twd/tws laissés à « auto »
donnent une base fixe de 225° / 15 nds. Générateur splitmix64 : même graine,
même vent (vérifié par `make test`).

**Polaire** — `stw_polar = 1` et `polar = /chemin/complet.pol` : la vitesse
surface n'est plus une entrée, elle vaut polaire(TWA eau, TWS eau). Le vent
« eau » est le vent vrai MOINS le courant, ramené à l'étrave : c'est celui dans
lequel le bateau avance, et il ne dépend pas de la STW (aucune boucle de calcul).
Polaire illisible ou absente : repli sur la STW réglée, message sur stderr.
Module `src/polar.{h,c}` (testeur `./test_polar`) : formats qtVlm `.pol`/`.csv`,
séparateur « ; » ou tabulation, décimale « . » ou « , », CRLF, BOM, cellules
vides, colonnes de vent en double ; refuse ce qui ne commence pas par « TWA »
(écarte les tables de vagues `*.polwave.csv`). Interpolation BILINÉAIRE, TWA
replié sur 0-180, valeurs BORNÉES aux extrêmes de la table, jamais extrapolées.
Validé sur les 27 polaires d'un dossier qtVlm réel, et contre le calcul à la main
sur CM50.

**Cadence** : la boucle attend des échéances ABSOLUES (multiples du pas, 50 ms
par défaut) et chaque PGN avance son échéance d'une période, sans dérive. Avant,
un sommeil fixe de 100 ms après traitement faisait partir les PGN à 250 ms toutes
les 300 ms (3,3 Hz). Position 129025 et COG/SOG 129026 sortent maintenant à 4 Hz
(129026 était à 1 Hz), la cadence nominale des « Rapid Update ».

**`--wind-trace SECONDES`** : déroule du temps SIMULÉ sans attendre et imprime
`t;twd;tws;stw` toutes les 10 s. Sert à régler l'aléa (des séquences de dix
minutes ne s'observent pas en temps réel) et à le tester.

**Relecture du fichier de pilotage** : sur inode + date à la NANOseconde + taille.
La date à la seconde laissait passer deux réglages de même longueur écrits dans
la même seconde (curseur déplacé vite).

**État déduit — `--state FICHIER`** : le simulateur republie deux fois par
seconde, dans le même format, ce que le triangle donne (`cog`, `sog`, `twd`,
`tws`, `twa`, `awa`, `aws`, `lat`, `lon`). L'interface l'affiche à côté des
réglages, avec l'étiquette « réglé » ou « déduit » par grandeur : on voit donc
TWA, AWA et AWS même quand ce n'est pas par eux qu'on pilote.

Les RÉGLAGES sont écrits par l'interface web (onglet **Simulateur**,
`/api/sim`), d'où leur chemin PERSISTANT `/etc/n2k-mux/sim.ctl` ; l'ÉTAT, lui,
est éphémère et vit dans `/run/n2k-mux/sim.state`.

**Chaîne simulée complète — `n2k-mux-sim.service` + `n2k-mux-sim-run`** : même
aval que les chaînes réelles (arbitrage, AIS via n2kd, kplex 10110, N2K YDRAW sur
2700, UI web), mais la source est `n2k-sim --control` au lieu du bus. Le port
2700 est servi par `ydraw-bridge` (s'il est installé), alimenté par
`n2k-sim --actisense-out n2k.fifo` : le MÊME processus simulateur émet le JSON
(0183) et les trames N2K, depuis un seul état bateau, donc les mêmes valeurs des
deux côtés (deux simulateurs auraient chacun leur vent aléatoire). Oubli corrigé
le 2026-09-13 : la première version ne servait rien sur 2700, et qtVlm perdait sa
source N2K en basculant de la chaîne socketcan à la chaîne simulée. Les
émetteurs binaires ont été alignés sur le modèle (vent apparent, vrai eau et vrai
nord tirés de l'état, STW réglée ou polaire, 129291 ajouté) et vérifiés par
décodage dans l'analyzer canboat. Le script ne crée PAS le fichier de pilotage :
l'unité protège /etc en lecture seule (ProtectSystem=full).
**AIS RÉEL relayé** (2026-11-18, à la demande — le refus du mélange du
2026-09-14 ne vaut plus que pour le reste du bus) : si $CANIF existe,
`candump | candump2analyzer` → (a) trames des PGN AIS seuls (liste = celle de
config_pgn_is_ais, vérifiée par `make test`) écrites dans n2k.fifo à côté du
simulateur → ydraw-bridge → 2700 (fast-packet NON réassemblé, trame par trame,
qtVlm réassemble) ; (b) `analyzer -json -nv` → n2k-mux --ais-json À PART (registre
propre : adresses réelles et simulées se télescoperaient) → n2kd.fifo. n2kd lit
désormais un FIFO (`<>`, il garde un écrivain : pas d'EOF quand un écrivain
redémarre) où écrivent les deux --ais-json, une ligne par write() (lignes <
PIPE_BUF, pas de mélange). candump filtre dans le NOYAU (AIS + 126996/60928
seulement, cf. Énergie de la chaîne). Pas d'ISO Request : identité inconnue = passe la
dédup tant qu'elle est seule sur ce MMSI. Branche NON critique, hors PIDS,
relancée toutes les 5 s (bus absent : simulateur seul). Le reste du bus est
ignoré : la position du Veratron contredirait le bateau simulé. `REAL_AIS=0`
pour couper. L'unité monte $CANIF (ExecStartPre non bloquant). Validé sur le
banc : 85 MMSI réels + les 4 simulés en !AIVDM, DataHub (src 178) + simulés sur
le 2700, AtoN décodées. **Départ du bateau simulé : 46°07'N 1°15'W**
(SIM_LAT0/SIM_LON0), choisi pour avoir les cibles réelles à portée. Les
3 cibles AIS factices (227000001-3, classe B + statiques 24B) ont été SUPPRIMÉES
le même jour, à la demande : le simulateur n'émet plus d'AIS que la balise MOB.
CONFIG D'ARBITRAGE PROPRE : la chaîne simulée tourne avec `SIMCONF`
(`/etc/n2k-mux/n2k-sim.ini`, posé par `make install` s'il est absent, jamais
écrasé), et NON avec la config de production. Celle-ci ne connaît que les
appareils réels : les identités simulées (SCX20-SIM, MAD-SIM…) y étaient
« non configurées », et la chaîne ne sortait AUCUNE phrase d'instrument sur
10110, seulement l'AIS (défaut constaté le 2026-09-13 ; le port 2700 marchait,
ydraw-bridge n'arbitrant pas alors ; depuis le 2026-12-26 il lit losers.txt
(--drop), et Ignorer / N2K décoché coupent aussi le 2700 simulé. Le filtre porte sur
l'adresse, donc aussi sur un émetteur AIS réel qui aurait celle d'une source simulée
ignorée). ÉTANCHÉITÉ (2026-12-25, à la demande : aucun
réglage fait en simulé ne doit toucher un réglage réel) : tant que la chaîne
simulée tourne (`sim_running`), l'UI lit et écrit SA config (`--sim-config`,
SIMCONF), avec un bandeau sur toutes les pages. /api/rules publie `chain`
(sim | real), que la page renvoie en `X-N2K-Chain` à POST /api/config : chaîne
changée entre-temps ou en-tête absent → 409, rien d'écrit. Avant, ces onglets
éditaient toujours la config de production. Ni actisense ni analyzer (le
simulateur émet déjà le JSON de l'analyzer), ni ISO Request (il annonce ses
identités spontanément). EXCLUSIVE des deux chaînes réelles (Conflicts).

```sh
sudo systemctl start n2k-mux-sim     # puis http://<hôte>:8080/ → Simulateur
```

**Bascule simulateur ↔ réseau réel — `n2k-mux-switch sim | real | status`** :
démarrer une chaîne arrête l'autre (Conflicts, dans les deux sens), donc
basculer = DÉMARRER celle qu'on veut ; « arrêter le simulateur » tout court
laisserait le bord sans données. `real` démarre REAL_UNIT si posée, sinon celle
de n2k-mux-can / n2k-mux qui est ACTIVÉE (enable), socketcan d'abord ; le script
ne source PAS /etc/default/n2k-mux (EnvironmentFile systemd, pas du shell).
`systemctl --no-block` : l'UI ne gèle pas pendant le démarrage. `Conflicts=` n'ordonne
RIEN : les unités portent aussi `After=` (sim après can et n2k-mux, can après n2k-mux),
ce qui fait passer l'ARRÊT de l'ancienne chaîne avant le DÉMARRAGE de la nouvelle
dans les deux sens (vérifié). Sans ordre, les deux se chevauchaient ~3 s : port 2700
pris, et l'arrêt supprimait /run/n2k-mux (partagé) sous la nouvelle chaîne. Et
n2k-filter SORT si le port YDRAW est pris, au lieu de tourner sans le servir. Au boot, c'est
l'unité activée qui démarre (la réelle ; n2k-mux-sim n'est pas activée).
Le bouton « Réseau réel / Simulateur » de l'UI s'en sert PAR DÉFAUT (n2k-mux-web.service
passe `--sim-start "$${SIM_START-$$SWITCH sim}"`… : `$$` OBLIGATOIRE, systemd
prenant `${SIM_START-…}` pour un nom invalide qu'il remplace par du VIDE — la
bascule ne faisait alors que rendre le simulateur muet, constaté le 2026-09-14). Il montre l'état RÉEL (`running` de GET
/api/sim : fichier d'état du simulateur récent de moins de 5 s ; systemd efface
/run/n2k-mux à l'arrêt de l'unité), pas la clé enabled, et ne se remet pas à
l'ancien état pendant les 15 s d'une bascule. La commande ne part que si l'état
demandé diffère de l'état réel (chaque coup de curseur repasse par le POST).
Avec une commande d'arrêt, décocher écrit quand même `enabled = 1` : sinon la
chaîne simulée redémarrée plus tard repartait MUETTE. SIM_START= et SIM_STOP=
VIDES dans /etc/default/n2k-mux rendent l'ancien rôle (muet/parlant).

Options : `--once` (couverture : un de chaque PGN puis sort), `--duration SEC`,
`--no-ais`, `--tick MS`, `--control FICHIER`, `--state FICHIER`,
`--actisense-out FICHIER` (trames N2K en parallèle du JSON), `--wind-trace SEC`,
`--mob-fix SEC` (délai d'acquisition GNSS de la balise AIS-MOB). La config compagnon **`n2k-sim.ini`** porte les Model
Serial Code émis par le simulateur (SCX/VER/MAD/DST_BB/DST_TB/AIS ; plus de
DataHub simulé depuis le 2026-12-25, il n'émettait plus rien : l'AIS vient du
vrai, relayé du bus) → arbitrage
résolu d'emblée, toute la table de conversion sort. Sert de test bout-en-bout
(daemon, --ais-json, web) sans bus ni passerelle réels.

L'**état bateau** est cohérent (position intégrée VERS L'AVANT le long du COG, cap
≈ COG, ROT = dérivée du COG) : qtVlm affiche le bateau cap en avant qui infléchit
sa route, pas une cible figée ou « à reculons ». La GÎTE (roulis du 127257 /
XDR ROLL) est tirée du vent apparent (sous le vent, 0,0078°/nd² × composante de
travers, bornée à 7°, gîte maximale de sécurité du catamaran CM50), et stable
si le vent l'est : l'ancienne sinusoïde ±8°
faisait osciller la direction surface de qtVlm (dérive estimée par la gîte),
cap et vent pourtant figés. L'AIS est émis en forme canboat
`-nv` COMPLÈTE (tous les champs) pour que n2kd l'encode réellement en VDM.

**Chaîne 0183 complète sans matériel — `./n2k-sim-run`** (calqué sur `n2k-mux-run`,
branche AIS via FIFO) : `n2k-sim` → tee → n2k-mux (instruments) + n2k-mux --ais-json
→ n2kd → kplex (`kplex-sim.conf`) → serveur TCP 10110. Pointer qtVlm sur
`<hôte>:10110` → instruments + AIS fusionnés.

**Mode N2K (YDRAW) — `--actisense`** : `n2k-sim --actisense` encode les PGN
**single-frame** en trames N2K binaires (format texte actisense, unités SI :
radians/m·s⁻¹/kelvin/pascals), à piper dans `./ydraw-bridge` → YDRAW/TCP → qtVlm
en N2K (source NMEA **TCP client**, PAS la section socketcan ; auto-détection YDRAW) :

```sh
./n2k-sim --actisense | ./ydraw-bridge --port 2600    # → qtVlm sur <hôte>:2600
```

Couvre (single-frame) : 129025/129026/127250/127251/127257/130306/128259/128267/
127245/130316/130314/**130311** (baromètre)/126992. Et en **fast-packet** (message
complet émis par le simulateur, re-fragmenté en trames par `ydraw-bridge`) :
**129029** (position GNSS complète), **129539** (DOP/mode de fix), **129540** (GSV
satellites en vue), **128275** (Distance Log, 14 o.) et l'**AIS** de la balise
MOB : **129038** (Class A position), **129809** (static msg 24A nom). Les champs
AIS sont bit-packés (ordre N2K LSB d'abord).
**UNE description par PGN, deux sorties** (2026-12-14) : chaque émetteur `e_*`
décrit son PGN une fois, champ par champ dans l'ordre de la trame — `J()`
fragment JSON, `B()` champ binaire au bit près (par tranches d'un octet), `N()`
les deux — et `send()` sort la ligne JSON et/ou la trame. Avant, chaque PGN était
écrit deux fois (fonctions `e_*` JSON et `a_*` binaires, deux ordonnanceurs) :
code −15 %, CPU un peu plus bas (les valeurs ne sont calculées qu'une fois), et
sorties identiques sauf la priorité JSON du 129291 (4 → 3, alignée sur la trame ;
n2k-mux ignore la priorité). Corrigé au passage : en `--actisense-out`, la
vitesse de roulis du 130842 sortait toujours à 0 en trame (boat_rates appelé
deux fois au même instant). Plus de cibles AIS factices (supprimées le
2026-11-18 : la chaîne simulée relaie l'AIS réel du bus). `--no-ais` coupe aussi l'AIS en mode `--actisense`. Les facteurs
d'échelle et offsets de bits sont validés par aller-retour dans `analyzer -format
YDWG02 -json` (chaîne complète) et `-format FAST -json`.

## Architecture

The parser (`src/jsonl.h`, `src/jsonl.c`) is deliberately **not** a general-purpose
JSON parser. Key design constraints to preserve when modifying it:

- **Zero per-line dynamic allocation.** The caller owns all storage: `jsonl_parse`
  fills a caller-provided `jsonl_msg_t`, and every string is a fixed-size buffer
  (`JSONL_*_LEN` / `JSONL_MAX_FIELDS` in the header). Do not introduce malloc per
  message.
- **Single left-to-right pass, no tree.** It extracts the known top-level keys
  (`src`, `pgn`, `prio`, `dst`, `timestamp`, `description`, `fields`, `version`)
  and flattens the nested `fields` object. `skip_value()` walks over anything
  unrecognized without failing the line.
- **Tolerant by design.** Unknown keys, missing fields, and malformed sub-values
  are skipped, not fatal. Every loop must MAKE PROGRESS on unexpected input
  (`skip_junk`): a stray `]` or `}` where a key was expected made the parser spin
  forever — daemon alive, 100 % CPU, never restarted by systemd (found by fuzzing
  on 2026-12-14, regression test in `make test`). Only the header scalars are
  reset per line; fields beyond `n_fields`/`n_list` are stale and never read. A line whose top-level object is never
  closed (truncated upstream) is rejected: its last number may be cut too.
  A line is considered useful (returns `true`) only if it
  has a `pgn` or is the canboat header line (`{"version":...}`, flagged
  `is_header`).
- **Field value typing.** Each field is typed as `JSONL_NUM`, `JSONL_STR`,
  `JSONL_NV` (the canboat `{"value":N,"name":"S"}` enum shape — both stored), or
  `JSONL_NULL`. Use the accessors `jsonl_get`, `jsonl_get_num`, `jsonl_get_str`
  rather than indexing `fields` directly; the `_num`/`_str` helpers return false
  on absent or type-incompatible fields and leave the out-param untouched.

Known limitations baked in intentionally: `\uXXXX` escapes are not decoded (the
4 hex digits are skipped and a `?` inserted — relevant canboat fields are ASCII).
Arbitrary arrays inside `fields` are still skipped (`JSONL_NULL`), **except** the
canboat repeating set emitted under the key `"list"` (e.g. the satellite list of
PGN 129540): it is captured into `jsonl_msg_t.list[]` (fixed cap `JSONL_MAX_LIST`,
32 — un récepteur multiconstellation dépasse couramment 18 satellites en vue, et
la liste était tronquée en silence ; 32 sats = 8 phrases GSV = `MAP_MAX_SENT`)
× `JSONL_LIST_FIELDS`, zero-alloc) and read via `jsonl_list_count` /
`jsonl_list_get_num` / `jsonl_list_get_str`.

When adding a new module, follow the existing Makefile pattern: add a
`$(BUILD)/<mod>.o` to the relevant target's prerequisites and, if it ships a test
harness, give it its own `<name>: ... build/<name>.o` rule like `test_jsonl`.

## Roadmap / modules à venir

Modules prévus (ordre d'implémentation) :
(a) jsonl     — parser JSON-lines [FAIT, validé sur bus réel : 615/615, 0 échec]
(b) registry  — table src→identité stable via PGN 60928 + 126996
                identité = Model Serial Code, cascade vers Unique Number
                [FAIT, validé sur banc réel : Veratron GO + DataHub PredictWind
                 résolus (serial), corrélation 60928+126996 par src OK]
                suit les devices par Unique Number + fabricant (le numéro n'est
                unique que chez UN fabricant) à travers les changements d'adresse ;
                les enregistrements orphelins sont recyclés (64 cases) ; testeur : ./test_registry
                IMPORTANT : les identités ne circulent PAS en passif. Il faut
                émettre une ISO Request (PGN 59904) demandant 60928 puis 126996
                pour que les devices répondent. Le daemon (f) devra donc émettre
                (actisense-serial SANS -r, mode bidirectionnel) au démarrage puis
                périodiquement. Format trame TX : ,prio,pgn,src,dst,bytes,b0,b1,...
                ISO Request 60928 à tous : ,6,59904,0,255,3,00,ee,00
                ISO Request 126996 à tous : ,6,59904,0,255,3,14,f0,01
                (certains devices, ex. Veratron, ne répondent 60928 que sur
                 requête DIRIGÉE dst=<addr>, pas en broadcast).
(c) nmea0183  — générateur de phrases 0183 + checksum
                [FAIT, testeur ./test_nmea0183 : 0 échec, ancres + auto-cohérence]
                noyau nmea_begin / nmea_add(spec, …) / nmea_end (checksum XOR) :
                une chaîne `spec` décrit les champs, un code par champ (fN réel,
                wN entier sur N chiffres, c caractère, =x fixe, e vide, E signé
                E/W, a/o lat/lon, t heure, d date… cf. nmea0183.h) ; chaque
                constructeur tient en une ligne (nmea_fmt). Virgules et caractères
                écrits SANS vsnprintf : le formatage systématique coûtait 3,5 % de
                CPU au daemon (mesuré). Constructeurs :
                HDG HDT HDM VTG GLL MWV DPT MTW ROT RSA VHW VLW XDR(+attitude) MDA ZDA
                zéro alloc (nmea_t fourni) ; champ absent = NMEA_NA (NaN) → vide ;
                variation/déviation signées (Est +) ; talker par défaut "II".
                Statut A seulement si la donnée est là (GLL, VTG, MWV, RMC, GGA) ;
                jamais « 360.0 » (code gN) ni « -0.0 ».
                Reste à câbler par l'arbitre (e) selon le champ Reference, etc.
(d) config    — parser INI (sources nommées, priorités, cas spéciaux)
                [FAIT, testeur ./test_config : 0 échec]
                sections [output] talker, [sources] nom→identité,
                [priority] "pgn[/discriminant] = [mode:] liste", [ignore] src/pgn,
                [rate] "type_phrase = intervalle_min_ms" (throttle sortie 0183,
                tolérance 10 % pour la gigue, débit moyen tenu : thr_due).
                modes : priority (défaut) | min (profondeur) | max (loch) | fusion (AIS).
                config_mode_effective(pgn, mode) : min ne vaut que pour 128267, max
                que pour 128275, fusion que pour l'AIS (config_pgn_is_ais, liste
                partagée avec aisdedup) ; ailleurs le mode vaut priority. Sans ce
                repli, « 129025 = max: SCX, VER » acceptait toutes les sources (GLL
                entremêlées, aucun filtrage vcan0/2700). L'UI ne propose que les
                modes utiles (modesOf) et marque un mode existant « (= priority) ».
                config_rule(pgn,disc) préfère la règle au discriminant le plus
                spécifique (préfixe) puis la générique. Une ligne de plus de 510
                caractères est coupée dans un commentaire, refusée ailleurs, de la
                même façon depuis un fichier ou une chaîne (le daemon refusait un
                long commentaire que l'UI venait de valider). config_rate_ms(type) → ms.
                zéro alloc, tolérant.
(e) arbiter   — cœur : clé (pgn, src, discriminant) → source retenue
                [SÉLECTION FAITE, testeur ./test_arbiter : 0 échec]
                arbiter_decide(msg, now_ms) → ARB_ACCEPT / REJECT_* / IGNORED.
                priority = 1re source vivante (failover par timeout, déf. 5 s) ;
                VIVANTE = a publié sa DONNÉE principale (`carries_data` : position,
                cap, vent, profondeur… ; « no GNSS » du 129029 = sans donnée), et
                non plus seulement émis. Avant (2026-12-22), un GPS prioritaire
                sans point, mais bavard, bloquait le secours : GLL vides sans fin.
                Elle reprend la main dès que sa donnée revient. Personne n'a de
                donnée : la 1re qui émet (phrases vides, statut V). min/max/fusion
                inchangés. PGN absent de la table = présumé porteur ;
                min/max/fusion = toutes les sources listées vivantes participent.
                table pgn→champ discriminant codée en dur (130306/127250 →
                "Reference", 130316/130312 → "Temperature Source"/"Source").
                exclut d'office src<=0 et PGN>=262144, + liste [ignore].
                2e passe (mapping) : module mapper (src/mapper.{h,c}).
                [FAIT, testeur ./test_mapper : 0 échec, + validé bout-en-bout
                 sur capture Veratron réelle : GLL/VTG/ZDA/GGA corrects]
                mapper_map(msg, decision, now) → 0..N phrases 0183. Couvre :
                129025→GLL, 129026→VTG, 126992→ZDA, 129029→GGA + RMC, 129539→GSA,
                129540→GSV (paginé 4 sats/phrase, via jsonl_msg_t.list[]),
                127250→HDG+HDM/HDT, 127251→ROT, 127257→XDR,
                130306→MWV(R)|MWV(T)+MWD,
                127245→RSA, 129291→VDR (courant), 128259→VHW, 128275→VLW,
                130316→MTW|MDA(air) (130312 déprécié aussi accepté), 130314→MDA(press),
                128267→DPT (minimum des DST, état interne par source).
                AIS/VDM délégué à n2kd ; fusion/dédup MMSI = module aisdedup
                (mode n2k-mux --ais-json), testeur ./test_aisdedup : 0 échec.
(f) daemon    — main : stdin(analyzer) → arbiter → stdout(kplex)
                [FAIT, binaire ./n2k-mux ; validé LIVE en forme de prod sur le
                 banc : ISO Request émises → Veratron résolu → GLL/VTG/ZDA/GGA
                 produits en temps réel, checksums OK]
                pipeline : jsonl_parse → registry_observe → arbiter_decide →
                mapper_map → [throttle 0183] → stdout. horloge CLOCK_MONOTONIC
                (now_ms). BOUCLE PILOTÉE PAR poll (200 ms), PAS par l'arrivée des
                lignes : les tâches périodiques (ISO Request, sources/stats/
                perdants) tournent même si l'amont se TAIT sans mourir. Avec
                l'ancien while(fgets(...)), un flux muet gelait toutes les
                publications — les JSON gardaient les derniers débits non nuls et
                l'UI web montrait une chaîne vivante alors que plus rien
                n'arrivait. Lecture des lignes maison (lr_fill/lr_line), la stdio
                étant incompatible avec poll ; ligne lue EN PLACE dans le tampon,
                sortie vidée quand plus aucune ligne n'attend (cf. CPU du daemon). Effet de bord : SIGHUP est
                désormais immédiat (poll n'est pas redémarré). throttle : table type→dernière émission ; section [rate]
                de l'INI ; une rafale multi-phrases (pages GSV) passe en entier
                dès l'ouverture du gate (sinon pagination cassée). Clé du throttle =
                (PGN, type) et NON le type seul : deux PGN peuvent produire le
                même type (127257 attitude et 130842 vitesses → XDR ; 130306
                Apparent et True → MWV) et, avec une clé par type, celui
                programmé en premier rafraîchissait le compteur à chaque tour —
                l'autre n'était pas ralenti mais AFFAMÉ, zéro phrase (constaté
                le 2026-11-16 : XDR = 1000 → 6 attitudes, 0 vitesse en 6 s).
                Chaque producteur a donc son intervalle ; le débit total d'un
                type vaut [rate] × nombre de producteurs.
                usage : n2k-mux [config.ini] [--tx FIFO] [--tx-interval SEC]
                        [--no-0183] [-v]
                --tx : émet les ISO Request (PGN 59904) sur un FIFO relié au
                stdin d'un actisense-serial bidirectionnel (SANS -r). FIFO ouvert
                en O_RDWR|O_NONBLOCK (évite l'interblocage de rendez-vous).
                config de référence : n2k-mux.ini.example.
                SIGHUP : relit le fichier de config À CHAUD (sans redémarrage) —
                ne remplace l'active QUE si le parsing réussit, sinon garde
                l'ancienne et logue l'erreur. Vaut pour le mode principal ET
                --ais-json. Avec signal() (SA_RESTART), fgets n'est pas interrompu
                → effet à la ligne suivante (sans objet pour un flux vivant).
                C'est ce que l'UI web utilise pour « Enregistrer » sans root.
                --sources CHEMIN : publie périodiquement les sources vues en JSON
                (module sources, défaut interval 5 s) pour l'UI web.
                --stats CHEMIN : publie le débit par PGN (hz + total), la charge
                de bus N2K ESTIMÉE et "last_msg_age_s" (âge du dernier message
                reçu, -1 si aucun) en JSON (module stats, défaut 5 s). L'âge est
                la SEULE façon de distinguer « chaîne calme » de « chaîne morte »,
                un débit nul valant pour les deux ; l'UI web affiche un bandeau
                « Plus rien n'arrive du réseau » au-delà de 10 s. Écriture finale à l'arrêt. Aussi un
                résumé sur stderr en -v. Charge estimée car on est en aval de
                l'analyzer (messages, pas trames CAN) : trames/message via table
                fast-packet, charge ≈ trames/s × 130 bits / 250 kbit/s (±15 %).
                --no-0183 : désactive toute génération 0183 ; l'arbitrage continue
                (registre/sources/stats). Prélude au futur flux N2K arbité (qtVlm
                sait lire le N2K natif sur CAN ou réseau).
                Module netout (src/netout.{h,c}, testeur ./test_netout) : serveur
                TCP de diffusion (fan-out vers N clients), zéro alloc, sockets non
                bloquants. TCP_NODELAY sur chaque client : avec Nagle, les petites
                trames partaient par rafales (aggravées par l'accusé retardé du
                client), et qtVlm distant, qui déduit la vitesse des positions
                successives, voyait sa vitesse et son TWA osciller (2026-09-14 ;
                confirmé par le test « bateau arrêté → TWA figé »). Un message COMMENCÉ est terminé (send_all : jusqu'à 5
                attentes de 20 ms) ; un client qui reste bouché en cours de message
                est FERMÉ plutôt que de recevoir une trame tronquée — l'envoi
                partiel était auparavant compté comme réussi et le reste jeté.
                `netout_accept_tick` : accept() au plus toutes les 200 ms, pour
                les boucles par trame (n2k-filter, ydraw-bridge). Testé et PRÊT mais PAS encore lié au daemon — réservé au
                futur flux N2K arbité (kplex reste l'endpoint 0183 : il fusionne
                instruments + AIS, fait UDP/multi-sorties, ce que netout ne fait pas).
                Module ydraw (src/ydraw.{h,c}, testeur ./test_ydraw) : formateur
                YDRAW (Yacht Devices RAW text) + (dé)codage de l'ID CAN 29 bits
                (J1939/N2K). qtVlm ≥ 5.12.27 lit le N2K réseau en YDRAW (auto-détecté
                sur source NMEA TCP/UDP). Futur flux : trames arbitrées → YDRAW →
                netout (TCP) → qtVlm local/distant. Testé, PAS encore lié au daemon.
                Outil ./ydraw-bridge (src/ydraw_bridge.c) : pont de TEST qui lit le
                format actisense sur stdin et sert en YDRAW/TCP. Single-frame (len≤8)
                en une trame ; fast-packet (len>8, déjà réassemblé par actisense :
                AIS, GNSS 129029…) RE-FRAGMENTÉ en trames CAN (qtVlm réassemble).
                Trames d'une même lecture envoyées en un seul envoi par client.
                Permet de valider la réception N2K de qtVlm AVANT socketcan/PEAK :
                  actisense-serial ... | tee >(ydraw-bridge --port 2600) | analyzer -json | n2k-mux ...
                puis dans qtVlm : source NMEA TCP → <o3nav>:2600.
                VALIDÉ LIVE le 2026-06-19 sur bus RÉEL (NGX-1) avec qtVlm beta2 :
                  actisense-serial -r -s 230400 /dev/ttyNGX1 | ./ydraw-bridge --port 2600
                → constellation GPS (satellites) ET cibles AIS réelles affichées
                (129038/39/41, 129794, 129809/810 ; noms via static). Voir mémoire.
(g) web       — interface de gestion WEB (src/web.c, binaire ./n2k-mux-web,
                make n2k-mux-web ; 0 warning ; SEULE interface de gestion).
                [FAIT, validé bout-en-bout : endpoints + reload web→SIGHUP live]
                Mini serveur HTTP zéro-dépendance (C11, réutilise le module
                config) servant une SPA embarquée. La page est dans
                src/web_page.html, compressée en gzip AU BUILD (gzip -9n, od →
                build/web_page.h) et servie telle quelle avec Content-Encoding:
                gzip : 111 Ko de page → 41 Ko dans le binaire et sur le réseau.
                `curl --compressed` pour la lire ; make test vérifie qu'elle se
                décompresse octet pour octet en src/web_page.html. La page de
                connexion (LOGIN) reste une chaîne C non compressée.
                Favicon (2026-12-16) : src/favicon.ico VERSIONNÉ, produit par
                scripts/make_favicon.py (Pillow + Liberation Sans, à relancer
                seulement si le dessin change ; sortie reproductible), embarqué
                tel quel (od → build/favicon.h, ~4 Ko), servi par GET
                /favicon.ico AVANT le contrôle d'accès (page de login comprise).
                Le même logo, en SVG, est dans l'en-tête de la page : sortie de
                `scripts/make_favicon.py --svg`, recopiée dans web_page.html.
                Mono-client séquentiel (outil d'admin) ; tampons fixes, zéro alloc.
                Endpoints : GET / (page), GET /api/sources|stats|busmap (relaie
                les JSON du daemon), GET /api/rules (INI parsé → JSON structuré :
                sources, règles, modes, rates, ignore, talkers, sentences, no_n2k/
                no_0183), GET /api/config (INI brut), POST /api/validate
                (config_parse_string → {ok,line,err}), POST /api/config (valide
                PUIS écrit l'INI PUIS lance --reload-cmd ; en-tête X-N2K-Chain
                exigé, cf. ÉTANCHÉITÉ).
                Tout POST exige l'en-tête `X-N2K-Mux` (403 sinon), que la page
                ajoute à ses fetch : protection anti-CSRF, un formulaire d'un
                autre site ne peut pas le poser (identifiant HTTP Basic déjà
                mémorisé par le navigateur). Et un corps COMPLET selon
                Content-Length (411 sans, 413 trop gros, 400 incomplet) : un corps
                coupé par un lien lent était validé puis ÉCRIT tel quel.
                REFONTE du 2026-12-30 (« manque d'intuitivité pour qui la consulte
                rarement ») : visiteur visé = l'utilisateur six mois après, sur PC ;
                mots du bord d'abord, codes NMEA en second. QUATRE onglets :
                « État » (verdict en une phrase, points à vérifier regroupés PAR
                APPAREIL, puis chaque donnée avec sa valeur et sa source),
                « Données » (ex-Arbitrage : une ligne par règle, éditeur qui se
                déplie ; min/max/fusion en toutes lettres, talker, variantes et
                coupure dans « Réglages rares »), « Appareils » (ex-Sources : noms,
                « Il remplace X », Oublier, Ignorer), « Simulateur ». Anciennes
                ancres #sources et #arbitrage redirigées. Aide + glossaire (HOW, GLO).
                ÉDITION 100% STRUCTURÉE : UN seul brouillon (ARB, contre BASE = config
                en service) et une barre d'enregistrement commune qui liste les
                changements en clair (`changes`). « Enregistrer » régénère tout l'INI
                (arbIni → genIni) ; arbIni REPREND de la config lue ce qui n'a pas de
                ligne (no_n2k, no_0183, talkers, sentences) ; N2K, phrases, talker et
                coupure valent pour le PGN entier. mergeSrcNames garde les sources
                absentes du bus. Pièges, tous couverts par scripts/test-web-page.js :
                - rattacher un discriminant observé à sa règle comme config_rule
                  (préfixe, le plus long gagne) : `ruleFor` ;
                - ROWS tient les réglages, pas leur rang : attach() en insère entre
                  deux dessins, et un clic modifiait la donnée voisine ;
                - « Revenir en arrière » écrit une config entière : refusé si la
                  chaîne (sim/real) ou la config a changé depuis (`undoOk`), sinon les
                  réglages du simulateur partaient dans la config réelle ;
                - une variante vidée de ses sources n'écrit pas de règle, le daemon
                  retombe sur la règle parente : `fold` le montre ;
                - --ais-json ne lit pas [ignore] : couper l'AIS décoche aussi VDM.
                Alertes (`state`, `never`, `issues`) : « n'envoie plus rien » dès que
                plus aucune donnée n'arrive, « ne répond pas » après 75 s (`here`, car
                les ISO Request partent toutes les 30 s) ; variante jamais émise alors
                que les autres arrivent = prévue d'avance, pas une panne ; PGN jamais
                émis depuis le démarrage = signalé ; silence des cibles AIS ≠ panne,
                absence du récepteur = panne. Rien n'est signalé avant up_s = 45.
                Masquage par chaîne (localStorage hide_real / hide_sim), oublié quand
                le problème cesse, toujours cité dans le verdict.
                Publié par le daemon pour cela : busmap.json « v » (dernière valeur de
                chaque source, lue au plus 1 fois/s ; la POSITION du bord est donc
                dans /run/n2k-mux/busmap.json), sources.json « age_s », stats.json
                « up_s ». La page tolère un daemon plus ancien, sans ces champs.
                Config refusée : GET /api/rules rend 500 + cause et ligne, jamais des
                règles vides (que la page aurait enregistrées). GET /api/config et
                POST /api/validate restent disponibles (plus d'éditeur INI brut).
                0183 rapporté à 38400 bauds (STATS_0183_REF_BAUD, `out_ref_baud`).
                Sauvegarde SANS root : « Enregistrer » écrit le fichier (user) et
                exécute --reload-cmd (ex. "pkill -HUP -x n2k-mux") → le daemon
                relit à chaud (cf. SIGHUP plus haut). Plus de pkexec/systemctl.
                usage : n2k-mux-web [config.ini] [--sources P] [--stats P]
                  [--port N (défaut 8080)] [--bind ADDR (défaut 127.0.0.1 ;
                  0.0.0.0 = LAN)] [--reload-cmd CMD] [--auth user:pass].
                Sauvegarde : l'éditeur régénère l'INI ENTIER depuis les structures
                parsées, mais le serveur le FUSIONNE dans le fichier existant via
                le module inimerge (src/inimerge.{h,c}, testeur ./test_inimerge) :
                commentaires, ordre des sections, orthographe des clés, alignement
                du '=' et colonne des commentaires de fin de ligne sont préservés ;
                seules les valeurs changent. Une clé retirée par l'éditeur est
                supprimée, une clé nouvelle ajoutée en fin de section, une section
                nouvelle en fin de fichier. Si la fusion déborde ou si son résultat
                ne se relit pas, on écrit le contenu régénéré tel quel (l'édition
                n'est jamais perdue). Puis copie en `<config>.bak` et écriture
                atomique (temporaire + rename).
                --auth : authentification (toutes routes). PAGE DE CONNEXION au
                lieu du popup HTTP Basic (2026-09-18, comme polar_doctor) : POST
                /login pose le cookie n2k_auth = HMAC-SHA256(secret, "user:pass")
                (module src/sha256.{h,c}, testeur ./test_sha256 sur les vecteurs
                FIPS 180-2 / RFC 4231 : aucune dépendance ajoutée), HttpOnly,
                SameSite=Strict, Max-Age un an. Secret de 32 octets aléatoires en
                0600 dans --secret (défaut $STATE_DIRECTORY/web_secret, l'unité
                pose StateDirectory=n2k-mux) : cookies valides après redémarrage,
                invalidés par un changement de mot de passe. /logout efface le
                cookie (bouton ⏻, affiché si GET /api/auth dit auth). 5 échecs →
                refus 30 s, PAR ADRESSE, communs au formulaire et à HTTP Basic,
                SANS sleep (la boucle poll ne servirait plus personne).
                401 désormais SANS WWW-Authenticate (c'est lui qui ouvre le popup) ;
                la page renvoie vers la connexion sur tout 401. HTTP Basic reste
                accepté (curl -u), comparé à temps constant. Nom de cookie
                distinct de polar_doctor (pd_auth) : même hôte, les cookies ne
                sont pas isolés par port. POST /login est dispensé de X-N2K-Mux. HTTP Basic n'est PAS
                chiffré (LAN/tunnel/terminateur TLS). Service : variable WEB_AUTH,
                transmise par l'ENVIRONNEMENT (N2K_MUX_WEB_AUTH) et non sur la ligne
                de commande (argv est lisible via /proc par tout utilisateur local).
                REFUS DE DÉMARRER si --bind n'est pas local (127.x / ::1) et qu'aucune
                auth n'est configurée : l'interface écrit la config et déclenche le
                reload, elle ne s'ouvre pas au réseau sans mot de passe. Dérogation
                explicite : --allow-anonymous.
                --trust-ip IP,... (env N2K_MUX_WEB_TRUST_IP ; service WEB_TRUST_IP,
                2026-12-16, pour le MFD B&G sans clavier) : adresses IPv4 admises
                SANS mot de passe, tous droits (choix de l'utilisateur), via
                getpeername dans handle_client. Seulement sous un nom d'hôte local
                (host_local : IP, sans point, .local/.lan/.home.arpa/.internal),
                sinon une page piégée dans le navigateur de l'écran hériterait de
                la confiance (DNS rebinding). X-N2K-Mux reste exigé sur les POST.
                Pont daemon→web : module sources (src/sources.{h,c}, testeur
                ./test_sources) → JSON (défaut /run/n2k-mux/sources.json) ; chaque
                source porte sa liste de PGN publiés (registry suit pgn→compteur
                par device) → « Tous ses messages ».
                Consultable depuis tablettes/téléphone sans X-forwarding, cohérent
                avec la direction « tout réseau ».
                Onglet « Simulateur » : bascule d'activation et SIX réglages,
                bateau (hdg, stw), courant (set, drift), vent vrai (twd, tws).
                TWA, AWA et AWS ne se règlent pas : ils sont calculés et
                apparaissent dans le tableau des valeurs déduites. Chaque réglage a une case « auto » qui
                redonne la main à la sinusoïde (depuis la refonte : un menu
                fixe / varie / suit le vent / selon la polaire ; un réglage
                automatique montre sa valeur du moment, son centre restant en data-c). Curseur et champ numérique liés,
                écriture différée de 250 ms (un geste de curseur produit beaucoup
                d'événements). Sous les réglages, le tableau des VALEURS DÉDUITES
                (lu dans le fichier d'état du simulateur) montre chaque grandeur
                avec son étiquette « réglé » ou « déduit », rafraîchi toutes les
                3 s. GET/POST /api/sim ; le corps EST le fichier de pilotage
                (même format que n2k-sim --control), validé clé par clé puis
                écrit en temporaire + rename. --sim-control CHEMIN (défaut
                /etc/n2k-mux/sim.ctl), --sim-state CHEMIN (défaut
                /run/n2k-mux/sim.state), et --sim-start/--sim-stop CMD
                facultatives pour que la bascule pilote la chaîne entière.
                Sous les six réglages : « Vent aléatoire » (bascule + amplitude
                totale de la force en %, de la direction en degrés, durée des
                séquences en minutes) et « Polaire » (menu + « vitesse surface
                calculée par la polaire », qui grise la STW). Le tableau des
                valeurs déduites ajoute TWA/TWS eau et la base du vent, avec les
                étiquettes « polaire » et « aléatoire ». Les angles à l'étrave
                (TWA, AWA, TWA eau) s'y lisent en 0-180° + bord (« 100° bâbord »),
                à la marine ; l'état publié et les sorties NMEA/N2K restent en
                0-360°, imposé par les normes (MWV, 130306). GET /api/polars liste
                les .pol/.csv de --polar-dir (défaut $HOME/.qtVlm/polar, V
                MAJUSCULE ; le service tourne en root, poser POLAR_DIR), chacun
                avec son état de lecture. Le POST n'accepte qu'un NOM de fichier
                présent et lisible dans ce dossier et écrit le chemin complet :
                aucun « ../ » ne passe. Les réglages s'affichent SANS attendre la
                liste des polaires, qui lit chaque fichier (lent sur carte SD).
                Onglet ouvrable par l'ancre de l'adresse (#etat, #donnees, #appareils,
                #sim), mémorisée au changement d'onglet.
                BOUCLE PAR poll : une connexion acceptée n'est servie qu'une fois
                sa requête arrivée. L'ancien accept → recv bloquant servait dans
                l'ordre d'arrivée, et une connexion ouverte à vide — ce que font
                les navigateurs par anticipation — gelait toutes les requêtes
                suivantes près de 2 s (mesuré). Connexion muette fermée à 10 s.
                Une requête PARTIELLE attend dans la table (`req_ready`, MSG_PEEK,
                2 s au plus) sans occuper le serveur.
                esc() échappe aussi " et ' (utilisé dans des attributs HTML : un guillemet
                dans un nom de polaire ou d'appareil injectait du HTML).
                Bascules en-tête : langue FR/EN (dictionnaire TX, clé → [fr, en], lu par T(clé),
                textes statiques via data-i18n) et thème sombre/clair (couleurs en
                variables CSS, palette .light) ; choix mémorisés en localStorage.
                Langue par défaut = celle du navigateur (navigator.language : FR si
                préfixe « fr », sinon EN) ; thème par défaut = préférence système
                (prefers-color-scheme : clair si le système est en clair, sinon
                sombre). Un choix explicite (bascule) prime via localStorage.

## Chaîne de production

NGX-1 en mode TRANSFER (N2K brut, 230400) — surtout PAS Convert
  → actisense-serial -s 230400 /dev/ttyNGX1 < tx.fifo   (bidirectionnel pour --tx)
  → tee ydraw.fifo ──→ ydraw-bridge --port 2700  (N2K YDRAW → qtVlm natif)  [OPTIONNEL]
  → analyzer -json -nv          (-nv requis par n2kd ; notre parser le gère)
  → tee ─┬→ n2k-mux conf --tx tx.fifo --sources sources.json --stats stats.json ─┐ (instruments → stdin kplex)
         └→ n2k-mux --ais-json conf → n2kd  (AIS → TCP 2599) ─┘
  → kplex (mode=foreground : lit stdin + client tcp 2599) → TCP 10110 / log
    (diffusion UDP coupée par défaut : elle réveillait tout le LAN)
  → qtVlm (0183 sur 10110 ET/OU N2K sur 2700), tablettes

Tout est lancé par n2k-mux.service ; kplex est le DERNIER maillon du pipeline
(plus de service kplex autonome → Conflicts=kplex.service). Voir n2k-mux.service,
kplex.conf.example, n2k-mux.env.example. L'UI web lit sources.json et édite conf.

Le service ne lance PAS un `bash -c` inline : il appelle le script **n2k-mux-run**
(installé dans $PREFIX/bin). Robustesse : la branche AIS passe par un FIFO nommé
($RUNTIME_DIRECTORY/ais.fifo) au lieu de `tee >(... | n2kd)` — l'ancienne
substitution de process laissait survivre n2kd → collision « Address already in
use » sur ses ports 2597-2602 au redémarrage. KillMode=control-group tue le cgroup
entier (0 zombie), et `ExecStartPre` fait un `pkill -f "[n]2kd"` de garde avant
chaque démarrage.

Surveillance par PID EXACTS (PAS `wait -n` nu) : le `wait -n` sur les jobs ne rend
la main qu'à la mort de TOUS les membres d'un pipeline, or le `tee` SURVIT par
défaut à une erreur d'écriture sur un pipe (il continue sur son autre sortie) →
la mort de kplex OU du n2k-mux principal était MASQUÉE (tee gardait candump/
analyzer vivants → pas de relance ; dégradation invisible : plus de stats.json,
web « zéro trames »). Corrigé (2026-06-25) dans n2k-mux-run ET n2k-mux-can-run :
(1) kplex lit le 0183 du n2k-mux principal via OUTFIFO ($RUN/out0183.fifo) au lieu
d'un pipe direct → kplex et le n2k-mux principal sont des jobs distincts dont on
tient le PID ; (2) `tee --output-error=exit` → le tee MEURT si une sortie casse
(ais.fifo, ydraw.fifo ou n2k-mux principal) au lieu de masquer ; (3) `wait -n
"${PIDS[@]}"` sur les PID exacts (n2k-filter/ydraw-bridge si actif, n2kd, kplex,
n2k-mux principal) — pas sur les jobs. La mort du filtre AIS amont est rattrapée
via tee→n2k-mux principal. VALIDÉ live (o3pi, bus réel) : `pkill kplex` ET `pkill`
du n2k-mux principal → relance complète sous quelques secondes (NRestarts
incrémenté à chaque fois). [2026-06-19, NGX-1 : `pkill kplex` → relance ~3 s OK.]

Relances SANS LIMITE (`StartLimitIntervalSec=0`, 2026-12-22, les trois unités) :
20 échecs en 600 s étaient atteints en une minute avec RestartSec=3, et l'unité
restait morte après un adaptateur débranché puis rebranché.

File de kplex : `qsize=128` dans [global] ET sur chaque sortie (2026-12-25). Son
défaut, 16, déborde sur les rafales du daemon (16 à 24 phrases chaque seconde) et
il jette les plus ANCIENNES en silence : GLL, VTG, ZDA, GGA perdues jusqu'aux deux
tiers sur 10110, alors que le daemon et le 2700 sont complets. Regrouper les
écritures (d5a7553) puis tenir la cadence de [rate] l'avait aggravé. Vérifier la
sortie de KPLEX, pas seulement celle du daemon. `make test` y passe des rafales
de 100 phrases avec les deux configs livrées.

Log kplex : kplex.conf.example NE journalise PLUS sur disque par défaut (le bloc
`[file] .../o3.log`, besoin local polar_doctor/o3nav, est COMMENTÉ). S'il est
activé sans que /var/log/kplex existe, kplex échoue à l'init et SORT → la chaîne
tombe (c'était la cause de la panne « zéro trames » du 2026-06-25). Les units
portent donc `LogsDirectory=kplex` → /var/log/kplex existe toujours, décommenter
le bloc suffit (pas de mkdir manuel).

Branche N2K (ydraw-bridge) : NON arbitrée ici (pas de --drop : Ignorer et N2K
décoché n'y agissent pas) et OPTIONNELLE dans n2k-mux-run (active si le binaire
$YDRAW = /usr/local/bin/ydraw-bridge existe). Elle tape les trames BRUTES actisense
(via ydraw.fifo, AVANT analyzer) et les sert en YDRAW/TCP. **Port 2700** par défaut
($YDRAW_PORT) car n2kd réquisitionne 2597-2602 (2600 inclus → collision sinon).
qtVlm : source NMEA TCP → <hôte>:2700 (auto-détection YDRAW), AIS+nav+sat décodés
nativement (qtVlm ≥ 5.12.27-beta2).

Interface web : **n2k-mux-web.service** SÉPARÉ (un restart de l'UI ne touche pas la
chaîne données). Lit /run/n2k-mux/sources.json+stats.json (publiés par le daemon),
sert sur 8080, « Enregistrer » écrit /etc/n2k-mux/n2k-mux.ini puis `pkill -HUP -x
n2k-mux` (reload à chaud des deux instances). Tourne en root (écriture config + log
kplex /var/log/kplex OK) ; ProtectSystem=true (PAS full) pour garder /etc inscriptible.
NB : le unit web n'a PAS de `Wants=` sur un service de données (sinon il le tire et,
avec Conflicts, annule l'autre chaîne) — `After=` seul, marche NGX-1 OU socketcan.

### Variante SOCKETCAN (adaptateur CAN type PEAK PCAN-USB) — prod par défaut sur o3nav

Quand o3nav est relié au bus par un adaptateur **socketcan** (PEAK) au lieu du
NGX-1, la chaîne devient (service **n2k-mux-can.service**, script **n2k-mux-can-run**) :

```
can0 (bus réel via PEAK, monté à 250 kbit/s)
 ├─► n2k-filter --in can0 --out vcan0 --ydraw-port 2700 --drop losers.txt
 │     trames brutes → arbitrage (jette les perdants) → vcan0 (N2K local qtVlm)
 │                                                    + YDRAW/TCP 2700 (N2K réseau)
 └─► candump can0 | candump2analyzer | analyzer -json -nv
       → tee ais.fifo → n2k-mux conf --tx-can can0 --losers losers.txt → kplex (10110)
                        n2k-mux --ais-json conf < ais.fifo → n2kd (AIS → 2599)
```

Principe = **filtre N2K→N2K (frame-passthrough)** : la couche DÉCISION (canboat +
n2k-mux) résout les identités (ISO Request émises en `--tx-can`, écrites en
`can_frame`) et publie les **perdants** `(pgn src)` dans `--losers losers.txt` ;
`n2k-filter` lit ce fichier (rechargé à chaud) et **ne réémet que les trames
retenues** sur vcan0 + YDRAW/TCP, SANS ré-encodage (recopie de la struct can_frame).
La liste est réécrite DÈS qu'un verdict change (au plus toutes les 100 ms) et
relue par n2k-filter toutes les 200 ms : à la période de 5 s, le secours restait
filtré plusieurs secondes de plus sur le N2K que sur le 0183.
Perdant = rejet PRIORITÉ ou HORS-RÈGLE ; tout le reste passe (fail-open), SAUF ce
que la config coupe : `no_n2k` et `[ignore] pgn` (ligne « pgn -1 »), `[ignore] src`
(ligne « -1 src »). Ces lignes viennent de la CONFIG, pas des messages vus : coupure
immédiate, PGN non décodés compris. Avant le 2026-12-26, une source ignorée n'étant
pas « perdante », elle disparaissait du 0183 mais passait sur vcan0 et le 2700.
Limite : la branche --ais-json ne lit pas [ignore] (l'AIS ignoré reste en 0183). Le verdict
est tenu par (pgn, src, discriminant) mais publié par (pgn, src), seul visible dans
l'ID CAN : un (pgn, src) n'est perdant que si TOUS ses discriminants récents le sont.
Avant, une source gagnante pour « Apparent » et perdante pour « True » basculait à
chaque message et n2k-filter jetait par intermittence ses trames gagnantes. Le DLC et
le PGN/src se lisent dans l'ID CAN 29 bits → filtrage trame par trame, fast-packet
transparent. **Charge bus MESURÉE** : le daemon draine son socket --tx-can (qui
reçoit tout le bus) → trames+DLC exacts → stats `"measured":true` (sinon estimée).
`ExecStartPre` du unit monte vcan0 + can0@250k au boot, avec `restart-ms 100`
(sinon un bus-off laisse can0 muet jusqu'à une intervention). NE PAS activer n2k-mux ET
n2k-mux-can en même temps (Conflicts). Modules : src/canfilter.c (n2k-filter),
src/cansock.c (AF_CAN : open, ISO Request, drain charge). Le NGX-1 reste documenté
pour qui n'a pas d'adaptateur socketcan.

CONTEXTE (cf. /home/ozolli/CR-NMEA-O3.pdf) : l'archi d'origine était NGX-1 en
mode Convert (N2K→0183 dans la passerelle) → kplex lisant /dev/ttyNGX1 en direct
(115200), priorité position SCX>Veratron gérée par l'ADRESSE N2K, sans arbitrage
logiciel. Le passage en Transfer + n2k-mux apporte : arbitrage par identité
stable, conversion de l'attitude (127257→XDR) et de la pression (130314→MDA) que
le NGX-1 Convert ne fait pas, et la dédup AIS.

Notes câblage AIS :
- n2kd lit le JSON sur stdin (EXIGE analyzer -json -nv), encode le VDM, sert le
  0183 sur TCP port+2 (défaut 2599 ; 2598 JSON ; 2601 AIS en JSON).
- --ais-json filtre en AMONT (en-tête + AIS de la source retenue par MMSI) → la
  sortie n2kd est 100% AIS. Avec une seule source AIS, n2kd direct suffit.
- AtoN DataHub (PGN 129041, ex. signalements de cétacés au nom long « ORCA -
  SIGHTING WHALE - 22HRS ») : le DataHub met "AIS Transceiver information" = 4
  ("Own information not broadcast") → n2kd encode en !AIVDO (vaisseau PROPRE), que
  qtVlm n'affiche PAS comme cible. --ais-json réécrit ce champ (2/3/4 → 0, channel
  A) pour le 129041 → n2kd émet !AIVDM → l'AtoN s'affiche avec son titre complet
  (nom + Name Extension ; n2kd encode déjà l'extension). Le nom complet est dans
  le STRINGLAU du N2K ; côté N2K natif (port 2700) qtVlm tronquait l'affichage à
  20 — CORRIGÉ par Philippe (qtVlm) le 2026-06-24, comme l'espace de la frontière
  nom/extension à 20 car. Le N2K natif affiche donc désormais le nom complet, en
  casse mixte et avec accents (meilleure source que l'AIS 0183 pour les AtoN).
  L'AIS 6-bit est MAJUSCULES seulement : n2kd transforme les
  minuscules en espaces, donc --ais-json met le nom de l'AtoN en MAJUSCULES avant
  n2kd (a-z→A-Z, en place). Validé : « Grand dauphin Whale Age 352 Hrs » →
  « GRAND DAUPHIN WHALE AGE 352 HRS », payload VDM complet.

## Règles d'arbitrage

- Clé d'arbitrage : (pgn, src, discriminant)
  discriminant = "Reference" pour vent 130306 (Apparent/True) et cap 127250 (Magnetic/True)
                 "Temperature Source" pour 130316 (Sea→MTW eau / Outside→MDA air ;
                 130312 déprécié reste accepté)
- Priorités : cap/attitude/position = SCX-20 > Veratron > MADBrain
              vent/safran = MADBrain
              profondeur = min(DST bâbord, DST tribord)  [sécurité]
              loch (distance eau) = max(DST bâbord, DST tribord)  [le capteur
                hors de l'eau cesse de compter → sous-estime]
              vitesse surface = MADBrain
              AIS = fusion em-trak + DataHub, dédup par MMSI
- Ignorer : PGN 262xxx (messages contrôle CANboat/Actisense). **src=0 n'est PAS
  exclu** : 0 est une adresse NMEA 2000 légale, et les messages de contrôle sont
  déjà écartés par leur numéro de PGN. Seul `[ignore] src` peut exclure une
  adresse explicitement.
- AIS/VDM : TRANCHÉ → délégation à canboat n2kd (encodeur VDM éprouvé). n2k-mux
  ne génère PAS de VDM. La dédup/fusion par MMSI se fait EN AMONT de n2kd via le
  mode `n2k-mux --ais-json` (JSON→JSON). Priorité em-trak (AIS) > DataHub (DH),
  encodée par l'ordre "fusion: AIS, DH". Validé live (631 !AIVDM + multi-fragments).

## Table de conversion PGN → NMEA 0183

Sources du bord (par nom logique, à mapper sur Model Serial Code dans l'INI) :
SCX = Furuno SCX-20 · MAD = MADBrain · DST_BB / DST_TB = DST810 bâbord/tribord
AIS = em-trak B953 · VER = Veratron GO · DH = DataHub PredictWind · M510 = IC-M510E

| PGN | Discriminant | Sources (ordre priorité) | Phrases 0183 |
|------|-------------|--------------------------|--------------|
| 129025 | — | SCX > VER > MAD | GLL |
| 129026 | — | SCX > VER > MAD | VTG |
| 129029 | — | SCX > VER | GGA, RMC |
| 129539 | — | SCX > VER | GSA (mode fix + PDOP/HDOP/VDOP) |
| 129540 | — | SCX > VER | GSV (satellites en vue, paginé 4/phrase) |
| 126992 | — | SCX > VER > MAD | ZDA |
| 127250 | Reference (Magnetic/True) | SCX > MAD | HDG, HDT, HDM |
| 127251 | — | SCX > MAD | ROT |
| 127257 | — | SCX > MAD | XDR (pitch/roll) |
| 130842 | — | SCX (Furuno seul) | ROT (lacet) + XDR (RRATE/PRATE/YRATE) |
| 130306 | Reference (Apparent/True) | MAD | MWV(R) si Apparent ; MWV(T)+MWD si True |
| 127245 | — | MAD | RSA |
| 129291 | — | MAD | VDR (courant : set vrai/mag + drift) |
| 128267 | — | min(DST_BB, DST_TB) | DPT |
| 128259 | — | MAD | VHW |
| 128275 | — | max(DST_BB, DST_TB) | VLW (distance dans l'eau) |
| 130316 | Temperature Source = Sea | DST_BB > DST_TB | MTW |
| 130316 | Temperature Source = Outside | SCX | MDA (temp air) |
| 130314 | — | SCX | MDA (pression) |
| 129038/39/40/41, 129793/94/95/96/97/98, 129801/02, 129809/810 | — | fusion AIS + DH (dédup MMSI) | VDM |
| 129808 | — | M510 | DSC, DSE |

### Règles de génération
- **HDG** porte cap magnétique + déviation + variation (le plus complet) ; **HDT** = cap vrai ; **HDM** = cap magnétique seul. Générer selon le champ Reference du 127250.
- **MWV(R)** = vent apparent (Reference "R") ; **MWV(T)** = vent vrai (Reference "T") ; **MWD** = direction/vitesse vent vrai/sol. Le 130306 Apparent → MWV(R) ; le 130306 True → MWV(T) + MWD.
- **MDA** (Meteorological Composite) agrège pression (130314, champs 3-4 en bar) + température air (130316/Outside, champ "Temperature"). Une seule phrase MDA pour les deux : le mapper garde la dernière valeur de chacune (fenêtre `MAP_MDA_FRESH_MS`, 30 s) et la **pression cadence** l'émission ; la température ne déclenche la phrase que si la pression manque (appareil absent du bus). Sans cela chaque PGN émettait sa propre MDA en vidant le champ de l'autre.
- **GGA** : la qualité de fix vient du champ "Method" du 129029 via la table GNS_METHOD de canboat (`gga_quality`), comparaison INSENSIBLE à la casse — « no GNSS » est en minuscule et faisait passer une absence de fix pour un fix valide. Champ absent = qualité 0 (invalide).
- **DPT / VLW** (modes min / max) : toutes les sources vivantes sont acceptées par l'arbitre, mais **seule celle qui porte la valeur retenue émet** (égalité : la 1re de la règle). Sinon la même phrase sortait une fois par capteur.
- **RMC** vient du 129029 (date, heure, position) complété par le 129026 (SOG,
  COG vrai) et le 127250 (variation magnétique), mémorisés par le mapper avec une
  fenêtre de fraîcheur de 5 s ; champs vides si ces PGN se taisent. Statut 'A' et
  mode 'A' seulement si la qualité de fix n'est pas nulle, sinon 'V'/'N'.
- **MWV / MWD** : le champ "Wind Angle" du 130306 est un ANGLE relatif à l'étrave
  pour Apparent et les variantes boat/water referenced (→ MWV), et une DIRECTION
  depuis le nord pour les variantes ground referenced (→ MWD, vraie ou magnétique
  selon la référence). Les confondre sortait une direction compas dans un MWV(T)
  et un angle d'étrave dans une MWD.
- **RSA / ROT** : le drapeau de validité vaut 'V' quand la valeur est absente,
  plus 'A' inconditionnellement.
- **XDR attitude** : aucune phrase si ni Pitch ni Roll (un `$IIXDR*hh` sans champ n'est pas exploitable et son type n'est pas extractible).
- **MTW** = température eau, depuis 130316 (Temperature Extended Range, champ "Temperature") dont Temperature Source = "Sea Temperature". 130312 (déprécié, champ "Actual Temperature") reste accepté en entrée.
- **XDR** type pression/température/attitude. Pour 127257 : pitch + roll (pas le yaw).
- **DPT** : profondeur = valeur minimale des deux DST810 (sécurité haut-fond), pas de moyenne.
- **130842 Furuno « Six Degrees Of Freedom »** : PGN NON documenté par Furuno,
  partagé avec Maretron (guindeau) et Simnet (AIS) — d'où le garde-fou sur
  « Manufacturer Code » = Furuno, sans lequel un guindeau sortirait une ROT
  fantaisiste. canboat ne nomme pas les champs : A, B, C (4 o signés), D (1 o),
  **E, F, G = vitesses de roulis, tangage et lacet** (4 o signés, **0,001 °/s**
  par unité) et I (2 o). A, B, C, D et I restent INCONNUS et ne sont pas
  convertis. L'échelle vient de canboat (issue #756) : intégrer G contre le cap
  du SCX-20 lui-même donne r = 0,9996, recoupé avec un compas indépendant. Le
  SIGNE et l'orientation des axes ne sont PAS établis. Intérêt : le 127251 du
  SCX-20 est AMORTI, ces vitesses sont la mesure brute du gyromètre. Sortie :
  ROT (lacet, ×60 → deg/min) + `nmea_xdr_rates` (une XDR, trois quadruplets,
  type « G » générique et unité VIDE — la norme 0183 n'a pas de code d'unité
  pour une vitesse angulaire, annoncer « D » serait faux).
  DEUX canboat à gérer : avant #756 le lacet sortait coupé en G (16 bits
  faibles) + H (16 bits forts signés) ; depuis, G porte les 32 bits et H
  disparaît. Le mapper lit les deux formes (vérifié sur canboat 6.2.2 : lacet
  −774 → G −774 / H −1 ; 100000 → G −31072 / H 1). PAS DE MATÉRIEL : aucun
  SCX-20 sur le banc, tout est validé par le simulateur et par l'aller-retour
  de la trame N2K dans l'analyzer canboat.
- **Position et heure** : l'angle est arrondi en dix-millièmes de minute AVANT d'être
  séparé en degrés et minutes, et les secondes sont TRONQUÉES au centième. Arrondir
  les minutes ou les secondes seules sortait `4760.0000` (47,99999999°) et
  `123460.00` (12:34:59.999), valeurs invalides (constaté et corrigé le 2026-09-15).

### Unités de la sortie `analyzer -json` (sans `-si`)
canboat applique `fixupUnit()` par défaut → unités « lisibles », PAS strictement SI :
- angles (rad) → **degrés** ; taux de giration (rad/s) → **deg/s** (ROT veut deg/min : ×60)
- **vitesses : m/s** (NON converties) → nœuds : ×1.943844 (1/0.514444)
- profondeur/distance : **mètres** · température (K) → **°C** · pression (Pa) → **bar**
- lat/lon : **degrés décimaux** · `Date` = "YYYY.MM.DD" · `Time` = "HH:MM:SS.ssss"
Le module mapper (e, 2e passe) concentre toutes ces conversions.

### Sentences explicitement NON générées
GNS (GGA + RMC couvrent le besoin qtVlm), GRS (inutile, non géré par qtVlm), DBT/DBK/DBS (DPT seul suffit), VBW (qtVlm calcule
la dérive *surface* lui-même ; à ne pas confondre avec VDR, le courant set/drift du
129291 que l'on émet bien), 127252 Heave (pas d'usage), yaw du 127257, 129283/284
route (qtVlm gère ses propres routes).

Note : VDR (courant, 129291) n'est PAS dans la liste qtVlm vérifiée ci-dessous.
Le mapper sait la produire, mais elle n'est PAS inoffensive : qtVlm logue
« Unrecognized or wrong message » à chaque réception (constaté le 2026-09-14,
phrase et checksum pourtant corrects). Les configs livrées (`n2k-sim.ini`,
`n2k-mux.ini.example`) la coupent donc par `[output] no_0183 = 129291` ; retirer
cette ligne pour un consommateur 0183 qui l'exploite. Le 129291 continue de
sortir en N2K (port 2700).

### Cible : qtVlm
qtVlm accepte (vérifié) : GGA GSA GSV RMC VTG GLL HDG HDT HDM RSA VHW VLW VWR VWT
MWV MWD MTW DBT DPT DBK DBS WPL RMB MDA XDR MMB PFEC ZDA VBW RPM RME ROT GNS GBS GST.
Validé par injection : MMB, XDR, MDA (pression + temp air lues correctement).

### Discriminants observés dans le flux analyzer réel
- 130306 : champ "Reference" = "Apparent" | "True (ground referenced to North)" |
  "True (boat referenced)" | "True (water referenced)" |
  "Magnetic (ground referenced to Magnetic North)". Les variantes « ground
  referenced » portent une DIRECTION depuis le nord (→ MWD), les autres un ANGLE
  relatif à l'étrave (→ MWV).
- 127250 : champ "Reference" = "Magnetic" | "True"
- 130316 (et 130312 déprécié) : champ "Temperature Source" / "Source" = "Sea Temperature" | "Outside Temperature"
- Ignorer : PGN 262xxx (262161 Actisense Operating mode, 262656 CANboat Startup).
  src=0 est une adresse légale et reste arbitrée.
