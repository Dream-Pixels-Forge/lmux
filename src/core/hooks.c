/*
 * hooks.c: hook registry and wait-for barriers.
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"

/* Functions local to this file. */
static bool hook_name_valid(const char *name);
static lmux_hook_scope hook_default_scope(const char *name);
static void hook_fire(lmux_app *app, const char *name, lmux_hook_scope scope,
                      lmux_id target_id, const char *command);
static void hook_dispatch(lmux_app *app, const char *name,
                          lmux_hook_scope scope, lmux_id target_id);


/* Initialize a wait point */
lmux_wait_point_ext *wait_point_new(const char *name) {
    lmux_wait_point_ext *wp = calloc(1, sizeof *wp);
    if (!wp) return NULL;
    snprintf(wp->name, sizeof wp->name, "%s", name);
    wp->signaled = false;
    wp->wake_count = 0;
    wp->nwaiters = 0;
    pthread_mutex_init(&wp->lock, NULL);
    pthread_cond_init(&wp->cond, NULL);
    return wp;
}

/* Free a wait point */
void wait_point_free(lmux_wait_point_ext *wp) {
    if (!wp) return;
    pthread_cond_destroy(&wp->cond);
    pthread_mutex_destroy(&wp->lock);
    free(wp);
}

/* Register a waiter (control client slot) on a wait point.
 * Returns true if registered, false if full. */
bool wait_point_register_waiter(lmux_wait_point_ext *wp, int slot) {
    if (!wp || slot < 0) return false;
    pthread_mutex_lock(&wp->lock);
    if (wp->nwaiters >= LMUX_WAIT_MAX_WAITERS) {
        pthread_mutex_unlock(&wp->lock);
        return false;
    }
    wp->waiters[wp->nwaiters++] = slot;
    pthread_mutex_unlock(&wp->lock);
    return true;
}

/* Unregister a waiter (e.g., on client disconnect) */
void wait_point_unregister_waiter(lmux_wait_point_ext *wp, int slot) {
    if (!wp || slot < 0) return;
    pthread_mutex_lock(&wp->lock);
    for (int i = 0; i < wp->nwaiters; i++) {
        if (wp->waiters[i] == slot) {
            memmove(&wp->waiters[i], &wp->waiters[i + 1],
                    (wp->nwaiters - i - 1) * sizeof(int));
            wp->nwaiters--;
            break;
        }
    }
    pthread_mutex_unlock(&wp->lock);
}

/* Wake all waiters on a wait point.
 * Returns the number of waiters woken. */
int wait_point_wake_all(lmux_wait_point_ext *wp) {
    if (!wp) return 0;
    pthread_mutex_lock(&wp->lock);
    int woken = wp->nwaiters;
    wp->signaled = true;
    wp->wake_count++;
    wp->nwaiters = 0;
    pthread_cond_broadcast(&wp->cond);
    pthread_mutex_unlock(&wp->lock);
    return woken;
}

/* Wait on a wait point with optional timeout (ms).
 * Returns 0 on wake, -1 on timeout, -2 on error. */
int wait_point_wait(lmux_wait_point_ext *wp, int timeout_ms) {
    if (!wp) return -2;
    pthread_mutex_lock(&wp->lock);
    int rc = 0;
    if (!wp->signaled) {
        if (timeout_ms < 0) {
            /* Infinite wait */
            rc = pthread_cond_wait(&wp->cond, &wp->lock);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += timeout_ms / 1000;
            ts.tv_nsec += (timeout_ms % 1000) * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            rc = pthread_cond_timedwait(&wp->cond, &wp->lock, &ts);
            if (rc == ETIMEDOUT) rc = -1;
        }
    }
    pthread_mutex_unlock(&wp->lock);
    return (rc == 0) ? 0 : rc;
}
/* Unregister a control client slot from all wait points in the app.
 * Called when a control client disconnects. */
void lmux_wait_points_unregister_slot(lmux_app *app, int slot) {
    if (!app || slot < 0) return;
    for (size_t i = 0; i < app->wait_points.len; i++) {
        lmux_wait_point_ext *wp = app->wait_points.items[i];
        wait_point_unregister_waiter(wp, slot);
    }
}

/* Map a wire name to an event, or -1 if unknown. */
int hook_event_from_name(const char *name) {
    if (!name) return -1;
    for (int i = 0; i < LMUX_HOOK__COUNT; i++)
        if (strcmp(name, HOOK_EVENT_NAMES[i]) == 0) return i;
    return -1;
}

/* Bounded registry: reject writes past LMUX_HOOKS_MAX rather than growing. */
lmux_hook_script *hook_add(lmux_app *app, int ev, const char *command) {
    if (!app || ev < 0 || !command) return NULL;
    if (app->hooks.len >= LMUX_HOOKS_MAX) {
        lmux_log(LMUX_LOG_ERROR, "hooks: registry full (%d), rejecting add",
                 LMUX_HOOKS_MAX);
        return NULL;
    }
    lmux_hook_script *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    h->id = app->next_hook_id++;
    h->event = (lmux_hook_event)ev;
    snprintf(h->command, sizeof h->command, "%s", command);
    vec_push(&app->hooks, h);
    return h;
}

bool hook_remove(lmux_app *app, int ev) {
    if (!app || ev < 0) return false;
    for (size_t i = 0; i < app->hooks.len; i++) {
        lmux_hook_script *h = app->hooks.items[i];
        if ((int)h->event == ev) {
            vec_remove(&app->hooks, i);
            free(h);
            return true;
        }
    }
    return false;
}

void hooks_free_all(lmux_app *app) {
    for (size_t i = 0; i < app->hooks.len; i++) free(app->hooks.items[i]);
    free(app->hooks.items);
    app->hooks.items = NULL;
    app->hooks.len = 0;
}

/* ========================================================================= */
/* Extended Hook Registry (ISS-0031)                                         */
/* ========================================================================= */

/* Hook names */
static const char *const HOOK_NAMES[] = {
    /* Core hooks */
    "session-created",
    "session-closed",
    "session-renamed",
    "window-created",
    "window-closed",
    "window-renamed",
    "pane-created",
    "pane-closed",
    "pane-focused",
    "pane-died",
    "pane-exited",
    /* After-* hooks */
    "after-session-created",
    "after-window-created",
    "after-pane-created",
    "after-pane-closed",
    "after-attach",
    "after-detach",
    "after-split",
    "after-resize",
    "after-sync-panes-changed",
    "after-window-size-changed",
    /* Monitor hooks */
    "monitor-activity",
    "monitor-bell",
    "monitor-silence",
    /* Command error hook (ISS-0036) */
    "command-error",
    NULL
};

/* Check if a hook name is valid */
static bool hook_name_valid(const char *name) {
    if (!name) return false;
    for (int i = 0; HOOK_NAMES[i]; i++) {
        if (strcmp(name, HOOK_NAMES[i]) == 0) return true;
    }
    return false;
}

/* Determine default scope for a hook name */
static lmux_hook_scope hook_default_scope(const char *name) {
    if (!name) return LMUX_HOOK_SCOPE_SERVER;
    if (strncmp(name, "session-", 8) == 0) return LMUX_HOOK_SCOPE_SESSION;
    if (strncmp(name, "window-", 7) == 0) return LMUX_HOOK_SCOPE_WINDOW;
    if (strncmp(name, "pane-", 5) == 0) return LMUX_HOOK_SCOPE_PANE;
    if (strncmp(name, "after-session-", 14) == 0) return LMUX_HOOK_SCOPE_SESSION;
    if (strncmp(name, "after-window-", 13) == 0) return LMUX_HOOK_SCOPE_WINDOW;
    if (strncmp(name, "after-pane-", 11) == 0) return LMUX_HOOK_SCOPE_PANE;
    if (strncmp(name, "after-", 6) == 0) return LMUX_HOOK_SCOPE_SERVER;
    if (strncmp(name, "monitor-", 8) == 0) return LMUX_HOOK_SCOPE_PANE;
    return LMUX_HOOK_SCOPE_SERVER;
}

/* Fire a hook: execute command + emit control notification */
static void hook_fire(lmux_app *app, const char *name, lmux_hook_scope scope,
                      lmux_id target_id, const char *command) {
    if (!app || !name || !command || !command[0]) return;
    
    lmux_log(LMUX_LOG_DEBUG, "hook_fire: name=%s, target_id=%u, scope=%d, command=%s", name, (unsigned)target_id, scope, command);
    
    /* Emit control notification: %hook-fired <hook-name> <scope> <target-id> <command> */
    char scope_str[16];
    switch (scope) {
        case LMUX_HOOK_SCOPE_SERVER:  snprintf(scope_str, sizeof scope_str, "server"); break;
        case LMUX_HOOK_SCOPE_SESSION: snprintf(scope_str, sizeof scope_str, "session"); break;
        case LMUX_HOOK_SCOPE_WINDOW:  snprintf(scope_str, sizeof scope_str, "window"); break;
        case LMUX_HOOK_SCOPE_PANE:    snprintf(scope_str, sizeof scope_str, "pane"); break;
    }
    
    char line[1024];
    snprintf(line, sizeof line, "%%hook-fired %s %s %u %s",
             name, scope_str, (unsigned)target_id, command);
    control_emit("hook", line);
    
    /* Also push to event queue for internal consumers */
    char event_json[1024];
    snprintf(event_json, sizeof event_json,
             "\"event\":\"hook-fired\",\"hook\":\"%s\",\"scope\":\"%s\",\"target_id\":%u,\"command\":\"%s\"",
             lmux_json_esc(name), scope_str, (unsigned)target_id, lmux_json_esc(command));
    lmux_event_push(app, "hook-fired", "hook", "%s", event_json);
}

/* Find matching hooks and fire them */
static void hook_dispatch(lmux_app *app, const char *name,
                          lmux_hook_scope scope, lmux_id target_id) {
    if (!app || !name) return;

    for (size_t i = 0; i < app->hooks.len; i++) {
        lmux_hook_ext *h = app->hooks.items[i];
        if (!h->enabled) continue;
        if (strcmp(h->name, name) != 0) continue;

        /* Check scope match */
        if (h->scope != scope) continue;

        /* Check target match (0 = global, matches any) */
        if (h->target_id != 0 && h->target_id != target_id) continue;

        /* Fire the hook */
        hook_fire(app, name, scope, target_id, h->command);
    }
}

/* Dispatch hook with default scope based on name */
void hook_dispatch_simple(lmux_app *app, const char *name, lmux_id target_id) {
    if (!app || !name) return;
    lmux_hook_scope scope = hook_default_scope(name);
    hook_dispatch(app, name, scope, target_id);
}

/* Hook registry API */
int lmux_hook_add(lmux_app *app, const char *name, const char *command) {
    return lmux_hook_add_scoped(app, name, hook_default_scope(name), 0, command);
}

int lmux_hook_add_scoped(lmux_app *app, const char *name, lmux_hook_scope scope,
                          lmux_id target_id, const char *command) {
    if (!app || !name || !command) return -1;
    if (!hook_name_valid(name)) return -1;
    if (app->hooks.len >= LMUX_HOOK_EXT_MAX) {
        lmux_log(LMUX_LOG_ERROR, "hooks: registry full (%d), rejecting add",
                 LMUX_HOOK_EXT_MAX);
        return -1;
    }
    
    lmux_hook_ext *h = calloc(1, sizeof *h);
    if (!h) return -1;
    h->id = app->next_hook_id++;
    snprintf(h->name, sizeof h->name, "%s", name);
    h->scope = scope;
    h->target_id = target_id;
    snprintf(h->command, sizeof h->command, "%s", command);
    h->enabled = true;
    vec_push(&app->hooks, h);
    return 0;
}

bool lmux_hook_remove(lmux_app *app, const char *name) {
    if (!app || !name) return false;
    for (size_t i = 0; i < app->hooks.len; i++) {
        lmux_hook_ext *h = app->hooks.items[i];
        if (strcmp(h->name, name) == 0 && h->target_id == 0) {
            vec_remove(&app->hooks, i);
            free(h);
            return true;
        }
    }
    return false;
}

bool lmux_hook_remove_by_id(lmux_app *app, lmux_id hook_id) {
    if (!app || hook_id == 0) return false;
    for (size_t i = 0; i < app->hooks.len; i++) {
        lmux_hook_ext *h = app->hooks.items[i];
        if (h->id == hook_id) {
            vec_remove(&app->hooks, i);
            free(h);
            return true;
        }
    }
    return false;
}

bool lmux_hook_set_enabled(lmux_app *app, const char *name, bool enabled) {
    if (!app || !name) return false;
    for (size_t i = 0; i < app->hooks.len; i++) {
        lmux_hook_ext *h = app->hooks.items[i];
        if (strcmp(h->name, name) == 0 && h->target_id == 0) {
            h->enabled = enabled;
            return true;
        }
    }
    return false;
}

size_t lmux_hook_count(lmux_app *app) {
    if (!app) return 0;
    return app->hooks.len;
}

const lmux_hook *lmux_hook_at(lmux_app *app, size_t index) {
    if (!app || index >= app->hooks.len) return NULL;
    lmux_hook_ext *h = app->hooks.items[index];
    /* Convert to public lmux_hook struct (same layout) */
    return (const lmux_hook *)h;
}

const lmux_hook *lmux_hook_find(lmux_app *app, const char *name) {
    if (!app || !name) return NULL;
    for (size_t i = 0; i < app->hooks.len; i++) {
        lmux_hook_ext *h = app->hooks.items[i];
        if (strcmp(h->name, name) == 0) {
            return (const lmux_hook *)h;
        }
    }
    return NULL;
}
