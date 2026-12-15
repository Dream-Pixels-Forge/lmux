/*
 * main.c - lmux CLI entry point.
 *
 * The lmux CLI connects to a running lmux daemon/app via a Unix
 * domain socket, sends a JSON command, and prints the response.
 *
 * In daemon mode (lmux daemon), it starts a headless lmux instance
 * with a socket server — useful for testing and scripting without
 * the GTK UI.
 *
 * Usage:
 *   lmux <command> [args...]
 *   lmux --socket <path> <command> [args...]
 *   lmux --json <command> [args...]    # raw JSON output
 *   lmux daemon                         # start headless daemon
 *   lmux help                           # show help
 *   lmux version                        # show version
 */
#define _GNU_SOURCE      /* SO_PEERCRED, struct ucred (implies POSIX 2008) */


#include "lmux.h"
#include "lmux_json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <time.h>

/* Suppress format-truncation warnings in tmux translation functions.
 * The buffers are sized appropriately; GCC can't prove it at compile time. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"

/* ------------------------------------------------------------------ */
/* Graceful shutdown for daemon mode                                    */
/* ------------------------------------------------------------------ */

static volatile sig_atomic_t daemon_should_exit = 0;
static lmux_app *daemon_app_global = NULL;

/* Async-signal-safe SIGCHLD handler: reap terminated children immediately. */
/* SIGCHLD only needs to wake the main loop's poll(); the tick reaps.
 * Reaping here with waitpid(-1) took pane children before the core could
 * read their exit status, so pane-died/pane-exited hooks never fired and
 * exit codes were lost. lmux_app_tick() checks each pane's own child first
 * and then reaps any other exited child (reap_stray_children). */
static void sigchld_handler(int sig) {
    (void)sig;
}

/* SIGTERM/SIGINT handler: just set the exit flag.
 * The actual cleanup (snapshot save, app quit) runs in the
 * main loop to avoid calling async-unsafe functions. */
static void handle_signal(int sig) {
    (void)sig;
    daemon_should_exit = 1;
}
/* ------------------------------------------------------------------ */
/* Socket client helpers                                                */
/* ------------------------------------------------------------------ */

static int connect_socket(const char *path) {
    struct sockaddr_un addr;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        fprintf(stderr, "lmux: socket() failed: %s\n", strerror(errno));
        return -1;
    }
    /* Set FD_CLOEXEC so the socket is not inherited by forked processes */
    fcntl(fd, F_SETFD, FD_CLOEXEC);

    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof addr.sun_path - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        fprintf(stderr, "lmux: connect(%s) failed: %s\n",
                path, strerror(errno));
        close(fd);
        return -1;
    }
    /* Only talk to a daemon run by this user. Without XDG_RUNTIME_DIR the
     * default socket is /tmp/lmux.sock, which another local user could
     * create first and then receive our send-keys payloads. The daemon
     * already checks its peers the same way (SO_PEERCRED). */
    struct ucred cred;
    socklen_t cred_len = sizeof cred;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0) {
        fprintf(stderr, "lmux: cannot check who owns %s: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    if (cred.uid != getuid()) {
        fprintf(stderr, "lmux: refusing %s: it is served by uid %u, not you (uid %u)\n",
                path, (unsigned)cred.uid, (unsigned)getuid());
        close(fd);
        return -1;
    }
    return fd;
}

static char *send_request(int fd, const char *json_request) {
    /* Send request with trailing newline (server reads until \n). */
    size_t len = strlen(json_request);
    bool need_nl = (len == 0 || json_request[len - 1] != '\n');
    size_t wlen = len + (need_nl ? 1 : 0);
    char *wbuf = malloc(wlen + 1);
    memcpy(wbuf, json_request, len);
    if (need_nl) wbuf[len] = '\n';
    wbuf[wlen] = '\0';
    ssize_t wr = write(fd, wbuf, wlen);
    free(wbuf);
    if (wr != (ssize_t)wlen) {
        fprintf(stderr, "lmux: write failed: %s\n", strerror(errno));
    }
    /* Read response — stop at first complete JSON line (response framing).
     * The server writes one JSON object followed by a newline, then
     * calls shutdown(client_fd, SHUT_WR) so the client's read returns
     * immediately with the data read (not blocking forever on EOF).
     * This avoids the fd-inheritance issue where forked PTY children
     * hold the socket and prevent EOF delivery.
     */
    size_t cap = 65536;
    size_t n = 0;
    char *buf = malloc(cap);
    if (!buf) {
        fprintf(stderr, "lmux: out of memory\n");
        return NULL;
    }
    ssize_t r;
    bool found_newline = false;
    while ((r = read(fd, buf + n, cap - n - 1)) > 0) {
        n += (size_t)r;
        /* Check if we found a newline terminator */
        for (size_t i = 0; i < n - 1; i++) {
            if (buf[i] == '\n') {
                found_newline = true;
                /* Truncate at the newline */
                n = i + 1;  /* Include the newline */
                buf[i] = '\0';  /* Null-terminate at the newline */
                break;
            }
        }
        if (found_newline) break;
        /* Grow buffer if needed */
        if (n >= cap - 1) {
            cap *= 2;
            char *new_buf = realloc(buf, cap);
            if (!new_buf) {
                fprintf(stderr, "lmux: out of memory\n");
            }
            buf = new_buf;
        }
    }
    buf[n] = 0;
    return buf;
}

/* ------------------------------------------------------------------ */
/* JSON builder (minimal, no deps)                                     */
/* ------------------------------------------------------------------ */

/* Escape a string for safe inclusion in a JSON string value.
 * Writes to `out` (capacity `cap`), returns bytes written (excluding NUL). */
static size_t json_escape(const char *in, char *out, size_t cap) {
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

/* ------------------------------------------------------------------ */
/* Tmux compatibility layer                                            */
/* ------------------------------------------------------------------ */
/* Translate tmux-style commands to lmux JSON commands.
 * This allows users familiar with tmux to use tmux commands that
 * get translated to lmux equivalents.
 *
 * Supported tmux commands:
 *   new-session [-s name]              → workspace.create
 *   kill-session [-t name]             → workspace.close
 *   split-window [-h|-v] [-t target]   → surface.split
 *   select-pane [-t target]            → pane.focus
 *   select-window [-t target]          → workspace.select
 *   list-sessions                      → workspace.list
 *   list-panes                         → surface.list
 *   send-keys [-t target] text         → pane.send_text
 *   rename-session [-t old] new        → workspace.rename
 *   kill-server                        → app.quit
 */

/* Translate tmux-style arguments to an lmux JSON command.
 * argv[0] is "tmux" (the subcommand name), argv[1] is the tmux command.
 * Returns a malloc'd JSON string, or NULL on error. */
static char *translate_tmux_command(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "lmux tmux: missing tmux command\n");
        fprintf(stderr, "Usage: lmux tmux <command> [args...]\n");
        fprintf(stderr, "Tmux commands: new-session, kill-session, split-window,\n");
        fprintf(stderr, "  select-pane, select-window, list-sessions, list-panes,\n");
        fprintf(stderr, "  send-keys, rename-session, kill-server\n");
    }

    const char *tmux_cmd = argv[1];
    char args_buf[4096];
    size_t args_len = 0;
    char _esc[4096];
    char *json = malloc(8192);

    /* new-session [-s name] [-d] [-x width] [-y height]
     * → workspace.create {"title": name} */
    if (strcmp(tmux_cmd, "new-session") == 0) {
        const char *name = NULL;
        int i = 2;
        /* Check for -s flag */
        while (i < argc) {
            if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
                name = argv[i + 1];
                i += 2;
            } else {
                i++;
            }
        }
        if (!name) name = "tmux-session";
        args_len = snprintf(args_buf, sizeof args_buf,
            "\"title\":\"%s\"", (json_escape(name, _esc, sizeof _esc), _esc));
        snprintf(json, 8192, "{\"cmd\":\"workspace.create\",\"args\":{%s}}", args_buf);
        return json;
    }

    /* kill-session [-t target] [-a]
     * → workspace.close {"id": target} */
    if (strcmp(tmux_cmd, "kill-session") == 0) {
        const char *target = NULL;
        int i = 2;
        while (i < argc) {
            if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
                target = argv[i + 1];
                i += 2;
            } else {
                i++;
            }
        }
        if (target) {
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"id\":\"%s\"", (json_escape(target, _esc, sizeof _esc), _esc));
            snprintf(json, 8192, "{\"cmd\":\"workspace.close\",\"args\":{%s}}", args_buf);
        } else {
            snprintf(json, 8192, "{\"cmd\":\"workspace.close\",\"args\":{}}");
        }
        return json;
    }

    /* split-window [-h|-v] [-p percentage] [-t target] [command]
     * → surface.split {"direction": "horizontal"|"vertical"} */
    if (strcmp(tmux_cmd, "split-window") == 0) {
        const char *direction = "horizontal";  /* tmux default: split horizontally */
        const char *target = NULL;
        int i = 2;
        while (i < argc) {
            if (strcmp(argv[i], "-h") == 0) {
                direction = "horizontal";
                i++;
            } else if (strcmp(argv[i], "-v") == 0) {
                direction = "vertical";
                i++;
            } else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
                target = argv[i + 1];
                i += 2;
            } else if (argv[i][0] != '-') {
                /* positional arg is the command — ignore for now */
                i++;
            } else {
                i++;
            }
        }
        args_len = snprintf(args_buf, sizeof args_buf,
            "\"direction\":\"%s\"", (json_escape(direction, _esc, sizeof _esc), _esc));
        if (target) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len,
                ",\"surface_id\":\"%s\"", (json_escape(target, _esc, sizeof _esc), _esc));
        }
        snprintf(json, 8192, "{\"cmd\":\"surface.split\",\"args\":{%s}}", args_buf);
        return json;
    }

    /* select-pane [-t target]
     * → pane.focus {"id": target} */
    if (strcmp(tmux_cmd, "select-pane") == 0) {
        const char *target = NULL;
        int i = 2;
        while (i < argc) {
            if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
                target = argv[i + 1];
                i += 2;
            } else {
                i++;
            }
        }
        if (target) {
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"id\":\"%s\"", (json_escape(target, _esc, sizeof _esc), _esc));
            snprintf(json, 8192, "{\"cmd\":\"pane.focus\",\"args\":{%s}}", args_buf);
        } else {
            snprintf(json, 8192, "{\"cmd\":\"pane.focus\",\"args\":{}}");
        }
        return json;
    }

    /* select-window [-t target]
     * → workspace.select {"id": target} */
    if (strcmp(tmux_cmd, "select-window") == 0) {
        const char *target = NULL;
        int i = 2;
        while (i < argc) {
            if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
                target = argv[i + 1];
                i += 2;
            } else {
                i++;
            }
        }
        if (target) {
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"id\":\"%s\"", (json_escape(target, _esc, sizeof _esc), _esc));
            snprintf(json, 8192, "{\"cmd\":\"workspace.select\",\"args\":{%s}}", args_buf);
        } else {
            snprintf(json, 8192, "{\"cmd\":\"workspace.select\",\"args\":{}}");
        }
        return json;
    }

    /* list-sessions → workspace.list */
    if (strcmp(tmux_cmd, "list-sessions") == 0 || strcmp(tmux_cmd, "ls") == 0) {
        snprintf(json, 8192, "{\"cmd\":\"workspace.list\",\"args\":{}}");
        return json;
    }

    /* list-panes → surface.list */
    if (strcmp(tmux_cmd, "list-panes") == 0 || strcmp(tmux_cmd, "lsp") == 0) {
        const char *target = NULL;
        int i = 2;
        while (i < argc) {
            if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
                target = argv[i + 1];
                i += 2;
            } else {
                i++;
            }
        }
        if (target) {
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"workspace_id\":\"%s\"", (json_escape(target, _esc, sizeof _esc), _esc));
            snprintf(json, 8192, "{\"cmd\":\"surface.list\",\"args\":{%s}}", args_buf);
        } else {
            snprintf(json, 8192, "{\"cmd\":\"surface.list\",\"args\":{}}");
        }
        return json;
    }

    /* send-keys [-t target] [-X key] text
     * → pane.send_text {"id": target, "text": text}
     * → pane.copy_mode.move {"key": key} (when -X is used) */
    if (strcmp(tmux_cmd, "send-keys") == 0 || strcmp(tmux_cmd, "send") == 0) {
        const char *target = NULL;
        const char *text = NULL;
        const char *x_key = NULL;
        int i = 2;
        while (i < argc) {
            if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
                target = argv[i + 1];
                i += 2;
            } else if (strcmp(argv[i], "-X") == 0 && i + 1 < argc) {
                x_key = argv[i + 1];
                i += 2;
            } else if (argv[i][0] != '-') {
                text = argv[i];
                i++;
            } else {
                i++;
            }
        }
        if (x_key) {
            /* -X flag: dispatch copy mode command */
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"key\":\"%s\"", (json_escape(x_key, _esc, sizeof _esc), _esc));
            if (target) {
                /* target format: workspace_id:pane_id or just pane_id */
                /* For now, assume target is pane_id and use focused workspace */
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len,
                    ",\"pane_id\":\"%s\"", (json_escape(target, _esc, sizeof _esc), _esc));
            }
            snprintf(json, 8192, "{\"cmd\":\"pane.copy_mode.move\",\"args\":{%s}}", args_buf);
        } else if (text) {
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"text\":\"%s\"", (json_escape(text, _esc, sizeof _esc), _esc));
            if (target) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len,
                    ",\"surface_id\":\"%s\"", (json_escape(target, _esc, sizeof _esc), _esc));
            }
            snprintf(json, 8192, "{\"cmd\":\"pane.send_text\",\"args\":{%s}}", args_buf);
        } else {
            snprintf(json, 8192, "{\"cmd\":\"pane.send_text\",\"args\":{}}");
        }
        return json;
    }

    /* rename-session [-t old] new
     * → workspace.rename {"id": old, "title": new} */
    if (strcmp(tmux_cmd, "rename-session") == 0) {
        const char *old_name = NULL;
        const char *new_name = NULL;
        int i = 2;
        while (i < argc) {
            if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
                old_name = argv[i + 1];
                i += 2;
            } else if (argv[i][0] != '-') {
                if (!new_name) new_name = argv[i];
                i++;
            } else {
                i++;
            }
        }
        if (old_name && new_name) {
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"id\":\"%s\",\"title\":\"%s\"",
                (json_escape(old_name, _esc, sizeof _esc), _esc),
                (json_escape(new_name, _esc, sizeof _esc), _esc));
            snprintf(json, 8192, "{\"cmd\":\"workspace.rename\",\"args\":{%s}}", args_buf);
        } else if (new_name) {
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"title\":\"%s\"", (json_escape(new_name, _esc, sizeof _esc), _esc));
            snprintf(json, 8192, "{\"cmd\":\"workspace.rename\",\"args\":{%s}}", args_buf);
        } else {
            fprintf(stderr, "lmux tmux: rename-session requires a new name\n");
            free(json);
            json = NULL;
        }
        return json;
    }

    /* kill-server → app.quit */
    if (strcmp(tmux_cmd, "kill-server") == 0) {
        snprintf(json, 8192, "{\"cmd\":\"app.quit\",\"args\":{}}");
        return json;
    }

    /* Unknown tmux command */
    fprintf(stderr, "lmux tmux: unknown command: %s\n", tmux_cmd);
    fprintf(stderr, "Supported: new-session, kill-session, split-window,\n");
    fprintf(stderr, "  select-pane, select-window, list-sessions, list-panes,\n");
    fprintf(stderr, "  send-keys, rename-session, kill-server\n");
    free(json);
    /* Must return: falling off the end of this non-void function handed
     * main() an indeterminate pointer, which it then free()d — ASan reported
     * `bad-free` and glibc aborted with "double free or corruption".
     * NULL is already the documented "nothing to send" result. */
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Command-to-JSON translation                                         */
/* ------------------------------------------------------------------ */

/* Build a JSON command string from argc/argv.
 * Called with argv starting at the command name.
 * Returns a malloc'd string. */
/* Socket path this invocation talks to (set in main before dispatch). */
static const char *g_socket_path = NULL;

static char *build_json_command(int argc, char **argv) {

    /* Normalize command name: translate hyphens to underscores */
    char cmd_normalized[128];
    snprintf(cmd_normalized, sizeof cmd_normalized, "%s", argv[0]);
    for (char *p = cmd_normalized; *p; p++) {
        if (*p == '-') *p = '_';
    }

    /* Join a two-token `group sub` form into `group.sub`, shifting argv so the
     * rest of this function sees the subcommand's arguments. gui/hooks_setup.py
     * invokes `lmux hooks add <event> <script>`; without this the bare-word
     * shorthand below would map `hooks` to `hooks.list` and silently ignore the
     * subcommand while still exiting 0. */
    if (argc >= 2 && (strcmp(cmd_normalized, "hooks") == 0 ||
                      strcmp(cmd_normalized, "agent") == 0 ||
                      strcmp(cmd_normalized, "naming") == 0 ||
                      strcmp(cmd_normalized, "ssh") == 0)) {
        const char *sub = argv[1];
        if (sub[0] != '-') {
            char joined[160];
            snprintf(joined, sizeof joined, "%s.%s", cmd_normalized, sub);
            argv++;
            argc--;
            snprintf(cmd_normalized, sizeof cmd_normalized, "%s", joined);
        }
    }
    for (char *p = cmd_normalized; *p; p++) {
        if (*p == '-') *p = '_';
    }
    /* `list-commands` / `list_commands` both target the registry query; the
     * daemon's canonical name uses a hyphen, so restore it after the hyphen
     * -> underscore normalisation above. */
    if (strcmp(cmd_normalized, "list_commands") == 0) {
        snprintf(cmd_normalized, sizeof cmd_normalized, "list-commands");
    }
    const char *cmd = cmd_normalized;
    size_t args_len = 0;
    char args_buf[4096];
    char _esc[4096];  /* scratch buffer for json_escape */
    args_buf[0] = 0;

    /* snapshot.save [path] */
    if (strcmp(cmd, "snapshot.save") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"path\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* snapshot.load [path] */
    else if (strcmp(cmd, "snapshot.load") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"path\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }

    /* refresh-client [-B name:what:format | -B name] (ISS-0029 control subscriptions) */
    if (strcmp(cmd, "refresh-client") == 0 || strcmp(cmd, "refresh_client") == 0) {
        const char *spec = NULL;
        for (int ri = 1; ri < argc; ri++) {
            if (strcmp(argv[ri], "-B") == 0 && ri + 1 < argc) {
                spec = argv[ri + 1];
                break;
            }
        }
        if (spec) {
            if (strchr(spec, ':')) {
                args_len = snprintf(args_buf, sizeof args_buf,
                    "\"subscription\":\"%s\"", (json_escape(spec, _esc, sizeof _esc), _esc));
            } else {
                args_len = snprintf(args_buf, sizeof args_buf,
                    "\"unsubscribe\":\"%s\"", (json_escape(spec, _esc, sizeof _esc), _esc));
            }
        }
        /* bare refresh-client: args stay empty (status ack from daemon) */
    }

    /* control.attach / attach-session → control session entry (ISS-0029).
     * The daemon upgrades the connection to framed control mode when the
     * first request is control.attach; `lmux -C attach-session` (tmux form)
     * is the interactive entry point. */
    if (strcmp(cmd, "control.attach") == 0 || strcmp(cmd, "control_attach") == 0 ||
        strcmp(cmd, "attach-session") == 0 || strcmp(cmd, "attach_session") == 0) {
        snprintf(cmd_normalized, sizeof cmd_normalized, "control.attach");
        cmd = cmd_normalized;
    }

    /* move-surface <id> <target_ws> [source_ws] */
    else if (strcmp(cmd, "move-surface") == 0 || strcmp(cmd, "move_surface") == 0) {
        if (argc >= 3) {
            args_len = snprintf(args_buf, sizeof args_buf,
                                "\"id\":\"%s\",\"target_workspace_id\":\"%s\"", argv[1], argv[2]);
            if (argc >= 4) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[3], _esc, sizeof _esc), _esc));
            }
        }
    }

    /* surface.rename <id> <title> [ws_id] */
    else if (strcmp(cmd, "surface.rename") == 0) {
        if (argc >= 3) {
            args_len = snprintf(args_buf, sizeof args_buf,
                                "\"id\":\"%s\",\"title\":\"%s\"", argv[1], argv[2]);
            if (argc >= 4) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[3], _esc, sizeof _esc), _esc));
            }
        }
    }

    /* events */
    if (strcmp(cmd, "events") == 0) {
        /* args: {} — args_len stays 0 */
    }
    /* pane.resize <direction> [cols] [rows] [surface_id] [workspace_id] */
    else if (strcmp(cmd, "pane.resize") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"direction\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        if (argc >= 3) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"cols\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
        }
        if (argc >= 4) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"rows\":\"%s\"", (json_escape(argv[3], _esc, sizeof _esc), _esc));
        }
        if (argc >= 5) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"surface_id\":\"%s\"", (json_escape(argv[4], _esc, sizeof _esc), _esc));
        }
        if (argc >= 6) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[5], _esc, sizeof _esc), _esc));
        }
    }
    /* pane.focus_dir <dx> [dy] */
    else if (strcmp(cmd, "pane.focus_dir") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"dx\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
            if (argc >= 3) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"dy\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
            }
        }
    }
    /* workspace.refresh [workspace_id] */
    else if (strcmp(cmd, "workspace.refresh") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"workspace_id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* read-screen [surface_id] [workspace_id] */
    else if (strcmp(cmd, "read_screen") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"surface_id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
            if (argc >= 3) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
            }
        }
    }
    /* capture-pane [surface_id] [workspace_id] — alias for read-screen */
    else if (strcmp(cmd, "capture_pane") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"surface_id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
            if (argc >= 3) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
            }
        }
    }
    /* buffer.set [name] <data> */
    else if (strcmp(cmd, "buffer.set") == 0) {
        if (argc >= 2) {
            /* If first arg doesn't look like a flag, treat as data with auto-name */
            if (argv[1][0] != '-') {
                if (argc >= 3) {
                    /* First arg is name, rest is data */
                    args_len = snprintf(args_buf, sizeof args_buf,
                        "\"name\":\"%s\",\"data\":\"%s\"",
                        (json_escape(argv[1], _esc, sizeof _esc), _esc),
                        (json_escape(argv[2], _esc, sizeof _esc), _esc));
                } else {
                    /* Only data, auto-generate name */
                    args_len = snprintf(args_buf, sizeof args_buf,
                        "\"data\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
                }
            }
        }
    }
    /* buffer.get <name> */
    else if (strcmp(cmd, "buffer.get") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"name\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
    }
    /* buffer.list */
    else if (strcmp(cmd, "buffer.list") == 0) {
        /* args: {} */
    }
    /* buffer.delete <name> */
    else if (strcmp(cmd, "buffer.delete") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"name\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
    }
    /* buffer.save <name> <path> */
    else if (strcmp(cmd, "buffer.save") == 0 && argc >= 3) {
        args_len = snprintf(args_buf, sizeof args_buf,
            "\"name\":\"%s\",\"path\":\"%s\"",
            (json_escape(argv[1], _esc, sizeof _esc), _esc),
            (json_escape(argv[2], _esc, sizeof _esc), _esc));
    }
    /* buffer.load <name> <path> */
    else if (strcmp(cmd, "buffer.load") == 0 && argc >= 3) {
        args_len = snprintf(args_buf, sizeof args_buf,
            "\"name\":\"%s\",\"path\":\"%s\"",
            (json_escape(argv[1], _esc, sizeof _esc), _esc),
            (json_escape(argv[2], _esc, sizeof _esc), _esc));
    }
    /* buffer.capture_pane [surface_id] [workspace_id] <buffer_name> [-S start] [-E end] */
    else if (strcmp(cmd, "buffer.capture_pane") == 0) {
        const char *buf_name = NULL;
        const char *start_line = "0";
        const char *end_line = "-1";
        const char *surface_id = NULL;
        const char *workspace_id = NULL;
        
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "-S") == 0 && i + 1 < argc) {
                start_line = argv[++i];
            } else if (strcmp(argv[i], "-E") == 0 && i + 1 < argc) {
                end_line = argv[++i];
            } else if (surface_id == NULL && workspace_id == NULL) {
                /* First positional could be surface_id or buffer_name */
                /* We'll use a simple heuristic: if more args follow, it's surface_id */
                if (i + 1 < argc && argv[i + 1][0] != '-') {
                    surface_id = argv[i];
                } else {
                    buf_name = argv[i];
                }
            } else if (workspace_id == NULL) {
                workspace_id = argv[i];
            } else if (buf_name == NULL) {
                buf_name = argv[i];
            }
        }
        
        if (buf_name) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"buffer_name\":\"%s\"", (json_escape(buf_name, _esc, sizeof _esc), _esc));
            if (surface_id) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"surface_id\":\"%s\"", (json_escape(surface_id, _esc, sizeof _esc), _esc));
            }
            if (workspace_id) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(workspace_id, _esc, sizeof _esc), _esc));
            }
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"start_line\":\"%s\",\"end_line\":\"%s\"", start_line, end_line);
        }
    }
    /* buffer.limit [limit] */
    else if (strcmp(cmd, "buffer.limit") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"limit\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* buffer.count */
    else if (strcmp(cmd, "buffer.count") == 0) {
        /* args: {} */
    }
    /* capabilities */
    else if (strcmp(cmd, "capabilities") == 0) {
        /* args: {} — args_len stays 0 */
    }

    /* Translate common positional args to JSON params. */
    /* workspace.reorder <from> <to> */
    if (strcmp(cmd, "workspace.reorder") == 0 && argc >= 3) {
        args_len = snprintf(args_buf, sizeof args_buf,
                            "\"from_index\":\"%s\",\"to_index\":\"%s\"", argv[1], argv[2]);
    }
    /* surface.focus <id> [workspace_id] */
    else if (strcmp(cmd, "surface.focus") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        if (argc >= 3) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
        }
    }
    /* surface.send-key <key> [surface_id] [workspace_id] */
    else if (strcmp(cmd, "surface.send_key") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"text\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        if (argc >= 3) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"surface_id\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
        }
        if (argc >= 4) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[3], _esc, sizeof _esc), _esc));
        }
    }
    /* notification.clear */
    else if (strcmp(cmd, "notification.clear") == 0) {
        /* args: {} — args_len stays 0 */
    }
    /* notification.mark-read [seq] */
    else if (strcmp(cmd, "notification.mark_read") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"seq\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* browser.open <url> */
    else if (strcmp(cmd, "browser.open") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"url\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
    }
    /* browser.click <selector> */
    else if (strcmp(cmd, "browser.click") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"selector\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
    }
    /* browser.fill <selector> <value> */
    else if (strcmp(cmd, "browser.fill") == 0 && argc >= 3) {
        args_len = snprintf(args_buf, sizeof args_buf,
            "\"selector\":\"%s\",\"value\":\"%s\"",
            (json_escape(argv[1], _esc, sizeof _esc), _esc),
            (json_escape(argv[2], _esc, sizeof _esc), _esc));
    }
    /* browser.evaluate <js> */
    else if (strcmp(cmd, "browser.evaluate") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"js\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
    }
    /* browser.screenshot [path] */
    else if (strcmp(cmd, "browser.screenshot") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"path\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* workspace.create <title> [--cwd DIR] */
    else if (strcmp(cmd, "workspace.create") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"title\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        for (int i = 2; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--cwd") != 0) continue;
            json_escape(argv[i + 1], _esc, sizeof _esc);
            int w = snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"cwd\":\"%s\"", _esc);
            if (w < 0 || (size_t)w >= sizeof args_buf - args_len) return NULL;
            args_len += w;
            break;
        }
    }
    /* workspace close <id> */
    else if (strcmp(cmd, "workspace.close") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
    }
    /* workspace select <id> */
    else if (strcmp(cmd, "workspace.select") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
    }
    /* workspace rename <id> <title> */
    else if (strcmp(cmd, "workspace.rename") == 0 && argc >= 3) {
        /* Escape both arguments (#5). Interpolating argv raw produced
         * malformed JSON for any title containing a quote, truncating the
         * title and allowing injection of extra protocol arguments.
         * json_escape_str is not reentrant, so two buffers are required. */
        static char _esc_id[1024], _esc_title[1024];
        args_len = snprintf(args_buf, sizeof args_buf,
                            "\"id\":\"%s\",\"title\":\"%s\"",
                            (json_escape(argv[1], _esc_id, sizeof _esc_id), _esc_id),
                            (json_escape(argv[2], _esc_title, sizeof _esc_title), _esc_title));
    }
    /* surface.create [workspace_id] [title] */
    else if (strcmp(cmd, "surface.create") == 0) {
        if (argc >= 2) args_len = snprintf(args_buf, sizeof args_buf, "\"workspace_id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        if (argc >= 3) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"title\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
        }
    }
    /* surface.close <surface_id> [workspace_id] */
    else if (strcmp(cmd, "surface.close") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        if (argc >= 3) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
        }
    }
    /* surface.split <direction> [surface_id] [workspace_id] */
    else if (strcmp(cmd, "surface.split") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"direction\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        if (argc >= 3) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"surface_id\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
        }
        if (argc >= 4) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[3], _esc, sizeof _esc), _esc));
        }
    }
    /* pane.focus <pane_id> [workspace_id] */
    else if (strcmp(cmd, "pane.focus") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        if (argc >= 3) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
        }
    }
    /* surface.send_text <text> [surface_id] [workspace_id] */
    else if (strcmp(cmd, "surface.send_text") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"text\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        if (argc >= 3) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"surface_id\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
        }
        if (argc >= 4) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[3], _esc, sizeof _esc), _esc));
        }
    }
    /* notification.ring.add <pane_id> [reason] / notification.ring.clear <pane_id>
     * (pane_id defaults to $LMUX_PANE_ID inside a pane, see below) */
    else if ((strcmp(cmd, "notification.ring.add") == 0 || strcmp(cmd, "notification.ring") == 0 ||
              strcmp(cmd, "notification.ring.clear") == 0) && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"pane_id\":\"%s\"",
                            (json_escape(argv[1], _esc, sizeof _esc), _esc));
        if (argc >= 3 && strcmp(cmd, "notification.ring.clear") != 0) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len,
                                 ",\"reason\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
        }
    }
    /* notification.create <text> [waiting] [workspace_id] */
    else if (strcmp(cmd, "notification.create") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"text\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        if (argc >= 3) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len,
                ",\"waiting\":%s", strcmp(argv[2], "true") == 0 ? "true" : "false");
        }
        if (argc >= 4) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[3], _esc, sizeof _esc), _esc));
        }
    }
    /* events */
    else if (strcmp(cmd, "events") == 0) {
        /* args: {} — stays 0-length */
    }
    /* capabilities */
    else if (strcmp(cmd, "capabilities") == 0) {
        /* args: {} — stays 0-length */
    }
    /* workspace.refresh */
    else if (strcmp(cmd, "workspace.refresh") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"workspace_id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* pane.resize */
    else if (strcmp(cmd, "pane.resize") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"direction\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
        if (argc >= 3) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"surface_id\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
        }
        if (argc >= 4) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[3], _esc, sizeof _esc), _esc));
        }
    }
    /* pane.focus_dir */
    else if (strcmp(cmd, "pane.focus_dir") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"dx\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
        if (argc >= 3) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"dy\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
        }
    }
    /* reload-config */
    else if (strcmp(cmd, "reload_config") == 0) {
        /* args: {} — args_len stays 0 */
    }
    /* workspace.env [key] [value] */
    else if (strcmp(cmd, "workspace.env") == 0 || strcmp(cmd, "workspace_env") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"key\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
            if (argc >= 3) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"value\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
            }
        }
    }
    /* pipe-pane <id> <command> */
    else if (strcmp(cmd, "pipe_pane") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
            if (argc >= 3) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"command\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
            }
        }
    }
    /* display-message <message> */
    else if (strcmp(cmd, "display_message") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"message\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* wait-for <name> <action> */
    else if (strcmp(cmd, "wait_for") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"name\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
            if (argc >= 3) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"action\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
            }
        }
    }
    /* clear-history — no args */
    else if (strcmp(cmd, "clear_history") == 0) {
        /* args: {} — args_len stays 0 */
    }
    /* respawn-pane [id] */
    else if (strcmp(cmd, "respawn-pane") == 0 || strcmp(cmd, "respawn_pane") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* reorder-surface <id> <index> */
    else if (strcmp(cmd, "reorder-surface") == 0 || strcmp(cmd, "reorder_surface") == 0) {
        if (argc >= 3) {
            args_len = snprintf(args_buf, sizeof args_buf,
                                "\"id\":\"%s\",\"index\":\"%s\"", argv[1], argv[2]);
        }
    }
    /* swap-pane <id1> <id2> */
    else if (strcmp(cmd, "swap-pane") == 0 || strcmp(cmd, "swap_pane") == 0) {
        if (argc >= 3) {
            args_len = snprintf(args_buf, sizeof args_buf,
                                "\"id1\":\"%s\",\"id2\":\"%s\"", argv[1], argv[2]);
        }
    }
    /* break-pane [id] */
    else if (strcmp(cmd, "break-pane") == 0 || strcmp(cmd, "break_pane") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* join-pane <source_id> <destination_id> */
    else if (strcmp(cmd, "join-pane") == 0 || strcmp(cmd, "join_pane") == 0) {
        if (argc >= 3) {
            args_len = snprintf(args_buf, sizeof args_buf,
                                "\"source_id\":\"%s\",\"destination_id\":\"%s\"", argv[1], argv[2]);
        }
    }
    /* ssh <user@host> [port] */
    else if (strcmp(cmd, "ssh") == 0 && argc >= 2) {
        args_len = snprintf(args_buf, sizeof args_buf, "\"host\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        if (argc >= 3) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"port\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
        }
        }


    /* session.save / session.restore — no args */
    else if (strcmp(cmd, "session.save") == 0 || strcmp(cmd, "session.restore") == 0) {
        /* args: {} — args_len stays 0 */
    }
    /* config.get [key] */
    else if (strcmp(cmd, "config.get") == 0 || strcmp(cmd, "config_get") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"key\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* config.set <key> <value> */
    else if (strcmp(cmd, "config.set") == 0 || strcmp(cmd, "config_set") == 0) {
        if (argc >= 3) {
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"key\":\"%s\",\"value\":\"%s\"", argv[1], argv[2]);
        }
    }
    /* workspace.group.create <name> */
    else if (strcmp(cmd, "workspace.group.create") == 0 || strcmp(cmd, "workspace_group_create") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"name\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* workspace.group.list — no args */
    else if (strcmp(cmd, "workspace.group.list") == 0 || strcmp(cmd, "workspace_group_list") == 0) {
        /* args: {} — args_len stays 0 */
    }
    /* workspace.group.add <name> <ws_id> */
    else if (strcmp(cmd, "workspace.group.add") == 0 || strcmp(cmd, "workspace_group_add") == 0) {
        if (argc >= 3) {
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"name\":\"%s\",\"workspace_id\":\"%s\"", argv[1], argv[2]);
        }
    }
    /* workspace.group.remove <name> <ws_id> */
    else if (strcmp(cmd, "workspace.group.remove") == 0 || strcmp(cmd, "workspace_group_remove") == 0) {
        if (argc >= 3) {
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"name\":\"%s\",\"workspace_id\":\"%s\"", argv[1], argv[2]);
        }
    }
    /* agent.spawn <name> <command> [workspace_id] */
    else if (strcmp(cmd, "agent.spawn") == 0 || strcmp(cmd, "agent_spawn") == 0) {
        if (argc >= 3) {
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"name\":\"%s\",\"command\":\"%s\"", argv[1], argv[2]);
            if (argc >= 4) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"workspace_id\":\"%s\"", (json_escape(argv[3], _esc, sizeof _esc), _esc));
            }
        }
    }
    /* agent.report <state> [--agent A] [--reason R] [--session S] [--pane P]
     * [--from-stdin]: an agent hook reports its state. --from-stdin reads the
     * hook's JSON payload and takes the reason from "message", "reason" or
     * "tool_name", and the session from "session_id", unless given as flags. */
    else if (strcmp(cmd, "agent.report") == 0 || strcmp(cmd, "agent_report") == 0) {
        const char *state = NULL, *agent = NULL, *reason = NULL, *session = NULL, *pane = NULL;
        bool from_stdin = false;
        for (int i = 1; i < argc; i++) {
            const char *a = argv[i];
            bool has_val = i + 1 < argc;
            if (strcmp(a, "--agent") == 0 && has_val) agent = argv[++i];
            else if (strcmp(a, "--reason") == 0 && has_val) reason = argv[++i];
            else if (strcmp(a, "--session") == 0 && has_val) session = argv[++i];
            else if (strcmp(a, "--pane") == 0 && has_val) pane = argv[++i];
            else if (strcmp(a, "--state") == 0 && has_val) state = argv[++i];
            else if (strcmp(a, "--from-stdin") == 0) from_stdin = true;
            else if (a[0] != '-' && !state) state = a;
        }
        if (!state) return NULL;
        static char in_reason[256], in_session[96];
        if (from_stdin) {
            static char payload[65536];
            size_t n = 0;
            ssize_t r;
            while (n < sizeof payload - 1 &&
                   (r = read(STDIN_FILENO, payload + n, sizeof payload - 1 - n)) > 0)
                n += (size_t)r;
            payload[n] = 0;
            if (!reason && (lmux_json_extract_top_string(payload, "message", in_reason, sizeof in_reason) ||
                            lmux_json_extract_top_string(payload, "reason", in_reason, sizeof in_reason) ||
                            lmux_json_extract_top_string(payload, "tool_name", in_reason, sizeof in_reason)))
                reason = in_reason;
            if (!session && lmux_json_extract_top_string(payload, "session_id", in_session, sizeof in_session))
                session = in_session;
        }
        const char *keys[] = {"state", "agent", "reason", "session_id", "pane_id"};
        const char *vals[] = {state, agent, reason, session, pane};
        for (size_t k = 0; k < sizeof keys / sizeof keys[0]; k++) {
            if (!vals[k]) continue;
            json_escape(vals[k], _esc, sizeof _esc);
            int w = snprintf(args_buf + args_len, sizeof args_buf - args_len, "%s\"%s\":\"%s\"",
                             args_len ? "," : "", keys[k], _esc);
            if (w < 0 || (size_t)w >= sizeof args_buf - args_len) return NULL;
            args_len += w;
        }
    }
    /* agent.states [state] [--workspace W] [--pane P] */
    else if (strcmp(cmd, "agent.states") == 0 || strcmp(cmd, "agent_states") == 0) {
        for (int i = 1; i < argc; i++) {
            const char *key = NULL, *val = NULL;
            if (strcmp(argv[i], "--workspace") == 0 && i + 1 < argc) { key = "workspace_id"; val = argv[++i]; }
            else if (strcmp(argv[i], "--pane") == 0 && i + 1 < argc) { key = "pane_id"; val = argv[++i]; }
            else if (argv[i][0] != '-') { key = "state"; val = argv[i]; }
            if (!key) continue;
            json_escape(val, _esc, sizeof _esc);
            int w = snprintf(args_buf + args_len, sizeof args_buf - args_len, "%s\"%s\":\"%s\"",
                             args_len ? "," : "", key, _esc);
            if (w < 0 || (size_t)w >= sizeof args_buf - args_len) return NULL;
            args_len += w;
        }
    }
    /* task.* [NAME] [--key value ...] [--flag]: flags become arguments
     * (dashes to underscores); a bare word is the task name. */
    else if (strncmp(cmd, "task.", 5) == 0 || strncmp(cmd, "task_", 5) == 0) {
        for (int i = 1; i < argc; i++) {
            const char *key = NULL, *val = NULL;
            char kbuf[64];
            bool is_bool = false;
            if (strncmp(argv[i], "--", 2) == 0 && argv[i][2]) {
                snprintf(kbuf, sizeof kbuf, "%s", argv[i] + 2);
                for (char *q = kbuf; *q; q++) if (*q == '-') *q = '_';
                key = kbuf;
                if (i + 1 < argc && strncmp(argv[i + 1], "--", 2) != 0) val = argv[++i];
                else is_bool = true;
            } else if (argv[i][0] != '-') {
                key = "name";
                val = argv[i];
            }
            if (!key) continue;
            int w;
            if (is_bool) {
                w = snprintf(args_buf + args_len, sizeof args_buf - args_len, "%s\"%s\":true",
                             args_len ? "," : "", key);
            } else {
                json_escape(val, _esc, sizeof _esc);
                w = snprintf(args_buf + args_len, sizeof args_buf - args_len, "%s\"%s\":\"%s\"",
                             args_len ? "," : "", key, _esc);
            }
            if (w < 0 || (size_t)w >= sizeof args_buf - args_len) return NULL;
            args_len += w;
        }
    }
    /* agent.list — no args */
    else if (strcmp(cmd, "agent.list") == 0 || strcmp(cmd, "agent_list") == 0) {
        /* args: {} — args_len stays 0 */
    }
    /* agent.stop <id> */
    else if (strcmp(cmd, "agent.stop") == 0 || strcmp(cmd, "agent_stop") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* ssh.list — list active SSH sessions */
    else if (strcmp(cmd, "ssh.list") == 0 || strcmp(cmd, "ssh_list") == 0) {
        /* args: {} — args_len stays 0 */
    }
    /* ssh.connect <host> [port] [user] */
    else if (strcmp(cmd, "ssh.connect") == 0 || strcmp(cmd, "ssh_connect") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"host\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
            if (argc >= 3) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"port\":\"%s\"", (json_escape(argv[2], _esc, sizeof _esc), _esc));
            }
            if (argc >= 4) {
                args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",\"user\":\"%s\"", (json_escape(argv[3], _esc, sizeof _esc), _esc));
            }
        }
    }
    /* ssh.disconnect <session_id> */
    else if (strcmp(cmd, "ssh.disconnect") == 0 || strcmp(cmd, "ssh_disconnect") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"session_id\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* logs [level] [--follow] [--limit N] */
    else if (strcmp(cmd, "logs") == 0) {
        int arg_idx = 1;
        bool follow = false;
        int limit = 100;
        char level[32] = {0};

        while (arg_idx < argc) {
            if (strcmp(argv[arg_idx], "--follow") == 0 || strcmp(argv[arg_idx], "-f") == 0) {
                follow = true;
            } else if (strcmp(argv[arg_idx], "--limit") == 0 && arg_idx + 1 < argc) {
                limit = atoi(argv[arg_idx + 1]);
                arg_idx++;
            } else if (argv[arg_idx][0] != '-') {
                strncpy(level, argv[arg_idx], sizeof(level) - 1);
            }
            arg_idx++;
        }

        if (level[0]) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"level\":\"%s\"", level);
        }
        if (follow) {
            if (args_len > 0) args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",");
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, "\"follow\":true");
        }
        if (limit != 100) {
            if (args_len > 0) args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, ",");
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len, "\"limit\":%d", limit);
        }
    }
    /* hooks.list — list registered hooks */
    else if (strcmp(cmd, "hooks.list") == 0 || strcmp(cmd, "hooks_list") == 0) {
        /* args: {} — args_len stays 0 */
    }
    /* hooks.add <event> <script> */
    else if (strcmp(cmd, "hooks.add") == 0 || strcmp(cmd, "hooks_add") == 0) {
        if (argc >= 3) {
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"event\":\"%s\",\"script\":\"%s\"", argv[1], (json_escape(argv[2], _esc, sizeof _esc), _esc));
        }
    }
    /* hooks.remove <event> — the registry is keyed by event, so the script is not
     * part of the identity. The old mapping required a spurious <script>
     * argument, making `lmux hooks remove <event>` fail with invalid_params. */
    else if (strcmp(cmd, "hooks.remove") == 0 || strcmp(cmd, "hooks_remove") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf,
                "\"event\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* naming.suggest <dir> */
    else if (strcmp(cmd, "naming.suggest") == 0 || strcmp(cmd, "naming_suggest") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"cwd\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }
    /* focus.history — show focus history */
    else if (strcmp(cmd, "focus.history") == 0 || strcmp(cmd, "focus_history") == 0) {
        if (argc >= 2) {
            args_len = snprintf(args_buf, sizeof args_buf, "\"count\":\"%s\"", (json_escape(argv[1], _esc, sizeof _esc), _esc));
        }
    }

    /* Shorthand mappings: bare command name → default subcommand */
    if (strcmp(cmd, "workspace") == 0) { cmd = "workspace.list"; }
    else if (strcmp(cmd, "surface") == 0) { cmd = "surface.list"; }
    else if (strcmp(cmd, "pane") == 0) { cmd = "pane.list"; }
    else if (strcmp(cmd, "notification") == 0) { cmd = "notification.list"; }
    else if (strcmp(cmd, "window") == 0) { cmd = "window.list"; }
    else if (strcmp(cmd, "ssh") == 0) { cmd = "ssh.list"; }
    else if (strcmp(cmd, "agent") == 0) { cmd = "agent.list"; }
    else if (strcmp(cmd, "feed") == 0) { cmd = "feed.panel.list"; }
    else if (strcmp(cmd, "search") == 0) { cmd = "search.status"; }
    else if (strcmp(cmd, "hooks") == 0) { cmd = "hooks.list"; }
    else if (strcmp(cmd, "naming") == 0) { cmd = "naming.suggest"; }

    /* send-keys <keys...>: tmux-style key list joined by spaces; the key
     * names Enter/C-m, Tab, Space, Escape and C-c are translated. Sends to
     * surface.send_text (and so to $LMUX_PANE_ID when run inside a pane). */
    if (strcmp(cmd, "send_keys") == 0 && argc >= 2) {
        char keys[2048];
        size_t kl = 0;
        keys[0] = 0;
        for (int ki = 1; ki < argc; ki++) {
            const char *a = argv[ki];
            const char *lit = NULL;
            bool named = true;
            if (strcmp(a, "Enter") == 0 || strcmp(a, "C-m") == 0) lit = "\r";
            else if (strcmp(a, "Tab") == 0) lit = "\t";
            else if (strcmp(a, "Space") == 0) lit = " ";
            else if (strcmp(a, "Escape") == 0) lit = "\x1b";
            else if (strcmp(a, "C-c") == 0) lit = "\x03";
            else { lit = a; named = false; }
            /* Literal words are space-separated, like tmux joining args. */
            if (!named && ki > 1 && kl > 0 && keys[kl - 1] != '\r' &&
                keys[kl - 1] != '\t' && kl + 1 < sizeof keys)
                keys[kl++] = ' ';
            size_t ll = strlen(lit);
            if (kl + ll >= sizeof keys) break;
            memcpy(keys + kl, lit, ll);
            kl += ll;
            keys[kl] = 0;
        }
        cmd = "surface.send_text";
        args_len = snprintf(args_buf, sizeof args_buf, "\"text\":\"%s\"",
                            (json_escape(keys, _esc, sizeof _esc), _esc));
    }

    /* Inside a pane, target that pane by default (like tmux's $TMUX_PANE):
     * the daemon exports LMUX_PANE_ID to every pane child. Only when no
     * explicit surface/pane was given and we talk to that same daemon. */
    if (strcmp(cmd, "read_screen") == 0 || strcmp(cmd, "capture_pane") == 0 ||
        strcmp(cmd, "read-screen") == 0 || strcmp(cmd, "surface.send_text") == 0 ||
        strcmp(cmd, "surface.split") == 0 ||
        /* An agent's alert belongs to the pane it runs in (cmux-style). */
        strcmp(cmd, "notification.create") == 0 ||
        strcmp(cmd, "notification.ring.add") == 0 || strcmp(cmd, "notification.ring") == 0 ||
        strcmp(cmd, "notification.ring.clear") == 0 ||
        /* A hook reports the state of the agent in its own pane. */
        strcmp(cmd, "agent.report") == 0 || strcmp(cmd, "agent_report") == 0) {
        const char *env_pane = getenv("LMUX_PANE_ID");
        const char *env_sock = getenv("LMUX_SOCKET_PATH");
        bool same_daemon = env_sock && (!g_socket_path || strcmp(env_sock, g_socket_path) == 0);
        if (env_pane && env_pane[0] && same_daemon &&
            !strstr(args_buf, "\"surface_id\"") && !strstr(args_buf, "\"pane_id\"") &&
            args_len + 64 < sizeof args_buf) {
            args_len += snprintf(args_buf + args_len, sizeof args_buf - args_len,
                                 "%s\"pane_id\":\"%s\"", args_len ? "," : "",
                                 (json_escape(env_pane, _esc, sizeof _esc), _esc));
        }
    }

    char *json = malloc(8192);
    if (args_len > 0) {
        snprintf(json, 8192, "{\"cmd\":\"%s\",\"args\":{%s}}", cmd, args_buf);
    } else if (strcmp(cmd, "workspace.list") == 0 ||
               strcmp(cmd, "surface.list") == 0 ||
               strcmp(cmd, "pane.list") == 0 ||
               strcmp(cmd, "notification.list") == 0 ||
               strcmp(cmd, "workspace.current") == 0 ||
               strcmp(cmd, "ping") == 0 ||
               strcmp(cmd, "tree") == 0 ||
               strcmp(cmd, "last_pane") == 0 ||
               strcmp(cmd, "last_window") == 0 ||
               strcmp(cmd, "next_window") == 0 ||
               strcmp(cmd, "previous_window") == 0 ||
               strcmp(cmd, "events") == 0 ||
               strcmp(cmd, "capabilities") == 0 ||
               strcmp(cmd, "session.save") == 0 ||
               strcmp(cmd, "session.restore") == 0 ||
               strcmp(cmd, "agent.list") == 0 || strcmp(cmd, "agent.states") == 0 ||
               strcmp(cmd, "task.list") == 0 ||
               strcmp(cmd, "agent.hibernate") == 0 || strcmp(cmd, "agent.resume") == 0 ||
               strcmp(cmd, "agent.hibernation.status") == 0 ||
               strcmp(cmd, "notification.ring") == 0 || strcmp(cmd, "notification.ring.clear") == 0 ||
               strcmp(cmd, "notification.ring.list") == 0 ||
               strcmp(cmd, "notification.hook") == 0 || strcmp(cmd, "notification.hook.remove") == 0 ||
               strcmp(cmd, "notification.hook.list") == 0 ||
               strcmp(cmd, "window.create") == 0 || strcmp(cmd, "window.list") == 0 ||
               strcmp(cmd, "window.close") == 0 || strcmp(cmd, "window.focus") == 0 ||
               strcmp(cmd, "window.move-workspace") == 0 || strcmp(cmd, "window.move_workspace") == 0 ||
               strcmp(cmd, "ssh.session.create") == 0 || strcmp(cmd, "ssh.session.list") == 0 ||
               strcmp(cmd, "ssh.session.kill") == 0 || strcmp(cmd, "ssh.session.save") == 0 ||
               strcmp(cmd, "ssh.session.restore") == 0 ||
               strcmp(cmd, "feed.panel.create") == 0 || strcmp(cmd, "feed.panel.list") == 0 ||
               strcmp(cmd, "feed.panel.close") == 0 || strcmp(cmd, "feed.entry.add") == 0 ||
               strcmp(cmd, "feed.entry.list") == 0 || strcmp(cmd, "feed.panel.clear") == 0 ||
               strcmp(cmd, "workspace.group.list") == 0 ||
               strcmp(cmd, "ssh.list") == 0 || strcmp(cmd, "ssh_list") == 0 ||
               strcmp(cmd, "hooks.list") == 0 || strcmp(cmd, "hooks_list") == 0 ||
               strcmp(cmd, "focus.history") == 0 || strcmp(cmd, "focus_history") == 0 ||
               strcmp(cmd, "health.live") == 0 || strcmp(cmd, "health.ready") == 0 ||
               strcmp(cmd, "metrics") == 0 ||
               strcmp(cmd, "logs") == 0) {
        snprintf(json, 8192, "{\"cmd\":\"%s\",\"args\":{}}", cmd);
    } else if (strcmp(cmd, "help") == 0) {
        snprintf(json, 8192, "{\"cmd\":\"help\",\"args\":{}}");
    } else if (strcmp(cmd, "version") == 0) {
        free(json);
    } else {
        /* Unknown command — pass through as-is */
        snprintf(json, 8192, "{\"cmd\":\"%s\",\"args\":{}}", cmd);
    }

    return json;
}

/* ------------------------------------------------------------------ */
/* Control client (ISS-0029, tmux -C equivalent)                      */
/*                                                                     */
/* `lmux -C attach-session` opens a persistent control session: stdin */
/* lines go to the daemon, daemon lines (%) come back to stdout raw.  */
/* JSON lines are sent as-is; anything else is tokenized (basic      */
/* single/double-quote handling) and translated via                  */
/* build_json_command(), so tmux-style `refresh-client -B ...` works. */
/* `lmux -C <command> [args]` runs one command framed and exits.      */
/* ------------------------------------------------------------------ */

/* Split a line into argv tokens, honoring 'single' and "double" quotes
 * (quotes are stripped, no escapes). Returns argc; argv entries point
 * into `buf` (modified in place). */
static int control_tokenize(char *buf, char **argv, int max) {
    int argc = 0;
    char *p = buf;
    while (*p && argc < max) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        char quote = 0;
        if (*p == '\'' || *p == '"') { quote = *p++; }
        argv[argc++] = p;
        if (quote) {
            char *dst = p;
            while (*p && *p != quote) *dst++ = *p++;
            *dst = 0;
            if (*p == quote) p++;
        } else {
            while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
            if (*p) *p++ = 0;
        }
    }
    return argc;
}

/* Read daemon lines and print them until the closing %end/%error of the
 * currently open %begin block. Returns 0 on clean close, -1 on EOF. */
static int control_read_block(int fd) {
    char buf[65536];
    size_t n = 0;
    bool opened = false;
    for (;;) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        if (poll(&pfd, 1, 30000) <= 0) return -1;
        char tmp[8192];
        ssize_t r = read(fd, tmp, sizeof tmp);
        if (r <= 0) return -1;
        for (ssize_t i = 0; i < r; i++) {
            if (n + 2 < sizeof buf) buf[n++] = tmp[i];
            if (tmp[i] == '\n') {
                buf[n] = 0;
                fputs(buf, stdout);
                fflush(stdout);
                if (strncmp(buf, "%begin", 6) == 0) opened = true;
                if (opened && (strncmp(buf, "%end", 4) == 0 ||
                               strncmp(buf, "%error", 6) == 0))
                    return 0;
                n = 0;
            }
        }
    }
}

static int run_control_client(const char *socket_path, int argc, char **argv) {
    bool interactive = (argc < 1);
    if (!interactive && argc == 1 &&
        (strcmp(argv[0], "attach-session") == 0 ||
         strcmp(argv[0], "attach_session") == 0 ||
         strcmp(argv[0], "control.attach") == 0 ||
         strcmp(argv[0], "control_attach") == 0)) {
        interactive = true;
    }

    int fd = connect_socket(socket_path);
    if (fd < 0) {
        fprintf(stderr, "lmux: is the daemon running? (socket: %s)\n", socket_path);
        return 1;
    }

    const char *attach = "{\"cmd\":\"control.attach\",\"args\":{}}\n";
    if (write(fd, attach, strlen(attach)) != (ssize_t)strlen(attach)) {
        fprintf(stderr, "lmux: failed to attach control session\n");
        close(fd);
        return 1;
    }

    if (!interactive) {
        /* One-shot framed command: consume the attach ack, run the
         * command, print its %block, exit. */
        if (control_read_block(fd) != 0) { close(fd); return 1; }
        char *json = build_json_command(argc, argv);
        if (!json) { close(fd); return 1; }
        size_t len = strlen(json);
        bool need_nl = (len == 0 || json[len - 1] != '\n');
        if (write(fd, json, len) != (ssize_t)len ||
            (need_nl && write(fd, "\n", 1) != 1)) {
            fprintf(stderr, "lmux: write failed\n");
            free(json);
            close(fd);
            return 1;
        }
        free(json);
        int rc = control_read_block(fd);
        close(fd);
        return rc == 0 ? 0 : 1;
    }

    /* Interactive: multiplex stdin -> daemon, daemon -> stdout. */
    if (control_read_block(fd) != 0) {
        fprintf(stderr, "lmux: control attach failed\n");
        close(fd);
        return 1;
    }
    char inbuf[65536];
    size_t inlen = 0;
    bool stdin_eof = false;
    for (;;) {
        struct pollfd pfds[2];
        pfds[0].fd = stdin_eof ? -1 : STDIN_FILENO;
        pfds[0].events = POLLIN;
        pfds[1].fd = fd;
        pfds[1].events = POLLIN;
        int pr = poll(pfds, 2, 250);
        if (pr < 0) break;
        if (!stdin_eof && (pfds[0].revents & POLLIN)) {
            char tmp[8192];
            ssize_t r = read(STDIN_FILENO, tmp, sizeof tmp);
            if (r <= 0) {
                stdin_eof = true;
                /* qEOF: leave the session; the daemon cleans up. */
                break;
            }
            for (ssize_t i = 0; i < r; i++) {
                if (inlen + 2 < sizeof inbuf) inbuf[inlen++] = tmp[i];
                if (tmp[i] == '\n') {
                    inbuf[inlen] = 0;
                    char *line = inbuf;
                    while (*line == ' ' || *line == '\t') line++;
                    if (*line && *line != '\n') {
                        if (*line == '{') {
                            size_t wl = strlen(line);
                            if (write(fd, line, wl) != (ssize_t)wl) goto done;
                        } else {
                            char *targv[64];
                            int targc = control_tokenize(line, targv, 64);
                            if (targc > 0) {
                                char *json = build_json_command(targc, targv);
                                if (json) {
                                    size_t jl = strlen(json);
                                    bool ok = (write(fd, json, jl) == (ssize_t)jl) &&
                                              (write(fd, "\n", 1) == 1);
                                    free(json);
                                    if (!ok) goto done;
                                }
                            }
                        }
                    }
                    inlen = 0;
                }
            }
        }
        if (pfds[1].revents & POLLIN) {
            char tmp[8192];
            ssize_t r = read(fd, tmp, sizeof tmp);
            if (r <= 0) break;
            if (fwrite(tmp, 1, (size_t)r, stdout) != (size_t)r) break;
            fflush(stdout);
        }
        if (pfds[1].revents & (POLLHUP | POLLERR | POLLNVAL)) break;
    }
done:
    close(fd);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Pretty-print JSON response                                           */
/* ------------------------------------------------------------------ */

/* Map a daemon response to a process exit status (#4).
 * Returns 0 on success and a distinct non-zero code per error class so that
 * scripts, `set -e` and CI can detect failure. The printed output is
 * unchanged; only the exit status differs. */
static int exit_code_for_response(const char *response) {
    if (!response) return 1;
    if (!strstr(response, "\"ok\":false")) return 0;

    const char *code = strstr(response, "\"code\":\"");
    if (code) {
        code += 8;
        if (strncmp(code, "invalid_params", 14) == 0)   return 2;
        if (strncmp(code, "not_found", 9) == 0)         return 3;
        if (strncmp(code, "unknown_command", 15) == 0)  return 4;
    }
    return 1;
}

/* Print a JSON string body (cursor just past the opening quote) up to the
 * closing quote, unescaping \" \\ \n \t. */
static void print_json_str(const char *s) {
    while (*s && *s != '"') {
        if (*s == '\\' && s[1]) {
            s++;
            putchar(*s == 'n' ? '\n' : *s == 't' ? '\t' : *s);
            s++;
            continue;
        }
        putchar(*s++);
    }
}

static void print_response(const char *response, bool raw_json) {
    if (!response) return;

    if (raw_json) {
        printf("%s\n", response);
        return;
    }

    /* Check for error. */
    if (strstr(response, "\"ok\":false")) {
        const char *msg = strstr(response, "\"message\":\"");
        if (msg) {
            msg += 11;
            while (*msg && *msg != '"') putchar(*msg++);
            putchar('\n');
        } else {
            printf("error: %s\n", response);
        }
        return;
    }

    /* Find "result": and extract its value */
    const char *res = strstr(response, "\"result\":");
    if (!res) { puts(response); return; }
    res += 9;
    while (*res == ' ' || *res == '\t' || *res == '\n' || *res == '\r') res++;

    /* Extract value respecting nesting depth */
    char val_buf[8192];
    size_t vn = 0;
    if (*res == '{' || *res == '[') {
        char close_br = (*res == '{') ? '}' : ']';
        int depth = 0;
        val_buf[vn++] = *res;
        res++;
        while (*res && vn < sizeof val_buf - 1) {
            if (*res == '{' || *res == '[') depth++;
            if (*res == '}' || *res == ']') { if (depth == 0) break; depth--; }
            val_buf[vn++] = *res;
            res++;
        }
        val_buf[vn++] = (close_br); /* closing bracket */
        val_buf[vn] = 0;
    } else {
        while (*res && *res != ',' && *res != '}' && *res != ']' && vn < sizeof val_buf - 1) {
            val_buf[vn++] = *res++;
        }
        val_buf[vn] = 0;
    }
    res = val_buf;
    /* Object or array result. */
    /* For simple results with just id/title/version, inline them. */
    /* For single-object results (workspace.current, surface.create, surface.split etc),
     * extract id and title/kind. */
    const char *id_v = NULL, *title_v = NULL, *kind_v = NULL;
    /* Find first object */
    const char *obj = res;
    while (*obj && *obj != '{') obj++;
    if (*obj == '{') {
        /* Only the result object's OWN id/title/kind count. Searching for the
         * first "id" anywhere matched the first element of a list (e.g.
         * workspace.list), printed it alone and returned, so `lmux
         * workspace.list` showed one workspace however many existed. */
        id_v = lmux_json_find_toplevel_key(obj, "id", NULL);
        title_v = lmux_json_find_toplevel_key(obj, "title", NULL);
        kind_v = lmux_json_find_toplevel_key(obj, "kind", NULL);
        if (id_v) {
            char label[512] = {0};
            if (!(title_v && lmux_json_decode_string(title_v, label, sizeof label)) &&
                !(kind_v && lmux_json_decode_string(kind_v, label, sizeof label)))
                snprintf(label, sizeof label, "object");
            printf("  %s (id=", label);
            if (*id_v == '"') id_v++;
            while (*id_v && *id_v != ',' && *id_v != '}' && *id_v != ' ' && *id_v != '"') putchar(*id_v++);
            printf(")\n");
            return;
        }

    /* Array results — find the array and iterate. */
    const char *arr = NULL;
    if ((arr = strstr(res, "\"workspaces\"")) ||
        (arr = strstr(res, "\"surfaces\"")) ||
        (arr = strstr(res, "\"panes\"")) ||
        (arr = strstr(res, "\"notifications\""))) {
        arr = strchr(arr, '[');
        if (arr) {
            arr++;
            while (*arr && *arr != ']') {
                /* Skip to next object */
                while (*arr && *arr != '{' && *arr != ']') arr++;
                if (*arr != '{') break;
                /* Parse one object */
                const char *oend = arr + 1;
                int depth = 1;
                while (*oend && depth > 0) {
                    if (*oend == '{') depth++;
                    if (*oend == '}') depth--;
                    oend++;
                }
                /* Save end */
                const char *obj_end = oend;
                /* Extract fields */
                const char *t = strstr(arr, "\"title\":\"");
                const char *k = strstr(arr, "\"kind\":\"");
                const char *i = strstr(arr, "\"id\":");
                const char *f = strstr(arr, "\"focused\":true");
                const char *w = strstr(arr, "\"waiting\":true");
                const char *txt = strstr(arr, "\"text\":\"");
                printf("  ");
                /* Skip the full `"key":"` prefix (strlen, not a hand count:
                 * "kind"/"text" used += 7 for an 8-char prefix and printed
                 * nothing), and print through \" escapes. */
                if (k && k < obj_end) {
                    print_json_str(k + strlen("\"kind\":\""));
                    printf(" ");
                }
                if (t && t < obj_end) {
                    print_json_str(t + strlen("\"title\":\""));
                }
                if (txt && txt < obj_end) {
                    print_json_str(txt + strlen("\"text\":\""));
                }
                if (i && i < obj_end) {
                    i += 5;
                    while (*i == ' ') i++;
                    printf(" (id=");
                    while (*i && *i != ',' && *i != '}' && *i != ' ') putchar(*i++);
                    printf(")");
                }
                if (f && f < obj_end) printf(" *focused*");
                if (w && w < obj_end) printf(" [waiting]");
                printf("\n");
                arr = obj_end;
            }
            if (*arr == ']' && arr == strchr(arr, ']')) {
                /* Check if we printed nothing (empty array) */
            }
            return;
        }
    }

    } /* closes if (*obj == '{') */
    /* Fallback: print raw result */
    printf("%s\n", res);
}

/* SSE log streaming client */
/* ISS-0008 RC4: Ctrl+C must stop the stream. The old code installed
 * SIG_IGN while polling only the socket, so SIGINT could never break
 * the loop. Now the handler sets a stop flag the poll loop checks. */
static volatile sig_atomic_t sse_stream_stop = 0;
static void sse_sigint_handler(int sig) {
    (void)sig;
    sse_stream_stop = 1;
}
static int sse_stream_logs(int port, const char *token) {
    /* Connect to the daemon's HTTP log server on 127.0.0.1:<port>. The
     * port and token came from the `logs --follow` reply over the
     * owner-only Unix socket. */
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        fprintf(stderr, "lmux: failed to create socket: %s\n", strerror(errno));
        return 1;
    }

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");

    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "lmux: failed to connect to HTTP server: %s\n", strerror(errno));
        fprintf(stderr, "Is the daemon running with HTTP server enabled?\n");
        close(sock);
        return 1;
    }

    /* Send HTTP GET request for SSE endpoint */
    char request[512];
    snprintf(request, sizeof request,
             "GET /api/logs/stream HTTP/1.1\r\n"
             "Host: 127.0.0.1:%d\r\n"
             "Authorization: Bearer %s\r\n"
             "Accept: text/event-stream\r\n"
             "Cache-Control: no-cache\r\n"
             "Connection: keep-alive\r\n"
             "\r\n", port, token);
    if (write(sock, request, strlen(request)) < 0) {
        fprintf(stderr, "lmux: failed to send request: %s\n", strerror(errno));
        close(sock);
        return 1;
    }

    /* Read and parse SSE events */
    char buffer[8192];
    char line[4096];
    size_t line_pos = 0;
    bool in_headers = true;

    /* Set up signal handler for Ctrl+C (stop flag, never ignore) */
    sse_stream_stop = 0;
    struct sigaction sa, old_sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sse_sigint_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, &old_sa);

    struct pollfd pfd;
    pfd.fd = sock;
    pfd.events = POLLIN | POLLHUP | POLLERR;

    while (!sse_stream_stop) {
        int poll_rc = poll(&pfd, 1, 1000);
        if (poll_rc < 0) {
            if (errno == EINTR) continue; /* loop re-checks sse_stream_stop */
            break;
        }
        if (poll_rc == 0) continue;  /* Timeout, check again */

        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            break;  /* Connection closed or error */
        }

        if (pfd.revents & POLLIN) {
            ssize_t bytes = read(sock, buffer, sizeof(buffer) - 1);
            if (bytes <= 0) break;  /* EOF or error */

            buffer[bytes] = '\0';

            /* Parse SSE data */
            for (size_t i = 0; i < (size_t)bytes; i++) {
                char c = buffer[i];
                if (c == '\n') {
                    line[line_pos] = '\0';
                    line_pos = 0;

                    if (in_headers) {
                        if (line[0] == '\0' || (line[0] == '\r' && line[1] == '\0')) {
                            in_headers = false;
                        }
                    } else {
                        /* Parse SSE data line */
                        if (strncmp(line, "data: ", 6) == 0) {
                            printf("%s\n", line + 6);
                            fflush(stdout);
                        }
                        /* Ignore other SSE fields (event:, id:, retry:) */
                    }
                } else if (c != '\r') {
                    if (line_pos < sizeof(line) - 1) {
                        line[line_pos++] = c;
                    }
                }
            }
        }
    }

    /* Restore the previous SIGINT handler before leaving. */
    sigaction(SIGINT, &old_sa, NULL);
    close(sock);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Main                                                                 */
/* ------------------------------------------------------------------ */

/* Run one of the Python helpers shipped with the GUI, found next to this
 * binary in the source tree (../gui), the Flatpak (/app/lib/lmux) or the
 * .deb/AppImage (lib/lmux/gui): python3 -I <script> <args...> --lmux <exe>.
 * The daemon socket goes in LMUX_SOCKET_PATH. Only returns on failure. */
static int run_python_helper(const char *name, int argc, char **argv, const char *socket_path) {
    char exe[1024];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) { fprintf(stderr, "lmux: cannot locate own binary\n"); return 1; }
    exe[n] = 0;
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", exe);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    static const char *rel[] = {"../gui", "../lib/lmux", "../lib/lmux/gui", NULL};
    static char script[1200];
    bool found = false;
    for (int k = 0; rel[k] && !found; k++) {
        int w = snprintf(script, sizeof script, "%s/%s/%s", dir, rel[k], name);
        found = w > 0 && (size_t)w < sizeof script && access(script, R_OK) == 0;
    }
    if (!found) { fprintf(stderr, "lmux: cannot find %s\n", name); return 1; }
    if (socket_path) setenv("LMUX_SOCKET_PATH", socket_path, 1);
    /* Hooks and tasks run this CLI by path. An AppImage's path is a
     * temporary mount, so there the script uses whichever lmux is on PATH. */
    char **av = calloc((size_t)argc + 6, sizeof *av);
    if (!av) return 1;
    int k = 0;
    av[k++] = "python3";
    av[k++] = "-I";
    av[k++] = script;
    for (int a = 1; a < argc; a++) av[k++] = argv[a];
    if (!getenv("APPIMAGE")) { av[k++] = "--lmux"; av[k++] = exe; }
    av[k] = NULL;
    execvp("python3", av);
    perror("lmux: failed to run python3");
    free(av);
    return 1;
}

/* agent.wait <state> [--pane P] [--timeout SECS]: block until an agent (or
 * the agent in pane P) is in <state>. Polls agent.states every 100 ms, so a
 * change shows up well within a second. Prints the matching agent.states
 * reply. Exit 0 when matched, 124 on timeout (like timeout(1)), 1 on error. */
static int run_agent_wait(const char *socket_path, int argc, char **argv, bool raw_json) {
    const char *state = NULL, *pane = NULL;
    double timeout_s = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--state") == 0 && i + 1 < argc) state = argv[++i];
        else if (strcmp(argv[i], "--pane") == 0 && i + 1 < argc) pane = argv[++i];
        else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) timeout_s = atof(argv[++i]);
        else if (argv[i][0] != '-' && !state) state = argv[i];
        else {
            fprintf(stderr, "lmux: agent.wait: unexpected argument: %s\n", argv[i]);
            return 1;
        }
    }
    if (!state) {
        fprintf(stderr, "usage: lmux agent wait <state> [--pane ID] [--timeout SECS]\n");
        return 1;
    }
    char st[128], pn[128], req[512];
    json_escape(state, st, sizeof st);
    if (pane) {
        json_escape(pane, pn, sizeof pn);
        snprintf(req, sizeof req, "{\"cmd\":\"agent.states\",\"args\":{\"state\":\"%s\",\"pane_id\":\"%s\"}}", st, pn);
    } else {
        snprintf(req, sizeof req, "{\"cmd\":\"agent.states\",\"args\":{\"state\":\"%s\"}}", st);
    }
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        int fd = connect_socket(socket_path);
        if (fd < 0) {
            fprintf(stderr, "lmux: is the daemon running? (socket: %s)\n", socket_path);
            return 1;
        }
        char *response = send_request(fd, req);
        close(fd);
        if (!response) return 1;
        if (exit_code_for_response(response) != 0) {
            print_response(response, raw_json);
            free(response);
            return 1;
        }
        if (strstr(response, "\"agents\":[{")) {
            print_response(response, raw_json);
            free(response);
            return 0;
        }
        free(response);
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (double)(now.tv_sec - start.tv_sec) + (double)(now.tv_nsec - start.tv_nsec) / 1e9;
        if (timeout_s > 0 && elapsed >= timeout_s) {
            fprintf(stderr, "lmux: agent.wait: timed out after %.1fs waiting for %s\n", timeout_s, state);
            return 124;
        }
        struct timespec ts = {0, 100 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
}

/* One request to the daemon; the response (malloc'd) or NULL. */
static char *daemon_call(const char *socket_path, const char *req) {
    int fd = connect_socket(socket_path);
    if (fd < 0) return NULL;
    char *response = send_request(fd, req);
    close(fd);
    return response;
}

static volatile sig_atomic_t decide_stop = 0;
static void decide_on_signal(int sig) { (void)sig; decide_stop = 1; }

/* lmux agent report <state> --agent claude --from-stdin --decide [--wait SECS]
 *
 * Claude Code's PermissionRequest hook. Reports the state like any hook,
 * then, only while away is on, registers the prompt and waits for an answer
 * from `lmux approvals` or the phone page. The answer is printed as the
 * hook's decision JSON; with no answer (away off, withdrawn, timed out,
 * unsupported agent, any error) it prints nothing, so the agent shows its own
 * dialog. Always exits 0: a hook failure must never block the agent. */
static int run_agent_decide(const char *socket_path, int argc, char **argv) {
    const char *state = "blocked", *agent = "", *pane = getenv("LMUX_PANE_ID");
    double wait_s = 590;   /* under Claude Code's 600 s hook timeout */
    bool state_given = false;
    for (int i = 1; i < argc; i++) {
        bool v = i + 1 < argc;
        if (strcmp(argv[i], "--agent") == 0 && v) agent = argv[++i];
        else if (strcmp(argv[i], "--pane") == 0 && v) pane = argv[++i];
        else if (strcmp(argv[i], "--state") == 0 && v) { state = argv[++i]; state_given = true; }
        else if (strcmp(argv[i], "--wait") == 0 && v) wait_s = atof(argv[++i]);
        else if (argv[i][0] != '-' && !state_given) { state = argv[i]; state_given = true; }
    }
    if (!pane || !*pane) return 0;

    static char payload[65536];
    size_t n = 0;
    ssize_t r;
    while (n < sizeof payload - 1 &&
           (r = read(STDIN_FILENO, payload + n, sizeof payload - 1 - n)) > 0)
        n += (size_t)r;
    payload[n] = 0;

    char tool[64] = "", session[96] = "", summary[400] = "";
    lmux_json_extract_top_string(payload, "tool_name", tool, sizeof tool);
    lmux_json_extract_top_string(payload, "session_id", session, sizeof session);
    static const char *const summary_keys[] = {
        "command", "file_path", "url", "pattern", "path", "prompt", "description",
    };
    for (size_t k = 0; k < sizeof summary_keys / sizeof summary_keys[0] && !summary[0]; k++)
        lmux_json_extract_string(payload, summary_keys[k], summary, sizeof summary);

    char e_agent[96], e_pane[64], e_tool[200], e_sess[300], e_sum[1300], e_state[64];
    json_escape(agent, e_agent, sizeof e_agent);
    json_escape(pane, e_pane, sizeof e_pane);
    json_escape(tool, e_tool, sizeof e_tool);
    json_escape(session, e_sess, sizeof e_sess);
    json_escape(summary, e_sum, sizeof e_sum);
    json_escape(state, e_state, sizeof e_state);

    char req[2048];
    snprintf(req, sizeof req,
             "{\"cmd\":\"agent.report\",\"args\":{\"state\":\"%s\",\"agent\":\"%s\",\"reason\":\"%s\","
             "\"session_id\":\"%s\",\"pane_id\":\"%s\"}}", e_state, e_agent, e_tool, e_sess, e_pane);
    free(daemon_call(socket_path, req));

    /* Only Claude Code's decision format is verified (hooks reference); the
     * other agents keep answering on the desktop. */
    if (strcmp(agent, "claude") != 0) return 0;

    snprintf(req, sizeof req,
             "{\"cmd\":\"approval.request\",\"args\":{\"pane_id\":\"%s\",\"agent\":\"%s\","
             "\"tool\":\"%s\",\"summary\":\"%s\"}}", e_pane, e_agent, e_tool, e_sum);
    char *resp = daemon_call(socket_path, req);
    int id = 0;
    bool pending = false;
    if (resp) {
        lmux_json_extract_bool(resp, "pending", &pending);
        lmux_json_extract_int(resp, "id", &id);
        free(resp);
    }
    if (!pending || id <= 0) return 0;

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = decide_on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    snprintf(req, sizeof req, "{\"cmd\":\"approval.get\",\"args\":{\"id\":\"%d\"}}", id);
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        resp = daemon_call(socket_path, req);
        char st[32] = "", msg[256] = "";
        bool ok = resp && strstr(resp, "\"ok\":true");
        if (resp) {
            lmux_json_extract_string(resp, "state", st, sizeof st);
            lmux_json_extract_string(resp, "message", msg, sizeof msg);
            free(resp);
        }
        if (!ok) return 0;   /* forgotten or daemon gone: the desktop decides */
        if (strcmp(st, "allow") == 0) {
            printf("{\"hookSpecificOutput\":{\"hookEventName\":\"PermissionRequest\","
                   "\"decision\":{\"behavior\":\"allow\"}}}\n");
            return 0;
        }
        if (strcmp(st, "deny") == 0) {
            char e_msg[800];
            json_escape(msg[0] ? msg : "Denied from lmux approvals", e_msg, sizeof e_msg);
            printf("{\"hookSpecificOutput\":{\"hookEventName\":\"PermissionRequest\","
                   "\"decision\":{\"behavior\":\"deny\",\"message\":\"%s\"}}}\n", e_msg);
            return 0;
        }
        if (strcmp(st, "pending") != 0) return 0;   /* withdrawn */
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (double)(now.tv_sec - start.tv_sec) + (double)(now.tv_nsec - start.tv_nsec) / 1e9;
        if (decide_stop || elapsed >= wait_s) break;
        struct timespec ts = {0, 250 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    snprintf(req, sizeof req, "{\"cmd\":\"approval.cancel\",\"args\":{\"id\":\"%d\"}}", id);
    free(daemon_call(socket_path, req));
    return 0;
}

/* lmux away [on|off] */
static int run_away(const char *socket_path, int argc, char **argv, bool raw_json) {
    char req[128];
    if (argc >= 2) {
        if (strcmp(argv[1], "on") != 0 && strcmp(argv[1], "off") != 0) {
            fprintf(stderr, "usage: lmux away [on|off]\n");
            return 1;
        }
        snprintf(req, sizeof req, "{\"cmd\":\"approval.away\",\"args\":{\"on\":\"%s\"}}", argv[1]);
    } else {
        snprintf(req, sizeof req, "{\"cmd\":\"approval.away\",\"args\":{}}");
    }
    char *resp = daemon_call(socket_path, req);
    if (!resp) {
        fprintf(stderr, "lmux: is the daemon running? (socket: %s)\n", socket_path);
        return 1;
    }
    int rc = exit_code_for_response(resp);
    if (raw_json || rc != 0) {
        print_response(resp, raw_json);
    } else {
        bool away = false;
        int withdrawn = 0;
        lmux_json_extract_bool(resp, "away", &away);
        lmux_json_extract_int(resp, "withdrawn", &withdrawn);
        printf("away: %s\n", away ? "on" : "off");
        if (withdrawn) printf("%d waiting prompt%s sent back to the desktop\n", withdrawn, withdrawn == 1 ? "" : "s");
    }
    free(resp);
    return rc;
}

/* lmux approvals                                   list waiting prompts
 * lmux approvals allow|deny <id> <hash> [--message TEXT] */
static int run_approvals(const char *socket_path, int argc, char **argv, bool raw_json) {
    char req[2048];
    if (argc >= 2 && (strcmp(argv[1], "allow") == 0 || strcmp(argv[1], "deny") == 0)) {
        const char *id = NULL, *hash = NULL, *msg = "";
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--message") == 0 && i + 1 < argc) msg = argv[++i];
            else if (!id) id = argv[i];
            else if (!hash) hash = argv[i];
        }
        if (!id || !hash) {
            fprintf(stderr, "usage: lmux approvals allow|deny <id> <prompt_hash> [--message TEXT]\n");
            return 1;
        }
        char e_id[64], e_hash[96], e_msg[800];
        json_escape(id, e_id, sizeof e_id);
        json_escape(hash, e_hash, sizeof e_hash);
        json_escape(msg, e_msg, sizeof e_msg);
        snprintf(req, sizeof req,
                 "{\"cmd\":\"approval.answer\",\"args\":{\"id\":\"%s\",\"prompt_hash\":\"%s\","
                 "\"answer\":\"%s\",\"message\":\"%s\"}}", e_id, e_hash, argv[1], e_msg);
    } else if (argc >= 2) {
        fprintf(stderr, "usage: lmux approvals [allow|deny <id> <prompt_hash> [--message TEXT]]\n");
        return 1;
    } else {
        snprintf(req, sizeof req, "{\"cmd\":\"approval.list\",\"args\":{}}");
    }
    char *resp = daemon_call(socket_path, req);
    if (!resp) {
        fprintf(stderr, "lmux: is the daemon running? (socket: %s)\n", socket_path);
        return 1;
    }
    print_response(resp, raw_json);
    int rc = exit_code_for_response(resp);
    free(resp);
    return rc;
}

static void print_usage(void) {
    printf("lmux v%s — Linux terminal for AI coding agents\n\n", LMUX_VERSION);
    printf("Usage:\n");
    printf("  lmux <command> [args...]          Run a command (connects to lmux socket)\n");
    printf("  lmux --socket <path> <cmd> [args] Use specific socket path\n");
    printf("  lmux --json <cmd> [args]          Raw JSON output\n");
    printf("  lmux -C attach-session            Open a control session (tmux -C equivalent)\n");
    printf("  lmux -C <command> [args]          Run one command with %%begin/%%end framing\n");
    printf("  lmux daemon                       Start headless lmux daemon\n");
    printf("  lmux help                         Show this help\n");
    printf("  lmux version                      Show version\n\n");
    printf("Commands:\n");

    size_t count = 0;
    const lmux_cmd_entry *entries = lmux_registry_all(&count);
    for (size_t i = 0; i < count; i++) {
        printf("  %-35s %s\n", entries[i].name, entries[i].summary);
    }

    printf("\n");
    printf("  list-commands                      List all available commands\n");
    printf("  health.live                        Check if daemon is alive\n");
    printf("  health.ready                       Check if daemon is ready\n");
    printf("  metrics                            Show server metrics\n");
    printf("  logs [level] [--follow] [--limit N]  Show recent logs (level: debug|info|warn|error)\n");
    printf("  task new [PROMPT] [--repo DIR] [--agent A]  New branch + worktree + workspace\n");
    printf("  task list|archive|rm|doctor        Manage tasks (lmux task --help)\n");
    printf("  agent-hooks status|diff|install|uninstall [AGENT...] [--yes]\n");
    printf("                                     Add lmux state hooks to Claude Code, Codex, Gemini, OpenCode, pi\n");
    printf("  control.attach                     Enter control mode (framed; use with -C)\n");
    printf("  refresh-client [-B name:what:format] Subscribe/unsubscribe control notifications\n\n");
    printf("Tmux compatibility:\n");
    printf("  lmux tmux new-session [-s name]    Create a new workspace\n");
    printf("  lmux tmux kill-session [-t name]   Close a workspace\n");
    printf("  lmux tmux split-window [-h|-v]     Split a surface\n");
    printf("  lmux tmux select-pane [-t target]  Focus a pane\n");
    printf("  lmux tmux select-window [-t target] Focus a workspace\n");
    printf("  lmux tmux list-sessions            List workspaces\n");
    printf("  lmux tmux list-panes               List panes\n");
    printf("  lmux tmux send-keys [-t target] text Send text to a pane\n");
    printf("  lmux tmux rename-session [-t old] new Rename a workspace\n");
    printf("  lmux tmux kill-server              Quit lmux daemon\n");
    printf("\nBrowser commands:\n");
    printf("  browser.open <url>                 Open URL in browser pane\n");
    printf("  browser.snapshot                   Get accessibility tree\n");
    printf("  browser.click <selector>           Click element by CSS selector\n");
    printf("  browser.fill <selector> <value>    Fill form field\n");
    printf("  browser.evaluate <js>              Execute JavaScript\n");
    printf("  browser.screenshot [path]          Capture screenshot\n");
    printf("  browser.list                       List open browsers\n");
}

static void print_version(void) {
    printf("lmux version %s\n", LMUX_VERSION);
}

int main(int argc, char **argv) {
    /* Default socket path. */
    const char *socket_path = NULL;
    bool raw_json = false;
    bool control_mode = false;

    /* Parse global flags. */
    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            socket_path = argv[++i];
        } else if (strcmp(argv[i], "--json") == 0) {
            raw_json = true;
        } else if (strcmp(argv[i], "-C") == 0) {
            control_mode = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            print_version();
            return 0;
        } else {
            fprintf(stderr, "lmux: unknown flag: %s\n", argv[i]);
            fprintf(stderr, "Try 'lmux help' for usage.\n");
            return 1;
        }
        i++;
    }

    /* Resolve socket path from env if not given via flag. */
    if (!socket_path) {
        socket_path = getenv("LMUX_SOCKET_PATH");
    }
    if (!socket_path) {
        const char *run = getenv("XDG_RUNTIME_DIR");
        if (!run) run = "/tmp";
        static char default_path[256];
        snprintf(default_path, sizeof default_path, "%s/lmux.sock", run);
        socket_path = default_path;
    }

    g_socket_path = socket_path;

    /* Remaining args = command. */
    argc -= i;
    argv += i;

    /* Check for command-specific help */
    if (argc >= 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
        size_t count = 0;
        const lmux_cmd_entry *entries = lmux_registry_all(&count);
        int found = 0;
        for (size_t i = 0; i < count; i++) {
            if (strcmp(entries[i].name, argv[0]) == 0) {
                printf("lmux %s — %s\n\n", entries[i].name, entries[i].summary);
                printf("%s\n", entries[i].help);
                found = 1;
                break;
            }
        }
        if (!found) {
            fprintf(stderr, "lmux: unknown command: %s\n", argv[0]);
            fprintf(stderr, "Try 'lmux help' for a list of commands.\n");
            return 1;
        }
        return 0;
    }

    /* Control mode (tmux -C equivalent) handles its own dispatch. */
    if (control_mode) {
        return run_control_client(socket_path, argc, argv);
    }

    if (argc < 1) {
        /* Check if lmux daemon is running by trying ping. */
        int fd = connect_socket(socket_path);
        if (fd >= 0) {
            close(fd);
            print_usage();
            return 0;
        }
        /* Print help with daemon hint if no socket. */
        print_usage();
        printf("\n(lmux daemon not running at %s)\n", socket_path);
        return 0;
    }

    const char *command = argv[0];

    /* Handle local commands. */
    if (strcmp(command, "help") == 0) {
        print_usage();
        return 0;
    }
    if (strcmp(command, "version") == 0) {
        print_version();
        return 0;
    }

    /* Daemon mode: start headless lmux with socket server. */
    if (strcmp(command, "daemon") == 0) {
        int http_port = 0;
        const char *env_port = getenv("LMUX_HTTP_PORT");
        if (env_port && *env_port) http_port = atoi(env_port);
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--http-port") == 0 && i + 1 < argc) {
                http_port = atoi(argv[++i]);
            }
        }
        if (http_port < 0 || http_port > 65535) {
            fprintf(stderr, "lmux: --http-port must be 1-65535 (0 = off)\n");
            return 1;
        }
        printf("Starting lmux daemon on %s...\n", socket_path);
        fflush(stdout);
        /* Detach from terminal session so SIGTERM from controlling terminal
           doesn't affect the daemon. */
        if (setsid() < 0) {
            fprintf(stderr, "lmux: setsid() failed\n");
        }
        /* Ignore SIGPIPE so write() to disconnected client sockets
           returns EPIPE instead of killing the process. */
        signal(SIGPIPE, SIG_IGN);
        lmux_app *app = lmux_app_new(socket_path);
        if (!app) {
            fprintf(stderr, "lmux: failed to create app\n");
            return 1;
        }
        /* Set up signal handlers for graceful shutdown */
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = handle_signal;
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
        /* SIGCHLD: reap terminated child processes immediately (no zombies). */
        sa.sa_handler = sigchld_handler;
        sigaction(SIGCHLD, &sa, NULL);
        daemon_app_global = app;
        lmux_app_start(app);
        if (!app) {
            fprintf(stderr, "lmux: failed to create app\n");
            return 1;
        }
        /* Create a default workspace. */
        lmux_workspace_create(app, "default");
        /* Restore the session BEFORE the socket starts accepting clients.
         *
         * Restoring rebuilds the entire model under the write lock, and a
         * large snapshot (50 workspaces / 260 surfaces) takes long enough
         * that clients connecting early simply block on the lock until their
         * socket timeout expires and they report "empty response" (#9).
         * Restoring first means the daemon is never advertised as ready while
         * its model is half-rebuilt, so there is no window for a client to
         * observe freed memory either. */
        lmux_app_auto_restore_locked(app);
        /* Start socket server. */
        if (lmux_server_start_threaded(app) != 0) {
            fprintf(stderr, "lmux: failed to start socket server\n");
            lmux_app_free(app);
            return 1;
        }
        /* Optional HTTP log server (off by default). It used to start on
         * 127.0.0.1:8080 with every daemon, unauthenticated, which let any
         * local user read the logs and took the port most dev servers use. */
        if (http_port > 0) {
            if (lmux_http_server_start(app, http_port) != 0) {
                fprintf(stderr, "lmux: failed to start HTTP log server on 127.0.0.1:%d\n", http_port);
            } else {
                printf("HTTP log server on 127.0.0.1:%d (token: lmux http.info)\n", http_port);
            }
        }
        printf("lmux daemon ready. PID=%d\n", getpid());
        fflush(stdout);
        /* Main loop: check both app state and async exit flag. */
        while (lmux_app_is_running(app) && !daemon_should_exit) {
            lmux_app_tick(app);
            /* Sleep until a pane pty / attached view has data (<=16ms), so
             * relayed keystrokes are not delayed by a fixed tick. */
            lmux_app_wait(app, 16);
        }
        /* Graceful shutdown: save snapshot, stop server, cleanup.
         * lmux_app_quit() saves to the configured auto_save_path, and only
         * when "Auto-save session" is on. This used to also save to a path
         * recomputed here, ignoring both a custom path and the setting. */
        if (daemon_app_global) {
            lmux_app_quit(daemon_app_global, 0);
        }
        lmux_http_server_stop();
        lmux_server_stop(app);
        lmux_app_free(app);
        return 0;
    }
    /* Web dashboard mode: start Python HTTP server. */
    if (strcmp(command, "web") == 0) {
        /* Find the dashboard next to this binary: installed
         * (<prefix>/bin/lmux -> <prefix>/share/lmux/web) or in the source
         * tree (build/lmux -> web/). Never relative to the current
         * directory: `lmux web` run inside a cloned repository would run
         * that repository's web/server.py. */
        const char *script = NULL;
        static char script_path[2048];
        char path_buf[1024];
        ssize_t len = readlink("/proc/self/exe", path_buf, sizeof(path_buf) - 1);
        if (len > 0) {
            path_buf[len] = '\0';
            char *slash = strrchr(path_buf, '/');
            if (slash) {
                *slash = '\0';
                const char *rel[] = {"../share/lmux/web/server.py", "../web/server.py"};
                for (size_t i = 0; i < sizeof rel / sizeof rel[0] && !script; i++) {
                    int written = snprintf(script_path, sizeof(script_path), "%s/%s",
                                           path_buf, rel[i]);
                    if (written > 0 && (size_t)written < sizeof(script_path) &&
                        access(script_path, F_OK) == 0)
                        script = script_path;
                }
            }
        }
        if (!script && access("/usr/share/lmux/web/server.py", F_OK) == 0)
            script = "/usr/share/lmux/web/server.py";
        if (!script) { fprintf(stderr, "lmux: cannot find web/server.py\n"); return 1; }
        /* Pass every option through (--port, --host, --insecure-listen):
         * server.py checks them. argv[0] is the command here. */
        char **av = calloc((size_t)argc + 3, sizeof *av);
        if (!av) return 1;
        int k = 0;
        av[k++] = "python3";
        av[k++] = (char *)script;
        for (int i = 1; i < argc; i++) av[k++] = argv[i];
        av[k] = NULL;
        fflush(stdout);
        execvp("python3", av);
        free(av);
        perror("lmux: failed to start web server");
        return 1;
    }

    /* agent-hooks: install lmux's state hooks into AI agents' own configs
     * (gui/agent_integrations.py). */
    if (strcmp(command, "agent-hooks") == 0 || strcmp(command, "agent_hooks") == 0 ||
        (strcmp(command, "agent") == 0 && argc >= 2 && strcmp(argv[1], "hooks") == 0)) {
        if (strcmp(command, "agent") == 0) { argc--; argv++; }
        return run_python_helper("agent_integrations.py", argc, argv, socket_path);
    }
    /* devices [list|pair|revoke|renew]: phones paired with the approval
     * page (gui/lmux_devices.py). */
    if (strcmp(command, "devices") == 0 || strcmp(command, "device") == 0)
        return run_python_helper("lmux_devices.py", argc, argv, socket_path);
    /* task new|ls|archive|rm|doctor: git worktrees as tasks
     * (gui/lmux_tasks.py). The dotted task.* commands go to the daemon. */
    if (strcmp(command, "task") == 0 || strcmp(command, "tasks") == 0)
        return run_python_helper("lmux_tasks.py", argc, argv, socket_path);

    /* Tmux compatibility layer: translate tmux commands to lmux commands. */
    if (strcmp(command, "tmux") == 0) {
        char *json_request = translate_tmux_command(argc, argv);
        if (!json_request) {
            return 1;
        }

        int fd = connect_socket(socket_path);
        if (fd < 0) {
            fprintf(stderr, "lmux: is the daemon running? (socket: %s)\n", socket_path);
            fprintf(stderr, "Try 'lmux daemon' to start it.\n");
            free(json_request);
            return 1;
        }

        char *response = send_request(fd, json_request);
        close(fd);

        if (!response) {
            free(json_request);
            return 1;
        }

        print_response(response, raw_json);
        int rc = exit_code_for_response(response);
        free(response);
        free(json_request);
        return rc;
    }

    /* agent.report --decide: the PermissionRequest hook (client-side wait). */
    {
        bool is_report = strcmp(command, "agent.report") == 0 || strcmp(command, "agent_report") == 0;
        int off = 0;
        if (strcmp(command, "agent") == 0 && argc >= 2 && strcmp(argv[1], "report") == 0) { is_report = true; off = 1; }
        if (is_report)
            for (int i = 1 + off; i < argc; i++)
                if (strcmp(argv[i], "--decide") == 0)
                    return run_agent_decide(socket_path, argc - off, argv + off);
    }
    if (strcmp(command, "away") == 0 || strcmp(command, "approval.away") == 0)
        return run_away(socket_path, argc, argv, raw_json);
    if (strcmp(command, "approvals") == 0)
        return run_approvals(socket_path, argc, argv, raw_json);

    /* agent.wait is client-side: it polls agent.states. */
    if (strcmp(command, "agent.wait") == 0 || strcmp(command, "agent-wait") == 0 ||
        strcmp(command, "agent_wait") == 0)
        return run_agent_wait(socket_path, argc, argv, raw_json);
    if (strcmp(command, "agent") == 0 && argc >= 2 && strcmp(argv[1], "wait") == 0)
        return run_agent_wait(socket_path, argc - 1, argv + 1, raw_json);

    /* Socket commands: connect, send, receive, print. */
    char *json_request = build_json_command(argc, argv);
    if (!json_request) {
        fprintf(stderr, "lmux: unknown command or missing args: %s\n", command);
        return 1;
    }

    /* Check if this is a logs --follow command */
    bool is_logs_follow = false;
    if (strstr(json_request, "\"cmd\":\"logs\"") && strstr(json_request, "\"follow\":true")) {
        is_logs_follow = true;
    }

    int fd = connect_socket(socket_path);
    if (fd < 0) {
        fprintf(stderr, "lmux: is the daemon running? (socket: %s)\n", socket_path);
        fprintf(stderr, "Try 'lmux daemon' to start it.\n");
        free(json_request);
        return 1;
    }

    char *response = send_request(fd, json_request);
    close(fd);

    if (!response) {
        free(json_request);
        return 1;
    }

    /* If logs --follow, connect to SSE endpoint and stream */
    if (is_logs_follow) {
        /* Check if response indicates SSE endpoint */
        const char *sse_endpoint = strstr(response, "\"sse_endpoint\":\"/api/logs/stream\"");
        int http_port = 0;
        char http_token[128] = {0};
        if (sse_endpoint &&
            lmux_json_extract_int(response, "http_port", &http_port) && http_port > 0 &&
            lmux_json_extract_string(response, "http_token", http_token, sizeof http_token)) {
            free(response);
            free(json_request);
            return sse_stream_logs(http_port, http_token);
        }
        if (strstr(response, "\"follow_unavailable\"")) {
            fprintf(stderr, "lmux: logs --follow needs the HTTP log server; "
                            "start the daemon with --http-port N (or LMUX_HTTP_PORT=N)\n");
        }
    }

    print_response(response, raw_json);
    int rc = exit_code_for_response(response);
    free(response);
    free(json_request);
    return rc;
}
