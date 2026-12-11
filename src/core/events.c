/*
 * events.c: event queue and control-mode notifications.
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"

/* Functions local to this file. */
static void event_push_v(lmux_app *app, bool live, const char *name,
                         const char *category, const char *body_fmt, va_list ap_in);


void lmux_event_push(lmux_app *app, const char *name, const char *category, const char *body_fmt, ...) {
    va_list ap;
    va_start(ap, body_fmt);
    event_push_v(app, true, name, category, body_fmt, ap);
    va_end(ap);
}

void stream_event(lmux_app *app, const char *name, const char *category,
                         const char *body_fmt, ...) {
    va_list ap;
    va_start(ap, body_fmt);
    event_push_v(app, false, name, category, body_fmt, ap);
    va_end(ap);
}

static void event_push_v(lmux_app *app, bool live, const char *name,
                         const char *category, const char *body_fmt, va_list ap_in) {
    if (!app || !name) return;
    /* Hold event_lock from numbering to enqueueing so the replay ring is
     * strictly ordered by seq (lmux_event_next relies on it). */
    pthread_mutex_lock(&app->event_lock);
    app->event_seq++;
    uint64_t seq = app->event_seq;

    /* Build data part */
    char data[8192] = {0};
    if (body_fmt) {
        va_list ap;
        va_copy(ap, ap_in);
        int dn = vsnprintf(data, sizeof data, body_fmt, ap);
        va_end(ap);
        /* A body cut mid-escape is not JSON; say so instead of emitting a
         * line every subscriber would fail to parse. */
        if (dn < 0 || (size_t)dn >= sizeof data)
            snprintf(data, sizeof data, "\"truncated\":true");
    }

    /* ISO-8601 timestamp */
    char ts[32];
    time_t now = time(NULL);
    struct tm tm_buf;
    struct tm *tm = localtime_r(&now, &tm_buf);
    strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%S", tm);

    /* Build event JSON (single allocation for queue) */
    char event_json[sizeof data + 1024];   /* header is < 300 bytes */
    int n = snprintf(event_json, sizeof event_json,
        "{\"type\":\"event\",\"seq\":%llu,\"boot_id\":\"%s\","
        "\"name\":\"%s\",\"category\":\"%s\","
        "\"occurred_at\":\"%s\"",
        (unsigned long long)seq, app->boot_id,
        name, category, ts);
    if (data[0]) {
        n += snprintf(event_json + n, sizeof event_json - n,
            ",\"data\":{%s}", data);
    }
    snprintf(event_json + n, sizeof event_json - n, "}");

    /* M2 fix: single strdup for queue; replay gets its own copy only
     * because replay persists after queue items are freed. */
    char *ev = strdup(event_json);
    if (!ev) { pthread_mutex_unlock(&app->event_lock); return; }

    /* Collect disk writes to do outside the lock (C2 fix) */
    char *log_line = NULL;
    bool need_rotate = false;

    /* Push to live queue (bounded: the socket server streams from the
     * replay ring, so nothing may drain this queue in a daemon). */
    if (live) {
        if (app->event_queue.len >= LMUX_EVENT_REPLAY_MAX) {
            free(app->event_queue.items[0]);
            vec_remove(&app->event_queue, 0);
        }
        vec_push(&app->event_queue, ev);
    } else {
        free(ev);
    }
    /* Push to replay buffer */
    if (app->event_replay.len >= LMUX_EVENT_REPLAY_MAX) {
        free(app->event_replay.items[0]);
        vec_remove(&app->event_replay, 0);
    }
    vec_push(&app->event_replay, strdup(event_json));
    /* Prepare log write outside lock (C2 fix): just set a flag */
    if (app->event_log_fp) {
        log_line = strdup(event_json);
        /* L3 fix: track bytes incrementally instead of ftell */
        if (app->event_log_bytes > 16 * 1024 * 1024) {
            need_rotate = true;
        }
    }
    pthread_mutex_unlock(&app->event_lock);

    /* Disk I/O happens OUTSIDE event_lock (C2 fix) — but with proper synchronization */
    if (log_line) {
        if (need_rotate && app->event_log_fp) {
            fclose(app->event_log_fp);
            char old_path[520];
            snprintf(old_path, sizeof old_path, "%s.1", app->event_log_path);
            rename(app->event_log_path, old_path);
            app->event_log_fp = fopen(app->event_log_path, "a");
            app->event_log_bytes = 0;
        }
        if (app->event_log_fp) {
            int written = fprintf(app->event_log_fp, "%s\n", log_line);
            if (written > 0) {
                pthread_mutex_lock(&app->event_lock);
                app->event_log_bytes += written;
                pthread_mutex_unlock(&app->event_lock);
            }
            fflush(app->event_log_fp);
        }
        free(log_line);
    }
}

size_t lmux_events_pending(lmux_app *app) {
    if (!app) return 0;
    pthread_mutex_lock(&app->event_lock);
    size_t n = app->event_queue.len;
    pthread_mutex_unlock(&app->event_lock);
    return n;
}

char *lmux_event_pop(lmux_app *app) {
    if (!app || app->event_queue.len == 0) return NULL;
    pthread_mutex_lock(&app->event_lock);
    if (app->event_queue.len == 0) {
        pthread_mutex_unlock(&app->event_lock);
        return NULL;
    }
    char *ev = app->event_queue.items[0];
    vec_remove(&app->event_queue, 0);
    pthread_mutex_unlock(&app->event_lock);
    return ev;
}

/* ------------------------------------------------------------------ */
/* JSON dispatch                                                       */
/* ------------------------------------------------------------------ */


/* Flatten a string to a single control-protocol line fragment: CR/LF/TAB
 * become spaces, other C0 controls are dropped, output is truncated.
 * Control notifications are line-delimited, so a raw newline in a title
 * or pane echo would split/smuggle frames (same class as ISS-0025). */
void control_sanitize(char *out, size_t cap, const char *in) {
    if (!out || cap == 0) return;
    if (!in) { out[0] = 0; return; }
    size_t j = 0;
    for (const char *p = in; *p && j + 1 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\n' || c == '\r' || c == '\t') {
            out[j++] = ' ';
        } else if (c < 0x20) {
            continue;
        } else {
            out[j++] = (char)c;
        }
    }
    out[j] = 0;
}

/* Emit one pre-formatted control notification (ISS-0029). No-op when no
 * control client is attached; never blocks; safe under the dispatch lock. */
void control_emit(const char *cls, const char *line) {
    lmux_control_notify(cls, line);
}

/* Copy the first replay event with seq > *cursor into a new string and
 * advance *cursor. Every events subscriber keeps its own cursor, so all of
 * them see every event (the live queue hands each event to one reader). */
char *lmux_event_next(lmux_app *app, uint64_t *cursor) {
    if (!app || !cursor) return NULL;
    char *ev = NULL;
    pthread_mutex_lock(&app->event_lock);
    for (size_t i = 0; i < app->event_replay.len; i++) {
        const char *e = app->event_replay.items[i];
        const char *k = strstr(e, "\"seq\":");
        if (!k) continue;
        uint64_t seq = strtoull(k + 6, NULL, 10);
        if (seq > *cursor) {
            ev = strdup(e);
            *cursor = seq;
            break;
        }
    }
    pthread_mutex_unlock(&app->event_lock);
    return ev;
}
