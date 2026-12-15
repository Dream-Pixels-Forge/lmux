/*
 * pane.c: panes: pty spawn and teardown, scrollback, OSC 133, the attached-view relay, child reaping.
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"

/* Functions local to this file. */
static char **pane_child_env(const lmux_pane *p);
static void pane_child_env_free(char **envp);
static void pane_view_close(lmux_pane *p);
static void pane_view_drop(lmux_pane *p, int i);
static void pane_view_flush(lmux_pane *p);
static void pane_view_write(lmux_pane *p, const char *d, size_t n);
static void pane_announce_exit(lmux_pane *p);
static void pane_write_all(int fd, const char *d, size_t n);
static int pane_view_attach(lmux_pane *p);
static bool monitor_action_valid(const char *action);
static bool pane_pty_set_size_one(lmux_pane *p, int cols, int rows);
static void surface_recalc_pane_sizes(lmux_surface *s);
static void pane_send_keys_one(lmux_pane *p, const char *keys);


/* Spawn a child process with a pty for this pane.
 * Returns 0 on success, -1 on failure. */
int pane_spawn_pty(lmux_pane *p) {
    if (!p || p->pty_fd >= 0) return -1;
    if (!p->command[0]) return -1;

    /* Build the child's environment BEFORE fork: the daemon is
     * multi-threaded, so the child may only call async-signal-safe
     * functions (no setenv/malloc) between fork and exec. */
    char **envp = pane_child_env(p);
    /* Start in the workspace's directory (a task's worktree, or where its
     * focused pane is). Copied now: the child may not touch the model. */
    char start_dir[1024] = {0};
    if (p->owner && p->owner->cwd[0])
        snprintf(start_dir, sizeof start_dir, "%s", p->owner->cwd);
    const char *shell = getenv("SHELL");
    if (!shell) shell = "/bin/sh";

    struct winsize wsz;
    memset(&wsz, 0, sizeof wsz);
    wsz.ws_col = (unsigned short)(p->pty_cols > 0 ? p->pty_cols : 80);
    wsz.ws_row = (unsigned short)(p->pty_rows > 0 ? p->pty_rows : 24);

    int master;
    pid_t pid = forkpty(&master, NULL, NULL, &wsz);
    if (pid < 0) {
        pane_child_env_free(envp);
        return -1;
    }

    if (pid == 0) {
        /* Child: close every descriptor inherited from the daemon before
         * exec. Two bugs share this root cause:
         *   #1 - the client socket was inherited, so the client's read loop
         *        (which waits for EOF) never saw EOF and blocked forever.
         *   #2 - all ~230 live /dev/ptmx masters were duplicated into every
         *        new shell, growing the fd table without bound.
         * Keep only stdin/stdout/stderr (the pty slave set up by forkpty);
         * it is already fd 0/1/2 in the child. */
        long maxfd = sysconf(_SC_OPEN_MAX);
        if (maxfd < 0 || maxfd > 4096) maxfd = 4096;
        for (int fd = 3; fd < (int)maxfd; fd++)
            close(fd);

        /* A missing directory leaves the child where the daemon is. */
        if (start_dir[0] && chdir(start_dir) != 0) { /* keep going */ }

        /* Child: exec the command via shell, with LMUX_* identity vars. */
        char *const argv[] = {(char *)shell, (char *)"-c", p->command, NULL};
        if (envp) execvpe(shell, argv, envp);
        else execvp(shell, argv);
        /* If exec fails, exit */
        _exit(127);
    }

    /* Parent: store fd and pid */
    pane_child_env_free(envp);
    fcntl(master, F_SETFD, FD_CLOEXEC);
    p->pty_fd = master;
    p->child_pid = pid;
    p->pty_eof = false;
    p->exit_announced = false;
    return 0;
}

/* Kill the child process and close pty for a pane. */
void pane_kill_pty(lmux_pane *p) {
    if (!p) return;
    if (p->child_pid > 0) {
        /* The daemon installs a SIGCHLD handler that reaps *any* child with
         * waitpid(-1, ...), so this child may already have been reaped by the
         * time we get here (waitpid then fails with ECHILD). Treat that as
         * "already gone" and fall through to closing the pty fd -- returning
         * early here used to leave pty_fd open, so the same fd was closed a
         * second time later and the daemon aborted with a double free. */
        kill(p->child_pid, SIGTERM);

        int status;
        pid_t r = -1;
        struct timespec ts = {0, 10000000L}; /* 10ms */
        for (int i = 0; i < 5; i++) {          /* up to ~50ms grace period */
            r = waitpid(p->child_pid, &status, WNOHANG);
            if (r == p->child_pid) break;      /* reaped by us */
            if (r < 0) break;                  /* ECHILD: handler reaped it */
            nanosleep(&ts, NULL);
        }
        if (r == 0) {
            kill(p->child_pid, SIGKILL);
            waitpid(p->child_pid, &status, 0);
        }
        p->child_pid = 0;
    }
    /* Always close the master fd exactly once, even if the child was already
     * reaped out from under us. */
    if (p->pty_fd >= 0) {
        close(p->pty_fd);
        p->pty_fd = -1;
    }
}

lmux_pane *pane_new(lmux_workspace *ws, lmux_surface *s,
                           const char *kind) {
    lmux_pane *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->id       = ws->app->next_pane_id++;
    p->owner    = ws;
    p->surface  = s;
    snprintf(p->kind, sizeof p->kind, "%s", kind);
    p->focused  = false;
    p->pty_fd   = -1;
    p->child_pid = 0;
    p->pty_cols = 80;  /* default PTY width */
    p->pty_rows = 24;  /* default PTY height */
    p->nviews   = 0;
    return p;
}

/* Append raw pty output to a pane's scrollback, discarding the oldest bytes
 * once the cap is reached. Allocation is lazy so panes that are never read
 * cost nothing. */
void pane_scrollback_append(lmux_pane *p, const char *data, size_t n) {
    if (!p || !data || !n) return;
    if (!p->sb) {
        p->sb = malloc(LMUX_SCROLLBACK_MAX);
        if (!p->sb) return;
        p->sb_cap = LMUX_SCROLLBACK_MAX;
    }
    if (n > p->sb_cap) { data += n - p->sb_cap; n = p->sb_cap; }
    if (p->sb_len + n > p->sb_cap) {
        size_t drop = p->sb_len + n - p->sb_cap;
        memmove(p->sb, p->sb + drop, p->sb_len - drop);
        p->sb_len -= drop;
    }
    memcpy(p->sb + p->sb_len, data, n);
    p->sb_len += n;
    
    /* Update activity timestamp for monitoring */
    long now = now_mono_ms();
    p->last_activity_ms = now;
    p->last_silence_ms = now;
    
    /* Check for activity monitoring: fire if interval has passed since last notification */
    if (p->monitor_activity_interval > 0 && p->owner && p->owner->app) {
        long since_last_notify = now - p->last_activity_notify_ms;
        if (p->last_activity_notify_ms == 0 || since_last_notify >= p->monitor_activity_interval) {
            hook_dispatch_simple(p->owner->app, "monitor-activity", p->id);
            p->last_activity_notify_ms = now;
        }
    }
    
    /* Check for bell character (ASCII 7) */
    for (size_t i = 0; i < n; i++) {
        if (data[i] == '\x07') {
            /* Fire monitor-bell hook */
            if (p->owner && p->owner->app) {
                hook_dispatch_simple(p->owner->app, "monitor-bell", p->id);
            }
            break;
        }
    }
}  /* fwd; defn ~line 2840 */

void pane_osc133_feed(lmux_pane *p, const char *data, size_t n) {
    if (!p || !data || n == 0) return;
    if (!p->osc) p->osc = lmux_osc_parser_new();
    if (!p->osc) return;
    const char *text = NULL;
    bool waiting = false;
    /* Feed the chunk once; the parser maintains state across calls
     * and may complete multiple sequences per chunk. */
    lmux_osc_parser_feed(p->osc, data, n, &text, &waiting);
    /* An OSC 9/99/777 notification (an agent asking for attention). Only
     * the last one completed in this chunk is reported by the parser. */
    if (text && text[0] && !lmux_osc_parser_last_was_osc133(p->osc))
        pane_agent_note_osc(p, text, waiting);
    /* Drain all completed OSC 133 markers from the parser's queue. */
    char marker[32];
    while (lmux_osc_parser_pop_133(p->osc, marker)) {
        size_t mlen = strlen(marker);
        if (mlen == 0) continue;
        char m = marker[0];
        if (m == 'B') {
            /* Edge-deduped: shell-integration re-emits B on prompt
             * repaints without a matching C/D to close it. Fanning out
             * every repaint would flood the notification stream. So B
             * only re-starts when a command is already running (genuine
             * back-to-back command start); a repaint B while idle is
             * ignored. A fresh B on a truly idle pane does start a
             * command and re-arms the exit pending slot. */
            if (p->cmd_running) {
                /* Real B..B overlap: refresh the start and re-emit. */
                p->cmd_started_mono_ms = now_mono_ms();
                p->last_cmd_started_ms = now_wall_ms();
                p->last_cmd_duration_ms = 0;
                p->pending_cmd_exit = 0;
                char line[64];
                snprintf(line, sizeof line, "%%pane-command-started %u", p->id);
                control_emit("pane", line);
            } else {
                /* Idle B: new command start. */
                p->cmd_running = true;
                p->cmd_started_mono_ms = now_mono_ms();
                p->last_cmd_started_ms = now_wall_ms();
                p->last_cmd_duration_ms = 0;
                p->pending_cmd_exit = 0;
                char line[64];
                snprintf(line, sizeof line, "%%pane-command-started %u", p->id);
                control_emit("pane", line);
            }
        } else if (m == 'C') {
            if (p->cmd_running) {
                p->last_cmd_duration_ms = now_mono_ms() - p->cmd_started_mono_ms;
                /* C carries no exit code in tmux; use the exit pending
                 * from the most recent D in this command window. A
                 * replay that has no D yet reports 0. */
                p->last_cmd_exit = p->pending_cmd_exit;
                p->cmd_running = false;
                char line[128];
                snprintf(line, sizeof line,
                         "%%pane-command-finished %u %d %ld",
                         p->id, p->last_cmd_exit, p->last_cmd_duration_ms);
                control_emit("pane", line);
            }
        } else if (m == 'D') {
            int code = 0;
            bool had_digits = false;
            /* "D0" (lmux's form) or "D;0" (FinalTerm / most shells). */
            size_t start = (mlen > 1 && marker[1] == ';') ? 2 : 1;
            for (size_t i = start; i < mlen; i++) {
                if (marker[i] >= '0' && marker[i] <= '9') {
                    code = code * 10 + (marker[i] - '0');
                    had_digits = true;
                } else break;
            }
            if (!had_digits) continue;
            if (p->cmd_running) {
                /* D while a command is running: record its exit and
                 * finalize it (tmux: D may arrive without a preceding C). */
                p->pending_cmd_exit = code;
                p->last_cmd_exit = code;
                p->last_cmd_duration_ms = now_mono_ms() - p->cmd_started_mono_ms;
                p->cmd_running = false;
                char line[128];
                snprintf(line, sizeof line,
                         "%%pane-command-finished %u %d %ld",
                         p->id, p->last_cmd_exit, p->last_cmd_duration_ms);
                control_emit("pane", line);
            } else {
                /* D while idle: remember the exit for the next C's
                 * finalize notification (tmux semantics: C after D must
                 * carry the D's exit). */
                p->pending_cmd_exit = code;
            }
        }  /* else if (m == 'D') */
        /* 'A' (prompt start): recorded nowhere on purpose - no existing
         * consumer. Documented as the pane-shell-prompt hook in the
         * ISS-0037 notes; a control notification would fan out on
         * every prompt render, which is noise without a consumer. */
    }  /* while */
}
void pane_scrollback_free(lmux_pane *p) {
    if (!p) return;
    pane_view_close(p);   /* every caller frees the pane next */
    free(p->sb);
    p->sb = NULL;
    p->sb_len = 0;
    p->sb_cap = 0;
    /* OSC 133 parser (ISS-0037) is lazily allocated; free alongside
     * the scrollback so pane_close / workspace teardown cannot leak it. */
    lmux_osc_parser_free(p->osc);
    p->osc = NULL;
}

/* ---- Pane child environment ----------------------------------------- */

/* Environment for a pane's child: the daemon's environment plus the pane's
 * identity, so `lmux` run inside a pane talks to this daemon and targets
 * this pane by default. Built before fork (see pane_spawn_pty). */
static char **pane_child_env(const lmux_pane *p) {
    extern char **environ;
    size_t n = 0;
    while (environ && environ[n]) n++;
    char **env = calloc(n + 6, sizeof *env);
    if (!env) return NULL;
    bool have_term = false;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        const char *e = environ[i];
        if (strncmp(e, "LMUX_SOCKET_PATH=", 17) == 0 ||
            strncmp(e, "LMUX_WORKSPACE_ID=", 18) == 0 ||
            strncmp(e, "LMUX_SURFACE_ID=", 16) == 0 ||
            strncmp(e, "LMUX_PANE_ID=", 13) == 0)
            continue;
        if (strncmp(e, "TERM=", 5) == 0) {
            if (strcmp(e, "TERM=dumb") == 0 || e[5] == 0) continue;
            have_term = true;
        }
        char *d = strdup(e);
        if (d) env[k++] = d;
    }
    const lmux_workspace *ws = p->owner;
    const char *sock = (ws && ws->app) ? ws->app->socket_path : "";
    char *v = NULL;
    if (asprintf(&v, "LMUX_SOCKET_PATH=%s", sock) >= 0) env[k++] = v;
    if (asprintf(&v, "LMUX_WORKSPACE_ID=%u", ws ? ws->id : 0) >= 0) env[k++] = v;
    if (asprintf(&v, "LMUX_SURFACE_ID=%u", p->surface ? p->surface->id : 0) >= 0) env[k++] = v;
    if (asprintf(&v, "LMUX_PANE_ID=%u", p->id) >= 0) env[k++] = v;
    /* A daemon auto-started by the GUI has no TERM; panes are rendered by
     * VTE (xterm-compatible). */
    if (!have_term && (v = strdup("TERM=xterm-256color")) != NULL) env[k++] = v;
    env[k] = NULL;
    return env;
}

static void pane_child_env_free(char **envp) {
    if (!envp) return;
    for (char **e = envp; *e; e++) free(*e);
    free(envp);
}

/* Detach view i (its client went away, or it was replaced). The last view
 * moves into its slot, so callers walking the views go backwards. */
static void pane_view_drop(lmux_pane *p, int i) {
    if (!p || i < 0 || i >= p->nviews) return;
    if (p->views[i].fd >= 0) close(p->views[i].fd);
    free(p->views[i].pend);
    p->views[i] = p->views[p->nviews - 1];
    p->nviews--;
}

/* Detach every view (the pane is going away). */
static void pane_view_close(lmux_pane *p) {
    if (!p) return;
    while (p->nviews > 0) pane_view_drop(p, p->nviews - 1);
}

/* True when every view has output it has not accepted yet: only then does
 * the daemon stop reading the pane. One slow view (a phone on a bad
 * network) must not hold up the others; its own queue is bounded and
 * drops its oldest output instead. */
static bool pane_views_backlogged(const lmux_pane *p) {
    if (p->nviews == 0) return false;
    for (int i = 0; i < p->nviews; i++)
        if (p->views[i].pend_len == 0) return false;
    return true;
}

bool lmux_pane_views_backlogged(const lmux_pane *p) {
    return p && pane_views_backlogged(p);
}

/* Push pending output to the views; drop a view whose master is gone. */
static void pane_view_flush(lmux_pane *p) {
    for (int i = p->nviews - 1; i >= 0; i--) {
        lmux_pane_view *v = &p->views[i];
        if (!v->pend_len) continue;
        ssize_t w = write(v->fd, v->pend, v->pend_len);
        if (w < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                pane_view_drop(p, i);
            continue;
        }
        memmove(v->pend, v->pend + w, v->pend_len - (size_t)w);
        v->pend_len -= (size_t)w;
    }
}

/* Forward output to view i without ever blocking the daemon: whatever the
 * view does not accept now is queued (bounded; oldest dropped). Returns
 * false when the view was dropped. */
static bool pane_view_write_one(lmux_pane *p, int i, const char *d, size_t n) {
    lmux_pane_view *v = &p->views[i];
    if (!n) return true;
    if (v->pend_len == 0) {
        ssize_t w = write(v->fd, d, n);
        if (w < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                pane_view_drop(p, i);
                return false;
            }
            w = 0;
        }
        d += w;
        n -= (size_t)w;
        if (!n) return true;
    }
    if (n > LMUX_VIEW_PEND_MAX) { d += n - LMUX_VIEW_PEND_MAX; n = LMUX_VIEW_PEND_MAX; }
    if (v->pend_len + n > LMUX_VIEW_PEND_MAX) {
        size_t drop = v->pend_len + n - LMUX_VIEW_PEND_MAX;
        memmove(v->pend, v->pend + drop, v->pend_len - drop);
        v->pend_len -= drop;
    }
    char *nb = realloc(v->pend, v->pend_len + n);
    if (!nb) return true;
    v->pend = nb;
    memcpy(nb + v->pend_len, d, n);
    v->pend_len += n;
    return true;
}

static void pane_view_write(lmux_pane *p, const char *d, size_t n) {
    for (int i = p->nviews - 1; i >= 0; i--)
        pane_view_write_one(p, i, d, n);
}

static void pane_announce_exit(lmux_pane *p) {
    if (p->exit_announced) return;
    p->exit_announced = true;
    lmux_workspace *ws = p->owner;
    if (!ws || !ws->app) return;
    stream_event(ws->app, "pane.exited", "pane",
        "\"id\":%u,\"surface_id\":%u,\"workspace_id\":%u,\"remain_on_exit\":%s",
        p->id, p->surface ? p->surface->id : 0, ws->id,
        p->remain_on_exit ? "true" : "false");
}

/* The single reader of a pane's pty: output goes to the scrollback (what
 * read-screen renders), the OSC 133 parser, and the attached view.
 * max bounds one call (0 = unbounded). */
void pane_pump_output(lmux_pane *p, size_t max) {
    if (!p || p->pty_fd < 0 || p->pty_eof) return;
    pane_view_flush(p);
    if (pane_views_backlogged(p)) return;   /* every view is behind */
    char chunk[4096];
    int flags = fcntl(p->pty_fd, F_GETFL, 0);
    fcntl(p->pty_fd, F_SETFL, flags | O_NONBLOCK);
    size_t total = 0;
    ssize_t r;
    for (;;) {
        r = read(p->pty_fd, chunk, sizeof chunk);
        if (r <= 0) break;
        pane_scrollback_append(p, chunk, (size_t)r);
        pane_agent_note_output(p);
        pane_osc133_feed(p, chunk, (size_t)r);   /* ISS-0037 */
        pane_view_write(p, chunk, (size_t)r);
        total += (size_t)r;
        if (max && total >= max) break;
        if (pane_views_backlogged(p)) break;
    }
    bool eof = (r == 0) || (r < 0 && errno == EIO);
    fcntl(p->pty_fd, F_SETFL, flags);
    if (eof) {
        /* Slave side closed: the child is gone. Stop polling this fd (it
         * would report POLLHUP forever) and tell clients. */
        p->pty_eof = true;
        pane_announce_exit(p);
    }
}

static void pane_write_all(int fd, const char *d, size_t n) {
    while (n) {
        ssize_t w = write(fd, d, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return;
        }
        d += w;
        n -= (size_t)w;
    }
}

/* Bytes typed in the view go to the real pty; a size the view's master was
 * given (VTE does this on allocation) is applied to the real pty. */
void pane_view_pump_input(lmux_pane *p) {
    if (!p) return;
    char buf[4096];
    for (int i = p->nviews - 1; i >= 0; i--) {
        lmux_pane_view *v = &p->views[i];
        bool gone = false;
        for (;;) {
            ssize_t r = read(v->fd, buf, sizeof buf);
            if (r > 0) {
                if (p->pty_fd >= 0 && !p->pty_eof) pane_write_all(p->pty_fd, buf, (size_t)r);
                pane_agent_note_input(p);
                continue;
            }
            if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
            gone = true;   /* EOF/EIO: the client closed its master */
            break;
        }
        if (gone) {
            pane_view_drop(p, i);
            continue;
        }
        /* The size a view changed to last wins (tmux's "latest"). */
        struct winsize w;
        if (ioctl(v->fd, TIOCGWINSZ, &w) == 0 && w.ws_col && w.ws_row &&
            (w.ws_col != v->cols || w.ws_row != v->rows)) {
            v->cols = w.ws_col;
            v->rows = w.ws_row;
            lmux_pane_pty_set_size(p, w.ws_col, w.ws_row);
        }
    }
}

/* Attach another view to the pane: open a raw pty pair, keep the slave,
 * return the master for the caller to hand to the client. Views already
 * attached stay; when LMUX_PANE_MAX_VIEWS are, the oldest is replaced. The
 * scrollback is replayed to the new view so it starts with what the pane
 * already printed. Returns the master fd or -1. */
static int pane_view_attach(lmux_pane *p) {
    if (!p) return -1;
    if (p->pty_fd < 0 && !p->pane_died && pane_spawn_pty(p) != 0) return -1;
    pane_pump_output(p, 0);   /* everything so far lands in the scrollback */
    struct winsize wsz;
    memset(&wsz, 0, sizeof wsz);
    wsz.ws_col = (unsigned short)(p->pty_cols > 0 ? p->pty_cols : 80);
    wsz.ws_row = (unsigned short)(p->pty_rows > 0 ? p->pty_rows : 24);
    int m = -1, sl = -1;
    if (openpty(&m, &sl, NULL, NULL, &wsz) != 0) return -1;
    struct termios t;
    if (tcgetattr(sl, &t) == 0) {
        cfmakeraw(&t);
        tcsetattr(sl, TCSANOW, &t);
    }
    fcntl(m, F_SETFD, FD_CLOEXEC);
    fcntl(sl, F_SETFD, FD_CLOEXEC);
    fcntl(sl, F_SETFL, fcntl(sl, F_GETFL, 0) | O_NONBLOCK);
    if (p->nviews == LMUX_PANE_MAX_VIEWS) {
        /* Full: the oldest view goes (views are appended in attach order,
         * and pane_view_drop moves the last into the freed slot, so keep
         * that order by shifting instead). */
        if (p->views[0].fd >= 0) close(p->views[0].fd);
        free(p->views[0].pend);
        memmove(&p->views[0], &p->views[1], sizeof p->views[0] * (LMUX_PANE_MAX_VIEWS - 1));
        p->nviews--;
    }
    int i = p->nviews++;
    p->views[i] = (lmux_pane_view){.fd = sl, .pend = NULL, .pend_len = 0,
                                   .cols = wsz.ws_col, .rows = wsz.ws_row};
    if (p->sb && p->sb_len) pane_view_write_one(p, i, p->sb, p->sb_len);
    return m;
}

/* Monitor hook configuration */
bool lmux_pane_set_monitor_activity_interval(lmux_pane *pane, int interval_ms) {
    if (!pane) return false;
    pane->monitor_activity_interval = interval_ms > 0 ? interval_ms : 0;
    return true;
}

bool lmux_pane_set_monitor_silence_interval(lmux_pane *pane, int interval_ms) {
    if (!pane) return false;
    pane->monitor_silence_interval = interval_ms > 0 ? interval_ms : 0;
    return true;
}

int lmux_pane_get_monitor_activity_interval(const lmux_pane *pane) {
    if (!pane) return 0;
    return pane->monitor_activity_interval;
}

int lmux_pane_get_monitor_silence_interval(const lmux_pane *pane) {
    if (!pane) return 0;
    return pane->monitor_silence_interval;
}

static bool monitor_action_valid(const char *action) {
    return action &&
           (strcmp(action, "any") == 0 ||
            strcmp(action, "current") == 0 ||
            strcmp(action, "other") == 0 ||
            strcmp(action, "none") == 0);
}

bool lmux_pane_set_monitor_activity_action(lmux_pane *pane, const char *action) {
    if (!pane || !monitor_action_valid(action)) return false;
    snprintf(pane->monitor_activity_action, sizeof pane->monitor_activity_action, "%s", action);
    return true;
}

bool lmux_pane_set_monitor_bell_action(lmux_pane *pane, const char *action) {
    if (!pane || !monitor_action_valid(action)) return false;
    snprintf(pane->monitor_bell_action, sizeof pane->monitor_bell_action, "%s", action);
    return true;
}

bool lmux_pane_set_monitor_silence_action(lmux_pane *pane, const char *action) {
    if (!pane || !monitor_action_valid(action)) return false;
    snprintf(pane->monitor_silence_action, sizeof pane->monitor_silence_action, "%s", action);
    return true;
}

const char *lmux_pane_get_monitor_activity_action(const lmux_pane *pane) {
    if (!pane) return "none";
    if (!pane->monitor_activity_action[0]) return "none";
    return pane->monitor_activity_action;
}

const char *lmux_pane_get_monitor_bell_action(const lmux_pane *pane) {
    if (!pane) return "none";
    if (!pane->monitor_bell_action[0]) return "none";
    return pane->monitor_bell_action;
}

const char *lmux_pane_get_monitor_silence_action(const lmux_pane *pane) {
    if (!pane) return "none";
    if (!pane->monitor_silence_action[0]) return "none";
    return pane->monitor_silence_action;
}

/* Remain-on-exit: keep pane scrollback and allow respawn after child exits */
bool lmux_pane_set_remain_on_exit(lmux_pane *pane, bool enabled) {
    if (!pane) return false;
    pane->remain_on_exit = enabled;
    return true;
}

bool lmux_pane_get_remain_on_exit(const lmux_pane *pane) {
    if (!pane) return false;
    return pane->remain_on_exit;
}

/* Respawn pane with its original command */
bool lmux_pane_respawn(lmux_pane *pane) {
    if (!pane) return false;
    if (!pane->command[0]) return false;
    
    /* Kill existing pty if any */
    if (pane->pty_fd >= 0 || pane->child_pid > 0) {
        pane_kill_pty(pane);
    }
    
    /* Reset pane state */
    pane->pane_died = false;
    pane->last_exit_code = 0;
    
    /* Spawn new pty with same command */
    return pane_spawn_pty(pane) == 0;
}

/* Capture pane scrollback content */
char *lmux_pane_capture(lmux_pane *pane, long start_line, long end_line) {
    if (!pane || !pane->sb || pane->sb_len == 0) return NULL;
    
    /* Count lines in scrollback */
    size_t line_count = 0;
    for (size_t i = 0; i < pane->sb_len; i++) {
        if (pane->sb[i] == '\n') line_count++;
    }
    if (pane->sb_len > 0 && pane->sb[pane->sb_len - 1] != '\n') line_count++;
    
    /* Convert negative indices to positive */
    long start = start_line;
    long end = end_line;
    if (start < 0) start = (long)line_count + start + 1;
    if (end < 0) end = (long)line_count + end + 1;
    if (start < 0) start = 0;
    if (end < 0) end = 0;
    if (start >= (long)line_count) start = line_count - 1;
    if (end >= (long)line_count) end = line_count - 1;
    if (start > end) return NULL;
    
    /* Find start and end positions */
    size_t start_pos = 0;
    size_t end_pos = pane->sb_len;
    size_t current_line = 0;
    bool found_start = false;
    
    for (size_t i = 0; i < pane->sb_len; i++) {
        if (!found_start && current_line == (size_t)start) {
            start_pos = i;
            found_start = true;
        }
        if (pane->sb[i] == '\n') {
            current_line++;
            if (current_line > (size_t)end) {
                end_pos = i + 1;
                break;
            }
        }
    }
    
    /* If end_line is the last line, include all remaining content */
    if ((size_t)end >= line_count - 1) {
        end_pos = pane->sb_len;
    }
    
    if (start_pos >= end_pos) return NULL;
    
    size_t len = end_pos - start_pos;
    char *result = malloc(len + 1);
    if (!result) return NULL;
    
    memcpy(result, pane->sb + start_pos, len);
    result[len] = '\0';
    return result;
}

void check_pane_child_exit(lmux_app *a, lmux_pane *p) {
    if (!p || p->child_pid <= 0) return;
    
    int status;
    pid_t r = waitpid(p->child_pid, &status, WNOHANG);
    if (r == p->child_pid) {
        /* Child has exited */
        int exit_code = 0;
        if (WIFEXITED(status)) {
            exit_code = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            exit_code = 128 + WTERMSIG(status);
        }
        
        p->last_exit_code = exit_code;
        p->child_pid = 0;
        /* Read whatever the child wrote before exiting (a short-lived
         * command's output — e.g. a bell — is otherwise lost), then release
         * the pty master instead of leaking it. */
        if (p->pty_fd >= 0) {
            pane_drain_pty(p);
            close(p->pty_fd);
            p->pty_fd = -1;
        }
        p->pane_died = true;
        pane_agent_on_exit(a, p, exit_code);

        /* Fire pane-died hook */
        hook_dispatch_simple(a, "pane-died", p->id);
        
        /* Fire pane-exited hook with exit code */
        hook_dispatch_simple(a, "pane-exited", p->id);
        
        /* If not remain-on-exit, the pane will be cleaned up by the caller */
        if (!p->remain_on_exit) {
            /* Mark for cleanup - the workspace close logic handles this */
        }
    } else if (r < 0 && errno != ECHILD) {
        /* Error other than "no child" - log but continue */
    }
}

/* Reap children no pane owns (pipe-pane commands, desktop notifications,
 * resumed agents, ...) so they do not linger as zombies.
 *
 * The daemon's SIGCHLD handler used to do this with waitpid(-1), which also
 * reaped pane children before check_pane_child_exit() saw them. Its
 * waitpid(child_pid) then failed with ECHILD, so the pane-died/pane-exited
 * hooks never fired and the exit code was lost. Now panes are checked first,
 * and this peeks with WNOWAIT so it never takes a pane's child: an exited
 * pane child goes to check_pane_child_exit(), anything else is reaped here.
 * Runs under the model write lock, like the rest of the tick. */
void reap_stray_children(lmux_app *a) {
    for (int guard = 0; guard < 256; guard++) {
        siginfo_t si;
        memset(&si, 0, sizeof si);
        if (waitid(P_ALL, 0, &si, WEXITED | WNOHANG | WNOWAIT) != 0 || si.si_pid == 0)
            return;
        pid_t pid = si.si_pid;
        lmux_pane *owner = NULL;
        for (size_t w = 0; w < a->workspaces.len && !owner; w++) {
            lmux_workspace *ws = a->workspaces.items[w];
            for (size_t s = 0; s < ws->surfaces.len && !owner; s++) {
                lmux_surface *surf = ws->surfaces.items[s];
                for (size_t k = 0; k < surf->panes.len; k++) {
                    lmux_pane *p = surf->panes.items[k];
                    if (p->child_pid == pid) { owner = p; break; }
                }
            }
        }
        if (owner) check_pane_child_exit(a, owner);   /* reaps it */
        else       waitpid(pid, NULL, WNOHANG);
    }
}

/* Check activity/bell/silence monitoring for a pane */
void check_pane_monitoring(lmux_app *a, lmux_pane *p) {
    if (!p) return;
    long now = now_mono_ms();
    
    /* Activity monitoring is now handled in pane_scrollback_append when data arrives.
     * Here we just handle silence monitoring. */
    
    /* Silence monitoring: fire if no activity for interval */
    if (p->monitor_silence_interval > 0 && p->last_silence_ms > 0) {
        if (now - p->last_silence_ms >= p->monitor_silence_interval) {
            long since_last_notify = now - p->last_silence_notify_ms;
            if (p->last_silence_notify_ms == 0 || since_last_notify >= p->monitor_silence_interval) {
                hook_dispatch_simple(a, "monitor-silence", p->id);
                p->last_silence_notify_ms = now;
            }
        }
    }
}

/* Drain available data from a pane's pty into scrollback */
void pane_drain_pty(lmux_pane *p) {
    pane_pump_output(p, LMUX_PTY_DRAIN_MAX);
}

/* ------------------------------------------------------------------ */
/* Pane operations                                                   */
/* ------------------------------------------------------------------ */

/* Split `target` (a pane of s; NULL = s's focused pane) and announce the new
 * pane so attached clients can mirror the split. */
lmux_pane *pane_split_ex(lmux_workspace *ws, lmux_surface *s,
                                lmux_pane *target, lmux_split_dir dir,
                                const char *command, bool spawn_pty) {
    if (!s) return NULL;  /* can't split without a surface */
    if (!target) {
        for (size_t i = 0; i < s->panes.len; i++) {
            lmux_pane *cp = s->panes.items[i];
            if (cp->focused) { target = cp; break; }
        }
        if (!target && s->panes.len) target = s->panes.items[s->panes.len - 1];
    }
    lmux_pane *p = pane_new(ws, s, "terminal");
    if (!p) return NULL;
    p->split_dir = dir;
    p->split_from = target ? target->id : 0;
    /* Inherit the target's size: the view will refine it on attach. */
    if (target) { p->pty_cols = target->pty_cols; p->pty_rows = target->pty_rows; }
    const char *sh_cmd = command ? command : (getenv("SHELL") ? getenv("SHELL") : "/bin/sh");
    snprintf(p->command, sizeof p->command, "%s", sh_cmd);
    vec_push(&s->panes, p);
    if (spawn_pty) pane_spawn_pty(p);
    
    /* Fire hooks */
    hook_dispatch_simple(ws->app, "pane-created", p->id);
    hook_dispatch_simple(ws->app, "after-pane-created", p->id);
    hook_dispatch_simple(ws->app, "after-split", p->id);
    
    /* Recalculate pane sizes per window-size policy */
    surface_recalc_pane_sizes(s);

    if (spawn_pty)
        stream_event(ws->app, "pane.created", "pane",
            "\"id\":%u,\"surface_id\":%u,\"workspace_id\":%u,"
            "\"target_pane_id\":%u,\"direction\":\"%s\"",
            p->id, s->id, ws->id, p->split_from,
            dir == LMUX_SPLIT_VERTICAL ? "v" : "h");
    
    return p;
}

lmux_pane *lmux_pane_split(lmux_workspace *ws, lmux_surface *s,
                           lmux_split_dir dir, const char *command,
                           bool spawn_pty) {
    return pane_split_ex(ws, s, NULL, dir, command, spawn_pty);
}

void lmux_pane_close(lmux_workspace *ws, lmux_pane *p) {
    if (!p) return;
    for (size_t i = 0; i < ws->surfaces.len; i++) {
        lmux_surface *s = ws->surfaces.items[i];
        for (size_t j = 0; j < s->panes.len; j++) {
            if (s->panes.items[j] == p) {
                /* Fire hooks before closing */
                hook_dispatch_simple(ws->app, "pane-closed", p->id);
                hook_dispatch_simple(ws->app, "after-pane-closed", p->id);
                stream_event(ws->app, "pane.closed", "pane",
                    "\"id\":%u,\"surface_id\":%u,\"workspace_id\":%u",
                    p->id, s->id, ws->id);
                pane_kill_pty(p);
                pane_scrollback_free(p);
                vec_remove(&s->panes, j);
                free(p);
                /* Recalculate pane sizes per window-size policy */
                surface_recalc_pane_sizes(s);
                return;
            }
        }
    }
}

size_t lmux_pane_count(lmux_workspace *ws) {
    size_t n = 0;
    for (size_t i = 0; i < ws->surfaces.len; i++) {
        lmux_surface *s = ws->surfaces.items[i];
        n += s->panes.len;
    }
    return n;
}

lmux_pane *lmux_pane_focused(lmux_workspace *ws) {
    for (size_t i = 0; i < ws->surfaces.len; i++) {
        lmux_surface *s = ws->surfaces.items[i];
        for (size_t j = 0; j < s->panes.len; j++) {
            lmux_pane *p = s->panes.items[j];
            if (p->focused) return p;
        }
    }
    /* Fallback: first pane of focused surface. */
    lmux_surface *sf = lmux_surface_focused(ws);
    if (sf && sf->panes.len) return sf->panes.items[0];
    return NULL;
}

void lmux_pane_focus(lmux_workspace *ws, lmux_pane *p) {
    for (size_t i = 0; i < ws->surfaces.len; i++) {
        lmux_surface *s = ws->surfaces.items[i];
        for (size_t j = 0; j < s->panes.len; j++) {
            lmux_pane *q = s->panes.items[j];
            q->focused = (q == p);
        }
    }
    ws->app->last_focused = p;
    /* Update last_activity_ms for "latest" window-size policy */
    if (p) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        p->last_activity_ms = (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
    }
    /* Every focus change flows through here, so record it for
     * `focus.history`. Skip no-op refocuses of the same pane. */
    if (ws->app->focus_history.count == 0 ||
        ws->app->last_focus_recorded != p->id) {
        app_focus_changed(ws->app, p);
        ws->app->last_focus_recorded = p->id;
    }
    
    /* Fire hooks */
    hook_dispatch_simple(ws->app, "pane-focused", p->id);
}

void lmux_pane_focus_dir(lmux_workspace *ws, int dx, int dy) {
    /* The full directional focus requires geometry; for now we cycle
     * within the focused surface's panes. The GTK host overrides this
     * with a geometry-aware implementation. */
    lmux_surface *s = lmux_surface_focused(ws);
    if (!s || s->panes.len < 2) return;
    size_t idx = 0;
    for (size_t j = 0; j < s->panes.len; j++) {
        if (((lmux_pane *)s->panes.items[j])->focused) { idx = j; break; }
    }
    if (dx > 0 || dy > 0) idx = (idx + 1) % s->panes.len;
    else                  idx = (idx + s->panes.len - 1) % s->panes.len;
    for (size_t j = 0; j < s->panes.len; j++) {
        ((lmux_pane *)s->panes.items[j])->focused = (j == idx);
    }
}

bool lmux_pane_get_info(lmux_pane *p, lmux_pane_info *out) {
    if (!p || !out) return false;
    memset(out, 0, sizeof *out);
    out->id      = p->id;
    snprintf(out->kind, sizeof out->kind, "%s", p->kind);
    out->focused = p->focused;
    /* ISS-0037: OSC 133 command telemetry (additive fields). */
    out->command_running = p->cmd_running;
    out->last_command_exit = p->last_cmd_exit;
    out->last_command_duration_ms = p->last_cmd_duration_ms;
    out->last_command_started = p->last_cmd_started_ms;
    return true;
}

lmux_id lmux_pane_get_id(lmux_pane *p) {
    if (!p) return 0;
    return p->id;
}

/* Internal: apply size to a single pane (does not fan out) */
static bool pane_pty_set_size_one(lmux_pane *p, int cols, int rows) {
    if (!p) return false;
    p->pty_cols = (cols > 0 ? cols : 80);
    p->pty_rows = (rows > 0 ? rows : 24);
    if (p->pty_fd >= 0) {
        struct winsize ws;
        memset(&ws, 0, sizeof ws);
        ws.ws_col = (unsigned short)p->pty_cols;
        ws.ws_row = (unsigned short)p->pty_rows;
        return ioctl(p->pty_fd, TIOCSWINSZ, &ws) == 0;
    }
    return true;
}

/* Recalculate all pane sizes in a surface based on window_size_policy */
static void surface_recalc_pane_sizes(lmux_surface *s) {
    if (!s || s->window_size_policy == LMUX_WINDOW_SIZE_MANUAL || s->panes.len <= 1) {
        return;
    }
    
    int target_cols = 80, target_rows = 24;
    
    switch (s->window_size_policy) {
        case LMUX_WINDOW_SIZE_LARGEST: {
            for (size_t i = 0; i < s->panes.len; i++) {
                lmux_pane *p = s->panes.items[i];
                if (p->pty_cols > target_cols) target_cols = p->pty_cols;
                if (p->pty_rows > target_rows) target_rows = p->pty_rows;
            }
            break;
        }
        case LMUX_WINDOW_SIZE_SMALLEST: {
            target_cols = INT_MAX;
            target_rows = INT_MAX;
            for (size_t i = 0; i < s->panes.len; i++) {
                lmux_pane *p = s->panes.items[i];
                if (p->pty_cols < target_cols) target_cols = p->pty_cols;
                if (p->pty_rows < target_rows) target_rows = p->pty_rows;
            }
            if (target_cols == INT_MAX) target_cols = 80;
            if (target_rows == INT_MAX) target_rows = 24;
            break;
        }
        case LMUX_WINDOW_SIZE_LATEST: {
            /* Find most recently focused pane */
            lmux_pane *latest = NULL;
            long latest_time = 0;
            for (size_t i = 0; i < s->panes.len; i++) {
                lmux_pane *p = s->panes.items[i];
                /* Use last activity time as proxy for focus time */
                if (p->last_activity_ms > latest_time) {
                    latest_time = p->last_activity_ms;
                    latest = p;
                }
            }
            if (latest) {
                target_cols = latest->pty_cols;
                target_rows = latest->pty_rows;
            }
            break;
        }
        default:
            return;
    }
    
    /* Apply to all panes */
    for (size_t i = 0; i < s->panes.len; i++) {
        pane_pty_set_size_one(s->panes.items[i], target_cols, target_rows);
    }
}

bool lmux_pane_pty_set_size(lmux_pane *p, int cols, int rows) {
    if (!p) return false;
    
    /* Apply size to the target pane first */
    bool ok = pane_pty_set_size_one(p, cols, rows);
    
    /* Then recalculate all panes in the surface per policy */
    if (p->surface) {
        surface_recalc_pane_sizes(p->surface);
    }
    
    return ok;
}

/* Internal: send keys to a single pane (does not fan out) */
static void pane_send_keys_one(lmux_pane *p, const char *keys) {
    if (!p || !keys) return;
    if (p->pty_fd < 0) {
        if (pane_spawn_pty(p) != 0) {
            return;
        }
    }
    ssize_t n = write(p->pty_fd, keys, strlen(keys));
    pane_agent_note_input(p);
    if (n < 0) {
    } else {
    }
}

void lmux_pane_send_keys(lmux_pane *p, const char *keys) {
    if (!p || !keys) return;
    
    /* If synchronize-panes is enabled on the surface, fan out to all panes */
    if (p->surface && p->surface->synchronize_panes) {
        for (size_t i = 0; i < p->surface->panes.len; i++) {
            lmux_pane *target = p->surface->panes.items[i];
            pane_send_keys_one(target, keys);
        }
        return;
    }
    
    /* Normal single-pane send */
    pane_send_keys_one(p, keys);
}

/* pane.attach {pane_id}: attach a view to a daemon pane. On success
 * *fd_out is the view pty master, which the server passes to the client
 * with SCM_RIGHTS (and then closes); the client renders it (VTE:
 * Vte.Pty.new_foreign_sync). See pane_view_attach for the relay. */
char *lmux_pane_attach_json(lmux_app *app, const char *request_json, int *fd_out) {
    if (fd_out) *fd_out = -1;
    char *out = malloc(512);
    if (!out) return NULL;
    if (!app || !request_json || !fd_out) {
        snprintf(out, 512, "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"bad request\"}}");
        return out;
    }
    /* request_json is the whole request: the pane id is an argument, i.e. a
     * top-level key of its "args" object (or, for older clients, of the
     * request itself). */
    char pid[64] = {0};
    const char *args = json_find_toplevel_key(request_json, "args", NULL);
    if (args && *args == '{') {
        json_extract_string(args, "pane_id", pid, sizeof pid);
        if (!pid[0]) json_extract_string(args, "id", pid, sizeof pid);
    }
    if (!pid[0]) json_extract_string(request_json, "pane_id", pid, sizeof pid);
    if (!pid[0]) {
        snprintf(out, 512, "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing pane_id\"}}");
        return out;
    }
    pthread_rwlock_wrlock(&app->rw_lock);
    lmux_pane *p = app_find_pane(app, (lmux_id)atol(pid));
    if (!p) {
        pthread_rwlock_unlock(&app->rw_lock);
        snprintf(out, 512, PANE_NOT_FOUND_JSON);
        return out;
    }
    int m = pane_view_attach(p);
    if (m < 0) {
        pthread_rwlock_unlock(&app->rw_lock);
        snprintf(out, 512, "{\"ok\":false,\"error\":{\"code\":\"attach_failed\",\"message\":\"cannot open view pty\"}}");
        return out;
    }
    snprintf(out, 512,
        "{\"ok\":true,\"result\":{\"pane_id\":%u,\"surface_id\":%u,\"workspace_id\":%u,"
        "\"cols\":%d,\"rows\":%d,\"transport\":\"scm_rights\"}}",
        p->id, p->surface ? p->surface->id : 0, p->owner ? p->owner->id : 0,
        p->pty_cols, p->pty_rows);
    pthread_rwlock_unlock(&app->rw_lock);
    *fd_out = m;
    return out;
}
