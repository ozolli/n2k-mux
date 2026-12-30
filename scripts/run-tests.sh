#!/usr/bin/env bash
# run-tests.sh — enchaîne TOUS les tests du projet et rend un code de sortie.
#
# Lancé par `make test`. Trois étages :
#   1. les testeurs unitaires de chaque module (test_*) ;
#   2. la non-régression du parser sur les captures de samples/*.jsonl ;
#   3. un bout-en-bout simulateur → daemon, avec vérification des checksums
#      NMEA 0183 et du nombre de phrases produites.
#
# Aucun matériel requis. Usage : scripts/run-tests.sh [--verbose]
set -u

cd "$(dirname "$0")/.." || exit 2

VERBOSE=0
[ "${1:-}" = "--verbose" ] && VERBOSE=1

pass=0; fail=0
say()  { printf '%s\n' "$*"; }
ok()   { pass=$((pass+1)); printf '  \033[32mok\033[0m   %s\n' "$1"; }
ko()   { fail=$((fail+1)); printf '  \033[31mKO\033[0m   %s\n' "$1"; }

run_case() {                      # run_case <nom> <commande...>
  local name=$1; shift
  local out
  # stdin fermé : plusieurs testeurs (test_jsonl, test_registry) LISENT stdin et
  # attendraient indéfiniment s'ils héritaient du terminal.
  if out=$("$@" 2>&1 </dev/null); then
    ok "$name"
    [ "$VERBOSE" = 1 ] && printf '%s\n' "$out" | sed 's/^/       /'
  else
    ko "$name (code $?)"
    printf '%s\n' "$out" | tail -15 | sed 's/^/       /'
  fi
}

# ---- 1. testeurs unitaires ------------------------------------------------
say "== testeurs unitaires =="
UNITS="test_registry test_nmea0183 test_config test_arbiter test_mapper
       test_aisdedup test_sources test_stats test_netout test_linereader test_droplist
       test_ydraw test_inimerge test_polar test_sha256"
for t in $UNITS; do
  if [ -x "./$t" ]; then
    run_case "$t" "./$t"
  else
    ko "$t absent (make d'abord)"
  fi
done

run_case "test_jsonl --selftest" ./test_jsonl --selftest

# ---- 2. non-régression du parser sur les captures -------------------------
say "== captures (samples/*.jsonl) =="
if [ ! -x ./test_jsonl ]; then
  ko "test_jsonl absent (make d'abord)"
else
  shopt -s nullglob
  caps=(samples/*.jsonl)
  if [ ${#caps[@]} -eq 0 ]; then
    say "  (aucune capture dans samples/ — voir samples/README.md)"
  fi
  for f in "${caps[@]}"; do
    # test_jsonl sort non nul dès qu'UNE ligne ne se parse pas.
    run_case "$(basename "$f")" sh -c "./test_jsonl < '$f' > /dev/null"
  done
  # Un ']' ou un '}' parasite là où le parser attend une clé le faisait boucler
  # SANS FIN : daemon vivant mais figé à 100 % de CPU, jamais relancé. Lignes
  # tirées d'un essai à données corrompues ; il suffit qu'elles se terminent.
  bad=$(printf '%s\n' \
    '{"pgn":126992,"fields":{"Source":"GPS","Time":"09:27:43.10"}]}' \
    '{]"pgn":130306,"fields":{"Wind Speed":8.88}}' \
    '{"pgn":130316,"fields":{"Temperature Source":]"Sea' \
    '{"pgn":129810,"fields":{"Message ID":]{"value":24}}}' \
    '{"pgn":129540,"fields":{"list":[}]}}' \
    '{"pgn":129810,"fields":{"Message ID":{]"value":24}}}')
  if printf '%s\n' "$bad" | timeout 5 ./test_jsonl > /dev/null 2>&1 || [ $? -ne 124 ]; then
    ok "lignes corrompues : le parser rend la main"
  else
    ko "lignes corrompues : le parser boucle (timeout)"
  fi
fi

# ---- 3. bout-en-bout simulateur → daemon ----------------------------------
say "== bout-en-bout (n2k-sim → n2k-mux) =="
if [ ! -x ./n2k-sim ] || [ ! -x ./n2k-mux ]; then
  ko "n2k-sim ou n2k-mux absent (make d'abord)"
else
  out0183=$(./n2k-sim --once 2>/dev/null | ./n2k-mux n2k-sim.ini 2>/dev/null)
  # Carte publiée pour l'interface : JSON valide, dernière valeur de chaque source.
  BMJ=$(mktemp)
  ./n2k-sim --once 2>/dev/null | ./n2k-mux n2k-sim.ini --busmap "$BMJ" >/dev/null 2>&1
  if python3 - "$BMJ" <<'PYBM'
import json, sys
u = {(x["pgn"], x["disc"][:4]): x["sources"] for x in json.load(open(sys.argv[1]))["units"]}
v = lambda p, d="": u[(p, d)][0]["v"]
assert len(v(129025)) == 2 and abs(v(129025)[0] - 46.1) < 1, v(129025)
assert len(v(130306, "Appa")) == 2 and len(v(128267)) == 1 and v(129540)[0] >= 1
assert 0 <= v(126992)[0] < 86400 and v(130314)[0] > 0.9
PYBM
  then ok "busmap : dernière valeur de chaque source"
  else ko "busmap : valeurs absentes ou fausses"; fi
  rm -f "$BMJ"
  if [ -z "$out0183" ]; then
    ko "aucune phrase 0183 produite"
  else
    ok "phrases produites : $(printf '%s\n' "$out0183" | grep -c '^\$')"
    # Checksum XOR de chaque phrase : c'est l'invariant le moins cher et le
    # plus parlant (une phrase mal formée le casse presque toujours).
    if printf '%s\n' "$out0183" | python3 -c '
import sys
bad = 0; n = 0
for line in sys.stdin:
    line = line.strip()
    if not line or line[0] not in "$!":
        continue
    if "*" not in line:
        print("pas de checksum :", line); bad += 1; continue
    body, _, ck = line[1:].partition("*")
    x = 0
    for c in body.encode():
        x ^= c
    n += 1
    if ck.strip().upper() != "%02X" % x:
        print("checksum faux :", line, "attendu %02X" % x); bad += 1
if bad:
    sys.exit(1)
print("checksums vérifiés :", n)
'; then
      ok "checksums 0183"
    else
      ko "checksums 0183"
    fi
    # Cohérence du cap : le cap vrai tiré de HDG (magnétique + déviation +
    # variation) doit égaler HDT. Une déviation annoncée mais non appliquée les
    # a déjà décalés de 1,5°.
    if printf '%s\n' "$out0183" | python3 -c '
import sys
hdg = hdt = None
for l in sys.stdin:
    f = l.split("*")[0].split(",")
    if f[0].endswith("HDG"):
        dev = float(f[2] or 0) * (1 if f[3] == "E" else -1)
        var = float(f[4] or 0) * (1 if f[5] == "E" else -1)
        hdg = (float(f[1]) + dev + var) % 360
    elif f[0].endswith("HDT"):
        hdt = float(f[1])
sys.exit(0 if hdg is not None and hdt is not None and abs((hdg - hdt + 180) % 360 - 180) < 0.15 else 1)
'; then ok "cap vrai de HDG = HDT"; else ko "cap vrai de HDG différent de HDT"; fi
    # Quelques phrases clés doivent être là : elles couvrent position, route,
    # temps, satellites, cap, vent, profondeur et météo.
    for want in GLL VTG RMC GGA GSV HDG MWV DPT MDA MTW VLW ROT RSA VHW; do
      if printf '%s\n' "$out0183" | grep -q "^\$II$want"; then
        ok "phrase $want"
      else
        ko "phrase $want absente"
      fi
    done
  fi
fi

# ---- 3 bis. perdants publiés pour n2k-filter --------------------------------
say "== perdants (--losers) =="
if [ ! -x ./n2k-mux ]; then
  ko "n2k-mux absent (make d'abord)"
else
  LD=$(mktemp -d)
  # A gagne « Apparent » mais perd « True », B l'inverse : aucun des deux ne
  # doit être jeté, n2k-filter ne voyant que (pgn, src). En position, B perd
  # partout : lui seul est publié.
  printf '[sources]\nA = SER_A\nB = SER_B\n\n[priority]\n130306/Apparent = A, B\n130306/True = B, A\n129025 = A, B\n' > "$LD/l.ini"
  {
    for s in 10:SER_A 11:SER_B; do
      printf '{"src":%s,"pgn":126996,"fields":{"Model Serial Code":"%s"}}\n' "${s%%:*}" "${s#*:}"
    done
    for i in 1 2 3; do
      for src in 10 11; do
        printf '{"src":%d,"pgn":130306,"fields":{"Reference":"Apparent","Wind Angle":30}}\n' "$src"
        printf '{"src":%d,"pgn":130306,"fields":{"Reference":"True (water referenced)","Wind Angle":40}}\n' "$src"
        printf '{"src":%d,"pgn":129025,"fields":{"Latitude":47.5,"Longitude":-3.0}}\n' "$src"
      done
    done
  } | ./n2k-mux "$LD/l.ini" --losers "$LD/losers.txt" >/dev/null 2>&1
  got=$(grep -v '^#' "$LD/losers.txt" 2>/dev/null | sort | tr '\n' ' ')
  if [ "$got" = "129025 11 " ]; then ok "perdants : discriminants gagnants non jetés"
  else ko "perdants attendus « 129025 11 », obtenu « $got »"; fi
  # [ignore] coupe aussi le N2K : source entière (-1 src), PGN entier (pgn -1).
  # Publié depuis la config : la liste est complète sans qu'un message arrive.
  printf '[output]\nno_n2k = 130306\n[ignore]\nsrc = 0, 7\npgn = 129029\n' > "$LD/ig.ini"
  ./n2k-mux "$LD/ig.ini" --losers "$LD/ig.txt" </dev/null >/dev/null 2>&1
  got=$(grep -v '^#' "$LD/ig.txt" 2>/dev/null | sort | tr '\n' '|')
  want=$(printf '%s\n' '-1 0' '-1 7' '129029 -1' '130306 -1' | sort | tr '\n' '|')
  if [ "$got" = "$want" ]; then ok "perdants : sources et PGN ignorés publiés"
  else ko "perdants attendus « $want », obtenu « $got »"; fi
  # Bascule vers le secours : A se tait, B devient gagnante. La liste doit
  # changer AUSSITÔT, sans attendre la période de publication (5 s), sinon
  # n2k-filter jette les trames de la seule source restante.
  printf '[sources]\nA = SER_A\nB = SER_B\n\n[priority]\n129025 = A, B\n' > "$LD/l.ini"
  if python3 - "$LD" <<'PYDROP'
import subprocess, sys, time, os
d = sys.argv[1]
p = subprocess.Popen(["./n2k-mux", d + "/l.ini", "--losers", d + "/vif.txt"],
                     stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
def tx(src, pgn, f):
    p.stdin.write(('{"src":%d,"pgn":%d,"fields":{%s}}\n' % (src, pgn, f)).encode()); p.stdin.flush()
def lost():
    try: return "129025 11" in open(d + "/vif.txt").read()
    except OSError: return False
POS = '"Latitude":47.5,"Longitude":-3.0'
for s, n in ((10, "A"), (11, "B")): tx(s, 126996, '"Model Serial Code":"SER_%s"' % n)
t0 = time.time(); seen = None; back = None
while time.time() - t0 < 7:
    if time.time() - t0 < 0.5: tx(10, 129025, POS)      # A émet 0,5 s puis se tait
    tx(11, 129025, POS)
    l = lost()
    if l and seen is None: seen = time.time() - t0
    if seen is not None and not l: back = time.time() - t0; break
    time.sleep(0.05)
p.stdin.close(); p.wait()
print("B perdante à", seen, "s, rétablie à", back, "s")
sys.exit(0 if seen is not None and seen < 1 and back is not None and back < 6 else 1)
PYDROP
  then ok "perdants : liste réécrite dès la bascule"
  else ko "perdants : liste en retard sur la bascule"; fi
  rm -rf "$LD"
fi

# ---- 3 ter. Furuno 6DOF (130842) et famine du limiteur de débit ------------
say "== Furuno 6DOF (130842) =="
if [ ! -x ./n2k-sim ] || [ ! -x ./n2k-mux ]; then
  ko "n2k-sim ou n2k-mux absent (make d'abord)"
else
  GD=$(mktemp -d)
  printf 'enabled = 1\nhdg = auto 90\nstw = 6\nset = 0\ndrift = 0\ntwd = 60\ntws = 18\n' > "$GD/g.ctl"
  ./n2k-sim --no-ais --duration 4 --control "$GD/g.ctl" 2>/dev/null \
    | ./n2k-mux n2k-sim.ini 2>/dev/null > "$GD/out"
  # Le 130842 sort en XDR (RRATE/PRATE/YRATE) ; le 127251 garde la ROT.
  if grep -q 'XDR,G,.*,,RRATE,G,.*,,PRATE,G,.*,,YRATE' "$GD/out"; then
    ok "130842 → XDR vitesses angulaires"
  else ko "130842 : pas de XDR de vitesses"; fi
  # FAMINE : deux PGN produisent le type XDR (127257 attitude, 130842 vitesses)
  # et [rate] XDR les limite. Avec un compteur par TYPE, le second n'était pas
  # ralenti mais jamais émis. Le compteur est par (PGN, type) : les deux sortent.
  na=$(grep XDR "$GD/out" | grep -c ROLL)
  nr=$(grep XDR "$GD/out" | grep -c RRATE)
  if [ "$na" -gt 0 ] && [ "$nr" -gt 0 ]; then
    ok "limiteur : deux producteurs du même type émettent ($na attitude, $nr vitesses)"
  else ko "limiteur : un producteur XDR affamé ($na attitude, $nr vitesses)"; fi
  # Aller-retour de la trame N2K par l'analyzer canboat, s'il est installé.
  AZ="${ANALYZER:-$HOME/canboat/rel/linux-x86_64/analyzer}"
  if [ -x "$AZ" ]; then
    got=$(./n2k-sim --once --no-ais --actisense --control "$GD/g.ctl" </dev/null \
          | grep ',130842,' | "$AZ" -json -nv 2>/dev/null | grep -c '"pgn":130842')
    if [ "${got:-0}" -ge 1 ]; then ok "trame N2K 130842 relue par l'analyzer"
    else ko "trame N2K 130842 non décodée par l'analyzer"; fi
  else
    say "  (analyzer canboat absent : aller-retour N2K non vérifié)"
  fi
  rm -rf "$GD"
fi

# ---- limiteur [rate] : gigue tolérée, débit moyen tenu ----------------------
say "== limiteur de débit ([rate]) =="
if [ ! -x ./n2k-mux ]; then
  ko "n2k-mux absent (make d'abord)"
else
  RD=$(mktemp -d)
  printf '[sources]\nA = SER_A\n[priority]\n129025 = A\n[rate]\nGLL = 200\n' > "$RD/r.ini"
  if python3 - "$RD" <<'PYRATE'
import subprocess, sys, time
def run(period, n, jit):
    p = subprocess.Popen(["./n2k-mux", sys.argv[1] + "/r.ini"], stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    def tx(s): p.stdin.write((s + "\n").encode()); p.stdin.flush()
    tx('{"src":10,"pgn":126996,"fields":{"Model Serial Code":"SER_A"}}')
    t0 = time.monotonic() + 0.1
    for i in range(n):
        time.sleep(max(0, t0 + i * period + (jit if i % 2 else -jit) - time.monotonic()))
        tx('{"src":10,"pgn":129025,"fields":{"Latitude":46.0,"Longitude":-1.0}}')
    return p.communicate()[0].count(b"GLL")
same = run(0.200, 20, 0.004)     # source à la cadence limite : tout passe
fast = run(0.010, 200, 0)        # 2 s à 100 Hz sous 5 Hz : ~11, pas 12 % de plus
print("cadence limite :", same, "/ 20 ; source rapide :", fast, "(11 attendues)")
sys.exit(0 if same >= 19 and 9 <= fast <= 11 else 1)
PYRATE
  then ok "[rate] : gigue tolérée, débit moyen tenu"
  else ko "[rate] : phrases perdues ou débit dépassé"; fi
  rm -rf "$RD"
fi

# ---- 3 quater. Homme à la mer (127233 + balise AIS-MOB) --------------------
say "== homme à la mer (MOB) =="
if [ ! -x ./n2k-sim ]; then
  ko "n2k-sim absent (make d'abord)"
else
  MD=$(mktemp -d)
  printf 'enabled = 1\nmob = 0\nhdg = 90\nstw = 10\nset = 0\ndrift = 0\ntwd = 60\ntws = 12\n' > "$MD/m.ctl"
  n=$(./n2k-sim --duration 2 --control "$MD/m.ctl" 2>/dev/null | grep -c '"pgn":127233' || true)
  if [ "$n" = "0" ]; then ok "MOB non déclaré : aucune notification"
  else ko "MOB non déclaré : $n notifications émises"; fi
  # Scénario 1, bouton du bord : le 127233 SEUL, personne n'émet à l'eau.
  printf 'enabled = 1\nmob = 1\nhdg = 90\nstw = 10\nset = 0\ndrift = 0\ntwd = 60\ntws = 12\n' > "$MD/m.ctl"
  ./n2k-sim --duration 5 --control "$MD/m.ctl" --state "$MD/m.state" 2>/dev/null > "$MD/out.json"
  n=$(grep -c '"pgn":127233' "$MD/out.json" || true)
  if [ "$n" -ge 3 ] && grep -q '"Man Overboard Status":{"value":1' "$MD/out.json" &&
     grep -q '"Position Source":{"value":0' "$MD/out.json"; then
    ok "bouton du bord : $n notifications 127233 (statut bouton, position du bateau)"
  else ko "bouton du bord : 127233 absent ou mal qualifié ($n)"; fi
  if grep -q '972000001' "$MD/out.json"; then
    ko "bouton du bord : une balise AIS est émise alors que personne n'émet à l'eau"
  else ok "bouton du bord : aucune balise AIS"; fi
  # Scénario 2, balise AIS-MOB : le 129038 SEUL, pas de 127233 (il viendrait
  # d'un système de surveillance MOB que le bord n'a pas forcément).
  printf 'enabled = 1\nmob = 2\nhdg = 90\nstw = 10\nset = 0\ndrift = 0\ntwd = 60\ntws = 12\n' > "$MD/ais.ctl"
  ./n2k-sim --duration 5 --control "$MD/ais.ctl" 2>/dev/null > "$MD/ais.json"
  if grep -q '"User ID":{"value":"972000001"' "$MD/ais.json" &&
     grep -q '"Nav Status":{"value":14,"name":"AIS-SART"}' "$MD/ais.json"; then
    ok "balise AIS-MOB (MMSI 972xxxxxx, AIS-SART)"
  else ko "balise AIS-MOB absente ou mal formée"; fi
  if grep -q '"pgn":127233' "$MD/ais.json"; then
    ko "balise AIS-MOB : un 127233 est émis en plus"
  else ok "balise AIS-MOB : pas de 127233"; fi
  # Le point reste FIGÉ pendant que le bateau avance : c'est tout l'intérêt.
  if python3 -I - "$MD/out.json" "$MD/m.state" <<'PYMOB'
import json, sys
pos = []
for l in open(sys.argv[1]):
    d = json.loads(l)
    if d.get("pgn") == 127233:
        pos.append((d["fields"]["Latitude"], d["fields"]["Longitude"]))
st = dict(x.split(" = ") for x in open(sys.argv[2]) if " = " in x)
if len(set(pos)) != 1:
    print("le point MOB a bougé :", set(pos)); sys.exit(1)
if abs(float(st["lon"]) - float(st["mob_lon"])) < 1e-5:
    print("le bateau n'a pas quitté le point MOB"); sys.exit(1)
PYMOB
  then ok "point MOB figé, bateau qui s'en éloigne"
  else ko "point MOB : figé/éloignement non vérifiés"; fi
  # --no-ais coupe la balise, mais pas le 127233 du bouton (il n'est pas AIS).
  ./n2k-sim --duration 2 --no-ais --control "$MD/ais.ctl" 2>/dev/null > "$MD/noais.json"
  if ! grep -q '972000001' "$MD/noais.json"; then ok "--no-ais : balise coupée"
  else ko "--no-ais : balise encore émise"; fi
  ./n2k-sim --duration 2 --no-ais --control "$MD/m.ctl" 2>/dev/null > "$MD/noais2.json"
  if grep -q '"pgn":127233' "$MD/noais2.json"; then ok "--no-ais : bouton du bord gardé"
  else ko "--no-ais : 127233 du bouton perdu"; fi
  # ACQUISITION GNSS DE LA BALISE : elle émet tout de suite, mais son récepteur
  # part à froid (15 à 45 s). Phase sans point : pas de Latitude/Longitude (champ
  # N2K non disponible, que canboat n'imprime pas) et Time Stamp 63. Le run de
  # 5 s ci-dessus est entièrement dans cette phase, le tirage valant au moins 15 s.
  if grep '"User ID":{"value":"972000001"' "$MD/ais.json" \
     | grep -q '"Time Stamp":{"value":63' &&
     ! grep '"User ID":{"value":"972000001"' "$MD/ais.json" | grep -q '"Latitude"'; then
    ok "balise sans point GNSS : alerte émise, position absente"
  else ko "balise sans point GNSS : position ou Time Stamp inattendus"; fi
  # Le délai tiré tient dans [15 s, 45 s] et ne dépend que de la graine.
  bad=""
  for sd in 1 2 3 7 42 999; do
    printf 'enabled = 1\nmob = 2\nhdg = 90\nstw = 10\nset = 0\ndrift = 0\ntwd = 60\ntws = 12\nseed = %s\n' "$sd" > "$MD/s.ctl"
    ./n2k-sim --duration 1 --control "$MD/s.ctl" --state "$MD/s.state" >/dev/null 2>&1
    w=$(sed -n 's/^mob_fix_s = //p' "$MD/s.state")
    case "$w" in ''|*[!0-9]*) bad="$bad $sd(=$w)" ;;
      *) [ "$w" -ge 14 ] && [ "$w" -le 45 ] || bad="$bad $sd(=$w)" ;;
    esac
  done
  if [ -z "$bad" ]; then ok "délai d'acquisition dans [15 s, 45 s] (6 graines)"
  else ko "délai d'acquisition hors bornes :$bad"; fi
  # --mob-fix impose le délai : on voit les DEUX phases dans un run court, et la
  # position émise après le point est bien celle, figée, du déclenchement.
  ./n2k-sim --duration 4 --mob-fix 1 --control "$MD/ais.ctl" --state "$MD/f.state" \
            2>/dev/null | grep '"User ID":{"value":"972000001"' | grep '"pgn":129038' > "$MD/fix.json"
  if head -1 "$MD/fix.json" | grep -q '"Time Stamp":{"value":63' &&
     tail -1 "$MD/fix.json" | grep -q '"Time Stamp":{"value":5}' &&
     tail -1 "$MD/fix.json" | grep -q '"Latitude":46.116667'; then
    ok "--mob-fix : sans point puis avec, position du déclenchement"
  else ko "--mob-fix : les deux phases ne sortent pas comme attendu"; fi
  if grep -q '^mob_fix = 1' "$MD/f.state"; then ok "état : point GNSS de la balise publié"
  else ko "état : mob_fix non publié ou faux"; fi
  # Trame N2K relue par l'analyzer canboat, s'il est installé.
  AZ="${ANALYZER:-$HOME/canboat/rel/linux-x86_64/analyzer}"
  if [ -x "$AZ" ]; then
    got=$(./n2k-sim --once --actisense --control "$MD/m.ctl" </dev/null \
          | grep ',127233,' | "$AZ" -json -nv 2>/dev/null \
          | grep -c '"Man Overboard Status":{"value":1' || true)
    if [ "${got:-0}" -ge 1 ]; then ok "trame N2K 127233 relue par l'analyzer"
    else ko "trame N2K 127233 non décodée par l'analyzer"; fi
    # Les trames N2K de la balise portent la MÊME absence de position que le
    # JSON : sentinelles 0x7FFFFFFF / 0xFFFF, que l'analyzer relit en champs
    # absents. Sans cela, qtVlm en N2K natif placerait la cible à 214° Est.
    got=$(./n2k-sim --duration 2 --actisense --control "$MD/ais.ctl" 2>/dev/null \
          | "$AZ" -format FAST -json -nv 2>/dev/null \
          | grep '"User ID":{"value":"972000001"' | head -1)
    case "$got" in
      *'"Time Stamp":{"value":63'*) [ -z "${got##*Latitude*}" ] \
          && ko "trame N2K de la balise : une position sort sans point GNSS" \
          || ok "trame N2K de la balise : position absente sans point GNSS" ;;
      *) ko "trame N2K de la balise : Time Stamp inattendu" ;;
    esac
  else
    say "  (analyzer canboat absent : aller-retour N2K non vérifié)"
  fi
  rm -rf "$MD"
fi

# ---- 3 quater bis. kplex : une rafale passe entière -------------------------
# kplex jette en silence ce qui dépasse sa file (16 phrases par défaut), et le
# daemon émet des rafales plus grandes. On essaie les configs LIVRÉES, avec
# d'autres ports.
say "== kplex : rafales =="
if ! command -v kplex >/dev/null 2>&1; then
  say "  (kplex absent : contrôle sauté)"
else
  KD=$(mktemp -d); KP=18126
  for f in kplex.conf.example kplex-sim.conf; do
    KP=$((KP+1))
    sed "s/^port=10110/port=$KP/; s/^port=2599/port=1/" "$f" > "$KD/k.conf"
    if python3 - "$KD/k.conf" "$KP" <<'PYKPLEX'
import socket, subprocess, sys, time
N, R = 100, 5
p = subprocess.Popen(["kplex", "-f", sys.argv[1]], stdin=subprocess.PIPE, bufsize=0)
for _ in range(50):
    try: s = socket.create_connection(("127.0.0.1", int(sys.argv[2]))); break
    except OSError: time.sleep(0.1)
else: p.kill(); sys.exit("kplex n'écoute pas")
s.settimeout(1); time.sleep(0.3)
def line(i):
    b = "IIXDR,A,%05d,D,ESSAI" % i; x = 0
    for c in b.encode(): x ^= c
    return "$%s*%02X\r\n" % (b, x)
for r in range(R):
    p.stdin.write("".join(line(r * N + i) for i in range(N)).encode()); time.sleep(0.2)
got = b""
try:
    while got.count(b"\n") < N * R:
        d = s.recv(65536)
        if not d: break
        got += d
except TimeoutError: pass
p.kill(); p.wait()
print("reçues :", got.count(b"\n"), "/", N * R); sys.exit(got.count(b"\n") != N * R)
PYKPLEX
    then ok "$f : rafales de 100 phrases sans perte"
    else ko "$f : phrases perdues dans une rafale"; fi
  done
  rm -rf "$KD"
fi

# ---- 3 quinquies. Chaîne simulée : départ et AIS réel relayé ---------------
say "== chaîne simulée : départ, AIS réel =="
if [ -x ./n2k-sim ]; then
  # Départ 46°07'N 1°15'W (SIM_LAT0/SIM_LON0).
  if ./n2k-sim --once 2>/dev/null | grep '"pgn":129025' \
     | grep -q '"Latitude":46.1166667,"Longitude":-1.2500000'; then
    ok "bateau simulé au départ en 46°07'N 1°15'W"
  else ko "point de départ du bateau simulé inattendu"; fi
fi
if bash -n n2k-mux-sim-run; then ok "n2k-mux-sim-run : syntaxe"
else ko "n2k-mux-sim-run : erreur de syntaxe"; fi
# Le VRAI script, n2kd et kplex remplacés par des puits : « Ignorer » et « N2K »
# décoché doivent agir sur le port YDRAW, à chaud, comme en réel. Avant, le 2700
# simulé sortait tout, quel que soit le réglage.
if [ -x ./n2k-sim ] && [ -x ./n2k-mux ] && [ -x ./ydraw-bridge ]; then
  CD=$(mktemp -d)
  printf '#!/bin/sh\nexec cat > /dev/null\n' > "$CD/puits"; chmod +x "$CD/puits"
  if python3 - "$CD" <<'PYCHAIN'
import os, signal, socket, subprocess, sys, time
d = sys.argv[1]
base = open("n2k-sim.ini").read()
ini = d + "/sim.ini"
def conf(extra):
    with open(ini + ".tmp", "w") as f: f.write(base + "\n" + extra)
    os.rename(ini + ".tmp", ini)
conf("")
with socket.socket() as s:
    s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]
env = dict(os.environ, SIMCONF=ini, KPLEX_CONF="/dev/null", N2KSIM="./n2k-sim",
           N2KMUX="./n2k-mux", N2KD=d + "/puits", KPLEX=d + "/puits", REAL_AIS="0",
           YDRAW="./ydraw-bridge", YDRAW_PORT=str(port), RUNTIME_DIRECTORY=d,
           SIMCTL=d + "/sim.ctl")
# Groupe de processus à part : signaux et arrêt ne visent que cette chaîne.
p = subprocess.Popen(["bash", "./n2k-mux-sim-run"], env=env, start_new_session=True,
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
def seen(sec):
    """(pgn, src) sortis sur le port YDRAW pendant sec secondes."""
    end = time.time() + sec; buf = b""
    while time.time() < end:
        try: b = c.recv(65536)
        except socket.timeout: continue
        if not b: break
        buf += b
    out = set()
    for l in buf.split(b"\r\n")[1:-1]:
        i = int(l.split()[2], 16); pf = i >> 16 & 255
        out.add(((i >> 24 & 3) << 16 | pf << 8 | (i >> 8 & 255 if pf >= 240 else 0), i & 255))
    return {x for x in out if x[0] != 129540}   # toutes les 5 s : hors fenêtre
def reload(extra):
    conf(extra)
    subprocess.run(["pkill", "-HUP", "-x", "-g", str(p.pid), "n2k-mux"], check=True)
    seen(0.6)                       # relecture : 200 ms au plus de chaque côté
    return seen(2.3)                # couvre les PGN émis toutes les 2 s
GPS = {129025, 129026, 129029, 129539}
bad = []
def want(cond, what):
    if not cond: bad.append(what)
try:
    for _ in range(50):
        try: c = socket.create_connection(("127.0.0.1", port), 1); break
        except OSError: time.sleep(0.1)
    c.settimeout(0.1)
    seen(0.6)
    a = seen(2.3); pg = {x[0] for x in a}
    want(GPS <= pg and {127250, 130306, 130311, 128267} <= pg, "config livrée : %s" % sorted(a))
    b = reload("[ignore]\npgn = 129025, 129026, 129029, 129539\n")
    want(b == {x for x in a if x[0] not in GPS}, "PGN ignorés : %s" % sorted(b))
    b = reload("[ignore]\nsrc = 4\n")
    want(b == {x for x in a if x[1] != 4}, "source ignorée : %s" % sorted(b))
    b = reload("[output]\nno_n2k = 130306\n")
    want(b == {x for x in a if x[0] != 130306}, "N2K décoché : %s" % sorted(b))
    want(reload("") == a, "réglages retirés : tout ne revient pas")
finally:
    os.killpg(p.pid, signal.SIGTERM); p.wait()
print("\n".join(bad))
sys.exit(1 if bad else 0)
PYCHAIN
  then ok "chaîne simulée : Ignorer et N2K décoché coupent le port YDRAW à chaud"
  else ko "chaîne simulée : le port YDRAW ne suit pas les réglages"; fi
  rm -rf "$CD"
else ko "n2k-sim, n2k-mux ou ydraw-bridge absent (make d'abord)"; fi
# La branche AIS réelle filtre les trames brutes par PGN (côté 2700) : sa liste
# doit être EXACTEMENT celle de config_pgn_is_ais, sinon un PGN AIS passerait
# en 0183 et pas en N2K (ou l'inverse).
a=$(sed -n "s/^AISRE=',(\(.*\)),'$/\1/p" n2k-mux-sim-run | tr '|' '\n' | sort -n | tr '\n' ' ')
b=$(sed -n '/^bool config_pgn_is_ais/,/^}/p' src/config.c | grep -o '1[0-9]\{5\}' | sort -n | tr '\n' ' ')
if [ -n "$a" ] && [ "$a" = "$b" ]; then ok "AIS réel : PGN filtrés = liste AIS de config.c"
else ko "AIS réel : liste de PGN divergente (script : $a / config.c : $b)"; fi
# Filtre CAN noyau de candump, construit par le script à partir d'AISRE : on le
# reconstruit tel que le script le fait, puis on décode chaque ID:MASQUE en PGN.
f=$(AISRE=$(sed -n "s/^AISRE='\(.*\)'$/\1/p" n2k-mux-sim-run) bash -c \
      "$(sed -n '/^CANFILT=""/,/^CANFILT="\$CANFILT,00EE/p' n2k-mux-sim-run); printf '%s' \"\$CANFILT\"")
c=$(printf '%s\n' "$f" | tr ',' '\n' | while IFS=: read -r id m; do
      [ -n "$id" ] || continue
      if [ "$m" = 03FFFF00 ]; then echo $(( 0x$id >> 8 )); else echo "$(( 0x$id >> 8 ))/$m"; fi
    done | sort -n | tr '\n' ' ')
if [ -n "$b" ] && [ "$c" = "60928/03FF0000 126996 $b" ]; then
  ok "AIS réel : filtre CAN noyau = liste AIS + identités"
else
  ko "AIS réel : filtre CAN noyau inattendu ($c)"
fi

# ---- 3 sexies. Cap en « auto » = pilote au vent ----------------------------
say "== cap auto : pilote au vent =="
if [ -x ./n2k-sim ]; then
  PD=$(mktemp -d)
  # Vent qui tourne tout seul (twd auto) : le cap le suit, le TWA reste à 180°.
  printf 'enabled = 1\nhdg = auto 45\nstw = 6\nset = 0\ndrift = 0\ntwd = auto 225\ntws = 15\n' > "$PD/a.ctl"
  ./n2k-sim --duration 4 --control "$PD/a.ctl" --state "$PD/a.state" >/dev/null 2>&1
  twa=$(sed -n 's/^twa = //p' "$PD/a.state"); hdg=$(sed -n 's/^hdg = //p' "$PD/a.state")
  if [ "$twa" = "180.0" ] && [ "$hdg" != "45.0" ]; then
    ok "TWA tenu à 180° pendant que le vent tourne (cap $hdg)"
  else ko "pilote au vent : TWA $twa, cap $hdg"; fi
  # Saut de vent de 40° : le pilote vire à 3 °/s au plus, pas d'un coup.
  printf 'enabled = 1\nhdg = auto 0\nstw = 6\nset = 0\ndrift = 0\ntwd = 60\ntws = 15\n' > "$PD/b.ctl"
  ./n2k-sim --duration 4 --control "$PD/b.ctl" --state "$PD/b.state" >/dev/null 2>&1 &
  SP=$!
  sleep 1.5
  printf 'enabled = 1\nhdg = auto 0\nstw = 6\nset = 0\ndrift = 0\ntwd = 100\ntws = 15\n' > "$PD/b.ctl"
  sleep 1.5
  h=$(sed -n 's/^hdg = //p' "$PD/b.state")
  wait "$SP" 2>/dev/null
  if awk -v h="$h" 'BEGIN{exit !(h > 0.5 && h < 6.5)}'; then
    ok "saut de vent : le pilote vire progressivement (cap $h après ~1,5 s)"
  else ko "saut de vent : cap $h (attendu entre 0,5 et 6,5)"; fi
  rm -rf "$PD"
fi

# ---- 4. simulateur piloté (fichier de contrôle) ---------------------------
say "== simulateur piloté (--control) =="
if [ ! -x ./n2k-sim ]; then
  ko "n2k-sim absent (make d'abord)"
else
  CTL=$(mktemp); STATE=$(mktemp)
  # Six entrées : cap 45, 6 nds surface, courant 2 nds portant à l'est, vent
  # vrai du 105 à 20 nds. 6 nds = 3,09 m/s. Route fond = surface + courant :
  # 55,8° à 7,55 nds. TWA = TWD − HDG = 60 ; apparent calculé : 47,1° à 25,6 nds.
  printf 'enabled = 1\nhdg = 45\nstw = 6\nset = 90\ndrift = 2\ntwd = 105\ntws = 20\n' > "$CTL"
  SIMOUT=$(mktemp)
  ./n2k-sim --once --control "$CTL" --state "$STATE" > "$SIMOUT" 2>/dev/null
  run_case "cap imposé"            grep -q '"Heading":45.0,"Reference":"True"' "$SIMOUT"
  run_case "vitesse surface imposée" grep -q '"Speed Water Referenced":3.09' "$SIMOUT"
  run_case "route fond déduite"    grep -q '"COG":55.8' "$SIMOUT"
  run_case "vitesse fond déduite"  grep -q '"SOG":3.88' "$SIMOUT"
  run_case "TWA déduit"            grep -q '^twa = 60.0$' "$STATE"
  run_case "AWA déduit"            grep -q '^awa = 47.1$' "$STATE"
  run_case "AWS déduit"            grep -q '^aws = 25.58$' "$STATE"
  # twa/awa/aws ne sont PAS des entrées : une clé parasite doit être ignorée.
  printf 'enabled = 1\nhdg = 45\nstw = 6\nset = 90\ndrift = 2\ntwd = 105\ntws = 20\nawa = 10\n' > "$CTL"
  ./n2k-sim --once --control "$CTL" --state "$STATE" > /dev/null 2>&1
  run_case "AWA non réglable"      grep -q '^awa = 47.1$' "$STATE"
  rm -f "$SIMOUT" "$STATE"
  # Porte « enabled » : plus rien que l'en-tête analyzer.
  printf 'enabled = 0\n' > "$CTL"
  n=$(./n2k-sim --duration 1 --control "$CTL" 2>/dev/null | grep -c '"pgn"' || true)
  if [ "$n" = "0" ]; then ok "désactivé : aucun PGN émis"; else ko "désactivé : $n PGN émis"; fi
  rm -f "$CTL"
fi

if [ -x ./n2k-sim ]; then
  CT=$(mktemp)
  for v in 1e300 inf nan 'auto inf' -1e300; do
    printf 'enabled = 1\nhdg = %s\nset = %s\n' "$v" "$v" > "$CT"
    if timeout -k 1 3 ./n2k-sim --once --control "$CT" 2>/dev/null | grep -q '"pgn":127250.*"Heading":[0-9]'; then
      ok "pilotage : « $v » n'emballe pas le simulateur"
    else ko "pilotage : « $v » bloque ou fausse le simulateur"; fi
  done
  rm -f "$CT"
fi

# ---- 4 bis. vent aléatoire et polaire ---------------------------------------
say "== vent aléatoire et polaire =="
if [ ! -x ./n2k-sim ]; then
  ko "n2k-sim absent (make d'abord)"
else
  TD=$(mktemp -d)
  # Aléa : base 225° / 15 nds, amplitudes TOTALES 20 % (le maximum) et 20°,
  # graine fixe.
  # Deux heures de temps simulé, sans attendre (--wind-trace).
  printf 'enabled = 1\nhdg = 45\ntwd = 225\ntws = 15\nwind_random = 1\ntws_var = 20\ntwd_var = 20\nwind_period = 10\nseed = 7\n' > "$TD/r.ctl"
  ./n2k-sim --wind-trace 7200 --control "$TD/r.ctl" > "$TD/a.csv" 2>/dev/null
  ./n2k-sim --wind-trace 7200 --control "$TD/r.ctl" > "$TD/b.csv" 2>/dev/null
  run_case "aléa reproductible avec une graine" cmp -s "$TD/a.csv" "$TD/b.csv"
  if python3 - "$TD/a.csv" <<'PYCHK'
import csv, sys
rows = list(csv.DictReader(open(sys.argv[1]), delimiter=';'))
tws = [float(r['tws_kn']) for r in rows]
dev = [((float(r['twd']) - 225 + 180) % 360) - 180 for r in rows]
ok = True
if not (15 * 0.90 - 1e-6 <= min(tws) and max(tws) <= 15 * 1.10 + 1e-6):
    print("force hors amplitude :", min(tws), max(tws)); ok = False
if not (-10 - 1e-6 <= min(dev) and max(dev) <= 10 + 1e-6):
    print("direction hors amplitude :", min(dev), max(dev)); ok = False
if max(tws) - min(tws) < 1.0 or max(dev) - min(dev) < 2.0:
    print("le vent ne varie pas"); ok = False
sys.exit(0 if ok else 1)
PYCHK
  then ok "aléa borné par ses amplitudes et effectivement variable"
  else ko "aléa : bornes ou variabilité"; fi

  # Polaire SYNTHÉTIQUE (aucune polaire réelle dans le dépôt) : à 90° et 10 nds,
  # la table donne 6 nds. Cap 90, vent vrai du 180 (TWA 90), sans courant.
  printf 'TWA\\TWS;0;10;20\n0;0;0;0\n90;0;6;10\n180;0;4;8\n' > "$TD/test.pol"
  printf 'enabled = 1\nhdg = 90\nstw = 2\nset = 0\ndrift = 0\ntwd = 180\ntws = 10\nstw_polar = 1\npolar = %s\n' "$TD/test.pol" > "$TD/p.ctl"
  ./n2k-sim --once --control "$TD/p.ctl" --state "$TD/p.state" > /dev/null 2>&1
  run_case "STW tirée de la polaire (90°, 10 nds → 6 nds)" grep -q '^stw = 6.00$' "$TD/p.state"
  # 135° et 15 nds : interpolation bilinéaire des quatre cellules 6, 10, 4, 8 → 7.
  printf 'enabled = 1\nhdg = 45\nset = 0\ndrift = 0\ntwd = 180\ntws = 15\nstw_polar = 1\npolar = %s\n' "$TD/test.pol" > "$TD/p.ctl"
  ./n2k-sim --once --control "$TD/p.ctl" --state "$TD/p.state" > /dev/null 2>&1
  run_case "STW interpolée (135°, 15 nds → 7 nds)" grep -q '^stw = 7.00$' "$TD/p.state"
  # Polaire illisible : repli sur la STW réglée, sans planter.
  printf 'enabled = 1\nhdg = 45\nstw = 5\nset = 0\ndrift = 0\ntwd = 180\ntws = 15\nstw_polar = 1\npolar = %s\n' "$TD/absente.pol" > "$TD/p.ctl"
  ./n2k-sim --once --control "$TD/p.ctl" --state "$TD/p.state" > /dev/null 2>&1
  run_case "polaire absente : repli sur la STW réglée" grep -q '^stw = 5.00$' "$TD/p.state"

  # « auto » repart de la dernière valeur réglée : au démarrage, le centre
  # vient du fichier (« auto 300 ») ; à chaud, recocher auto ne fait pas sauter.
  printf 'enabled = 1\nhdg = auto 45\ntwd = auto 300\n' > "$TD/au.ctl"
  ./n2k-sim --once --control "$TD/au.ctl" --state "$TD/au.state" > /dev/null 2>&1
  run_case "auto centré sur la valeur du fichier (vent)" grep -q '^twd = 300.0$' "$TD/au.state"
  run_case "auto centré sur la valeur du fichier (cap)"  grep -q '^hdg = 45.0$' "$TD/au.state"
  if python3 - "$TD" <<'PYLIVE'
import os, subprocess, sys, time, signal
td = sys.argv[1]; ctl = td + "/live.ctl"; st = td + "/live.state"
def write(t):
    open(ctl + ".tmp", "w").write(t); os.rename(ctl + ".tmp", ctl)
def twd():
    for l in open(st):
        if l.startswith("twd ="): return float(l.split("=")[1])
write("enabled = 1\ntwd = 300\n")
p = subprocess.Popen(["./n2k-sim", "--control", ctl, "--state", st],
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, preexec_fn=os.setsid)
try:
    time.sleep(1.2)
    write("enabled = 1\ntwd = auto\n")          # auto recoché, sans centre
    time.sleep(1.5)
    v = twd()
finally:
    os.killpg(os.getpgid(p.pid), signal.SIGTERM)
sys.exit(0 if abs(v - 300) < 5 else 1)
PYLIVE
  then ok "auto recoché à chaud : pas de retour au 225"
  else ko "auto recoché à chaud : le vent a sauté"; fi

  # Trames N2K en parallèle du JSON (--actisense-out, port 2700 de la chaîne
  # simulée) : même état que le JSON. 6 nds de surface = 3,09 m/s → 309 = 0x0135,
  # soit les octets 35 01 du PGN 128259 ; le vent sort en trois trames 130306.
  printf 'enabled = 1\nhdg = 45\nstw = 6\nset = 90\ndrift = 2\ntwd = 105\ntws = 20\n' > "$TD/n.ctl"
  ./n2k-sim --once --control "$TD/n.ctl" --actisense-out "$TD/frames.txt" > /dev/null 2>&1
  run_case "trames N2K : STW identique au JSON" grep -qE ',128259,[0-9]+,255,8,ff,35,01,' "$TD/frames.txt"
  run_case "trames N2K : vent apparent + vrai, sans direction nord" sh -c "[ \$(grep -c ',130306,' '$TD/frames.txt') -eq 2 ]"
  # Lacet « non disponible » (ff 7f), pas 0 : un lacet à 0° passait pour un cap.
  run_case "trames N2K : lacet non disponible" grep -qE ',127257,[0-9]+,255,7,ff,ff,7f,' "$TD/frames.txt"
  # Cadence nominale des « Rapid Update » : 4 Hz. Le pas de boucle faisait
  # partir la position toutes les 300 ms (3,3 Hz) et le COG/SOG à 1 Hz.
  printf 'enabled = 1\nhdg = 0\nstw = 5\nset = 0\ndrift = 0\ntwd = 43\ntws = 4\n' > "$TD/c.ctl"
  ./n2k-sim --duration 3 --no-ais --control "$TD/c.ctl" --actisense-out "$TD/cad.txt" > /dev/null 2>&1
  np=$(grep -c ',129025,' "$TD/cad.txt"); nc=$(grep -c ',129026,' "$TD/cad.txt")
  if [ "$np" -ge 11 ] && [ "$np" -le 13 ] && [ "$nc" -ge 11 ] && [ "$nc" -le 13 ]; then
    ok "position et COG/SOG à 4 Hz ($np et $nc trames en 3 s)"
  else
    ko "cadence : $np positions et $nc COG/SOG en 3 s (attendu ~12)"
  fi
  run_case "trames N2K : courant (129291)" grep -q ',129291,' "$TD/frames.txt"

  # Interface : liste du dossier et refus des chemins détournés.
  if [ -x ./n2k-mux-web ] && command -v curl >/dev/null 2>&1; then
    printf 'TWS=5;0;1\n0;100;98\n' > "$TD/vagues.polwave.csv"
    printf 'pas une polaire\n' > "$TD/n_importe.csv"
    printf '[output]\ntalker = II\n' > "$TD/w.ini"
    ./n2k-mux-web "$TD/w.ini" --port 18124 --sim-control "$TD/w.ctl" --sim-state "$TD/w.state" --polar-dir "$TD" >/dev/null 2>&1 &
    WPID=$!
    for _ in 1 2 3 4 5 6 7 8 9 10; do curl -s -o /dev/null "http://127.0.0.1:18124/" && break; done
    pol=$(curl -s "http://127.0.0.1:18124/api/polars")
    case "$pol" in *'"name":"test.pol","ok":true'*) ok "polaire proposée" ;; *) ko "polaire absente de la liste : $pol" ;; esac
    case "$pol" in *polwave*) ko "table de vagues proposée : $pol" ;; *) ok "table de vagues écartée" ;; esac
    case "$pol" in *'"name":"n_importe.csv","ok":false'*) ok "fichier illisible signalé" ;; *) ko "fichier illisible mal signalé : $pol" ;; esac
    rej=$(curl -s -X POST -H 'X-N2K-Mux: 1' --data-binary 'enabled = 1
polar = ../../../etc/passwd
' "http://127.0.0.1:18124/api/sim")
    case "$rej" in *'"ok":false'*) ok "chemin détourné refusé" ;; *) ko "chemin détourné accepté : $rej" ;; esac
    acc=$(curl -s -X POST -H 'X-N2K-Mux: 1' --data-binary 'enabled = 1
stw_polar = 1
polar = test.pol
' "http://127.0.0.1:18124/api/sim")
    case "$acc" in *'"ok":true'*) ok "polaire du dossier acceptée" ;; *) ko "polaire refusée : $acc" ;; esac
    run_case "chemin complet écrit" grep -q "^polar = $TD/test.pol$" "$TD/w.ctl"
    curl -s -X POST -H 'X-N2K-Mux: 1' --data-binary 'enabled = 1
twd = auto 300
' "http://127.0.0.1:18124/api/sim" > /dev/null
    run_case "interface : auto écrit avec son centre" grep -q '^twd = auto 300.00$' "$TD/w.ctl"
    ctr=$(curl -s "http://127.0.0.1:18124/api/sim")
    case "$ctr" in *'"twd":null,"twd_c":300.00'*) ok "interface : centre relu pour le curseur" ;; *) ko "centre non relu : $ctr" ;; esac
    curl -s -X POST -H 'X-N2K-Mux: 1' --data-binary 'enabled = 1
wind_random = 1
tws_var = 35
' "http://127.0.0.1:18124/api/sim" > /dev/null
    run_case "interface : amplitude de force bornée à 20 %" grep -q '^tws_var = 20.0$' "$TD/w.ctl"
    kill "$WPID" 2>/dev/null
  fi
  rm -rf "$TD"
fi

# ---- 5. interface web : aller-retour de l'API simulateur -------------------
say "== interface web (/api/sim) =="
if [ ! -x ./n2k-mux-web ]; then
  ko "n2k-mux-web absent (make d'abord)"
elif ! command -v curl >/dev/null 2>&1; then
  say "  (curl absent : contrôle sauté)"
else
  WCTL=$(mktemp); WINI=$(mktemp); PORT=18123
  printf '[output]\ntalker = II\n' > "$WINI"
  ./n2k-mux-web "$WINI" --port "$PORT" --sim-control "$WCTL" --sim-state "$WCTL.state" >/dev/null 2>&1 &
  WPID=$!
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break
  done
  curl -s -X POST -H 'X-N2K-Mux: 1' --data-binary 'enabled = 1
hdg = 200
stw = 7
set = auto
drift = auto
twd = 90
tws = 12
' "http://127.0.0.1:$PORT/api/sim" > /dev/null
  got=$(curl -s "http://127.0.0.1:$PORT/api/sim")
  kill "$WPID" 2>/dev/null
  case "$got" in
    *'"hdg":200.00'*) ok "POST puis GET /api/sim" ;;
    *) ko "aller-retour /api/sim : $got" ;;
  esac
  case "$got" in
    *'"set":null'*) ok "valeur « auto » conservée" ;;
    *) ko "valeur « auto » perdue : $got" ;;
  esac
  # Bascule de CHAÎNE : la commande ne part que si l'état demandé diffère de
  # l'état réel (fichier d'état frais = simulateur en marche), et arrêter le
  # simulateur ne le rend pas muet pour son prochain démarrage.
  WD=$(mktemp -d); WST="$WD/sim.state"
  ./n2k-mux-web "$WINI" --port "$PORT" --sim-control "$WD/sim.ctl" --sim-state "$WST" \
    --sim-start "touch $WD/started" --sim-stop "touch $WD/stopped" >/dev/null 2>&1 &
  WPID=$!
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break
  done
  simpost() { curl -s -X POST -H 'X-N2K-Mux: 1' --data-binary "enabled = $1
hdg = 10
" "http://127.0.0.1:$PORT/api/sim" > /dev/null; }
  simpost 1
  if [ -e "$WD/started" ]; then ok "bascule : démarre la chaîne simulée arrêtée"
  else ko "bascule : --sim-start non lancée"; fi
  touch "$WST"; rm -f "$WD/started"
  simpost 1
  if [ ! -e "$WD/started" ]; then ok "bascule : pas de relance à chaque réglage"
  else ko "bascule : --sim-start relancée alors que le simulateur tourne"; fi
  case "$(curl -s "http://127.0.0.1:$PORT/api/sim")" in
    *'"running":true'*) ok "bascule : état réel « en marche » (état frais)" ;;
    *) ko "bascule : running faux malgré un état frais" ;;
  esac
  simpost 0
  if [ -e "$WD/stopped" ] && grep -q '^enabled = 1' "$WD/sim.ctl"; then
    ok "bascule : retour au réseau réel, simulateur non muet"
  else ko "bascule : --sim-stop non lancée ou enabled = 0 écrit"; fi
  touch -d '-1 min' "$WST"
  case "$(curl -s "http://127.0.0.1:$PORT/api/sim")" in
    *'"running":false'*) ok "bascule : état périmé = simulateur arrêté" ;;
    *) ko "bascule : running vrai malgré un état périmé" ;;
  esac
  kill "$WPID" 2>/dev/null; wait "$WPID" 2>/dev/null
  rm -rf "$WD"
  # Étanchéité simulé / réel : l'interface lit et écrit la config de la chaîne en
  # marche, et refuse une page chargée sous l'autre chaîne.
  WD=$(mktemp -d)
  printf '[output]\ntalker = II\n\n[sources]\nREEL = 111\n' > "$WD/c.ini"
  printf '[output]\ntalker = II\n\n[sources]\nSIMU = 222\n' > "$WD/s.ini"
  cp "$WD/c.ini" "$WD/c.ref"; cp "$WD/s.ini" "$WD/s.ref"
  ./n2k-mux-web "$WD/c.ini" --port "$PORT" --sim-control "$WD/sim.ctl" --sim-state "$WD/st" \
    --sim-config "$WD/s.ini" >/dev/null 2>&1 &
  WPID=$!
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break
    sleep 0.1
  done
  # confpost CHAÎNE NOM → code HTTP (CHAÎNE vide : en-tête absent)
  confpost() { curl -s -m 3 -o /dev/null -w '%{http_code}' -X POST -H 'X-N2K-Mux: 1' ${1:+-H "X-N2K-Chain: $1"} \
    --data-binary "[output]
talker = II

[sources]
$2 = 333
" "http://127.0.0.1:$PORT/api/config"; }
  touch "$WD/st"                                   # chaîne simulée en marche
  r=$(curl -s -m 3 "http://127.0.0.1:$PORT/api/rules")
  case "$r" in
    *'"chain":"sim"'*SIMU*) ok "étanchéité : en simulé, l'interface lit la config du simulateur" ;;
    *) ko "étanchéité : règles lues en simulé : $r" ;;
  esac
  a=$(confpost real X); b=$(confpost '' X); c=$(confpost simx X)
  if [ "$a$b$c" = 409409409 ] && cmp -s "$WD/c.ini" "$WD/c.ref" && cmp -s "$WD/s.ini" "$WD/s.ref"; then
    ok "étanchéité : page d'une autre chaîne refusée (409), rien d'écrit"
  else ko "étanchéité : page d'une autre chaîne → $a $b $c"; fi
  touch "$WD/st"; a=$(confpost sim NSIM)
  if [ "$a" = 200 ] && grep -q NSIM "$WD/s.ini" && cmp -s "$WD/c.ini" "$WD/c.ref" && [ ! -e "$WD/c.ini.bak" ]; then
    ok "étanchéité : un réglage en simulé laisse la config réelle intacte"
  else ko "étanchéité : réglage en simulé → $a"; fi
  rm -f "$WD/st"; cp "$WD/s.ini" "$WD/s.ref"       # retour en réel
  a=$(confpost sim X); cmp -s "$WD/c.ini" "$WD/c.ref" || a=ecrit
  b=$(confpost real NREEL)
  if [ "$a$b" = 409200 ] && grep -q NREEL "$WD/c.ini" && cmp -s "$WD/s.ini" "$WD/s.ref"; then
    ok "étanchéité : de retour en réel, page simulée refusée et config réelle seule écrite"
  else ko "étanchéité : retour en réel → $a $b"; fi
  kill "$WPID" 2>/dev/null; wait "$WPID" 2>/dev/null
  rm -rf "$WD"
  # Client lent, réglage aberrant, graine conservée, config illisible.
  WD=$(mktemp -d); mkdir "$WD/st"
  printf '[output]\ntalker = II\n' > "$WD/c.ini"
  printf 'enabled = 1\nseed = 7\n' > "$WD/sim.ctl"
  ./n2k-mux-web "$WD/c.ini" --port "$PORT" --sim-control "$WD/sim.ctl" --sim-state "$WD/s" >/dev/null 2>&1 &
  WPID=$!
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break
  done
  if python3 - "$PORT" <<'PYSLOW'
import socket, sys, threading, time
a = ("127.0.0.1", int(sys.argv[1])); stop = False
def drip(head):                         # un octet toutes les 0,3 s, sans fin
    s = socket.create_connection(a); s.sendall(head)
    while not stop:
        try: s.send(b"x")
        except OSError: return
        time.sleep(0.3)
for h in (b"GET / HTTP/1.1\r\nX: ", b"POST /api/sim HTTP/1.1\r\nX-N2K-Mux: 1\r\nContent-Length: 900\r\n\r\n"):
    threading.Thread(target=drip, args=(h,), daemon=True).start()
time.sleep(0.5); worst = 0
for _ in range(25):
    t = time.time(); s = socket.create_connection(a, 5); s.sendall(b"GET /api/sim HTTP/1.1\r\n\r\n")
    assert s.recv(100).startswith(b"HTTP/1.1 200"); worst = max(worst, time.time() - t); time.sleep(0.1)
print("pire attente : %.3f s" % worst); sys.exit(worst > 0.5)
PYSLOW
  then ok "web : un client lent ne retarde pas les autres"
  else ko "web : un client lent bloque les autres"; fi
  for v in 1e300 inf nan; do
    curl -s -m 3 -o /dev/null -X POST -H 'X-N2K-Mux: 1' --data-binary "enabled = 1
hdg = $v
stw = $v
" "http://127.0.0.1:$PORT/api/sim"
    if curl -s -m 3 "http://127.0.0.1:$PORT/api/sim" | python3 -c 'import json,sys; json.load(sys.stdin)' 2>/dev/null; then
      ok "web : réglage « $v » sans blocage, JSON valide"
    else ko "web : réglage « $v » bloque l'interface"; fi
  done
  run_case "web : graine de l'aléa conservée" grep -q '^seed = 7$' "$WD/sim.ctl"
  printf '[output]\ntalker = II\nceci est faux\n' > "$WD/c.ini"
  got=$(curl -s -m 3 -w ' %{http_code}' "http://127.0.0.1:$PORT/api/rules")
  case "$got" in *'"line":3,'*' 500') ok "web : config refusée signalée (500, ligne)" ;;
    *) ko "web : config refusée → « $got »" ;; esac
  rm "$WD/c.ini"
  if curl -s -m 3 "http://127.0.0.1:$PORT/api/rules" | python3 -c 'import json,sys; sys.exit(json.load(sys.stdin)["rules"]!=[])'; then
    ok "web : config absente = règles vides"
  else ko "web : config absente mal servie"; fi
  kill -9 "$WPID" 2>/dev/null; wait "$WPID" 2>/dev/null
  rm -rf "$WD"
  # POST : en-tête anti-CSRF obligatoire, et un corps incomplet n'écrit RIEN.
  WD=$(mktemp -d)
  printf '[output]\ntalker = II\n\n[sources]\nSCX = 123\nVER = 456\n\n[priority]\n129026 = SCX, VER\n' > "$WD/c.ini"
  cp "$WD/c.ini" "$WD/ref.ini"
  ./n2k-mux-web "$WD/c.ini" --port "$PORT" --sim-control "$WD/sim.ctl" --sim-state "$WD/st" >/dev/null 2>&1 &
  WPID=$!
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break
  done
  code=$(curl -s -o /dev/null -w '%{http_code}' -X POST --data-binary 'enabled = 0
' "http://127.0.0.1:$PORT/api/sim")
  if [ "$code" = "403" ] && [ ! -e "$WD/sim.ctl" ]; then ok "POST sans en-tête X-N2K-Mux refusé (403)"
  else ko "POST sans en-tête : code $code"; fi
  if python3 - "$PORT" <<'PYTRUNC'
import socket, sys, time
body = b"[output]\ntalker = II\n\n[sources]\nSCX = 123\nVER = 456\n\n[priority]\n129026 = SCX, VER\n"
part = body[:-6]                       # "129026 = SCX" : coupé avant ", VER"
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])))
s.sendall(b"POST /api/config HTTP/1.1\r\nHost: x\r\nX-N2K-Mux: 1\r\nContent-Length: %d\r\n\r\n" % len(body) + part)
time.sleep(2.5)                        # le reste n'arrive pas : délai de lecture dépassé
resp = s.recv(4096).decode(errors="replace")
sys.exit(0 if resp.startswith("HTTP/1.1 400") else 1)
PYTRUNC
  then
    if cmp -s "$WD/c.ini" "$WD/ref.ini"; then ok "corps POST incomplet : 400, config intacte"
    else ko "corps POST incomplet : config modifiée"; fi
  else
    ko "corps POST incomplet : pas de 400"
  fi
  kill "$WPID" 2>/dev/null; wait "$WPID" 2>/dev/null
  rm -rf "$WD"
  # MOB : la bascule écrit le fichier de pilotage et l'API republie l'état.
  MW=$(mktemp -d)
  printf '[output]\ntalker = II\n' > "$MW/w.ini"
  printf 'enabled = 1\nhdg = 90\nstw = 6\n' > "$MW/sim.ctl"
  ./n2k-mux-web "$MW/w.ini" --port "$PORT" --sim-control "$MW/sim.ctl" --sim-state "$MW/sim.state" >/dev/null 2>&1 &
  WPID=$!
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break
  done
  curl -s -X POST -H 'X-N2K-Mux: 1' --data-binary 'enabled = 1
hdg = 90
stw = 6
mob = 1
' "http://127.0.0.1:$PORT/api/sim" > /dev/null
  if grep -q '^mob = 1' "$MW/sim.ctl"; then ok "MOB : bascule écrite dans le pilotage"
  else ko "MOB : bascule non écrite"; fi
  ./n2k-sim --once --control "$MW/sim.ctl" --state "$MW/sim.state" </dev/null >/dev/null 2>&1
  got=$(curl -s "http://127.0.0.1:$PORT/api/sim")
  case "$got" in *'"mob":1'*) ok "MOB : scénario republié par l'API" ;;
    *) ko "MOB : scénario absent de l'API" ;; esac
  # Une position à deux décimales ne vaut rien : 6 décimales exigées.
  case "$got" in *'"mob_lat":46.116667'*) ok "MOB : position au millionième de degré" ;;
    *) ko "MOB : position imprécise dans l'API" ;; esac
  # Balise AIS : l'API doit dire que le point GNSS n'est pas encore accroché,
  # sinon l'interface affiche une position que la balise n'émet pas.
  printf 'enabled = 1\nhdg = 90\nstw = 6\nmob = 2\n' > "$MW/sim.ctl"
  ./n2k-sim --once --control "$MW/sim.ctl" --state "$MW/sim.state" </dev/null >/dev/null 2>&1
  got=$(curl -s "http://127.0.0.1:$PORT/api/sim")
  case "$got" in *'"mob_fix":0.00'*) ok "MOB : attente du point GNSS publiée par l'API" ;;
    *) ko "MOB : état du point GNSS absent de l'API" ;; esac
  kill "$WPID" 2>/dev/null; wait "$WPID" 2>/dev/null
  rm -rf "$MW"
  # Connexion : page de login (plus de popup), cookie de session, curl -u.
  WD=$(mktemp -d)
  printf '[output]\ntalker = II\n' > "$WD/c.ini"
  webup() {   # webup <user:pass> [options en plus]
    a=$1; shift
    ./n2k-mux-web "$WD/c.ini" --port "$PORT" --auth "$a" --secret "$WD/st/web_secret" \
      --sim-control "$WD/sim.ctl" --sim-state "$WD/st.state" "$@" >/dev/null 2>&1 &
    WPID=$!
    for _ in 1 2 3 4 5 6 7 8 9 10; do
      curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break
    done
  }
  webdown() { kill "$WPID" 2>/dev/null; wait "$WPID" 2>/dev/null; }
  U="http://127.0.0.1:$PORT"
  webup admin:pw1
  case "$(curl -s "$U/")" in *"action='/login'"*) ok "connexion : page de login sans cookie" ;;
    *) ko "connexion : pas de page de login" ;; esac
  curl -s -o "$WD/f.ico" "$U/favicon.ico"
  cmp -s "$WD/f.ico" src/favicon.ico && ok "favicon : servi sans connexion, identique à src/favicon.ico" \
    || ko "favicon : absent ou différent"
  hdr=$(curl -s -D - -o /dev/null "$U/api/sim")
  case "$hdr" in *" 401 "*) case "$hdr" in *WWW-Authenticate*) ko "connexion : 401 avec WWW-Authenticate (popup)" ;;
    *) ok "connexion : API 401 sans popup" ;; esac ;; *) ko "connexion : API sans 401" ;; esac
  code=$(curl -s -o /dev/null -w '%{http_code}' -u admin:pw1 "$U/api/sim")
  [ "$code" = 200 ] && ok "connexion : curl -u accepté" || ko "connexion : curl -u → $code"
  loc=$(curl -s -D - -o /dev/null -d 'user=admin&pass=faux' "$U/login" | tr -d '\r' | sed -n 's/^Location: //p')
  [ "$loc" = "/?e=1" ] && ok "connexion : mauvais mot de passe refusé" || ko "connexion : mauvais mot de passe → « $loc »"
  ck=$(curl -s -D - -o /dev/null -d 'user=admin&pass=pw1' "$U/login" | tr -d '\r' | sed -n 's/^Set-Cookie: //p')
  case "$ck" in n2k_auth=*HttpOnly*SameSite=Strict*) ok "connexion : cookie HttpOnly SameSite=Strict" ;;
    *) ko "connexion : cookie « $ck »" ;; esac
  C="${ck%%;*}"
  code=$(curl -s -o /dev/null -w '%{http_code}' -b "$C" "$U/api/sim")
  [ "$code" = 200 ] && ok "connexion : cookie accepté" || ko "connexion : cookie refusé ($code)"
  case "$(curl -s --compressed -b "$C" "$U/")" in *"id='logout'"*) ok "connexion : page principale avec le cookie" ;;
    *) ko "connexion : page principale absente" ;; esac
  code=$(curl -s -o /dev/null -w '%{http_code}' -b "$C" -X POST --data-binary 'enabled = 1
' "$U/api/sim")
  [ "$code" = 403 ] && ok "connexion : cookie seul ne suffit pas à un POST (X-N2K-Mux)" || ko "connexion : POST sans en-tête → $code"
  perm=$(stat -c %a "$WD/st/web_secret" 2>/dev/null)
  [ "$perm" = 600 ] && ok "connexion : secret en 0600" || ko "connexion : secret en « $perm »"
  case "$(curl -s -D - -o /dev/null "$U/logout" | tr -d '\r')" in *"n2k_auth=; "*Max-Age=0*) ok "connexion : /logout efface le cookie" ;;
    *) ko "connexion : /logout" ;; esac
  for _ in 1 2 3 4 5; do curl -s -o /dev/null -d 'user=admin&pass=x' "$U/login"; done
  loc=$(curl -s -D - -o /dev/null -d 'user=admin&pass=pw1' "$U/login" | tr -d '\r' | sed -n 's/^Location: //p')
  [ "$loc" = "/?e=2" ] && ok "connexion : verrou après 5 échecs" || ko "connexion : pas de verrou (« $loc »)"
  code=$(curl -s -o /dev/null -w '%{http_code}' -u admin:pw1 "$U/api/sim")
  [ "$code" = 401 ] && ok "connexion : verrou commun à HTTP Basic" || ko "connexion : verrou contourné par HTTP Basic ($code)"
  code=$(curl -s -o /dev/null -w '%{http_code}' -b "$C" "$U/api/sim")
  [ "$code" = 200 ] && ok "connexion : session ouverte épargnée par le verrou" || ko "connexion : session coupée par le verrou ($code)"
  code=$(curl -s -o /dev/null -w '%{http_code}' --interface 127.0.0.2 -u admin:pw1 "$U/api/sim")
  [ "$code" = 200 ] && ok "connexion : verrou limité à l'adresse fautive" || ko "connexion : verrou étendu à une autre adresse ($code)"
  if command -v node >/dev/null 2>&1; then
    curl -s "$U/" | sed -n '/<script>/,/<\/script>/p' | sed '1d;$d' > "$WD/login.js"
    run_case "syntaxe du JS de la page de connexion" node --check "$WD/login.js"
  fi
  webdown
  webup admin:pw1
  for _ in 1 2 3 4 5; do curl -s -o /dev/null -u admin:faux "$U/api/sim"; done
  code=$(curl -s -o /dev/null -w '%{http_code}' -u admin:pw1 "$U/api/sim")
  [ "$code" = 401 ] && ok "connexion : essais HTTP Basic limités" || ko "connexion : essais HTTP Basic illimités ($code)"
  code=$(curl -s -o /dev/null -w '%{http_code}' -b "$C" "$U/api/sim")
  [ "$code" = 200 ] && ok "connexion : cookie valide après redémarrage" || ko "connexion : cookie perdu au redémarrage ($code)"
  webdown
  webup admin:pw2
  code=$(curl -s -o /dev/null -w '%{http_code}' -b "$C" "$U/api/sim")
  [ "$code" = 401 ] && ok "connexion : cookie invalidé par un nouveau mot de passe" || ko "connexion : ancien cookie encore valide ($code)"
  webdown
  # Adresse de confiance (--trust-ip) : écran du bord sans clavier, admis sans
  # mot de passe, mais seulement sous un nom d'hôte local (DNS rebinding).
  webup admin:pw1 --trust-ip 10.9.9.9,127.0.0.1
  code=$(curl -s -o /dev/null -w '%{http_code}' "$U/api/sim")
  [ "$code" = 200 ] && ok "confiance : API sans mot de passe" || ko "confiance : API → $code"
  case "$(curl -s --compressed "$U/")" in *"id='logout'"*) ok "confiance : page principale sans connexion" ;;
    *) ko "confiance : page de login servie" ;; esac
  for h in o3nav o3nav.local 10.3.0.2:8080 localhost; do
    code=$(curl -s -o /dev/null -w '%{http_code}' -H "Host: $h" "$U/api/sim")
    [ "$code" = 200 ] && ok "confiance : nom local « $h » admis" || ko "confiance : nom local « $h » → $code"
  done
  code=$(curl -s -o /dev/null -w '%{http_code}' -H 'Host: piege.example.com' "$U/api/sim")
  [ "$code" = 401 ] && ok "confiance : nom public refusé (DNS rebinding)" || ko "confiance : nom public → $code"
  code=$(curl -s -o /dev/null -w '%{http_code}' -X POST --data-binary 'enabled = 1
' "$U/api/sim")
  [ "$code" = 403 ] && ok "confiance : POST toujours soumis à X-N2K-Mux" || ko "confiance : POST sans en-tête → $code"
  webdown
  webup admin:pw1 --trust-ip 10.9.9.9
  code=$(curl -s -o /dev/null -w '%{http_code}' "$U/api/sim")
  [ "$code" = 401 ] && ok "confiance : autre adresse toujours soumise au mot de passe" || ko "confiance : autre adresse → $code"
  webdown
  N2K_MUX_WEB_TRUST_IP=127.0.0.1 webup admin:pw1
  code=$(curl -s -o /dev/null -w '%{http_code}' "$U/api/sim")
  [ "$code" = 200 ] && ok "confiance : lue dans N2K_MUX_WEB_TRUST_IP" || ko "confiance : variable d'environnement ignorée ($code)"
  webdown
  ./n2k-mux-web "$WD/c.ini" --port "$PORT" --trust-ip 10.3.0.999 >/dev/null 2>&1
  [ $? = 2 ] && ok "confiance : adresse invalide refusée au démarrage" || ko "confiance : adresse invalide acceptée"
  rm -rf "$WD"
  # Page servie en gzip (compressée au build) : en-tête annoncé, et la page
  # décompressée est OCTET POUR OCTET src/web_page.html.
  ./n2k-mux-web "$WINI" --port "$PORT" --sim-control "$WCTL" --sim-state "$WCTL.state" >/dev/null 2>&1 &
  WPID=$!
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break
  done
  case "$(curl -s -D - -o /dev/null "http://127.0.0.1:$PORT/" | tr -d '\r')" in
    *"Content-Encoding: gzip"*) ok "page : servie en gzip" ;;
    *) ko "page : en-tête Content-Encoding absent" ;; esac
  if curl -s "http://127.0.0.1:$PORT/" | gzip -dc | cmp -s - src/web_page.html; then
    ok "page : gzip décompressé identique à src/web_page.html"
  else ko "page : contenu servi différent de src/web_page.html"; fi
  kill "$WPID" 2>/dev/null; wait "$WPID" 2>/dev/null
  # Une coquille de syntaxe dans le JS de la page casserait toute l'interface
  # sans que rien ne le signale.
  if command -v node >/dev/null 2>&1; then
    ./n2k-mux-web "$WINI" --port "$PORT" --sim-control "$WCTL" --sim-state "$WCTL.state" >/dev/null 2>&1 &
    WPID=$!
    for _ in 1 2 3 4 5 6 7 8 9 10; do
      curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break
    done
    JS=$(mktemp --suffix=.js)
    curl -s --compressed "http://127.0.0.1:$PORT/" \
      | sed -n '/<script>/,/<\/script>/p' | sed '1d;$d' > "$JS"
    kill "$WPID" 2>/dev/null
    run_case "syntaxe du JS de la page" node --check "$JS"
    run_case "logique de la page (scripts/test-web-page.js)" node scripts/test-web-page.js
    # Enregistrer les noms ne doit PAS effacer une source configurée absente du
    # tableau (appareil éteint, ou chaîne simulée) ni son nom dans les règles.
    MJS=$(mktemp --suffix=.js)
    { sed -n '/^const NEWK=/p;/^function mergeSrcNames/,/^ return {sources:sources,rules:rules};}/p' "$JS"
      cat <<'NODECHK'
const ru={sources:[{name:'SCX',ident:'111'},{name:'DST_TB',ident:'222'}],
          rules:[{pgn:128267,disc:'',mode:'min',sources:['DST_BB','DST_TB']},
                 {pgn:129025,disc:'',mode:'priority',sources:['SCX','VER']}]};
// affichés : SCX renommé GPS ; un appareil neuf nommé DST_BB ; DST_TB (222) absent
const shown=new Map([['111','GPS'],['333','DST_BB'],['444','']]);
const r=mergeSrcNames(ru,shown);
const src=JSON.stringify(r.sources), rl=JSON.stringify(r.rules.map(x=>x.sources));
const want_src=JSON.stringify([{ident:'111',name:'GPS'},{ident:'222',name:'DST_TB'},{ident:'333',name:'DST_BB'}]);
const want_rl=JSON.stringify([['DST_BB','DST_TB'],['GPS','VER']]);
if(src!==want_src||rl!==want_rl){console.log('sources',src,'\nrègles',rl);process.exit(1);}
NODECHK
    } > "$MJS"
    run_case "noms : source absente du tableau conservée" node "$MJS"
    # esc() sert dans des attributs HTML : les guillemets doivent être échappés.
    { sed -n '/^function esc(/p' "$JS"
      echo "if(esc('a\"b<c>&d'+\"'\"+'e')!=='a&quot;b&lt;c&gt;&amp;d&#39;e')process.exit(1);"
      sed -n '/^const AISPGN=/p;/^function modesOf(/p' "$JS"
      echo "if(modesOf(129025).join()!=='priority'||modesOf(128267).join()!=='priority,min'||modesOf(129039).join()!=='priority,fusion')process.exit(1);"
    } > "$MJS"
    run_case "échappement HTML et modes proposés" node "$MJS"
    # Enregistrer l'arbitrage ne doit RIEN perdre de ce que le tableau ne montre
    # pas : réglages de PGN jamais vus et sans règle, PGN à plusieurs lignes.
    cat > "$WINI" <<'INI'
[output]
talker = II
no_n2k = 127233, 130306
no_0183 = 130842, 129291, 129999

[sources]
SCX = ""S1""
MAD = "M#1;2"

[priority]
129025 = SCX, MAD
130306/Apparent = MAD
130306/True = MAD

[talker]
130306 = WI
129026 = GP

[sentence]
130306 = MWV
129029 = GGA

[ignore]
src = 9
pgn = 262161
INI
    ./n2k-mux-web "$WINI" --port "$PORT" --sim-control "$WCTL" --sim-state "$WCTL.state" >/dev/null 2>&1 &
    WPID=$!
    for _ in 1 2 3 4 5 6 7 8 9 10; do
      curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break
    done
    curl -s "http://127.0.0.1:$PORT/api/rules" > "$MJS.rules"
    { cat <<'NODEDOM'
const fs=require('fs'),el=new Proxy(function(){},{get:(t,k)=>k===Symbol.toPrimitive?()=>'':el,set:()=>true,apply:()=>el});
globalThis.document=el;globalThis.window=el;globalThis.location={hash:''};globalThis.localStorage={getItem:()=>null,setItem(){}};
globalThis.matchMedia=()=>({matches:false,addEventListener(){}});globalThis.setInterval=()=>0;globalThis.setTimeout=()=>0;
Object.defineProperty(globalThis,'navigator',{value:{language:'fr'},configurable:true});
globalThis.addEventListener=()=>{};const RU=JSON.parse(fs.readFileSync(process.argv[2],'utf8'));
globalThis.fetch=async u=>({ok:true,json:async()=>String(u).includes('rules')?JSON.parse(JSON.stringify(RU)):[]});
NODEDOM
      cat "$JS"
      echo ";(async()=>{await loadArb();process.stdout.write(arbIni());})().catch(e=>{console.error(e);process.exit(1);});"
    } > "$MJS"
    if node "$MJS" "$MJS.rules" > "$MJS.ini" 2> "$MJS.err"; then
      cp "$MJS.ini" "$WINI"
      curl -s "http://127.0.0.1:$PORT/api/rules" > "$MJS.rules2"
      if python3 - "$MJS.rules" "$MJS.rules2" <<'PYCMP'
import json, sys
def norm(x):
    if isinstance(x, list): return sorted((norm(i) for i in x), key=lambda i: json.dumps(i, sort_keys=True))
    if isinstance(x, dict): return {k: (v if k == "rules" else norm(v)) for k, v in x.items()}
    return x
a, b = (norm(json.load(open(p))) for p in sys.argv[1:3])
for d in (a, b): d["rules"].sort(key=lambda r: (r["pgn"], r["disc"]))
for k in a:
    if a[k] != b.get(k): print(k, ":", a[k], "→", b.get(k))
sys.exit(a != b)
PYCMP
      then ok "arbitrage : enregistrer sans rien toucher ne change rien"
      else ko "arbitrage : l'enregistrement perd des réglages"; fi
    else ko "arbitrage : INI non généré : $(tail -3 "$MJS.err")"; fi
    kill "$WPID" 2>/dev/null; wait "$WPID" 2>/dev/null
    rm -f "$JS" "$MJS" "$MJS".rules "$MJS".rules2 "$MJS".ini "$MJS".err
  else
    say "  (node absent : syntaxe JS non vérifiée)"
  fi
  rm -f "$WCTL" "$WINI"
fi

say ""
say "Total : $pass ok, $fail KO"
[ "$fail" -eq 0 ] || exit 1
