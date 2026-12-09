/*
 * Chime — мова музичних партитур і термінальний інтерпретатор.
 *
 * Один самодостатній файл C11.  Усе — лексер, синтаксичний аналізатор,
 * обчислювач, складач партитур, повноекранний термінальний інтерфейс,
 * HTTP-сервер, командний рядок і самотести — реалізовано тут, мовою C.
 * Програма не читає жодного ресурсу під час роботи: приклади вбудовані
 * в двійковий файл, тому його можна скопіювати будь-куди й запустити.
 *
 * Збірка (macOS / Linux):
 *     cc -std=c11 -O2 -Wall -Wextra chime.c -lm -o chime
 *
 * Запуск:
 *     ./chime                  інтерактивний термінальний інтерфейс
 *     ./chime run file.chm     скомпілювати партитуру
 *     ./chime exec file.chm    виконати довільну програму
 *     ./chime eval '...'       виконати рядок джерела
 *     ./chime serve [port]     HTTP API на 127.0.0.1
 *     ./chime selftest         вбудована регресія
 *
 * Двічі клікнувши скомпільований Mach-O/ELF-файл, користувач отримує
 * інтерактивний сеанс у терміналі: програма не залежить від поточної
 * теки, змінних середовища чи зовнішніх файлів.
 */

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <termios.h>
#include <unistd.h>

#ifndef SIGWINCH
#define SIGWINCH 28
#endif

#define CHIME_VERSION "Chime 2.0"
#define DEFAULT_PORT 8126
#define DEFAULT_WIDTH 100
#define DEFAULT_HEIGHT 30
#define MIN_WIDTH 20
#define MAX_WIDTH 400
#define MIN_HEIGHT 8
#define MAX_HEIGHT 200
#define MAX_EXPR_DEPTH 256
#define MAX_CALL_DEPTH 400
#define MAX_STRING_REPEAT 10000

/* ------------------------------------------------------------------------- */
/* Пам'ять і динамічні рядки                                                */
/* ------------------------------------------------------------------------- */

static void *xmalloc(size_t size) {
    void *p = malloc(size ? size : 1);
    if (!p) {
        fputs("Chime: недостатньо пам'яті\n", stderr);
        exit(1);
    }
    return p;
}

static void *xrealloc(void *ptr, size_t size) {
    void *p = realloc(ptr, size ? size : 1);
    if (!p) {
        fputs("Chime: недостатньо пам'яті\n", stderr);
        exit(1);
    }
    return p;
}

static char *xstrdup(const char *text) {
    size_t n = text ? strlen(text) : 0;
    char *out = xmalloc(n + 1);
    if (n) memcpy(out, text, n);
    out[n] = '\0';
    return out;
}

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Buf;

static void buf_init(Buf *b) {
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

static void buf_append_n(Buf *b, const char *text, size_t n) {
    if (!n) return;
    buf_reserve(b, n);
    memcpy(b->data + b->len, text, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void buf_puts(Buf *b, const char *text) {
    if (text) buf_append_n(b, text, strlen(text));
}

static void buf_putc(Buf *b, char ch) {
    buf_reserve(b, 1);
    b->data[b->len++] = ch;
    b->data[b->len] = '\0';
}

static void buf_printf(Buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list copy;
    va_copy(copy, ap);
    int need = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (need > 0) {
        buf_reserve(b, (size_t)need);
        vsnprintf(b->data + b->len, (size_t)need + 1, fmt, ap);
        b->len += (size_t)need;
    }
    va_end(ap);
}

static void buf_clear(Buf *b) {
    b->len = 0;
    if (b->data) b->data[0] = '\0';
}

static const char *buf_cstr(Buf *b) {
    buf_reserve(b, 0);
    b->data[b->len] = '\0';
    return b->data;
}

static void buf_free(Buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

/* ------------------------------------------------------------------------- */
/* UTF-8                                                                    */
/* ------------------------------------------------------------------------- */

static int u8_decode(const char *s, size_t n, uint32_t *cp) {
    if (n == 0) {
        *cp = 0;
        return 0;
    }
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

static int u8_encode(uint32_t cp, char out[4]) {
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

static int cp_width(uint32_t cp) {
    if (cp == 0) return 0;
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x20D0 && cp <= 0x20FF) || (cp >= 0xFE20 && cp <= 0xFE2F))
        return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0x303E) ||
        (cp >= 0x3041 && cp <= 0x33FF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
        (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xA000 && cp <= 0xA4CF) ||
        (cp >= 0xA960 && cp <= 0xA97F) || (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE30 && cp <= 0xFE4F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) || (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1F64F) || (cp >= 0x1F900 && cp <= 0x1F9FF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD))
        return 2;
    return 1;
}

static uint32_t cp_lower(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    if (cp >= 0x0410 && cp <= 0x042F) return cp + 32; /* А-Я */
    switch (cp) {
        case 0x0401: return 0x0451; /* Ё */
        case 0x0404: return 0x0454; /* Є */
        case 0x0406: return 0x0456; /* І */
        case 0x0407: return 0x0457; /* Ї */
        case 0x0490: return 0x0491; /* Ґ */
        default: return cp;
    }
}

static int cp_is_space(uint32_t cp) {
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\v' ||
           cp == '\f' || cp == 0x00A0 || cp == 0x2028 || cp == 0x2029 ||
           (cp >= 0x2000 && cp <= 0x200A) || cp == 0x3000;
}

static int cp_is_digit(uint32_t cp) {
    return (cp >= '0' && cp <= '9') || (cp >= 0x0660 && cp <= 0x0669);
}

static int cp_is_letter(uint32_t cp) {
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) return 1;
    if (cp >= 0x00C0 && cp <= 0x02AF) return 1;
    if (cp >= 0x0370 && cp <= 0x052F) return 1;
    if (cp >= 0x0530 && cp <= 0x058F) return 1;
    if (cp >= 0x0590 && cp <= 0x06FF) return 1;
    if (cp >= 0x0900 && cp <= 0x0DFF) return 1;
    if (cp >= 0x0E00 && cp <= 0x0EFF) return 1;
    if (cp >= 0x1000 && cp <= 0x109F) return 1;
    if (cp >= 0x10A0 && cp <= 0x10FF) return 1;
    if (cp >= 0x1200 && cp <= 0x137F) return 1;
    if (cp >= 0x13A0 && cp <= 0x13FF) return 1;
    if (cp >= 0x1400 && cp <= 0x167F) return 1;
    if (cp >= 0x16A0 && cp <= 0x16FF) return 1;
    if (cp >= 0x1E00 && cp <= 0x1FFF) return 1;
    if (cp >= 0x2C00 && cp <= 0x2DFF) return 1;
    if (cp >= 0x2E80 && cp <= 0x2FFF) return 1;
    if (cp >= 0x3100 && cp <= 0x31FF) return 1;
    if (cp >= 0x3040 && cp <= 0x30FF) return 1;
    if (cp >= 0x3400 && cp <= 0x9FFF) return 1;
    if (cp >= 0xA640 && cp <= 0xA69F) return 1;
    if (cp >= 0xAC00 && cp <= 0xD7AF) return 1;
    if (cp >= 0xF900 && cp <= 0xFAFF) return 1;
    if (cp >= 0xFB00 && cp <= 0xFB4F) return 1;
    if (cp >= 0xFB50 && cp <= 0xFDFF) return 1;
    if (cp >= 0xFE70 && cp <= 0xFEFF) return 1;
    if (cp >= 0xFF21 && cp <= 0xFF3A) return 1;
    if (cp >= 0xFF41 && cp <= 0xFF5A) return 1;
    if (cp >= 0xFF66 && cp <= 0xFFDC) return 1;
    return 0;
}

static int cp_is_combining(uint32_t cp) {
    return (cp >= 0x0300 && cp <= 0x036F) ||
           (cp >= 0x1AB0 && cp <= 0x1AFF) ||
           (cp >= 0x1DC0 && cp <= 0x1DFF) ||
           (cp >= 0x20D0 && cp <= 0x20FF) ||
           (cp >= 0xFE20 && cp <= 0xFE2F);
}

static int cp_is_ident_start(uint32_t cp) {
    return cp == '_' || cp_is_letter(cp);
}

static int cp_is_ident_continue(uint32_t cp) {
    return cp_is_letter(cp) || cp_is_digit(cp) || cp == '_' || cp == '#' ||
           cp == '\'' || cp == 0x2019 || cp == 0x02BC || cp_is_combining(cp);
}

static int str_ieq(const char *a, const char *b) {
    size_t na = strlen(a);
    size_t nb = strlen(b);
    size_t i = 0;
    size_t j = 0;
    while (i < na && j < nb) {
        uint32_t ca = 0;
        uint32_t cb = 0;
        int sa = u8_decode(a + i, na - i, &ca);
        int sb = u8_decode(b + j, nb - j, &cb);
        if (cp_lower(ca) != cp_lower(cb)) return 0;
        i += (size_t)sa;
        j += (size_t)sb;
    }
    return i == na && j == nb;
}

static int str_blank(const char *text) {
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

static char *str_trim_copy(const char *text) {
    size_t n = strlen(text);
    size_t start = 0;
    size_t end = n;
    while (start < end) {
        uint32_t cp = 0;
        int step = u8_decode(text + start, end - start, &cp);
        if (!cp_is_space(cp)) break;
        start += (size_t)step;
    }
    while (end > start) {
        size_t prev = end - 1;
        while (prev > start && ((unsigned char)text[prev] & 0xC0) == 0x80) prev--;
        uint32_t cp = 0;
        u8_decode(text + prev, end - prev, &cp);
        if (!cp_is_space(cp)) break;
        end = prev;
    }
    char *copy = xmalloc(end - start + 1);
    memcpy(copy, text + start, end - start);
    copy[end - start] = '\0';
    return copy;
}

/* ------------------------------------------------------------------------- */
/* Арена                                                                    */
/* ------------------------------------------------------------------------- */

typedef struct ArenaChunk {
    struct ArenaChunk *next;
    size_t cap;
    size_t used;
    unsigned char data[];
} ArenaChunk;

typedef struct {
    ArenaChunk *head;
    ArenaChunk *current;
} Arena;

static void arena_init(Arena *a) {
    a->head = NULL;
    a->current = NULL;
}

static void *arena_alloc(Arena *a, size_t size) {
    size = (size + 7u) & ~(size_t)7u;
    ArenaChunk *chunk = a->current;
    if (!chunk || chunk->used + size > chunk->cap) {
        size_t cap = 65536;
        if (size > cap) cap = size;
        chunk = xmalloc(sizeof(ArenaChunk) + cap);
        chunk->next = a->head;
        chunk->cap = cap;
        chunk->used = 0;
        a->head = chunk;
        a->current = chunk;
    }
    void *out = chunk->data + chunk->used;
    chunk->used += size;
    memset(out, 0, size);
    return out;
}

static char *arena_strndup(Arena *a, const char *text, size_t n) {
    char *out = arena_alloc(a, n + 1);
    memcpy(out, text, n);
    out[n] = '\0';
    return out;
}

static char *arena_strdup(Arena *a, const char *text) {
    return arena_strndup(a, text, strlen(text));
}

static void *arena_grow(Arena *a, void *old, size_t old_count, size_t new_count,
                        size_t elem_size) {
    void *out = arena_alloc(a, new_count * elem_size);
    if (old && old_count) memcpy(out, old, old_count * elem_size);
    return out;
}

static void arena_free(Arena *a) {
    ArenaChunk *chunk = a->head;
    while (chunk) {
        ArenaChunk *next = chunk->next;
        free(chunk);
        chunk = next;
    }
    a->head = NULL;
    a->current = NULL;
}

/* ------------------------------------------------------------------------- */
/* Помилки                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct {
    int line;
    char msg[512];
} Err;

static void err_clear(Err *err) {
    if (!err) return;
    err->line = 1;
    err->msg[0] = '\0';
}

static void err_set(Err *err, int line, const char *fmt, ...) {
    if (!err) return;
    err->line = line > 0 ? line : 1;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err->msg, sizeof(err->msg), fmt, ap);
    va_end(ap);
}

static char *num_alloc(Arena *a, double value) {
    char tmp[64];
    if (value == floor(value) && fabs(value) < 1e15) {
        snprintf(tmp, sizeof(tmp), "%lld", (long long)value);
    } else {
        snprintf(tmp, sizeof(tmp), "%.15g", value);
    }
    return arena_strdup(a, tmp);
}

/* ========================================================================= */
/* ЛЕКСЕР                                                                    */
/* ========================================================================= */

typedef enum {
    TK_IDENT,
    TK_NUMBER,
    TK_STRING,
    TK_LBRACE,
    TK_RBRACE,
    TK_LBRACKET,
    TK_RBRACKET,
    TK_LPAREN,
    TK_RPAREN,
    TK_COMMA,
    TK_SEMI,
    TK_EQ,
    TK_EQEQ,
    TK_NE,
    TK_LT,
    TK_LE,
    TK_GT,
    TK_GE,
    TK_AND,
    TK_OR,
    TK_NOT,
    TK_PLUS,
    TK_MINUS,
    TK_STAR,
    TK_SLASH,
    TK_PERCENT,
    TK_EOF
} TokKind;

typedef struct {
    TokKind kind;
    char *text;
    double number;
    int line;
} Token;

static const char *tok_name(TokKind kind) {
    switch (kind) {
        case TK_IDENT: return "ідентифікатор";
        case TK_NUMBER: return "число";
        case TK_STRING: return "рядок";
        case TK_LBRACE: return "`{`";
        case TK_RBRACE: return "`}`";
        case TK_LBRACKET: return "`[`";
        case TK_RBRACKET: return "`]`";
        case TK_LPAREN: return "`(`";
        case TK_RPAREN: return "`)`";
        case TK_COMMA: return "`,`";
        case TK_SEMI: return "`;`";
        case TK_EQ: return "`=`";
        case TK_EQEQ: return "`==`";
        case TK_NE: return "`!=`";
        case TK_LT: return "`<`";
        case TK_LE: return "`<=`";
        case TK_GT: return "`>`";
        case TK_GE: return "`>=`";
        case TK_AND: return "`&&`";
        case TK_OR: return "`||`";
        case TK_NOT: return "`!`";
        case TK_PLUS: return "`+`";
        case TK_MINUS: return "`-`";
        case TK_STAR: return "`*`";
        case TK_SLASH: return "`/`";
        case TK_PERCENT: return "`%`";
        case TK_EOF: return "кінець файлу";
    }
    return "?";
}

static void describe_token(Buf *out, const Token *token) {
    switch (token->kind) {
        case TK_IDENT:
            buf_printf(out, "`%s`", token->text);
            break;
        case TK_NUMBER: {
            double value = token->number;
            if (value == floor(value) && fabs(value) < 1e15) {
                buf_printf(out, "число `%lld`", (long long)value);
            } else {
                char tmp[64];
                snprintf(tmp, sizeof(tmp), "%.15g", value);
                buf_printf(out, "число `%s`", tmp);
            }
            break;
        }
        case TK_STRING:
            buf_printf(out, "рядок `%s`", token->text);
            break;
        default:
            buf_puts(out, tok_name(token->kind));
            break;
    }
}

static int lex_source(const char *src, Arena *arena, Token **out_tokens,
                      size_t *out_count, Err *err) {
    Token *tokens = NULL;
    size_t count = 0;
    size_t cap = 0;
    size_t n = strlen(src);
    size_t i = 0;
    int line = 1;
    if (n >= 3 && (unsigned char)src[0] == 0xEF &&
        (unsigned char)src[1] == 0xBB && (unsigned char)src[2] == 0xBF) {
        i = 3;
    }

#define PUSH_TOKEN(tk, txt, num)                                                \
    do {                                                                        \
        if (count == cap) {                                                     \
            size_t next = cap ? cap * 2 : 64;                                   \
            tokens = arena_grow(arena, tokens, count, next, sizeof(Token));     \
            cap = next;                                                         \
        }                                                                       \
        tokens[count].kind = (tk);                                              \
        tokens[count].text = (txt);                                             \
        tokens[count].number = (num);                                           \
        tokens[count].line = line;                                              \
        count++;                                                                \
    } while (0)

    while (i < n) {
        unsigned char raw = (unsigned char)src[i];
        if (raw == '\n') {
            line++;
            i++;
            continue;
        }
        uint32_t cp = 0;
        int step = u8_decode(src + i, n - i, &cp);
        if (cp_is_space(cp)) {
            i += (size_t)step;
            continue;
        }
        if (cp == '/' && i + 1 < n && src[i + 1] == '/') {
            while (i < n && src[i] != '\n') i++;
            continue;
        }
        if (cp_is_ident_start(cp)) {
            size_t start = i;
            i += (size_t)step;
            while (i < n) {
                uint32_t next = 0;
                int next_step = u8_decode(src + i, n - i, &next);
                if (!cp_is_ident_continue(next)) break;
                i += (size_t)next_step;
            }
            char *text = arena_strndup(arena, src + start, i - start);
            PUSH_TOKEN(TK_IDENT, text, 0.0);
            continue;
        }
        if (cp == '"') {
            int string_line = line;
            i += (size_t)step;
            Buf text;
            buf_init(&text);
            int closed = 0;
            while (i < n) {
                uint32_t inner = 0;
                int inner_step = u8_decode(src + i, n - i, &inner);
                if (inner == '"') {
                    i += (size_t)inner_step;
                    closed = 1;
                    break;
                }
                if (inner == '\\' && i + 1 < n) {
                    char esc = src[i + 1];
                    if (esc == 'n') {
                        buf_putc(&text, '\n');
                    } else if (esc == 't') {
                        buf_putc(&text, '\t');
                    } else if (esc == '"') {
                        buf_putc(&text, '"');
                    } else if (esc == '\\') {
                        buf_putc(&text, '\\');
                    } else {
                        if (esc == '\n') line++;
                        buf_putc(&text, esc);
                    }
                    i += 2;
                    continue;
                }
                if (inner == '\n') line++;
                buf_append_n(&text, src + i, (size_t)inner_step);
                i += (size_t)inner_step;
            }
            if (!closed) {
                buf_free(&text);
                err_set(err, string_line, "незакритий рядок: очікується `\"`");
                return -1;
            }
            buf_cstr(&text);
            char *copy = arena_strdup(arena, text.data);
            buf_free(&text);
            PUSH_TOKEN(TK_STRING, copy, 0.0);
            continue;
        }
        if ((cp >= '0' && cp <= '9') ||
            (cp == '.' && i + 1 < n && src[i + 1] >= '0' && src[i + 1] <= '9')) {
            size_t start = i;
            int seen_dot = 0;
            while (i < n) {
                char d = src[i];
                if (d >= '0' && d <= '9') {
                    i++;
                } else if (d == '.' && !seen_dot) {
                    seen_dot = 1;
                    i++;
                } else {
                    break;
                }
            }
            size_t len = i - start;
            char *tmp = xmalloc(len + 1);
            memcpy(tmp, src + start, len);
            tmp[len] = '\0';
            char *endptr = NULL;
            double value = strtod(tmp, &endptr);
            if (endptr == tmp || *endptr != '\0') {
                err_set(err, line, "некоректне число `%s`", tmp);
                free(tmp);
                return -1;
            }
            free(tmp);
            char *text = arena_strndup(arena, src + start, len);
            PUSH_TOKEN(TK_NUMBER, text, value);
            continue;
        }
        TokKind kind;
        switch (cp) {
            case '{': kind = TK_LBRACE; break;
            case '}': kind = TK_RBRACE; break;
            case '[': kind = TK_LBRACKET; break;
            case ']': kind = TK_RBRACKET; break;
            case '(': kind = TK_LPAREN; break;
            case ')': kind = TK_RPAREN; break;
            case ',': kind = TK_COMMA; break;
            case ';': kind = TK_SEMI; break;
            case '+': kind = TK_PLUS; break;
            case '-': kind = TK_MINUS; break;
            case '*': kind = TK_STAR; break;
            case '/': kind = TK_SLASH; break;
            case '%': kind = TK_PERCENT; break;
            case '=':
                if (i + 1 < n && src[i + 1] == '=') {
                    PUSH_TOKEN(TK_EQEQ, NULL, 0.0);
                    i += 2;
                    continue;
                }
                kind = TK_EQ;
                break;
            case '!':
                if (i + 1 < n && src[i + 1] == '=') {
                    PUSH_TOKEN(TK_NE, NULL, 0.0);
                    i += 2;
                    continue;
                }
                kind = TK_NOT;
                break;
            case '<':
                if (i + 1 < n && src[i + 1] == '=') {
                    PUSH_TOKEN(TK_LE, NULL, 0.0);
                    i += 2;
                    continue;
                }
                kind = TK_LT;
                break;
            case '>':
                if (i + 1 < n && src[i + 1] == '=') {
                    PUSH_TOKEN(TK_GE, NULL, 0.0);
                    i += 2;
                    continue;
                }
                kind = TK_GT;
                break;
            case '&':
                if (i + 1 < n && src[i + 1] == '&') {
                    PUSH_TOKEN(TK_AND, NULL, 0.0);
                    i += 2;
                    continue;
                }
                err_set(err, line,
                        "неочікуваний символ `&` (можливо, ви мали на увазі `&&`)");
                return -1;
            case '|':
                if (i + 1 < n && src[i + 1] == '|') {
                    PUSH_TOKEN(TK_OR, NULL, 0.0);
                    i += 2;
                    continue;
                }
                err_set(err, line,
                        "неочікуваний символ `|` (можливо, ви мали на увазі `||`)");
                return -1;
            default:
                if (raw >= 0x20 && raw < 0x7F) {
                    err_set(err, line, "неочікуваний символ `%c`", (char)raw);
                } else {
                    err_set(err, line, "неочікуваний символ (U+%04X)", (unsigned)cp);
                }
                return -1;
        }
        PUSH_TOKEN(kind, NULL, 0.0);
        i += (size_t)step;
    }
    PUSH_TOKEN(TK_EOF, NULL, 0.0);
#undef PUSH_TOKEN

    *out_tokens = tokens;
    *out_count = count;
    return 0;
}

/* ========================================================================= */
/* СИНТАКСИЧНЕ ДЕРЕВО                                                        */
/* ========================================================================= */

typedef struct Note {
    char *name;
    int midi;
} Note;

typedef enum { NOTE_PLAIN, NOTE_REST, NOTE_CHORD } NoteKind;

typedef struct {
    NoteKind kind;
    Note note;
    Note *chord;
    size_t chord_len;
} NoteItem;

typedef struct Expr Expr;
typedef struct Stmt Stmt;

typedef enum { EX_NUMBER, EX_STRING, EX_VAR, EX_CALL, EX_UNARY, EX_BINARY } ExprKind;

struct Expr {
    ExprKind kind;
    int line;
    double number;
    char *str;
    char *name;
    TokKind op;
    Expr *left;
    Expr *right;
    Expr **args;
    size_t argc;
};

typedef enum { ITEM_NOTES, ITEM_DURATION, ITEM_VELOCITY, ITEM_LET } TrackItemKind;

typedef struct {
    TrackItemKind kind;
    NoteItem *notes;
    size_t notes_len;
    Expr *value;
    char *name;
    int line;
} TrackItem;

typedef struct {
    Stmt **items;
    size_t len;
} Block;

typedef enum {
    ST_TEMPO,
    ST_LET,
    ST_ASSIGN,
    ST_TRACK,
    ST_PLAY,
    ST_IF,
    ST_WHILE,
    ST_FUNC,
    ST_RETURN,
    ST_PRINT,
    ST_BREAK,
    ST_CONTINUE,
    ST_EXPR
} StmtKind;

struct Stmt {
    StmtKind kind;
    int line;
    Expr *value;
    Expr **args;
    size_t argc;
    char *name;
    TrackItem *items;
    size_t items_len;
    Block then_block;
    Block else_block;
    Block body;
    char **params;
    size_t param_len;
};

typedef struct {
    Stmt **items;
    size_t len;
} Program;

/* ========================================================================= */
/* ПАРСЕР                                                                    */
/* ========================================================================= */

typedef struct {
    Token *tokens;
    size_t count;
    size_t pos;
    size_t depth;
    Arena *arena;
    Err *err;
} Parser;

static Token *peek(Parser *p) {
    return &p->tokens[p->pos];
}

static Token *peek_at(Parser *p, size_t offset) {
    size_t index = p->pos + offset;
    if (index >= p->count) index = p->count - 1;
    return &p->tokens[index];
}

static void bump(Parser *p) {
    if (p->pos + 1 < p->count) p->pos++;
}

static int eat(Parser *p, TokKind kind) {
    if (peek(p)->kind == kind) {
        bump(p);
        return 1;
    }
    return 0;
}

static int expect(Parser *p, TokKind kind, const char *what) {
    if (eat(p, kind)) return 0;
    Buf found;
    buf_init(&found);
    describe_token(&found, peek(p));
    err_set(p->err, peek(p)->line, "очікується %s, знайдено %s", what,
            buf_cstr(&found));
    buf_free(&found);
    return -1;
}

static char *take_ident(Parser *p, const char *what) {
    if (peek(p)->kind == TK_IDENT) {
        char *name = peek(p)->text;
        bump(p);
        return name;
    }
    Buf found;
    buf_init(&found);
    describe_token(&found, peek(p));
    err_set(p->err, peek(p)->line, "очікується %s, знайдено %s", what,
            buf_cstr(&found));
    buf_free(&found);
    return NULL;
}

static Expr *new_expr(Parser *p, ExprKind kind, int line) {
    Expr *expr = arena_alloc(p->arena, sizeof(Expr));
    memset(expr, 0, sizeof(*expr));
    expr->kind = kind;
    expr->line = line;
    return expr;
}

static int kw(const char *text, const char *word) {
    return str_ieq(text, word);
}

static int is_track_keyword(const char *text) {
    static const char *words[] = {
        "темпо", "доріжка", "грати", "нехай", "ноти", "тривалість",
        "гучність", "якщо", "інакше", "поки", "функція", "повернути",
        "друк", "перервати", "продовжити"};
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (kw(text, words[i])) return 1;
    }
    return 0;
}

static int is_rest_word(const char *text) {
    return kw(text, "пауза");
}

static int parse_note(Arena *arena, const char *text, int line, Note *out,
                      Err *err) {
    size_t n = strlen(text);
    if (n == 0) {
        err_set(err, line, "порожня назва ноти");
        return -1;
    }
    uint32_t first = 0;
    int first_len = u8_decode(text, n, &first);
    char letter = (first < 128) ? (char)toupper((int)first) : 0;
    if (!(letter >= 'A' && letter <= 'G')) {
        err_set(err, line,
                "неприпустима нота `%s`: очікується літера A-G, необов'язковий # або b та октава 0-8",
                text);
        return -1;
    }
    int semitone = 0;
    switch (letter) {
        case 'C': semitone = 0; break;
        case 'D': semitone = 2; break;
        case 'E': semitone = 4; break;
        case 'F': semitone = 5; break;
        case 'G': semitone = 7; break;
        case 'A': semitone = 9; break;
        default: semitone = 11; break;
    }
    size_t pos = (size_t)first_len;
    int accidental = 0;
    char accidental_char = '\0';
    if (pos < n && text[pos] == '#') {
        accidental = 1;
        accidental_char = '#';
        pos++;
    } else if (pos < n && text[pos] == 'b') {
        accidental = -1;
        accidental_char = 'b';
        pos++;
    }
    if (n - pos != 1 || text[pos] < '0' || text[pos] > '8') {
        err_set(err, line,
                "неприпустима нота `%s`: після назви очікується рівно одна цифра октави 0-8",
                text);
        return -1;
    }
    int octave = text[pos] - '0';
    int midi = (octave + 1) * 12 + semitone + accidental;
    if (midi < 0 || midi > 127) {
        err_set(err, line, "нота `%s` поза діапазоном MIDI 0-127", text);
        return -1;
    }
    Buf name;
    buf_init(&name);
    buf_putc(&name, letter);
    if (accidental_char) buf_putc(&name, accidental_char);
    buf_putc(&name, (char)('0' + octave));
    buf_cstr(&name);
    out->name = arena_strdup(arena, name.data);
    out->midi = midi;
    buf_free(&name);
    return 0;
}

static Expr *parse_expr(Parser *p);

static Expr *parse_primary(Parser *p) {
    int line = peek(p)->line;
    if (peek(p)->kind == TK_NUMBER) {
        double value = peek(p)->number;
        bump(p);
        Expr *expr = new_expr(p, EX_NUMBER, line);
        expr->number = value;
        return expr;
    }
    if (peek(p)->kind == TK_STRING) {
        char *text = peek(p)->text;
        bump(p);
        Expr *expr = new_expr(p, EX_STRING, line);
        expr->str = text;
        return expr;
    }
    if (peek(p)->kind == TK_IDENT) {
        char *name = peek(p)->text;
        bump(p);
        if (peek(p)->kind == TK_LPAREN) {
            bump(p);
            Expr *expr = new_expr(p, EX_CALL, line);
            expr->name = name;
            Expr **args = NULL;
            size_t argc = 0;
            size_t cap = 0;
            if (!eat(p, TK_RPAREN)) {
                for (;;) {
                    Expr *arg = parse_expr(p);
                    if (!arg) return NULL;
                    if (argc == cap) {
                        size_t next = cap ? cap * 2 : 4;
                        args = arena_grow(p->arena, args, argc, next,
                                          sizeof(Expr *));
                        cap = next;
                    }
                    args[argc++] = arg;
                    if (eat(p, TK_COMMA)) continue;
                    if (eat(p, TK_RPAREN)) break;
                    err_set(p->err, peek(p)->line,
                            "очікується `,` або `)` у виклику `%s`", name);
                    return NULL;
                }
            }
            expr->args = args;
            expr->argc = argc;
            return expr;
        }
        Expr *expr = new_expr(p, EX_VAR, line);
        expr->name = name;
        return expr;
    }
    if (peek(p)->kind == TK_LPAREN) {
        bump(p);
        Expr *inner = parse_expr(p);
        if (!inner) return NULL;
        if (expect(p, TK_RPAREN, "`)` для закриття виразу") != 0) return NULL;
        return inner;
    }
    Buf found;
    buf_init(&found);
    describe_token(&found, peek(p));
    err_set(p->err, line, "очікується вираз, знайдено %s", buf_cstr(&found));
    buf_free(&found);
    return NULL;
}

static Expr *parse_unary(Parser *p) {
    if (p->depth >= MAX_EXPR_DEPTH) {
        err_set(p->err, peek(p)->line,
                "вираз вкладено занадто глибоко (межа 256)");
        return NULL;
    }
    p->depth++;
    Expr *result = NULL;
    if (peek(p)->kind == TK_MINUS || peek(p)->kind == TK_NOT) {
        TokKind op = peek(p)->kind;
        int line = peek(p)->line;
        bump(p);
        Expr *inner = parse_unary(p);
        if (inner) {
            result = new_expr(p, EX_UNARY, line);
            result->op = op;
            result->left = inner;
        }
    } else {
        result = parse_primary(p);
    }
    p->depth--;
    return result;
}

static Expr *parse_binary(Parser *p, Expr *(*next)(Parser *),
                          const TokKind *ops, size_t op_count) {
    Expr *left = next(p);
    if (!left) return NULL;
    for (;;) {
        TokKind found = TK_EOF;
        for (size_t i = 0; i < op_count; i++) {
            if (peek(p)->kind == ops[i]) {
                found = ops[i];
                break;
            }
        }
        if (found == TK_EOF) break;
        int line = peek(p)->line;
        bump(p);
        Expr *right = next(p);
        if (!right) return NULL;
        Expr *combined = new_expr(p, EX_BINARY, line);
        combined->op = found;
        combined->left = left;
        combined->right = right;
        left = combined;
    }
    return left;
}

static Expr *parse_mul(Parser *p) {
    static const TokKind ops[] = {TK_STAR, TK_SLASH, TK_PERCENT};
    return parse_binary(p, parse_unary, ops, 3);
}

static Expr *parse_add(Parser *p) {
    static const TokKind ops[] = {TK_PLUS, TK_MINUS};
    return parse_binary(p, parse_mul, ops, 2);
}

static Expr *parse_cmp(Parser *p) {
    static const TokKind ops[] = {TK_LT, TK_LE, TK_GT, TK_GE};
    return parse_binary(p, parse_add, ops, 4);
}

static Expr *parse_eq(Parser *p) {
    static const TokKind ops[] = {TK_EQEQ, TK_NE};
    return parse_binary(p, parse_cmp, ops, 2);
}

static Expr *parse_and(Parser *p) {
    static const TokKind ops[] = {TK_AND};
    return parse_binary(p, parse_eq, ops, 1);
}

static Expr *parse_or(Parser *p) {
    static const TokKind ops[] = {TK_OR};
    return parse_binary(p, parse_and, ops, 1);
}

static Expr *parse_expr(Parser *p) {
    return parse_or(p);
}

static int parse_note_list(Parser *p, NoteItem **out_items, size_t *out_len) {
    NoteItem *items = NULL;
    size_t len = 0;
    size_t cap = 0;
    int last_line = peek(p)->line;

#define PUSH_NOTE(item)                                                         \
    do {                                                                        \
        if (len == cap) {                                                       \
            size_t next = cap ? cap * 2 : 8;                                    \
            items = arena_grow(p->arena, items, len, next, sizeof(NoteItem));   \
            cap = next;                                                         \
        }                                                                       \
        items[len++] = (item);                                                  \
        last_line = peek(p)->line;                                              \
    } while (0)

    for (;;) {
        Token *token = peek(p);
        if (token->kind == TK_IDENT) {
            if (is_track_keyword(token->text)) break;
            char *text = token->text;
            int note_line = token->line;
            bump(p);
            NoteItem item;
            memset(&item, 0, sizeof(item));
            if (is_rest_word(text)) {
                item.kind = NOTE_REST;
                PUSH_NOTE(item);
            } else {
                if (parse_note(p->arena, text, note_line, &item.note, p->err) != 0)
                    return -1;
                item.kind = NOTE_PLAIN;
                PUSH_NOTE(item);
            }
            continue;
        }
        if (token->kind == TK_LBRACKET) {
            int chord_line = token->line;
            bump(p);
            Note *chord = NULL;
            size_t chord_len = 0;
            size_t chord_cap = 0;
            for (;;) {
                if (eat(p, TK_RBRACKET)) break;
                if (eat(p, TK_COMMA)) continue;
                Token *inner = peek(p);
                if (inner->kind == TK_IDENT) {
                    char *text = inner->text;
                    int note_line = inner->line;
                    bump(p);
                    if (is_rest_word(text)) {
                        err_set(p->err, note_line,
                                "пауза (`пауза`) не може бути всередині акорду");
                        return -1;
                    }
                    Note note;
                    if (parse_note(p->arena, text, note_line, &note, p->err) != 0)
                        return -1;
                    if (chord_len == chord_cap) {
                        size_t next = chord_cap ? chord_cap * 2 : 4;
                        chord = arena_grow(p->arena, chord, chord_len, next,
                                           sizeof(Note));
                        chord_cap = next;
                    }
                    chord[chord_len++] = note;
                    continue;
                }
                if (inner->kind == TK_EOF) {
                    err_set(p->err, chord_line,
                            "незакритий акорд: очікується `]`");
                    return -1;
                }
                Buf found;
                buf_init(&found);
                describe_token(&found, inner);
                err_set(p->err, inner->line,
                        "очікується нота всередині акорду, знайдено %s",
                        buf_cstr(&found));
                buf_free(&found);
                return -1;
            }
            if (chord_len == 0) {
                err_set(p->err, chord_line,
                        "акорд має містити щонайменше одну ноту");
                return -1;
            }
            NoteItem item;
            memset(&item, 0, sizeof(item));
            item.kind = NOTE_CHORD;
            item.chord = chord;
            item.chord_len = chord_len;
            PUSH_NOTE(item);
            continue;
        }
        if (token->kind == TK_COMMA) {
            bump(p);
            continue;
        }
        break;
    }
#undef PUSH_NOTE

    if (len == 0) {
        err_set(p->err, last_line,
                "`ноти` потребує щонайменше однієї ноти (наприклад, `ноти C4 E4 G4`)");
        return -1;
    }
    *out_items = items;
    *out_len = len;
    return 0;
}

static int parse_track_body(Parser *p, TrackItem **out_items, size_t *out_len) {
    TrackItem *items = NULL;
    size_t len = 0;
    size_t cap = 0;

#define PUSH_ITEM(value)                                                        \
    do {                                                                        \
        if (len == cap) {                                                       \
            size_t next = cap ? cap * 2 : 8;                                    \
            items = arena_grow(p->arena, items, len, next, sizeof(TrackItem));  \
            cap = next;                                                         \
        }                                                                       \
        items[len++] = (value);                                                 \
    } while (0)

    for (;;) {
        while (eat(p, TK_SEMI)) {
        }
        if (eat(p, TK_RBRACE)) break;
        if (peek(p)->kind == TK_EOF) {
            err_set(p->err, peek(p)->line,
                    "незакритий блок доріжки: очікується `}`");
            return -1;
        }
        int line = peek(p)->line;
        char *name = take_ident(
            p, "команду доріжки (`ноти`, `тривалість`, `гучність`, `нехай`)");
        if (!name) return -1;
        TrackItem item;
        memset(&item, 0, sizeof(item));
        item.line = line;
        if (kw(name, "ноти")) {
            item.kind = ITEM_NOTES;
            if (parse_note_list(p, &item.notes, &item.notes_len) != 0) return -1;
        } else if (kw(name, "тривалість")) {
            item.kind = ITEM_DURATION;
            item.value = parse_expr(p);
            if (!item.value) return -1;
        } else if (kw(name, "гучність")) {
            item.kind = ITEM_VELOCITY;
            item.value = parse_expr(p);
            if (!item.value) return -1;
        } else if (kw(name, "нехай")) {
            item.kind = ITEM_LET;
            item.name = take_ident(p, "назву змінної після `нехай`");
            if (!item.name) return -1;
            if (expect(p, TK_EQ, "`=` після назви змінної") != 0) return -1;
            item.value = parse_expr(p);
            if (!item.value) return -1;
        } else {
            err_set(p->err, line,
                    "невідома команда доріжки `%s` (очікується одна з: ноти, тривалість, гучність, нехай)",
                    name);
            return -1;
        }
        PUSH_ITEM(item);
    }
#undef PUSH_ITEM

    *out_items = items;
    *out_len = len;
    return 0;
}

static int parse_block(Parser *p, Block *out);

static int parse_statement(Parser *p, Stmt *stmt) {
    int line = peek(p)->line;
    memset(stmt, 0, sizeof(*stmt));
    stmt->line = line;
    if (peek(p)->kind == TK_LBRACE) {
        err_set(p->err, line, "зайвий блок `{` без команди");
        return -1;
    }
    if (peek(p)->kind != TK_IDENT) {
        Buf found;
        buf_init(&found);
        describe_token(&found, peek(p));
        err_set(p->err, line, "очікується команда, знайдено %s", buf_cstr(&found));
        buf_free(&found);
        return -1;
    }
    char *name = peek(p)->text;
    if (kw(name, "темпо")) {
        bump(p);
        stmt->kind = ST_TEMPO;
        stmt->value = parse_expr(p);
        return stmt->value ? 0 : -1;
    }
    if (kw(name, "нехай")) {
        bump(p);
        stmt->kind = ST_LET;
        stmt->name = take_ident(p, "назву змінної після `нехай`");
        if (!stmt->name) return -1;
        if (expect(p, TK_EQ, "`=` після назви змінної") != 0) return -1;
        stmt->value = parse_expr(p);
        return stmt->value ? 0 : -1;
    }
    if (kw(name, "якщо")) {
        bump(p);
        stmt->kind = ST_IF;
        stmt->value = parse_expr(p);
        if (!stmt->value) return -1;
        if (parse_block(p, &stmt->then_block) != 0) return -1;
        if (peek(p)->kind == TK_IDENT && kw(peek(p)->text, "інакше")) {
            bump(p);
            if (peek(p)->kind == TK_IDENT && kw(peek(p)->text, "якщо")) {
                Stmt *nested = arena_alloc(p->arena, sizeof(Stmt));
                if (parse_statement(p, nested) != 0) return -1;
                stmt->else_block.items =
                    arena_alloc(p->arena, sizeof(Stmt *));
                stmt->else_block.items[0] = nested;
                stmt->else_block.len = 1;
            } else if (parse_block(p, &stmt->else_block) != 0) {
                return -1;
            }
        }
        return 0;
    }
    if (kw(name, "поки")) {
        bump(p);
        stmt->kind = ST_WHILE;
        stmt->value = parse_expr(p);
        if (!stmt->value) return -1;
        return parse_block(p, &stmt->body);
    }
    if (kw(name, "функція")) {
        bump(p);
        stmt->kind = ST_FUNC;
        stmt->name = take_ident(p, "назву функції після `функція`");
        if (!stmt->name) return -1;
        if (expect(p, TK_LPAREN, "`(` після назви функції") != 0) return -1;
        char **params = NULL;
        size_t param_len = 0;
        size_t cap = 0;
        if (!eat(p, TK_RPAREN)) {
            for (;;) {
                char *param = take_ident(p, "назву параметра");
                if (!param) return -1;
                if (param_len == cap) {
                    size_t next = cap ? cap * 2 : 4;
                    params = arena_grow(p->arena, params, param_len, next,
                                        sizeof(char *));
                    cap = next;
                }
                params[param_len++] = param;
                if (eat(p, TK_COMMA)) continue;
                if (eat(p, TK_RPAREN)) break;
                err_set(p->err, peek(p)->line,
                        "очікується `,` або `)` у списку параметрів");
                return -1;
            }
        }
        stmt->params = params;
        stmt->param_len = param_len;
        return parse_block(p, &stmt->body);
    }
    if (kw(name, "повернути")) {
        bump(p);
        stmt->kind = ST_RETURN;
        TokKind next = peek(p)->kind;
        if (next != TK_RBRACE && next != TK_SEMI && next != TK_EOF) {
            stmt->value = parse_expr(p);
            if (!stmt->value) return -1;
        }
        return 0;
    }
    if (kw(name, "друк")) {
        bump(p);
        stmt->kind = ST_PRINT;
        Expr **args = NULL;
        size_t argc = 0;
        size_t cap = 0;
        for (;;) {
            Expr *arg = parse_expr(p);
            if (!arg) return -1;
            if (argc == cap) {
                size_t next = cap ? cap * 2 : 4;
                args = arena_grow(p->arena, args, argc, next, sizeof(Expr *));
                cap = next;
            }
            args[argc++] = arg;
            if (!eat(p, TK_COMMA)) break;
        }
        stmt->args = args;
        stmt->argc = argc;
        return 0;
    }
    if (kw(name, "перервати")) {
        bump(p);
        stmt->kind = ST_BREAK;
        return 0;
    }
    if (kw(name, "продовжити")) {
        bump(p);
        stmt->kind = ST_CONTINUE;
        return 0;
    }
    if (kw(name, "доріжка")) {
        bump(p);
        stmt->kind = ST_TRACK;
        stmt->name = take_ident(p, "назву доріжки після `доріжка`");
        if (!stmt->name) return -1;
        if (expect(p, TK_LBRACE, "`{` після назви доріжки") != 0) return -1;
        return parse_track_body(p, &stmt->items, &stmt->items_len);
    }
    if (kw(name, "грати")) {
        bump(p);
        stmt->kind = ST_PLAY;
        return 0;
    }
    if (kw(name, "інакше")) {
        err_set(p->err, line, "`інакше` без попереднього `якщо`");
        return -1;
    }
    if (peek_at(p, 1)->kind == TK_LPAREN) {
        stmt->kind = ST_EXPR;
        stmt->value = parse_expr(p);
        return stmt->value ? 0 : -1;
    }
    if (peek_at(p, 1)->kind == TK_EQ) {
        bump(p);
        stmt->kind = ST_ASSIGN;
        stmt->name = name;
        bump(p);
        stmt->value = parse_expr(p);
        return stmt->value ? 0 : -1;
    }
    err_set(p->err, line,
            "невідома команда `%s` (очікується темпо, нехай, якщо, поки, "
            "функція, повернути, друк, доріжка, грати або присвоєння)",
            name);
    return -1;
}

static int parse_block(Parser *p, Block *out) {
    if (expect(p, TK_LBRACE, "`{` на початку блоку") != 0) return -1;
    Stmt **items = NULL;
    size_t len = 0;
    size_t cap = 0;
    for (;;) {
        while (eat(p, TK_SEMI)) {
        }
        if (eat(p, TK_RBRACE)) break;
        if (peek(p)->kind == TK_EOF) {
            err_set(p->err, peek(p)->line, "незакритий блок: очікується `}`");
            return -1;
        }
        Stmt *stmt = arena_alloc(p->arena, sizeof(Stmt));
        if (parse_statement(p, stmt) != 0) return -1;
        if (len == cap) {
            size_t next = cap ? cap * 2 : 8;
            items = arena_grow(p->arena, items, len, next, sizeof(Stmt *));
            cap = next;
        }
        items[len++] = stmt;
    }
    out->items = items;
    out->len = len;
    return 0;
}

static int parse_program_source(const char *src, Arena *arena, Program *program,
                                Err *err) {
    Token *tokens = NULL;
    size_t count = 0;
    if (lex_source(src, arena, &tokens, &count, err) != 0) return -1;
    Parser p;
    memset(&p, 0, sizeof(p));
    p.tokens = tokens;
    p.count = count;
    p.arena = arena;
    p.err = err;
    Stmt **items = NULL;
    size_t len = 0;
    size_t cap = 0;
    for (;;) {
        while (eat(&p, TK_SEMI)) {
        }
        if (peek(&p)->kind == TK_EOF) break;
        Stmt *stmt = arena_alloc(arena, sizeof(Stmt));
        if (parse_statement(&p, stmt) != 0) return -1;
        if (len == cap) {
            size_t next = cap ? cap * 2 : 8;
            items = arena_grow(arena, items, len, next, sizeof(Stmt *));
            cap = next;
        }
        items[len++] = stmt;
    }
    program->items = items;
    program->len = len;
    return 0;
}

/* ========================================================================= */
/* ЗНАЧЕННЯ ТА СЕРЕДОВИЩЕ                                                    */
/* ========================================================================= */

typedef enum { V_NUM, V_STR, V_BOOL } ValueKind;

typedef struct {
    ValueKind kind;
    double num;
    const char *str;
} Value;

static Value v_num(double value) {
    Value v;
    v.kind = V_NUM;
    v.num = value;
    v.str = NULL;
    return v;
}

static Value v_bool(int truth) {
    Value v;
    v.kind = V_BOOL;
    v.num = truth ? 1.0 : 0.0;
    v.str = NULL;
    return v;
}

static Value v_str(const char *text) {
    Value v;
    v.kind = V_STR;
    v.num = 0.0;
    v.str = text ? text : "";
    return v;
}

static int value_truthy(Value v) {
    if (v.kind == V_STR) return v.str && v.str[0] != '\0';
    return v.num != 0.0;
}

typedef struct {
    const char *name;
    Value value;
} EnvEntry;

typedef struct Env Env;

struct Env {
    Env *parent;
    EnvEntry *items;
    size_t len;
    size_t cap;
};

static void env_init(Env *env, Env *parent) {
    env->parent = parent;
    env->items = NULL;
    env->len = 0;
    env->cap = 0;
}

static void env_free(Env *env) {
    free(env->items);
    env->items = NULL;
    env->len = 0;
    env->cap = 0;
}

static void env_define(Env *env, const char *name, Value value) {
    for (size_t i = 0; i < env->len; i++) {
        if (strcmp(env->items[i].name, name) == 0) {
            env->items[i].value = value;
            return;
        }
    }
    if (env->len == env->cap) {
        size_t next = env->cap ? env->cap * 2 : 16;
        env->items = xrealloc(env->items, next * sizeof(EnvEntry));
        env->cap = next;
    }
    env->items[env->len].name = name;
    env->items[env->len].value = value;
    env->len++;
}

static int env_get(Env *env, const char *name, Value *out) {
    for (Env *frame = env; frame; frame = frame->parent) {
        for (size_t i = 0; i < frame->len; i++) {
            if (strcmp(frame->items[i].name, name) == 0) {
                *out = frame->items[i].value;
                return 1;
            }
        }
    }
    return 0;
}

static int env_assign(Env *env, const char *name, Value value) {
    for (Env *frame = env; frame; frame = frame->parent) {
        for (size_t i = 0; i < frame->len; i++) {
            if (strcmp(frame->items[i].name, name) == 0) {
                frame->items[i].value = value;
                return 1;
            }
        }
    }
    env_define(env, name, value);
    return 0;
}

/* ========================================================================= */
/* ПАРТИТУРА                                                                 */
/* ========================================================================= */

typedef struct {
    char *track;
    size_t track_index;
    long long start_ms;
    long long duration_ms;
    char *note;
    int midi;
    int velocity;
    size_t seq;
} Event;

typedef struct {
    char *name;
    int velocity;
    size_t note_count;
    size_t color;
} TrackInfo;

typedef struct {
    double tempo;
    double beat_ms;
    long long total_ms;
    Event *events;
    size_t event_len;
    TrackInfo *tracks;
    size_t track_len;
} Score;

static void score_init(Score *score) {
    memset(score, 0, sizeof(*score));
}

static void score_free(Score *score) {
    for (size_t i = 0; i < score->event_len; i++) {
        free(score->events[i].track);
        free(score->events[i].note);
    }
    free(score->events);
    for (size_t i = 0; i < score->track_len; i++) free(score->tracks[i].name);
    free(score->tracks);
    memset(score, 0, sizeof(*score));
}

/* ========================================================================= */
/* ОБЧИСЛЮВАЧ                                                                */
/* ========================================================================= */

typedef struct Runtime Runtime;

typedef enum { XS_OK, XS_RETURN, XS_BREAK, XS_CONTINUE } ExecKind;

static int exec_block(Runtime *rt, Stmt **items, size_t len, ExecKind *how);
static int exec_stmt(Runtime *rt, Stmt *stmt, ExecKind *how);

typedef int (*BuiltinFn)(Runtime *rt, int argc, Value *argv, Value *out,
                         Err *err);

typedef struct {
    const char *name;
    int min_args;
    int max_args;
    BuiltinFn fn;
} Builtin;

typedef struct {
    const char *name;
    char **params;
    size_t param_len;
    Block body;
    int line;
} Func;

typedef struct {
    char *name;
    NoteItem *notes;
    size_t notes_len;
    size_t notes_cap;
    double duration_beats;
    int velocity;
} TrackBuild;

struct Runtime {
    Arena *arena;
    Err *err;
    Buf *out;
    Env *global;
    Env *env;
    Func *funcs;
    size_t func_len;
    size_t func_cap;
    Builtin *builtins;
    size_t builtin_len;
    size_t builtin_cap;
    int depth;
    int loop_depth;
    int func_depth;
    double tempo;
    TrackBuild *tracks;
    size_t track_len;
    size_t track_cap;
    int has_play;
    int returned;
    Value ret;
    size_t sequence;
    Score score;
    int has_score;
};

static const char *value_text(Runtime *rt, Value v) {
    if (v.kind == V_STR) return v.str ? v.str : "";
    if (v.kind == V_BOOL) return v.num != 0.0 ? "так" : "ні";
    return num_alloc(rt->arena, v.num);
}

static void runtime_init(Runtime *rt, Arena *arena, Env *global, Err *err,
                         Buf *out) {
    memset(rt, 0, sizeof(*rt));
    rt->arena = arena;
    rt->global = global;
    rt->env = global;
    rt->err = err;
    rt->out = out;
    rt->tempo = 120.0;
    score_init(&rt->score);
}

static void runtime_free(Runtime *rt) {
    for (size_t i = 0; i < rt->func_len; i++) free(rt->funcs[i].params);
    free(rt->funcs);
    free(rt->builtins);
    for (size_t i = 0; i < rt->track_len; i++) free(rt->tracks[i].notes);
    free(rt->tracks);
    if (rt->has_score) score_free(&rt->score);
    rt->funcs = NULL;
    rt->func_len = 0;
    rt->func_cap = 0;
    rt->builtins = NULL;
    rt->builtin_len = 0;
    rt->builtin_cap = 0;
    rt->tracks = NULL;
    rt->track_len = 0;
    rt->track_cap = 0;
    rt->has_score = 0;
}

static Func *runtime_find_func(Runtime *rt, const char *name) {
    for (size_t i = rt->func_len; i > 0; i--) {
        if (strcmp(rt->funcs[i - 1].name, name) == 0) return &rt->funcs[i - 1];
    }
    return NULL;
}

static void runtime_add_func(Runtime *rt, Func fn) {
    if (rt->func_len == rt->func_cap) {
        size_t next = rt->func_cap ? rt->func_cap * 2 : 16;
        rt->funcs = xrealloc(rt->funcs, next * sizeof(Func));
        rt->func_cap = next;
    }
    rt->funcs[rt->func_len++] = fn;
}

static void runtime_add_builtin(Runtime *rt, const char *name, int min_args,
                                int max_args, BuiltinFn fn) {
    if (rt->builtin_len == rt->builtin_cap) {
        size_t next = rt->builtin_cap ? rt->builtin_cap * 2 : 16;
        rt->builtins = xrealloc(rt->builtins, next * sizeof(Builtin));
        rt->builtin_cap = next;
    }
    Builtin *b = &rt->builtins[rt->builtin_len++];
    b->name = name;
    b->min_args = min_args;
    b->max_args = max_args;
    b->fn = fn;
}

static const Builtin *runtime_find_builtin(Runtime *rt, const char *name) {
    for (size_t i = 0; i < rt->builtin_len; i++) {
        if (strcmp(rt->builtins[i].name, name) == 0) return &rt->builtins[i];
    }
    return NULL;
}

static int eval_expr(Runtime *rt, Expr *expr, Value *out);

static int call_named(Runtime *rt, const char *name, Value *argv, int argc,
                      Value *out, int line) {
    Func *fn = runtime_find_func(rt, name);
    if (fn) {
        if ((size_t)argc != fn->param_len) {
            err_set(rt->err, line,
                    "функція `%s` очікує %zu аргумент(ів), отримано %d", name,
                    fn->param_len, argc);
            return -1;
        }
        if (rt->depth >= MAX_CALL_DEPTH) {
            err_set(rt->err, line, "занадто глибока рекурсія (межа %d)",
                    MAX_CALL_DEPTH);
            return -1;
        }
        Env frame;
        env_init(&frame, rt->global);
        for (size_t i = 0; i < fn->param_len; i++) {
            env_define(&frame, fn->params[i], argv[i]);
        }
        Env *saved = rt->env;
        int saved_returned = rt->returned;
        Value saved_ret = rt->ret;
        int saved_loop = rt->loop_depth;
        rt->env = &frame;
        rt->returned = 0;
        rt->depth++;
        rt->func_depth++;
        rt->loop_depth = 0;
        ExecKind how;
        int ok = exec_block(rt, fn->body.items, fn->body.len, &how);
        rt->depth--;
        rt->func_depth--;
        rt->loop_depth = saved_loop;
        Value result = rt->returned ? rt->ret : v_bool(1);
        rt->returned = saved_returned;
        rt->ret = saved_ret;
        rt->env = saved;
        env_free(&frame);
        if (ok != 0) return -1;
        *out = result;
        return 0;
    }
    const Builtin *bi = runtime_find_builtin(rt, name);
    if (bi) {
        if (argc < bi->min_args || argc > bi->max_args) {
            err_set(rt->err, line,
                    "примітив `%s` очікує %d..%d аргумент(ів)", name,
                    bi->min_args, bi->max_args);
            return -1;
        }
        return bi->fn(rt, argc, argv, out, rt->err);
    }
    err_set(rt->err, line, "невідома функція `%s`", name);
    return -1;
}

static int values_equal(Value a, Value b) {
    if (a.kind != b.kind) return 0;
    if (a.kind == V_STR) return strcmp(a.str ? a.str : "", b.str ? b.str : "") == 0;
    return a.num == b.num;
}

static int eval_binary(Runtime *rt, Expr *expr, Value *out) {
    Value a;
    Value b;
    if (eval_expr(rt, expr->left, &a) != 0) return -1;
    if (expr->op == TK_AND) {
        if (!value_truthy(a)) {
            *out = v_bool(0);
            return 0;
        }
        if (eval_expr(rt, expr->right, &b) != 0) return -1;
        *out = v_bool(value_truthy(b));
        return 0;
    }
    if (expr->op == TK_OR) {
        if (value_truthy(a)) {
            *out = v_bool(1);
            return 0;
        }
        if (eval_expr(rt, expr->right, &b) != 0) return -1;
        *out = v_bool(value_truthy(b));
        return 0;
    }
    if (eval_expr(rt, expr->right, &b) != 0) return -1;
    switch (expr->op) {
        case TK_PLUS:
            if (a.kind == V_STR || b.kind == V_STR) {
                Buf text;
                buf_init(&text);
                buf_puts(&text, value_text(rt, a));
                buf_puts(&text, value_text(rt, b));
                buf_cstr(&text);
                const char *joined = arena_strdup(rt->arena, text.data);
                buf_free(&text);
                *out = v_str(joined);
                return 0;
            }
            break;
        case TK_MINUS:
        case TK_STAR:
        case TK_SLASH:
        case TK_PERCENT:
            break;
        case TK_EQEQ:
            *out = v_bool(values_equal(a, b));
            return 0;
        case TK_NE:
            *out = v_bool(!values_equal(a, b));
            return 0;
        case TK_LT:
        case TK_LE:
        case TK_GT:
        case TK_GE: {
            int cmp = 0;
            if (a.kind == V_STR && b.kind == V_STR) {
                cmp = strcmp(a.str, b.str);
            } else if (a.kind == V_NUM && b.kind == V_NUM) {
                cmp = a.num < b.num ? -1 : (a.num > b.num ? 1 : 0);
            } else {
                err_set(rt->err, expr->line,
                        "порівняння потребує двох чисел або двох рядків");
                return -1;
            }
            int truth = 0;
            if (expr->op == TK_LT) truth = cmp < 0;
            if (expr->op == TK_LE) truth = cmp <= 0;
            if (expr->op == TK_GT) truth = cmp > 0;
            if (expr->op == TK_GE) truth = cmp >= 0;
            *out = v_bool(truth);
            return 0;
        }
        default:
            err_set(rt->err, expr->line, "невідомий оператор");
            return -1;
    }
    if (a.kind != V_NUM || b.kind != V_NUM) {
        err_set(rt->err, expr->line,
                "арифметика потребує чисел, отримано `%s` і `%s`",
                value_text(rt, a), value_text(rt, b));
        return -1;
    }
    double value = 0.0;
    if (expr->op == TK_PLUS) value = a.num + b.num;
    if (expr->op == TK_MINUS) value = a.num - b.num;
    if (expr->op == TK_STAR) value = a.num * b.num;
    if (expr->op == TK_SLASH) {
        if (b.num == 0.0) {
            err_set(rt->err, expr->line, "ділення на нуль");
            return -1;
        }
        value = a.num / b.num;
    }
    if (expr->op == TK_PERCENT) {
        if (b.num == 0.0) {
            err_set(rt->err, expr->line, "остача від ділення на нуль");
            return -1;
        }
        value = fmod(a.num, b.num);
    }
    if (!isfinite(value)) {
        err_set(rt->err, expr->line,
                "числовий вираз не є скінченним числом");
        return -1;
    }
    *out = v_num(value);
    return 0;
}

static int eval_expr(Runtime *rt, Expr *expr, Value *out) {
    switch (expr->kind) {
        case EX_NUMBER:
            *out = v_num(expr->number);
            return 0;
        case EX_STRING:
            *out = v_str(expr->str);
            return 0;
        case EX_VAR:
            if (!env_get(rt->env, expr->name, out)) {
                err_set(rt->err, expr->line, "невизначена змінна `%s`",
                        expr->name);
                return -1;
            }
            return 0;
        case EX_UNARY: {
            Value inner;
            if (eval_expr(rt, expr->left, &inner) != 0) return -1;
            if (expr->op == TK_NOT) {
                *out = v_bool(!value_truthy(inner));
                return 0;
            }
            if (inner.kind != V_NUM) {
                err_set(rt->err, expr->line, "унарний мінус потребує числа");
                return -1;
            }
            *out = v_num(-inner.num);
            return 0;
        }
        case EX_BINARY:
            return eval_binary(rt, expr, out);
        case EX_CALL: {
            Value *argv = NULL;
            int argc = (int)expr->argc;
            if (argc > 0) {
                argv = xmalloc((size_t)argc * sizeof(Value));
                for (int i = 0; i < argc; i++) {
                    if (eval_expr(rt, expr->args[i], &argv[i]) != 0) {
                        free(argv);
                        return -1;
                    }
                }
            }
            int ok = call_named(rt, expr->name, argv, argc, out, expr->line);
            free(argv);
            return ok;
        }
    }
    return -1;
}

/* ========================================================================= */
/* СКЛАДАЧ ПАРТИТУР                                                          */
/* ========================================================================= */

static long long ms_of(double value) {
    double rounded = round(value);
    if (!isfinite(rounded)) return LLONG_MAX;
    if (rounded > (double)LLONG_MAX) return LLONG_MAX;
    if (rounded < (double)LLONG_MIN) return LLONG_MIN;
    return (long long)rounded;
}

static int event_compare(const void *a, const void *b) {
    const Event *left = (const Event *)a;
    const Event *right = (const Event *)b;
    if (left->start_ms < right->start_ms) return -1;
    if (left->start_ms > right->start_ms) return 1;
    if (left->track_index < right->track_index) return -1;
    if (left->track_index > right->track_index) return 1;
    if (left->seq < right->seq) return -1;
    if (left->seq > right->seq) return 1;
    return 0;
}

static void track_push_note(TrackBuild *track, NoteItem item) {
    if (track->notes_len == track->notes_cap) {
        size_t next = track->notes_cap ? track->notes_cap * 2 : 16;
        track->notes = xrealloc(track->notes, next * sizeof(NoteItem));
        track->notes_cap = next;
    }
    track->notes[track->notes_len++] = item;
}

static int require_number(Runtime *rt, Value value, int line, const char *what,
                          double *out) {
    if (value.kind != V_NUM || !isfinite(value.num)) {
        err_set(rt->err, line, "%s має бути числом", what);
        return -1;
    }
    *out = value.num;
    return 0;
}

static int exec_track(Runtime *rt, Stmt *stmt) {
    for (size_t i = 0; i < rt->track_len; i++) {
        if (strcmp(rt->tracks[i].name, stmt->name) == 0) {
            err_set(rt->err, stmt->line,
                    "дубльована доріжка `%s`; назви доріжок мають бути унікальними",
                    stmt->name);
            return -1;
        }
    }
    Env local;
    env_init(&local, rt->env);
    Env *saved = rt->env;
    rt->env = &local;
    TrackBuild build;
    memset(&build, 0, sizeof(build));
    build.name = stmt->name;
    build.duration_beats = 0.25;
    build.velocity = 100;
    int failed = 0;
    for (size_t i = 0; i < stmt->items_len && !failed; i++) {
        TrackItem *item = &stmt->items[i];
        if (item->kind == ITEM_NOTES) {
            for (size_t k = 0; k < item->notes_len; k++) {
                track_push_note(&build, item->notes[k]);
            }
            continue;
        }
        Value value;
        if (eval_expr(rt, item->value, &value) != 0) {
            failed = 1;
            break;
        }
        if (item->kind == ITEM_DURATION) {
            double beats = 0.0;
            if (require_number(rt, value, item->line, "тривалість", &beats) != 0) {
                failed = 1;
                break;
            }
            if (!(beats > 0.0) || beats > 256.0) {
                err_set(rt->err, item->line,
                        "тривалість має бути додатним дробом цілої ноти (не більше 256)");
                failed = 1;
                break;
            }
            build.duration_beats = beats;
        } else if (item->kind == ITEM_VELOCITY) {
            double velocity = 0.0;
            if (require_number(rt, value, item->line, "гучність", &velocity) != 0) {
                failed = 1;
                break;
            }
            if (velocity != floor(velocity) || velocity < 1.0 ||
                velocity > 127.0) {
                err_set(rt->err, item->line,
                        "гучність має бути цілим числом від 1 до 127");
                failed = 1;
                break;
            }
            build.velocity = (int)velocity;
        } else if (item->kind == ITEM_LET) {
            env_define(&local, item->name, value);
        }
    }
    rt->env = saved;
    env_free(&local);
    if (failed) {
        free(build.notes);
        return -1;
    }
    if (rt->track_len == rt->track_cap) {
        size_t next = rt->track_cap ? rt->track_cap * 2 : 8;
        rt->tracks = xrealloc(rt->tracks, next * sizeof(TrackBuild));
        rt->track_cap = next;
    }
    rt->tracks[rt->track_len++] = build;
    return 0;
}

static int finish_score(Runtime *rt, int line) {
    if (rt->track_len == 0) {
        err_set(rt->err, line, "`грати` потребує щонайменше однієї `доріжка`");
        return -1;
    }
    double beat_ms = 60000.0 / rt->tempo;
    Event *events = NULL;
    size_t event_len = 0;
    size_t event_cap = 0;
    long long total_ms = 0;
    for (size_t t = 0; t < rt->track_len; t++) {
        TrackBuild *track = &rt->tracks[t];
        double position_beats = 0.0;
        double step_beats = track->duration_beats * 4.0;
        long long duration_ms = ms_of(step_beats * beat_ms);
        if (duration_ms < 1) duration_ms = 1;
        for (size_t i = 0; i < track->notes_len; i++) {
            NoteItem *item = &track->notes[i];
            if (item->kind == NOTE_REST) {
                position_beats += step_beats;
            } else if (item->kind == NOTE_PLAIN) {
                long long start_ms = ms_of(position_beats * beat_ms);
                if (event_len == event_cap) {
                    size_t next = event_cap ? event_cap * 2 : 32;
                    events = xrealloc(events, next * sizeof(Event));
                    event_cap = next;
                }
                Event *event = &events[event_len++];
                event->track = xstrdup(track->name);
                event->track_index = t;
                event->start_ms = start_ms;
                event->duration_ms = duration_ms;
                event->note = xstrdup(item->note.name);
                event->midi = item->note.midi;
                event->velocity = track->velocity;
                event->seq = rt->sequence++;
                position_beats += step_beats;
            } else if (item->kind == NOTE_CHORD) {
                long long start_ms = ms_of(position_beats * beat_ms);
                for (size_t k = 0; k < item->chord_len; k++) {
                    if (event_len == event_cap) {
                        size_t next = event_cap ? event_cap * 2 : 32;
                        events = xrealloc(events, next * sizeof(Event));
                        event_cap = next;
                    }
                    Event *event = &events[event_len++];
                    event->track = xstrdup(track->name);
                    event->track_index = t;
                    event->start_ms = start_ms;
                    event->duration_ms = duration_ms;
                    event->note = xstrdup(item->chord[k].name);
                    event->midi = item->chord[k].midi;
                    event->velocity = track->velocity;
                    event->seq = rt->sequence++;
                }
                position_beats += step_beats;
            }
        }
        long long end_ms = ms_of(position_beats * beat_ms);
        if (end_ms > total_ms) total_ms = end_ms;
    }
    if (event_len == 0) {
        for (size_t i = 0; i < event_len; i++) {
            free(events[i].track);
            free(events[i].note);
        }
        free(events);
        err_set(rt->err, line,
                "партитура не містить відтворюваних нот (лише паузи)");
        return -1;
    }
    qsort(events, event_len, sizeof(Event), event_compare);
    TrackInfo *infos = xmalloc(rt->track_len * sizeof(TrackInfo));
    memset(infos, 0, rt->track_len * sizeof(TrackInfo));
    for (size_t t = 0; t < rt->track_len; t++) {
        infos[t].name = xstrdup(rt->tracks[t].name);
        infos[t].velocity = rt->tracks[t].velocity;
        infos[t].color = t;
    }
    for (size_t i = 0; i < event_len; i++) {
        infos[events[i].track_index].note_count++;
    }
    if (rt->has_score) score_free(&rt->score);
    rt->score.tempo = rt->tempo;
    rt->score.beat_ms = beat_ms;
    rt->score.total_ms = total_ms;
    rt->score.events = events;
    rt->score.event_len = event_len;
    rt->score.tracks = infos;
    rt->score.track_len = rt->track_len;
    rt->has_score = 1;
    return 0;
}

/* ========================================================================= */
/* ВИКОНАННЯ ІНСТРУКЦІЙ                                                      */
/* ========================================================================= */

static int exec_block(Runtime *rt, Stmt **items, size_t len, ExecKind *how) {
    for (size_t i = 0; i < len; i++) {
        if (exec_stmt(rt, items[i], how) != 0) return -1;
        if (*how != XS_OK) return 0;
    }
    *how = XS_OK;
    return 0;
}

static int exec_stmt(Runtime *rt, Stmt *stmt, ExecKind *how) {
    *how = XS_OK;
    if (rt->has_play && stmt->kind != ST_PLAY) {
        err_set(rt->err, stmt->line,
                "після `грати` не може бути інших інструкцій; `грати` має бути останньою");
        return -1;
    }
    Value value;
    switch (stmt->kind) {
        case ST_TEMPO: {
            if (eval_expr(rt, stmt->value, &value) != 0) return -1;
            double bpm = 0.0;
            if (require_number(rt, value, stmt->line, "темпо", &bpm) != 0)
                return -1;
            if (!(bpm > 0.0)) {
                err_set(rt->err, stmt->line, "темпо має бути більше 0 BPM");
                return -1;
            }
            rt->tempo = bpm;
            return 0;
        }
        case ST_LET:
            if (eval_expr(rt, stmt->value, &value) != 0) return -1;
            env_define(rt->env, stmt->name, value);
            return 0;
        case ST_ASSIGN:
            if (eval_expr(rt, stmt->value, &value) != 0) return -1;
            env_assign(rt->env, stmt->name, value);
            return 0;
        case ST_IF:
            if (eval_expr(rt, stmt->value, &value) != 0) return -1;
            if (value_truthy(value)) {
                return exec_block(rt, stmt->then_block.items,
                                  stmt->then_block.len, how);
            }
            if (stmt->else_block.len > 0) {
                return exec_block(rt, stmt->else_block.items,
                                  stmt->else_block.len, how);
            }
            return 0;
        case ST_WHILE:
            rt->loop_depth++;
            for (;;) {
                if (eval_expr(rt, stmt->value, &value) != 0) {
                    rt->loop_depth--;
                    return -1;
                }
                if (!value_truthy(value)) break;
                ExecKind inner = XS_OK;
                if (exec_block(rt, stmt->body.items, stmt->body.len, &inner) != 0) {
                    rt->loop_depth--;
                    return -1;
                }
                if (inner == XS_BREAK) break;
                if (inner == XS_RETURN) {
                    rt->loop_depth--;
                    *how = XS_RETURN;
                    return 0;
                }
            }
            rt->loop_depth--;
            return 0;
        case ST_FUNC: {
            Func fn;
            memset(&fn, 0, sizeof(fn));
            fn.name = stmt->name;
            fn.param_len = stmt->param_len;
            fn.params = xmalloc(stmt->param_len * sizeof(char *) + 1);
            for (size_t i = 0; i < stmt->param_len; i++)
                fn.params[i] = stmt->params[i];
            fn.body = stmt->body;
            fn.line = stmt->line;
            runtime_add_func(rt, fn);
            return 0;
        }
        case ST_RETURN:
            if (rt->func_depth == 0) {
                err_set(rt->err, stmt->line,
                        "`повернути` можна використовувати лише всередині функції");
                return -1;
            }
            if (stmt->value) {
                if (eval_expr(rt, stmt->value, &rt->ret) != 0) return -1;
            } else {
                rt->ret = v_bool(1);
            }
            rt->returned = 1;
            *how = XS_RETURN;
            return 0;
        case ST_PRINT:
            for (size_t i = 0; i < stmt->argc; i++) {
                if (eval_expr(rt, stmt->args[i], &value) != 0) return -1;
                if (rt->out) {
                    if (i > 0) buf_putc(rt->out, ' ');
                    buf_puts(rt->out, value_text(rt, value));
                }
            }
            if (rt->out) buf_putc(rt->out, '\n');
            return 0;
        case ST_BREAK:
            if (rt->loop_depth == 0) {
                err_set(rt->err, stmt->line,
                        "`перервати` можна використовувати лише всередині циклу `поки`");
                return -1;
            }
            *how = XS_BREAK;
            return 0;
        case ST_CONTINUE:
            if (rt->loop_depth == 0) {
                err_set(rt->err, stmt->line,
                        "`продовжити` можна використовувати лише всередині циклу `поки`");
                return -1;
            }
            *how = XS_CONTINUE;
            return 0;
        case ST_EXPR:
            return eval_expr(rt, stmt->value, &value);
        case ST_TRACK:
            return exec_track(rt, stmt);
        case ST_PLAY:
            if (rt->has_play) {
                err_set(rt->err, stmt->line, "повторна інструкція `грати`");
                return -1;
            }
            if (finish_score(rt, stmt->line) != 0) return -1;
            rt->has_play = 1;
            return 0;
    }
    return 0;
}

/* ========================================================================= */
/* ВБУДОВАНІ ФУНКЦІЇ                                                         */
/* ========================================================================= */

static int bi_print(Runtime *rt, int argc, Value *argv, Value *out, Err *err) {
    (void)err;
    if (rt->out) {
        for (int i = 0; i < argc; i++) {
            if (i > 0) buf_putc(rt->out, ' ');
            buf_puts(rt->out, value_text(rt, argv[i]));
        }
        buf_putc(rt->out, '\n');
    }
    *out = v_bool(1);
    return 0;
}

static int bi_string(Runtime *rt, int argc, Value *argv, Value *out, Err *err) {
    (void)err;
    if (argc == 0) {
        *out = v_str("");
        return 0;
    }
    *out = v_str(value_text(rt, argv[0]));
    return 0;
}

static int bi_number(Runtime *rt, int argc, Value *argv, Value *out, Err *err) {
    (void)err;
    if (argc == 0) {
        *out = v_num(0.0);
        return 0;
    }
    if (argv[0].kind == V_NUM) {
        *out = argv[0];
        return 0;
    }
    const char *text = value_text(rt, argv[0]);
    char *end = NULL;
    double parsed = strtod(text, &end);
    if (end == text || (end && *end != '\0')) {
        *out = v_num(0.0);
        return 0;
    }
    *out = v_num(parsed);
    return 0;
}

static int bi_trunc(Runtime *rt, int argc, Value *argv, Value *out, Err *err) {
    (void)rt;
    (void)err;
    if (argc == 0) {
        *out = v_num(0);
        return 0;
    }
    double v = argv[0].kind == V_NUM ? argv[0].num
                                     : strtod(value_text(rt, argv[0]), NULL);
    *out = v_num(v < 0 ? ceil(v) : floor(v));
    return 0;
}

static int bi_display_width(Runtime *rt, int argc, Value *argv, Value *out,
                            Err *err) {
    (void)err;
    const char *text = argc > 0 ? value_text(rt, argv[0]) : "";
    size_t n = strlen(text);
    size_t i = 0;
    int width = 0;
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        i += (size_t)step;
        width += cp == '\t' ? 2 : cp_width(cp);
    }
    *out = v_num((double)width);
    return 0;
}

static int bi_length(Runtime *rt, int argc, Value *argv, Value *out, Err *err) {
    (void)err;
    if (argc == 0) {
        *out = v_num(0.0);
        return 0;
    }
    const char *text = value_text(rt, argv[0]);
    size_t n = strlen(text);
    size_t i = 0;
    size_t count = 0;
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        i += (size_t)step;
        count++;
    }
    *out = v_num((double)count);
    return 0;
}

static int bi_trim(Runtime *rt, int argc, Value *argv, Value *out, Err *err) {
    (void)err;
    const char *text = argc > 0 ? value_text(rt, argv[0]) : "";
    char *trimmed = str_trim_copy(text);
    *out = v_str(arena_strdup(rt->arena, trimmed));
    free(trimmed);
    return 0;
}

static void split_first(const char *text, char **head, char **rest) {
    size_t n = strlen(text);
    size_t i = 0;
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        if (!cp_is_space(cp)) break;
        i += (size_t)step;
    }
    size_t start = i;
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        if (cp_is_space(cp)) break;
        i += (size_t)step;
    }
    size_t end = i;
    *head = xmalloc(end - start + 1);
    memcpy(*head, text + start, end - start);
    (*head)[end - start] = '\0';
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        if (!cp_is_space(cp)) break;
        i += (size_t)step;
    }
    *rest = xstrdup(text + i);
}

static int bi_first(Runtime *rt, int argc, Value *argv, Value *out, Err *err) {
    (void)err;
    char *head = NULL;
    char *rest = NULL;
    split_first(argc > 0 ? value_text(rt, argv[0]) : "", &head, &rest);
    free(rest);
    const char *stable = arena_strdup(rt->arena, head);
    free(head);
    *out = v_str(stable);
    return 0;
}

static int bi_rest(Runtime *rt, int argc, Value *argv, Value *out, Err *err) {
    (void)err;
    char *head = NULL;
    char *rest = NULL;
    split_first(argc > 0 ? value_text(rt, argv[0]) : "", &head, &rest);
    free(head);
    const char *stable = arena_strdup(rt->arena, rest);
    free(rest);
    *out = v_str(stable);
    return 0;
}

static int bi_substr(Runtime *rt, int argc, Value *argv, Value *out, Err *err) {
    (void)err;
    const char *text = argc > 0 ? value_text(rt, argv[0]) : "";
    int start = 0;
    int want = -1;
    if (argc > 1) {
        start = argv[1].kind == V_NUM ? (int)argv[1].num
                                      : (int)strtod(value_text(rt, argv[1]), NULL);
    }
    if (argc > 2) {
        want = argv[2].kind == V_NUM ? (int)argv[2].num
                                     : (int)strtod(value_text(rt, argv[2]), NULL);
    }
    if (start < 0) start = 0;
    size_t n = strlen(text);
    size_t i = 0;
    int index = 0;
    while (i < n && index < start) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        i += (size_t)step;
        index++;
    }
    size_t start_byte = i;
    int taken = 0;
    while (i < n && (want < 0 || taken < want)) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        i += (size_t)step;
        taken++;
    }
    *out = v_str(arena_strndup(rt->arena, text + start_byte, i - start_byte));
    return 0;
}

static int bi_clip(Runtime *rt, int argc, Value *argv, Value *out, Err *err) {
    (void)err;
    const char *text = argc > 0 ? value_text(rt, argv[0]) : "";
    int limit = 0;
    if (argc > 1) {
        limit = argv[1].kind == V_NUM ? (int)argv[1].num
                                      : (int)strtod(value_text(rt, argv[1]), NULL);
    }
    if (limit < 0) limit = 0;
    size_t n = strlen(text);
    size_t i = 0;
    int used = 0;
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        int width = cp_width(cp);
        if (used + width > limit) break;
        used += width;
        i += (size_t)step;
    }
    *out = v_str(arena_strndup(rt->arena, text, i));
    return 0;
}

static int bi_repeat(Runtime *rt, int argc, Value *argv, Value *out, Err *err) {
    (void)err;
    const char *text = argc > 0 ? value_text(rt, argv[0]) : "";
    int count = 0;
    if (argc > 1) {
        count = argv[1].kind == V_NUM ? (int)argv[1].num
                                      : (int)strtod(value_text(rt, argv[1]), NULL);
    }
    if (count < 0) count = 0;
    if (count > MAX_STRING_REPEAT) count = MAX_STRING_REPEAT;
    Buf buf;
    buf_init(&buf);
    for (int i = 0; i < count; i++) buf_puts(&buf, text);
    const char *stable = arena_strdup(rt->arena, buf.data ? buf.data : "");
    buf_free(&buf);
    *out = v_str(stable);
    return 0;
}

static int bi_contains(Runtime *rt, int argc, Value *argv, Value *out, Err *err) {
    (void)err;
    if (argc < 2) {
        *out = v_bool(0);
        return 0;
    }
    *out = v_bool(strstr(value_text(rt, argv[0]), value_text(rt, argv[1])) != NULL);
    return 0;
}

static void install_core_builtins(Runtime *rt) {
    runtime_add_builtin(rt, "друк", 0, 8, bi_print);
    runtime_add_builtin(rt, "рядок", 0, 1, bi_string);
    runtime_add_builtin(rt, "число", 0, 1, bi_number);
    runtime_add_builtin(rt, "довжина", 0, 1, bi_length);
    runtime_add_builtin(rt, "ширина_рядка", 0, 1, bi_display_width);
    runtime_add_builtin(rt, "ціле", 0, 1, bi_trunc);
    runtime_add_builtin(rt, "обрізати", 0, 1, bi_trim);
    runtime_add_builtin(rt, "перше", 0, 1, bi_first);
    runtime_add_builtin(rt, "решта", 0, 1, bi_rest);
    runtime_add_builtin(rt, "містить", 0, 2, bi_contains);
    runtime_add_builtin(rt, "підрядок", 1, 3, bi_substr);
    runtime_add_builtin(rt, "повторити", 0, 2, bi_repeat);
    runtime_add_builtin(rt, "обрізати_до", 0, 2, bi_clip);
}

/* ========================================================================= */
/* КОМПІЛЯЦІЯ ТА ВИКОНАННЯ                                                   */
/* ========================================================================= */

static int compile_score(const char *source, Score *out, Err *err, Buf *log) {
    Arena arena;
    arena_init(&arena);
    Program program;
    memset(&program, 0, sizeof(program));
    score_init(out);
    err_clear(err);
    Env global;
    env_init(&global, NULL);
    Runtime rt;
    runtime_init(&rt, &arena, &global, err, log);
    install_core_builtins(&rt);
    int rc = -1;
    if (parse_program_source(source, &arena, &program, err) != 0) goto done;
    ExecKind how;
    if (exec_block(&rt, program.items, program.len, &how) != 0) goto done;
    if (!rt.has_play) {
        int line = program.len ? program.items[program.len - 1]->line : 1;
        err_set(err, line,
                "відсутня інструкція `грати`; додайте `грати` наприкінці партитури");
        goto done;
    }
    *out = rt.score;
    rt.has_score = 0;
    rc = 0;
done:
    runtime_free(&rt);
    env_free(&global);
    arena_free(&arena);
    return rc;
}

static int run_program(const char *source, Buf *log, Score *score_out,
                       int *has_score, Err *err) {
    Arena arena;
    arena_init(&arena);
    Program program;
    memset(&program, 0, sizeof(program));
    Env global;
    env_init(&global, NULL);
    Runtime rt;
    runtime_init(&rt, &arena, &global, err, log);
    install_core_builtins(&rt);
    int rc = -1;
    if (parse_program_source(source, &arena, &program, err) != 0) goto done;
    ExecKind how;
    if (exec_block(&rt, program.items, program.len, &how) != 0) goto done;
    if (has_score) {
        *has_score = rt.has_score;
        if (rt.has_score) {
            *score_out = rt.score;
            rt.has_score = 0;
        } else {
            score_init(score_out);
        }
    }
    rc = 0;
done:
    runtime_free(&rt);
    env_free(&global);
    arena_free(&arena);
    return rc;
}

/* ========================================================================= */
/* ТЕКСТОВИЙ ТА JSON-ВИВІД                                                   */
/* ========================================================================= */

static void format_number4(Buf *out, double value) {
    if (value == floor(value) && fabs(value) < 1e15) {
        buf_printf(out, "%lld", (long long)value);
        return;
    }
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%.4f", value);
    size_t len = strlen(tmp);
    while (len > 0 && tmp[len - 1] == '0') len--;
    if (len > 0 && tmp[len - 1] == '.') len--;
    tmp[len] = '\0';
    buf_puts(out, tmp);
}

static void json_escape(Buf *out, const char *text) {
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        switch (*p) {
            case '"': buf_puts(out, "\\\""); break;
            case '\\': buf_puts(out, "\\\\"); break;
            case '\n': buf_puts(out, "\\n"); break;
            case '\r': buf_puts(out, "\\r"); break;
            case '\t': buf_puts(out, "\\t"); break;
            default:
                if (*p < 0x20) {
                    buf_printf(out, "\\u%04x", (unsigned)*p);
                } else {
                    buf_putc(out, (char)*p);
                }
                break;
        }
    }
}

static void score_render_text(const Score *score, Buf *out) {
    for (size_t i = 0; i < score->event_len; i++) {
        const Event *event = &score->events[i];
        buf_printf(out, "%s | %lld | %lld | %s\n", event->track,
                   event->start_ms, event->duration_ms, event->note);
    }
}

static void score_render_json(const Score *score, Buf *out) {
    buf_puts(out, "{\"ok\":true,\"status\":\"ok\",\"tempo\":");
    format_number4(out, score->tempo);
    buf_puts(out, ",\"beat_ms\":");
    format_number4(out, score->beat_ms);
    buf_printf(out, ",\"total_ms\":%lld,\"tracks\":[", score->total_ms);
    for (size_t i = 0; i < score->track_len; i++) {
        const TrackInfo *track = &score->tracks[i];
        if (i > 0) buf_putc(out, ',');
        buf_puts(out, "{\"name\":\"");
        json_escape(out, track->name);
        buf_printf(out, "\",\"velocity\":%d,\"note_count\":%zu,\"color\":%zu}",
                   track->velocity, track->note_count, track->color);
    }
    buf_puts(out, "],\"events\":[");
    for (size_t i = 0; i < score->event_len; i++) {
        const Event *event = &score->events[i];
        if (i > 0) buf_putc(out, ',');
        buf_puts(out, "{\"track\":\"");
        json_escape(out, event->track);
        buf_printf(out,
                   "\",\"track_index\":%zu,\"start_ms\":%lld,\"duration_ms\":%lld,\"note\":\"",
                   event->track_index, event->start_ms, event->duration_ms);
        json_escape(out, event->note);
        buf_printf(out, "\",\"midi\":%d,\"velocity\":%d}", event->midi,
                   event->velocity);
    }
    buf_puts(out, "]}");
}

static void error_payload(const Err *err, Buf *out) {
    buf_printf(out,
               "{\"ok\":false,\"status\":\"error\",\"line\":%d,\"error\":\"",
               err->line);
    json_escape(out, err->msg);
    buf_puts(out, "\"}");
}

/* ========================================================================= */
/* ВБУДОВАНІ ПРИКЛАДИ                                                        */
/* ========================================================================= */

typedef struct {
    const char *name;
    const char *source;
    int program;
} Example;

static const Example EXAMPLES[] = {
    { "одноголосна мелодія",
      "// Chime · приклад 01 — одноголосна мелодія.\n"
      "// Кожна нота триває одну чверть при 96 BPM.\n"
      "\n"
      "темпо 96\n"
      "\n"
      "доріжка мелодія {\n"
      "  ноти C4 D4 E4 G4 A4 G4 E4 D4\n"
      "  тривалість 1/4\n"
      "  гучність 104\n"
      "}\n"
      "\n"
      "грати\n", 0 },
    { "дві доріжки",
      "// Дві незалежні доріжки поділяють один годинник.\n"
      "// `нехай` дає назви повторюваним тривалостям.\n"
      "\n"
      "темпо 112\n"
      "\n"
      "нехай восьма = 1/8\n"
      "нехай чверть = 1/4\n"
      "\n"
      "доріжка провідна {\n"
      "  ноти E5 D5 C5 D5 E5 E5 E5 пауза\n"
      "  тривалість восьма\n"
      "  гучність 110\n"
      "}\n"
      "\n"
      "доріжка бас {\n"
      "  ноти C3 G3 C3 G3\n"
      "  тривалість чверть\n"
      "  гучність 88\n"
      "}\n"
      "\n"
      "грати\n", 0 },
    { "акорди",
      "// Акорди розгортаються в одночасні ноти.\n"
      "// Кожен акорд займає один слот половинної ноти.\n"
      "\n"
      "темпо 84\n"
      "\n"
      "доріжка клавіші {\n"
      "  ноти [C4, E4, G4] [A3, C4, E4] [F3, A3, C4] [G3, B3, D4]\n"
      "  тривалість 1/2\n"
      "  гучність 96\n"
      "}\n"
      "\n"
      "доріжка мелодія {\n"
      "  ноти E5 D5 C5 B4\n"
      "  тривалість 1/2\n"
      "  гучність 112\n"
      "}\n"
      "\n"
      "грати\n", 0 },
    { "паузи й гучність",
      "// Паузи рухають час, не звучачи.\n"
      "// Гучність керує прозорістю в сувої.\n"
      "\n"
      "темпо 120\n"
      "\n"
      "доріжка пульс {\n"
      "  ноти C4 пауза C4 пауза G4 пауза пауза пауза\n"
      "  тривалість 1/8\n"
      "  гучність 118\n"
      "}\n"
      "\n"
      "доріжка подушка {\n"
      "  ноти [C3, G3] пауза [F3, C4] пауза\n"
      "  тривалість 1/2\n"
      "  гучність 76\n"
      "}\n"
      "\n"
      "грати\n", 0 },
    { "фібоначі",
      "// Загальна програма: функції, рекурсія, цикли, рядки.\n"
      "// Її не потрібно завершувати `грати`.\n"
      "\n"
      "функція фібоначі(n) {\n"
      "  якщо n <= 1 { повернути n }\n"
      "  повернути фібоначі(n - 1) + фібоначі(n - 2)\n"
      "}\n"
      "\n"
      "нехай i = 0\n"
      "поки i <= 11 {\n"
      "  друк i, \"->\", фібоначі(i)\n"
      "  i = i + 1\n"
      "}\n", 1 }
};

static const int EXAMPLE_COUNT = (int)(sizeof(EXAMPLES) / sizeof(EXAMPLES[0]));

/* ========================================================================= */
/* КОЛІР, КЛІТИНКИ, СІТКА                                                    */
/* ========================================================================= */

typedef struct {
    unsigned char r;
    unsigned char g;
    unsigned char b;
} Rgb;

typedef struct {
    int has_fg;
    int has_bg;
    Rgb fg;
    Rgb bg;
    int bold;
    int dim;
} Style;

static Style style_default(void) {
    Style style;
    memset(&style, 0, sizeof(style));
    return style;
}

static Style style_fg(Rgb color) {
    Style style = style_default();
    style.has_fg = 1;
    style.fg = color;
    return style;
}

static Style style_on(Rgb color) {
    Style style = style_default();
    style.has_bg = 1;
    style.bg = color;
    return style;
}

static Style style_both(Rgb fg, Rgb bg) {
    Style style = style_default();
    style.has_fg = 1;
    style.has_bg = 1;
    style.fg = fg;
    style.bg = bg;
    return style;
}

static int style_equal(Style a, Style b) {
    if (a.has_fg != b.has_fg || a.has_bg != b.has_bg || a.bold != b.bold ||
        a.dim != b.dim)
        return 0;
    if (a.has_fg && (a.fg.r != b.fg.r || a.fg.g != b.fg.g || a.fg.b != b.fg.b))
        return 0;
    if (a.has_bg && (a.bg.r != b.bg.r || a.bg.g != b.bg.g || a.bg.b != b.bg.b))
        return 0;
    return 1;
}

typedef struct {
    char ch[5];
    Style style;
    unsigned char wide;
    unsigned char cont;
} Cell;

typedef struct {
    int width;
    int height;
    Cell *cells;
    int cursor_row;
    int cursor_col;
    int has_cursor;
} Grid;

typedef struct {
    int x;
    int y;
    int w;
    int h;
} Rect;

static Rect rect_new(int x, int y, int w, int h) {
    Rect rect = {x, y, w, h};
    return rect;
}

static int rect_empty(Rect rect) {
    return rect.w <= 0 || rect.h <= 0;
}

static void grid_init(Grid *grid, int width, int height) {
    grid->width = width;
    grid->height = height;
    grid->cells = xmalloc((size_t)width * (size_t)height * sizeof(Cell));
    grid->has_cursor = 0;
    grid->cursor_row = 0;
    grid->cursor_col = 0;
    for (int i = 0; i < width * height; i++) {
        memset(&grid->cells[i], 0, sizeof(Cell));
        grid->cells[i].ch[0] = ' ';
        grid->cells[i].style = style_default();
    }
}

static void grid_free(Grid *grid) {
    free(grid->cells);
    grid->cells = NULL;
}

static Cell *grid_cell(Grid *grid, int x, int y) {
    return &grid->cells[(size_t)y * (size_t)grid->width + (size_t)x];
}

static void cell_blank(Cell *cell) {
    memset(cell, 0, sizeof(Cell));
    cell->ch[0] = ' ';
    cell->style = style_default();
}

static void grid_clear_at(Grid *grid, int x, int y) {
    if (x < 0 || y < 0 || x >= grid->width || y >= grid->height) return;
    Cell *cell = grid_cell(grid, x, y);
    if (cell->cont && x > 0) cell_blank(grid_cell(grid, x - 1, y));
    if (cell->wide && x + 1 < grid->width) cell_blank(grid_cell(grid, x + 1, y));
    cell_blank(cell);
}

static Style style_keep_bg(Grid *grid, int x, int y, Style style) {
    if (!style.has_bg && x >= 0 && y >= 0 && x < grid->width &&
        y < grid->height) {
        Cell *old = grid_cell(grid, x, y);
        if (old->style.has_bg) {
            style.has_bg = 1;
            style.bg = old->style.bg;
        }
    }
    return style;
}

static void grid_put(Grid *grid, int x, int y, const char *ch, Style style) {
    if (x < 0 || y < 0 || x >= grid->width || y >= grid->height) return;
    style = style_keep_bg(grid, x, y, style);
    grid_clear_at(grid, x, y);
    Cell *cell = grid_cell(grid, x, y);
    snprintf(cell->ch, sizeof(cell->ch), "%s", ch);
    cell->style = style;
}

static void grid_put_cp(Grid *grid, int x, int y, uint32_t cp, Style style) {
    int width = cp_width(cp);
    if (width <= 0) return;
    if (x < 0 || y < 0 || x >= grid->width || y >= grid->height) return;
    if (width == 2 && x + 1 >= grid->width) return;
    char enc[4];
    int len = u8_encode(cp, enc);
    char text[5];
    memcpy(text, enc, (size_t)len);
    text[len] = '\0';
    style = style_keep_bg(grid, x, y, style);
    grid_clear_at(grid, x, y);
    if (width == 2) grid_clear_at(grid, x + 1, y);
    Cell *cell = grid_cell(grid, x, y);
    snprintf(cell->ch, sizeof(cell->ch), "%s", text);
    cell->style = style;
    cell->wide = (unsigned char)(width == 2);
    if (width == 2) {
        Cell *next = grid_cell(grid, x + 1, y);
        memset(next, 0, sizeof(*next));
        next->style = style;
        next->cont = 1;
    }
}

static void grid_text(Grid *grid, int x, int y, const char *text, Style style) {
    if (!text) return;
    size_t n = strlen(text);
    size_t i = 0;
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        if (cp == '\n') break;
        if (cp == '\t') {
            for (int k = 0; k < 2; k++) {
                grid_put(grid, x, y, " ", style);
                x++;
            }
            i += (size_t)step;
            continue;
        }
        int width = cp_width(cp);
        if (width == 0) {
            i += (size_t)step;
            continue;
        }
        if (x + width > grid->width) break;
        grid_put_cp(grid, x, y, cp, style);
        x += width;
        i += (size_t)step;
    }
}

static void grid_text_in(Grid *grid, Rect rect, int x, int y, const char *text,
                         Style style) {
    if (!text || y < rect.y || y >= rect.y + rect.h) return;
    int limit = rect.x + rect.w;
    size_t n = strlen(text);
    size_t i = 0;
    while (i < n) {
        if (x >= limit) break;
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        if (cp == '\n') break;
        if (cp == '\t') {
            for (int k = 0; k < 2; k++) {
                if (x >= limit) break;
                grid_put(grid, x, y, " ", style);
                x++;
            }
            i += (size_t)step;
            continue;
        }
        int width = cp_width(cp);
        if (width == 0) {
            i += (size_t)step;
            continue;
        }
        if (x + width > limit) break;
        grid_put_cp(grid, x, y, cp, style);
        x += width;
        i += (size_t)step;
    }
}

static void grid_fill(Grid *grid, Rect rect, Style style) {
    if (rect_empty(rect)) return;
    for (int y = rect.y; y < rect.y + rect.h; y++) {
        for (int x = rect.x; x < rect.x + rect.w; x++) {
            grid_put(grid, x, y, " ", style);
        }
    }
}

static char *fit_chars(const char *text, size_t max) {
    Buf out;
    buf_init(&out);
    size_t n = strlen(text);
    size_t i = 0;
    size_t count = 0;
    while (i < n && count < max) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        buf_append_n(&out, text + i, (size_t)step);
        i += (size_t)step;
        count++;
    }
    buf_cstr(&out);
    return out.data;
}

static void grid_draw_box(Grid *grid, Rect rect, const char *title, Style border,
                          Rgb accent) {
    if (rect.w < 2 || rect.h < 2) return;
    int x2 = rect.x + rect.w - 1;
    int y2 = rect.y + rect.h - 1;
    grid_put(grid, rect.x, rect.y, "┌", border);
    grid_put(grid, x2, rect.y, "┐", border);
    grid_put(grid, rect.x, y2, "└", border);
    grid_put(grid, x2, y2, "┘", border);
    for (int x = rect.x + 1; x < x2; x++) {
        grid_put(grid, x, rect.y, "─", border);
        grid_put(grid, x, y2, "─", border);
    }
    for (int y = rect.y + 1; y < y2; y++) {
        grid_put(grid, rect.x, y, "│", border);
        grid_put(grid, x2, y, "│", border);
    }
    if (title && *title) {
        size_t available = rect.w > 5 ? (size_t)(rect.w - 5) : 0;
        char *fitted = fit_chars(title, available);
        Buf label;
        buf_init(&label);
        buf_printf(&label, " %s ", fitted);
        Style title_style = border;
        title_style.has_fg = 1;
        title_style.fg = accent;
        title_style.bold = 1;
        grid_text(grid, rect.x + 2, rect.y, buf_cstr(&label), title_style);
        buf_free(&label);
        free(fitted);
    }
}

static void grid_block(Grid *grid, Rect area, const char *text, Style style,
                       int scroll) {
    if (rect_empty(area) || !text) return;
    int col = 0;
    int row = 0;
    size_t n = strlen(text);
    size_t i = 0;
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        i += (size_t)step;
        if (cp == '\n') {
            row++;
            col = 0;
            continue;
        }
        if (cp == '\t') {
            for (int k = 0; k < 2; k++) {
                if (col >= area.w) {
                    row++;
                    col = 0;
                }
                col++;
            }
            continue;
        }
        int width = cp_width(cp);
        if (width == 0) continue;
        if (col + width > area.w) {
            row++;
            col = 0;
        }
        if (row >= scroll && row - scroll < area.h) {
            grid_put_cp(grid, area.x + col, area.y + row - scroll, cp, style);
        }
        col += width;
        if (row - scroll >= area.h) break;
    }
}

static int grid_text_lines(const char *text) {
    int lines = 1;
    for (const char *p = text; *p; p++) {
        if (*p == '\n') lines++;
    }
    return lines;
}

static void grid_plain(Grid *grid, Buf *out) {
    for (int y = 0; y < grid->height; y++) {
        int last = -1;
        for (int x = 0; x < grid->width; x++) {
            Cell *cell = &grid->cells[(size_t)y * (size_t)grid->width +
                                     (size_t)x];
            if (cell->cont) continue;
            if (strcmp(cell->ch, " ") != 0) last = x;
        }
        for (int x = 0; x <= last; x++) {
            Cell *cell = &grid->cells[(size_t)y * (size_t)grid->width +
                                     (size_t)x];
            if (cell->cont) continue;
            buf_puts(out, cell->ch);
        }
        buf_putc(out, '\n');
    }
}

static void write_style(FILE *out, Style style) {
    fputs("\x1b[0m", out);
    if (style.bold) fputs("\x1b[1m", out);
    if (style.dim) fputs("\x1b[2m", out);
    if (style.has_bg)
        fprintf(out, "\x1b[48;2;%u;%u;%um", (unsigned)style.bg.r,
                (unsigned)style.bg.g, (unsigned)style.bg.b);
    if (style.has_fg)
        fprintf(out, "\x1b[38;2;%u;%u;%um", (unsigned)style.fg.r,
                (unsigned)style.fg.g, (unsigned)style.fg.b);
}

static void grid_write_ansi(Grid *grid, FILE *out) {
    for (int y = 0; y < grid->height; y++) {
        fprintf(out, "\x1b[%d;1H", y + 1);
        Style current = style_default();
        for (int x = 0; x < grid->width; x++) {
            Cell *cell = &grid->cells[(size_t)y * (size_t)grid->width +
                                     (size_t)x];
            if (cell->cont) continue;
            if (!style_equal(cell->style, current)) {
                write_style(out, cell->style);
                current = cell->style;
            }
            fputs(cell->ch, out);
        }
        fputs("\x1b[0m", out);
    }
}

/* ========================================================================= */
/* ІНТЕРФЕЙС: СТАН, РЕДАКТОР, КОМАНДИ                                        */
/* ========================================================================= */

static const Rgb RGB_BG = {0x0a, 0x06, 0x10};
static const Rgb RGB_PANEL = {0x13, 0x0d, 0x1c};
static const Rgb RGB_PANEL2 = {0x1b, 0x13, 0x27};
static const Rgb RGB_GOLD = {0xd9, 0xa4, 0x41};
static const Rgb RGB_INK = {0xf2, 0xe8, 0xd8};
static const Rgb RGB_GREY = {0x7a, 0x6b, 0x88};
static const Rgb RGB_GREEN = {0x6f, 0xbf, 0xa9};
static const Rgb RGB_RED = {0xe0, 0x6c, 0x75};
static const Rgb RGB_BLUE = {0x7a, 0xa2, 0xc4};
static const Rgb RGB_PURPLE = {0xb4, 0x8e, 0xad};

static Style st_both(Rgb fg, Rgb bg) {
    return style_both(fg, bg);
}

static Style st(Rgb fg) {
    return style_fg(fg);
}

static Style st_bold(Rgb fg) {
    Style s = style_fg(fg);
    s.bold = 1;
    return s;
}

static const char HELP_TEXT[] =
    "МОВА CHIME\n"
    "\n"
    "  темпо 120\n"
    "  нехай чверть = 1/4\n"
    "  доріжка мелодія {\n"
    "    ноти C4 E4 G4 [C4 E4 G4] пауза\n"
    "    тривалість чверть\n"
    "    гучність 100\n"
    "  }\n"
    "  грати\n"
    "\n"
    "ЗАГАЛЬНІ ІНСТРУКЦІЇ\n"
    "  нехай x = 1        змінна\n"
    "  x = x + 1          присвоєння\n"
    "  якщо x > 2 { ... } інакше { ... }\n"
    "  поки x < 10 { x = x + 1 }\n"
    "  функція f(n) { повернути n * 2 }\n"
    "  друк f(3), \"рядок\"\n"
    "  перервати / продовжити\n"
    "\n"
    "НОТИ Й АКОРДИ\n"
    "  C4 D#4 Eb4     висота + октава 0-8\n"
    "  пауза          тиша, просуває час\n"
    "  [C4 E4 G4]     акорд, один слот\n"
    "\n"
    "ВБУДОВАНІ ФУНКЦІЇ\n"
    "  рядок(x) число(x) довжина(s) ширина_рядка(s)\n"
    "  обрізати(s) перше(s) решта(s) містить(s, t)\n"
    "  підрядок(s, i, n) повторити(s, n) обрізати_до(s, n)\n"
    "  ціле(x)\n"
    "\n"
    "КЛАВІШІ\n"
    "  ^R грати      ^E виконати    ^O приклад\n"
    "  F1 / ^H довідка              Tab змінити панель\n"
    "  ^Z / ^Y відмінити / повторити\n"
    "  ^L очистити вивід            ^N нова партитура\n"
    "  ^Q або ^C вийти\n"
    "\n"
    "Рядки команд (без TTY):\n"
    "  грати · виконати · приклад N · очистити\n"
    "  довідка · студія · вивід · редагувати · вийти\n";

typedef struct {
    Buf text;
    size_t cursor;
    int scroll_line;
    int hscroll;
} Editor;

typedef struct {
    char *text;
    size_t len;
    size_t cursor;
} Snapshot;

typedef enum { MSG_INFO, MSG_OK, MSG_ERROR } MsgKind;

typedef struct {
    Editor ed;
    Buf output;
    Buf message;
    MsgKind msg_kind;
    int show_help;
    int help_scroll;
    int output_scroll;
    int focus; /* 0 — редактор, 1 — вивід */
    int example;
    int dirty;
    int quit;
    int menu;
    int menu_sel;
    int width;
    int height;
    Score score;
    int has_score;
    Err error;
    int has_error;
    Snapshot undo[64];
    int undo_len;
    Snapshot redo[64];
    int redo_len;
} Ui;

static void ui_message(Ui *ui, MsgKind kind, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    buf_clear(&ui->message);
    buf_puts(&ui->message, tmp);
    ui->msg_kind = kind;
}

static void snapshot_free(Snapshot *s) {
    free(s->text);
    s->text = NULL;
    s->len = 0;
    s->cursor = 0;
}

static void snapshots_clear(Snapshot *list, int *len) {
    for (int i = 0; i < *len; i++) snapshot_free(&list[i]);
    *len = 0;
}

static void ui_push_undo(Ui *ui) {
    snapshots_clear(ui->redo, &ui->redo_len);
    if (ui->undo_len == (int)(sizeof(ui->undo) / sizeof(ui->undo[0]))) {
        snapshot_free(&ui->undo[0]);
        memmove(&ui->undo[0], &ui->undo[1],
                sizeof(Snapshot) * (size_t)(ui->undo_len - 1));
        ui->undo_len--;
    }
    Snapshot *s = &ui->undo[ui->undo_len++];
    s->len = ui->ed.text.len;
    s->text = xmalloc(s->len + 1);
    if (s->len) memcpy(s->text, ui->ed.text.data, s->len);
    s->text[s->len] = '\0';
    s->cursor = ui->ed.cursor;
}

static void ui_restore_snapshot(Ui *ui, Snapshot *s) {
    free(ui->ed.text.data);
    ui->ed.text.data = s->text;
    ui->ed.text.len = s->len;
    ui->ed.text.cap = s->len + 1;
    ui->ed.cursor = s->cursor <= s->len ? s->cursor : s->len;
    s->text = NULL;
    s->len = 0;
    s->cursor = 0;
    ui->dirty = 1;
}

static void ui_undo(Ui *ui) {
    if (ui->undo_len == 0) {
        ui_message(ui, MSG_INFO, "нічого відміняти");
        return;
    }
    if (ui->redo_len < (int)(sizeof(ui->redo) / sizeof(ui->redo[0]))) {
        Snapshot *r = &ui->redo[ui->redo_len++];
        r->len = ui->ed.text.len;
        r->text = xmalloc(r->len + 1);
        if (r->len) memcpy(r->text, ui->ed.text.data, r->len);
        r->text[r->len] = '\0';
        r->cursor = ui->ed.cursor;
    }
    ui_restore_snapshot(ui, &ui->undo[--ui->undo_len]);
}

static void ui_redo(Ui *ui) {
    if (ui->redo_len == 0) {
        ui_message(ui, MSG_INFO, "нічого повторювати");
        return;
    }
    if (ui->undo_len < (int)(sizeof(ui->undo) / sizeof(ui->undo[0]))) {
        Snapshot *u = &ui->undo[ui->undo_len++];
        u->len = ui->ed.text.len;
        u->text = xmalloc(u->len + 1);
        if (u->len) memcpy(u->text, ui->ed.text.data, u->len);
        u->text[u->len] = '\0';
        u->cursor = ui->ed.cursor;
    }
    ui_restore_snapshot(ui, &ui->redo[--ui->redo_len]);
}

static size_t ed_line_start(const Editor *ed, size_t pos) {
    if (pos > ed->text.len) pos = ed->text.len;
    while (pos > 0 && ed->text.data[pos - 1] != '\n') pos--;
    return pos;
}

static size_t ed_line_end(const Editor *ed, size_t pos) {
    size_t n = ed->text.len;
    if (pos > n) pos = n;
    while (pos < n && ed->text.data[pos] != '\n') pos++;
    return pos;
}

static int ed_line_index(const Editor *ed, size_t pos) {
    if (pos > ed->text.len) pos = ed->text.len;
    int line = 0;
    for (size_t i = 0; i < pos; i++) {
        if (ed->text.data[i] == '\n') line++;
    }
    return line;
}

static int ed_line_count(const Editor *ed) {
    return ed_line_index(ed, ed->text.len) + 1;
}

static int ed_display_col(const Editor *ed, size_t start, size_t pos) {
    int col = 0;
    size_t i = start;
    while (i < pos && i < ed->text.len) {
        uint32_t cp = 0;
        int step = u8_decode(ed->text.data + i, ed->text.len - i, &cp);
        if (cp == '\t')
            col += 2;
        else
            col += cp_width(cp);
        i += (size_t)step;
    }
    return col;
}

static void ed_insert(Editor *ed, const char *bytes, size_t n) {
    buf_reserve(&ed->text, n);
    memmove(ed->text.data + ed->cursor + n, ed->text.data + ed->cursor,
            ed->text.len - ed->cursor);
    memcpy(ed->text.data + ed->cursor, bytes, n);
    ed->text.len += n;
    ed->text.data[ed->text.len] = '\0';
    ed->cursor += n;
}

static size_t ed_prev_boundary(const Editor *ed, size_t pos) {
    if (pos == 0) return 0;
    size_t p = pos - 1;
    while (p > 0 && ((unsigned char)ed->text.data[p] & 0xC0) == 0x80) p--;
    return p;
}

static size_t ed_next_boundary(const Editor *ed, size_t pos) {
    if (pos >= ed->text.len) return ed->text.len;
    uint32_t cp = 0;
    int step = u8_decode(ed->text.data + pos, ed->text.len - pos, &cp);
    return pos + (size_t)step;
}

static void ed_backspace(Editor *ed) {
    if (ed->cursor == 0) return;
    size_t prev = ed_prev_boundary(ed, ed->cursor);
    memmove(ed->text.data + prev, ed->text.data + ed->cursor,
            ed->text.len - ed->cursor);
    ed->text.len -= ed->cursor - prev;
    ed->text.data[ed->text.len] = '\0';
    ed->cursor = prev;
}

static void ed_delete(Editor *ed) {
    if (ed->cursor >= ed->text.len) return;
    size_t next = ed_next_boundary(ed, ed->cursor);
    memmove(ed->text.data + ed->cursor, ed->text.data + next,
            ed->text.len - next);
    ed->text.len -= next - ed->cursor;
    ed->text.data[ed->text.len] = '\0';
}

static void ed_move_horizontal(Editor *ed, int direction) {
    if (direction < 0) {
        ed->cursor = ed_prev_boundary(ed, ed->cursor);
    } else {
        ed->cursor = ed_next_boundary(ed, ed->cursor);
    }
}

static void ed_home(Editor *ed) {
    ed->cursor = ed_line_start(ed, ed->cursor);
}

static void ed_end(Editor *ed) {
    ed->cursor = ed_line_end(ed, ed->cursor);
}

static void ed_move_vertical(Editor *ed, int direction) {
    size_t start = ed_line_start(ed, ed->cursor);
    size_t end = ed_line_end(ed, ed->cursor);
    int target_col = ed_display_col(ed, start, ed->cursor);
    size_t target_start;
    size_t target_end;
    if (direction < 0) {
        if (start == 0) return;
        target_end = start - 1;
        target_start = ed_line_start(ed, target_end);
    } else {
        if (end >= ed->text.len) return;
        target_start = end + 1;
        target_end = ed_line_end(ed, target_start);
    }
    size_t pos = target_start;
    int col = 0;
    while (pos < target_end) {
        uint32_t cp = 0;
        int step = u8_decode(ed->text.data + pos, ed->text.len - pos, &cp);
        int width = cp == '\t' ? 2 : cp_width(cp);
        if (col + width > target_col) break;
        col += width;
        pos += (size_t)step;
    }
    ed->cursor = pos;
}

static void ed_page(Editor *ed, int direction, int rows) {
    if (rows < 1) rows = 1;
    for (int i = 0; i < rows; i++) ed_move_vertical(ed, direction);
}

static void ui_edit_begin(Ui *ui) {
    ui_push_undo(ui);
    ui->dirty = 1;
}

static void ui_load_example(Ui *ui, int index) {
    if (index < 0 || index >= EXAMPLE_COUNT) return;
    snapshots_clear(ui->undo, &ui->undo_len);
    snapshots_clear(ui->redo, &ui->redo_len);
    buf_clear(&ui->ed.text);
    buf_puts(&ui->ed.text, EXAMPLES[index].source);
    ui->ed.cursor = 0;
    ui->ed.scroll_line = 0;
    ui->ed.hscroll = 0;
    ui->example = index + 1;
    ui->dirty = 0;
    ui->show_help = 0;
    ui->focus = 0;
    ui->menu = 0;
}

static void ui_compile(Ui *ui);
static void ui_exec(Ui *ui);

static void ui_open_example(Ui *ui, int index) {
    if (index < 0 || index >= EXAMPLE_COUNT) return;
    ui_load_example(ui, index);
    if (EXAMPLES[index].program)
        ui_exec(ui);
    else
        ui_compile(ui);
    ui_message(ui, MSG_INFO, "приклад %d · %s", index + 1, EXAMPLES[index].name);
}

static void ui_set_error(Ui *ui, const Err *err) {
    ui->error = *err;
    ui->has_error = 1;
    if (ui->has_score) score_free(&ui->score);
    ui->has_score = 0;
    buf_clear(&ui->output);
    buf_printf(&ui->output, "Помилка Chime [рядок %d]: %s\n", err->line,
               err->msg);
    ui->output_scroll = 0;
    ui_message(ui, MSG_ERROR, "помилка в рядку %d · %s", err->line, err->msg);
}

static void ui_compile(Ui *ui) {
    const char *source = buf_cstr(&ui->ed.text);
    if (str_blank(source)) {
        buf_clear(&ui->output);
        if (ui->has_score) score_free(&ui->score);
        ui->has_score = 0;
        ui->has_error = 0;
        err_clear(&ui->error);
        ui->dirty = 0;
        ui_message(ui, MSG_INFO,
                   "немає партитури · відкрийте приклад або напишіть код");
        return;
    }
    Score score;
    Err err;
    err_clear(&err);
    if (compile_score(source, &score, &err, NULL) == 0) {
        if (ui->has_score) score_free(&ui->score);
        ui->score = score;
        ui->has_score = 1;
        if (ui->has_error) {
            ui->has_error = 0;
            err_clear(&ui->error);
        }
        Buf rendered;
        buf_init(&rendered);
        score_render_text(&score, &rendered);
        buf_clear(&ui->output);
        buf_puts(&ui->output, buf_cstr(&rendered));
        buf_free(&rendered);
        ui->output_scroll = 0;
        ui->dirty = 0;
        ui_message(ui, MSG_OK, "партитуру виконано · %zu подій",
                   score.event_len);
    } else {
        score_free(&score);
        ui_set_error(ui, &err);
    }
}

static void ui_exec(Ui *ui) {
    const char *source = buf_cstr(&ui->ed.text);
    Buf log;
    buf_init(&log);
    Score score;
    score_init(&score);
    int has_score = 0;
    Err err;
    err_clear(&err);
    if (run_program(source, &log, &score, &has_score, &err) != 0) {
        score_free(&score);
        buf_free(&log);
        ui_set_error(ui, &err);
        return;
    }
    buf_clear(&ui->output);
    if (log.len > 0) buf_puts(&ui->output, buf_cstr(&log));
    if (has_score) {
        if (ui->output.len > 0) buf_putc(&ui->output, '\n');
        score_render_text(&score, &ui->output);
    }
    if (ui->output.len == 0) {
        buf_puts(&ui->output, "програму виконано без виводу\n");
    }
    if (ui->has_score) score_free(&ui->score);
    if (has_score) {
        ui->score = score;
        ui->has_score = 1;
    } else {
        score_init(&ui->score);
        ui->has_score = 0;
    }
    ui->output_scroll = 0;
    ui->has_error = 0;
    err_clear(&ui->error);
    ui_message(ui, MSG_OK, "програму виконано · %zu рядків виводу",
               grid_text_lines(buf_cstr(&ui->output)));
    buf_free(&log);
}

static void ui_new_song(Ui *ui) {
    snapshots_clear(ui->undo, &ui->undo_len);
    snapshots_clear(ui->redo, &ui->redo_len);
    buf_clear(&ui->ed.text);
    ui->ed.cursor = 0;
    ui->ed.scroll_line = 0;
    ui->ed.hscroll = 0;
    ui->example = 0;
    ui->dirty = 1;
    ui->show_help = 0;
    ui->focus = 0;
    buf_clear(&ui->output);
    if (ui->has_score) score_free(&ui->score);
    ui->has_score = 0;
    ui->has_error = 0;
    err_clear(&ui->error);
    ui_message(ui, MSG_INFO, "нова партитура · почніть з `темпо`");
}

static void ui_clear_output(Ui *ui) {
    buf_clear(&ui->output);
    ui->output_scroll = 0;
    ui->has_error = 0;
    ui_message(ui, MSG_INFO, "вивід очищено");
}

static void ui_start(Ui *ui) {
    memset(ui, 0, sizeof(*ui));
    buf_init(&ui->ed.text);
    buf_init(&ui->output);
    buf_init(&ui->message);
    score_init(&ui->score);
    err_clear(&ui->error);
    ui->width = DEFAULT_WIDTH;
    ui->height = DEFAULT_HEIGHT;
    ui->focus = 0;
    ui_open_example(ui, 0);
    ui_message(ui, MSG_INFO,
               "готово · ^R грати, ^E виконати, F1 довідка, ^Q вийти");
}

static void ui_free(Ui *ui) {
    buf_free(&ui->ed.text);
    buf_free(&ui->output);
    buf_free(&ui->message);
    if (ui->has_score) score_free(&ui->score);
    ui->has_score = 0;
    snapshots_clear(ui->undo, &ui->undo_len);
    snapshots_clear(ui->redo, &ui->redo_len);
}

/* ========================================================================= */
/* МАЛЮВАННЯ ІНТЕРФЕЙСУ                                                      */
/* ========================================================================= */

static int text_width(const char *text) {
    size_t n = strlen(text);
    size_t i = 0;
    int width = 0;
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        width += cp == '\t' ? 2 : cp_width(cp);
        i += (size_t)step;
    }
    return width;
}

static int kw_n(const char *text, size_t n, const char *word) {
    size_t i = 0;
    size_t j = 0;
    size_t wn = strlen(word);
    while (i < n && j < wn) {
        uint32_t ca = 0;
        uint32_t cb = 0;
        int sa = u8_decode(text + i, n - i, &ca);
        int sb = u8_decode(word + j, wn - j, &cb);
        if (cp_lower(ca) != cp_lower(cb)) return 0;
        i += (size_t)sa;
        j += (size_t)sb;
    }
    return i == n && j == wn;
}

static int is_highlight_keyword_n(const char *text, size_t n) {
    static const char *words[] = {
        "темпо", "доріжка", "ноти", "тривалість", "гучність", "нехай",
        "грати", "якщо", "інакше", "поки", "функція", "повернути",
        "друк", "перервати", "продовжити", "пауза"};
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (kw_n(text, n, words[i])) return 1;
    }
    return 0;
}

static int is_note_word_n(const char *text, size_t n) {
    if (n == 0) return 0;
    uint32_t cp = 0;
    int step = u8_decode(text, n, &cp);
    char letter = cp < 128 ? (char)toupper((int)cp) : 0;
    if (!(letter >= 'A' && letter <= 'G')) return 0;
    size_t i = (size_t)step;
    if (i < n && (text[i] == '#' || text[i] == 'b')) i++;
    if (i >= n || text[i] < '0' || text[i] > '8') return 0;
    i++;
    return i == n;
}

static void draw_source_line(Grid *grid, int x, int y, int limit,
                             const char *line, size_t len, size_t abs_base,
                             int hscroll, size_t cursor, int show_cursor) {
    Style cursor_style = st_both(RGB_BG, RGB_GOLD);
    cursor_style.bold = 1;
    int col = 0;
    size_t p = 0;
    while (p < len) {
        size_t span_start = p;
        size_t span_end;
        Style span_style = st(RGB_INK);
        unsigned char c = (unsigned char)line[p];
        if (c == '/' && p + 1 < len && line[p + 1] == '/') {
            span_end = len;
            p = len;
            span_style = st(RGB_GREY);
            span_style.dim = 1;
        } else if (c == '"') {
            p++;
            while (p < len && line[p] != '"') {
                if (line[p] == '\\' && p + 1 < len)
                    p += 2;
                else
                    p++;
            }
            if (p < len) p++;
            span_end = p;
            span_style = st(RGB_GREEN);
        } else if (isdigit(c) ||
                   (c == '.' && p + 1 < len &&
                    isdigit((unsigned char)line[p + 1]))) {
            p++;
            while (p < len &&
                   (isdigit((unsigned char)line[p]) || line[p] == '.'))
                p++;
            span_end = p;
            span_style = st(RGB_BLUE);
        } else {
            uint32_t cp = 0;
            int step = u8_decode(line + p, len - p, &cp);
            if (cp_is_ident_start(cp)) {
                p += (size_t)step;
                while (p < len) {
                    uint32_t next = 0;
                    int ns = u8_decode(line + p, len - p, &next);
                    if (!cp_is_ident_continue(next)) break;
                    p += (size_t)ns;
                }
                span_end = p;
                if (is_highlight_keyword_n(line + span_start,
                                           span_end - span_start)) {
                    span_style = st_bold(RGB_GOLD);
                } else if (is_note_word_n(line + span_start,
                                           span_end - span_start)) {
                    span_style = st(RGB_PURPLE);
                }
            } else {
                p += (size_t)step;
                span_end = p;
                span_style = st(RGB_GREY);
            }
        }
        size_t i = span_start;
        while (i < span_end) {
            uint32_t cp = 0;
            int step = u8_decode(line + i, len - i, &cp);
            int width = cp == '\t' ? 2 : cp_width(cp);
            if (width == 0) {
                i += (size_t)step;
                continue;
            }
            int screen_x = x + (col - hscroll);
            if (col >= hscroll && screen_x >= x && screen_x + width <= limit) {
                Style use = span_style;
                if (show_cursor && abs_base + i == cursor) use = cursor_style;
                if (cp == '\t') {
                    for (int k = 0; k < width; k++) {
                        grid_put(grid, screen_x + k, y, " ", use);
                    }
                } else {
                    grid_put_cp(grid, screen_x, y, cp, use);
                }
            }
            col += width;
            i += (size_t)step;
        }
    }
    if (show_cursor && cursor == abs_base + len) {
        int screen_x = x + (col - hscroll);
        if (screen_x >= x && screen_x < limit) {
            grid_put(grid, screen_x, y, " ", cursor_style);
        }
    }
}

static void draw_panel(Grid *grid, Rect rect, const char *title, int focused) {
    Style border = st(focused ? RGB_GOLD : RGB_GREY);
    grid_draw_box(grid, rect, title, border, focused ? RGB_GOLD : RGB_GREY);
}

static void draw_editor_panel(Ui *ui, Grid *grid, Rect box) {
    char title[160];
    if (box.w >= 34) {
        snprintf(title, sizeof(title), "ПАРТИТУРА%s%s",
                 ui->dirty ? " ●" : "", ui->example ? " · приклад" : "");
    } else {
        snprintf(title, sizeof(title), "ПАРТИТУРА%s", ui->dirty ? " ●" : "");
    }
    draw_panel(grid, box, title, ui->focus == 0);
    if (box.w < 6 || box.h < 4) return;

    Editor *ed = &ui->ed;
    int inner_x = box.x + 2;
    int inner_y = box.y + 2;
    int inner_w = box.w - 4;
    int inner_h = box.h - 3;
    if (inner_w < 4 || inner_h < 1) return;

    int total_lines = ed_line_count(ed);
    int digits = 1;
    int probe = total_lines;
    while (probe >= 10) {
        digits++;
        probe /= 10;
    }
    int gutter = digits + 1;
    int content_w = inner_w - gutter;
    if (content_w < 1) return;

    int cursor_line = ed_line_index(ed, ed->cursor);
    if (cursor_line < ed->scroll_line) ed->scroll_line = cursor_line;
    if (cursor_line >= ed->scroll_line + inner_h)
        ed->scroll_line = cursor_line - inner_h + 1;
    if (ed->scroll_line < 0) ed->scroll_line = 0;

    size_t line_start = 0;
    for (int i = 0; i < ed->scroll_line && line_start < ed->text.len; i++) {
        line_start = ed_line_end(ed, line_start);
        if (line_start < ed->text.len) line_start++;
    }
    size_t cursor_line_start = ed_line_start(ed, ed->cursor);
    int cursor_col = ed_display_col(ed, cursor_line_start, ed->cursor);
    if (cursor_col < ed->hscroll) ed->hscroll = cursor_col;
    if (cursor_col >= ed->hscroll + content_w)
        ed->hscroll = cursor_col - content_w + 1;
    if (ed->hscroll < 0) ed->hscroll = 0;

    for (int row = 0; row < inner_h; row++) {
        if (line_start > ed->text.len) break;
        size_t line_end = ed_line_end(ed, line_start);
        int line_no = ed->scroll_line + row + 1;
        char number[16];
        snprintf(number, sizeof(number), "%d", line_no);
        int number_w = (int)strlen(number);
        int nx = inner_x + digits - number_w;
        grid_text(grid, nx, inner_y + row, number,
                  st(line_no == cursor_line + 1 ? RGB_GOLD : RGB_GREY));
        draw_source_line(grid, inner_x + gutter, inner_y + row,
                         inner_x + inner_w, ed->text.data + line_start,
                         line_end - line_start, line_start, ed->hscroll,
                         ed->cursor, ui->focus == 0);
        if (line_start == ed->text.len) break;
        line_start = line_end + 1;
    }
}

static void draw_output_line(Grid *grid, int x, int y, int limit,
                             const char *line, size_t len) {
    const char *sep = NULL;
    for (size_t i = 0; i + 2 < len; i++) {
        if (line[i] == ' ' && line[i + 1] == '|' && line[i + 2] == ' ') {
            sep = line + i;
            break;
        }
    }
    if (sep && sep > line) {
        size_t track_len = (size_t)(sep - line);
        Buf track;
        buf_init(&track);
        buf_append_n(&track, line, track_len);
        buf_cstr(&track);
        Style track_style = st(RGB_GOLD);
        grid_text_in(grid, rect_new(x, y, limit - x, 1), x, y, track.data,
                     track_style);
        int offset = text_width(track.data);
        Buf rest;
        buf_init(&rest);
        buf_append_n(&rest, sep, len - track_len);
        buf_cstr(&rest);
        grid_text_in(grid, rect_new(x, y, limit - x, 1), x + offset, y,
                     rest.data, st(RGB_INK));
        buf_free(&track);
        buf_free(&rest);
    } else {
        Buf text;
        buf_init(&text);
        buf_append_n(&text, line, len);
        buf_cstr(&text);
        grid_text_in(grid, rect_new(x, y, limit - x, 1), x, y, text.data,
                     st(RGB_INK));
        buf_free(&text);
    }
}

static void clamp_output_scroll(Ui *ui, int visible) {
    int lines = grid_text_lines(buf_cstr(&ui->output));
    int max_scroll = lines - visible;
    if (max_scroll < 0) max_scroll = 0;
    if (ui->output_scroll > max_scroll) ui->output_scroll = max_scroll;
    if (ui->output_scroll < 0) ui->output_scroll = 0;
}

static void draw_output_panel(Ui *ui, Grid *grid, Rect box) {
    char title[160];
    if (box.w >= 28)
        snprintf(title, sizeof(title), "ВИВІД · %s",
                 ui->has_score ? "ПОДІЇ" : "ТЕКСТ");
    else
        snprintf(title, sizeof(title), "ВИВІД");
    draw_panel(grid, box, title, ui->focus == 1);
    if (box.w < 6 || box.h < 4) return;
    int inner_x = box.x + 2;
    int inner_y = box.y + 2;
    int inner_w = box.w - 4;
    int inner_h = box.h - 3;
    if (inner_w < 2 || inner_h < 1) return;

    const char *text = buf_cstr(&ui->output);
    clamp_output_scroll(ui, inner_h);
    if (text[0] == '\0') {
        grid_text(grid, inner_x, inner_y, "порожньо · ^R грати", st(RGB_GREY));
        return;
    }
    int line_no = 0;
    const char *p = text;
    while (*p && line_no < ui->output_scroll) {
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
        line_no++;
    }
    for (int row = 0; row < inner_h && *p; row++) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        draw_output_line(grid, inner_x, inner_y + row, inner_x + inner_w, p,
                         len);
        if (!nl) break;
        p = nl + 1;
    }
}

static void draw_help_panel(Ui *ui, Grid *grid, Rect box) {
    draw_panel(grid, box, "ДОВІДКА · F1 закрити", 1);
    if (box.w < 6 || box.h < 4) return;
    Rect inner = rect_new(box.x + 2, box.y + 2, box.w - 4, box.h - 3);
    int lines = grid_text_lines(HELP_TEXT);
    int max_scroll = lines - inner.h;
    if (max_scroll < 0) max_scroll = 0;
    if (ui->help_scroll > max_scroll) ui->help_scroll = max_scroll;
    if (ui->help_scroll < 0) ui->help_scroll = 0;
    grid_block(grid, inner, HELP_TEXT, st(RGB_INK), ui->help_scroll);
}

static void draw_header(Ui *ui, Grid *grid, int w) {
    grid_fill(grid, rect_new(0, 0, w, 1), style_on(RGB_PANEL));
    grid_text(grid, 1, 0, "♪ CHIME", st_bold(RGB_GOLD));
    if (w >= 52) {
        grid_text(grid, 10, 0, "ТЕРМІНАЛ ПАРТИТУР", st(RGB_GREY));
    }
    char right[160];
    if (ui->example && ui->has_score) {
        snprintf(right, sizeof(right), "приклад %d · %zu подій", ui->example,
                 ui->score.event_len);
    } else if (ui->example) {
        snprintf(right, sizeof(right), "приклад %d · %zu рядків", ui->example,
                 (size_t)grid_text_lines(buf_cstr(&ui->ed.text)));
    } else {
        snprintf(right, sizeof(right), "вільна партитура · %zu рядків",
                 (size_t)grid_text_lines(buf_cstr(&ui->ed.text)));
    }
    int right_w = text_width(right);
    if (right_w + 2 < w) {
        grid_text(grid, w - right_w - 2, 0, right, st(RGB_GOLD));
    }
    grid_fill(grid, rect_new(0, 1, w, 1), style_on(RGB_BG));
    for (int x = 0; x < w; x++) {
        grid_put(grid, x, 1, "─", st(RGB_GREY));
    }
    if (w > 20) {
        char label[64];
        snprintf(label, sizeof(label), " %s ",
                 ui->show_help ? "довідка" : "партитура");
        grid_text(grid, 2, 1, label, st_bold(RGB_GOLD));
    }
}

static void draw_footer(Ui *ui, Grid *grid, int w, int h) {
    int msg_row = h - 2;
    int hint_row = h - 1;
    grid_fill(grid, rect_new(0, msg_row, w, 1), style_on(RGB_PANEL));
    Rgb color = RGB_INK;
    if (ui->msg_kind == MSG_OK) color = RGB_GREEN;
    if (ui->msg_kind == MSG_ERROR) color = RGB_RED;
    const char *message = buf_cstr(&ui->message);
    if (message[0] == '\0') message = "готово";
    grid_text_in(grid, rect_new(2, msg_row, w - 4, 1), 2, msg_row, message,
                 st(color));
    if (ui->has_error) {
        char lineinfo[64];
        snprintf(lineinfo, sizeof(lineinfo), "рядок %d", ui->error.line);
        int lw = text_width(lineinfo);
        if (w > lw + 4) {
            grid_text(grid, w - lw - 2, msg_row, lineinfo, st(RGB_RED));
        }
    }

    grid_fill(grid, rect_new(0, hint_row, w, 1), style_on(RGB_PANEL2));
    const char *hints =
        "^R грати  ^E виконати  ^O приклад  F1 довідка  ^Q вийти";
    grid_text_in(grid, rect_new(1, hint_row, w - 2, 1), 1, hint_row, hints,
                 st(RGB_GREY));
    if (w > 46) {
        Editor *ed = &ui->ed;
        char pos[64];
        size_t ls = ed_line_start(ed, ed->cursor);
        int col = ed_display_col(ed, ls, ed->cursor);
        snprintf(pos, sizeof(pos), "рядок %d:%d",
                 ed_line_index(ed, ed->cursor) + 1, col + 1);
        int pw = text_width(pos);
        if (w > pw + 2) {
            grid_text(grid, w - pw - 2, hint_row, pos, st(RGB_GOLD));
        }
    }
}

static void draw_example_menu(Ui *ui, Grid *grid, int w, int h) {
    int box_w = w - 8;
    if (box_w > 52) box_w = 52;
    if (box_w < 24) box_w = w - 2;
    int box_h = EXAMPLE_COUNT + 5;
    if (box_h > h - 2) box_h = h - 2;
    if (box_h < 5) return;
    int x = (w - box_w) / 2;
    int y = (h - box_h) / 2;
    grid_fill(grid, rect_new(x, y, box_w, box_h), style_on(RGB_BG));
    grid_draw_box(grid, rect_new(x, y, box_w, box_h), "ПРИКЛАДИ",
                  st(RGB_GOLD), RGB_GOLD);
    int row = y + 2;
    for (int i = 0; i < EXAMPLE_COUNT && row < y + box_h - 2; i++, row++) {
        char item[160];
        snprintf(item, sizeof(item), " %d  %s", i + 1, EXAMPLES[i].name);
        if (i == ui->menu_sel) {
            grid_fill(grid, rect_new(x + 2, row, box_w - 4, 1),
                      style_on(RGB_GOLD));
            grid_text(grid, x + 2, row, item, st_both(RGB_BG, RGB_GOLD));
        } else {
            grid_text(grid, x + 2, row, item, st(RGB_INK));
        }
    }
    grid_text(grid, x + 2, y + box_h - 2,
              "Enter — відкрити · Esc — скасувати", st(RGB_GREY));
}

static void ui_draw(Ui *ui, Grid *grid) {
    int w = ui->width;
    int h = ui->height;
    ui->width = w;
    ui->height = h;
    grid_fill(grid, rect_new(0, 0, w, h), style_on(RGB_BG));

    if (w < MIN_WIDTH || h < MIN_HEIGHT) {
        grid_text(grid, 0, 0, "вікно замале", st(RGB_RED));
        return;
    }

    draw_header(ui, grid, w);
    int body_y = 2;
    int body_h = h - 4;
    if (body_h >= 3) {
        if (ui->show_help) {
            draw_help_panel(ui, grid, rect_new(0, body_y, w, body_h));
        } else if (w >= 76) {
            int left_w = w * 52 / 100;
            if (left_w < 36) left_w = 36;
            if (left_w > w - 28) left_w = w - 28;
            draw_editor_panel(ui, grid, rect_new(0, body_y, left_w, body_h));
            draw_output_panel(ui, grid,
                              rect_new(left_w, body_y, w - left_w, body_h));
        } else if (w >= 44) {
            if (ui->focus == 0) {
                draw_editor_panel(ui, grid, rect_new(0, body_y, w, body_h));
            } else {
                draw_output_panel(ui, grid, rect_new(0, body_y, w, body_h));
            }
        } else {
            if (ui->focus == 0) {
                draw_editor_panel(ui, grid, rect_new(0, body_y, w, body_h));
            } else {
                draw_output_panel(ui, grid, rect_new(0, body_y, w, body_h));
            }
        }
    }
    draw_footer(ui, grid, w, h);
    if (ui->menu) draw_example_menu(ui, grid, w, h);
}

/* ========================================================================= */
/* ВВЕДЕННЯ З КЛАВІАТУРИ                                                     */
/* ========================================================================= */

typedef enum {
    KEY_NONE,
    KEY_CHAR,
    KEY_ENTER,
    KEY_TAB,
    KEY_BACKSPACE,
    KEY_DELETE,
    KEY_ESC,
    KEY_UP,
    KEY_DOWN,
    KEY_LEFT,
    KEY_RIGHT,
    KEY_HOME,
    KEY_END,
    KEY_PGUP,
    KEY_PGDN,
    KEY_F1,
    KEY_CTRL
} KeyCode;

typedef struct {
    KeyCode code;
    char bytes[8];
    int len;
    int ctrl;
} Key;

static void key_reset(Key *key) {
    memset(key, 0, sizeof(*key));
    key->code = KEY_NONE;
}

static int read_byte_timeout(int timeout_ms, unsigned char *out) {
    struct pollfd pfd;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    for (;;) {
        int ready = poll(&pfd, 1, timeout_ms);
        if (ready < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (ready == 0) return 0;
        ssize_t n = read(STDIN_FILENO, out, 1);
        if (n == 1) return 1;
        if (n < 0 && errno == EINTR) continue;
        return 0;
    }
}

static KeyCode escape_sequence_code(const char *seq, int len) {
    if (len == 2 && seq[0] == 'O') {
        if (seq[1] == 'P') return KEY_F1;
        if (seq[1] == 'H') return KEY_HOME;
        if (seq[1] == 'F') return KEY_END;
        return KEY_NONE;
    }
    if (len >= 2 && seq[0] == '[') {
        char last = seq[len - 1];
        if (last == 'A') return KEY_UP;
        if (last == 'B') return KEY_DOWN;
        if (last == 'C') return KEY_RIGHT;
        if (last == 'D') return KEY_LEFT;
        if (last == 'H') return KEY_HOME;
        if (last == 'F') return KEY_END;
        if (last == 'Z') return KEY_TAB;
        if (last == '~') {
            int number = 0;
            for (int i = 1; i < len - 1; i++) {
                if (seq[i] >= '0' && seq[i] <= '9')
                    number = number * 10 + (seq[i] - '0');
            }
            if (number == 1 || number == 7) return KEY_HOME;
            if (number == 4 || number == 8) return KEY_END;
            if (number == 3) return KEY_DELETE;
            if (number == 5) return KEY_PGUP;
            if (number == 6) return KEY_PGDN;
            if (number == 11) return KEY_F1;
        }
    }
    return KEY_NONE;
}

static int read_key(Key *key) {
    key_reset(key);
    unsigned char b = 0;
    if (!read_byte_timeout(-1, &b)) return 0;
    if (b == 0x1B) {
        unsigned char next = 0;
        if (!read_byte_timeout(30, &next)) {
            key->code = KEY_ESC;
            return 1;
        }
        if (next != '[' && next != 'O') {
            key->code = KEY_ESC;
            return 1;
        }
        char seq[8];
        int len = 0;
        seq[len++] = (char)next;
        while (len < (int)sizeof(seq)) {
            unsigned char ch = 0;
            if (!read_byte_timeout(30, &ch)) break;
            seq[len++] = (char)ch;
            if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                ch == '~')
                break;
        }
        key->code = escape_sequence_code(seq, len);
        return 1;
    }
    if (b == 0x09) {
        key->code = KEY_TAB;
        return 1;
    }
    if (b == 0x0A || b == 0x0D) {
        key->code = KEY_ENTER;
        return 1;
    }
    if (b == 0x7F || b == 0x08) {
        key->code = KEY_BACKSPACE;
        return 1;
    }
    if (b < 0x20) {
        key->code = KEY_CTRL;
        key->ctrl = b;
        return 1;
    }
    if (b < 0x80) {
        key->code = KEY_CHAR;
        key->bytes[0] = (char)b;
        key->len = 1;
        return 1;
    }
    int need = 0;
    if ((b & 0xE0) == 0xC0)
        need = 1;
    else if ((b & 0xF0) == 0xE0)
        need = 2;
    else if ((b & 0xF8) == 0xF0)
        need = 3;
    else
        return 1;
    key->bytes[0] = (char)b;
    key->len = 1;
    for (int i = 0; i < need; i++) {
        unsigned char cont = 0;
        if (!read_byte_timeout(50, &cont)) return 1;
        key->bytes[key->len++] = (char)cont;
    }
    key->code = KEY_CHAR;
    return 1;
}

static int page_rows(const Ui *ui) {
    int rows = ui->height - 8;
    if (rows < 1) rows = 1;
    return rows;
}

static void menu_open(Ui *ui) {
    ui->menu = 1;
    ui->menu_sel = ui->example > 0 ? ui->example - 1 : 0;
    if (ui->menu_sel < 0) ui->menu_sel = 0;
    if (ui->menu_sel >= EXAMPLE_COUNT) ui->menu_sel = EXAMPLE_COUNT - 1;
}

static void menu_accept(Ui *ui) {
    int index = ui->menu_sel;
    ui->menu = 0;
    ui_open_example(ui, index);
}

static void ui_handle_menu_key(Ui *ui, Key *key) {
    if (key->code == KEY_ESC) {
        ui->menu = 0;
        return;
    }
    if (key->code == KEY_UP) {
        ui->menu_sel = (ui->menu_sel + EXAMPLE_COUNT - 1) % EXAMPLE_COUNT;
        return;
    }
    if (key->code == KEY_DOWN) {
        ui->menu_sel = (ui->menu_sel + 1) % EXAMPLE_COUNT;
        return;
    }
    if (key->code == KEY_ENTER) {
        menu_accept(ui);
        return;
    }
    if (key->code == KEY_CHAR && key->len == 1 && key->bytes[0] >= '1' &&
        key->bytes[0] <= '9') {
        int index = key->bytes[0] - '1';
        if (index >= 0 && index < EXAMPLE_COUNT) {
            ui->menu_sel = index;
            menu_accept(ui);
        }
    }
}

static void ui_handle_key(Ui *ui, Key *key) {
    if (key->code == KEY_CTRL && (key->ctrl == 0x03 || key->ctrl == 0x11)) {
        ui->quit = 1;
        return;
    }
    if (ui->menu) {
        ui_handle_menu_key(ui, key);
        return;
    }
    if (key->code == KEY_CTRL) {
        switch (key->ctrl) {
            case 0x12: /* ^R */
                ui_compile(ui);
                return;
            case 0x05: /* ^E */
                ui_exec(ui);
                return;
            case 0x0F: /* ^O */
                menu_open(ui);
                return;
            case 0x0C: /* ^L */
                ui_clear_output(ui);
                return;
            case 0x0E: /* ^N */
                ui_new_song(ui);
                return;
            case 0x1A: /* ^Z */
                ui_undo(ui);
                return;
            case 0x19: /* ^Y */
                ui_redo(ui);
                return;
            default:
                return;
        }
    }
    if (key->code == KEY_F1) {
        ui->show_help = !ui->show_help;
        ui->help_scroll = 0;
        return;
    }
    if (ui->show_help) {
        int page = page_rows(ui);
        if (key->code == KEY_UP)
            ui->help_scroll--;
        else if (key->code == KEY_DOWN)
            ui->help_scroll++;
        else if (key->code == KEY_PGUP)
            ui->help_scroll -= page;
        else if (key->code == KEY_PGDN)
            ui->help_scroll += page;
        else if (key->code == KEY_HOME)
            ui->help_scroll = 0;
        else if (key->code == KEY_END)
            ui->help_scroll = grid_text_lines(HELP_TEXT);
        else if (key->code == KEY_ESC)
            ui->show_help = 0;
        if (ui->help_scroll < 0) ui->help_scroll = 0;
        return;
    }
    if (key->code == KEY_ESC) {
        buf_clear(&ui->message);
        ui->msg_kind = MSG_INFO;
        return;
    }
    if (key->code == KEY_TAB) {
        ui->focus = ui->focus == 0 ? 1 : 0;
        return;
    }
    if (ui->focus == 1) {
        int page = page_rows(ui);
        int visible = ui->height - 8;
        if (visible < 1) visible = 1;
        int lines = grid_text_lines(buf_cstr(&ui->output));
        int max_scroll = lines - visible;
        if (max_scroll < 0) max_scroll = 0;
        if (key->code == KEY_UP)
            ui->output_scroll--;
        else if (key->code == KEY_DOWN)
            ui->output_scroll++;
        else if (key->code == KEY_PGUP)
            ui->output_scroll -= page;
        else if (key->code == KEY_PGDN)
            ui->output_scroll += page;
        else if (key->code == KEY_HOME)
            ui->output_scroll = 0;
        else if (key->code == KEY_END)
            ui->output_scroll = max_scroll;
        else if (key->code == KEY_CHAR || key->code == KEY_ENTER ||
                 key->code == KEY_BACKSPACE) {
            ui->focus = 0;
        } else {
            return;
        }
        if (ui->output_scroll > max_scroll) ui->output_scroll = max_scroll;
        if (ui->output_scroll < 0) ui->output_scroll = 0;
        if (key->code != KEY_CHAR && key->code != KEY_ENTER &&
            key->code != KEY_BACKSPACE)
            return;
    }
    Editor *ed = &ui->ed;
    switch (key->code) {
        case KEY_LEFT:
            ed_move_horizontal(ed, -1);
            return;
        case KEY_RIGHT:
            ed_move_horizontal(ed, 1);
            return;
        case KEY_UP:
            ed_move_vertical(ed, -1);
            return;
        case KEY_DOWN:
            ed_move_vertical(ed, 1);
            return;
        case KEY_HOME:
            ed_home(ed);
            return;
        case KEY_END:
            ed_end(ed);
            return;
        case KEY_PGUP:
            ed_page(ed, -1, page_rows(ui));
            return;
        case KEY_PGDN:
            ed_page(ed, 1, page_rows(ui));
            return;
        case KEY_BACKSPACE:
            if (ed->cursor > 0) {
                ui_edit_begin(ui);
                ed_backspace(ed);
            }
            return;
        case KEY_DELETE:
            if (ed->cursor < ed->text.len) {
                ui_edit_begin(ui);
                ed_delete(ed);
            }
            return;
        case KEY_ENTER:
            ui_edit_begin(ui);
            ed_insert(ed, "\n", 1);
            return;
        case KEY_CHAR:
            if (key->len > 0) {
                ui_edit_begin(ui);
                ed_insert(ed, key->bytes, (size_t)key->len);
            }
            return;
        default:
            return;
    }
}

/* ========================================================================= */
/* ТЕРМІНАЛ                                                                  */
/* ========================================================================= */

static struct termios g_saved_termios;
static int g_terminal_raw = 0;
static volatile sig_atomic_t g_resized = 0;
static int g_resize_fd[2] = {-1, -1};

static void terminal_emergency_restore(void) {
    static const char reset[] = "\x1b[0m\x1b[?25h\x1b[?1049l";
    ssize_t ignored = write(STDOUT_FILENO, reset, sizeof(reset) - 1);
    (void)ignored;
    if (g_terminal_raw) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_saved_termios);
        g_terminal_raw = 0;
    }
}

static void on_terminal_signal(int sig) {
    terminal_emergency_restore();
    _exit(128 + sig);
}

static void on_resize(int sig) {
    (void)sig;
    g_resized = 1;
    if (g_resize_fd[1] >= 0) {
        char byte = 1;
        ssize_t ignored = write(g_resize_fd[1], &byte, 1);
        (void)ignored;
    }
}

static int wait_for_event(void) {
    if (g_resize_fd[0] < 0) return 2;
    struct pollfd fds[2];
    fds[0].fd = STDIN_FILENO;
    fds[0].events = POLLIN;
    fds[0].revents = 0;
    fds[1].fd = g_resize_fd[0];
    fds[1].events = POLLIN;
    fds[1].revents = 0;
    for (;;) {
        int ready = poll(fds, 2, -1);
        if (ready < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (ready == 0) return 2;
        if (fds[1].revents & POLLIN) {
            char drain[64];
            while (read(g_resize_fd[0], drain, sizeof(drain)) > 0) {
            }
            g_resized = 1;
            if (!(fds[0].revents & POLLIN)) return 1;
            return 2;
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
            return 2;
    }
}

static int terminal_size(int *cols, int *rows) {
    struct winsize size;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0 &&
        size.ws_row > 0) {
        *cols = size.ws_col;
        *rows = size.ws_row;
        return 1;
    }
    return 0;
}

static int interactive_terminal(void) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return 0;
    const char *term = getenv("TERM");
    return term && strcmp(term, "dumb") != 0;
}

static int clamp_int(int value, int min, int max) {
    if (value < min) return min;
    if (value > max) return max;
    return value;
}

static void terminal_enter(void) {
    if (tcgetattr(STDIN_FILENO, &g_saved_termios) == 0) {
        struct termios raw = g_saved_termios;
        raw.c_iflag &= ~(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
        raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
        raw.c_cflag |= CS8;
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == 0) {
            g_terminal_raw = 1;
        }
    }
    atexit(terminal_emergency_restore);
    signal(SIGINT, on_terminal_signal);
    signal(SIGTERM, on_terminal_signal);
    signal(SIGHUP, on_terminal_signal);
    if (pipe(g_resize_fd) == 0) {
        int flags = fcntl(g_resize_fd[0], F_GETFL, 0);
        if (flags >= 0)
            fcntl(g_resize_fd[0], F_SETFL, flags | O_NONBLOCK);
        flags = fcntl(g_resize_fd[1], F_GETFL, 0);
        if (flags >= 0)
            fcntl(g_resize_fd[1], F_SETFL, flags | O_NONBLOCK);
    } else {
        g_resize_fd[0] = -1;
        g_resize_fd[1] = -1;
    }
    signal(SIGWINCH, on_resize);
    fputs("\x1b[?1049h\x1b[?25l\x1b[2J\x1b[H", stdout);
    fflush(stdout);
}

static void terminal_leave(void) {
    terminal_emergency_restore();
    if (g_resize_fd[0] >= 0) close(g_resize_fd[0]);
    if (g_resize_fd[1] >= 0) close(g_resize_fd[1]);
    g_resize_fd[0] = -1;
    g_resize_fd[1] = -1;
    fflush(stdout);
}

static int run_tui(int has_width, int width, int has_height, int height) {
    Ui ui;
    ui_start(&ui);
    terminal_enter();
    int cols = 100;
    int rows = 30;
    if (terminal_size(&cols, &rows)) {
        ui.width = clamp_int(cols, MIN_WIDTH, MAX_WIDTH);
        ui.height = clamp_int(rows, MIN_HEIGHT, MAX_HEIGHT);
    }
    if (has_width) ui.width = clamp_int(width, MIN_WIDTH, MAX_WIDTH);
    if (has_height) ui.height = clamp_int(height, MIN_HEIGHT, MAX_HEIGHT);
    int running = 1;
    while (running && !ui.quit) {
        if (g_resized) {
            g_resized = 0;
            if (terminal_size(&cols, &rows)) {
                ui.width = clamp_int(cols, MIN_WIDTH, MAX_WIDTH);
                ui.height = clamp_int(rows, MIN_HEIGHT, MAX_HEIGHT);
            }
            if (has_width) ui.width = clamp_int(width, MIN_WIDTH, MAX_WIDTH);
            if (has_height) ui.height = clamp_int(height, MIN_HEIGHT, MAX_HEIGHT);
            fputs("\x1b[2J", stdout);
        }
        Grid grid;
        grid_init(&grid, ui.width, ui.height);
        ui_draw(&ui, &grid);
        fputs("\x1b[H", stdout);
        grid_write_ansi(&grid, stdout);
        fflush(stdout);
        grid_free(&grid);
        int event = wait_for_event();
        if (event == 0) break;
        if (event == 1) continue;
        Key key;
        if (!read_key(&key)) break;
        ui_handle_key(&ui, &key);
    }
    terminal_leave();
    ui_free(&ui);
    return 0;
}

/* ========================================================================= */
/* РЯДКОВИЙ РЕЖИМ (без TTY або з --dump)                                     */
/* ========================================================================= */

static void split_command(const char *text, char **word, char **rest) {
    size_t n = strlen(text);
    size_t i = 0;
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        if (!cp_is_space(cp)) break;
        i += (size_t)step;
    }
    size_t start = i;
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        if (cp_is_space(cp)) break;
        i += (size_t)step;
    }
    size_t end = i;
    *word = xmalloc(end - start + 1);
    memcpy(*word, text + start, end - start);
    (*word)[end - start] = '\0';
    while (i < n) {
        uint32_t cp = 0;
        int step = u8_decode(text + i, n - i, &cp);
        if (!cp_is_space(cp)) break;
        i += (size_t)step;
    }
    *rest = xstrdup(text + i);
}

static void ui_edit_lines(Ui *ui) {
    Buf buffer;
    buf_init(&buffer);
    ui_message(ui, MSG_INFO, "редагування · завершіть рядком :кінець");
    char *line = NULL;
    size_t cap = 0;
    int done = 0;
    while (getline(&line, &cap, stdin) >= 0) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        char *trimmed = str_trim_copy(line);
        if (str_ieq(trimmed, ":кінець") || str_ieq(trimmed, ":end")) {
            free(trimmed);
            done = 1;
            break;
        }
        free(trimmed);
        buf_puts(&buffer, line);
        buf_putc(&buffer, '\n');
    }
    free(line);
    if (!done && buffer.len == 0) {
        ui_message(ui, MSG_INFO, "редагування скасовано · немає рядків");
        buf_free(&buffer);
        return;
    }
    snapshots_clear(ui->undo, &ui->undo_len);
    snapshots_clear(ui->redo, &ui->redo_len);
    buf_free(&ui->ed.text);
    ui->ed.text = buffer;
    ui->ed.cursor = ui->ed.text.len;
    ui->ed.scroll_line = 0;
    ui->ed.hscroll = 0;
    ui->example = 0;
    ui->dirty = 1;
    ui->focus = 0;
    ui_message(ui, MSG_INFO, "партитуру оновлено · натисніть «грати»");
}

static void ui_command(Ui *ui, const char *line, int *quit) {
    char *text = str_trim_copy(line);
    if (text[0] == '\0') {
        free(text);
        return;
    }
    char *word = NULL;
    char *rest = NULL;
    split_command(text, &word, &rest);
    if (str_ieq(word, "вийти") || str_ieq(word, "exit") || str_ieq(word, "quit")) {
        *quit = 1;
    } else if (str_ieq(word, "грати") || str_ieq(word, "запустити")) {
        ui_compile(ui);
    } else if (str_ieq(word, "виконати") || str_ieq(word, "exec")) {
        ui_exec(ui);
    } else if (str_ieq(word, "приклад")) {
        if (rest[0] == '\0') {
            ui_message(ui, MSG_INFO, "вкажіть номер: приклад 1-%d",
                       EXAMPLE_COUNT);
        } else {
            char *end = NULL;
            long number = strtol(rest, &end, 10);
            if (end == rest || (end && *end != '\0')) {
                ui_message(ui, MSG_INFO, "приклад очікує число 1-%d",
                           EXAMPLE_COUNT);
            } else if (number < 1 || number > EXAMPLE_COUNT) {
                ui_message(ui, MSG_INFO, "немає прикладу %ld · доступні 1-%d",
                           number, EXAMPLE_COUNT);
            } else {
                ui_open_example(ui, (int)number - 1);
            }
        }
    } else if (str_ieq(word, "очистити")) {
        snapshots_clear(ui->undo, &ui->undo_len);
        snapshots_clear(ui->redo, &ui->redo_len);
        buf_clear(&ui->ed.text);
        ui->ed.cursor = 0;
        ui->ed.scroll_line = 0;
        ui->ed.hscroll = 0;
        ui->example = 0;
        ui->dirty = 0;
        ui->focus = 0;
        ui->show_help = 0;
        buf_clear(&ui->output);
        if (ui->has_score) score_free(&ui->score);
        ui->has_score = 0;
        ui->has_error = 0;
        err_clear(&ui->error);
        ui_message(ui, MSG_INFO,
                   "партитуру очищено · «редагувати» або «приклад N»");
    } else if (str_ieq(word, "довідка") || str_ieq(word, "help")) {
        ui->show_help = 1;
        ui->help_scroll = 0;
        ui_message(ui, MSG_INFO, "довідка · «студія» повертає редактор");
    } else if (str_ieq(word, "студія")) {
        ui->show_help = 0;
        ui->focus = 0;
        ui_message(ui, MSG_INFO, "студія · редактор і вивід");
    } else if (str_ieq(word, "вивід")) {
        ui->show_help = 0;
        ui->focus = 1;
        ui_message(ui, MSG_INFO, "вивід · повний текст партитури");
    } else if (str_ieq(word, "редагувати")) {
        ui_edit_lines(ui);
    } else if (str_ieq(word, "допомога") || str_ieq(word, "команди")) {
        ui_message(ui, MSG_INFO,
                   "грати · виконати · приклад N · очистити · довідка · "
                   "студія · вивід · редагувати · вийти");
    } else {
        ui_message(ui, MSG_ERROR,
                   "невідома команда «%s» · довідка: грати, приклад N, "
                   "очистити, довідка, редагувати, вийти",
                   word);
    }
    free(word);
    free(rest);
    free(text);
}

static void line_mode_frame(Ui *ui, int ansi) {
    Grid grid;
    grid_init(&grid, ui->width, ui->height);
    ui_draw(ui, &grid);
    if (ansi) {
        fputs("\x1b[2J", stdout);
        grid_write_ansi(&grid, stdout);
    } else {
        Buf out;
        buf_init(&out);
        grid_plain(&grid, &out);
        fwrite(out.data, 1, out.len, stdout);
        buf_free(&out);
    }
    grid_free(&grid);
    fflush(stdout);
}

static int run_line_mode(int dump, int force_ansi, int has_width, int width,
                         int has_height, int height) {
    Ui ui;
    ui_start(&ui);
    if (has_width) ui.width = clamp_int(width, MIN_WIDTH, MAX_WIDTH);
    if (has_height) ui.height = clamp_int(height, MIN_HEIGHT, MAX_HEIGHT);
    if (dump) {
        line_mode_frame(&ui, force_ansi);
        ui_free(&ui);
        return 0;
    }
    const char *term = getenv("TERM");
    int ansi = force_ansi ||
               (isatty(STDOUT_FILENO) &&
                !(term && strcmp(term, "dumb") == 0));
    char *line = NULL;
    size_t cap = 0;
    for (;;) {
        line_mode_frame(&ui, ansi);
        fputs("> ", stdout);
        fflush(stdout);
        ssize_t read = getline(&line, &cap, stdin);
        if (read < 0) break;
        char *command = str_trim_copy(line);
        if (!isatty(STDIN_FILENO)) {
            fputs(command, stdout);
            fputc('\n', stdout);
        }
        int quit = 0;
        ui_command(&ui, command, &quit);
        free(command);
        if (quit) break;
    }
    free(line);
    fputc('\n', stdout);
    ui_free(&ui);
    return 0;
}

/* ========================================================================= */
/* HTTP API                                                                  */
/* ========================================================================= */

#define MAX_HEAD (64 * 1024)
#define MAX_BODY (2 * 1024 * 1024)

typedef struct {
    char *method;
    char *path;
    unsigned char *body;
    size_t body_len;
} HttpRequest;

typedef struct {
    const char *status;
    const char *message;
} HttpError;

static void http_error_free(HttpRequest *request) {
    free(request->method);
    free(request->path);
    free(request->body);
    request->method = NULL;
    request->path = NULL;
    request->body = NULL;
    request->body_len = 0;
}

static const unsigned char *find_bytes(const unsigned char *haystack,
                                       size_t haystack_len,
                                       const unsigned char *needle,
                                       size_t needle_len) {
    if (needle_len == 0 || haystack_len < needle_len) return NULL;
    for (size_t i = 0; i + needle_len <= haystack_len; i++) {
        if (memcmp(haystack + i, needle, needle_len) == 0) return haystack + i;
    }
    return NULL;
}

static int read_http_request(int fd, HttpRequest *request, HttpError *error) {
    memset(request, 0, sizeof(*request));
    Buf buffer;
    buf_init(&buffer);
    unsigned char chunk[4096];
    const unsigned char marker[] = "\r\n\r\n";
    size_t header_end = (size_t)-1;

    for (;;) {
        const unsigned char *found =
            find_bytes((const unsigned char *)buffer.data, buffer.len, marker, 4);
        if (found) {
            header_end = (size_t)(found - (const unsigned char *)buffer.data);
            break;
        }
        if (buffer.len > MAX_HEAD) {
            error->status = "431 Request Header Fields Too Large";
            error->message = "request headers too large";
            buf_free(&buffer);
            return -1;
        }
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n == 0) {
            error->status = "400 Bad Request";
            error->message = "incomplete request";
            buf_free(&buffer);
            return -1;
        }
        if (n < 0) {
            error->status = "400 Bad Request";
            error->message = "could not read request";
            buf_free(&buffer);
            return -1;
        }
        buf_append_n(&buffer, (const char *)chunk, (size_t)n);
    }

    char *head = xmalloc(header_end + 1);
    memcpy(head, buffer.data, header_end);
    head[header_end] = '\0';

    char *line_end = strstr(head, "\r\n");
    if (!line_end) line_end = head + strlen(head);
    char saved = *line_end;
    *line_end = '\0';
    char *saveptr = NULL;
    char *method = strtok_r(head, " \t", &saveptr);
    char *path = strtok_r(NULL, " \t", &saveptr);
    char *version = strtok_r(NULL, " \t", &saveptr);
    if (!method || !path || !version) {
        error->status = "400 Bad Request";
        error->message = "malformed request line";
        free(head);
        buf_free(&buffer);
        return -1;
    }
    if (strcmp(version, "HTTP/1.1") != 0 && strcmp(version, "HTTP/1.0") != 0) {
        error->status = "400 Bad Request";
        error->message = "unsupported HTTP version";
        free(head);
        buf_free(&buffer);
        return -1;
    }
    request->method = xstrdup(method);
    request->path = xstrdup(path);

    char *cursor = line_end + (saved ? 2 : 0);
    size_t content_length = 0;
    while (*cursor) {
        char *next = strstr(cursor, "\r\n");
        if (next) *next = '\0';
        char *colon = strchr(cursor, ':');
        if (colon) {
            *colon = '\0';
            char *name = cursor;
            char *value = colon + 1;
            while (*name && isspace((unsigned char)*name)) name++;
            char *name_end = name + strlen(name);
            while (name_end > name && isspace((unsigned char)name_end[-1])) {
                *--name_end = '\0';
            }
            if (strcasecmp(name, "content-length") == 0) {
                while (*value && isspace((unsigned char)*value)) value++;
                char *value_end = value + strlen(value);
                while (value_end > value &&
                       isspace((unsigned char)value_end[-1])) {
                    *--value_end = '\0';
                }
                if (*value == '\0') {
                    error->status = "400 Bad Request";
                    error->message = "invalid Content-Length header";
                    free(head);
                    buf_free(&buffer);
                    http_error_free(request);
                    return -1;
                }
                unsigned long long parsed = 0;
                for (char *p = value; *p; p++) {
                    if (*p < '0' || *p > '9' ||
                        parsed > (ULLONG_MAX - 9) / 10) {
                        error->status = "400 Bad Request";
                        error->message = "invalid Content-Length header";
                        free(head);
                        buf_free(&buffer);
                        http_error_free(request);
                        return -1;
                    }
                    parsed = parsed * 10 + (unsigned long long)(*p - '0');
                }
                content_length = (size_t)parsed;
            }
        }
        if (!next) break;
        cursor = next + 2;
    }
    free(head);

    if (content_length > MAX_BODY) {
        error->status = "413 Payload Too Large";
        error->message = "request body too large";
        buf_free(&buffer);
        http_error_free(request);
        return -1;
    }

    size_t body_start = header_end + 4;
    size_t initial = buffer.len > body_start ? buffer.len - body_start : 0;
    if (initial > content_length) initial = content_length;
    unsigned char *body = xmalloc(content_length ? content_length : 1);
    if (initial > 0) memcpy(body, buffer.data + body_start, initial);
    size_t body_len = initial;
    buf_free(&buffer);
    while (body_len < content_length) {
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n == 0) {
            error->status = "400 Bad Request";
            error->message = "incomplete request body";
            free(body);
            http_error_free(request);
            return -1;
        }
        if (n < 0) {
            error->status = "400 Bad Request";
            error->message = "could not read request body";
            free(body);
            http_error_free(request);
            return -1;
        }
        size_t take = (size_t)n;
        if (take > content_length - body_len) take = content_length - body_len;
        memcpy(body + body_len, chunk, take);
        body_len += take;
    }
    request->body = body;
    request->body_len = content_length;
    return 0;
}

static int utf8_valid(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = s[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t need;
        uint32_t cp;
        if (c < 0xC2) {
            return 0;
        } else if (c < 0xE0) {
            need = 1;
            cp = c & 0x1F;
        } else if (c < 0xF0) {
            need = 2;
            cp = c & 0x0F;
        } else if (c < 0xF5) {
            need = 3;
            cp = c & 0x07;
        } else {
            return 0;
        }
        if (i + need >= n) return 0;
        for (size_t k = 1; k <= need; k++) {
            unsigned char cc = s[i + k];
            if ((cc & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if ((need == 2 && cp < 0x800) || (need == 3 && cp < 0x10000)) return 0;
        if (cp >= 0xD800 && cp <= 0xDFFF) return 0;
        if (cp > 0x10FFFF) return 0;
        i += need + 1;
    }
    return 1;
}

static int send_all(int fd, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static void http_respond(int fd, const char *status, const char *content_type,
                         const char *lang_status, const char *body,
                         size_t body_len) {
    Buf head;
    buf_init(&head);
    buf_printf(&head,
               "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
               "Cache-Control: no-store\r\nConnection: close\r\n",
               status, content_type, body_len);
    if (lang_status) buf_printf(&head, "X-Lang-Status: %s\r\n", lang_status);
    buf_puts(&head, "\r\n");
    send_all(fd, buf_cstr(&head), head.len);
    if (body_len > 0) send_all(fd, body, body_len);
    buf_free(&head);
    shutdown(fd, SHUT_WR);
}

static const char ROOT_TEXT[] =
    "Chime — мова музичних партитур і термінальний інтерпретатор.\n"
    "Інтерфейс: ./chime\n"
    "Один кадр: ./chime ui --dump\n"
    "API: POST /api/run, POST /api/score, GET /api/help, GET /api/health\n"
    "Увесь інтерпретатор і термінальний інтерфейс реалізовано мовою C.\n";

static void handle_http_client(int fd) {
    struct timeval timeout;
    timeout.tv_sec = 10;
    timeout.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    HttpRequest request;
    HttpError error;
    error.status = "400 Bad Request";
    error.message = "incomplete request";
    if (read_http_request(fd, &request, &error) != 0) {
        Buf body;
        buf_init(&body);
        buf_printf(&body, "%s\n", error.message);
        http_respond(fd, error.status, "text/plain; charset=utf-8", NULL,
                     buf_cstr(&body), body.len);
        buf_free(&body);
        return;
    }

    char *query = strchr(request.path, '?');
    if (query) *query = '\0';
    const char *method = request.method;
    const char *path = request.path;

    if (strcmp(method, "GET") == 0 &&
        (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)) {
        http_respond(fd, "200 OK", "text/plain; charset=utf-8", NULL, ROOT_TEXT,
                     strlen(ROOT_TEXT));
    } else if (strcmp(method, "GET") == 0 &&
               strcmp(path, "/api/health") == 0) {
        http_respond(fd, "200 OK", "text/plain; charset=utf-8", NULL, "ok", 2);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/help") == 0) {
        http_respond(fd, "200 OK", "text/plain; charset=utf-8", NULL, HELP_TEXT,
                     strlen(HELP_TEXT));
    } else if (strcmp(method, "GET") == 0 &&
               strcmp(path, "/favicon.ico") == 0) {
        http_respond(fd, "204 No Content", "image/x-icon", NULL, "", 0);
    } else if (strcmp(method, "POST") == 0 &&
               (strcmp(path, "/api/run") == 0 ||
                strcmp(path, "/api/score") == 0)) {
        if (!utf8_valid(request.body, request.body_len)) {
            const char *message = "request body must be valid UTF-8\n";
            http_respond(fd, "400 Bad Request", "text/plain; charset=utf-8",
                         NULL, message, strlen(message));
        } else {
            char *source = xmalloc(request.body_len + 1);
            memcpy(source, request.body, request.body_len);
            source[request.body_len] = '\0';
            Score score;
            Err err;
            int ok = compile_score(source, &score, &err, NULL);
            free(source);
            if (strcmp(path, "/api/run") == 0) {
                Buf body;
                buf_init(&body);
                if (ok == 0) {
                    score_render_text(&score, &body);
                    http_respond(fd, "200 OK", "text/plain; charset=utf-8", "ok",
                                 buf_cstr(&body), body.len);
                    score_free(&score);
                } else {
                    buf_printf(&body, "Помилка Chime [рядок %d]: %s\n", err.line,
                               err.msg);
                    http_respond(fd, "200 OK", "text/plain; charset=utf-8",
                                 "error", buf_cstr(&body), body.len);
                }
                buf_free(&body);
            } else {
                Buf body;
                buf_init(&body);
                if (ok == 0) {
                    score_render_json(&score, &body);
                    buf_putc(&body, '\n');
                    http_respond(fd, "200 OK",
                                 "application/json; charset=utf-8", "ok",
                                 buf_cstr(&body), body.len);
                    score_free(&score);
                } else {
                    error_payload(&err, &body);
                    buf_putc(&body, '\n');
                    http_respond(fd, "200 OK",
                                 "application/json; charset=utf-8", "error",
                                 buf_cstr(&body), body.len);
                }
                buf_free(&body);
            }
        }
    } else if (strcmp(method, "GET") == 0 &&
               (strcmp(path, "/api/score") == 0 ||
                strcmp(path, "/api/run") == 0)) {
        const char *message = "method not allowed\n";
        http_respond(fd, "405 Method Not Allowed", "text/plain; charset=utf-8",
                     NULL, message, strlen(message));
    } else if (strcmp(method, "GET") == 0 || strcmp(method, "POST") == 0) {
        const char *message = "not found\n";
        http_respond(fd, "404 Not Found", "text/plain; charset=utf-8", NULL,
                     message, strlen(message));
    } else {
        const char *message = "method not allowed\n";
        http_respond(fd, "405 Method Not Allowed", "text/plain; charset=utf-8",
                     NULL, message, strlen(message));
    }
    http_error_free(&request);
}

static int serve_http(int port) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) return -1;
    int reuse = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons((uint16_t)port);
    address.sin_addr.s_addr = htonl(0x7f000001UL);
    if (bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0) {
        close(listener);
        return -1;
    }
    if (listen(listener, 64) != 0) {
        close(listener);
        return -1;
    }
    for (;;) {
        int client = accept(listener, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR) continue;
            continue;
        }
        handle_http_client(client);
        close(client);
    }
    return 0;
}

/* ========================================================================= */
/* САМОТЕСТИ                                                                 */
/* ========================================================================= */

static int g_test_pass = 0;
static int g_test_fail = 0;

static void test_check(int condition, const char *name) {
    if (condition) {
        g_test_pass++;
    } else {
        g_test_fail++;
        printf("FAIL: %s\n", name);
    }
}

static void test_contains(const char *name, const char *haystack,
                          const char *needle) {
    int ok = haystack && strstr(haystack, needle) != NULL;
    if (!ok) {
        printf("FAIL: %s (немає «%s»)\n", name, needle);
        if (haystack) printf("  отримано: %s\n", haystack);
    }
    if (ok)
        g_test_pass++;
    else
        g_test_fail++;
}

static void test_score_example(int index, size_t events, long long total,
                               const char *first_line) {
    Score score;
    Err err;
    if (compile_score(EXAMPLES[index].source, &score, &err, NULL) != 0) {
        printf("FAIL: приклад %d не компілюється: %s\n", index + 1, err.msg);
        g_test_fail++;
        return;
    }
    char name[96];
    snprintf(name, sizeof(name), "приклад %d: кількість подій", index + 1);
    test_check(score.event_len == events, name);
    snprintf(name, sizeof(name), "приклад %d: загальна тривалість", index + 1);
    test_check(score.total_ms == total, name);
    Buf text;
    buf_init(&text);
    score_render_text(&score, &text);
    snprintf(name, sizeof(name), "приклад %d: перший рядок", index + 1);
    test_contains(name, buf_cstr(&text), first_line);
    buf_free(&text);
    score_free(&score);
}

static void test_run_output(const char *name, const char *source,
                            const char *needle) {
    Buf log;
    buf_init(&log);
    Score score;
    int has_score = 0;
    Err err;
    err_clear(&err);
    if (run_program(source, &log, &score, &has_score, &err) != 0) {
        printf("FAIL: %s: %s\n", name, err.msg);
        g_test_fail++;
        buf_free(&log);
        return;
    }
    test_contains(name, buf_cstr(&log), needle);
    if (has_score) score_free(&score);
    buf_free(&log);
}

static void test_error(const char *name, const char *source,
                       const char *needle) {
    Score score;
    Err err;
    err_clear(&err);
    int rc = compile_score(source, &score, &err, NULL);
    if (rc == 0) {
        printf("FAIL: %s (очікувалася помилка)\n", name);
        g_test_fail++;
        score_free(&score);
        return;
    }
    test_contains(name, err.msg, needle);
}

static void test_ui_frames(void) {
    static const int sizes[][2] = {{20, 8}, {40, 12}, {100, 30}, {200, 60}};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        Ui ui;
        ui_start(&ui);
        ui.width = sizes[i][0];
        ui.height = sizes[i][1];
        Grid grid;
        grid_init(&grid, ui.width, ui.height);
        ui_draw(&ui, &grid);
        Buf out;
        buf_init(&out);
        grid_plain(&grid, &out);
        int lines = 0;
        for (size_t k = 0; k < out.len; k++) {
            if (out.data[k] == '\n') lines++;
        }
        char name[96];
        snprintf(name, sizeof(name), "кадр %dx%d: кількість рядків",
                 sizes[i][0], sizes[i][1]);
        test_check(lines == sizes[i][1], name);
        snprintf(name, sizeof(name), "кадр %dx%d: без ANSI", sizes[i][0],
                 sizes[i][1]);
        test_check(strchr(buf_cstr(&out), 0x1b) == NULL, name);
        buf_free(&out);
        grid_free(&grid);
        ui_free(&ui);
    }
}

static void test_ui_commands(void) {
    Ui ui;
    ui_start(&ui);
    int quit = 0;
    ui_command(&ui, "довідка", &quit);
    test_check(ui.show_help == 1, "команда довідка");
    ui_command(&ui, "студія", &quit);
    test_check(ui.show_help == 0 && ui.focus == 0, "команда студія");
    ui_command(&ui, "вивід", &quit);
    test_check(ui.focus == 1, "команда вивід");
    ui_command(&ui, "приклад 2", &quit);
    test_check(ui.example == 2 && ui.has_score && ui.score.event_len == 11,
               "команда приклад 2");
    test_contains("приклад 2 у виводі", buf_cstr(&ui.output), "провідна | 0");
    ui_command(&ui, "очистити", &quit);
    test_check(ui.ed.text.len == 0 && ui.example == 0, "команда очистити");
    test_check(!quit, "вихід не спрацював");
    ui_free(&ui);
}

static void test_editor(void) {
    Ui ui;
    ui_start(&ui);
    ui.ed.cursor = ui.ed.text.len;
    size_t before = ui.ed.text.len;
    const char *add = "\nнехай тест = 42\n";
    size_t add_len = strlen(add);
    ui_edit_begin(&ui);
    ed_insert(&ui.ed, add, add_len);
    test_check(ui.ed.text.len == before + add_len, "редактор: вставка");
    test_check(utf8_valid((const unsigned char *)buf_cstr(&ui.ed.text),
                          ui.ed.text.len),
               "редактор: UTF-8 після вставки");
    ui_edit_begin(&ui);
    ed_backspace(&ui.ed);
    test_check(ui.ed.text.len == before + add_len - 1, "редактор: backspace");
    ui_undo(&ui);
    test_check(ui.ed.text.len == before + add_len, "редактор: undo");
    ui_redo(&ui);
    test_check(ui.ed.text.len == before + add_len - 1, "редактор: redo");
    ui_free(&ui);
}

static ssize_t read_all_fd(int fd, Buf *out) {
    char chunk[4096];
    ssize_t total = 0;
    for (;;) {
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n <= 0) break;
        buf_append_n(out, chunk, (size_t)n);
        total += n;
    }
    return total;
}

static void test_http_request(const char *name, const char *request,
                              const char *needle) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        printf("FAIL: %s (socketpair)\n", name);
        g_test_fail++;
        return;
    }
    size_t req_len = strlen(request);
    ssize_t ignored = write(sv[0], request, req_len);
    (void)ignored;
    handle_http_client(sv[1]);
    close(sv[1]);
    Buf response;
    buf_init(&response);
    read_all_fd(sv[0], &response);
    close(sv[0]);
    test_contains(name, buf_cstr(&response), needle);
    buf_free(&response);
}

static void test_http(void) {
    test_http_request("HTTP /api/health",
                      "GET /api/health HTTP/1.1\r\nHost: localhost\r\n\r\n",
                      "\r\n\r\nok");
    const char *body = "темпо 120\nдоріжка т { ноти C4 }\nграти\n";
    char request[1024];
    snprintf(request, sizeof(request),
             "POST /api/run HTTP/1.1\r\nHost: localhost\r\n"
             "Content-Length: %zu\r\n\r\n%s",
             strlen(body), body);
    test_http_request("HTTP /api/run", request, "X-Lang-Status: ok");
    test_http_request("HTTP /api/run подія", request, "т | 0 | 500 | C4");
    const char *bad = "темпо 0\n";
    snprintf(request, sizeof(request),
             "POST /api/score HTTP/1.1\r\nHost: localhost\r\n"
             "Content-Length: %zu\r\n\r\n%s",
             strlen(bad), bad);
    test_http_request("HTTP /api/score помилка", request,
                      "X-Lang-Status: error");
}

static int run_selftest(void) {
    g_test_pass = 0;
    g_test_fail = 0;

    test_score_example(0, 8, 5000, "мелодія | 0 | 625 | C4");
    test_score_example(1, 11, 2143, "провідна | 0 | 268 | E5");
    test_score_example(2, 16, 5714, "клавіші | 0 | 1429 | C4");
    test_score_example(3, 7, 4000, "пульс | 0 | 250 | C4");

    test_run_output("рекурсія",
                    "функція ф(n) { якщо n <= 1 { повернути 1 } повернути n * ф(n - 1) }\n"
                    "друк ф(5)\n",
                    "120");
    test_run_output("цикл і рядок",
                    "нехай s = \"\"\nнехай i = 0\nпоки i < 3 {\n"
                    "  якщо довжина(s) == 0 { s = \"abc\" } інакше { s = s + \"/abc\" }\n"
                    "  i = i + 1\n}\nдрук s\n",
                    "abc/abc/abc");
    test_run_output("присвоєння у функції",
                    "нехай x = 1\nфункція f() { x = x + 9 }\nf()\nдрук x\n", "10");
    test_run_output("фібоначі", EXAMPLES[4].source, "11 -> 89");

    test_error("ділення на нуль", "друк 1/0\n", "ділення на нуль");
    test_error("відсутня грати", "темпо 120\n", "відсутня інструкція");
    test_error("дубльована доріжка",
               "темпо 120\nдоріжка т { ноти C4 }\nдоріжка т { ноти D4 }\nграти\n",
               "дубльована доріжка");
    test_error("темпо нуль", "темпо 0\nдоріжка т { ноти C4 }\nграти\n",
               "темпо має бути більше 0");
    test_error("після грати",
               "темпо 120\nдоріжка т { ноти C4 }\nграти\nдрук 1\n",
               "після `грати`");
    test_error("нота поза октавою",
               "темпо 120\nдоріжка т { ноти C9 }\nграти\n",
               "неприпустима нота");

    test_ui_frames();
    test_ui_commands();
    test_editor();
    test_http();

    printf("Chime selftest: %d passed, %d failed\n", g_test_pass, g_test_fail);
    return g_test_fail == 0 ? 0 : 1;
}

/* ========================================================================= */
/* КОМАНДНИЙ РЯДОК                                                           */
/* ========================================================================= */

static const char USAGE[] =
    "Chime — мова музичних партитур і термінальний інтерпретатор\n"
    "\n"
    "ВИКОРИСТАННЯ:\n"
    "    chime                      Інтерактивний термінальний інтерфейс\n"
    "    chime ui [параметри]       Те саме; можна зняти один кадр\n"
    "        --dump                 Надрукувати один кадр без ANSI\n"
    "        --ansi                 ANSI-вивід навіть у конвеєрі\n"
    "        --line                 Рядковий режим замість повного екрана\n"
    "        --tui                  Примусово повний екран (запис, тести)\n"
    "        --width N              Ширина кадру 20..400\n"
    "        --height N             Висота кадру 8..200\n"
    "    chime run <file.chm>       Скомпілювати партитуру\n"
    "    chime exec <file.chm>      Виконати програму\n"
    "    chime eval '<source>'      Скомпілювати й виконати рядок\n"
    "    chime serve [port]         HTTP API на 127.0.0.1 (типово 8126)\n"
    "    chime selftest             Вбудовані регресійні перевірки\n"
    "    chime help                 Показати цю довідку\n"
    "    chime version              Показати версію\n"
    "\n"
    "КЛАВІШІ ІНТЕРФЕЙСУ:\n"
    "    ^R грати     ^E виконати    ^O приклад     F1 довідка\n"
    "    Tab панель   ^Z/^Y відмінити/повторити    ^Q вийти\n"
    "\n"
    "РЯДКОВІ КОМАНДИ:\n"
    "    грати · виконати · приклад N · очистити · довідка\n"
    "    студія · вивід · редагувати · вийти\n"
    "\n"
    "ПРИКЛАД:\n"
    "    chime eval 'темпо 120\n"
    "    доріжка мелодія { ноти C4 E4 G4 C5 тривалість 1/4 }\n"
    "    грати'\n";

static void ensure_standard_fds(void) {
    int null_fd = open("/dev/null", O_RDWR);
    if (null_fd < 0) return;
    if (fcntl(STDIN_FILENO, F_GETFD) < 0) dup2(null_fd, STDIN_FILENO);
    if (fcntl(STDOUT_FILENO, F_GETFD) < 0) dup2(null_fd, STDOUT_FILENO);
    if (fcntl(STDERR_FILENO, F_GETFD) < 0) dup2(null_fd, STDERR_FILENO);
    if (null_fd > STDERR_FILENO) close(null_fd);
}

static int cli_error(const char *message) {
    fprintf(stderr, "Помилка Chime: %s\n", message);
    fprintf(stderr, "Спробуйте `chime --help` для довідки.\n");
    return 1;
}

static int read_file_text(const char *path, char **out, char **error_message) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        Buf message;
        buf_init(&message);
        int code = errno;
        buf_printf(&message, "не вдалося прочитати `%s`: %s (os error %d)", path,
                   strerror(code), code);
        *error_message = message.data;
        return -1;
    }
    Buf data;
    buf_init(&data);
    char chunk[8192];
    for (;;) {
        size_t n = fread(chunk, 1, sizeof(chunk), file);
        if (n > 0) buf_append_n(&data, chunk, n);
        if (n < sizeof(chunk)) {
            if (ferror(file)) {
                Buf message;
                buf_init(&message);
                int code = errno;
                buf_printf(&message,
                           "не вдалося прочитати `%s`: %s (os error %d)", path,
                           strerror(code), code);
                *error_message = message.data;
                buf_free(&data);
                fclose(file);
                return -1;
            }
            break;
        }
    }
    fclose(file);
    buf_cstr(&data);
    *out = data.data;
    return 0;
}

static int run_source(const char *source) {
    Score score;
    Err err;
    Buf log;
    buf_init(&log);
    int rc = compile_score(source, &score, &err, &log);
    if (log.len > 0) fwrite(log.data, 1, log.len, stdout);
    buf_free(&log);
    if (rc != 0) {
        fprintf(stderr, "Помилка Chime [рядок %d]: %s\n", err.line, err.msg);
        return 1;
    }
    Buf out;
    buf_init(&out);
    score_render_text(&score, &out);
    fwrite(out.data, 1, out.len, stdout);
    fflush(stdout);
    buf_free(&out);
    score_free(&score);
    return 0;
}

static int exec_source(const char *source) {
    Buf log;
    buf_init(&log);
    Score score;
    score_init(&score);
    int has_score = 0;
    Err err;
    err_clear(&err);
    int rc = run_program(source, &log, &score, &has_score, &err);
    if (log.len > 0) fwrite(log.data, 1, log.len, stdout);
    fflush(stdout);
    buf_free(&log);
    if (has_score) score_free(&score);
    if (rc != 0) {
        fprintf(stderr, "Помилка Chime [рядок %d]: %s\n", err.line, err.msg);
        return 1;
    }
    return 0;
}

static int parse_port(const char *text, int *out) {
    if (!text || !*text) return 0;
    const char *p = text;
    if (*p == '+') p++;
    if (!*p) return 0;
    unsigned long value = 0;
    for (; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        value = value * 10 + (unsigned long)(*p - '0');
        if (value > 65535UL) return 0;
    }
    if (value < 1) return 0;
    *out = (int)value;
    return 1;
}

static int parse_size_arg(const char *text, int *out) {
    if (!text || !*text) return 0;
    const char *p = text;
    if (*p == '+') p++;
    if (!*p) return 0;
    long value = 0;
    for (; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        value = value * 10 + (*p - '0');
        if (value > 1000000L) return 0;
    }
    *out = (int)value;
    return 1;
}

static int ui_command_main(int argc, char **argv) {
    int dump = 0;
    int force_ansi = 0;
    int explicit_line = 0;
    int force_tui = 0;
    int has_width = 0;
    int has_height = 0;
    int width = 0;
    int height = 0;
    int index = 2;
    while (index < argc) {
        if (strcmp(argv[index], "--dump") == 0) {
            dump = 1;
            index++;
        } else if (strcmp(argv[index], "--ansi") == 0) {
            force_ansi = 1;
            index++;
        } else if (strcmp(argv[index], "--line") == 0) {
            explicit_line = 1;
            index++;
        } else if (strcmp(argv[index], "--tui") == 0) {
            force_tui = 1;
            index++;
        } else if (strcmp(argv[index], "--width") == 0) {
            if (index + 1 >= argc)
                return cli_error("`--width` очікує число стовпців");
            if (!parse_size_arg(argv[index + 1], &width) || width < MIN_WIDTH ||
                width > MAX_WIDTH)
                return cli_error("`--width` має бути 20..400");
            has_width = 1;
            index += 2;
        } else if (strcmp(argv[index], "--height") == 0) {
            if (index + 1 >= argc)
                return cli_error("`--height` очікує число рядків");
            if (!parse_size_arg(argv[index + 1], &height) ||
                height < MIN_HEIGHT || height > MAX_HEIGHT)
                return cli_error("`--height` має бути 8..200");
            has_height = 1;
            index += 2;
        } else {
            char message[512];
            snprintf(message, sizeof(message),
                     "невідомий параметр `%s` (очікується --dump, --ansi, "
                     "--line, --width, --height)",
                     argv[index]);
            return cli_error(message);
        }
    }
    int can_tui = interactive_terminal();
    if (!dump && (force_tui || (!explicit_line && can_tui)))
        return run_tui(has_width, width, has_height, height);
    return run_line_mode(dump, force_ansi, has_width, width, has_height,
                         height);
}

#ifndef CHIME_NO_MAIN
int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    ensure_standard_fds();
    if (argc < 2) {
        if (interactive_terminal()) return run_tui(0, 0, 0, 0);
        return run_line_mode(0, 0, 0, 0, 0, 0);
    }
    const char *command = argv[1];
    if (strcmp(command, "ui") == 0) return ui_command_main(argc, argv);
    if (strcmp(command, "run") == 0) {
        if (argc != 3) return cli_error("`run` очікує рівно один шлях до файлу");
        char *source = NULL;
        char *message = NULL;
        if (read_file_text(argv[2], &source, &message) != 0) {
            int code = cli_error(message);
            free(message);
            return code;
        }
        int code = run_source(source);
        free(source);
        return code;
    }
    if (strcmp(command, "exec") == 0) {
        if (argc != 3)
            return cli_error("`exec` очікує рівно один шлях до файлу");
        char *source = NULL;
        char *message = NULL;
        if (read_file_text(argv[2], &source, &message) != 0) {
            int code = cli_error(message);
            free(message);
            return code;
        }
        int code = exec_source(source);
        free(source);
        return code;
    }
    if (strcmp(command, "eval") == 0) {
        if (argc != 3)
            return cli_error("`eval` очікує рівно один аргумент із джерелом");
        return run_source(argv[2]);
    }
    if (strcmp(command, "serve") == 0) {
        const char *raw = argc >= 3 ? argv[2] : getenv("CHIME_PORT");
        int port = DEFAULT_PORT;
        if (raw) {
            if (!parse_port(raw, &port)) {
                char message[512];
                snprintf(message, sizeof(message),
                         "неприпустимий порт `%s` (очікується 1-65535)", raw);
                return cli_error(message);
            }
        }
        fprintf(stderr,
                "Chime API listening on http://127.0.0.1:%d/ (TUI: ./chime)\n",
                port);
        if (serve_http(port) != 0) {
            char message[512];
            int code = errno;
            snprintf(message, sizeof(message),
                     "сервер не зміг працювати на порту %d: %s (os error %d)",
                     port, strerror(code), code);
            return cli_error(message);
        }
        return 0;
    }
    if (strcmp(command, "selftest") == 0) return run_selftest();
    if (strcmp(command, "version") == 0 || strcmp(command, "--version") == 0) {
        puts(CHIME_VERSION);
        return 0;
    }
    if (strcmp(command, "-h") == 0 || strcmp(command, "--help") == 0 ||
        strcmp(command, "help") == 0) {
        fputs(USAGE, stdout);
        return 0;
    }
    char message[512];
    snprintf(message, sizeof(message),
             "невідома команда `%s` (очікується ui, run, exec, eval, serve, "
             "selftest або help)",
             command);
    return cli_error(message);
}
#endif
