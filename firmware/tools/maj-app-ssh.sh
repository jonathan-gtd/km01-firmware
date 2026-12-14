#!/bin/sh
# Met à jour la partition APP (/usr, /dev/mtdblock7) de la KM01 par SSH, sans pince.
# Usage : maj-app-ssh.sh <rom.bin> <ip>          (simulation sans « --ecrire »)
#         maj-app-ssh.sh <rom.bin> <ip> --ecrire
# Clé SSH : $KM01_CLE (par défaut ~/.ssh/km01_ed25519 ; options ssh possibles à la suite, ex. -p 2222).
# KM01_PART=ROOTFS : partition système (/dev/mtdblock6) au lieu de APP.
# Garde-fou : une image APP sans bin/app.out ni km/start est refusée (rien ne démarrerait).
#
# 1. relit la partition sur la caméra et calcule les blocs de 4 Ko différents de l'image
#    (dans la taille du romfs de l'image : le noyau ne lit pas au-delà) ;
# 2. envoie dans /tmp de la caméra les données de ces blocs, leurs sommes (sum) et un script ;
# 3. le script tourne SUR LA CAMÉRA, détaché de SSH (setsid) : maintien d'éveil, kmpower relancé
#    depuis /tmp (il ne doit pas lire /usr pendant qu'on le réécrit), écriture par dd avec les
#    outils de la partition système (/bin, hors /usr), relecture et comparaison des sommes ;
#    il écrit « FIN OK » ou « FIN ÉCHEC » dans /tmp/maj.log ;
# 4. ce script-ci suit /tmp/maj.log. Redémarrer ensuite la caméra pour que /usr soit relu.
set -eu
ROM=$1; IP=$2; MODE=${3:-}
K="-o BatchMode=yes -o ConnectTimeout=8 -i ${KM01_CLE:-$HOME/.ssh/km01_ed25519}"
case "${KM01_PART:-APP}" in
  APP)    APP_OFF=$((0x5D0000)); APP_LEN=$((0x9A0000)); MTD=/dev/mtdblock7 ;;
  ROOTFS) APP_OFF=$((0x350000)); APP_LEN=$((0x280000)); MTD=/dev/mtdblock6 ;;
  *) echo "KM01_PART : APP ou ROOTFS"; exit 1 ;;
esac
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT

dd if="$ROM" of="$T/cible" bs=4096 skip=$((APP_OFF / 4096)) count=$((APP_LEN / 4096)) status=none
if [ "${KM01_PART:-APP}" = APP ]; then
  python3 -I - "$(dirname "$(readlink -f "$0")")" "$T/cible" <<'PY' || { echo "image APP refusée"; exit 1; }
import sys
sys.path.insert(0, sys.argv[1])
import build_rom
racine = build_rom.read_tree(open(sys.argv[2], 'rb').read(), garder_compresses=True)
manque = [p for p in ("bin/app.out", "km/start") if build_rom.find(racine, p) is None]
if manque:
    sys.exit(f"absent de l'image : {', '.join(manque)}")
PY
fi
ssh -n $K root@"$IP" "dd if=$MTD bs=4096 2>/dev/null" > "$T/actuel"
[ "$(stat -c%s "$T/actuel")" -eq "$APP_LEN" ] || { echo "lecture de $MTD incomplète"; exit 1; }

# plages de blocs différents : « début nombre » par ligne
python3 -I - "$T/actuel" "$T/cible" > "$T/plages" <<'PY'
import struct, sys
a = open(sys.argv[1], 'rb').read(); b = open(sys.argv[2], 'rb').read()
fin = (struct.unpack_from('>I', b, 8)[0] + 4095) // 4096
out = []
for i in range(fin):
    if a[i*4096:(i+1)*4096] != b[i*4096:(i+1)*4096]:
        if out and out[-1][1] == i: out[-1][1] = i + 1
        else: out.append([i, i + 1])
for d, f in out:            # morceaux de 32 blocs : sync fréquents, la caméra ne reste pas bloquée
    for k in range(d, f, 32): print(k, min(32, f - k))
PY
N=$(awk '{s += $2} END {print s + 0}' "$T/plages")
echo "blocs de 4 Ko à écrire : $N ($(wc -l < "$T/plages") plage(s))"
[ "$N" -eq 0 ] && { echo "déjà à jour"; exit 0; }
[ "$MODE" = "--ecrire" ] || { echo "simulation : relancer avec --ecrire pour écrire"; exit 0; }

# données concaténées + script exécuté sur la caméra (outils de /bin : la partition système)
: > "$T/donnees"
{
  echo '#!/bin/sh'
  echo 'exec > /tmp/maj.log 2>&1'
  echo 'PATH=/bin:/sbin'
  echo 'touch /var/run/km/hold/maj'
  echo 'B=/bin/busybox   # sum, awk, tr, head : liens absents de /bin (setsid et nohup n’existent pas)'
  echo 'P=""; for p in $(pidof kmpower); do [ -e /proc/$p/exe ] && { P=$p; break; }; done   # ignore les zombies (readlink absent)'
  echo 'if [ -n "$P" ]; then ARGS=$($B tr "\0" " " < /proc/$P/cmdline | sed "s/^[^ ]* //"); cp /proc/$P/exe /tmp/kmpower-maj; chmod +x /tmp/kmpower-maj; kill $P; PATH=/usr/km:/usr/bin:/bin:/sbin /tmp/kmpower-maj $ARGS >> /tmp/km.log 2>&1 & echo "kmpower relancé depuis /tmp"; fi'
  echo 'ok=1; pos=0'
} > "$T/maj.sh"
while read d n; do
  dd if="$T/cible" bs=4096 skip="$d" count="$n" status=none > "$T/b"
  cat "$T/b" >> "$T/donnees"
  s=$(sum < "$T/b" | awk '{print $1+0, $2+0}')
  {
    echo "dd if=/tmp/maj.bin of=$MTD bs=4096 skip=\$pos seek=$d count=$n conv=notrunc 2>/dev/null; sync"
    echo "r=\$(dd if=$MTD bs=4096 skip=$d count=$n 2>/dev/null | \$B sum | \$B awk '{print \$1+0, \$2+0}')"
    echo "if [ \"\$r\" = \"$s\" ]; then echo \"plage $d+$n OK\"; else echo \"plage $d+$n : relue \$r, attendue $s\"; ok=0; fi"
    echo "pos=\$((pos + $n))"
  } >> "$T/maj.sh"
done < "$T/plages"
{
  echo 'rm -f /var/run/km/hold/maj /tmp/maj.bin'
  echo 'if [ $ok = 1 ]; then echo "FIN OK"; else echo "FIN ÉCHEC"; fi'
} >> "$T/maj.sh"

ssh $K root@"$IP" 'cat > /tmp/maj.bin' < "$T/donnees"
ssh $K root@"$IP" 'cat > /tmp/maj.sh; chmod +x /tmp/maj.sh' < "$T/maj.sh"
ssh -n $K root@"$IP" 'rm -f /tmp/maj.log; (trap "" HUP; exec /tmp/maj.sh) < /dev/null > /dev/null 2>&1 &'
echo "écriture lancée sur la caméra ; suivi de /tmp/maj.log"
L=""
for i in $(seq 1 120); do
  sleep 2
  L=$(ssh -n $K root@"$IP" 'cat /tmp/maj.log 2>/dev/null' 2>/dev/null || true)
  case "$L" in
    *"FIN OK"*) echo "$L"; echo "écrit et vérifié : $N blocs. Redémarrer la caméra pour relire la partition."; exit 0 ;;
    *"FIN ÉCHEC"*) echo "$L"; exit 2 ;;
  esac
done
echo "pas de fin en 4 min ; dernier état :"; echo "$L"; exit 3
