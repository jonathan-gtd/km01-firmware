# Firmware maison KM01

Caméra solaire Anyka KM01 : SoC AK3918AV100, puce Wi-Fi AIC8800M40B avec MCU intégré, flash XM25QH128D de 16 Mo.

Ce firmware fonctionne sans cloud, sur le même principe que celui d'origine :

- le SoC reste éteint la plupart du temps ;
- le MCU de la puce Wi-Fi le rallume quand le PIR détecte un mouvement, sur la minuterie ou sur le bouton ;
- la puce garde l'association Wi-Fi pendant la veille.

Le décodage du protocole est dans `../docs/protocole-mcu.md` et `../docs/veille-et-reveil-wifi.md`.

## Ce qui vient du firmware d'origine et ce qui est remplacé

| Élément | Source |
|---|---|
| Chargeur de démarrage, noyau 4.4, modules `ak_*` et `aic8800m40b_netdrv` | firmware d'origine (binaires, sans sources pour l'AV100) |
| `app.out` (cloud kp2p, application) | **remplacé** |
| Gestion de l'alimentation | `kmpower/` |
| Publication des événements | `usr/km/event` (MQTT) |
| Vidéo (H.264, photo sur événement) | à faire (jalon 4) |

## kmpower

`kmpower/build.sh` compile le démon :

- il lance d'abord l'auto-test sur l'hôte, qui compare les trames calculées aux exemples des documents ;
- il produit ensuite un binaire ARM statique.

La chaîne Anyka est en i386 : `as` et `ld` trouvent `libz.so.1` (paquet Debian `zlib1g` i386) dans `arm-anykav200-crosstool/usr/host-lib32/`.

| Commande | Usage |
|---|---|
| `kmpower -v listen` | affiche tout ce que la puce envoie ; sert à capturer les inconnues |
| `kmpower reason` / `power` / `version` / `rtc` / `dbg` | lectures ponctuelles |
| `kmpower lpcm <code> [hex] [ack]`, `kmpower pt <id> [hex]` | messages bruts |
| `kmpower wifi <ssid> <clé>` | associe la puce au Wi-Fi |
| `kmpower stdb` | mise en veille immédiate |
| `kmpower run [-t 14400] [-p 0] [-m 15] [-M 600] [-w wifi.conf]` | démon |

Le démon fait, dans l'ordre :

1. au réveil, il lit la cause et la batterie, et règle l'heure système depuis la RTC de la puce ;
2. il configure `wlan0` quand la puce donne l'IP, puis crée `/var/run/km/net` ;
3. il envoie `HEARTBEAT` toutes les 3 s ;
4. il lance `/usr/km/event <événement> "<clé=valeur…>"` pour chaque événement : `wake`, `net`, `pir`, `key`, `power`, `lowbat`, `fullbat`, `rmt`, `sleep`… ;
5. il reste éveillé tant qu'un de ces scripts tourne, qu'un fichier existe dans `/var/run/km/hold/`, ou pendant `-m` secondes après la dernière activité, et jamais plus de `-M` secondes ;
6. il suit ensuite la séquence de veille d'`app.out` :
   1. `SET_P2P_STATUS` ;
   2. `SET_WAKUP_TIME` (`-t`) ;
   3. `ifconfig wlan0 down` ;
   4. `STDB` ;
   5. 10 s d'attente ;
   6. `SYS_RESET` en secours, si le courant n'est pas coupé.

## À vérifier sur la caméra

- Le pilote Wi-Fi est-il chargé par le noyau ? (`lsmod`) En février, il l'était déjà quand le script de la carte SD démarrait.
- Ordre des octets de l'IP envoyée par la puce : `listen` affiche le brut.
- `chasta`, octet 1 de `POWER_INF`, charge de `KEY` : capture avec `listen`.
- Délai réel de coupure après `STDB`.
- Comportement du MCU si on ne lui renvoie jamais sa configuration (`GET_SYS_CFG`). La configuration d'origine est dans `/etc/jffs2/mcu_oem.json`, à extraire de la copie de la flash.
- Effet de `SET_P2P_STATUS` = 0 sur la consommation en veille.

## Mise à jour sans pince (par SSH)

`/usr` est la partition `mtd7` (blocs d'effacement de 4 Ko), modifiable depuis la caméra.

```
tools/build_rom.py ../dumps/km01-final.bin usr ../rom/km01-rom-vX.bin
tools/maj-app-ssh.sh ../rom/km01-rom-vX.bin            # simulation : nombre de blocs à écrire
tools/maj-app-ssh.sh ../rom/km01-rom-vX.bin <ip-de-la-caméra> --ecrire
```

L'outil relit la partition, n'écrit que les blocs différents (dans la taille du romfs de l'image), relit chaque bloc écrit et s'arrête à la première différence. Garder une taille de fichiers stable (à 16 octets près) limite les blocs à écrire.

| ROM | Contenu |
|---|---|
| v0.2 | en flash : lanceur sans `tee`, mot de passe console, `mount -o bind` ; `kmpower` sans réception |
| v0.3 | `kmpower` : réception par interrogation du tampon, trames type 7 à +0x14, Wi-Fi par la commande 1 du pilote, coupure de la surveillance d'éveil du MCU (`TOGGLE_EXCEPTION_CHECK` 0) |
