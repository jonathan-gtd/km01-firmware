/*
 * kmpub — publication MQTT 3.1.1 minimale, options compatibles avec mosquitto_pub.
 * Statique et sans dépendance (mosquitto exige des bibliothèques partagées dans Buildroot).
 *
 * kmpub -h hôte [-p 1883] [-u utilisateur -P mot_de_passe] [-i identifiant] -t sujet
 *       (-m message | -f fichier) [-r] [-q 0|1]
 * kmpub -S -h hôte … -t filtre : abonnement ; chaque message reçu est écrit sur une ligne
 *       « sujet message » (messages retenus compris) ; ping toutes les 20 s ; quitte si la
 *       connexion tombe (la boucle appelante relance).
 * Code de sortie : 0 si publié (et acquitté en QoS 1), sinon 1.
 */
#include <sys/select.h>
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static int put_len(uint8_t *p, size_t n)
{
    int i = 0;
    do {
        uint8_t d = n % 128;
        n /= 128;
        p[i++] = d | (n ? 0x80 : 0);
    } while (n);
    return i;
}

static size_t put_str(uint8_t *p, const char *s, size_t n)
{
    p[0] = n >> 8; p[1] = n & 0xff;
    memcpy(p + 2, s, n);
    return n + 2;
}

static int send_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t w = send(fd, p, n, 0);
        if (w <= 0) return -1;
        p += w; n -= w;
    }
    return 0;
}

static int recv_n(int fd, uint8_t *p, size_t n)
{
    while (n) {
        ssize_t r = recv(fd, p, n, 0);
        if (r <= 0) return -1;
        p += r; n -= r;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *host = NULL, *port = "1883", *user = NULL, *pass = NULL, *id = "kmpub", *topic = NULL;
    const char *msg = NULL, *file = NULL;
    int retain = 0, qos = 0, abonne = 0, o;
    while ((o = getopt(argc, argv, "h:p:u:P:i:t:m:f:rq:S")) != -1) {
        switch (o) {
        case 'h': host = optarg; break;
        case 'p': port = optarg; break;
        case 'u': user = optarg; break;
        case 'P': pass = optarg; break;
        case 'i': id = optarg; break;
        case 't': topic = optarg; break;
        case 'm': msg = optarg; break;
        case 'f': file = optarg; break;
        case 'r': retain = 1; break;
        case 'q': qos = atoi(optarg) ? 1 : 0; break;
        case 'S': abonne = 1; break;
        default: return 2;
        }
    }
    if (abonne) msg = "";
    if (!host || !topic || (!msg && !file)) {
        fprintf(stderr, "kmpub -h hôte -t sujet (-m message | -f fichier) [-p port] [-u utilisateur -P mot_de_passe] [-i id] [-r] [-q 0|1]\n");
        return 2;
    }

    uint8_t *data;
    size_t dlen;
    if (file) {
        FILE *f = fopen(file, "rb");
        if (!f) { perror(file); return 1; }
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n < 0 || n > 16 << 20) { fclose(f); fprintf(stderr, "fichier trop gros\n"); return 1; }
        data = malloc(n ? n : 1);
        dlen = fread(data, 1, n, f);
        fclose(f);
    } else {
        data = (uint8_t *)msg;
        dlen = strlen(msg);
    }

    struct addrinfo hints = { .ai_socktype = SOCK_STREAM }, *ai;
    if (getaddrinfo(host, port, &hints, &ai)) { fprintf(stderr, "%s : adresse introuvable\n", host); return 1; }
    int fd = socket(ai->ai_family, SOCK_STREAM, 0);
    struct timeval tv = { 10, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (fd < 0 || connect(fd, ai->ai_addr, ai->ai_addrlen)) { perror("connexion"); return 1; }
    freeaddrinfo(ai);

    /* CONNECT */
    uint8_t buf[1024], *p = buf + 5;
    size_t n = 0;
    uint8_t flags = 0x02 | (user ? 0x80 : 0) | (user && pass ? 0x40 : 0);   /* clean session */
    n += put_str(p + n, "MQTT", 4);
    p[n++] = 4; p[n++] = flags; p[n++] = 0; p[n++] = 30;
    if (strlen(id) + (user ? strlen(user) : 0) + (pass ? strlen(pass) : 0) > 900) return 2;
    n += put_str(p + n, id, strlen(id));
    if (user) n += put_str(p + n, user, strlen(user));
    if (user && pass) n += put_str(p + n, pass, strlen(pass));
    uint8_t hdr[5];
    hdr[0] = 0x10;
    int hl = 1 + put_len(hdr + 1, n);
    if (send_all(fd, hdr, hl) || send_all(fd, p, n)) { perror("envoi"); return 1; }
    uint8_t ack[4];
    if (recv_n(fd, ack, 4) || ack[0] != 0x20 || ack[3] != 0) {
        fprintf(stderr, "connexion refusée (code %d)\n", ack[3]);
        return 1;
    }

    if (abonne) {
        /* SUBSCRIBE, identifiant 1, QoS 0 */
        size_t tl = strlen(topic);
        if (tl > 512) return 2;
        uint8_t sb[8 + 2 + 2 + 512 + 1];
        sb[0] = 0x82;
        int sl = 1 + put_len(sb + 1, 2 + 2 + tl + 1);
        sb[sl++] = 0; sb[sl++] = 1;
        sl += put_str(sb + sl, topic, tl);
        sb[sl++] = 0;
        if (send_all(fd, sb, sl)) return 1;
        setvbuf(stdout, NULL, _IOLBF, 0);
        static uint8_t corps[65536];
        for (;;) {
            fd_set r;
            FD_ZERO(&r);
            FD_SET(fd, &r);
            struct timeval t = { 20, 0 };
            int k = select(fd + 1, &r, NULL, NULL, &t);
            if (k < 0) return 1;
            if (k == 0) {                                   /* PINGREQ */
                static const uint8_t ping[2] = { 0xC0, 0x00 };
                if (send_all(fd, ping, 2)) return 1;
                continue;
            }
            uint8_t h;
            if (recv_n(fd, &h, 1)) return 1;
            size_t len = 0, mult = 1;
            for (;;) {
                uint8_t d;
                if (recv_n(fd, &d, 1)) return 1;
                len += (d & 0x7F) * mult;
                mult *= 128;
                if (!(d & 0x80)) break;
            }
            if (len > sizeof(corps)) return 1;
            if (recv_n(fd, corps, len)) return 1;
            if ((h >> 4) == 3 && len >= 2) {                   /* PUBLISH (QoS 0) */
                size_t lg = (corps[0] << 8) | corps[1];
                if (2 + lg > len) continue;
                size_t off = 2 + lg + (((h >> 1) & 3) ? 2 : 0);
                printf("%.*s %.*s\n", (int)lg, (char *)corps + 2, (int)(len - off), (char *)corps + off);
            }
        }
    }

    /* PUBLISH */
    size_t tl = strlen(topic), vh = 2 + tl + (qos ? 2 : 0);
    uint8_t ph[8 + 2 + 512];
    if (tl > 512) return 2;
    ph[0] = 0x30 | (qos << 1) | retain;
    int pl = 1 + put_len(ph + 1, vh + dlen);
    pl += put_str(ph + pl, topic, tl);
    if (qos) { ph[pl++] = 0; ph[pl++] = 1; }                        /* identifiant de paquet 1 */
    if (send_all(fd, ph, pl) || send_all(fd, data, dlen)) { perror("publication"); return 1; }
    if (qos && (recv_n(fd, ack, 4) || ack[0] != 0x40 || ack[2] != 0 || ack[3] != 1)) {
        fprintf(stderr, "pas d'accusé PUBACK\n");
        return 1;
    }

    static const uint8_t disc[2] = { 0xE0, 0x00 };
    send_all(fd, disc, 2);
    close(fd);
    return 0;
}
