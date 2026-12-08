/* ui_bindings.c — 界面数据绑定 */

#include "chime.h"

/* 本文件内部函数 */
static void format_number3(Buf *out, double value);
static size_t text_line_count(const char *text);
static int binding(Doc *doc, State *state, const char *source, Buf *out);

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

void widget_text(Doc *doc, State *state, Widget *widget, Buf *out) {
    buf_clear(out);
    if (widget->text) {
        buf_puts(out, widget->text);
    } else if (widget->source) {
        binding(doc, state, widget->source, out);
    }
}

