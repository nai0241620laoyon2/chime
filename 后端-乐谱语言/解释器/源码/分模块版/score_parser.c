/* score_parser.c — 乐谱语言语法树与解析器 */

#include "chime.h"

/* 本文件内部函数 */
static Token *peek(Parser *p);
static void bump(Parser *p);
static int eat(Parser *p, TokKind kind);
static int eat_semi(Parser *p);
static int expect(Parser *p, TokKind kind, const char *what);
static char *take_ident(Parser *p, const char *what, int *line_out);
static Expr *new_expr(Parser *p, ExprKind kind, int line);
static int is_track_keyword(const char *text);
static int is_rest_word(const char *text);
static int parse_note(Arena *arena, const char *text, int line, Note *out, Err *err);
static Expr *parse_primary(Parser *p);
static Expr *parse_unary(Parser *p);
static Expr *parse_multiplicative(Parser *p);
static Expr *parse_additive(Parser *p);
static Expr *parse_expr(Parser *p);
static int parse_note_list(Parser *p, NoteItem **out_items, size_t *out_len);
static int parse_track_body(Parser *p, TrackItem **out_items, size_t *out_len);
static int parse_program(Parser *p, Program *program);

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

int parse_score_source(const char *src, Arena *arena, Program *program,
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

