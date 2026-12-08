/* base.c — 内存分配、动态缓冲与 UTF-8 辅助函数 */

#include "chime.h"

/* 本文件内部函数 */
static void buf_reserve(Buf *b, size_t extra);
static uint32_t cp_lower(uint32_t cp);
static int cp_is_digit(uint32_t cp);
static int cp_is_letter(uint32_t cp);
static int cp_is_combining(uint32_t cp);

void *xmalloc(size_t size) {
    void *p = malloc(size ? size : 1);
    if (!p) {
        fputs("Chime: out of memory\n", stderr);
        exit(1);
    }
    return p;
}

void *xrealloc(void *ptr, size_t size) {
    void *p = realloc(ptr, size ? size : 1);
    if (!p) {
        fputs("Chime: out of memory\n", stderr);
        exit(1);
    }
    return p;
}

char *xstrdup(const char *text) {
    size_t n = text ? strlen(text) : 0;
    char *out = xmalloc(n + 1);
    if (n) memcpy(out, text, n);
    out[n] = '\0';
    return out;
}

void buf_init(Buf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void buf_reserve(Buf *b, size_t extra) {
    size_t need = b->len + extra + 1;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < need) cap *= 2;
    if (cap != b->cap) {
        b->data = xrealloc(b->data, cap);
        b->cap = cap;
    }
}

void buf_append_n(Buf *b, const char *text, size_t n) {
    if (!n) return;
    buf_reserve(b, n);
    memcpy(b->data + b->len, text, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void buf_puts(Buf *b, const char *text) {
    if (text) buf_append_n(b, text, strlen(text));
}

void buf_putc(Buf *b, char ch) {
    buf_reserve(b, 1);
    b->data[b->len++] = ch;
    b->data[b->len] = '\0';
}

void buf_printf(Buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list copy;
    va_copy(copy, ap);
    int need = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (need < 0) {
        va_end(ap);
        return;
    }
    buf_reserve(b, (size_t)need);
    vsnprintf(b->data + b->len, (size_t)need + 1, fmt, ap);
    b->len += (size_t)need;
    va_end(ap);
}

void buf_clear(Buf *b) {
    b->len = 0;
    if (b->data) b->data[0] = '\0';
}

const char *buf_cstr(Buf *b) {
    buf_reserve(b, 0);
    b->data[b->len] = '\0';
    return b->data;
}

void buf_free(Buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

int u8_decode(const char *s, size_t n, uint32_t *cp) {
    if (n == 0) return 0;
    unsigned char c0 = (unsigned char)s[0];
    if (c0 < 0x80) {
        *cp = c0;
        return 1;
    }
    if ((c0 & 0xE0) == 0xC0 && n >= 2) {
        *cp = ((uint32_t)(c0 & 0x1F) << 6) | ((unsigned char)s[1] & 0x3F);
        return 2;
    }
    if ((c0 & 0xF0) == 0xE0 && n >= 3) {
        *cp = ((uint32_t)(c0 & 0x0F) << 12) |
              ((uint32_t)((unsigned char)s[1] & 0x3F) << 6) |
              ((unsigned char)s[2] & 0x3F);
        return 3;
    }
    if ((c0 & 0xF8) == 0xF0 && n >= 4) {
        *cp = ((uint32_t)(c0 & 0x07) << 18) |
              ((uint32_t)((unsigned char)s[1] & 0x3F) << 12) |
              ((uint32_t)((unsigned char)s[2] & 0x3F) << 6) |
              ((unsigned char)s[3] & 0x3F);
        return 4;
    }
    *cp = c0;
    return 1;
}

int u8_encode(uint32_t cp, char out[4]) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

size_t u8_count(const char *s) {
    size_t count = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if ((*p & 0xC0) != 0x80) count++;
        p++;
    }
    return count;
}

size_t u8_count_n(const char *s, size_t n) {
    size_t count = 0;
    for (size_t i = 0; i < n; i++) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) count++;
    }
    return count;
}

static uint32_t cp_lower(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    if (cp >= 0x0410 && cp <= 0x042F) return cp + 32; /* А-Я */
    switch (cp) {
        case 0x0404: return 0x0454; /* Є */
        case 0x0406: return 0x0456; /* І */
        case 0x0407: return 0x0457; /* Ї */
        case 0x0490: return 0x0491; /* Ґ */
        default: return cp;
    }
}

char *lower_dup(const char *text) {
    Buf out;
    buf_init(&out);
    size_t n = strlen(text);
    size_t i = 0;
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        char enc[4];
        int len = u8_encode(cp_lower(cp), enc);
        buf_append_n(&out, enc, (size_t)len);
        i += (size_t)step;
    }
    buf_reserve(&out, 0);
    out.data[out.len] = '\0';
    return out.data;
}

int str_eq_ci(const char *a, const char *b) {
    char *la = lower_dup(a);
    char *lb = lower_dup(b);
    int same = strcmp(la, lb) == 0;
    free(la);
    free(lb);
    return same;
}

int cp_is_space(uint32_t cp) {
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\v' ||
           cp == '\f' || cp == 0x00A0 || cp == 0x2028 || cp == 0x2029 ||
           (cp >= 0x2000 && cp <= 0x200A) || cp == 0x3000;
}

static int cp_is_digit(uint32_t cp) {
    return (cp >= '0' && cp <= '9') || (cp >= 0x0660 && cp <= 0x0669);
}

static int cp_is_letter(uint32_t cp) {
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) return 1;
    if (cp >= 0x00C0 && cp <= 0x02AF) return 1;   /* Latin extended */
    if (cp >= 0x0370 && cp <= 0x052F) return 1;   /* Greek + Cyrillic */
    if (cp >= 0x0530 && cp <= 0x058F) return 1;   /* Armenian */
    if (cp >= 0x0590 && cp <= 0x06FF) return 1;   /* Hebrew + Arabic */
    if (cp >= 0x0900 && cp <= 0x0DFF) return 1;   /* Indic */
    if (cp >= 0x0E00 && cp <= 0x0EFF) return 1;   /* Thai / Lao */
    if (cp >= 0x1000 && cp <= 0x109F) return 1;   /* Myanmar */
    if (cp >= 0x10A0 && cp <= 0x10FF) return 1;   /* Georgian */
    if (cp >= 0x1200 && cp <= 0x137F) return 1;   /* Ethiopic */
    if (cp >= 0x13A0 && cp <= 0x13FF) return 1;   /* Cherokee */
    if (cp >= 0x1400 && cp <= 0x167F) return 1;   /* Canadian syllabics */
    if (cp >= 0x16A0 && cp <= 0x16FF) return 1;   /* Runic */
    if (cp >= 0x1E00 && cp <= 0x1FFF) return 1;   /* Latin/Greek extended */
    if (cp >= 0x2C00 && cp <= 0x2DFF) return 1;   /* Glagolitic / Coptic */
    if (cp >= 0x2E80 && cp <= 0x2FFF) return 1;   /* CJK radicals */
    if (cp >= 0x3100 && cp <= 0x31FF) return 1;   /* Bopomofo / Kana ext */
    if (cp >= 0x2DE0 && cp <= 0x2DFF) return 1;   /* Cyrillic extended */
    if (cp >= 0x3040 && cp <= 0x30FF) return 1;   /* Kana */
    if (cp >= 0x3400 && cp <= 0x9FFF) return 1;   /* CJK */
    if (cp >= 0xA640 && cp <= 0xA69F) return 1;   /* Cyrillic extended */
    if (cp >= 0xAC00 && cp <= 0xD7AF) return 1;   /* Hangul */
    if (cp >= 0xF900 && cp <= 0xFAFF) return 1;   /* CJK compatibility */
    if (cp >= 0xFB00 && cp <= 0xFB4F) return 1;   /* Latin ligatures */
    if (cp >= 0xFB50 && cp <= 0xFDFF) return 1;   /* Arabic presentation */
    if (cp >= 0xFE70 && cp <= 0xFEFF) return 1;   /* Arabic presentation B */
    if (cp >= 0xFF21 && cp <= 0xFF3A) return 1;   /* Fullwidth Latin */
    if (cp >= 0xFF41 && cp <= 0xFF5A) return 1;
    if (cp >= 0xFF66 && cp <= 0xFFDC) return 1;   /* Halfwidth Kana/Hangul */
    return 0;
}

static int cp_is_combining(uint32_t cp) {
    return (cp >= 0x0300 && cp <= 0x036F) ||
           (cp >= 0x1AB0 && cp <= 0x1AFF) ||
           (cp >= 0x1DC0 && cp <= 0x1DFF) ||
           (cp >= 0x20D0 && cp <= 0x20FF) ||
           (cp >= 0xFE20 && cp <= 0xFE2F);
}

int cp_is_ident_start(uint32_t cp) {
    return cp == '_' || cp_is_letter(cp);
}

int cp_is_ident_continue(uint32_t cp) {
    return cp_is_letter(cp) || cp_is_digit(cp) || cp == '_' || cp == '#' ||
           cp == '\'' || cp == 0x2019 || cp == 0x02BC || cp_is_combining(cp);
}

int str_is_blank(const char *text) {
    if (!text) return 1;
    size_t n = strlen(text);
    size_t i = 0;
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        if (!cp_is_space(cp)) return 0;
        i += (size_t)step;
    }
    return 1;
}

