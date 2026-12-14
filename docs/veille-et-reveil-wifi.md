# Veille et réveil à distance par la puce Wi-Fi (KM01, AIC8800M40B)

Sources analysées (lecture seule) :

- `hlil/app.out_hlil.txt` (HLIL de `/usr/bin/app.out`), complété par un désassemblage `objdump` du binaire `extracted_ramfs_py/usr/bin/app.out` aux endroits où le HLIL est tronqué ;
- `hlil/aic8800m40b_netdrv.ko_hlil.txt` (pilote) ;
- `tools/src/aic_wifi.c` (notre outil).

Conventions : **[lu]** = lu dans le code, avec l'adresse ; **[déduit]** = interprétation ; **inconnu** = rien dans le code ne permet de trancher.

## 0. Résumé

- La puce AIC8800M40B n'est pas qu'une carte Wi-Fi : elle porte un microcontrôleur qui fait aussi office de « LPCM » (le module basse consommation qui gère la veille du SoC, le PIR, l'heure RTC, le battement de cœur hôte↔puce) **et** un client P2P du cloud constructeur (kp2p). Tout passe par l'ioctl `0x89F2` du pilote, commande `21`, et revient par `/dev/aic_cdev`. **[lu]** (table de fonctions LPCM remplie uniquement avec des fonctions `NK_LOS2UWLAN_*`, `0x125088` ; `NK_DEVMSG_COM_Send` → `NK_LOS2UWLAN_TransData` → `NK_PT_MSG_Send`, `0x124a28` → `0x229404` → `0x22fb34`)
- Pour s'éteindre, `app.out` n'utilise **pas** `APP_CMD_ENTER_SLEEP` (commande 5 du pilote) : la seule fonction qui l'envoie (`NK_PF_MISC_Sleep`, `0x22b2a4`) n'a aucun appelant. Il envoie le message LPCM `STDB` (id 0) à la puce, qui coupe le SoC. **[lu]** + **[déduit]** pour la coupure physique.
- `app.out` ne transmet à la puce **aucune adresse IP, aucun port, aucune période ni aucun contenu de paquet de maintien**. Il ne lui donne que l'identité P2P de l'appareil (`SetP2PParam`), des motifs de réveil (`SetWakeupData`, utilisés seulement hors mode station) et des délais de réveil RTC. Le serveur que la puce contacte pendant la veille est donc défini dans le firmware de la puce : **inconnu** côté code hôte.

## 1. Transport : comment `app.out` parle à la puce

### 1.1 Ioctl du pilote (`SIOCDEVPRIVATE+2 = 0x89F2`)

- `rwnx_do_ioctl` (`.ko 0x10f00`) : `0x89F2` → `mcu_cust_msg` (`0x10be0`). **[lu]**
- `mcu_cust_msg` copie 12 octets depuis `ifr_data` : `{char *ptr; u32 data_len; u32 buf_size}`, `buf_size ≤ 0x2000` ; la réponse texte (`CFM-MSG: …`) est recopiée dans `*ptr`. **[lu]** (c'est la structure de `aic_wifi.c`)
- `custom_msg_cmd_parse` (`0x101bc`) découpe la chaîne avec `strsep` (délimiteur à `data_18b38`, probablement l'espace : **[déduit]**) ; le premier jeton est le numéro de commande (`kstrtouint` base 10). Au plus 4 jetons sont examinés, et chacun (lu jusqu'au premier octet nul) doit faire ≤ 0x80 octets, sinon la commande est refusée. **[lu]**
- `handle_custom_msg` (`0x102ec`) : **[lu]**

| Cmd | Nom (printk) | Message vers la puce | Attente de confirmation |
|---|---|---|---|
| 1 | APP_CMD_CONNECT | 0x3000 (ssid ≤ 31, mdp ≤ 63) | — |
| 2 | APP_CMD_DISCONNECT | 0x3004 | 0x3006 |
| 3 / 4 | OPEN_BLE / CLOSE_BLE | 0x3007 / 0x300a | 0x3009 / 0x300c |
| 5 | APP_CMD_ENTER_SLEEP | 0x300d | 0x300e |
| 6 | APP_CMD_EXIT_SLEEP | 0x300f | aucune (la puce envoie ensuite 0x3010) |
| 7 | GET_MAC_ADDR | 0x3012 | 0x3013 |
| 8 | GET_WLAN_STATUS | 0x3014 | 0x3015 |
| 9 / 10 / 11 | START_AP / CHANGE_AP_MODE / STOP_AP | 0x3018 / 0x301d / 0x301f | 0x301a / 0x301e / 0x3021 |
| 12 | SCAN_WIFI | 0x3022 | 0x3023 |
| 13 | HOST_OTA (`chemin`) | `host_ota_test` | — |
| 14 | HOST_SET_IP (`ip gw`) | 0x302a | 0x302b |
| 20 | (brut) | 0x302c, octets bruts après les 3 premiers caractères | aucune |
| **21** | **(brut)** | **0x302e, octets bruts après les 3 premiers caractères** | **0x302f** |

- Commandes 20/21 : la charge (longueur `data_len − 3`) est copiée telle quelle dans un message de 0x410 octets (`+0x4` id, `+0xc` longueur u32, `+0x10` données, 0x400 au plus, sans contrôle de taille dans le pilote). **[lu]** `0x1098c`, `0x103bc`
- Commande 5 (ENTER_SLEEP) : refusée avec « Close ble task first before enter sleep » si le BLE est activé dans la config vnet **et** que la tâche BLE tourne (`data_1bcdc != 0 && data_1b605 == 1`) ; sinon le pilote arrête les files d'émission (`netif_tx_stop_all_queues`) puis envoie 0x300d et attend 0x300e (« CFM-MSG: 300e, enter sleep »). **[lu]** `0x105a4`, `0x12e04`
- Entête SDIO d'un message : `u16 longueur+4`, `u8 0x10`, `u8 crc8` (seulement si la révision de puce vaut 3), puis le message. **[lu]** `rwnx_tx_msg_send 0x12b7c`

### 1.2 Retour puce → hôte : `/dev/aic_cdev`

- Le pilote crée `/dev/aic_cdev` (`0x13768`) et notifie l'application par `SIGIO` (`kill_fasync(…, 0x1d)`, `0x13130`) ; il attend ensuite que l'application écrive dans le périphérique (« fasync: application confirm timeout » après 300 jiffies). **[lu]**
- `app.out` : `open("/dev/aic_cdev")`, `fcntl(F_SETOWN, getpid())`, `fcntl(F_SETFL, flags | 0x2000 /*FASYNC*/)` (`0x22b89c`) ; sur `SIGIO` il lit 0x410 octets puis écrit 4 octets nuls pour acquitter (`NK_LOS2UWLAN_EventParse`, `0x224ec8`). **[lu]**
- Format lu par l'application (offsets dans le tampon de 0x410) : `+4` type (u8), `+8` et `+0xc` deux u32 (IP et passerelle pour les types 0 et 3), `+0x10` données. **[lu]** `0x224ec8`

| Type | Origine pilote | Action de `app.out` |
|---|---|---|
| 0 | 0x3003 connecté (IP, passerelle) | `ifconfig wlan0 <ip>`, route par défaut, `resolv.conf`, `ifconfig wlan0 up` |
| 1 | 0x3006 déconnexion | événement Wi-Fi 6 |
| 2 / 4 | 0x3002 échec / mauvais mot de passe | événements 4 / 5 |
| 3 | 0x3015 état « connecté » (IP, passerelle) | `sub_229b6c(ip, gw)` |
| 5 / 6 | 0x301b / 0x301c client associé / dissocié (mode AP) | événements 9 / 0xa |
| **7** | **0x302d : données de la puce** | **`NK_PT_MSG_RecvPriDataParse` (`0x22e914`)** |

- Type 7 : à `+0x10` du tampon, `{u8 sous-type (+3 octets de bourrage), u32 longueur, données}` (`0x22e914`) **[lu]** :
  - sous-type 0 : trames DEVMSG (§1.3) → `sub_126a38` ;
  - sous-type 1 : texte de journal du firmware de la puce, affiché `[M40BLOG] %s` ;
  - sous-type 3 : IP, passerelle, masque → `ifconfig wlan0 a.b.c.d`.

### 1.3 Commande 21 « texte » et trame DEVMSG

`app.out` n'envoie que la commande 21. Deux formes **[lu]** :

1. Commande texte (`NK_PF_MSG_Send`, `0x22a7c0`) : `"21 " + texte`, `data_len = len + 3`. Textes utilisés : `cmd_start_sta`, `cmd_stop_ap`, `cmd_disconnect`, `cmd_start_ap` + TLV, `cmd_connect` + TLV (`0x22bc40`…`0x22c26c`). Les TLV sont en ASCII : `"%02x%02x%s"` = étiquette en hexa (2 caractères), longueur en hexa (2 caractères), valeur. Exemple `cmd_connect` : étiquette 0 = SSID, 2 = mot de passe, 3 = 12 caractères hexa « 000000000000 » (BSSID nul).
2. Données binaires (`NK_PF_MSG_PrivateDataSend`, `0x22ab68`, vérifié au désassemblage `0x22ade8`–`0x22af70`) :
   `"21 " + "cmd_trans_data" + "00" "02" "66" + "01" LL <longueur en décimal> + <trame DEVMSG>` (+ 1 octet nul final compté dans `data_len`). LL = longueur, en hexa sur 2 caractères, de la chaîne décimale.

Trame DEVMSG (`NK_DEVMSG_Send`, `0x1263f0`) **[lu]**, petit-boutiste (drapeau `+0x2e = 1` posé à l'init, `0x1262b8`, donc pas d'inversion d'octets) :

| Offset | Taille | Contenu |
|---|---|---|
| 0 | 4 | magique `23 FA 89 E4` (`0x43b014`) |
| 4 | 1 | 1 |
| 5 | 1 | numéro du fragment (à partir de 0) |
| 6 | 1 | nombre de fragments |
| 7 | 1 | canal : 0 contrôle, **1 LPCM**, **2 messages Wi-Fi « PT »** |
| 8 | 2 | longueur totale de la charge |
| 0xa | 2 | longueur de la charge de ce fragment |
| 0xc | 4 | CRC-32 IEEE (table `0x43ab60`, init `0xFFFFFFFF`, complément final) sur entête (champ CRC à 0) + charge du fragment |
| 0x10 | ≤ 0x54 | charge (taille de trame 0x64 fixée par `NK_LOS2UWLAN_Init`, `0x225638`) |

En réception, `DEVMSG_Parse` (`0x1267f4`) renvoie les canaux ≠ 0 au rappel `MSG_Parse` (`0x22eb50`) : canal 2 → messages PT, autre canal → `_DevMsg_RecvData` (`0x1248b0`) → canal 1 → `NK_DEVMSG_LPCM_Parse` (`0x125938`). **[lu]**

### 1.4 Messages « PT » (canal 2)

Format : `u32 id, u32 longueur, charge` (`sub_22b154` est l'identité). Réponse de la puce = id de la requête + 1. **[lu]** (`0x22c308`…`0x22fc54`, `0x22eb50`)

| Id | Fonction | Charge |
|---|---|---|
| 4 → 5 | GetMcInfo → MATCH_CODE_INFO | u32 60 → SSID, mot de passe, IP, drapeau (`0x22404c`) |
| 8 | DhcpcSwitch | u32 (octet) |
| 9 | SetStaticIPv4 | 12 octets |
| **0xa** | **SetWakeupData** | **u8 n (≤ 4), puis n × {u8 longueur ≤ 64, octets}** (`0x22cacc`) |
| 0xb → 0xc | GetVersion → VERSION | texte de version + **octet « reason »** (`0x224298`) |
| 0x11 | SetPairInfo | 2 octets |
| 0x12 | SetDeviceID | 10 octets |
| 0x13 / 0x14 → 0x15 | SetRtcTime / GetRtcTime → RTC_TIME | u32 secondes |
| 0x16 / 0x17 → 0x18 | SetMac / GetMac → MAC | 6 octets |
| 0x19 | SetExtSsid | 0x24 octets |
| 0x1a → 0x1b | APScan → AP_SCAN_RESULT | — |
| **0x1c** | **SetP2PParam** | **identité P2P, voir §2.3** (`0x22cecc`) |
| 0x1d | (puce →) P2P_STATUS | u8 : 0 hors ligne, 1 en ligne |
| **0x1e** | **(puce →) P2P_TURN** | **sid, ?, IPv4, port, uid, chaîne** (§3.2) |
| 0x1f | (puce →) P2P_RESOLV_PARAM_REQ | — |
| 0x20 | SendWifiMode | u8 |
| 0x21 → 0x22 | GetRssi → Rssi | s8 |
| 0x23 | (puce →) P2P_SYNC_TIME | u32 secondes |
| 0x24 / 0x25 → 0x26 | Set/GetFacParam | — |
| 0x28 → 0x29 | GetWifiNetStatus → WIFI_NET_STATUS | u8 |
| 0x2a | SetWifiConnectEnable | u8 + u32 ; aucun appelant trouvé, sens **inconnu** |
| 0x42 | GetP2PStatusAsync | — (envoyé à chaque connexion Wi-Fi, `0x124cec` → `0x125f10`) |
| 0x43 → 0x44 | GetAPFreq → AP_FREQUENCY | — |
| 0x4b → 0x4c | GetDns → DNS_INFO | DNS1, DNS2 de la puce |

### 1.5 Messages LPCM (canal 1)

Format : `u16 id (bit 15 = ACK), u16 longueur, u8 besoin_d_ACK, charge` (`NK_DEVMSG_LPCM_SendMsg`, `0x125540`). Table des noms à `0x50c618` (0 `STDB`, 1 `GET_WAKUP_RESON`, 2 `HEARTBEAT`, 0x15/0x16 `START/STOP_HEARTBEAT`, 0x1b `SET_WAKUP_TIME`, 0x21 `RMT_CONNECTION`, 0x24 `SET_P2P_STATUS`, 0x42 `SET_MICRO_POWER_ENABLE`…). **[lu]** Le détail du protocole LPCM relève de `docs/protocole-mcu.md` ; ce qui compte ici : **ces messages passent eux aussi par la puce Wi-Fi** (canal 1 de la même trame DEVMSG). **[lu]** `0x125088`, `0x124a28`, `0x229404`

## 2. Question 1 : ce que `app.out` envoie avant l'extinction

### 2.1 Séquence (`__batipc_Standby`, thread `batipc_proc`, `0x10fc70`) **[lu]**

1. `standby start!` (`0x11047c`), armement de `TICKER_STANDBY_TIMEOUT` (0x28) → à l'échéance, `_s_standby_timeout` redémarre le système (`NK_SYSTEM_Reboot(0x14)`, `0x10f27c`).
2. PTZ en position de garde, attente de fin d'événements, compteurs de réveil (`PirWakeupCnt` si raison 0, `RmtWakeupCnt` si raison 3), `softprobe`, `WkupInfo.csv`, données de détection vidéo, fermeture de la carte SD.
3. LPCM `SET_P2P_STATUS` (0x24), 1 octet = 1 si P2P en ligne (état 0x24 = 0xf01), sans ACK (`0x110678`).
4. Branche selon l'état 0x23 (`0x110760`) :
   - **0xe01** (mode station **[déduit]** : `KP2PCFG_ParseWirelessStation` met `$.System.WifiMode = 0` puis 0x23 = 0xe01, `0xad704` ; `WifiMode == 1` donne 0xe02, `0x3d3c4`) :
     LPCM `SET_WAKUP_TIME` (0x1b), sans ACK, charge `{u8 n, u16 sec[n]}` :
     - P2P en ligne : `{1, 14400}` (`0x1118bc`) ;
     - sinon : `{5, 60, 300, 600, 1800, 3600}` (`0x1110b8`).
     Puis `set rtc over!`. Lecture **[déduit]** : délais de réveil RTC (4 h si le cloud est joignable, sinon reprises de plus en plus espacées).
   - **0xe02** (mode AP **[déduit]**) : `SetWakeupData` (PT 0xa) via `sub_124ba8` → `sub_125c60` (`0x1107b4`) avec deux motifs de 6 octets :
     - `98 3B 16 F8 F3 9C` (constante à `0x43aa0c`) ;
     - l'adresse MAC de `wlan0` (lue par `SIOCGIFHWADDR 0x8927`, `0x1db5d0`, puis `sscanf("%02hhx:…")`).
5. `set keepalive ok!` (`0x1107d8`, imprimé dans les deux branches), `ifconfig wlan0 down`, état 5.
6. `Standby send...` (`__batipc_Sleep`, `0x1108bc`) : LPCM `STDB` (id 0, sans charge, ACK demandé, délai 1000 ms, 2 reprises), puis `NK_LOS2UWLAN_Sleep` (`0x227090`), `sleep(10)`, puis `NK_SYSTEM_Reboot(0x15)` en secours si le courant n'est pas coupé.

`NK_LOS2UWLAN_Sleep` ne fait rien dans ce binaire (désassemblé : il journalise « not paired or …PAIR_4G skip system sleep » si non appairé, et retourne 0 dans tous les cas). `NK_PF_MISC_Sleep` (`0x22b2a4` : commande `4` CLOSE_BLE, pause 500 ms, commande `5` ENTER_SLEEP) n'est jamais appelée (aucun `bl` ni pointeur vers `0x22b2a4`). **[lu]**

Conclusion **[déduit]** : c'est le message `STDB` qui fait couper le SoC par la puce ; la puce reste associée et garde son propre lien cloud. `APP_CMD_ENTER_SLEEP` du pilote ne sert pas dans cette version.

### 2.2 Paramètres de maintien demandés

| Paramètre | Valeur |
|---|---|
| IP / nom du serveur de maintien | **inconnu** (aucun champ dans les messages envoyés à la puce) |
| Port, TCP/UDP | **inconnu** |
| Période | **inconnu** ; seul chiffre candidat : u32 = 60 en `+0x924` de la structure P2P (§2.3), sens **inconnu** |
| Contenu du paquet de maintien | **inconnu** |
| Motif de réveil | en mode AP seulement : 2 motifs de 6 octets (ci-dessus) ; sémantique de la comparaison (où dans la trame, quel effet) **inconnue** |

### 2.3 `SetP2PParam` (PT 0x1c) : identité, pas de serveur

Appelé à l'initialisation P2P (`kp2p_thr_kp2p_init`, `0xa6700`, log d'échec « NK_DEVMSG_WIFI_SetP2pResolvParam failed! ») et à chaque requête `P2P_RESOLV_PARAM_REQ` de la puce (§3.2). Structure source remplie par `NK_XAPI_GetKp2pDevParam` (`0x90e28`), sérialisée par `0x125d64` puis `0x22cecc` (chaînes terminées par 0, entiers u32) **[lu]** :

| Ordre | Champ source | Contenu |
|---|---|---|
| 1 | `+0x00` chaîne | n° de série `"JA%s"` (eseeid) |
| 2 | `+0x20` u32 | 1 |
| 3 | `+0x24` chaîne | modèle |
| 4 | `+0x44` chaîne | version |
| 5 | `+0x64` chaîne | hwcode |
| 6 | `+0x84` chaîne (16) | vendeur (`$.Product.ODM.DeviceInfo.P2PVender`, défaut `JUAN`) |
| 7 | `+0x94` u32 | 0 |
| 8 | `+0x98` u32 | 0 |
| 9 | `+0x9c` 4 octets | non rempli ici (0) |
| 10 | `+0xa0` chaîne | non rempli ici (vide) |
| 11 | `+0x8a4` chaîne | « capabilities » (liste `5,13,…`) |
| 12 | `+0x924` u32 | 60 |

Aucun nom d'hôte, IP ou port n'y figure. Les noms `*.dvr163.com` présents dans `app.out` (`ngw.`, `sts.`, `.kp2p.dvr163.com` comme suffixe DNS GSM, `0x2403c`) servent au client P2P Linux, pas à la puce. **[lu]**

## 3. Question 2 : côté pilote et côté puce

### 3.1 Ce que fait le pilote

- Le pilote ne sait rien du maintien réseau : il ne fait que relayer les commandes 20/21 (0x302c/0x302e) et remonter 0x302d vers `/dev/aic_cdev`. Aucune structure de keepalive, de filtre ou de motif n'y est construite. **[lu]**
- Le « keep_alive » du pilote est autre chose : un minuteur hôte↔puce. Après la réponse 0x3017 (réglages vnet, imprimés `<vnet-mode> keep_alive / ble_enable / lzma_enable / filter_mode / upgrade_addr`), si `keep_alive` (ms) ≠ 0, le pilote envoie périodiquement 0x3028 ; la puce répond 0x3029 ; au-delà de 6 réponses manquées : « AIC8800x can`t keep alive! ». **[lu]** `0x116b4`, `0x10ff0`, `0x11040`, `0x11384`
- `filter_mode` (réglage vnet) **[déduit]** : la puce possède l'IP (DHCP fait par la puce, IP poussée à Linux par `ifconfig`) et filtre ce qu'elle transmet à Linux. La règle de filtrage est **inconnue**.
- « sdio wakeup fail » (`aicwf_sdiov3_func_init`, `0x17704`) : réveil de la fonction SDIO **par l'hôte** au chargement du module (écriture 0x11 dans un registre, puis attente du bit 0x10). Ce n'est pas un réveil de l'hôte par la puce. **[lu]**
- L'interruption SDIO (`aicwf_sdio_hal_irqhandler`, `0x166cc`) ne sert qu'à lire les trames ; aucune ligne GPIO de réveil n'est gérée par le pilote. **[lu]**
- `MCU-SLEEP-STATE: enter sleep` / `exit sleep` (0x300e / 0x3010) : simples journaux. **[lu]** `0x11a2c`, `0x11810`

### 3.2 Comment le réveil revient

- Pendant que le SoC est éteint, il n'y a ni pilote ni Linux : le réveil est forcément une remise sous tension du SoC par la puce (rôle LPCM). Le moyen matériel (GPIO, PMIC, ligne d'alimentation) est **inconnu**. **[déduit]**
- Au démarrage, le pilote redemande l'adresse MAC (0x3012), l'état Wi-Fi (0x3014) et les réglages vnet (0x3016) (`rwnx_platform_init`, `0x139f0`). Si la puce est restée associée, l'état revient « CONNECT » avec l'IP, et `app.out` reconfigure `wlan0` sans nouvelle association (type 3). **[lu]** + **[déduit]**
- Messages de la puce liés au cloud, une fois Linux relancé **[lu]** (`MSG_Parse`, `0x22eb50`) :
  - `P2P_STATUS` (0x1d) → événement `NK_EVENT_P2P_ONLINE` / `OFFLINE`, état 0x24 = 0xf01 / 0xf02 (`0x12490c`) ;
  - `P2P_TURN` (0x1e) → `NK_EVENT_P2P_SET_TURN`. Charge : `u32 sid, u32 (inconnu), u32 IPv4, u32 port, uid (chaîne), chaîne` (`0x22f0ac`, log « sid = %u, uid = %s, [%u.%u.%u.%u:%u] ») ;
  - `P2P_RESOLV_PARAM_REQ` (0x1f) → `NK_EVENT_P2P_SET_RESOLV_PARAM` → renvoi de `SetP2PParam` (`0x1299c0` → `0x128494`) ;
  - `P2P_SYNC_TIME` (0x23) → `settimeofday` si l'écart dépasse 5 s (`0x1246ac`).
- Lecture **[déduit]** : le firmware de la puce tient la session kp2p « en ligne » pendant la veille ; quand l'application mobile demande une connexion, le cloud lui envoie une demande de relais (TURN), la puce rallume le SoC et lui transmet sid / uid / IP:port du relais.

## 4. Question 3 : cause du réveil et suite

1. `NK_LPCM_PowerOnInit` (`0x1177ec`) : LPCM `GET_WAKUP_RESON` (id 1), réponse 1 octet, journal `WakupReason = %s`, rangée dans l'état 0x3b (`0x10f548`). **[lu]**
   Table (`0x50c538`) : 0 Pir, 1 Key, 2 ExtPowerIn, **3 Rmt**, 4 PowerOn, 5 PowerOff, 6 ExceptRst, 7 FactReset, 8 AliveBatRecover, 9 LowBatAlarm, **10 Rtc**, 11 NetExcept, 12 DvSw, 13 EnterFt, 14 ForceDelAllCfg, **15 NoAliveParam**, 16 PowerUp, 17 UpgradeRst, 18 ExtPowerOut, 19 LowBatRecover, 20 EnterLowpow, 21 BatFull, 22 PlayPowerOfSound, 23 Trigger_DoorBell, 24 Tamper_Alarm, 25 Softprobe.
   Réseau = 3 (`Rmt`), PIR = 0. Le nom 15 « NoAliveParam » suggère un réveil faute de paramètres de maintien **[déduit]**.
2. Autre indice de cause : l'octet « reason » de la réponse VERSION (PT 0xc), exposé par `NK_WifiMsgGetLastRBReason` (`0x125f20`). Valeurs **inconnues**.
3. Ensuite, réveil réseau **[lu]** :
   - LPCM `RMT_CONNECTION` (0x21) reçu → `NK_EVENT_RMT_CONNECTION` → réponse LPCM 0x21 sans ACK, maintien éveillé 10 s (`NK_BATIPC_ToggleTimeEx(10000)`), « rmt connect » (`0x129a1c`) ;
   - `P2P_TURN` → tâche `P2P_TURN` (`0x1270dc`) : attend le réseau (8 s au plus), journalise sid / IPv4 / uid, passe 0xb0 octets au client P2P Linux (`sub_73d1c(0xa2f013, …)`), qui appelle `P2PSDKConnectTurn` (`P2P_ConnectTurn`, `0xa6b20`).
4. `IOT_Init_ByWakeup`, `WAKEUP_LOGIN`, `IOT_LINK_CMD_WAKEUP`, `/tmp/kp2p/IOTDev.%s.sock` appartiennent à un démon `iot.Daemon` lancé par Linux (`0x10916c`, `0x283118`), absent du rootfs extrait. Ce chemin ne sert pas à la veille de la puce M40B. Son usage sur la KM01 est **inconnu** (à vérifier par `ps` sur la caméra).
5. `HeartBeatTime` est un réglage GB28181. `setHeartbeatEn` (commande de console, `0xef0ec`) active ou coupe le battement LPCM hôte↔puce (`START/STOP_HEARTBEAT`, `0x112254`). Le thread `HEARTBEAT_LPCM` envoie `HEARTBEAT` (id 2, avec ACK) toutes les 3 s et redémarre le système après 10 échecs (`0x111b3c`). Ce n'est pas un maintien réseau. **[lu]**

## 5. Question 4 : faisabilité d'un réveil par serveur local

### Ce qui est possible avec le seul ioctl existant

- Tout le transport est accessible sans `app.out` : commande `21` + `cmd_trans_data` + trame DEVMSG, réponses par `/dev/aic_cdev` (SIGIO, lecture 0x410, écriture d'acquittement). `aic_wifi.c` sait déjà faire l'ioctl ; il lui manque l'encapsulation §1.3, la trame DEVMSG (CRC-32), les formats PT/LPCM et le lecteur de `/dev/aic_cdev`. **[lu]** pour les formats
- On peut donc envoyer `SetWakeupData` (jusqu'à 4 motifs de 64 octets), `SET_WAKUP_TIME`, `STDB`, `GET_WAKUP_RESON`, `SetP2PParam`, `GetDns`, etc. **[lu]**

### Ce qui n'est pas possible d'après le code

- Il n'existe aucun message pour donner à la puce l'IP, le port, le protocole, la période ou le contenu d'un maintien. Le serveur kp2p utilisé pendant la veille est fixé ou résolu dans le firmware de la puce. **Inconnu** côté hôte.
- Donc « donner à la puce un serveur de maintien local » n'est pas faisable par un paramètre. Trois pistes à évaluer **[déduit]** :
  1. **Motifs de réveil** (`SetWakeupData`) : à essayer en mode station. Si la puce rallume le SoC sur réception d'une trame contenant un motif, un serveur local n'a besoin que d'envoyer ce motif (UDP vers la caméra). C'est la piste la plus simple ; on ignore si le filtre est actif en mode station et ce qu'il compare.
  2. **Redirection DNS** : si la puce résout un nom `*.dvr163.com` par le DNS reçu en DHCP (le LAN passe par AdGuard), une réécriture DNS l'enverrait vers un serveur local. Il faudrait alors réimplémenter le protocole kp2p (format, chiffrement, demande TURN) : coût **inconnu**.
  3. **Réveil RTC seul** (`SET_WAKUP_TIME`) : la caméra se réveille d'elle-même à intervalle fixe et interroge un serveur local. Fiable mais sans réveil instantané, et plus coûteux en batterie.

### Ce qu'il reste à capturer sur la vraie caméra

1. `dmesg` après démarrage : ligne `<vnet-mode>` (valeurs `keep_alive`, `filter_mode`, `upgrade_addr`), `GET-WLAN-STATUS: CONNECT` au réveil (preuve que la puce reste associée).
2. Journal de `app.out` autour d'une veille et d'un réveil : `WakupReason = …`, `###### id = P2P_STATUS`, `P2P_TURN … [ip:port]`, et surtout les lignes `[M40BLOG]` (journal du firmware de la puce, qui peut citer le serveur ou le port).
3. Journal de requêtes d'AdGuard filtré sur l'IP de la caméra pendant la veille : noms résolus par la puce (indique si la piste 2 est ouverte).
4. `tcpdump` sur le routeur (Flint 2), filtré sur la MAC de la caméra, pendant au moins une heure de veille : protocole, port, période, taille et contenu du maintien ; puis déclencher un réveil depuis l'application du constructeur et capturer le paquet descendant qui le provoque.
5. Essai de motif : depuis notre programme, envoyer `SetWakeupData` avec un motif à nous, envoyer `STDB`, puis envoyer depuis le LAN des datagrammes contenant ce motif ; au redémarrage, lire la raison (`GET_WAKUP_RESON`).
6. Vérifier si `iot.Daemon` tourne (`ps`) et si le firmware de la puce est mis à jour par `update.sh … aic8800m40b` (version via `GetVersion`).
