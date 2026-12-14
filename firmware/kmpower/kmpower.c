/*
 * kmpower — démon d'alimentation de la caméra solaire KM01 (AK3918AV100 + AIC8800M40B).
 *
 * Remplace la partie « batterie » de app.out : parle au MCU intégré à la puce Wi-Fi
 * (protocole LPCM, canal 1 des trames DEVMSG) et aux messages Wi-Fi « PT » (canal 2).
 * Formats : docs/protocole-mcu.md et docs/veille-et-reveil-wifi.md.
 *
 * Envoi  : ioctl SIOCDEVPRIVATE+2 (0x89F2) sur wlan0, commande 21 :
 *          "21\0" "cmd_trans_data" "000266" "01" LL "<longueur>" <trame DEVMSG> "\0"
 * Retour : /dev/aic_cdev, SIGIO, lecture de 0x410 octets, acquittement par 4 octets nuls.
 *
 * Usage :
 *   kmpower selftest              trames d'exemple (aucun matériel)
 *   kmpower listen                affiche tout ce que la puce envoie
 *   kmpower reason|power|version|rtc|dbg
 *   kmpower lpcm <code> [hex] [ack]   message LPCM brut
 *   kmpower pt <id> [hex]             message PT brut
 *   kmpower wifi <ssid> <psk>     associe la puce (elle garde l'association pendant la veille)
 *   kmpower stdb                  mise en veille immédiate
 *   kmpower run [-t s1,s2..] [-p 0|1] [-m min] [-M max] [-w wifi.conf] [-P seuil] [-C cloud.conf]
 *               [-r s]          démon (-r : réveil de reprise quand le serveur de maintien manque, 600 s)
 *
 * Démon : au réveil, lit la cause et la batterie, configure wlan0 quand la puce donne
 * l'IP, envoie HEARTBEAT toutes les 3 s, lance /etc/km/event pour chaque événement,
 * reste éveillé tant qu'un script tourne, qu'un fichier existe dans /run/km/hold/
 * ou que la durée minimale n'est pas écoulée, puis suit la séquence de veille d'app.out.
 * Sans IP au bout de 8 s, il associe la puce avec le SSID et la clé de -w (toutes les 60 s ensuite).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>

#define IFNAME          "wlan0"
#define IOCTL_CUST      0x89F2
#define CDEV            "/dev/aic_cdev"
#define EVENT_HOOK      "/usr/km/event"
#define HOLD_DIR        "/var/run/km/hold"
#define STATE_DIR       "/var/run/km"
#define CMD_FIFO        "/var/run/km/power.cmd"   /* pir on|off, pir_sens <n>, dbg, max <s>, reveil <s>, led add|del <n> */
#define ECO_VOLT_MV     3650    /* seuil mode économie (~15 % Li-ion hors USB) */
#define WIFI_CONF       "/usr/km/wifi.conf"     /* SSID=… PSK=… */

#define FRAME_MAX       100     /* taille de trame fixée par NK_LOS2UWLAN_Init */
#define FRAG_MAX        (FRAME_MAX - 16)
#define CH_CTRL         0
#define CH_LPCM         1
#define CH_PT           2

/* LPCM */
enum {
    L_STDB = 0x00, L_GET_WAKUP_RESON = 0x01, L_HEARTBEAT = 0x02, L_FACTORYRST = 0x03,
    L_KEY = 0x04, L_PIR = 0x05, L_ADD_LED = 0x06, L_DEL_LED = 0x07, L_GET_POWER_INF = 0x08,
    L_POWER_INF = 0x09, L_SET_PIR_SENS = 0x0a, L_GET_PIR_SENS = 0x0b, L_DISABLE_PIR = 0x0c,
    L_ENABLE_PIR = 0x0d, L_GET_PIR_EN = 0x0e, L_GET_SYS_CFG = 0x12, L_SYS_RESET = 0x13,
    L_PRINTF = 0x14, L_POWER_OFF = 0x17, L_LOW_BAT_ALA = 0x1a, L_SET_WAKUP_TIME = 0x1b,
    L_TOGGLE_EXCEPTION_CHECK = 0x20, L_RMT_CONNECTION = 0x21, L_IS_BATMETER_NORMAL = 0x23, L_SET_P2P_STATUS = 0x24,
    L_GET_DBG_INFO = 0x26, L_TEST_REQ = 0x29, L_TEST_RES = 0x2a, L_GET_SYS_CFG_VER = 0x34,
    L_LIB_VER = 0x36, L_LOW_BAT_ALA_ACK = 0x37, L_SET_SYS_CFG_RSLT = 0x38,
    L_GET_BATTERY_STA = 0x39, L_PLAY_POWER_OFF_SOUND = 0x41, L_FULL_BAT_ALA = 0x6b,
    L_FULL_BAT_ALA_ACK = 0x6c,
};
/* PT (canal 2) */
enum {
    P_SET_WAKEUP_DATA = 0x0a, P_GET_VERSION = 0x0b, P_VERSION = 0x0c, P_SET_PAIR_INFO = 0x11, P_SET_RTC = 0x13,
    P_GET_RTC = 0x14, P_RTC_TIME = 0x15, P_P2P_STATUS = 0x1d, P_P2P_TURN = 0x1e, P_P2P_RESOLV_REQ = 0x1f, P_SET_P2P_PARAM = 0x1c, P_P2P_SYNC_TIME = 0x23,
    P_GET_NET_STATUS = 0x28, P_NET_STATUS = 0x29, P_GET_RSSI = 0x21, P_GET_DNS = 0x4b, P_DNS_INFO = 0x4c,
};

static const char *wake_names[] = {
    "Pir", "Key", "ExtPowerIn", "Rmt", "PowerOn", "PowerOff", "ExceptRst", "FactReset",
    "AliveBatRecover", "LowBatAlarm", "Rtc", "NetExcept", "DvSw", "EnterFt", "ForceDelAllCfg",
    "NoAliveParam", "PowerUp", "UpgradeRst", "ExtPowerOut", "LowBatRecover", "EnterLowpow",
    "BatFull", "PlayPowerOfSound", "Trigger_DoorBell", "Tamper_Alarm", "Softprobe", "Time",
    "WakupReasonEnd",
};

static int g_verbose;
static int g_sock = -1, g_cdev = -1;
static int g_sigpipe[2] = { -1, -1 };
static volatile sig_atomic_t g_children;
static volatile sig_atomic_t g_sigio_count;

/* ------------------------------------------------------------------ outils */

static void logf_(const char *fmt, ...)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(stderr, "[%5ld.%03ld] ", (long)ts.tv_sec, ts.tv_nsec / 1000000);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
#define LOG(...) logf_(__VA_ARGS__)
#define DBG(...) do { if (g_verbose) logf_(__VA_ARGS__); } while (0)

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

static void hexdump(const char *pfx, const uint8_t *p, size_t n)
{
    char line[3 * 64 + 1];
    size_t o = 0;
    for (size_t i = 0; i < n && i < 64; i++)
        o += snprintf(line + o, sizeof(line) - o, "%02X ", p[i]);
    line[o ? o - 1 : 0] = 0;
    LOG("%s (%zu) %s%s", pfx, n, line, n > 64 ? " …" : "");
}

static uint16_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

static size_t parse_hex(const char *s, uint8_t *out, size_t max)
{
    size_t n = 0;
    while (*s && n < max) {
        while (*s == ' ' || *s == ':') s++;
        if (!s[0] || !s[1]) break;
        unsigned v;
        if (sscanf(s, "%2x", &v) != 1) break;
        out[n++] = v;
        s += 2;
    }
    return n;
}

/* CRC-32 IEEE réfléchi, init 0xFFFFFFFF, complément final (= zlib.crc32). */
static uint32_t crc32_ieee(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & -(c & 1));
    }
    return ~c;
}

/* ---------------------------------------------------------- trame DEVMSG */

static size_t devmsg_build(uint8_t *out, uint8_t chan, uint8_t idx, uint8_t cnt,
                           uint16_t total, const uint8_t *p, uint16_t plen)
{
    static const uint8_t magic[4] = { 0x23, 0xFA, 0x89, 0xE4 };
    memcpy(out, magic, 4);
    out[4] = 1;
    out[5] = idx;
    out[6] = cnt;
    out[7] = chan;
    put16(out + 8, total);
    put16(out + 10, plen);
    put32(out + 12, 0);
    if (plen) memcpy(out + 16, p, plen);
    put32(out + 12, crc32_ieee(out, 16 + plen));
    return 16 + plen;
}

/* Encapsulation de la commande 21 attendue par le pilote. Renvoie la longueur. */
static size_t cmd21_build(uint8_t *buf, size_t max, const uint8_t *frame, size_t flen)
{
    char dec[8];
    int dl = snprintf(dec, sizeof(dec), "%zu", flen);
    size_t o = 0;
    if (flen + 40 > max) return 0;
    memcpy(buf + o, "21\0", 3);               o += 3;
    memcpy(buf + o, "cmd_trans_data", 14);    o += 14;
    memcpy(buf + o, "000266", 6);             o += 6;
    o += sprintf((char *)buf + o, "01%02x", dl);
    memcpy(buf + o, dec, dl);                 o += dl;
    memcpy(buf + o, frame, flen);             o += flen;
    buf[o++] = 0;
    return o;
}

/* ------------------------------------------------------------- transport */

struct aic_ioctl_msg { char *ptr; uint32_t len; uint32_t size; };

static int aic_ioctl(uint8_t *buf, size_t len)
{
    struct ifreq ifr;
    struct aic_ioctl_msg m = { (char *)buf, (uint32_t)len, 0x400 };
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, IFNAME, IFNAMSIZ - 1);
    ifr.ifr_data = (char *)&m;
    if (ioctl(g_sock, IOCTL_CUST, &ifr) < 0) {
        LOG("ioctl 0x89F2 : %s", strerror(errno));
        return -1;
    }
    return 0;
}

static int devmsg_send(uint8_t chan, const uint8_t *p, size_t len)
{
    size_t cnt = len ? (len + FRAG_MAX - 1) / FRAG_MAX : 1;
    for (size_t i = 0; i < cnt; i++) {
        uint8_t frame[FRAME_MAX], buf[0x400];
        size_t off = i * FRAG_MAX, fl = len - off > FRAG_MAX ? FRAG_MAX : len - off;
        size_t n = devmsg_build(frame, chan, i, cnt, len, p + off, fl);
        size_t bl = cmd21_build(buf, sizeof(buf), frame, n);
        if (g_verbose) hexdump(">> trame", frame, n);
        if (aic_ioctl(buf, bl) < 0) return -1;
        if (cnt > 1) usleep(5000);
    }
    return 0;
}

/* Commande numérique du pilote (8 = GET_WLAN_STATUS…) : la réponse arrive par aic_cdev. */
static int aic_simple(int cmd)
{
    uint8_t buf[0x400];   /* le pilote y recopie sa réponse (jusqu'à 0x400 octets) */
    int n = snprintf((char *)buf, sizeof(buf), "%d", cmd);
    return aic_ioctl(buf, n);
}

/*
 * Association Wi-Fi par la commande 1 du pilote (APP_CMD_CONNECT, message 0x3000) : « 1 <ssid> <clé> ».
 * C'est la voie qui marchait déjà avec aic_wifi ; les commandes texte d'app.out (« 21\0cmd_connect… »)
 * restent sans effet sur cette puce. La puce fait le DHCP et renvoie l'IP par aic_cdev (type 0).
 */
static int wifi_connect(const char *ssid, const char *psk)
{
    uint8_t buf[0x400];
    if (strlen(ssid) > 31 || strlen(psk) > 63) { LOG("SSID ≤ 31, clé ≤ 63"); return -1; }
    if (strchr(ssid, ' ') || strchr(psk, ' ')) { LOG("SSID ou clé avec espace : non géré par le pilote"); return -1; }
    int n = snprintf((char *)buf, sizeof(buf), "1 %s %s", ssid, psk);
    LOG("association Wi-Fi à %s", ssid);
    if (aic_ioctl(buf, n) < 0) return -1;
    DBG("réponse du pilote : %.200s", (char *)buf);
    return 0;
}

/*
 * Association par la puce elle-même, comme app.out (NK_PT_MSG_SendConnect) : commande texte
 * « 21\0cmd_connect » + champs hexadécimaux : 00 <long> <ssid>, 02 <long> <clé>, 03 0c, BSSID
 * 000000000000. C'est cette voie (PF_CMD_StartSta côté puce) qui démarre aussi son client kp2p.
 */
static int wifi_connect_puce(const char *ssid, const char *psk)
{
    uint8_t buf[0x400];
    if (strlen(ssid) > 32 || strlen(psk) > 63) { LOG("SSID ≤ 32, clé ≤ 63"); return -1; }
    memcpy(buf, "21", 3);
    int n = 3 + snprintf((char *)buf + 3, sizeof(buf) - 3, "cmd_connect%02x%02x%s%02x%02x%s%02x%02x000000000000",
                         0, (unsigned)strlen(ssid), ssid, 2, (unsigned)strlen(psk), psk, 3, 0x0c);
    LOG("association Wi-Fi à %s (par la puce)", ssid);
    if (aic_ioctl(buf, n) < 0) return -1;
    DBG("réponse du pilote : %.200s", (char *)buf);
    return 0;
}

/* Commande texte du pilote « 21\0<texte> » (cmd_start_sta, cmd_connect…), comme app.out. */
static int aic_texte(const char *t)
{
    uint8_t buf[0x400];
    size_t l = strlen(t);
    if (l + 3 > sizeof(buf)) return -1;
    memcpy(buf, "21", 3);
    memcpy(buf + 3, t, l);
    return aic_ioctl(buf, 3 + l);
}

/* ------------------------------------------------- réception et attentes */

struct waiter {
    int active, done;
    uint8_t chan;
    uint32_t key;              /* LPCM : code (bit 15 pour un ACK) ; PT : id */
    uint8_t data[0x400];
    size_t len;
};
static struct waiter g_wait;

static struct { uint8_t buf[0x2000]; size_t have; uint16_t total; uint8_t next; int on; } g_reasm[3];

static void on_lpcm(const uint8_t *p, size_t n);
static void on_pt(uint32_t id, const uint8_t *p, size_t n);
static void on_net(int type, const uint8_t *raw);

static void sigio_handler(int sig)
{
    (void)sig;
    int e = errno;
    g_sigio_count++;
    if (write(g_sigpipe[1], "x", 1) < 0) { /* tube plein : déjà signalé */ }
    errno = e;
}

static void sigchld_handler(int sig)
{
    (void)sig;
    int e = errno;
    while (waitpid(-1, NULL, WNOHANG) > 0)
        if (g_children > 0) g_children--;
    errno = e;
}

static void devmsg_dispatch(uint8_t chan, const uint8_t *p, size_t n)
{
    if (chan == CH_LPCM) {
        on_lpcm(p, n);
    } else if (chan == CH_PT) {
        if (n < 8) return;
        uint32_t id = le32(p), len = le32(p + 4);
        if (len > n - 8) len = n - 8;
        on_pt(id, p + 8, len);
    } else if (chan == CH_CTRL) {
        DBG("canal 0 ignoré (%zu octets)", n);
    }
}

static void devmsg_parse(const uint8_t *p, size_t n)
{
    while (n >= 16) {
        if (le32(p) != 0xE489FA23u) { hexdump("trame sans magique", p, n); return; }
        uint8_t idx = p[5], cnt = p[6], chan = p[7];
        uint16_t total = le16(p + 8), fl = le16(p + 10);
        if ((size_t)fl + 16 > n) { LOG("trame tronquée (%u > %zu)", fl, n - 16); return; }
        uint8_t tmp[16 + FRAME_MAX * 4];
        if ((size_t)fl + 16 > sizeof(tmp)) { LOG("trame trop longue"); return; }
        memcpy(tmp, p, 16 + fl);
        put32(tmp + 12, 0);
        if (crc32_ieee(tmp, 16 + fl) != le32(p + 12)) { hexdump("CRC faux", p, 16 + fl); goto next; }
        if (g_verbose) hexdump("<< trame", p, 16 + fl);
        if (chan > 2) { LOG("canal %u inconnu", chan); goto next; }
        if (cnt <= 1) {
            devmsg_dispatch(chan, p + 16, fl);
        } else {
            typeof(g_reasm[0]) *r = &g_reasm[chan];
            if (idx == 0) { r->have = 0; r->total = total; r->next = 0; r->on = 1; }
            if (!r->on || idx != r->next || r->have + fl > sizeof(r->buf)) {
                LOG("fragment %u/%u perdu, canal %u", idx, cnt, chan);
                r->on = 0;
                goto next;
            }
            memcpy(r->buf + r->have, p + 16, fl);
            r->have += fl;
            r->next++;
            if (r->next == cnt) {
                r->on = 0;
                devmsg_dispatch(chan, r->buf, r->have);
            }
        }
next:
        p += 16 + fl;
        n -= 16 + fl;
    }
}

/*
 * Réception. Le pilote (rwnx_aic_cdev_read/write) garde le DERNIER message de la puce dans un
 * tampon de 0x410 octets : read() le recopie (et renvoie toujours 0), write() acquitte le message
 * (le pilote attend cet acquittement, 3 s au plus, avant de passer au suivant) ET recopie nos octets
 * dans ce même tampon. Le SIGIO annoncé par le pilote n'arrive pas sur ce noyau : on interroge donc
 * le tampon toutes les 20 ms, et on acquitte avec une marque « lu » (0xFF à l'octet 4, là où le
 * message suivant écrira son type).
 */
static uint8_t g_ackbuf[0x410];

static void cdev_dispatch(const uint8_t *buf, size_t r)
{
    int type = buf[4];
    if (type == 7) {
        /* le pilote copie le message à tampon+4 : charge de type 7 = {u32 sous-type, u32 ?, u32 longueur, données}
           à tampon+0x14 (relevé sur la caméra : sous-type 0, longueur 0x15, trame DEVMSG à +0x1C) */
        uint8_t sub = buf[0x14];
        uint32_t len = le32(buf + 0x18);
        if (len > (uint32_t)r - 0x1C) len = r - 0x1C;
        if (!len) { hexdump("type 7 sans longueur", buf, 48); return; }
        if (sub == 0) devmsg_parse(buf + 0x1C, len);
        else if (sub == 1) LOG("[M40BLOG] %.*s", (int)len, (const char *)buf + 0x1C);
        else if (sub == 3) on_net(103, buf + 0x1C);
        else hexdump("type 7 sous-type inconnu", buf + 0x14, len + 8);
    } else {
        on_net(type, buf);
    }
}

static void cdev_mark_read(void)
{
    g_ackbuf[4] = 0xFF;
    if (write(g_cdev, g_ackbuf, sizeof(g_ackbuf)) < 0) DBG("acquittement aic_cdev : %s", strerror(errno));
}

/* Traite le message en attente s'il y en a un. Renvoie 1 si un message a été traité. */
static int cdev_check(void)
{
    uint8_t buf[0x410];
    static const uint8_t zero[0x18];
    if (read(g_cdev, buf, sizeof(buf)) < 0) { LOG("lecture aic_cdev : %s", strerror(errno)); return 0; }
    if (buf[4] == 0xFF || !memcmp(buf, zero, sizeof(zero))) return 0;   /* déjà lu, ou rien encore */
    cdev_mark_read();
    if (g_verbose) hexdump("<< aic_cdev", buf, 48);
    cdev_dispatch(buf, sizeof(buf));
    return 1;
}

/* Pompe les événements jusqu'à l'échéance ou la fin de l'attente en cours. */
static void pump(long deadline_ms)
{
    for (;;) {
        if (g_wait.active && g_wait.done) return;
        long left = deadline_ms - now_ms();
        if (left <= 0) return;
        struct pollfd pfd = { g_sigpipe[0], POLLIN, 0 };
        int pas = g_reasm[1].on || g_reasm[2].on ? 1 : 20;   /* morceaux rapprochés : lecture serrée */
        if (poll(&pfd, 1, left > pas ? pas : (int)left) > 0) {
            char c;
            while (read(g_sigpipe[0], &c, 1) > 0) { }
            DBG("SIGIO reçu (%d au total)", (int)g_sigio_count);
        }
        for (int n = 0; n < 8 && cdev_check(); n++) {
            if (g_wait.active && g_wait.done) return;
        }
    }
}

static int wait_for(uint8_t chan, uint32_t key, int timeout_ms, uint8_t *out, size_t *olen)
{
    g_wait.chan = chan;
    g_wait.key = key;
    g_wait.done = 0;
    g_wait.active = 1;
    pump(now_ms() + timeout_ms);
    int ok = g_wait.done;
    g_wait.active = 0;
    if (ok && out && olen) {
        size_t n = g_wait.len < *olen ? g_wait.len : *olen;
        memcpy(out, g_wait.data, n);
        *olen = n;
    }
    return ok ? 0 : -1;
}

/* ------------------------------------------------------------------ LPCM */

static int lpcm_raw(uint16_t cmd, const uint8_t *p, uint16_t n, int need_ack)
{
    uint8_t m[0x400];
    if (n + 5u > sizeof(m)) return -1;
    put16(m, cmd);
    put16(m + 2, n);
    m[4] = need_ack ? 1 : 0;
    if (n) memcpy(m + 5, p, n);
    return devmsg_send(CH_LPCM, m, 5 + n);
}

/* Envoi avec ACK : 1000 ms, 2 réémissions, comme app.out. */
static int lpcm_send(uint16_t cmd, const uint8_t *p, uint16_t n, int timeout_ms, int retries)
{
    for (int i = 0; i <= retries; i++) {
        if (lpcm_raw(cmd, p, n, 1) < 0) return -1;
        g_wait.active = 0;
        if (wait_for(CH_LPCM, cmd | 0x8000, timeout_ms, NULL, NULL) == 0) return 0;
        DBG("LPCM 0x%02x : pas d'ACK (essai %d)", cmd, i + 1);
    }
    LOG("LPCM 0x%02x : aucun ACK", cmd);
    return -1;
}

/* Requête : même code en réponse. */
static int lpcm_req(uint16_t cmd, uint8_t *out, size_t *olen, int timeout_ms, int retries)
{
    for (int i = 0; i <= retries; i++) {
        if (lpcm_raw(cmd, NULL, 0, 0) < 0) return -1;
        if (wait_for(CH_LPCM, cmd, timeout_ms, out, olen) == 0) return 0;
    }
    LOG("LPCM 0x%02x : aucune réponse", cmd);
    return -1;
}

static int pt_send(uint32_t id, const uint8_t *p, uint32_t n)
{
    uint8_t m[0x800];
    if (n + 8 > sizeof(m)) return -1;
    put32(m, id);
    put32(m + 4, n);
    if (n) memcpy(m + 8, p, n);
    return devmsg_send(CH_PT, m, 8 + n);
}

static int pt_req(uint32_t id, const uint8_t *p, uint32_t n, uint8_t *out, size_t *olen, int timeout_ms)
{
    if (pt_send(id, p, n) < 0) return -1;
    return wait_for(CH_PT, id + 1, timeout_ms, out, olen);
}

/* ---------------------------------------------------------------- démon */

static struct {
    int daemon;
    int min_awake_s, max_awake_s;
    int p2p_status;
    uint16_t wake_times[8];
    int n_wake_times;
    long last_activity;
    int hb_fail;
    int poweroff_req;
    int net_up;
    char ssid[64], psk[96];
    int pir_sens;                      /* -P : 0 = PIR laissé tel quel, sinon seuil (922..961, 950 d'origine) */
    int eco;                           /* 1 si batterie basse (< ECO_VOLT_MV hors USB) */
    /* -C cloud.conf : identité kp2p donnée à la puce, qui tient alors elle-même la connexion de
       maintien vers le serveur (kmcloud sur le réseau local) et rallume le SoC sur demande */
    int cloud, p2p_online, cfg_req, cloud_fait;
    int reason;                        /* cause du réveil (GET_WAKUP_RESON) */
    int reprise_s;                     /* -r : réveil programmé après une veille sans serveur de maintien */
    long cloud_envoi;                  /* heure d'envoi de la séquence cloud (ms) */
    const char *cfg_v2;                /* -K : configuration MCU V2, 5 lignes JSON (PART1..5) */
    char sn[32], modele[32], version[32], hwcode[32], vendeur[16], capacites[96], region[16];
} D = { .min_awake_s = 15, .max_awake_s = 600, .wake_times = { 14400 }, .n_wake_times = 1, .reprise_s = 600, .vendeur = "JUAN" };

static void load_wifi_conf(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[160];
    if (!f) { LOG("%s absent : pas d'association automatique", path); return; }
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "SSID=", 5)) snprintf(D.ssid, sizeof(D.ssid), "%.63s", line + 5);
        else if (!strncmp(line, "PSK=", 4)) snprintf(D.psk, sizeof(D.psk), "%.95s", line + 4);
    }
    fclose(f);
}

static void load_cloud_conf(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[160];
    if (!f) { LOG("%s absent : puce non appairée, réveil par le PIR seul", path); return; }
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *v = strchr(line, '=');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(line, "SN")) snprintf(D.sn, sizeof(D.sn), "%s", v);
        else if (!strcmp(line, "MODELE")) snprintf(D.modele, sizeof(D.modele), "%s", v);
        else if (!strcmp(line, "VERSION")) snprintf(D.version, sizeof(D.version), "%s", v);
        else if (!strcmp(line, "HWCODE")) snprintf(D.hwcode, sizeof(D.hwcode), "%s", v);
        else if (!strcmp(line, "VENDEUR")) snprintf(D.vendeur, sizeof(D.vendeur), "%s", v);
        else if (!strcmp(line, "CAPACITES")) snprintf(D.capacites, sizeof(D.capacites), "%s", v);
        else if (!strcmp(line, "REGION")) snprintf(D.region, sizeof(D.region), "%s", v);
    }
    fclose(f);
    D.cloud = D.sn[0] != 0;
}

static void hook(const char *ev, const char *fmt, ...)
{
    char args[256] = "";
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(args, sizeof(args), fmt, ap);
        va_end(ap);
    }
    LOG("événement %s %s", ev, args);
    if (!D.daemon || access(EVENT_HOOK, X_OK) != 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", "exec " EVENT_HOOK " \"$@\"", "sh", ev, args, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) g_children++;
    /* l'état de la batterie arrive toutes les 10 s quand l'USB charge : ce n'est pas une activité */
    if (strcmp(ev, "power") != 0) D.last_activity = now_ms();
}

static void power_info(const uint8_t *p, size_t n, const char *ev)
{
    if (n < 6) { hexdump("POWER_INF trop court", p, n); return; }
    uint16_t volt = le16(p + 4);
    int eco = (p[0] == 0 && volt > 0 && volt < ECO_VOLT_MV);
    if (eco != D.eco) LOG("mode économie batterie %s (%u mV, usb=%u)", eco ? "activé" : "désactivé", volt, p[0]);
    D.eco = eco;
    char st[64];
    snprintf(st, sizeof(st), "%s/power", STATE_DIR);
    FILE *f = fopen(st, "w");
    if (f) {
        fprintf(f, "cap=%u volt=%u usb=%u chasta=%u b1=%u\n", p[3], volt, p[0], p[2], p[1]);
        fclose(f);
    }
    snprintf(st, sizeof(st), "%s/eco", STATE_DIR);
    f = fopen(st, "w");
    if (f) { fprintf(f, "%d\n", D.eco); fclose(f); }
    /* publication seulement si la charge, l'USB ou l'état de charge change, ou toutes les 5 min */
    static int last_cap = -1, last_usb = -1, last_sta = -1;
    static long last_pub;
    long t = now_ms();
    if (strcmp(ev, "power") == 0 && p[3] == last_cap && p[0] == last_usb && p[2] == last_sta
        && t - last_pub < 300000)
        return;
    last_cap = p[3]; last_usb = p[0]; last_sta = p[2]; last_pub = t;
    hook(ev, "cap=%u volt=%u usb=%u chasta=%u b1=%u", p[3], volt, p[0], p[2], p[1]);
}

static void on_lpcm(const uint8_t *p, size_t n)
{
    if (n < 5) { hexdump("LPCM court", p, n); return; }
    uint16_t cmd = le16(p), len = le16(p + 2);
    uint8_t need_ack = p[4];
    const uint8_t *d = p + 5;
    if (len > n - 5) len = n - 5;
    if (cmd != L_HEARTBEAT && cmd != (L_HEARTBEAT | 0x8000)) {
        char pfx[48];
        snprintf(pfx, sizeof(pfx), "LPCM reçu 0x%04x ack=%u", cmd, need_ack);
        hexdump(pfx, d, len);
    }
    if (len > 64) {                       /* gros message (configuration…) : gardé en entier */
        char fn[64];
        snprintf(fn, sizeof(fn), STATE_DIR "/lpcm-%04x.bin", cmd);
        FILE *f = fopen(fn, "w");
        if (f) { fwrite(d, 1, len, f); fclose(f); LOG("%u octets dans %s", len, fn); }
    }
    if (need_ack && !(cmd & 0x8000))
        lpcm_raw(cmd | 0x8000, NULL, 0, 0);

    if (g_wait.active && !g_wait.done && g_wait.chan == CH_LPCM && g_wait.key == cmd) {
        g_wait.len = len < sizeof(g_wait.data) ? len : sizeof(g_wait.data);
        memcpy(g_wait.data, d, g_wait.len);
        g_wait.done = 1;
        return;
    }
    if (cmd & 0x8000) return;

    switch (cmd) {
    case L_PIR: {          /* le PIR répète toutes les ~2 s pendant un mouvement : un événement par 10 s */
        static long last_pir = -100000;
        if (now_ms() - last_pir >= 10000) { last_pir = now_ms(); hook("pir", NULL); }
        else D.last_activity = now_ms();
        break;
    }
    case L_KEY:            hook("key", "len=%u", len); break;
    case L_POWER_INF:      power_info(d, len, "power"); break;
    case L_LOW_BAT_ALA:    lpcm_raw(L_LOW_BAT_ALA_ACK, NULL, 0, 0); hook("lowbat", "val=%u", len ? d[0] : 0); break;
    case L_FULL_BAT_ALA:   lpcm_raw(L_FULL_BAT_ALA_ACK, NULL, 0, 0); hook("fullbat", NULL); break;
    case L_RMT_CONNECTION: lpcm_raw(L_RMT_CONNECTION, NULL, 0, 0); hook("rmt", NULL); break;
    case L_POWER_OFF:      D.poweroff_req = 1; break;
    case L_TEST_REQ:       lpcm_raw(L_TEST_RES, d, len, 0); break;
    case L_PRINTF:         LOG("LPCMPRINTF: %.*s", (int)len, (const char *)d); break;
    case L_LIB_VER:        LOG("version LPCM : %.*s", (int)len, (const char *)d); break;
    case L_GET_SYS_CFG:    D.cfg_req = 1; break;
    case L_SET_SYS_CFG_RSLT: LOG("résultat config MCU : %u", len ? d[0] : 0); break;
    case L_FACTORYRST:     hook("factoryreset", NULL); break;
    case L_PLAY_POWER_OFF_SOUND: hook("poweroff-sound", NULL); break;
    default: break;
    }
}

/* SetP2PParam (format de NK_PT_MSG_SetP2PParam d'app.out) : chaînes terminées par 0, u32 LE */
static void send_p2p_param(void)
{
    uint8_t b[400];
    size_t n = 0;
#define PSTR(x) do { size_t l = strlen(x) + 1; if (n + l <= sizeof(b)) { memcpy(b + n, x, l); n += l; } } while (0)
#define PU32(x) do { put32(b + n, (x)); n += 4; } while (0)
    PSTR(D.sn); PU32(1); PSTR(D.modele); PSTR(D.version); PSTR(D.hwcode); PSTR(D.vendeur);
    PU32(0); PU32(0); PSTR(""); PSTR(""); PSTR(D.capacites); PU32(60);
#undef PSTR
#undef PU32
    pt_send(P_SET_P2P_PARAM, b, n);
    LOG("identité kp2p donnée à la puce : %s %s", D.sn, D.modele);
}

/* Configuration MCU demandée (GET_SYS_CFG) : SET_SYS_CFG_V2_PART1..5 (0x60..0x64), texte JSON
   terminé par 0, avec ACK, comme app.out. Sans réponse, la puce redemande toutes les 6 s. */
static void send_cfg_v2(void)
{
    static long last;
    D.cfg_req = 0;
    if (!D.cfg_v2) { hook("mcu-cfg-demandee", NULL); return; }
    if (last && now_ms() - last < 30000) return;
    last = now_ms();
    FILE *f = fopen(D.cfg_v2, "r");
    if (!f) { LOG("%s absent : configuration MCU non envoyée", D.cfg_v2); return; }
    char line[1024];
    int part = 0, ok = 0;
    while (part < 5 && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0]) continue;
        if (lpcm_send(0x60 + part, (const uint8_t *)line, strlen(line) + 1, 2000, 2) == 0) ok++;
        part++;
    }
    fclose(f);
    LOG("configuration MCU envoyée : %d parties sur %d acquittées", ok, part);
}

/* Préfixe de l'annuaire (NK_PT_MSG_SetP2PDgwDomainPrefix, PT 0x66) : « ngw-<région> »
   ($.Protocol.P2P.NGW.Region d'app.out), 64 octets ; sans lui la puce ne contacte personne. */
static void send_ngw_prefix(void)
{
    uint8_t b[64] = { 0 };
    snprintf((char *)b, sizeof(b), "ngw-%s", D.region[0] ? D.region : "eu");
    pt_send(0x66, b, sizeof(b));
    LOG("préfixe d'annuaire : %s", (char *)b);
}

static void set_pair(int paired);

/* Séquence de démarrage d'app.out relevée par kmtrace (11/12/2026), dans l'ordre :
   SendWifiMode(1), « cmd_start_sta », préfixe ngw-<région>, SetPairInfo(1,1), SetDeviceID
   (10 premiers chiffres de l'eseeid), SendWifiMode(1), DhcpcSwitch(1), SetExtSsid(ssid),
   cmd_connect, SetP2PParam. Chaque étape est aussi disponible à la main (kmpower etape <n>). */
static void cloud_etape(int n)
{
    uint8_t b[64] = { 0 };
    const char *id = D.sn + strlen(D.sn) - (strlen(D.sn) >= 13 ? 13 : strlen(D.sn));
    switch (n) {
    case 1: b[0] = 1; pt_send(0x20, b, 1); LOG("étape 1 : SendWifiMode(1)"); break;
    case 2: aic_texte("cmd_start_sta"); LOG("étape 2 : cmd_start_sta"); break;
    case 3: send_ngw_prefix(); break;
    case 4: set_pair(1); LOG("étape 4 : appairée"); break;
    case 5: memcpy(b, id, strlen(id) < 10 ? strlen(id) : 10); pt_send(0x12, b, 10); LOG("étape 5 : SetDeviceID %.10s", (char *)b); break;
    case 6: b[0] = 1; pt_send(0x20, b, 1); put32(b, 1); pt_send(0x08, b, 4); LOG("étape 6 : SendWifiMode(1), DhcpcSwitch(1)"); break;
    case 7: memset(b, 0, sizeof(b)); memcpy(b, D.ssid, strlen(D.ssid) < 32 ? strlen(D.ssid) : 32); pt_send(0x19, b, 36); LOG("étape 7 : SetExtSsid"); break;
    case 8: wifi_connect_puce(D.ssid, D.psk); break;
    case 9: send_p2p_param(); break;
    }
}

static void set_pair(int paired)
{
    uint8_t pi[2] = { (uint8_t)paired, 1 };
    pt_send(P_SET_PAIR_INFO, pi, 2);
}

static void on_pt(uint32_t id, const uint8_t *p, size_t n)
{
    if (g_wait.active && !g_wait.done && g_wait.chan == CH_PT && g_wait.key == id) {
        g_wait.len = n < sizeof(g_wait.data) ? n : sizeof(g_wait.data);
        memcpy(g_wait.data, p, g_wait.len);
        g_wait.done = 1;
        return;
    }
    char pfx[32];
    snprintf(pfx, sizeof(pfx), "PT reçu 0x%02x", id);
    hexdump(pfx, p, n);
    if (id == P_P2P_RESOLV_REQ && D.cloud) send_p2p_param();
    if (id == P_P2P_STATUS && n >= 1) {
        D.p2p_online = p[0] == 1;
        LOG("puce %s du serveur de maintien", D.p2p_online ? "connectée" : "déconnectée");
    }
    if (id == P_P2P_TURN) { D.last_activity = now_ms(); hook("distant", NULL); }
    if (id == P_P2P_SYNC_TIME && n >= 4) {
        struct timeval tv = { (time_t)le32(p), 0 };
        if (labs((long)(tv.tv_sec - time(NULL))) > 5) settimeofday(&tv, NULL);
    }
}

static void ip_str(char *o, size_t n, const uint8_t *p)
{
    /* octets dans l'ordre réseau : à confirmer sur la caméra (listen affiche le brut) */
    snprintf(o, n, "%u.%u.%u.%u", p[0], p[1], p[2], p[3]);
}

static void read_rssi(void);

static void net_configure(const uint8_t *ip, const uint8_t *gw, const uint8_t *mask)
{
    char sip[16], sgw[16], smask[16] = "255.255.255.0", cmd[160];
    ip_str(sip, sizeof(sip), ip);
    ip_str(sgw, sizeof(sgw), gw);
    if (mask && le32(mask)) ip_str(smask, sizeof(smask), mask);
    snprintf(cmd, sizeof(cmd), "ifconfig %s %s netmask %s up && { route del default 2>/dev/null; route add default gw %s; }",
             IFNAME, sip, smask, sgw);
    LOG("réseau : %s", cmd);
    if (system(cmd) != 0) LOG("échec de la configuration réseau");
    FILE *f = fopen("/etc/resolv.conf", "w");
    if (f) { fprintf(f, "nameserver %s\n", sgw); fclose(f); }
    D.net_up = 1;
    f = fopen(STATE_DIR "/net", "w");
    if (f) { fprintf(f, "%s %s\n", sip, sgw); fclose(f); }
    read_rssi();
    hook("net", "ip=%s gw=%s", sip, sgw);
}

static void on_net(int type, const uint8_t *raw)
{
    switch (type) {
    case 0: case 3:   /* connecté / état : IP à +8, passerelle à +0xc */
        hexdump(type ? "état Wi-Fi connecté" : "Wi-Fi connecté", raw + 8, 8);
        /* Déjà associée au démarrage (réponse à GET_WLAN_STATUS) : la puce a dormi appairée, avec sa
           session de maintien, qu'elle garde. Elle ne la signalera donc pas (P_P2P_STATUS n'arrive qu'à
           une nouvelle connexion) et standby() la croirait perdue (puce désappairée, Wi-Fi coupé).
           Sauf réveil NetExcept (session perdue) ou PowerUp : la puce le dit par la cause du réveil. */
        if (type == 3 && D.daemon && D.cloud && !D.p2p_online && le32(raw + 8) &&
            D.reason != 11 && D.reason != 16) {
            D.p2p_online = 1;
            LOG("puce restée connectée pendant la veille : session de maintien conservée");
        }
        if (D.daemon && le32(raw + 8)) net_configure(raw + 8, raw + 12, NULL);
        break;
    case 103:         /* type 7 sous-type 3 : IP, passerelle, masque */
        hexdump("IP de la puce", raw, 12);
        if (D.daemon && le32(raw)) net_configure(raw, raw + 4, raw + 8);
        break;
    case 1: unlink(STATE_DIR "/net"); D.net_up = 0; hook("wifi-deconnecte", NULL); break;
    case 2: hook("wifi-echec", NULL); break;
    case 4: hook("wifi-mauvais-mdp", NULL); break;
    default:
        hexdump("aic_cdev type inconnu", raw, 0x18);
    }
}

static int hold_present(void)
{
    DIR *d = opendir(HOLD_DIR);
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d)))
        if (e->d_name[0] != '.') { found = 1; break; }
    closedir(d);
    return found;
}

static int get_reason(void)
{
    uint8_t r[4];
    size_t n = sizeof(r);
    if (lpcm_req(L_GET_WAKUP_RESON, r, &n, 1000, 2) < 0 || n < 1) return 27;
    return r[0];
}

static const char *reason_name(int r)
{
    return r >= 0 && r < (int)(sizeof(wake_names) / sizeof(*wake_names)) ? wake_names[r] : "Unknow";
}

static int get_power(int emit)
{
    uint8_t r[16];
    size_t n = sizeof(r);
    if (lpcm_req(L_GET_POWER_INF, r, &n, 1000, 2) < 0) return -1;
    if (emit) power_info(r, n, "power");
    else hexdump("POWER_INF", r, n);
    return n >= 4 ? r[3] : -1;
}

static void rtc_to_system(void)
{
    uint8_t r[8];
    size_t n = sizeof(r);
    if (pt_req(P_GET_RTC, NULL, 0, r, &n, 1000) == 0 && n >= 4) {
        time_t t = le32(r);
        LOG("RTC de la puce : %ld", (long)t);
        if (t > 1735689600 && labs((long)(t - time(NULL))) > 5) {   /* > 2025-01-01 */
            struct timeval tv = { t, 0 };
            settimeofday(&tv, NULL);
        }
    }
}

static void system_to_rtc(void)
{
    time_t t = time(NULL);
    if (t < 1735689600) return;                       /* heure système pas encore réglée */
    uint8_t b[4];
    put32(b, (uint32_t)t);
    pt_send(P_SET_RTC, b, 4);
}

static void hard_reboot(int why)
{
    LOG("redémarrage (%d)", why);
    sync();
    lpcm_send(L_SYS_RESET, NULL, 0, 1000, 2);
    sleep(10);
    reboot(RB_AUTOBOOT);
    _exit(1);
}

static void standby(void)
{
    LOG("mise en veille");
    hook("sleep", NULL);
    long until = now_ms() + 5000;               /* laisse 5 s au script pour publier */
    while (g_children > 0 && now_ms() < until) pump(now_ms() + 100);
    system_to_rtc();

    uint8_t st = D.cloud ? (uint8_t)D.p2p_online : (uint8_t)D.p2p_status;
    lpcm_raw(L_SET_P2P_STATUS, &st, 1, 0);
    if (D.cloud && !D.p2p_online) {
        /* appairée mais sans serveur, la puce rallumerait le SoC en boucle (NetExcept) :
           on la désappaire jusqu'au prochain réveil (Wi-Fi coupé en veille, PIR seul) */
        set_pair(0);
        LOG("serveur de maintien injoignable : puce désappairée pour cette veille");
        /* Wi-Fi coupé en veille : sans ce réveil de reprise, le réveil à distance ne reviendrait
           qu'au prochain PIR ou au réveil programmé (jusqu'à 4 h) après le retour du réseau */
        if (D.reprise_s >= 60 && (D.n_wake_times == 0 || D.wake_times[0] > D.reprise_s)) {
            D.wake_times[0] = (uint16_t)D.reprise_s;
            D.n_wake_times = 1;
            LOG("réveil de reprise dans %d s", D.reprise_s);
        }
    }

    uint8_t wt[1 + 2 * 8];
    wt[0] = D.n_wake_times;
    for (int i = 0; i < D.n_wake_times; i++) put16(wt + 1 + 2 * i, D.wake_times[i]);
    lpcm_raw(L_SET_WAKUP_TIME, wt, 1 + 2 * D.n_wake_times, 0);

    if (system("ifconfig " IFNAME " down") != 0) LOG("ifconfig down a échoué");
    sync();
    LOG("Standby send...");
    lpcm_send(L_STDB, NULL, 0, 1000, 2);
    sleep(10);
    /* toujours vivant : la puce n'a pas coupé le courant */
    hard_reboot(0x15);
}

static void poweroff_by_mcu(void)
{
    LOG("arrêt demandé par le MCU");
    hook("poweroff", NULL);
    if (system("ifconfig " IFNAME " down") != 0) { }
    sync();
    lpcm_send(L_POWER_OFF, NULL, 0, 1000, 2);
    sleep(3);
    hard_reboot(0x17);
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

static int pir_sens_parse(const char *s)
{
    if (!strcmp(s, "tres_basse")) return 922;
    if (!strcmp(s, "basse"))      return 930;
    if (!strcmp(s, "moyenne"))    return 942;
    if (!strcmp(s, "haute"))      return 950;
    if (!strcmp(s, "tres_haute")) return 961;
    int v = atoi(s);
    return (v >= 900 && v <= 1000) ? v : 0;
}

static void pir_apply(int enabled, int sens)
{
    if (sens > 0) {
        uint8_t sv[2];
        put16(sv, (uint16_t)sens);
        int ok = lpcm_send(L_SET_PIR_SENS, sv, 2, 1000, 2) == 0;
        LOG("seuil PIR %d : %s", sens, ok ? "ok" : "échec");
    }
    if (enabled >= 0) {
        int ok = lpcm_send(enabled ? L_ENABLE_PIR : L_DISABLE_PIR, NULL, 0, 1000, 2) == 0;
        LOG("PIR %s : %s", enabled ? "activé" : "désactivé", ok ? "ok" : "échec");
    }
}

static void read_dbg_info(void)
{
    uint8_t r[64];
    size_t n = sizeof(r);
    if (lpcm_req(L_GET_DBG_INFO, r, &n, 1000, 1) < 0 || n < 44) return;
    uint64_t mcu_t = le64(r + 0x00), soc_t = le64(r + 0x08);
    uint32_t pir_cnt = le32(r + 0x20), pir_false = le32(r + 0x24), mcu_rst = le32(r + 0x28);
    FILE *f = fopen(STATE_DIR "/dbg", "w");
    if (f) {
        fprintf(f, "{\"pir_cnt\":%u,\"pir_false\":%u,\"mcu_rst\":%u,\"mcu_t\":%llu,\"soc_t\":%llu}\n",
                pir_cnt, pir_false, mcu_rst, (unsigned long long)mcu_t, (unsigned long long)soc_t);
        fclose(f);
    }
    LOG("MCU dbg : pir=%u faux=%u rst=%u", pir_cnt, pir_false, mcu_rst);
}

static void read_rssi(void)
{
    uint8_t r[8];
    size_t n = sizeof(r);
    if (pt_req(P_GET_RSSI, NULL, 0, r, &n, 500) < 0 || n < 1) return;
    int rssi = (int8_t)r[0];
    if (rssi >= 0 || rssi < -120) return;
    FILE *f = fopen(STATE_DIR "/wifi_rssi", "w");
    if (f) { fprintf(f, "%d\n", rssi); fclose(f); }
    LOG("Wi-Fi RSSI : %d dBm", rssi);
}

static void cmd_fifo_line(char *line)
{
    line[strcspn(line, "\r\n")] = 0;
    if (!strcmp(line, "pir on")) {
        pir_apply(1, 0);
    } else if (!strcmp(line, "pir off")) {
        pir_apply(0, 0);
    } else if (!strncmp(line, "pir_sens ", 9)) {
        int v = pir_sens_parse(line + 9);
        if (v > 0) pir_apply(-1, v);
    } else if (!strcmp(line, "dbg")) {
        read_dbg_info();
        read_rssi();
    } else if (!strncmp(line, "max ", 4)) {          /* durée d'éveil maximale (s) : éveil continu */
        int v = atoi(line + 4);
        if (v >= 60) { D.max_awake_s = v; LOG("durée d'éveil maximale : %d s", v); }
    } else if (!strncmp(line, "reveil ", 7)) {       /* prochain réveil programmé (s), donné à la veille */
        int v = atoi(line + 7);
        if (v >= 60 && v <= 65535) { D.wake_times[0] = (uint16_t)v; D.n_wake_times = 1; LOG("réveil programmé : %d s", v); }
    } else if (!strncmp(line, "led add ", 8) || !strncmp(line, "led del ", 8)) {
        /* voyants (pilotés par le MCU) : active ou retire un événement de la table ledCs de la
           configuration MCU (0..25 ; ex. 1 : voyant 0 seul allumé, 0 : voyant 1 seul, 7 : éteints) */
        int v = atoi(line + 8);
        if (v >= 0 && v <= 25) {
            uint8_t e = (uint8_t)v;
            int add = line[4] == 'a';
            int ok = lpcm_send(add ? L_ADD_LED : L_DEL_LED, &e, 1, 1000, 2) == 0;
            LOG("voyant : événement %d %s : %s", v, add ? "ajouté" : "retiré", ok ? "ok" : "échec");
        }
    } else if (*line) {
        LOG("commande power.cmd inconnue : %s", line);
    }
}

static int __attribute__((noreturn)) run_daemon(void)
{
    D.daemon = 1;
    mkdir(STATE_DIR, 0755);
    mkdir(HOLD_DIR, 0755);

    unlink(CMD_FIFO);
    mkfifo(CMD_FIFO, 0600);
    int cmd_fd = open(CMD_FIFO, O_RDWR | O_NONBLOCK | O_CLOEXEC);

    int reason = get_reason();
    LOG("WakupReason = %s (%d)", reason_name(reason), reason);
    FILE *f = fopen(STATE_DIR "/reason", "w");
    if (f) { fprintf(f, "%s %d\n", reason_name(reason), reason); fclose(f); }

    /* Le MCU relance le SoC (« ExceptRst ») après ~15 min d'éveil tant que cette surveillance est
       active ; app.out la coupe (0) au démarrage en mode de travail 1, nous aussi. */
    uint8_t off = 0;
    if (lpcm_send(L_TOGGLE_EXCEPTION_CHECK, &off, 1, 1000, 2) == 0) LOG("surveillance d'éveil du MCU coupée");

    /* Réglages PIR persistés dans /etc/jffs2/km_pir (on|off) et /etc/jffs2/km_pir_sens */
    int pir_en = 1, pir_s = D.pir_sens;
    char sbuf[32];
    if ((f = fopen("/etc/jffs2/km_pir", "r"))) {
        if (fgets(sbuf, sizeof(sbuf), f)) {
            sbuf[strcspn(sbuf, "\r\n")] = 0;
            if (!strcmp(sbuf, "off") || !strcmp(sbuf, "OFF") || !strcmp(sbuf, "0")) pir_en = 0;
        }
        fclose(f);
    }
    if ((f = fopen("/etc/jffs2/km_pir_sens", "r"))) {
        if (fgets(sbuf, sizeof(sbuf), f)) {
            sbuf[strcspn(sbuf, "\r\n")] = 0;
            int v = pir_sens_parse(sbuf);
            if (v > 0) pir_s = v;
        }
        fclose(f);
    }
    if (pir_s > 0 || !pir_en) pir_apply(pir_en, pir_s);

    read_dbg_info();

    uint8_t v[4];
    size_t vn = sizeof(v);
    if (lpcm_req(L_GET_SYS_CFG_VER, v, &vn, 500, 1) == 0 && vn) LOG("version de config MCU : %u", v[0]);

    rtc_to_system();
    /* Mode cloud : une fois la puce associée par elle-même, plus aucune connexion n'entre (SSH
       compris) jusqu'à la prochaine coupure de courant. Après une coupure de batterie (PowerUp),
       on attend donc 5 min en mode simple : c'est l'issue de secours pour reprendre la main. */
    long cloud_a = now_ms() + (reason == 16 ? 300000L : 0);
    if (D.cloud && reason == 16) LOG("coupure de courant : mode simple pendant 5 min (SSH direct)");
    if (reason == 3 && D.min_awake_s < 120) D.min_awake_s = 120;   /* réveil à distance : laisser le temps de regarder */
    D.reason = reason;
    int cap = get_power(0);
    hook("wake", "reason=%s code=%d cap=%d", reason_name(reason), reason, cap);
    if (cap >= 0 && cap <= 3) { LOG("batterie à %d %% : veille forcée", cap); standby(); }

    aic_simple(8);                                  /* GET_WLAN_STATUS : IP si déjà associée */
    long start = now_ms(), next_hb = start, next_wifi = start + 8000;
    D.last_activity = start;
    char cbuf[256];
    size_t chave = 0;
    for (;;) {
        pump(now_ms() + 100);
        if (cmd_fd >= 0) {
            ssize_t cr = read(cmd_fd, cbuf + chave, sizeof(cbuf) - 1 - chave);
            if (cr > 0) {
                chave += cr;
                cbuf[chave] = 0;
                char *nl;
                while ((nl = strchr(cbuf, '\n'))) {
                    *nl = 0;
                    cmd_fifo_line(cbuf);
                    size_t used = (size_t)(nl + 1 - cbuf);
                    memmove(cbuf, nl + 1, chave - used + 1);
                    chave -= used;
                }
                if (chave >= sizeof(cbuf) - 1) chave = 0;
            }
        }
        long t = now_ms();
        if (D.poweroff_req) poweroff_by_mcu();
        if (D.cfg_req) send_cfg_v2();
        if (D.cloud && !D.cloud_fait && t >= cloud_a) {
            D.cloud_fait = 1;
            D.cloud_envoi = t;
            for (int e = 1; e <= 9; e++) { cloud_etape(e); pump(now_ms() + (e == 8 ? 3000 : 50)); }
            LOG("séquence cloud envoyée : la puce garde la connexion de maintien");
        }
        if (t >= next_hb) {
            next_hb = t + 3000;
            if (lpcm_send(L_HEARTBEAT, NULL, 0, 1000, 2) < 0) {
                /* pas de redémarrage : en mise au point, une boucle de redémarrages masquerait tout */
                if (++D.hb_fail == 10) hook("mcu-muet", NULL);
            } else {
                D.hb_fail = 0;
            }
        }
        if (!D.net_up && D.ssid[0] && t >= next_wifi) {
            next_wifi = t + 60000;
            if (D.cloud_fait) wifi_connect_puce(D.ssid, D.psk);   /* démarre aussi le client kp2p de la puce */
            else wifi_connect(D.ssid, D.psk);
        }
        /* la puce met de 5 à 30 s à rejoindre son serveur : pas de veille avant (45 s au plus),
           sinon la sécurité de standby() la désappaire pour rien */
        int maint = access(HOLD_DIR "/maint", F_OK) == 0;
        int eff_max = (maint && D.max_awake_s < 3600) ? 3600 : D.max_awake_s;
        int eff_min = (D.eco && !maint && D.min_awake_s > 5) ? 5 : D.min_awake_s;
        int busy = g_children > 0 || hold_present() ||
                   (D.cloud_fait && !D.p2p_online && t - D.cloud_envoi < 45000);
        if (busy) D.last_activity = t;
        if (t - start > eff_max * 1000L) { LOG("durée maximale d'éveil atteinte"); standby(); }
        if (!busy && t - D.last_activity > eff_min * 1000L) standby();
    }
}

/* ----------------------------------------------------------------- main */

static void selftest(void)
{
    struct { const char *name; uint8_t chan; const char *payload; const char *expect; } t[] = {
        { "HEARTBEAT", 1, "0200000001",
          "23FA89E401000101050005 00BAE8439A0200000001" },
        { "STDB", 1, "0000000001",
          "23FA89E40100010105000500DABB83E00000000001" },
        { "ACK STDB", 1, "0080000000",
          "23FA89E401000101050005 00773DDD7A0080000000" },
        { "GET_WAKUP_RESON", 1, "0100000000",
          "23FA89E40100010105000500FCA2E4AA0100000000" },
        { "SET_P2P_STATUS=1", 1, "240001000001",
          "23FA89E401000101060006004581 86F5240001000001" },
        { "SET_WAKUP_TIME", 1, "1B000B0000053C002C0158020807100E",
          "23FA89E40100010110001000 0C5994CD1B000B0000053C002C0158020807100E" },
    };
    int fails = 0;
    for (size_t i = 0; i < sizeof(t) / sizeof(*t); i++) {
        uint8_t p[64], e[128], f[128];
        size_t pn = parse_hex(t[i].payload, p, sizeof(p));
        char ex[256];
        size_t k = 0;
        for (const char *s = t[i].expect; *s; s++) if (*s != ' ') ex[k++] = *s;
        ex[k] = 0;
        size_t en = parse_hex(ex, e, sizeof(e));
        size_t fn = devmsg_build(f, t[i].chan, 0, 1, pn, p, pn);
        int ok = fn == en && !memcmp(f, e, fn);
        printf("%-18s %s\n", t[i].name, ok ? "OK" : "DIFFÉRENT");
        if (!ok) { fails++; hexdump("  calculé", f, fn); hexdump("  attendu", e, en); }
    }
    uint8_t frame[32], buf[128];
    size_t fn = devmsg_build(frame, 1, 0, 1, 5, (const uint8_t *)"\x02\x00\x00\x00\x01", 5);
    size_t bn = cmd21_build(buf, sizeof(buf), frame, fn);
    printf("ioctl HEARTBEAT    %zu octets (attendu 51) %s\n", bn, bn == 51 ? "OK" : "DIFFÉRENT");
    fails += bn != 51;
    exit(fails ? 1 : 0);
}

static void open_hw(void)
{
    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_sock < 0) { perror("socket"); exit(1); }
    if (pipe2(g_sigpipe, O_NONBLOCK | O_CLOEXEC) < 0) { perror("pipe"); exit(1); }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigio_handler;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGIO, &sa, NULL);
    sa.sa_handler = sigchld_handler;
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);
    g_cdev = open(CDEV, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (g_cdev < 0) { LOG("%s : %s", CDEV, strerror(errno)); exit(1); }
    fcntl(g_cdev, F_SETOWN, getpid());
    fcntl(g_cdev, F_SETFL, fcntl(g_cdev, F_GETFL) | O_ASYNC);
    cdev_mark_read();                       /* le message déjà dans le tampon est ancien */
}

static void usage(void)
{
    fputs("kmpower selftest | listen | reason | power | version | rtc | dbg | stdb\n"
          "        lpcm <code> [hex] [ack] | pt <id> [hex] | wifi <ssid> <psk>\n"
          "        run [-t s1,s2,..] [-p 0|1] [-m min_s] [-M max_s] [-w wifi.conf] [-P seuil_pir] [-C cloud.conf]\n"
          "options : -v (trames)\n", stderr);
    exit(2);
}

int main(int argc, char **argv)
{
    int ai = 1;
    if (ai < argc && !strcmp(argv[ai], "-v")) { g_verbose = 1; ai++; }
    if (ai >= argc) usage();
    const char *c = argv[ai++];
    if (!strcmp(c, "selftest")) selftest();
    if (!strcmp(c, "soleil") && ai + 1 < argc) {    /* soleil <lat> <lon> [t] : hauteur en degrés */
        double la = atof(argv[ai]) * M_PI / 180, lo = atof(argv[ai + 1]);
        double t = ai + 2 < argc ? atof(argv[ai + 2]) : (double)time(NULL);
        double d = t / 86400 - 10957.5, r = M_PI / 180;
        double g = (357.529 + 0.98560028 * d) * r, q = 280.459 + 0.98564736 * d;
        double L = (q + 1.915 * sin(g) + 0.020 * sin(2 * g)) * r, e = (23.439 - 0.00000036 * d) * r;
        double ra = atan2(cos(e) * sin(L), cos(L)), dec = asin(sin(e) * sin(L));
        double gmst = 18.697374558 + 24.06570982441908 * d, ha = (gmst * 15 + lo) * r - ra;
        printf("%.1f\n", asin(sin(la) * sin(dec) + cos(la) * cos(dec) * cos(ha)) / r);
        return 0;
    }

    open_hw();

    if (!strcmp(c, "sigtest")) {
        LOG("sigtest : raise(SIGIO), pid %d", (int)getpid());
        raise(SIGIO);
        pump(now_ms() + 1000);
        LOG("sigtest : %d SIGIO reçus", (int)g_sigio_count);
        return 0;
    }
    if (!strcmp(c, "listen")) {
        for (;;) pump(now_ms() + 1000);
    } else if (!strcmp(c, "reason")) {
        int r = get_reason();
        printf("%s %d\n", reason_name(r), r);
    } else if (!strcmp(c, "power")) {
        return get_power(0) < 0;
    } else if (!strcmp(c, "version")) {
        uint8_t r[128];
        size_t n = sizeof(r) - 1;
        if (pt_req(P_GET_VERSION, NULL, 0, r, &n, 1000) < 0) return 1;
        hexdump("VERSION", r, n);
        r[n] = 0;
        printf("%s\n", (char *)r);
    } else if (!strcmp(c, "rtc")) {
        uint8_t r[8];
        size_t n = sizeof(r);
        if (pt_req(P_GET_RTC, NULL, 0, r, &n, 1000) < 0 || n < 4) return 1;
        time_t t = le32(r);
        printf("%ld %s", (long)t, ctime(&t));
    } else if (!strcmp(c, "dbg")) {
        uint8_t r[64];
        size_t n = sizeof(r);
        if (lpcm_req(L_GET_DBG_INFO, r, &n, 1000, 2) < 0) return 1;
        hexdump("GET_DBG_INFO", r, n);
    } else if (!strcmp(c, "stdb")) {
        return lpcm_send(L_STDB, NULL, 0, 1000, 2) < 0;
    } else if (!strcmp(c, "lpcm") && ai < argc) {
        uint8_t p[512];
        uint16_t code = strtoul(argv[ai++], NULL, 0);
        size_t n = ai < argc ? parse_hex(argv[ai++], p, sizeof(p)) : 0;
        int ack = ai < argc && atoi(argv[ai]);
        if (ack) return lpcm_send(code, p, n, 1000, 2) < 0;
        lpcm_raw(code, p, n, 0);
        if (!getenv("KM_SANS_LECTURE")) pump(now_ms() + 1500);   /* démon actif : il lit, pas nous */
    } else if (!strcmp(c, "pt") && ai < argc) {
        uint8_t p[512];
        uint32_t id = strtoul(argv[ai++], NULL, 0);
        size_t n = ai < argc ? parse_hex(argv[ai], p, sizeof(p)) : 0;
        pt_send(id, p, n);
        pump(now_ms() + 1500);
    } else if (!strcmp(c, "brut") && ai < argc) {          /* commande pilote telle quelle : « 22 », « 14 ip gw »… */
        uint8_t b[0x400];
        int l = snprintf((char *)b, sizeof(b), "%s", argv[ai]);
        int r = aic_ioctl(b, l);
        b[sizeof(b) - 1] = 0;
        printf("réponse : %.200s\n", (char *)b);
        return r < 0;
    } else if (!strcmp(c, "texte") && ai < argc) {
        return aic_texte(argv[ai]) < 0;
    } else if (!strcmp(c, "etape") && ai + 1 < argc) {    /* etape <n> <cloud.conf> [wifi.conf] */
        int n = atoi(argv[ai]);
        load_cloud_conf(argv[ai + 1]);
        load_wifi_conf(ai + 2 < argc ? argv[ai + 2] : WIFI_CONF);
        cloud_etape(n);
        return 0;
    } else if (!strcmp(c, "wifi-puce") && ai + 1 < argc) {
        return wifi_connect_puce(argv[ai], argv[ai + 1]) < 0;
    } else if (!strcmp(c, "wifi") && ai + 1 < argc) {
        if (wifi_connect(argv[ai], argv[ai + 1]) < 0) return 1;
        pump(now_ms() + 15000);
    } else if (!strcmp(c, "run")) {
        int o;
        optind = ai;
        const char *wconf = WIFI_CONF;
        const char *cconf = NULL;
        while ((o = getopt(argc, argv, "t:p:m:M:w:P:C:K:r:")) != -1) {
            if (o == 't') {
                D.n_wake_times = 0;
                for (char *s = strtok(optarg, ","); s && D.n_wake_times < 8; s = strtok(NULL, ","))
                    D.wake_times[D.n_wake_times++] = atoi(s);
            } else if (o == 'p') D.p2p_status = atoi(optarg);
            else if (o == 'm') D.min_awake_s = atoi(optarg);
            else if (o == 'M') D.max_awake_s = atoi(optarg);
            else if (o == 'w') wconf = optarg;
            else if (o == 'P') D.pir_sens = atoi(optarg);
            else if (o == 'C') cconf = optarg;
            else if (o == 'K') D.cfg_v2 = optarg;
            else if (o == 'r') D.reprise_s = atoi(optarg);
            else usage();
        }
        load_wifi_conf(wconf);
        if (cconf) load_cloud_conf(cconf);
        return run_daemon();
    } else {
        usage();
    }
    return 0;
}
