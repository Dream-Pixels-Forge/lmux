/*
 * server.c - Unix domain socket JSON protocol server for lmux.
 *
 * Listens on a Unix domain socket (stream). Each connection reads one
 * newline-delimited JSON request, dispatches it through
 * lmux_dispatch_json, and writes the JSON response. After responding,
 * the connection is closed (one-shot per the lmux protocol contract).
 *
 * This file is a portable C implementation that works on any POSIX
 * system with standard sockets. No GLib, no libevent — a blocking
 * accept loop that the host (GTK app or headless CLI) can either
 * run in a dedicated thread or integrate via lmux_app_tick.
 *
 * Protocol:
 *   Request:  {"cmd":"<name>","args":{...}}\n
 *   Response: {"ok":true,"result":...}\n
 *
 * Build:
 *   cc -c server.c -I../include -o server.o
 */

#define _GNU_SOURCE      /* SO_PEERCRED, struct ucred */
#define _POSIX_C_SOURCE 200809L

#include "lmux.h"
#include "lmux_json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/ioctl.h>
#include <stdint.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <poll.h>
#include <pwd.h>
#include <time.h>

/* Maximum request body we accept (including newline). */
#define LMUX_MAX_REQUEST 65536

/* Rate limiting constants */
#define RATE_LIMIT_MAX_REQUESTS 1000   /* Max requests per window */
#define RATE_LIMIT_WINDOW_SECONDS 60   /* Window duration in seconds */

/* ------------------------------------------------------------------ */
/* Rate limiting: token bucket per UID                                 */
/* ------------------------------------------------------------------ */
typedef struct {
    uid_t uid;
    int   tokens;
    time_t window_start;
} rate_limit_entry;

/* Simple rate limiter: track requests per UID */
static rate_limit_entry rate_limit_table[64] = {0};
static int rate_limit_count = 0;

/* Guards rate_limit_table / rate_limit_count.
 *
 * check_rate_limit() is reached from verify_socket_credentials(), which runs
 * on a detached thread per accepted connection, so the lookup below is a
 * shared read-modify-write.  Without this lock, `rate_limit_count++` can lose
 * an update: two threads read the same value, both pass the bounds check, and
 * both write the same slot while the counter advances only once.  That leaks
 * a UID from the table and skews the fill count.
 */
static pthread_mutex_t rate_limit_lock = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------------ */
/* Test seam                                                          */
/*                                                                     */
/* check_rate_limit() is static, so unit tests cannot reach it. These
 * wrappers expose it for tests/test_server_rate_limit.c without changing
 * production behaviour: they compile only under LMUX_TEST_RATE_LIMIT. */
/* ------------------------------------------------------------------ */
#ifdef LMUX_TEST_RATE_LIMIT

static int check_rate_limit(uid_t uid); /* defined below; forward decl for the seam */

int lmux_test_check_rate_limit(uid_t uid) {
    return check_rate_limit(uid);
}

int lmux_test_rate_limit_count(void) {
    return rate_limit_count;
}

int lmux_test_rate_limit_capacity(void) {
    return (int)(sizeof rate_limit_table / sizeof rate_limit_table[0]);
}

/* Reset the table so each test starts from a known state. */
void lmux_test_rate_limit_reset(void) {
    memset(rate_limit_table, 0, sizeof rate_limit_table);
    rate_limit_count = 0;
}

/* Count slots that actually hold an entry, independent of the shared
 * index.  If the index and the contents disagree, an increment was lost. */
int lmux_test_rate_limit_occupied(void) {
    int n = 0;
    for (size_t i = 0; i < sizeof rate_limit_table / sizeof rate_limit_table[0]; i++)
        if (rate_limit_table[i].uid != 0)
            n++;
    return n;
}

#endif /* LMUX_TEST_RATE_LIMIT */

/**
 * Check if a request from the given UID is allowed under rate limits.
 * Uses a sliding window counter approach.
 * 
 * @param uid  The UID of the requesting process.
 * @return 0 if allowed, -1 if rate limit exceeded.
 */
static int check_rate_limit(uid_t uid) {
    time_t now = time(NULL);
    int result = -1;   /* fail closed unless a path allows the request */

    pthread_mutex_lock(&rate_limit_lock);

    /* Find existing entry or create new one */
    for (int i = 0; i < rate_limit_count; i++) {
        if (rate_limit_table[i].uid == uid) {
            /* Reset window if expired */
            if (now - rate_limit_table[i].window_start >= RATE_LIMIT_WINDOW_SECONDS) {
                rate_limit_table[i].tokens = RATE_LIMIT_MAX_REQUESTS - 1;
                rate_limit_table[i].window_start = now;
                result = 0;
            } else if (rate_limit_table[i].tokens > 0) {
                rate_limit_table[i].tokens--;
                result = 0;
            } /* else: exhausted, keep result = -1 */
            goto done;
        }
    }

    /* Create new entry if table not full */
    if (rate_limit_count < 64) {
        rate_limit_table[rate_limit_count].uid = uid;
        rate_limit_table[rate_limit_count].tokens = RATE_LIMIT_MAX_REQUESTS - 1;
        rate_limit_table[rate_limit_count].window_start = now;
        rate_limit_count++;
        result = 0;
        goto done;
    }

    /* Table full, deny to prevent untracked abuse (fail closed) */
    lmux_log(LMUX_LOG_WARN, "server: rate limit table full, denying UID %u", uid);
    result = -1;

done:
    pthread_mutex_unlock(&rate_limit_lock);
    return result;
}

/* ------------------------------------------------------------------ */
/* Socket authentication: verify client credentials                    */
/* ------------------------------------------------------------------ */
/**
 * Verify that the connected client has the same UID as the server owner.
 * This prevents other users on the same system from accessing the socket.
 * 
 * @param client_fd  File descriptor of the connected client socket.
 * @return 0 if authentication succeeds, -1 if auth fails, -2 if rate limited.
 */
/* The pid of the client this thread serves (SO_PEERCRED), 0 if unknown. */
__thread pid_t lmux_tl_peer_pid = 0;

static int verify_socket_credentials(int client_fd) {
    struct ucred cred;
    socklen_t len = sizeof(cred);
    
    if (getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) < 0) {
        lmux_log(LMUX_LOG_ERROR, "server: getsockopt(SO_PEERCRED) failed: %s", strerror(errno));
        return -1;
    }
    
    /* Compare against the daemon's own effective UID rather than the
     * socket file's owner: stat()ing the path is a second lookup that
     * can be raced (the file swapped or re-owned between bind and now),
     * while our own UID cannot change underneath us. */
    uid_t expected_uid = geteuid();
    
    lmux_log(LMUX_LOG_DEBUG, "server: client UID=%u, daemon UID=%u", cred.uid, expected_uid);
    lmux_tl_peer_pid = cred.pid;   /* this connection's thread: see approval.answer */
    
    if (cred.uid != expected_uid) {
        lmux_log(LMUX_LOG_WARN, "server: rejected connection from UID %u (expected %u)", 
                 cred.uid, expected_uid);
        return -1;
    }
    
    /* Check rate limit for this UID */
    if (check_rate_limit(cred.uid) < 0) {
        lmux_log(LMUX_LOG_WARN, "server: rate limit exceeded for UID %u", cred.uid);
        return -2;
    }
    
    return 0;
}

/* ------------------------------------------------------------------ */
/* Control mode (ISS-0029, tmux -C compatible subset)                 */
/*                                                                     */
/* When the first request on a connection is control.attach, the      */
/* connection stays open: every command line is dispatched through    */
/* lmux_dispatch_json() (the single dispatcher) and framed as        */
/* %begin/payload/%end (or %error on failure). Async notifications    */
/* from lmux_control_notify() stream between blocks. One-shot JSON    */
/* clients are untouched (byte-identical path below).                 */
/* ------------------------------------------------------------------ */

/* Extract the "cmd" value from a JSON request line. Returns true on
 * success with the command name in `out`. */
static bool control_extract_cmd(const char *line, char *out, size_t cap) {
    /* Same rule as the dispatcher: only the request's own top-level "cmd"
     * counts, never one nested in args or embedded in a string value. */
    const char *v = lmux_json_find_toplevel_key(line, "cmd", NULL);
    return v && lmux_json_decode_string(v, out, cap) && out[0];
}

/* pane.attach: the reply carries the view pty master as SCM_RIGHTS
 * ancillary data on its first byte (Linux fd passing). */
static bool request_is_pane_attach(const char *line) {
    char cmd[128] = {0};
    return control_extract_cmd(line, cmd, sizeof cmd) &&
           strcmp(cmd, "pane.attach") == 0;
}

/* pane.attach {pane_id, mode:"stream"}: for a client that cannot receive
 * an fd, such as one at the far end of an SSH-forwarded socket (Phase 5,
 * THREAT-MODEL.md T13). The connection itself carries the view: after
 * the JSON reply line, the daemon writes the pane's output as raw bytes,
 * and reads frames from the client:
 *   'D' u32 len (big-endian) <len bytes>   keys for the pane (len <= 64 KiB)
 *   'R' u16 cols u16 rows (big-endian)     the client's terminal size
 * Anything else ends the attach. It ends too when either side closes,
 * when another view attaches to the pane, or when the daemon stops. */
static bool request_wants_stream(const char *line) {
    char mode[16] = {0};
    const char *args = lmux_json_find_toplevel_key(line, "args", NULL);
    return args && *args == '{' &&
           lmux_json_extract_string(args, "mode", mode, sizeof mode) &&
           strcmp(mode, "stream") == 0;
}

static int write_all_fd(int fd, const char *buf, size_t len, bool is_socket) {
    while (len) {
        ssize_t w = is_socket ? send(fd, buf, len, MSG_NOSIGNAL) : write(fd, buf, len);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pf = {.fd = fd, .events = POLLOUT};
            if (poll(&pf, 1, 5000) <= 0) return -1; /* a stuck reader: give up */
            continue;
        }
        if (w <= 0) return -1;
        buf += w;
        len -= (size_t)w;
    }
    return 0;
}

#define STREAM_MAX_FRAME 65536

static void serve_pane_stream(lmux_app *app, int fd, int m) {
    static const size_t cap = STREAM_MAX_FRAME + 5;
    unsigned char *in = malloc(cap);
    char out[16384];
    size_t have = 0;
    fcntl(m, F_SETFL, fcntl(m, F_GETFL, 0) | O_NONBLOCK);
    while (in && lmux_app_is_running(app)) {
        struct pollfd pf[2] = {{.fd = fd, .events = POLLIN}, {.fd = m, .events = POLLIN}};
        int pr = poll(pf, 2, 250);
        if (pr < 0 && errno == EINTR) continue;
        if (pr < 0) break;
        if (pf[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t r = read(m, out, sizeof out);
            if (r > 0) {
                if (write_all_fd(fd, out, (size_t)r, true) != 0) break;
            } else if (r == 0 || (errno != EAGAIN && errno != EINTR)) {
                break; /* the view was replaced or the pane is gone */
            }
        }
        if (pf[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t r = recv(fd, in + have, cap - have, 0);
            if (r == 0) break;
            if (r < 0) {
                if (errno == EAGAIN || errno == EINTR) continue;
                break;
            }
            have += (size_t)r;
            size_t at = 0;
            bool bad = false;
            while (have - at >= 5) {
                unsigned char *f = in + at;
                if (f[0] == 'D') {
                    uint32_t len = ((uint32_t)f[1] << 24) | ((uint32_t)f[2] << 16) |
                                   ((uint32_t)f[3] << 8) | f[4];
                    if (len > STREAM_MAX_FRAME) { bad = true; break; }
                    if (have - at < 5 + (size_t)len) break;
                    if (len && write_all_fd(m, (const char *)f + 5, len, false) != 0) {
                        bad = true;
                        break;
                    }
                    at += 5 + len;
                } else if (f[0] == 'R') {
                    struct winsize w;
                    memset(&w, 0, sizeof w);
                    w.ws_col = (unsigned short)((f[1] << 8) | f[2]);
                    w.ws_row = (unsigned short)((f[3] << 8) | f[4]);
                    if (w.ws_col && w.ws_row) ioctl(m, TIOCSWINSZ, &w);
                    at += 5;
                } else {
                    bad = true;
                    break;
                }
            }
            if (bad) break;
            memmove(in, in + at, have - at);
            have -= at;
        }
    }
    free(in);
    close(m);   /* the daemon sees EOF on the view and detaches it */
    shutdown(fd, SHUT_RDWR);
    close(fd);
}

static void serve_pane_attach(lmux_app *app, int fd, const char *line) {
    int pty_fd = -1;
    char *response = lmux_pane_attach_json(app, line, &pty_fd);
    lmux_metrics_inc_requests(app);
    if (!response) {
        if (pty_fd >= 0) close(pty_fd);
        close(fd);
        return;
    }
    if (request_wants_stream(line)) {
        /* Same view, carried by this connection instead of an fd. */
        const char *tag = "\"transport\":\"scm_rights\"";
        char *t = strstr(response, tag);
        size_t rlen = strlen(response);
        char *reply = malloc(rlen + 16);
        if (reply) {
            if (t) {
                size_t pre = (size_t)(t - response);
                snprintf(reply, rlen + 16, "%.*s\"transport\":\"stream\"%s\n", (int)pre,
                         response, t + strlen(tag));
            } else {
                snprintf(reply, rlen + 16, "%s\n", response);
            }
        }
        bool ok = reply && write_all_fd(fd, reply, strlen(reply), true) == 0;
        free(reply);
        free(response);
        if (ok && pty_fd >= 0) {
            serve_pane_stream(app, fd, pty_fd);
            return;
        }
        if (pty_fd >= 0) close(pty_fd);
        close(fd);
        return;
    }
    size_t rlen = strlen(response);
    char *msg = malloc(rlen + 2);
    if (msg) {
        memcpy(msg, response, rlen);
        msg[rlen] = '\n';
        msg[rlen + 1] = 0;
        struct iovec iov = {.iov_base = msg, .iov_len = rlen + 1};
        union {
            char buf[CMSG_SPACE(sizeof(int))];
            struct cmsghdr align;
        } ctl;
        struct msghdr mh;
        memset(&mh, 0, sizeof mh);
        memset(&ctl, 0, sizeof ctl);
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        if (pty_fd >= 0) {
            mh.msg_control = ctl.buf;
            mh.msg_controllen = sizeof ctl.buf;
            struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cm), &pty_fd, sizeof(int));
        }
        ssize_t w = sendmsg(fd, &mh, MSG_NOSIGNAL);
        if (w >= 0 && (size_t)w < rlen + 1) {
            /* Ancillary data went with the first chunk; finish the line. */
            ssize_t _w = send(fd, msg + w, rlen + 1 - (size_t)w, MSG_NOSIGNAL);
            (void)_w;
        }
        free(msg);
    }
    /* The client now holds its own copy of the master (or never got one, in
     * which case the daemon sees EOF on the view and detaches it). */
    if (pty_fd >= 0) close(pty_fd);
    free(response);
    shutdown(fd, SHUT_WR);
    close(fd);
}

static bool control_is_attach(const char *line) {
    char cmd[128] = {0};
    return control_extract_cmd(line, cmd, sizeof cmd) &&
           strcmp(cmd, "control.attach") == 0;
}

/* Best-effort write of a line + newline. Returns 0 on success, -1 when
 * the client is gone. MSG_NOSIGNAL: the daemon ignores SIGPIPE, but
 * tick-mode embedders may not. */
static int control_write_line(int fd, const char *line) {
    size_t len = strlen(line);
    ssize_t w = send(fd, line, len, MSG_NOSIGNAL);
    if (w != (ssize_t)len) return -1;
    w = send(fd, "\n", 1, MSG_NOSIGNAL);
    return w == 1 ? 0 : -1;
}

/* Flush queued async lines to the client. Returns 0 while alive. */
static int control_flush_pending(int slot, int fd) {
    char *lines[64];
    for (;;) {
        size_t n = lmux_control_pop_pending(slot, lines, 64);
        if (n == 0) return 0;
        for (size_t i = 0; i < n; i++) {
            int rc = control_write_line(fd, lines[i]);
            free(lines[i]);
            if (rc != 0) {
                for (size_t k = i + 1; k < n; k++) free(lines[k]);
                return -1;
            }
        }
    }
}

/* Read one newline-terminated line, flushing async notifications while
 * idle. Returns length (>0) on success, 0 on timeout-budget exhaustion
 * without data (caller loops), -1 on disconnect/error. */
static ssize_t control_read_line(int slot, int fd, char *buf, size_t cap) {
    size_t total = 0;
    for (;;) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        int pr = poll(&pfd, 1, 100);
        if (pr < 0) return -1;
        if (pr == 0) {
            /* Idle: stream async notifications while waiting. */
            if (control_flush_pending(slot, fd) != 0) return -1;
            continue;
        }
        if (!(pfd.revents & POLLIN)) {
            if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) return -1;
            continue;
        }
        char c;
        ssize_t r = recv(fd, &c, 1, 0);
        if (r <= 0) return -1;
        if (c == '\n') {
            while (total > 0 && (buf[total - 1] == '\r')) total--;
            buf[total] = 0;
            return (ssize_t)total;
        }
        if (total + 1 < cap) buf[total++] = c;
        /* Over-long lines are truncated (request cap is 64KB; the line
         * buffer here is the same size, so truncation only clips the
         * excess before dispatch rejects it). */
    }
}

/* Handle one framed command inside a control session. */
static int control_run_command(lmux_app *app, int slot, int fd,
                               const char *line, unsigned seq) {
    char guard[64];
    long epoch = (long)time(NULL);

    lmux_control_begin_block(slot);
    char *response = lmux_dispatch_json(app, line);
    lmux_metrics_inc_requests(app);

    const char *kind = (response && strstr(response, "\"ok\":false"))
                       ? "error" : "end";
    lmux_control_format_guard(guard, sizeof guard, "begin", epoch, seq);
    int rc = control_write_line(fd, guard);
    if (rc == 0 && response) rc = control_write_line(fd, response);
    if (rc == 0) {
        lmux_control_format_guard(guard, sizeof guard, kind, epoch, seq);
        rc = control_write_line(fd, guard);
    }
    free(response);
    lmux_control_end_block(slot);
    if (rc != 0) return -1;
    /* Deferred notifications (arrived mid-block) flush right after %end,
     * mirroring tmux's guard_depth flush. */
    return control_flush_pending(slot, fd);
}

/* Persistent control session. `first_line` is the control.attach request
 * already read by serve_client(). Closes fd on return. Runs on the
 * connection's thread (threaded mode). In tick mode this blocks the host
 * loop while attached — the headless daemon (threaded) is the supported
 * control-mode host for v1. */
static void serve_control_client(lmux_app *app, int fd,
                                 const char *first_line) {
    int slot = lmux_control_register();
    if (slot < 0) {
        const char *err = "{\"ok\":false,\"error\":{\"code\":\"busy\",\"message\":\"no control slots\"}}";
        ssize_t _w = send(fd, err, strlen(err), MSG_NOSIGNAL);
        (void)_w;
        close(fd);
        return;
    }
    lmux_control_set_thread_slot(slot);

    char line[LMUX_MAX_REQUEST];
    unsigned seq = 0;

    seq++;
    if (control_run_command(app, slot, fd, first_line, seq) != 0)
        goto out;
    for (;;) {
        ssize_t n = control_read_line(slot, fd, line, sizeof line);
        if (n < 0) break;   /* disconnect */
        if (n == 0) continue; /* blank line: ignore */
        /* Skip leading whitespace; ignore empty lines. */
        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) continue;
        seq++;
        if (control_run_command(app, slot, fd, p, seq) != 0) break;
    }

out:
    lmux_control_set_thread_slot(-1);
    lmux_wait_points_unregister_slot(app, slot);
    lmux_control_unregister(slot);
    close(fd);
}

/* ------------------------------------------------------------------ */
/* Internal: accept and serve one client connection.                   */
/* ------------------------------------------------------------------ */
static void serve_client(lmux_app *app, int client_fd) {
    /* Track connection */
    lmux_metrics_inc_connections(app);

    /* Authenticate the client before processing any request */
    int auth_rc = verify_socket_credentials(client_fd);
    if (auth_rc < 0) {
        lmux_metrics_inc_errors(app);
        const char *err;
        if (auth_rc == -2) {
            err = "{\"ok\":false,\"error\":{\"type\":\"urn:lmux:rate-limited\",\"title\":\"Rate Limited\",\"code\":\"rate_limited\",\"detail\":\"rate limit exceeded, try again later\",\"trace_id\":\"null\"}}\n";
        } else {
            err = "{\"ok\":false,\"error\":{\"type\":\"urn:lmux:auth-failed\",\"title\":\"Authentication Failed\",\"code\":\"auth_failed\",\"detail\":\"authentication failed: UID mismatch\",\"trace_id\":\"null\"}}\n";
        }
        ssize_t _w = write(client_fd, err, strlen(err)); (void)_w;
        close(client_fd);
        return;
    }
    
    char buf[LMUX_MAX_REQUEST];
    size_t total = 0;
    bool got_newline = false;
    /* Loop reads until newline found or buffer full */
    while (total < sizeof buf - 1 && !got_newline) {
        struct pollfd pfd = {.fd = client_fd, .events = POLLIN, .revents = 0};
        int pr = poll(&pfd, 1, 5000);  /* 5s timeout */
        if (pr <= 0) break;
        ssize_t nr = read(client_fd, buf + total, sizeof buf - 1 - total);
        if (nr <= 0) break;
        for (ssize_t i = 0; i < nr; i++) {
            if (buf[total + i] == '\n') {
                got_newline = true;
                total += (size_t)i;
                break;
            }
        }
        if (!got_newline) total += (size_t)nr;
    }
    if (total == 0) {
        close(client_fd);
        return;
    }
    buf[total] = 0;

    /* Strip trailing newline(s). */
    while (total > 0 && (buf[total - 1] == '\n' || buf[total - 1] == '\r')) {
        buf[--total] = 0;
    }

    /* Basic request validation: must start with '{' (JSON object). */
    const char *p = buf;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '{') {
        lmux_metrics_inc_errors(app);
        const char *err = "{\"ok\":false,\"error\":{\"type\":\"urn:lmux:invalid-request\",\"title\":\"Invalid Request\",\"code\":\"invalid_request\",\"detail\":\"request must be a JSON object\",\"trace_id\":\"null\"}}\n";
        ssize_t _w = write(client_fd, err, strlen(err)); (void)_w;
        close(client_fd);
        return;
    }

    /* Dispatch. */
    /* ISS-0029: control.attach upgrades this connection to a persistent,
     * %framed control session. serve_control_client() owns fd from here. */
    if (control_is_attach(p)) {
        serve_control_client(app, client_fd, p);
        return;
    }
    if (request_is_pane_attach(p)) {
        serve_pane_attach(app, client_fd, p);
        return;
    }
    char *response = lmux_dispatch_json(app, buf);
    lmux_metrics_inc_requests(app);

    /* Check for event streaming response. */
    /* Parse the reply's own fields rather than pattern-matching its text:
     * a token-aware lookup cannot be fooled by user text inside a value. */
    char stream_kind[16] = {0};
    int is_events = response &&
        lmux_json_extract_string(response, "stream", stream_kind, sizeof stream_kind) &&
        strcmp(stream_kind, "events") == 0;
    char name_filter[128] = {0}, cat_filter[128] = {0};
    /* Each subscriber reads the replay ring through its own cursor: start
     * after everything already published, or after an explicit after_seq. */
    uint64_t ev_cursor = lmux_app_event_seq(app);
    if (is_events) {
        const char *as = lmux_json_find_key(response, "after_seq");
        if (as && *as >= '0' && *as <= '9') ev_cursor = strtoull(as, NULL, 10);
        lmux_json_extract_string(response, "name_filter", name_filter, sizeof name_filter);
        lmux_json_extract_string(response, "category_filter", cat_filter, sizeof cat_filter);
    }

    /* Write response + newline. */
    if (response) {
        size_t rlen = strlen(response);
        ssize_t ignored;
        ignored = write(client_fd, response, rlen);
        ignored = write(client_fd, "\n", 1);
        (void)ignored;

        /* Signal EOF to client so recv() returns 0 and the client's
         * read loop terminates immediately instead of waiting for
         * close() to propagate through the kernel.  Skip this for
         * event-streaming connections which must stay open. */
        if (!is_events) {
            shutdown(client_fd, SHUT_WR);
        }

        /* If events command, keep connection open and stream events. */
        if (is_events) {
            free(response);
            response = NULL;

            /* Send ack frame */
            char ack[2048];
            snprintf(ack, sizeof ack,
                "{\"type\":\"ack\",\"protocol\":\"lmux-events\",\"version\":1,"
                "\"boot_id\":\"%s\",\"heartbeat_interval_seconds\":15,"
                "\"latest_seq\":%llu}\n",
                lmux_app_boot_id(app), (unsigned long long)lmux_app_event_seq(app));
            { ssize_t _w = write(client_fd, ack, strlen(ack)); (void)_w; }

            /* Set non-blocking */
            int flags = fcntl(client_fd, F_GETFL, 0);
            fcntl(client_fd, F_SETFL, flags | O_NONBLOCK);

            time_t last_heartbeat = time(NULL);

            while (lmux_app_is_running(app)) {
                struct pollfd pfds[1] = {{.fd = client_fd, .events = POLLIN}};
                int pr = poll(pfds, 1, 100);
                if (pr < 0) break;

                /* Check client disconnect */
                char discard[64];
                ssize_t rb = read(client_fd, discard, sizeof discard);
                if (rb <= 0 && pr > 0) break;

                /* Send pending events */
                for (;;) {
                    char *ev = lmux_event_next(app, &ev_cursor);
                    if (!ev) break;
                    /* Check filter before sending */
                    if ((name_filter[0] || cat_filter[0])) {
                        int matches = 1;
                        if (name_filter[0]) {
                            char search_name[256];
                            snprintf(search_name, sizeof search_name, "\"name\":\"%s\"", name_filter);
                            if (!strstr(ev, search_name)) matches = 0;
                        }
                        if (cat_filter[0] && matches) {
                            char search_cat[256];
                            snprintf(search_cat, sizeof search_cat, "\"category\":\"%s\"", cat_filter);
                            if (!strstr(ev, search_cat)) matches = 0;
                        }
                        if (!matches) { free(ev); continue; }
                    }
                    { ssize_t _w = write(client_fd, ev, strlen(ev)); (void)_w; }
                    { ssize_t _w = write(client_fd, "\n", 1); (void)_w; }
                    free(ev);
                }

                /* Send heartbeat */
                time_t now = time(NULL);
                if (now - last_heartbeat >= 15) {
                    char hb[1024];
                    snprintf(hb, sizeof hb,
                        "{\"type\":\"heartbeat\",\"latest_seq\":%llu,\"boot_id\":\"%s\"}\n",
                        (unsigned long long)lmux_app_event_seq(app), lmux_app_boot_id(app));
                    { ssize_t _w = write(client_fd, hb, strlen(hb)); (void)_w; }
                    last_heartbeat = now;
                }
            }

            /* Restore blocking mode (best-effort). */
            fcntl(client_fd, F_SETFL, flags);
        } else {
            free(response);
            response = NULL;
        }
    }

    close(client_fd);
}

/* ------------------------------------------------------------------ */
/* Threaded accept loop (for CLI/headless mode).                       */
/* ------------------------------------------------------------------ */

/* Thread argument for per-client handler. */
typedef struct {
    lmux_app *app;
    int       client_fd;
} client_thread_arg;

/* Thread argument for the accept loop thread. */
typedef struct {
    lmux_app *app;
    int       listen_fd;
} server_thread_arg;

/* Cap on concurrently served connections. Each one is a detached thread
 * with a 64 KiB request buffer on its stack; without a cap a runaway local
 * script could exhaust threads/memory and take every terminal down with the
 * daemon. Persistent control-mode clients count against it too. */
#define LMUX_MAX_CLIENTS 256
static int g_active_clients = 0;
static pthread_mutex_t g_clients_lock = PTHREAD_MUTEX_INITIALIZER;

static bool client_slot_acquire(void) {
    bool ok;
    pthread_mutex_lock(&g_clients_lock);
    ok = g_active_clients < LMUX_MAX_CLIENTS;
    if (ok) g_active_clients++;
    pthread_mutex_unlock(&g_clients_lock);
    return ok;
}

static void client_slot_release(void) {
    pthread_mutex_lock(&g_clients_lock);
    if (g_active_clients > 0) g_active_clients--;
    pthread_mutex_unlock(&g_clients_lock);
}

static void *client_thread(void *arg) {
    client_thread_arg *cta = (client_thread_arg *)arg;
    serve_client(cta->app, cta->client_fd);
    free(cta);
    client_slot_release();
    return NULL;
}

static void *server_thread(void *arg) {
    server_thread_arg *sta = (server_thread_arg *)arg;
    lmux_app *app = sta->app;
    int listen_fd = sta->listen_fd;

    free(sta);

    while (1) {
        struct sockaddr_un client_addr;
        socklen_t client_len = sizeof client_addr;
        int client_fd = accept(listen_fd, (struct sockaddr *)&client_addr,
                               &client_len);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        /* Set FD_CLOEXEC so the client socket fd is not inherited by forked children */
        fcntl(client_fd, F_SETFD, FD_CLOEXEC);

        if (!client_slot_acquire()) {
            static const char busy[] = "{\"ok\":false,\"error\":{\"type\":\"urn:lmux:busy\",\"title\":\"Too Many Connections\",\"code\":\"busy\",\"detail\":\"too many concurrent connections, try again later\",\"trace_id\":\"null\"}}\n";
            ssize_t _w = send(client_fd, busy, sizeof busy - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
            (void)_w;
            lmux_log(LMUX_LOG_WARN, "server: connection limit (%d) reached, refusing client", LMUX_MAX_CLIENTS);
            close(client_fd);
            continue;
        }

        /* Spawn a thread to handle this client so accept loop stays free. */
        client_thread_arg *cta = malloc(sizeof *cta);
        if (cta) {
            cta->app = app;
            cta->client_fd = client_fd;
            pthread_t th;
            if (pthread_create(&th, NULL, client_thread, cta) == 0) {
                pthread_detach(th);
            } else {
                free(cta);
                close(client_fd);
                client_slot_release();
            }
        } else {
            close(client_fd);
            client_slot_release();
        }
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

int lmux_server_start(lmux_app *app) {
    if (!app) return -1;

    const char *socket_path = lmux_socket_path(app);
    if (!socket_path || !socket_path[0]) return -1;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        lmux_log(LMUX_LOG_ERROR, "server: socket() failed: %s", strerror(errno));
        return -1;
    }
    /* Set FD_CLOEXEC so the listening socket fd is not inherited by forked children */
    fcntl(fd, F_SETFD, FD_CLOEXEC);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, socket_path, sizeof addr.sun_path - 1);

    /* Try bind first to avoid TOCTOU race between unlink and bind. */
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        if (errno == EADDRINUSE) {
            /* Socket exists — check if it's a stale orphan by connecting. */
            int probe = socket(AF_UNIX, SOCK_STREAM, 0);
            if (probe >= 0) {
                int rc = connect(probe, (struct sockaddr *)&addr, sizeof addr);
                close(probe);
                if (rc == 0) {
                    /* Active daemon owns this socket — refuse to overwrite. */
                    lmux_log(LMUX_LOG_ERROR, "server: daemon already running on %s", socket_path);
                    close(fd);
                    return -1;
                }
            }
            /* Stale socket (no active daemon) — safe to remove and retry. */
            lmux_log(LMUX_LOG_WARN, "server: removing stale socket %s", socket_path);
            unlink(socket_path);
            if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
                lmux_log(LMUX_LOG_ERROR, "server: bind(%s) failed after stale removal: %s",
                         socket_path, strerror(errno));
                close(fd);
                return -1;
            }
        } else {
            lmux_log(LMUX_LOG_ERROR, "server: bind(%s) failed: %s",
                     socket_path, strerror(errno));
            close(fd);
            return -1;
        }
    }

    /* Restrict socket to owner-only. */
    chmod(socket_path, 0600);

    if (listen(fd, 5) < 0) {
        lmux_log(LMUX_LOG_ERROR, "server: listen() failed: %s", strerror(errno));
        close(fd);
        unlink(socket_path);
        return -1;
    }

    lmux_log(LMUX_LOG_INFO, "server: listening on %s", socket_path);
    lmux_server_set_listen_fd(app, fd);
    return 0;
}

int lmux_server_start_threaded(lmux_app *app) {
    int rc = lmux_server_start(app);
    if (rc != 0) return rc;

    int fd = lmux_server_get_listen_fd(app);
    if (fd < 0) return -1;

    server_thread_arg *arg = calloc(1, sizeof *arg);
    if (!arg) {
        lmux_log(LMUX_LOG_ERROR, "server: out of memory");
        close(fd);
        lmux_server_set_listen_fd(app, -1);
        unlink(lmux_socket_path(app));
        return -1;
    }
    arg->app = app;
    arg->listen_fd = fd;

    pthread_t tid;
    if (pthread_create(&tid, NULL, server_thread, arg) != 0) {
        lmux_log(LMUX_LOG_ERROR, "server: pthread_create failed: %s", strerror(errno));
        free(arg);
        close(fd);
        lmux_server_set_listen_fd(app, -1);
        unlink(lmux_socket_path(app));
        return -1;
    }

    return 0;
}

/* Non-blocking tick: accept one pending connection if any. */
int lmux_server_tick(lmux_app *app) {
    if (!app) return 0;
    int fd = lmux_server_get_listen_fd(app);
    if (fd < 0) return 0;

    struct sockaddr_un client_addr;
    socklen_t client_len = sizeof client_addr;

    /* Set non-blocking for the tick. */
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int client_fd = accept(fd, (struct sockaddr *)&client_addr,
                           &client_len);
    if (client_fd >= 0) {
        serve_client(app, client_fd);
    }

    /* Restore blocking. */
    fcntl(fd, F_SETFL, flags);
    return client_fd >= 0 ? 1 : 0;
}

void lmux_server_stop(lmux_app *app) {
    if (!app) return;
    int fd = lmux_server_get_listen_fd(app);
    if (fd >= 0) {
        const char *path = lmux_socket_path(app);
        close(fd);
        lmux_server_set_listen_fd(app, -1);
        if (path) unlink(path);
        lmux_log(LMUX_LOG_INFO, "server: stopped");
    }
}
