/* ui_layout.c — 文本折行与布局 */

#include "chime.h"

/* 本文件内部函数 */
static void lines_push_n(Lines *lines, const char *text, size_t n);
static void wrap_line_into(Lines *out, const char *text, size_t width);
static int node_has_size(Node *node);
static Size node_size_w(Node *node);
static Size node_size_h(Node *node);
static double node_grow(Node *node);
static const char *node_view(Node *node);
static const char *node_cond(Node *node);
static int node_has_cell(Node *node);
static int resolve_size(Size size, int available);
static int node_visible(Node *node, State *state, int width);
static int intrinsic_width(Doc *doc, State *state, Node *node);
static void render_region(Doc *doc, State *state, Region *region, Rect rect, int viewport_width, Grid *grid);

void lines_init(Lines *lines) {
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

void lines_push(Lines *lines, const char *text) {
    lines_push_n(lines, text, strlen(text));
}

void lines_free(Lines *lines) {
    for (size_t i = 0; i < lines->len; i++) free(lines->items[i]);
    free(lines->items);
    lines->items = NULL;
    lines->len = 0;
    lines->cap = 0;
}

void split_lines(const char *text, Lines *out) {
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

void text_lines(const char *raw, size_t width, Lines *out) {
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

void render_frame(Doc *doc, State *state, int width, int height,
                         Grid *grid) {
    grid_init(grid, width, height);
    if (doc->root) {
        render_region(doc, state, doc->root,
                      rect_new(0, 0, width, height), width, grid);
    }
}

