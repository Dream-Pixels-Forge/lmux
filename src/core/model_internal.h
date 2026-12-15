/*
 * model_internal.h: types, macros and prototypes shared by the daemon core
 * (model.c and the files split out of it). Not a public API: embedders use
 * lmux.h.
 */
#ifndef LMUX_MODEL_INTERNAL_H
#define LMUX_MODEL_INTERNAL_H
/*
 * model.c - Workspace / surface / pane model + sidebar metadata.
 *
 * Pure C, no GLib, no GTK. Each lmux_app owns a vector of workspaces.
 * Each workspace owns a vector of surfaces. Each surface owns a
 * vector of panes. A pane is either "terminal" (with a pty-backed
 * command) or "browser" (with a URL). Split geometry is computed
 * from the parent/sibling links at render time by the host.
 *
 * Sidebar metadata (git branch, listening ports, latest notification,
 * PR label, unread/waiting flags) is refreshed on demand by
 * lmux_workspace_refresh. The refresh is intentionally simple: it
 * shells out to `git -C <cwd> rev-parse --abbrev-ref HEAD` and parses
 * /proc/net/tcp to detect listening ports for processes whose cwd
 * is a descendant of <cwd>. PR detection is by reading
 * .git/config for `gh-merge-base` and querying `gh pr view`.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "lmux.h"
#include "lmux_json.h"

/* Historical names for the shared JSON helpers (src/core/json.c). */
/* Request arguments (and the other objects the core reads with these
 * macros) are matched on their outermost keys only. */
#define json_find_key(json, key) lmux_json_find_toplevel_key((json), (key), NULL)
#define json_find_toplevel_key lmux_json_find_toplevel_key
#define json_extract_string    lmux_json_extract_top_string
#define json_extract_int       lmux_json_extract_top_int
#define json_extract_bool      lmux_json_extract_top_bool
#define json_escape_str        lmux_json_escape
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>
#include <stdlib.h>
#include <signal.h>
#include <pty.h>
#include <utmp.h>
#include <pthread.h>

#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <termios.h>
#include <time.h>

/* Suppress format-truncation and stringop-truncation warnings.
 * Buffer sizes are appropriate; GCC can't prove it at compile time. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
#pragma GCC diagnostic ignored "-Wstringop-truncation"

/* ----- Vector helper ----- */

#define VEC_GROW 8
typedef struct {
    void **items;
    size_t len;
    size_t cap;
} vec_t;

/* ----- Wait points (synchronization primitive) ----- */

#define LMUX_WAIT_MAX_WAITERS 32

typedef struct {
    char name[256];
    bool signaled;
    unsigned wake_count;
    /* Waiting control client slots */
    int waiters[LMUX_WAIT_MAX_WAITERS];
    int nwaiters;
    pthread_mutex_t lock;
    pthread_cond_t cond;
} lmux_wait_point_ext;

/* ----- File Explorer (static, internal to model.c) ----- */

typedef struct {
    char    name[256];          /* file/dir base name */
    char    path[1024];         /* full path */
    bool    is_dir;             /* true if directory */
    int64_t size;               /* file size in bytes */
    time_t  mtime;              /* modification time */
} lmux_file_entry;

typedef struct {
    bool     active;            /* true if explorer is open */
    char     current_path[1024];/* current directory path */
    lmux_file_entry entries[1024];
    int      entry_count;
    int      selected_index;
    char     filter[256];       /* case-insensitive substring filter */
    int      sort_mode;         /* 0=name, 1=size, 2=time */
} lmux_file_explorer;

/* File explorer sort modes */
#define FILE_SORT_NAME  0
#define FILE_SORT_SIZE  1
#define FILE_SORT_TIME  2

#define MAX_FILE_ENTRIES 1024

/* ----- Pane ----- */

/* One attached view of a pane (see lmux_pane.views). */
#define LMUX_PANE_MAX_VIEWS 8
typedef struct {
    int            fd;        /* the view pty's slave (the client has the master) */
    char          *pend;      /* output this view has not accepted yet */
    size_t         pend_len;
    unsigned short cols, rows; /* the size this view last had */
} lmux_pane_view;

struct lmux_pane {
    lmux_id       id;
    lmux_workspace *owner;
    lmux_surface  *surface;
    char          kind[16];
    char          command[512];
    char          url[1024];
    bool          focused;
    int           pty_fd;       /* pty master fd, -1 if not spawned */
    pid_t         child_pid;    /* child process pid, 0 if not spawned */
    /* PTY size (set by lmux_pane_pty_set_size, for format expander) */
    int           pty_cols;
    int           pty_rows;
    /* Copy mode (Vi-style text selection) */
    bool          copy_mode_active;
    int           copy_cursor_row;
    int           copy_cursor_col;
    int           copy_sel_start_row;
    int           copy_sel_start_col;
    bool          copy_selecting;
    char         *copy_search_pattern;   /* active search pattern */
    bool          copy_search_backward;  /* search direction */
    bool          copy_rectangle;        /* rectangle selection mode */
    /* Bounded scrollback of raw pty output. read-screen renders the tail of
     * this instead of draining the pty, so repeated captures are repeatable
     * and bytes after a NUL are not lost. */
    char         *sb;
    size_t        sb_len;
    size_t        sb_cap;
    /* OSC 133 shell-integration command telemetry (ISS-0037). Markers
     * are parsed from the pty stream (read-screen drain); A = prompt
     * start, B = prompt end / command start, C = command end, D<code>
     * = exit code. Duration/duration_ms use the monotonic clock;
     * last_command_started is epoch ms (wall clock). */
    bool          cmd_running;
    int           last_cmd_exit;
    int           pending_cmd_exit;   /* exit the next C finalizes with; D bakes it into last_cmd_exit */
    long          last_cmd_duration_ms;
    long          last_cmd_started_ms;
    long          cmd_started_mono_ms;
    lmux_osc_parser *osc;
    /* Monitor hooks (activity/bell/silence) */
    int           monitor_activity_interval;   /* ms, 0 = disabled */
    int           monitor_silence_interval;    /* ms, 0 = disabled */
    char          monitor_activity_action[16]; /* "any", "current", "other", "none" */
    char          monitor_bell_action[16];     /* "any", "current", "other", "none" */
    char          monitor_silence_action[16];  /* "any", "current", "other", "none" */
    long          last_activity_ms;            /* for activity monitoring */
    long          last_silence_ms;             /* for silence monitoring */
    long          last_activity_notify_ms;     /* when we last fired activity hook */
    long          last_silence_notify_ms;      /* when we last fired silence hook */
    /* Remain-on-exit: keep scrollback and allow respawn after child exits */
    /* Agent state (agent.report / heuristics). agent_state is an
     * lmux_agent_state; NONE until an agent reports. */
    int           agent_state;
    char          agent_name[32];       /* e.g. "claude-code"               */
    char          agent_reason[256];    /* e.g. the permission prompt text  */
    char          agent_session[96];    /* the agent's own session id       */
    long          agent_since_ms;       /* wall clock of the last change    */
    /* Fallback for agents without hooks (agent_state.c). The pty reader
     * only records; the tick turns these into notifications and states. */
    int           agent_source;         /* LMUX_AGENT_SRC_*                  */
    char          agent_fg[32];         /* agent seen in the foreground     */
    long          agent_out_ms;         /* mono: last output not echoing input */
    long          agent_in_ms;          /* mono: last input sent to the pane */
    long          agent_attn_ms;        /* mono: last OSC notification      */
    long          agent_probe_ms;       /* mono: last foreground probe      */
    char          osc_pending[512];     /* OSC 9/99/777 text not yet handled */
    bool          osc_pending_set;
    bool          osc_pending_waiting;

    bool          remain_on_exit;
    bool          pane_died;                   /* true when child has exited but pane kept */
    int           last_exit_code;              /* exit code of last child process */
    /* Split direction that created this pane. Must stay AFTER every field
     * mirrored in format.c's private struct lmux_pane copy, or format
     * expansion reads the wrong offsets. */
    lmux_split_dir split_dir;
    /* ---- Fields below are NOT mirrored in format.c; keep them last. ---- */
    /* Pane this one was split from (0 for a surface's first pane). Lets a
     * client rebuild the split tree from pane.list. */
    lmux_id       split_from;
    /* Attached views (GUIs, remote GUIs, the web client). The daemon owns
     * the real pty (pty_fd) and relays it through raw-mode "view" ptys:
     * each client holds a view's master (passed with SCM_RIGHTS by
     * pane.attach, or relayed by the daemon in stream mode), the daemon
     * holds its slave here. Output read from pty_fd goes to the scrollback
     * AND to every view; bytes typed in any view are written to pty_fd; the
     * size a view last changed to is applied to pty_fd. One reader of
     * pty_fd (the daemon) means read-screen and every view see the same
     * stream. Up to LMUX_PANE_MAX_VIEWS at once; when full, a new attach
     * replaces the oldest. */
    lmux_pane_view views[LMUX_PANE_MAX_VIEWS];
    int           nviews;
    bool          pty_eof;        /* pty_fd hung up (child gone) */
    bool          exit_announced; /* pane.exited event already pushed */
};

/* Window size policy enum (matches tmux aggressive-resize / window-size) */
typedef enum {
    LMUX_WINDOW_SIZE_MANUAL   = 0, /* no auto-resize (default) */
    LMUX_WINDOW_SIZE_LARGEST  = 1, /* resize to largest pane */
    LMUX_WINDOW_SIZE_SMALLEST = 2, /* resize to smallest pane */
    LMUX_WINDOW_SIZE_LATEST   = 3, /* resize to most recently active pane */
} lmux_window_size_policy;

/* ----- Surface (horizontal tab) ----- */

struct lmux_surface {
    lmux_id        id;
    lmux_workspace *owner;
    char           title[128];
    bool           focused;
    vec_t          panes;
    int            ref_count;  /* reference count for linked surfaces */
    /* Synchronize panes: when true, send-keys fans input to ALL panes */
    bool           synchronize_panes;
    /* Window size policy: how panes should be resized on split/close/resize */
    lmux_window_size_policy window_size_policy;
    /* Canvas layout state */
    bool           canvas_mode;
    int            canvas_pane_x[64];
    int            canvas_pane_y[64];
    int            canvas_pane_w[64];
    int            canvas_pane_h[64];
    int            canvas_pane_z[64];
    int            canvas_pane_count;
};


/* ----- Workspace ----- */

struct lmux_workspace {
    lmux_app      *app;
    lmux_id        id;
    char           title[256];
    char           cwd[1024];
    char           git_branch[128];
    char           pr_label[64];
    char           ports[256];
    char           last_notify[512];
    bool           unread;
    bool           waiting;
    bool           focused;
    char           ssh_host[256];     /* SSH target: user@host[:port] or just host */
    int            ssh_port;          /* SSH port, 0 = default 22 */
    bool           ssh_forward_agent; /* -A flag */
    vec_t          surfaces;
    vec_t          env_vars;      /* array of char* in "KEY=VALUE" format */
    vec_t          auth_tokens;   /* future use */
    lmux_id        group_id;      /* session group ID, 0 = ungrouped */
    /* cwd tracking (task.c): a task's cwd is its worktree and stays put;
     * any other workspace follows its focused pane's working directory. */
    bool           cwd_fixed;
    long           cwd_probe_ms;  /* mono: last look at the focused pane  */
    /* A task (task.c): a workspace bound to a git worktree and branch. The
     * name is the stable identity (workspace ids change on restore). */
    struct {
        bool       on;
        char       name[64];
        char       repo[1024];    /* main checkout the worktree belongs to */
        char       root[1024];    /* the worktree                          */
        char       branch[128];   /* branch created for the task           */
        char       base[128];     /* what it branched from                 */
        char       agent[32];
        unsigned   created;       /* unix seconds                          */
    } task;
};

/* Session group structure */
typedef struct {
    lmux_id id;
    char    name[256];
    lmux_id synchronize_from;  /* workspace ID that is the sync source */
    vec_t   workspace_ids;     /* vector of lmux_id */
    int     ref_count;         /* reference count for linked surfaces */
} lmux_session_group;

struct lmux_app {
    char        socket_path[256];
    int         listen_fd;        /* unix socket */
    int         exit_code;
    volatile sig_atomic_t running; /* signal-safe shutdown flag */
    lmux_log_level log_level;
    char        config_path[512];  /* path to loaded config */
    char        auto_save_path[512];
    int         auto_save_interval;  /* seconds, 0=disabled */
    time_t      auto_save_last;     /* timestamp of last auto-save */
    time_t      start_time;         /* when the app was created */
    bool        restore_on_start;
    vec_t       workspaces;
    vec_t       notifications;     /* of lmux_notification* */
    uint64_t    notify_seq;
    vec_t       event_queue;      /* of char* (JSON event strings) */
    pthread_rwlock_t rw_lock;     /* read-write lock: reads don't block reads */
    pthread_mutex_t event_lock;
    uint64_t    event_seq;            /* auto-incrementing */
    char        boot_id[64];          /* generated once per boot */
    vec_t       event_replay;         /* of char* (last 1024 events) */
    FILE       *event_log_fp;         /* ~/.local/share/lmux/events.jsonl */
    long        event_log_bytes;      /* current size of event log (avoids ftell) */
    char        event_log_path[512];
    lmux_pane     *last_focused;          /* for last-pane */
    lmux_workspace *ws_current;           /* currently focused workspace */
    lmux_workspace *ws_last;              /* previously focused workspace for last-window */
    vec_t       agents;               /* of lmux_agent* */
    vec_t       wait_points;          /* of lmux_wait_point* */
    lmux_id     next_agent_id;        /* auto-increment agent id */
    lmux_id     next_surface_id;      /* auto-increment surface id */
    lmux_id     next_pane_id;         /* auto-increment pane id */
    lmux_id     next_workspace_id;    /* auto-increment workspace id */
    lmux_config *config;              /* configuration object */
    /* Metrics */
    uint64_t    metrics_requests;     /* total requests served */
    uint64_t    metrics_errors;       /* total error responses */
    uint64_t    metrics_connections;  /* total connections accepted */
    /* Notification rings */
    vec_t       notification_rings;   /* of lmux_notification_ring* */
    /* Notification hooks */
    vec_t       notification_hooks;   /* of lmux_notification_hook* */
    /* Window management */
    vec_t       windows;              /* of lmux_window* */
    lmux_id     next_window_id;       /* auto-increment window id */
    /* SSH sessions */
    vec_t       ssh_sessions;         /* of lmux_ssh_session* */
    lmux_id     next_ssh_session_id;  /* auto-increment session id */
    /* Focus history, fed on every focus change; backs `focus.history` */
    lmux_focus_history focus_history;
    lmux_id            last_focus_recorded; /* dedupe consecutive same-pane focus */
    /* Agent lifecycle hook scripts: hooks.add/list/remove */
    vec_t       hooks;                /* of lmux_hook_script* */
    lmux_id     next_hook_id;
    /* Memoised naming.suggest results, keyed by directory */
    vec_t       naming_cache;         /* of naming_cache_entry* */
    /* Feed panels */
    vec_t       feed_panels;          /* of lmux_feed_panel* */
    vec_t       feed_entries;         /* of lmux_feed_entry* */
    lmux_id     next_feed_panel_id;   /* auto-increment panel id */
    /* File explorer (static, internal) */
    lmux_file_explorer file_explorer;
    /* Search state */
    bool        search_active;        /* true if search mode is active */
    char        search_query[256];    /* current search query */
    int         search_match_count;   /* total matches found */
    int         search_current_match; /* current match index (0-based) */
    bool        search_case_sensitive; /* case sensitive search */
    bool        search_whole_words;   /* whole words only */
    bool        search_regex;         /* use regex */
    char        search_scope[16];     /* "current" or "all" */
    lmux_pane  *search_pane;          /* pane being searched (for current scope) */
    /* Clipboard history */
    char        clipboard[100][2048]; /* clipboard text entries */
    int         clipboard_count;      /* number of entries */
    int         clipboard_head;       /* circular buffer head */
    /* Paste buffers (named buffers with persistence) */
    vec_t       buffers;              /* of lmux_buffer* */
    size_t      buffer_limit;         /* max buffers, 0 = unlimited */
    uint32_t    next_buffer_num;      /* for auto-naming bufferNNNN */
    /* Workspace templates */
    char        templates[32][64];    /* template names */
    int         template_count;       /* number of templates */
    /* Performance profiling */
    bool        profile_active;       /* true if profiling is active */
    char        profile_label[128];   /* current profiling label */
    struct timespec profile_start;    /* profiling start time */
    struct { char label[128]; long elapsed_ms; } profile_results[32]; /* last 32 results */
    int         profile_result_count; /* number of stored results */
    /* Session groups */
    vec_t       session_groups;         /* of lmux_session_group* */
    lmux_id     next_session_group_id;  /* auto-increment session group id */
};

/* Scrollback limits (moved here for buffer code) */
#define LMUX_SCROLLBACK_MAX ((size_t)64 * 1024)
#define LMUX_CAPTURE_MAX    ((size_t)8 * 1024)
#define LMUX_PTY_DRAIN_MAX  ((size_t)256 * 1024)

/* Scrollback limits. The buffer is bounded so a long-running pane cannot grow
 * without limit; read-screen returns at most LMUX_CAPTURE_MAX of its tail. */
#define LMUX_SCROLLBACK_MAX ((size_t)64 * 1024)
#define LMUX_CAPTURE_MAX    ((size_t)8 * 1024)
#define LMUX_PTY_DRAIN_MAX  ((size_t)256 * 1024)

/* ---- Attached view (GUI) relay --------------------------------------- */

#define LMUX_VIEW_PEND_MAX ((size_t)1024 * 1024)

/* Agent lifecycle events a hook script can bind to (ARCHITECTURE.md). */
typedef enum {
    LMUX_HOOK_SESSION_START = 0,
    LMUX_HOOK_PROMPT_SUBMIT,
    LMUX_HOOK_STOP,
    LMUX_HOOK_ERROR,
    LMUX_HOOK__COUNT
} lmux_hook_event;

#define LMUX_HOOKS_MAX 256

typedef struct {
    lmux_id        id;
    lmux_hook_event event;
    char           command[512];   /* shell command to run on the event */
} lmux_hook_script;

#define LMUX_HOOK_EXT_MAX 256

/* Extended hook entry - internal, matches public lmux_hook layout */
typedef struct {
    lmux_id           id;
    char              name[64];
    lmux_hook_scope   scope;
    lmux_id           target_id;  /* workspace/surface/pane id, 0 = global */
    char              command[512];
    bool              enabled;
} lmux_hook_ext;

/* --- naming suggestion cache ------------------------------------------
 * naming.suggest shells out to `git` for repositories. A UI that re-suggests
 * on every keystroke would fork repeatedly for an unchanged directory, so
 * results are memoised per path. Bounded, and freed on shutdown.
 *
 * This is a pure optimisation: a miss recomputes, and an evicted entry is
 * simply recomputed later. It must never change the result. */

#define LMUX_NAMING_CACHE_MAX 16

/* A stat-based fingerprint of the inputs naming.suggest depends on: the
 * presence/mtime of package.json and, inside a work tree, of `.git/HEAD`
 * (which changes on branch switch). Recomputed on every lookup; a mismatch is
 * treated as a miss, so the cache can never serve a stale result. */
typedef struct {
    bool in_repo;
    bool head_known;
    bool pkg_present;
    struct timespec head_mtime;
    struct timespec pkg_mtime;
} naming_fingerprint;

typedef struct {
    char cwd[512];
    time_t when;
    char text[1024];      /* comma-joined suggestion list */
    naming_fingerprint fp;/* state observed when `text` was computed */
} naming_cache_entry;

/* Sleep until a pane pty or attached view has data, or timeout_ms passes.
 * Replaces a fixed 16ms sleep so relayed keystrokes and output are not
 * delayed by a whole tick. */
#define LMUX_WAIT_MAX_FDS 1024

/* ------------------------------------------------------------------ */
/* Event queue                                                         */
#define LMUX_EVENT_REPLAY_MAX 1024

/* Dispatch a JSON command string and return a JSON response string (caller must free). */
/* --- naming suggestions -----------------------------------------------
 * Mirrors gui/auto_naming.py::suggest_names(), which is the reference
 * implementation. The order below is deliberate and matches it exactly:
 * git repo name, repo:branch, package.json name, directory basename,
 * basename (project type). A parity test runs both over shared fixtures so
 * the two cannot drift apart silently. */

#define LMUX_NAMING_MAX_SUGGESTIONS 8

#define PANE_NOT_FOUND_JSON \
    "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"pane not found\"}}"
#define RESULT_APPENDF(...) result_appendf(&result, &result_cap, &written, __VA_ARGS__)
#define RESULT_SETF(...)    (written = 0, result_appendf(&result, &result_cap, &written, __VA_ARGS__))

/* ------------------------------------------------------------------ */
/* Command handlers                                                    */
/* ------------------------------------------------------------------ */

/* Each command is a function looked up in cmd_table (sorted, bsearch). The
 * handler bodies are the blocks of the old strcmp chain, unchanged: CMD_BEGIN
 * binds the names they use (app, cmd, args_json and the reply buffer), and
 * `goto done` still means "reply is ready". A handler that falls off its end
 * answers unknown_command, as falling through the chain did. */
typedef struct {
    lmux_app   *app;
    const char *cmd;
    const char *args_json;
    char       *result;
    size_t      result_cap;
    int         written;
} lmux_cmd_ctx;

enum { CMD_FALLTHROUGH = 0, CMD_DONE = 1, CMD_OOM = 2 };

#define CMD_BEGIN \
    lmux_app *app = c->app; const char *cmd = c->cmd; const char *args_json = c->args_json; \
    char *result = c->result; size_t result_cap = c->result_cap; int written = c->written; \
    (void)app; (void)cmd; (void)args_json;
#define CMD_SAVE (c->result = result, c->result_cap = result_cap, c->written = written)

/* The handler has already freed `result`: reply with an oom error and skip
 * the dispatcher's epilogue, as the chain's `return strdup(...)` did. */
#define CMD_RETURN_OOM do { \
    c->result = strdup("{\"ok\":false,\"error\":{\"code\":\"oom\",\"message\":\"out of memory\"}}"); \
    return CMD_OOM; \
} while (0)

/* Grow the reply buffer when nearing capacity. Out of memory replaces the
 * reply with an oom error and skips the dispatcher's epilogue, as before. */
#define RESULT_GROW do { \
    if ((size_t)written + 1024 >= result_cap) { \
        result_cap = (size_t)written * 2 + 4096; \
        char *_tmp = realloc(result, result_cap); \
        if (!_tmp) { free(result); CMD_RETURN_OOM; } \
        result = _tmp; \
    } \
} while(0)

/* Escape `in` for a JSON string. Uses lmux_json_esc's rotating
 * thread-local buffers, so several JESC() calls can appear in one
 * snprintf. */
#define JESC(in) lmux_json_esc(in)

typedef struct { const char *name; int (*fn)(lmux_cmd_ctx *); } lmux_cmd_route;

/* ------------------------------------------------------------------
 * Snapshot reader (#11)
 *
 * Bounded, string-aware recursive descent over the schema
 * lmux_snapshot_save() emits:
 *
 *   {"version":1,"workspaces":[
 *     {"id":1,"title":"..","cwd":"..","git_branch":"..","surfaces":[
 *       {"id":1,"title":"..","panes":[
 *         {"id":1,"kind":"terminal","command":".."}]}]}]}
 *
 * The previous implementation hunted for '{' with strstr and counted braces,
 * so a '}' inside any string value terminated the enclosing object early. A
 * workspace titled "evil}" made surface objects appear in the workspace list
 * while the load still reported success. Unknown keys are skipped, not
 * modelled. No fixed scratch buffer holds a slice of the document: every
 * string is decoded straight into a model-sized field.
 * ------------------------------------------------------------------ */

typedef struct { const char *p; const char *end; } snap_rd;

/* ------------------------------------------------------------------ */
/* Agent hibernation                                                   */
/* ------------------------------------------------------------------ */

#define HIBERNATE_AFTER_SECONDS 300  /* 5 minutes idle */

/* ---- Shared globals ---------------------------------------------- */
extern const char *const HOOK_EVENT_NAMES[LMUX_HOOK__COUNT];
extern char g_log_file_path[512];

/* ---- Functions shared between core files -------------------------- */
bool is_safe_path(const char *path, const char *base_dir);
void browser_screenshot_root(char *buf, size_t cap);
bool vec_push(vec_t *v, void *item);
void vec_remove(vec_t *v, size_t idx);
lmux_wait_point_ext *wait_point_new(const char *name);
void wait_point_free(lmux_wait_point_ext *wp);
bool wait_point_register_waiter(lmux_wait_point_ext *wp, int slot);
void wait_point_unregister_waiter(lmux_wait_point_ext *wp, int slot);
int wait_point_wake_all(lmux_wait_point_ext *wp);
int wait_point_wait(lmux_wait_point_ext *wp, int timeout_ms);
void lmux_clipboard_set(const char *text, size_t len);
size_t lmux_clipboard_get(char *out, size_t cap);
int file_explorer_scan_dir(lmux_file_explorer *fe, const char *path);
void file_explorer_apply_sort(lmux_file_explorer *fe);
int file_explorer_entry_count(const lmux_file_explorer *fe);
int pane_spawn_pty(lmux_pane *p);
void pane_kill_pty(lmux_pane *p);
bool path_inside_root(const char *abs, const char *root);
void lmux_data_root(char *buf, size_t cap);
void lmux_data_path(char *buf, size_t cap, const char *file);
void lmux_wait_points_unregister_slot(lmux_app *app, int slot);
lmux_buffer *buffer_find(lmux_app *app, const char *name);
int lmux_buffer_set(lmux_app *app, const char *name, const char *data, size_t size);
size_t lmux_buffer_get(lmux_app *app, const char *name, char *out, size_t cap);
bool lmux_buffer_delete(lmux_app *app, const char *name);
size_t lmux_buffer_list(lmux_app *app, char **out_names, size_t max_names);
size_t lmux_buffer_count(lmux_app *app);
void lmux_buffer_set_limit(lmux_app *app, size_t limit);
size_t lmux_buffer_get_limit(lmux_app *app);
bool lmux_buffer_save(lmux_app *app, const char *name, const char *path);
bool lmux_buffer_load(lmux_app *app, const char *name, const char *path);
int lmux_buffer_capture_pane(lmux_app *app, lmux_pane *pane, const char *buffer_name,
                             long start_line, long end_line);
bool lmux_buffer_exists(lmux_app *app, const char *name);
size_t lmux_buffer_get_size(lmux_app *app, const char *name);
lmux_pane *pane_new(lmux_workspace *ws, lmux_surface *s,
                           const char *kind);
void pane_scrollback_append(lmux_pane *p, const char *data, size_t n);
long now_mono_ms(void);
long now_wall_ms(void);
void pane_osc133_feed(lmux_pane *p, const char *data, size_t n);
void pane_scrollback_free(lmux_pane *p);
void pane_pump_output(lmux_pane *p, size_t max);
void pane_view_pump_input(lmux_pane *p);
bool lmux_pane_views_backlogged(const lmux_pane *p);
int hook_event_from_name(const char *name);
lmux_hook_script *hook_add(lmux_app *app, int ev, const char *command);
bool hook_remove(lmux_app *app, int ev);
void hooks_free_all(lmux_app *app);
void hook_dispatch_simple(lmux_app *app, const char *name, lmux_id target_id);
int lmux_hook_add(lmux_app *app, const char *name, const char *command);
int lmux_hook_add_scoped(lmux_app *app, const char *name, lmux_hook_scope scope,
                          lmux_id target_id, const char *command);
bool lmux_hook_remove(lmux_app *app, const char *name);
bool lmux_hook_remove_by_id(lmux_app *app, lmux_id hook_id);
bool lmux_hook_set_enabled(lmux_app *app, const char *name, bool enabled);
size_t lmux_hook_count(lmux_app *app);
const lmux_hook *lmux_hook_at(lmux_app *app, size_t index);
const lmux_hook *lmux_hook_find(lmux_app *app, const char *name);
bool lmux_pane_set_monitor_activity_interval(lmux_pane *pane, int interval_ms);
bool lmux_pane_set_monitor_silence_interval(lmux_pane *pane, int interval_ms);
int lmux_pane_get_monitor_activity_interval(const lmux_pane *pane);
int lmux_pane_get_monitor_silence_interval(const lmux_pane *pane);
bool lmux_pane_set_monitor_activity_action(lmux_pane *pane, const char *action);
bool lmux_pane_set_monitor_bell_action(lmux_pane *pane, const char *action);
bool lmux_pane_set_monitor_silence_action(lmux_pane *pane, const char *action);
const char *lmux_pane_get_monitor_activity_action(const lmux_pane *pane);
const char *lmux_pane_get_monitor_bell_action(const lmux_pane *pane);
const char *lmux_pane_get_monitor_silence_action(const lmux_pane *pane);
bool lmux_pane_set_remain_on_exit(lmux_pane *pane, bool enabled);
bool lmux_pane_get_remain_on_exit(const lmux_pane *pane);
bool lmux_pane_respawn(lmux_pane *pane);
char *lmux_pane_capture(lmux_pane *pane, long start_line, long end_line);
void app_focus_changed(lmux_app *app, lmux_pane *p);
lmux_surface *surface_new(lmux_workspace *ws);
void app_apply_session_config(lmux_app *a);
lmux_app *lmux_app_new(const char *socket_path);
void naming_cache_store(lmux_app *app, const char *cwd,
                               const char *text, const naming_fingerprint *fp);
const char *naming_cache_get(lmux_app *app, const char *cwd,
                                    const naming_fingerprint *fp);
void naming_cache_free_all(lmux_app *app);
void lmux_app_free(lmux_app *a);
size_t log_json_escape(const char *in, char *out, size_t cap);
int log_line_level(const char *line);
void lmux_log_set_level(lmux_log_level level);
void lmux_log_set_file(const char *path);
void lmux_log_set_json(bool enabled);
void lmux_log_set_rotation(int max_size_mb, int max_files);
void lmux_log(lmux_log_level level, const char *fmt, ...);
void lmux_log_request(const char *request_id, const char *cmd, bool ok, const char *detail);
void lmux_app_quit(lmux_app *a, int code);
void check_pane_child_exit(lmux_app *a, lmux_pane *p);
void reap_stray_children(lmux_app *a);
void check_pane_monitoring(lmux_app *a, lmux_pane *p);
void pane_drain_pty(lmux_pane *p);
void lmux_app_tick(lmux_app *a);
bool lmux_app_is_running(const lmux_app *app);
void lmux_app_start(lmux_app *a);
int lmux_app_run(lmux_app *a);
void lmux_app_wait(lmux_app *a, int timeout_ms);
lmux_workspace *workspace_create_ex(lmux_app *a, const char *title,
                                            bool spawn_pty);
lmux_workspace *lmux_workspace_create(lmux_app *a, const char *title);
bool ws_owns_pane(const lmux_workspace *ws, const lmux_pane *p);
void lmux_workspace_close(lmux_app *a, lmux_workspace *ws);
lmux_workspace *lmux_workspace_ssh_create(lmux_app *app, const char *ssh_target, int port);
size_t lmux_workspace_count(lmux_app *a);
lmux_workspace *lmux_workspace_focused(lmux_app *a);
lmux_workspace *lmux_workspace_by_index(lmux_app *a, size_t i);
lmux_workspace *lmux_workspace_by_id(lmux_app *a, lmux_id id);
bool lmux_workspace_get_info(lmux_workspace *ws, lmux_workspace_info *out);
lmux_id lmux_workspace_get_id(lmux_workspace *ws);
void lmux_workspace_set_title(lmux_workspace *ws, const char *title);
void lmux_workspace_set_cwd(lmux_workspace *ws, const char *cwd);
lmux_surface *lmux_surface_create_ex(lmux_workspace *ws, const char *title,
                                             bool spawn_pty);
lmux_surface *lmux_surface_create(lmux_workspace *ws, const char *title);
void lmux_surface_close(lmux_workspace *ws, lmux_surface *s);
size_t lmux_surface_count(lmux_workspace *ws);
lmux_surface *lmux_surface_focused(lmux_workspace *ws);
bool lmux_surface_get_info(lmux_surface *s, lmux_surface_info *out);
lmux_id lmux_surface_get_id(lmux_surface *s);
lmux_surface *lmux_surface_find_by_id(lmux_workspace *ws, lmux_id id);
void lmux_surface_set_title(lmux_surface *s, const char *title);
lmux_pane *pane_split_ex(lmux_workspace *ws, lmux_surface *s,
                                lmux_pane *target, lmux_split_dir dir,
                                const char *command, bool spawn_pty);
lmux_pane *lmux_pane_split(lmux_workspace *ws, lmux_surface *s,
                           lmux_split_dir dir, const char *command,
                           bool spawn_pty);
void lmux_pane_close(lmux_workspace *ws, lmux_pane *p);
size_t lmux_pane_count(lmux_workspace *ws);
lmux_pane *lmux_pane_focused(lmux_workspace *ws);
void lmux_pane_focus(lmux_workspace *ws, lmux_pane *p);
void lmux_pane_focus_dir(lmux_workspace *ws, int dx, int dy);
bool lmux_pane_get_info(lmux_pane *p, lmux_pane_info *out);
lmux_id lmux_pane_get_id(lmux_pane *p);
bool lmux_pane_pty_set_size(lmux_pane *p, int cols, int rows);
void lmux_pane_send_keys(lmux_pane *p, const char *keys);
void lmux_browser_open_url(lmux_pane *p, const char *url);
char *lmux_browser_eval_js(lmux_pane *p, const char *script);
char *lmux_browser_snapshot(lmux_pane *p);
void lmux_notify(lmux_app *app, const char *text, bool waiting);
void lmux_workspace_notify(lmux_workspace *ws, const char *text, bool waiting);
size_t lmux_notification_count(lmux_app *app);
const lmux_notification *lmux_notification_at(lmux_app *app, size_t index);
void lmux_notification_mark_read(lmux_app *app, uint64_t seq);
void workspace_mark_all_read(lmux_app *app, lmux_workspace *ws);
bool lmux_notification_ring_add(lmux_app *app, lmux_id pane_id, const char *reason);
bool lmux_notification_ring_clear(lmux_app *app, lmux_id pane_id);
size_t lmux_notification_ring_count(lmux_app *app);
const lmux_notification_ring *lmux_notification_ring_at(lmux_app *app, size_t index);
int lmux_notification_hook_add(lmux_app *app, const char *event, const char *filter,
                                const char *transform, const char *redirect);
bool lmux_notification_hook_remove(lmux_app *app, const char *event);
size_t lmux_notification_hook_count(lmux_app *app);
const lmux_notification_hook *lmux_notification_hook_at(lmux_app *app, size_t index);
void lmux_desktop_notify(const char *title, const char *body);
lmux_window *lmux_window_create(lmux_app *app, const char *title);
void lmux_window_close(lmux_app *app, lmux_id window_id);
lmux_window *lmux_window_by_id(lmux_app *app, lmux_id id);
bool lmux_window_focus(lmux_app *app, lmux_id window_id);
bool lmux_window_move_workspace(lmux_app *app, lmux_id window_id, lmux_id workspace_id);
size_t lmux_window_count(lmux_app *app);
const lmux_window *lmux_window_at(lmux_app *app, size_t index);
lmux_ssh_session *lmux_ssh_session_create(lmux_app *app, const char *host,
                                            const char *user, const char *key_path);
bool lmux_ssh_session_attach(lmux_ssh_session *s, lmux_id pane_id);
bool lmux_ssh_session_detach(lmux_app *app, lmux_id session_id);
bool lmux_ssh_session_kill(lmux_app *app, lmux_id session_id);
size_t lmux_ssh_session_count(lmux_app *app);
const lmux_ssh_session *lmux_ssh_session_at(lmux_app *app, size_t index);
bool lmux_ssh_session_save(lmux_app *app, const char *path);
bool lmux_ssh_session_restore(lmux_app *app, const char *path);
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
void lmux_event_push(lmux_app *app, const char *name, const char *category, const char *body_fmt, ...);
void stream_event(lmux_app *app, const char *name, const char *category,
                         const char *body_fmt, ...);
size_t lmux_events_pending(lmux_app *app);
char *lmux_event_pop(lmux_app *app);
char *read_line(FILE *f, char *buf, size_t cap);
void lmux_workspace_refresh(lmux_workspace *ws);
const char *lmux_socket_path(const lmux_app *app);
void control_sanitize(char *out, size_t cap, const char *in);
void control_emit(const char *cls, const char *line);
void model_save_config(lmux_app *app);
void naming_run(const char *cwd, const char *const argv[],
                       char *out, size_t cap);
void naming_basename(const char *cwd, char *out, size_t cap);
void naming_add(char names[][256], size_t *n, const char *name);
void naming_package_json_name(const char *cwd, char *out, size_t cap);
const char *naming_project_type(const char *cwd);
bool naming_in_git_repo(const char *cwd);
naming_fingerprint naming_fingerprint_of(const char *cwd);
lmux_session_group *session_group_create(lmux_app *app, const char *name);
bool session_group_add_workspace(lmux_app *app, lmux_id group_id, lmux_id workspace_id);
void session_group_emit_control(lmux_app *app, lmux_id group_id, const char *action);
void window_link_emit_control(lmux_app *app, lmux_id surface_id, lmux_id target_ws_id, bool is_link);
lmux_pane *app_find_pane(lmux_app *app, lmux_id id);
lmux_pane *arg_pane(lmux_app *app, const char *args_json, bool *given);
int result_appendf(char **res, size_t *cap, int *written, const char *fmt, ...);
int cmd_workspace_create(lmux_cmd_ctx *c);
int cmd_session_group_list(lmux_cmd_ctx *c);
int cmd_workspace_list(lmux_cmd_ctx *c);
int cmd_workspace_close(lmux_cmd_ctx *c);
int cmd_workspace_select(lmux_cmd_ctx *c);
int cmd_workspace_current(lmux_cmd_ctx *c);
int cmd_workspace_rename(lmux_cmd_ctx *c);
int cmd_surface_create(lmux_cmd_ctx *c);
int cmd_surface_list(lmux_cmd_ctx *c);
int cmd_surface_link(lmux_cmd_ctx *c);
int cmd_surface_unlink(lmux_cmd_ctx *c);
int cmd_surface_close(lmux_cmd_ctx *c);
int cmd_surface_split(lmux_cmd_ctx *c);
int cmd_pane_close(lmux_cmd_ctx *c);
int cmd_pane_list(lmux_cmd_ctx *c);
int cmd_pane_focus(lmux_cmd_ctx *c);
int cmd_pane_resize(lmux_cmd_ctx *c);
int cmd_pane_focus_dir(lmux_cmd_ctx *c);
int cmd_pane_set_remain_on_exit(lmux_cmd_ctx *c);
int cmd_pane_get_remain_on_exit(lmux_cmd_ctx *c);
int cmd_workspace_refresh(lmux_cmd_ctx *c);
int cmd_read_screen(lmux_cmd_ctx *c);
int cmd_buffer_set(lmux_cmd_ctx *c);
int cmd_buffer_get(lmux_cmd_ctx *c);
int cmd_buffer_list(lmux_cmd_ctx *c);
int cmd_buffer_delete(lmux_cmd_ctx *c);
int cmd_buffer_save(lmux_cmd_ctx *c);
int cmd_buffer_load(lmux_cmd_ctx *c);
int cmd_buffer_capture_pane(lmux_cmd_ctx *c);
int cmd_buffer_limit(lmux_cmd_ctx *c);
int cmd_buffer_count(lmux_cmd_ctx *c);
int cmd_surface_send_text(lmux_cmd_ctx *c);
int cmd_notification_create(lmux_cmd_ctx *c);
int cmd_notification_list(lmux_cmd_ctx *c);
int cmd_notification_clear(lmux_cmd_ctx *c);
int cmd_notification_mark_read(lmux_cmd_ctx *c);
int cmd_notification_ring_add(lmux_cmd_ctx *c);
int cmd_notification_ring_clear(lmux_cmd_ctx *c);
int cmd_notification_ring_list(lmux_cmd_ctx *c);
int cmd_notification_hooks_add(lmux_cmd_ctx *c);
int cmd_notification_hooks_remove(lmux_cmd_ctx *c);
int cmd_notification_hooks_list(lmux_cmd_ctx *c);
int cmd_surface_focus(lmux_cmd_ctx *c);
int cmd_surface_send_key(lmux_cmd_ctx *c);
int cmd_workspace_reorder(lmux_cmd_ctx *c);
int cmd_snapshot_save(lmux_cmd_ctx *c);
int cmd_snapshot_load(lmux_cmd_ctx *c);
int cmd_move_surface(lmux_cmd_ctx *c);
int cmd_surface_rename(lmux_cmd_ctx *c);
int cmd_surface_set_sync_panes(lmux_cmd_ctx *c);
int cmd_surface_set_window_size(lmux_cmd_ctx *c);
int cmd_tree(lmux_cmd_ctx *c);
int cmd_ssh(lmux_cmd_ctx *c);
int cmd_display_message(lmux_cmd_ctx *c);
int cmd_last_pane(lmux_cmd_ctx *c);
int cmd_next_window(lmux_cmd_ctx *c);
int cmd_previous_window(lmux_cmd_ctx *c);
int cmd_last_window(lmux_cmd_ctx *c);
int cmd_ping(lmux_cmd_ctx *c);
int cmd_hello(lmux_cmd_ctx *c);
int cmd_agent_report(lmux_cmd_ctx *c);
int cmd_approval_answer(lmux_cmd_ctx *c);
int cmd_approval_away(lmux_cmd_ctx *c);
int cmd_approval_cancel(lmux_cmd_ctx *c);
int cmd_approval_get(lmux_cmd_ctx *c);
int cmd_approval_list(lmux_cmd_ctx *c);
int cmd_approval_request(lmux_cmd_ctx *c);
int cmd_agent_states(lmux_cmd_ctx *c);
bool pane_set_agent_state(lmux_app *app, lmux_pane *p, lmux_agent_state s,
                          const char *agent, const char *reason, const char *session);
void pane_agent_on_exit(lmux_app *app, lmux_pane *p, int exit_code);
enum { LMUX_AGENT_SRC_NONE = 0, LMUX_AGENT_SRC_HOOK = 1, LMUX_AGENT_SRC_HEURISTIC = 2 };
void pane_agent_note_output(lmux_pane *p);
void pane_agent_note_input(lmux_pane *p);
void pane_agent_note_osc(lmux_pane *p, const char *text, bool waiting);
void pane_agent_tick(lmux_app *app, lmux_pane *p);
lmux_pane *workspace_agent_headline(lmux_workspace *ws, int *counts);
/* task.c */
bool git_head_branch(const char *dir, char *out, size_t cap);
void workspace_track_cwd(lmux_app *app, lmux_workspace *ws);
bool pid_has_execed(pid_t pid);
/* The pid of the socket client the calling thread serves, 0 if unknown. */
extern __thread pid_t lmux_tl_peer_pid;
void app_scan_ports(lmux_app *app);
lmux_workspace *lmux_workspace_create_at(lmux_app *a, const char *title,
                                         const char *cwd, const char *command);
int cmd_task_create(lmux_cmd_ctx *c);
int cmd_task_list(lmux_cmd_ctx *c);
int cmd_task_get(lmux_cmd_ctx *c);
int cmd_task_remove(lmux_cmd_ctx *c);
void lmux_pane_notify(lmux_app *app, lmux_pane *p, lmux_workspace *ws,
                      const char *text, bool waiting, const char *source);
int cmd_health_live(lmux_cmd_ctx *c);
int cmd_health_ready(lmux_cmd_ctx *c);
int cmd_metrics(lmux_cmd_ctx *c);
int cmd_logs(lmux_cmd_ctx *c);
int cmd_http_info(lmux_cmd_ctx *c);
int cmd_clear_history(lmux_cmd_ctx *c);
int cmd_respawn_pane(lmux_cmd_ctx *c);
int cmd_reorder_surface(lmux_cmd_ctx *c);
int cmd_swap_pane(lmux_cmd_ctx *c);
int cmd_break_pane(lmux_cmd_ctx *c);
int cmd_join_pane(lmux_cmd_ctx *c);
int cmd_workspace_env(lmux_cmd_ctx *c);
int cmd_events(lmux_cmd_ctx *c);
int cmd_control_attach(lmux_cmd_ctx *c);
int cmd_refresh_client(lmux_cmd_ctx *c);
int cmd_help(lmux_cmd_ctx *c);
int cmd_session_save(lmux_cmd_ctx *c);
int cmd_session_restore(lmux_cmd_ctx *c);
int cmd_config_get(lmux_cmd_ctx *c);
int cmd_config_set(lmux_cmd_ctx *c);
int cmd_workspace_group_create(lmux_cmd_ctx *c);
int cmd_workspace_group_list(lmux_cmd_ctx *c);
int cmd_workspace_group_add(lmux_cmd_ctx *c);
int cmd_workspace_group_remove(lmux_cmd_ctx *c);
int cmd_agent_spawn(lmux_cmd_ctx *c);
int cmd_agent_list(lmux_cmd_ctx *c);
int cmd_agent_stop(lmux_cmd_ctx *c);
int cmd_agent_hibernate(lmux_cmd_ctx *c);
int cmd_agent_resume(lmux_cmd_ctx *c);
int cmd_agent_hibernation_status(lmux_cmd_ctx *c);
int cmd_pipe_pane(lmux_cmd_ctx *c);
int cmd_wait_for(lmux_cmd_ctx *c);
int cmd_reload_config(lmux_cmd_ctx *c);
int cmd_capabilities(lmux_cmd_ctx *c);
int cmd_list_commands(lmux_cmd_ctx *c);
int cmd_browser_open(lmux_cmd_ctx *c);
int cmd_browser_snapshot(lmux_cmd_ctx *c);
int cmd_browser_click(lmux_cmd_ctx *c);
int cmd_browser_fill(lmux_cmd_ctx *c);
int cmd_browser_evaluate(lmux_cmd_ctx *c);
int cmd_browser_screenshot(lmux_cmd_ctx *c);
int cmd_browser_list(lmux_cmd_ctx *c);
int cmd_clipboard_copy(lmux_cmd_ctx *c);
int cmd_clipboard_paste(lmux_cmd_ctx *c);
int cmd_clipboard_list(lmux_cmd_ctx *c);
int cmd_clipboard_clear(lmux_cmd_ctx *c);
int cmd_template_list(lmux_cmd_ctx *c);
int cmd_template_create(lmux_cmd_ctx *c);
int cmd_template_save(lmux_cmd_ctx *c);
int cmd_template_delete(lmux_cmd_ctx *c);
int cmd_profile_status(lmux_cmd_ctx *c);
int cmd_profile_start(lmux_cmd_ctx *c);
int cmd_profile_stop(lmux_cmd_ctx *c);
int cmd_profile_list(lmux_cmd_ctx *c);
int cmd_browser_import(lmux_cmd_ctx *c);
int cmd_window_create(lmux_cmd_ctx *c);
int cmd_window_list(lmux_cmd_ctx *c);
int cmd_window_close(lmux_cmd_ctx *c);
int cmd_window_focus(lmux_cmd_ctx *c);
int cmd_window_move_workspace(lmux_cmd_ctx *c);
int cmd_ssh_session_create(lmux_cmd_ctx *c);
int cmd_ssh_session_list(lmux_cmd_ctx *c);
int cmd_ssh_session_kill(lmux_cmd_ctx *c);
int cmd_ssh_session_save(lmux_cmd_ctx *c);
int cmd_ssh_session_restore(lmux_cmd_ctx *c);
int cmd_feed_panel_create(lmux_cmd_ctx *c);
int cmd_feed_panel_list(lmux_cmd_ctx *c);
int cmd_feed_panel_close(lmux_cmd_ctx *c);
int cmd_feed_entry_add(lmux_cmd_ctx *c);
int cmd_feed_entry_list(lmux_cmd_ctx *c);
int cmd_feed_panel_clear(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_enter(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_exit(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_move(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_select_start(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_select_end(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_yank(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_paste(lmux_cmd_ctx *c);
int cmd_format(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_search_forward(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_search_backward(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_search_next(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_search_prev(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_goto_line(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_rectangle_toggle(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_copy_pipe(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_select_space(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_copy_selection(lmux_cmd_ctx *c);
int cmd_pane_copy_mode_copy_selection_and_cancel(lmux_cmd_ctx *c);
int cmd_file_explorer_navigate(lmux_cmd_ctx *c);
int cmd_file_explorer_list(lmux_cmd_ctx *c);
int cmd_file_explorer_open(lmux_cmd_ctx *c);
int cmd_file_explorer_refresh(lmux_cmd_ctx *c);
int cmd_file_explorer_filter(lmux_cmd_ctx *c);
int cmd_file_explorer_sort(lmux_cmd_ctx *c);
int cmd_file_explorer_open_file(lmux_cmd_ctx *c);
int cmd_file_explorer_create_dir(lmux_cmd_ctx *c);
int cmd_file_explorer_delete(lmux_cmd_ctx *c);
int cmd_file_explorer_rename(lmux_cmd_ctx *c);
int cmd_file_explorer_search(lmux_cmd_ctx *c);
int cmd_file_explorer_close(lmux_cmd_ctx *c);
int cmd_surface_canvas_enable(lmux_cmd_ctx *c);
int cmd_surface_canvas_disable(lmux_cmd_ctx *c);
int cmd_surface_canvas_move_pane(lmux_cmd_ctx *c);
int cmd_surface_canvas_resize_pane(lmux_cmd_ctx *c);
int cmd_surface_canvas_set_z(lmux_cmd_ctx *c);
int cmd_surface_canvas_get_layout(lmux_cmd_ctx *c);
int cmd_surface_canvas_set_layout(lmux_cmd_ctx *c);
int cmd_search_start(lmux_cmd_ctx *c);
int cmd_search_next(lmux_cmd_ctx *c);
int cmd_search_prev(lmux_cmd_ctx *c);
int cmd_search_cancel(lmux_cmd_ctx *c);
int cmd_search_status(lmux_cmd_ctx *c);
int cmd_ssh_list(lmux_cmd_ctx *c);
int cmd_ssh_connect(lmux_cmd_ctx *c);
int cmd_ssh_disconnect(lmux_cmd_ctx *c);
int cmd_hooks_add(lmux_cmd_ctx *c);
int cmd_hooks_list(lmux_cmd_ctx *c);
int cmd_hooks_remove(lmux_cmd_ctx *c);
int cmd_focus_history(lmux_cmd_ctx *c);
int cmd_naming_suggest(lmux_cmd_ctx *c);
int cmd_notification_hook_list(lmux_cmd_ctx *c);
int cmd_notification_hook_remove(lmux_cmd_ctx *c);
bool lmux_dispatch_has(const char *name);
size_t lmux_dispatch_names(const char **out, size_t cap);
bool canvas_layout_save(const lmux_surface *surf, const char *path);
bool canvas_layout_load(lmux_surface *surf, const char *path);
char *lmux_dispatch_json(lmux_app *app, const char *json_request);
char *lmux_pane_attach_json(lmux_app *app, const char *request_json, int *fd_out);
char *lmux_event_next(lmux_app *app, uint64_t *cursor);
void lmux_app_auto_save(lmux_app *app);
void lmux_app_auto_restore(lmux_app *app);
void lmux_app_auto_restore_locked(lmux_app *app);
void lmux_mkpath(const char *path);
bool lmux_snapshot_save(const lmux_app *app, const char *path);
bool lmux_snapshot_load(lmux_app *app, const char *path);
bool lmux_snapshot_load_with_recovery(lmux_app *app, const char *path);
int lmux_server_get_listen_fd(const lmux_app *app);
const char *lmux_app_boot_id(const lmux_app *app);
uint64_t lmux_app_event_seq(const lmux_app *app);
void lmux_server_set_listen_fd(lmux_app *app, int fd);
void lmux_metrics_inc_requests(lmux_app *app);
void lmux_metrics_inc_errors(lmux_app *app);
void lmux_metrics_inc_connections(lmux_app *app);
lmux_id lmux_agent_spawn(lmux_app *app, const char *name, const char *command, lmux_id workspace_id);
lmux_agent **lmux_agent_list(lmux_app *app, size_t *out_count);
bool lmux_agent_stop(lmux_app *app, lmux_id agent_id);
lmux_agent *lmux_agent_get(lmux_app *app, lmux_id agent_id);
void lmux_agent_update_status(lmux_app *app, pid_t pid, int status);
bool lmux_agent_hibernate(lmux_app *app, lmux_id agent_id);
bool lmux_agent_resume(lmux_app *app, lmux_id agent_id);
void lmux_hibernation_check(lmux_app *app);
void lmux_focus_history_init(struct lmux_focus_history *h);
void lmux_focus_history_push(struct lmux_focus_history *h,
                             const char *pane_id,
                             const char *workspace_id);
int lmux_focus_history_recent(struct lmux_focus_history *h,
                               int n,
                               struct lmux_focus_entry *out);
void lmux_focus_history_clear(struct lmux_focus_history *h);
const char *lmux_app_get_log_file(const lmux_app *app);

#endif /* LMUX_MODEL_INTERNAL_H */
