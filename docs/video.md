# Vidéo de la KM01 : récupérer les images encodées (AK3918AV100)

Sources (lecture seule) :

- modules du noyau de la KM01 : `dumps/extrait/init/ak_venc_adapter.ko`, `ak_venc_bridge.ko`, `ak_quick_start.ko` (relocatables ARM, symboles partiels) ;
- `app.out` de la KM01, extrait de `dumps/km01-final.bin` (romfs à 0x5D0000, `bin/app.out`, LZ4 par blocs) : ELF ARM statique, 6 107 364 octets, sans symboles ; il contient `libmpi_venc V3.0.06` ;
- `hlil/app.out_hlil.txt` (caméra voisine, `libmpi_venc` plus ancienne) pour recouper ;
- `dumps/extrait/jffs2/` (configuration du démarrage rapide : `venc_config.bin`, `vi_config.bin`).

Les modules sont décompilés avec Ghidra 12.2 ; dans ce document, les adresses `.ko` sont celles d'`objdump` (section `.text`, base 0). Les noms `FUN_000xxxxx` des modules sont ceux de Ghidra, dont l'adresse vaut celle d'`objdump` + 0x10028. Les adresses `app.out` sont des adresses virtuelles de l'`app.out` de la KM01.

Conventions :

- **[lu]** : lu dans le code (fonction et adresse) ;
- **[déduit]** : interprétation ;
- **inconnu** : le code lu ne permet pas de trancher.

## Relevé sur la caméra (11/12/2026), prioritaire sur le reste du document

`firmware/kmvideo/kmvideo grab` (voie §6.1, sans CREATE ni BIND) récupère le flux du démarrage rapide :
- pool externe : 716 800 octets, `mmap(MAP_SHARED)` accepté ;
- 200 images accumulées vidées au démarrage, puis 10 images/s ;
- H.265 Annex B (premiers octets `00 00 00 01 40 01` : VPS, SPS, PPS en tête de l'image I), 2560×1440, `yuvj420p` ; décodé sans erreur par ffmpeg (`captures/premier-flux.h265`) ;
- horodatage en **millisecondes** (26 504 → 36 396 en 10 s) ; une image I par GOP (134 Ko), images P de quelques centaines d'octets sur scène fixe ;
- `/proc/venc/stat` : canal 0 `H265+`, `k-k slice`, profondeur 200, « Active ».

## 0. Résumé

- **Les images encodées sortent par `/dev/venc-chnN`** (cdev, majeur 86, mineur 10+N, N = 0..7) [lu : `venc_adapter_probe`, `register_chrdev_region(0x5600000)`, `puVar7[0xb] = N + 10`]. Pas de `read()` (renvoie 0), pas de `poll()`. On procède ainsi :
  1. `mmap` du tampon de flux (pool DMA « externe ») du canal ;
  2. ioctl `GET_STREAM` 0x402056EA : rend l'adresse noyau, la longueur, l'horodatage, le numéro et le type d'une image ;
  3. lecture de l'image dans la projection ;
  4. ioctl `RELEASE_STREAM` 0x402056FF.
- `/dev/venc` (mineur 0) sert seulement à trois choses : la version, le calcul des tampons DMA et le test « ce canal est-il libre ou reprenable ? ». `/dev/quick_start` ne fournit aucune image (configuration ISP / encodeur du démarrage rapide, résultats NPU).
- **Le flux lancé au démarrage par `ak_quick_start` est récupérable tel quel.** Le module crée le canal **`venc-chn0`** et le lie à l'ISP par le pont matériel. Après l'activation, il met le canal dans l'**état 2**, l'état « reprenable » (ioctl 0x406456C7, argument 2) [lu : `qs_venc_bind_activate`, `.ko` 0x1094]. Dans cet état, côté noyau :
  - l'allocation des pools DMA rend le pool existant ;
  - la création, la liaison et l'activation répondent 0 sans rien faire ;
  - `GET_STREAM` lit la file d'images du canal.

  Il suffit d'ouvrir `/dev/venc-chn0` et d'interroger le pool existant. On projette ensuite le pool, puis on boucle sur `GET_STREAM` / `RELEASE_STREAM`.
- **Piège majeur [lu : `venc_chn_dev_close`, `.ko` 0xd084]** : à la fermeture du dernier descripteur d'un `open()` de `/dev/venc-chnN`, le noyau détruit le canal. Il arrête le fil, délie l'ISP, ferme l'encodeur et libère les pools, même si `ak_quick_start` garde son propre descripteur. Si le programme s'arrête, il perd donc le flux du démarrage rapide. Pour le retrouver, il faut alors recréer un canal complet (§6.3) ou redémarrer la caméra.
- **Le canal du démarrage rapide n'est probablement pas du H.264 1920×1080.** Le `venc_config.bin` du dump jffs2 (lu ici, état du 10/12) décrit **H.265 (HEVC Main), 2560×1440, 15 i/s, 1536 kbit/s**, et `vi_config.bin` des voies VI 2560×1440, 800×448 et 640×384. `json/Video.json` concorde, avec un flux secondaire H.265 en 800×448 (§5.3). À vérifier sur la caméra (§8).
- **Personne ne consomme le flux, d'où les `VENC_BRIDGE_FRAME_MISS_CH1_CORE_1`.** Ce message correspond au bit 8 (0x100) de l'état d'interruption du pont ; CORE_1 est le cœur H.264/H.265, CORE_2 le cœur JPEG [lu : `ak_bridge_interrupt`, `.ko` 0x2600, et `FUN_000104cc`]. Interprétation [déduit] : la file du canal, limitée à 200 images, ou bien le pool de flux est plein, et le pont rate les images suivantes. Quand la file était pleine, le `RELEASE_STREAM` suivant lève le contournement du pont (message de débogage « frame list is not full disable bypass ») [lu : traitement de 0x402056FF] ; l'encodage reprend [déduit].
- **Photo JPEG** (§7) : `app.out` ouvre un **second encodeur, en profil JPEG**, sur un autre `venc-chnN`. Elle le lie, en mode noyau (pont MJPEG), à la voie VI 0 ou 1, avec une cadence de 15 et une profondeur de 1. Elle l'active, attend une image (20 essais espacés de 10 ms), la copie, la rend, puis désactive et délie. L'encodeur JPEG reste créé entre deux photos.

## 1. Chaîne et modules

`len.bin` charge les modules, dans l'ordre :

`ak_i2c`, `ak_ion`, `ak_vi`, `ak_vicap`, `ak_isp`, `ak_pp`, `detect_sid`, le capteur, `ak_saradc`, `ak_ircut`, `ak_venc_adapter UseExtStreamBuf=1`, `ak_venc_bridge`, `motor`, `ak_quick_start g_viNum=1`, puis `ak_mci`, le Wi-Fi, `ak_uio`, `ak_efuse` et `ak_npu`.

- `ak_venc_adapter` : pilote de l'encodeur (bibliothèque Allegro `AL_*`, `AKV_Encoder_*`). Il crée `/dev/venc`, `/dev/venc-chn0..7`, `/proc/venc/stat` et `/proc/venc/debug` [lu : `venc_adapter_probe`, `proc_mkdir("venc")`, `proc_create_data("stat")`, `proc_create_data("debug")`].
- `ak_venc_bridge` : pont matériel ISP → encodeur, sans passer par l'espace utilisateur. Le pilote crée l'entrée `bridge` sous le répertoire `umap` (`umap_bridge_init`), c'est-à-dire `/proc/umap/bridge` [déduit]. Il gère un pont H.264/H.265 (`current_h264_265_bridge_handle`) et un pont MJPEG (`current_mjpeg_bridge_handle`) [lu : chaînes].
- `ak_quick_start` : au chargement (`ak_quick_start_probe`), il démarre le capteur et l'ISP avec les réglages de `/etc/jffs2/vi_config.bin` et `fast_config.ini`. Il lance ensuite `quick_start_venc_main`, qui pilote l'encodeur depuis le noyau : `filp_open("/dev/venc")`, `filp_open("/dev/venc-chn0")`, puis les mêmes ioctls que `libmpi` via `vfs_ioctl` [lu : `qs_venc_chn_open` 0xa08, `FUN_0001097c`]. Il crée aussi `/dev/quick_start` (misc).
- `ak_vi`, `ak_pp`, `ak_isp`, `ak_vicap` : V4L2 (`/dev/vicap-0-x-0`, `/dev/isp-0-x-0`, `/dev/pp-0-x-y`), chemin des images YUV. L'encodage du pont ne passe pas par eux côté utilisateur.

## 2. Périphériques

| Nœud | Type | Rôle | Source |
|---|---|---|---|
| `/dev/venc` | cdev 86:0, classe `ak_venc_class` | version, besoins DMA, état d'un canal | `venc_adaper_ioctl` 0x6808 |
| `/dev/venc-chn0` … `/dev/venc-chn7` | cdev 86:10 … 86:17 | un canal d'encodage : `ioctl`, `mmap` | `venc_chn_dev_ioctl` 0xd5b4, `venc_chn_dev_mmap` 0xa698 |
| `/dev/quick_start` | misc | config ISP / encodeur du démarrage rapide (0x5102…0x5112), aucune image | `ak_quick_start_ioctl` 0xb51c |
| `/proc/venc/stat`, `/proc/venc/debug` | procfs | tableau par canal : ID, Width, Height, WorkType (u-k frame / k-k frame / k-k slice), format (H264, H265, MJPEG), ISP sensor, ISP chn, Fps, Depth, Working, kbps, puis exceptions (StartMiss, FinishMiss, Pdrop, Dgop, Idr, Renc) | `venc_proc_show` 0x35d8 |
| `/proc/umap/bridge` [déduit] | procfs | compteurs du pont | `bridge_proc_show` |
| `/proc/umap/video0`, `/proc/umap/video1`, `/proc/umap/dual` | procfs | lus par `app.out` (informations VI) | chaînes `app.out` |

Le canal d'un descripteur se déduit du mineur de l'inode : `index = (i_rdev & 0xfffff) - 10`. La structure du canal est **statique par mineur**, pas par `open()` [lu : `venc_chn_devdata` 0xa5ac, `venc_chn_dev_open` 0xa950]. Deux processus qui ouvrent `/dev/venc-chn0` voient donc le même canal, et aucun contrôle de propriétaire n'existe.

Champs de la structure par canal (`devdata`), lus dans le décompilé :

| Décalage | Contenu |
|---|---|
| +0x10 | nom (`"venc-chnN"`) |
| +0x24 | numéro |
| +0x28 | pointeur vers l'état de l'encodeur (`chn_attr`, 0x268 octets) |
| +0x2c | mineur |
| +0x30 | octet « créé » |
| +0x34 | état : 1 = normal, 2 = reprenable |
| +0x48 / +0x5c | descripteurs des pools interne / externe |
| +0x60 | adresse noyau du pool externe |
| +0x64 | adresse physique du pool externe |
| +0x68 / +0x6c | tailles |

## 3. ioctls

Toutes ont le type `'V'` (0x56). Le champ taille de certains numéros ne correspond pas à la longueur réellement copiée ; c'est la longueur copiée qui compte (colonne « octets »).

### 3.1 Sur `/dev/venc`

| Numéro | Nom (libmpi) | Octets | Sens | Rôle |
|---|---|---|---|---|
| 0x800456CF | `ak_venc_get_enc_lib_version` | strlen+1 | ← | chaîne de version Allegro (prévoir 128 octets) |
| 0x805456EC | `venc_get_req_dma_block` (« Query DMA info ») | 84 | ↔ | entrée : paramètres de l'encodeur ; sortie : `[0]` = n blocs, `[1..n]` = taille de chaque bloc |
| 0x406456CE | `IOC_CHECK_CHN_STATUS` | **116** | ↔ | dit si `venc-chnN` est libre ou reprenable (§3.3) |

### 3.2 Sur `/dev/venc-chnN`

| Numéro | Nom (libmpi / message) | Octets | Rôle |
|---|---|---|---|
| 0x402056ED | « Create DMA Pool » | 32 | crée un pool (interne ou externe) ; **en état 2, rend le pool existant** (`FUN_00013268`) |
| 0x402056EE | « Del DMA Pool » | 32 | libère un pool |
| 0x406456E0 | « Create venc » | 100 | crée l'encodeur ; **si le canal existe déjà : message « venc chn have been created », retour 0** (`venc_create_chn` 0xab2c) |
| 0x400456EB | `ak_venc_close` (« Delete VENC channel ») | 4 | détruit l'encodeur |
| 0x401456E1 | `ak_venc_bind_vi_chn` | 20 | lie au pont ISP ; **en état 2 : retour 0** |
| 0x400456F4 | `ak_venc_unbind_vi_chn` | 4 | délie |
| 0x400456E2 / 0x400456F5 | `ak_venc_bind_activate` start / stop | 4 | démarre / arrête le pont ; **start en état 2 : retour 0** |
| 0x406456C7 | (pas dans libmpi ; `ak_quick_start`) | valeur, pas un pointeur | écrit l'état (+0x34) : 2 = reprenable, 1 = normal |
| **0x402056EA** | `ak_venc_get_stream` | 32 | prend la plus ancienne image non encore livrée |
| **0x402056FF** | `ak_venc_release_stream` | 32 | rend une image (clé : adresse noyau à +0x18) |
| 0x400456F6 | `ak_venc_clean_stream` | 4 | vide la file |
| 0x400456F3 | `ak_venc_request_idr` | 4 | force une image I (`AKV_Encoder_Set_EncIFrame`) |
| 0x400856E3 | `ak_venc_set_fps` | 8 | |
| 0x401056FA / 0x401056F9 | `ak_venc_get/set_iframe_param` | 16 | |
| 0x400856F7 | `ak_venc_strictlylimit_frameSize` | 8 | taille max d'image |
| 0x806456F1 / 0x406456F2 | lecture / écriture des attributs (`ak_venc_get/set_attr_ex`) | 100 | |
| 0x800C56CB | `ak_venc_get_stat` | 12 | |
| 0x800456C3 / 0x800456C4 | `ak_venc_query_frame_count` / `ak_venc_query_encoder_stat` | 4 | |
| 0x463856E6 | `ak_venc_encode_frame` | 1592 | encode une image YUV fournie (adresse physique DMA obligatoire), **bloquant** |
| 0x401056E7, 0x404056E9 | `ak_venc_jpeg_slice_encode` | 16 / 64 | JPEG par tranches |

Adresses des fonctions `libmpi` dans l'`app.out` de la KM01 [lu : chaînes `__func__` et constantes] :

| Adresse | Fonction |
|---|---|
| 0x3FDA60 | `venc_dev_open` |
| 0x3FDAE4 | `venc_get_req_dma_block` |
| 0x40189C | `ak_venc_open_ex` |
| 0x402C58 | `ak_venc_get_stream` |
| 0x402E2C | `ak_venc_release_stream` |
| 0x4030F0 | `ak_venc_close` |
| 0x403420 | `ak_venc_bind_vi_chn` |
| 0x403708 | `ak_venc_bind_activate` |
| 0x3FF0B0 | `ak_venc_request_idr` |
| 0x402478 | `ak_venc_encode_frame` |
| 0x40288C | `ak_venc_jpeg_slice_encode` |
| 0x403EDC | `ak_venc_query_frame_count` |

Le code est identique, à l'adresse près, à celui de l'`app.out` voisine (HLIL 0x369d68…0x36aac0), sauf la taille de `CHECK_CHN_STATUS` : 0x5C chez la voisine, 0x64/0x74 sur la KM01.

### 3.3 Structures, en octets

**`CHECK_CHN_STATUS` (0x406456CE, 116 octets)** [lu : `ak_venc_open_ex` 0x401bb4…0x401c14 ; noyau `venc_adaper_ioctl`] :

| Déc. | Type | Contenu |
|---|---|---|
| 0x00 | char[12] | nom `"venc-chnN"` (comparé par `strcmp` au nom du canal) |
| 0x0C | 100 octets | copie de la structure de création (`CREATE`, ci-dessous) : 0x0C = n° de canal, 0x10 = profil, 0x14 = champ +8, 0x18 = largeur u16 + hauteur u16 |
| 0x70 | u32 | sortie : **1** = utilisable, **2** = non |

Le noyau répond 1 dans deux cas : le canal n'est pas créé (+0x30 == 0), ou il est en état 2 et profil, champ +8, largeur et hauteur égalent ceux de l'encodeur en place (+0x5c, +0x60, +0x64). Sinon il imprime `eProfile=(%d-%d),res=(%d-%d)` et répond 2.

**Pool DMA (0x402056ED / 0x402056EE, 32 octets)** [lu : `ak_venc_open_ex` 0x401d40…0x401e00 ; noyau `FUN_000145d8`, `FUN_00013268`] :

| Déc. | Type | Contenu |
|---|---|---|
| 0x00 | u32 | 1 (obligatoire) |
| 0x04 | u32 | 0 = pool interne (travail de l'encodeur), 1 = pool externe (flux) |
| 0x08, 0x0C | u32 | 0 |
| 0x10 | u32 | sortie : adresse **noyau** du pool (`devdata+0x60`) |
| 0x14 | u32 | sortie : adresse **physique** du pool (`devdata+0x64`) |
| 0x18 | u32 | 0 |
| 0x1C | u32 | entrée : taille voulue ; sortie : taille du pool (`devdata+0x6c`) |

En état 1, l'appel alloue. En état 2, il recopie seulement les champs du pool existant (même avec 0x1C = 0).

**`mmap`** [lu : `venc_chn_dev_mmap` 0xa698] : `MAP_SHARED` obligatoire, sinon le noyau refuse (« VM_SHARED needed ») et renvoie `-EINVAL`. Le noyau projette, par `vm_iomap_memory`, l'adresse physique `devdata+0x64` sur la longueur `devdata+0x68`. Le décalage est ignoré : la projection commence toujours au début du pool externe. `libmpi` appelle `mmap(NULL, taille, PROT_READ|PROT_WRITE, MAP_SHARED, fd_chn, 0)` [lu : 0x401e00…0x401e20]. Le noyau remplace aussi le type mémoire de la projection (`vm_page_prot & ~0x3c | 4`, soit `L_PTE_MT_BUFFERABLE` sur ARMv5). La projection n'est donc pas en cache [déduit] : mieux vaut copier chaque image une fois plutôt que la parcourir sur place.

**Requête d'image (`GET_STREAM` 0x402056EA / `RELEASE_STREAM` 0x402056FF, 32 octets)** [lu : `ak_venc_get_stream` 0x402c58, `ak_venc_release_stream` 0x402e2c, noyau `venc_chn_dev_ioctl`] :

| Déc. | Type | `GET` entrée | `GET` sortie | `RELEASE` |
|---|---|---|---|---|
| 0x00 | u32 | n° de canal (libmpi : le sien) | inchangé | n° de canal |
| 0x04 | u32 | taille max (libmpi : 0x40000 si l×h < 921 600, 0x80000 si ≤ 0x2D9000, sinon 0x100000 ; le noyau ne la lit pas) | **longueur** | longueur |
| 0x08 | u64 | — | **horodatage** (unité inconnue ; le SDK EV300 dit ms) | horodatage |
| 0x10 | u32 | — | **numéro d'image** | numéro |
| 0x14 | u32 | — | **type** : 1 = P, 2 = I, 3 = B | type |
| 0x18 | u32 | — | **adresse noyau** des données dans le pool externe | **clé de recherche** (seul champ utilisé par le noyau) |
| 0x1C | u32 | 0 | inchangé | 0 |

- Adresse des données dans la projection : `base_mmap + (req[0x18] - pool[0x10])` [lu : 0x402d44…0x402d54 ; `libmpi` garde `pool[0x10]` en `user+0xC8` et la base `mmap` en `user+0xC4`].
- Type : correspondance de `libmpi` 1 → 0, 2 → 1, 3 → 2 (`FRAME_TYPE_P`, `_I`, `_B` du SDK) [lu : 0x402d28…0x402d40]. Le noyau recalcule son débit à chaque image de type 2 [lu : `venc_bridge_encode_cb_notify`], d'où 2 = I.
- Code de retour de `GET_STREAM` : 0 si une image est livrée. **Pas d'attente** : sans image, le noyau remet la longueur à 0 et renvoie `-EFAULT`. Seule exception, le mode AOV, qui attend jusqu'à 200 jiffies [lu]. `libmpi` traduit ce cas en 0x0D00000D (« pas de flux ») ; elle renvoie −1 seulement si la longueur rendue n'est pas nulle. Il faut donc boucler avec une courte attente.
- Chaque image livrée est marquée « envoyée » (octet +0x14 du nœud). `RELEASE` la retrouve par l'adresse +0x18, la marque « rendue » (octet +0x15), décrémente le compteur et, si la file était pleine, lève le contournement du pont (rappel +0x30 du pont avec 0) [lu].
- La file a une profondeur fixée à la liaison (+0x0C de la structure `BIND`, 200 pour le démarrage rapide). Le flux lui-même est copié dans le pool externe, que `dma_pool_alloc_obj` découpe image par image.

**`BIND` (0x401456E1, 20 octets)** [lu : `ak_venc_bind_vi_chn` 0x403420, `qs_venc_bind_vi_chn` 0xf70 ; noyau `FUN_00012050`] :

| Déc. | Type | Contenu | QS | Photo `app.out` |
|---|---|---|---|---|
| 0x00 | u32 | n° de canal | 0 | n° du canal JPEG |
| 0x04 | u8 | voie VI | `cfg[1]` = 0 | 0 ou 1 |
| 0x05 | u8 | VI dev | `cfg[0]` = 0 | 0 |
| 0x06 | u16 | 0 | 0 | 0 |
| 0x08 | u32 | cadence en i/s : si > 0, le noyau règle le pont à 1 000 000 / valeur µs ; 0 = inchangée | 0 | 15 |
| 0x0C | u32 | profondeur de la file d'images (`chn_attr+0x38`) | 200 | 1 |
| 0x10 | u32 | sens inconnu (`chn_attr+0x3c`) | 1 | 1 |

C'est le pont qui choisit le canal ISP : le noyau l'imprime (`chn_id %d isp_chn:%d,sensor:%d`). Le noyau lit-il les octets 0x04 et 0x05 dans ce chemin ? Inconnu. Le format du pont dépend du profil : H.264 → 0, H.265 → 2, JPEG → 1, ce dernier étant le pont MJPEG, sur un cœur distinct [lu].

**`CREATE` (0x406456E0, 100 octets)**. Mise en forme lue dans `libmpi`, recoupée avec le démarrage rapide [lu : `venc_check_and_format_param` 0x3fd08c, écriture à partir de `create+4`, `ak_venc_open_ex`, `FUN_0001ad9c` du `.ko`]. Les décalages entre parenthèses renvoient à la structure de paramètres de `libmpi` (64 octets), décrite plus bas.

| Déc. | Type | Contenu |
|---|---|---|
| 0x00 | u32 | n° de canal |
| 0x04 | u32 | profil : H.264 0x4D Main, 0x64 High, 0x42 Baseline, 0x242 (`PROFILE_C_BASE`) ; H.265 0x1000001 Main, 0x1000003 Main Still, 0x1FA0004 Main Intra ; JPEG 0x4000000 |
| 0x08 | u32 | (p+0x20, 0..2) ; QS et photo : 1 ; nom probable `chroma_mode` [déduit] |
| 0x0C / 0x0E | u16 / u16 | largeur / hauteur |
| 0x18 | u32 | H.264/H.265 : mode de régulation du noyau, tiré de `br_mode` (p+0x10) : 0 → 1, 1 → 2, 2 → 0, 4 → 5 ; 3 est refusé |
| 0x18 | u16 | JPEG : `initqp` (p+0x14), seul champ de régulation |
| 0x1C / 0x1E | u16 / u16 | cadence (p+0x04) / GOP (p+0x06) |
| 0x20 | u32 | `gdr_mode` (p+0x3C) |
| 0x24 | u32 | `enc_level` (p+0x2C) |
| 0x28…0x2E | u16 | selon le mode : 1 → [0x28] débit cible ; 2 → [0x28] débit max, [0x2A] `initqp` ; 0 → [0x28] `initqp` ; 5 → [0x28] `minqp`, [0x2A] `maxqp`, [0x2C] débit max, [0x2E] `initqp` |
| 0x34…0x3A | u16 ×4 | `smart_mode`, `smart_goplen`, `smart_quality`, `smart_static_value` |
| 0x3C | u32 | 1 si le bloc de régulation 0x40…0x63 est fourni, sinon 0 (le noyau prend alors des valeurs par défaut) |
| 0x40…0x63 | 36 octets | bloc de régulation (`venc_check_and_format_rc_param` 0x3fd8b8, non détaillé). 0x58 (u8) et 0x5C (u8) valent 0 pour le JPEG ; le démarrage rapide met 0x58 à 1 hors JPEG et laisse 0x5C à 0 |

Le noyau garde 0x30 octets à partir de +4 (`chn_attr+0x5c`), 8 à partir de +0x34 et 0x24 à partir de +0x40 [lu : `venc_create_chn`].

**Paramètres de `ak_venc_open_ex` (structure `libmpi`, 64 octets)** [lu : contrôles de 0x3fd08c, messages d'erreur] :

| Déc. | Type | Champ |
|---|---|---|
| 0x00 / 0x02 | u16 | largeur (32…3072, multiple de 32 ; 16384 pour le JPEG) / hauteur (8…8192, multiple de 8) |
| 0x04 / 0x06 | u16 | cadence / GOP (1…1000) |
| 0x08 / 0x0A | u16 | débit cible / débit max, en kbit/s (11…30000) |
| 0x0C | u32 | profil (0 Main, 1 High, 2 Base, 3 C_Base, 4 HEVC Main, 5 HEVC Main Still, 6 HEVC Main Intra, 7 JPEG) |
| 0x10 | u32 | `br_mode` (0…4) |
| 0x14 / 0x16 / 0x18 | u16 | `initqp` (10…100) / `minqp` / `maxqp` |
| 0x1C | u32 | 0…3, nom inconnu |
| 0x20 | u32 | 0…2, nom probable `chroma_mode` |
| 0x24 | u32 | type de sortie : 0 H.264, 1 JPEG, 2 H.265 |
| 0x28 | u32 | `max_picture_size` (≤ 51200) |
| 0x2C | u32 | `enc_level` (10…62) |
| 0x30 / 0x34 / 0x36 / 0x38 | | `smart_mode`, `smart_goplen`, `smart_quality`, `smart_static_value` |
| 0x3C | u32 | `gdr_mode` (0, 2 ou 3) |

**Besoins DMA (`/dev/venc` 0x805456EC, 84 octets)** [lu : `venc_get_req_dma_block` 0x3fdae4, `qs_venc_chn_open`, noyau `venc_adaper_ioctl`] :

- en entrée :
  - 0x00 = profil, 0x04 = `create+8` ;
  - 0x08 / 0x0A = largeur / hauteur (u16), 0x0C = 1 (u16), 0x0E = `create+0x34` (u16) ;
  - 0x10, 0x14, 0x18 = `create+0x4c`, `+0x50`, `+0x54` ;
  - 0x1C = 1 (u8), 0x1D = `create+0x58` (u8), 0x20 = `create+0x5c` (u8) ;
- le noyau écrase 0x0C, 0x1E et 0x21 ;
- en sortie : `[0]` = nombre de blocs n, puis `[1..n]` = tailles (u32).

## 4. Séquence de `libmpi` (`ak_venc_open_ex` … `ak_venc_close`)

[lu : `ak_venc_open_ex` 0x40189c, `ak_venc_get_stream` 0x402c58, `ak_venc_release_stream` 0x402e2c, `ak_venc_close` 0x4030f0]

1. Contrôle et mise en forme des paramètres (`venc_check_and_format_param` 0x3fd08c, `venc_check_and_format_rc_param` 0x3fd8b8), qui remplit `CREATE`.
2. Première fois : `open("/dev/venc", O_RDWR)`, puis lecture de la version (0x800456CF).
3. Pour i = 0 à 7 (premier emplacement libre de sa table) :
   1. `CHECK_CHN_STATUS` avec `"venc-chn<i>"` + `CREATE` ;
   2. si 0x70 ≠ 1, on passe au suivant ;
   3. sinon, `open("/dev/venc-chn<i>", O_RDWR)`.
4. `venc_get_req_dma_block` : 0x805456EC sur `/dev/venc`. La taille du pool interne vaut Σ align32(bloc), alignée sur 32.
5. Pool interne : 0x402056ED {1, 0, …, taille}.
6. Taille du flux : `user+0x2c` × 1024 si ce champ est fourni. Sinon, max(l×h×3/8 si l×h > 230 400, sinon 0x20000 ; `user+0xe` << 8), aligné sur 32 et plafonné à 0x100000 ou 0x180000 selon un drapeau [lu : 0x401ca8…0x401d90].
7. Pool externe : 0x402056ED {1, 1, …, taille} ; on garde 0x10 (adresse noyau) et 0x14 (adresse physique).
8. `mmap(NULL, taille, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0)`.
9. `CREATE` 0x406456E0 avec +0 = i.
10. Ensuite, `ak_venc_bind_vi_chn` (0x401456E1) puis `ak_venc_bind_activate(1)` (0x400456E2), que l'appelant fait lui-même.
11. Boucle : `GET_STREAM` / lecture / `RELEASE_STREAM`.
12. `ak_venc_close` :
    1. 0x400456EB (supprime l'encodeur) ;
    2. 0x402056EE {1, 0} ;
    3. `munmap` ;
    4. 0x402056EE {1, 1} ;
    5. `close`.

    Le dernier canal fermé ferme aussi `/dev/venc`.

**Avec le canal du démarrage rapide** (état 2, paramètres identiques), cette même séquence se déroule ainsi :

- l'étape 3 répond 1 pour `venc-chn0` ;
- les étapes 5 et 7 rendent les pools existants (la taille demandée est ignorée) ;
- l'étape 9 répond « déjà créé » ;
- l'étape 10 ne fait rien.

`libmpi` reprend donc le flux en cours sans rien reconfigurer [lu côté noyau ; enchaînement déduit]. Si les paramètres diffèrent, `venc-chn0` répond 2 et `libmpi` crée un nouvel encodeur sur `venc-chn1`. L'encodeur du démarrage rapide continue alors à tourner : il faut l'arrêter (§6.3).

**Ce que fait `app.out` pour reprendre la main** [lu] :

- `ak3918av100_vstream_Open` (0x76458) ouvre chaque flux par `ak_venc_open_ex`, avec les réglages de `Video.json`. Pour le flux principal (vi0, chn0), elle passe un tampon de flux de **700 Kio** (`local_40 = 700`), la même valeur que `cfg+0x40` du démarrage rapide ; le flux secondaire prend la taille automatique.
- `ak3918av100_vstream_VencBind` (0x76898) lie ensuite chaque flux au VI par `ak_app_video_bind_chn` (0x3f79b0 → `app_video_bind_vi_venc` 0x3f6c8c), en mode noyau (`KERNEL_ENCODE_MODE`), avec {cadence 0, profondeur 200, 1}, comme le démarrage rapide. Elle l'active enfin (`ak_app_video_set_dst_chn_active` 0x3f752c → `ak_venc_bind_activate`).
- Comme `Video.json` (dump du 10/12) et `venc_config.bin` décrivent le même flux principal, les paramètres concordent. `ak_venc_open_ex` tombe alors sur `venc-chn0` en état 2, et les liaisons et activations sont sans effet [déduit].
- `AOV_Switch` (0x70b18) délie les flux puis vide les images restantes (« Venc Left Frame ts %llu Frame type %d ») avant de passer en mode AOV.

## 5. Le démarrage rapide (`ak_quick_start`)

### 5.1 Ce que fait le module [lu]

`quick_start_venc_main` (0xc958) :

- construit toujours le chemin `"/dev/venc-chn%d"` avec 0, donc `/dev/venc-chn0` pour chaque flux ;
- appelle `qs_venc_chn_open` (0xa08), qui :
  1. ouvre `/dev/venc` ;
  2. ouvre `venc-chn0` ;
  3. demande les besoins DMA (0x805456EC) ;
  4. crée le pool interne ;
  5. crée le pool externe, de taille `cfg+0x40` × 1024 ou, à défaut, l×h×3/8 ;
  6. crée l'encodeur (0x406456E0) ;
  7. applique éventuellement `IOC_LIMIT_FRAME_SIZE` (0x400856F7) ;
- appelle ensuite `qs_venc_bind_vi_chn` avec {canal, `cfg[1]`, `cfg[0]`, 0, 200, 1}, puis `qs_venc_bind_activate(canal, 1)`. Ce dernier envoie 0x400456E2, puis **0x406456C7 avec la valeur 2**.

Le second et le troisième flux éventuels (`cfg+0x3194` > 0) passent aussi par `/dev/venc-chn0`. Le module les range à l'index 2 de sa table, mais le noyau ne crée pas de nouvel encodeur sur un canal déjà créé [lu : `venc_create_chn`]. Avec `g_viNum=1`, on attend donc un seul encodeur, sur `venc-chn0` [déduit].

### 5.2 Ce que le noyau imprime au démarrage [lu : chaînes `KERN_ERR` de `ak_quick_start`]

- `ch /dev/venc-chn0 venc <l>x<h> fps:<n>` ;
- `<fn> vi0 venc (<l>x<h>) type <t> mode <m>` ;
- `handle_id <n> chn <n> sid <n>` ;
- `Video encoder external dma pool size [<n>]` ;
- `Alloc external dma memory [<n>] bytes vaddr <p>` ;
- en cas d'écart de profil : `Main Stream use H264 profile to alloc DMA, actual: 0x…`.

`dmesg` donne ainsi la résolution réelle du canal.

### 5.3 Configuration lue dans le dump jffs2 (10/12)

`/etc/jffs2/venc_config.bin` (112 octets) contient un en-tête (magique, taille 112, version 10403, somme), puis 24 mots, lus par `FUN_0001ad9c` :

Les rôles sont lus en recoupant `FUN_0001ad9c` (QS) et `venc_check_and_format_param` (`libmpi`, même conversion) :

| `cfg+` | Valeur | Rôle |
|---|---|---|
| 0x00 / 0x04 | 0 / 0 | VI dev / voie VI (servent à `BIND`) |
| 0x08 / 0x0C | 2560 / 1440 | largeur / hauteur |
| 0x10 / 0x14 | 15 / 150 | cadence / GOP |
| 0x18 / 0x1C | 1536 / 1536 | débit cible / débit max (kbit/s) |
| 0x20 | 4 | profil `libmpi` 4 = HEVC Main → 0x1000001 |
| 0x24 | 4 | `br_mode` 4 → mode noyau 5 (`minqp`, `maxqp`, débit max, `initqp`) |
| 0x28 / 0x2C / 0x30 | 100 / 28 / 48 | `initqp` / `minqp` / `maxqp` |
| 0x3C | **2** | type : 0 = H.264, 1 = JPEG, 2 = H.265 |
| 0x40 | 700 | taille du pool de flux en Kio (716 800 octets) |
| 0x44 | 50 | `enc_level` |
| 0x48…0x54 | 0, 150, 20, 1612 | `smart_*` : si 0x48 ≠ 1, `create+0x34` = 2 et `+0x36` = GOP ; `+0x38` = 20, `+0x3a` = 1612 |
| 0x58 | 0 | `gdr_mode` (`create+0x20`) |
| 0x5C | 700 | taille max d'une image, en Kio : `IOC_LIMIT_FRAME_SIZE` 0x400856F7 si non nul [lu : 0xca2c…0xca40, borne l×h×3/8192] |

`vi_config.bin` contient les voies VI 2560×1440, 800×448 et 640×384, à 15 i/s. `json/Video.json` (réglages d'`app.out`) concorde : `Venc[0]` 2560x1440, `ProfileType` 4, `EncodeType` 3, 1536 kbit/s, 15 i/s, GOP 150 ; `Venc[1]` 800x448, 384 kbit/s.

Le canal du démarrage rapide devrait donc être **H.265 2560×1440 à 15 i/s**, sauf si ces fichiers ont changé depuis le dump. Pour un flux H.264, on peut réécrire `venc_config.bin`. La somme de contrôle est vérifiée (« check sum is error, recreate venc config ») et son algorithme n'est pas relevé. On peut aussi utiliser `/dev/quick_start` 0x5106 (100 octets : 0x60 de config + index à 0x60), comme le faisait `app.out`. On peut enfin créer un autre canal (§6.3).

## 6. Récupérer le flux

### 6.1 Reprise du canal du démarrage rapide (le plus simple)

Inutile d'utiliser `CHECK_CHN_STATUS` ou `CREATE` :

1. `fd = open("/dev/venc-chn0", O_RDWR)` ;
2. `ioctl(fd, 0x402056ED, &pool)` avec `pool = {1, 1, 0, 0, 0, 0, 0, 0}` : en état 2, le noyau rend l'adresse noyau (0x10), l'adresse physique (0x14) et la taille (0x1C) ;
3. `base = mmap(NULL, pool.taille, PROT_READ, MAP_SHARED, fd, 0)` ;
4. boucle `GET_STREAM` / `RELEASE_STREAM` (§9).

Les premières images rendues sont celles accumulées depuis le démarrage. On les vide, puis on demande une image I (0x400456F3, argument : pointeur vers le n° de canal) et on démarre l'écriture à la première image de type 2.

**Ne jamais fermer `fd`** tant qu'on veut le flux, car la fermeture détruit le canal (§0). Si le canal n'existe pas (démarrage rapide désactivé, ou programme relancé), `GET_STREAM` renvoie une erreur et le noyau imprime « venc user is NULL ». L'appel 0x402056ED en état 1 allouerait un nouveau pool, à ne pas faire ici.

### 6.2 Avec `libmpi` (comme `app.out`)

Il faut appeler `ak_venc_open_ex` avec exactement le profil, le champ +8 et la résolution du canal en place pour retrouver `venc-chn0`. `libmpi` n'est pas disponible en bibliothèque séparée (elle est liée statiquement dans `app.out`), d'où la voie directe 6.1.

### 6.3 Créer son propre canal (si le démarrage rapide est absent ou perdu)

Reproduire `qs_venc_chn_open` + `quick_start_venc_main` (§5.1) :

1. `/dev/venc` 0x805456EC ;
2. les deux pools ;
3. `mmap` ;
4. `CREATE` ;
5. `BIND` ;
6. `bind_activate(1)`.

Les champs `CREATE` relevés au §3.3 suffisent à reproduire la configuration du démarrage rapide (copier les 24 mots de `venc_config.bin`), mais le sens de plusieurs champs reste inconnu. Pour arrêter l'encodeur du démarrage rapide, deux voies [déduit] :

- `bind_activate` stop (0x400456F5) puis 0x406456C7 = 1 ;
- plus simplement, ouvrir puis fermer `/dev/venc-chn0`.

## 7. Photo JPEG

### 7.1 Ce que fait `app.out` [lu]

- **`anyka_Snapshot_Init(chn)`** (0x7b190), avec `chn` ∈ {0, 1} :
  - lit la résolution du flux vidéo `chn` (`ak3918av100_venc_GetResolution` 0x7928c → `ak_venc_get_attr_ex`) ;
  - ouvre un encodeur JPEG par `ak_venc_open_ex(&param, &rc, &handle)`. Ce n'est donc pas le canal du démarrage rapide : `libmpi` prend le premier `venc-chnN` libre. Le handle est rangé à 0x5ec6ac + chn×0x14.
  - Paramètres `libmpi` :

    | Déc. | Valeur |
    |---|---|
    | 0x00 / 0x02 | l / h du flux |
    | 0x04 | cadence 10 |
    | 0x06 | GOP 20 |
    | 0x08 / 0x0A | 204 / 256 kbit/s |
    | 0x0C | profil 7 (JPEG) |
    | 0x10 | `br_mode` 0 |
    | 0x14 / 0x16 / 0x18 | `initqp` 30 / `minqp` 15 / `maxqp` 25 |
    | 0x20 | 1 |
    | 0x24 | type 1 (JPEG) |
    | 0x2C | `enc_level` 30 |
    | 0x34 / 0x36 | 100 / 50 |

  - Bloc `rc` : 28 octets nuls, sauf 0x18 = 1.
  - Côté noyau, `CREATE` devient [lu : conversion §3.3] : profil 0x4000000, +8 = 1, l, h, +0x18 = 30, `smart` = (0, 100, 50, 0), +0x58 = +0x5C = 0. Le pool de flux vaut max(l×h×3/8 si l×h > 230 400, sinon 0x20000 ; 256 << 8), soit 128 Kio en 640×360.
- **`anyka_jpeg_GetSnapshot(chn, buf, &len)`** (0x7b410) :
  1. `anyka_Snapshot_Bind(chn)` (0x7b0a4) : `ak_app_video_bind_chn(src = {7 (VI), chn}, dst = {13 (VENC), handle}, attr = {15, 1, 1})`. Attribut 2 = 1 = `KERNEL_ENCODE_MODE`, donc `ak_venc_bind_vi_chn(handle, {voie VI chn, dev 0, 15, 1, 1})` : pont MJPEG, cadence 15, profondeur de file 1 ;
  2. `ak_app_video_set_dst_chn_active(dst, 1)` → `ak_venc_bind_activate(handle, 1)` (0x400456E2) ;
  3. jusqu'à 20 fois : `ak_app_video_venc_get_stream` → `ak_venc_get_stream` ; en cas d'échec, `usleep(10000)`. Message de l'appelant : « ak_app_video_venc_get_stream failed » à partir du 7ᵉ échec ;
  4. si la longueur tient dans `buf` : `memcpy`, `ak_venc_release_stream`, désactivation (0x400456F5), puis `anyka_Snapshot_Unbind` (0x7b344 → `ak_app_video_unbind_chn` → `ak_venc_unbind_vi_chn` 0x400456F4) ;
  5. sinon : il rend l'image, désactive, baisse `initqp` de 5 (`ak_venc_get_attr_ex` / `ak_venc_set_attr_ex`, si le résultat reste > 9), délie et renvoie un échec (« Snapshot Size = %d is not enough »).
- `anyka_Snapshot_Exit` ferme l'encodeur (`ak_venc_close`). La chaîne existe ; la fonction n'a pas été relue.
- La photo de 640×360 citée par `app.out` (« snapshot jpeg(640*360) ») vient d'un autre chemin (`FUN_000e359c`), non relu. Avec la configuration du dump, `chn` = 1 donnerait du 800×448.

Le JPEG passe par le pont MJPEG, sur un cœur distinct du cœur H.264/H.265 (CORE_2 contre CORE_1) [lu : `ak_bridge_interrupt`, `FUN_000104cc`]. Il peut donc tourner pendant que le flux principal continue [déduit, à vérifier].

### 7.2 Autre voie : encoder une image YUV

`ak_venc_encode_frame` (0x463856E6, 1592 octets, bloquant) encode une image fournie par l'appelant. Le noyau exige une adresse physique DMA (« Video src is not in DMA zone »). Il faudrait donc prendre l'image YUV par V4L2 (`/dev/pp-0-x-y`, tampons dmabuf) : plus de code que le pont. Non recommandé ici.

## 8. Incertitudes et vérifications sur la caméra

### 8.1 Ce qui reste incertain

1. **Codec et résolution réels du canal du démarrage rapide.** Le dump du 10/12 donne H.265 2560×1440, 15 i/s, et pas H.264 1920×1080. Il faut vérifier que `/etc/jffs2/venc_config.bin` n'a pas changé, et que le module n'a pas basculé ailleurs (« Main Stream use H264 profile… »).
2. **Le canal est-il encore en état 2 quand le programme l'ouvre ?** Rien d'autre que `ak_quick_start` ne modifie l'état [lu]. Mais si un premier essai a ouvert puis fermé `/dev/venc-chn0`, le canal n'existe plus jusqu'au prochain démarrage.
3. **Unité de l'horodatage** (0x08, u64) : inconnue. Le SDK EV300 parle de ms ; à mesurer, l'écart entre deux images à 15 i/s devant valoir 66,7 ms.
4. **Format des données** : flux Annex B (`00 00 00 01`) ou non, et présence des VPS/SPS/PPS (H.265) ou SPS/PPS (H.264) dans chaque image I ? Inconnu.
5. **Taille de `mmap`** : le noyau projette la longueur `devdata+0x68`, alors que l'appel 0x402056ED rend `devdata+0x6c`. Si `mmap` échoue en `EINVAL`, réessayer avec une longueur arrondie à la page inférieure.
6. **Sens de plusieurs champs** : `BIND`+0x10, `CREATE`+0x08 (probablement `chroma_mode`), bloc de régulation `CREATE`+0x40…0x63. Le JPEG avec `CREATE`+0x3C = 0 (régulation par défaut du noyau) est un chemin prévu par `libmpi` (`rc` absent), mais pas celui qu'emprunte `app.out`.
7. **Second flux H.265 simultané (800×448)** : le pont a un seul « handle courant » H.264/H.265. Combien de flux H.26x en mode pont peuvent tourner à la fois ? Inconnu ; `app.out` en ouvre deux.
8. **Cause des `FRAME_MISS`** (file ou pool plein) : déduite, pas lue. À confirmer : les messages doivent cesser dès que le programme rend les images.
9. **Voie VI 1** : active au démarrage (trois résolutions dans `vi_config.bin`) ? À vérifier avant d'y lier le JPEG.

### 8.2 Commandes à lancer (lecture seule)

```sh
ls -l /dev; cat /proc/misc; cat /proc/devices; ls /sys/class
ls -l /dev/venc /dev/venc-chn* /dev/quick_start      # attendu : 86,0 et 86,10…86,17 ; quick_start en misc (10,x)
lsmod; cat /sys/module/ak_venc_adapter/parameters/* /sys/module/ak_quick_start/parameters/* 2>/dev/null
dmesg | grep -iE 'venc|handle_id|quick|vi0|vi1|dma|bridge|profile' | head -80
cat /proc/venc/stat; cat /proc/venc/debug              # canaux, format (H264/H265/MJPEG), taille, Working, kbps, Depth
ls /proc/umap; cat /proc/umap/bridge /proc/umap/video0 /proc/umap/video1 2>/dev/null
ls -l /etc/jffs2; hexdump -C /etc/jffs2/venc_config.bin; hexdump -C /etc/jffs2/vi_config.bin
```

Puis, avec le programme du §9, à n'exécuter qu'une fois le reste vérifié :

- relever les 16 premiers octets d'une image I ;
- relever les écarts d'horodatage ;
- relever les valeurs de `type` ;
- contrôler `dmesg` pendant la capture : plus de `FRAME_MISS` ;
- contrôler `cat /proc/venc/stat`.

## 9. Plan pour un programme minimal

Un seul processus démarre au boot (après `ak_quick_start`) et **garde `/dev/venc-chn0` ouvert toute sa vie**. Pas de `libmpi`, rien que des `ioctl`. Les valeurs viennent des §3 et §6. À tester, car rien de ceci n'a encore tourné.

```c
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#define VENC_DMA_QUERY      0x805456EC  /* /dev/venc, 84 octets */
#define VENC_CHECK_STATUS   0x406456CE  /* /dev/venc, 116 octets (facultatif) */
#define VENC_POOL_CREATE    0x402056ED  /* chn, 32 octets ; en état 2 : rend le pool existant */
#define VENC_CREATE         0x406456E0  /* chn, 100 octets */
#define VENC_BIND           0x401456E1  /* chn, 20 octets */
#define VENC_UNBIND         0x400456F4
#define VENC_START          0x400456E2
#define VENC_STOP           0x400456F5
#define VENC_GET_STREAM     0x402056EA  /* chn, 32 octets, non bloquant */
#define VENC_RELEASE_STREAM 0x402056FF
#define VENC_REQUEST_IDR    0x400456F3

struct venc_pool  { uint32_t one, ext, r0, r1, kva, phys, r2, size; };              /* 32 o */
struct venc_frame { uint32_t chn, len; uint64_t ts; uint32_t seq, type, kaddr, r; };  /* 32 o */
enum { T_P = 1, T_I = 2, T_B = 3 };

struct chn { int fd; uint32_t id; uint8_t *base; uint32_t kva, size; };

/* Ouvre un canal déjà créé (démarrage rapide) : pas de CREATE, pas de BIND. */
static int chn_attach(struct chn *c, uint32_t id)
{
    char path[32];
    struct venc_pool p = { .one = 1, .ext = 1 };
    snprintf(path, sizeof path, "/dev/venc-chn%u", id);
    c->id = id;
    c->fd = open(path, O_RDWR);              /* NE PAS FERMER : close() détruit le canal */
    if (c->fd < 0) return -1;
    if (ioctl(c->fd, VENC_POOL_CREATE, &p) < 0 || p.size == 0) return -1;  /* canal absent → §6.3 */
    c->kva = p.kva; c->size = p.size;
    c->base = mmap(NULL, p.size, PROT_READ, MAP_SHARED, c->fd, 0);
    return c->base == MAP_FAILED ? -1 : 0;
}

/* 1 si une image est livrée ; *data pointe dans la projection (non cachée : copier une fois). */
static int chn_get(struct chn *c, struct venc_frame *f, const uint8_t **data)
{
    memset(f, 0, sizeof *f);
    f->chn = c->id;
    if (ioctl(c->fd, VENC_GET_STREAM, f) < 0) return 0;  /* -EFAULT + len 0 : rien pour l'instant */
    *data = c->base + (f->kaddr - c->kva);
    return 1;
}

static void chn_put(struct chn *c, struct venc_frame *f)
{
    ioctl(c->fd, VENC_RELEASE_STREAM, f);    /* clé = f->kaddr */
}

/* Boucle H.265/H.264 du flux principal */
void video_loop(int out)
{
    struct chn v; struct venc_frame f; const uint8_t *d; int started = 0;
    if (chn_attach(&v, 0) < 0) { /* recréer le canal (§6.3) ou abandonner */ return; }
    while (chn_get(&v, &f, &d)) chn_put(&v, &f);        /* vidange des images du démarrage */
    ioctl(v.fd, VENC_REQUEST_IDR, &v.id);               /* repartir sur une image I */
    for (;;) {
        if (!chn_get(&v, &f, &d)) { usleep(10000); continue; }   /* pas de poll() : attente courte */
        if (f.type == T_I) started = 1;
        if (started) write(out, d, f.len);   /* + f.ts, f.seq si besoin (unité de ts à mesurer) */
        chn_put(&v, &f);                     /* toujours rendre, sinon la file se remplit (FRAME_MISS) */
    }
}

/* Photo JPEG : encodeur JPEG créé une fois sur venc-chn1, lié au VI à chaque prise (comme app.out). */
static struct chn jpg;
static uint8_t bind_jpg[20];

int jpeg_init(uint16_t w, uint16_t h, uint8_t vi_chn)    /* w×h ≤ résolution de la voie VI */
{
    uint8_t q[84] = {0}, cr[100] = {0};
    uint32_t *qw = (uint32_t *)q, n, i, isz = 0, esz;
    struct venc_pool pi = { .one = 1, .ext = 0 }, pe = { .one = 1, .ext = 1 };
    int fv = open("/dev/venc", O_RDWR);                  /* on peut le fermer ensuite */

    qw[0] = 0x4000000; qw[1] = 1;                        /* profil JPEG, champ +8 */
    memcpy(q + 8, &w, 2); memcpy(q + 10, &h, 2);
    q[0x0C] = 1; q[0x1C] = 1;
    if (ioctl(fv, VENC_DMA_QUERY, q) < 0) return -1;
    for (n = qw[0], i = 1; i <= n; i++) isz += (qw[i] + 31) & ~31u;
    isz = (isz + 31) & ~31u;
    esz = (uint32_t)w * h > 230400 ? (((uint32_t)w * h * 3 / 8) + 31) & ~31u : 0x20000;
    close(fv);

    /* facultatif : VENC_CHECK_STATUS sur "venc-chn1" pour vérifier qu'il est libre (0x70 == 1) */
    jpg.id = 1;
    jpg.fd = open("/dev/venc-chn1", O_RDWR);
    pi.size = isz; pe.size = esz;
    if (ioctl(jpg.fd, VENC_POOL_CREATE, &pi) < 0 || ioctl(jpg.fd, VENC_POOL_CREATE, &pe) < 0) return -1;
    jpg.kva = pe.kva; jpg.size = pe.size;
    jpg.base = mmap(NULL, pe.size, PROT_READ, MAP_SHARED, jpg.fd, 0);

    *(uint32_t *)(cr + 0x00) = 1;            /* n° de canal */
    *(uint32_t *)(cr + 0x04) = 0x4000000;    /* JPEG */
    *(uint32_t *)(cr + 0x08) = 1;
    memcpy(cr + 0x0C, &w, 2); memcpy(cr + 0x0E, &h, 2);
    *(uint16_t *)(cr + 0x18) = 30;           /* initqp (app.out : 30 ; -5 si l'image ne tient pas) */
    *(uint16_t *)(cr + 0x36) = 100; *(uint16_t *)(cr + 0x38) = 50;   /* smart_* d'app.out */
    /* cr+0x3C = 0 : régulation par défaut du noyau (incertitude n° 6) */
    if (ioctl(jpg.fd, VENC_CREATE, cr) < 0) return -1;

    *(uint32_t *)(bind_jpg + 0x00) = 1;
    bind_jpg[4] = vi_chn; bind_jpg[5] = 0;   /* voie VI, VI dev 0 */
    *(uint32_t *)(bind_jpg + 0x08) = 15;     /* cadence */
    *(uint32_t *)(bind_jpg + 0x0C) = 1;      /* profondeur de file */
    *(uint32_t *)(bind_jpg + 0x10) = 1;
    return 0;
}

int jpeg_snapshot(uint8_t *buf, uint32_t *len)
{
    struct venc_frame f; const uint8_t *d; int i, ok = 0;
    if (ioctl(jpg.fd, VENC_BIND, bind_jpg) < 0) return -1;
    ioctl(jpg.fd, VENC_START, &jpg.id);
    for (i = 0; i < 20; i++) {                /* app.out : 20 essais × 10 ms */
        if (chn_get(&jpg, &f, &d)) {
            if (f.len <= *len) { memcpy(buf, d, f.len); *len = f.len; ok = 1; }
            chn_put(&jpg, &f);
            break;
        }
        usleep(10000);
    }
    ioctl(jpg.fd, VENC_STOP, &jpg.id);
    ioctl(jpg.fd, VENC_UNBIND, &jpg.id);
    return ok ? 0 : -1;
}
```

Points d'attention :

- `chn_attach(0)` suppose le canal du démarrage rapide présent. Sinon, le programme doit recréer le canal comme `qs_venc_chn_open` (§5.1, §6.3). Il en a besoin aussi après un redémarrage du programme sans redémarrage de la caméra.
- La photo crée un **second** canal (`venc-chn1`). Le premier `close()` du programme le détruit aussi, ce qui convient pour lui.
- Le flux principal en H.265 2560×1440 pèse environ 1,5 Mbit/s. Pour du H.264, deux voies : changer la configuration du démarrage rapide (`venc_config.bin` ou `/dev/quick_start` 0x5106), ou créer son propre canal H.264 après avoir détruit `venc-chn0`.
