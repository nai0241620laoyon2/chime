/* ui_grid.c — 颜色、单元格与网格绘制 */

#include "chime.h"

/* 本文件内部函数 */
static int style_equal(Style a, Style b);
static void grid_put(Grid *grid, int x, int y, const char *ch, Style style);
static void grid_put_cp(Grid *grid, int x, int y, uint32_t cp, Style style);
static void grid_text(Grid *grid, int x, int y, const char *text, Style style);
static void write_style(FILE *out, Style style);

int resolve_color(Doc *doc, const char *name, Rgb *out) {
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

Rgb ink_color(Doc *doc) {
    Rgb rgb;
    if (resolve_color(doc, "чорнило", &rgb)) return rgb;
    Rgb fallback = {242, 232, 216};
    return fallback;
}

Rgb color_or(Doc *doc, const char *name, Rgb fallback) {
    Rgb rgb;
    if (resolve_color(doc, name, &rgb)) return rgb;
    return fallback;
}

Style style_default(void) {
    Style style;
    memset(&style, 0, sizeof(style));
    return style;
}

Style style_fg(Rgb color) {
    Style style = style_default();
    style.has_fg = 1;
    style.fg = color;
    return style;
}

Style style_on(Rgb color) {
    Style style = style_default();
    style.has_bg = 1;
    style.bg = color;
    return style;
}

Style style_bold(Style style) {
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

Rect rect_new(int x, int y, int w, int h) {
    Rect rect = {x, y, w, h};
    return rect;
}

Rect rect_inset(Rect rect, int dx, int dy) {
    Rect out;
    out.x = rect.x + dx;
    out.y = rect.y + dy;
    out.w = rect.w - dx * 2;
    out.h = rect.h - dy * 2;
    if (out.w < 0) out.w = 0;
    if (out.h < 0) out.h = 0;
    return out;
}

int rect_empty(Rect rect) {
    return rect.w <= 0 || rect.h <= 0;
}

void grid_init(Grid *grid, int width, int height) {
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

void grid_free(Grid *grid) {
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

void grid_text_in(Grid *grid, Rect rect, int x, int y, const char *text,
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

void grid_fill(Grid *grid, Rect rect, Style style) {
    if (rect_empty(rect)) return;
    for (int y = rect.y; y < rect.y + rect.h; y++) {
        for (int x = rect.x; x < rect.x + rect.w; x++) {
            grid_put(grid, x, y, " ", style);
        }
    }
}

char *fit_chars(const char *text, size_t max) {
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

void grid_draw_box(Grid *grid, Rect rect, const char *title, Style style,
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

void grid_hline(Grid *grid, Rect rect, Style style) {
    if (rect.h <= 0) return;
    for (int x = rect.x; x < rect.x + rect.w; x++) {
        grid_put(grid, x, rect.y, "─", style);
    }
}

void grid_plain(Grid *grid, Buf *out) {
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

void grid_write_ansi(Grid *grid, FILE *out) {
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

