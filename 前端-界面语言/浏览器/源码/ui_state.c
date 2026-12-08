/* ui_state.c — 浏览器运行状态 */

#include "chime.h"

void state_set_message(State *state, const char *fmt, ...) {
    char tmp[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    buf_clear(&state->message);
    buf_puts(&state->message, tmp);
}

void state_set_view(State *state, const char *view) {
    snprintf(state->view, sizeof(state->view), "%s", view);
}

void state_set_mode(State *state, const char *mode) {
    snprintf(state->mode, sizeof(state->mode), "%s", mode);
}

void state_free(State *state) {
    buf_free(&state->source);
    buf_free(&state->output);
    buf_free(&state->message);
    if (state->has_score) score_free(&state->score);
    state->has_score = 0;
}

void state_run(State *state) {
    if (str_is_blank(buf_cstr(&state->source))) {
        buf_clear(&state->output);
        if (state->has_score) score_free(&state->score);
        state->has_score = 0;
        state->has_error = 0;
        err_clear(&state->error);
        state_set_mode(state, "очікування");
        state_set_message(state,
                          "немає партитури · «редагувати» або «приклад 1»");
        return;
    }
    Score score;
    Err err;
    if (chime_compile(buf_cstr(&state->source), &score, &err) == 0) {
        size_t events = score.event_len;
        Buf rendered;
        buf_init(&rendered);
        score_render_text(&score, &rendered);
        buf_clear(&state->output);
        buf_puts(&state->output, buf_cstr(&rendered));
        buf_free(&rendered);
        if (state->has_score) score_free(&state->score);
        state->score = score;
        state->has_score = 1;
        state->has_error = 0;
        err_clear(&state->error);
        state->dirty = 0;
        state_set_mode(state, "гаразд");
        state_set_message(state, "партитуру виконано · %zu подій", events);
    } else {
        buf_clear(&state->output);
        if (state->has_score) score_free(&state->score);
        state->has_score = 0;
        state_set_mode(state, "помилка");
        state_set_message(state, "помилка в рядку %d", err.line);
        state->error = err;
        state->has_error = 1;
    }
}

void state_load_example(State *state, int index) {
    if (index < 0 || index >= EXAMPLE_COUNT) return;
    const Example *example = &EXAMPLES[index];
    buf_clear(&state->source);
    buf_puts(&state->source, example->source);
    state->example = index + 1;
    state_set_view(state, "студія");
    state->dirty = 0;
    state_run(state);
    if (!state->has_error) {
        state_set_message(state, "приклад %d · %s", example->number,
                          example->name);
    }
}

void state_clear(State *state) {
    buf_clear(&state->source);
    buf_clear(&state->output);
    if (state->has_score) score_free(&state->score);
    state->has_score = 0;
    state->has_error = 0;
    err_clear(&state->error);
    state->example = 0;
    state->dirty = 0;
    state_set_view(state, "студія");
    state_set_mode(state, "очікування");
    state_set_message(state,
                      "партитуру очищено · «редагувати» або «приклад N»");
}

void state_start(State *state) {
    memset(state, 0, sizeof(*state));
    buf_init(&state->source);
    buf_init(&state->output);
    buf_init(&state->message);
    score_init(&state->score);
    err_clear(&state->error);
    state->example = 0;
    state_set_view(state, "студія");
    state_set_mode(state, "очікування");
    state_set_message(state, "готово · «довідка» або «грати»");
    state_load_example(state, 0);
}

