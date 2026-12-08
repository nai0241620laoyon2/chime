/* score_render.c — 四列文本与 JSON 输出 */

#include "chime.h"

/* 本文件内部函数 */
static void format_number4(Buf *out, double value);
static void json_escape(Buf *out, const char *text);

static void format_number4(Buf *out, double value) {
    if (value == floor(value) && fabs(value) < 1e15) {
        buf_printf(out, "%lld", (long long)value);
        return;
    }
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%.4f", value);
    size_t len = strlen(tmp);
    while (len > 0 && tmp[len - 1] == '0') len--;
    if (len > 0 && tmp[len - 1] == '.') len--;
    tmp[len] = '\0';
    buf_puts(out, tmp);
}

static void json_escape(Buf *out, const char *text) {
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        switch (*p) {
            case '"': buf_puts(out, "\\\""); break;
            case '\\': buf_puts(out, "\\\\"); break;
            case '\n': buf_puts(out, "\\n"); break;
            case '\r': buf_puts(out, "\\r"); break;
            case '\t': buf_puts(out, "\\t"); break;
            default:
                if (*p < 0x20) {
                    buf_printf(out, "\\u%04x", (unsigned)*p);
                } else {
                    buf_putc(out, (char)*p);
                }
                break;
        }
    }
}

void score_render_text(const Score *score, Buf *out) {
    for (size_t i = 0; i < score->event_len; i++) {
        const Event *event = &score->events[i];
        buf_printf(out, "%s | %lld | %lld | %s\n", event->track,
                   event->start_ms, event->duration_ms, event->note);
    }
}

void score_render_json(const Score *score, Buf *out) {
    buf_puts(out, "{\"ok\":true,\"status\":\"ok\",\"tempo\":");
    format_number4(out, score->tempo);
    buf_puts(out, ",\"beat_ms\":");
    format_number4(out, score->beat_ms);
    buf_printf(out, ",\"total_ms\":%lld,\"tracks\":[", score->total_ms);
    for (size_t i = 0; i < score->track_len; i++) {
        const TrackInfo *track = &score->tracks[i];
        if (i > 0) buf_putc(out, ',');
        buf_puts(out, "{\"name\":\"");
        json_escape(out, track->name);
        buf_printf(out, "\",\"velocity\":%d,\"note_count\":%zu,\"color\":%zu}",
                   track->velocity, track->note_count, track->color);
    }
    buf_puts(out, "],\"events\":[");
    for (size_t i = 0; i < score->event_len; i++) {
        const Event *event = &score->events[i];
        if (i > 0) buf_putc(out, ',');
        buf_puts(out, "{\"track\":\"");
        json_escape(out, event->track);
        buf_printf(out,
                   "\",\"track_index\":%zu,\"start_ms\":%lld,\"duration_ms\":%lld,\"note\":\"",
                   event->track_index, event->start_ms, event->duration_ms);
        json_escape(out, event->note);
        buf_printf(out, "\",\"midi\":%d,\"velocity\":%d}", event->midi,
                   event->velocity);
    }
    buf_puts(out, "]}");
}

void error_payload(const Err *err, Buf *out) {
    buf_printf(out, "{\"ok\":false,\"status\":\"error\",\"line\":%d,\"error\":\"",
               err->line);
    json_escape(out, err->msg);
    buf_puts(out, "\"}");
}

int chime_compile(const char *source, Score *out, Err *err) {
    Arena arena;
    arena_init(&arena);
    Program program;
    memset(&program, 0, sizeof(program));
    score_init(out);
    err_clear(err);
    int ok = 0;
    if (parse_score_source(source, &arena, &program, err) != 0) {
        ok = -1;
    } else if (play_program(&program, out, err) != 0) {
        score_free(out);
        ok = -1;
    }
    arena_free(&arena);
    return ok;
}

