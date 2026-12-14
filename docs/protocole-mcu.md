# Protocole SoC ↔ « MCU » de veille (KM01, AK3918AV100)

Sources (lecture seule) :

- `hlil/app.out_hlil.txt` (HLIL de `/usr/bin/app.out`) ;
- `hlil/aic8800m40b_netdrv.ko_hlil.txt` ;
- `extracted_ramfs_py/` (rcS, inittab, scripts).

Conventions :

- **[lu]** : lu dans le code, adresse `app.out` sauf mention `.ko` ;
- **[déduit]** : interprétation ;
- **inconnu** : le code ne permet pas de trancher.

Document lié : `docs/veille-et-reveil-wifi.md`, appelé ici « doc Wi-Fi ». Il décrit en détail :

- le transport ioctl / `/dev/aic_cdev` ;
- la trame DEVMSG ;
- les messages PT du canal 2 ;
- la séquence `__batipc_Standby` vue côté réseau.

Ce document ne recopie pas ces parties. Il détaille la couche **LPCM** (canal 1) : commandes, charges utiles, séquences.

## Relevés sur la caméra (11/12/2026), prioritaires sur le reste du document

- **`/dev/aic_cdev`** : `read()` recopie toujours le dernier message reçu de la puce (tampon de 0x410 octets) et renvoie 0. `write()` acquitte ce message (le pilote attend 3 s au plus avant le suivant) et recopie les octets écrits dans le même tampon.
- **Le `SIGIO` annoncé par le pilote (`kill_fasync`) n'arrive jamais** sur ce noyau, bien que `fasync` soit enregistré (`O_ASYNC`, `F_SETOWN`). On interroge donc le tampon toutes les 20 ms, et on acquitte en écrivant 0x410 octets dont l'octet 4 vaut 0xFF (marque « lu », écrasée par le type du message suivant).
- **Type 7** : sous-type à tampon+0x14, longueur à +0x18, données à +0x1C (et non +0x10 / +0x14 / +0x18).
- **Type 0 (Wi-Fi connecté)** : IP à tampon+8, passerelle à +0xC, octets dans l'ordre réseau (relevé : `C0 A8 01 67` = 192.168.1.103).
- **Association Wi-Fi** : la commande 1 du pilote (`"1 <ssid> <clé>"`, message 0x3000) fonctionne ; les commandes texte d'`app.out` (`"21\0cmd_start_sta"`, `"21\0cmd_connect…"`) restent sans effet. La puce fait le DHCP elle-même.
- **Sans signal de vie** (`HEARTBEAT`), le MCU relance le SoC en une quinzaine de secondes. `STDB` coupe bien l'alimentation du SoC.
- Valeurs lues : `POWER_INF` `01 01 01 64 E4 0F` = USB présent, en charge, 100 %, 4068 mV ; `GET_SYS_CFG_VER` = 2 ; version de la puce `aic8800m40b_2026-06-23_19:20_v1.20.0.133`.

## 0. Résumé

- **Il n'y a pas de liaison série entre le SoC et le MCU de veille.** Le « MCU » qui surveille le PIR, mesure la batterie et coupe ou rallume le SoC est le microcontrôleur intégré à la puce Wi-Fi **AIC8800M40B**, reliée en **SDIO**.
  - [lu] Sources : chaînes `aicwf_sdio_*` du `.ko` ; messages du pilote `MCU-WLAN-INDICATE`, `MCU-SLEEP-STATE`, `MCU-OTA` ; mise à jour du bloc `mcu` écrite dans `/tmp/aic8800m40b_ota.bin` (`0x30c84` → `0x124b60` → `0x227164`).
  - Le protocole s'appelle **LPCM** (« Low Power Communication Module ») dans le code. Il passe par le **canal 1** de la trame DEVMSG, elle-même transportée par l'ioctl `0x89F2` commande 21 (`cmd_trans_data`) et par `/dev/aic_cdev`.
- `/dev/ttySAK1` / `/dev/ttySBK0` (`sub_55d78`) est le port de la **carte moteur PTZ**, sans rapport avec la veille (§2).
- `/dev/ttySAK0` est la console : getty à 115200 bauds (`etc/inittab:19`).
- Trame LPCM : `u16 cmd (bit 15 = ACK) | u16 longueur | u8 ACK demandé | charge`. Elle est placée dans une trame DEVMSG de 16 octets d'en-tête : magique `23 FA 89 E4`, CRC-32 IEEE.

## 1. Quel canal porte quelle fonction

| Fonction | Canal | Messages | Où |
|---|---|---|---|
| Extinction / mise en veille du SoC | LPCM (DEVMSG canal 1) | `STDB` 0x00, `POWER_OFF` 0x17, `SET_MICRO_POWER_ENABLE` 0x42 | §5, §8 |
| Cause du réveil | LPCM | `GET_WAKUP_RESON` 0x01 → 1 octet (table §6) | `0x117814` |
| Batterie, charge, USB | LPCM | `GET_POWER_INF` 0x08 / `POWER_INF` 0x09 (6 octets), `LOW_BAT_ALA` 0x1a, `FULL_BAT_ALA` 0x6b, `GET_BATTERY_STA` 0x39 | §5 |
| PIR : détection, activation, sensibilité | LPCM | `PIR` 0x05 (événement), `ENABLE_PIR`/`DISABLE_PIR` 0x0d/0x0c, `SET_PIR_SENS` 0x0a… | §5 |
| PIR : planning, seuils batterie, LED, touches | LPCM, bloc de configuration | `SET_SYS_CFG` 0x11 (V1) ou `SET_SYS_CFG_V2_PART1..5` 0x60-0x64 | §9 |
| Minuterie de réveil | LPCM | `SET_WAKUP_TIME` 0x1b, `SET_TIME` 0x66 (réveil de maintenance) | §5, §8 |
| Battement de cœur hôte ↔ puce | LPCM | `HEARTBEAT` 0x02, toutes les 3 s | §7 |
| Redémarrage du SoC | LPCM | `SYS_RESET` 0x13 ; repli sur la sortie matérielle HAL `0x1006` | §8 |
| LED | LPCM | `ADD_LED_EVENT` / `DELET_LED_EVENT` 0x06 / 0x07 | §5 |
| Projecteur IR | **aucun message LPCM** ; le SoC le pilote [déduit] | — | — |
| Version du firmware « MCU » | canal 2 (PT `GetVersion`, id 0x0b → 0x0c), plus LPCM `LIB_VER` 0x36 | doc Wi-Fi §1.4 | `0x10fe04` |
| Heure (RTC de la puce) | canal 2 (PT `RTC_TIME` 0x15, `P2P_SYNC_TIME` 0x23) | doc Wi-Fi §1.4 | `0x1246ac` |
| Wi-Fi, P2P, motifs de réveil réseau | canal 2 et commandes texte du pilote | doc Wi-Fi | — |
| Moteurs PTZ | UART `/dev/ttySBK0` sinon `/dev/ttySAK1` | §2 | `0x55d78` |
| Console | UART `/dev/ttySAK0`, 115200 bauds | — | `inittab` |

## 2. Les ports série : `ttySAK1` / `ttySBK0`

- **[lu]** `sub_55d78` (`0x55d78`) écrit dans le tampon fourni :
  - `/dev/ttySBK0` si `access()` réussit (`sub_3c8f6c`) ;
  - sinon `/dev/ttySAK1`.

  C'est l'entrée `+0x40` de la table de fonctions PTZ `0x50f1fc`, qui contient aussi `AK_PTZ_TurnToPos` et « ptz turn cmd not found ».
- **[lu]** Ce port n'est lu qu'à l'initialisation PTZ (`0x5379c`). Celle-ci ne s'exécute que si `$.Product.Capability.PTZ` est vrai et que le type de moteur, lu par l'entrée HAL `0x1007`, vaut 0x1002-0x1003 ou 0x1006-0x1009 (`0x53688`, `0x537d0`).
- **[lu]** `PTZ_Uart_Init` (`0x54bec`) ouvre le port avec `open(O_RDWR|O_NOCTTY|O_NONBLOCK)` (flags `0x902`, `0x54e4c`). En cas d'échec, il journalise « open ptz uart failed! ».
- **[lu]** Les paramètres sont appliqués par `sub_54ebc` (`0x54ebc`) : `tcgetattr` → `cfmakeraw` → vitesse, bits, parité, arrêt → `tcflush(TCIOFLUSH)` → `tcsetattr(TCSANOW)`.
  - Table des vitesses à `0x40b5f0` : 110 à 115200 bauds.
  - Bits : 8 si l'argument vaut 8, sinon 7.
  - Parité : caractère `e`, `o`, `n` ou `s`.
  - Bits d'arrêt : 1, sinon 2.
  - `CLOCAL|CREAD` sont forcés. `VTIME = 10`, `VMIN = 0`.
- **Valeurs effectives : inconnues.** Elles viennent d'une structure de rappels fournie par le pilote moteur (`data_51817c`, `0x540bc`).
- **[déduit]** Ce port ne porte ni la veille, ni le PIR, ni la batterie : aucun message LPCM n'y passe, et le seul `tcsetattr` du binaire est celui-ci.
- Le seul autre usage d'un UART côté batterie est la commande LPCM `TOGGLE_SLAVE_DEV_UART` (0x28). Aucun appel n'est trouvé, et son effet côté puce est **inconnu**.

## 3. Transport (renvoi)

- **Envoi** : ioctl `0x89F2` sur une socket `AF_INET/SOCK_DGRAM`, `ifr_name = "wlan0"`, `ifr_data → {char *buf; u32 used; u32 total = 0x400}`. Le contenu de `buf` est `"21\0" "cmd_trans_data" "000266" "01" LL <longueur décimale> <trame DEVMSG> "\0"`. Les détails sont dans le doc Wi-Fi §1.1 et §1.3.
  - **[lu]** Sémaphore de 5 s autour de chaque envoi (`0x22ac30`).
  - **[lu]** Au-delà de 30 envois espacés de moins de 200 ms, pause de 200 ms (`0x22aa90`).
- **Réception** : `SIGIO` sur `/dev/aic_cdev`, puis `read` de 0x410 octets, puis `write` de 4 octets nuls pour acquitter. Les données utiles sont au type 7, sous-type 0 (doc Wi-Fi §1.2).
- **Exemple d'ioctl complet pour un HEARTBEAT** (51 octets, calculé ci-dessous) : `"21\0cmd_trans_data000266010221"`, puis la trame de 21 octets, puis `\0`.

## 4. Trame DEVMSG (rappel) et exemples calculés

Le format complet est dans le doc Wi-Fi §1.3. **[lu]** Points utiles pour l'implémentation :

- **En-tête de 16 octets, petit-boutiste** :

  | Offset | Contenu |
  |---|---|
  | 0-3 | `23 FA 89 E4` |
  | 4 | 1 (non vérifié en réception) |
  | 5 | indice du fragment |
  | 6 | nombre de fragments |
  | 7 | canal (1 = LPCM) |
  | 8-9 | longueur totale |
  | 10-11 | longueur du fragment |
  | 12-15 | CRC-32 |

- **CRC-32** : polynôme IEEE réfléchi, table à `0x43ab60` (`00000000 77073096…`), init `0xFFFFFFFF`, complément final ; c'est le `zlib.crc32` standard. Il porte sur les 16 octets d'en-tête (champ CRC à 0) plus la charge du fragment. Il est stocké en u32 petit-boutiste (`0x1265b0`). En réception, un CRC faux, un magique faux, une longueur incohérente ou un fragment perdu font rejeter la trame (`0x126a38`).
- **Taille** : trame maximale 0x64 = 100 octets, soit 84 octets de charge par fragment (`0x225638`). Au-delà, la trame est fragmentée (champs 5, 6, 8) et réassemblée par `NK_DEVMSG_Recv`.
- **Canal 0** (contrôle, `DEVMSG_Parse` `0x1267f4`) :
  - une charge `u16 = 0` est renvoyée avec la valeur 1 (sonde d'ordre des octets) ;
  - une charge `u16 = 4` déclenche un test de débit : N trames remplies de `0xAA`, N = u32 à l'offset 4 de la charge. Pendant ce test, les envois des autres canaux sont ignorés (« test mode, skip send »).
  - **[déduit]** Sert au banc de test.

Exemples calculés avec `zlib.crc32` sur la structure ci-dessus. Les octets viennent du code ; le calcul est fait ici.

| Message | Charge LPCM | CRC | Trame complète |
|---|---|---|---|
| HEARTBEAT, ACK demandé | `02 00 00 00 01` | `9A43E8BA` | `23 FA 89 E4 01 00 01 01 05 00 05 00 BA E8 43 9A 02 00 00 00 01` |
| STDB, ACK demandé | `00 00 00 00 01` | `E083BBDA` | `23 FA 89 E4 01 00 01 01 05 00 05 00 DA BB 83 E0 00 00 00 00 01` |
| ACK attendu pour STDB | `00 80 00 00 00` | `7ADD3D77` | `23 FA 89 E4 01 00 01 01 05 00 05 00 77 3D DD 7A 00 80 00 00 00` |
| GET_WAKUP_RESON (requête) | `01 00 00 00 00` | `AAE4A2FC` | `23 FA 89 E4 01 00 01 01 05 00 05 00 FC A2 E4 AA 01 00 00 00 00` |
| SET_P2P_STATUS = 1 | `24 00 01 00 00 01` | `F5868145` | `23 FA 89 E4 01 00 01 01 06 00 06 00 45 81 86 F5 24 00 01 00 00 01` |
| SET_WAKUP_TIME {5 : 60, 300, 600, 1800, 3600} | `1B 00 0B 00 00 05 3C 00 2C 01 58 02 08 07 10 0E` | `CD94590C` | `23 FA 89 E4 01 00 01 01 10 00 10 00 0C 59 94 CD` + charge |

Les octets 4 (=1) et 7 (canal) apparaissent ici tous les deux à `01` : ce sont deux champs distincts.

## 5. Couche LPCM (canal 1)

### 5.1 Format **[lu]**

`NK_DEVMSG_LPCM_SendMsg` (`0x125540`) et `NK_DEVMSG_LPCM_Parse` (`0x125938`) :

| Offset | Taille | Contenu |
|---|---|---|
| 0 | 2 | code commande, u16 LE ; bit 15 = 1 pour un ACK |
| 2 | 2 | longueur de la charge, u16 LE |
| 4 | 1 | 1 = le destinataire doit acquitter |
| 5 | n | charge |

- Il n'y a ni terminaison ni somme propre : l'intégrité vient du CRC DEVMSG.
- Les codes valides vont de 0x00 à 0x71. La table des noms est à `0x50c618` ; 0x72 = `BUTT`.
- `Parse` ne journalise pas le code 2 (HEARTBEAT) et rejette les longueurs ≤ 4.

### 5.2 ACK, réponses, délais, réémissions **[lu]**

- **Envoi avec ACK** `SendMsg(cmd, buf, len, needAck=1, timeout, retries)` :
  - une attente est inscrite sous la clé `cmd|0x8000` (`0x125718`) ;
  - le message part, puis une scrutation toutes les 10 ms (`usleep(10000)`, `0x1254e8`) jusqu'à `timeout` ms ;
  - en cas d'échec, `retries` réémissions, soit `retries + 1` essais (`0x125694`) ;
  - valeurs presque partout : **1000 ms, 2 réémissions, donc 3 essais**.
- **ACK** : quand un message reçu a l'octet 4 ≠ 0, le récepteur renvoie 5 octets : `cmd|0x8000, 00 00, 00` (`0x125aa4`). L'ACK ne porte aucune charge.
- **Requête / réponse** `NK_DEVMSG_LPCM_SendReq` (`0x125788`) :
  - une attente est inscrite sous la clé **`cmd`** (sans bit 15) ;
  - le message `cmd` part sans charge et sans ACK demandé ;
  - la réponse est un message de **même code** dont la charge est copiée dans le tampon de réponse ;
  - essais : `retries + 1`, délai par essai donné par l'appelant.
- **TEST_REQ** : un message `TEST_REQ` (0x29) reçu reçoit automatiquement `TEST_RES` (0x2a) avec la même charge, sans ACK (`0x125aec`).
- Tout message reçu, réponse comprise, est aussi passé au gestionnaire `FN_DEVMSG_LPCM_MsgParse` (`sub_111cb0`, `0x111cb0`), qui le transforme en événement `NK_EVENT_*` (table des noms `0x50f124`).

### 5.3 Table des commandes

Le sens indiqué est celui observé dans le code :

- **S→M** : le SoC envoie ;
- **M→S** : le MCU envoie (traité dans `0x111cb0`) ;
- **req** : `SendReq`, réponse de même code.

« ACK » = needAck=1, 1000 ms, 3 essais, sauf mention.

| Code | Nom | Sens | Charge (lu, sauf mention) | Adresse |
|---|---|---|---|---|
| 0x00 | STDB | S→M, ACK | aucune. **Demande de mise en veille** | `0x1108e0` |
| 0x01 | GET_WAKUP_RESON | req, 1000 ms ×3 | réponse 1 octet = cause du réveil (§6). Valeur par défaut si pas de réponse : 0x1b | `0x117814` |
| 0x02 | HEARTBEAT | S→M, ACK | aucune | `0x111c04`, `0x11ab50` |
| 0x03 | FACTORYRST | M→S | → `NK_EVENT_FACTORYRST`, puis `NK_LPCM_ResetSystem(0)` | `0x111ed4`, `0x129a74` |
| 0x04 | KEY | M→S | charge transmise à `NK_EVENT_KEY` mais ignorée par le gestionnaire (prolonge l'éveil de 10 s). Contenu **inconnu** | `0x111ee0`, `0x129b64` |
| 0x05 | PIR | M→S | aucune charge utilisée → `NK_EVENT_PIR` → alarme | `0x111ef4`, `0x127408` |
| 0x06 / 0x07 | ADD / DELET_LED_EVENT | S→M, ACK | 1 octet = indice d'événement LED (0..25, défini dans la configuration §9) | `0x116470`, `0x1164a4` |
| 0x08 | GET_POWER_INF | req, 1000 ms ×3 | réponse 6 octets `NK_LPCM_POWER_INF_S` (ci-dessous) | `0x117470` |
| 0x09 | POWER_INF | M→S | 6 octets, même structure → `NK_EVENT_POWER_INFO` | `0x111f0c`, `0x127798` |
| 0x0a | SET_PIR_SENS | S→M, ACK | u16 = seuil (table niveau → seuil §9) | `0x1164d8` |
| 0x0b | GET_PIR_SENS | req | u16 | `0x116508` |
| 0x0c / 0x0d | DISABLE_PIR / ENABLE_PIR | S→M, ACK | aucune | `0x1172e0`, `0x117304` |
| 0x0e | GET_PIR_EN_STA | req | 1 octet | `0x117390` |
| 0x0f / 0x10 | GET / SET_PIR_PARAM | req / S→M sans ACK | longueur variable ; structure **inconnue** (seulement en commande de débogage `LPCM_TEST_SysCfg`) | `0x1173d8`, `0x117408`, `0xec628` |
| 0x11 | SET_SYS_CFG | S→M, ACK, **3000 ms** ×3 | 0x56c octets (§9) | `0x112b40` |
| 0x12 | GET_SYS_CFG | req, 3000 ms ×2 **et** M→S | requête : 0x56c octets (débogage seulement). Reçu du MCU : `NK_EVENT_GET_SYS_CFG` → le SoC renvoie sa configuration (`_s_evthandle_setSysCfgToMcu` `0x1279b0`) | `0x112a90`, `0x111f38` |
| 0x13 | SYS_RESET | S→M, ACK | aucune. **Redémarrage du SoC par le MCU** | `0x2d0b4` |
| 0x14 | PRINTF | M→S | texte, affiché `LPCMPRINTF:%s` | `0x111f48` |
| 0x15 / 0x16 | START / STOP_HEARTBEAT | S→M, ACK (2 essais pour START) | aucune ; appelant non localisé | `0x1122b8`, `0x112294` |
| 0x17 | POWER_OFF | M→S **et** S→M, ACK | aucune. Le MCU demande l'arrêt ; le SoC répond par 0x17 après préparation (§8.3) | `0x111f5c`, `0x129b24` |
| 0x18 / 0x19 | ALALIVE_ENABLE / DISABLE | S→M, ACK | aucune. Mode « toujours connecté » | `0x1288b4`, `0x110aa8`, `0x11e030` |
| 0x1a | LOW_BAT_ALA | M→S | 1 octet (sens **inconnu**). Le SoC répond `LOW_BAT_ALA_ACK` 0x37 sans ACK | `0x111f6c`, `0x127b84` |
| 0x1b | SET_WAKUP_TIME | S→M, sans ACK | `u8 n, n × u16 secondes` | `0x1110b8`, `0x1118bc` |
| 0x1c / 0x1d | SET / GET_STDB_REASON | S→M ACK / req | 1 octet ; valeurs **inconnues** ; appelant non localisé | `0x1174ac`, `0x1174e4` |
| 0x1e / 0x1f | ENABLE / DISABLE_PIR_TEMPORARY | S→M, ACK | aucune | `0x117360`, `0x11733c` |
| 0x20 | TOGGLE_EXCEPTION_CHECK | S→M, ACK | 1 octet : 0 en mode de travail 1 ou 3, 1 en mode 2 (`0x10fea4`) | `0x1176d0` |
| 0x21 | RMT_CONNECTION | M→S, puis S→M sans ACK | aucune. Connexion distante ; le SoC répond 0x21 et reste éveillé 10 s de plus | `0x111f80`, `0x129a1c` |
| 0x22 / 0x2f | START / EXIT_UPGRADE | S→M, ACK | aucune | `0x117704`, `0x117738` |
| 0x23 | IS_BATMETER_NORMAL | req | 1 octet booléen | `0x117768` |
| 0x24 | SET_P2P_STATUS | S→M, sans ACK | 1 octet : 1 si P2P en ligne | `0x110678` |
| 0x26 | GET_DBG_INFO | req | 44 octets (ci-dessous) | `0x11221c` |
| 0x27 | DBG_CMD | S→M, sans ACK | 1 octet ; vaut 0 lors d'un « faux réveil » PIR | `0x1121e8`, `0x111918`, `0x111224` |
| 0x29 / 0x2a | TEST_REQ / TEST_RES | M→S / S→M | écho de la charge | `0x125aec` |
| 0x2b | SET_PIR_PULSE_CNT | S→M, ACK | 1 octet | `0x11743c` |
| 0x2c | SET_PRD_TYPE | S→M, ACK | 1 octet, 0 à 2 | `0x1179f8` |
| 0x2d | DV_SW | M→S | → `NK_EVENT_DV_SWITCH` ; aucun gestionnaire trouvé | `0x111f94` |
| 0x2e | FORCE_DEL_ALL_CFG | M→S | → `NK_LPCM_ResetSystem(1)` | `0x111fa8`, `0x1299f0` |
| 0x30 / 0x31 | SET / GET_COOL_OFF_TIME | S→M ACK / req | s16 / u16 | `0x117a80`, `0x117ab8` |
| 0x32 / 0x33 | TOGGLE / GET_COOL_OFF_TIME_EN_STA | S→M ACK / req | 1 octet | `0x117b04`, `0x117b3c` |
| 0x34 | GET_SYS_CFG_VER | req, **500 ms ×2** | 1 octet : 1 = V1, 2 = V2 | `0x112a18` |
| 0x36 | LIB_VER | M→S | texte de 23 octets au plus, journalisé | `0x111fb8` |
| 0x37 | LOW_BAT_ALA_ACK | S→M | aucune | `0x127b84` |
| 0x38 | SET_SYS_CFG_RSLT | M→S | 1 octet (valeurs **inconnues**) → `NK_EVENT_SET_LPCM_SYS_CFG_RSLT` | `0x112010` |
| 0x39 | GET_BATTERY_STA | req | 1 octet ; s'il vaut 0, le SoC passe sa capacité « powerBat » à 1 (sens **inconnu**) | `0x117580` |
| 0x3a / 0x3b, 0x3f / 0x40 | SET / GET PTZ_POSITION, PTZ_TRACE_CNT | S→M ACK / req | 2 × s32 (horizontal, vertical) | `0x117ccc`… |
| 0x3d / 0x3e | SET / GET_REC_CHARGING_TIME_STA | S→M ACK / req | 1 octet | `0x117dd4`, `0x117d88` |
| 0x41 | PLAY_POWER_OFF_SOUND | M→S | aucune ; le SoC joue les sons 0x122 puis 0x121 | `0x112048` |
| 0x42 | SET_MICRO_POWER_ENABLE | S→M, ACK | 1 octet (1 = entrée en micro-veille) | `0x110878`, `0xeff54` |
| 0x44 | H2D_SET_SOFTPROBE_PARAM | S→M, ACK | 16 octets {u32 en, u32 iUploadPeriod, …} | `0x118050` |
| 0x46 / 0x47 | GET_SYS_CFG_V2 / _LEN | req, 2000 / 1000 ms | texte JSON / u32 longueur | `0x115ea0`, `0x115e48` |
| 0x52 | SET_TIMEZONE_STA | S→M, ACK | u32 | `0x118164` |
| 0x60-0x64 | SET_SYS_CFG_V2_PART1..5 | S→M, ACK, 2000 ms ×3 | texte JSON (§9) | `0x115f5c`…`0x11610c` |
| 0x65 | SOC_RESET_OPERATIRON | S→M, ACK | u32 | `0x11819c` |
| 0x66 | SET_TIME | S→M, sans ACK | 16 octets `{u8 1, u32 secondes ≥ 300, 0…}` = réveil de maintenance (`NK_SYSTEM_StartTimeWakup`) ; 1 octet 0 = annulation | `0x2de28`, `0x2de68` |
| 0x68 / 0x69 / 0x6a | SET / GET_VDT_RST(_SIZE) | S→M ACK / req | 0xf0 octets de données de détection vidéo, u32 taille | `0x1180a0`… |
| 0x6b / 0x6c | FULL_BAT_ALA / _ACK | M→S / S→M | aucune | `0x112094`, `0x127c94` |
| 0x6e / 0x6f | GET_APNLIST / NOTIFY_SOC_READYFOR_REBOOTS | M→S | → événements 0x2e / 0x2f (4G) | `0x1120a8`, `0x1120bc` |
| 0x70 | WAKEUP_4G | S→M, ACK, 2 essais | aucune | `0x1181c0` |
| 0x71 | TRI_AP | M→S | sans appairage : réglage 9 = 0x403 | `0x111e94` |

Codes nommés dans la table mais **sans aucun envoi ni traitement trouvé** dans `app.out` :

- 0x25, 0x28, 0x35, 0x43, 0x45 ;
- 0x48-0x51, dont 0x4c/0x4d `SET/GET_DELAYED_WAKEUP_SEC` ;
- 0x53-0x5f (second PIR « PIR1 ») ;
- 0x67, 0x6d.

**`NK_LPCM_POWER_INF_S`** (6 octets) **[lu]**, journal « cap=%d, usbOnline=%d, chasta=%d, volt=%d » (`0x127834`) :

| Octet | Champ |
|---|---|
| 0 | `usbOnline` |
| 1 | **inconnu** (non lu) |
| 2 | `chasta` (état de charge, valeurs **inconnues**) |
| 3 | `cap` (pourcentage **[déduit]**) |
| 4-5 | `volt`, u16 LE (mV **[déduit]**, cohérent avec la courbe `battAttr` 3350..4000, §9) |

- Si `cap` ≤ `batDesperateLowLevel` : réglage 0x40 = 1 et mise en veille forcée.
- Si `cap` ≤ 3 : « Force Sleep: Power To Low » (`0x11017c`).

**`GET_DBG_INFO`** (44 octets) **[lu]** (`0xc7f24`, ordre des arguments du `printf`) :

| Offset | Champ | Statut |
|---|---|---|
| +0 | u64 `mcuRunT` | lu |
| +8 | u64 `socRunT` | **[déduit]**, passé en registres |
| +0x10 | u64 `iRRunT` | lu |
| +0x18 | u64 `wLRunT` | lu |
| +0x20 | u32 `pirWkUpCnt` | lu |
| +0x24 | u32 `pirFalseWkUpCnt` | lu |
| +0x28 | u32 `mcuRstCnt` | lu |

Unités **inconnues**.

## 6. Causes de réveil (`GET_WAKUP_RESON`)

**[lu]** Table `0x50c538`, lue par `sub_112228`. Au-delà de 0x1b, la valeur s'affiche « Unknow ».

| Code | Nom | Code | Nom |
|---|---|---|---|
| 0 | Pir | 14 | ForceDelAllCfg |
| 1 | Key | 15 | NoAliveParam |
| 2 | ExtPowerIn | 16 | PowerUp |
| 3 | Rmt (réseau / cloud) | 17 | UpgradeRst |
| 4 | PowerOn | 18 | ExtPowerOut |
| 5 | PowerOff | 19 | LowBatRecover |
| 6 | ExceptRst | 20 | EnterLowpow |
| 7 | FactReset | 21 | BatFull |
| 8 | AliveBatRecover | 22 | PlayPowerOfSound |
| 9 | LowBatAlarm | 23 | Trigger_DoorBell |
| 10 | Rtc (minuterie) | 24 | Tamper_Alarm |
| 11 | NetExcept | 25 | Softprobe |
| 12 | DvSw | 26 | Time |
| 13 | EnterFt | 27 | WakupReasonEnd (valeur par défaut) |

**[lu]** Traitement au réveil (`batipc_proc`, `0x10fc70`), selon la cause (réglage 0x3b) :

| Cause | Traitement |
|---|---|
| 4 / 16 | `GET_POWER_INF`, puis son « batterie faible » si `cap < batAlarmLevel` |
| 7 | `ResetSystem(0)` |
| 14 | `ResetSystem(1)` |
| 8 | `ALALIVE_DISABLE` si `WorkMode.Mode` vaut 2 ou 3 |
| 9 | événement `LOWBAT_ALARM` |
| 21 | événement `FULLBAT_ALARM` |
| 10 | horodatage du réveil (réglage 0x3f) |
| 0 | événement PIR, après vérification |
| 0 ou 3 | compteurs `PirWakeupCnt` / `RmtWakeupCnt` à l'extinction |

## 7. Séquence de démarrage **[lu]**

1. `main` (`0x18d90`) appelle `NK_DEVMSG_COM_Init` (`0x125088`), qui :
   1. remplit la table de fonctions LPCM avec les `NK_LOS2UWLAN_*` ;
   2. appelle `NK_LOS2UWLAN_Init` (`0x22530c`, version « v1.31 20250821 ») :
      - installe le gestionnaire `SIGIO` et lance le fil de lecture ;
      - attend `/sys/class/net/wlan0` : jusqu'à 150 × 20 ms = 3 s ;
      - initialise DEVMSG (trame de 100 octets) et le mode station (`sub_2258f4(1,…)`) ;
   3. enregistre le gestionnaire LPCM `sub_111cb0` (`0x117798`).

   Le chargement de `aic8800m40b_netdrv.ko` n'est pas fait par `rcS`. L'appel `insmod` n'est pas localisé (**inconnu**).
2. `NK_BATIPC_Init` (`0x10f46c`, appelé depuis `0x2e2ac`) :
   1. délais : 10 min d'éveil au plus (`0x927c0` ms), seconde valeur 3 min (`0x2bf20`) ;
   2. mode de travail ; `TOGGLE_EXCEPTION_CHECK(0)` en mode 1 ;
   3. `__batipc_SetPairInfo` (canal 2) ;
   4. `NK_LPCM_PowerOnInit` (`0x1177ec`) :
      - `GET_WAKUP_RESON` (0x01, 1000 ms ×3) → réglage 0x3b, journal « WakupReason = %s » ;
      - `GET_SYS_CFG_VER` (0x34, 500 ms ×2) ; si la version diffère du réglage 0x4f, événement `GET_SYS_CFG` → envoi de la configuration (§9) ;
   5. lance le fil `batipc_proc`.
3. `batipc_proc` (`0x10fc70`) :
   1. `ADD_LED_EVENT(0x15)` si `$.System.LedEnable` ;
   2. traitement de la cause du réveil (§6) ;
   3. `__batipc_McuVersion` : `GetVersion` sur le canal 2, puis `$.Stat.DeviceInfo.DevMcuVer` ;
   4. lancement du fil `HEARTBEAT_LPCM` (`0x1122c0`).
4. `HEARTBEAT_LPCM` (`0x111b3c`) envoie `HEARTBEAT` (0x02, ACK 1000 ms ×3) toutes les **3 s** (30 × 100 ms). Après **plus de 9 échecs consécutifs**, il appelle `NK_SYSTEM_Reboot(0x11)`.
5. Au cours de l'éveil :
   - `ADD/DELET_LED_EVENT` selon l'état réseau ;
   - `TOGGLE_EXCEPTION_CHECK` quand le mode change ;
   - réponses aux événements M→S (§5.3) ;
   - à l'appairage : `ALALIVE_ENABLE` (`0x1288b4`) et envoi de la configuration.

## 8. Extinction, arrêt, redémarrage

### 8.1 Mise en veille normale (`__batipc_Standby` / `__batipc_Sleep`)

La séquence complète, côté réseau, est dans le doc Wi-Fi §2.1. Côté LPCM, dans l'ordre **[lu]** :

1. État 2, « standby start! » (`0x11047c`) :
   - armement de `TICKER_STANDBY_TIMEOUT` (0x28 ; unité probable : seconde **[déduit]**) ; à l'échéance, `NK_SYSTEM_Reboot(0x14)` ;
   - si aucun événement valide n'a eu lieu (réglage 0x3c = 0) : `DBG_CMD` (0x27) = 0, sans ACK.
2. Arrêt des services ; attente des événements, au plus environ 30 s (`0x1109e4`).
3. `SET_VDT_RST` (0x68, 0xf0 octets, ACK) si des données de détection vidéo existent.
4. `SET_P2P_STATUS` (0x24, 1 octet, sans ACK).
5. Selon le réglage 0x23 :
   - **0xe01** : `SET_WAKUP_TIME` (0x1b, sans ACK) avec `{1, 14400}` si P2P en ligne, sinon `{5, 60, 300, 600, 1800, 3600}` ;
   - **sinon** : motifs de réveil réseau sur le canal 2.

   Puis `ifconfig wlan0 down`, état 5.
6. « Standby send... » (`0x1108bc`) :
   1. `STDB` (0x00, ACK, 1000 ms ×3) ;
   2. `NK_LOS2UWLAN_Sleep` (ne fait rien) ;
   3. `sleep(10)` ;
   4. `NK_SYSTEM_Reboot(0x15)` (§8.4).

   **[déduit]** Le MCU coupe l'alimentation du SoC pendant ces 10 s ; le redémarrage n'est qu'un secours. Délai réel de coupure : **inconnu**.

**Micro-veille** (état 1, « enter micro sleep », `0x110820`) :

1. `DELET_LED_EVENT(0x15)` ;
2. `SET_MICRO_POWER_ENABLE` (0x42) = 1, ACK ;
3. état 3.

### 8.2 Conditions d'entrée en veille **[lu]**

Le fil quitte l'état « éveillé » (état 0) dans les cas suivants :

- batterie ≤ 3 % : « Force Sleep » (`0x11017c`) ;
- événement de veille forcée (réglage 0x44) ;
- batterie sous `batDesperateLowLevel` ;
- faux réveil PIR (« BatIpc False awaken ») ;
- plus de 10 min d'éveil (« 10Min Time Out ») ;
- plus rien ne retient l'éveil : vidéo en direct, lecture, appairage, NTP, maintenance… (`__batipc_NotHoldCheckL1`, `0x10ff98`…`0x110304`).

### 8.3 Arrêt demandé par le MCU (`POWER_OFF` 0x17 reçu) **[lu]**

`_s_evthandle_eventPoweroff`, `0x129a8c` :

1. statut système STOP ;
2. son 0x122 ;
3. attente de la fin de lecture audio, 5 s au plus ;
4. `ifconfig wlan0 down` ;
5. `POWER_OFF` (0x17) envoyé au MCU, ACK ;
6. `NK_LOS2UWLAN_Sleep` ;
7. `sleep(3)`.

### 8.4 Redémarrage (`NK_SYSTEM_Reboot`, `0x2cfd8`) **[lu]**

1. Journal « System reboot %d! », enregistrement de la raison, `RebootCnt`, fermeture de la carte SD.
2. `SYS_RESET` (0x13, ACK, 1000 ms ×3).
3. En cas d'échec : « Send reset cmd failed, excute hardware reset », `usleep(500 ms)`, puis la sortie HAL `0x1006` passe à 1 pendant 1 s (`0x2cfa0`). **[déduit]** C'est une ligne de reset vers la puce ou l'alimentation.
4. `sleep(10)`, puis `reboot(RB_AUTOBOOT)`.

Pendant une mise à jour (réglage 0x11 = 0x901), seules les raisons 2, 8 et 15 sont honorées (masque 0x8104).

### 8.5 « System halt! » **[lu]**

`BASE_SetParam`, cas `0xa0f605` (`0x2d830`) : `sync()`, `sleep(1)`, `reboot(LINUX_REBOOT_CMD_POWER_OFF = 0x4321fedc)`. Ce chemin n'envoie rien au MCU, et le flux de veille ne l'utilise pas.

## 9. `/etc/jffs2/mcu_oem.json` et configuration envoyée au MCU

**[lu]**

- **Rôle** : forme persistante, en JSON, de la structure `EN_CFG_CMD_SYS_MCUOEMCFG`. Cette structure fait 0x2039 octets (identifiant 0xa0f01a) et contient ce que le MCU applique pendant la veille : courbe batterie, seuils, PIR, planning PIR, LED, touches, fuseau.
- **Fonctions** :
  - lecture `CFG_ReadMcuOem` (`0x23200`) ;
  - analyse `CFG_PareJsonMcuOem` (`0x212c0`) ;
  - écriture `CFG_SaveMcuOem` (`0x232b8`) ;
  - valeurs par défaut `0x23364` → `0x1123ac`.
- **Fichier absent** : s'il manque au démarrage (`0x1c5ec`), il est recréé avec les valeurs par défaut et la version de configuration passe à 2. Il est absent du rootfs extrait (`etc/jffs2/`).
- **Racine JSON** : `"PeripheralPara"`. La présence de l'objet `KeyLedCustom` met la version à 2 (V2), sinon 1.

| Offset | Clé JSON | Type | Défaut |
|---|---|---|---|
| 0x000 | — | `"AFLG\0"` | — |
| 0x005 | `battAttr` | 101 × u16 (mV → % **[déduit]**) | 3350..4000 |
| 0x0cf | `LedCtrlDtArr` | LED V1 | — |
| 0x4df | `KeyCustomArr` | touches V1 | — |
| 0x510 / 0x511 | `avaliableKeyNb` / `avaliableLedNb` | u8 | 2 / 2 |
| 0x512 | `pirType` | u8 | 1 |
| 0x513 | `brand` | u8 | 0 |
| 0x514 | `pirSens` | u16 | 950 |
| 0x516 | `pirEnabled` | u8 | 0 |
| 0x517 | `pirPulseCnt` | u8 | 2 |
| 0x518 / 0x519 / 0x51a | `batAlarmLevel` / `batLowLevel` / `batDesperateLowLevel` | u8 | 20 / 5 / 3 |
| 0x51b / 0x51c / 0x51d | `aLongAliveCapLth` / `aLongAliveCapHth` / `aLongAliveEnabled` | u8 | 50 / 80 / 0 |
| 0x51e | `prdType` | u8 | 3 |
| 0x51f | `coolOffTime` | s16 | 0 |
| 0x527 / 0x528 | `bSpBle` / `cdT` | u8 | 0 / 0 |
| 0x568 | (somme de contrôle) | u32 | — |
| 0x56c… | `KeyLedCustom.ledCustom` / `KeyCustom` | LED et touches V2 | — |
| 0x2000 | `isTpAlaEn` | u8 | 0 |
| 0x2001 | `pirDetectSch[4]` | {u32 beginTime, u32 endTime, u32 weekday} | 0, 86399, 0x7f |
| 0x2031 | `timeZone` | s32 | 800 |
| 0x2035 / 0x2037 / 0x2038 | `pir1Sens` / `pir1Enabled` / `pir1PulseCnt` | — | — |

- La somme à 0x568 est la somme des mots u32 de 0x000 à 0x567, recalculée en V1 (`0x112abc`).
- Les octets 0x529-0x567 ne sont lus ni écrits nulle part (**inconnu**).
- **Réglages fusionnés juste avant l'envoi** (`0x1279b0`), si l'appareil est appairé :

  | Réglage | Destination |
  |---|---|
  | `$.SmartDetect.Pir.Enabled` | `pirEnabled` |
  | `$.SmartDetect.Pir.DetectLevel` (0..4) | `pirSens` via `sub_116514` |
  | `$.System.WorkMode.SleepDuration` | `coolOffTime`, 0x51f |

  - Table de `sub_116514` pour pirType 1 : niveaux 0..4 → 922, 930, 942, 950, 961. Plus le niveau est élevé, plus le seuil est élevé.
  - **[déduit]** `coolOffTime` est le délai d'insensibilité après un réveil.
- **Envoi V1** : `SET_SYS_CFG` (0x11) avec les octets 0x000-0x56b.
- **Envoi V2** : cinq messages de texte JSON compact, `PART1` (0x60) à `PART5` (0x64) ; la taille de chaque part est variable.

  | Part | Contenu |
  |---|---|
  | 1 | `{"batAttr":[…]}` |
  | 2 | `{"keyCs":…}` |
  | 3 | `{"ledCs":…}` |
  | 4 | clés courtes : `pS`, `pE`, `pPc`, `batAlarmL`, `cfT`, `timeZone`… |
  | 5 | `{"pirDetectSch":[…]}` |

- **Déclencheurs de l'envoi** :
  - le MCU envoie `GET_SYS_CFG` ;
  - version différente au démarrage ;
  - appairage ;
  - `BATIPC_CfgCustom`, avec jusqu'à 3 tentatives V2 (« Trying to resend mcu cfg »), puis V1.

  Le MCU répond par `SET_SYS_CFG_RSLT` (0x38).
- **Absents de cette configuration** : `lowPowerMode` / `ultraLowPowerMode` (seulement `$.System.WorkMode.Mode` = 2 / 3, côté SoC), `WakeupFilter` (capacités produit), `DelayedWakeUp` (aucun lien vers le MCU trouvé).

## 10. Inconnues et captures à faire sur la caméra

| Inconnue | Capture proposée |
|---|---|
| Contenu des messages `KEY` (0x04) et `PIR` (0x05), octet 1 et valeurs de `chasta` dans `POWER_INF`, octet de `LOW_BAT_ALA`, valeurs de `SET_SYS_CFG_RSLT` | Démarrer avec `/etc/jffs2/no_start_app` (prévu par `rcS`), charger le pilote, lancer un petit lecteur `/dev/aic_cdev` (SIGIO, lecture 0x410, écriture de 4 octets nuls) qui affiche les trames type 7 sous-type 0, puis appuyer sur le bouton, passer devant le PIR, brancher et débrancher l'USB |
| Paramètres d'`insmod` du pilote et point de chargement | `cat /proc/modules` et `cat /sys/module/aic8800m40b_netdrv/parameters/*` sur le firmware d'origine en marche |
| Délai réel entre l'ACK de `STDB` et la coupure du SoC ; comportement du MCU sans `HEARTBEAT` (coupe-t-il le SoC ?) | Console `ttySAK0` à 115200 bauds pendant une mise en veille ; essai avec notre démon sans battement de cœur, chronométré |
| Signification de l'octet d'en-tête DEVMSG n° 4 (toujours 1) et de la TLV `00 02 "66"` | Valeurs fixes à reproduire telles quelles ; seule une analyse du firmware de la puce les expliquerait |
| Sémantique exacte de `SET_WAKUP_TIME` (liste d'intervalles successifs **[déduit]**), `SET_TIME` octet 0, `SET/GET_STDB_REASON`, `GET/SET_PIR_PARAM`, `TOGGLE_SLAVE_DEV_UART` | Journaux `[M40BLOG]` et `LPCMPRINTF` affichés par `app.out` sur la console ; réveils chronométrés après un `SET_WAKUP_TIME` de test |
| Existence d'un autre MCU derrière la puce (PIR, charge) | Inspection de la carte : à quoi sont reliés la sortie du PIR, le chargeur solaire et l'interrupteur d'alimentation du SoC (broches de l'AIC8800M40B ou autre circuit) |
| Paramètres série du PTZ | Seulement si la KM01 a des moteurs : `stty -F /dev/ttySBK0` (ou `ttySAK1`) pendant que `app.out` tourne |
| Contenu réel de `mcu_oem.json` | `cat /etc/jffs2/mcu_oem.json` sur la caméra |
| Unités de `GET_DBG_INFO`, de `TICKER_STANDBY_TIMEOUT`, valeur de HZ (délai de confirmation du pilote : 300 jiffies) | `GET_DBG_INFO` lu deux fois à intervalle connu ; `zcat /proc/config.gz \| grep HZ` |

## Minuteries de réveil : essais du 11/12/2026 (ROM v0.8.1, sans cloud)

- Avant `STDB`, la puce **quitte le Wi-Fi** : DHCPRELEASE puis AP-STA-DISCONNECTED côté routeur, réassociation seulement au réveil. Sans session cloud (P2P hors ligne), plus rien n'arrive à la caméra par le réseau pendant la veille.
- `SET_WAKUP_TIME` 0x1b `{1, 300}` + `SET_TIME` 0x66 `{1, u32 300}` : aucun réveil en 13 min (réveil final par le PIR).
- `SET_WAKUP_TIME` `{5, 60, 300, 600, 1800, 3600}` (liste exacte d'`app.out` hors ligne) : aucun réveil en 12 min.
- `app.out` n'envoie `SET_TIME` que depuis sa commande de débogage `MaintanceTime` (`NK_CMDLINE_todo`, `0xefb94`), jamais en fonctionnement normal.
- Conclusion : sans cloud, seuls le PIR (et le bouton) rallument le SoC. `kmpower` n'envoie plus `SET_TIME`.

## Appairage et maintien du Wi-Fi en veille : essais du 11/12/2026

- La puce ne garde le Wi-Fi pendant la veille que si elle se croit appairée : PT `SetPairInfo` 0x11, 2 octets `{isPaired, type}`. `app.out` y met `$.System.IsPairingSuccess` (faux sur la KM01, jamais appairée) et le type tiré de la configuration MCU (`__batipc_SetPairInfo`, `0x10f2d0`). Avec `01 01` : la puce demande aussitôt ses paramètres (PT 0x1f `P2P_RESOLV_PARAM_REQ`), et reste associée au Wi-Fi après `STDB` (routeur : aucune déconnexion, réveil sans réassociation).
- Mais sans session cloud, elle rallume le SoC quelques secondes après `STDB`, cause `NetExcept` (11), avec `P2P_STATUS` 0 et le journal `[M40BLOG] NK_PT_P2P_SetDevStatus: JAP2P_ReportStatus error, ret = -1`. Même résultat avec `SET_P2P_STATUS` 0 ou 1. Boucle de réveils : à ne pas laisser en service.
- Pendant ces veilles, la puce n'a émis **aucun** paquet (capture sur le routeur : ni DNS, ni TCP, ni UDP hors ARP). Le serveur de son client JAP2P n'est donc ni résolu ni contacté : il lui manque une donnée que nous ne connaissons pas.
- Identité donnée par `SetP2PParam` 0x1c : `"JA" + DevID` (`B1E11000123456789`, `User.json`), u32 1, modèle, version, hwcode, `"JUAN"`, u32 0, u32 0, "", "", capacités, u32 60.
- `SetPairInfo 00 01` rétablit le comportement sans appairage (Wi-Fi coupé en veille, réveil par PIR seul).
- Le firmware de la puce n'est ni dans la flash du SoC ni publié ; le pilote sait l'écrire (OTA), pas le relire.
