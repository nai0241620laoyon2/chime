/* diagnostics.c — 错误对象与 arena 分配器 */

#include "chime.h"

void err_clear(Err *err) {
    err->line = 1;
    err->msg[0] = '\0';
}

void err_set(Err *err, int line, const char *fmt, ...) {
    if (!err) return;
    err->line = line > 0 ? line : 1;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err->msg, sizeof(err->msg), fmt, ap);
    va_end(ap);
}

void arena_init(Arena *a) {
    a->head = NULL;
    a->current = NULL;
}

void *arena_alloc(Arena *a, size_t size) {
    size = (size + 7u) & ~(size_t)7u;
    ArenaChunk *chunk = a->current;
    if (!chunk || chunk->used + size > chunk->cap) {
        size_t cap = 65536;
        if (size > cap) cap = size;
        chunk = xmalloc(sizeof(ArenaChunk) + cap);
        chunk->next = a->head;
        chunk->cap = cap;
        chunk->used = 0;
        a->head = chunk;
        a->current = chunk;
    }
    void *out = chunk->data + chunk->used;
    chunk->used += size;
    memset(out, 0, size);
    return out;
}

char *arena_strndup(Arena *a, const char *text, size_t n) {
    char *out = arena_alloc(a, n + 1);
    memcpy(out, text, n);
    out[n] = '\0';
    return out;
}

char *arena_strdup(Arena *a, const char *text) {
    return arena_strndup(a, text, strlen(text));
}

void *arena_grow(Arena *a, void *old, size_t old_count, size_t new_count,
                        size_t elem_size) {
    void *out = arena_alloc(a, new_count * elem_size);
    if (old && old_count) memcpy(out, old, old_count * elem_size);
    return out;
}

void arena_free(Arena *a) {
    ArenaChunk *chunk = a->head;
    while (chunk) {
        ArenaChunk *next = chunk->next;
        free(chunk);
        chunk = next;
    }
    a->head = NULL;
    a->current = NULL;
}

