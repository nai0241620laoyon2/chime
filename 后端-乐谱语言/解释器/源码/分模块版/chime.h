/* chime.h — 分模块版的公共声明。 */
#ifndef CHIME_MODULAR_H
#define CHIME_MODULAR_H

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

/* ---- 全局常量 ---- */
#define CHIME_VERSION "Chime v1.0 · ТЕРМІНАЛ"
#define DEFAULT_PORT 8126
#define DEFAULT_WIDTH 100
#define DEFAULT_HEIGHT 30
#define MIN_WIDTH 20
#define MAX_WIDTH 400
#define MIN_HEIGHT 8
#define MAX_HEIGHT 200
#define MAX_EXPR_DEPTH 256

/* ---- 公共类型 ---- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Buf;

typedef struct { int number; const char *name; const char *source; } Example;

typedef struct {
    int line;
    char msg[1024];
} Err;

typedef struct ArenaChunk {
    struct ArenaChunk *next;
    size_t cap;
    size_t used;
    unsigned char data[];
} ArenaChunk;

typedef struct {
    ArenaChunk *head;
    ArenaChunk *current;
} Arena;

typedef enum {
    TK_IDENT,
    TK_NUMBER,
    TK_LBRACE,
    TK_RBRACE,
    TK_LBRACKET,
    TK_RBRACKET,
    TK_LPAREN,
    TK_RPAREN,
    TK_COMMA,
    TK_EQ,
    TK_PLUS,
    TK_MINUS,
    TK_STAR,
    TK_SLASH,
    TK_SEMI,
    TK_EOF
} TokKind;

typedef struct {
    TokKind kind;
    char *text;
    double number;
    int line;
} Token;

typedef struct Note {
    char *name;
    int midi;
} Note;

typedef enum { NOTE_PLAIN, NOTE_REST, NOTE_CHORD } NoteKind;

typedef struct {
    NoteKind kind;
    Note note;
    Note *chord;
    size_t chord_len;
} NoteItem;

typedef enum { EX_NUMBER, EX_VAR, EX_NEG, EX_BINARY } ExprKind;

typedef struct Expr {
    ExprKind kind;
    double number;
    char *name;
    char op;
    struct Expr *left;
    struct Expr *right;
    int line;
} Expr;

typedef enum { ITEM_NOTES, ITEM_DURATION, ITEM_VELOCITY, ITEM_LET } TrackItemKind;

typedef struct {
    TrackItemKind kind;
    NoteItem *notes;
    size_t notes_len;
    Expr *value;
    char *name;
    int line;
} TrackItem;

typedef enum { ST_TEMPO, ST_LET, ST_TRACK, ST_PLAY } StmtKind;

typedef struct {
    StmtKind kind;
    Expr *value;
    char *name;
    TrackItem *items;
    size_t items_len;
    int line;
} Stmt;

typedef struct {
    Stmt *items;
    size_t len;
} Program;

typedef struct {
    Token *tokens;
    size_t count;
    size_t pos;
    size_t depth;
    Arena *arena;
    Err *err;
} Parser;

typedef struct {
    char *track;
    size_t track_index;
    long long start_ms;
    long long duration_ms;
    char *note;
    int midi;
    int velocity;
    size_t seq;
} Event;

typedef struct {
    char *name;
    int velocity;
    size_t note_count;
    size_t color;
} TrackInfo;

typedef struct {
    double tempo;
    double beat_ms;
    long long total_ms;
    Event *events;
    size_t event_len;
    TrackInfo *tracks;
    size_t track_len;
} Score;

typedef struct {
    const char *name;
    double value;
} EnvEntry;

typedef struct {
    EnvEntry *items;
    size_t len;
    size_t cap;
} Env;

typedef struct {
    char *name;
    NoteItem *notes;
    size_t notes_len;
    size_t notes_cap;
    double duration_beats;
    int velocity;
} TrackBuild;

typedef struct {
    char *text;
    int line;
    int quoted;
} UiToken;

typedef enum { SIZE_CELLS, SIZE_PERCENT } SizeKind;

typedef struct {
    SizeKind kind;
    double value;
} Size;

typedef enum { FLOW_ROW, FLOW_COLUMN } Flow;

typedef enum { ALIGN_START, ALIGN_CENTER, ALIGN_END } Align;

typedef struct {
    unsigned char r;
    unsigned char g;
    unsigned char b;
} Rgb;

typedef struct {
    char *name;
    Rgb rgb;
} PaletteEntry;

typedef struct Region Region;

typedef struct Widget Widget;

typedef struct Node {
    int is_region;
    Region *region;
    Widget *widget;
} Node;

struct Widget {
    char *kind;
    char *text;
    char *source;
    int has_size;
    Size size_w;
    Size size_h;
    double grow;
    char *color;
    char *fill;
    Align align;
    char *action;
    char *title;
    size_t scroll;
    char *view;
    char *cond;
    int bold;
    int invert;
    int border;
};

struct Region {
    int has_cell;
    Size cell_x;
    Size cell_y;
    Size cell_w;
    Size cell_h;
    int has_size;
    Size size_w;
    Size size_h;
    double grow;
    Flow flow;
    int gap;
    int pad_x;
    int pad_y;
    int border;
    char *title;
    char *fill;
    char *color;
    char *view;
    char *cond;
    Node **children;
    size_t len;
    size_t cap;
};

typedef struct {
    int cols;
    int rows;
    char *version;
    double tempo;
    PaletteEntry *palette;
    size_t palette_len;
    size_t palette_cap;
    Region *root;
    Arena arena;
} Doc;

typedef struct {
    UiToken *tokens;
    size_t count;
    size_t pos;
    Arena *arena;
    Err *err;
} UiParser;

typedef struct {
    int has_fg;
    int has_bg;
    Rgb fg;
    Rgb bg;
    int bold;
    int invert;
} Style;

typedef struct {
    char ch[5];
    Style style;
} Cell;

typedef struct {
    int x;
    int y;
    int w;
    int h;
} Rect;

typedef struct {
    int width;
    int height;
    Cell *cells;
    int has_prompt;
    int prompt_row;
    int prompt_col;
} Grid;

typedef struct {
    Buf source;
    Buf output;
    Buf message;
    Score score;
    int has_score;
    Err error;
    int has_error;
    int example;
    char view[32];
    char mode[32];
    int dirty;
} State;

typedef struct {
    char **items;
    size_t len;
    size_t cap;
} Lines;

typedef struct {
    int is_grow;
    int fixed;
    double weight;
} MainSpec;

typedef struct {
    char *method;
    char *path;
    unsigned char *body;
    size_t body_len;
} HttpRequest;

typedef struct {
    const char *status;
    const char *message;
} HttpError;

/* ---- 跨模块数据 ---- */
extern const char CHIME_UI[];
extern const Example EXAMPLES[];
extern const int EXAMPLE_COUNT;
extern const char SHORT_HELP[];
extern const char GUIDE_TEXT[];

/* ---- 跨模块函数 ---- */
void *xmalloc(size_t size);
void *xrealloc(void *ptr, size_t size);
char *xstrdup(const char *text);
void buf_init(Buf *b);
void buf_append_n(Buf *b, const char *text, size_t n);
void buf_puts(Buf *b, const char *text);
void buf_putc(Buf *b, char ch);
void buf_printf(Buf *b, const char *fmt, ...);
void buf_clear(Buf *b);
const char *buf_cstr(Buf *b);
void buf_free(Buf *b);
int u8_decode(const char *s, size_t n, uint32_t *cp);
int u8_encode(uint32_t cp, char out[4]);
size_t u8_count(const char *s);
size_t u8_count_n(const char *s, size_t n);
char *lower_dup(const char *text);
int str_eq_ci(const char *a, const char *b);
int cp_is_space(uint32_t cp);
int cp_is_ident_start(uint32_t cp);
int cp_is_ident_continue(uint32_t cp);
int str_is_blank(const char *text);
void err_clear(Err *err);
void err_set(Err *err, int line, const char *fmt, ...);
void arena_init(Arena *a);
void *arena_alloc(Arena *a, size_t size);
char *arena_strndup(Arena *a, const char *text, size_t n);
char *arena_strdup(Arena *a, const char *text);
void *arena_grow(Arena *a, void *old, size_t old_count, size_t new_count, size_t elem_size);
void arena_free(Arena *a);
void describe_token(Buf *out, const Token *token);
int lex_lang(const char *src, Arena *arena, Token **out_tokens, size_t *out_count, Err *err);
int parse_score_source(const char *src, Arena *arena, Program *program, Err *err);
void score_init(Score *score);
void score_free(Score *score);
int play_program(Program *program, Score *score, Err *err);
void score_render_text(const Score *score, Buf *out);
void score_render_json(const Score *score, Buf *out);
void error_payload(const Err *err, Buf *out);
int chime_compile(const char *source, Score *out, Err *err);
int ui_lex(const char *src, Arena *arena, UiToken **out_tokens, size_t *out_count, Err *err);
int parse_hex_color(const char *text, Rgb *out);
int ui_parse_doc(const char *src, Doc *doc, Err *err);
int resolve_color(Doc *doc, const char *name, Rgb *out);
Rgb ink_color(Doc *doc);
Rgb color_or(Doc *doc, const char *name, Rgb fallback);
Style style_default(void);
Style style_fg(Rgb color);
Style style_on(Rgb color);
Style style_bold(Style style);
Rect rect_new(int x, int y, int w, int h);
Rect rect_inset(Rect rect, int dx, int dy);
int rect_empty(Rect rect);
void grid_init(Grid *grid, int width, int height);
void grid_free(Grid *grid);
void grid_text_in(Grid *grid, Rect rect, int x, int y, const char *text, Style style);
void grid_fill(Grid *grid, Rect rect, Style style);
char *fit_chars(const char *text, size_t max);
void grid_draw_box(Grid *grid, Rect rect, const char *title, Style style, Rgb accent);
void grid_hline(Grid *grid, Rect rect, Style style);
void grid_plain(Grid *grid, Buf *out);
void grid_write_ansi(Grid *grid, FILE *out);
void state_set_message(State *state, const char *fmt, ...);
void state_set_view(State *state, const char *view);
void state_set_mode(State *state, const char *mode);
void state_free(State *state);
void state_run(State *state);
void state_load_example(State *state, int index);
void state_clear(State *state);
void state_start(State *state);
void widget_text(Doc *doc, State *state, Widget *widget, Buf *out);
void lines_init(Lines *lines);
void lines_push(Lines *lines, const char *text);
void lines_free(Lines *lines);
void split_lines(const char *text, Lines *out);
void text_lines(const char *raw, size_t width, Lines *out);
void render_frame(Doc *doc, State *state, int width, int height, Grid *grid);
void render_widget(Doc *doc, State *state, Widget *widget, Rect rect, Grid *grid);
char *trim_dup(const char *text);
int handle_command(State *state, const char *command, FILE *input, int echo);
int run_tui(int dump, int has_width, int width, int has_height, int height, Err *ui_err);
int serve_http(int port);
int main(int argc, char **argv);

#endif /* CHIME_MODULAR_H */
