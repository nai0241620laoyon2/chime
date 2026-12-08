/* http.c — 手写 HTTP/1.1 服务 */

#include "chime.h"

/* 本文件内部函数 */
static void http_error_free(HttpRequest *request);
static const unsigned char *find_bytes(const unsigned char *haystack, size_t haystack_len, const unsigned char *needle, size_t needle_len);
static int read_http_request(int fd, HttpRequest *request, HttpError *error);
static int utf8_valid(const unsigned char *s, size_t n);
static int send_all(int fd, const char *data, size_t len);
static void http_respond(int fd, const char *status, const char *content_type, const char *lang_status, const char *body, size_t body_len);
static void handle_http_client(int fd);

#define MAX_HEAD (64 * 1024)

#define MAX_BODY (2 * 1024 * 1024)

static void http_error_free(HttpRequest *request) {
    free(request->method);
    free(request->path);
    free(request->body);
    request->method = NULL;
    request->path = NULL;
    request->body = NULL;
    request->body_len = 0;
}

static const unsigned char *find_bytes(const unsigned char *haystack,
                                       size_t haystack_len,
                                       const unsigned char *needle,
                                       size_t needle_len) {
    if (needle_len == 0 || haystack_len < needle_len) return NULL;
    for (size_t i = 0; i + needle_len <= haystack_len; i++) {
        if (memcmp(haystack + i, needle, needle_len) == 0) {
            return haystack + i;
        }
    }
    return NULL;
}

static int read_http_request(int fd, HttpRequest *request, HttpError *error) {
    memset(request, 0, sizeof(*request));
    Buf buffer;
    buf_init(&buffer);
    unsigned char chunk[4096];
    const unsigned char marker[] = "\r\n\r\n";
    size_t header_end = (size_t)-1;

    for (;;) {
        const unsigned char *found =
            find_bytes((const unsigned char *)buffer.data, buffer.len, marker, 4);
        if (found) {
            header_end = (size_t)(found - (const unsigned char *)buffer.data);
            break;
        }
        if (buffer.len > MAX_HEAD) {
            error->status = "431 Request Header Fields Too Large";
            error->message = "request headers too large";
            buf_free(&buffer);
            return -1;
        }
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n == 0) {
            error->status = "400 Bad Request";
            error->message = "incomplete request";
            buf_free(&buffer);
            return -1;
        }
        if (n < 0) {
            error->status = "400 Bad Request";
            error->message = "could not read request";
            buf_free(&buffer);
            return -1;
        }
        buf_append_n(&buffer, (const char *)chunk, (size_t)n);
    }

    char *head = xmalloc(header_end + 1);
    memcpy(head, buffer.data, header_end);
    head[header_end] = '\0';

    char *line_end = strstr(head, "\r\n");
    if (!line_end) line_end = head + strlen(head);
    char saved = *line_end;
    *line_end = '\0';
    char *saveptr = NULL;
    char *method = strtok_r(head, " \t", &saveptr);
    char *path = strtok_r(NULL, " \t", &saveptr);
    char *version = strtok_r(NULL, " \t", &saveptr);
    if (!method) {
        error->status = "400 Bad Request";
        error->message = "missing method";
        free(head);
        buf_free(&buffer);
        return -1;
    }
    if (!path) {
        error->status = "400 Bad Request";
        error->message = "missing request path";
        free(head);
        buf_free(&buffer);
        return -1;
    }
    if (!version) {
        error->status = "400 Bad Request";
        error->message = "missing HTTP version";
        free(head);
        buf_free(&buffer);
        return -1;
    }
    if (strncmp(version, "HTTP/", 5) != 0) {
        error->status = "400 Bad Request";
        error->message = "unsupported HTTP version";
        free(head);
        buf_free(&buffer);
        return -1;
    }
    request->method = xstrdup(method);
    request->path = xstrdup(path);

    char *cursor = line_end + (saved ? 2 : 0);
    size_t content_length = 0;
    while (*cursor) {
        char *next = strstr(cursor, "\r\n");
        if (next) *next = '\0';
        char *colon = strchr(cursor, ':');
        if (colon) {
            *colon = '\0';
            char *name = cursor;
            char *value = colon + 1;
            while (*name && isspace((unsigned char)*name)) name++;
            char *name_end = name + strlen(name);
            while (name_end > name && isspace((unsigned char)name_end[-1])) {
                *--name_end = '\0';
            }
            if (strcasecmp(name, "content-length") == 0) {
                while (*value && isspace((unsigned char)*value)) value++;
                char *value_end = value + strlen(value);
                while (value_end > value &&
                       isspace((unsigned char)value_end[-1])) {
                    *--value_end = '\0';
                }
                if (*value == '\0') {
                    error->status = "400 Bad Request";
                    error->message = "invalid Content-Length header";
                    free(head);
                    buf_free(&buffer);
                    http_error_free(request);
                    return -1;
                }
                unsigned long long parsed = 0;
                for (char *p = value; *p; p++) {
                    if (*p < '0' || *p > '9' || parsed > (ULLONG_MAX - 9) / 10) {
                        error->status = "400 Bad Request";
                        error->message = "invalid Content-Length header";
                        free(head);
                        buf_free(&buffer);
                        http_error_free(request);
                        return -1;
                    }
                    parsed = parsed * 10 + (unsigned long long)(*p - '0');
                }
                content_length = (size_t)parsed;
            }
        }
        if (!next) break;
        cursor = next + 2;
    }
    free(head);

    if (content_length > MAX_BODY) {
        error->status = "413 Payload Too Large";
        error->message = "request body too large";
        buf_free(&buffer);
        http_error_free(request);
        return -1;
    }

    size_t body_start = header_end + 4;
    size_t initial = buffer.len > body_start ? buffer.len - body_start : 0;
    if (initial > content_length) initial = content_length;
    unsigned char *body = xmalloc(content_length ? content_length : 1);
    if (initial > 0) memcpy(body, buffer.data + body_start, initial);
    size_t body_len = initial;
    buf_free(&buffer);
    while (body_len < content_length) {
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n == 0) {
            error->status = "400 Bad Request";
            error->message = "incomplete request body";
            free(body);
            http_error_free(request);
            return -1;
        }
        if (n < 0) {
            error->status = "400 Bad Request";
            error->message = "could not read request body";
            free(body);
            http_error_free(request);
            return -1;
        }
        size_t take = (size_t)n;
        if (take > content_length - body_len) take = content_length - body_len;
        memcpy(body + body_len, chunk, take);
        body_len += take;
    }
    request->body = body;
    request->body_len = content_length;
    return 0;
}

static int utf8_valid(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = s[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t need;
        uint32_t cp;
        if (c < 0xC2) {
            return 0;
        } else if (c < 0xE0) {
            need = 1;
            cp = c & 0x1F;
        } else if (c < 0xF0) {
            need = 2;
            cp = c & 0x0F;
        } else if (c < 0xF5) {
            need = 3;
            cp = c & 0x07;
        } else {
            return 0;
        }
        if (i + need >= n) return 0;
        for (size_t k = 1; k <= need; k++) {
            unsigned char cc = s[i + k];
            if ((cc & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if ((need == 2 && cp < 0x800) || (need == 3 && cp < 0x10000)) return 0;
        if (cp >= 0xD800 && cp <= 0xDFFF) return 0;
        if (cp > 0x10FFFF) return 0;
        i += need + 1;
    }
    return 1;
}

static int send_all(int fd, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static void http_respond(int fd, const char *status, const char *content_type,
                         const char *lang_status, const char *body,
                         size_t body_len) {
    Buf head;
    buf_init(&head);
    buf_printf(&head,
               "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
               "Cache-Control: no-store\r\nConnection: close\r\n",
               status, content_type, body_len);
    if (lang_status) {
        buf_printf(&head, "X-Lang-Status: %s\r\n", lang_status);
    }
    buf_puts(&head, "\r\n");
    send_all(fd, buf_cstr(&head), head.len);
    if (body_len > 0) send_all(fd, body, body_len);
    buf_free(&head);
    shutdown(fd, SHUT_WR);
}

static const char ROOT_TEXT[] =
    "Chime — термінальний браузер (TUI).\n"
    "TUI browser: run ./chime ui\n"
    "\n"
    "Інтерфейс малюється в ANSI-терміналі з frontend.chmui;\n"
    "у каталозі немає вебсторінок, скриптів або стилів.\n"
    "\n"
    "Один кадр без ANSI: ./chime ui --dump\n"
    "API: POST /api/run, POST /api/score, GET /api/health, GET /api/ui\n";

static void handle_http_client(int fd) {
    struct timeval timeout;
    timeout.tv_sec = 10;
    timeout.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    HttpRequest request;
    HttpError error;
    error.status = "400 Bad Request";
    error.message = "incomplete request";
    if (read_http_request(fd, &request, &error) != 0) {
        Buf body;
        buf_init(&body);
        buf_printf(&body, "%s\n", error.message);
        http_respond(fd, error.status, "text/plain; charset=utf-8", NULL,
                     buf_cstr(&body), body.len);
        buf_free(&body);
        return;
    }

    char *query = strchr(request.path, '?');
    if (query) *query = '\0';
    const char *method = request.method;
    const char *path = request.path;

    if (strcmp(method, "GET") == 0 &&
        (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)) {
        http_respond(fd, "200 OK", "text/plain; charset=utf-8", NULL, ROOT_TEXT,
                     strlen(ROOT_TEXT));
    } else if (strcmp(method, "GET") == 0 &&
               strcmp(path, "/api/health") == 0) {
        http_respond(fd, "200 OK", "text/plain; charset=utf-8", NULL, "ok", 2);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/ui") == 0) {
        http_respond(fd, "200 OK", "text/plain; charset=utf-8", NULL, CHIME_UI,
                     strlen(CHIME_UI));
    } else if (strcmp(method, "GET") == 0 &&
               strcmp(path, "/favicon.ico") == 0) {
        http_respond(fd, "204 No Content", "image/x-icon", NULL, "", 0);
    } else if (strcmp(method, "POST") == 0 &&
               (strcmp(path, "/api/run") == 0 ||
                strcmp(path, "/api/score") == 0)) {
        if (!utf8_valid(request.body, request.body_len)) {
            const char *message = "request body must be valid UTF-8\n";
            http_respond(fd, "400 Bad Request", "text/plain; charset=utf-8",
                         NULL, message, strlen(message));
        } else {
            char *source = xmalloc(request.body_len + 1);
            memcpy(source, request.body, request.body_len);
            source[request.body_len] = '\0';
            Score score;
            Err err;
            int ok = chime_compile(source, &score, &err);
            free(source);
            if (strcmp(path, "/api/run") == 0) {
                Buf body;
                buf_init(&body);
                if (ok == 0) {
                    score_render_text(&score, &body);
                    http_respond(fd, "200 OK", "text/plain; charset=utf-8", "ok",
                                 buf_cstr(&body), body.len);
                    score_free(&score);
                } else {
                    buf_printf(&body, "Помилка Chime [рядок %d]: %s\n", err.line,
                               err.msg);
                    http_respond(fd, "200 OK", "text/plain; charset=utf-8",
                                 "error", buf_cstr(&body), body.len);
                }
                buf_free(&body);
            } else {
                Buf body;
                buf_init(&body);
                if (ok == 0) {
                    score_render_json(&score, &body);
                    buf_putc(&body, '\n');
                    http_respond(fd, "200 OK",
                                 "application/json; charset=utf-8", "ok",
                                 buf_cstr(&body), body.len);
                    score_free(&score);
                } else {
                    error_payload(&err, &body);
                    buf_putc(&body, '\n');
                    http_respond(fd, "200 OK",
                                 "application/json; charset=utf-8", "error",
                                 buf_cstr(&body), body.len);
                }
                buf_free(&body);
            }
        }
    } else if (strcmp(method, "GET") == 0 &&
               (strcmp(path, "/api/score") == 0 ||
                strcmp(path, "/api/run") == 0)) {
        const char *message = "method not allowed\n";
        http_respond(fd, "405 Method Not Allowed", "text/plain; charset=utf-8",
                     NULL, message, strlen(message));
    } else if (strcmp(method, "GET") == 0 || strcmp(method, "POST") == 0) {
        const char *message = "not found\n";
        http_respond(fd, "404 Not Found", "text/plain; charset=utf-8", NULL,
                     message, strlen(message));
    } else {
        const char *message = "method not allowed\n";
        http_respond(fd, "405 Method Not Allowed", "text/plain; charset=utf-8",
                     NULL, message, strlen(message));
    }
    http_error_free(&request);
}

int serve_http(int port) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) return -1;
    int reuse = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons((uint16_t)port);
    address.sin_addr.s_addr = htonl(0x7f000001UL);
    if (bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0) {
        close(listener);
        return -1;
    }
    if (listen(listener, 64) != 0) {
        close(listener);
        return -1;
    }
    for (;;) {
        int client = accept(listener, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR) continue;
            continue;
        }
        handle_http_client(client);
        close(client);
    }
    return 0;
}

