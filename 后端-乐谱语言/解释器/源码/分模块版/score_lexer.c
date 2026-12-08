/* score_lexer.c — 乐谱语言词法 */

#include "chime.h"

void describe_token(Buf *out, const Token *token) {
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

int lex_lang(const char *src, Arena *arena, Token **out_tokens,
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

