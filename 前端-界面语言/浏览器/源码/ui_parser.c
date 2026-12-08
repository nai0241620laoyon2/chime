/* ui_parser.c — 界面语言语法树与解析器 */

#include "chime.h"

/* 本文件内部函数 */
static UiToken *ui_peek(UiParser *p);
static void ui_bump(UiParser *p);
static int ui_at(UiParser *p, const char *word);
static const char *ui_describe(UiParser *p);
static int ui_expect_word(UiParser *p, const char *word);
static char *ui_take_word(UiParser *p, int *line_out);
static char *ui_ident(UiParser *p, int *line_out);
static char *ui_string(UiParser *p);
static int ui_number(UiParser *p, double *out);
static int ui_size(UiParser *p, Size *out);
static void palette_set(Doc *doc, char *name, Rgb rgb);
static Region *new_region(Arena *arena);
static void region_add(UiParser *p, Region *region, Node *node);
static Widget *ui_widget(UiParser *p);
static Region *ui_region(UiParser *p);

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

int parse_hex_color(const char *text, Rgb *out) {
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

int ui_parse_doc(const char *src, Doc *doc, Err *err) {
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

