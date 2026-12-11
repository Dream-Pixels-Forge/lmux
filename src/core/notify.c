/*
 * notify.c: notifications, notification rings and notification hooks.
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"

/* Functions local to this file. */
static void workspace_recompute_waiting(lmux_app *app, lmux_workspace *ws);


/* ------------------------------------------------------------------ */
/* Notifications                                                       */
/* ------------------------------------------------------------------ */

void lmux_notify(lmux_app *app, const char *text, bool waiting) {
    if (!app || !text) return;
    lmux_notification *n = calloc(1, sizeof *n);
    app->notify_seq++;
    n->seq = app->notify_seq;
    snprintf(n->text, sizeof n->text, "%s", text);
    n->waiting = waiting;
    n->created_at = time(NULL);
    n->workspace_id[0] = 0;
    vec_push(&app->notifications, n);
    lmux_log(LMUX_LOG_INFO, "notify: %s (waiting=%d)", text, waiting);
}

void lmux_workspace_notify(lmux_workspace *ws, const char *text, bool waiting) {
    if (!ws || !text) return;
    lmux_app *app = ws->app;
    lmux_notification *n = calloc(1, sizeof *n);
    app->notify_seq++;
    n->seq = app->notify_seq;
    snprintf(n->text, sizeof n->text, "%s", text);
    n->waiting = waiting;
    n->created_at = time(NULL);
    snprintf(n->workspace_id, sizeof n->workspace_id, "%u", ws->id);
    vec_push(&app->notifications, n);
    /* Update workspace metadata */
    snprintf(ws->last_notify, sizeof ws->last_notify, "%s", text);
    ws->unread  = true;
    ws->waiting = waiting;
    lmux_log(LMUX_LOG_INFO, "workspace_notify[%u]: %s (waiting=%d)",
             ws->id, text, waiting);
}

/* A notification raised for `ws` (or app-wide), optionally pinned to the
 * pane that raised it. Used by notification.create and by OSC 9/99/777
 * sequences an agent prints. `source` names where it came from ("api",
 * "osc") in the notification.created event. */
void lmux_pane_notify(lmux_app *app, lmux_pane *p, lmux_workspace *ws,
                      const char *text, bool waiting, const char *source) {
    if (!app || !text) return;
    if (!ws && p) ws = p->owner;
    if (ws) lmux_workspace_notify(ws, text, waiting);
    else    lmux_notify(app, text, waiting);
    lmux_notification *created = app->notifications.len
        ? app->notifications.items[app->notifications.len - 1] : NULL;
    if (created && p) created->pane_id = p->id;
    /* Desktop notification for waiting (agent-input-required) alerts */
    if (waiting) lmux_desktop_notify("lmux", text);
    lmux_event_push(app, "notification.created", "notification",
        "\"seq\":%llu,\"text\":\"%s\",\"waiting\":%s,"
        "\"workspace_id\":\"%s\",\"pane_id\":%u,\"source\":\"%s\"",
        (unsigned long long)app->notify_seq,
        lmux_json_esc(text),
        waiting ? "true" : "false",
        lmux_json_esc(created ? created->workspace_id : ""),
        created ? (unsigned)created->pane_id : 0u,
        lmux_json_esc(source ? source : ""));
}

size_t lmux_notification_count(lmux_app *app) {
    return app ? app->notifications.len : 0;
}

const lmux_notification *lmux_notification_at(lmux_app *app, size_t index) {
    if (!app || index >= app->notifications.len) return NULL;
    return app->notifications.items[index];
}

/* Recompute a workspace's waiting flag from ITS notifications only (it used
 * to scan every workspace, so one agent waiting kept all of them marked). */
static void workspace_recompute_waiting(lmux_app *app, lmux_workspace *ws) {
    char wid[32];
    snprintf(wid, sizeof wid, "%u", ws->id);
    bool any = false;
    for (size_t j = 0; j < app->notifications.len && !any; j++) {
        const lmux_notification *m = app->notifications.items[j];
        any = m->waiting && strcmp(m->workspace_id, wid) == 0;
    }
    ws->waiting = any;
}

void lmux_notification_mark_read(lmux_app *app, uint64_t seq) {
    if (!app) return;
    for (size_t i = 0; i < app->notifications.len; i++) {
        lmux_notification *n = app->notifications.items[i];
        if (n->seq == seq) {
            n->waiting = false;
            if (n->workspace_id[0]) {
                lmux_workspace *ws =
                    lmux_workspace_by_id(app, (lmux_id)atol(n->workspace_id));
                if (ws) {
                    ws->unread = false;
                    workspace_recompute_waiting(app, ws);
                }
            }
            return;
        }
    }
}

/* Mark every notification of one workspace read: what the GUI does when the
 * user opens that workspace (cmux clears its badge the same way). */
void workspace_mark_all_read(lmux_app *app, lmux_workspace *ws) {
    char wid[32];
    snprintf(wid, sizeof wid, "%u", ws->id);
    for (size_t i = 0; i < app->notifications.len; i++) {
        lmux_notification *n = app->notifications.items[i];
        if (strcmp(n->workspace_id, wid) == 0) n->waiting = false;
    }
    ws->unread = false;
    ws->waiting = false;
}

/* ------------------------------------------------------------------ */
/* Notification rings                                                  */
/* ------------------------------------------------------------------ */

bool lmux_notification_ring_add(lmux_app *app, lmux_id pane_id, const char *reason) {
    if (!app || !pane_id) return false;

    /* Check if ring already exists */
    for (size_t i = 0; i < app->notification_rings.len; i++) {
        lmux_notification_ring *r = app->notification_rings.items[i];
        if (r->pane_id == pane_id) {
            r->active = true;
            r->activated_at = time(NULL);
            if (reason) strncpy(r->reason, reason, sizeof(r->reason) - 1);
            return true;
        }
    }

    /* Create new ring */
    lmux_notification_ring *ring = calloc(1, sizeof(*ring));
    if (!ring) return false;
    ring->pane_id = pane_id;
    ring->active = true;
    ring->activated_at = time(NULL);
    if (reason) strncpy(ring->reason, reason, sizeof(ring->reason) - 1);

    if (app->notification_rings.len == app->notification_rings.cap) {
        app->notification_rings.cap = app->notification_rings.cap ? app->notification_rings.cap * 2 : VEC_GROW;
        app->notification_rings.items = realloc(app->notification_rings.items,
            app->notification_rings.cap * sizeof(void *));
    }
    app->notification_rings.items[app->notification_rings.len++] = ring;
    return true;
}

bool lmux_notification_ring_clear(lmux_app *app, lmux_id pane_id) {
    if (!app) return false;
    for (size_t i = 0; i < app->notification_rings.len; i++) {
        lmux_notification_ring *r = app->notification_rings.items[i];
        if (r->pane_id == pane_id) {
            r->active = false;
            return true;
        }
    }
    return false;
}

size_t lmux_notification_ring_count(lmux_app *app) {
    if (!app) return 0;
    size_t count = 0;
    for (size_t i = 0; i < app->notification_rings.len; i++) {
        if (((lmux_notification_ring *)app->notification_rings.items[i])->active) count++;
    }
    return count;
}

const lmux_notification_ring *lmux_notification_ring_at(lmux_app *app, size_t index) {
    if (!app || index >= app->notification_rings.len) return NULL;
    return app->notification_rings.items[index];
}

/* ------------------------------------------------------------------ */
/* Notification hooks                                                  */
/* ------------------------------------------------------------------ */

int lmux_notification_hook_add(lmux_app *app, const char *event, const char *filter,
                                const char *transform, const char *redirect) {
    if (!app || !event) return -1;

    /* Check if hook already exists for this event */
    for (size_t i = 0; i < app->notification_hooks.len; i++) {
        lmux_notification_hook *h = app->notification_hooks.items[i];
        if (strcmp(h->event, event) == 0) {
            /* Update existing hook */
            if (filter) strncpy(h->filter, filter, sizeof(h->filter) - 1);
            if (transform) strncpy(h->transform, transform, sizeof(h->transform) - 1);
            if (redirect) strncpy(h->redirect, redirect, sizeof(h->redirect) - 1);
            h->enabled = true;
            return (int)i;
        }
    }

    /* Create new hook */
    if (app->notification_hooks.len >= LMUX_MAX_HOOKS) return -1;

    lmux_notification_hook *hook = calloc(1, sizeof(*hook));
    if (!hook) return -1;
    strncpy(hook->event, event, sizeof(hook->event) - 1);
    if (filter) strncpy(hook->filter, filter, sizeof(hook->filter) - 1);
    if (transform) strncpy(hook->transform, transform, sizeof(hook->transform) - 1);
    if (redirect) strncpy(hook->redirect, redirect, sizeof(hook->redirect) - 1);
    hook->enabled = true;

    if (app->notification_hooks.len == app->notification_hooks.cap) {
        app->notification_hooks.cap = app->notification_hooks.cap ? app->notification_hooks.cap * 2 : VEC_GROW;
        app->notification_hooks.items = realloc(app->notification_hooks.items,
            app->notification_hooks.cap * sizeof(void *));
    }
    app->notification_hooks.items[app->notification_hooks.len++] = hook;
    return (int)(app->notification_hooks.len - 1);
}

bool lmux_notification_hook_remove(lmux_app *app, const char *event) {
    if (!app || !event) return false;
    for (size_t i = 0; i < app->notification_hooks.len; i++) {
        lmux_notification_hook *h = app->notification_hooks.items[i];
        if (strcmp(h->event, event) == 0) {
            h->enabled = false;
            return true;
        }
    }
    return false;
}

size_t lmux_notification_hook_count(lmux_app *app) {
    if (!app) return 0;
    return app->notification_hooks.len;
}

const lmux_notification_hook *lmux_notification_hook_at(lmux_app *app, size_t index) {
    if (!app || index >= app->notification_hooks.len) return NULL;
    return app->notification_hooks.items[index];
}

void lmux_desktop_notify(const char *title, const char *body) {
    if (!title || !body) return;
    pid_t pid = fork();
    if (pid == 0) {
        /* Child: exec notify-send */
        execlp("notify-send", "notify-send", title, body, (char *)NULL);
        _exit(1);
    }
    /* Parent: don't wait — fire and forget */
}
