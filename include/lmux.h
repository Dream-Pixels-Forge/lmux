/*
 * lmux.h - Public C ABI for the lmux core library.
 *
 * The core is a pure-C library that:
 *   - Wraps the terminal emulator (Ghostty's libghostty if available,
 *     a built-in minimal VT/xterm shim otherwise for testing and
 *     graceful degradation).
 *   - Parses OSC 9 / OSC 99 / OSC 777 notification sequences.
 *   - Maintains the workspace model: workspaces, surfaces (horizontal
 *     tabs), panes (splits), each with cwd, branch, PR, listening ports,
 *     latest notification.
 *   - Implements the JSON socket protocol over a Unix domain socket.
 *
 * The GTK4 app and the lmux CLI both link against this library. The
 * design intent is that the core has zero GTK/GLib UI dependencies so
 * the CLI can run on a headless box and the protocol can be tested
 * without a display.
 *
 * This header is C-callable. The library is built as liblmux_core.so
 * (or .a) by the pnpm/npm build script.
 */
#ifndef LMUX_H
#define LMUX_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Versioning                                                          */
/* ------------------------------------------------------------------ */

/* Highest wire-protocol version the daemon speaks. v1: {"cmd","args"} ->
 * {"ok",...}. v2 adds an opt-in per-request "v" and "id" (see
 * lmux_dispatch_json) and the "hello" handshake. */
#define LMUX_PROTOCOL_MAX 2

#define LMUX_VERSION_MAJOR 1
#define LMUX_VERSION_MINOR 2
#define LMUX_VERSION_PATCH 0
#define LMUX_VERSION "1.2.0"

const char *lmux_version(void);

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */

typedef enum {
    LMUX_LOG_DEBUG = 0,
    LMUX_LOG_INFO  = 1,
    LMUX_LOG_WARN  = 2,
    LMUX_LOG_ERROR = 3,
} lmux_log_level;

void lmux_log_set_level(lmux_log_level level);
void lmux_log_set_file(const char *path);
void lmux_log_set_json(bool enabled);
void lmux_log_set_rotation(int max_size_mb, int max_files);
void lmux_log(lmux_log_level level, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
void lmux_log_request(const char *request_id, const char *cmd, bool ok, const char *detail);

/* ------------------------------------------------------------------ */
/* Opaque handles                                                      */
/* ------------------------------------------------------------------ */

typedef struct lmux_app      lmux_app;
typedef struct lmux_workspace lmux_workspace;
typedef struct lmux_surface   lmux_surface;
typedef struct lmux_pane      lmux_pane;

/* Workspace id type. Stable for the lifetime of the app. */
typedef uint32_t lmux_id;

/* ------------------------------------------------------------------ */
/* Workspace metadata - what the sidebar renders per row.              */
/* ------------------------------------------------------------------ */

typedef struct {
    char    id[64];           /* opaque workspace id (UUID-like)       */
    char    title[256];       /* user-facing title                    */
    char    cwd[1024];        /* working directory (full path)        */
    char    git_branch[128];  /* current git branch, "" if not a repo */
    char    pr_label[64];     /* e.g. "PR #42" or ""                  */
    char    ports[256];       /* comma-separated listening ports      */
    char    last_notify[512]; /* most recent notification text        */
    bool    unread;           /* true if any notification unread      */
    bool    waiting;          /* true if agent waiting for input      */
} lmux_workspace_info;

typedef struct {
    lmux_id id;                /* surface id                            */
    char    title[128];        /* horizontal-tab title                  */
    bool    focused;           /* true if currently focused surface     */
} lmux_surface_info;

typedef struct {
    lmux_id id;                /* pane id                               */
    char    kind[16];          /* "terminal" | "browser"                */
    bool    focused;           /* true if focused within its surface    */
    /* OSC 133 shell-integration command telemetry (ISS-0037).
     * Additive: pre-existing consumers (memset + first 3 fields) are
     * unaffected. All zero/false when no markers have been parsed. */
    bool    command_running;           /* B seen, C/D not yet           */
    int     last_command_exit;         /* D<code>; 0 default            */
    long    last_command_duration_ms;  /* C - B on monotonic clock      */
    long    last_command_started;      /* B, epoch ms                   */
} lmux_pane_info;

/* ------------------------------------------------------------------ */
/* App lifecycle                                                       */
/* ------------------------------------------------------------------ */

lmux_app *lmux_app_new(const char *socket_path);
void      lmux_app_free(lmux_app *app);

/* Install a poll-style loop hook: app polls events every ~16ms.
 * The host (GTK) is expected to call lmux_app_tick from its main
 * loop, or use the GLib integration helper below. */
void lmux_app_tick(lmux_app *app);

/* Blocking run loop for headless / CLI usage. Returns when quit. */
int  lmux_app_run(lmux_app *app);
/* Block up to timeout_ms until a pane pty or attached view is readable. */
void lmux_app_wait(lmux_app *app, int timeout_ms);
void lmux_app_quit(lmux_app *app, int exit_code);

/* Set the running flag so the main loop will execute.
 * Call before a custom event loop that uses lmux_app_is_running(). */
void lmux_app_start(lmux_app *app);

/* Check if the app is still running. */
bool lmux_app_is_running(const lmux_app *app);

/* ------------------------------------------------------------------ */
/* Workspace operations                                                */
/* ------------------------------------------------------------------ */

lmux_workspace *lmux_workspace_create(lmux_app *app, const char *title);
void            lmux_workspace_close (lmux_app *app, lmux_workspace *ws);
lmux_workspace *lmux_workspace_ssh_create(lmux_app *app, const char *ssh_target, int port);
size_t          lmux_workspace_count (lmux_app *app);
lmux_workspace *lmux_workspace_focused(lmux_app *app);
lmux_workspace *lmux_workspace_by_index(lmux_app *app, size_t index);
lmux_workspace *lmux_workspace_by_id(lmux_app *app, lmux_id id);

bool lmux_workspace_get_info(lmux_workspace *ws, lmux_workspace_info *out);

lmux_id lmux_workspace_get_id(lmux_workspace *ws);

void lmux_workspace_set_title(lmux_workspace *ws, const char *title);
void lmux_workspace_set_cwd  (lmux_workspace *ws, const char *cwd);

/* Refresh git/ports/branch metadata. Idempotent and cheap. */
void lmux_workspace_refresh(lmux_workspace *ws);

/* ------------------------------------------------------------------ */
/* Surface (horizontal tab) operations                                 */
/* ------------------------------------------------------------------ */

lmux_surface *lmux_surface_create(lmux_workspace *ws, const char *title);
void          lmux_surface_close (lmux_workspace *ws, lmux_surface *s);
size_t        lmux_surface_count (lmux_workspace *ws);
lmux_surface *lmux_surface_focused(lmux_workspace *ws);
lmux_surface *lmux_surface_find_by_id(lmux_workspace *ws, lmux_id id);
bool          lmux_surface_get_info   (lmux_surface *s, lmux_surface_info *out);
lmux_id       lmux_surface_get_id(lmux_surface *s);
void          lmux_surface_set_title(lmux_surface *s, const char *title);

/* ------------------------------------------------------------------ */
/* Pane (split) operations                                             */
/* ------------------------------------------------------------------ */

typedef enum {
    LMUX_SPLIT_HORIZONTAL = 0, /* new pane to the right of current  */
    LMUX_SPLIT_VERTICAL   = 1, /* new pane below the current pane   */
} lmux_split_dir;

lmux_pane *lmux_pane_split(lmux_workspace *ws, lmux_surface *s,
                           lmux_split_dir dir, const char *command,
                           bool spawn_pty);
void       lmux_pane_close(lmux_workspace *ws, lmux_pane *p);
size_t     lmux_pane_count(lmux_workspace *ws);
lmux_pane *lmux_pane_focused(lmux_workspace *ws);
void       lmux_pane_focus  (lmux_workspace *ws, lmux_pane *p);
void       lmux_pane_focus_dir(lmux_workspace *ws,
                               int dx, int dy);   /* -1,0,+1 each     */

bool lmux_pane_get_info(lmux_pane *p, lmux_pane_info *out);
lmux_id  lmux_pane_get_id(lmux_pane *p);

/* Remain-on-exit: keep pane scrollback and allow respawn after child exits */
bool lmux_pane_set_remain_on_exit(lmux_pane *pane, bool enabled);
bool lmux_pane_get_remain_on_exit(const lmux_pane *pane);

/* Respawn pane with its original command */
bool lmux_pane_respawn(lmux_pane *pane);

/* Capture pane scrollback content */
char *lmux_pane_capture(lmux_pane *pane, long start_line, long end_line);

/* Send keystrokes to a terminal pane. Text is interpreted as
 * key-name syntax: literal chars, C-X for Ctrl-X, M-x for Alt-x. */
void lmux_pane_send_keys(lmux_pane *p, const char *keys);
bool lmux_pane_pty_set_size(lmux_pane *p, int cols, int rows);

/* Browser pane: open URL, evaluate JS, snapshot a11y tree. */
void lmux_browser_open_url(lmux_pane *p, const char *url);
char *lmux_browser_eval_js(lmux_pane *p, const char *script); /* free with free() */
char *lmux_browser_snapshot(lmux_pane *p);                    /* free with free() */

/* ------------------------------------------------------------------ */
/* Notifications                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t seq;             /* monotonic, 1-based                  */
    char     text[1024];      /* body                                */
    char     workspace_id[64];/* owning workspace                    */
    bool     waiting;         /* true if agent is waiting for input  */
    time_t   created_at;      /* time of creation (time(NULL))         */
    lmux_id  pane_id;         /* pane that raised it, 0 if unknown     */
} lmux_notification;

/* Notification ring — visual indicator that a pane needs attention */
typedef struct {
    lmux_id  pane_id;
    bool     active;          /* true if ring is showing */
    time_t   activated_at;    /* when ring was activated */
    char     reason[256];     /* why ring was activated */
} lmux_notification_ring;

/* Notification hook — composable filter/transform/redirect */
#define LMUX_MAX_HOOKS 32
typedef struct {
    char event[64];           /* "agent.output", "agent.error", etc. */
    char filter[256];         /* JSONPath filter expression */
    char transform[512];      /* transform script */
    char redirect[256];       /* redirect target */
    bool enabled;
} lmux_notification_hook;

void lmux_notify(lmux_app *app, const char *text, bool waiting);
void lmux_workspace_notify(lmux_workspace *ws, const char *text, bool waiting);
void lmux_desktop_notify(const char *title, const char *body);

size_t               lmux_notification_count(lmux_app *app);
const lmux_notification *lmux_notification_at(lmux_app *app, size_t index);
void                 lmux_notification_mark_read(lmux_app *app, uint64_t seq);

/* Notification rings */
bool lmux_notification_ring_add(lmux_app *app, lmux_id pane_id, const char *reason);
bool lmux_notification_ring_clear(lmux_app *app, lmux_id pane_id);
size_t lmux_notification_ring_count(lmux_app *app);
const lmux_notification_ring *lmux_notification_ring_at(lmux_app *app, size_t index);

/* Notification hooks */
int  lmux_notification_hook_add(lmux_app *app, const char *event, const char *filter,
                                 const char *transform, const char *redirect);
bool lmux_notification_hook_remove(lmux_app *app, const char *event);
size_t lmux_notification_hook_count(lmux_app *app);
const lmux_notification_hook *lmux_notification_hook_at(lmux_app *app, size_t index);

/* ------------------------------------------------------------------ */
/* Hook registry (named hooks, after-*, monitor)                      */
/* ------------------------------------------------------------------ */

/* Hook scope: where the hook applies */
typedef enum {
    LMUX_HOOK_SCOPE_SERVER   = 0,  /* global, fires for all */
    LMUX_HOOK_SCOPE_SESSION  = 1,  /* per-workspace (session) */
    LMUX_HOOK_SCOPE_WINDOW   = 2,  /* per-surface (window) */
    LMUX_HOOK_SCOPE_PANE     = 3,  /* per-pane */
} lmux_hook_scope;

/* Hook entry - public view */
typedef struct {
    lmux_id        id;            /* unique hook id */
    char           name[64];      /* hook name (e.g., "session-created") */
    lmux_hook_scope scope;        /* scope of the hook */
    lmux_id        target_id;     /* target workspace/surface/pane id (0 for global) */
    char           command[512];  /* shell command to execute */
    bool           enabled;       /* whether hook is active */
} lmux_hook;

/* Core hook names (tmux-compatible subset) */
#define LMUX_HOOK_SESSION_CREATED      "session-created"
#define LMUX_HOOK_SESSION_CLOSED       "session-closed"
#define LMUX_HOOK_SESSION_RENAMED      "session-renamed"
#define LMUX_HOOK_WINDOW_CREATED       "window-created"
#define LMUX_HOOK_WINDOW_CLOSED        "window-closed"
#define LMUX_HOOK_WINDOW_RENAMED       "window-renamed"
#define LMUX_HOOK_PANE_CREATED         "pane-created"
#define LMUX_HOOK_PANE_CLOSED          "pane-closed"
#define LMUX_HOOK_PANE_FOCUSED         "pane-focused"

/* After-* hook names */
#define LMUX_HOOK_AFTER_SESSION_CREATED  "after-session-created"
#define LMUX_HOOK_AFTER_WINDOW_CREATED   "after-window-created"
#define LMUX_HOOK_AFTER_PANE_CREATED     "after-pane-created"
#define LMUX_HOOK_AFTER_PANE_CLOSED      "after-pane-closed"
#define LMUX_HOOK_AFTER_ATTACH           "after-attach"
#define LMUX_HOOK_AFTER_DETACH           "after-detach"
#define LMUX_HOOK_AFTER_SPLIT            "after-split"
#define LMUX_HOOK_AFTER_RESIZE           "after-resize"

/* Monitor hook names */
#define LMUX_HOOK_MONITOR_ACTIVITY     "monitor-activity"
#define LMUX_HOOK_MONITOR_BELL         "monitor-bell"
#define LMUX_HOOK_MONITOR_SILENCE      "monitor-silence"

/* Pane lifecycle hooks */
#define LMUX_HOOK_PANE_DIED            "pane-died"
#define LMUX_HOOK_PANE_EXITED          "pane-exited"

/* Monitor actions (mirror tmux activity-action/bell-action) */
#define LMUX_MONITOR_ACTION_ANY        "any"
#define LMUX_MONITOR_ACTION_CURRENT    "current"
#define LMUX_MONITOR_ACTION_OTHER      "other"
#define LMUX_MONITOR_ACTION_NONE       "none"

/* Hook registry management */
int  lmux_hook_add(lmux_app *app, const char *name, const char *command);
int  lmux_hook_add_scoped(lmux_app *app, const char *name, lmux_hook_scope scope,
                           lmux_id target_id, const char *command);
bool lmux_hook_remove(lmux_app *app, const char *name);
bool lmux_hook_remove_by_id(lmux_app *app, lmux_id hook_id);
bool lmux_hook_set_enabled(lmux_app *app, const char *name, bool enabled);
size_t lmux_hook_count(lmux_app *app);
const lmux_hook *lmux_hook_at(lmux_app *app, size_t index);
const lmux_hook *lmux_hook_find(lmux_app *app, const char *name);

/* Monitor hook configuration per pane */
bool lmux_pane_set_monitor_activity_interval(lmux_pane *pane, int interval_ms);
bool lmux_pane_set_monitor_silence_interval(lmux_pane *pane, int interval_ms);
int  lmux_pane_get_monitor_activity_interval(const lmux_pane *pane);
int  lmux_pane_get_monitor_silence_interval(const lmux_pane *pane);

bool lmux_pane_set_monitor_activity_action(lmux_pane *pane, const char *action);
bool lmux_pane_set_monitor_bell_action(lmux_pane *pane, const char *action);
bool lmux_pane_set_monitor_silence_action(lmux_pane *pane, const char *action);
const char *lmux_pane_get_monitor_activity_action(const lmux_pane *pane);
const char *lmux_pane_get_monitor_bell_action(const lmux_pane *pane);
const char *lmux_pane_get_monitor_silence_action(const lmux_pane *pane);

/* ------------------------------------------------------------------ */
/* Window management                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    lmux_id  id;
    char     title[256];
    lmux_id  workspace_ids[64];   /* workspaces in this window */
    size_t   workspace_count;     /* number of workspaces */
    lmux_id  focused_workspace;   /* currently focused workspace in window */
    int      x, y;               /* position */
    int      width, height;      /* size */
    bool     fullscreen;
    time_t   created_at;
} lmux_window;

lmux_window *lmux_window_create(lmux_app *app, const char *title);
void lmux_window_close(lmux_app *app, lmux_id window_id);
lmux_window *lmux_window_by_id(lmux_app *app, lmux_id id);
bool lmux_window_focus(lmux_app *app, lmux_id window_id);
bool lmux_window_move_workspace(lmux_app *app, lmux_id window_id, lmux_id workspace_id);
size_t lmux_window_count(lmux_app *app);
const lmux_window *lmux_window_at(lmux_app *app, size_t index);

/* ------------------------------------------------------------------ */
/* Persistent SSH PTY                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    lmux_id  id;
    char     host[256];           /* SSH host */
    char     user[128];           /* SSH user */
    char     key_path[512];       /* path to SSH key */
    char     pane_id_str[64];     /* associated pane */
    pid_t    ssh_pid;             /* SSH process ID */
    time_t   connected_at;        /* when connected */
    time_t   last_activity;       /* last activity */
    bool     active;              /* true if session is active */
    char     session_file[512];   /* path to session file for persistence */
} lmux_ssh_session;

lmux_ssh_session *lmux_ssh_session_create(lmux_app *app, const char *host,
                                            const char *user, const char *key_path);
bool lmux_ssh_session_attach(lmux_ssh_session *s, lmux_id pane_id);
bool lmux_ssh_session_detach(lmux_app *app, lmux_id session_id);
bool lmux_ssh_session_kill(lmux_app *app, lmux_id session_id);
size_t lmux_ssh_session_count(lmux_app *app);
const lmux_ssh_session *lmux_ssh_session_at(lmux_app *app, size_t index);
bool lmux_ssh_session_save(lmux_app *app, const char *path);
bool lmux_ssh_session_restore(lmux_app *app, const char *path);

/* ------------------------------------------------------------------ */
/* Feed Panel                                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    lmux_id  id;
    char     title[256];
    char     filter[256];          /* filter expression (event type, agent, etc. */
    size_t   max_entries;          /* max entries to keep */
    bool     auto_scroll;          /* auto-scroll to bottom */
    time_t   created_at;
} lmux_feed_panel;

typedef struct {
    lmux_id  panel_id;
    uint64_t seq;                  /* monotonic sequence */
    char     event_type[64];       /* "agent.output", "notification", etc. */
    char     source[128];          /* source agent/workspace */
    char     text[2048];           /* content */
    time_t   timestamp;
} lmux_feed_entry;

lmux_feed_panel *lmux_feed_panel_create(lmux_app *app, const char *title, const char *filter);
bool lmux_feed_panel_close(lmux_app *app, lmux_id panel_id);
lmux_feed_panel *lmux_feed_panel_by_id(lmux_app *app, lmux_id id);
size_t lmux_feed_panel_count(lmux_app *app);
const lmux_feed_panel *lmux_feed_panel_at(lmux_app *app, size_t index);

bool lmux_feed_entry_add(lmux_app *app, lmux_id panel_id, const char *event_type,
                          const char *source, const char *text);
size_t lmux_feed_entry_count(lmux_app *app, lmux_id panel_id);
const lmux_feed_entry *lmux_feed_entry_at(lmux_app *app, lmux_id panel_id, size_t index);
bool lmux_feed_panel_clear(lmux_app *app, lmux_id panel_id);

/* ------------------------------------------------------------------ */
/* Paste buffers                                                       */
/* ------------------------------------------------------------------ */

/* Named paste buffer entry. */
typedef struct {
    char     name[64];           /* buffer name (buffer0001, buffer0002, etc.) */
    char    *data;               /* buffer contents (malloc'd) */
    size_t   size;               /* size of data in bytes */
    time_t   created_at;         /* creation timestamp */
} lmux_buffer;

/* Set a buffer's contents. If name is NULL, auto-generates bufferNNNN name.
 * Returns 0 on success, -1 on error (e.g., OOM). */
int  lmux_buffer_set(lmux_app *app, const char *name, const char *data, size_t size);

/* Get a buffer's contents. Returns number of bytes copied (0 if not found or empty).
 * If out is NULL, returns the buffer size without copying. */
size_t lmux_buffer_get(lmux_app *app, const char *name, char *out, size_t cap);

/* Delete a buffer by name. Returns true if buffer existed and was deleted. */
bool lmux_buffer_delete(lmux_app *app, const char *name);

/* List all buffer names into the provided array. Returns number of names written.
 * Caller must free each name with free(). */
size_t lmux_buffer_list(lmux_app *app, char **out_names, size_t max_names);

/* Get the total number of buffers. */
size_t lmux_buffer_count(lmux_app *app);

/* Set the maximum number of buffers (0 = unlimited). When exceeded, oldest
 * buffers are evicted FIFO. */
void lmux_buffer_set_limit(lmux_app *app, size_t limit);

/* Get the current buffer limit. */
size_t lmux_buffer_get_limit(lmux_app *app);

/* Save a buffer to a file. Returns true on success. */
bool lmux_buffer_save(lmux_app *app, const char *name, const char *path);

/* Load a buffer from a file. Creates or overwrites buffer with given name.
 * Returns true on success. */
bool lmux_buffer_load(lmux_app *app, const char *name, const char *path);

/* Capture pane content into a buffer. start_line/end_line specify range
 * (negative values count from end, like tmux -S/-E). Returns 0 on success. */
int lmux_buffer_capture_pane(lmux_app *app, lmux_pane *pane, const char *buffer_name,
                             long start_line, long end_line);

/* Check if a buffer exists. Returns true if buffer exists (even if empty). */
bool lmux_buffer_exists(lmux_app *app, const char *name);

/* Get buffer size. Returns size, or SIZE_MAX if buffer doesn't exist. */
size_t lmux_buffer_get_size(lmux_app *app, const char *name);

/* ------------------------------------------------------------------ */
/* Event queue                                                         */
/* ------------------------------------------------------------------ */

/* Push a formatted event JSON string onto the event queue. */
void lmux_event_push(lmux_app *app, const char *name, const char *category, const char *body_fmt, ...);

/* Return the number of pending events. */
size_t lmux_events_pending(lmux_app *app);
const char *lmux_app_boot_id(const lmux_app *app);
uint64_t    lmux_app_event_seq(const lmux_app *app);

/* Pop and return the oldest event string. Caller must free(). */
char *lmux_event_pop(lmux_app *app);
/* Next replay event after *cursor (advances it); NULL when caught up. */
char *lmux_event_next(lmux_app *app, uint64_t *cursor);
/* pane.attach: see model.c. On success *fd_out is a pty master to send. */
char *lmux_pane_attach_json(lmux_app *app, const char *request_json, int *fd_out);

/* ------------------------------------------------------------------ */
/* Session snapshot / restore (best-effort, atomic write)              */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t version;          /* bump when layout schema changes      */
    char     cwd[1024];
    char     command[512];
    int      split_dir;        /* 0=H 1=V, -1 for root                  */
} lmux_pane_snapshot;

typedef struct {
    char    title[256];
    char    cwd[1024];
    size_t  pane_count;
    lmux_pane_snapshot panes[32];
} lmux_surface_snapshot;

typedef struct {
    char    title[256];
    char    cwd[1024];
    size_t  surface_count;
    lmux_surface_snapshot surfaces[16];
} lmux_workspace_snapshot;

bool lmux_snapshot_save (const lmux_app *app, const char *path);
bool lmux_snapshot_load (lmux_app *app, const char *path);
bool lmux_snapshot_load_with_recovery(lmux_app *app, const char *path);

/* ------------------------------------------------------------------ */
/* OSC escape parser - public for testing and reuse.                  */
/* ------------------------------------------------------------------ */

typedef struct lmux_osc_parser lmux_osc_parser;

lmux_osc_parser *lmux_osc_parser_new(void);
void             lmux_osc_parser_free(lmux_osc_parser *p);

/* Feed bytes. When a complete OSC 9 / 99 / 777 / 133 sequence is parsed,
 * *out_text is filled with the body (caller owns the buffer's lifetime
 * until the next feed call) and the function returns true. OSC 133
 * shell-integration markers (ISS-0037) complete with the marker payload
 * (A / B / C / D<code> / D;<code>) as the body. OSC 777 yields "title: body"
 * and only for "notify"; OSC 9 command forms such as "4;1;50" (progress)
 * complete without a result. */
bool lmux_osc_parser_feed(lmux_osc_parser *p, const char *bytes, size_t n,
                          const char **out_text, bool *out_waiting);

/* True when the last sequence completed by lmux_osc_parser_feed() was an
 * OSC 133 shell-integration marker (ISS-0037); *out_text then carries the
 * marker payload (A / B / C / D<code>). Valid until the next feed call.
 * OSC 133 has no waiting semantics, so out_waiting stays false. */
bool lmux_osc_parser_last_was_osc133(lmux_osc_parser *p);

/* Pop the next completed OSC 133 marker from the parser's queue.
 * Returns true if a marker was popped into `out_marker` (caller must
 * provide a buffer of at least 32 bytes). Returns false if queue empty. */
bool lmux_osc_parser_pop_133(lmux_osc_parser *p, char *out_marker);

/* ------------------------------------------------------------------ */
/* Socket protocol                                                    */
/* ------------------------------------------------------------------ */

/* The socket path is set when the app is constructed. External
 * clients (including the lmux CLI) connect, send a single
 * JSON request {"cmd": "...", "args": {...}}, and receive a single
 * JSON response {"ok": bool, "result": ..., "error": "..."}.  */
const char *lmux_socket_path(const lmux_app *app);

/* For embedders that want to dispatch JSON requests directly. */

/* ------------------------------------------------------------------ */
/* Command registry                                                     */
/* ------------------------------------------------------------------ */

/* Table-driven registry of the commands the daemon can dispatch.
 * Additive (Strangler-Fig): it describes the dispatch surface without
 * replacing the strcmp chain in model.c. */
typedef struct lmux_cmd_entry {
    const char *name;       /* command name, e.g. "workspace.create"   */
    const char *summary;    /* one-line description                    */
    const char *help;       /* detailed help text with schema          */
} lmux_cmd_entry;

/* Return the full command table (static storage). `count` is set to the
 * number of entries when non-NULL. Never returns NULL. */
const lmux_cmd_entry *lmux_registry_all(size_t *count);

/* Look up a command by name. Returns NULL when not found. */
const lmux_cmd_entry *lmux_registry_get(const char *name);

/* ------------------------------------------------------------------ */
/* Unix socket server                                                   */
/* ------------------------------------------------------------------ */

/* Start the socket server (blocking accept). Returns 0 on success. */
int lmux_server_start(lmux_app *app);

/* Start the socket server in a background thread. Returns 0 on success. */
int lmux_server_start_threaded(lmux_app *app);

/* Non-blocking tick: accept and serve one pending connection.
 * Returns 1 if a request was handled, 0 otherwise. Call from the
 * host's main loop (e.g. GTK idle callback). */
int lmux_server_tick(lmux_app *app);

/* Stop the server, close the socket, remove the socket file. */
void lmux_server_stop(lmux_app *app);

/* Accessors for server internals (used by server.c, opaque to callers). */
int  lmux_server_get_listen_fd(const lmux_app *app);
void lmux_server_set_listen_fd(lmux_app *app, int fd);

/* Metrics accessors (server.c increments, model.c reads). */
void lmux_metrics_inc_requests(lmux_app *app);
void lmux_metrics_inc_errors(lmux_app *app);
void lmux_metrics_inc_connections(lmux_app *app);

/* ------------------------------------------------------------------ */
/* Configuration                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    void **items;
    size_t len;
    size_t cap;
} lmux_config_vec;

typedef struct {
    char key[64];
    char action[128];
} lmux_keybinding;

typedef struct {
    char name[64];
    char fg[32];
    char bg[32];
    char cursor[32];
} lmux_theme_entry;

typedef struct {
    char name[128];
    lmux_config_vec workspace_ids;   /* lmux_id* items */
} lmux_workspace_group;

typedef struct {
    char font_family[128];
    int  font_size;
    char theme[64];
    int  scrollback_lines;
    bool show_sidebar;
    bool show_notifications_panel;
    bool auto_save_session;
    int  auto_save_interval_sec;
    lmux_config_vec keybindings;       /* lmux_keybinding* items */
    lmux_config_vec themes;            /* lmux_theme_entry* items */
    lmux_config_vec workspace_groups;  /* lmux_workspace_group* items */
    char default_shell[256];
    char agent_paths[5][512];  /* claude-code, opencode, codex, aider, goose */

    /* Logging configuration */
    char log_file[512];          /* Path to log file */
    int  log_level;              /* 0=debug, 1=info, 2=warn, 3=error */
    bool log_json;               /* JSON format logs */
    int  log_max_size_mb;        /* Max log file size in MB before rotation */
    int  log_max_files;          /* Max number of rotated log files to keep */
} lmux_config;

lmux_config *lmux_config_new(void);
void         lmux_config_free(lmux_config *cfg);
const char  *lmux_config_path(char *buf, size_t cap);
bool         lmux_config_load(lmux_config *cfg, const char *path);
bool         lmux_config_load_buf(lmux_config *cfg, const char *buf, size_t len);
bool         lmux_config_save(const lmux_config *cfg, const char *path);
lmux_keybinding  *lmux_config_find_key(lmux_config *cfg, const char *key);
lmux_theme_entry *lmux_config_find_theme(lmux_config *cfg, const char *name);
lmux_workspace_group *lmux_workspace_group_find(lmux_config *cfg, const char *name);
lmux_workspace_group *lmux_workspace_group_create(lmux_config *cfg, const char *name);
bool  lmux_workspace_group_add(lmux_config *cfg, const char *name, lmux_id ws_id);
bool  lmux_workspace_group_remove(lmux_config *cfg, const char *name, lmux_id ws_id);

/* ------------------------------------------------------------------ */
/* Agent management                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    char     name[64];           /* "claude-code", "opencode", "codex", or custom */
    char     command[1024];      /* full command to launch */
    pid_t    pid;                /* 0 if not running */
    int      status;             /* 0=stopped, 1=running, 2=waiting_input */
    lmux_id  workspace_id;      /* workspace this agent is associated with */
    lmux_id  pane_id;            /* pane the agent runs in */
    time_t   started_at;         /* when agent was started */
    lmux_id  id;                 /* unique agent id */
    /* Hibernation support */
    bool     hibernated;         /* true if agent is hibernated (killed to save resources) */
    time_t   last_activity;      /* timestamp of last activity */
    time_t   hibernated_at;      /* when agent was hibernated */
    char     resume_cmd[1024];   /* command to resume the agent */
} lmux_agent;

/* Agent state of a pane, reported by the agent's own hooks (agent.report)
 * or inferred by the fallback heuristics. NONE until something reports. */
typedef enum {
    LMUX_AGENT_NONE = 0,
    LMUX_AGENT_STARTING,   /* agent launched, no turn yet                   */
    LMUX_AGENT_WORKING,    /* running a turn: thinking, editing, tools      */
    LMUX_AGENT_BLOCKED,    /* waiting on the user: permission or a question */
    LMUX_AGENT_IDLE,       /* turn finished, waiting for the next prompt    */
    LMUX_AGENT_DONE,       /* agent session ended normally                  */
    LMUX_AGENT_FAILED,     /* agent session ended with an error             */
    LMUX_AGENT__COUNT
} lmux_agent_state;

/* "none", "starting", "working", "blocked", "idle", "done", "failed". */
const char *lmux_agent_state_name(lmux_agent_state s);
/* Parse a state name; returns false if unknown. */
bool lmux_agent_state_parse(const char *name, lmux_agent_state *out);

/* Spawn an agent process in a new pane. Returns the agent id, or 0 on failure. */
lmux_id lmux_agent_spawn(lmux_app *app, const char *name, const char *command, lmux_id workspace_id);

/* List agents - caller must free returned array */
lmux_agent **lmux_agent_list(lmux_app *app, size_t *out_count);

/* Stop an agent by id. Returns true on success. */
bool lmux_agent_stop(lmux_app *app, lmux_id agent_id);

/* Get agent by id */
lmux_agent *lmux_agent_get(lmux_app *app, lmux_id agent_id);

/* Update agent status (called when pane process exits) */
void lmux_agent_update_status(lmux_app *app, pid_t pid, int status);

/* Hibernate an agent — kills process to save resources */
bool lmux_agent_hibernate(lmux_app *app, lmux_id agent_id);

/* Resume a hibernated agent — restarts with saved command */
bool lmux_agent_resume(lmux_app *app, lmux_id agent_id);

/* Check and hibernate idle agents (called from event loop) */
void lmux_hibernation_check(lmux_app *app);

/* ------------------------------------------------------------------ */
/* Wait points (synchronization primitive)                              */
/* ------------------------------------------------------------------ */

typedef struct {
    char name[256];
    bool signaled;
    unsigned wake_count;          /* number of times this channel was woken */
} lmux_wait_point;

/* Wait-for flags for the public API */
#define LMUX_WAIT_FOR_WAKE        (1u << 0)  /* -U: wake all waiters */

/* Unregister a control client slot from all wait points.
 * Called when a control client disconnects. */
void lmux_wait_points_unregister_slot(lmux_app *app, int slot);

/* Command-error hook (fires on dispatch failure) */
/* ------------------------------------------------------------------ */
/* Server-internal helpers (public for embedders)                      */
/* ------------------------------------------------------------------ */

#ifdef LMUX_INTERNAL
/* Accept and serve one client on a connected fd. */
void lmux_server_serve_client(lmux_app *app, int client_fd);
#endif
char *lmux_dispatch_json(lmux_app *app, const char *json_request);

/* True if `name` has a handler in the dispatch table. */
bool lmux_dispatch_has(const char *name);
/* Copy up to `cap` routed command names (sorted) into `out`; returns the
 * total number of names. */
size_t lmux_dispatch_names(const char **out, size_t cap);

/* ------------------------------------------------------------------ */
/* Session auto-save/restore                                            */
/* ------------------------------------------------------------------ */

void lmux_app_auto_save(lmux_app *app);
void lmux_app_auto_restore(lmux_app *app);
/* Same, but takes the model write lock first. Use from startup (main thread)
 * where no lock is held yet; do NOT use from inside dispatch_command, which
 * already holds rw_lock. */
void lmux_app_auto_restore_locked(lmux_app *app);
/* ------------------------------------------------------------------ */
/* Focus history                                                      */
/* ------------------------------------------------------------------ */

typedef struct lmux_focus_entry {
    char   pane_id[64];
    char   workspace_id[64];
    time_t timestamp;
    int64_t duration_ms;
} lmux_focus_entry;

typedef struct lmux_focus_history {
    lmux_focus_entry entries[100];
    int count;
    int head;  /* ring buffer write cursor */
} lmux_focus_history;

void lmux_focus_history_init(struct lmux_focus_history *h);
void lmux_focus_history_push(struct lmux_focus_history *h,
                             const char *pane_id,
                             const char *workspace_id);
int  lmux_focus_history_recent(struct lmux_focus_history *h,
                                int n,
                                struct lmux_focus_entry *out);
void lmux_focus_history_clear(struct lmux_focus_history *h);

/* ------------------------------------------------------------------ */
/* HTTP Server for SSE log streaming                                  */
/* ------------------------------------------------------------------ */

/* Optional loopback HTTP log server (/api/logs, /api/logs/stream). Off
 * unless the daemon is started with --http-port N or LMUX_HTTP_PORT=N.
 * Every request needs the per-start token and a loopback Host header. */
int lmux_http_server_start(lmux_app *app, int port);
void lmux_http_server_stop(void);
int lmux_http_server_port(void);          /* 0 when not running */
const char *lmux_http_server_token(void); /* NULL when not running */

/* Accessor for app config */
const char *lmux_app_get_log_file(const lmux_app *app);

/* ------------------------------------------------------------------ */
/* Control mode (tmux -C compatible subset, ISS-0029)                   */
/*                                                                     */
/* Framing + event fan-out only. Commands are dispatched through       */
/* lmux_dispatch_json(); this layer never interprets them. See        */
/* src/core/control.c for the wire protocol and backpressure notes.   */
/* ------------------------------------------------------------------ */

/* Register/deregister a control client. Returns a slot id (>=0) or -1. */
int  lmux_control_register(void);
void lmux_control_unregister(int slot);

/* Thread-local slot of the connection currently dispatching (-1 if none). */
int  lmux_control_current_slot(void);
void lmux_control_set_thread_slot(int slot);

/* Guard-block tracking: async lines arriving mid-block are deferred. */
void lmux_control_begin_block(int slot);
void lmux_control_end_block(int slot);

/* refresh-client -B subscriptions. Returns 0 on success, -1 on error. */
int lmux_control_subscribe(int slot, const char *name,
                           const char *what, const char *format);
int lmux_control_unsubscribe(int slot, const char *name);

/* Broadcast one pre-formatted `%`-line to interested control clients.
 * `cls` is one of "layout", "session", "pane", "output". Never blocks. */
void lmux_control_notify(const char *cls, const char *line);

/* Pop pending async lines for `slot` (caller frees each). */
size_t lmux_control_pop_pending(int slot, char **out, size_t cap);

/* Format a %begin/%end/%error guard line. */
void lmux_control_format_guard(char *out, size_t cap,
                               const char *kind, long epoch,
                               unsigned seq);

/* ------------------------------------------------------------------ */
/* Format string expander                                              */
/* ------------------------------------------------------------------ */

/* Expand a format string with variables, conditionals, and loops.
 *
 * Supported variables (10 core):
 *   #{pane_id}          - pane numeric ID
 *   #{pane_title}       - pane title (command for terminal, URL for browser)
 *   #{pane_width}       - pane width in columns
 *   #{pane_height}      - pane height in rows
 *   #{session_id}       - workspace/session numeric ID
 *   #{session_name}     - workspace/session title
 *   #{surface_id}       - surface/tab numeric ID
 *   #{surface_title}    - surface/tab title
 *   #{window_id}        - alias for surface_id
 *   #{window_name}      - alias for surface_title
 *   #{pane_focused}     - "1" if pane is focused, "0" otherwise (for conditionals)
 *   #{window_active}    - "1" if surface is focused, "0" otherwise (for window list)
 *
 * Conditionals: #{?condition:true:false}
 *   condition can be any variable; "1", "true", "yes", non-zero numbers are truthy
 *
 * Window list loop: #{W:format}
 *   Iterates over all surfaces in the workspace, expanding format for each.
 *   Inside the loop, window_active is set for the currently focused surface.
 *
 * @param app       The lmux application
 * @param pane      The pane context (provides workspace/surface/pane data)
 * @param fmt       The format string to expand
 * @param out       Output buffer
 * @param cap       Capacity of output buffer
 * @return true on success, false on error (buffer too small, etc.)
 */
bool lmux_format_expand(lmux_app *app, lmux_pane *pane,
                        const char *fmt, char *out, size_t cap);


#ifdef __cplusplus
}
#endif

#endif /* LMUX_H */
