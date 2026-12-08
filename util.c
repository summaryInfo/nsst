/* Copyright (c) 2019-2022,2025-2026, Evgeniy Baskov. All rights reserved */

#include "feature.h"


#include "config.h"
#include "hashtable.h"
#include "util.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#if USE_PNG
#include <png.h>
#endif

#ifdef __GLIBC__
#include <malloc.h>
#endif

#define LOG_BUFFER_SIZE 1024

static void do_log(int level, const char *fmt, va_list args)  __attribute__((format(printf, 2, 0)));

static void do_log(int level, const char *fmt, va_list args) {
    char log_buffer[LOG_BUFFER_SIZE + 1];

    static const struct log_prefix {
        const char *msg;
        int len;
        int color;
    } log_prefix[] = {
        {"FATAL", sizeof "FATAL" - 1, 31},
        {"WARN", sizeof "WARN" - 1, 33},
        {"INFO", sizeof "INFO" - 1, 32},
        {"DEBUG", sizeof "DEBUG" - 1, 0},
    };

    if (gconfig.log_level < level) return;

    size_t len = 0;
    if (gconfig.log_color) {
        len += snprintf(log_buffer + len, LOG_BUFFER_SIZE - len,
                        "[\033[%d;1m%s\033[m] ", log_prefix[level].color, log_prefix[level].msg);
    } else {
        len += snprintf(log_buffer + len, LOG_BUFFER_SIZE - len,
                        "[%s] ", log_prefix[level].msg);
    }

    len += vsnprintf(log_buffer + len, LOG_BUFFER_SIZE - len, fmt, args);
    len = MIN(len, LOG_BUFFER_SIZE);

    log_buffer[len++] = '\n';

    for (size_t written = 0, res; written < len; written += res)
        if ((res = write(STDERR_FILENO, log_buffer + written, len - written)) <= 0)
            break;
}

void *xalloc(size_t size) {
    void *res;
    if (_Alignof(max_align_t) < MALLOC_ALIGNMENT) {
        size = ROUNDUP(size, MALLOC_ALIGNMENT);
        res = aligned_alloc(MALLOC_ALIGNMENT, size);
    } else
        res = malloc(size);

    if (!res)
        die("Failed to allocate %zd bytes of memory", size);
    return res;
}

void *xrealloc(void *src, size_t old_size, size_t size) {
    void *res;

    assert(size);

    if (_Alignof(max_align_t) < MALLOC_ALIGNMENT) {
        size = ROUNDUP(size, MALLOC_ALIGNMENT);
        res = aligned_alloc(MALLOC_ALIGNMENT, size);
        if (res && src) memcpy(res, src, MIN(old_size, size));
        free(src);
    } else
        res = realloc(src, size);

    if (!res)
        die("Failed to allocate %zd bytes of memory", size);
    return res;
}

void xtrim_heap(void) {
#ifdef __GLIBC__
    malloc_trim(0);
#endif
}

void *xzalloc(size_t size) {
    void *res;
    if (_Alignof(max_align_t) < MALLOC_ALIGNMENT) {
        size = ROUNDUP(size, MALLOC_ALIGNMENT);
        res = aligned_alloc(MALLOC_ALIGNMENT, size);
        if (res) memset(res, 0, size);
    } else
        res = calloc(1, size);

    if (!res)
        die("Failed to allocate %zd bytes of memory", size);
    return res;
}

void *xrezalloc(void *src, size_t old_size, size_t size) {
    void *res;

    assert(size);

    if (_Alignof(max_align_t) < MALLOC_ALIGNMENT) {
        size = ROUNDUP(size, MALLOC_ALIGNMENT);
        res = aligned_alloc(MALLOC_ALIGNMENT, size);
        if (src && res) memcpy(res, src, MIN(old_size, size));
        free(src);
    } else
        res = realloc(src, size);

    if (!res)
        die("Failed to allocate %zd bytes of memory", size);

    if (size > old_size)
        memset((char *)res + old_size, 0, size - old_size);

    return res;
}

int set_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFD);
    if (fl < 0) return fl;

    return fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

int set_nonblocking(int fd) {
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0) return fl;

    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

_Noreturn void die(const char *fmt, ...) {
    if (gconfig.log_level > 0) {
        va_list args;
        va_start(args, fmt);
        do_log(0, fmt, args);
        va_end(args);
    }
    exit(EXIT_FAILURE);
}

void fatal(const char *fmt, ...) {
    if (gconfig.log_level > 0) {
        va_list args;
        va_start(args, fmt);
        do_log(0, fmt, args);
        va_end(args);
    }
}

void warn(const char *fmt, ...) {
    if (gconfig.log_level > 1) {
        va_list args;
        va_start(args, fmt);
        do_log(1, fmt, args);
        va_end(args);
    }
}

void info(const char *fmt, ...) {
    if (gconfig.log_level > 2) {
        va_list args;
        va_start(args, fmt);
        do_log(2, fmt, args);
        va_end(args);
    }
}

size_t utf8_encode(uint32_t u, uint8_t *buf, uint8_t *end) {
    static const uint32_t utf8_min[] = {0x80, 0x800, 0x10000, 0x110000};
    static const uint8_t utf8_mask[] = {0x00, 0xC0, 0xE0, 0xF0};
    if (u > 0x10FFFF) u = UTF_INVAL;
    size_t i = 0, j;
    while (u > utf8_min[i++]);
    if ((ptrdiff_t)i > end - buf) return 0;
    for (j = i; j > 1; j--) {
        buf[j - 1] = (u & 0x3f) | 0x80;
        u >>= 6;
    }
    buf[0] = u | utf8_mask[i - 1];
    return i;
}

bool utf8_decode(uint32_t *res, const uint8_t **buf, const uint8_t *end) {
    int8_t len = (const int8_t[32]){
        /* 00xx xxxx */  0, 0, 0, 0, 0, 0, 0, 0,
        /* 01xx xxxx */  0, 0, 0, 0, 0, 0, 0, 0,
        /* 10xx xxxx */ -1,-1,-1,-1,-1,-1,-1,-1,
        /* 11xx xxxx */  1, 1, 1, 1, 2, 2, 3,-1 }[**buf >> 3U];

    if (UNLIKELY(len < 0)) goto inval;
    else if (*buf + len >= end) return 0;

    uint32_t part = *(*buf)++ & (0x7F >> len), i = len;

    while (i--) {
        if (UNLIKELY((**buf & 0xC0) != 0x80)) goto inval2;
        part = (part << 6) | (*(*buf)++ & 0x3F);
    }

    static const uint32_t maxv[] = {0x80, 0x800, 0x10000, 0x110000};
    if (UNLIKELY(part >= maxv[len]) || UNLIKELY(part - 0xD800 < 0xE000 - 0xD800)) goto inval2;

    *res = part;
    return 1;
inval:
    (*buf)++;
inval2:
    *res = UTF_INVAL;
    return 1;
}

static inline uint8_t tohexdigit(uint8_t c) {
    return  c > 9 ? c + 'A' - 10 : c + '0';
}

static inline uint8_t fromhexdigit(uint8_t c) {
    if (c - (unsigned)'0' < 10U)
        return c - '0';
    else if ((c |= 0x20) - (unsigned)'a' < 6U)
        return  10 + c - 'a';
    return -1;
}

static inline uint8_t isoctdigit(uint8_t c) {
    return c - (unsigned)'0' < 8U;
}

static inline uint8_t fromoctdigit(uint8_t c) {
    return c - '0';
}

static inline int32_t frombase64digit(uint8_t b) {
    if ('A' <= b && b <= 'Z') return b - 'A';
    if ('a' <= b && b <= 'z') return b - 'a' + 26;
    if ('0' <= b && b <= '9') return b - '0' + 52;
    if (b == '+') return 62;
    if (b == '/') return 63;
    return -1;
}

color_t parse_color(const uint8_t *str, const uint8_t *end) {
    if (*str == '#') {
        /* Format #RGB */

        uint64_t val = 0;
        ptrdiff_t sz = end - str;

        while (++str < end) {
            if (!isxdigit(*str)) return 0;
            val = (val << 4) + fromhexdigit(*str);
        }

        color_t col = 0xFF000000;

        switch (sz) {
        case 4:
            for (size_t i = 0; i < 3; i++) {
                col |= (val & 0xF) << (8*i + 4);
                val >>= 4;
            }
            break;
        case 7:
            col |= val;
            break;
        case 10:
            for (size_t i = 0; i < 3; i++) {
                col |= ((val >> 4) & 0xFF) << 8*i;
                val >>= 12;
            }
            break;
        case 13:
            for (size_t i = 0; i < 3; i++) {
                col |= ((val >> 8) & 0xFF) << 8*i;
                val >>= 16;
            }
            break;
        default:
            return 0;
        }
        return col;
    } else if (!strncasecmp((const char*)str, "rgb:", 4)) {
        /* Format rgb:R/G/B */
        str += 4;

        size_t len = 0, i = 0;
        uint32_t rgb[3] = {0};
        for (; str < end && i < 3; i++) {
            size_t clen = 0;
            while (str + clen < end && str[clen] != '/') {
                if (!isxdigit(str[clen])) return 0;
                rgb[i] = (rgb[i] << 4) | fromhexdigit(str[clen]);
               clen++;
            }
            if (!i) {
                len = clen;
                if (!len || len > 4) return 0;
            }
            str += clen + 1;
            if (len != clen) return 0;
        }
        if (i != 3 || str - 1 != end) return 0;

        switch (len) {
        case 1:
            return 0xFF000000 |
                ((rgb[0] * 0x11) << 16) |
                ((rgb[1] * 0x11) <<  8) |
                ((rgb[2] * 0x11) <<  0);
        case 2:
            return 0xFF000000 |
                (rgb[0] << 16) |
                (rgb[1] <<  8) |
                (rgb[2] <<  0);
        default: {
            unsigned shift = len == 3 ? 4 : 8;
            return 0xFF000000 |
                (((rgb[0] >> shift) & 0xFF) << 16) |
                (((rgb[1] >> shift) & 0xFF) <<  8) |
                (((rgb[2] >> shift) & 0xFF) <<  0);
        }
        }
    } else return 0;
}

const uint8_t *hex_decode(uint8_t *dst, const uint8_t *hex, const uint8_t *end) {
    uint8_t val = 0;
    bool state = 0;
    while (hex  < end) {
        if (!isxdigit(*hex)) break;
        val = (val << 4) | fromhexdigit(*hex++);
        if (!(state = !state))
            *dst++ = val, val = 0;
    }
    *dst = '\0';
    return hex;
}

uint8_t *hex_encode(uint8_t *dst, const uint8_t *str, const uint8_t *end) {
    while (str < end) {
        *dst++ = tohexdigit(*str >> 4);
        *dst++ = tohexdigit(*str++ & 0xF);
    }
    *dst = '\0';
    return dst;
}

const uint8_t *base64_decode(uint8_t *dst, const uint8_t *buf, const uint8_t *end) {
    int32_t acc = 0, b, bits = 0;
    while (buf < end && (b = frombase64digit(*buf)) >= 0) {
        acc = (acc << 6) | b;
        if ((bits += 6) > 7) {
            *dst++ = acc >> (bits -= 8);
            acc &= (1 << bits) - 1;
        }
        buf++;
    }
    bits /= 2;
    while (bits-- && *buf == '=') buf++;
    *dst = '\0';
    return buf;
}

uint8_t *base64_encode(uint8_t *dst, const uint8_t *buf, const uint8_t *end) {
    static const uint8_t conv[]  = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t acc = 0, bits = 0, pad = (3 - (end - buf) % 3) % 3;
    while (buf < end) {
        acc = (acc << 8) | *buf++;
        bits += 8;
        while (bits > 5) {
            *dst++ = conv[acc >> (bits -= 6)];
            acc &= (1 << bits) - 1;
        }
    }
    if (bits) *dst++ = conv[acc << (6 - bits)];
    while (pad--)  *dst++ = '=';

    return dst;
}

static const char *is_escaped(const char **dst) {
    char ch = **dst;
    switch(ch) {
    case '\0':
        return "Unexpected end of file";
    case '0': case '1': case '2': case '3':
    case '4': case '5': case '6': case '7':;
        uint32_t acc = 0;
        int len = 4;
        do acc = (acc << 3) | fromoctdigit(**dst);
        while (--len > 0 && (unsigned)*++(*dst) - '0' < 8);
        if (acc > 255 || !len)
            return "Constant is too large";
        return NULL;
    case 'x':
        for (ssize_t i = 0; i < 2; i++)
            if (!isxdigit((unsigned)*++*dst))
                return "Expected hex digit";
        break;
    case 'u':
    case 'U':
        for (ssize_t i = 0; i < 4*(1 + (ch == 'U')); i++)
            if (!isxdigit((unsigned)*++*dst))
                return "Expected hex digit";
        break;
    case 'a': case 'b': case 'e':
    case 'f': case 'n': case 'r':
    case 't': case 'v': case '\\':
    case 's':
        break;
    default:
        return "Invalid escape code";
    }
    ++*dst;
    return NULL;
}

ssize_t unescape_check(const char *src) {
    ssize_t dstlen = 0;
    const char *src0 = src;
    for (char ch; (ch = *src++); dstlen++) {
        if (ch != '\\') continue;
        const char *error = is_escaped(&src);
        if (error) {
            warn("%s:", error);
            warn("\t%s", src0);
            warn("\t%*c", (int)(src - src0 + 1), '^');
            return -1;
        }
    }
    return dstlen;
}

static void unescape_one(char **dst, const char **src) {
    char ch = **src;
    uint32_t acc = 0;
    switch(ch) {
    case '0': case '1': case '2': case '3':
    case '4': case '5': case '6': case '7':;
        do acc = (acc << 3) | fromoctdigit(**src);
        while (isoctdigit(*++*src));
        goto out;
    case 'x':
        for (ssize_t i = 0; i < 2; i++)
            acc = fromhexdigit((unsigned)*++*src) | (acc << 4);
        ++*src;
        break;
    case 'u':
    case 'U':;
        for (ssize_t i = 0; i < 4*(1 + (ch == 'U')); i++)
            acc = fromhexdigit((unsigned)*++*src) | (acc << 4);
        dst += utf8_encode(acc, (uint8_t *)dst, (uint8_t *)dst + UTF8_MAX_LEN);
        ++*src;
        return;
        break;
    case 'a': acc = '\a'; break;
    case 'b': acc = '\b'; break;
    case 'f': acc = '\f'; break;
    case 'n': acc = '\n'; break;
    case 'r': acc = '\r'; break;
    case 't': acc = '\t'; break;
    case 'v': acc = '\v'; break;
    case '\\': acc = '\\'; break;
    /* These two are not in C */
    case 'e': acc = '\033'; break;
    case 's': acc = ' '; break;
    default:
        assert(false);
    }

    ++*src;
out:
    *(*dst)++ = acc;
}

void unescape(char *dst, const char *src) {
    for (char ch; (ch = *src++); ) {
        if (ch == '\\')
            unescape_one(&dst, &src);
        else
            *dst++ = ch;
    }
    *dst = '\0';
}

uint32_t *load_image_card(const char *path) {
#if USE_PNG
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return NULL;

    unsigned char header[8];
    uint32_t *prop = NULL;
    if (fread(header, 1, 8, fp) != 8)
        goto error;
    if (png_sig_cmp(header, 0, 8))
        goto error;

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png)
        goto error;

    png_infop info = png_create_info_struct(png);
    if (!info)
        goto error_read;

    if (setjmp(png_jmpbuf(png)))
        goto error_read;

    png_init_io(png, fp);
    png_set_sig_bytes(png, 8);
    png_read_info(png, info);

    int w = png_get_image_width(png, info);
    int h = png_get_image_height(png, info);
    int color_type = png_get_color_type(png, info);
    int bit_depth = png_get_bit_depth(png, info);

    if (bit_depth == 16)
        png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE)
        png_set_palette_to_rgb(png);
    else if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
        if (bit_depth < 8)
            png_set_expand_gray_1_2_4_to_8(png);
        png_set_gray_to_rgb(png);
    }

    png_read_update_info(png, info);

    w = png_get_image_width(png, info);
    h = png_get_image_height(png, info);
    color_type = png_get_color_type(png, info);

    prop = malloc((2 + (ssize_t)w * h) * sizeof(uint32_t));
    if (!prop)
        goto error_read;

    png_bytep *rows = calloc(h, sizeof(png_bytep));
    for (int y = 0; y < h; y++) {
        rows[y] = malloc(png_get_rowbytes(png, info));
        if (!rows[y]) {
            for (int yy = 0; yy < y; yy++)
                free(rows[yy]);
            free(rows);
            goto error_read;
        }
    }

    png_read_image(png, rows);

    prop[0] = w;
    prop[1] = h;

    assert(color_type == PNG_COLOR_TYPE_RGBA || color_type == PNG_COLOR_TYPE_RGB);
    for (int y = 0; y < h; y++) {
        if (color_type == PNG_COLOR_TYPE_RGBA) {
            for (int x = 0; x < w; x++) {
                int idx = y * w + x + 2;
                prop[idx] = ((uint32_t)rows[y][x * 4] << 16) |
                            ((uint32_t)rows[y][x * 4 + 1] << 8) |
                            ((uint32_t)rows[y][x * 4 + 2] << 0) |
                            ((uint32_t)rows[y][x * 4 + 3] << 24);
            }
        } else {
            for (int x = 0; x < w; x++) {
                int idx = y * w + x + 2;
                prop[idx] = ((uint32_t)rows[y][x * 3] << 16) |
                            ((uint32_t)rows[y][x * 3 + 1] << 8) |
                            ((uint32_t)rows[y][x * 3 + 2] << 0) |
                            ((uint32_t)0xFF << 24);
            }
        }
        free(rows[y]);
    }
    free(rows);

    if (0) {
error_read:
        png_destroy_read_struct(&png, &info, NULL);
error:
        fclose(fp);
        free(prop);
        prop = NULL;
    } else {
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
    }

    return prop;
#else
    (void)path;
    return NULL;
#endif
}

#define CAPS_STEP(x) ((x)?4*(x)/3:8)

void adjust_buffer(void **buf, size_t *caps, size_t size, size_t elem) {
    if (UNLIKELY(size > *caps)) {
        *buf = xrealloc(*buf, elem * *caps, elem * MAX(CAPS_STEP(*caps), size));
        *caps = CAPS_STEP(*caps);
    }
}

#define HT_LOAD_FACTOR(x) (15*(x)/16)
#define HT_CAPS_STEP(x) (2*(x))

static void rehash(struct hashtable *src, intptr_t new_caps) {
    struct hashtable tmp = {
        .caps = new_caps,
        .data = HT_CALLOC(new_caps * sizeof *src->data),
        .size = src->size,
    };

    for (ht_head_t **b_it = src->data, **b_end = src->data + src->caps; b_it != b_end; b_it++) {
        for (ht_head_t *cur = *b_it, *next; cur; cur = next) {
            next = cur->next;
            ht_head_t **cand = &tmp.data[cur->hash & (new_caps - 1)];
            cur->next = *cand;
            *cand = cur;
        }
    }

    free(src->data);
    *src = tmp;
}

void ht_adjust(struct hashtable *ht, intptr_t inc) {
    ht->size += inc;

    if (LIKELY(ht->size <= HT_LOAD_FACTOR(ht->caps)))
        return;

    rehash(ht, HT_CAPS_STEP(ht->caps));
}

void ht_shrink(struct hashtable *ht) {
    intptr_t new_caps = ht->caps;
    while (ht->size <= HT_LOAD_FACTOR(new_caps)/2 &&
           new_caps > HT_INIT_CAPS)
        new_caps /= 2;

    if (ht->caps == new_caps)
        return;

    rehash(ht, new_caps);
}


#if USE_PRECOMPOSE

#include "precompose-table.h"

static int pre1_cmpfn(const void * a, const void *b) {
    const struct pre1_item *ai = a, *bi = b;
    if (ai->src != bi->src) return ai->src - bi->src;
    return ai->mod - bi->mod;
}
static int pre2_cmpfn(const void * a, const void *b) {
    const struct pre2_item *ai = a, *bi = b;
    if (ai->src != bi->src) return ai->src - bi->src;
    return ai->mod - bi->mod;
}

uint32_t try_precompose(uint32_t ch, uint32_t comb) {
    struct pre1_item *r1 = bsearch(&(struct pre1_item){ch, comb, 0},
            pre1_tab, LEN(pre1_tab), sizeof(*pre1_tab), pre1_cmpfn);
    if (r1) return r1->dst;

    struct pre2_item *r2 = bsearch(&(struct pre2_item){ch, comb, 0},
            pre2_tab, LEN(pre2_tab), sizeof(*pre2_tab), pre2_cmpfn);
    if (r2) return r2->dst;

    return ch;
}

#else

static uint32_t try_precompose(uint32_t ch, uint32_t comb) { (void)comb; return ch; }

#endif

#include "width-table.h"
