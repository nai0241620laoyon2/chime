/*
 * Chime — a declarative music sequencer language.
 *
 * This is a complete C11 implementation with no host files, no host scripts,
 * no JavaScript/HTML/CSS and no third-party libraries.  The terminal UI DSL,
 * the four demo scores, the lexer, parser, sequencer, renderer and HTTP API
 * are all compiled into this one executable.
 *
 * Build (macOS / Linux):
 *     cc -std=c11 -O2 -Wall -Wextra chime.c -lm -o chime
 *
 * Run:
 *     ./chime                  interactive terminal browser
 *     ./chime ui --dump        one plain-text frame
 *     ./chime run file.chm     compile a score file
 *     ./chime eval '...'       compile source text
 *     ./chime serve [port]     HTTP API on 127.0.0.1
 *
 * Double-clicking the compiled Mach-O/ELF executable opens it in a terminal
 * (macOS Terminal / Linux terminal emulator); everything it needs is inside
 * the binary, so the working directory does not matter.
 */

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define CHIME_VERSION "Chime v1.0 · ТЕРМІНАЛ"
#define DEFAULT_PORT 8126
#define DEFAULT_WIDTH 100
#define DEFAULT_HEIGHT 30
#define MIN_WIDTH 20
#define MAX_WIDTH 400
#define MIN_HEIGHT 8
#define MAX_HEIGHT 200
#define MAX_EXPR_DEPTH 256

/* ------------------------------------------------------------------------- */
/* Memory and dynamic strings                                                */
/* ------------------------------------------------------------------------- */

static void *xmalloc(size_t size) {
    void *p = malloc(size ? size : 1);
    if (!p) {
        fputs("Chime: out of memory\n", stderr);
        exit(1);
    }
    return p;
}

static void *xrealloc(void *ptr, size_t size) {
    void *p = realloc(ptr, size ? size : 1);
    if (!p) {
        fputs("Chime: out of memory\n", stderr);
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
    if (need < 0) {
        va_end(ap);
        return;
    }
    buf_reserve(b, (size_t)need);
    vsnprintf(b->data + b->len, (size_t)need + 1, fmt, ap);
    b->len += (size_t)need;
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
/* UTF-8 helpers                                                             */
/* ------------------------------------------------------------------------- */

static int u8_decode(const char *s, size_t n, uint32_t *cp) {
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

static size_t u8_count(const char *s) {
    size_t count = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if ((*p & 0xC0) != 0x80) count++;
        p++;
    }
    return count;
}

static size_t u8_count_n(const char *s, size_t n) {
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

static char *lower_dup(const char *text) {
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

static int str_eq_ci(const char *a, const char *b) {
    char *la = lower_dup(a);
    char *lb = lower_dup(b);
    int same = strcmp(la, lb) == 0;
    free(la);
    free(lb);
    return same;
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

static int cp_is_ident_start(uint32_t cp) {
    return cp == '_' || cp_is_letter(cp);
}

static int cp_is_ident_continue(uint32_t cp) {
    return cp_is_letter(cp) || cp_is_digit(cp) || cp == '_' || cp == '#' ||
           cp == '\'' || cp == 0x2019 || cp == 0x02BC || cp_is_combining(cp);
}

static int str_is_blank(const char *text) {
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

/* ------------------------------------------------------------------------- */
/* Embedded assets: no external files are read at run time.                  */
/* ------------------------------------------------------------------------- */

static const char CHIME_UI[] =
"// ===========================================================================\n"
"// Chime · термінальний інтерфейс · frontend.chmui · українська редакція\n"
"// ---------------------------------------------------------------------------\n"
"// Це не HTML і не вебсторінка. Це розмітка термінального екрана: кожна панель має\n"
"// розмір у стовпцях (`стовпці`) і рядках (`рядки`), а `плин` розкладає дітей\n"
"// рядком або стовпцем. `ріст` ділить вільне місце, `клітинка` ставить панель\n"
"// у явну клітинку сітки.\n"
"//\n"
"// Директиви:\n"
"//   термінал W H          проєктна сітка: стовпці × рядки\n"
"//   версія \"...\"          рядок версії\n"
"//   темпо N               темп для рядка стану\n"
"//   палітра ІМ'Я { колір #rrggbb ... }\n"
"//   панель ID { ... }     область екрана\n"
"//   нота ВИД ID ...       віджет: напис, кнопка, вкладка, редактор, вивід,\n"
"//                         таблиця, список, довідка, лампа, поле, лінія\n"
"//\n"
"// Властивості панелі: клітинка, розмір, ріст, плин, проміжок, поля, межа,\n"
"// заголовок, заливка, колір, вид, якщо.\n"
"// Властивості ноти: текст, джерело, розмір, ріст, колір, заливка, вирівняти,\n"
"// дія, значення, клавіша, заголовок, прокрутка, вид, якщо, жирний, інверсія.\n"
"//\n"
"// Дії: запустити, очистити, довідка, редагувати, вийти, приклад, студія,\n"
"// вивід, нічого. Джерела: стан, стантекст, режим, вивід, помилка, темпо,\n"
"// події, час, файл, приклад, курсор, версія, шпаргалка, довідка, приклади,\n"
"// адреса, команда, кількістьдоріжок.\n"
"// ===========================================================================\n"
"\n"
"термінал 100 30\n"
"версія \"Chime v1.0 · ТЕРМІНАЛ\"\n"
"темпо 120\n"
"\n"
"палітра ніч {\n"
"  тло #0a0610\n"
"  панель #130d1c\n"
"  панель2 #191125\n"
"  робоча #0d0814\n"
"  вибір #2a1d3a\n"
"  рамка #3a2b4e\n"
"  рамкасофт #241a31\n"
"  чорнило #f2e8d8\n"
"  приглушений #9d8dab\n"
"  тьмяний #6f6079\n"
"  золото #d9a441\n"
"  золотосвітле #f2ca78\n"
"  фіолет #a97bd6\n"
"  троянда #e07a5f\n"
"  бірюза #6fbfa9\n"
"  гаразд #7fd6a4\n"
"  помилка #ff7f6e\n"
"}\n"
"\n"
"// ---------------------------------------------------------------------------\n"
"// Коренева сітка: заголовок, адреса, вкладки, робоча область, приклади,\n"
"// командний рядок і рядок стану.\n"
"// ---------------------------------------------------------------------------\n"
"панель вікно {\n"
"  плин стовпець\n"
"  заливка тло\n"
"\n"
"  панель верх {\n"
"    розмір 100% 1\n"
"    плин рядок\n"
"    проміжок 1\n"
"    заливка панель\n"
"    нота лампа вогник джерело стантекст\n"
"    нота напис бренд текст \"♪ CHIME · ТЕРМІНАЛ\" колір золотосвітле жирний\n"
"    нота кнопка верхграти текст \"Грати\" дія запустити\n"
"    нота проміжок верхсправа ріст 1\n"
"    нота етикетка міткаверсії джерело версія\n"
"    нота напис темповерх джерело темпо колір тьмяний\n"
"  }\n"
"\n"
"  панель адреса {\n"
"    розмір 100% 1\n"
"    плин рядок\n"
"    проміжок 1\n"
"    заливка панель2\n"
"    нота напис адреса джерело адреса колір приглушений\n"
"    нота проміжок адресаправо ріст 1\n"
"    нота етикетка режим джерело режим колір бірюза\n"
"  }\n"
"\n"
"  панель вкладки {\n"
"    розмір 100% 1\n"
"    плин рядок\n"
"    проміжок 1\n"
"    заливка робоча\n"
"    нота вкладка вкстудія текст \" Студія \" дія студія\n"
"    нота вкладка вквивід текст \" Вивід \" дія вивід\n"
"    нота вкладка вкдовідка текст \" Довідка \" дія довідка\n"
"    нота проміжок вкладкисправа ріст 1\n"
"    нота напис файл джерело файл колір тьмяний\n"
"  }\n"
"\n"
"  // ---- робоча область: три колонки сітки --------------------------------\n"
"  панель робоча {\n"
"    ріст 1\n"
"    плин рядок\n"
"    проміжок 1\n"
"    заливка тло\n"
"\n"
"    панель ліворуч {\n"
"      розмір 24 100%\n"
"      плин стовпець\n"
"      якщо достатньо\n"
"\n"
"      панель доріжки {\n"
"        розмір 100% 8\n"
"        межа\n"
"        заголовок \"ДОРІЖКИ\"\n"
"        плин стовпець\n"
"        нота список перелік ріст 1\n"
"      }\n"
"\n"
"      панель події {\n"
"        ріст 1\n"
"        межа\n"
"        заголовок \"ТАБЛИЦЯ ПОДІЙ\"\n"
"        плин стовпець\n"
"        нота таблиця події ріст 1\n"
"      }\n"
"    }\n"
"\n"
"    панель центр {\n"
"      ріст 1\n"
"      плин стовпець\n"
"\n"
"      панель студія {\n"
"        ріст 1\n"
"        плин стовпець\n"
"        вид студія\n"
"\n"
"        панель партитура {\n"
"          ріст 3\n"
"          межа\n"
"          заголовок \"ПАРТИТУРА · CHM\"\n"
"          плин стовпець\n"
"          нота редактор код ріст 1\n"
"        }\n"
"\n"
"        панель вивідпанель {\n"
"          ріст 2\n"
"          межа\n"
"          заголовок \"ВИВІД · API\"\n"
"          плин стовпець\n"
"          нота вивід вивід джерело вивід ріст 1\n"
"        }\n"
"      }\n"
"\n"
"      панель вивідсторінка {\n"
"        ріст 1\n"
"        межа\n"
"        заголовок \"ВИВІД · ТЕРМІНАЛ\"\n"
"        плин стовпець\n"
"        вид вивід\n"
"        нота вивід великийвивід джерело вивід ріст 1\n"
"      }\n"
"\n"
"      панель довідкасторінка {\n"
"        ріст 1\n"
"        межа\n"
"        заголовок \"ДОВІДКА · КОМАНДИ Й МОВА\"\n"
"        плин стовпець\n"
"        вид довідка\n"
"        нота довідка посібник джерело довідка ріст 1\n"
"      }\n"
"    }\n"
"\n"
"    панель праворуч {\n"
"      розмір 26 100%\n"
"      плин стовпець\n"
"      вид студія\n"
"      якщо широко\n"
"\n"
"      панель шпаргалка {\n"
"        ріст 1\n"
"        межа\n"
"        заголовок \"ШВИДКА ДОВІДКА\"\n"
"        плин стовпець\n"
"        нота довідка швидка джерело шпаргалка ріст 1\n"
"      }\n"
"    }\n"
"  }\n"
"\n"
"  // ---- приклади та помилка ----------------------------------------------\n"
"  панель приклади {\n"
"    розмір 100% 1\n"
"    плин рядок\n"
"    проміжок 1\n"
"    заливка панель\n"
"    нота напис прикладипідпис текст \" ПРИКЛАДИ\" колір тьмяний\n"
"    нота кнопка пр1 текст \"1\" дія приклад\n"
"    нота кнопка пр2 текст \"2\" дія приклад\n"
"    нота кнопка пр3 текст \"3\" дія приклад\n"
"    нота кнопка пр4 текст \"4\" дія приклад\n"
"    нота проміжок прикладисправа ріст 1\n"
"    нота напис помилка джерело помилка колір помилка якщо помилка\n"
"  }\n"
"\n"
"  // ---- командний рядок ---------------------------------------------------\n"
"  панель команда {\n"
"    розмір 100% 1\n"
"    плин рядок\n"
"    проміжок 1\n"
"    заливка робоча\n"
"    нота напис запрошення текст \" › \" колір золото жирний\n"
"    нота поле ввід джерело команда ріст 1\n"
"    нота напис нагадка текст \"грати · приклад N · очистити · довідка · редагувати · вийти\" колір тьмяний\n"
"  }\n"
"\n"
"  // ---- рядок стану -------------------------------------------------------\n"
"  панель стан {\n"
"    розмір 100% 1\n"
"    плин рядок\n"
"    проміжок 1\n"
"    заливка панель2\n"
"    нота лампа станвогник\n"
"    нота напис стантекст джерело стан ріст 1 колір приглушений\n"
"    нота напис статтемпо джерело темпо колір золото\n"
"    нота напис статподії джерело події колір тьмяний\n"
"    нота напис статчас джерело час колір тьмяний\n"
"    нота напис статверсія джерело версія колір тьмяний\n"
"  }\n"
"}\n"
"";

typedef struct { int number; const char *name; const char *source; } Example;
static const Example EXAMPLES[] = {
    { 1, "одноголосна мелодія",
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
"грати\n"
"" },
    { 2, "дві доріжки",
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
"грати\n"
"" },
    { 3, "акорди",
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
"грати\n"
"" },
    { 4, "паузи й гучність",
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
"грати\n"
"" },
};
static const int EXAMPLE_COUNT = (int)(sizeof(EXAMPLES) / sizeof(EXAMPLES[0]));

/* ------------------------------------------------------------------------- */
/* Errors and arena                                                          */
/* ------------------------------------------------------------------------- */

typedef struct {
    int line;
    char msg[1024];
} Err;

static void err_clear(Err *err) {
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
/* Score language: lexer                                                     */
/* ------------------------------------------------------------------------- */

typedef enum {
    TK_IDENT,
    TK_NUMBER,
    TK_LBRACE,
    TK_RBRACE,
    TK_LBRACKET,
    TK_RBRACKET,
    TK_LPAREN,
    TK_RPAREN,
    TK_COMMA,
    TK_EQ,
    TK_PLUS,
    TK_MINUS,
    TK_STAR,
    TK_SLASH,
    TK_SEMI,
    TK_EOF
} TokKind;

typedef struct {
    TokKind kind;
    char *text;
    double number;
    int line;
} Token;

static void describe_token(Buf *out, const Token *token) {
    switch (token->kind) {
        case TK_IDENT: buf_printf(out, "`%s`", token->text); break;
        case TK_NUMBER: {
            double value = token->number;
            if (value == floor(value) && fabs(value) < 1e15) {
                buf_printf(out, "number `%lld`", (long long)value);
            } else {
                char tmp[64];
                snprintf(tmp, sizeof(tmp), "%.15g", value);
                buf_printf(out, "number `%s`", tmp);
            }
            break;
        }
        case TK_LBRACE: buf_puts(out, "`{`"); break;
        case TK_RBRACE: buf_puts(out, "`}`"); break;
        case TK_LBRACKET: buf_puts(out, "`[`"); break;
        case TK_RBRACKET: buf_puts(out, "`]`"); break;
        case TK_LPAREN: buf_puts(out, "`(`"); break;
        case TK_RPAREN: buf_puts(out, "`)`"); break;
        case TK_COMMA: buf_puts(out, "`,`"); break;
        case TK_EQ: buf_puts(out, "`=`"); break;
        case TK_PLUS: buf_puts(out, "`+`"); break;
        case TK_MINUS: buf_puts(out, "`-`"); break;
        case TK_STAR: buf_puts(out, "`*`"); break;
        case TK_SLASH: buf_puts(out, "`/`"); break;
        case TK_SEMI: buf_puts(out, "`;`"); break;
        case TK_EOF: buf_puts(out, "end of input"); break;
    }
}

static int lex_lang(const char *src, Arena *arena, Token **out_tokens,
                    size_t *out_count, Err *err) {
    Token *tokens = NULL;
    size_t count = 0;
    size_t cap = 0;
    size_t n = strlen(src);
    size_t i = 0;
    int line = 1;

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
        int step = 1;
        step = u8_decode(src + i, n - i, &cp);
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
            case '=': kind = TK_EQ; break;
            case '+': kind = TK_PLUS; break;
            case '-': kind = TK_MINUS; break;
            case '*': kind = TK_STAR; break;
            case '/': kind = TK_SLASH; break;
            case ';': kind = TK_SEMI; break;
            default:
                err_set(err, line, "неочікуваний символ `%c`", (char)raw);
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

/* ------------------------------------------------------------------------- */
/* Score language: AST                                                       */
/* ------------------------------------------------------------------------- */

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

typedef enum { EX_NUMBER, EX_VAR, EX_NEG, EX_BINARY } ExprKind;

typedef struct Expr {
    ExprKind kind;
    double number;
    char *name;
    char op;
    struct Expr *left;
    struct Expr *right;
    int line;
} Expr;

typedef enum { ITEM_NOTES, ITEM_DURATION, ITEM_VELOCITY, ITEM_LET } TrackItemKind;

typedef struct {
    TrackItemKind kind;
    NoteItem *notes;
    size_t notes_len;
    Expr *value;
    char *name;
    int line;
} TrackItem;

typedef enum { ST_TEMPO, ST_LET, ST_TRACK, ST_PLAY } StmtKind;

typedef struct {
    StmtKind kind;
    Expr *value;
    char *name;
    TrackItem *items;
    size_t items_len;
    int line;
} Stmt;

typedef struct {
    Stmt *items;
    size_t len;
} Program;

/* ------------------------------------------------------------------------- */
/* Score language: parser                                                    */
/* ------------------------------------------------------------------------- */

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

static int eat_semi(Parser *p) {
    return eat(p, TK_SEMI);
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

static char *take_ident(Parser *p, const char *what, int *line_out) {
    if (peek(p)->kind == TK_IDENT) {
        char *name = peek(p)->text;
        if (line_out) *line_out = peek(p)->line;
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
    expr->kind = kind;
    expr->line = line;
    return expr;
}

static int is_track_keyword(const char *text) {
    static const char *words[] = {"темпо", "доріжка", "грати", "нехай",
                                  "ноти", "тривалість", "гучність"};
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (str_eq_ci(text, words[i])) return 1;
    }
    return 0;
}

static int is_rest_word(const char *text) {
    return str_eq_ci(text, "пауза");
}

static int parse_note(Arena *arena, const char *text, int line, Note *out, Err *err) {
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
        default: semitone = 11; break; /* B */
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
    if (n - pos != 1 || text[pos] < '0' || text[pos] > '9') {
        err_set(err, line,
                "неприпустима нота `%s`: після назви очікується рівно одна цифра октави 0-8",
                text);
        return -1;
    }
    int octave = text[pos] - '0';
    if (octave < 0 || octave > 8) {
        err_set(err, line, "неприпустима октава в `%s`: октава має бути 0-8", text);
        return -1;
    }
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

/* ------------------------------------------------------------------------- */
/* Score language: recursive-descent parser                                  */
/* ------------------------------------------------------------------------- */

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
    if (peek(p)->kind == TK_IDENT) {
        char *name = peek(p)->text;
        bump(p);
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
    err_set(p->err, line, "очікується число, змінна або `(`, знайдено %s",
            buf_cstr(&found));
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
    if (peek(p)->kind == TK_MINUS) {
        int line = peek(p)->line;
        bump(p);
        Expr *inner = parse_unary(p);
        if (inner) {
            result = new_expr(p, EX_NEG, line);
            result->left = inner;
        }
    } else {
        result = parse_primary(p);
    }
    p->depth--;
    return result;
}

static Expr *parse_multiplicative(Parser *p) {
    Expr *left = parse_unary(p);
    if (!left) return NULL;
    for (;;) {
        char op;
        if (peek(p)->kind == TK_STAR) {
            op = '*';
        } else if (peek(p)->kind == TK_SLASH) {
            op = '/';
        } else {
            break;
        }
        int line = peek(p)->line;
        bump(p);
        Expr *right = parse_unary(p);
        if (!right) return NULL;
        Expr *combined = new_expr(p, EX_BINARY, line);
        combined->op = op;
        combined->left = left;
        combined->right = right;
        left = combined;
    }
    return left;
}

static Expr *parse_additive(Parser *p) {
    Expr *left = parse_multiplicative(p);
    if (!left) return NULL;
    for (;;) {
        char op;
        if (peek(p)->kind == TK_PLUS) {
            op = '+';
        } else if (peek(p)->kind == TK_MINUS) {
            op = '-';
        } else {
            break;
        }
        int line = peek(p)->line;
        bump(p);
        Expr *right = parse_multiplicative(p);
        if (!right) return NULL;
        Expr *combined = new_expr(p, EX_BINARY, line);
        combined->op = op;
        combined->left = left;
        combined->right = right;
        left = combined;
    }
    return left;
}

static Expr *parse_expr(Parser *p) {
    return parse_additive(p);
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
            char *low = lower_dup(token->text);
            int keyword = is_track_keyword(low);
            free(low);
            if (keyword) break;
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
        while (eat_semi(p)) {
        }
        if (eat(p, TK_RBRACE)) break;
        if (peek(p)->kind == TK_EOF) {
            err_set(p->err, peek(p)->line,
                    "незакритий блок доріжки: очікується `}`");
            return -1;
        }
        int line = peek(p)->line;
        char *name = take_ident(
            p, "команду доріжки (`ноти`, `тривалість`, `гучність`, `нехай`)",
            NULL);
        if (!name) return -1;
        char *low = lower_dup(name);
        TrackItem item;
        memset(&item, 0, sizeof(item));
        item.line = line;
        if (strcmp(low, "ноти") == 0) {
            item.kind = ITEM_NOTES;
            if (parse_note_list(p, &item.notes, &item.notes_len) != 0) {
                free(low);
                return -1;
            }
        } else if (strcmp(low, "тривалість") == 0) {
            item.kind = ITEM_DURATION;
            item.value = parse_expr(p);
            if (!item.value) {
                free(low);
                return -1;
            }
        } else if (strcmp(low, "гучність") == 0) {
            item.kind = ITEM_VELOCITY;
            item.value = parse_expr(p);
            if (!item.value) {
                free(low);
                return -1;
            }
        } else if (strcmp(low, "нехай") == 0) {
            item.kind = ITEM_LET;
            int var_line = 0;
            item.name = take_ident(p, "назву змінної після `нехай`", &var_line);
            if (!item.name) {
                free(low);
                return -1;
            }
            if (expect(p, TK_EQ, "`=` після назви змінної") != 0) {
                free(low);
                return -1;
            }
            item.value = parse_expr(p);
            if (!item.value) {
                free(low);
                return -1;
            }
        } else {
            err_set(p->err, line,
                    "невідома команда доріжки `%s` (очікується одна з: ноти, тривалість, гучність, нехай)",
                    low);
            free(low);
            return -1;
        }
        free(low);
        PUSH_ITEM(item);
    }
#undef PUSH_ITEM

    *out_items = items;
    *out_len = len;
    return 0;
}

static int parse_program(Parser *p, Program *program) {
    Stmt *items = NULL;
    size_t len = 0;
    size_t cap = 0;

#define PUSH_STMT(value)                                                        \
    do {                                                                        \
        if (len == cap) {                                                       \
            size_t next = cap ? cap * 2 : 8;                                    \
            items = arena_grow(p->arena, items, len, next, sizeof(Stmt));       \
            cap = next;                                                         \
        }                                                                       \
        items[len++] = (value);                                                 \
    } while (0)

    for (;;) {
        while (eat_semi(p)) {
        }
        if (peek(p)->kind == TK_EOF) break;
        int line = peek(p)->line;
        char *name = take_ident(
            p, "команду (`темпо`, `доріжка`, `нехай`, `грати`)", NULL);
        if (!name) return -1;
        char *low = lower_dup(name);
        Stmt stmt;
        memset(&stmt, 0, sizeof(stmt));
        stmt.line = line;
        if (strcmp(low, "темпо") == 0) {
            stmt.kind = ST_TEMPO;
            stmt.value = parse_expr(p);
            if (!stmt.value) {
                free(low);
                return -1;
            }
        } else if (strcmp(low, "нехай") == 0) {
            stmt.kind = ST_LET;
            stmt.name = take_ident(p, "назву змінної після `нехай`", NULL);
            if (!stmt.name) {
                free(low);
                return -1;
            }
            if (expect(p, TK_EQ, "`=` після назви змінної") != 0) {
                free(low);
                return -1;
            }
            stmt.value = parse_expr(p);
            if (!stmt.value) {
                free(low);
                return -1;
            }
        } else if (strcmp(low, "доріжка") == 0) {
            stmt.kind = ST_TRACK;
            stmt.name = take_ident(p, "назву доріжки після `доріжка`", NULL);
            if (!stmt.name) {
                free(low);
                return -1;
            }
            if (expect(p, TK_LBRACE, "`{` після назви доріжки") != 0) {
                free(low);
                return -1;
            }
            if (parse_track_body(p, &stmt.items, &stmt.items_len) != 0) {
                free(low);
                return -1;
            }
        } else if (strcmp(low, "грати") == 0) {
            stmt.kind = ST_PLAY;
        } else {
            err_set(p->err, line,
                    "невідома команда `%s` (очікується одна з: темпо, доріжка, грати, нехай)",
                    low);
            free(low);
            return -1;
        }
        free(low);
        PUSH_STMT(stmt);
    }
#undef PUSH_STMT

    program->items = items;
    program->len = len;
    return 0;
}

static int parse_score_source(const char *src, Arena *arena, Program *program,
                              Err *err) {
    Token *tokens = NULL;
    size_t count = 0;
    if (lex_lang(src, arena, &tokens, &count, err) != 0) return -1;
    Parser p;
    p.tokens = tokens;
    p.count = count;
    p.pos = 0;
    p.depth = 0;
    p.arena = arena;
    p.err = err;
    return parse_program(&p, program);
}

/* ------------------------------------------------------------------------- */
/* Backend: sequencer                                                        */
/* ------------------------------------------------------------------------- */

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

typedef struct {
    const char *name;
    double value;
} EnvEntry;

typedef struct {
    EnvEntry *items;
    size_t len;
    size_t cap;
} Env;

static void env_init(Env *env) {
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

static void env_set(Env *env, const char *name, double value) {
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

static int env_get(const Env *env, const char *name, double *out) {
    for (size_t i = 0; i < env->len; i++) {
        if (strcmp(env->items[i].name, name) == 0) {
            *out = env->items[i].value;
            return 1;
        }
    }
    return 0;
}

static int env_clone(const Env *src, Env *dst) {
    env_init(dst);
    if (src->len == 0) return 0;
    dst->items = xmalloc(src->len * sizeof(EnvEntry));
    memcpy(dst->items, src->items, src->len * sizeof(EnvEntry));
    dst->len = src->len;
    dst->cap = src->len;
    return 0;
}

static int eval_expr(Expr *expr, Env *env, double *out, Err *err) {
    double value = 0.0;
    switch (expr->kind) {
        case EX_NUMBER:
            value = expr->number;
            break;
        case EX_VAR:
            if (!env_get(env, expr->name, &value)) {
                err_set(err, expr->line, "невизначена змінна `%s`", expr->name);
                return -1;
            }
            break;
        case EX_NEG: {
            double inner = 0.0;
            if (eval_expr(expr->left, env, &inner, err) != 0) return -1;
            value = -inner;
            break;
        }
        case EX_BINARY: {
            double a = 0.0;
            double b = 0.0;
            if (eval_expr(expr->left, env, &a, err) != 0) return -1;
            if (eval_expr(expr->right, env, &b, err) != 0) return -1;
            switch (expr->op) {
                case '+': value = a + b; break;
                case '-': value = a - b; break;
                case '*': value = a * b; break;
                case '/':
                    if (b == 0.0) {
                        err_set(err, expr->line, "ділення на нуль");
                        return -1;
                    }
                    value = a / b;
                    break;
                default:
                    err_set(err, expr->line, "невідомий оператор");
                    return -1;
            }
            break;
        }
    }
    if (!isfinite(value)) {
        err_set(err, expr->line, "числовий вираз не є скінченним числом");
        return -1;
    }
    *out = value;
    return 0;
}

static long long ms_of(double value) {
    double rounded = round(value);
    if (!isfinite(rounded)) return LLONG_MAX;
    if (rounded > (double)LLONG_MAX) return LLONG_MAX;
    if (rounded < (double)LLONG_MIN) return LLONG_MIN;
    return (long long)rounded;
}

typedef struct {
    char *name;
    NoteItem *notes;
    size_t notes_len;
    size_t notes_cap;
    double duration_beats;
    int velocity;
} TrackBuild;

static void track_push_note(TrackBuild *track, NoteItem item) {
    if (track->notes_len == track->notes_cap) {
        size_t next = track->notes_cap ? track->notes_cap * 2 : 16;
        track->notes = xrealloc(track->notes, next * sizeof(NoteItem));
        track->notes_cap = next;
    }
    track->notes[track->notes_len++] = item;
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

static int play_program(Program *program, Score *score, Err *err) {
    Env env;
    env_init(&env);
    TrackBuild *tracks = NULL;
    size_t track_len = 0;
    size_t track_cap = 0;
    double tempo = 120.0;
    int has_play = 0;
    int play_line = 1;
    long long total_ms = 0;
    Event *events = NULL;
    size_t event_len = 0;
    size_t event_cap = 0;
    size_t sequence = 0;

    for (size_t s = 0; s < program->len; s++) {
        Stmt *stmt = &program->items[s];
        if (has_play) {
            err_set(err, stmt->line,
                    "після `грати` не може бути інших інструкцій; `грати` має бути останньою");
            goto fail;
        }
        if (stmt->kind == ST_TEMPO) {
            double bpm = 0.0;
            if (eval_expr(stmt->value, &env, &bpm, err) != 0) goto fail;
            if (!(bpm > 0.0)) {
                err_set(err, stmt->line, "темпо має бути більше 0 BPM");
                goto fail;
            }
            tempo = bpm;
        } else if (stmt->kind == ST_LET) {
            double value = 0.0;
            if (eval_expr(stmt->value, &env, &value, err) != 0) goto fail;
            env_set(&env, stmt->name, value);
        } else if (stmt->kind == ST_TRACK) {
            int duplicate = 0;
            for (size_t t = 0; t < track_len; t++) {
                if (strcmp(tracks[t].name, stmt->name) == 0) {
                    duplicate = 1;
                    break;
                }
            }
            if (duplicate) {
                err_set(err, stmt->line,
                        "дубльована доріжка `%s`; назви доріжок мають бути унікальними",
                        stmt->name);
                goto fail;
            }
            Env local;
            env_clone(&env, &local);
            TrackBuild build;
            memset(&build, 0, sizeof(build));
            build.name = stmt->name;
            build.duration_beats = 0.25;
            build.velocity = 100;
            int track_failed = 0;
            for (size_t i = 0; i < stmt->items_len; i++) {
                TrackItem *item = &stmt->items[i];
                if (item->kind == ITEM_NOTES) {
                    for (size_t k = 0; k < item->notes_len; k++) {
                        track_push_note(&build, item->notes[k]);
                    }
                } else if (item->kind == ITEM_DURATION) {
                    double value = 0.0;
                    if (eval_expr(item->value, &local, &value, err) != 0) {
                        track_failed = 1;
                        break;
                    }
                    if (!(value > 0.0) || !isfinite(value) || value > 256.0) {
                        err_set(err, item->line,
                                "тривалість має бути додатним дробом цілої ноти (не більше 256)");
                        track_failed = 1;
                        break;
                    }
                    build.duration_beats = value;
                } else if (item->kind == ITEM_VELOCITY) {
                    double value = 0.0;
                    if (eval_expr(item->value, &local, &value, err) != 0) {
                        track_failed = 1;
                        break;
                    }
                    if (!isfinite(value) || value != floor(value) || value < 1.0 ||
                        value > 127.0) {
                        err_set(err, item->line,
                                "гучність має бути цілим числом від 1 до 127");
                        track_failed = 1;
                        break;
                    }
                    build.velocity = (int)value;
                } else if (item->kind == ITEM_LET) {
                    double value = 0.0;
                    if (eval_expr(item->value, &local, &value, err) != 0) {
                        track_failed = 1;
                        break;
                    }
                    env_set(&local, item->name, value);
                }
            }
            env_free(&local);
            if (track_failed) {
                free(build.notes);
                goto fail;
            }
            if (track_len == track_cap) {
                size_t next = track_cap ? track_cap * 2 : 8;
                tracks = xrealloc(tracks, next * sizeof(TrackBuild));
                track_cap = next;
            }
            tracks[track_len++] = build;
        } else if (stmt->kind == ST_PLAY) {
            has_play = 1;
            play_line = stmt->line;
        }
    }

    if (!has_play) {
        int line = program->len ? program->items[program->len - 1].line : 1;
        err_set(err, line,
                "відсутня інструкція `грати`; додайте `грати` наприкінці партитури");
        goto fail;
    }
    if (track_len == 0) {
        err_set(err, play_line,
                "`грати` потребує щонайменше однієї `доріжка`");
        goto fail;
    }

    double beat_ms = 60000.0 / tempo;
    for (size_t t = 0; t < track_len; t++) {
        TrackBuild *track = &tracks[t];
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
                event->seq = sequence++;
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
                    event->seq = sequence++;
                }
                position_beats += step_beats;
            }
        }
        long long end_ms = ms_of(position_beats * beat_ms);
        if (end_ms > total_ms) total_ms = end_ms;
    }

    if (event_len == 0) {
        err_set(err, play_line,
                "партитура не містить відтворюваних нот (лише паузи)");
        goto fail;
    }

    qsort(events, event_len, sizeof(Event), event_compare);

    TrackInfo *infos = xmalloc(track_len * sizeof(TrackInfo));
    memset(infos, 0, track_len * sizeof(TrackInfo));
    for (size_t t = 0; t < track_len; t++) {
        infos[t].name = xstrdup(tracks[t].name);
        infos[t].velocity = tracks[t].velocity;
        infos[t].color = t;
        infos[t].note_count = 0;
    }
    for (size_t i = 0; i < event_len; i++) {
        infos[events[i].track_index].note_count++;
    }

    for (size_t t = 0; t < track_len; t++) free(tracks[t].notes);
    free(tracks);
    env_free(&env);

    score->tempo = tempo;
    score->beat_ms = beat_ms;
    score->total_ms = total_ms;
    score->events = events;
    score->event_len = event_len;
    score->tracks = infos;
    score->track_len = track_len;
    return 0;

fail:
    for (size_t i = 0; i < event_len; i++) {
        free(events[i].track);
        free(events[i].note);
    }
    free(events);
    for (size_t t = 0; t < track_len; t++) free(tracks[t].notes);
    free(tracks);
    env_free(&env);
    return -1;
}

/* ------------------------------------------------------------------------- */
/* Backend: text and JSON rendering                                          */
/* ------------------------------------------------------------------------- */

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
    buf_printf(out, "{\"ok\":false,\"status\":\"error\",\"line\":%d,\"error\":\"",
               err->line);
    json_escape(out, err->msg);
    buf_puts(out, "\"}");
}

static int chime_compile(const char *source, Score *out, Err *err) {
    Arena arena;
    arena_init(&arena);
    Program program;
    memset(&program, 0, sizeof(program));
    score_init(out);
    err_clear(err);
    int ok = 0;
    if (parse_score_source(source, &arena, &program, err) != 0) {
        ok = -1;
    } else if (play_program(&program, out, err) != 0) {
        score_free(out);
        ok = -1;
    }
    arena_free(&arena);
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Terminal UI DSL: lexer                                                    */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *text;
    int line;
    int quoted;
} UiToken;

static int ui_lex(const char *src, Arena *arena, UiToken **out_tokens,
                  size_t *out_count, Err *err) {
    UiToken *tokens = NULL;
    size_t count = 0;
    size_t cap = 0;
    size_t n = strlen(src);
    size_t i = 0;
    int line = 1;

#define UI_PUSH(txt, q)                                                         \
    do {                                                                        \
        if (count == cap) {                                                     \
            size_t next = cap ? cap * 2 : 64;                                   \
            tokens = arena_grow(arena, tokens, count, next, sizeof(UiToken));   \
            cap = next;                                                         \
        }                                                                       \
        tokens[count].text = (txt);                                             \
        tokens[count].line = line;                                              \
        tokens[count].quoted = (q);                                             \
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
        if (cp == '"') {
            int start_line = line;
            i++;
            Buf text;
            buf_init(&text);
            for (;;) {
                if (i >= n) {
                    err_set(err, start_line, "незакритий рядок у лапках");
                    buf_free(&text);
                    return -1;
                }
                uint32_t d = 0;
                int dstep = u8_decode(src + i, n - i, &d);
                if (d == '"') {
                    i += (size_t)dstep;
                    break;
                }
                if (d == '\\') {
                    i += (size_t)dstep;
                    if (i >= n) {
                        err_set(err, start_line, "незавершене екранування");
                        buf_free(&text);
                        return -1;
                    }
                    uint32_t e = 0;
                    int estep = u8_decode(src + i, n - i, &e);
                    char enc[4];
                    int elen = 0;
                    if (e == 'n') {
                        enc[0] = '\n';
                        elen = 1;
                    } else if (e == 't') {
                        enc[0] = '\t';
                        elen = 1;
                    } else if (e == '"') {
                        enc[0] = '"';
                        elen = 1;
                    } else if (e == '\\') {
                        enc[0] = '\\';
                        elen = 1;
                    } else {
                        elen = u8_encode(e, enc);
                    }
                    buf_append_n(&text, enc, (size_t)elen);
                    i += (size_t)estep;
                    continue;
                }
                if (d == '\n') line++;
                char enc[4];
                int len = u8_encode(d, enc);
                buf_append_n(&text, enc, (size_t)len);
                i += (size_t)dstep;
            }
            buf_cstr(&text);
            UI_PUSH(text.data, 1);
            continue;
        }
        if (cp == '{' || cp == '}') {
            char *text = arena_strndup(arena, src + i, (size_t)step);
            UI_PUSH(text, 0);
            i += (size_t)step;
            continue;
        }
        if (cp == ':') {
            err_set(err, line, "неочікуваний символ «:»");
            return -1;
        }
        size_t start = i;
        while (i < n) {
            uint32_t d = 0;
            int dstep = u8_decode(src + i, n - i, &d);
            if (cp_is_space(d) || d == '{' || d == '}' || d == '"') break;
            if (d == '/' && i + 1 < n && src[i + 1] == '/') break;
            i += (size_t)dstep;
        }
        if (start == i) {
            err_set(err, line, "неочікуваний символ «%c»", (char)raw);
            return -1;
        }
        char *text = arena_strndup(arena, src + start, i - start);
        UI_PUSH(text, 0);
    }
#undef UI_PUSH

    *out_tokens = tokens;
    *out_count = count;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Terminal UI DSL: syntax tree                                              */
/* ------------------------------------------------------------------------- */

typedef enum { SIZE_CELLS, SIZE_PERCENT } SizeKind;

typedef struct {
    SizeKind kind;
    double value;
} Size;

typedef enum { FLOW_ROW, FLOW_COLUMN } Flow;
typedef enum { ALIGN_START, ALIGN_CENTER, ALIGN_END } Align;

typedef struct {
    unsigned char r;
    unsigned char g;
    unsigned char b;
} Rgb;

typedef struct {
    char *name;
    Rgb rgb;
} PaletteEntry;

typedef struct Region Region;
typedef struct Widget Widget;

typedef struct Node {
    int is_region;
    Region *region;
    Widget *widget;
} Node;

struct Widget {
    char *kind;
    char *text;
    char *source;
    int has_size;
    Size size_w;
    Size size_h;
    double grow;
    char *color;
    char *fill;
    Align align;
    char *action;
    char *title;
    size_t scroll;
    char *view;
    char *cond;
    int bold;
    int invert;
    int border;
};

struct Region {
    int has_cell;
    Size cell_x;
    Size cell_y;
    Size cell_w;
    Size cell_h;
    int has_size;
    Size size_w;
    Size size_h;
    double grow;
    Flow flow;
    int gap;
    int pad_x;
    int pad_y;
    int border;
    char *title;
    char *fill;
    char *color;
    char *view;
    char *cond;
    Node **children;
    size_t len;
    size_t cap;
};

typedef struct {
    int cols;
    int rows;
    char *version;
    double tempo;
    PaletteEntry *palette;
    size_t palette_len;
    size_t palette_cap;
    Region *root;
    Arena arena;
} Doc;

/* ------------------------------------------------------------------------- */
/* Terminal UI DSL: parser                                                   */
/* ------------------------------------------------------------------------- */

typedef struct {
    UiToken *tokens;
    size_t count;
    size_t pos;
    Arena *arena;
    Err *err;
} UiParser;

static UiToken *ui_peek(UiParser *p) {
    return p->pos < p->count ? &p->tokens[p->pos] : NULL;
}

static void ui_bump(UiParser *p) {
    if (p->pos < p->count) p->pos++;
}

static int ui_at(UiParser *p, const char *word) {
    UiToken *token = ui_peek(p);
    return token && !token->quoted && str_eq_ci(token->text, word);
}

static const char *ui_describe(UiParser *p) {
    UiToken *token = ui_peek(p);
    return token ? token->text : "кінець файлу";
}

static int ui_expect_word(UiParser *p, const char *word) {
    if (ui_at(p, word)) {
        ui_bump(p);
        return 0;
    }
    int line = ui_peek(p) ? ui_peek(p)->line : 1;
    err_set(p->err, line, "очікується «%s», знайдено «%s»", word,
            ui_describe(p));
    return -1;
}

static char *ui_take_word(UiParser *p, int *line_out) {
    UiToken *token = ui_peek(p);
    if (!token) {
        err_set(p->err, 1, "неочікуваний кінець файлу");
        return NULL;
    }
    char *text = token->text;
    if (line_out) *line_out = token->line;
    ui_bump(p);
    return text;
}

static char *ui_ident(UiParser *p, int *line_out) {
    char *text = ui_take_word(p, line_out);
    if (!text) return NULL;
    if (text[0] == '\0') {
        err_set(p->err, line_out ? *line_out : 1, "порожній ідентифікатор");
        return NULL;
    }
    return text;
}

static char *ui_string(UiParser *p) {
    UiToken *token = ui_peek(p);
    if (token && token->quoted) {
        char *text = token->text;
        ui_bump(p);
        return text;
    }
    int line = token ? token->line : 1;
    err_set(p->err, line, "очікується рядок у лапках, знайдено «%s»",
            ui_describe(p));
    return NULL;
}

static int ui_number(UiParser *p, double *out) {
    int line = 0;
    char *text = ui_take_word(p, &line);
    if (!text) return -1;
    char *endptr = NULL;
    double value = strtod(text, &endptr);
    if (endptr == text || *endptr != '\0') {
        err_set(p->err, line, "очікується число, знайдено «%s»", text);
        return -1;
    }
    *out = value;
    return 0;
}

static int ui_size(UiParser *p, Size *out) {
    int line = 0;
    char *text = ui_take_word(p, &line);
    if (!text) return -1;
    size_t len = strlen(text);
    if (len > 0 && text[len - 1] == '%') {
        char *raw = xmalloc(len);
        memcpy(raw, text, len - 1);
        raw[len - 1] = '\0';
        char *endptr = NULL;
        double value = strtod(raw, &endptr);
        int bad = (endptr == raw || *endptr != '\0');
        free(raw);
        if (bad) {
            err_set(p->err, line, "некоректний відсоток «%s»", text);
            return -1;
        }
        if (value < 0.0 || value > 100.0) {
            err_set(p->err, line, "відсоток має бути 0..100");
            return -1;
        }
        out->kind = SIZE_PERCENT;
        out->value = value;
        return 0;
    }
    char *endptr = NULL;
    double value = strtod(text, &endptr);
    if (endptr == text || *endptr != '\0') {
        err_set(p->err, line, "некоректний розмір «%s»", text);
        return -1;
    }
    if (value < 0.0 || value > 10000.0) {
        err_set(p->err, line, "розмір поза межами 0..10000");
        return -1;
    }
    out->kind = SIZE_CELLS;
    out->value = round(value);
    return 0;
}

static int parse_hex_color(const char *text, Rgb *out) {
    if (!text || text[0] != '#') return 0;
    if (strlen(text) != 7) return 0;
    for (int i = 1; i < 7; i++) {
        if (!isxdigit((unsigned char)text[i])) return 0;
    }
    unsigned int r = 0, g = 0, b = 0;
    if (sscanf(text + 1, "%2x%2x%2x", &r, &g, &b) != 3) return 0;
    out->r = (unsigned char)r;
    out->g = (unsigned char)g;
    out->b = (unsigned char)b;
    return 1;
}

static void palette_set(Doc *doc, char *name, Rgb rgb) {
    char *low = lower_dup(name);
    for (size_t i = 0; i < doc->palette_len; i++) {
        if (strcmp(doc->palette[i].name, low) == 0) {
            doc->palette[i].rgb = rgb;
            free(low);
            return;
        }
    }
    if (doc->palette_len == doc->palette_cap) {
        size_t next = doc->palette_cap ? doc->palette_cap * 2 : 16;
        doc->palette = xrealloc(doc->palette, next * sizeof(PaletteEntry));
        doc->palette_cap = next;
    }
    doc->palette[doc->palette_len].name = low;
    doc->palette[doc->palette_len].rgb = rgb;
    doc->palette_len++;
}

static Region *new_region(Arena *arena) {
    Region *region = arena_alloc(arena, sizeof(Region));
    region->flow = FLOW_COLUMN;
    return region;
}

static void region_add(UiParser *p, Region *region, Node *node) {
    if (region->len == region->cap) {
        size_t next = region->cap ? region->cap * 2 : 8;
        region->children = arena_grow(p->arena, region->children, region->len,
                                      next, sizeof(Node *));
        region->cap = next;
    }
    Node *slot = arena_alloc(p->arena, sizeof(Node));
    *slot = *node;
    region->children[region->len++] = slot;
}

static Region *ui_region(UiParser *p);

static Widget *ui_widget(UiParser *p) {
    int line = 0;
    char *kind = ui_ident(p, &line);
    if (!kind) return NULL;
    char *id = ui_ident(p, NULL);
    if (!id) return NULL;
    (void)id;
    Widget *widget = arena_alloc(p->arena, sizeof(Widget));
    char *low = lower_dup(kind);
    widget->kind = arena_strdup(p->arena, low);
    free(low);
    widget->align = ALIGN_START;
    for (;;) {
        UiToken *token = ui_peek(p);
        if (!token) break;
        if (!token->quoted &&
            (strcmp(token->text, "}") == 0 || str_eq_ci(token->text, "нота") ||
             str_eq_ci(token->text, "панель"))) {
            break;
        }
        int key_line = 0;
        char *key = ui_take_word(p, &key_line);
        if (!key) return NULL;
        char *key_low = lower_dup(key);
        if (strcmp(key_low, "текст") == 0) {
            widget->text = ui_string(p);
            if (!widget->text) { free(key_low); return NULL; }
        } else if (strcmp(key_low, "джерело") == 0) {
            char *value = ui_ident(p, NULL);
            if (!value) { free(key_low); return NULL; }
            char *vlow = lower_dup(value);
            widget->source = arena_strdup(p->arena, vlow);
            free(vlow);
        } else if (strcmp(key_low, "розмір") == 0) {
            if (ui_size(p, &widget->size_w) != 0 ||
                ui_size(p, &widget->size_h) != 0) {
                free(key_low);
                return NULL;
            }
            widget->has_size = 1;
        } else if (strcmp(key_low, "ріст") == 0) {
            double value = 0.0;
            if (ui_number(p, &value) != 0) { free(key_low); return NULL; }
            if (value < 0.0) {
                err_set(p->err, key_line, "ріст не може бути від'ємним");
                free(key_low);
                return NULL;
            }
            widget->grow = value;
        } else if (strcmp(key_low, "колір") == 0) {
            widget->color = ui_ident(p, NULL);
            if (!widget->color) { free(key_low); return NULL; }
        } else if (strcmp(key_low, "заливка") == 0) {
            widget->fill = ui_ident(p, NULL);
            if (!widget->fill) { free(key_low); return NULL; }
        } else if (strcmp(key_low, "вирівняти") == 0) {
            int value_line = 0;
            char *value = ui_ident(p, &value_line);
            if (!value) { free(key_low); return NULL; }
            if (str_eq_ci(value, "початок")) {
                widget->align = ALIGN_START;
            } else if (str_eq_ci(value, "центр")) {
                widget->align = ALIGN_CENTER;
            } else if (str_eq_ci(value, "кінець")) {
                widget->align = ALIGN_END;
            } else {
                err_set(p->err, value_line,
                        "вирівняти має бути початок, центр або кінець, знайдено «%s»",
                        value);
                free(key_low);
                return NULL;
            }
        } else if (strcmp(key_low, "дія") == 0) {
            char *value = ui_ident(p, NULL);
            if (!value) { free(key_low); return NULL; }
            char *vlow = lower_dup(value);
            widget->action = arena_strdup(p->arena, vlow);
            free(vlow);
        } else if (strcmp(key_low, "значення") == 0) {
            if (!ui_ident(p, NULL)) { free(key_low); return NULL; }
        } else if (strcmp(key_low, "клавіша") == 0) {
            if (!ui_string(p)) { free(key_low); return NULL; }
        } else if (strcmp(key_low, "заголовок") == 0) {
            widget->title = ui_string(p);
            if (!widget->title) { free(key_low); return NULL; }
        } else if (strcmp(key_low, "прокрутка") == 0) {
            double value = 0.0;
            if (ui_number(p, &value) != 0) { free(key_low); return NULL; }
            widget->scroll = value > 0.0 ? (size_t)value : 0;
        } else if (strcmp(key_low, "вид") == 0) {
            char *value = ui_ident(p, NULL);
            if (!value) { free(key_low); return NULL; }
            char *vlow = lower_dup(value);
            widget->view = arena_strdup(p->arena, vlow);
            free(vlow);
        } else if (strcmp(key_low, "якщо") == 0) {
            char *value = ui_ident(p, NULL);
            if (!value) { free(key_low); return NULL; }
            char *vlow = lower_dup(value);
            widget->cond = arena_strdup(p->arena, vlow);
            free(vlow);
        } else if (strcmp(key_low, "жирний") == 0) {
            widget->bold = 1;
        } else if (strcmp(key_low, "інверсія") == 0) {
            widget->invert = 1;
        } else if (strcmp(key_low, "межа") == 0) {
            widget->border = 1;
        } else {
            err_set(p->err, key_line, "невідома властивість ноти «%s»", key_low);
            free(key_low);
            return NULL;
        }
        free(key_low);
    }
    return widget;
}

static Region *ui_region(UiParser *p) {
    int line = 0;
    char *id = ui_ident(p, &line);
    if (!id) return NULL;
    (void)id;
    if (ui_expect_word(p, "{") != 0) return NULL;
    Region *region = new_region(p->arena);
    for (;;) {
        UiToken *next = ui_peek(p);
        if (!next) {
            err_set(p->err, line, "незакритий блок панелі: очікується «}»");
            return NULL;
        }
        if (!next->quoted && strcmp(next->text, "}") == 0) {
            ui_bump(p);
            break;
        }
        int key_line = 0;
        char *key = ui_take_word(p, &key_line);
        if (!key) return NULL;
        char *key_low = lower_dup(key);
        if (strcmp(key_low, "панель") == 0) {
            Region *child = ui_region(p);
            if (!child) { free(key_low); return NULL; }
            Node node;
            node.is_region = 1;
            node.region = child;
            node.widget = NULL;
            region_add(p, region, &node);
        } else if (strcmp(key_low, "нота") == 0) {
            Widget *child = ui_widget(p);
            if (!child) { free(key_low); return NULL; }
            Node node;
            node.is_region = 0;
            node.region = NULL;
            node.widget = child;
            region_add(p, region, &node);
        } else if (strcmp(key_low, "клітинка") == 0) {
            if (ui_size(p, &region->cell_x) != 0 ||
                ui_size(p, &region->cell_y) != 0 ||
                ui_size(p, &region->cell_w) != 0 ||
                ui_size(p, &region->cell_h) != 0) {
                free(key_low);
                return NULL;
            }
            region->has_cell = 1;
        } else if (strcmp(key_low, "розмір") == 0) {
            if (ui_size(p, &region->size_w) != 0 ||
                ui_size(p, &region->size_h) != 0) {
                free(key_low);
                return NULL;
            }
            region->has_size = 1;
        } else if (strcmp(key_low, "ріст") == 0) {
            double value = 0.0;
            if (ui_number(p, &value) != 0) { free(key_low); return NULL; }
            if (value < 0.0) {
                err_set(p->err, key_line, "ріст не може бути від'ємним");
                free(key_low);
                return NULL;
            }
            region->grow = value;
        } else if (strcmp(key_low, "плин") == 0) {
            int value_line = 0;
            char *value = ui_ident(p, &value_line);
            if (!value) { free(key_low); return NULL; }
            if (str_eq_ci(value, "рядок")) {
                region->flow = FLOW_ROW;
            } else if (str_eq_ci(value, "стовпець")) {
                region->flow = FLOW_COLUMN;
            } else {
                err_set(p->err, value_line,
                        "плин має бути «рядок» або «стовпець», знайдено «%s»",
                        value);
                free(key_low);
                return NULL;
            }
        } else if (strcmp(key_low, "проміжок") == 0) {
            double value = 0.0;
            if (ui_number(p, &value) != 0) { free(key_low); return NULL; }
            if (value < 0.0) {
                err_set(p->err, key_line, "проміжок не може бути від'ємним");
                free(key_low);
                return NULL;
            }
            region->gap = (int)round(value);
        } else if (strcmp(key_low, "поля") == 0) {
            double x = 0.0;
            double y = 0.0;
            if (ui_number(p, &x) != 0 || ui_number(p, &y) != 0) {
                free(key_low);
                return NULL;
            }
            if (x < 0.0 || y < 0.0) {
                err_set(p->err, key_line, "поля не можуть бути від'ємними");
                free(key_low);
                return NULL;
            }
            region->pad_x = (int)round(x);
            region->pad_y = (int)round(y);
        } else if (strcmp(key_low, "межа") == 0) {
            region->border = 1;
        } else if (strcmp(key_low, "заголовок") == 0) {
            region->title = ui_string(p);
            if (!region->title) { free(key_low); return NULL; }
        } else if (strcmp(key_low, "заливка") == 0) {
            region->fill = ui_ident(p, NULL);
            if (!region->fill) { free(key_low); return NULL; }
        } else if (strcmp(key_low, "колір") == 0) {
            region->color = ui_ident(p, NULL);
            if (!region->color) { free(key_low); return NULL; }
        } else if (strcmp(key_low, "вид") == 0) {
            char *value = ui_ident(p, NULL);
            if (!value) { free(key_low); return NULL; }
            char *vlow = lower_dup(value);
            region->view = arena_strdup(p->arena, vlow);
            free(vlow);
        } else if (strcmp(key_low, "якщо") == 0) {
            char *value = ui_ident(p, NULL);
            if (!value) { free(key_low); return NULL; }
            char *vlow = lower_dup(value);
            region->cond = arena_strdup(p->arena, vlow);
            free(vlow);
        } else {
            err_set(p->err, key_line, "невідома властивість панелі «%s»",
                    key_low);
            free(key_low);
            return NULL;
        }
        free(key_low);
    }
    return region;
}

static int ui_parse_doc(const char *src, Doc *doc, Err *err) {
    memset(doc, 0, sizeof(*doc));
    arena_init(&doc->arena);
    doc->cols = DEFAULT_WIDTH;
    doc->rows = DEFAULT_HEIGHT;
    doc->version = xstrdup("Chime · термінал");
    doc->tempo = 120.0;

    UiToken *tokens = NULL;
    size_t count = 0;
    if (ui_lex(src, &doc->arena, &tokens, &count, err) != 0) return -1;
    UiParser p;
    p.tokens = tokens;
    p.count = count;
    p.pos = 0;
    p.arena = &doc->arena;
    p.err = err;

    while (ui_peek(&p)) {
        int line = 0;
        char *key = ui_take_word(&p, &line);
        if (!key) return -1;
        char *key_low = lower_dup(key);
        if (strcmp(key_low, "термінал") == 0) {
            double cols = 0.0;
            double rows = 0.0;
            if (ui_number(&p, &cols) != 0 || ui_number(&p, &rows) != 0) {
                free(key_low);
                return -1;
            }
            if (!(cols >= MIN_WIDTH && cols <= MAX_WIDTH)) {
                err_set(err, line, "ширина термінала має бути %d..%d", MIN_WIDTH,
                        MAX_WIDTH);
                free(key_low);
                return -1;
            }
            if (!(rows >= MIN_HEIGHT && rows <= MAX_HEIGHT)) {
                err_set(err, line, "висота термінала має бути %d..%d", MIN_HEIGHT,
                        MAX_HEIGHT);
                free(key_low);
                return -1;
            }
            doc->cols = (int)cols;
            doc->rows = (int)rows;
        } else if (strcmp(key_low, "версія") == 0) {
            char *value = ui_string(&p);
            if (!value) { free(key_low); return -1; }
            free(doc->version);
            doc->version = xstrdup(value);
        } else if (strcmp(key_low, "темпо") == 0) {
            double tempo = 0.0;
            if (ui_number(&p, &tempo) != 0) { free(key_low); return -1; }
            if (!(tempo > 0.0)) {
                err_set(err, line, "темпо має бути більше 0");
                free(key_low);
                return -1;
            }
            doc->tempo = tempo;
        } else if (strcmp(key_low, "палітра") == 0) {
            if (!ui_ident(&p, NULL)) { free(key_low); return -1; }
            if (ui_expect_word(&p, "{") != 0) { free(key_low); return -1; }
            while (!ui_at(&p, "}")) {
                if (!ui_peek(&p)) {
                    err_set(err, line, "незакритий блок палітри: очікується «}»");
                    free(key_low);
                    return -1;
                }
                int name_line = 0;
                int value_line = 0;
                char *name = ui_ident(&p, &name_line);
                if (!name) { free(key_low); return -1; }
                char *value = ui_ident(&p, &value_line);
                if (!value) { free(key_low); return -1; }
                (void)name_line;
                Rgb rgb;
                if (!parse_hex_color(value, &rgb)) {
                    err_set(err, value_line, "колір «%s» має бути #rrggbb",
                            value);
                    free(key_low);
                    return -1;
                }
                palette_set(doc, name, rgb);
            }
            if (ui_expect_word(&p, "}") != 0) { free(key_low); return -1; }
        } else if (strcmp(key_low, "панель") == 0) {
            if (doc->root) {
                err_set(err, line, "дозволена лише одна коренева панель");
                free(key_low);
                return -1;
            }
            doc->root = ui_region(&p);
            if (!doc->root) { free(key_low); return -1; }
        } else {
            err_set(err, line,
                    "невідома директива «%s» (очікується термінал, версія, темпо, палітра або панель)",
                    key_low);
            free(key_low);
            return -1;
        }
        free(key_low);
    }
    if (!doc->root) {
        err_set(err, 1, "відсутня коренева панель");
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Terminal UI: colours, cells, grid                                         */
/* ------------------------------------------------------------------------- */

static int resolve_color(Doc *doc, const char *name, Rgb *out) {
    if (!name) return 0;
    char *low = lower_dup(name);
    for (size_t i = 0; i < doc->palette_len; i++) {
        if (strcmp(doc->palette[i].name, low) == 0) {
            *out = doc->palette[i].rgb;
            free(low);
            return 1;
        }
    }
    free(low);
    return parse_hex_color(name, out);
}

static Rgb ink_color(Doc *doc) {
    Rgb rgb;
    if (resolve_color(doc, "чорнило", &rgb)) return rgb;
    Rgb fallback = {242, 232, 216};
    return fallback;
}

static Rgb color_or(Doc *doc, const char *name, Rgb fallback) {
    Rgb rgb;
    if (resolve_color(doc, name, &rgb)) return rgb;
    return fallback;
}

typedef struct {
    int has_fg;
    int has_bg;
    Rgb fg;
    Rgb bg;
    int bold;
    int invert;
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

static Style style_bold(Style style) {
    style.bold = 1;
    return style;
}

static int style_equal(Style a, Style b) {
    if (a.has_fg != b.has_fg || a.has_bg != b.has_bg || a.bold != b.bold ||
        a.invert != b.invert)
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
} Cell;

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

static Rect rect_inset(Rect rect, int dx, int dy) {
    Rect out;
    out.x = rect.x + dx;
    out.y = rect.y + dy;
    out.w = rect.w - dx * 2;
    out.h = rect.h - dy * 2;
    if (out.w < 0) out.w = 0;
    if (out.h < 0) out.h = 0;
    return out;
}

static int rect_empty(Rect rect) {
    return rect.w <= 0 || rect.h <= 0;
}

typedef struct {
    int width;
    int height;
    Cell *cells;
    int has_prompt;
    int prompt_row;
    int prompt_col;
} Grid;

static void grid_init(Grid *grid, int width, int height) {
    grid->width = width;
    grid->height = height;
    grid->cells = xmalloc((size_t)width * (size_t)height * sizeof(Cell));
    grid->has_prompt = 0;
    grid->prompt_row = 0;
    grid->prompt_col = 0;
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

static void grid_put(Grid *grid, int x, int y, const char *ch, Style style) {
    if (x < 0 || y < 0 || x >= grid->width || y >= grid->height) return;
    Cell *cell = &grid->cells[(size_t)y * (size_t)grid->width + (size_t)x];
    snprintf(cell->ch, sizeof(cell->ch), "%s", ch);
    cell->style = style;
}

static void grid_put_cp(Grid *grid, int x, int y, uint32_t cp, Style style) {
    char enc[4];
    int len = u8_encode(cp, enc);
    char text[5];
    memcpy(text, enc, (size_t)len);
    text[len] = '\0';
    grid_put(grid, x, y, text, style);
}

static void grid_text(Grid *grid, int x, int y, const char *text, Style style) {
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
        if (cp < 0x20 || cp == 0x7F) {
            i += (size_t)step;
            continue;
        }
        grid_put_cp(grid, x, y, cp, style);
        x++;
        i += (size_t)step;
    }
}

static void grid_text_in(Grid *grid, Rect rect, int x, int y, const char *text,
                         Style style) {
    if (y < rect.y || y >= rect.y + rect.h) return;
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
        if (cp < 0x20 || cp == 0x7F) {
            i += (size_t)step;
            continue;
        }
        grid_put_cp(grid, x, y, cp, style);
        x++;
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

static void grid_draw_box(Grid *grid, Rect rect, const char *title, Style style,
                          Rgb accent) {
    if (rect.w < 2 || rect.h < 2) return;
    int x2 = rect.x + rect.w - 1;
    int y2 = rect.y + rect.h - 1;
    grid_put(grid, rect.x, rect.y, "┌", style);
    grid_put(grid, x2, rect.y, "┐", style);
    grid_put(grid, rect.x, y2, "└", style);
    grid_put(grid, x2, y2, "┘", style);
    for (int x = rect.x + 1; x < x2; x++) {
        grid_put(grid, x, rect.y, "─", style);
        grid_put(grid, x, y2, "─", style);
    }
    for (int y = rect.y + 1; y < y2; y++) {
        grid_put(grid, rect.x, y, "│", style);
        grid_put(grid, x2, y, "│", style);
    }
    if (title) {
        size_t available = rect.w > 5 ? (size_t)(rect.w - 5) : 0;
        char *fitted = fit_chars(title, available);
        Buf label;
        buf_init(&label);
        buf_printf(&label, " %s ", fitted);
        Style title_style;
        memset(&title_style, 0, sizeof(title_style));
        title_style.has_fg = 1;
        title_style.fg = accent;
        title_style.has_bg = style.has_bg;
        title_style.bg = style.bg;
        title_style.bold = 1;
        grid_text(grid, rect.x + 2, rect.y, buf_cstr(&label), title_style);
        buf_free(&label);
        free(fitted);
    }
}

static void grid_hline(Grid *grid, Rect rect, Style style) {
    if (rect.h <= 0) return;
    for (int x = rect.x; x < rect.x + rect.w; x++) {
        grid_put(grid, x, rect.y, "─", style);
    }
}

static void grid_plain(Grid *grid, Buf *out) {
    for (int y = 0; y < grid->height; y++) {
        int last = -1;
        size_t start = out->len;
        for (int x = 0; x < grid->width; x++) {
            Cell *cell = &grid->cells[(size_t)y * (size_t)grid->width + (size_t)x];
            if (strcmp(cell->ch, " ") != 0) last = x;
        }
        for (int x = 0; x <= last; x++) {
            Cell *cell = &grid->cells[(size_t)y * (size_t)grid->width + (size_t)x];
            buf_puts(out, cell->ch);
        }
        (void)start;
        buf_putc(out, '\n');
    }
}

static void write_style(FILE *out, Style style) {
    fputs("\x1b[0m", out);
    if (style.bold) fputs("\x1b[1m", out);
    Rgb fg = style.fg;
    Rgb bg = style.bg;
    int has_fg = style.has_fg;
    int has_bg = style.has_bg;
    if (style.invert) {
        Rgb temp = fg;
        fg = bg;
        bg = temp;
        int temp_has = has_fg;
        has_fg = has_bg;
        has_bg = temp_has;
    }
    if (has_bg)
        fprintf(out, "\x1b[48;2;%u;%u;%um", (unsigned)bg.r, (unsigned)bg.g,
                (unsigned)bg.b);
    if (has_fg)
        fprintf(out, "\x1b[38;2;%u;%u;%um", (unsigned)fg.r, (unsigned)fg.g,
                (unsigned)fg.b);
}

static void grid_write_ansi(Grid *grid, FILE *out) {
    for (int y = 0; y < grid->height; y++) {
        fprintf(out, "\x1b[%d;1H", y + 1);
        Style current = style_default();
        for (int x = 0; x < grid->width; x++) {
            Cell *cell = &grid->cells[(size_t)y * (size_t)grid->width + (size_t)x];
            if (!style_equal(cell->style, current)) {
                write_style(out, cell->style);
                current = cell->style;
            }
            fputs(cell->ch, out);
        }
        fputs("\x1b[0m", out);
    }
}

/* ------------------------------------------------------------------------- */
/* Terminal UI: embedded help texts                                          */
/* ------------------------------------------------------------------------- */

static const char SHORT_HELP[] =
    "ГРАТИ       виконати партитуру\n"
    "ПРИКЛАД N   завантажити приклад 1-4\n"
    "ОЧИСТИТИ    очистити партитуру\n"
    "ДОВІДКА     посібник мови\n"
    "РЕДАГУВАТИ  рядки до :кінець\n"
    "ВИЙТИ       закрити термінал\n"
    "\n"
    "порожній рядок — пропуск";

static const char GUIDE_TEXT[] =
    "CHIME · МОВА ПАРТИТУР\n"
    "\n"
    "темпо 120\n"
    "\n"
    "доріжка мелодія {\n"
    "  ноти C4 E4 G4\n"
    "  тривалість 1/4\n"
    "  гучність 100\n"
    "}\n"
    "\n"
    "грати\n"
    "\n"
    "НОТИ\n"
    "C4 D#4 Eb4 — висота й октава 0-8\n"
    "пауза — тиша, просуває час\n"
    "[C4, E4, G4] — акорд, один слот\n"
    "\n"
    "ТРИВАЛІСТЬ\n"
    "частка цілої ноти: 1/4, 1/8, 0.5\n"
    "ГУЧНІСТЬ 1..127\n"
    "нехай ім'я = 1/8 — змінна\n"
    "грати — остання інструкція\n"
    "\n"
    "КОМАНДИ ТЕРМІНАЛА\n"
    "грати · приклад N · очистити\n"
    "довідка · редагувати · вийти\n"
    "редагування завершує :кінець\n"
    "\n"
    "ЦЕЙ ІНТЕРФЕЙС\n"
    "розмітка — стовпці й рядки\n"
    "frontend.chmui, без HTML і JS";

/* ------------------------------------------------------------------------- */
/* Terminal UI: runtime state                                                */
/* ------------------------------------------------------------------------- */

typedef struct {
    Buf source;
    Buf output;
    Buf message;
    Score score;
    int has_score;
    Err error;
    int has_error;
    int example;
    char view[32];
    char mode[32];
    int dirty;
} State;

static void state_set_message(State *state, const char *fmt, ...) {
    char tmp[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    buf_clear(&state->message);
    buf_puts(&state->message, tmp);
}

static void state_set_view(State *state, const char *view) {
    snprintf(state->view, sizeof(state->view), "%s", view);
}

static void state_set_mode(State *state, const char *mode) {
    snprintf(state->mode, sizeof(state->mode), "%s", mode);
}

static void state_free(State *state) {
    buf_free(&state->source);
    buf_free(&state->output);
    buf_free(&state->message);
    if (state->has_score) score_free(&state->score);
    state->has_score = 0;
}

static void state_run(State *state) {
    if (str_is_blank(buf_cstr(&state->source))) {
        buf_clear(&state->output);
        if (state->has_score) score_free(&state->score);
        state->has_score = 0;
        state->has_error = 0;
        err_clear(&state->error);
        state_set_mode(state, "очікування");
        state_set_message(state,
                          "немає партитури · «редагувати» або «приклад 1»");
        return;
    }
    Score score;
    Err err;
    if (chime_compile(buf_cstr(&state->source), &score, &err) == 0) {
        size_t events = score.event_len;
        Buf rendered;
        buf_init(&rendered);
        score_render_text(&score, &rendered);
        buf_clear(&state->output);
        buf_puts(&state->output, buf_cstr(&rendered));
        buf_free(&rendered);
        if (state->has_score) score_free(&state->score);
        state->score = score;
        state->has_score = 1;
        state->has_error = 0;
        err_clear(&state->error);
        state->dirty = 0;
        state_set_mode(state, "гаразд");
        state_set_message(state, "партитуру виконано · %zu подій", events);
    } else {
        buf_clear(&state->output);
        if (state->has_score) score_free(&state->score);
        state->has_score = 0;
        state_set_mode(state, "помилка");
        state_set_message(state, "помилка в рядку %d", err.line);
        state->error = err;
        state->has_error = 1;
    }
}

static void state_load_example(State *state, int index) {
    if (index < 0 || index >= EXAMPLE_COUNT) return;
    const Example *example = &EXAMPLES[index];
    buf_clear(&state->source);
    buf_puts(&state->source, example->source);
    state->example = index + 1;
    state_set_view(state, "студія");
    state->dirty = 0;
    state_run(state);
    if (!state->has_error) {
        state_set_message(state, "приклад %d · %s", example->number,
                          example->name);
    }
}

static void state_clear(State *state) {
    buf_clear(&state->source);
    buf_clear(&state->output);
    if (state->has_score) score_free(&state->score);
    state->has_score = 0;
    state->has_error = 0;
    err_clear(&state->error);
    state->example = 0;
    state->dirty = 0;
    state_set_view(state, "студія");
    state_set_mode(state, "очікування");
    state_set_message(state,
                      "партитуру очищено · «редагувати» або «приклад N»");
}

static void state_start(State *state) {
    memset(state, 0, sizeof(*state));
    buf_init(&state->source);
    buf_init(&state->output);
    buf_init(&state->message);
    score_init(&state->score);
    err_clear(&state->error);
    state->example = 0;
    state_set_view(state, "студія");
    state_set_mode(state, "очікування");
    state_set_message(state, "готово · «довідка» або «грати»");
    state_load_example(state, 0);
}

/* ------------------------------------------------------------------------- */
/* Terminal UI: bindings                                                     */
/* ------------------------------------------------------------------------- */

static void format_number3(Buf *out, double value) {
    if (value == floor(value) && fabs(value) < 1e15) {
        buf_printf(out, "%lld", (long long)value);
        return;
    }
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%.3f", value);
    size_t len = strlen(tmp);
    while (len > 0 && tmp[len - 1] == '0') len--;
    if (len > 0 && tmp[len - 1] == '.') len--;
    tmp[len] = '\0';
    buf_puts(out, tmp);
}

static size_t text_line_count(const char *text) {
    if (!text || !*text) return 0;
    size_t count = 1;
    for (const char *p = text; *p; p++) {
        if (*p == '\n' && p[1] != '\0') count++;
    }
    return count;
}

static int binding(Doc *doc, State *state, const char *source, Buf *out) {
    if (!source) return 0;
    if (strcmp(source, "версія") == 0) {
        buf_puts(out, doc->version);
    } else if (strcmp(source, "стан") == 0) {
        buf_puts(out, buf_cstr(&state->message));
    } else if (strcmp(source, "стантекст") == 0) {
        buf_puts(out, state->mode);
    } else if (strcmp(source, "режим") == 0) {
        if (strcmp(state->view, "вивід") == 0) {
            buf_puts(out, "ВИВІД");
        } else if (strcmp(state->view, "довідка") == 0) {
            buf_puts(out, "ДОВІДКА");
        } else {
            buf_puts(out, "СТУДІЯ");
        }
    } else if (strcmp(source, "вивід") == 0) {
        if (state->has_error) {
            buf_printf(out, "ПОМИЛКА [рядок %d]\n%s", state->error.line,
                       state->error.msg);
        } else if (str_is_blank(buf_cstr(&state->output))) {
            buf_puts(out, "(вивід порожній)");
        } else {
            buf_puts(out, buf_cstr(&state->output));
        }
    } else if (strcmp(source, "помилка") == 0) {
        if (state->has_error) {
            buf_printf(out, "рядок %d: %s", state->error.line,
                       state->error.msg);
        }
    } else if (strcmp(source, "темпо") == 0) {
        buf_puts(out, "темпо ");
        format_number3(out, doc->tempo);
    } else if (strcmp(source, "події") == 0) {
        buf_printf(out, "подій %zu",
                   state->has_score ? state->score.event_len : (size_t)0);
    } else if (strcmp(source, "час") == 0) {
        buf_printf(out, "%lld мс",
                   state->has_score ? state->score.total_ms : (long long)0);
    } else if (strcmp(source, "кількістьдоріжок") == 0) {
        buf_printf(out, "%zu",
                   state->has_score ? state->score.track_len : (size_t)0);
    } else if (strcmp(source, "файл") == 0) {
        buf_puts(out, "партитура.chm");
    } else if (strcmp(source, "приклад") == 0) {
        if (state->example > 0) {
            int idx = state->example - 1;
            buf_printf(out, "%d · %s", state->example,
                       (idx >= 0 && idx < EXAMPLE_COUNT) ? EXAMPLES[idx].name
                                                         : "приклад");
        } else {
            buf_puts(out, "нова партитура");
        }
    } else if (strcmp(source, "курсор") == 0) {
        buf_printf(out, "рядків %zu", text_line_count(buf_cstr(&state->source)));
    } else if (strcmp(source, "шпаргалка") == 0) {
        buf_puts(out, SHORT_HELP);
    } else if (strcmp(source, "довідка") == 0) {
        buf_puts(out, GUIDE_TEXT);
    } else if (strcmp(source, "приклади") == 0) {
        buf_puts(out, "1 мелодія · 2 дві доріжки · 3 акорди · 4 паузи");
    } else if (strcmp(source, "адреса") == 0) {
        buf_puts(out, "chime://термінал/партитура.chm");
    } else if (strcmp(source, "команда") == 0) {
        /* intentionally empty */
    } else {
        return 0;
    }
    return 1;
}

static void widget_text(Doc *doc, State *state, Widget *widget, Buf *out) {
    buf_clear(out);
    if (widget->text) {
        buf_puts(out, widget->text);
    } else if (widget->source) {
        binding(doc, state, widget->source, out);
    }
}

/* ------------------------------------------------------------------------- */
/* Terminal UI: line splitting and word wrap                                 */
/* ------------------------------------------------------------------------- */

typedef struct {
    char **items;
    size_t len;
    size_t cap;
} Lines;

static void lines_init(Lines *lines) {
    lines->items = NULL;
    lines->len = 0;
    lines->cap = 0;
}

static void lines_push_n(Lines *lines, const char *text, size_t n) {
    if (lines->len == lines->cap) {
        size_t next = lines->cap ? lines->cap * 2 : 16;
        lines->items = xrealloc(lines->items, next * sizeof(char *));
        lines->cap = next;
    }
    char *copy = xmalloc(n + 1);
    memcpy(copy, text, n);
    copy[n] = '\0';
    lines->items[lines->len++] = copy;
}

static void lines_push(Lines *lines, const char *text) {
    lines_push_n(lines, text, strlen(text));
}

static void lines_free(Lines *lines) {
    for (size_t i = 0; i < lines->len; i++) free(lines->items[i]);
    free(lines->items);
    lines->items = NULL;
    lines->len = 0;
    lines->cap = 0;
}

static void split_lines(const char *text, Lines *out) {
    lines_init(out);
    if (!text || !*text) return;
    const char *start = text;
    const char *p = text;
    for (;;) {
        if (*p == '\n' || *p == '\0') {
            size_t len = (size_t)(p - start);
            if (len > 0 && start[len - 1] == '\r') len--;
            lines_push_n(out, start, len);
            if (*p == '\0') break;
            start = p + 1;
        }
        p++;
    }
    if (text[strlen(text) - 1] == '\n' && out->len > 0) {
        free(out->items[out->len - 1]);
        out->len--;
    }
}

static void wrap_line_into(Lines *out, const char *text, size_t width) {
    lines_init(out);
    if (width == 0) return;
    Buf current;
    buf_init(&current);
    size_t n = strlen(text);
    size_t i = 0;
    while (i < n) {
        while (i < n) {
            uint32_t cp = 0;
            int step = u8_decode(text + i, n - i, &cp);
            if (!cp_is_space(cp)) break;
            i += (size_t)step;
        }
        if (i >= n) break;
        size_t word_start = i;
        while (i < n) {
            uint32_t cp = 0;
            int step = u8_decode(text + i, n - i, &cp);
            if (cp_is_space(cp)) break;
            i += (size_t)step;
        }
        size_t word_chars = u8_count_n(text + word_start, i - word_start);
        size_t current_chars = current.len ? u8_count(buf_cstr(&current)) : 0;
        if (current.len == 0) {
            if (word_chars <= width) {
                buf_append_n(&current, text + word_start, i - word_start);
            } else {
                size_t consumed = 0;
                size_t chars = 0;
                size_t pos = word_start;
                while (pos < i) {
                    uint32_t cp = 0;
                    int step = u8_decode(text + pos, i - pos, &cp);
                    if (chars == width) {
                        lines_push_n(out, text + word_start + consumed,
                                     pos - (word_start + consumed));
                        consumed = pos - word_start;
                        chars = 0;
                    }
                    pos += (size_t)step;
                    chars++;
                }
                if (consumed < i - word_start) {
                    buf_append_n(&current, text + word_start + consumed,
                                 i - (word_start + consumed));
                }
            }
        } else if (current_chars + 1 + word_chars <= width) {
            buf_putc(&current, ' ');
            buf_append_n(&current, text + word_start, i - word_start);
        } else {
            lines_push(out, buf_cstr(&current));
            buf_clear(&current);
            buf_append_n(&current, text + word_start, i - word_start);
        }
    }
    if (current.len > 0) lines_push(out, buf_cstr(&current));
    buf_free(&current);
}

static void text_lines(const char *raw, size_t width, Lines *out) {
    lines_init(out);
    Lines source;
    split_lines(raw ? raw : "", &source);
    for (size_t i = 0; i < source.len; i++) {
        const char *line = source.items[i];
        if (line[0] == '\0') {
            lines_push(out, "");
            continue;
        }
        size_t n = strlen(line);
        size_t indent_bytes = 0;
        size_t indent_chars = 0;
        while (indent_bytes < n && (line[indent_bytes] == ' ' || line[indent_bytes] == '\t')) {
            indent_bytes++;
            indent_chars++;
        }
        const char *rest = line + indent_bytes;
        size_t body_width = width > indent_chars ? width - indent_chars : 0;
        if (body_width < 1) body_width = 1;
        Lines wrapped;
        wrap_line_into(&wrapped, rest, body_width);
        for (size_t k = 0; k < wrapped.len; k++) {
            Buf joined;
            buf_init(&joined);
            buf_append_n(&joined, line, indent_bytes);
            buf_puts(&joined, wrapped.items[k]);
            lines_push(out, buf_cstr(&joined));
            buf_free(&joined);
        }
        lines_free(&wrapped);
    }
    lines_free(&source);
    if (out->len == 0) lines_push(out, "");
}

/* ------------------------------------------------------------------------- */
/* Terminal UI: layout                                                       */
/* ------------------------------------------------------------------------- */

static int node_has_size(Node *node) {
    return node->is_region ? node->region->has_size : node->widget->has_size;
}

static Size node_size_w(Node *node) {
    return node->is_region ? node->region->size_w : node->widget->size_w;
}

static Size node_size_h(Node *node) {
    return node->is_region ? node->region->size_h : node->widget->size_h;
}

static double node_grow(Node *node) {
    return node->is_region ? node->region->grow : node->widget->grow;
}

static const char *node_view(Node *node) {
    return node->is_region ? node->region->view : node->widget->view;
}

static const char *node_cond(Node *node) {
    return node->is_region ? node->region->cond : node->widget->cond;
}

static int node_has_cell(Node *node) {
    return node->is_region && node->region->has_cell;
}

static int resolve_size(Size size, int available) {
    if (size.kind == SIZE_CELLS) {
        return (int)size.value;
    }
    double base = available > 0 ? (double)available : 0.0;
    return (int)round(base * size.value / 100.0);
}

static int node_visible(Node *node, State *state, int width) {
    const char *view = node_view(node);
    if (view && strcmp(view, state->view) != 0) return 0;
    const char *cond = node_cond(node);
    if (!cond) return 1;
    if (strcmp(cond, "помилка") == 0) return state->has_error;
    if (strcmp(cond, "гаразд") == 0) return strcmp(state->mode, "гаразд") == 0;
    if (strcmp(cond, "змінено") == 0) return state->dirty;
    if (strcmp(cond, "єпартитура") == 0) return state->has_score;
    if (strcmp(cond, "порожньо") == 0)
        return str_is_blank(buf_cstr(&state->source));
    if (strcmp(cond, "широко") == 0) return width >= 90;
    if (strcmp(cond, "достатньо") == 0) return width >= 60;
    if (strcmp(cond, "вузько") == 0) return width < 60;
    if (strcmp(cond, "ніколи") == 0) return 0;
    return 0;
}

static int intrinsic_width(Doc *doc, State *state, Node *node) {
    if (node->is_region) {
        Region *region = node->region;
        if (region->flow == FLOW_ROW) {
            int gaps = 0;
            if (region->len > 1) gaps = region->gap * (int)(region->len - 1);
            int sum = 0;
            for (size_t i = 0; i < region->len; i++) {
                sum += intrinsic_width(doc, state, region->children[i]);
            }
            return sum + gaps + region->pad_x * 2;
        }
        int max = 0;
        for (size_t i = 0; i < region->len; i++) {
            int value = intrinsic_width(doc, state, region->children[i]);
            if (value > max) max = value;
        }
        return max;
    }
    Widget *widget = node->widget;
    Buf text;
    buf_init(&text);
    widget_text(doc, state, widget, &text);
    Lines lines;
    split_lines(buf_cstr(&text), &lines);
    int width = 0;
    for (size_t i = 0; i < lines.len; i++) {
        int value = (int)u8_count(lines.items[i]);
        if (value > width) width = value;
    }
    lines_free(&lines);
    buf_free(&text);
    if (strcmp(widget->kind, "кнопка") == 0) return width + 4;
    if (strcmp(widget->kind, "етикетка") == 0) return width + 2;
    if (strcmp(widget->kind, "лампа") == 0) return 1;
    if (strcmp(widget->kind, "проміжок") == 0 ||
        strcmp(widget->kind, "поле") == 0 ||
        strcmp(widget->kind, "команда") == 0)
        return 0;
    if (strcmp(widget->kind, "лінія") == 0) return 1;
    return width;
}

static void render_region(Doc *doc, State *state, Region *region, Rect rect,
                          int viewport_width, Grid *grid);
static void render_widget(Doc *doc, State *state, Widget *widget, Rect rect,
                          Grid *grid);

typedef struct {
    int is_grow;
    int fixed;
    double weight;
} MainSpec;

static void render_region(Doc *doc, State *state, Region *region, Rect rect,
                          int viewport_width, Grid *grid) {
    if (rect_empty(rect)) return;
    Rgb fill_color;
    int has_fill = resolve_color(doc, region->fill, &fill_color);
    if (has_fill) grid_fill(grid, rect, style_on(fill_color));

    Rgb border_color = {58, 43, 78};
    resolve_color(doc, region->color, &border_color);
    Rgb accent = {217, 164, 65};
    resolve_color(doc, "золото", &accent);

    Rect content = rect;
    if (region->border) {
        Style box_style = style_default();
        box_style.has_fg = 1;
        box_style.fg = border_color;
        box_style.has_bg = has_fill;
        box_style.bg = fill_color;
        grid_draw_box(grid, rect, region->title, box_style, accent);
        content = rect_inset(rect, 1, 1);
    }
    content = rect_inset(content, region->pad_x, region->pad_y);
    if (rect_empty(content)) return;

    Node **children = xmalloc((region->len ? region->len : 1) * sizeof(Node *));
    size_t child_count = 0;
    for (size_t i = 0; i < region->len; i++) {
        if (node_visible(region->children[i], state, viewport_width)) {
            children[child_count++] = region->children[i];
        }
    }
    if (child_count == 0) {
        free(children);
        return;
    }

    for (size_t i = 0; i < child_count; i++) {
        Node *child = children[i];
        if (!node_has_cell(child)) continue;
        Region *cell_region = child->region;
        int cx = resolve_size(cell_region->cell_x, content.w);
        int cy = resolve_size(cell_region->cell_y, content.h);
        if (cx < 1) cx = 1;
        if (cy < 1) cy = 1;
        Rect cell_rect = rect_new(content.x + cx - 1, content.y + cy - 1,
                                  resolve_size(cell_region->cell_w, content.w),
                                  resolve_size(cell_region->cell_h, content.h));
        if (child->is_region) {
            render_region(doc, state, child->region, cell_rect, viewport_width,
                          grid);
        } else {
            render_widget(doc, state, child->widget, cell_rect, grid);
        }
    }

    Node **flow = xmalloc(child_count * sizeof(Node *));
    size_t flow_count = 0;
    for (size_t i = 0; i < child_count; i++) {
        if (!node_has_cell(children[i])) flow[flow_count++] = children[i];
    }
    if (flow_count == 0) {
        free(flow);
        free(children);
        return;
    }

    int column = region->flow == FLOW_COLUMN;
    int main_len = column ? content.h : content.w;
    int gap = region->gap;
    int count = (int)flow_count;
    int total_gap = count > 1 ? gap * (count - 1) : 0;
    int fixed = total_gap;
    double grow_total = 0.0;

    MainSpec *mains = xmalloc(flow_count * sizeof(MainSpec));
    for (size_t i = 0; i < flow_count; i++) {
        Node *child = flow[i];
        MainSpec spec;
        memset(&spec, 0, sizeof(spec));
        if (node_has_size(child)) {
            Size size = column ? node_size_h(child) : node_size_w(child);
            int value = 0;
            if (size.kind == SIZE_CELLS) {
                value = (int)size.value;
            } else {
                value = (int)round((double)(main_len > 0 ? main_len : 0) *
                                   size.value / 100.0);
            }
            fixed += value;
            spec.fixed = value;
        } else {
            double grow = node_grow(child);
            if (grow > 0.0) {
                grow_total += grow;
                spec.is_grow = 1;
                spec.weight = grow;
            } else if (column) {
                fixed += 1;
                spec.fixed = 1;
            } else {
                int width = intrinsic_width(doc, state, child);
                if (width < 1) width = 1;
                fixed += width;
                spec.fixed = width;
            }
        }
        mains[i] = spec;
    }

    int available = main_len - fixed;
    if (available < 0) available = 0;
    int *grow_sizes = xmalloc(flow_count * sizeof(int));
    memset(grow_sizes, 0, flow_count * sizeof(int));
    if (grow_total > 0.0) {
        int used = 0;
        size_t last = 0;
        for (size_t i = 0; i < flow_count; i++) {
            if (mains[i].is_grow) {
                int size = (int)floor((double)available * mains[i].weight /
                                      grow_total);
                grow_sizes[i] = size;
                used += size;
                last = i;
            }
        }
        if (available > used) grow_sizes[last] += available - used;
    }

    int cursor = column ? content.y : content.x;
    for (size_t i = 0; i < flow_count; i++) {
        Node *child = flow[i];
        int main_size = mains[i].is_grow ? grow_sizes[i] : mains[i].fixed;
        int cross_size;
        if (column) {
            cross_size = node_has_size(child)
                             ? resolve_size(node_size_w(child), content.w)
                             : content.w;
        } else {
            cross_size = node_has_size(child)
                             ? resolve_size(node_size_h(child), content.h)
                             : content.h;
        }
        Rect child_rect = column
                              ? rect_new(content.x, cursor, cross_size,
                                         main_size)
                              : rect_new(cursor, content.y, main_size,
                                         cross_size);
        if (!rect_empty(child_rect)) {
            if (child->is_region) {
                render_region(doc, state, child->region, child_rect,
                              viewport_width, grid);
            } else {
                render_widget(doc, state, child->widget, child_rect, grid);
            }
        }
        cursor += main_size + gap;
    }

    free(grow_sizes);
    free(mains);
    free(flow);
    free(children);
}

static void render_frame(Doc *doc, State *state, int width, int height,
                         Grid *grid) {
    grid_init(grid, width, height);
    if (doc->root) {
        render_region(doc, state, doc->root,
                      rect_new(0, 0, width, height), width, grid);
    }
}

/* ------------------------------------------------------------------------- */
/* Terminal UI: widgets                                                      */
/* ------------------------------------------------------------------------- */

static void pad_left_cp(Buf *out, const char *text, int width) {
    int count = (int)u8_count(text);
    for (int i = count; i < width; i++) buf_putc(out, ' ');
    buf_puts(out, text);
}

static void pad_right_cp(Buf *out, const char *text, int width) {
    buf_puts(out, text);
    int count = (int)u8_count(text);
    for (int i = count; i < width; i++) buf_putc(out, ' ');
}

static void draw_text_block(Doc *doc, State *state, Widget *widget, Rect rect,
                            Grid *grid, Style style) {
    if (rect_empty(rect)) return;
    Buf raw;
    buf_init(&raw);
    widget_text(doc, state, widget, &raw);
    Lines lines;
    text_lines(buf_cstr(&raw), rect.w > 0 ? (size_t)rect.w : 0, &lines);
    size_t start = widget->scroll < lines.len ? widget->scroll : lines.len;
    for (size_t offset = 0; offset < lines.len - start &&
                           offset < (size_t)(rect.h > 0 ? rect.h : 0);
         offset++) {
        grid_text_in(grid, rect, rect.x, rect.y + (int)offset,
                     lines.items[start + offset], style);
    }
    lines_free(&lines);
    buf_free(&raw);
}

static void draw_label(Doc *doc, State *state, Widget *widget, Rect rect,
                       Grid *grid, Style style) {
    if (rect_empty(rect)) return;
    Buf raw;
    buf_init(&raw);
    widget_text(doc, state, widget, &raw);
    Lines lines;
    split_lines(buf_cstr(&raw), &lines);
    for (size_t offset = 0; offset < lines.len &&
                           offset < (size_t)(rect.h > 0 ? rect.h : 0);
         offset++) {
        int length = (int)u8_count(lines.items[offset]);
        int x = rect.x;
        if (widget->align == ALIGN_CENTER) {
            x = rect.x + (rect.w - length > 0 ? (rect.w - length) / 2 : 0);
        } else if (widget->align == ALIGN_END) {
            x = rect.x + (rect.w - length > 0 ? rect.w - length : 0);
        }
        grid_text_in(grid, rect, x, rect.y + (int)offset, lines.items[offset],
                     style);
    }
    lines_free(&lines);
    buf_free(&raw);
}

static void draw_editor(Doc *doc, State *state, Rect rect, Grid *grid) {
    if (rect_empty(rect)) return;
    Lines source_lines;
    split_lines(buf_cstr(&state->source), &source_lines);
    int rows = rect.h;
    int error_line = state->has_error ? state->error.line : 0;
    int start = 0;
    if (error_line > rows) {
        start = error_line - (rows / 2 + 1);
        if (start < 0) start = 0;
    }
    Rgb dim = color_or(doc, "тьмяний", (Rgb){111, 96, 121});
    Rgb red = color_or(doc, "помилка", (Rgb){255, 127, 110});
    Rgb body = ink_color(doc);

    if (source_lines.len == 0) {
        grid_text_in(grid, rect, rect.x, rect.y,
                     "(партитура порожня · «редагувати» або «приклад 1»)",
                     style_fg(dim));
        lines_free(&source_lines);
        return;
    }

    for (int row = 0; row < rows; row++) {
        int line_number = start + row + 1;
        if ((size_t)line_number > source_lines.len) break;
        int is_error = error_line == line_number;
        const char *marker = is_error ? "▶" : " ";
        Buf gutter;
        buf_init(&gutter);
        buf_printf(&gutter, "%s%3d │ ", marker, line_number);
        grid_text_in(grid, rect, rect.x, rect.y + row, buf_cstr(&gutter),
                     style_fg(is_error ? red : dim));
        int code_x = rect.x + (int)u8_count(buf_cstr(&gutter));
        buf_free(&gutter);
        const char *code = source_lines.items[line_number - 1];
        const char *trimmed = code;
        while (*trimmed) {
            uint32_t cp = 0;
            int step = u8_decode(trimmed, strlen(trimmed), &cp);
            if (!cp_is_space(cp)) break;
            trimmed += step;
        }
        Style code_style;
        if (is_error) {
            code_style = style_fg(red);
        } else if (trimmed[0] == '/' && trimmed[1] == '/') {
            code_style = style_fg(dim);
        } else {
            code_style = style_fg(body);
        }
        grid_text_in(grid, rect, code_x, rect.y + row, code, code_style);
    }
    lines_free(&source_lines);
}

static void draw_output(Doc *doc, State *state, Rect rect, Grid *grid) {
    if (rect_empty(rect)) return;
    Buf raw;
    buf_init(&raw);
    if (state->has_error) {
        buf_printf(&raw, "ПОМИЛКА [рядок %d]\n%s", state->error.line,
                   state->error.msg);
    } else if (str_is_blank(buf_cstr(&state->output))) {
        buf_puts(&raw, "(вивід порожній)");
    } else {
        buf_puts(&raw, buf_cstr(&state->output));
    }
    Lines lines;
    split_lines(buf_cstr(&raw), &lines);
    int rows = rect.h;
    size_t start = lines.len > (size_t)rows ? lines.len - (size_t)rows : 0;
    Rgb color = state->has_error ? color_or(doc, "помилка", (Rgb){255, 127, 110})
                                 : ink_color(doc);
    for (size_t offset = 0;
         offset < lines.len - start && offset < (size_t)(rows > 0 ? rows : 0);
         offset++) {
        grid_text_in(grid, rect, rect.x, rect.y + (int)offset,
                     lines.items[start + offset], style_fg(color));
    }
    lines_free(&lines);
    buf_free(&raw);
}

static void draw_tracks(Doc *doc, State *state, Rect rect, Grid *grid) {
    if (rect_empty(rect)) return;
    Rgb dim = color_or(doc, "тьмяний", (Rgb){111, 96, 121});
    if (state->has_score && state->score.track_len > 0) {
        int name_width = rect.w - 11;
        if (name_width < 4) name_width = 4;
        if (name_width > 16) name_width = 16;
        for (size_t index = 0;
             index < state->score.track_len && index < (size_t)rect.h;
             index++) {
            TrackInfo *track = &state->score.tracks[index];
            char *name = fit_chars(track->name, (size_t)name_width);
            Buf line;
            buf_init(&line);
            buf_puts(&line, "● ");
            pad_right_cp(&line, name, name_width);
            buf_putc(&line, ' ');
            char number[64];
            snprintf(number, sizeof(number), "%zu", track->note_count);
            pad_left_cp(&line, number, 2);
            buf_puts(&line, "н·");
            snprintf(number, sizeof(number), "%d", track->velocity);
            pad_left_cp(&line, number, 3);
            Rgb color = (index % 2 == 0)
                            ? color_or(doc, "золото", (Rgb){217, 164, 65})
                            : color_or(doc, "фіолет", (Rgb){169, 123, 214});
            grid_text_in(grid, rect, rect.x, rect.y + (int)index,
                         buf_cstr(&line), style_fg(color));
            buf_free(&line);
            free(name);
        }
    } else {
        grid_text_in(grid, rect, rect.x, rect.y,
                     "(немає доріжок · «грати»)", style_fg(dim));
    }
}

static void draw_table(Doc *doc, State *state, Rect rect, Grid *grid) {
    if (rect_empty(rect)) return;
    Rgb dim = color_or(doc, "тьмяний", (Rgb){111, 96, 121});
    Rgb gold = color_or(doc, "золото", (Rgb){217, 164, 65});
    Rgb body = ink_color(doc);
    int rows = rect.h;
    if (rows == 0) return;
    if (rows == 1) {
        grid_text_in(grid, rect, rect.x, rect.y, "події…", style_fg(dim));
        return;
    }
    if (state->has_score && state->score.event_len > 0) {
        int name_width = rect.w - 14;
        if (name_width < 4) name_width = 4;
        if (name_width > 10) name_width = 10;
        Buf header;
        buf_init(&header);
        pad_left_cp(&header, "#", 2);
        buf_putc(&header, ' ');
        char *title = fit_chars("ДОРІЖКА", (size_t)name_width);
        pad_right_cp(&header, title, name_width);
        free(title);
        buf_putc(&header, ' ');
        pad_left_cp(&header, "ПОЧ", 5);
        buf_putc(&header, ' ');
        pad_right_cp(&header, "НОТА", 4);
        grid_text_in(grid, rect, rect.x, rect.y, buf_cstr(&header),
                     style_fg(gold));
        buf_free(&header);

        size_t data_rows = (size_t)(rows - 1);
        size_t total = state->score.event_len;
        size_t shown;
        if (total > data_rows && data_rows > 0) {
            shown = data_rows - 1;
        } else {
            shown = total < data_rows ? total : data_rows;
        }
        for (size_t index = 0; index < shown; index++) {
            Event *event = &state->score.events[index];
            Buf line;
            buf_init(&line);
            char number[64];
            snprintf(number, sizeof(number), "%zu", index + 1);
            pad_left_cp(&line, number, 2);
            buf_putc(&line, ' ');
            char *track = fit_chars(event->track, (size_t)name_width);
            pad_right_cp(&line, track, name_width);
            free(track);
            buf_putc(&line, ' ');
            snprintf(number, sizeof(number), "%lld", event->start_ms);
            pad_left_cp(&line, number, 5);
            buf_putc(&line, ' ');
            pad_right_cp(&line, event->note, 4);
            grid_text_in(grid, rect, rect.x, rect.y + 1 + (int)index,
                         buf_cstr(&line), style_fg(body));
            buf_free(&line);
        }
        if (shown < total) {
            Buf more;
            buf_init(&more);
            buf_printf(&more, "… ще %zu", total - shown);
            grid_text_in(grid, rect, rect.x, rect.y + rows - 1,
                         buf_cstr(&more), style_fg(dim));
            buf_free(&more);
        }
    } else {
        grid_text_in(grid, rect, rect.x, rect.y, "(таблиця порожня · «грати»)",
                     style_fg(dim));
    }
}

static void draw_lamp(Doc *doc, State *state, Rect rect, Grid *grid) {
    if (rect_empty(rect)) return;
    Rgb color;
    if (strcmp(state->mode, "гаразд") == 0) {
        color = color_or(doc, "гаразд", (Rgb){127, 214, 164});
    } else if (strcmp(state->mode, "помилка") == 0) {
        color = color_or(doc, "помилка", (Rgb){255, 127, 110});
    } else if (strcmp(state->mode, "редагування") == 0) {
        color = color_or(doc, "золото", (Rgb){217, 164, 65});
    } else {
        color = color_or(doc, "тьмяний", (Rgb){111, 96, 121});
    }
    grid_text_in(grid, rect, rect.x, rect.y, "●", style_bold(style_fg(color)));
}

static void render_widget(Doc *doc, State *state, Widget *widget, Rect rect,
                          Grid *grid) {
    if (rect_empty(rect)) return;
    Rgb fill_color;
    int has_fill = resolve_color(doc, widget->fill, &fill_color);
    if (has_fill) grid_fill(grid, rect, style_on(fill_color));

    Rgb border_color = {58, 43, 78};
    resolve_color(doc, widget->color, &border_color);
    Rgb accent = {217, 164, 65};
    resolve_color(doc, "золото", &accent);

    Rect content = rect;
    if (widget->border) {
        Style box_style = style_default();
        box_style.has_fg = 1;
        box_style.fg = border_color;
        box_style.has_bg = has_fill;
        box_style.bg = fill_color;
        grid_draw_box(grid, rect, widget->title, box_style, accent);
        content = rect_inset(rect, 1, 1);
    }
    if (rect_empty(content)) return;

    Rgb base_color = ink_color(doc);
    resolve_color(doc, widget->color, &base_color);
    Style base;
    memset(&base, 0, sizeof(base));
    base.has_fg = 1;
    base.fg = base_color;
    base.has_bg = has_fill;
    base.bg = fill_color;
    base.bold = widget->bold;
    base.invert = widget->invert;

    if (strcmp(widget->kind, "редактор") == 0) {
        draw_editor(doc, state, content, grid);
    } else if (strcmp(widget->kind, "вивід") == 0 ||
               strcmp(widget->kind, "лог") == 0) {
        draw_output(doc, state, content, grid);
    } else if (strcmp(widget->kind, "таблиця") == 0) {
        draw_table(doc, state, content, grid);
    } else if (strcmp(widget->kind, "список") == 0) {
        draw_tracks(doc, state, content, grid);
    } else if (strcmp(widget->kind, "довідка") == 0 ||
               strcmp(widget->kind, "текстоблок") == 0) {
        draw_text_block(doc, state, widget, content, grid, base);
    } else if (strcmp(widget->kind, "лампа") == 0) {
        draw_lamp(doc, state, content, grid);
    } else if (strcmp(widget->kind, "проміжок") == 0) {
        /* spacer */
    } else if (strcmp(widget->kind, "лінія") == 0) {
        Rgb color = color_or(doc, "рамкасофт", (Rgb){36, 26, 49});
        grid_hline(grid, content, style_fg(color));
    } else if (strcmp(widget->kind, "поле") == 0 ||
               strcmp(widget->kind, "команда") == 0) {
        if (widget->source && strcmp(widget->source, "команда") == 0) {
            grid->has_prompt = 1;
            grid->prompt_row = content.y;
            grid->prompt_col = content.x;
        }
    } else if (strcmp(widget->kind, "кнопка") == 0) {
        Buf label;
        buf_init(&label);
        widget_text(doc, state, widget, &label);
        Buf text;
        buf_init(&text);
        buf_printf(&text, "[ %s ]", buf_cstr(&label));
        Rgb gold = color_or(doc, "золотосвітле", (Rgb){242, 202, 120});
        Rgb panel = color_or(doc, "вибір", (Rgb){42, 29, 58});
        Style style;
        memset(&style, 0, sizeof(style));
        style.has_fg = 1;
        style.fg = gold;
        style.has_bg = 1;
        style.bg = panel;
        style.bold = 1;
        int length = (int)u8_count(buf_cstr(&text));
        int x = content.x;
        if (widget->align == ALIGN_CENTER) {
            x = content.x + (content.w - length > 0 ? (content.w - length) / 2 : 0);
        } else if (widget->align == ALIGN_END) {
            x = content.x + (content.w - length > 0 ? content.w - length : 0);
        }
        grid_text_in(grid, content, x, content.y, buf_cstr(&text), style);
        buf_free(&text);
        buf_free(&label);
    } else if (strcmp(widget->kind, "вкладка") == 0) {
        const char *label = widget->text ? widget->text : "";
        int active = widget->action && strcmp(widget->action, state->view) == 0;
        Style style;
        if (active) {
            memset(&style, 0, sizeof(style));
            style.has_fg = 1;
            style.fg = color_or(doc, "золотосвітле", (Rgb){242, 202, 120});
            style.has_bg = 1;
            style.bg = color_or(doc, "вибір", (Rgb){42, 29, 58});
            style.bold = 1;
        } else {
            style = style_fg(color_or(doc, "приглушений", (Rgb){157, 141, 171}));
        }
        grid_text_in(grid, content, content.x, content.y, label, style);
    } else if (strcmp(widget->kind, "етикетка") == 0) {
        Buf raw;
        buf_init(&raw);
        widget_text(doc, state, widget, &raw);
        Buf text;
        buf_init(&text);
        buf_printf(&text, " %s ", buf_cstr(&raw));
        Rgb color = color_or(doc, "приглушений", (Rgb){157, 141, 171});
        resolve_color(doc, widget->color, &color);
        grid_text_in(grid, content, content.x, content.y, buf_cstr(&text),
                     style_fg(color));
        buf_free(&text);
        buf_free(&raw);
    } else {
        draw_label(doc, state, widget, content, grid, base);
    }
}

/* ------------------------------------------------------------------------- */
/* Terminal UI: commands and editing                                         */
/* ------------------------------------------------------------------------- */

static char *trim_dup(const char *text) {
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
        while (prev > start && (((unsigned char)text[prev] & 0xC0) == 0x80)) {
            prev--;
        }
        uint32_t cp = 0;
        int step = u8_decode(text + prev, end - prev, &cp);
        (void)step;
        if (!cp_is_space(cp)) break;
        end = prev;
    }
    char *out = xmalloc(end - start + 1);
    memcpy(out, text + start, end - start);
    out[end - start] = '\0';
    return out;
}

static int parse_usize_arg(const char *text, size_t *out) {
    if (!text || !*text) return 0;
    const char *p = text;
    if (*p == '+') p++;
    if (!*p) return 0;
    size_t value = 0;
    for (; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        size_t digit = (size_t)(*p - '0');
        if (value > (SIZE_MAX - digit) / 10) return 0;
        value = value * 10 + digit;
    }
    *out = value;
    return 1;
}

static void edit_source(State *state, FILE *input, int echo) {
    if (echo) {
        fputs("\x1b[2J\x1b[H", stdout);
        fflush(stdout);
    }
    printf("\n");
    printf("РЕДАГУВАННЯ ПАРТИТУРИ · завершіть рядком :кінець\n");
    Lines lines;
    lines_init(&lines);
    char *line = NULL;
    size_t cap = 0;
    for (;;) {
        printf("%3zu │ ", lines.len + 1);
        fflush(stdout);
        ssize_t read = getline(&line, &cap, input);
        if (read < 0) break;
        while (read > 0 && (line[read - 1] == '\n' || line[read - 1] == '\r')) {
            line[--read] = '\0';
        }
        if (!echo) printf("%s\n", line);
        char *trimmed = trim_dup(line);
        char *low = lower_dup(trimmed);
        int finish = strcmp(low, ":кінець") == 0 || strcmp(low, ":end") == 0;
        free(low);
        free(trimmed);
        if (finish) break;
        lines_push(&lines, line);
    }
    free(line);

    Buf joined;
    buf_init(&joined);
    for (size_t i = 0; i < lines.len; i++) {
        if (i > 0) buf_putc(&joined, '\n');
        buf_puts(&joined, lines.items[i]);
    }
    if (lines.len > 0) buf_putc(&joined, '\n');
    buf_clear(&state->source);
    buf_puts(&state->source, buf_cstr(&joined));
    buf_free(&joined);
    size_t count = lines.len;
    lines_free(&lines);

    buf_clear(&state->output);
    if (state->has_score) score_free(&state->score);
    state->has_score = 0;
    state->has_error = 0;
    err_clear(&state->error);
    state->example = 0;
    state->dirty = 1;
    state_set_view(state, "студія");
    state_set_mode(state, "очікування");
    state_set_message(state,
                      "партитуру оновлено · %zu рядків · натисніть «грати»",
                      count);
}

static int handle_command(State *state, const char *command, FILE *input,
                          int echo) {
    char *copy = xstrdup(command);
    char *save = NULL;
    char *head = strtok_r(copy, " \t\r\n\v\f", &save);
    if (!head) {
        free(copy);
        return 1;
    }
    char *low = lower_dup(head);
    int keep_running = 1;
    if (strcmp(low, "вийти") == 0 || strcmp(low, "вихід") == 0) {
        keep_running = 0;
    } else if (strcmp(low, "грати") == 0) {
        state_set_view(state, "студія");
        state_run(state);
    } else if (strcmp(low, "приклад") == 0) {
        char *argument = strtok_r(NULL, " \t\r\n\v\f", &save);
        size_t number = 0;
        if (argument && parse_usize_arg(argument, &number)) {
            if (number >= 1 && number <= (size_t)EXAMPLE_COUNT) {
                state_load_example(state, (int)number - 1);
            } else {
                state_set_mode(state, "очікування");
                state_set_message(state, "немає прикладу %zu · доступні 1-%d",
                                  number, EXAMPLE_COUNT);
            }
        } else {
            state_set_mode(state, "очікування");
            state_set_message(state, "вкажіть номер: приклад 1-4");
        }
    } else if (strcmp(low, "очистити") == 0) {
        state_clear(state);
    } else if (strcmp(low, "довідка") == 0) {
        state_set_view(state, "довідка");
        state_set_mode(state, "очікування");
        state_set_message(
            state,
            "довідка · «студія» повертає редактор, «грати» виконує партитуру");
    } else if (strcmp(low, "студія") == 0) {
        state_set_view(state, "студія");
        state_set_mode(state, "очікування");
        state_set_message(state, "студія · редактор і вивід");
    } else if (strcmp(low, "вивід") == 0) {
        state_set_view(state, "вивід");
        state_set_mode(state, "очікування");
        state_set_message(state, "вивід · повний текст /api/run");
    } else if (strcmp(low, "редагувати") == 0) {
        edit_source(state, input, echo);
    } else {
        state_set_mode(state, "очікування");
        state_set_message(
            state,
            "невідома команда «%s» · довідка: грати, приклад N, очистити, довідка, редагувати, вийти",
            low);
    }
    free(low);
    free(copy);
    return keep_running;
}

/* ------------------------------------------------------------------------- */
/* Terminal geometry                                                         */
/* ------------------------------------------------------------------------- */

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

static void on_interrupt(int sig) {
    (void)sig;
    static const char reset[] = "\x1b[0m\x1b[?25h\n";
    ssize_t ignored = write(STDOUT_FILENO, reset, sizeof(reset) - 1);
    (void)ignored;
    _exit(130);
}

static void install_interrupt_guard(void) {
    signal(SIGINT, on_interrupt);
}

/* ------------------------------------------------------------------------- */
/* Terminal UI: entry point                                                  */
/* ------------------------------------------------------------------------- */

static int clamp_int(int value, int min, int max) {
    if (value < min) return min;
    if (value > max) return max;
    return value;
}

static int run_tui(int dump, int has_width, int width, int has_height,
                   int height, Err *ui_err) {
    Doc doc;
    if (ui_parse_doc(CHIME_UI, &doc, ui_err) != 0) {
        return -1;
    }
    State state;
    state_start(&state);

    if (dump) {
        int frame_width = clamp_int(has_width ? width : doc.cols, MIN_WIDTH,
                                    MAX_WIDTH);
        int frame_height = clamp_int(has_height ? height : doc.rows, MIN_HEIGHT,
                                     MAX_HEIGHT);
        Grid grid;
        render_frame(&doc, &state, frame_width, frame_height, &grid);
        Buf out;
        buf_init(&out);
        grid_plain(&grid, &out);
        fwrite(out.data, 1, out.len, stdout);
        fflush(stdout);
        buf_free(&out);
        grid_free(&grid);
        state_free(&state);
        arena_free(&doc.arena);
        free(doc.version);
        for (size_t i = 0; i < doc.palette_len; i++) free(doc.palette[i].name);
        free(doc.palette);
        return 0;
    }

    int base_cols = doc.cols;
    int base_rows = doc.rows;
    terminal_size(&base_cols, &base_rows);
    int frame_width = clamp_int(has_width ? width : base_cols, MIN_WIDTH, MAX_WIDTH);
    int frame_height =
        clamp_int(has_height ? height : base_rows, MIN_HEIGHT, MAX_HEIGHT);
    int stdout_tty = isatty(STDOUT_FILENO);
    if (stdout_tty) install_interrupt_guard();

    char *line = NULL;
    size_t line_cap = 0;
    for (;;) {
        Grid grid;
        render_frame(&doc, &state, frame_width, frame_height, &grid);
        if (stdout_tty) {
            fputs("\x1b[2J", stdout);
            grid_write_ansi(&grid, stdout);
            if (grid.has_prompt && grid.prompt_row < frame_height &&
                grid.prompt_col < frame_width) {
                printf("\x1b[%d;%dH", grid.prompt_row + 1, grid.prompt_col + 1);
            }
            fflush(stdout);
        } else {
            Buf out;
            buf_init(&out);
            grid_plain(&grid, &out);
            fwrite(out.data, 1, out.len, stdout);
            fputs("> ", stdout);
            fflush(stdout);
            buf_free(&out);
        }
        grid_free(&grid);

        ssize_t read = getline(&line, &line_cap, stdin);
        if (read < 0) {
            if (stdout_tty) {
                fputs("\x1b[0m\x1b[?25h\n", stdout);
            } else {
                fputs("\n", stdout);
            }
            fflush(stdout);
            free(line);
            state_free(&state);
            arena_free(&doc.arena);
            free(doc.version);
            for (size_t i = 0; i < doc.palette_len; i++) free(doc.palette[i].name);
            free(doc.palette);
            return 0;
        }
        char *command = trim_dup(line);
        if (!stdout_tty) printf("%s\n", command);
        if (command[0] == '\0') {
            free(command);
            continue;
        }
        int keep_running = handle_command(&state, command, stdin, stdout_tty);
        free(command);
        if (!keep_running) break;
    }
    free(line);
    if (stdout_tty) {
        fputs("\x1b[0m\x1b[?25h\n", stdout);
    } else {
        fputs("\n", stdout);
    }
    fflush(stdout);
    state_free(&state);
    arena_free(&doc.arena);
    free(doc.version);
    for (size_t i = 0; i < doc.palette_len; i++) free(doc.palette[i].name);
    free(doc.palette);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* HTTP API: hand-written HTTP/1.1 server                                    */
/* ------------------------------------------------------------------------- */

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
        if (memcmp(haystack + i, needle, needle_len) == 0) {
            return haystack + i;
        }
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
    if (!method) {
        error->status = "400 Bad Request";
        error->message = "missing method";
        free(head);
        buf_free(&buffer);
        return -1;
    }
    if (!path) {
        error->status = "400 Bad Request";
        error->message = "missing request path";
        free(head);
        buf_free(&buffer);
        return -1;
    }
    if (!version) {
        error->status = "400 Bad Request";
        error->message = "missing HTTP version";
        free(head);
        buf_free(&buffer);
        return -1;
    }
    if (strncmp(version, "HTTP/", 5) != 0) {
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
                    if (*p < '0' || *p > '9' || parsed > (ULLONG_MAX - 9) / 10) {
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
    if (lang_status) {
        buf_printf(&head, "X-Lang-Status: %s\r\n", lang_status);
    }
    buf_puts(&head, "\r\n");
    send_all(fd, buf_cstr(&head), head.len);
    if (body_len > 0) send_all(fd, body, body_len);
    buf_free(&head);
    shutdown(fd, SHUT_WR);
}

static const char ROOT_TEXT[] =
    "Chime — термінальний браузер (TUI).\n"
    "TUI browser: run ./chime ui\n"
    "\n"
    "Інтерфейс малюється в ANSI-терміналі з frontend.chmui;\n"
    "у каталозі немає вебсторінок, скриптів або стилів.\n"
    "\n"
    "Один кадр без ANSI: ./chime ui --dump\n"
    "API: POST /api/run, POST /api/score, GET /api/health, GET /api/ui\n";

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
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/ui") == 0) {
        http_respond(fd, "200 OK", "text/plain; charset=utf-8", NULL, CHIME_UI,
                     strlen(CHIME_UI));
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
            int ok = chime_compile(source, &score, &err);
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

/* ------------------------------------------------------------------------- */
/* CLI                                                                       */
/* ------------------------------------------------------------------------- */

static const char USAGE[] =
    "Chime — декларативна мова музичних послідовностей (.chm)\n"
    "\n"
    "ВИКОРИСТАННЯ:\n"
    "    chime                    Відкрити термінальний браузер (те саме, що `ui`)\n"
    "    chime ui [параметри]     Термінальний інтерфейс на весь екран\n"
    "        --dump               Надрукувати один кадр звичайним текстом (без ANSI)\n"
    "        --width N            Ширина кадру в стовпцях (20..400)\n"
    "        --height N           Висота кадру в рядках (8..200)\n"
    "    chime run <file.chm>     Скомпілювати й відтворити файл партитури\n"
    "    chime eval '<source>'    Скомпілювати й відтворити рядок джерела\n"
    "    chime serve [port]       Запустити API на 127.0.0.1 (типово 8126)\n"
    "    chime help               Показати цю довідку\n"
    "\n"
    "КОМАНДИ ТЕРМІНАЛА:\n"
    "    грати                    Виконати поточну партитуру\n"
    "    приклад N                Завантажити приклад 1-4\n"
    "    очистити                 Очистити партитуру\n"
    "    довідка                  Показати посібник мови\n"
    "    редагувати               Багаторядковий редактор до :кінець\n"
    "    вийти                    Закрити термінальний браузер\n"
    "\n"
    "СЕРЕДОВИЩЕ:\n"
    "    CHIME_PORT               Типовий порт для `serve`, якщо аргумент не задано\n"
    "\n"
    "ВИВІД:\n"
    "    доріжка | start_ms | duration_ms | нота   (сортування за часом, потім доріжкою)\n"
    "\n"
    "ПРИКЛАД:\n"
    "    chime eval 'темпо 120\n"
    "    доріжка мелодія { ноти C4 E4 G4 C5 тривалість 1/4 }\n"
    "    грати'\n"
    "\n"
    "Інтерфейс — це ANSI-термінал, а не HTML: у каталозі немає .html, .js, .css.\n";

static int cli_error(const char *message) {
    fprintf(stderr, "Помилка Chime: %s\n", message);
    fprintf(stderr, "Спробуйте `chime --help` для довідки.\n");
    return 1;
}

static int run_source(const char *source) {
    Score score;
    Err err;
    if (chime_compile(source, &score, &err) != 0) {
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
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        buf_append_n(&data, chunk, n);
    }
    if (ferror(file)) {
        Buf message;
        buf_init(&message);
        int code = errno;
        buf_printf(&message, "не вдалося прочитати `%s`: %s (os error %d)", path,
                   strerror(code), code);
        *error_message = message.data;
        buf_free(&data);
        fclose(file);
        return -1;
    }
    fclose(file);
    buf_cstr(&data);
    *out = data.data;
    return 0;
}

static int parse_u16_port(const char *text, int *out) {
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

static int ui_error_report(const Err *err) {
    fprintf(stderr, "Помилка Chime: Помилка CHIME UI [рядок %d]: %s\n", err->line,
            err->msg);
    fprintf(stderr, "Спробуйте `chime --help` для довідки.\n");
    return 1;
}

#ifndef CHIME_NO_MAIN
int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        Err err;
        err_clear(&err);
        if (run_tui(0, 0, 0, 0, 0, &err) != 0) return ui_error_report(&err);
        return 0;
    }

    const char *command = argv[1];
    if (strcmp(command, "ui") == 0) {
        int dump = 0;
        int has_width = 0;
        int has_height = 0;
        int width = 0;
        int height = 0;
        int index = 2;
        while (index < argc) {
            if (strcmp(argv[index], "--dump") == 0) {
                dump = 1;
                index++;
            } else if (strcmp(argv[index], "--width") == 0) {
                if (index + 1 >= argc) {
                    return cli_error("`--width` очікує число стовпців");
                }
                if (!parse_size_arg(argv[index + 1], &width) || width < MIN_WIDTH ||
                    width > MAX_WIDTH) {
                    return cli_error("`--width` має бути 20..400");
                }
                has_width = 1;
                index += 2;
            } else if (strcmp(argv[index], "--height") == 0) {
                if (index + 1 >= argc) {
                    return cli_error("`--height` очікує число рядків");
                }
                if (!parse_size_arg(argv[index + 1], &height) ||
                    height < MIN_HEIGHT || height > MAX_HEIGHT) {
                    return cli_error("`--height` має бути 8..200");
                }
                has_height = 1;
                index += 2;
            } else {
                char message[512];
                snprintf(message, sizeof(message),
                         "невідомий параметр `%s` (очікується --dump, --width, --height)",
                         argv[index]);
                return cli_error(message);
            }
        }
        Err err;
        err_clear(&err);
        if (run_tui(dump, has_width, width, has_height, height, &err) != 0) {
            return ui_error_report(&err);
        }
        return 0;
    }
    if (strcmp(command, "run") == 0) {
        if (argc != 3) {
            return cli_error("`run` очікує рівно один шлях до файлу");
        }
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
    if (strcmp(command, "eval") == 0) {
        if (argc != 3) {
            return cli_error(
                "`eval` очікує рівно один аргумент із джерелом у лапках");
        }
        return run_source(argv[2]);
    }
    if (strcmp(command, "serve") == 0) {
        const char *raw = NULL;
        if (argc >= 3) {
            raw = argv[2];
        } else {
            raw = getenv("CHIME_PORT");
        }
        int port = DEFAULT_PORT;
        if (raw) {
            if (!parse_u16_port(raw, &port)) {
                char message[512];
                snprintf(message, sizeof(message),
                         "неприпустимий порт `%s` (очікується 1-65535)", raw);
                return cli_error(message);
            }
        }
        fprintf(stderr,
                "Chime API listening on http://127.0.0.1:%d/ (TUI: ./chime ui)\n",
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
    if (strcmp(command, "-h") == 0 || strcmp(command, "--help") == 0 ||
        strcmp(command, "help") == 0) {
        fputs(USAGE, stdout);
        return 0;
    }
    char message[512];
    snprintf(message, sizeof(message),
             "невідома команда `%s` (очікується ui, run, eval, serve або help)",
             command);
    return cli_error(message);
}
#endif
