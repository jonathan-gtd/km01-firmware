/*
 * kmmotor : moteurs pas à pas de la KM01 (pilote noyau motor.ko, /dev/motor, ioctl de type 'M').
 * Canal 0 = horizontal (3100 pas), canal 1 = vertical (1020 pas), réglages relevés sur l'appli
 * d'origine (cadence 8, 344 Hz et 226 Hz). Les moteurs n'ont pas de capteur : la position est
 * gardée dans /etc/jffs2/km_ptz et redonnée au pilote à chaque démarrage.
 *
 * Sens : canal 0, + = gauche ; canal 1, + = haut (vu de derrière la caméra).
 *
 * Précision (mesurée sur photos, 13/12/2026) :
 *  - le pilote est remis à la même position fictive avant chaque mouvement, donc à la même phase
 *    des bobines : tout mouvement fait un multiple de GRILLE (8 demi-pas = un cycle électrique),
 *    sinon le rotor saute au cran le plus proche (jusqu'à ±4 pas d'erreur à chaque mouvement) ;
 *  - butées : l'horizontale se retrouve au pixel près ; la verticale à ±8 pas (≈ ±1°), le moteur
 *    bloqué pouvant sauter d'un cycle entier ; arriver lentement en butée n'y change rien ;
 *  - jeu des engrenages ≈ 21 pas : chaque position est atteinte dans le même sens (APPROCHE,
 *    celui qui éloigne de la butée de calibrage), avec dépassement puis retour sinon.
 * Calibrage : /etc/jffs2/km_ptz_cal (date du dernier calibrage) ; /etc/jffs2/km_ptz_mvt existe
 * pendant un mouvement : s'il reste au démarrage, la position n'est plus sûre (« à refaire »).
 *
 *   kmmotor init                    paramètres du pilote, moteurs hors tension
 *   kmmotor aller <canal> <pos>     va à la position (0..max), attend la fin
 *   kmmotor pas <canal> <±n>        déplacement relatif borné, attend la fin
 *   kmmotor etat [canal]            « canal position max »
 *   kmmotor cal                     état du calibrage : « ok <date> », « en_cours », « a_refaire », « jamais »
 *   kmmotor centre                  les deux axes au milieu
 *   kmmotor calibrer [canal]        butées (droite, haut) puis milieu : position connue de nouveau
 *   kmmotor stop <canal>
 * Licence : GPL-2.0-or-later.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define M_START   0x400c4d01
#define M_STOP    0x40044d02
#define M_SETPAR  0x40184d04
#define M_PWR     0x40044d08
#define POSFILE   "/etc/jffs2/km_ptz"
#define CALFILE   "/etc/jffs2/km_ptz_cal"
#define MVTFILE   "/etc/jffs2/km_ptz_mvt"
#define ENCOURS   "/var/run/km/ptz_cal"
#define LIBRE     60000                 /* course déclarée au pilote (multiple de 2 × GRILLE) */
#define GRILLE    8                     /* demi-pas par cycle électrique */
#define JEU       64                    /* rattrapage du jeu (21 pas mesurés à l'horizontale ; 64 au mieux à la verticale), multiple de GRILLE */

struct mstart { uint32_t chan, dir, steps; };
struct mparam { uint32_t chan, beat, inverse, hz, max, pos; };

static const struct { uint32_t hz, max; int butee, approche; } CH[2] = {
    { 344, 3100, 0, +1 },               /* horizontal : butée droite = 0, on s'en éloigne vers la gauche */
    { 226, 1020, 1020, -1 },            /* vertical : butée haute = max, on s'en éloigne vers le bas */
};
static int g_fd = -1;

/* Le pilote ne tient pas la position à jour et rend la main aussitôt : position comptée ici,
   mémorisée dans POSFILE, et attente de la durée du mouvement (pas ÷ fréquence). */
static void lire_pos(int pos[2])
{
    pos[0] = CH[0].max / 2;
    pos[1] = CH[1].max / 2;
    FILE *f = fopen(POSFILE, "r");
    if (!f) return;
    if (fscanf(f, "%d %d", &pos[0], &pos[1]) != 2) { pos[0] = CH[0].max / 2; pos[1] = CH[1].max / 2; }
    fclose(f);
}

static void ecrire_pos(const int pos[2])
{
    FILE *f = fopen(POSFILE ".n", "w");
    if (!f) return;
    fprintf(f, "%d %d\n", pos[0], pos[1]);
    fclose(f);
    rename(POSFILE ".n", POSFILE);
}

/* paramètres du pilote : il garde sa propre position et borne chaque mouvement à [0, max] */
static int regler(int c, int max, int pos)
{
    struct mparam p = { (uint32_t)c, 8, 0, CH[c].hz, (uint32_t)max, (uint32_t)pos };
    if (ioctl(g_fd, M_SETPAR, &p) < 0) { fprintf(stderr, "paramètres du canal %d : %s\n", c, strerror(errno)); return -1; }
    return 0;
}

/* déplacement relatif (sens du pilote : 0 = position absolue, 1 = avancer, 2 = reculer),
   moteur alimenté le temps du mouvement */
static int tourner(int c, int n)
{
    n = n / GRILLE * GRILLE;            /* garde la phase des bobines (voir en-tête) */
    if (!n) return 0;
    /* le pilote borne les mouvements selon sa propre position (comptée à l'envers de la nôtre) :
       course immense dont il est au milieu, les bornes réelles sont tenues ici */
    if (regler(c, LIBRE, LIBRE / 2) < 0) return -1;
    struct mstart m = { (uint32_t)c, n > 0 ? 1 : 2, (uint32_t)(n > 0 ? n : -n) };
    ioctl(g_fd, M_PWR, 1);
    if (ioctl(g_fd, M_START, &m) < 0) { perror("start"); ioctl(g_fd, M_PWR, 0); return -1; }
    usleep((useconds_t)((uint64_t)m.steps * 1000000 / CH[c].hz) + 300000);
    ioctl(g_fd, M_PWR, 0);
    return 0;
}

/* position la plus proche sur la grille de l'axe (comptée depuis sa butée), dans [0, max] */
static int sur_grille(int c, int p)
{
    int d = p - CH[c].butee;
    d = (d >= 0 ? d + GRILLE / 2 : d - GRILLE / 2) / GRILLE * GRILLE;
    p = CH[c].butee + d;
    while (p < 0) p += GRILLE;
    while (p > (int)CH[c].max) p -= GRILLE;
    return p;
}

static int aller_a(int c, int cible)
{
    int pos[2];
    lire_pos(pos);
    cible = sur_grille(c, cible);
    int d = cible - pos[c];
    if (!d) return 0;
    FILE *m = fopen(MVTFILE, "w");
    if (m) fclose(m);
    int r;
    if (d * CH[c].approche > 0) {
        r = tourner(c, d);
    } else {
        /* arrivée par l'autre côté : dépasse de JEU (sans sortir de la course), puis revient */
        int dep = cible - CH[c].approche * JEU;
        if (dep < 0) dep = 0;
        if (dep > (int)CH[c].max) dep = CH[c].max;
        dep = cible + (dep - cible) / GRILLE * GRILLE;
        r = tourner(c, dep - pos[c]);
        if (r == 0) r = tourner(c, cible - dep);
    }
    if (r < 0) return -1;
    pos[c] = cible;
    ecrire_pos(pos);
    unlink(MVTFILE);
    return 0;
}

static int bouger(int c, int n)
{
    int pos[2];
    lire_pos(pos);
    return aller_a(c, pos[c] + n);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "kmmotor init | aller <canal> <pos> | pas <canal> <n> | etat [canal] | cal | centre | calibrer [canal] | stop <canal>\n");
        return 2;
    }
    g_fd = open("/dev/motor", O_RDWR);
    if (g_fd < 0) { perror("/dev/motor"); return 1; }
    const char *c = argv[1];
    int ch = argc > 2 ? atoi(argv[2]) : -1;
    if (ch > 1) { fprintf(stderr, "canal 0 ou 1\n"); return 2; }
    if (!strcmp(c, "init")) {
        for (int i = 0; i < 2; i++) if (regler(i, LIBRE, LIBRE / 2) < 0) return 1;
        ioctl(g_fd, M_PWR, 0);
        if (access(MVTFILE, F_OK) == 0) unlink(CALFILE);   /* coupé en plein mouvement */
        unlink(MVTFILE);
        return 0;
    }
    if (!strcmp(c, "cal")) {
        FILE *f;
        long t = 0;
        if (access(ENCOURS, F_OK) == 0) puts("en_cours");
        else if ((f = fopen(CALFILE, "r")) && fscanf(f, "%ld", &t) == 1) printf("ok %ld\n", t);
        else puts(access(POSFILE, F_OK) == 0 ? "a_refaire" : "jamais");
        return 0;
    }
    if (!strcmp(c, "etat")) {
        int pos[2];
        lire_pos(pos);
        for (int i = 0; i < 2; i++) if (ch < 0 || i == ch) printf("%d %d %u\n", i, pos[i], CH[i].max);
        return 0;
    }
    if (!strcmp(c, "centre")) {
        int pos[2];
        lire_pos(pos);
        for (int i = 0; i < 2; i++) if (aller_a(i, (int)CH[i].max / 2) < 0) return 1;
        return 0;
    }
    if (!strcmp(c, "calibrer")) {
        /* Butée de chaque axe, 400 pas de plus que la course pour être sûr de l'atteindre
           (le moteur bloqué saute des cycles entiers : la phase reste alignée sur la grille) :
           horizontal à droite (sens 2, position 0), vertical en haut (sens 1, droit devant,
           position max) ; puis horizontal au milieu et vertical à mi-course. */
        FILE *e = fopen(ENCOURS, "w");
        if (e) fclose(e);
        unlink(CALFILE);
        int pos[2], r = 0;
        lire_pos(pos);
        for (int i = 0; i < 2 && r == 0; i++) {
            if (ch >= 0 && i != ch) continue;
            int marge = ((int)CH[i].max + 400) / GRILLE * GRILLE;
            if (tourner(i, -CH[i].approche * marge) < 0) { r = 1; break; }
            pos[i] = CH[i].butee;
            ecrire_pos(pos);
            if (aller_a(i, (int)CH[i].max / 2) < 0) r = 1;
            lire_pos(pos);
        }
        unlink(ENCOURS);
        if (r == 0) {
            FILE *f = fopen(CALFILE, "w");
            if (f) { fprintf(f, "%ld\n", (long)time(NULL)); fclose(f); }
        }
        return r;
    }
    if (ch < 0) return 2;
    if (!strcmp(c, "stop")) return ioctl(g_fd, M_STOP, ch) < 0;
    if (!strcmp(c, "pas") && argc > 3) return bouger(ch, atoi(argv[3])) < 0;
    if (!strcmp(c, "aller") && argc > 3) return aller_a(ch, atoi(argv[3])) < 0;
    return 2;
}
