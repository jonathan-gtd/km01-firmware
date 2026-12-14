# Firmware libre pour la caméra solaire Anyka KM01

Firmware de remplacement pour la caméra motorisée sur batterie et panneau solaire vendue sous la
référence KM01 (application « JUAN » / EseeCloud). Il remplace l'application d'origine et son cloud :
la caméra ne parle plus qu'à votre réseau, s'intègre à **Home Assistant** (MQTT, découverte automatique)
et envoie sa vidéo à **Frigate** (go2rtc), tout en gardant la veille qui fait tenir la batterie.

> **À vos risques.** L'installation demande une pince sur la flash SPI la première fois. Gardez une
> copie complète de la flash d'origine : c'est votre seul retour arrière.

## Matériel

| Élément | Détail |
|---|---|
| SoC | Anyka AK3918AV100 (ARM926EJ-S), 64 Mo de RAM, Linux 4.4 d'origine |
| Wi-Fi + alimentation | AIC8800M40B : son microcontrôleur gère la veille, le réveil (PIR, minuterie, bouton, réseau) et la batterie |
| Flash | SPI NOR 16 Mo (XMC XM25QH128) |
| Image | capteur 4 Mpx, H.265 2560×1440, JPEG |
| Autres | deux moteurs pas à pas (pan/tilt), infrarouge, lumière blanche, micro, haut-parleur, carte microSD |

## Ce que fait le firmware

- **Veille** : le processeur est éteint la plupart du temps ; la puce Wi-Fi le rallume sur mouvement
  (PIR), sur minuterie, sur bouton ou, en option, à distance.
- **Home Assistant** (MQTT, découverte) : photo, mouvement, batterie (% calculé depuis la tension),
  charge, lumière blanche, infrarouge (auto selon le soleil, marche, arrêt), moteurs (flèches,
  curseurs, positions mémorisées, calibrage), sirène, réglages de détection et d'énergie.
- **Vidéo vers Frigate** : la caméra pousse elle-même son flux RTSP (H.265 + son G.711) vers go2rtc
  quand elle est éveillée, avec quelques secondes de pré-enregistrement sur détection, et allume ou
  éteint la caméra dans Frigate par MQTT.
- **Éveil continu au soleil** (option) : batterie pleine et panneau qui charge, la caméra reste
  éveillée et filme en continu ; seuils de batterie et de hauteur du soleil réglables dans HA.
- **Copie des clips sur la carte SD** (option) : image `.h265` et son `.wav` par détection.
- **Horodatage incrusté** dans l'image (vidéo, clips, photos), en heure locale (`FUSEAU`), par le
  post-traitement du noyau ; interrupteur dans HA et sur la page. Protocole OSD relevé : `firmware/kmosd`.
- **Page web de réglage** servie par la caméra (busybox httpd, port 80) : image, moteurs, positions,
  éclairage, détection, énergie, système, journal ; mêmes réglages que dans HA, synchronisés dans les
  deux sens. Une page ouverte garde la caméra éveillée. Mot de passe facultatif (`WEB_UTILISATEUR`,
  `WEB_MDP`) ; en mode réveil à distance, elle passe par le tunnel SSH (`TUNNEL_WEB`).
- **Réveil à distance** (option) : avec [kmcloud](https://github.com/jonathan-gtd/kmcloud), petit
  serveur local qui remplace le cloud pour la puce Wi-Fi.
- **Maintenance** : SSH (clé seulement), tunnel SSH inversé vers un serveur de votre choix (la puce
  refuse les connexions entrantes en mode réveil à distance), mise à jour par SSH, et **récupération
  par carte SD** sans démonter la caméra.

Restent binaires (sans alternative libre sur cette puce) : chargeur de démarrage, noyau 4.4,
modules ISP / encodeur / capteur, firmware interne de la puce Wi-Fi.

## Contenu du dépôt

| Chemin | Rôle |
|---|---|
| `firmware/kmpower/` | démon d'alimentation : protocole avec le microcontrôleur de la puce Wi-Fi, veille, réveil, Wi-Fi, réveil à distance |
| `firmware/kmvideo/` | encodeurs du noyau : photo JPEG, mémoire tampon, flux RTSP publié, clips sur carte SD, horodatage |
| `firmware/kmosd/` | outil d'essai de l'incrustation (OSD) : protocole ak_pp / ion relevé dans l'appli d'origine |
| `firmware/kmaudio/` | haut-parleur (sirène, bips, WAV) et micro |
| `firmware/kmmotor/` | moteurs pas à pas : positions, rattrapage du jeu, calibrage par butées |
| `firmware/kmpub/` | client MQTT statique (publication, abonnement) |
| `br2-km01/` | br2-external Buildroot et scripts de la caméra (`overlay/usr/km/`) |
| `firmware/rootfs/` | récupération par carte SD, ajoutée à la partition système d'origine |
| `firmware/tools/` | construction des images, mise à jour par SSH, carte de récupération |
| `firmware/exemples/` | fichiers de configuration commentés |
| `docs/` | protocoles relevés : microcontrôleur, veille et réveil Wi-Fi, vidéo |

## Configuration

Les réglages propres à une installation vont dans `firmware/secrets/` (hors dépôt), copiés dans
`/usr/km/` à la construction ; modèles commentés dans `firmware/exemples/` :

| Fichier | Contenu |
|---|---|
| `wifi.conf` | réseau Wi-Fi |
| `mqtt.conf` | courtier MQTT, nom de l'appareil |
| `km.conf` | go2rtc (`RTSP_URL`), Frigate, batterie, éveil au soleil, NTP, tunnel SSH, page web, carte SD |
| `lieu.conf` | latitude et longitude (soleil) |
| `cloud.conf` | facultatif : réveil à distance par kmcloud |
| `authorized_keys`, `known_hosts`, `console.hash` | clés SSH, clé d'hôte du serveur du tunnel, mot de passe de la console série |

Les réglages courants (seuils, durée d'enregistrement, options) se changent ensuite dans Home
Assistant ; la caméra les garde dans sa partition de configuration.

Côté Frigate, déclarez le flux publié par la caméra et utilisez-le comme entrée :

```yaml
go2rtc:
  streams:
    km01: ""                                              # flux poussé par la caméra
    km01_h264: ffmpeg:km01#video=h264#audio=aac#hardware  # facultatif : navigateurs sans H.265
cameras:
  km01:
    ffmpeg:
      input_args: preset-rtsp-restream
      output_args:
        record: preset-record-generic-audio-aac
      inputs:
        - path: rtsp://127.0.0.1:8554/km01
          roles: [record, detect]
```

## Construction et installation

1. **Copie de la flash d'origine** (pince sur la flash, CH341A, `flashrom -c XM25QH128C -r`) :
   gardez-la précieusement, elle sert aussi de base aux images.
2. **Binaires** : chaque programme se compile avec la chaîne Anyka (`firmware/kmpower/build.sh` en
   exemple) ou par Buildroot (`make BR2_EXTERNAL=…/br2-km01 km01_defconfig && make`) ; uClibc-ng
   obligatoire (musl donne une horloge monotone fausse sur ce noyau).
3. **Image** : rassemblez le contenu de `/usr` (binaires, `overlay/usr/km/`, vos fichiers de
   configuration), puis :
   ```
   firmware/tools/build_rom.py   flash-origine.bin <dossier /usr> rom.bin --seul
   firmware/tools/build_rootfs.py flash-origine.bin rom.bin rom-final.bin
   ```
   `build_rom.py` refuse un `/usr` sans `bin/app.out` ni `km/start` (rien ne démarrerait).
4. **Première installation** : à la pince, zones APP (`0x5D0000`) et partition système (`0x350000`).
5. **Mises à jour** : par SSH, `firmware/tools/maj-app-ssh.sh rom.bin <ip> --ecrire` (relit et
   vérifie chaque bloc), ou par la carte SD.

### Récupération par carte SD

Si la partition `/usr` est cassée, sans démonter la caméra :
`firmware/tools/app_sd.py rom.bin <carte FAT32>` puis carte dans la caméra et batterie débranchée
5 s. Au démarrage, la caméra réécrit `/usr` depuis la carte, vérifie, renomme le témoin
`km01/recovery` en `recovery.fait` et redémarre ; journal dans `km01/recovery.log` (lumière blanche
allumée pendant l'écriture, clignotante en cas d'échec).

## Licence

GPL-2.0-or-later (voir `LICENSE`). Les binaires du firmware d'origine ne font pas partie du dépôt.
