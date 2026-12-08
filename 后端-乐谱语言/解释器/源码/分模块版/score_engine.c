/* score_engine.c — 乐谱求值、时间计算与事件生成 */

#include "chime.h"

/* 本文件内部函数 */
static void env_init(Env *env);
static void env_free(Env *env);
static void env_set(Env *env, const char *name, double value);
static int env_get(const Env *env, const char *name, double *out);
static int env_clone(const Env *src, Env *dst);
static int eval_expr(Expr *expr, Env *env, double *out, Err *err);
static long long ms_of(double value);
static void track_push_note(TrackBuild *track, NoteItem item);
static int event_compare(const void *a, const void *b);

void score_init(Score *score) {
    memset(score, 0, sizeof(*score));
}

void score_free(Score *score) {
    for (size_t i = 0; i < score->event_len; i++) {
        free(score->events[i].track);
        free(score->events[i].note);
    }
    free(score->events);
    for (size_t i = 0; i < score->track_len; i++) free(score->tracks[i].name);
    free(score->tracks);
    memset(score, 0, sizeof(*score));
}

static void env_init(Env *env) {
    env->items = NULL;
    env->len = 0;
    env->cap = 0;
}

static void env_free(Env *env) {
    free(env->items);
    env->items = NULL;
    env->len = 0;
    env->cap = 0;
}

static void env_set(Env *env, const char *name, double value) {
    for (size_t i = 0; i < env->len; i++) {
        if (strcmp(env->items[i].name, name) == 0) {
            env->items[i].value = value;
            return;
        }
    }
    if (env->len == env->cap) {
        size_t next = env->cap ? env->cap * 2 : 16;
        env->items = xrealloc(env->items, next * sizeof(EnvEntry));
        env->cap = next;
    }
    env->items[env->len].name = name;
    env->items[env->len].value = value;
    env->len++;
}

static int env_get(const Env *env, const char *name, double *out) {
    for (size_t i = 0; i < env->len; i++) {
        if (strcmp(env->items[i].name, name) == 0) {
            *out = env->items[i].value;
            return 1;
        }
    }
    return 0;
}

static int env_clone(const Env *src, Env *dst) {
    env_init(dst);
    if (src->len == 0) return 0;
    dst->items = xmalloc(src->len * sizeof(EnvEntry));
    memcpy(dst->items, src->items, src->len * sizeof(EnvEntry));
    dst->len = src->len;
    dst->cap = src->len;
    return 0;
}

static int eval_expr(Expr *expr, Env *env, double *out, Err *err) {
    double value = 0.0;
    switch (expr->kind) {
        case EX_NUMBER:
            value = expr->number;
            break;
        case EX_VAR:
            if (!env_get(env, expr->name, &value)) {
                err_set(err, expr->line, "невизначена змінна `%s`", expr->name);
                return -1;
            }
            break;
        case EX_NEG: {
            double inner = 0.0;
            if (eval_expr(expr->left, env, &inner, err) != 0) return -1;
            value = -inner;
            break;
        }
        case EX_BINARY: {
            double a = 0.0;
            double b = 0.0;
            if (eval_expr(expr->left, env, &a, err) != 0) return -1;
            if (eval_expr(expr->right, env, &b, err) != 0) return -1;
            switch (expr->op) {
                case '+': value = a + b; break;
                case '-': value = a - b; break;
                case '*': value = a * b; break;
                case '/':
                    if (b == 0.0) {
                        err_set(err, expr->line, "ділення на нуль");
                        return -1;
                    }
                    value = a / b;
                    break;
                default:
                    err_set(err, expr->line, "невідомий оператор");
                    return -1;
            }
            break;
        }
    }
    if (!isfinite(value)) {
        err_set(err, expr->line, "числовий вираз не є скінченним числом");
        return -1;
    }
    *out = value;
    return 0;
}

static long long ms_of(double value) {
    double rounded = round(value);
    if (!isfinite(rounded)) return LLONG_MAX;
    if (rounded > (double)LLONG_MAX) return LLONG_MAX;
    if (rounded < (double)LLONG_MIN) return LLONG_MIN;
    return (long long)rounded;
}

static void track_push_note(TrackBuild *track, NoteItem item) {
    if (track->notes_len == track->notes_cap) {
        size_t next = track->notes_cap ? track->notes_cap * 2 : 16;
        track->notes = xrealloc(track->notes, next * sizeof(NoteItem));
        track->notes_cap = next;
    }
    track->notes[track->notes_len++] = item;
}

static int event_compare(const void *a, const void *b) {
    const Event *left = (const Event *)a;
    const Event *right = (const Event *)b;
    if (left->start_ms < right->start_ms) return -1;
    if (left->start_ms > right->start_ms) return 1;
    if (left->track_index < right->track_index) return -1;
    if (left->track_index > right->track_index) return 1;
    if (left->seq < right->seq) return -1;
    if (left->seq > right->seq) return 1;
    return 0;
}

int play_program(Program *program, Score *score, Err *err) {
    Env env;
    env_init(&env);
    TrackBuild *tracks = NULL;
    size_t track_len = 0;
    size_t track_cap = 0;
    double tempo = 120.0;
    int has_play = 0;
    int play_line = 1;
    long long total_ms = 0;
    Event *events = NULL;
    size_t event_len = 0;
    size_t event_cap = 0;
    size_t sequence = 0;

    for (size_t s = 0; s < program->len; s++) {
        Stmt *stmt = &program->items[s];
        if (has_play) {
            err_set(err, stmt->line,
                    "після `грати` не може бути інших інструкцій; `грати` має бути останньою");
            goto fail;
        }
        if (stmt->kind == ST_TEMPO) {
            double bpm = 0.0;
            if (eval_expr(stmt->value, &env, &bpm, err) != 0) goto fail;
            if (!(bpm > 0.0)) {
                err_set(err, stmt->line, "темпо має бути більше 0 BPM");
                goto fail;
            }
            tempo = bpm;
        } else if (stmt->kind == ST_LET) {
            double value = 0.0;
            if (eval_expr(stmt->value, &env, &value, err) != 0) goto fail;
            env_set(&env, stmt->name, value);
        } else if (stmt->kind == ST_TRACK) {
            int duplicate = 0;
            for (size_t t = 0; t < track_len; t++) {
                if (strcmp(tracks[t].name, stmt->name) == 0) {
                    duplicate = 1;
                    break;
                }
            }
            if (duplicate) {
                err_set(err, stmt->line,
                        "дубльована доріжка `%s`; назви доріжок мають бути унікальними",
                        stmt->name);
                goto fail;
            }
            Env local;
            env_clone(&env, &local);
            TrackBuild build;
            memset(&build, 0, sizeof(build));
            build.name = stmt->name;
            build.duration_beats = 0.25;
            build.velocity = 100;
            int track_failed = 0;
            for (size_t i = 0; i < stmt->items_len; i++) {
                TrackItem *item = &stmt->items[i];
                if (item->kind == ITEM_NOTES) {
                    for (size_t k = 0; k < item->notes_len; k++) {
                        track_push_note(&build, item->notes[k]);
                    }
                } else if (item->kind == ITEM_DURATION) {
                    double value = 0.0;
                    if (eval_expr(item->value, &local, &value, err) != 0) {
                        track_failed = 1;
                        break;
                    }
                    if (!(value > 0.0) || !isfinite(value) || value > 256.0) {
                        err_set(err, item->line,
                                "тривалість має бути додатним дробом цілої ноти (не більше 256)");
                        track_failed = 1;
                        break;
                    }
                    build.duration_beats = value;
                } else if (item->kind == ITEM_VELOCITY) {
                    double value = 0.0;
                    if (eval_expr(item->value, &local, &value, err) != 0) {
                        track_failed = 1;
                        break;
                    }
                    if (!isfinite(value) || value != floor(value) || value < 1.0 ||
                        value > 127.0) {
                        err_set(err, item->line,
                                "гучність має бути цілим числом від 1 до 127");
                        track_failed = 1;
                        break;
                    }
                    build.velocity = (int)value;
                } else if (item->kind == ITEM_LET) {
                    double value = 0.0;
                    if (eval_expr(item->value, &local, &value, err) != 0) {
                        track_failed = 1;
                        break;
                    }
                    env_set(&local, item->name, value);
                }
            }
            env_free(&local);
            if (track_failed) {
                free(build.notes);
                goto fail;
            }
            if (track_len == track_cap) {
                size_t next = track_cap ? track_cap * 2 : 8;
                tracks = xrealloc(tracks, next * sizeof(TrackBuild));
                track_cap = next;
            }
            tracks[track_len++] = build;
        } else if (stmt->kind == ST_PLAY) {
            has_play = 1;
            play_line = stmt->line;
        }
    }

    if (!has_play) {
        int line = program->len ? program->items[program->len - 1].line : 1;
        err_set(err, line,
                "відсутня інструкція `грати`; додайте `грати` наприкінці партитури");
        goto fail;
    }
    if (track_len == 0) {
        err_set(err, play_line,
                "`грати` потребує щонайменше однієї `доріжка`");
        goto fail;
    }

    double beat_ms = 60000.0 / tempo;
    for (size_t t = 0; t < track_len; t++) {
        TrackBuild *track = &tracks[t];
        double position_beats = 0.0;
        double step_beats = track->duration_beats * 4.0;
        long long duration_ms = ms_of(step_beats * beat_ms);
        if (duration_ms < 1) duration_ms = 1;
        for (size_t i = 0; i < track->notes_len; i++) {
            NoteItem *item = &track->notes[i];
            if (item->kind == NOTE_REST) {
                position_beats += step_beats;
            } else if (item->kind == NOTE_PLAIN) {
                long long start_ms = ms_of(position_beats * beat_ms);
                if (event_len == event_cap) {
                    size_t next = event_cap ? event_cap * 2 : 32;
                    events = xrealloc(events, next * sizeof(Event));
                    event_cap = next;
                }
                Event *event = &events[event_len++];
                event->track = xstrdup(track->name);
                event->track_index = t;
                event->start_ms = start_ms;
                event->duration_ms = duration_ms;
                event->note = xstrdup(item->note.name);
                event->midi = item->note.midi;
                event->velocity = track->velocity;
                event->seq = sequence++;
                position_beats += step_beats;
            } else if (item->kind == NOTE_CHORD) {
                long long start_ms = ms_of(position_beats * beat_ms);
                for (size_t k = 0; k < item->chord_len; k++) {
                    if (event_len == event_cap) {
                        size_t next = event_cap ? event_cap * 2 : 32;
                        events = xrealloc(events, next * sizeof(Event));
                        event_cap = next;
                    }
                    Event *event = &events[event_len++];
                    event->track = xstrdup(track->name);
                    event->track_index = t;
                    event->start_ms = start_ms;
                    event->duration_ms = duration_ms;
                    event->note = xstrdup(item->chord[k].name);
                    event->midi = item->chord[k].midi;
                    event->velocity = track->velocity;
                    event->seq = sequence++;
                }
                position_beats += step_beats;
            }
        }
        long long end_ms = ms_of(position_beats * beat_ms);
        if (end_ms > total_ms) total_ms = end_ms;
    }

    if (event_len == 0) {
        err_set(err, play_line,
                "партитура не містить відтворюваних нот (лише паузи)");
        goto fail;
    }

    qsort(events, event_len, sizeof(Event), event_compare);

    TrackInfo *infos = xmalloc(track_len * sizeof(TrackInfo));
    memset(infos, 0, track_len * sizeof(TrackInfo));
    for (size_t t = 0; t < track_len; t++) {
        infos[t].name = xstrdup(tracks[t].name);
        infos[t].velocity = tracks[t].velocity;
        infos[t].color = t;
        infos[t].note_count = 0;
    }
    for (size_t i = 0; i < event_len; i++) {
        infos[events[i].track_index].note_count++;
    }

    for (size_t t = 0; t < track_len; t++) free(tracks[t].notes);
    free(tracks);
    env_free(&env);

    score->tempo = tempo;
    score->beat_ms = beat_ms;
    score->total_ms = total_ms;
    score->events = events;
    score->event_len = event_len;
    score->tracks = infos;
    score->track_len = track_len;
    return 0;

fail:
    for (size_t i = 0; i < event_len; i++) {
        free(events[i].track);
        free(events[i].note);
    }
    free(events);
    for (size_t t = 0; t < track_len; t++) free(tracks[t].notes);
    free(tracks);
    env_free(&env);
    return -1;
}

