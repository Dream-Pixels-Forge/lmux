/* HTTP Server for SSE log streaming */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "lmux.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <errno.h>
#include <strings.h>
#include <sys/random.h>

/* Write the whole buffer, retrying short writes and EINTR. Returns 0 on
 * success, -1 once the peer is gone (callers just stop streaming). */
static int http_write_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    while (len > 0) {
        ssize_t w = send(fd, p, len, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += w;
        len -= (size_t)w;
    }
    return 0;
}

#define HTTP_MAX_CLIENTS 32
#define HTTP_BUFFER_SIZE 8192
/* N11 (ISS-0027): SSE streams are long-lived (one thread + one slot
 * each, held for the life of the connection). Cap concurrent SSE
 * streams well below HTTP_MAX_CLIENTS so a handful of forgotten
 * browser tabs cannot starve the short-lived /api/logs API. */
#define HTTP_MAX_SSE_CLIENTS 8

typedef struct {
    lmux_app *app;
    int listen_fd;
    int port;
    pthread_t thread_id;
    volatile bool running;
    int client_fds[HTTP_MAX_CLIENTS];
    pthread_mutex_t clients_lock;
    int sse_count; /* concurrent /api/logs/stream holders, under clients_lock */
    char token[65]; /* random per start; required on every request */
} http_server_t;

static http_server_t *g_http_server = NULL;

/* ISS-0008 RC5: the worker must know its slot so it can release it on
 * exit — without this every connection leaked a client_fds slot and the
 * 33rd connection wedged the server forever. */
typedef struct {
    http_server_t *server;
    int fd;
    int slot;
} http_client_arg_t;

/* Escape a string for safe inclusion in a JSON string value (ISS-0002:
 * log lines are untrusted input — a quote, backslash or control
 * character in any line must not be able to break the /api/logs
 * response or inject JSON). Mirrors log_json_escape in model.c. */
static size_t http_json_escape(const char *in, char *out, size_t cap) {
    size_t j = 0;
    for (const char *p = in; *p && j + 1 < cap; p++) {
        char c = *p;
        if (c == '"' || c == '\\') {
            if (j + 2 >= cap) break;
            out[j++] = '\\';
            out[j++] = c;
        } else if ((unsigned char)c < 0x20) {
            if (j + 6 >= cap) break;
            j += (size_t)snprintf(out + j, cap - j, "\\u%04x", (unsigned char)c);
        } else {
            out[j++] = c;
        }
    }
    out[j] = 0;
    return j;
}

/* Escaped length of a log line without materializing it — used to
 * fit the /api/logs window into the byte budget before emitting. */
static size_t http_json_escaped_len(const char *in) {
    size_t n = 0;
    for (const char *p = in; *p; p++) {
        char c = *p;
        if (c == '"' || c == '\\') n += 2;
        else if ((unsigned char)c < 0x20) n += 6;
        else n += 1;
    }
    return n;
}

static void http_send_response(int client_fd, int status, const char *content_type, const char *body) {
    char header[1024];
    int body_len = body ? strlen(body) : 0;
    snprintf(header, sizeof header,
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n",
        status,
        status == 200 ? "OK" : (status == 404 ? "Not Found" : "Internal Server Error"),
        content_type, body_len);
    http_write_all(client_fd, header, strlen(header));
    if (body) http_write_all(client_fd, body, body_len);
}

static void http_send_sse_header(int client_fd) {
    const char *header =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n"
        "\r\n";
    http_write_all(client_fd, header, strlen(header));
}

static void http_send_sse_event(int client_fd, const char *data) {
    /* ISS-0025: strip CR — log lines are untrusted input and callers only
     * strip LF, so a bare \r would split/smuggle SSE frames. */
    char buf[HTTP_BUFFER_SIZE];
    const size_t limit = sizeof buf - 2;          /* room for the "\n\n" */
    size_t pos = 6;
    memcpy(buf, "data: ", 6);
    for (const char *p = data; *p && pos < limit; p++) {
        if (*p == '\r' || *p == '\n') continue;  /* one event, one line */
        buf[pos++] = *p;
    }
    buf[pos++] = '\n';
    buf[pos++] = '\n';
    http_write_all(client_fd, buf, pos);
}

/* ---- Request gate --------------------------------------------------
 * The server is opt-in (lmux daemon --http-port N, or LMUX_HTTP_PORT) and
 * every request must:
 *   1. name a loopback host in its Host header. A web page cannot then
 *      reach it through DNS rebinding (evil.example resolving to 127.0.0.1
 *      still sends "Host: evil.example");
 *   2. carry the per-start token, as "Authorization: Bearer <token>" or
 *      "?token=<token>" (EventSource cannot set headers). Other local
 *      users can connect to 127.0.0.1 but cannot learn the token: it is
 *      only handed out over the owner-only Unix socket (http.info).
 */

/* Copy the value of header `name` (case-insensitive) into out. The
 * request is NUL-terminated; headers end at the first empty line. */
static bool http_header_value(const char *req, const char *name, char *out, size_t cap) {
    size_t nlen = strlen(name);
    const char *line = strstr(req, "\r\n");
    while (line && line[2] && !(line[2] == '\r' && line[3] == '\n')) {
        line += 2;
        if (strncasecmp(line, name, nlen) == 0 && line[nlen] == ':') {
            const char *v = line + nlen + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t n = 0;
            while (v[n] && v[n] != '\r' && v[n] != '\n') n++;
            while (n > 0 && (v[n - 1] == ' ' || v[n - 1] == '\t')) n--;
            if (n >= cap) return false;
            memcpy(out, v, n);
            out[n] = '\0';
            return true;
        }
        line = strstr(line, "\r\n");
    }
    return false;
}

static bool http_host_is_loopback(const char *host, int port) {
    char want[3][64];
    snprintf(want[0], sizeof want[0], "127.0.0.1:%d", port);
    snprintf(want[1], sizeof want[1], "localhost:%d", port);
    snprintf(want[2], sizeof want[2], "[::1]:%d", port);
    for (int i = 0; i < 3; i++) {
        if (strcasecmp(host, want[i]) == 0) return true;
        /* The same host without ":port" (some clients omit it). */
        size_t bare = (size_t)(strrchr(want[i], ':') - want[i]);
        if (strlen(host) == bare && strncasecmp(host, want[i], bare) == 0) return true;
    }
    return false;
}

static bool http_token_equal(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    unsigned char diff = (unsigned char)(la != lb);
    for (size_t i = 0; i < la && i < lb; i++) diff |= (unsigned char)(a[i] ^ b[i]);
    return diff == 0 && la > 0;
}

/* 0 = allowed; otherwise the HTTP status to answer with. */
static int http_check_request(const http_server_t *server, const char *req, const char *path) {
    char host[256];
    if (!http_header_value(req, "Host", host, sizeof host) ||
        !http_host_is_loopback(host, server->port))
        return 403;
    char auth[256];
    if (http_header_value(req, "Authorization", auth, sizeof auth) &&
        strncasecmp(auth, "Bearer ", 7) == 0 &&
        http_token_equal(auth + 7, server->token))
        return 0;
    const char *q = strchr(path, '?');
    while (q) {
        q++;
        if (strncmp(q, "token=", 6) == 0) {
            char given[128];
            size_t n = strcspn(q + 6, "&");
            if (n < sizeof given) {
                memcpy(given, q + 6, n);
                given[n] = '\0';
                if (http_token_equal(given, server->token)) return 0;
            }
        }
        q = strchr(q, '&');
    }
    return 401;
}

static void *http_client_thread(void *arg) {
    http_client_arg_t *carg = (http_client_arg_t *)arg;
    http_server_t *server = carg->server;
    int client_fd = carg->fd;
    int slot = carg->slot;
    free(carg);

    /* N11: set when this worker holds an SSE slot; released at done:.
     * Declared before the first `goto done` so it is never read
     * uninitialized on the early-exit paths. */
    bool holds_sse_slot = false;

    char buffer[HTTP_BUFFER_SIZE];
    ssize_t bytes_read = read(client_fd, buffer, sizeof(buffer) - 1);
    if (bytes_read <= 0) {
        goto done;
    }
    buffer[bytes_read] = '\0';

    /* Parse request line */
    char method[16], path[256], version[16];
    if (sscanf(buffer, "%15s %255s %15s", method, path, version) != 3) {
        http_send_response(client_fd, 400, "text/plain", "Bad Request");
        goto done;
    }

    int denied = http_check_request(server, buffer, path);
    if (denied == 403) {
        http_send_response(client_fd, 403, "text/plain",
            "Forbidden: Host must be 127.0.0.1, localhost or [::1]");
        goto done;
    }
    if (denied) {
        http_send_response(client_fd, 401, "text/plain",
            "Unauthorized: pass the token from `lmux http.info` as "
            "'Authorization: Bearer <token>' or ?token=<token>");
        goto done;
    }

    /* Handle /api/logs/stream endpoint */
    extern http_server_t *g_http_server;
    if (strcmp(path, "/api/logs/stream") == 0 || strncmp(path, "/api/logs/stream?", 17) == 0) {
        if (!g_http_server || !g_http_server->app) {
            http_send_response(client_fd, 500, "text/plain", "Server not initialized");
            goto done;
        }

        /* N11: cap concurrent SSE streams (fail with 503 + Retry-After
         * so well-behaved clients back off instead of spinning). */
        pthread_mutex_lock(&g_http_server->clients_lock);
        if (g_http_server->sse_count >= HTTP_MAX_SSE_CLIENTS) {
            pthread_mutex_unlock(&g_http_server->clients_lock);
            const char *body = "Too many SSE streams";
            char hdr[256];
            snprintf(hdr, sizeof hdr,
                "HTTP/1.1 503 Service Unavailable\r\n"
                "Content-Type: text/plain\r\n"
                "Content-Length: %zu\r\n"
                "Retry-After: 5\r\n"
                "Connection: close\r\n\r\n",
                strlen(body));
            http_write_all(client_fd, hdr, strlen(hdr));
            http_write_all(client_fd, body, strlen(body));
            goto done;
        }
        g_http_server->sse_count++;
        holds_sse_slot = true;
        pthread_mutex_unlock(&g_http_server->clients_lock);

        lmux_app *app = g_http_server->app;
        const char *log_path = lmux_app_get_log_file(app);

        /* Send SSE headers */
        extern void http_send_sse_header(int client_fd);
        http_send_sse_header(client_fd);

        /* Send initial keepalive */
        http_write_all(client_fd, ": keepalive\n\n", 13);

        /* If log file exists, send existing lines first */
        if (log_path && log_path[0]) {
            FILE *fp = fopen(log_path, "r");
            if (fp) {
                char line_buf[4096];
                while (fgets(line_buf, sizeof line_buf, fp)) {
                    size_t len = strlen(line_buf);
                    if (len > 0 && line_buf[len - 1] == '\n') line_buf[len - 1] = '\0';
                    extern void http_send_sse_event(int client_fd, const char *data);
                    http_send_sse_event(client_fd, line_buf);
                }
                fclose(fp);
            }
        }

        /* Tail the log file for new lines */
        if (log_path && log_path[0]) {
            FILE *fp = fopen(log_path, "r");
            if (fp) {
                /* Seek to end */
                fseek(fp, 0, SEEK_END);
                long last_pos = ftell(fp);

                extern http_server_t *g_http_server;
                time_t last_heartbeat = 0;   /* per connection, not shared */
                while (g_http_server && g_http_server->running) {
                    /* Check for new data */
                    fseek(fp, 0, SEEK_END);
                    long cur_pos = ftell(fp);
                    if (cur_pos > last_pos) {
                        fseek(fp, last_pos, SEEK_SET);
                        char line_buf[4096];
                        while (fgets(line_buf, sizeof line_buf, fp)) {
                            size_t len = strlen(line_buf);
                            if (len > 0 && line_buf[len - 1] == '\n') line_buf[len - 1] = '\0';
                            extern void http_send_sse_event(int client_fd, const char *data);
                            http_send_sse_event(client_fd, line_buf);
                        }
                        last_pos = ftell(fp);
                    } else if (cur_pos < last_pos) {
                        /* Log rotation detected - reopen */
                        fclose(fp);
                        fp = fopen(log_path, "r");
                        if (fp) {
                            fseek(fp, 0, SEEK_END);
                            last_pos = ftell(fp);
                        } else {
                            break;
                        }
                    }

                    /* Send heartbeat every 15 seconds */
                    time_t now = time(NULL);
                    if (now - last_heartbeat >= 15) {
                        if (http_write_all(client_fd, ": ping\n\n", 8) < 0) break;
                        last_heartbeat = now;
                    }

                    /* Check if client disconnected */
                    struct pollfd pfd;
                    pfd.fd = client_fd;
                    pfd.events = POLLHUP | POLLERR | POLLNVAL;
                    if (poll(&pfd, 1, 1000) > 0) {
                        break;
                    }
                }
                if (fp) fclose(fp);
            }
        }

        goto done; /* done: closes fd + releases slot */
    }
    /* Handle other endpoints */
    else if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        http_send_response(client_fd, 200, "text/html",
            "<html><body><h1>lmux HTTP log server</h1><p>Endpoints: /api/logs and /api/logs/stream (SSE). Each needs the token from <code>lmux http.info</code>.</p></body></html>");
    } else if (strncmp(path, "/api/logs", 9) == 0 && (path[9] == '\0' || path[9] == '?')) {
        extern http_server_t *g_http_server;
        if (!g_http_server || !g_http_server->app) {
            http_send_response(client_fd, 500, "text/plain", "Server not initialized");
        } else {
            lmux_app *app = g_http_server->app;
            const char *log_path = lmux_app_get_log_file(app);
            if (!log_path || !log_path[0]) {
                http_send_response(client_fd, 200, "application/json", "{\"lines\":[],\"message\":\"no log file configured\"}");
            } else {
                /* ISS-0014: honor ?limit= like the socket `logs` command
                 * (ISS-0007: default 200, clamp 1-1000 — non-positive
                 * falls back to the default, mirroring model.c). */
                int log_limit = 200;
                const char *q = strchr(path, '?');
                if (q) {
                    const char *lp = strstr(q, "limit=");
                    if (lp) {
                        int v = atoi(lp + 6);
                        if (v <= 0) v = 200;
                        if (v > 1000) v = 1000;
                        log_limit = v;
                    }
                }
                FILE *fp = fopen(log_path, "r");
                if (!fp) {
                    http_send_response(client_fd, 200, "application/json", "{\"lines\":[],\"message\":\"log file not found\"}");
                } else {
                    char line_buf[4096];
                    /* Tail ring: keep only the newest log_limit lines —
                     * the old code served the oldest 100. Bounded: at
                     * most log_limit entries held. */
                    char **ring = malloc(sizeof(char *) * (size_t)log_limit);
                    if (!ring) {
                        fclose(fp);
                        http_send_response(client_fd, 500, "text/plain", "Out of memory");
                        goto done;
                    }
                    int count = 0, start = 0;
                    while (fgets(line_buf, sizeof line_buf, fp)) {
                        size_t len = strlen(line_buf);
                        if (len > 0 && line_buf[len - 1] == '\n') line_buf[len - 1] = '\0';
                        char *dup = strdup(line_buf);
                        if (!dup) break;
                        if (count < log_limit) {
                            ring[count++] = dup;
                        } else {
                            free(ring[start]);
                            ring[start] = dup;
                            start = (start + 1) % log_limit;
                        }
                    }
                    fclose(fp);
                    /* ISS-0014: bound total bytes. Walk from the newest
                     * line backwards, accumulating escaped sizes (+3 for
                     * quotes/comma) until the ~60KB budget is spent; the
                     * oldest lines beyond it are dropped. The newest line
                     * is always kept, so the window is never empty when
                     * the file is not. fgets chunks cap lines at ~4KB, so
                     * a single line can never bust the 64KB response
                     * buffer on its own — response_too_large below is a
                     * defensive net that should be unreachable. */
                    int first = count > 0 ? count - 1 : 0;
                    {
                        size_t acc = 0;
                        for (int k = count - 1; k >= 0; k--) {
                            int ridx = (start + k) % log_limit;
                            size_t need = http_json_escaped_len(ring[ridx]) + 3;
                            if (k != count - 1 && acc + need > 60 * 1024) break;
                            acc += need;
                            first = k;
                        }
                    }
                    int n = count - first;
                    char *json = malloc(65536);
                    if (!json) {
                        for (int k = 0; k < count; k++) free(ring[(start + k) % log_limit]);
                        free(ring);
                        http_send_response(client_fd, 500, "text/plain", "Out of memory");
                        goto done;
                    }
                    size_t json_len = snprintf(json, 65536, "{\"ok\":true,\"lines\":[");
                    bool truncated = false;
                    for (int k = first; k < count; k++) {
                        int ridx = (start + k) % log_limit;
                        char escaped[8192];
                        http_json_escape(ring[ridx], escaped, sizeof escaped);
                        /* ISS-0005: never let json_len reach 65536 — once
                         * it does, `65536 - json_len` wraps and snprintf
                         * writes past the heap buffer. Stop and report
                         * instead. */
                        if (json_len + strlen(escaped) + 4 + 16 >= 65536) {
                            truncated = true;
                            break;
                        }
                        if (k > first) json_len += snprintf(json + json_len, 65536 - json_len, ",");
                        json_len += snprintf(json + json_len, 65536 - json_len, "\"%s\"", escaped);
                    }
                    for (int k = 0; k < count; k++) free(ring[(start + k) % log_limit]);
                    free(ring);
                    if (truncated) {
                        http_send_response(client_fd, 200, "application/json", "{\"ok\":false,\"error\":{\"code\":\"response_too_large\"}}");
                    } else {
                        json_len += snprintf(json + json_len, 65536 - json_len, "],\"count\":%d}", n);
                        http_send_response(client_fd, 200, "application/json", json);
                    }
                    free(json);
            }
            }
        }
        } else {
            http_send_response(client_fd, 404, "text/plain", "Not Found");
        }

done:
    /* ISS-0008 RC5: release the slot on EVERY exit path so the server
     * never wedges. Close first, then free the slot under the lock. */
    close(client_fd);
    if (server && slot >= 0 && slot < HTTP_MAX_CLIENTS) {
        pthread_mutex_lock(&server->clients_lock);
        if (server->client_fds[slot] == client_fd) {
            server->client_fds[slot] = -1;
        }
        /* N11: release the SSE stream hold on the same path. */
        if (holds_sse_slot && server->sse_count > 0) {
            server->sse_count--;
            holds_sse_slot = false;
        }
        pthread_mutex_unlock(&server->clients_lock);
    }
    return NULL;
}

    static void *http_server_thread(void *arg)
    {
        http_server_t *server = (http_server_t *)arg;
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);

        while (server->running) {
            int client_fd = accept(server->listen_fd, (struct sockaddr *)&client_addr, &client_len);
            if (client_fd < 0) {
                if (!server->running) break;
                continue;
            }

            pthread_mutex_lock(&server->clients_lock);
            int slot = -1;
            for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
                if (server->client_fds[i] < 0) {
                    slot = i;
                    server->client_fds[i] = client_fd;
                    break;
                }
            }
            pthread_mutex_unlock(&server->clients_lock);

            if (slot == -1) {
                close(client_fd);
                continue;
            }

            http_client_arg_t *carg = malloc(sizeof(http_client_arg_t));
            if (!carg) {
                pthread_mutex_lock(&server->clients_lock);
                server->client_fds[slot] = -1;
                pthread_mutex_unlock(&server->clients_lock);
                close(client_fd);
                continue;
            }
            carg->server = server;
            carg->fd = client_fd;
            carg->slot = slot;
            pthread_t tid;
            pthread_create(&tid, NULL, http_client_thread, carg);
            pthread_detach(tid);
        }
        return NULL;
    }

    int lmux_http_server_start(lmux_app *app, int port)
    {
        if (g_http_server) {
            return -1; /* Already running */
        }
        if (port <= 0 || port > 65535) {
            return -1;
        }

        http_server_t *server = calloc(1, sizeof(http_server_t));
        if (!server) {
            return -1;
        }

        server->app = app;
        server->port = port;
        unsigned char raw[32];
        if (getrandom(raw, sizeof raw, 0) != (ssize_t)sizeof raw) {
            free(server);
            return -1;   /* never serve with a guessable token */
        }
        for (size_t i = 0; i < sizeof raw; i++)
            snprintf(server->token + 2 * i, 3, "%02x", raw[i]);
        server->running = true;
        server->listen_fd = -1;
        /* calloc() zeroes client_fds, but 0 is a valid fd number — the
         * accept loop looks for slots < 0, so without this every
         * connection is dropped (and stop() would close fd 0). */
        for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
            server->client_fds[i] = -1;
        }

        int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd < 0) {
            free(server);
            return -1;
        }

        int opt = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        /* ISS-0002: bind the loopback interface (127.0.0.1) only. The
         * daemon's Unix socket already assumes local-only clients
         * (SO_PEERCRED UID check); exposing the log stream on every
         * interface with no auth would leak logs to the whole network. */
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            close(listen_fd);
            free(server);
            return -1;
        }

        if (listen(listen_fd, 10) < 0) {
            close(listen_fd);
            free(server);
            return -1;
        }

        server->listen_fd = listen_fd;

        pthread_mutex_init(&server->clients_lock, NULL);

        if (pthread_create(&server->thread_id, NULL, http_server_thread, server) != 0) {
            close(listen_fd);
            pthread_mutex_destroy(&server->clients_lock);
            free(server);
            return -1;
        }

        g_http_server = server;
        return 0;
    }

    void lmux_http_server_stop(void)
    {
        if (!g_http_server) {
            return;
        }

        g_http_server->running = false;

        if (g_http_server->listen_fd >= 0) {
            /* ISS-0011/ISS-0012: shutdown() first — close() alone does
             * not wake a thread blocked in accept(), so the join below
             * would hang forever (daemon ignores SIGTERM). shutdown()
             * forces the pending accept() to fail so the loop sees
             * running == false and exits. */
            shutdown(g_http_server->listen_fd, SHUT_RDWR);
            close(g_http_server->listen_fd);
            g_http_server->listen_fd = -1;
        }

        pthread_join(g_http_server->thread_id, NULL);

        /* ISS-0011: wake workers WITHOUT closing their fds. Each
         * worker owns close() of its fd at its `done:` label; closing
         * here as well double-closes the fd number (which the kernel
         * may already have recycled for another thread). shutdown()
         * only unblocks the worker's read()/poll() — the fd number
         * stays valid until the worker itself closes it. */
        pthread_mutex_lock(&g_http_server->clients_lock);
        for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
            if (g_http_server->client_fds[i] >= 0) {
                shutdown(g_http_server->client_fds[i], SHUT_RDWR);
            }
        }
        pthread_mutex_unlock(&g_http_server->clients_lock);

        /* Wait (bounded) for every worker to close its fd and release
         * its slot. Only after all slots are clear is it safe to free
         * the server: workers touch server->clients_lock on their way
         * out, so freeing earlier is a use-after-free. */
        for (int waited = 0; waited < 500; waited++) {
            int busy = 0;
            pthread_mutex_lock(&g_http_server->clients_lock);
            for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
                if (g_http_server->client_fds[i] >= 0) {
                    busy = 1;
                    break;
                }
            }
            pthread_mutex_unlock(&g_http_server->clients_lock);
            if (!busy) break;
            struct timespec ts = {0, 10 * 1000 * 1000L};
            nanosleep(&ts, NULL);
        }

        /* Stragglers that ignored shutdown (should be none): close
         * here now that no new workers can appear (accept thread is
         * joined) and remaining ones are being torn down anyway. */
        pthread_mutex_lock(&g_http_server->clients_lock);
        for (int i = 0; i < HTTP_MAX_CLIENTS; i++) {
            if (g_http_server->client_fds[i] >= 0) {
                close(g_http_server->client_fds[i]);
                g_http_server->client_fds[i] = -1;
            }
        }
        pthread_mutex_unlock(&g_http_server->clients_lock);

        pthread_mutex_destroy(&g_http_server->clients_lock);
        free(g_http_server);
        g_http_server = NULL;
    }

    int lmux_http_server_port(void)
    {
        return g_http_server ? g_http_server->port : 0;
    }

    const char *lmux_http_server_token(void)
    {
        return g_http_server ? g_http_server->token : NULL;
    }
