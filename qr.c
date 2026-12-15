// SPDX-License-Identifier: 0BSD

/*
 * QR Code is a registered trademark of DENSO WAVE INCORPORATED in Japan
 * and other countries.
 *
 */

#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <shellapi.h>
#else
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/types.h>
#endif
#ifdef __linux__
#include <sys/prctl.h>
#endif
#ifdef __APPLE__
#include <sys/ptrace.h>
#endif
#ifdef __FreeBSD__
#include <sys/procctl.h>
#endif

/*****************************************************************************/
/* Memory wiping                                                             */
/*****************************************************************************/

/*
 * The data may be secret (keys, seeds, passwords), so no copy of it is left
 * behind in memory: every allocation remembers its size and is zeroed before
 * it is freed or resized.  malloc(), calloc(), realloc() and free() are
 * redirected to the functions below for the rest of this file.
 */

/* Calls through a volatile function pointer can't be optimized away */
static void *(*const volatile memset_volatile)(void *, int, size_t) = memset;

/* Zero memory in a way the compiler can't optimize away */
static void wipe(void *ptr, const size_t size)
{
    if (ptr != NULL && size > 0) {
        memset_volatile(ptr, 0, size);
    }
}

/* Placed in front of every allocation; the union keeps the data aligned
   to at least 16 bytes even where long double is 8 bytes (e.g. arm64 macOS) */
typedef union {
    size_t size;
    long double align_ld;
    long long align_ll;
    void *align_ptr;
    unsigned char align_16[16];
} WipeHeader;

static void *wipe_malloc(const size_t size)
{
    WipeHeader *header;

    if (size > SIZE_MAX - sizeof(WipeHeader) ||
        (header = malloc(sizeof(WipeHeader) + size)) == NULL) {
        return NULL;
    }
    header->size = size;
    return header + 1;
}

static void *wipe_calloc(const size_t count, const size_t size)
{
    void *ptr;

    if (size > 0 && count > SIZE_MAX / size) {
        return NULL;
    }
    if ((ptr = wipe_malloc(count * size)) != NULL) {
        memset(ptr, 0, count * size);
    }
    return ptr;
}

static void wipe_free(void *ptr)
{
    WipeHeader *header;

    if (ptr == NULL) {
        return;
    }
    header = (WipeHeader *)ptr - 1;
    wipe(header, sizeof(WipeHeader) + header->size);
    free(header);
}

/* Unlike realloc(), never leaves the old contents behind */
static void *wipe_realloc(void *ptr, const size_t size)
{
    size_t old_size;
    void *new_ptr;

    if (ptr == NULL) {
        return wipe_malloc(size);
    }
    old_size = ((WipeHeader *)ptr - 1)->size;
    if ((new_ptr = wipe_malloc(size)) == NULL) {
        return NULL;
    }
    memcpy(new_ptr, ptr, old_size < size ? old_size : size);
    wipe_free(ptr);
    return new_ptr;
}

#define malloc(size)        wipe_malloc(size)
#define calloc(count, size) wipe_calloc(count, size)
#define realloc(ptr, size)  wipe_realloc(ptr, size)
#define free(ptr)           wipe_free(ptr)

/* Initial size of the buffer used for reading STDIN */
#define STDIN_BUFSIZE 256

/*
 * Every character cell is split into 2x2 quadrants; a glyph is picked by
 * which quadrants are filled.  Mask bits:  1 = top left,    2 = top right,
 *                                          4 = bottom left, 8 = bottom right
 */
static const char *const glyphs[16] = {
    " ", "▘", "▝", "▀", "▖", "▌", "▞", "▛",
    "▗", "▚", "▐", "▜", "▄", "▙", "▟", "█",
};

/* ANSI terminal color reset codes */
#define FG_DF     "\x1b[39m"
#define BG_DF     "\x1b[49m"
#define BGDF_FGDF BG_DF FG_DF

/* High-contrast black-bg / white-fg sequence that resists 16-color themes */
static const char *terminal_color_seq(void)
{
    const char *colorterm = getenv("COLORTERM");
    const char *term = getenv("TERM");

    if (colorterm != NULL && (strcmp(colorterm, "truecolor") == 0 ||
                              strcmp(colorterm, "24bit") == 0)) {
        return "\x1b[48;2;0;0;0m\x1b[38;2;255;255;255m";
    }
#ifdef _WIN32
    (void)term;
    return "\x1b[48;5;16m\x1b[38;5;231m";
#else
    if (term != NULL &&
        (strstr(term, "256color") != NULL || strstr(term, "xterm") != NULL ||
         strstr(term, "screen") != NULL || strstr(term, "tmux") != NULL ||
         strstr(term, "alacritty") != NULL || strstr(term, "kitty") != NULL ||
         strstr(term, "foot") != NULL || strstr(term, "ghostty") != NULL)) {
        return "\x1b[48;5;16m\x1b[38;5;231m";
    }
    return "\x1b[40m\x1b[97m";
#endif
}

/* Newline character(s) */
#define EOL "\n"

/*****************************************************************************/
/* QR Code encoder (ISO/IEC 18004)                                           */
/*****************************************************************************/

#define QRSPEC_VERSION_MAX 40
#define QRSPEC_MAX_BYTES   7089  /* Max input bytes any QR code can hold */

/* Ways of encoding data */
typedef enum {
    QR_MODE_NUL = -1,
    QR_MODE_NUM,    /* Digits, 3 per 10 bits */
    QR_MODE_AN,     /* Digits, A-Z and " $%*+-./:", 2 per 11 bits */
    QR_MODE_8,      /* Any byte, 8 bits each */
    QR_MODE_KANJI,  /* Shift JIS double-byte characters, 13 bits each */
} QRencodeMode;

/* Error correction levels: about 7%, 15%, 25% and 30% can be restored */
typedef enum {
    QR_ECLEVEL_L,
    QR_ECLEVEL_M,
    QR_ECLEVEL_Q,
    QR_ECLEVEL_H,
} QRecLevel;

/* A QR code symbol: width x width modules, 1 for dark ones */
typedef struct {
    int version;
    int width;
    unsigned char *data;
} QRcode;

/* A run of the input encoded in a single mode */
typedef struct {
    QRencodeMode mode;
    size_t start;
    size_t length;  /* In bytes */
} Segment;

/* Error correction codewords per block, by level and version */
static const unsigned char ecc_per_block[4][41] = {
    { 0,  7, 10, 15, 20, 26, 18, 20, 24, 30, 18, 20, 24, 26, 30, 22, 24, 28,
      30, 28, 28, 28, 28, 30, 30, 26, 28, 30, 30, 30, 30, 30, 30, 30, 30, 30,
      30, 30, 30, 30, 30 },
    { 0, 10, 16, 26, 18, 24, 16, 18, 22, 22, 26, 30, 22, 22, 24, 24, 28, 28,
      26, 26, 26, 26, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28,
      28, 28, 28, 28, 28 },
    { 0, 13, 22, 18, 26, 18, 24, 18, 22, 20, 24, 28, 26, 24, 20, 30, 24, 28,
      28, 26, 30, 28, 30, 30, 30, 30, 28, 30, 30, 30, 30, 30, 30, 30, 30, 30,
      30, 30, 30, 30, 30 },
    { 0, 17, 28, 22, 16, 22, 28, 26, 26, 24, 28, 24, 28, 22, 24, 24, 30, 28,
      28, 26, 28, 30, 24, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30,
      30, 30, 30, 30, 30 },
};

/* Error correction blocks, by level and version */
static const unsigned char ecc_blocks[4][41] = {
    { 0,  1,  1,  1,  1,  1,  2,  2,  2,  2,  4,  4,  4,  4,  4,  6,  6,  6,
       6,  7,  8,  8,  9,  9, 10, 12, 12, 12, 13, 14, 15, 16, 17, 18, 19, 19,
      20, 21, 22, 24, 25 },
    { 0,  1,  1,  1,  2,  2,  4,  4,  4,  5,  5,  5,  8,  9,  9, 10, 10, 11,
      13, 14, 16, 17, 17, 18, 20, 21, 23, 25, 26, 28, 29, 31, 33, 35, 37, 38,
      40, 43, 45, 47, 49 },
    { 0,  1,  1,  2,  2,  4,  4,  6,  6,  8,  8,  8, 10, 12, 16, 12, 17, 16,
      18, 21, 20, 23, 23, 25, 27, 29, 34, 34, 35, 38, 40, 43, 45, 48, 51, 53,
      56, 59, 62, 65, 68 },
    { 0,  1,  1,  2,  4,  4,  4,  5,  6,  8,  8, 11, 11, 16, 16, 18, 16, 19,
      21, 25, 25, 25, 34, 30, 32, 35, 37, 40, 42, 45, 48, 51, 54, 57, 60, 63,
      66, 70, 74, 77, 81 },
};

/* Modules left for data and error correction once patterns are drawn */
static int raw_modules(const int version)
{
    int count = (16 * version + 128) * version + 64;

    if (version >= 2) {
        const int aligns = version / 7 + 2;
        count -= (25 * aligns - 10) * aligns - 55;
        if (version >= 7) {
            count -= 36;  /* Version information */
        }
    }
    return count;
}

static int data_codewords(const int version, const QRecLevel level)
{
    return raw_modules(version) / 8 -
           ecc_per_block[level][version] * ecc_blocks[level][version];
}

/* Length of the character count, which grows with the version */
static int count_bits(const QRencodeMode mode, const int version)
{
    static const unsigned char bits[4][3] = {
        { 10, 12, 14 }, { 9, 11, 13 }, { 8, 16, 16 }, { 8, 10, 12 },
    };

    return bits[mode][version <= 9 ? 0 : version <= 26 ? 1 : 2];
}

/* Value of an alphanumeric character, or -1 */
static int an_value(const unsigned char c)
{
    static const char table[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ $%*+-./:";
    const char *p = memchr(table, c, sizeof(table) - 1);

    return p != NULL ? (int)(p - table) : -1;
}

/* Whether a Shift JIS double-byte character that Kanji mode holds is at i */
static bool is_kanji(const unsigned char *data, const size_t size,
                     const size_t i)
{
    unsigned int code;

    if (i + 1 >= size) {
        return false;
    }
    code = (unsigned int)data[i] << 8 | data[i + 1];
    return ((code >= 0x8140 && code <= 0x9FFC) ||
            (code >= 0xE040 && code <= 0xEBBF)) &&
           data[i + 1] >= 0x40 && data[i + 1] != 0x7F && data[i + 1] <= 0xFC;
}

/* Whether the byte at i (and the next one, for Kanji) fits the mode */
static bool fits_mode(const unsigned char *data, const size_t size,
                      const size_t i, const QRencodeMode mode)
{
    switch (mode) {
        case QR_MODE_NUM:   return data[i] >= '0' && data[i] <= '9';
        case QR_MODE_AN:    return an_value(data[i]) >= 0;
        case QR_MODE_8:     return true;
        case QR_MODE_KANJI: return is_kanji(data, size, i);
        default:            return false;
    }
}

/* Bits taken by a segment in the given version, or 0 if it can't be done */
static size_t segment_bits(const Segment *seg, const int version)
{
    const size_t n = seg->length;
    const size_t chars = seg->mode == QR_MODE_KANJI ? n / 2 : n;
    size_t bits;

    if (chars >= (size_t)1 << count_bits(seg->mode, version)) {
        return 0;
    }
    switch (seg->mode) {
        case QR_MODE_NUM:
            bits = 10 * (n / 3) + (n % 3 == 2 ? 7 : n % 3 == 1 ? 4 : 0);
            break;
        case QR_MODE_AN:
            bits = 11 * (n / 2) + 6 * (n % 2);
            break;
        case QR_MODE_8:
            bits = 8 * n;
            break;
        default:
            bits = 13 * chars;
            break;
    }
    return 4 + (size_t)count_bits(seg->mode, version) + bits;
}

/*
 * Split the data into the segments that take the fewest bits in versions
 * like the given one, by dynamic programming: cost[i][m] is the least cost of
 * encoding the first i bytes with a segment of mode m open at the end.  Costs
 * are in sixths of bits, as the cost of a character in numeric (10/3 bits)
 * and alphanumeric (11/2) modes is fractional; closed segments round up to
 * whole bits, which is exact for all modes.
 */
static Segment *split(const unsigned char *data, const size_t size,
                      const int version, const bool kanji, size_t *count)
{
    static const unsigned long char_cost[4] = { 20, 33, 48, 78 };
    const int modes = kanji ? 4 : 3;
    const unsigned long none = (unsigned long)-1;
    unsigned long *cost = malloc((size + 1) * 4 * sizeof(unsigned long));
    signed char *from = malloc((size + 1) * 4);  /* Previous mode, or -1 */
    Segment *segments = NULL;
    unsigned long best = none;
    size_t i, n, pos;
    int m, k, mode = 0;

    *count = 0;
    if (cost == NULL || from == NULL) {
        goto done;
    }
    for (i = 0; i < (size + 1) * 4; i++) {
        cost[i] = none;
    }

    for (i = 0; i < size; i++) {
        /* Cheapest way to end every segment before byte i */
        unsigned long closed = i == 0 ? 0 : none;
        int closed_mode = -1;

        for (k = 0; k < modes && i > 0; k++) {
            if (cost[i * 4 + k] != none &&
                (cost[i * 4 + k] + 5) / 6 * 6 < closed) {
                closed = (cost[i * 4 + k] + 5) / 6 * 6;
                closed_mode = k;
            }
        }

        for (m = 0; m < modes; m++) {
            const size_t next = i + (m == QR_MODE_KANJI ? 2 : 1);
            const unsigned long head = (unsigned long)
                (4 + count_bits((QRencodeMode)m, version)) * 6;
            unsigned long c;

            if (!fits_mode(data, size, i, (QRencodeMode)m)) {
                continue;
            }
            /* Carry on with the segment in progress... */
            if (cost[i * 4 + m] != none) {
                c = cost[i * 4 + m] + char_cost[m];
                if (c < cost[next * 4 + m]) {
                    cost[next * 4 + m] = c;
                    from[next * 4 + m] = (signed char)m;
                }
            }
            /* ...or start a new one */
            if (closed != none) {
                c = closed + head + char_cost[m];
                if (c < cost[next * 4 + m]) {
                    cost[next * 4 + m] = c;
                    from[next * 4 + m] = (signed char)(closed_mode < 0
                                                      ? -1 : closed_mode + 4);
                }
            }
        }
    }

    for (m = 0; m < modes; m++) {
        if (cost[size * 4 + m] != none &&
            (cost[size * 4 + m] + 5) / 6 * 6 < best) {
            best = (cost[size * 4 + m] + 5) / 6 * 6;
            mode = m;
        }
    }
    if (best == none) {
        goto done;
    }

    /* Walk back through the choices: from[] holds m to carry on a segment
       of mode m, k + 4 to start one after a segment of mode k, and -1 to
       start the first one; segments come out last first */
    if ((segments = calloc(size, sizeof(Segment))) == NULL) {
        goto done;
    }
    for (pos = size, n = 0; pos > 0; n++) {
        const size_t end = pos;
        int f;

        do {
            f = from[pos * 4 + mode];
            pos -= mode == QR_MODE_KANJI ? 2 : 1;
        } while (f == mode);
        segments[n].mode = (QRencodeMode)mode;
        segments[n].start = pos;
        segments[n].length = end - pos;
        mode = f - 4;
    }
    for (i = 0; i < n / 2; i++) {
        const Segment tmp = segments[i];
        segments[i] = segments[n - 1 - i];
        segments[n - 1 - i] = tmp;
    }
    *count = n;

done:
    free(cost);
    free(from);
    return segments;
}

/* Append the lowest `n` bits of value to a bit stream */
static void put_bits(unsigned char *stream, size_t *pos,
                     const unsigned long value, int n)
{
    while (n-- > 0) {
        if ((value >> n) & 1) {
            stream[*pos >> 3] |= (unsigned char)(0x80 >> (*pos & 7));
        }
        (*pos)++;
    }
}

static void put_segment(unsigned char *stream, size_t *pos,
                        const Segment *seg, const unsigned char *data,
                        const int version)
{
    static const unsigned char indicator[4] = { 1, 2, 4, 8 };
    const unsigned char *p = data + seg->start;
    const size_t n = seg->length;
    size_t i;

    put_bits(stream, pos, indicator[seg->mode], 4);
    put_bits(stream, pos, seg->mode == QR_MODE_KANJI ? n / 2 : n,
             count_bits(seg->mode, version));

    switch (seg->mode) {
        case QR_MODE_NUM:
            for (i = 0; i < n; i += 3) {
                const size_t digits = n - i < 3 ? n - i : 3;
                unsigned long value = 0;
                size_t j;
                for (j = 0; j < digits; j++) {
                    value = value * 10 + (unsigned long)(p[i + j] - '0');
                }
                put_bits(stream, pos, value, (int)(digits * 3 + 1));
            }
            break;
        case QR_MODE_AN:
            for (i = 0; i + 1 < n; i += 2) {
                put_bits(stream, pos, (unsigned long)(an_value(p[i]) * 45 +
                                                      an_value(p[i + 1])), 11);
            }
            if (n % 2) {
                put_bits(stream, pos, (unsigned long)an_value(p[n - 1]), 6);
            }
            break;
        case QR_MODE_8:
            for (i = 0; i < n; i++) {
                put_bits(stream, pos, p[i], 8);
            }
            break;
        default:
            for (i = 0; i < n; i += 2) {
                unsigned int code = (unsigned int)p[i] << 8 | p[i + 1];
                code -= code <= 0x9FFC ? 0x8140 : 0xC140;
                put_bits(stream, pos, (code >> 8) * 0xC0 + (code & 0xFF), 13);
            }
            break;
    }
}

/* Multiplication in GF(2^8) modulo x^8 + x^4 + x^3 + x^2 + 1 */
static unsigned char gf_mul(unsigned char x, unsigned char y)
{
    unsigned char z = 0;
    int i;

    for (i = 7; i >= 0; i--) {
        z = (unsigned char)((z << 1) ^ ((z >> 7) * 0x11D));
        z ^= (unsigned char)(((y >> i) & 1) * x);
    }
    return z;
}

/* Product of (x - 2^i) for i < degree, leading term omitted */
static void rs_generator(const int degree, unsigned char *generator)
{
    unsigned char root = 1;
    int i, j;

    memset(generator, 0, (size_t)degree);
    generator[degree - 1] = 1;
    for (i = 0; i < degree; i++) {
        for (j = 0; j < degree; j++) {
            generator[j] = gf_mul(generator[j], root);
            if (j + 1 < degree) {
                generator[j] ^= generator[j + 1];
            }
        }
        root = gf_mul(root, 0x02);
    }
}

/* Reed-Solomon error correction codewords of a block */
static void reed_solomon(const unsigned char *data, const int size,
                         const unsigned char *generator, const int degree,
                         unsigned char *ecc)
{
    int i, j;

    /* Remainder of the division by the generator */
    memset(ecc, 0, (size_t)degree);
    for (i = 0; i < size; i++) {
        const unsigned char factor = data[i] ^ ecc[0];
        memmove(ecc, ecc + 1, (size_t)degree - 1);
        ecc[degree - 1] = 0;
        for (j = 0; j < degree; j++) {
            ecc[j] ^= gf_mul(generator[j], factor);
        }
    }
}

/*
 * Split data codewords into blocks, add their error correction codewords and
 * interleave them all: first byte of every block, second byte, and so on.
 */
static void interleave(const unsigned char *data, const int version,
                       const QRecLevel level, unsigned char *out)
{
    const int blocks = ecc_blocks[level][version];
    const int ecc_len = ecc_per_block[level][version];
    const int raw = raw_modules(version) / 8;
    const int short_blocks = blocks - raw % blocks;
    const int short_data = raw / blocks - ecc_len;
    const int data_len = data_codewords(version, level);
    unsigned char generator[30];
    unsigned char ecc[30];
    int b, j, k;

    rs_generator(ecc_len, generator);
    for (b = 0; b < blocks; b++) {
        const int len = short_data + (b < short_blocks ? 0 : 1);

        reed_solomon(data, len, generator, ecc_len, ecc);
        for (j = 0, k = b; j < len; j++, k += blocks) {
            if (j == short_data) {
                k -= short_blocks;  /* Only long blocks have this byte */
            }
            out[k] = data[j];
        }
        for (j = 0, k = data_len + b; j < ecc_len; j++, k += blocks) {
            out[k] = ecc[j];
        }
        data += len;
    }
    wipe(ecc, sizeof(ecc));
}

/* Symbol being drawn: modules, plus which ones belong to patterns */
typedef struct {
    int size;
    unsigned char *modules;
    unsigned char *function;
} Matrix;

static void set_function(Matrix *m, const int x, const int y, const bool dark)
{
    m->modules[y * m->size + x] = dark;
    m->function[y * m->size + x] = 1;
}

/* Centers of alignment patterns along either axis */
static int alignment_positions(const int version, int positions[7])
{
    const int count = version / 7 + 2;
    const int step = (version * 8 + count * 3 + 5) / (count * 4 - 4) * 2;
    int i, pos;

    if (version == 1) {
        return 0;
    }
    positions[0] = 6;
    for (i = count - 1, pos = version * 4 + 10; i >= 1; i--, pos -= step) {
        positions[i] = pos;
    }
    return count;
}

/* Format information: error correction level and mask, with BCH code */
static void draw_format(Matrix *m, const QRecLevel level, const int mask)
{
    static const int level_bits[4] = { 1, 0, 3, 2 };
    const int data = level_bits[level] << 3 | mask;
    int rem = data, bits, i;

    for (i = 0; i < 10; i++) {
        rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    }
    bits = (data << 10 | rem) ^ 0x5412;

    for (i = 0; i <= 5; i++) {
        set_function(m, 8, i, (bits >> i) & 1);
    }
    set_function(m, 8, 7, (bits >> 6) & 1);
    set_function(m, 8, 8, (bits >> 7) & 1);
    set_function(m, 7, 8, (bits >> 8) & 1);
    for (i = 9; i < 15; i++) {
        set_function(m, 14 - i, 8, (bits >> i) & 1);
    }
    for (i = 0; i < 8; i++) {
        set_function(m, m->size - 1 - i, 8, (bits >> i) & 1);
    }
    for (i = 8; i < 15; i++) {
        set_function(m, 8, m->size - 15 + i, (bits >> i) & 1);
    }
    set_function(m, 8, m->size - 8, true);  /* Always dark */
}

static void draw_patterns(Matrix *m, const int version)
{
    const int size = m->size;
    int positions[7];
    const int aligns = alignment_positions(version, positions);
    int i, j, dx, dy;

    /* Timing patterns */
    for (i = 0; i < size; i++) {
        set_function(m, 6, i, i % 2 == 0);
        set_function(m, i, 6, i % 2 == 0);
    }

    /* Finder patterns, with their separators */
    for (i = 0; i < 3; i++) {
        const int cx = i == 1 ? size - 4 : 3;
        const int cy = i == 2 ? size - 4 : 3;
        for (dy = -4; dy <= 4; dy++) {
            for (dx = -4; dx <= 4; dx++) {
                const int dist = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
                const int x = cx + dx, y = cy + dy;
                if (x >= 0 && x < size && y >= 0 && y < size) {
                    set_function(m, x, y, dist != 2 && dist != 4);
                }
            }
        }
    }

    /* Alignment patterns, except where finder patterns are */
    for (i = 0; i < aligns; i++) {
        for (j = 0; j < aligns; j++) {
            if ((i == 0 && j == 0) || (i == 0 && j == aligns - 1) ||
                (i == aligns - 1 && j == 0)) {
                continue;
            }
            for (dy = -2; dy <= 2; dy++) {
                for (dx = -2; dx <= 2; dx++) {
                    const int dist = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
                    set_function(m, positions[i] + dx, positions[j] + dy,
                                 dist != 1);
                }
            }
        }
    }

    /* Reserve the format information area */
    draw_format(m, QR_ECLEVEL_L, 0);

    /* Version information, with BCH code */
    if (version >= 7) {
        int rem = version, bits;
        for (i = 0; i < 12; i++) {
            rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
        }
        bits = version << 12 | rem;
        for (i = 0; i < 18; i++) {
            const bool dark = (bits >> i) & 1;
            const int a = size - 11 + i % 3, b = i / 3;
            set_function(m, a, b, dark);
            set_function(m, b, a, dark);
        }
    }
}

/* Place codewords in two-module-wide columns, zigzagging up and down */
static void draw_codewords(Matrix *m, const unsigned char *codewords,
                           const int count)
{
    const int size = m->size;
    long i = 0;
    int right, vert, j;

    for (right = size - 1; right >= 1; right -= 2) {
        if (right == 6) {
            right = 5;  /* Skip the vertical timing pattern */
        }
        for (vert = 0; vert < size; vert++) {
            for (j = 0; j < 2; j++) {
                const int x = right - j;
                const bool upward = ((right + 1) & 2) == 0;
                const int y = upward ? size - 1 - vert : vert;
                if (!m->function[y * size + x] && i < (long)count * 8) {
                    m->modules[y * size + x] =
                        (codewords[i >> 3] >> (7 - (i & 7))) & 1;
                    i++;
                }
                /* Remainder bits stay light */
            }
        }
    }
}

/* Flip data modules where the mask pattern says so (twice undoes it) */
static void apply_mask(Matrix *m, const int mask)
{
    int x, y;

    for (y = 0; y < m->size; y++) {
        for (x = 0; x < m->size; x++) {
            bool flip;
            switch (mask) {
                case 0:  flip = (x + y) % 2 == 0;                     break;
                case 1:  flip = y % 2 == 0;                           break;
                case 2:  flip = x % 3 == 0;                           break;
                case 3:  flip = (x + y) % 3 == 0;                     break;
                case 4:  flip = (x / 3 + y / 2) % 2 == 0;             break;
                case 5:  flip = x * y % 2 + x * y % 3 == 0;           break;
                case 6:  flip = (x * y % 2 + x * y % 3) % 2 == 0;     break;
                default: flip = ((x + y) % 2 + x * y % 3) % 2 == 0;  break;
            }
            if (flip && !m->function[y * m->size + x]) {
                m->modules[y * m->size + x] ^= 1;
            }
        }
    }
}

/* Remember the length of a finished run, newest first */
static void add_run(int history[7], int length, const int size)
{
    if (history[0] == 0) {
        length += size;  /* The light border before the first run */
    }
    memmove(history + 1, history, 6 * sizeof(int));
    history[0] = length;
}

/* Count finder-like patterns (1:1:3:1:1 with light space) ending the runs */
static int finder_like(const int history[7])
{
    const int n = history[1];
    const bool core = n > 0 && history[2] == n && history[3] == n * 3 &&
                      history[4] == n && history[5] == n;

    return (core && history[0] >= n * 4 && history[6] >= n) +
           (core && history[6] >= n * 4 && history[0] >= n);
}

static int finder_like_at_end(const bool dark, int length, int history[7],
                              const int size)
{
    if (dark) {
        add_run(history, length, size);
        length = 0;
    }
    add_run(history, length + size, size);  /* The light border after */
    return finder_like(history);
}

/* How hard the symbol is to scan, by the four rules of the standard */
static long penalty(const Matrix *m)
{
    const int size = m->size;
    long score = 0;
    long dark = 0, total = (long)size * size;
    int pass, i, j;

    /* Runs of 5 or more modules of the same color, and finder-like patterns,
       in rows (pass 0) and columns (pass 1) */
    for (pass = 0; pass < 2; pass++) {
        for (i = 0; i < size; i++) {
            int history[7] = { 0 };
            bool color = false;
            int run = 0;
            for (j = 0; j < size; j++) {
                const bool c = pass == 0 ? m->modules[i * size + j]
                                         : m->modules[j * size + i];
                if (c == color) {
                    run++;
                    if (run == 5) {
                        score += 3;
                    } else if (run > 5) {
                        score++;
                    }
                } else {
                    add_run(history, run, size);
                    if (!color) {
                        score += finder_like(history) * 40;
                    }
                    color = c;
                    run = 1;
                }
            }
            score += finder_like_at_end(color, run, history, size) * 40;
        }
    }

    /* 2x2 blocks of the same color */
    for (i = 0; i < size - 1; i++) {
        for (j = 0; j < size - 1; j++) {
            const unsigned char c = m->modules[i * size + j];
            if (c == m->modules[i * size + j + 1] &&
                c == m->modules[(i + 1) * size + j] &&
                c == m->modules[(i + 1) * size + j + 1]) {
                score += 3;
            }
        }
    }

    /* Proportion of dark modules, away from 50% in steps of 5% */
    for (i = 0; i < size * size; i++) {
        dark += m->modules[i];
    }
    score += ((labs(dark * 20 - total * 10) + total - 1) / total - 1) * 10;

    return score;
}

/* Draw the symbol for the given segments; mask -1 picks the best one */
static QRcode *draw_symbol(const unsigned char *data, const Segment *segments,
                           const size_t count, const int version,
                           const QRecLevel level, int mask, const bool eci)
{
    const int capacity = data_codewords(version, level);
    const int raw = raw_modules(version) / 8;
    unsigned char *stream = calloc((size_t)capacity, 1);
    unsigned char *codewords = calloc((size_t)raw, 1);
    QRcode *code = calloc(1, sizeof(QRcode));
    Matrix m = { 17 + 4 * version, NULL, NULL };
    size_t pos = 0, i;
    long best = -1;

    m.modules = calloc((size_t)m.size * (size_t)m.size, 1);
    m.function = calloc((size_t)m.size * (size_t)m.size, 1);
    if (stream == NULL || codewords == NULL || code == NULL ||
        m.modules == NULL || m.function == NULL) {
        free(m.modules);
        free(code);
        code = NULL;
        goto done;
    }

    /* Optional ECI 000026 (UTF-8) header: 4-bit mode 0111 + 8-bit number 26 */
    if (eci) {
        put_bits(stream, &pos, 7, 4);
        put_bits(stream, &pos, 26, 8);
    }

    /* Data bits, terminator, padding to a byte, then pad codewords */
    for (i = 0; i < count; i++) {
        put_segment(stream, &pos, &segments[i], data, version);
    }
    pos += (size_t)capacity * 8 - pos < 4 ? (size_t)capacity * 8 - pos : 4;
    pos = (pos + 7) / 8;
    for (i = 0; pos < (size_t)capacity; pos++, i++) {
        stream[pos] = i % 2 ? 0x11 : 0xEC;
    }

    interleave(stream, version, level, codewords);
    draw_patterns(&m, version);
    draw_codewords(&m, codewords, raw);

    if (mask < 0) {
        for (i = 0; i < 8; i++) {
            long score;
            apply_mask(&m, (int)i);
            draw_format(&m, level, (int)i);
            score = penalty(&m);
            if (best < 0 || score < best) {
                best = score;
                mask = (int)i;
            }
            apply_mask(&m, (int)i);
        }
    }
    apply_mask(&m, mask);
    draw_format(&m, level, mask);

    code->version = version;
    code->width = m.size;
    code->data = m.modules;

done:
    free(stream);
    free(codewords);
    free(m.function);
    return code;
}

/*
 * Encode data in the smallest version that's at least `version` (0 for any)
 * and holds it: as the best mix of numeric, alphanumeric and 8-bit segments
 * (and Kanji ones, if `mode` is QR_MODE_KANJI) when `mixed`, otherwise as a
 * single segment of the given mode.  `mask` is the mask pattern to use, -1
 * to pick the best one.  Returns NULL if the data doesn't fit, or can't be
 * encoded in that mode.
 */
static QRcode *qr_encode(const unsigned char *data, const size_t size,
                         const int version, const QRecLevel level,
                         const QRencodeMode mode, const bool mixed,
                         const int mask, const bool eci, const char **error)
{
    static const char *const unfit[] = {
        "input can't be encoded in numeric mode (-m n)",
        "input can't be encoded in alphanumeric mode (-m a)",
        "input can't be encoded in 8-bit mode (-m 8)",
        "input can't be encoded in Kanji mode (-m k)",
    };
    const char *reason = "input is too long for a QR code";
    Segment *segments = NULL;
    Segment single = { mode, 0, size };
    size_t count = 0, i;
    int v, group = -1;
    QRcode *code = NULL;

    if (!mixed) {
        for (i = 0; i < size; i += mode == QR_MODE_KANJI ? 2 : 1) {
            if (!fits_mode(data, size, i, mode)) {
                if (error != NULL) {
                    *error = unfit[mode];
                }
                return NULL;
            }
        }
    }

    if (size > QRSPEC_MAX_BYTES) {
        if (error != NULL) {
            *error = reason;
        }
        return NULL;
    }

    for (v = version > 0 ? version : 1; v <= QRSPEC_VERSION_MAX; v++) {
        const int g = v <= 9 ? 0 : v <= 26 ? 1 : 2;
        size_t bits = eci ? 12 : 0;

        /* The best split depends on the character count lengths */
        if (mixed && g != group) {
            free(segments);
            if ((segments = split(data, size, v, mode == QR_MODE_KANJI,
                                  &count)) == NULL && size > 0) {
                reason = "out of memory";
                break;
            }
            group = g;
        }
        for (i = 0; i < (mixed ? count : 1); i++) {
            const size_t b = segment_bits(mixed ? &segments[i] : &single, v);
            if (b == 0) {
                bits = (size_t)-1;
                break;
            }
            bits += b;
        }
        if (bits <= (size_t)data_codewords(v, level) * 8) {
            code = draw_symbol(data, mixed ? segments : &single,
                               mixed ? count : 1, v, level, mask, eci);
            reason = "out of memory";
            break;
        }
    }

    free(segments);
    if (code == NULL && error != NULL) {
        *error = reason;
    }
    return code;
}

static void qrcode_free(QRcode *code)
{
    if (code != NULL) {
        free(code->data);
        free(code);
    }
}

typedef enum {
    OUTPUT_TEXT,
    OUTPUT_SVG,
    OUTPUT_PNG,
} OutputFormat;

typedef struct {
    QRencodeMode encode_mode;
    int   version;
    QRecLevel ec_level;
    bool  large;
    bool  compact;
    int   border;
    bool  invert;
    bool  plain;
    bool  unicode;
    bool  eci;         /* Prefix with ECI 000026 (UTF-8) header */
    OutputFormat output;
    int   format;      /* Format (animated QR codes) */
    int   data_type;   /* DataType (animated QR codes) */
    char  ur_type[64]; /* Custom UR type (empty = default BYTES / CRYPTO-PSBT) */
    int   fps;
    int   frames;      /* Number of frames to output, 0 = default */
    bool  raw;
} Options;

/* Unicode BOM */
const char *utf8_bom = "\xEF\xBB\xBF";

/* Help message */
const char *help_msg =
    "Usage: qr [OPTIONS] STRING" EOL
    "  or:  cat FILE | qr [OPTIONS]" EOL
    EOL
    "Options:" EOL
    "  -m, --mode        QR mode       [na8k] (n = number, a = alphabet, 8 = 8-bit, "
                                      "k = Kanji)" EOL
    "  -v, --qr-version  QR version    [1-40] (the default is 10 for -a)" EOL
    "  -e, --ec-level    QR EC level   [lmqh] or [1-4]" EOL
    "  -l, --large       use two characters per block" EOL
    "  -c, --compact     compact mode" EOL
    "  -b, --border      border width  [1-4] (the default is 1, or 4 for svg/png)" EOL
    "  -i, --invert      invert colors" EOL
    "  -p, --plain       force colorless output" EOL
    "  -o, --output      output format [text|svg|png] (the default is text)" EOL
    "  -u, --utf8-bom    add a UTF-8 BOM to the encoded data" EOL
    "  -U, --utf8-eci    signal UTF-8 via ECI 26 (without a BOM)" EOL
    "  -a, --animate     animate data  [bbqr|bbqr-hex|bbqr-base32|bbqr-zlib|ur|numbered|txqr]" EOL
    "  -t, --type        data type     [auto|psbt|tx|json|cbor|text|binary|ur:TYPE] (for -a)" EOL
    "  -f, --fps         frame rate    [1-30] (frames per second, the default is 4)" EOL
    "  -n, --frames      number of frames to output (for -a)" EOL
    "  -r, --raw         print frame contents instead of QR codes (for -a)" EOL
    "  -h, --help        print help info and exit" EOL
    "  -V, --version     print version info and exit" EOL
;

void print_help_msg(void)
{
    printf("%s" EOL, help_msg);
}

void print_version(void)
{
    printf("qr %s" EOL, VERSION);
}

void print_error(const char *message)
{
    fprintf(stderr, "Error: %s" EOL, message);
}

/*
 * Read the whole stream into a buffer (caller frees it).  The buffer is also
 * NUL-terminated, but may contain NUL bytes: its length is stored in *size.
 */
char *read_stream(FILE *stream, size_t *size)
{
    size_t capacity = STDIN_BUFSIZE;
    size_t length = 0;
    size_t n;
    char *buffer = malloc(capacity);
    char *tmp;

    if (buffer == NULL) {
        return NULL;
    }

    while ((n = fread(buffer + length, 1, capacity - length - 1, stream)) > 0) {
        length += n;

        if (length == capacity - 1) {
            if (capacity > SIZE_MAX / 2) {
                free(buffer);
                return NULL;
            }
            capacity *= 2;
            if ((tmp = realloc(buffer, capacity)) == NULL) {
                free(buffer);
                return NULL;
            }
            buffer = tmp;
        }
    }

    if (ferror(stream)) {
        free(buffer);
        return NULL;
    }

    buffer[length] = '\0';
    *size = length;
    return buffer;
}

static inline bool str_has_utf8_bom(const char *string)
{
    return (strncmp(string, utf8_bom, strlen(utf8_bom)) == 0);
}

/* Parse a whole decimal number within [min, max] */
bool parse_int(const char *string, int min, int max, int *result)
{
    char *end;
    long value = strtol(string, &end, 10);

    if (end == string || *end != '\0' || value < min || value > max) {
        return false;
    }

    *result = (int)value;
    return true;
}

/* Growable byte buffer */
typedef struct {
    unsigned char *data;
    size_t size;
    size_t capacity;
} Buffer;

bool buffer_append(Buffer *buf, const void *data, const size_t size);

static bool buffer_puts(Buffer *buf, const char *text)
{
    return buffer_append(buf, text, strlen(text));
}

/* Write the buffer to STDOUT in one go, then wipe it for reuse */
static bool buffer_flush(Buffer *buf)
{
    const bool ok = fwrite(buf->data, 1, buf->size, stdout) == buf->size &&
                    fflush(stdout) == 0;

    wipe(buf->data, buf->capacity);
    buf->size = 0;
    return ok;
}

/*
 * Tell whether the quadrant-sized module at (x, y) of the bordered symbol is
 * filled.  Modules beyond the symbol (the unused half of the last row or
 * column of character cells) are never filled.
 */
static inline bool is_filled(const QRcode *code, const int border,
                             const bool invert, const int x, const int y)
{
    const int width = code->width;
    const int size = width + border * 2;
    const int dx = x - border;
    const int dy = y - border;
    bool dark;

    if (x >= size || y >= size) {
        return false;
    }

    dark = dx >= 0 && dy >= 0 && dx < width && dy < width &&
           (code->data[dy * width + dx] & 1);

    /* Light modules are drawn by default (meant for dark backgrounds) */
    return invert ? dark : !dark;
}

/*
 * Render the QR code as text.  One module spans module_w x module_h
 * quadrants: 2x1 (normal), 1x1 (compact), 4x2 (large), 2x2 (large compact).
 * Returns the number of text rows, or -1 when out of memory.
 */
int render_qr(Buffer *out, const QRcode *code, const int border,
              const bool invert, const bool paint,
              const int module_w, const int module_h)
{
    const int size = code->width + border * 2;
    const int cols = (size * module_w + 1) / 2;
    const int rows = (size * module_h + 1) / 2;
    const char *const color_on = paint ? terminal_color_seq() : NULL;
    int cx, cy, q;
    bool ok = true;

    for (cy = 0; cy < rows; cy++) {
        bool reset_bg = false;

        if (paint) {
            ok = ok && buffer_puts(out, color_on);
        }

        for (cx = 0; cx < cols; cx++) {
            unsigned char mask = 0;
            bool partial = false;

            for (q = 0; q < 4; q++) {
                const int qx = cx * 2 + (q & 1);
                const int qy = cy * 2 + (q >> 1);

                if (qx >= size * module_w || qy >= size * module_h) {
                    partial = true;
                } else if (is_filled(code, border, invert,
                                     qx / module_w, qy / module_h)) {
                    mask |= 1 << q;
                }
            }

            /* Keep the part of the cell beyond the symbol transparent */
            if (paint && !invert && partial && !reset_bg) {
                ok = ok && buffer_puts(out, BG_DF);
                reset_bg = true;
            }

            ok = ok && buffer_puts(out, glyphs[mask]);
        }

        if (paint) {
            ok = ok && buffer_puts(out, BGDF_FGDF);
        }
        ok = ok && buffer_puts(out, EOL);
    }

    return ok ? rows : -1;
}

QRencodeMode get_qr_encode_mode(const char *encode_mode)
{
    if (encode_mode[0] == '\0' || encode_mode[1] != '\0') {
        return QR_MODE_NUL;
    }

    switch (encode_mode[0]) {
        case 'n':
        case 'N':
            return QR_MODE_NUM;

        case 'a':
        case 'A':
            return QR_MODE_AN;

        case '8':
            return QR_MODE_8;

        case 'k':
        case 'K':
            return QR_MODE_KANJI;

        default:
            return QR_MODE_NUL;
    }
}

/* Returns -1 for an invalid level */
int get_qr_ec_level(const char *ec_level)
{
    if (ec_level[0] == '\0' || ec_level[1] != '\0') {
        return -1;
    }

    switch (ec_level[0]) {
        case '1':
        case 'l':
        case 'L':
            return QR_ECLEVEL_L;

        case '2':
        case 'm':
        case 'M':
            return QR_ECLEVEL_M;

        case '3':
        case 'q':
        case 'Q':
            return QR_ECLEVEL_Q;

        case '4':
        case 'h':
        case 'H':
            return QR_ECLEVEL_H;

        default:
            return -1;
    }
}

/* Encode the whole input as a single segment of the given mode */
QRcode *encode_as(const char *str, const size_t size, const int version,
                  const QRecLevel level, const QRencodeMode mode)
{
    return qr_encode((const unsigned char *)str, size, version, level, mode,
                     false, -1, false, NULL);
}

/*
 * Encode the input as the best mix of modes (with Kanji allowed for -m k),
 * or as a single segment when numeric (-m n) or alphanumeric (-m a) is forced.
 * On failure, *error tells why.
 */
QRcode *encode(const char *str, const size_t size, const int version,
               const QRecLevel level, const QRencodeMode mode,
               const bool eci, const char **error)
{
    return qr_encode((const unsigned char *)str, size, version, level, mode,
                     mode == QR_MODE_8 || mode == QR_MODE_KANJI, -1, eci, error);
}

/*****************************************************************************/
/* Animated QR codes                                                         */
/*****************************************************************************/

/* Formats for splitting data into a series of QR codes (-a) */
typedef enum {
    FORMAT_NONE,
    FORMAT_BBQR,        /* zlib if it helps, else base32 */
    FORMAT_BBQR_HEX,
    FORMAT_BBQR_BASE32,
    FORMAT_BBQR_ZLIB,
    FORMAT_UR,
    FORMAT_NUMBERED,    /* "p1of3 ..." */
    FORMAT_TXQR,
} Format;

/* Kinds of data (-t) */
typedef enum {
    TYPE_AUTO,
    TYPE_PSBT,
    TYPE_TX,
    TYPE_JSON,
    TYPE_CBOR,
    TYPE_TEXT,
    TYPE_BINARY,
} DataType;

/* Default QR version of animation frames, and default frame rate */
#define ANIM_VERSION 10
#define ANIM_FPS     4


/* A series of frames (QR code contents) */
typedef struct {
    Buffer *frames;
    size_t count;       /* Frames needed to transfer the data */
    QRencodeMode mode;  /* QR_MODE_AN or QR_MODE_8 */
    int version;        /* Version of every frame, 0 = smallest that fits */
    /* Generates frames past the first `count` ones (for fountain codes);
       without it, the frames repeat */
    bool (*more)(void *ctx, size_t index, Buffer *frame);
    void (*more_free)(void *ctx);
    void *ctx;
} Animation;

Format get_format(const char *name)
{
    if (strcmp(name, "bbqr") == 0)        return FORMAT_BBQR;
    if (strcmp(name, "bbqr-hex") == 0)    return FORMAT_BBQR_HEX;
    if (strcmp(name, "bbqr-base32") == 0) return FORMAT_BBQR_BASE32;
    if (strcmp(name, "bbqr-zlib") == 0)   return FORMAT_BBQR_ZLIB;
    if (strcmp(name, "ur") == 0)          return FORMAT_UR;
    if (strcmp(name, "numbered") == 0)    return FORMAT_NUMBERED;
    if (strcmp(name, "txqr") == 0)        return FORMAT_TXQR;
    return FORMAT_NONE;
}

/* Returns -1 for an unknown type */
int get_data_type(const char *name)
{
    static const char *const names[] = {
        "auto", "psbt", "tx", "json", "cbor", "text", "binary",
    };
    int i;

    for (i = 0; i < (int)(sizeof(names) / sizeof(names[0])); i++) {
        if (strcmp(name, names[i]) == 0) {
            return i;
        }
    }
    return -1;
}

/* Parse a custom UR type ("ur:TYPE") per BCR-2020-005 and uppercase it */
static bool parse_ur_type(const char *arg, char out[64])
{
    const char *p;
    size_t len = 0;

    if ((arg[0] != 'u' && arg[0] != 'U') ||
        (arg[1] != 'r' && arg[1] != 'R') || arg[2] != ':') {
        return false;
    }
    p = arg + 3;
    if (!((p[0] >= 'a' && p[0] <= 'z') || (p[0] >= 'A' && p[0] <= 'Z'))) {
        return false;
    }
    for (; p[len] != '\0'; len++) {
        const char c = p[len];
        if (len >= 63) {
            return false;
        }
        if (c >= 'a' && c <= 'z') {
            out[len] = (char)(c - 'a' + 'A');
        } else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-') {
            out[len] = c;
        } else {
            return false;
        }
    }
    out[len] = '\0';
    return true;
}

bool buffer_append(Buffer *buf, const void *data, const size_t size)
{
    if (size > SIZE_MAX - buf->size - 1) {
        return false;
    }
    /* Grow geometrically: every reallocation copies (and wipes) it all */
    if (buf->size + size + 1 > buf->capacity) {
        const size_t needed = buf->size + size + 1;
        size_t capacity = buf->capacity > 0 ? buf->capacity : 64;
        unsigned char *tmp;

        while (capacity < needed) {
            if (capacity > SIZE_MAX / 2) {
                capacity = needed;
                break;
            }
            capacity *= 2;
        }
        if ((tmp = realloc(buf->data, capacity)) == NULL) {
            return false;
        }
        buf->data = tmp;
        buf->capacity = capacity;
    }
    if (size > 0) {
        memcpy(buf->data + buf->size, data, size);
    }
    buf->size += size;
    buf->data[buf->size] = '\0';
    return true;
}

void animation_free(Animation *anim)
{
    size_t i;

    for (i = 0; i < anim->count; i++) {
        free(anim->frames[i].data);
    }
    free(anim->frames);
    anim->frames = NULL;
    anim->count = 0;
    if (anim->more_free != NULL) {
        anim->more_free(anim->ctx);
    }
}

bool animation_add(Animation *anim, const void *data, const size_t size)
{
    Buffer *tmp = realloc(anim->frames, (anim->count + 1) * sizeof(Buffer));

    if (tmp == NULL) {
        return false;
    }
    anim->frames = tmp;
    anim->frames[anim->count] = (Buffer){ NULL, 0, 0 };
    if (!buffer_append(&anim->frames[anim->count], data, size)) {
        return false;
    }
    anim->count++;
    return true;
}

/*****************************************************************************/
/* Binary-to-text encodings                                                  */
/*****************************************************************************/

bool hex_encode(Buffer *out, const unsigned char *data, const size_t size,
                const bool upper)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    size_t i;

    for (i = 0; i < size; i++) {
        const char pair[2] = { digits[data[i] >> 4], digits[data[i] & 15] };
        if (!buffer_append(out, pair, 2)) {
            return false;
        }
    }
    return true;
}

static int hex_value(const int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Returns false if the text is not an even number of hex digits */
bool hex_decode(Buffer *out, const char *text, const size_t size)
{
    size_t i;

    if (size == 0 || size % 2 != 0) {
        return false;
    }
    for (i = 0; i < size; i += 2) {
        const int hi = hex_value(text[i]);
        const int lo = hex_value(text[i + 1]);
        unsigned char byte;

        if (hi < 0 || lo < 0) {
            return false;
        }
        byte = (unsigned char)(hi << 4 | lo);
        if (!buffer_append(out, &byte, 1)) {
            return false;
        }
    }
    return true;
}

/* RFC 4648 base32, without padding */
bool base32_encode(Buffer *out, const unsigned char *data, const size_t size)
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    unsigned int bits = 0;
    int nbits = 0;
    size_t i;

    for (i = 0; i < size; i++) {
        bits = (bits << 8) | data[i];
        nbits += 8;
        while (nbits >= 5) {
            nbits -= 5;
            if (!buffer_append(out, &alphabet[(bits >> nbits) & 31], 1)) {
                return false;
            }
        }
    }
    if (nbits > 0) {
        if (!buffer_append(out, &alphabet[(bits << (5 - nbits)) & 31], 1)) {
            return false;
        }
    }
    return true;
}

/* RFC 4648 base64, with padding */
bool base64_encode(Buffer *out, const unsigned char *data, const size_t size)
{
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i;

    for (i = 0; i < size; i += 3) {
        const unsigned long n = (unsigned long)data[i] << 16 |
                                (i + 1 < size ? (unsigned long)data[i + 1] << 8 : 0) |
                                (i + 2 < size ? data[i + 2] : 0);
        const char quad[4] = {
            alphabet[n >> 18 & 63], alphabet[n >> 12 & 63],
            i + 1 < size ? alphabet[n >> 6 & 63] : '=',
            i + 2 < size ? alphabet[n & 63] : '=',
        };
        if (!buffer_append(out, quad, 4)) {
            return false;
        }
    }
    return true;
}

/* RFC 4648 base64; returns false if the text is not valid base64 */
bool base64_decode(Buffer *out, const char *text, const size_t size)
{
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned int bits = 0;
    int nbits = 0;
    size_t i, padding = 0;

    if (size == 0 || size % 4 != 0) {
        return false;
    }
    for (i = 0; i < size; i++) {
        const char *p;
        unsigned char byte;

        if (text[i] == '=' && i >= size - 2) {
            padding++;
            continue;
        }
        if (padding > 0 || text[i] == '\0' ||
            (p = strchr(alphabet, text[i])) == NULL) {
            return false;
        }
        bits = (bits << 6) | (unsigned int)(p - alphabet);
        nbits += 6;
        if (nbits >= 8) {
            nbits -= 8;
            byte = (unsigned char)(bits >> nbits);
            if (!buffer_append(out, &byte, 1)) {
                return false;
            }
        }
    }
    return true;
}

/* zlib's working memory holds the data too, so it gets wiped as well */
static voidpf zlib_alloc(voidpf opaque, uInt items, uInt size)
{
    (void)opaque;
    return calloc(items, size);
}

static void zlib_free(voidpf opaque, voidpf ptr)
{
    (void)opaque;
    free(ptr);
}

/* Compress bytes with zlib using wiping allocators */
static bool deflate_stream(Buffer *out, const unsigned char *data,
                           const size_t size, const int window_bits,
                           const int level)
{
    z_stream z;
    unsigned char chunk[4096];
    const unsigned char *in = data;
    size_t remaining = size;
    int status;
    bool ok = false;

    memset(&z, 0, sizeof(z));
    z.zalloc = zlib_alloc;
    z.zfree = zlib_free;
    if (deflateInit2(&z, level, Z_DEFLATED, window_bits, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK) {
        return false;
    }
    do {
        if (z.avail_in == 0 && remaining > 0) {
            const uInt step = remaining > UINT_MAX ? UINT_MAX : (uInt)remaining;
            z.next_in = (unsigned char *)in;
            z.avail_in = step;
            in += step;
            remaining -= step;
        }
        z.next_out = chunk;
        z.avail_out = sizeof(chunk);
        status = deflate(&z, remaining == 0 ? Z_FINISH : Z_NO_FLUSH);
        if (status == Z_STREAM_ERROR ||
            !buffer_append(out, chunk, sizeof(chunk) - z.avail_out)) {
            goto done;
        }
    } while (status != Z_STREAM_END);
    ok = true;

done:
    deflateEnd(&z);
    wipe(chunk, sizeof(chunk));
    return ok;
}

/* Raw DEFLATE with a 1 KiB window, as required by BBQr */
bool deflate_raw(Buffer *out, const unsigned char *data, const size_t size)
{
    return deflate_stream(out, data, size, -10, Z_BEST_COMPRESSION);
}

/* Standard zlib stream (RFC 1950), used by PNG/APNG IDAT/fdAT chunks */
static bool deflate_zlib(Buffer *out, const unsigned char *data,
                         const size_t size)
{
    return deflate_stream(out, data, size, 15, Z_DEFAULT_COMPRESSION);
}

/*****************************************************************************/
/* Input data                                                                */
/*****************************************************************************/

/* Valid RFC 3629 UTF-8 without NUL bytes */
static bool is_utf8(const unsigned char *s, const size_t size)
{
    size_t i = 0;

    while (i < size) {
        const unsigned char c = s[i++];
        unsigned char lo = 0x80, hi = 0xBF;
        int n;

        if (c == 0) {
            return false;
        } else if (c < 0x80) {
            continue;
        } else if (c >= 0xC2 && c <= 0xDF) {
            n = 1;
        } else if (c >= 0xE0 && c <= 0xEF) {
            n = 2;
            if (c == 0xE0) lo = 0xA0;  /* Reject overlong */
            if (c == 0xED) hi = 0x9F;  /* Reject UTF-16 surrogates */
        } else if (c >= 0xF0 && c <= 0xF4) {
            n = 3;
            if (c == 0xF0) lo = 0x90;  /* Reject overlong */
            if (c == 0xF4) hi = 0x8F;  /* Reject > U+10FFFF */
        } else {
            return false;
        }

        if (i + (size_t)n > size || s[i] < lo || s[i] > hi) {
            return false;
        }
        i++;
        for (n--; n > 0; n--, i++) {
            if ((s[i] & 0xC0) != 0x80) {
                return false;
            }
        }
    }
    return true;
}

/* Copy text without any whitespace (e.g. line-wrapped base64) */
static bool strip_whitespace(Buffer *out, const char *text, const size_t size)
{
    size_t i;

    if (!buffer_append(out, "", 0)) {
        return false;
    }
    for (i = 0; i < size; i++) {
        if (strchr(" \t\r\n", text[i]) == NULL || text[i] == '\0') {
            if (!buffer_append(out, &text[i], 1)) {
                return false;
            }
        }
    }
    return true;
}

static bool is_ascii_text(const unsigned char *s, const size_t size)
{
    size_t i;

    for (i = 0; i < size; i++) {
        const unsigned char c = s[i];
        if (!((c >= 0x20 && c <= 0x7E) || c == '\t' || c == '\r' || c == '\n')) {
            return false;
        }
    }
    return true;
}

/*
 * Turn the input into the bytes to transmit.  PSBTs are accepted as binary,
 * base64 (as printed by Bitcoin Core) or hex; transactions as binary or hex.
 * When the type is "auto", PSBTs are detected and anything else is sent as
 * text if it is valid UTF-8, or as binary data otherwise.
 */
static bool is_psbt(const Buffer *buf)
{
    return buf->size >= 5 && memcmp(buf->data, "psbt\xff", 5) == 0;
}

static void buffer_clear(Buffer *buf)
{
    free(buf->data);
    *buf = (Buffer){ NULL, 0, 0 };
}

bool prepare_data(Buffer *out, DataType *type, const char *input,
                  const size_t size)
{
    Buffer compact = { NULL, 0, 0 };
    bool ok = false;

    if (!strip_whitespace(&compact, input, size)) {
        return false;
    }

    if (*type == TYPE_AUTO || *type == TYPE_PSBT) {
        /* Binary, base64 or hex PSBT */
        if (!buffer_append(out, input, size)) {
            goto done;
        }
        if (!is_psbt(out)) {
            buffer_clear(out);
            if (!base64_decode(out, (char *)compact.data, compact.size) ||
                !is_psbt(out)) {
                buffer_clear(out);
                if (!hex_decode(out, (char *)compact.data, compact.size) ||
                    !is_psbt(out)) {
                    buffer_clear(out);
                }
            }
        }
        if (out->data != NULL) {
            *type = TYPE_PSBT;
            ok = true;
            goto done;
        }
        if (*type == TYPE_PSBT) {
            print_error("input is not a PSBT");
            goto done;
        }
        *type = is_utf8((const unsigned char *)input, size) ? TYPE_TEXT
                                                            : TYPE_BINARY;
    }

    /* Hex or binary transaction */
    if (*type == TYPE_TX) {
        if (hex_decode(out, (char *)compact.data, compact.size)) {
            ok = true;
            goto done;
        }
        buffer_clear(out);
        if (is_ascii_text((const unsigned char *)input, size)) {
            print_error("input is not a valid hex transaction");
            goto done;
        }
    }

    ok = buffer_append(out, input, size);

done:
    free(compact.data);
    return ok;
}

/*****************************************************************************/
/* QR code capacity                                                          */
/*****************************************************************************/

/* How many characters (or bytes) fit into a QR code of the given version */
size_t qr_capacity(const int version, const QRecLevel level,
                   const QRencodeMode mode)
{
    Segment seg = { mode, 0, 0 };
    size_t lo = 0, hi = QRSPEC_MAX_BYTES;

    while (lo < hi) {
        const size_t mid = (lo + hi + 1) / 2;
        size_t bits;
        seg.length = mode == QR_MODE_KANJI ? mid * 2 : mid;
        bits = segment_bits(&seg, version);
        if (bits != 0 && bits <= (size_t)data_codewords(version, level) * 8) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return lo;
}

/*****************************************************************************/
/* BBQr (https://github.com/coinkite/BBQr)                                   */
/*****************************************************************************/

#define BBQR_HEADER_LEN 8
#define BBQR_MAX_PARTS  1295  /* "ZZ" in base 36 */

static void base36_pair(char *out, const size_t n)
{
    static const char digits[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    out[0] = digits[n / 36];
    out[1] = digits[n % 36];
}

bool bbqr_split(Animation *anim, const Format format, const DataType type,
                const unsigned char *data, const size_t size,
                const QRecLevel level)
{
    static const char type_codes[] = "?PTJCUB";  /* Indexed by DataType */
    char encoding = format == FORMAT_BBQR_HEX ? 'H' : '2';
    Buffer compressed = { NULL, 0, 0 };
    Buffer text = { NULL, 0, 0 };
    size_t capacity, per_part, count, i;
    size_t align = 8;  /* Base32 parts must hold whole bytes */
    bool ok = false;

    if (format == FORMAT_BBQR || format == FORMAT_BBQR_ZLIB) {
        if (!deflate_raw(&compressed, data, size)) {
            goto done;
        }
        /* Compression doesn't always help (e.g. already random data) */
        if (compressed.size < size || format == FORMAT_BBQR_ZLIB) {
            encoding = 'Z';
        }
    }

    if (encoding == 'H') {
        align = 2;
        ok = hex_encode(&text, data, size, true);
    } else if (encoding == 'Z') {
        ok = base32_encode(&text, compressed.data, compressed.size);
    } else {
        ok = base32_encode(&text, data, size);
    }
    if (!ok) {
        goto done;
    }
    ok = false;

    capacity = qr_capacity(anim->version, level, QR_MODE_AN);
    if (capacity < BBQR_HEADER_LEN + align) {
        print_error("QR version too small for BBQr");
        goto done;
    }
    per_part = capacity - BBQR_HEADER_LEN;
    per_part -= per_part % align;
    count = (text.size + per_part - 1) / per_part;
    if (count > BBQR_MAX_PARTS) {
        print_error("data too large for BBQr, try a higher QR version (-v)");
        goto done;
    }
    /* Spread the data evenly rather than leaving a tiny last part */
    per_part = (text.size + count - 1) / count;
    per_part += (align - per_part % align) % align;

    for (i = 0; i < count; i++) {
        const size_t offset = i * per_part;
        const size_t len = (text.size - offset < per_part) ? text.size - offset
                                                           : per_part;
        char header[BBQR_HEADER_LEN];
        Buffer *frame;

        header[0] = 'B';
        header[1] = '$';
        header[2] = encoding;
        header[3] = type_codes[type];
        base36_pair(header + 4, count);
        base36_pair(header + 6, i);
        if (!animation_add(anim, header, BBQR_HEADER_LEN)) {
            goto done;
        }
        frame = &anim->frames[anim->count - 1];
        if (!buffer_append(frame, text.data + offset, len)) {
            wipe(header, sizeof(header));
            goto done;
        }
        wipe(header, sizeof(header));
    }
    anim->mode = QR_MODE_AN;
    ok = true;

done:
    free(compressed.data);
    free(text.data);
    return ok;
}

/*****************************************************************************/
/* SHA-256 (FIPS 180-4), used to seed the fountain code generator of UR      */
/*****************************************************************************/

static const uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROTR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(uint32_t h[8], const unsigned char *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, k, t1, t2;
    int i;

    for (i = 0; i < 16; i++) {
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
               (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    }
    for (i = 16; i < 64; i++) {
        w[i] = w[i - 16] + w[i - 7] +
               (ROTR32(w[i - 15], 7) ^ ROTR32(w[i - 15], 18) ^ (w[i - 15] >> 3)) +
               (ROTR32(w[i - 2], 17) ^ ROTR32(w[i - 2], 19) ^ (w[i - 2] >> 10));
    }
    a = h[0]; b = h[1]; c = h[2]; d = h[3];
    e = h[4]; f = h[5]; g = h[6]; k = h[7];
    for (i = 0; i < 64; i++) {
        t1 = k + (ROTR32(e, 6) ^ ROTR32(e, 11) ^ ROTR32(e, 25)) +
             ((e & f) ^ (~e & g)) + sha256_k[i] + w[i];
        t2 = (ROTR32(a, 2) ^ ROTR32(a, 13) ^ ROTR32(a, 22)) +
             ((a & b) ^ (a & c) ^ (b & c));
        k = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += k;
    wipe(w, sizeof(w));
}

void sha256(unsigned char digest[32], const unsigned char *data,
            const size_t size)
{
    uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                      0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    unsigned char tail[128] = { 0 };
    const size_t full = size - size % 64;
    const size_t rest = size % 64;
    const size_t tail_len = rest < 56 ? 64 : 128;
    const uint64_t bits = (uint64_t)size * 8;
    size_t i;

    for (i = 0; i < full; i += 64) {
        sha256_block(h, data + i);
    }
    memcpy(tail, data + full, rest);
    tail[rest] = 0x80;
    for (i = 0; i < 8; i++) {
        tail[tail_len - 1 - i] = (unsigned char)(bits >> (8 * i));
    }
    for (i = 0; i < tail_len; i += 64) {
        sha256_block(h, tail + i);
    }
    for (i = 0; i < 32; i++) {
        digest[i] = (unsigned char)(h[i / 4] >> (24 - 8 * (i % 4)));
    }
    wipe(h, sizeof(h));
    wipe(tail, sizeof(tail));
}

/*****************************************************************************/
/* UR: Uniform Resources (BCR-2020-005, BCR-2020-012, BCR-2024-001)          */
/*****************************************************************************/

/* xoshiro256** seeded with the SHA-256 digest of some bytes */
typedef struct {
    uint64_t s[4];
} Xoshiro256;

static uint64_t rotl64(const uint64_t x, const int k)
{
    return (x << k) | (x >> (64 - k));
}

static void xoshiro_seed(Xoshiro256 *rng, const unsigned char *data,
                         const size_t size)
{
    unsigned char digest[32];
    int i, n;

    sha256(digest, data, size);
    for (i = 0; i < 4; i++) {
        rng->s[i] = 0;
        for (n = 0; n < 8; n++) {
            rng->s[i] = rng->s[i] << 8 | digest[i * 8 + n];
        }
    }
    wipe(digest, sizeof(digest));
}

static uint64_t xoshiro_next(Xoshiro256 *rng)
{
    uint64_t *s = rng->s;
    const uint64_t result = rotl64(s[1] * 5, 7) * 9;
    const uint64_t t = s[1] << 17;

    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = rotl64(s[3], 45);
    return result;
}

static double xoshiro_double(Xoshiro256 *rng)
{
    return (double)xoshiro_next(rng) / 18446744073709551616.0;  /* 2^64 */
}

static uint64_t xoshiro_int(Xoshiro256 *rng, const uint64_t low,
                            const uint64_t high)
{
    /* Guard against xoshiro_double() rounding up to 1.0 near UINT64_MAX */
    const uint64_t value =
        (uint64_t)(xoshiro_double(rng) * (double)(high - low + 1)) + low;
    return value > high ? high : value;
}

/*
 * Picks the number of fragments to mix into a part (Walker's alias method),
 * with probabilities 1/1, 1/2, ... 1/n.  The floating point operations must
 * happen in exactly the same order as in the reference implementation.
 */
typedef struct {
    double *probs;
    size_t *aliases;
    size_t count;
} DegreeSampler;

static bool sampler_init(DegreeSampler *ds, const size_t n)
{
    double *p = malloc(n * sizeof(double));
    size_t *small = malloc(n * sizeof(size_t));
    size_t *large = malloc(n * sizeof(size_t));
    size_t ns = 0, nl = 0, i;
    double sum = 0;

    ds->probs = calloc(n, sizeof(double));
    ds->aliases = calloc(n, sizeof(size_t));
    ds->count = n;
    if (p == NULL || small == NULL || large == NULL ||
        ds->probs == NULL || ds->aliases == NULL) {
        free(p); free(small); free(large);
        return false;
    }

    for (i = 0; i < n; i++) {
        sum += 1.0 / (double)(i + 1);
    }
    for (i = 0; i < n; i++) {
        p[i] = (1.0 / (double)(i + 1)) * (double)n / sum;
    }
    for (i = n; i-- > 0;) {
        if (p[i] < 1) {
            small[ns++] = i;
        } else {
            large[nl++] = i;
        }
    }
    while (ns > 0 && nl > 0) {
        const size_t a = small[--ns];
        const size_t g = large[--nl];
        ds->probs[a] = p[a];
        ds->aliases[a] = g;
        p[g] += p[a] - 1;
        if (p[g] < 1) {
            small[ns++] = g;
        } else {
            large[nl++] = g;
        }
    }
    while (nl > 0) {
        ds->probs[large[--nl]] = 1;
    }
    while (ns > 0) {
        ds->probs[small[--ns]] = 1;
    }

    free(p); free(small); free(large);
    return true;
}

static void sampler_free(DegreeSampler *ds)
{
    free(ds->probs);
    free(ds->aliases);
}

static size_t sampler_next(const DegreeSampler *ds, Xoshiro256 *rng)
{
    const double r1 = xoshiro_double(rng);
    const double r2 = xoshiro_double(rng);
    size_t i = (size_t)((double)ds->count * r1);
    if (i >= ds->count) {
        i = ds->count - 1;
    }
    return r2 < ds->probs[i] ? i : ds->aliases[i];
}

/* Minimal CBOR: unsigned integers, byte strings and array headers */
static bool cbor_head(Buffer *out, const unsigned char major, const uint64_t n)
{
    unsigned char head[9];
    int len, i;

    if (n < 24) {
        head[0] = (unsigned char)(major << 5 | n);
        len = 0;
    } else {
        len = n <= 0xff ? 1 : n <= 0xffff ? 2 : n <= 0xffffffffUL ? 4 : 8;
        head[0] = (unsigned char)(major << 5 | (len == 1 ? 24 : len == 2 ? 25
                                               : len == 4 ? 26 : 27));
        for (i = 0; i < len; i++) {
            head[1 + i] = (unsigned char)(n >> (8 * (len - 1 - i)));
        }
    }
    const bool ok = buffer_append(out, head, (size_t)len + 1);
    wipe(head, sizeof(head));
    return ok;
}

/* Bytewords, minimal style: first and last letters, with a CRC-32 suffix */
static bool bytewords_append(Buffer *out, const unsigned char *data,
                             const size_t size)
{
    static const char words[] =
        "ableacidalsoapexaquaarchatomauntawayaxisbackbaldbarnbeltbetabias"
        "bluebodybragbrewbulbbuzzcalmcashcatschefcityclawcodecolacookcost"
        "cruxcurlcuspcyandarkdatadaysdelidicedietdoordowndrawdropdrumdull"
        "dutyeacheasyechoedgeepicevenexamexiteyesfactfairfernfigsfilmfish"
        "fizzflapflewfluxfoxyfreefrogfuelfundgalagamegeargemsgiftgirlglow"
        "goodgraygrimgurugushgyrohalfhanghardhawkheathelphighhillholyhope"
        "hornhutsicedideaidleinchinkyintoirisironitemjadejazzjoinjoltjowl"
        "judojugsjumpjunkjurykeepkenokeptkeyskickkilnkingkitekiwiknoblamb"
        "lavalazyleaflegsliarlimplionlistlogoloudloveluaulucklungmainmany"
        "mathmazememomenumeowmildmintmissmonknailnavyneednewsnextnoonnote"
        "numbobeyoboeomitonyxopenovalowlspaidpartpeckplaypluspoempoolpose"
        "puffpumapurrquadquizraceramprealredorichroadrockroofrubyruinruns"
        "rustsafesagascarsetssilkskewslotsoapsolosongstubsurfswantacotask"
        "taxitenttiedtimetinytoiltombtoystriptunatwinuglyundouniturgeuser"
        "vastveryvetovialvibeviewvisavoidvowswallwandwarmwaspwavewaxywebs"
        "whatwhenwhizwolfworkyankyawnyellyogayurtzapszerozestzinczonezoom";
    const uint32_t crc = (uint32_t)crc32(0, data, (uInt)size);
    unsigned char checksum[4];
    size_t i;

    for (i = 0; i < 4; i++) {
        checksum[i] = (unsigned char)(crc >> (24 - 8 * i));
    }
    for (i = 0; i < size + 4; i++) {
        const unsigned char byte = i < size ? data[i] : checksum[i - size];
        const char pair[2] = { (char)(words[byte * 4] - 'a' + 'A'),
                               (char)(words[byte * 4 + 3] - 'a' + 'A') };
        if (!buffer_append(out, pair, 2)) {
            wipe(checksum, sizeof(checksum));
            return false;
        }
    }
    wipe(checksum, sizeof(checksum));
    return true;
}

/* Fountain encoder state, used to generate parts on demand */
typedef struct {
    char type[64];             /* UR type, e.g. "BYTES" or "CRYPTO-OUTPUT" */
    Buffer message;            /* CBOR-encoded data */
    uint32_t checksum;         /* CRC-32 of the message */
    size_t fragment_len;
    size_t seq_len;            /* Number of fragments */
    DegreeSampler sampler;
} UREncoder;

/* Indexes of the fragments mixed into part number seq_num (1-based) */
static size_t ur_choose_fragments(UREncoder *ur, const uint32_t seq_num,
                                  size_t *chosen)
{
    unsigned char seed[8];
    Xoshiro256 rng;
    size_t degree, i, n;

    /* The first seq_len parts are the plain fragments, in order */
    if (seq_num <= ur->seq_len) {
        chosen[0] = seq_num - 1;
        return 1;
    }

    for (i = 0; i < 4; i++) {
        seed[i] = (unsigned char)(seq_num >> (24 - 8 * i));
        seed[4 + i] = (unsigned char)(ur->checksum >> (24 - 8 * i));
    }
    xoshiro_seed(&rng, seed, sizeof(seed));
    degree = sampler_next(&ur->sampler, &rng) + 1;

    /* Fisher-Yates shuffle of all indexes; keep the first `degree` */
    for (i = 0; i < ur->seq_len; i++) {
        chosen[i] = i;
    }
    for (n = ur->seq_len, i = 0; i < degree; i++, n--) {
        const size_t pick = (size_t)xoshiro_int(&rng, 0, n - 1);
        const size_t value = chosen[i + pick];
        memmove(&chosen[i + 1], &chosen[i], pick * sizeof(size_t));
        chosen[i] = value;
    }
    wipe(seed, sizeof(seed));
    wipe(&rng, sizeof(rng));
    return degree;
}

/* Generate the text of part number seq_num */
static bool ur_part(UREncoder *ur, const uint32_t seq_num, Buffer *out)
{
    size_t *chosen = malloc(ur->seq_len * sizeof(size_t));
    unsigned char *mixed = calloc(ur->fragment_len, 1);
    Buffer cbor = { NULL, 0, 0 };
    char seq[32];
    size_t count, i, j;
    bool ok = false;

    if (chosen == NULL || mixed == NULL) {
        goto done;
    }

    count = ur_choose_fragments(ur, seq_num, chosen);
    for (i = 0; i < count; i++) {
        const size_t offset = chosen[i] * ur->fragment_len;
        for (j = 0; j < ur->fragment_len; j++) {
            /* The last fragment is padded with zeros */
            if (offset + j < ur->message.size) {
                mixed[j] ^= ur->message.data[offset + j];
            }
        }
    }

    snprintf(seq, sizeof(seq), "/%lu-%lu/", (unsigned long)seq_num,
             (unsigned long)ur->seq_len);
    ok = cbor_head(&cbor, 4, 5) &&
         cbor_head(&cbor, 0, seq_num) &&
         cbor_head(&cbor, 0, ur->seq_len) &&
         cbor_head(&cbor, 0, ur->message.size) &&
         cbor_head(&cbor, 0, ur->checksum) &&
         cbor_head(&cbor, 2, ur->fragment_len) &&
         buffer_append(&cbor, mixed, ur->fragment_len) &&
         buffer_append(out, "UR:", 3) &&
         buffer_append(out, ur->type, strlen(ur->type)) &&
         buffer_append(out, seq, strlen(seq)) &&
         bytewords_append(out, cbor.data, cbor.size);

done:
    wipe(seq, sizeof(seq));
    free(chosen);
    free(mixed);
    free(cbor.data);
    return ok;
}

/* Sequence numbers start over after this, so that parts keep their size */
#define UR_MAX_SEQ_NUM 999999

/* Generates the fountain-coded parts past the first cycle */
static bool ur_more(void *ctx, size_t index, Buffer *out)
{
    return ur_part((UREncoder *)ctx, (uint32_t)(index % UR_MAX_SEQ_NUM + 1),
                   out);
}

static size_t cbor_len(const uint64_t n)
{
    return n < 24 ? 1 : n <= 0xff ? 2 : n <= 0xffff ? 3 : 5;
}

static size_t digits(size_t n)
{
    size_t d = 1;
    while (n >= 10) {
        n /= 10;
        d++;
    }
    return d;
}

/* Length of the longest part: "UR:TYPE/999999-N/" + bytewords of CBOR */
static size_t ur_part_len(const UREncoder *ur, const size_t seq_len,
                          const size_t fragment_len)
{
    const size_t cbor = 1 + cbor_len(UR_MAX_SEQ_NUM) + cbor_len(seq_len) +
                        cbor_len(ur->message.size) + cbor_len(0xffffffffUL) +
                        cbor_len(fragment_len) + fragment_len;

    return 3 + strlen(ur->type) + 1 + digits(UR_MAX_SEQ_NUM) + 1 +
           digits(seq_len) + 1 + (cbor + 4) * 2;
}

static void ur_free(void *ctx)
{
    UREncoder *ur = ctx;

    free(ur->message.data);
    sampler_free(&ur->sampler);
    free(ur);
}

bool ur_split(Animation *anim, const DataType type, const char *ur_type,
              const unsigned char *data, const size_t size,
              const QRecLevel level)
{
    UREncoder *ur = calloc(1, sizeof(UREncoder));
    size_t capacity, i;
    Buffer text = { NULL, 0, 0 };
    bool ok = false;

    if (ur == NULL) {
        return false;
    }
    if (size > 0xffffffffUL - 16) {
        print_error("data too large for UR");
        free(ur);
        return false;
    }

    if (ur_type != NULL && ur_type[0] != '\0') {
        /* Custom UR type: payload is passed through as raw CBOR */
        strcpy(ur->type, ur_type);
        if (!buffer_append(&ur->message, data, size)) {
            goto fail;
        }
    } else {
        /* Message is the data as a CBOR byte string; PSBTs have their own type */
        strcpy(ur->type, type == TYPE_PSBT ? "CRYPTO-PSBT" : "BYTES");
        if (!cbor_head(&ur->message, 2, size) ||
            !buffer_append(&ur->message, data, size)) {
            goto fail;
        }
    }
    ur->checksum = (uint32_t)crc32(0, ur->message.data,
                                   (uInt)ur->message.size);

    /* Single part, if it fits */
    capacity = qr_capacity(anim->version, level, QR_MODE_AN);
    if (3 + strlen(ur->type) + 1 + (ur->message.size + 4) * 2 <= capacity) {
        ok = buffer_append(&text, "UR:", 3) &&
             buffer_append(&text, ur->type, strlen(ur->type)) &&
             buffer_append(&text, "/", 1) &&
             bytewords_append(&text, ur->message.data, ur->message.size) &&
             animation_add(anim, text.data, text.size);
        anim->mode = QR_MODE_AN;
        free(text.data);
        ur_free(ur);
        return ok;
    }

    /* Multiple parts: the smallest number of equally-sized fragments
       (of at least 10 bytes, like the reference) that fit */
    for (ur->seq_len = 2;; ur->seq_len++) {
        if (ur->seq_len > UR_MAX_SEQ_NUM) {
            print_error("data too large for UR, try a higher QR version (-v)");
            goto fail;
        }
        ur->fragment_len = (ur->message.size + ur->seq_len - 1) / ur->seq_len;
        if (ur->fragment_len < 10) {
            print_error("QR version too small for UR");
            goto fail;
        }
        if (ur_part_len(ur, ur->seq_len, ur->fragment_len) <= capacity) {
            break;
        }
    }
    /* Splitting into pieces of that length may need fewer fragments */
    ur->seq_len = (ur->message.size + ur->fragment_len - 1) / ur->fragment_len;
    if (!sampler_init(&ur->sampler, ur->seq_len)) {
        goto fail;
    }

    for (i = 0; i < ur->seq_len; i++) {
        text.size = 0;
        if (!ur_part(ur, (uint32_t)(i + 1), &text) ||
            !animation_add(anim, text.data, text.size)) {
            free(text.data);
            goto fail;
        }
    }
    free(text.data);

    anim->mode = QR_MODE_AN;
    anim->more = ur_more;
    anim->more_free = ur_free;
    anim->ctx = ur;
    return true;

fail:
    ur_free(ur);
    return false;
}

/*****************************************************************************/
/* Formats that carry text                                                   */
/*****************************************************************************/

/*
 * Turn the data into the text that wallets exchange: PSBTs in base64,
 * transactions in hex, text as is, and any other binary data in base64.
 */
bool to_text(Buffer *out, const DataType type, const unsigned char *data,
             const size_t size)
{
    if (!buffer_append(out, "", 0)) {
        return false;
    }
    if (type == TYPE_TX) {
        return hex_encode(out, data, size, false);
    }
    if (type != TYPE_PSBT && is_utf8(data, size)) {
        return buffer_append(out, data, size);
    }
    return base64_encode(out, data, size);
}

/*
 * Numbered parts, as used by Specter and Krux: "p1of3 ...", "p2of3 ...".
 * Parts never split a UTF-8 character, since receivers decode each one.
 */
bool numbered_split(Animation *anim, const Buffer *text,
                    const QRecLevel level)
{
    const size_t capacity = qr_capacity(anim->version, level, QR_MODE_8);
    char prefix[48];
    size_t max_char = 1, count, target, start, end, n, i;

    anim->mode = QR_MODE_8;
    if (text->size <= capacity) {
        return animation_add(anim, text->data, text->size);
    }

    /* Longest single UTF-8 character, so parts never split one */
    for (i = 0; i < text->size; ) {
        size_t len = 1;
        while (i + len < text->size && (text->data[i + len] & 0xC0) == 0x80) {
            len++;
        }
        if (len > max_char) {
            max_char = len;
        }
        i += len;
    }

    for (count = 2;; count++) {
        const size_t prefix_len = (size_t)snprintf(prefix, sizeof(prefix),
                                                   "p%luof%lu ",
                                                   (unsigned long)count,
                                                   (unsigned long)count);
        size_t max_chunk, min_count;

        if (prefix_len + max_char > capacity || count > text->size) {
            print_error("QR version too small for numbered parts");
            return false;
        }
        max_chunk = capacity - prefix_len;
        min_count = (text->size + max_chunk - 1) / max_chunk;
        if (min_count > count) {
            count = min_count - 1;
            continue;
        }
        target = (text->size + count - 1) / count;
        if (target < max_char) {
            target = max_char;
        }
        /* Count the parts needed when splitting at character boundaries */
        for (n = 0, start = 0; start < text->size; n++, start = end) {
            end = start + target < text->size ? start + target : text->size;
            while (end < text->size && end > start &&
                   (text->data[end] & 0xC0) == 0x80) {
                end--;
            }
            if (end == start) {
                print_error("QR version too small for numbered parts");
                return false;
            }
        }
        if (n <= count) {
            count = n;
            break;
        }
    }

    for (i = 0, start = 0; i < count; i++, start = end) {
        Buffer frame = { NULL, 0, 0 };
        const int prefix_len = snprintf(prefix, sizeof(prefix), "p%luof%lu ",
                                        (unsigned long)(i + 1),
                                        (unsigned long)count);
        bool ok;

        end = start + target < text->size ? start + target : text->size;
        while (end < text->size && end > start &&
               (text->data[end] & 0xC0) == 0x80) {
            end--;
        }
        ok = buffer_append(&frame, prefix, (size_t)prefix_len) &&
             buffer_append(&frame, text->data + start, end - start) &&
             animation_add(anim, frame.data, frame.size);
        free(frame.data);
        if (!ok) {
            return false;
        }
    }
    return true;
}

/*****************************************************************************/
/* TXQR (https://github.com/divan/txqr)                                      */
/*****************************************************************************/

/*
 * TXQR uses the Luby Transform codec of github.com/google/gofountain, whose
 * choices come from Go's math/rand on top of gofountain's Mersenne Twister.
 * Both are reproduced exactly, so that TXQR decoders pick the same blocks.
 */
typedef struct {
    uint32_t mt[624];
    int index;
} MersenneTwister;

static void mt_seed(MersenneTwister *t, const int64_t seed)
{
    int i;

    t->mt[0] = (uint32_t)(((uint64_t)seed >> 32) ^ (uint64_t)seed);
    for (i = 1; i < 624; i++) {
        t->mt[i] = 1812433253u * (t->mt[i - 1] ^ (t->mt[i - 1] >> 30)) +
                   (uint32_t)i;
    }
    t->index = 0;
}

static uint32_t mt_next(MersenneTwister *t)
{
    uint32_t y;
    int i;

    if (t->index == 0) {
        for (i = 0; i < 624; i++) {
            y = (t->mt[i] & 0x80000000u) | (t->mt[(i + 1) % 624] & 0x7fffffffu);
            t->mt[i] = t->mt[(i + 397) % 624] ^ (y >> 1) ^
                       ((y & 1) ? 0x9908b0dfu : 0);
        }
    }
    y = t->mt[t->index];
    t->index = (t->index + 1) % 624;
    y ^= y >> 11;
    y ^= (y << 7) & 0x9d2c5680u;
    y ^= (y << 15) & 0xefc60000u;
    y ^= y >> 18;
    return y;
}

/* rand.Rand.Int63() */
static int64_t go_int63(MersenneTwister *t)
{
    const uint32_t a = mt_next(t);
    const uint32_t b = mt_next(t);
    return ((int64_t)a << 31) ^ (int64_t)b;
}

/* rand.Rand.Float64() */
static double go_float64(MersenneTwister *t)
{
    double f;

    do {
        f = (double)go_int63(t) / 9223372036854775808.0;  /* 2^63 */
    } while (f == 1);
    return f;
}

/* rand.Rand.Intn(), for n < 2^31 */
static int32_t go_intn(MersenneTwister *t, const int32_t n)
{
    int32_t max, v;

    if ((n & (n - 1)) == 0) {
        return (int32_t)(go_int63(t) >> 32) & (n - 1);
    }
    max = (int32_t)(2147483647u - 2147483648u % (uint32_t)n);
    do {
        v = (int32_t)(go_int63(t) >> 32);
    } while (v > max);
    return v % n;
}

/* Block codes start over after this, so that frames keep their size */
#define TXQR_MAX_CODE 999999

typedef struct {
    Buffer text;
    size_t chunk_len;          /* Advertised in every frame */
    size_t blocks;             /* Number of source blocks */
    size_t long_len, short_len, long_count;
    double *cdf;               /* Soliton distribution, 1-based */
    size_t *picks;
    unsigned char *mixed;
} TXQREncoder;

/* Generate the frame for block code `code` */
static bool txqr_frame(TXQREncoder *tx, const size_t code, Buffer *out)
{
    MersenneTwister mt;
    char header[64];
    size_t degree, len = 0, i, j;
    double r;
    int header_len;

    /* Degree: the first index of the CDF that reaches r */
    mt_seed(&mt, (int64_t)code);
    r = go_float64(&mt);
    for (degree = 0; degree <= tx->blocks && tx->cdf[degree] < r; degree++) {
    }
    if (degree > tx->blocks) {
        degree = tx->blocks;  /* Only possible through rounding errors */
    } else if (tx->cdf[degree] == r && degree < tx->blocks) {
        degree++;
    }

    /* Which blocks to mix: all of them, or `degree` distinct random ones */
    if (degree >= tx->blocks) {
        degree = tx->blocks;
        for (i = 0; i < degree; i++) {
            tx->picks[i] = i;
        }
    } else {
        for (i = 0; i < degree; i++) {
            size_t pick;
            bool seen;
            do {
                pick = (size_t)go_intn(&mt, (int32_t)tx->blocks);
                for (seen = false, j = 0; j < i && !seen; j++) {
                    seen = tx->picks[j] == pick;
                }
            } while (seen);
            tx->picks[i] = pick;
        }
    }

    /* XOR them together; the result is as long as the longest one */
    memset(tx->mixed, 0, tx->long_len);
    for (i = 0; i < degree; i++) {
        const size_t b = tx->picks[i];
        const size_t size = b < tx->long_count ? tx->long_len : tx->short_len;
        const size_t offset = b < tx->long_count
                            ? b * tx->long_len
                            : tx->long_count * tx->long_len +
                              (b - tx->long_count) * tx->short_len;
        for (j = 0; j < size; j++) {
            tx->mixed[j] ^= tx->text.data[offset + j];
        }
        if (size > len) {
            len = size;
        }
    }

    header_len = snprintf(header, sizeof(header), "%lu/%lu/%lu|",
                          (unsigned long)code, (unsigned long)tx->chunk_len,
                          (unsigned long)tx->text.size);
    {
        const bool ok = buffer_append(out, header, (size_t)header_len) &&
                        buffer_append(out, tx->mixed, len);
        wipe(&mt, sizeof(mt));
        wipe(header, sizeof(header));
        return ok;
    }
}

static bool txqr_more(void *ctx, size_t index, Buffer *out)
{
    return txqr_frame((TXQREncoder *)ctx, index % (TXQR_MAX_CODE + 1), out);
}

static void txqr_free(void *ctx)
{
    TXQREncoder *tx = ctx;

    free(tx->text.data);
    free(tx->cdf);
    free(tx->picks);
    free(tx->mixed);
    free(tx);
}

/*
 * The first round of frames are the ones TXQR's own encoder makes (twice
 * as many as there are blocks); later frames use new block codes, which
 * decoders accept just the same.
 */
bool txqr_split(Animation *anim, Buffer *text, const QRecLevel level)
{
    const size_t capacity = qr_capacity(anim->version, level, QR_MODE_8);
    TXQREncoder *tx = calloc(1, sizeof(TXQREncoder));
    char header[64];
    size_t header_max, i;
    Buffer frame = { NULL, 0, 0 };

    if (tx == NULL) {
        return false;
    }
    tx->text = *text;
    *text = (Buffer){ NULL, 0, 0 };
    anim->mode = QR_MODE_8;

    /* Leave room for the longest header: "999999/<chunk_len>/<total>|" */
    header_max = (size_t)snprintf(header, sizeof(header), "%d/%lu/%lu|",
                                  TXQR_MAX_CODE, (unsigned long)capacity,
                                  (unsigned long)tx->text.size);
    if (capacity <= header_max) {
        print_error("QR version too small for TXQR");
        goto fail;
    }
    tx->chunk_len = capacity - header_max;

    /* Fits into a single frame */
    if (tx->text.size < tx->chunk_len) {
        bool ok = buffer_append(&frame, header,
                                (size_t)snprintf(header, sizeof(header),
                                                 "0/%lu/%lu|",
                                                 (unsigned long)tx->chunk_len,
                                                 (unsigned long)tx->text.size)) &&
                  buffer_append(&frame, tx->text.data, tx->text.size) &&
                  animation_add(anim, frame.data, frame.size);
        free(frame.data);
        txqr_free(tx);
        return ok;
    }

    tx->blocks = (tx->text.size + tx->chunk_len - 1) / tx->chunk_len;
    if (tx->blocks * 2 > TXQR_MAX_CODE) {
        print_error("data too large for TXQR, try a higher QR version (-v)");
        goto fail;
    }
    /* Blocks of nearly equal size, the longer ones first (RFC 5053) */
    tx->short_len = tx->text.size / tx->blocks;
    tx->long_count = tx->text.size - tx->short_len * tx->blocks;
    tx->long_len = tx->long_count > 0 ? tx->short_len + 1 : tx->short_len;

    tx->cdf = calloc(tx->blocks + 1, sizeof(double));
    tx->picks = calloc(tx->blocks, sizeof(size_t));
    tx->mixed = calloc(tx->long_len, 1);
    if (tx->cdf == NULL || tx->picks == NULL || tx->mixed == NULL) {
        goto fail;
    }
    tx->cdf[1] = 1 / (double)tx->blocks;
    for (i = 2; i <= tx->blocks; i++) {
        tx->cdf[i] = tx->cdf[i - 1] + 1 / ((double)i * (double)(i - 1));
    }

    for (i = 0; i < tx->blocks * 2; i++) {
        frame.size = 0;
        if (!txqr_frame(tx, i, &frame) ||
            !animation_add(anim, frame.data, frame.size)) {
            free(frame.data);
            goto fail;
        }
    }
    free(frame.data);

    anim->more = txqr_more;
    anim->more_free = txqr_free;
    anim->ctx = tx;
    return true;

fail:
    txqr_free(tx);
    return false;
}

/*****************************************************************************/
/* Command-line option parser (short and GNU-style long options)             */
/*****************************************************************************/

typedef struct {
    char short_opt;
    const char *long_opt;
    bool has_arg;
} OptionSpec;

static const OptionSpec option_specs[] = {
    { 'm', "mode",       true  },
    { 'v', "qr-version", true  },
    { 'e', "ec-level",   true  },
    { 'l', "large",      false },
    { 'c', "compact",    false },
    { 'b', "border",     true  },
    { 'i', "invert",     false },
    { 'p', "plain",      false },
    { 'o', "output",     true  },
    { 'u', "utf8-bom",   false },
    { 'U', "utf8-eci",   false },
    { 'a', "animate",    true  },
    { 't', "type",       true  },
    { 'f', "fps",        true  },
    { 'n', "frames",     true  },
    { 'r', "raw",        false },
    { 'h', "help",       false },
    { 'V', "version",    false },
};

typedef struct {
    int index;         /* Next argv index to inspect */
    const char *group; /* Next char in a short-option bundle (e.g. -lci) */
    bool ended;        /* True once "--" has been seen */
} OptParser;

/*
 * Parse the next short option, long option, or positional argument without
 * permuting argv.  Returns the short option character, 0 for a positional
 * argument (stored in *arg), -1 when done, or '?' on an option error.
 */
static int next_option(OptParser *p, const int argc, char **argv,
                       const char **arg)
{
    const size_t spec_count = sizeof(option_specs) / sizeof(option_specs[0]);
    size_t i;

    *arg = NULL;
    for (;;) {
        if (p->group != NULL && *p->group != '\0') {
            const char ch = *p->group++;

            for (i = 0; i < spec_count; i++) {
                if (option_specs[i].short_opt == ch) {
                    if (option_specs[i].has_arg) {
                        if (*p->group != '\0') {
                            *arg = p->group;
                            p->group = NULL;
                        } else if (p->index < argc) {
                            *arg = argv[p->index++];
                            p->group = NULL;
                        } else {
                            fprintf(stderr,
                                    "Error: option '-%c' requires an argument" EOL,
                                    ch);
                            return '?';
                        }
                    } else if (*p->group == '\0') {
                        p->group = NULL;
                    }
                    return ch;
                }
            }
            fprintf(stderr, "Error: unknown option '-%c'" EOL, ch);
            return '?';
        }

        if (p->index >= argc) {
            return -1;
        }
        if (p->ended) {
            *arg = argv[p->index++];
            return 0;
        }
        if (strcmp(argv[p->index], "--") == 0) {
            p->ended = true;
            p->index++;
            continue;
        }
        if (argv[p->index][0] == '-' && argv[p->index][1] == '-') {
            const char *name = argv[p->index++] + 2;
            const char *eq = strchr(name, '=');
            const size_t name_len = eq != NULL ? (size_t)(eq - name)
                                               : strlen(name);

            for (i = 0; i < spec_count; i++) {
                if (strlen(option_specs[i].long_opt) == name_len &&
                    memcmp(option_specs[i].long_opt, name, name_len) == 0) {
                    if (option_specs[i].has_arg) {
                        if (eq != NULL) {
                            *arg = eq + 1;
                        } else if (p->index < argc) {
                            *arg = argv[p->index++];
                        } else {
                            fprintf(stderr,
                                    "Error: option '--%s' requires an argument" EOL,
                                    option_specs[i].long_opt);
                            return '?';
                        }
                    } else if (eq != NULL) {
                        fprintf(stderr,
                                "Error: option '--%s' does not take an argument" EOL,
                                option_specs[i].long_opt);
                        return '?';
                    }
                    return option_specs[i].short_opt;
                }
            }
            fprintf(stderr, "Error: unknown option '--%.*s'" EOL,
                    (int)name_len, name);
            return '?';
        }
        if (argv[p->index][0] == '-' && argv[p->index][1] != '\0') {
            p->group = argv[p->index++] + 1;
            continue;
        }
        *arg = argv[p->index++];
        return 0;
    }
}

/*****************************************************************************/
/* Platform specifics                                                        */
/*****************************************************************************/

#ifdef _WIN32
static UINT saved_output_cp = 0;
static DWORD saved_console_mode = 0;

static void restore_console(void)
{
    SetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), saved_console_mode);
    SetConsoleOutputCP(saved_output_cp);
}
#endif

/*
 * Prepare standard streams, and tell whether STDOUT is a terminal that
 * understands UTF-8 and ANSI escape codes.
 */
static bool setup_terminal(void)
{
#ifdef _WIN32
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode;

    /* No newline conversions: data may be binary, output must be exact */
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);

    /* Only a console has a mode (NUL passes isatty(), for example) */
    if (!GetConsoleMode(out, &mode)) {
        return false;
    }
    saved_console_mode = mode;
    if (!SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
        return false;  /* Older than Windows 10 */
    }
    saved_output_cp = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);
    atexit(restore_console);
    return true;
#else
    return isatty(STDOUT_FILENO);
#endif
}

#ifdef _WIN32
/*
 * The C runtime converts arguments to the ANSI code page, which turns every
 * character missing from it into "?": take them from the UTF-16 command line
 * instead, converted to UTF-8.  Every other copy of the command line gets
 * wiped, as it may hold the data.
 */
static char **utf8_arguments(int *argc, char **crt_argv)
{
    LPWSTR command_line = GetCommandLineW();
    LPSTR ansi_command_line = GetCommandLineA();
    const int crt_argc = *argc;
    LPWSTR *wide = CommandLineToArgvW(command_line, argc);
    char **argv = NULL;
    int i, size;

    if (wide == NULL ||
        (argv = calloc((size_t)*argc + 1, sizeof(char *))) == NULL) {
        goto done;
    }
    for (i = 0; i < *argc; i++) {
        size = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, NULL, 0, NULL, NULL);
        if (size <= 0 || (argv[i] = malloc((size_t)size)) == NULL) {
            while (i-- > 0) {
                free(argv[i]);
            }
            free(argv);
            argv = NULL;
            goto done;
        }
        WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, argv[i], size, NULL, NULL);
    }

done:
    for (i = 0; i < crt_argc; i++) {
        wipe(crt_argv[i], strlen(crt_argv[i]));
    }
    if (command_line != NULL) {
        wipe(command_line, wcslen(command_line) * sizeof(WCHAR));
    }
    if (ansi_command_line != NULL) {
        wipe(ansi_command_line, strlen(ansi_command_line));
    }
    if (wide != NULL) {
        for (i = 0; i < *argc; i++) {
            wipe(wide[i], wcslen(wide[i]) * sizeof(WCHAR));
        }
        LocalFree(wide);
    }
    return argv;
}

static void free_arguments(int argc, char **argv)
{
    int i;

    for (i = 0; i < argc; i++) {
        free(argv[i]);
    }
    free(argv);
}
#endif

/* Query STDOUT terminal dimensions; returns false if unavailable */
static bool get_terminal_size(int *cols, int *rows)
{
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO csbi;

    if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi)) {
        return false;
    }
    *cols = csbi.srWindow.Right - csbi.srWindow.Left + 1;
    *rows = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
    return *cols > 0 && *rows > 0;
#elif defined(TIOCGWINSZ)
    struct winsize ws;

    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 ||
        ws.ws_col == 0 || ws.ws_row == 0) {
        return false;
    }
    *cols = ws.ws_col;
    *rows = ws.ws_row;
    return true;
#else
    (void)cols;
    (void)rows;
    return false;
#endif
}

/* Set when asked to stop (Ctrl+C), so that memory gets wiped on the way out */
static volatile sig_atomic_t interrupted = 0;
static volatile sig_atomic_t caught_signal = 0;
static volatile sig_atomic_t resized = 0;

static void on_signal(int signum)
{
    caught_signal = signum;
    interrupted = 1;
}

#ifdef SIGWINCH
static void on_resize(int signum)
{
    (void)signum;
    resized = 1;
}
#endif

static void catch_signals(void)
{
#ifdef _WIN32
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGBREAK, on_signal);  /* Ctrl+Break */
#else
    const int signals[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT };
    struct sigaction action;
    size_t i;

    /* No SA_RESTART: interrupt a pending read() rather than wait for it */
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_signal;
    for (i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
        sigaction(signals[i], &action, NULL);
    }
#ifdef SIGWINCH
    action.sa_handler = on_resize;
    action.sa_flags = SA_RESTART;
    sigaction(SIGWINCH, &action, NULL);
    action.sa_flags = 0;
#endif
    /* A closed pipe makes writing fail, instead of killing the process */
    action.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &action, NULL);
#endif
}

/* Keep the data out of core dumps and out of reach of debuggers */
static void protect_process(void)
{
#ifdef _WIN32
    SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
#else
    const struct rlimit no_core = { 0, 0 };

    setrlimit(RLIMIT_CORE, &no_core);
#endif
#ifdef __linux__
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
#endif
#if defined(__APPLE__) && defined(PT_DENY_ATTACH)
    ptrace(PT_DENY_ATTACH, 0, 0, 0);
#endif
#if defined(__FreeBSD__) && defined(PROC_TRACE_CTL) && \
    defined(PROC_TRACE_CTL_DISABLE)
    {
        int disable = PROC_TRACE_CTL_DISABLE;
        procctl(P_PID, 0, PROC_TRACE_CTL, &disable);
    }
#endif
}

/* Best-effort lock of a small secret buffer in RAM to keep it out of swap */
static void lock_memory(const void *ptr, const size_t size)
{
    if (ptr == NULL || size == 0 || size > 64 * 1024) {
        return;
    }
#ifdef _WIN32
    VirtualLock((LPVOID)ptr, size);
#else
    (void)mlock(ptr, size);
#endif
}

/* Overwrite the part of the stack that functions called by main() used */
static void scrub_stack_now(void)
{
    unsigned char stack[64 * 1024];

    wipe(stack, sizeof(stack));
}

/* Called through a volatile pointer, so that it can't be inlined into main() */
static void (*const volatile scrub_stack)(void) = scrub_stack_now;

/* Monotonic timestamp in nanoseconds, or 0 if unavailable */
static int64_t monotonic_ns(void)
{
#ifdef _WIN32
    LARGE_INTEGER freq, now;

    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0 ||
        !QueryPerformanceCounter(&now)) {
        return 0;
    }
    return (int64_t)((now.QuadPart / freq.QuadPart) * 1000000000LL +
                     (now.QuadPart % freq.QuadPart) * 1000000000LL / freq.QuadPart);
#elif defined(CLOCK_MONOTONIC)
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
#else
    return 0;
#endif
}

/* Wait for the given number of nanoseconds, or until interrupted */
static void wait_ns(const long ns)
{
#ifdef _WIN32
    long ms = ns / 1000000L;

    /* Ctrl+C is handled in another thread, so check on it now and then */
    for (; ms > 0 && !interrupted; ms -= 50) {
        Sleep((DWORD)(ms < 50 ? ms : 50));
    }
#else
    struct timespec delay = { ns / 1000000000L, ns % 1000000000L };

    while (nanosleep(&delay, &delay) != 0 && !interrupted) {
    }
#endif
}

/*****************************************************************************/
/* Playback                                                                  */
/*****************************************************************************/

/* Render a frame into `out`; stores cell dimensions if requested, returns rows or -1 */
int render_frame(Buffer *out, const Animation *anim, const Buffer *frame,
                 const Options *options, int *out_cols)
{
    QRcode *code = encode_as((const char *)frame->data, frame->size,
                             anim->version, options->ec_level, anim->mode);
    const int module_w = options->large ? (options->compact ? 2 : 4)
                                        : (options->compact ? 1 : 2);
    const int module_h = options->large ? 2 : 1;
    int rows;

    if (code == NULL || (anim->version != 0 &&
                         code->version != anim->version)) {
        print_error("failed to generate QR code");
        qrcode_free(code);
        return -1;
    }
    if (out_cols != NULL) {
        *out_cols = ((code->width + options->border * 2) * module_w + 1) / 2;
    }
    rows = render_qr(out, code, options->border, options->invert,
                     !options->plain, module_w, module_h);
    qrcode_free(code);
    if (rows < 0) {
        print_error("out of memory");
    }
    return rows;
}

/* Frame number `index`; `extra` holds frames generated on demand */
static const Buffer *get_frame(const Animation *anim, const size_t index,
                               Buffer *extra)
{
    if (index < anim->count || anim->more == NULL) {
        return &anim->frames[index % anim->count];
    }
    /* Don't let the previous frame linger in the unused part */
    wipe(extra->data, extra->capacity);
    extra->size = 0;
    return anim->more(anim->ctx, index, extra) ? extra : NULL;
}

/*****************************************************************************/
/* SVG and PNG/APNG image export                                             */
/*****************************************************************************/

static int get_output_format(const char *name)
{
    if (strcmp(name, "text") == 0) return OUTPUT_TEXT;
    if (strcmp(name, "svg") == 0)  return OUTPUT_SVG;
    if (strcmp(name, "png") == 0)  return OUTPUT_PNG;
    return -1;
}

static int image_scale(const Options *options)
{
    return options->large ? (options->compact ? 8 : 16)
                          : (options->compact ? 4 : 8);
}

static bool svg_append_path(Buffer *out, const QRcode *code, const int border)
{
    const int w = code->width;
    char cmd[48];
    int y, x;

    for (y = 0; y < w; y++) {
        for (x = 0; x < w; ) {
            int run = 0;
            if (!(code->data[y * w + x] & 1)) {
                x++;
                continue;
            }
            while (x + run < w && (code->data[y * w + x + run] & 1)) {
                run++;
            }
            snprintf(cmd, sizeof(cmd), "M%d %dh%dv1h-%dz",
                     x + border, y + border, run, run);
            if (!buffer_puts(out, cmd)) {
                wipe(cmd, sizeof(cmd));
                return false;
            }
            x += run;
        }
    }
    wipe(cmd, sizeof(cmd));
    return true;
}

static bool svg_write_header(Buffer *out, const int size, const int scale,
                             const bool invert, const size_t total,
                             const int fps)
{
    const int px = size * scale;
    char buf[256];

    snprintf(buf, sizeof(buf),
             "<svg xmlns=\"http://www.w3.org/2000/svg\" "
             "viewBox=\"0 0 %d %d\" width=\"%d\" height=\"%d\" "
             "shape-rendering=\"crispEdges\">\n",
             size, size, px, px);
    if (!buffer_puts(out, buf)) {
        return false;
    }
    if (total > 1) {
        snprintf(buf, sizeof(buf),
                 "<style>.f,.f0{animation:q %.6fs steps(1,end) infinite}"
                 ".f{visibility:hidden}"
                 "@keyframes q{0%%{visibility:visible}%.6f%%{visibility:hidden}}"
                 "</style>\n",
                 (double)total / (double)fps, 100.0 / (double)total);
        if (!buffer_puts(out, buf)) {
            return false;
        }
    }
    snprintf(buf, sizeof(buf),
             "<rect width=\"100%%\" height=\"100%%\" fill=\"%s\"/>\n"
             "<g fill=\"%s\">\n",
             invert ? "#000" : "#fff", invert ? "#fff" : "#000");
    return buffer_puts(out, buf);
}

static bool svg_write_frame(Buffer *out, const QRcode *code, const int border,
                            const size_t index, const size_t total,
                            const int fps)
{
    char head[80];

    if (total == 1) {
        strcpy(head, "<path d=\"");
    } else if (index == 0) {
        strcpy(head, "<path class=\"f0\" d=\"");
    } else {
        snprintf(head, sizeof(head),
                 "<path class=\"f\" style=\"animation-delay:%.6fs\" d=\"",
                 (double)index / (double)fps);
    }
    return buffer_puts(out, head) && svg_append_path(out, code, border) &&
           buffer_puts(out, "\"/>\n");
}

static void put_be32(unsigned char *p, const uint32_t v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static void put_be16(unsigned char *p, const uint16_t v)
{
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}

static bool png_chunk(Buffer *out, const char type[4],
                      const unsigned char *prefix, const size_t prefix_len,
                      const unsigned char *data, const size_t data_len)
{
    unsigned char hdr[8], crc_buf[4];
    uLong crc;

    if (prefix_len > 0xffffffffUL - data_len) {
        return false;
    }
    put_be32(hdr, (uint32_t)(prefix_len + data_len));
    memcpy(hdr + 4, type, 4);
    crc = crc32(0, hdr + 4, 4);
    if (prefix_len > 0) {
        crc = crc32(crc, prefix, (uInt)prefix_len);
    }
    if (data_len > 0) {
        crc = crc32(crc, data, (uInt)data_len);
    }
    put_be32(crc_buf, (uint32_t)crc);
    return buffer_append(out, hdr, 8) &&
           (prefix_len == 0 || buffer_append(out, prefix, prefix_len)) &&
           (data_len == 0 || buffer_append(out, data, data_len)) &&
           buffer_append(out, crc_buf, 4);
}

static bool png_write_header(Buffer *out, const int px, const size_t total)
{
    static const unsigned char sig[8] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
    };
    unsigned char ihdr[13] = { 0 };
    unsigned char actl[8];

    put_be32(ihdr, (uint32_t)px);
    put_be32(ihdr + 4, (uint32_t)px);
    ihdr[8] = 1;  /* 1-bit grayscale (0 = black, 1 = white) */
    if (!buffer_append(out, sig, sizeof(sig)) ||
        !png_chunk(out, "IHDR", NULL, 0, ihdr, sizeof(ihdr))) {
        return false;
    }
    if (total > 1) {
        put_be32(actl, (uint32_t)total);
        put_be32(actl + 4, 0);  /* Loop infinitely */
        return png_chunk(out, "acTL", NULL, 0, actl, sizeof(actl));
    }
    return true;
}

static bool png_write_frame(Buffer *out, const QRcode *code, const int border,
                            const bool invert, const int scale,
                            const size_t index, const size_t total,
                            const int fps, uint32_t *seq)
{
    const int size = code->width + border * 2;
    const int px = size * scale;
    const size_t stride = 1 + (size_t)((px + 7) / 8);
    unsigned char *raw = calloc((size_t)px * stride, 1);
    Buffer zdata = { NULL, 0, 0 };
    bool ok = false;
    int my, mx, sx, sy;

    if (raw == NULL) {
        return false;
    }
    for (my = 0; my < size; my++) {
        unsigned char *row = raw + (size_t)my * (size_t)scale * stride;
        for (mx = 0; mx < size; mx++) {
            if (is_filled(code, border, invert, mx, my)) {
                for (sx = 0; sx < scale; sx++) {
                    const int x = mx * scale + sx;
                    row[1 + (x >> 3)] |= (unsigned char)(0x80 >> (x & 7));
                }
            }
        }
        for (sy = 1; sy < scale; sy++) {
            memcpy(row + (size_t)sy * stride, row, stride);
        }
    }
    if (!deflate_zlib(&zdata, raw, (size_t)px * stride)) {
        goto done;
    }
    if (total > 1) {
        unsigned char fctl[26] = { 0 };
        put_be32(fctl, (*seq)++);
        put_be32(fctl + 4, (uint32_t)px);
        put_be32(fctl + 8, (uint32_t)px);
        put_be16(fctl + 20, 1);
        put_be16(fctl + 22, (uint16_t)fps);
        if (!png_chunk(out, "fcTL", NULL, 0, fctl, sizeof(fctl))) {
            goto done;
        }
    }
    if (index == 0) {
        ok = png_chunk(out, "IDAT", NULL, 0, zdata.data, zdata.size);
    } else {
        unsigned char seq_buf[4];
        put_be32(seq_buf, (*seq)++);
        ok = png_chunk(out, "fdAT", seq_buf, 4, zdata.data, zdata.size);
    }

done:
    free(zdata.data);
    free(raw);
    return ok;
}

static bool write_image_single(const QRcode *code, const Options *options)
{
    const int scale = image_scale(options);
    const int size = code->width + options->border * 2;
    Buffer out = { NULL, 0, 0 };
    uint32_t seq = 0;
    bool ok;

    if (options->output == OUTPUT_SVG) {
        ok = svg_write_header(&out, size, scale, options->invert, 1, 1) &&
             svg_write_frame(&out, code, options->border, 0, 1, 1) &&
             buffer_puts(&out, "</g>\n</svg>\n") && buffer_flush(&out);
    } else {
        ok = png_write_header(&out, size * scale, 1) &&
             png_write_frame(&out, code, options->border, options->invert,
                             scale, 0, 1, 1, &seq) &&
             png_chunk(&out, "IEND", NULL, 0, NULL, 0) && buffer_flush(&out);
    }
    free(out.data);
    return ok;
}

static int write_image_anim(const Animation *anim, const Options *options,
                            const size_t count)
{
    const size_t total = count > 0 ? count : anim->count;
    const int scale = image_scale(options);
    Buffer extra = { NULL, 0, 0 };
    Buffer out = { NULL, 0, 0 };
    uint32_t seq = 0;
    int width = 0;
    size_t i;
    bool ok = true;

    for (i = 0; i < total && !interrupted && ok; i++) {
        const Buffer *frame = get_frame(anim, i, &extra);
        QRcode *code;

        if (frame == NULL) {
            print_error("out of memory");
            ok = false;
            break;
        }
        code = encode_as((const char *)frame->data, frame->size,
                         anim->version, options->ec_level, anim->mode);
        if (code == NULL ||
            (anim->version != 0 && code->version != anim->version) ||
            (i > 0 && code->width != width)) {
            print_error("failed to generate QR code");
            qrcode_free(code);
            ok = false;
            break;
        }
        if (i == 0) {
            const int size = code->width + options->border * 2;
            width = code->width;
            ok = options->output == OUTPUT_SVG
                 ? svg_write_header(&out, size, scale, options->invert,
                                    total, options->fps)
                 : png_write_header(&out, size * scale, total);
        }
        if (ok) {
            ok = options->output == OUTPUT_SVG
                 ? svg_write_frame(&out, code, options->border, i, total,
                                   options->fps)
                 : png_write_frame(&out, code, options->border,
                                   options->invert, scale, i, total,
                                   options->fps, &seq);
        }
        qrcode_free(code);
        ok = ok && buffer_flush(&out);
    }
    if (ok && !interrupted) {
        ok = (options->output == OUTPUT_SVG
              ? buffer_puts(&out, "</g>\n</svg>\n")
              : png_chunk(&out, "IEND", NULL, 0, NULL, 0)) &&
             buffer_flush(&out);
    }
    free(extra.data);
    free(out.data);

    if (!ok || ferror(stdout)) {
        return 1;
    }
    return interrupted ? 128 + (int)caught_signal : 0;
}

/*
 * Show the frames in a loop until interrupted when writing to a terminal;
 * otherwise print each frame once (as a QR code, or as text with -r).
 * `count` frames are shown if it isn't 0.
 */
int play(const Animation *anim, const Options *options, const size_t count,
         const bool terminal)
{
    const long frame_ns = 1000000000L / options->fps;
    const bool loop = !options->raw && terminal &&
                      (anim->count > 1 || count > 1);
    const size_t total = count > 0 ? count : loop ? 0 : anim->count;
    const bool use_cache = loop && anim->more == NULL && anim->count <= 64;
    Buffer *cache = NULL;
    int *cache_cols = NULL;
    int *cache_rows = NULL;
    Buffer extra = { NULL, 0, 0 };
    Buffer out = { NULL, 0, 0 };
    size_t i;
    int rows = 0, cols = 0;
    int term_cols = 0, term_rows = 0;
    bool overflowed = false;
    bool ok = true;

    if (use_cache) {
        cache = calloc(anim->count, sizeof(Buffer));
        cache_cols = calloc(anim->count, sizeof(int));
        cache_rows = calloc(anim->count, sizeof(int));
        if (cache == NULL || cache_cols == NULL || cache_rows == NULL) {
            free(cache);
            free(cache_cols);
            free(cache_rows);
            cache = NULL;
            cache_cols = NULL;
            cache_rows = NULL;
        }
    }

    if (loop) {
        /* Alternate screen buffer keeps scrollback clean and handles resizes */
        fputs("\x1b[?1049h\x1b[?25l\x1b[2J\x1b[H", stdout);
    }

    for (i = 0; (total == 0 || i < total) && !interrupted && ok; i++) {
        const int64_t start_ns = loop ? monotonic_ns() : 0;
        const Buffer *frame = get_frame(anim, i, &extra);
        bool check_size = false;

        if (frame == NULL) {
            print_error("out of memory");
            ok = false;
            break;
        }

        if (options->raw) {
            ok = buffer_append(&out, frame->data, frame->size) &&
                 buffer_puts(&out, EOL) && buffer_flush(&out);
            continue;
        }

        if (loop) {
            if (resized) {
                resized = 0;
                check_size = true;
                ok = buffer_puts(&out, "\x1b[2J\x1b[H");
            } else if (i > 0) {
                ok = buffer_puts(&out, "\x1b[H");
            } else {
                check_size = true;
            }
        } else if (i > 0) {
            ok = buffer_puts(&out, EOL);
        }
        if (ok && cache != NULL) {
            const size_t slot = i % anim->count;
            if (cache[slot].data == NULL) {
                cache_rows[slot] = render_frame(&cache[slot], anim, frame,
                                                options, &cache_cols[slot]);
                if (cache_rows[slot] < 0) {
                    ok = false;
                }
            }
            if (ok) {
                cols = cache_cols[slot];
                rows = cache_rows[slot];
                ok = buffer_append(&out, cache[slot].data, cache[slot].size);
            }
        } else if (ok) {
            rows = render_frame(&out, anim, frame, options, &cols);
            ok = rows >= 0;
        }
        if (!ok || !buffer_flush(&out)) {
            ok = false;
            break;
        }

        if (loop && check_size && get_terminal_size(&term_cols, &term_rows)) {
            overflowed = cols > term_cols || rows > term_rows;
        }

        if (loop) {
            long delay_ns = frame_ns;
            if (start_ns > 0) {
                const int64_t elapsed = monotonic_ns() - start_ns;
                if (elapsed > 0) {
                    delay_ns = elapsed < frame_ns ? frame_ns - (long)elapsed : 0;
                }
            }
            if (delay_ns > 0) {
                wait_ns(delay_ns);
            }
        }
    }

    if (loop) {
        /* Wipe the alternate screen before restoring the user's screen */
        fputs("\x1b[2J\x1b[H\x1b[?25h\x1b[?1049l", stdout);
    }
    fflush(stdout);
    if (loop && overflowed) {
        fprintf(stderr,
                "Warning: QR code (%dx%d) exceeds terminal size (%dx%d); "
                "try -c or a lower -v" EOL,
                cols, rows, term_cols, term_rows);
    }
    if (cache != NULL) {
        for (i = 0; i < anim->count; i++) {
            free(cache[i].data);
        }
        free(cache);
        free(cache_cols);
        free(cache_rows);
    }
    free(extra.data);
    free(out.data);

    if (!ok || ferror(stdout)) {
        return 1;
    }
    if (interrupted) {
        /* Ctrl+C is the normal way to end an infinite interactive animation */
        if (loop && total == 0 && caught_signal == SIGINT) {
            return 0;
        }
        return 128 + (int)caught_signal;
    }
    return 0;
}

int main(int argc, char *argv[])
{
    int ret = 0;
    const char *str = NULL;  /* Input data */
    size_t str_size = 0;     /* Input data length (it may contain NUL bytes) */
    char *input_buf = NULL;  /* Owns the input */
    int c = 0;
    const bool terminal = setup_terminal();

    /* Keep the data private, and wipe it even when interrupted */
    protect_process();
    catch_signals();

    /* No stdio buffers: they would keep copies of the data that can't be
       wiped (output is written a whole QR code at a time instead) */
    setvbuf(stdin, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);

#ifdef _WIN32
    if ((argv = utf8_arguments(&argc, argv)) == NULL) {
        print_error("unable to read arguments");
        return 1;
    }
#endif

    /* Default options */
    Options options = {
        .encode_mode = QR_MODE_8,
        .version = 0,
        .ec_level = QR_ECLEVEL_L,
        .large = false,
        .compact = false,
        .border = 1,
        .invert = false,
        .plain = false,
        .unicode = false,
        .eci = false,
        .output = OUTPUT_TEXT,
        .format = FORMAT_NONE,
        .data_type = TYPE_AUTO,
        .fps = ANIM_FPS,
        .frames = 0,
        .raw = false
    };
    bool mode_set = false;
    bool border_set = false;
    bool plain_set = false;
    bool type_set = false;
    bool fps_set = false;
    bool version_set = false;
    OptParser parser = { 1, NULL, false };
    const char *optval = NULL;

    /* Parse CLI arguments (options may come before or after STRING) */
    while ((c = next_option(&parser, argc, argv, &optval)) != -1) {
        if (c == 0) {
            if (str != NULL) {
                print_error("too many arguments");
                fprintf(stderr, EOL "%s" EOL, help_msg);
                ret = 1;
                goto exit;
            }
            /* Take the data out of argv, which also removes it from the
               list of running processes (on Linux and BSD) */
            str_size = strlen(optval);
            if ((input_buf = malloc(str_size + 1)) == NULL) {
                print_error("out of memory");
                ret = 1;
                goto exit;
            }
            memcpy(input_buf, optval, str_size + 1);
            wipe(argv[parser.index - 1], str_size);
            str = input_buf;
            continue;
        }

        switch (c) {
            case 'm':
                options.encode_mode = get_qr_encode_mode(optval);
                if (options.encode_mode == QR_MODE_NUL) {
                    goto invalid_options;
                }
                mode_set = true;
                break;

            case 'v':
                if (!parse_int(optval, 1, QRSPEC_VERSION_MAX, &options.version)) {
                    goto invalid_options;
                }
                version_set = true;
                break;

            case 'e':
                if ((c = get_qr_ec_level(optval)) < 0) {
                    goto invalid_options;
                }
                options.ec_level = (QRecLevel)c;
                break;

            case 'l':
                options.large = true;
                break;

            case 'c':
                options.compact = true;
                break;

            case 'b':
                if (!parse_int(optval, 1, 4, &options.border)) {
                    goto invalid_options;
                }
                border_set = true;
                break;

            case 'i':
                options.invert = true;
                break;

            case 'p':
                options.plain = true;
                plain_set = true;
                break;

            case 'o':
                if ((c = get_output_format(optval)) < 0) {
                    goto invalid_options;
                }
                options.output = (OutputFormat)c;
                break;

            case 'u':
                options.unicode = true;
                break;

            case 'U':
                options.eci = true;
                break;

            case 'a':
                if ((options.format = get_format(optval)) == FORMAT_NONE) {
                    goto invalid_options;
                }
                break;

            case 't':
                if ((c = get_data_type(optval)) >= 0) {
                    options.data_type = c;
                    options.ur_type[0] = '\0';
                } else if (parse_ur_type(optval, options.ur_type)) {
                    options.data_type = TYPE_CBOR;
                } else {
                    goto invalid_options;
                }
                type_set = true;
                break;

            case 'f':
                if (!parse_int(optval, 1, 30, &options.fps)) {
                    goto invalid_options;
                }
                fps_set = true;
                break;

            case 'n':
                if (!parse_int(optval, 1, 1000000, &options.frames)) {
                    goto invalid_options;
                }
                break;

            case 'r':
                options.raw = true;
                break;

            case '?':
                ret = 1;
                goto exit;

            case 'h':
                print_help_msg();
                goto exit;

            case 'V':
                print_version();
                goto exit;
        }
    }

    /* Options for animated QR codes go together with -a only */
    if (options.format == FORMAT_NONE) {
        const char *option = type_set ? "-t" : fps_set ? "-f"
                           : options.frames ? "-n" : options.raw ? "-r" : NULL;

        if (option != NULL) {
            char message[32];

            snprintf(message, sizeof(message), "%s works only with -a", option);
            print_error(message);
            ret = 1;
            goto exit;
        }
    } else if (options.ur_type[0] != '\0' && options.format != FORMAT_UR) {
        print_error("-t ur:... works only with -a ur");
        ret = 1;
        goto exit;
    } else if (mode_set || options.unicode || options.eci) {
        print_error(options.unicode ? "-u can't be used with -a"
                    : options.eci   ? "-U can't be used with -a"
                                    : "-m can't be used with -a");
        ret = 1;
        goto exit;
    }

    if (options.output != OUTPUT_TEXT) {
        const char *fmt = options.output == OUTPUT_SVG ? "svg" : "png";
        if (plain_set || options.raw) {
            char message[48];

            snprintf(message, sizeof(message), "%s can't be used with -o %s",
                     plain_set ? "-p" : "-r", fmt);
            print_error(message);
            ret = 1;
            goto exit;
        }
        if (options.output == OUTPUT_PNG && terminal) {
            print_error("refusing to write binary PNG to a terminal; "
                        "redirect stdout");
            ret = 1;
            goto exit;
        }
        if (!border_set) {
            options.border = 4;
        }
    }

    /* Read input from STDIN only if no STRING was given */
    if (str == NULL && !isatty(STDIN_FILENO)) {
        if ((str = input_buf = read_stream(stdin, &str_size)) == NULL) {
            if (!interrupted) {
                print_error("unable to read from STDIN");
            }
            ret = interrupted ? 128 + (int)caught_signal : 1;
            goto exit;
        }
    }

    if (interrupted) {
        ret = 128 + (int)caught_signal;
        goto exit;
    }

    /* Check input */
    if (str == NULL || str_size == 0) {
        print_error("no input specified");
        fprintf(stderr, EOL "%s" EOL, help_msg);
        ret = 1;
        goto exit;
    }
    lock_memory(input_buf, str_size);

    /* Enforce colorless output for non-terminals or when NO_COLOR is set */
    {
        const char *no_color = getenv("NO_COLOR");
        if (!terminal || (no_color != NULL && no_color[0] != '\0')) {
            options.plain = true;
        }
    }

    /*****************************************/
    /* Generate and output animated QR codes */
    /*****************************************/

    if (options.format != FORMAT_NONE) {
        Animation anim = {
            .mode = QR_MODE_8,
            .version = version_set ? options.version : ANIM_VERSION,
        };
        DataType type = (DataType)options.data_type;
        Buffer data = { NULL, 0, 0 };
        bool ok = prepare_data(&data, &type, str, str_size);
        if (ok) {
            lock_memory(data.data, data.size);
        }

        if (ok && options.format == FORMAT_UR) {
            ok = ur_split(&anim, type, options.ur_type,
                          data.data, data.size, options.ec_level);
        } else if (ok && (options.format == FORMAT_NUMBERED ||
                          options.format == FORMAT_TXQR)) {
            Buffer text = { NULL, 0, 0 };
            ok = to_text(&text, type, data.data, data.size) &&
                 (options.format == FORMAT_TXQR
                  ? txqr_split(&anim, &text, options.ec_level)
                  : numbered_split(&anim, &text, options.ec_level));
            free(text.data);
        } else if (ok) {
            ok = bbqr_split(&anim, (Format)options.format, type,
                            data.data, data.size, options.ec_level);
        }
        if (ok) {
            /* No need for a large QR code if there's only one */
            if (anim.count == 1 && !version_set) {
                anim.version = 0;
            }
            ret = options.output != OUTPUT_TEXT
                  ? write_image_anim(&anim, &options, (size_t)options.frames)
                  : play(&anim, &options, (size_t)options.frames, terminal);
        } else {
            ret = 1;
        }
        animation_free(&anim);
        free(data.data);
        goto exit;
    }

    /*******************************/
    /* Generate and output QR code */
    /*******************************/

    char *str_bom = NULL;
    if (options.unicode && !str_has_utf8_bom(str)) {
        /* Prepend UTF-8 BOM to the input string */
        const size_t bom_size = strlen(utf8_bom);
        if ((str_bom = malloc(bom_size + str_size + 1)) == NULL) {
            print_error("out of memory");
            ret = 1;
            goto exit;
        }
        memcpy(str_bom, utf8_bom, bom_size);
        memcpy(str_bom + bom_size, str, str_size + 1);
        str = str_bom;
        str_size += bom_size;
    }

    const char *error = NULL;
    QRcode *qr = encode(str, str_size, options.version, options.ec_level,
                        options.encode_mode, options.eci, &error);
    free(str_bom);

    /* Bail out if unable to encode the data */
    if (qr == NULL) {
        print_error(error);
        ret = 1;
        goto exit;
    }

    /* Output QR code */
    if (options.output != OUTPUT_TEXT) {
        if (!write_image_single(qr, &options)) {
            print_error("unable to write output");
            ret = 1;
        }
    } else {
        Buffer out = { NULL, 0, 0 };
        if (render_qr(&out, qr, options.border, options.invert, !options.plain,
                      options.large ? (options.compact ? 2 : 4)
                                    : (options.compact ? 1 : 2),
                      options.large ? 2 : 1) < 0) {
            print_error("out of memory");
            ret = 1;
        } else if (!buffer_flush(&out)) {
            print_error("unable to write output");
            ret = 1;
        }
        free(out.data);
    }

    qrcode_free(qr);

exit:
    free(input_buf);
#ifdef _WIN32
    free_arguments(argc, argv);
#else
    {
        int i;
        for (i = 1; i < argc; i++) {
            wipe(argv[i], strlen(argv[i]));
        }
    }
#endif
    scrub_stack();
    return ret;

invalid_options:
    print_error("invalid options");
    fprintf(stderr, EOL "%s" EOL, help_msg);
    ret = 1;
    goto exit;
}
