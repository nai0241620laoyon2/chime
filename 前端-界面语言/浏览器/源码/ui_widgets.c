/* ui_widgets.c — 控件绘制 */

#include "chime.h"

/* 本文件内部函数 */
static void pad_left_cp(Buf *out, const char *text, int width);
static void pad_right_cp(Buf *out, const char *text, int width);
static void draw_text_block(Doc *doc, State *state, Widget *widget, Rect rect, Grid *grid, Style style);
static void draw_label(Doc *doc, State *state, Widget *widget, Rect rect, Grid *grid, Style style);
static void draw_editor(Doc *doc, State *state, Rect rect, Grid *grid);
static void draw_output(Doc *doc, State *state, Rect rect, Grid *grid);
static void draw_tracks(Doc *doc, State *state, Rect rect, Grid *grid);
static void draw_table(Doc *doc, State *state, Rect rect, Grid *grid);
static void draw_lamp(Doc *doc, State *state, Rect rect, Grid *grid);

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

void render_widget(Doc *doc, State *state, Widget *widget, Rect rect,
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

