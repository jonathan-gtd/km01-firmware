/*
 * kmaudio : lecture audio et sirène sur la KM01 (pilote noyau ak_pcm, /dev/pcmC0D0p).
 * Ioctls relevés dans app.out (libplat_ao) et DTB (adc_dac@20110000, speak-gpios = GPIO 2).
 *
 *   kmaudio [-g 0..6] sirene [secondes]     sirène d'alarme (5 s par défaut, 30 s max)
 *   kmaudio [-g 0..6] bip [ms] [hz]         bip bref (150 ms, 1200 Hz par défaut)
 *   kmaudio [-g 0..6] silence [ms]          trames silencieuses (test matériel sans bruit)
 *   kmaudio [-g 0..6] wav <fichier.wav>     lecture d'un WAV PCM 16 bits (8..48 kHz)
 *   kmaudio [-g 0..7] micro <s> <f.wav|->   enregistre le micro (8 kHz mono, 16 bits ; - = PCM brut sur stdout)
 * Licence : GPL-2.0-or-later.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define PCM_DEV          "/dev/pcmC0D0p"
#define IOC_PREPARE      0x401c50e0
#define IOC_RESUME       0x000050e1
#define IOC_PAUSE        0x000050e2
#define IOC_NOTICE_END   0x000050e9
#define IOC_SET_SOURCES  0x40045010
#define IOC_SET_GAIN     0x40045030
#define IOC_SET_SPEAKER  0x40045081
#define SOURCE_MUTE      0
#define SOURCE_DAC       4
#define SOURCE_MIC       2           /* voie de capture : 2 = micro, 4 = entrée ligne */
#define PCM_CAP          "/dev/pcmC0D0c"

struct pcm_pars {
    uint32_t id, rate, channels, sample_bits, period_bytes, periods, threshold;
};

static volatile sig_atomic_t g_stop;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

static int pcm_open(uint32_t rate, uint32_t channels, int gain)
{
    int fd = open(PCM_DEV, O_WRONLY);
    if (fd < 0) { perror(PCM_DEV); return -1; }

    uint32_t pb = rate < 16000 ? 1024 : (rate < 32000 ? 2048 : 4096);
    struct pcm_pars pars = { 0, rate, channels, 16, pb, 8, 0 };
    if (ioctl(fd, IOC_PREPARE, &pars) < 0) { perror("IOC_PREPARE"); close(fd); return -1; }
    if (ioctl(fd, IOC_RESUME, 0) < 0) { perror("IOC_RESUME"); close(fd); return -1; }

    int src = SOURCE_DAC;
    if (ioctl(fd, IOC_SET_SOURCES, &src) < 0) perror("IOC_SET_SOURCES");
    if (gain < 0) gain = 0;
    if (gain > 6) gain = 6;
    if (ioctl(fd, IOC_SET_GAIN, &gain) < 0) perror("IOC_SET_GAIN");
    int spk = 1;
    (void)ioctl(fd, IOC_SET_SPEAKER, &spk);   /* facultatif selon le pilote */
    return fd;
}

static void pcm_close(int fd)
{
    if (fd < 0) return;
    /* Laisse les dernières trames sortir puis coupe l'ampli et le DAC proprement */
    (void)ioctl(fd, IOC_NOTICE_END, 0);
    usleep(120000);
    int spk = 0, src = SOURCE_MUTE;
    (void)ioctl(fd, IOC_SET_SPEAKER, &spk);
    (void)ioctl(fd, IOC_SET_SOURCES, &src);
    close(fd);
}

static int write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len && !g_stop) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("write pcm");
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int play_sirene(int secs, int gain)
{
    if (secs < 1) secs = 1;
    if (secs > 30) secs = 30;
    const uint32_t rate = 8000;
    int fd = pcm_open(rate, 1, gain);
    if (fd < 0) return 1;

    int16_t buf[512];                         /* 1024 octets = 1 période = 64 ms */
    double phase = 0.0;
    uint32_t total = rate * (uint32_t)secs;
    for (uint32_t pos = 0; pos < total && !g_stop; ) {
        uint32_t n = total - pos;
        if (n > 512) n = 512;
        for (uint32_t i = 0; i < n; i++, pos++) {
            double t = (double)pos / rate;
            /* Balayage rapide 850 ↔ 1750 Hz (2 cycles/s) + harmonique 3 pour porter loin */
            double sweep = 0.5 - 0.5 * cos(2.0 * M_PI * 2.0 * t);
            double freq = 850.0 + 900.0 * sweep;
            phase += 2.0 * M_PI * freq / rate;
            if (phase > 2.0 * M_PI) phase -= 2.0 * M_PI;
            double s = sin(phase) + 0.30 * sin(3.0 * phase);
            double v = s * 22000.0;
            if (v > 32767.0) v = 32767.0;
            if (v < -32768.0) v = -32768.0;
            buf[i] = (int16_t)v;
        }
        if (write_all(fd, buf, n * sizeof(int16_t)) < 0) { pcm_close(fd); return 1; }
    }
    pcm_close(fd);
    return 0;
}

static int play_tone(int ms, int hz, int gain)
{
    if (ms < 20) ms = 20;
    if (ms > 10000) ms = 10000;
    const uint32_t rate = 8000;
    int fd = pcm_open(rate, 1, gain);
    if (fd < 0) return 1;

    int16_t buf[512];
    uint32_t total = (uint32_t)((uint64_t)rate * (uint32_t)ms / 1000);
    double phase = 0.0;
    for (uint32_t pos = 0; pos < total && !g_stop; ) {
        uint32_t n = total - pos;
        if (n > 512) n = 512;
        for (uint32_t i = 0; i < n; i++, pos++) {
            if (hz <= 0) {
                buf[i] = 0;
            } else {
                phase += 2.0 * M_PI * hz / rate;
                if (phase > 2.0 * M_PI) phase -= 2.0 * M_PI;
                buf[i] = (int16_t)(sin(phase) * 16000.0);
            }
        }
        if (write_all(fd, buf, n * sizeof(int16_t)) < 0) { pcm_close(fd); return 1; }
    }
    pcm_close(fd);
    return 0;
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

static int play_wav(const char *path, int gain)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    uint8_t h[12];
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) {
        fprintf(stderr, "%s : pas un WAV RIFF\n", path);
        fclose(f);
        return 1;
    }
    uint32_t rate = 8000, ch = 1, bits = 16, data_len = 0;
    uint8_t chdr[8];
    while (fread(chdr, 1, 8, f) == 8) {
        uint32_t sz = rd32(chdr + 4);
        if (!memcmp(chdr, "fmt ", 4) && sz >= 16) {
            uint8_t fmt[16];
            if (fread(fmt, 1, 16, f) != 16) break;
            if (rd16(fmt) != 1) { fprintf(stderr, "WAV non PCM\n"); fclose(f); return 1; }
            ch = rd16(fmt + 2);
            rate = rd32(fmt + 4);
            bits = rd16(fmt + 14);
            if (sz > 16) fseek(f, (long)(sz - 16), SEEK_CUR);
        } else if (!memcmp(chdr, "data", 4)) {
            data_len = sz;
            break;
        } else {
            fseek(f, (long)(sz + (sz & 1)), SEEK_CUR);
        }
    }
    if (!data_len || bits != 16 || (ch != 1 && ch != 2)) {
        fprintf(stderr, "WAV non géré (%u Hz, %u ch, %u bits)\n", rate, ch, bits);
        fclose(f);
        return 1;
    }
    int fd = pcm_open(rate, ch, gain);
    if (fd < 0) { fclose(f); return 1; }
    uint8_t buf[1024];
    while (data_len && !g_stop) {
        size_t want = data_len < sizeof(buf) ? data_len : sizeof(buf);
        size_t r = fread(buf, 1, want, f);
        if (!r) break;
        if (write_all(fd, buf, r) < 0) break;
        data_len -= (uint32_t)r;
    }
    pcm_close(fd);
    fclose(f);
    return 0;
}

static void wr32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

/* Capture du micro : même structure de paramètres que la lecture, source 2, gain 0..7 */
static int record_mic(int secs, const char *path, int gain)
{
    const uint32_t rate = 8000;
    int fd = open(PCM_CAP, O_RDONLY);
    if (fd < 0) { perror(PCM_CAP); return 1; }
    struct pcm_pars pars = { 0, rate, 1, 16, 1024, 8, 0 };
    if (ioctl(fd, IOC_PREPARE, &pars) < 0) { perror("IOC_PREPARE"); close(fd); return 1; }
    int src = SOURCE_MIC;
    if (ioctl(fd, IOC_SET_SOURCES, &src) < 0) perror("IOC_SET_SOURCES");
    if (gain < 0) gain = 0;
    if (gain > 7) gain = 7;
    if (ioctl(fd, IOC_SET_GAIN, &gain) < 0) perror("IOC_SET_GAIN");
    (void)ioctl(fd, IOC_RESUME, 0);
    FILE *f = strcmp(path, "-") ? fopen(path, "wb") : stdout;
    if (!f) { perror(path); close(fd); return 1; }
    uint8_t h[44] = "RIFF\0\0\0\0WAVEfmt \x10\0\0\0\x01\0\x01\0\0\0\0\0\0\0\0\0\x02\0\x10\0data";
    wr32(h + 24, rate);
    wr32(h + 28, rate * 2);
    if (f != stdout) fwrite(h, 1, 44, f);
    uint32_t total = secs > 0 ? rate * 2 * (uint32_t)secs : 0xffffffffu, done = 0;
    uint8_t buf[1024];
    while (done < total && !g_stop) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) { if (errno == EINTR) continue; perror("read pcm"); break; }
        if (!n) continue;
        if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) break;
        if (f == stdout) fflush(f);
        done += (uint32_t)n;
    }
    if (f != stdout) {
        wr32(h + 4, 36 + done);
        wr32(h + 40, done);
        fseek(f, 0, SEEK_SET);
        fwrite(h, 1, 44, f);
        fclose(f);
    }
    close(fd);
    return 0;
}

int main(int argc, char **argv)
{
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    int gain = 5, ai = 1;
    if (ai + 1 < argc && !strcmp(argv[ai], "-g")) {
        gain = atoi(argv[ai + 1]);
        ai += 2;
    }
    if (ai >= argc) {
        fprintf(stderr, "kmaudio [-g 0..6] sirene [s] | bip [ms] [hz] | silence [ms] | wav <f.wav> | micro <s> <f.wav|->\n");
        return 2;
    }
    const char *c = argv[ai++];
    if (!strcmp(c, "sirene"))  return play_sirene(ai < argc ? atoi(argv[ai]) : 5, gain);
    if (!strcmp(c, "bip"))     return play_tone(ai < argc ? atoi(argv[ai]) : 150, ai + 1 < argc ? atoi(argv[ai + 1]) : 1200, gain);
    if (!strcmp(c, "silence")) return play_tone(ai < argc ? atoi(argv[ai]) : 200, 0, 0);
    if (!strcmp(c, "wav") && ai < argc) return play_wav(argv[ai], gain);
    if (!strcmp(c, "micro") && ai + 1 < argc) return record_mic(atoi(argv[ai]), argv[ai + 1], gain);
    fprintf(stderr, "commande inconnue : %s\n", c);
    return 2;
}
