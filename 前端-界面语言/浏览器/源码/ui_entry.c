/* ui_entry.c — 终端几何与主循环 */

#include "chime.h"

/* 本文件内部函数 */
static int terminal_size(int *cols, int *rows);
static void on_interrupt(int sig);
static void install_interrupt_guard(void);
static int clamp_int(int value, int min, int max);

static int terminal_size(int *cols, int *rows) {
    struct winsize size;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0 &&
        size.ws_row > 0) {
        *cols = size.ws_col;
        *rows = size.ws_row;
        return 1;
    }
    return 0;
}

static void on_interrupt(int sig) {
    (void)sig;
    static const char reset[] = "\x1b[0m\x1b[?25h\n";
    ssize_t ignored = write(STDOUT_FILENO, reset, sizeof(reset) - 1);
    (void)ignored;
    _exit(130);
}

static void install_interrupt_guard(void) {
    signal(SIGINT, on_interrupt);
}

static int clamp_int(int value, int min, int max) {
    if (value < min) return min;
    if (value > max) return max;
    return value;
}

int run_tui(int dump, int has_width, int width, int has_height,
                   int height, Err *ui_err) {
    Doc doc;
    if (ui_parse_doc(CHIME_UI, &doc, ui_err) != 0) {
        return -1;
    }
    State state;
    state_start(&state);

    if (dump) {
        int frame_width = clamp_int(has_width ? width : doc.cols, MIN_WIDTH,
                                    MAX_WIDTH);
        int frame_height = clamp_int(has_height ? height : doc.rows, MIN_HEIGHT,
                                     MAX_HEIGHT);
        Grid grid;
        render_frame(&doc, &state, frame_width, frame_height, &grid);
        Buf out;
        buf_init(&out);
        grid_plain(&grid, &out);
        fwrite(out.data, 1, out.len, stdout);
        fflush(stdout);
        buf_free(&out);
        grid_free(&grid);
        state_free(&state);
        arena_free(&doc.arena);
        free(doc.version);
        for (size_t i = 0; i < doc.palette_len; i++) free(doc.palette[i].name);
        free(doc.palette);
        return 0;
    }

    int base_cols = doc.cols;
    int base_rows = doc.rows;
    terminal_size(&base_cols, &base_rows);
    int frame_width = clamp_int(has_width ? width : base_cols, MIN_WIDTH, MAX_WIDTH);
    int frame_height =
        clamp_int(has_height ? height : base_rows, MIN_HEIGHT, MAX_HEIGHT);
    int stdout_tty = isatty(STDOUT_FILENO);
    if (stdout_tty) install_interrupt_guard();

    char *line = NULL;
    size_t line_cap = 0;
    for (;;) {
        Grid grid;
        render_frame(&doc, &state, frame_width, frame_height, &grid);
        if (stdout_tty) {
            fputs("\x1b[2J", stdout);
            grid_write_ansi(&grid, stdout);
            if (grid.has_prompt && grid.prompt_row < frame_height &&
                grid.prompt_col < frame_width) {
                printf("\x1b[%d;%dH", grid.prompt_row + 1, grid.prompt_col + 1);
            }
            fflush(stdout);
        } else {
            Buf out;
            buf_init(&out);
            grid_plain(&grid, &out);
            fwrite(out.data, 1, out.len, stdout);
            fputs("> ", stdout);
            fflush(stdout);
            buf_free(&out);
        }
        grid_free(&grid);

        ssize_t read = getline(&line, &line_cap, stdin);
        if (read < 0) {
            if (stdout_tty) {
                fputs("\x1b[0m\x1b[?25h\n", stdout);
            } else {
                fputs("\n", stdout);
            }
            fflush(stdout);
            free(line);
            state_free(&state);
            arena_free(&doc.arena);
            free(doc.version);
            for (size_t i = 0; i < doc.palette_len; i++) free(doc.palette[i].name);
            free(doc.palette);
            return 0;
        }
        char *command = trim_dup(line);
        if (!stdout_tty) printf("%s\n", command);
        if (command[0] == '\0') {
            free(command);
            continue;
        }
        int keep_running = handle_command(&state, command, stdin, stdout_tty);
        free(command);
        if (!keep_running) break;
    }
    free(line);
    if (stdout_tty) {
        fputs("\x1b[0m\x1b[?25h\n", stdout);
    } else {
        fputs("\n", stdout);
    }
    fflush(stdout);
    state_free(&state);
    arena_free(&doc.arena);
    free(doc.version);
    for (size_t i = 0; i < doc.palette_len; i++) free(doc.palette[i].name);
    free(doc.palette);
    return 0;
}

