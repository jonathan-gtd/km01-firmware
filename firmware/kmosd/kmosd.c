/*
 * kmosd : incrustation (OSD) dans l'image de la KM01, par le post-traitement du noyau (ak_pp).
 *
 * Protocole relevé dans l'app.out d'origine (libmpi_osd V1.1, ak_vpss_osd_set_param) :
 *   - mémoire : /dev/ion, ION_IOC_ALLOC étendu (0xc01c4900, rend l'adresse physique), partage
 *     (0xc0084904) puis mmap ; trois tampons à la suite (le noyau en affiche un pendant qu'on écrit
 *     le suivant) ;
 *   - commandes : /dev/pp-0-0-<canal>, ioctl 0xc0cc5616 (v4l2_streamparm de 0xcc octets) :
 *     [0] = 1, [0x2c] = commande, [0x30] = pointeur vers ses paramètres ;
 *       0x40045001 palette (16 × AYUV)      0x80045002 lire la palette
 *       0x40045003 déclarer la zone         0x80045005 tampon suivant (adresses en +0x20/+0x24)
 *       0x40045004 afficher le tampon
 *   - image : 4 bits par point, indices dans la palette.
 *
 * Usage (essai) : kmosd palette                     lit la palette du canal 0
 *                 kmosd essai <canal> <x> <y> <l> <h> [s] [drapeaux_ion]
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define PP_IOC        0xc0cc5616u
#define OSD_PALETTE   0x40045001u
#define OSD_PALETTE_G 0x80045002u
#define OSD_ZONE      0x40045003u
#define OSD_AFFICHER  0x40045004u
#define OSD_SUIVANT   0x80045005u
#define ION_ALLOC     0xc01c4900u
#define ION_SHARE     0xc0084904u

struct ion_alloc { uint32_t len, align, heaps, flags, handle, phys, res; };
struct ion_fd { uint32_t handle; int fd; };

static int pp_cmd(int fd, uint32_t cmd, void *p)
{
    uint8_t b[0xcc];
    memset(b, 0, sizeof b);
    *(uint32_t *)b = 1;
    *(uint32_t *)(b + 0x2c) = cmd;
    *(void **)(b + 0x30) = p;
    int r = ioctl(fd, PP_IOC, b);
    if (r < 0) fprintf(stderr, "pp 0x%08x : %s\n", cmd, strerror(errno));
    return r;
}

/* paramètres d'une zone (0x80 octets, disposition de libmpi_osd) */
struct zone {
    uint32_t sous_canal, region, un, taille;
    uint16_t x, y, l, h;
    uint32_t format;
    uint16_t bpp, pad;
    uint32_t phys, virt;
    uint8_t reste[0x80 - 0x28];
};

/* RVB → AYUV de la palette (formule de l'app.out) */
static uint32_t ayuv(unsigned a, unsigned r, unsigned g, unsigned b)
{
    int y = (int)(r * 0x132 + g * 0x259 + b * 0x75) >> 10;
    int u = ((int)(-0xad * (int)r - 0x153 * (int)g + 0x200 * (int)b) >> 10) + 128;
    int v = ((int)(0x200 * (int)r - 0x1ad * (int)g - 0x53 * (int)b) >> 10) + 128;
    if (y > 255) y = 255;
    if (u < 0) u = 0; if (u > 255) u = 255;
    if (v < 0) v = 0; if (v > 255) v = 255;
    return (uint32_t)a << 24 | (uint32_t)y << 16 | (uint32_t)u << 8 | (uint32_t)v;
}

int main(int argc, char **argv)
{
    char dev[32];
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc >= 2 && !strcmp(argv[1], "palette")) {
        int fd = open("/dev/pp-0-0-0", O_RDWR);
        if (fd < 0) { perror("pp"); return 1; }
        uint32_t pal[32] = {0};
        pp_cmd(fd, OSD_PALETTE_G, pal);
        for (int i = 0; i < 16; i++) printf("%2d %08x\n", i, pal[i]);
        for (;;) pause();             /* fermer /dev/pp démonterait la chaîne vidéo */
    }
    if (argc < 7 || strcmp(argv[1], "essai")) {
        fprintf(stderr, "kmosd palette | essai <canal> <x> <y> <l> <h> [s] [drapeaux_ion]\n");
        return 2;
    }
    int canal = atoi(argv[2]), x = atoi(argv[3]), y = atoi(argv[4]), l = atoi(argv[5]), h = atoi(argv[6]);
    int duree = argc > 7 ? atoi(argv[7]) : 30;
    unsigned drapeaux = argc > 8 ? strtoul(argv[8], NULL, 0) : 3;
    uint32_t taille = (uint32_t)l * h / 2;

    int ion = open("/dev/ion", O_RDWR);
    if (ion < 0) { perror("ion"); return 1; }
    struct ion_alloc al = { taille * 3, 0x20, 0xff, drapeaux, 0, 0, 0 };
    if (ioctl(ion, ION_ALLOC, &al) < 0) { perror("ION_ALLOC"); return 1; }
    struct ion_fd sh = { al.handle, -1 };
    if (ioctl(ion, ION_SHARE, &sh) < 0) { perror("ION_SHARE"); return 1; }
    uint8_t *mem = mmap(NULL, taille * 3, PROT_READ | PROT_WRITE, MAP_SHARED, sh.fd, 0);
    if (mem == MAP_FAILED) { perror("mmap"); return 1; }
    printf("ion : %u octets, physique 0x%08x, res 0x%x, virtuelle %p\n", taille * 3, al.phys, al.res, mem);
    memset(mem, 0, taille * 3);

    snprintf(dev, sizeof dev, "/dev/pp-0-0-%d", canal);
    int pp = open(dev, O_RDWR);
    if (pp < 0) { perror(dev); return 1; }

    uint32_t pal[32] = {0};
    pp_cmd(pp, OSD_PALETTE_G, pal);
    printf("palette lue : %08x %08x %08x %08x\n", pal[0], pal[1], pal[2], pal[3]);
    pal[0] = ayuv(0, 0, 0, 0);
    pal[1] = ayuv(0xff, 255, 255, 255);
    pal[2] = ayuv(0xff, 0, 0, 0);
    pal[3] = ayuv(0xff, 255, 0, 0);
    pal[4] = ayuv(0x80, 255, 255, 255);
    if (pp_cmd(pp, OSD_PALETTE, pal) < 0) return 1;

    struct zone z;
    memset(&z, 0, sizeof z);
    z.sous_canal = canal & 1; z.region = 0; z.un = 1; z.taille = taille * 3;
    z.x = x; z.y = y; z.l = l; z.h = h; z.format = 2; z.bpp = 2;
    z.phys = al.phys; z.virt = (uint32_t)(uintptr_t)mem;
    if (pp_cmd(pp, OSD_ZONE, &z) < 0) return 1;

    struct zone s;
    memset(&s, 0, sizeof s);
    s.sous_canal = canal & 1; s.region = 0;
    if (pp_cmd(pp, OSD_SUIVANT, &s) < 0) return 1;
    printf("tampon : physique 0x%08x virtuelle 0x%08x\n", s.phys, s.virt);
    uint32_t off = s.phys - al.phys;
    if (off >= taille * 3) { fprintf(stderr, "tampon hors de la zone\n"); return 1; }

    /* motif : bandes verticales des indices 1 (blanc), 2 (noir), 3 (rouge), 4 (blanc 50 %), 0 */
    uint8_t *t = mem + off;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < l; i += 2) {
            int c = (i * 5 / l);
            uint8_t v = (uint8_t)(c == 4 ? 0 : c + 1);
            t[(j * l + i) / 2] = (uint8_t)(v | v << 4);
        }
    /* repère d'ordre des demi-octets : première ligne, points pairs 1, impairs 2 */
    for (int i = 0; i < l / 5; i += 2) t[i / 2] = 0x21;

    struct zone a = z;
    a.taille = taille; a.phys = s.phys; a.virt = s.virt;
    if (pp_cmd(pp, OSD_AFFICHER, &a) < 0) return 1;
    printf("affiché (%d s), puis pause : NE PAS fermer /dev/pp (la fermeture démonte la chaîne vidéo)\n", duree);
    sleep(duree);
    for (;;) pause();
}
