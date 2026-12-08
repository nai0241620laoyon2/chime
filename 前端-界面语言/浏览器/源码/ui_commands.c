/* ui_commands.c — 命令行与多行编辑 */

#include "chime.h"

/* 本文件内部函数 */
static int parse_usize_arg(const char *text, size_t *out);
static void edit_source(State *state, FILE *input, int echo);

char *trim_dup(const char *text) {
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

int handle_command(State *state, const char *command, FILE *input,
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

