/*
 * Chime 终端浏览器（原生 C 全屏界面）
 *
 * 本文件实现字符网格、ANSI 渲染、编辑器、按键处理、终端控制、
 * 帮助/示例浮层和逐行命令模式。它不读取任何界面资源，也不是网页。
 *
 * 源码组织说明：
 *   - 模块版由解释器核心（模块版/chime.c）以 #include 的方式并入
 *     同一个编译单元，因此本文件依赖核心中更早定义的 Buf、Err、
 *     Score、compile_score、run_program、EXAMPLES 等符号；
 *   - 单文件版把这部分代码直接内联在 chime.c 中，便于单文件分发。
 */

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
