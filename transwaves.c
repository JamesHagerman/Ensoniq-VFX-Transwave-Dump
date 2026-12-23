/*
 * transwaves - extract the Ensoniq VFX transwaves and samples directly from the ROM dumps.
 *
 * The wave ROMs only hold samples. Where each wave lives, and how a transwave
 * is stepped through, is defined by tables and code in the OS ROM, so this
 * reads both. See README.md for the formats. Addresses in comments such as
 * C07B8A refer to VFX OS v2.10.
 *
 * Build: gcc -O2 -Wall -o transwaves transwaves.c -lm
 */
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define OS_BASE      0xC00000u
#define OS_SIZE      0x20000u
#define WAVE_SIZE    0x80000u
#define NAME_TABLE   0xC123D4u /* 9 characters per wave, unterminated */
#define INDEX_TABLE  0xC14A4Au /* wave number -> offset from RECORD_BASE */
#define RECORD_BASE  0xC12CECu
#define EXP_TABLE    0xC163F4u /* one octave of 2^x, 768 words, unity = 0x400 */
#define LOOP_MODES   0xC12CC4u /* flags -> OTIS control byte */
#define WAVE_COUNT   109       /* the index table has a further, unnamed entry */
#define RECORD_SIZE  14
#define SAMPLE_RATE  29762     /* 10 MHz / (16 * 21 voices) */
#define ADDR_MASK    0x1FFFFFFFu /* 20 bit sample address + 9 bit fraction */
#define POSITIONS    128
#define MAX_FRAME    16384

static uint8_t os_rom[OS_SIZE], u14[WAVE_SIZE], u15[WAVE_SIZE], u16[WAVE_SIZE];

/* One key zone of one wave. */
typedef struct {
    int16_t  tuning;   /* 1/256 semitone */
    uint8_t  top_key;
    uint32_t start, loop, end; /* raw longwords */
} record_t;

typedef enum { NOT_TRANSWAVE, INDEXED, SWEPT } kind_t;

static void die(const char *what) { perror(what); exit(EXIT_FAILURE); }

static uint16_t os16(uint32_t a) {
    a -= OS_BASE;
    if (a + 1 >= OS_SIZE) { fprintf(stderr, "bad OS address; is this the v2.10 OS?\n"); exit(EXIT_FAILURE); }
    return (uint16_t)(os_rom[a] << 8 | os_rom[a + 1]);
}
static uint32_t os32(uint32_t a) { return (uint32_t)os16(a) << 16 | os16(a + 2); }

static void load(const char *dir, const char *name, uint8_t *dst, size_t size, size_t stride) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) die(path);
    for (size_t i = 0; i < size; i++) {
        int c = fgetc(f);
        if (c == EOF) { fprintf(stderr, "%s: too short\n", path); exit(EXIT_FAILURE); }
        dst[i * stride] = (uint8_t)c;
    }
    if (fgetc(f) != EOF) { fprintf(stderr, "%s: too long\n", path); exit(EXIT_FAILURE); }
    fclose(f);
}

/*
 * 12 bit sample, left justified. U14 takes the high nibble of U16 and U15 the
 * low one, and the data in u15.bin sits one byte late. This differs from MAME;
 * tests/check_nibbles.py and the README have the evidence.
 */
static int16_t sample(uint32_t a) {
    uint32_t o = a & (WAVE_SIZE - 1);
    if (a & WAVE_SIZE)
        return (int16_t)(u15[(o + 1) & (WAVE_SIZE - 1)] << 8 | (u16[o] & 0x0F) << 4);
    return (int16_t)(u14[o] << 8 | (u16[o] & 0xF0));
}

static void wave_name(int wave, char *out) {
    char raw[10] = {0};
    memcpy(raw, os_rom + (NAME_TABLE - OS_BASE) + 9 * wave, 9);
    char *s = raw, *e = raw + 9;
    while (*s == ' ') s++;
    while (e > s && e[-1] == ' ') *--e = 0;
    strcpy(out, s);
}

static int read_zones(int wave, record_t *z, int max) {
    uint32_t a = RECORD_BASE + os16(INDEX_TABLE + 2 * wave);
    int n = 0;
    do {
        z[n].tuning = (int16_t)os16(a);
        z[n].start = os32(a + 2);
        z[n].loop = os32(a + 6);
        z[n].end = os32(a + 10);
        z[n].top_key = z[n].start & 0xFF;
        a += RECORD_SIZE;
    } while (z[n++].top_key < 127 && n < max);
    return n;
}

static kind_t kind_of(const record_t *r) {
    uint8_t flags = r->loop & 0xFF;
    return !(flags & 0x80) ? NOT_TRANSWAVE : flags == 0x80 ? SWEPT : INDEXED;
}

/* Loop registers for transwave position 0..127, as computed at C07B8A. */
static void loop_at(const record_t *r, int pos, uint32_t *start, uint32_t *end) {
    if (kind_of(r) == INDEXED) {
        uint32_t index = (uint32_t)pos * (r->loop & 0x7F) >> 7;
        uint32_t step = index << 17, length = r->loop;
        if (length & 0x80000000u) { step <<= 1; length <<= 1; } /* 512 sample cycles */
        *start = (r->start + step) & ~0x1FFu;
        *end = *start + (length & ~0x1FFu);
        return;
    }
    /* Swept: the end is fixed and the length scales by 2^(shift / 3072). The OS
     * adds the same shift to the pitch, so the fundamental stays put. */
    int shift = (pos << 8) * (int16_t)(r->start >> 16) >> 16;
    int i = (shift >> 1) & ~1;
    uint32_t scale = i < 0      ? os16(EXP_TABLE + i + 0x600) >> 1
                   : i < 0x600  ? os16(EXP_TABLE + i)
                                : (uint32_t)os16(EXP_TABLE + i - 0x600) << 1;
    uint32_t length = ((r->end - r->loop) >> 4 & 0xFFFF) * (scale & 0xFFFF) >> 6;
    *start = r->end - length;
    *end = r->end;
}

/* Band-limited resampling of one cycle: take its harmonics, resynthesise. */
static void resample(uint32_t start, uint32_t end, double *out, int size) {
    start &= ADDR_MASK; end &= ADDR_MASK;
    double period = (end - start) / 512.0, frac = (start & 0x1FF) / 512.0;
    int n = (int)ceil(period - 1e-9), harmonics = (int)((period - 1) / 2);
    if (harmonics > size / 2 - 1) harmonics = size / 2 - 1;
    double *x = malloc(sizeof *x * n);
    if (!x) die("malloc");
    for (int j = 0; j < n; j++) {
        uint32_t a = (start >> 9) + j;
        x[j] = sample(a) * (1 - frac) + sample(a + 1) * frac;
        double left = period - j; /* the last sample may only be partly in the loop */
        if (left < 1) x[j] *= left;
    }
    for (int i = 0; i < size; i++) out[i] = 0;
    for (int k = 0; k <= harmonics; k++) {
        double re = 0, im = 0, w = 2 * M_PI * k / period, v = 2 * M_PI * k / size;
        double c = 1, s = 0, dc = cos(w), ds = sin(w), t;
        for (int j = 0; j < n; j++) {
            re += x[j] * c; im += x[j] * s;
            t = c * dc - s * ds; s = s * dc + c * ds; c = t;
        }
        double g = (k ? 2 : 1) / period;
        c = 1; s = 0; dc = cos(v); ds = sin(v);
        for (int i = 0; i < size; i++) {
            out[i] += g * (re * c + im * s);
            t = c * dc - s * ds; s = s * dc + c * ds; c = t;
        }
    }
    free(x);
}

static void put(FILE *f, uint32_t v, int bytes) { while (bytes--) { fputc(v & 0xFF, f); v >>= 8; } }

/* Root note and loop for a sampler, in samples from the start of the file. */
typedef enum { ONE_SHOT, FORWARD, PING_PONG } loop_mode_t;
typedef struct {
    loop_mode_t mode;
    int root, root_frac;    /* MIDI note and 1/256 semitone above it */
    uint32_t start, last;   /* last is inclusive */
    uint32_t frac;          /* 1/512 sample beyond last */
} sampler_t;

static void write_wav(const char *path, const int16_t *data, size_t n, int frame, const sampler_t *smp) {
    int loops = smp && smp->mode != ONE_SHOT, smpl = smp ? 36 + 24 * loops : 0;
    char clm[49];
    int has_clm = frame == 2048; /* lets Serum-compatible synths find the frame size */
    snprintf(clm, sizeof clm, "%-48s", "<!>2048 00000000 wavetable");
    FILE *f = fopen(path, "wb");
    if (!f) die(path);
    fwrite("RIFF", 1, 4, f); put(f, 36 + 2 * n + (has_clm ? 56 : 0) + (smp ? 8 + smpl : 0), 4);
    fwrite("WAVEfmt ", 1, 8, f); put(f, 16, 4); put(f, 1, 2); put(f, 1, 2);
    put(f, SAMPLE_RATE, 4); put(f, SAMPLE_RATE * 2, 4); put(f, 2, 2); put(f, 16, 2);
    if (has_clm) { fwrite("clm ", 1, 4, f); put(f, 48, 4); fwrite(clm, 1, 48, f); }
    if (smp) {
        fwrite("smpl", 1, 4, f); put(f, smpl, 4);
        put(f, 0, 4); put(f, 0, 4); put(f, 33600, 4); /* ns per sample */
        put(f, smp->root, 4); put(f, (uint32_t)smp->root_frac << 24, 4);
        put(f, 0, 4); put(f, 0, 4); put(f, loops, 4); put(f, 0, 4);
        if (loops) {
            put(f, 0, 4); put(f, smp->mode == PING_PONG, 4);
            put(f, smp->start, 4); put(f, smp->last, 4); put(f, smp->frac << 23, 4); put(f, 0, 4);
        }
    }
    fwrite("data", 1, 4, f); put(f, 2 * n, 4);
    for (size_t i = 0; i < n; i++) put(f, (uint16_t)data[i], 2);
    if (fclose(f)) die(path);
}

static void make_dir(const char *path) {
#ifdef _WIN32
    int r = mkdir(path);
#else
    int r = mkdir(path, 0777);
#endif
    if (r && errno != EEXIST) die(path);
}

static void export_zone(const record_t *r, const char *dir, const char *label, int size, int want) {
    char path[1024];
    uint32_t s, e;
    int stored = r->loop & 0x7F;
    int frames = want ? want : kind_of(r) == INDEXED ? stored : POSITIONS;

    if (kind_of(r) == INDEXED) { /* bit-exact copy, one frame per stored wave */
        loop_at(r, 0, &s, &e);
        int cycle = (e - s) >> 9;
        int16_t *raw = malloc(sizeof *raw * stored * cycle);
        if (!raw) die("malloc");
        for (int i = 0; i < stored * cycle; i++) raw[i] = sample(((s & ADDR_MASK) >> 9) + i);
        snprintf(path, sizeof path, "%s/native/%s_%d.wav", dir, label, cycle);
        write_wav(path, raw, (size_t)stored * cycle, cycle, NULL);
        free(raw);
    }

    double *buf = malloc(sizeof *buf * frames * size), peak = 0;
    int16_t *pcm = malloc(sizeof *pcm * frames * size);
    if (!buf || !pcm) die("malloc");
    for (int f = 0; f < frames; f++) {
        /* lowest position that selects this frame */
        int pos = kind_of(r) == INDEXED ? ((f * stored / frames) * POSITIONS + stored - 1) / stored
                : frames > 1 ? f * (POSITIONS - 1) / (frames - 1) : 0;
        loop_at(r, pos, &s, &e);
        resample(s, e, buf + (size_t)f * size, size);
    }
    for (int i = 0; i < frames * size; i++) if (fabs(buf[i]) > peak) peak = fabs(buf[i]);
    double gain = peak > 32767 ? 32767 / peak : 1; /* one gain for the table, only if it would clip */
    for (int i = 0; i < frames * size; i++) pcm[i] = (int16_t)lrint(buf[i] * gain);
    snprintf(path, sizeof path, "%s/%d/%s.wav", dir, size, label);
    write_wav(path, pcm, (size_t)frames * size, size, NULL);
    printf("%-14s %-7s %3d frames", label, kind_of(r) == INDEXED ? "indexed" : "swept", frames);
    if (gain < 1) printf("  (scaled %.2f dB to avoid clipping)", 20 * log10(gain));
    putchar('\n');
    free(buf); free(pcm);
}

/* OTIS control byte for an ordinary wave: bit 3 loops, bit 4 makes it ping-pong. */
static uint8_t control_of(const record_t *r) { return os_rom[LOOP_MODES - OS_BASE + (r->loop & 0xFF)]; }

/* One WAV per key zone, exact samples, plus an SFZ instrument mapping them. */
static void export_samples(const char *dir, const char *name, const record_t *z, int n) {
    char path[1024], base[10];
    strcpy(base, name);
    for (char *c = base; *c; c++) if (*c == ' ') *c = '_';
    snprintf(path, sizeof path, "%s/samples/%s.sfz", dir, base);
    FILE *sfz = fopen(path, "w");
    if (!sfz) die(path);
    fprintf(sfz, "// Ensoniq VFX %s\n", name);
    for (int i = 0, low = 0; i < n; low = z[i++].top_key + 1) {
        uint8_t control = control_of(&z[i]);
        sampler_t smp = { control & 0x10 ? PING_PONG : control & 8 ? FORWARD : ONE_SHOT, 0, 0, 0, 0, 0 };
        uint32_t start = (z[i].start & ADDR_MASK) >> 9, loop = (z[i].loop & ADDR_MASK) >> 9;
        uint32_t end = z[i].end & ADDR_MASK & ~0x1Fu; /* the loop end register has 4 fraction bits */
        /* some zones start inside their loop, so the file may begin before the start point */
        uint32_t first = smp.mode != ONE_SHOT && loop < start ? loop : start;
        uint32_t count = ((end + 0x1FF) >> 9) + 1 - first; /* include the end point */

        /* the pitch is unity at note * 256 + tuning = 0 (C07CE0) */
        smp.root = -z[i].tuning >> 8;
        smp.root_frac = -z[i].tuning & 0xFF;
        smp.start = loop - first;
        smp.last = (end >> 9) - first - (smp.mode == FORWARD);
        smp.frac = end & 0x1FF;

        int16_t *pcm = malloc(sizeof *pcm * count);
        if (!pcm) die("malloc");
        for (uint32_t j = 0; j < count; j++) pcm[j] = sample(first + j);
        snprintf(path, sizeof path, "%s/samples/%s_z%02d.wav", dir, base, i);
        write_wav(path, pcm, count, 0, &smp);
        free(pcm);

        fprintf(sfz, "<region> sample=%s_z%02d.wav lokey=%d hikey=%d pitch_keycenter=%d tune=%d",
                base, i, low, z[i].top_key, smp.root, -((smp.root_frac * 100 + 128) >> 8));
        if (start > first) fprintf(sfz, " offset=%u", (unsigned)(start - first));
        if (smp.mode == ONE_SHOT) fprintf(sfz, " loop_mode=no_loop\n");
        else /* SFZ has no fractional loops, so use the nearest sample */
            fprintf(sfz, " loop_mode=loop_continuous loop_type=%s loop_start=%u loop_end=%u\n",
                    smp.mode == PING_PONG ? "alternate" : "forward",
                    (unsigned)smp.start, (unsigned)(smp.last + (smp.frac >= 256)));
    }
    if (fclose(sfz)) die(path);
}

static void usage(void) {
    fprintf(stderr,
        "usage: transwaves [-r romdir] [-o outdir] [-s size] [-n frames] [-z] [-l | -t | -k]\n"
        "  -s size    samples per frame in the resampled tables (default 2048)\n"
        "  -n frames  force this many frames per table (default: as stored, 128 if swept)\n"
        "  -z         export every key zone, not just the lowest\n"
        "  -l         list all waves in the OS and exit\n"
        "  -t         print the loop registers for every transwave position and exit\n"
        "  -k         print the start, loop, end and control byte for every wave and key and exit\n");
    exit(EXIT_FAILURE);
}

int main(int argc, char *argv[]) {
    const char *roms = ".", *out = "out";
    int size = 2048, frames = 0, all_zones = 0, mode = 0, opt;
    char os_dir[1024], path[1024], name[10], label[32];

    while ((opt = getopt(argc, argv, "r:o:s:n:zltk")) != -1) switch (opt) {
        case 'r': roms = optarg; break;
        case 'o': out = optarg; break;
        case 's': size = atoi(optarg); if (size < 16 || size > MAX_FRAME) usage(); break;
        case 'n': frames = atoi(optarg); if (frames < 1 || frames > 1024) usage(); break;
        case 'z': all_zones = 1; break;
        case 'l': case 't': case 'k': mode = opt; break;
        default: usage();
    }
    if (optind != argc) usage();

    snprintf(os_dir, sizeof os_dir, "%s/vfx-v210b", roms);
    load(os_dir, "vfx210b-h.bin", os_rom, OS_SIZE / 2, 2);
    load(os_dir, "vfx210b-l.bin", os_rom + 1, OS_SIZE / 2, 2);
    load(roms, "u14.bin", u14, WAVE_SIZE, 1);
    load(roms, "u15.bin", u15, WAVE_SIZE, 1);
    load(roms, "u16.bin", u16, WAVE_SIZE, 1);

    if (!mode) {
        make_dir(out);
        snprintf(path, sizeof path, "%s/native", out); make_dir(path);
        snprintf(path, sizeof path, "%s/%d", out, size); make_dir(path);
        snprintf(path, sizeof path, "%s/samples", out); make_dir(path);
    }
    int sampled = 0;
    for (int w = 0; w < WAVE_COUNT; w++) {
        record_t z[32];
        int n = read_zones(w, z, 32);
        wave_name(w, name);
        if (kind_of(&z[0]) == NOT_TRANSWAVE) {
            if (!mode) { export_samples(out, name, z, n); sampled++; }
            for (int key = 0, i = 0; mode == 'k' && key < 128; key++) {
                if (key > z[i].top_key) i++;
                printf("%d %d %08x %08x %08x %02x\n", w, key, z[i].start & ~0x1FFu, z[i].loop, z[i].end, control_of(&z[i]));
            }
            if (mode != 'l') continue;
        }
        for (int i = 0; i < n; i++) {
            kind_t k = kind_of(&z[i]);
            if (mode == 'l') {
                printf("%3d %-9s zone %2d key<=%3d  %08x %08x %08x  %s\n", w, name, i, z[i].top_key,
                       z[i].start, z[i].loop, z[i].end, k == INDEXED ? "indexed" : k == SWEPT ? "swept" : "");
            } else if (k != NOT_TRANSWAVE && mode == 't') {
                for (int p = 0; p < POSITIONS; p++) {
                    uint32_t s, e;
                    loop_at(&z[i], p, &s, &e);
                    printf("%d %d %d %08x %08x\n", w, i, p, s, e);
                }
            } else if (!mode && k != NOT_TRANSWAVE && (i == 0 || all_zones)) {
                if (all_zones && n > 1) snprintf(label, sizeof label, "%s_z%02d", name, i);
                else snprintf(label, sizeof label, "%s", name);
                export_zone(&z[i], out, label, size, frames);
            }
        }
    }
    if (!mode) printf("%d sampled waves in %s/samples\n", sampled, out);
    return 0;
}
