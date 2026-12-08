/* ui_lexer.c — 界面语言词法 */

#include "chime.h"

int ui_lex(const char *src, Arena *arena, UiToken **out_tokens,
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

