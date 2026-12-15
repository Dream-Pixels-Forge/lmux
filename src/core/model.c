/*
 * model.c: app lifecycle, workspaces, surfaces, windows and session groups.
 *
 * Shared types, macros and prototypes are in model_internal.h.
 */
#include "model_internal.h"

/* Functions local to this file. */
static bool lmux_ssh_target_valid(const char *target);
static lmux_session_group *session_group_find_by_id(lmux_app *app, lmux_id id);
static lmux_session_group *session_group_find_by_name(lmux_app *app, const char *name);
static bool session_group_remove_workspace(lmux_app *app, lmux_id group_id, lmux_id workspace_id);
static void session_group_destroy_if_empty(lmux_app *app, lmux_id group_id);


const char *const HOOK_EVENT_NAMES[LMUX_HOOK__COUNT] = {
    "session-start", "prompt-submit", "stop", "error"
};

/* Record a focus change. ids may be NULL when the target has no id yet. */
void app_focus_changed(lmux_app *app, lmux_pane *p) {
    if (!app) return;
    char pane_id[32] = "-", ws_id[32] = "-";
    if (p) snprintf(pane_id, sizeof pane_id, "%u", p->id);
    if (p && p->owner) snprintf(ws_id, sizeof ws_id, "%u", p->owner->id);
    lmux_focus_history_push(&app->focus_history, pane_id, ws_id);
}

lmux_surface *surface_new(lmux_workspace *ws) {
    lmux_surface *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->id                   = ws->app->next_surface_id++;
    s->owner                = ws;
    s->focused              = false;
    s->synchronize_panes    = false;
    s->window_size_policy   = LMUX_WINDOW_SIZE_MANUAL;
    s->ref_count            = 1;  /* initial reference from creating workspace */
    return s;
}


/* ------------------------------------------------------------------ */
/* App lifecycle                                                      */
/* ------------------------------------------------------------------ */


/* Derive the session save/restore behaviour from the config's "Auto-save
 * session" setting. restore_on_start used to be set here but never read:
 * a snapshot on disk was always restored, so turning the setting off in
 * the GUI could not stop an old session from coming back. */
void app_apply_session_config(lmux_app *a) {
    if (!a || !a->config) return;
    a->auto_save_interval = a->config->auto_save_session
        ? a->config->auto_save_interval_sec : 0;
    a->restore_on_start = a->config->auto_save_session;
}

lmux_app *lmux_app_new(const char *socket_path) {
    lmux_app *a = calloc(1, sizeof *a);
    if (socket_path) {
        snprintf(a->socket_path, sizeof a->socket_path, "%s", socket_path);
    } else {
        const char *run = getenv("XDG_RUNTIME_DIR");
        if (!run) run = "/tmp";
        snprintf(a->socket_path, sizeof a->socket_path,
                 "%s/lmux.sock", run);
    }
    pthread_rwlock_init(&a->rw_lock, NULL);
    a->event_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    a->event_queue = (vec_t){0};
    a->agents = (vec_t){0};
    a->wait_points = (vec_t){0};
    a->windows = (vec_t){0};
    a->ssh_sessions = (vec_t){0};
    a->feed_panels = (vec_t){0};
    a->feed_entries = (vec_t){0};
    a->session_groups = (vec_t){0};
    a->buffers = (vec_t){0};
    a->next_agent_id = 1;
    a->next_surface_id = 1;
    a->next_pane_id = 1;
    a->next_workspace_id = 1;
    a->next_window_id = 1;
    a->next_ssh_session_id = 1;
    a->next_feed_panel_id = 1;
    a->next_session_group_id = 1;
    a->next_buffer_num = 1;
    a->buffer_limit = 0;
    a->hooks = (vec_t){0};
    a->next_hook_id = 1;
    a->naming_cache = (vec_t){0};
    lmux_focus_history_init(&a->focus_history);
    a->log_level = LMUX_LOG_INFO;
    a->start_time = time(NULL);

    /* L2 fix: read config file ONCE, reuse buffer for both config and legacy overrides. */
    a->config = lmux_config_new();
    /* Config path defaults */
    lmux_config_path(a->config_path, sizeof a->config_path);
    lmux_data_path(a->auto_save_path, sizeof a->auto_save_path, "snapshot.json");
    /* Without a config file the default ("Auto-save session" on) still
     * decides restore; periodic saving stays off unless configured. */
    a->restore_on_start = a->config ? a->config->auto_save_session : true;

    /* Read config file once into buffer */
    char cbuf[32768];
    size_t cn = 0;
    FILE *cf = fopen(a->config_path, "r");
    if (cf) {
        cn = fread(cbuf, 1, sizeof cbuf - 1, cf);
        fclose(cf);
        cbuf[cn] = 0;
    }

    /* Parse structured config from same buffer */
    if (a->config && cn > 0) {
        lmux_config_load_buf(a->config, cbuf, cn);
        app_apply_session_config(a);
        
        /* Apply logging configuration (ISS-0002): file, level, format,
         * rotation. These are per-process globals and each daemon is its
         * own process, so per-app config maps cleanly onto them. */
        if (a->config->log_file[0]) {
            lmux_log_set_file(a->config->log_file);
        }
        lmux_log_set_level((lmux_log_level)a->config->log_level);
        lmux_log_set_json(a->config->log_json);
        lmux_log_set_rotation(a->config->log_max_size_mb, a->config->log_max_files);
    }

    if (!a->auto_save_interval) a->auto_save_interval = 0;

    /* Legacy overrides from same buffer (no second file read) */
    if (cn > 0) {
        char tmp[128] = {0};
        json_extract_string(cbuf, "log_level", tmp, sizeof tmp);
        if (strcmp(tmp, "debug") == 0) a->log_level = LMUX_LOG_DEBUG;
        else if (strcmp(tmp, "warn") == 0) a->log_level = LMUX_LOG_WARN;
        else if (strcmp(tmp, "error") == 0) a->log_level = LMUX_LOG_ERROR;
        memset(tmp, 0, sizeof tmp);
        json_extract_string(cbuf, "auto_save_path", tmp, sizeof tmp);
        if (tmp[0]) snprintf(a->auto_save_path, sizeof a->auto_save_path, "%s", tmp);
        bool auto_save = false;
        json_extract_bool(cbuf, "auto_save", &auto_save);
        if (auto_save && !a->auto_save_interval) {
            a->auto_save_interval = 30;
        }
        json_extract_bool(cbuf, "restore_on_start", &a->restore_on_start);
    }

    /* Generate boot_id from kernel UUID for high entropy */
    {
        FILE *uuid_f = fopen("/proc/sys/kernel/random/uuid", "r");
        if (uuid_f) {
            if (fgets(a->boot_id, sizeof a->boot_id, uuid_f)) {
                /* Remove trailing newline */
                size_t len = strlen(a->boot_id);
                if (len > 0 && a->boot_id[len - 1] == '\n') a->boot_id[len - 1] = 0;
            }
            fclose(uuid_f);
        } else {
            /* Fallback: seed-based */
            srand((unsigned int)(time(NULL) ^ (uintptr_t)a));
            snprintf(a->boot_id, sizeof a->boot_id, "%08x%08x%08x%08x",
                (unsigned)rand(), (unsigned)rand(), (unsigned)rand(), (unsigned)rand());
        }
    }

    /* Set up event log */
    lmux_data_path(a->event_log_path, sizeof a->event_log_path, "events.jsonl");
    char dirbuf[512];
    snprintf(dirbuf, sizeof dirbuf, "%s", a->event_log_path);
    char *slash = strrchr(dirbuf, '/');
    if (slash) { *slash = 0; mkdir(dirbuf, 0755); }
    a->event_log_fp = fopen(a->event_log_path, "a");
    a->event_log_bytes = a->event_log_fp ? ftell(a->event_log_fp) : 0;
    /* NOTE: auto-restore moved to lmux_daemon_start() in main.c
       so the socket is created and listening BEFORE restoring
       potentially large snapshots. Clients can connect immediately. */

    return a;
}

void lmux_app_free(lmux_app *a) {
    if (!a) return;
    /* Free workspaces, surfaces, panes. */
    for (size_t i = 0; i < a->workspaces.len; i++) {
        lmux_workspace *ws = a->workspaces.items[i];
        for (size_t j = 0; j < ws->surfaces.len; j++) {
            lmux_surface *s = ws->surfaces.items[j];
            /* Decrement reference count and free if zero */
            s->ref_count--;
            if (s->ref_count <= 0) {
                for (size_t k = 0; k < s->panes.len; k++) {
                    pane_kill_pty(s->panes.items[k]);
                    pane_scrollback_free(s->panes.items[k]);
                    free(s->panes.items[k]);
                }
                free(s->panes.items);
                free(s);
            }
        }
        free(ws->surfaces.items);
        free(ws);
    }
    free(a->workspaces.items);
    /* Session groups normally go away with their last workspace, but any
     * still alive at shutdown (and their workspace-id lists) are ours. */
    for (size_t i = 0; i < a->session_groups.len; i++) {
        lmux_session_group *g = a->session_groups.items[i];
        for (size_t j = 0; j < g->workspace_ids.len; j++)
            free(g->workspace_ids.items[j]);
        free(g->workspace_ids.items);
        free(g);
    }
    free(a->session_groups.items);
    a->session_groups = (vec_t){0};
    for (size_t i = 0; i < a->notifications.len; i++) {
        free(a->notifications.items[i]);
    }
    for (size_t i = 0; i < a->event_queue.len; i++) {
        free(a->event_queue.items[i]);
    }
    free(a->event_queue.items);
    a->event_queue.items = NULL;
    /* Clean up event replay buffer */
    for (size_t i = 0; i < a->event_replay.len; i++) {
        free(a->event_replay.items[i]);
    }
    free(a->event_replay.items);
    /* Clean up agents */
    for (size_t i = 0; i < a->agents.len; i++) {
        lmux_agent *ag = a->agents.items[i];
        if (ag && ag->pid > 0) kill(ag->pid, SIGTERM);
        free(ag);
    }
    free(a->agents.items);
    /* Clean up wait points */
    for (size_t i = 0; i < a->wait_points.len; i++) {
        wait_point_free(a->wait_points.items[i]);
    }
    free(a->wait_points.items);
    /* Close event log */
    if (a->event_log_fp) fclose(a->event_log_fp);
    free(a->notifications.items);
    /* Free configuration */
    /* Windows, SSH sessions and feed panels/entries are flat structs that
     * were only freed one by one on close; whatever was still open at
     * shutdown leaked (caught by the sanitizer run of test_json_fuzz). */
    {
        vec_t *flat[] = { &a->windows, &a->ssh_sessions, &a->feed_panels, &a->feed_entries };
        for (size_t v = 0; v < sizeof flat / sizeof *flat; v++) {
            for (size_t i = 0; i < flat[v]->len; i++) free(flat[v]->items[i]);
            free(flat[v]->items);
            *flat[v] = (vec_t){0};
        }
    }
    lmux_config_free(a->config);
    hooks_free_all(a);
    naming_cache_free_all(a);
    /* Free buffers */
    for (size_t i = 0; i < a->buffers.len; i++) {
        lmux_buffer *buf = a->buffers.items[i];
        free(buf->data);
        free(buf);
    }
    free(a->buffers.items);
    a->buffers.items = NULL;
    a->buffers.len = 0;
    a->buffers.cap = 0;
    pthread_rwlock_destroy(&a->rw_lock);
    pthread_mutex_destroy(&a->event_lock);
    free(a);
}
char g_log_file_path[512] = {0};

void lmux_app_quit(lmux_app *a, int code) {
    if (!a) return;
    /* Auto-save the session before quitting, unless "Auto-save session" is
     * off (then the previous session must not come back next start). */
    if (a->auto_save_path[0] && (!a->config || a->config->auto_save_session)) {
        lmux_snapshot_save(a, a->auto_save_path);
    }
    a->running    = false;
    a->exit_code  = code;
}

void lmux_app_tick(lmux_app *a) {
    if (!a) return;
    
    /* Check for dead child processes across all panes. Dispatch threads
     * mutate the same tree, so hold the model lock while walking it. */
    pthread_rwlock_wrlock(&a->rw_lock);
    for (size_t w = 0; w < a->workspaces.len; w++) {
        lmux_workspace *ws = a->workspaces.items[w];
        for (size_t s = 0; s < ws->surfaces.len; s++) {
            lmux_surface *surf = ws->surfaces.items[s];
            for (size_t p = 0; p < surf->panes.len; p++) {
                lmux_pane *pane = surf->panes.items[p];
                check_pane_child_exit(a, pane);
                pane_view_pump_input(pane);  /* keystrokes/resizes from the GUI */
                pane_drain_pty(pane);  /* Drain pty to capture output for monitoring */
                check_pane_monitoring(a, pane);
                pane_agent_tick(a, pane);  /* OSC notifications, hook-less agents */
            }
        }
        workspace_track_cwd(a, ws);  /* live cwd and branch for the sidebar */
    }
    app_scan_ports(a);  /* ports each workspace's processes listen on */
    reap_stray_children(a);
    pthread_rwlock_unlock(&a->rw_lock);
    
    /* Auto-save if enabled */
    if (a->auto_save_interval > 0 && a->auto_save_path[0]) {
        time_t now = time(NULL);
        if (a->auto_save_last == 0) a->auto_save_last = now;
        else if (now - a->auto_save_last >= a->auto_save_interval) {
            lmux_snapshot_save(a, a->auto_save_path);
            a->auto_save_last = now;
        }
    }
}

bool lmux_app_is_running(const lmux_app *app) {
    return app && app->running;
}
void lmux_app_start(lmux_app *a) {
    if (a) a->running = true;
}

int lmux_app_run(lmux_app *a) {
    a->running = true;
    while (a->running) {
        lmux_app_tick(a);
        lmux_app_wait(a, 16);
    }
    return a->exit_code;
}
void lmux_app_wait(lmux_app *a, int timeout_ms) {
    if (!a) return;
    struct pollfd *pfds = calloc(LMUX_WAIT_MAX_FDS, sizeof *pfds);
    if (!pfds) {
        struct timespec ts = {0, (long)timeout_ms * 1000000L};
        nanosleep(&ts, NULL);
        return;
    }
    nfds_t n = 0;
    pthread_rwlock_rdlock(&a->rw_lock);
    for (size_t w = 0; w < a->workspaces.len; w++) {
        lmux_workspace *ws = a->workspaces.items[w];
        for (size_t s = 0; s < ws->surfaces.len; s++) {
            lmux_surface *surf = ws->surfaces.items[s];
            for (size_t i = 0; i < surf->panes.len && n + 2 <= LMUX_WAIT_MAX_FDS; i++) {
                lmux_pane *p = surf->panes.items[i];
                if (p->pty_fd >= 0 && !p->pty_eof && !lmux_pane_views_backlogged(p))
                    pfds[n++] = (struct pollfd){.fd = p->pty_fd, .events = POLLIN};
                for (int v = 0; v < p->nviews && n + 1 <= LMUX_WAIT_MAX_FDS; v++)
                    pfds[n++] = (struct pollfd){.fd = p->views[v].fd,
                        .events = (short)(POLLIN | (p->views[v].pend_len ? POLLOUT : 0))};
            }
        }
    }
    pthread_rwlock_unlock(&a->rw_lock);
    if (n == 0) {
        struct timespec ts = {0, (long)timeout_ms * 1000000L};
        nanosleep(&ts, NULL);
    } else {
        int r = poll(pfds, n, timeout_ms);
        if (r > 0) {
            /* A hung-up fd keeps poll returning at once; cap the loop rate
             * so a pane whose state has not caught up cannot spin a core. */
            bool only_hup = true;
            for (nfds_t i = 0; i < n; i++)
                if (pfds[i].revents & (POLLIN | POLLOUT)) { only_hup = false; break; }
            if (only_hup) {
                struct timespec ts = {0, 5000000L};
                nanosleep(&ts, NULL);
            }
        }
    }
    free(pfds);
}

/* ------------------------------------------------------------------ */
/* Workspace operations                                              */
/* ------------------------------------------------------------------ */

/* spawn_pty lets snapshot restore skip the placeholder pty it is about to
 * free. Public constructors below always pass true; only the restore path
 * passes false. A parameter rather than a module-level flag, so a restore that
 * fails partway cannot leave pty spawning disabled for the daemon's lifetime. */
lmux_workspace *workspace_create_ex(lmux_app *a, const char *title,
                                            bool spawn_pty) {
    lmux_workspace *ws = calloc(1, sizeof *ws);
    if (!ws) return NULL;
    ws->id     = a->next_workspace_id++;
    ws->app    = a;
    snprintf(ws->title, sizeof ws->title, "%s", title ? title : "Workspace");
    /* Default cwd: $PWD or $HOME. */
    const char *pwd = getenv("PWD");
    if (!pwd) pwd = getenv("HOME");
    if (pwd) snprintf(ws->cwd, sizeof ws->cwd, "%s", pwd);
    /* Create one default surface. */
    lmux_surface *s = surface_new(ws);
    if (!s) { free(ws); return NULL; }
    snprintf(s->title, sizeof s->title, "Shell");
    s->focused = true;
    vec_push(&ws->surfaces, s);
    /* Create one default pane: terminal with $SHELL or /bin/sh. */
    lmux_pane *p = pane_new(ws, s, "terminal");
    if (!p) {
        /* Undo the surface registration so the caller never sees a workspace
         * holding a surface that is about to be freed (dangling pointer). */
        vec_remove(&ws->surfaces, ws->surfaces.len - 1);
        free(ws->surfaces.items);
        free(s);
        free(ws);
        return NULL;
    }
    const char *sh = getenv("SHELL");
    snprintf(p->command, sizeof p->command, "%s", sh ? sh : "/bin/sh");
    vec_push(&s->panes, p);
    if (spawn_pty) pane_spawn_pty(p);
    ws->focused = true;
    a->ws_last = a->ws_current;
    a->ws_current = ws;
    vec_push(&a->workspaces, ws);
    
    /* Fire hooks */
    hook_dispatch_simple(a, "session-created", ws->id);
    hook_dispatch_simple(a, "after-session-created", ws->id);
    hook_dispatch_simple(a, "window-created", s->id);
    hook_dispatch_simple(a, "after-window-created", s->id);
    hook_dispatch_simple(a, "pane-created", p->id);
    hook_dispatch_simple(a, "after-pane-created", p->id);
    
    return ws;
}

lmux_workspace *lmux_workspace_create(lmux_app *a, const char *title) {
    return workspace_create_ex(a, title, true);
}

/* True if the given pane belongs to one of this workspace's surfaces.
 * Used to detect app-level pointers that would dangle after close. */
bool ws_owns_pane(const lmux_workspace *ws, const lmux_pane *p) {
    for (size_t j = 0; j < ws->surfaces.len; j++) {
        const lmux_surface *s = ws->surfaces.items[j];
        for (size_t k = 0; k < s->panes.len; k++) {
            if (s->panes.items[k] == p) return true;
        }
    }
    return false;
}

void lmux_workspace_close(lmux_app *a, lmux_workspace *ws) {
    for (size_t i = 0; i < a->workspaces.len; i++) {
        if (a->workspaces.items[i] == ws) {
            /* Fire hook before removing */
            hook_dispatch_simple(a, "session-closed", ws->id);
            hook_dispatch_simple(a, "after-session-created", ws->id); /* Note: tmux uses after-session-closed but we follow spec */
            
            /* Remove workspace from its session group if it belongs to one */
            if (ws->group_id != 0) {
                session_group_remove_workspace(a, ws->group_id, ws->id);
                session_group_destroy_if_empty(a, ws->group_id);
                session_group_emit_control(a, ws->group_id, "destroyed");
            }
            
            vec_remove(&a->workspaces, i);
            /* Drop app-level pane pointers *before* freeing the panes, while
             * ws_owns_pane() can still inspect them safely. Doing this after
             * the free walked already-released memory (heap-use-after-free). */
            if (a->last_focused && ws_owns_pane(ws, a->last_focused))
                a->last_focused = NULL;
            if (a->search_pane && ws_owns_pane(ws, a->search_pane))
                a->search_pane = NULL;
            for (size_t j = 0; j < ws->surfaces.len; j++) {
                lmux_surface *s = ws->surfaces.items[j];
                /* Decrement reference count and free if zero */
                s->ref_count--;
                if (s->ref_count <= 0) {
                    for (size_t k = 0; k < s->panes.len; k++) {
                        pane_kill_pty(s->panes.items[k]);
                        pane_scrollback_free(s->panes.items[k]);
                        free(s->panes.items[k]);
                    }
                    free(s->panes.items);
                    free(s);
                }
            }
            for (size_t ei = 0; ei < ws->env_vars.len; ei++) {
                free(ws->env_vars.items[ei]);
            }
            free(ws->env_vars.items);
            free(ws->auth_tokens.items);
            free(ws->surfaces.items);
            /* Don't leave app-level pointers dangling at freed memory.
             * #3: ws_current/ws_last are dereferenced by workspace.current,
             * workspace.select and last-window. */
            if (a->ws_current == ws) a->ws_current = NULL;
            if (a->ws_last == ws) a->ws_last = NULL;
            free(ws);
            /* Keep a valid focus so later commands never read NULL. */
            if (!a->ws_current && a->workspaces.len > 0)
                a->ws_current = a->workspaces.items[a->workspaces.len - 1];
            return;
        }
    }
}

/* Validate SSH target: only allows alphanumeric, @, ., -, _, :, /, and whitespace.
 * Returns true if the target is safe to use in a shell command. */
static bool lmux_ssh_target_valid(const char *target) {
    if (!target || !*target) return false;
    /* Must not start with a dash (prevents option injection) */
    if (target[0] == '-') return false;
    for (const char *p = target; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c >= 'a' && c <= 'z') continue;
        if (c >= 'A' && c <= 'Z') continue;
        if (c >= '0' && c <= '9') continue;
        if (c == '@' || c == '.' || c == '-' || c == '_' || c == ':') continue;
        if (c == ' ' || c == '\t') continue; /* allow spaces in user@host */
        /* Reject everything else (semicolons, backticks, $, etc.) */
        return false;
    }
    return true;
}

lmux_workspace *lmux_workspace_ssh_create(lmux_app *app, const char *ssh_target, int port) {
    if (!ssh_target || !*ssh_target) return NULL;

    /* Validate SSH target to prevent command injection */
    if (!lmux_ssh_target_valid(ssh_target)) {
        lmux_log(LMUX_LOG_ERROR, "ssh: invalid target '%s' (contains forbidden characters)", ssh_target);
        return NULL;
    }

    /* Create workspace with the SSH target as title */
    lmux_workspace *ws = lmux_workspace_create(app, ssh_target);
    if (!ws) return NULL;

    /* Set SSH metadata */
    snprintf(ws->ssh_host, sizeof ws->ssh_host, "%s", ssh_target);
    ws->ssh_port = port > 0 ? port : 22;

    /* Override the default pane's command to be SSH */
    if (ws->surfaces.len > 0) {
        lmux_surface *s = ws->surfaces.items[0];
        if (s->panes.len > 0) {
            lmux_pane *p = s->panes.items[0];
            /* Build SSH command with proper argument separation (not shell interpolation) */
            if (port > 0 && port != 22) {
                /* Use -p flag with numeric port only */
                snprintf(p->command, sizeof p->command, "ssh -p %d -- %s", port, ssh_target);
            } else {
                snprintf(p->command, sizeof p->command, "ssh -- %s", ssh_target);
            }
            /* Restart the pty with the SSH command */
            pane_kill_pty(p);
            pane_spawn_pty(p);
        }
    }

    return ws;
}

size_t lmux_workspace_count(lmux_app *a) { return a->workspaces.len; }

lmux_workspace *lmux_workspace_focused(lmux_app *a) {
    for (size_t i = 0; i < a->workspaces.len; i++) {
        lmux_workspace *ws = a->workspaces.items[i];
        if (ws->focused) return ws;
    }
    return a->workspaces.len ? a->workspaces.items[0] : NULL;
}

lmux_workspace *lmux_workspace_by_index(lmux_app *a, size_t i) {
    return i < a->workspaces.len ? a->workspaces.items[i] : NULL;
}

lmux_workspace *lmux_workspace_by_id(lmux_app *a, lmux_id id) {
    for (size_t i = 0; i < a->workspaces.len; i++) {
        lmux_workspace *ws = a->workspaces.items[i];
        if (ws->id == id) return ws;
    }
    return NULL;
}

bool lmux_workspace_get_info(lmux_workspace *ws, lmux_workspace_info *out) {
    if (!ws || !out) return false;
    memset(out, 0, sizeof *out);
    snprintf(out->id,    sizeof out->id,    "%u", ws->id);
    snprintf(out->title, sizeof out->title, "%s", ws->title);
    snprintf(out->cwd,   sizeof out->cwd,   "%s", ws->cwd);
    snprintf(out->git_branch, sizeof out->git_branch, "%s", ws->git_branch);
    snprintf(out->pr_label,   sizeof out->pr_label,   "%s", ws->pr_label);
    snprintf(out->ports,      sizeof out->ports,      "%s", ws->ports);
    snprintf(out->last_notify,sizeof out->last_notify,"%s", ws->last_notify);
    out->unread  = ws->unread;
    out->waiting = ws->waiting;
    return true;
}

lmux_id lmux_workspace_get_id(lmux_workspace *ws) {
    if (!ws) return 0;
    return ws->id;
}

void lmux_workspace_set_title(lmux_workspace *ws, const char *title) {
    if (!title) return;
    /* Fire hook before changing */
    hook_dispatch_simple(ws->app, "session-renamed", ws->id);
    hook_dispatch_simple(ws->app, "after-session-created", ws->id);
    snprintf(ws->title, sizeof ws->title, "%s", title);
}

void lmux_workspace_set_cwd(lmux_workspace *ws, const char *cwd) {
    if (cwd) snprintf(ws->cwd, sizeof ws->cwd, "%s", cwd);
    /* Invalidate cached git/ports info. */
    ws->git_branch[0] = 0;
    ws->pr_label[0]   = 0;
    ws->ports[0]      = 0;
}

/* ------------------------------------------------------------------ */
/* Surface operations                                                */
/* ------------------------------------------------------------------ */

lmux_surface *lmux_surface_create_ex(lmux_workspace *ws, const char *title,
                                             bool spawn_pty) {
    lmux_surface *s = surface_new(ws);
    if (!s) return NULL;   /* out of memory */
    snprintf(s->title, sizeof s->title, "%s", title ? title : "Tab");
    /* Mark all other surfaces in the workspace as not focused. */
    for (size_t i = 0; i < ws->surfaces.len; i++) {
        lmux_surface *o = ws->surfaces.items[i];
        o->focused = false;
    }
    s->focused = true;
    /* Create one default terminal pane. */
    lmux_pane *p = pane_new(ws, s, "terminal");
    const char *sh = getenv("SHELL");
    snprintf(p->command, sizeof p->command, "%s", sh ? sh : "/bin/sh");
    vec_push(&s->panes, p);
    vec_push(&ws->surfaces, s);
    /* Spawn after registration so the child's LMUX_* ids are final. */
    if (spawn_pty) {
        pane_spawn_pty(p);
        stream_event(ws->app, "surface.created", "surface",
            "\"id\":%u,\"workspace_id\":%u,\"pane_id\":%u", s->id, ws->id, p->id);
    }
    
    /* Fire hooks */
    hook_dispatch_simple(ws->app, "window-created", s->id);
    hook_dispatch_simple(ws->app, "after-window-created", s->id);
    hook_dispatch_simple(ws->app, "pane-created", p->id);
    hook_dispatch_simple(ws->app, "after-pane-created", p->id);
    
    return s;
}

lmux_surface *lmux_surface_create(lmux_workspace *ws, const char *title) {
    return lmux_surface_create_ex(ws, title, true);
}

void lmux_surface_close(lmux_workspace *ws, lmux_surface *s) {
    for (size_t i = 0; i < ws->surfaces.len; i++) {
        if (ws->surfaces.items[i] == s) {
            /* Fire hooks before closing */
            hook_dispatch_simple(ws->app, "window-closed", s->id);
            hook_dispatch_simple(ws->app, "after-window-created", s->id);
            
            /* Decrement reference count and free if zero */
            s->ref_count--;
            if (s->ref_count <= 0) {
                for (size_t k = 0; k < s->panes.len; k++) {
                    lmux_pane *p = (lmux_pane *)s->panes.items[k];
                    hook_dispatch_simple(ws->app, "pane-closed", p->id);
                    hook_dispatch_simple(ws->app, "after-pane-closed", p->id);
                    pane_kill_pty(p);
                    pane_scrollback_free(p);
                    free(p);
                }
                free(s->panes.items);
                vec_remove(&ws->surfaces, i);
                if (s->focused && ws->surfaces.len) {
                    lmux_surface *n = ws->surfaces.items[0];
                    n->focused = true;
                }
                stream_event(ws->app, "surface.closed", "surface",
                    "\"id\":%u,\"workspace_id\":%u", s->id, ws->id);
                free(s);
            } else {
                /* Just remove from this workspace, don't free */
                vec_remove(&ws->surfaces, i);
                if (s->focused && ws->surfaces.len) {
                    lmux_surface *n = ws->surfaces.items[0];
                    n->focused = true;
                }
                stream_event(ws->app, "surface.closed", "surface",
                    "\"id\":%u,\"workspace_id\":%u", s->id, ws->id);
            }
            return;
        }
    }
}

size_t lmux_surface_count(lmux_workspace *ws) { return ws->surfaces.len; }

lmux_surface *lmux_surface_focused(lmux_workspace *ws) {
    for (size_t i = 0; i < ws->surfaces.len; i++) {
        lmux_surface *s = ws->surfaces.items[i];
        if (s->focused) return s;
    }
    return ws->surfaces.len ? ws->surfaces.items[0] : NULL;
}

bool lmux_surface_get_info(lmux_surface *s, lmux_surface_info *out) {
    if (!s || !out) return false;
    memset(out, 0, sizeof *out);
    out->id      = s->id;
    snprintf(out->title, sizeof out->title, "%s", s->title);
    out->focused = s->focused;
    return true;
}

lmux_id lmux_surface_get_id(lmux_surface *s) {
    if (!s) return 0;
    return s->id;
}

lmux_surface *lmux_surface_find_by_id(lmux_workspace *ws, lmux_id id) {
    if (!ws) return NULL;
    for (size_t i = 0; i < ws->surfaces.len; i++) {
        lmux_surface *s = ws->surfaces.items[i];
        if (s->id == id) return s;
    }
    return NULL;
}

void lmux_surface_set_title(lmux_surface *s, const char *title) {
    if (!title) return;
    /* Fire hook before changing */
    hook_dispatch_simple(s->owner->app, "window-renamed", s->id);
    hook_dispatch_simple(s->owner->app, "after-window-created", s->id);
    snprintf(s->title, sizeof s->title, "%s", title);
}

/* ------------------------------------------------------------------ */
/* Window management                                                    */
/* ------------------------------------------------------------------ */

lmux_window *lmux_window_create(lmux_app *app, const char *title) {
    if (!app) return NULL;

    lmux_window *w = calloc(1, sizeof(*w));
    if (!w) return NULL;

    w->id = ++app->next_window_id;
    if (title) strncpy(w->title, title, sizeof(w->title) - 1);
    else snprintf(w->title, sizeof(w->title), "Window %zu", app->windows.len + 1);
    w->x = 0;
    w->y = 0;
    w->width = 120;
    w->height = 40;
    w->fullscreen = false;
    w->created_at = time(NULL);
    w->workspace_count = 0;

    if (app->windows.len == app->windows.cap) {
        app->windows.cap = app->windows.cap ? app->windows.cap * 2 : VEC_GROW;
        app->windows.items = realloc(app->windows.items,
            app->windows.cap * sizeof(void *));
    }
    app->windows.items[app->windows.len++] = w;

    lmux_event_push(app, "window.created", "window",
        "\"window_id\":%u,\"title\":\"%s\"", w->id, lmux_json_esc(w->title));
    return w;
}

void lmux_window_close(lmux_app *app, lmux_id window_id) {
    if (!app || !window_id) return;
    for (size_t i = 0; i < app->windows.len; i++) {
        lmux_window *w = app->windows.items[i];
        if (w->id == window_id) {
            lmux_event_push(app, "window.closed", "window",
                "{\"window_id\":%u}", window_id);
            free(w);
            /* Remove from array */
            for (size_t j = i; j < app->windows.len - 1; j++) {
                app->windows.items[j] = app->windows.items[j + 1];
            }
            app->windows.len--;
            return;
        }
    }
}

lmux_window *lmux_window_by_id(lmux_app *app, lmux_id id) {
    if (!app || !id) return NULL;
    for (size_t i = 0; i < app->windows.len; i++) {
        lmux_window *w = app->windows.items[i];
        if (w->id == id) return w;
    }
    return NULL;
}

bool lmux_window_focus(lmux_app *app, lmux_id window_id) {
    if (!app || !window_id) return false;
    lmux_window *w = lmux_window_by_id(app, window_id);
    if (!w) return false;
    lmux_event_push(app, "window.focused", "window",
        "{\"window_id\":%u}", window_id);
    return true;
}

bool lmux_window_move_workspace(lmux_app *app, lmux_id window_id, lmux_id workspace_id) {
    if (!app || !window_id || !workspace_id) return false;
    lmux_window *w = lmux_window_by_id(app, window_id);
    if (!w) return false;

    /* Check if already in this window */
    for (size_t i = 0; i < w->workspace_count; i++) {
        if (w->workspace_ids[i] == workspace_id) return true;
    }

    /* Remove from any other window first */
    for (size_t i = 0; i < app->windows.len; i++) {
        lmux_window *other = app->windows.items[i];
        for (size_t j = 0; j < other->workspace_count; j++) {
            if (other->workspace_ids[j] == workspace_id) {
                /* Shift remaining */
                for (size_t k = j; k < other->workspace_count - 1; k++) {
                    other->workspace_ids[k] = other->workspace_ids[k + 1];
                }
                other->workspace_count--;
                break;
            }
        }
    }

    /* Add to target window */
    if (w->workspace_count < 64) {
        w->workspace_ids[w->workspace_count++] = workspace_id;
    }

    lmux_event_push(app, "window.workspace_moved", "window",
        "{\"window_id\":%u,\"workspace_id\":%u}", window_id, workspace_id);
    return true;
}

size_t lmux_window_count(lmux_app *app) {
    if (!app) return 0;
    return app->windows.len;
}

const lmux_window *lmux_window_at(lmux_app *app, size_t index) {
    if (!app || index >= app->windows.len) return NULL;
    return app->windows.items[index];
}

/* ------------------------------------------------------------------ */
/* Socket path                                                         */
/* ------------------------------------------------------------------ */

const char *lmux_socket_path(const lmux_app *app) {
    return app ? app->socket_path : NULL;
}

/* Persist config to disk after a mutation. Workspace-group commands used to
 * mutate cfg->workspace_groups in memory only and never called
 * lmux_config_save, so every group was silently lost on daemon exit. */
void model_save_config(lmux_app *app) {
    if (!app || !app->config) return;
    char cpath[512];
    lmux_config_path(cpath, sizeof cpath);
    lmux_config_save(app->config, cpath);
}

/* ========================================================================= */
/* Session Group Helpers                                                     */
/* ========================================================================= */

static lmux_session_group *session_group_find_by_id(lmux_app *app, lmux_id id) {
    if (!app || id == 0) return NULL;
    for (size_t i = 0; i < app->session_groups.len; i++) {
        lmux_session_group *g = app->session_groups.items[i];
        if (g->id == id) return g;
    }
    return NULL;
}

static lmux_session_group *session_group_find_by_name(lmux_app *app, const char *name) {
    if (!app || !name || !name[0]) return NULL;
    for (size_t i = 0; i < app->session_groups.len; i++) {
        lmux_session_group *g = app->session_groups.items[i];
        if (strcmp(g->name, name) == 0) return g;
    }
    return NULL;
}

lmux_session_group *session_group_create(lmux_app *app, const char *name) {
    if (!app || !name || !name[0]) return NULL;
    
    /* Check if group already exists */
    lmux_session_group *existing = session_group_find_by_name(app, name);
    if (existing) return existing;
    
    lmux_session_group *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    
    g->id = app->next_session_group_id++;
    snprintf(g->name, sizeof g->name, "%s", name);
    g->synchronize_from = 0;
    g->workspace_ids = (vec_t){0};
    g->ref_count = 0;
    
    vec_push(&app->session_groups, g);
    return g;
}

bool session_group_add_workspace(lmux_app *app, lmux_id group_id, lmux_id workspace_id) {
    lmux_session_group *g = session_group_find_by_id(app, group_id);
    if (!g) return false;
    
    /* Check if workspace already in group */
    for (size_t i = 0; i < g->workspace_ids.len; i++) {
        lmux_id *wid = g->workspace_ids.items[i];
        if (*wid == workspace_id) return true;
    }
    
    lmux_id *wid = malloc(sizeof *wid);
    if (!wid) return false;
    *wid = workspace_id;
    vec_push(&g->workspace_ids, wid);
    return true;
}

static bool session_group_remove_workspace(lmux_app *app, lmux_id group_id, lmux_id workspace_id) {
    lmux_session_group *g = session_group_find_by_id(app, group_id);
    if (!g) return false;
    
    for (size_t i = 0; i < g->workspace_ids.len; i++) {
        lmux_id *wid = g->workspace_ids.items[i];
        if (*wid == workspace_id) {
            free(wid);
            vec_remove(&g->workspace_ids, i);
            return true;
        }
    }
    return false;
}

static void session_group_destroy_if_empty(lmux_app *app, lmux_id group_id) {
    lmux_session_group *g = session_group_find_by_id(app, group_id);
    if (!g) return;
    
    if (g->workspace_ids.len == 0) {
        /* Remove from app's session_groups vector */
        for (size_t i = 0; i < app->session_groups.len; i++) {
            if (app->session_groups.items[i] == g) {
                vec_remove(&app->session_groups, i);
                free(g->workspace_ids.items);
                free(g);
                return;
            }
        }
    }
}

/* Emit session group control notification */
void session_group_emit_control(lmux_app *app, lmux_id group_id, const char *action) {
    (void)app;
    char line[256];
    snprintf(line, sizeof line, "%%session-group-changed %u %s", group_id, action);
    control_emit("session", line);
}

/* Emit window link/unlink control notification */
void window_link_emit_control(lmux_app *app, lmux_id surface_id, lmux_id target_ws_id, bool is_link) {
    (void)app;
    char line[256];
    snprintf(line, sizeof line, "%%window-%s %u %u", is_link ? "linked" : "unlinked", surface_id, target_ws_id);
    control_emit("window", line);
}

/* ------------------------------------------------------------------ */
/* Server helpers - accessors for opaque lmux_app                     */
/* ------------------------------------------------------------------ */

int lmux_server_get_listen_fd(const lmux_app *app) {
    if (!app) return -1;
    return app->listen_fd;
}
const char *lmux_app_boot_id(const lmux_app *app) {
    return app ? app->boot_id : "";
}

uint64_t lmux_app_event_seq(const lmux_app *app) {
    return app ? app->event_seq : 0;
}

void lmux_server_set_listen_fd(lmux_app *app, int fd) {
    if (app) app->listen_fd = fd;
}

void lmux_metrics_inc_requests(lmux_app *app) {
    if (app) app->metrics_requests++;
}
void lmux_metrics_inc_errors(lmux_app *app) {
    if (app) app->metrics_errors++;
}
void lmux_metrics_inc_connections(lmux_app *app) {
    if (app) app->metrics_connections++;
}
