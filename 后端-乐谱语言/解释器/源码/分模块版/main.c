/* main.c — 命令行入口 */

#include "chime.h"

/* 本文件内部函数 */
static int cli_error(const char *message);
static int run_source(const char *source);
static int read_file_text(const char *path, char **out, char **error_message);
static int parse_u16_port(const char *text, int *out);
static int parse_size_arg(const char *text, int *out);
static int ui_error_report(const Err *err);

static const char USAGE[] =
    "Chime — декларативна мова музичних послідовностей (.chm)\n"
    "\n"
    "ВИКОРИСТАННЯ:\n"
    "    chime                    Відкрити термінальний браузер (те саме, що `ui`)\n"
    "    chime ui [параметри]     Термінальний інтерфейс на весь екран\n"
    "        --dump               Надрукувати один кадр звичайним текстом (без ANSI)\n"
    "        --width N            Ширина кадру в стовпцях (20..400)\n"
    "        --height N           Висота кадру в рядках (8..200)\n"
    "    chime run <file.chm>     Скомпілювати й відтворити файл партитури\n"
    "    chime eval '<source>'    Скомпілювати й відтворити рядок джерела\n"
    "    chime serve [port]       Запустити API на 127.0.0.1 (типово 8126)\n"
    "    chime help               Показати цю довідку\n"
    "\n"
    "КОМАНДИ ТЕРМІНАЛА:\n"
    "    грати                    Виконати поточну партитуру\n"
    "    приклад N                Завантажити приклад 1-4\n"
    "    очистити                 Очистити партитуру\n"
    "    довідка                  Показати посібник мови\n"
    "    редагувати               Багаторядковий редактор до :кінець\n"
    "    вийти                    Закрити термінальний браузер\n"
    "\n"
    "СЕРЕДОВИЩЕ:\n"
    "    CHIME_PORT               Типовий порт для `serve`, якщо аргумент не задано\n"
    "\n"
    "ВИВІД:\n"
    "    доріжка | start_ms | duration_ms | нота   (сортування за часом, потім доріжкою)\n"
    "\n"
    "ПРИКЛАД:\n"
    "    chime eval 'темпо 120\n"
    "    доріжка мелодія { ноти C4 E4 G4 C5 тривалість 1/4 }\n"
    "    грати'\n"
    "\n"
    "Інтерфейс — це ANSI-термінал, а не HTML: у каталозі немає .html, .js, .css.\n";

static int cli_error(const char *message) {
    fprintf(stderr, "Помилка Chime: %s\n", message);
    fprintf(stderr, "Спробуйте `chime --help` для довідки.\n");
    return 1;
}

static int run_source(const char *source) {
    Score score;
    Err err;
    if (chime_compile(source, &score, &err) != 0) {
        fprintf(stderr, "Помилка Chime [рядок %d]: %s\n", err.line, err.msg);
        return 1;
    }
    Buf out;
    buf_init(&out);
    score_render_text(&score, &out);
    fwrite(out.data, 1, out.len, stdout);
    fflush(stdout);
    buf_free(&out);
    score_free(&score);
    return 0;
}

static int read_file_text(const char *path, char **out, char **error_message) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        Buf message;
        buf_init(&message);
        int code = errno;
        buf_printf(&message, "не вдалося прочитати `%s`: %s (os error %d)", path,
                   strerror(code), code);
        *error_message = message.data;
        return -1;
    }
    Buf data;
    buf_init(&data);
    char chunk[8192];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        buf_append_n(&data, chunk, n);
    }
    if (ferror(file)) {
        Buf message;
        buf_init(&message);
        int code = errno;
        buf_printf(&message, "не вдалося прочитати `%s`: %s (os error %d)", path,
                   strerror(code), code);
        *error_message = message.data;
        buf_free(&data);
        fclose(file);
        return -1;
    }
    fclose(file);
    buf_cstr(&data);
    *out = data.data;
    return 0;
}

static int parse_u16_port(const char *text, int *out) {
    if (!text || !*text) return 0;
    const char *p = text;
    if (*p == '+') p++;
    if (!*p) return 0;
    unsigned long value = 0;
    for (; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        value = value * 10 + (unsigned long)(*p - '0');
        if (value > 65535UL) return 0;
    }
    *out = (int)value;
    return 1;
}

static int parse_size_arg(const char *text, int *out) {
    if (!text || !*text) return 0;
    const char *p = text;
    if (*p == '+') p++;
    if (!*p) return 0;
    long value = 0;
    for (; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        value = value * 10 + (*p - '0');
        if (value > 1000000L) return 0;
    }
    *out = (int)value;
    return 1;
}

static int ui_error_report(const Err *err) {
    fprintf(stderr, "Помилка Chime: Помилка CHIME UI [рядок %d]: %s\n", err->line,
            err->msg);
    fprintf(stderr, "Спробуйте `chime --help` для довідки.\n");
    return 1;
}

#ifndef CHIME_NO_MAIN

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        Err err;
        err_clear(&err);
        if (run_tui(0, 0, 0, 0, 0, &err) != 0) return ui_error_report(&err);
        return 0;
    }

    const char *command = argv[1];
    if (strcmp(command, "ui") == 0) {
        int dump = 0;
        int has_width = 0;
        int has_height = 0;
        int width = 0;
        int height = 0;
        int index = 2;
        while (index < argc) {
            if (strcmp(argv[index], "--dump") == 0) {
                dump = 1;
                index++;
            } else if (strcmp(argv[index], "--width") == 0) {
                if (index + 1 >= argc) {
                    return cli_error("`--width` очікує число стовпців");
                }
                if (!parse_size_arg(argv[index + 1], &width) || width < MIN_WIDTH ||
                    width > MAX_WIDTH) {
                    return cli_error("`--width` має бути 20..400");
                }
                has_width = 1;
                index += 2;
            } else if (strcmp(argv[index], "--height") == 0) {
                if (index + 1 >= argc) {
                    return cli_error("`--height` очікує число рядків");
                }
                if (!parse_size_arg(argv[index + 1], &height) ||
                    height < MIN_HEIGHT || height > MAX_HEIGHT) {
                    return cli_error("`--height` має бути 8..200");
                }
                has_height = 1;
                index += 2;
            } else {
                char message[512];
                snprintf(message, sizeof(message),
                         "невідомий параметр `%s` (очікується --dump, --width, --height)",
                         argv[index]);
                return cli_error(message);
            }
        }
        Err err;
        err_clear(&err);
        if (run_tui(dump, has_width, width, has_height, height, &err) != 0) {
            return ui_error_report(&err);
        }
        return 0;
    }
    if (strcmp(command, "run") == 0) {
        if (argc != 3) {
            return cli_error("`run` очікує рівно один шлях до файлу");
        }
        char *source = NULL;
        char *message = NULL;
        if (read_file_text(argv[2], &source, &message) != 0) {
            int code = cli_error(message);
            free(message);
            return code;
        }
        int code = run_source(source);
        free(source);
        return code;
    }
    if (strcmp(command, "eval") == 0) {
        if (argc != 3) {
            return cli_error(
                "`eval` очікує рівно один аргумент із джерелом у лапках");
        }
        return run_source(argv[2]);
    }
    if (strcmp(command, "serve") == 0) {
        const char *raw = NULL;
        if (argc >= 3) {
            raw = argv[2];
        } else {
            raw = getenv("CHIME_PORT");
        }
        int port = DEFAULT_PORT;
        if (raw) {
            if (!parse_u16_port(raw, &port)) {
                char message[512];
                snprintf(message, sizeof(message),
                         "неприпустимий порт `%s` (очікується 1-65535)", raw);
                return cli_error(message);
            }
        }
        fprintf(stderr,
                "Chime API listening on http://127.0.0.1:%d/ (TUI: ./chime ui)\n",
                port);
        if (serve_http(port) != 0) {
            char message[512];
            int code = errno;
            snprintf(message, sizeof(message),
                     "сервер не зміг працювати на порту %d: %s (os error %d)",
                     port, strerror(code), code);
            return cli_error(message);
        }
        return 0;
    }
    if (strcmp(command, "-h") == 0 || strcmp(command, "--help") == 0 ||
        strcmp(command, "help") == 0) {
        fputs(USAGE, stdout);
        return 0;
    }
    char message[512];
    snprintf(message, sizeof(message),
             "невідома команда `%s` (очікується ui, run, eval, serve або help)",
             command);
    return cli_error(message);
}

#endif

