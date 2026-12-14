/*
 * kmvideo — vidéo de la caméra KM01 (encodeurs du noyau Anyka AV100, voir docs/video.md).
 *
 * kmvideo daemon
 *     Service permanent lancé au démarrage. Il garde ouverts /dev/venc (sa fermeture détruit TOUS
 *     les encodeurs) et /dev/venc-chn0 (flux H.265 du démarrage rapide, détruit à la fermeture),
 *     lit le flux en continu dans une mémoire tampon (quelques secondes avant un événement) et
 *     répond aux commandes écrites dans la FIFO /var/run/km/video :
 *         snap <fichier.jpg>                             photo JPEG (2560×1440 VI 0, repli 800×448 VI 1)
 *         clip <secondes> <base>                         clip local <base>.h265 + <base>.wav (carte SD),
 *                                                        prolongé par une nouvelle demande
 *         audio on [gain] | audio off                    micro (kmaudio) mis en mémoire tampon avec l'image
 *         osd on [échelle 2|4] | osd off                 horodatage incrusté (heure locale, TZ)
 *         rtsp fin <secondes>                            donne une fin à un flux sans fin
 *         rtsp <url> <secondes> [pre] | rtsp stop        flux publié vers go2rtc (0 s : sans fin ; pre :
 *                                                        pré-enregistrement, sinon direct à peu de retard)
 *     Les fichiers locaux sont écrits sous un nom temporaire puis renommés : leur présence signale la fin.
 *
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define VENC_POOL        0x402056ED   /* créer / rendre le pool DMA (32 octets) */
#define VENC_GET_STREAM  0x402056EA   /* image la plus ancienne (32 octets), sans attente */
#define VENC_REL_STREAM  0x402056FF   /* rend une image (clé : adresse noyau à +0x18) */
#define VENC_REQ_IDR     0x400456F3   /* force une image I */
#define VENC_DMA_QUERY   0x805456EC   /* /dev/venc : besoins DMA (84 octets) */
#define VENC_CREATE      0x406456E0   /* crée l'encodeur (100 octets) */
#define VENC_BIND        0x401456E1   /* lie au VI (20 octets) */
#define VENC_UNBIND      0x400456F4
#define VENC_START       0x400456E2
#define VENC_STOP        0x400456F5

#define FIFO      "/var/run/km/video"
#define HOLD_CLIP "/var/run/km/hold/clip"
#define HOLD_CLIP_SD "/var/run/km/hold/clip_sd"
#define RING_SIZE (6u << 20)          /* 6 Mo : ~100 s au débit observé (0,5 Mbit/s), 30 s à 1,5 Mbit/s */
#define MAX_FR    900                   /* 60 s à 15 i/s */
#define PREROLL_MS 5000               /* pré-enregistrement d'un clip (au moins, jusqu'à l'image I précédente) */
#define CLIP_MAX_S 300                /* durée maximale d'un clip, prolongations comprises */
#define AUD_RING  (512u << 10)        /* son : 32 s à 8 kHz, 16 bits */
#define AUD_OCT_MS 16                 /* octets de son par milliseconde */

struct pool { uint32_t un, externe, r8, rc, kva, phys, r18, taille; };
struct trame { uint32_t chn, len; uint64_t ts; uint32_t seq, type, kva, r1c; };
struct chn { int fd; uint32_t id; uint8_t *base; uint32_t kva, taille; };

static void logf_(const char *fmt, ...)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    fprintf(stderr, "[%5ld.%03ld] kmvideo : ", (long)t.tv_sec, t.tv_nsec / 1000000);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
#define LOG(...) logf_(__VA_ARGS__)

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static int g_venc = -1;                       /* /dev/venc : ouvert une fois, jamais fermé */
static struct chn g_main = { -1, 0, NULL, 0, 0 };

static int venc_open(void)
{
    if (g_venc < 0) g_venc = open("/dev/venc", O_RDWR);
    return g_venc;
}

/* ---------------------------------------------------------- flux principal */

static int chn_attach(struct chn *c, uint32_t id)
{
    char path[32];
    struct pool p = { 1, 1, 0, 0, 0, 0, 0, 0 };
    snprintf(path, sizeof(path), "/dev/venc-chn%u", id);
    c->id = id;
    c->fd = open(path, O_RDWR);
    if (c->fd < 0) return -1;
    if (ioctl(c->fd, VENC_POOL, &p) < 0 || !p.taille) return -1;
    c->kva = p.kva; c->taille = p.taille;
    c->base = mmap(NULL, p.taille, PROT_READ, MAP_SHARED, c->fd, 0);
    return c->base == MAP_FAILED ? -1 : 0;
}

static int chn_get(struct chn *c, struct trame *t, const uint8_t **d)
{
    memset(t, 0, sizeof(*t));
    t->chn = c->id;
    if (ioctl(c->fd, VENC_GET_STREAM, t) < 0) return 0;
    if (t->kva < c->kva || t->kva - c->kva + t->len > c->taille) { ioctl(c->fd, VENC_REL_STREAM, t); return 0; }
    *d = c->base + (t->kva - c->kva);
    return 1;
}

/* ------------------------------------------------- mémoire tampon circulaire */

static uint8_t *g_ring;
static uint32_t g_wpos;                               /* prochaine écriture dans g_ring */
static struct { uint32_t off, len, type; long ms; } g_fr[MAX_FR];
static int g_first, g_count;                          /* images présentes : g_first .. +g_count */
static uint32_t g_seq_first;                          /* numéro absolu de l'image g_first */

static void ring_add(const uint8_t *d, uint32_t len, uint32_t type, long ms)
{
    if (len > RING_SIZE / 2) return;
    if (g_wpos + len > RING_SIZE) g_wpos = 0;
    while (g_count) {                                 /* libère ce que l'écriture va recouvrir */
        uint32_t o = g_fr[g_first].off, l = g_fr[g_first].len;
        int recouvre = !(o + l <= g_wpos || o >= g_wpos + len);
        if (!recouvre && g_count < MAX_FR) break;
        g_first = (g_first + 1) % MAX_FR;
        g_count--;
        g_seq_first++;
    }
    memcpy(g_ring + g_wpos, d, len);
    int i = (g_first + g_count) % MAX_FR;
    g_fr[i].off = g_wpos; g_fr[i].len = len; g_fr[i].type = type; g_fr[i].ms = ms;
    g_count++;
    g_wpos += len;
}

/* ------------------------------------------------------------ envoi réseau */

static int tcp_connect(const char *host, int port, int timeout_s)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = { timeout_s, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) { close(fd); return -1; }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) { close(fd); return -1; }
    return fd;
}

static int send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* ------------------------------------------------------------------- son */

static uint8_t *g_aud;                    /* son en continu : octet n rangé à n % AUD_RING */
static uint64_t g_aud_total;              /* octets reçus depuis le lancement du micro */
static long g_aud_ms;                     /* instant du dernier octet reçu */
static int g_aud_fd = -1;
static pid_t g_aud_pid = -1;

static void audio_off(void)
{
    if (g_aud_pid > 0) { kill(g_aud_pid, SIGTERM); waitpid(g_aud_pid, NULL, 0); }
    if (g_aud_fd >= 0) close(g_aud_fd);
    g_aud_pid = -1; g_aud_fd = -1; g_aud_total = 0;
}

static void audio_on(int gain)
{
    audio_off();
    if (!g_aud && !(g_aud = malloc(AUD_RING))) return;
    int p[2];
    if (pipe(p) < 0) return;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return; }
    if (pid == 0) {
        char g[8];
        snprintf(g, sizeof(g), "%d", gain);
        dup2(p[1], 1);
        close(p[0]); close(p[1]);
        execlp("kmaudio", "kmaudio", "-g", g, "micro", "0", "-", (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    g_aud_fd = p[0]; g_aud_pid = pid;
    LOG("micro en marche (gain %d)", gain);
}

/* instant (ms) de l'octet de son n */
static long aud_ms_de(uint64_t n) { return g_aud_ms - (long)((g_aud_total - n) / AUD_OCT_MS); }

/* ------------------------------------------------- flux RTSP publié (go2rtc) */
/*
 * « rtsp <url> <secondes> » : publie image (H.265) et son (G.711 A-law) vers un serveur RTSP qui
 * accepte les flux poussés (go2rtc : ANNOUNCE, SETUP en TCP entrelacé, RECORD). Les images et le son
 * sont lus dans les mémoires tampon avec un retard fixe : le pré-enregistrement part à vitesse
 * réelle, avec ses vrais écarts. Une nouvelle commande prolonge le flux ; 0 seconde = sans fin ;
 * « rtsp stop » l'arrête. /usr/km/flux on|off est lancé au début et à la fin (Frigate, HA).
 */
#define RTP_MAX    1400
#define RTSP_ATTENTE_MS 11000         /* flux annoncé tout de suite, première image 11 s plus tard : Frigate,
                                         allumé au même moment, se branche sur go2rtc vers 9 s (mesuré) et
                                         abandonne après 10 s sans données */
#define RTSP_PREROLL_MS 3000          /* au moins 3 s avant la détection (images I toutes les 10 s : 3 à 13 s) */
#define FLUX_HOOK  "/usr/km/flux"
/* bases des horodatages RTP : jamais 0 (ffmpeg prend 0 pour « non défini ») */
#define TS_BASE_V  0x10000000u
#define TS_BASE_A  0x20000000u

static int g_rtsp_fd = -1;
static long g_rtsp_off;               /* fin du flux : Frigate éteint (et veille permise) à cet instant */
static int g_rtsp_attente;            /* demandé, Frigate allumé, connexion dans g_rtsp_attente_ms */
static int g_rtsp_pre;                /* 1 : pré-enregistrement (détection) ; 0 : direct, peu de retard */
static long g_rtsp_attente_ms;
static long g_rtsp_idr;               /* direct : attendre l'image I demandée à cet instant (0 : non) */
static int g_rtsp_idr_dem;
static long g_rtsp_req;               /* instant de la demande (référence du pré-enregistrement) */
static char g_rtsp_url[160];
static long g_rtsp_end;               /* fin demandée (0 : sans fin) */
static long g_rtsp_delai;             /* instant d'envoi = instant de capture + délai */
static long g_rtsp_t0;                /* instant de capture de la première image envoyée */
static uint32_t g_rtsp_cur;           /* prochaine image à envoyer (numéro absolu) */
static uint64_t g_rtsp_aud, g_rtsp_aud0;  /* prochain octet de son ; premier envoyé (0 : pas de son) */
static long g_rtsp_aud_ms;                /* instant du premier octet envoyé, relatif à g_rtsp_t0 */
static uint16_t g_rtp_seq[2];
static uint32_t g_rtp_paquets[2], g_rtp_octets[2];
static long g_rtcp_der;               /* dernier rapport RTCP envoyé (0 : aucun) */
static int g_rtsp_cseq;
static char g_session[64];

static void flux_hook(const char *etat)
{
    pid_t p = fork();
    if (p == 0) {
        for (int fd = 3; fd < 64; fd++) close(fd);
        execl(FLUX_HOOK, FLUX_HOOK, etat, (char *)NULL);
        _exit(127);
    }
}

static void b64(const uint8_t *in, size_t n, char *out)
{
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i;
    for (i = 0; i + 2 < n; i += 3) {
        *out++ = T[in[i] >> 2]; *out++ = T[((in[i] & 3) << 4) | (in[i + 1] >> 4)];
        *out++ = T[((in[i + 1] & 15) << 2) | (in[i + 2] >> 6)]; *out++ = T[in[i + 2] & 63];
    }
    if (n - i == 1) { *out++ = T[in[i] >> 2]; *out++ = T[(in[i] & 3) << 4]; *out++ = '='; *out++ = '='; }
    else if (n - i == 2) { *out++ = T[in[i] >> 2]; *out++ = T[((in[i] & 3) << 4) | (in[i + 1] >> 4)]; *out++ = T[(in[i + 1] & 15) << 2]; *out++ = '='; }
    *out = 0;
}

static uint8_t alaw(int16_t pcm)
{
    int s = pcm, sign = (s >> 8) & 0x80, e, m;
    if (sign) s = -s - 1;
    if (s > 32635) s = 32635;
    if (s >= 256) {
        e = 7;
        for (int mask = 0x4000; !(s & mask) && e > 1; mask >>= 1) e--;
        m = (s >> (e + 3)) & 0x0F;
        return (uint8_t)((sign | (e << 4) | m) ^ 0xD5);
    }
    m = s >> 4;
    return (uint8_t)((sign | m) ^ 0xD5);
}

/* NAL suivante d'une unité d'accès Annex B : renvoie son début (après le code) et sa longueur */
static const uint8_t *nal_suivante(const uint8_t *p, const uint8_t *fin, size_t *len, const uint8_t **apres)
{
    while (p + 3 <= fin && !(p[0] == 0 && p[1] == 0 && (p[2] == 1 || (p + 4 <= fin && p[2] == 0 && p[3] == 1)))) p++;
    if (p + 3 > fin) return NULL;
    p += p[2] == 1 ? 3 : 4;
    const uint8_t *q = p;
    while (q + 3 <= fin && !(q[0] == 0 && q[1] == 0 && (q[2] == 1 || (q + 4 <= fin && q[2] == 0 && q[3] == 1)))) q++;
    if (q + 3 > fin) q = fin;
    *len = (size_t)(q - p);
    *apres = q;
    return p;
}

static int rtsp_req(const char *methode, const char *url, const char *entetes, const char *corps, char *rep, size_t nrep)
{
    char req[2048];
    int n = snprintf(req, sizeof(req), "%s %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: kmvideo\r\n%s%s%s",
                     methode, url, ++g_rtsp_cseq, *g_session ? "Session: " : "", g_session, *g_session ? "\r\n" : "");
    if (corps) n += snprintf(req + n, sizeof(req) - n, "Content-Type: application/sdp\r\nContent-Length: %u\r\n", (unsigned)strlen(corps));
    n += snprintf(req + n, sizeof(req) - n, "%s\r\n%s", entetes ? entetes : "", corps ? corps : "");
    if (send_all(g_rtsp_fd, req, (size_t)n) < 0) return -1;
    size_t h = 0;
    while (h < nrep - 1) {                    /* réponse : jusqu'à la ligne vide */
        ssize_t r = recv(g_rtsp_fd, rep + h, 1, 0);
        if (r <= 0) return -1;
        h++;
        if (h >= 4 && !memcmp(rep + h - 4, "\r\n\r\n", 4)) break;
    }
    rep[h] = 0;
    if (strncmp(rep, "RTSP/1.0 200", 12)) { LOG("rtsp %s : %.60s", methode, rep); return -1; }
    const char *se = strstr(rep, "Session:");
    if (se && !*g_session) {
        se += 8;
        while (*se == ' ') se++;
        size_t k = strcspn(se, ";\r\n");
        if (k >= sizeof(g_session)) k = sizeof(g_session) - 1;
        memcpy(g_session, se, k);
        g_session[k] = 0;
    }
    return 0;
}

static int rtp_envoi(int voie, int marque, uint8_t pt, uint32_t ts, const uint8_t *h, size_t nh, const uint8_t *d, size_t nd)
{
    uint8_t e[16];
    size_t len = 12 + nh + nd;
    uint16_t sq = g_rtp_seq[voie]++;
    e[0] = '$'; e[1] = (uint8_t)(voie * 2); e[2] = (uint8_t)(len >> 8); e[3] = (uint8_t)len;
    e[4] = 0x80; e[5] = (uint8_t)((marque ? 0x80 : 0) | pt); e[6] = (uint8_t)(sq >> 8); e[7] = (uint8_t)sq;
    e[8] = (uint8_t)(ts >> 24); e[9] = (uint8_t)(ts >> 16); e[10] = (uint8_t)(ts >> 8); e[11] = (uint8_t)ts;
    e[12] = 0x4B; e[13] = 0x4D; e[14] = 0x30; e[15] = (uint8_t)(0x31 + voie);   /* SSRC « KM0x » */
    if (send_all(g_rtsp_fd, e, 16) < 0) return -1;
    if (nh && send_all(g_rtsp_fd, h, nh) < 0) return -1;
    g_rtp_paquets[voie]++;
    g_rtp_octets[voie] += (uint32_t)(nh + nd);
    return send_all(g_rtsp_fd, d, nd);
}

/* Rapport RTCP « Sender Report » (RFC 3550) sur la voie de contrôle de la piste : relie son
   horloge RTP au temps réel. Sans lui, ffmpeg (Frigate) n'horodate pas un flux à deux pistes. */
static int rtcp_sr(int voie, long now)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint32_t ntp_s = (uint32_t)tv.tv_sec + 2208988800u;
    uint32_t ntp_f = (uint32_t)(((uint64_t)tv.tv_usec << 32) / 1000000);
    long capt = now - g_rtsp_delai - g_rtsp_t0;           /* instant de capture envoyé maintenant */
    uint32_t ts = (voie ? TS_BASE_A : TS_BASE_V) + (uint32_t)(capt * (voie ? 8 : 90));
    uint32_t v[7] = { 0x4B4D3031u + (uint32_t)voie, ntp_s, ntp_f, ts, g_rtp_paquets[voie], g_rtp_octets[voie], 0 };
    uint8_t b[4 + 28];
    b[0] = '$'; b[1] = (uint8_t)(voie * 2 + 1); b[2] = 0; b[3] = 28;
    b[4] = 0x80; b[5] = 200; b[6] = 0; b[7] = 6;           /* V=2, SR, longueur 6 mots */
    for (int k = 0; k < 6; k++) {
        b[8 + 4 * k] = (uint8_t)(v[k] >> 24); b[9 + 4 * k] = (uint8_t)(v[k] >> 16);
        b[10 + 4 * k] = (uint8_t)(v[k] >> 8); b[11 + 4 * k] = (uint8_t)v[k];
    }
    return send_all(g_rtsp_fd, b, sizeof(b));
}

static int rtsp_image(const uint8_t *au, uint32_t len, uint32_t ts)
{
    /* petites unités consécutives (VPS, SPS, PPS, SEI) regroupées dans un paquet d'agrégation
       (type 48, comme ffmpeg) ; grandes unités fragmentées (type 49) ; marque sur la dernière */
    const uint8_t *p = au, *fin = au + len, *apres, *n;
    uint8_t ap[RTP_MAX + 64];
    size_t nap = 0, nl;
    int nb_ap = 0;
    const uint8_t *seule = NULL;
    size_t seule_l = 0;
    while ((n = nal_suivante(p, fin, &nl, &apres))) {
        int derniere = apres >= fin || !nal_suivante(apres, fin, &(size_t){0}, &(const uint8_t *){0});
        if (nl + 2 <= RTP_MAX / 2 && !derniere && nap + 2 + nl <= RTP_MAX) {   /* à regrouper */
            if (!nap) { ap[0] = 48 << 1; ap[1] = 1; nap = 2; }
            ap[nap++] = (uint8_t)(nl >> 8); ap[nap++] = (uint8_t)nl;
            memcpy(ap + nap, n, nl); nap += nl;
            if (!nb_ap++) { seule = n; seule_l = nl; }
            p = apres;
            continue;
        }
        if (nap) {                            /* vide le regroupement avant l'unité suivante */
            int r = nb_ap == 1 ? rtp_envoi(0, 0, 96, ts, NULL, 0, seule, seule_l) : rtp_envoi(0, 0, 96, ts, NULL, 0, ap, nap);
            if (r < 0) return -1;
            nap = 0; nb_ap = 0;
        }
        if (nl <= RTP_MAX) {
            if (rtp_envoi(0, derniere, 96, ts, NULL, 0, n, nl) < 0) return -1;
        } else {                              /* fragmentation (RFC 7798, FU type 49) */
            uint8_t h[3] = { (uint8_t)((n[0] & 0x81) | (49 << 1)), n[1], 0 };
            uint8_t type = (n[0] >> 1) & 0x3F;
            for (size_t o = 2; o < nl; o += RTP_MAX) {
                size_t k = nl - o < RTP_MAX ? nl - o : RTP_MAX;
                h[2] = (uint8_t)((o == 2 ? 0x80 : 0) | (o + k >= nl ? 0x40 : 0) | type);
                if (rtp_envoi(0, derniere && o + k >= nl, 96, ts, h, 3, n + o, k) < 0) return -1;
            }
        }
        p = apres;
    }
    if (nap && (nb_ap == 1 ? rtp_envoi(0, 1, 96, ts, NULL, 0, seule, seule_l) : rtp_envoi(0, 1, 96, ts, NULL, 0, ap, nap)) < 0) return -1;
    return 0;
}

static void rtsp_stop(const char *pourquoi)
{
    if (g_rtsp_fd < 0 && !g_rtsp_attente) return;
    char rep[512];
    if (g_rtsp_fd >= 0 && !pourquoi) rtsp_req("TEARDOWN", g_rtsp_url, NULL, NULL, rep, sizeof(rep));
    if (g_rtsp_fd >= 0) close(g_rtsp_fd);
    g_rtsp_fd = -1;
    g_rtsp_attente = 0;
    /* Frigate éteint 6 s plus tard seulement : son ffmpeg voit la fin du flux et clôt le dernier
       segment (sinon il est tué en cours d'écriture et le segment est perdu) */
    g_rtsp_off = now_ms() + 6000;
    LOG("flux RTSP arrêté%s%s", pourquoi ? " : " : "", pourquoi ? pourquoi : "");
}

static int fr_idx(uint32_t seq) { return (int)((g_first + (seq - g_seq_first)) % MAX_FR); }

/* son depuis l'instant de capture « debut » (ou le plus ancien disponible), horodaté sur la même
   origine que l'image (g_rtsp_t0) */
static void rtsp_son_depuis(long debut)
{
    g_rtsp_aud0 = g_rtsp_aud = 0;
    if (g_aud_fd < 0 || !g_aud_total) return;
    uint64_t a0 = g_aud_total > AUD_RING ? g_aud_total - AUD_RING + 4096 : 0;
    long avant = g_aud_ms - debut;
    if (avant >= 0 && (uint64_t)avant * AUD_OCT_MS < g_aud_total - a0) a0 = g_aud_total - (uint64_t)avant * AUD_OCT_MS;
    g_rtsp_aud = g_rtsp_aud0 = a0 & ~(uint64_t)1;
    g_rtsp_aud_ms = aud_ms_de(g_rtsp_aud0) - g_rtsp_t0;
}

static void rtsp_start(const char *url, int secondes, int pre)
{
    long now = now_ms();
    if (g_rtsp_fd >= 0 || g_rtsp_attente) {   /* déjà en cours : prolonge (ou sans fin) */
        if (secondes <= 0) g_rtsp_end = 0;
        else if (g_rtsp_end && now + secondes * 1000L > g_rtsp_end) g_rtsp_end = now + secondes * 1000L;
        return;
    }
    snprintf(g_rtsp_url, sizeof(g_rtsp_url), "%s", url);
    g_rtsp_off = 0;                           /* nouveau flux avant l'extinction : Frigate reste allumé */
    g_rtsp_req = now;
    g_rtsp_end = secondes > 0 ? now + secondes * 1000L : 0;
    g_rtsp_attente = 1;
    g_rtsp_pre = pre;
    g_rtsp_attente_ms = 0;                    /* connexion tout de suite ; le retard est dans g_rtsp_delai */
    FILE *hf = fopen(HOLD_CLIP, "w");
    if (hf) fclose(hf);
    flux_hook("on");
    LOG("flux RTSP demandé (%s, %s)", secondes > 0 ? "durée limitée" : "sans fin", pre ? "pré-enregistrement" : "direct");
}

/* connexion, une fois Frigate branché : envoi depuis l'image I d'avant la demande */
static void rtsp_connecter(void)
{
    const char *url = g_rtsp_url;
    long now = now_ms(), req = g_rtsp_req;
    g_rtsp_attente = 0;
    char host[64], path[96];
    int port = 554;
    if (sscanf(url, "rtsp://%63[^:/]:%d/%95s", host, &port, path) < 3 &&
        sscanf(url, "rtsp://%63[^/]/%95s", host, path) < 2) { LOG("rtsp : adresse invalide %s", url); return; }
    /* départ : détection, dernière image I d'au moins PREROLL_MS avant la demande (sinon la plus
       ancienne) ; direct, image I la plus récente */
    int start = -1;
    for (int k = 0; k < g_count; k++) {
        int i = (g_first + k) % MAX_FR;
        if (g_fr[i].type != 2) continue;
        if (!g_rtsp_pre) { start = k; continue; }
        if (start < 0 || req - g_fr[i].ms >= RTSP_PREROLL_MS) start = k;
        if (req - g_fr[i].ms < RTSP_PREROLL_MS) break;
    }
    if (start < 0) { ioctl(g_main.fd, VENC_REQ_IDR, &g_main.id); g_rtsp_attente = 1; g_rtsp_req = now; g_rtsp_attente_ms = 1000; return; }   /* réessai dans 1 s */
    const uint8_t *au = g_ring + g_fr[(g_first + start) % MAX_FR].off, *fin = au + g_fr[(g_first + start) % MAX_FR].len, *apres, *n;
    char vps[256] = "", sps[256] = "", pps[256] = "";
    size_t nl;
    for (const uint8_t *p = au; (n = nal_suivante(p, fin, &nl, &apres)); p = apres) {
        int t = (n[0] >> 1) & 0x3F;
        if (nl < 180) b64(n, nl, t == 32 ? vps : t == 33 ? sps : t == 34 ? pps : (char[256]){0});
    }
    if (!*vps || !*sps || !*pps) { LOG("rtsp : VPS/SPS/PPS absents"); g_rtsp_attente = 1; rtsp_stop("image I incomplète"); return; }
    g_rtsp_fd = tcp_connect(host, port, 5);
    if (g_rtsp_fd < 0) { LOG("rtsp %s:%d : %s", host, port, strerror(errno)); g_rtsp_attente = 1; rtsp_stop("serveur injoignable"); return; }
    *g_session = 0;
    g_rtp_paquets[0] = g_rtp_paquets[1] = g_rtp_octets[0] = g_rtp_octets[1] = 0;
    g_rtcp_der = 0;
    char sdp[1024], rep[1024], tr[160], u[200];
    snprintf(sdp, sizeof(sdp),
             "v=0\r\no=- 0 0 IN IP4 0.0.0.0\r\ns=KM01\r\nc=IN IP4 0.0.0.0\r\nt=0 0\r\n"
             "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H265/90000\r\na=fmtp:96 sprop-vps=%s; sprop-sps=%s; sprop-pps=%s\r\na=control:streamid=0\r\n"
             "m=audio 0 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000\r\na=control:streamid=1\r\n", vps, sps, pps);
    int ok = rtsp_req("ANNOUNCE", url, NULL, sdp, rep, sizeof(rep)) == 0;
    for (int v = 0; ok && v < 2; v++) {
        snprintf(u, sizeof(u), "%s/streamid=%d", url, v);
        snprintf(tr, sizeof(tr), "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d;mode=record\r\n", v * 2, v * 2 + 1);
        ok = rtsp_req("SETUP", u, tr, NULL, rep, sizeof(rep)) == 0;
    }
    if (ok) ok = rtsp_req("RECORD", url, "Range: npt=0.000-\r\n", NULL, rep, sizeof(rep)) == 0;
    if (!ok) { close(g_rtsp_fd); g_rtsp_fd = -1; g_rtsp_attente = 1; rtsp_stop("refus du serveur"); return; }
    g_rtsp_cur = g_seq_first + (uint32_t)start;
    g_rtsp_t0 = g_fr[fr_idx(g_rtsp_cur)].ms;
    g_rtsp_delai = now - g_rtsp_t0 + (g_rtsp_pre ? RTSP_ATTENTE_MS : 0);
    /* son dès la connexion (capturé RTSP_ATTENTE_MS avant la première image) : go2rtc ne présente
       un flux aux lecteurs qu'une fois des données reçues ; Frigate se branche pendant ce temps */
    rtsp_son_depuis(g_rtsp_t0 - (g_rtsp_pre ? RTSP_ATTENTE_MS : 0));
    if (!g_rtsp_pre) {                        /* direct : son tout de suite, image I demandée quand Frigate est branché */
        g_rtsp_idr = now + RTSP_ATTENTE_MS;
        g_rtsp_idr_dem = 0;
        g_rtsp_cur = g_seq_first + (uint32_t)g_count;
        g_rtsp_t0 = now;
        g_rtsp_delai = 200;
        rtsp_son_depuis(now - 200);
        LOG("flux RTSP vers %s (direct : image I dans %d ms)", url, RTSP_ATTENTE_MS);
        return;
    }
    LOG("flux RTSP vers %s (retard %ld ms)", url, g_rtsp_delai);
}

/* envoie ce qui est dû : images et son dont l'instant de capture + délai est passé */
static void rtsp_pompe(long now)
{
    if (g_rtsp_attente && now >= g_rtsp_req + g_rtsp_attente_ms) rtsp_connecter();
    if (g_rtsp_fd < 0) return;
    char poubelle[512];                       /* réponses et RTCP du serveur : ignorés */
    while (recv(g_rtsp_fd, poubelle, sizeof(poubelle), MSG_DONTWAIT) > 0) {}
    int attente_idr = 0;
    if (g_rtsp_idr) {                         /* direct : image envoyée à partir de l'image I demandée */
        attente_idr = 1;
        if (now >= g_rtsp_idr) {
            if (!g_rtsp_idr_dem) { ioctl(g_main.fd, VENC_REQ_IDR, &g_main.id); g_rtsp_idr_dem = 1; }
            for (uint32_t k = g_rtsp_cur - g_seq_first; k < (uint32_t)g_count; k++) {
                int i = fr_idx(g_seq_first + k);
                if (g_fr[i].type == 2 && g_fr[i].ms >= g_rtsp_idr) {
                    g_rtsp_cur = g_seq_first + k;
                    g_rtsp_idr = 0;
                    attente_idr = 0;
                    LOG("flux RTSP : départ de l'image sur l'image I");
                    break;
                }
            }
            if (g_rtsp_idr && now > g_rtsp_idr + 3000) { g_rtsp_idr = now; g_rtsp_idr_dem = 0; }   /* pas venue : nouvelle demande */
        }
    }
    if (!attente_idr && g_rtsp_cur - g_seq_first > (uint32_t)g_count && g_rtsp_cur != g_seq_first + (uint32_t)g_count) {
        /* images recouvertes avant envoi : reprise à la prochaine image I */
        uint32_t k;
        for (k = 0; k < (uint32_t)g_count && g_fr[fr_idx(g_seq_first + k)].type != 2; k++) {}
        g_rtsp_cur = g_seq_first + k;
    }
    if (!g_rtcp_der || now - g_rtcp_der >= 1000) {
        if (rtcp_sr(0, now) < 0 || (g_rtsp_aud && rtcp_sr(1, now) < 0)) { rtsp_stop("connexion rompue"); return; }
        g_rtcp_der = now;
    }
    while (!attente_idr && g_rtsp_cur - g_seq_first < (uint32_t)g_count) {
        int i = fr_idx(g_rtsp_cur);
        if (now < g_fr[i].ms + g_rtsp_delai) break;
        if (rtsp_image(g_ring + g_fr[i].off, g_fr[i].len, TS_BASE_V + (uint32_t)((g_fr[i].ms - g_rtsp_t0) * 90)) < 0) { rtsp_stop("connexion rompue"); return; }
        g_rtsp_cur++;
    }
    if (g_aud_fd >= 0 && !g_rtsp_aud && g_aud_total >= 320) {   /* micro démarré après le flux */
        g_rtsp_aud = g_rtsp_aud0 = g_aud_total & ~(uint64_t)1;
        g_rtsp_aud_ms = aud_ms_de(g_rtsp_aud0) - g_rtsp_t0;
    }
    if (g_aud_fd >= 0 && g_rtsp_aud) {
        if (g_aud_total > AUD_RING && g_rtsp_aud < g_aud_total - AUD_RING) g_rtsp_aud = g_aud_total - AUD_RING / 2;
        uint8_t a[160];
        while (g_rtsp_aud + 320 <= g_aud_total && now >= aud_ms_de(g_rtsp_aud) + g_rtsp_delai) {
            for (int k = 0; k < 160; k++) {
                uint32_t o = (uint32_t)((g_rtsp_aud + 2 * k) % AUD_RING);
                a[k] = alaw((int16_t)(g_aud[o] | (g_aud[(o + 1) % AUD_RING] << 8)));
            }
            uint32_t ts = TS_BASE_A + (uint32_t)(g_rtsp_aud_ms * 8 + (long)((g_rtsp_aud - g_rtsp_aud0) / 2));
            if (rtp_envoi(1, 0, 8, ts, NULL, 0, a, 160) < 0) { rtsp_stop("connexion rompue"); return; }
            g_rtsp_aud += 320;
        }
    }
    if (g_rtsp_end && now >= g_rtsp_end + g_rtsp_delai) rtsp_stop(NULL);
}

/* ------------------------------------------------------------ clip local */
/*
 * « clip <secondes> <base> » : image (<base>.h265, H.265 brut) et son (<base>.wav, PCM 8 kHz) depuis
 * l'image I d'au moins RTSP_PREROLL_MS avant la demande ; une nouvelle demande pendant le clip le
 * prolonge (CLIP_MAX_S au plus). Écrits sous .part, renommés à la fin (leur présence signale la fin).
 */
static FILE *g_clip, *g_clip_wav;
static long g_clip_end, g_clip_debut, g_clip_t0;
static uint64_t g_clip_aud;
static uint32_t g_clip_aud_n;
static char g_clip_base[150];

static void wr32le(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static void clip_wav_entete(FILE *f, uint32_t n)
{
    uint8_t h[44] = "RIFF\0\0\0\0WAVEfmt \x10\0\0\0\x01\0\x01\0\x40\x1f\0\0\x80\x3e\0\0\x02\0\x10\0data";
    wr32le(h + 4, 36 + n);
    wr32le(h + 40, n);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, 44, f);
}

static void clip_start(int secondes, const char *base)
{
    long now = now_ms();
    if (g_clip) {                                       /* nouvelle détection : prolonge */
        long fin = now + secondes * 1000L;
        if (fin > g_clip_debut + CLIP_MAX_S * 1000L) fin = g_clip_debut + CLIP_MAX_S * 1000L;
        if (fin > g_clip_end) g_clip_end = fin;
        return;
    }
    char t[170];
    snprintf(g_clip_base, sizeof(g_clip_base), "%s", base);
    snprintf(t, sizeof(t), "%s.h265.part", base);
    g_clip = fopen(t, "wb");
    if (!g_clip) { LOG("%s : %s", t, strerror(errno)); return; }
    int start = -1, n = 0;
    for (int k = 0; k < g_count; k++) {
        int i = (g_first + k) % MAX_FR;
        if (g_fr[i].type != 2) continue;
        if (start < 0 || now - g_fr[i].ms >= RTSP_PREROLL_MS) start = k;
        if (now - g_fr[i].ms < RTSP_PREROLL_MS) break;
    }
    g_clip_t0 = start >= 0 ? g_fr[(g_first + start) % MAX_FR].ms : now;
    if (start >= 0)
        for (int k = start; k < g_count; k++, n++) {
            int i = (g_first + k) % MAX_FR;
            fwrite(g_ring + g_fr[i].off, 1, g_fr[i].len, g_clip);
        }
    g_clip_wav = NULL;
    g_clip_aud_n = 0;
    if (g_aud_fd >= 0 && g_aud_total) {
        snprintf(t, sizeof(t), "%s.wav.part", base);
        if ((g_clip_wav = fopen(t, "wb"))) {
            clip_wav_entete(g_clip_wav, 0);
            uint64_t a0 = g_aud_total > AUD_RING ? g_aud_total - AUD_RING + 4096 : 0;
            long avant = g_aud_ms - g_clip_t0;
            if (avant >= 0 && (uint64_t)avant * AUD_OCT_MS < g_aud_total - a0) a0 = g_aud_total - (uint64_t)avant * AUD_OCT_MS;
            g_clip_aud = a0 & ~(uint64_t)1;
        }
    }
    g_clip_debut = now;
    g_clip_end = now + secondes * 1000L;
    FILE *hf = fopen(HOLD_CLIP_SD, "w");
    if (hf) fclose(hf);
    LOG("clip %d s vers %s (%d images déjà en mémoire%s)", secondes, base, n, g_clip_wav ? ", avec son" : "");
}

/* son du clip : tout ce qui est en mémoire depuis le dernier envoi */
static void clip_son(void)
{
    if (!g_clip_wav) return;
    if (g_aud_total > AUD_RING && g_clip_aud < g_aud_total - AUD_RING) g_clip_aud = g_aud_total - AUD_RING / 2;
    while (g_clip_aud < g_aud_total) {
        uint32_t o = (uint32_t)(g_clip_aud % AUD_RING), l = (uint32_t)(g_aud_total - g_clip_aud);
        if (o + l > AUD_RING) l = AUD_RING - o;
        fwrite(g_aud + o, 1, l, g_clip_wav);
        g_clip_aud += l;
        g_clip_aud_n += l;
    }
}

static void clip_finish(void)
{
    char a[170], b[170];
    if (!g_clip) return;
    fclose(g_clip);
    g_clip = NULL;
    snprintf(a, sizeof(a), "%s.h265.part", g_clip_base);
    snprintf(b, sizeof(b), "%s.h265", g_clip_base);
    rename(a, b);
    if (g_clip_wav) {
        clip_son();
        clip_wav_entete(g_clip_wav, g_clip_aud_n);
        fclose(g_clip_wav);
        g_clip_wav = NULL;
        snprintf(a, sizeof(a), "%s.wav.part", g_clip_base);
        snprintf(b, sizeof(b), "%s.wav", g_clip_base);
        rename(a, b);
    }
    sync();
    unlink(HOLD_CLIP_SD);
    LOG("clip terminé : %s", g_clip_base);
}

/* ------------------------------------------------------------- photo JPEG */

static struct chn g_jpg = { -1, 1, NULL, 0, 0 };
static uint8_t g_bind[20];
static int g_jpg_hi = 0;

static void jpeg_close(void)
{
    if (g_jpg.base && g_jpg.base != MAP_FAILED) munmap(g_jpg.base, g_jpg.taille);
    if (g_jpg.fd >= 0) close(g_jpg.fd);
    g_jpg.fd = -1; g_jpg.base = NULL; g_jpg.taille = 0;
}

static int jpeg_init(uint16_t w, uint16_t h, uint8_t vi)
{
    uint8_t q[84] = {0}, cr[100] = {0};
    uint32_t qw[21], n, i, isz = 0, esz, prof = 0x4000000, un = 1, chn = 1, fps = 15;
    uint16_t qp = 30, s1 = 100, s2 = 50;
    jpeg_close();
    if (venc_open() < 0) return -1;
    memcpy(q, &prof, 4); memcpy(q + 4, &un, 4);
    memcpy(q + 8, &w, 2); memcpy(q + 10, &h, 2);
    q[0x0C] = 1; q[0x1C] = 1;
    if (ioctl(g_venc, VENC_DMA_QUERY, q) < 0) return -1;
    memcpy(qw, q, sizeof(qw));
    for (n = qw[0], i = 1; i <= n && i < 21; i++) isz += (qw[i] + 31) & ~31u;
    isz = (isz + 31) & ~31u;
    esz = (uint32_t)w * h > 230400 ? (((uint32_t)w * h * 3 / 8) + 31) & ~31u : 0x20000;

    g_jpg.fd = open("/dev/venc-chn1", O_RDWR);
    if (g_jpg.fd < 0) return -1;
    struct pool pi = { 1, 0, 0, 0, 0, 0, 0, isz }, pe = { 1, 1, 0, 0, 0, 0, 0, esz };
    if (ioctl(g_jpg.fd, VENC_POOL, &pi) < 0 || ioctl(g_jpg.fd, VENC_POOL, &pe) < 0) { jpeg_close(); return -1; }
    g_jpg.kva = pe.kva; g_jpg.taille = pe.taille;
    g_jpg.base = mmap(NULL, pe.taille, PROT_READ, MAP_SHARED, g_jpg.fd, 0);
    if (g_jpg.base == MAP_FAILED) { jpeg_close(); return -1; }

    memcpy(cr, &chn, 4); memcpy(cr + 4, &prof, 4); memcpy(cr + 8, &un, 4);
    memcpy(cr + 0x0C, &w, 2); memcpy(cr + 0x0E, &h, 2);
    memcpy(cr + 0x18, &qp, 2); memcpy(cr + 0x36, &s1, 2); memcpy(cr + 0x38, &s2, 2);
    if (ioctl(g_jpg.fd, VENC_CREATE, cr) < 0) { jpeg_close(); return -1; }

    memcpy(g_bind, &chn, 4); g_bind[4] = vi; g_bind[5] = 0;
    memcpy(g_bind + 8, &fps, 4); memcpy(g_bind + 12, &un, 4); memcpy(g_bind + 16, &un, 4);
    return 0;
}

static int jpeg_snap_once(const char *path)
{
    struct trame t;
    const uint8_t *d;
    int ok = 0;
    if (g_jpg.fd < 0) return -1;
    if (ioctl(g_jpg.fd, VENC_BIND, g_bind) < 0) { LOG("BIND JPEG (vi%u) : %s", g_bind[4], strerror(errno)); return -1; }
    ioctl(g_jpg.fd, VENC_START, &g_jpg.id);
    for (int i = 0; i < 100 && !ok; i++) {
        if (!chn_get(&g_jpg, &t, &d)) { usleep(10000); continue; }
        char tmp[200];
        snprintf(tmp, sizeof(tmp), "%s.part", path);
        FILE *o = fopen(tmp, "wb");
        if (o) { fwrite(d, 1, t.len, o); fclose(o); rename(tmp, path); ok = 1; }
        ioctl(g_jpg.fd, VENC_REL_STREAM, &t);
    }
    ioctl(g_jpg.fd, VENC_STOP, &g_jpg.id);
    ioctl(g_jpg.fd, VENC_UNBIND, &g_jpg.id);
    return ok ? 0 : -1;
}

static int jpeg_snap(const char *path)
{
    if (jpeg_snap_once(path) == 0) {
        LOG("photo %s : %s", g_jpg_hi ? "2560x1440" : "800x448", path);
        return 0;
    }
    /* Repli automatique sur VI 1 (800×448) si VI 0 échoue au BIND ou à la capture */
    if (g_jpg_hi) {
        LOG("repli JPEG 800x448 (VI 1)");
        g_jpg_hi = 0;
        if (jpeg_init(800, 448, 1) == 0 && jpeg_snap_once(path) == 0) {
            LOG("photo 800x448 : %s", path);
            return 0;
        }
    }
    LOG("photo : échec (%s)", path);
    return -1;
}

/* ------------------------------------------------------- horodatage (OSD)
 * Incrustation par le post-traitement du noyau (ak_pp), protocole de l'app.out d'origine
 * (libmpi_osd, ak_vpss_osd_set_param) : voir firmware/kmosd/kmosd.c. Mémoire par /dev/ion (trois
 * tampons à la suite), commandes sur /dev/pp-0-0-0 (flux principal, donc vidéo, clips et photos).
 * /dev/pp-0-0-0 n'est JAMAIS refermé : en démarrage rapide, sa fermeture démonte la chaîne vidéo.
 * 4 bits par point (indices de palette : 0 transparent, 1 blanc, 2 noir) ; échelle paire, donc
 * chaque octet porte deux points identiques. Heure locale (TZ), rafraîchie chaque seconde.
 */
/* police 8×16 du noyau Linux (drivers/video/console/font_8x16.c, GPL-2.0), caractères "0123456789/:- " */
static const char OSD_CAR[] = "0123456789/:- ";
static const uint8_t OSD_POLICE[14][16] = {
    { 0x00, 0x00, 0x38, 0x6c, 0xc6, 0xc6, 0xd6, 0xd6, 0xc6, 0xc6, 0x6c, 0x38, 0x00, 0x00, 0x00, 0x00 },   /* '0' */
    { 0x00, 0x00, 0x18, 0x38, 0x78, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x7e, 0x00, 0x00, 0x00, 0x00 },   /* '1' */
    { 0x00, 0x00, 0x7c, 0xc6, 0x06, 0x0c, 0x18, 0x30, 0x60, 0xc0, 0xc6, 0xfe, 0x00, 0x00, 0x00, 0x00 },   /* '2' */
    { 0x00, 0x00, 0x7c, 0xc6, 0x06, 0x06, 0x3c, 0x06, 0x06, 0x06, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00 },   /* '3' */
    { 0x00, 0x00, 0x0c, 0x1c, 0x3c, 0x6c, 0xcc, 0xfe, 0x0c, 0x0c, 0x0c, 0x1e, 0x00, 0x00, 0x00, 0x00 },   /* '4' */
    { 0x00, 0x00, 0xfe, 0xc0, 0xc0, 0xc0, 0xfc, 0x06, 0x06, 0x06, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00 },   /* '5' */
    { 0x00, 0x00, 0x38, 0x60, 0xc0, 0xc0, 0xfc, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00 },   /* '6' */
    { 0x00, 0x00, 0xfe, 0xc6, 0x06, 0x06, 0x0c, 0x18, 0x30, 0x30, 0x30, 0x30, 0x00, 0x00, 0x00, 0x00 },   /* '7' */
    { 0x00, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0x7c, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00 },   /* '8' */
    { 0x00, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0x7e, 0x06, 0x06, 0x06, 0x0c, 0x78, 0x00, 0x00, 0x00, 0x00 },   /* '9' */
    { 0x00, 0x00, 0x00, 0x00, 0x02, 0x06, 0x0c, 0x18, 0x30, 0x60, 0xc0, 0x80, 0x00, 0x00, 0x00, 0x00 },   /* '/' */
    { 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00 },   /* ':' */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfe, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },   /* '-' */
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },   /* ' ' */
};

#define PP_IOC        0xc0cc5616u
#define OSD_PALETTE   0x40045001u
#define OSD_ZONE      0x40045003u
#define OSD_AFFICHER  0x40045004u
#define OSD_SUIVANT   0x80045005u
#define ION_ALLOC     0xc01c4900u
#define ION_SHARE     0xc0084904u
#define OSD_NCAR      19                 /* « 14/12/2026 08:57:03 » */
#define OSD_COL       (OSD_NCAR * 8 + 2) /* cases de la grille de police, bord compris */
#define OSD_LIG       (16 + 2)

struct osd_zone {
    uint32_t sous_canal, region, un, taille;
    uint16_t x, y, l, h;
    uint32_t format;
    uint16_t bpp, pad;
    uint32_t phys, virt;
    uint8_t reste[0x80 - 0x28];
};

static int g_pp = -1, g_osd = 0, g_osd_e = 2;
static uint8_t *g_osd_mem, *g_osd_cur;
static uint32_t g_osd_phys, g_osd_taille;
static struct osd_zone g_osd_z;
static time_t g_osd_t;

static int pp_cmd(uint32_t cmd, void *p)
{
    uint8_t b[0xcc];
    memset(b, 0, sizeof b);
    uint32_t un = 1;
    memcpy(b, &un, 4);
    memcpy(b + 0x2c, &cmd, 4);
    memcpy(b + 0x30, &p, sizeof p);
    return ioctl(g_pp, PP_IOC, b);
}

static uint32_t ayuv(unsigned a, int r, int g, int b)
{
    int y = (r * 0x132 + g * 0x259 + b * 0x75) >> 10;
    int u = ((-0xad * r - 0x153 * g + 0x200 * b) >> 10) + 128;
    int v = ((0x200 * r - 0x1ad * g - 0x53 * b) >> 10) + 128;
    y = y > 255 ? 255 : y; u = u < 0 ? 0 : u > 255 ? 255 : u; v = v < 0 ? 0 : v > 255 ? 255 : v;
    return (uint32_t)a << 24 | (uint32_t)y << 16 | (uint32_t)u << 8 | (uint32_t)v;
}

/* tampon suivant (le noyau affiche l'autre) */
static int osd_suivant(void)
{
    struct osd_zone s;
    memset(&s, 0, sizeof s);
    s.sous_canal = 0;
    if (pp_cmd(OSD_SUIVANT, &s) < 0 || s.phys < g_osd_phys || s.phys + g_osd_taille > g_osd_phys + 3 * g_osd_taille) {
        LOG("osd : tampon suivant : %s", strerror(errno));
        return -1;
    }
    g_osd_cur = g_osd_mem + (s.phys - g_osd_phys);
    g_osd_z.phys = s.phys;
    g_osd_z.virt = s.virt;
    return 0;
}

static int osd_init(int e)
{
    if (g_pp >= 0) return 0;
    int l = OSD_COL * e, h = OSD_LIG * e;
    g_osd_taille = (uint32_t)l * h / 2;
    int ion = open("/dev/ion", O_RDWR);
    if (ion < 0) { LOG("osd : /dev/ion : %s", strerror(errno)); return -1; }
    struct { uint32_t len, align, heaps, flags, handle, phys, res; } al = { 3 * g_osd_taille, 0x20, 0xff, 3, 0, 0, 0 };
    struct { uint32_t handle; int fd; } sh;
    if (ioctl(ion, ION_ALLOC, &al) < 0) { LOG("osd : ion : %s", strerror(errno)); close(ion); return -1; }
    sh.handle = al.handle; sh.fd = -1;
    if (ioctl(ion, ION_SHARE, &sh) < 0) { LOG("osd : ion : %s", strerror(errno)); close(ion); return -1; }
    g_osd_mem = mmap(NULL, 3 * g_osd_taille, PROT_READ | PROT_WRITE, MAP_SHARED, sh.fd, 0);
    if (g_osd_mem == MAP_FAILED) { LOG("osd : mmap : %s", strerror(errno)); close(ion); return -1; }
    memset(g_osd_mem, 0, 3 * g_osd_taille);
    g_osd_phys = al.phys;
    g_pp = open("/dev/pp-0-0-0", O_RDWR);         /* jamais refermé (voir plus haut) */
    if (g_pp < 0) { LOG("osd : /dev/pp-0-0-0 : %s", strerror(errno)); return -1; }
    uint32_t pal[32] = {0};
    pal[1] = ayuv(0xff, 255, 255, 255);
    pal[2] = ayuv(0xff, 0, 0, 0);
    memset(&g_osd_z, 0, sizeof g_osd_z);
    g_osd_z.un = 1; g_osd_z.taille = 3 * g_osd_taille;
    g_osd_z.x = 32; g_osd_z.y = 32; g_osd_z.l = (uint16_t)l; g_osd_z.h = (uint16_t)h;
    g_osd_z.format = 2; g_osd_z.bpp = 2;
    g_osd_z.phys = g_osd_phys; g_osd_z.virt = (uint32_t)(uintptr_t)g_osd_mem;
    if (pp_cmd(OSD_PALETTE, pal) < 0 || pp_cmd(OSD_ZONE, &g_osd_z) < 0) { LOG("osd : zone : %s", strerror(errno)); return -1; }
    g_osd_z.taille = g_osd_taille;
    g_osd_e = e;
    if (osd_suivant() < 0) return -1;
    LOG("osd : zone %dx%d en (32,32), échelle %d", l, h, e);
    return 0;
}

/* dessine le texte (vide : zone transparente) dans le tampon courant, l'affiche, prend le suivant */
static void osd_dessiner(const char *texte)
{
    static uint8_t g[OSD_LIG][OSD_COL];
    int e = g_osd_e, l = OSD_COL * e;
    memset(g, 0, sizeof g);
    for (int c = 0; texte[c] && c < OSD_NCAR; c++) {
        const char *k = strchr(OSD_CAR, texte[c]);
        if (!k) continue;
        const uint8_t *gl = OSD_POLICE[k - OSD_CAR];
        for (int j = 0; j < 16; j++)
            for (int i = 0; i < 8; i++)
                if (gl[j] & (0x80 >> i)) g[1 + j][1 + c * 8 + i] = 1;
    }
    for (int j = 0; j < OSD_LIG; j++)               /* contour noir autour du blanc */
        for (int i = 0; i < OSD_COL; i++) {
            if (g[j][i] == 1) continue;
            for (int dj = -1; dj <= 1 && !g[j][i]; dj++)
                for (int di = -1; di <= 1; di++) {
                    int y = j + dj, x = i + di;
                    if (y >= 0 && y < OSD_LIG && x >= 0 && x < OSD_COL && g[y][x] == 1) { g[j][i] = 2; break; }
                }
        }
    for (int j = 0; j < OSD_LIG * e; j++) {
        uint8_t *ligne = g_osd_cur + (size_t)j * (l / 2);
        for (int i = 0; i < OSD_COL; i++) {
            uint8_t v = g[j / e][i];
            memset(ligne + i * e / 2, v | v << 4, (size_t)e / 2);
        }
    }
    if (pp_cmd(OSD_AFFICHER, &g_osd_z) < 0) { LOG("osd : affichage : %s", strerror(errno)); return; }
    osd_suivant();
}

static void osd_tick(void)
{
    if (g_pp < 0 || !g_osd) return;
    time_t t = time(NULL);
    if (t == g_osd_t) return;
    g_osd_t = t;
    struct tm tm;
    char txt[32];
    localtime_r(&t, &tm);
    if (tm.tm_year < 124) { osd_dessiner(""); return; }        /* heure pas encore réglée */
    strftime(txt, sizeof txt, "%d/%m/%Y %H:%M:%S", &tm);
    osd_dessiner(txt);
}

static void osd_commande(int on, int e)
{
    if (on) {
        if (osd_init(e == 4 ? 4 : 2) < 0) return;
        g_osd = 1; g_osd_t = 0;
        osd_tick();
    } else if (g_pp >= 0) {
        g_osd = 0;
        osd_dessiner("");
    }
}

/* --------------------------------------------------------------- service */

static void commande(char *ligne)
{
    char path[150];
    int s;
    ligne[strcspn(ligne, "\r\n")] = 0;
    if (sscanf(ligne, "snap %149s", path) == 1) {
        jpeg_snap(path);
    } else if (sscanf(ligne, "clip %d %149s", &s, path) == 2) {
        clip_start(s > 0 && s <= CLIP_MAX_S ? s : 60, path);
    } else if (sscanf(ligne, "rtsp fin %d", &s) == 1) {   /* fin d'un flux sans fin (éveil continu) */
        if ((g_rtsp_fd >= 0 || g_rtsp_attente) && !g_rtsp_end) g_rtsp_end = now_ms() + (s > 0 ? s : 1) * 1000L;
    } else if (sscanf(ligne, "rtsp %149s %d", path, &s) == 2) {
        rtsp_start(path, s >= 0 && s <= CLIP_MAX_S ? s : 60, strstr(ligne, " pre") != NULL);
    } else if (!strcmp(ligne, "audio off")) {
        audio_off();
        LOG("micro arrêté");
    } else if (sscanf(ligne, "audio on %d", &s) == 1 || !strcmp(ligne, "audio on")) {
        audio_on(strcmp(ligne, "audio on") ? s : 5);
    } else if (sscanf(ligne, "osd on %d", &s) == 1 || !strcmp(ligne, "osd on")) {
        osd_commande(1, strcmp(ligne, "osd on") ? s : 2);
    } else if (!strcmp(ligne, "osd off")) {
        osd_commande(0, 0);
    } else if (*ligne) {
        LOG("commande inconnue : %s", ligne);
    }
}

static int daemon_main(void)
{
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    if (venc_open() < 0) { LOG("/dev/venc : %s", strerror(errno)); return 1; }
    if (chn_attach(&g_main, 0) < 0) { LOG("canal du démarrage rapide absent (venc-chn0)"); return 1; }
    if (jpeg_init(2560, 1440, 0) == 0) {
        g_jpg_hi = 1;
    } else if (jpeg_init(800, 448, 1) < 0) {
        LOG("encodeur JPEG indisponible : %s", strerror(errno));
    }
    g_ring = malloc(RING_SIZE);
    if (!g_ring) { LOG("mémoire"); return 1; }
    unlink(FIFO);
    mkfifo(FIFO, 0600);
    int ff = open(FIFO, O_RDWR | O_NONBLOCK);
    if (ff < 0) { LOG("%s : %s", FIFO, strerror(errno)); return 1; }
    LOG("prêt : pool du flux %u octets, photo %s", g_main.taille,
        g_jpg.fd >= 0 ? (g_jpg_hi ? "2560x1440" : "800x448") : "non");

    char buf[512];
    size_t have = 0;
    long dernier = now_ms();
    for (;;) {
        struct trame t;
        const uint8_t *d;
        int n = 0;
        while (n < 30 && chn_get(&g_main, &t, &d)) {
            long tm = now_ms();
            ring_add(d, t.len, t.type, tm);
            if (g_clip) fwrite(d, 1, t.len, g_clip);
            ioctl(g_main.fd, VENC_REL_STREAM, &t);
            n++;
            dernier = now_ms();
        }
        if (g_aud_fd >= 0) {                           /* son : mémoire tampon et clip en cours */
            uint8_t ab[2048];
            ssize_t r;
            while ((r = read(g_aud_fd, ab, sizeof(ab))) > 0) {
                g_aud_ms = now_ms();
                for (ssize_t k = 0; k < r; ) {
                    uint32_t o = (uint32_t)(g_aud_total % AUD_RING), l = (uint32_t)(r - k);
                    if (o + l > AUD_RING) l = AUD_RING - o;
                    memcpy(g_aud + o, ab + k, l);
                    g_aud_total += l;
                    k += l;
                }
                clip_son();
            }
            if (r == 0) { LOG("micro : kmaudio arrêté"); audio_off(); }
        }
        long now = now_ms();
        rtsp_pompe(now);
        if (g_rtsp_off && now >= g_rtsp_off) { g_rtsp_off = 0; unlink(HOLD_CLIP); flux_hook("off"); }
        while (waitpid(-1, NULL, WNOHANG) > 0) {}     /* crochets /usr/km/flux terminés */
        if (g_clip && now >= g_clip_end) clip_finish();
        if (now - dernier > 5000) { LOG("aucune image depuis 5 s"); dernier = now; }
        osd_tick();

        struct pollfd pf = { ff, POLLIN, 0 };
        if (poll(&pf, 1, n || g_rtsp_fd >= 0 ? (n ? 0 : 5) : 20) > 0) {
            ssize_t r = read(ff, buf + have, sizeof(buf) - 1 - have);
            if (r > 0) {
                have += (size_t)r;
                buf[have] = 0;
                char *nl;
                while ((nl = strchr(buf, '\n'))) {
                    *nl = 0;
                    commande(buf);
                    size_t used = (size_t)(nl + 1 - buf);
                    memmove(buf, nl + 1, have - used + 1);
                    have -= used;
                }
                if (have >= sizeof(buf) - 1) have = 0;
            }
        }
    }
}

/* ------------------------------------------------------------ essais seuls */

static int grab(int secondes, const char *fichier)
{
    struct chn v;
    struct trame t;
    const uint8_t *d;
    if (venc_open() < 0 || chn_attach(&v, 0) < 0) { perror("venc-chn0"); return 1; }
    while (chn_get(&v, &t, &d)) ioctl(v.fd, VENC_REL_STREAM, &t);
    ioctl(v.fd, VENC_REQ_IDR, &v.id);
    FILE *out = fopen(fichier, "wb");
    if (!out) { perror(fichier); return 1; }
    long fin = now_ms() + secondes * 1000L;
    int n = 0, go = 0;
    while (now_ms() < fin) {
        if (!chn_get(&v, &t, &d)) { usleep(10000); continue; }
        if (t.type == 2) go = 1;
        if (go) { fwrite(d, 1, t.len, out); n++; }
        ioctl(v.fd, VENC_REL_STREAM, &t);
    }
    fclose(out);
    printf("%d images\n", n);
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc == 2 && !strcmp(argv[1], "daemon")) return daemon_main();
    if (argc == 4 && !strcmp(argv[1], "grab")) return grab(atoi(argv[2]), argv[3]);
    if (argc == 6 && !strcmp(argv[1], "snap")) {
        if (jpeg_init(atoi(argv[2]), atoi(argv[3]), atoi(argv[4])) < 0) { perror("jpeg_init"); return 1; }
        return jpeg_snap_once(argv[5]) < 0;
    }
    fprintf(stderr, "kmvideo daemon | grab <s> <f.h265> | snap <l> <h> <vi> <f.jpg>\n");
    return 2;
}
