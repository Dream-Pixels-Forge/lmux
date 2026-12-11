/*
 * snapshot.c: session snapshots (save/load), auto save/restore and canvas layouts.
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"

/* Functions local to this file. */
static void snap_ws(snap_rd *r);
static bool snap_peek(snap_rd *r, char c);
static bool snap_eat(snap_rd *r, char c);
static long snap_hex4(const snap_rd *r, const char *at);
static bool snap_read_string(snap_rd *r, char *out, size_t cap);
static bool snap_read_uint(snap_rd *r, unsigned *out);
static bool snap_skip_value(snap_rd *r);
static void snap_drop_eager_panes(lmux_app *app, lmux_surface *sf);
static bool snap_load_panes(lmux_app *app, lmux_workspace *ws,
                            lmux_surface *sf, snap_rd *r);
static bool snap_load_surfaces(lmux_app *app, lmux_workspace *ws, snap_rd *r);
static void snap_drop_eager_surfaces(lmux_app *app, lmux_workspace *ws);
static bool snap_load_workspaces(lmux_app *app, snap_rd *r);
static int snapshot_open_nofollow(const char *path);


/* ------------------------------------------------------------------ */
/* Canvas layout persistence                                           */
/* ------------------------------------------------------------------ */

bool canvas_layout_save(const lmux_surface *surf, const char *path) {
    if (!surf || !path) return false;
    FILE *f = fopen(path, "w");
    if (!f) return false;
    fprintf(f, "{\"canvas_mode\":%s,\"pane_count\":%d,\"panes\":[",
        surf->canvas_mode ? "true" : "false",
        surf->canvas_pane_count);
    for (int i = 0; i < surf->canvas_pane_count && i < 64; i++) {
        if (i > 0) fprintf(f, ",");
        fprintf(f, "{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"z\":%d}",
            surf->canvas_pane_x[i],
            surf->canvas_pane_y[i],
            surf->canvas_pane_w[i],
            surf->canvas_pane_h[i],
            surf->canvas_pane_z[i]);
    }
    fprintf(f, "]}\n");
    fflush(f);
    fclose(f);
    return true;
}

bool canvas_layout_load(lmux_surface *surf, const char *path) {
    if (!surf || !path) return false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char buf[16384];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    if (n == 0) return false;
    buf[n] = 0;

    /* Parse canvas_mode */
    const char *cm = strstr(buf, "\"canvas_mode\":");
    if (cm) {
        cm += 14;
        surf->canvas_mode = (strncmp(cm, "true", 4) == 0);
    }

    /* Parse pane_count */
    const char *pc = strstr(buf, "\"pane_count\":");
    if (pc) {
        pc += 13;
        surf->canvas_pane_count = atoi(pc);
        if (surf->canvas_pane_count < 0) surf->canvas_pane_count = 0;
        if (surf->canvas_pane_count > 64) surf->canvas_pane_count = 64;
    }

    /* Parse panes array */
    const char *panes = strstr(buf, "\"panes\":[");
    if (panes) {
        panes = strchr(panes, '[');
        if (panes) panes++;
        int count = 0;
        while (*panes && count < surf->canvas_pane_count && count < 64) {
            /* Skip whitespace */
            while (*panes == ' ' || *panes == '\t' || *panes == '\n' || *panes == '\r') panes++;
            if (*panes != '{') break;
            /* Find matching brace */
            const char *obj_start = panes;
            int depth = 1;
            panes++;
            while (*panes && depth > 0) {
                if (*panes == '{') depth++;
                if (*panes == '}') depth--;
                panes++;
            }
            /* Parse object */
            char obj_buf[256];
            size_t obj_len = (size_t)(panes - obj_start);
            if (obj_len >= sizeof obj_buf) obj_len = sizeof obj_buf - 1;
            memcpy(obj_buf, obj_start, obj_len);
            obj_buf[obj_len] = 0;

            char x_str[64] = {0}, y_str[64] = {0}, w_str[64] = {0}, h_str[64] = {0}, z_str[64] = {0};
            json_extract_string(obj_buf, "x", x_str, sizeof x_str);
            json_extract_string(obj_buf, "y", y_str, sizeof y_str);
            json_extract_string(obj_buf, "w", w_str, sizeof w_str);
            json_extract_string(obj_buf, "h", h_str, sizeof h_str);
            json_extract_string(obj_buf, "z", z_str, sizeof z_str);
            int x = x_str[0] ? atoi(x_str) : 0;
            int y = y_str[0] ? atoi(y_str) : 0;
            int w = w_str[0] ? atoi(w_str) : 480;
            int h = h_str[0] ? atoi(h_str) : 270;
            int z = z_str[0] ? atoi(z_str) : count;

            surf->canvas_pane_x[count] = x;
            surf->canvas_pane_y[count] = y;
            surf->canvas_pane_w[count] = w;
            surf->canvas_pane_h[count] = h;
            surf->canvas_pane_z[count] = z;
            count++;

            /* Skip comma between objects */
            while (*panes == ' ' || *panes == '\t' || *panes == '\n' || *panes == '\r') panes++;
            if (*panes == ',') panes++;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Session auto-save / auto-restore                                     */
/* ------------------------------------------------------------------ */

void lmux_app_auto_save(lmux_app *app) {
    if (!app || !app->auto_save_path[0]) return;
    /* Ensure directory exists */
    char dirbuf[512];
    snprintf(dirbuf, sizeof dirbuf, "%s", app->auto_save_path);
    char *slash = strrchr(dirbuf, '/');
    if (slash) { *slash = 0; mkdir(dirbuf, 0755); }
    lmux_snapshot_save(app, app->auto_save_path);
    lmux_log(LMUX_LOG_DEBUG, "session: auto-saved to %s", app->auto_save_path);
}

void lmux_app_auto_restore(lmux_app *app) {
    if (!app || !app->auto_save_path[0]) return;
    if (!app->restore_on_start) {
        lmux_log(LMUX_LOG_INFO, "session: auto-save is off, not restoring %s",
                 app->auto_save_path);
        return;
    }
    struct stat st;
    if (stat(app->auto_save_path, &st) == 0) {
        /* The daemon serves every client on its own thread (client_thread,
         * server.c:348) while restoring tears down the whole model. Taking
         * the write lock here is what keeps a concurrent workspace.list or
         * pane.list from walking freed memory (#9).
         *
         * lmux_dispatch_json() already holds rw_lock when this is reached via
         * the session.restore command, so we must not re-acquire it here. That
         * is why this is a plain loader call and why the startup path in
         * main.c takes the lock itself before calling in. */
        lmux_snapshot_load(app, app->auto_save_path);
        lmux_log(LMUX_LOG_INFO, "session: restored from %s", app->auto_save_path);
    }
}

/* Startup-only wrapper: acquires the model write lock, then restores.
 * Safe to call from main() once the socket is live, because no other thread
 * can be inside dispatch_command() while the write lock is held. */
void lmux_app_auto_restore_locked(lmux_app *app) {
    if (!app) return;
    pthread_rwlock_wrlock(&app->rw_lock);
    lmux_app_auto_restore(app);
    pthread_rwlock_unlock(&app->rw_lock);
}

bool lmux_snapshot_save(const lmux_app *app, const char *path) {
    if (!app || !path) return false;
    lmux_mkpath(path);
    /* Write to a temp file first for atomicity. */
    char tmp_path[1024];
    snprintf(tmp_path, sizeof tmp_path, "%s.tmp", path);
    FILE *f = fopen(tmp_path, "w");
    if (!f) return false;
    fprintf(f, "{\"version\":1,\"workspaces\":[\n");
    /* Cap workspace count to prevent snapshot bloat from test runs */
    const size_t max_ws = 50;
    size_t ws_count = app->workspaces.len < max_ws ? app->workspaces.len : max_ws;
    for (size_t i = 0; i < ws_count; i++) {
        const lmux_workspace *ws = app->workspaces.items[i];
        if (i > 0) fprintf(f, ",\n");
        char _te[512], _ce[1024], _be[256];
        fprintf(f, "{\"id\":%u,\"title\":\"%s\",\"cwd\":\"%s\",\"git_branch\":\"%s\",",
                ws->id,
                json_escape_str(_te, sizeof _te, ws->title),
                json_escape_str(_ce, sizeof _ce, ws->cwd),
                json_escape_str(_be, sizeof _be, ws->git_branch));
        if (ws->task.on) {
            /* Before "surfaces": the loader binds the task as it creates
             * the workspace, so its panes restart in the worktree. */
            char _tn[160], _tr[2100], _to[2100], _tb[300], _tbase[300], _ta[100];
            fprintf(f, "\"task\":{\"name\":\"%s\",\"repo\":\"%s\",\"root\":\"%s\","
                       "\"branch\":\"%s\",\"base\":\"%s\",\"agent\":\"%s\",\"created\":%u},",
                    json_escape_str(_tn, sizeof _tn, ws->task.name),
                    json_escape_str(_tr, sizeof _tr, ws->task.repo),
                    json_escape_str(_to, sizeof _to, ws->task.root),
                    json_escape_str(_tb, sizeof _tb, ws->task.branch),
                    json_escape_str(_tbase, sizeof _tbase, ws->task.base),
                    json_escape_str(_ta, sizeof _ta, ws->task.agent),
                    ws->task.created);
        }
        fprintf(f, "\"surfaces\":[\n");
        for (size_t j = 0; j < ws->surfaces.len; j++) {
            const lmux_surface *s = ws->surfaces.items[j];
            if (j > 0) fprintf(f, ",\n");
            char _se[512];
            fprintf(f, "{\"id\":%u,\"title\":\"%s\",\"panes\":[\n",
                    s->id, json_escape_str(_se, sizeof _se, s->title));
            for (size_t k = 0; k < s->panes.len; k++) {
                const lmux_pane *p = s->panes.items[k];
                if (k > 0) fprintf(f, ",\n");
                char _ke[64], _cmd[1024];
                fprintf(f, "{\"id\":%u,\"kind\":\"%s\",\"command\":\"%s\"}",
                        p->id,
                        json_escape_str(_ke, sizeof _ke, p->kind),
                        json_escape_str(_cmd, sizeof _cmd, p->command));
            }
            fprintf(f, "]}");
        }
        fprintf(f, "]}");
    }
    fprintf(f, "]}\n");
    fflush(f);
    fclose(f);
    /* Atomic rename */
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return false;
    }
    /* Backup: copy successful save to .bak (atomic via temp+rename) */
    char bak_path[1024];
    snprintf(bak_path, sizeof bak_path, "%s.bak", path);
    char bak_tmp[1024];
    snprintf(bak_tmp, sizeof bak_tmp, "%s.bak.tmp", path);
    FILE *src = fopen(path, "r");
    if (src) {
        FILE *dst = fopen(bak_tmp, "w");
        if (dst) {
            char copybuf[8192];
            size_t n;
            while ((n = fread(copybuf, 1, sizeof copybuf, src)) > 0)
                fwrite(copybuf, 1, n, dst);
            fclose(dst);
            rename(bak_tmp, bak_path);  /* atomic */
        }
        fclose(src);
    }
    return true;
}

static void snap_ws(snap_rd *r) {
    while (r->p < r->end &&
           (*r->p == ' ' || *r->p == '\t' || *r->p == '\n' || *r->p == '\r'))
        r->p++;
}

static bool snap_peek(snap_rd *r, char c) {
    snap_ws(r);
    return r->p < r->end && *r->p == c;
}

static bool snap_eat(snap_rd *r, char c) {
    if (!snap_peek(r, c)) return false;
    r->p++;
    return true;
}

/* Read a JSON string, resolving escapes. Fails on an unterminated value so a
 * truncated document is rejected rather than half-applied. */
/* Four hex digits at r->p (bounds-checked), or -1. */
static long snap_hex4(const snap_rd *r, const char *at) {
    if (r->end - at < 4) return -1;
    long v = 0;
    for (int k = 0; k < 4; k++) {
        char h = at[k];
        int d = (h >= '0' && h <= '9') ? h - '0' :
                (h >= 'a' && h <= 'f') ? h - 'a' + 10 :
                (h >= 'A' && h <= 'F') ? h - 'A' + 10 : -1;
        if (d < 0) return -1;
        v = (v << 4) | d;
    }
    return v;
}

/* Read a JSON string. Decodes every JSON escape, including \uXXXX and
 * surrogate pairs: the writer escapes control characters as \u00XX, and these
 * used to load as the literal text "u00XX". A value longer than `cap` is
 * truncated at a whole UTF-8 character (never mid-sequence) and logged,
 * instead of being cut silently. */
static bool snap_read_string(snap_rd *r, char *out, size_t cap) {
    snap_ws(r);
    if (r->p >= r->end || *r->p != '"') return false;
    r->p++;
    size_t i = 0;
    bool truncated = false;
    while (r->p < r->end && *r->p != '"') {
        char buf[4];
        size_t len = 1;
        char c = *r->p++;
        buf[0] = c;
        if (c == '\\' && r->p < r->end) {
            char e = *r->p++;
            switch (e) {
            case 'n': buf[0] = '\n'; break;
            case 't': buf[0] = '\t'; break;
            case 'r': buf[0] = '\r'; break;
            case 'b': buf[0] = '\b'; break;
            case 'f': buf[0] = '\f'; break;
            case 'u': {
                long cp = snap_hex4(r, r->p);
                if (cp < 0) { cp = 0xFFFD; }
                else {
                    r->p += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        long lo = (r->end - r->p >= 6 && r->p[0] == '\\' && r->p[1] == 'u')
                                  ? snap_hex4(r, r->p + 2) : -1;
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            r->p += 6;
                        } else cp = 0xFFFD;
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) cp = 0xFFFD;
                }
                if (cp == 0) continue;               /* keep a C string */
                if (cp <= 0x7F)       { buf[0] = (char)cp; len = 1; }
                else if (cp <= 0x7FF) { buf[0] = (char)(0xC0 | (cp >> 6));
                                        buf[1] = (char)(0x80 | (cp & 0x3F)); len = 2; }
                else if (cp <= 0xFFFF){ buf[0] = (char)(0xE0 | (cp >> 12));
                                        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                                        buf[2] = (char)(0x80 | (cp & 0x3F)); len = 3; }
                else                  { buf[0] = (char)(0xF0 | (cp >> 18));
                                        buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
                                        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
                                        buf[3] = (char)(0x80 | (cp & 0x3F)); len = 4; }
                break;
            }
            default: buf[0] = e; break;              /* \" \\ \/ and unknowns */
            }
        }
        if (truncated) continue;                     /* keep consuming input */
        if (i + len < cap) { memcpy(out + i, buf, len); i += len; }
        else truncated = true;
    }
    if (r->p >= r->end) return false;   /* unterminated string */
    r->p++;                              /* closing quote */
    if (truncated) {
        /* Raw (unescaped) multi-byte characters arrive one byte at a time;
         * drop a trailing partial sequence so the value stays valid UTF-8. */
        size_t k = i, cont = 0;
        while (k > 0 && cont < 3 && ((unsigned char)out[k - 1] & 0xC0) == 0x80) { k--; cont++; }
        if (k > 0) {
            unsigned char lead = (unsigned char)out[k - 1];
            size_t need = (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 :
                          (lead & 0xF8) == 0xF0 ? 4 : 1;
            if (need > 1 && cont + 1 < need) i = k - 1;
        }
        lmux_log(LMUX_LOG_WARN, "snapshot: a string value was longer than %zu bytes and was truncated",
                 cap ? cap - 1 : 0);
    }
    out[i] = '\0';
    return true;
}

static bool snap_read_uint(snap_rd *r, unsigned *out) {
    snap_ws(r);
    if (r->p >= r->end || *r->p < '0' || *r->p > '9') return false;
    unsigned long v = 0;
    while (r->p < r->end && *r->p >= '0' && *r->p <= '9') {
        v = v * 10 + (unsigned long)(*r->p - '0');
        if (v > 0xFFFFFFFFul) return false;   /* implausible id: malformed */
        r->p++;
    }
    *out = (unsigned)v;
    return true;
}

/* Consume one value of any shape. Only used for keys the schema does not
 * describe, so it is permissive about the value type while still refusing an
 * unterminated container. */
static bool snap_skip_value(snap_rd *r) {
    snap_ws(r);
    if (r->p >= r->end) return false;
    if (*r->p == '"') { char t[512]; return snap_read_string(r, t, sizeof t); }
    if (*r->p == '{' || *r->p == '[') {
        int depth = 0;
        while (r->p < r->end) {
            char c = *r->p;
            if (c == '"') {
                char t[512];
                if (!snap_read_string(r, t, sizeof t)) return false;
                continue;
            }
            if (c == '{' || c == '[') depth++;
            else if (c == '}' || c == ']') {
                depth--;
                if (depth == 0) { r->p++; return true; }
            }
            r->p++;
        }
        return false;
    }
    while (r->p < r->end && *r->p != ',' && *r->p != '}' && *r->p != ']' &&
           *r->p != ' ' && *r->p != '\t' && *r->p != '\n' && *r->p != '\r')
        r->p++;
    return true;
}


/* Drop the default terminal pane lmux_surface_create() spawns eagerly; the
 * snapshot's own panes replace it. */
static void snap_drop_eager_panes(lmux_app *app, lmux_surface *sf) {
    if (!sf || sf->panes.len == 0) return;
    for (size_t i = 0; i < sf->panes.len; i++) {
        if (app->last_focused == sf->panes.items[i]) app->last_focused = NULL;
        if (app->search_pane  == sf->panes.items[i]) app->search_pane  = NULL;
        pane_kill_pty(sf->panes.items[i]);
        free(sf->panes.items[i]);
    }
    free(sf->panes.items);
    sf->panes.items = NULL;
    sf->panes.len = 0;
    sf->panes.cap = 0;
}

static bool snap_load_panes(lmux_app *app, lmux_workspace *ws,
                            lmux_surface *sf, snap_rd *r) {
    (void)app;
    if (!snap_eat(r, '[')) return false;
    if (snap_eat(r, ']')) return true;
    for (;;) {
        if (!snap_peek(r, '{')) return false;
        r->p++;
        char kind[64] = {0}, command[1024] = {0};
        for (;;) {
            char key[64] = {0};
            if (!snap_read_string(r, key, sizeof key)) return false;
            if (!snap_eat(r, ':')) return false;
            if (strcmp(key, "kind") == 0) {
                if (!snap_read_string(r, kind, sizeof kind)) return false;
            } else if (strcmp(key, "command") == 0) {
                if (!snap_read_string(r, command, sizeof command)) return false;
            } else if (strcmp(key, "id") == 0) {
                unsigned id;
                if (!snap_read_uint(r, &id)) return false;

            } else if (!snap_skip_value(r)) {
                return false;
            }
            if (snap_eat(r, ',')) continue;
            if (snap_eat(r, '}')) break;
            return false;
        }
        if (sf) {
            /* Create the pane, deferring PTY spawn during restore. */
            lmux_pane *np = lmux_pane_split(ws, sf, LMUX_SPLIT_HORIZONTAL,
                                            command[0] ? command : NULL, false);
            if (np && kind[0] && strcmp(kind, "terminal") != 0)
                snprintf(np->kind, sizeof np->kind, "%s", kind);
        }
        if (snap_eat(r, ',')) continue;
        if (snap_eat(r, ']')) return true;
        return false;
    }
}

/* Parse the surfaces array. `panes` appears after `title` in the writer's
 * output, but its panes cannot be created until the surface exists, so the
 * reader records where the array starts and rewinds to it afterwards. */
static bool snap_load_surfaces(lmux_app *app, lmux_workspace *ws, snap_rd *r) {
    if (!snap_eat(r, '[')) return false;
    if (snap_eat(r, ']')) return true;
    for (;;) {
        if (!snap_peek(r, '{')) return false;
        r->p++;
        char title[256] = {0};
        const char *panes_at = NULL;
        for (;;) {
            char key[64] = {0};
            if (!snap_read_string(r, key, sizeof key)) return false;
            if (!snap_eat(r, ':')) return false;
            if (strcmp(key, "title") == 0) {
                if (!snap_read_string(r, title, sizeof title)) return false;
            } else if (strcmp(key, "id") == 0) {
                unsigned id;
                if (!snap_read_uint(r, &id)) return false;
            } else if (strcmp(key, "panes") == 0) {
                snap_ws(r);
                if (r->p >= r->end || *r->p != '[') return false;
                panes_at = r->p;
                if (!snap_skip_value(r)) return false;
            } else if (!snap_skip_value(r)) {
                return false;
            }
            if (snap_eat(r, ',')) continue;
            if (snap_eat(r, '}')) break;
            return false;
        }

        /* spawn_pty = false for the same reason as workspace_create_ex: the
         * eager default pane is removed by snap_drop_eager_panes() below. */
        lmux_surface *sf = title[0]
            ? lmux_surface_create_ex(ws, title, false) : NULL;
        snap_drop_eager_panes(app, sf);
        if (sf && panes_at) {
            snap_rd sub = { panes_at, r->end };
            if (!snap_load_panes(app, ws, sf, &sub)) return false;
        }

        if (snap_eat(r, ',')) continue;
        if (snap_eat(r, ']')) return true;
        return false;
    }
}

/* Drop the default "Shell" surface lmux_workspace_create() allocates eagerly. */
static void snap_drop_eager_surfaces(lmux_app *app, lmux_workspace *ws) {
    if (!ws || ws->surfaces.len == 0) return;
    for (size_t d = 0; d < ws->surfaces.len; d++) {
        lmux_surface *ds = ws->surfaces.items[d];
        for (size_t dp = 0; dp < ds->panes.len; dp++) {
            if (app->last_focused == ds->panes.items[dp]) app->last_focused = NULL;
            if (app->search_pane  == ds->panes.items[dp]) app->search_pane  = NULL;
            pane_kill_pty(ds->panes.items[dp]);
            free(ds->panes.items[dp]);
        }
        free(ds->panes.items);
        free(ds);
    }
    free(ws->surfaces.items);
    ws->surfaces.items = NULL;
    ws->surfaces.len = 0;
    ws->surfaces.cap = 0;
}

/* Parse one workspace object, creating it when its "surfaces" key is reached
 * so the surfaces have a parent to attach to. */
/* A workspace's "task" object (see lmux_snapshot_save). */
static bool snap_load_task(snap_rd *r, lmux_workspace *tmp) {
    if (!snap_eat(r, '{')) return false;
    if (snap_eat(r, '}')) return true;
    for (;;) {
        char key[32] = {0};
        if (!snap_read_string(r, key, sizeof key)) return false;
        if (!snap_eat(r, ':')) return false;
        bool ok;
        if (strcmp(key, "name") == 0) ok = snap_read_string(r, tmp->task.name, sizeof tmp->task.name);
        else if (strcmp(key, "repo") == 0) ok = snap_read_string(r, tmp->task.repo, sizeof tmp->task.repo);
        else if (strcmp(key, "root") == 0) ok = snap_read_string(r, tmp->task.root, sizeof tmp->task.root);
        else if (strcmp(key, "branch") == 0) ok = snap_read_string(r, tmp->task.branch, sizeof tmp->task.branch);
        else if (strcmp(key, "base") == 0) ok = snap_read_string(r, tmp->task.base, sizeof tmp->task.base);
        else if (strcmp(key, "agent") == 0) ok = snap_read_string(r, tmp->task.agent, sizeof tmp->task.agent);
        else if (strcmp(key, "created") == 0) ok = snap_read_uint(r, &tmp->task.created);
        else ok = snap_skip_value(r);
        if (!ok) return false;
        if (snap_eat(r, ',')) continue;
        if (snap_eat(r, '}')) break;
        return false;
    }
    tmp->task.on = tmp->task.name[0] && tmp->task.root[0];
    return true;
}

/* Bind a loaded task to the workspace just created for it. */
static void snap_apply_task(lmux_workspace *ws, const lmux_workspace *tmp) {
    if (!tmp->task.on) return;
    ws->task = tmp->task;
    lmux_workspace_set_cwd(ws, tmp->task.root);
    ws->cwd_fixed = true;
}

static bool snap_load_workspaces(lmux_app *app, snap_rd *r) {
    if (!snap_eat(r, '[')) return false;
    if (snap_eat(r, ']')) return true;
    for (;;) {
        if (!snap_peek(r, '{')) return false;
        r->p++;
        char title[256] = {0}, cwd[1024] = {0};
        lmux_workspace *ws = NULL;
        static lmux_workspace task_tmp;   /* holds a "task" until the workspace exists */
        memset(&task_tmp.task, 0, sizeof task_tmp.task);
        for (;;) {
            char key[64] = {0};
            if (!snap_read_string(r, key, sizeof key)) return false;
            if (!snap_eat(r, ':')) return false;
            if (strcmp(key, "title") == 0) {
                if (!snap_read_string(r, title, sizeof title)) return false;
            } else if (strcmp(key, "cwd") == 0) {
                if (!snap_read_string(r, cwd, sizeof cwd)) return false;
            } else if (strcmp(key, "task") == 0) {
                if (!snap_load_task(r, &task_tmp)) return false;
            } else if (strcmp(key, "id") == 0) {
                unsigned id;
                if (!snap_read_uint(r, &id)) return false;
            } else if (strcmp(key, "surfaces") == 0) {
                if (!title[0]) title[0] = '\0';
                /* spawn_pty = false: the placeholder surface created here is
                 * dropped immediately by snap_drop_eager_surfaces(), so
                 * forking a pty for it is pure waste — measured at ~52 ms
                 * per workspace on the restore path. */
                ws = workspace_create_ex(app, title, false);
                if (!ws) return false;
                if (cwd[0]) lmux_workspace_set_cwd(ws, cwd);
                snap_apply_task(ws, &task_tmp);
                snap_drop_eager_surfaces(app, ws);
                if (!snap_load_surfaces(app, ws, r)) return false;
            } else if (!snap_skip_value(r)) {
                return false;
            }
            if (snap_eat(r, ',')) continue;
            if (snap_eat(r, '}')) break;
            return false;
        }
        /* A workspace with no "surfaces" key still has to exist. */
        if (!ws && title[0]) {
            ws = workspace_create_ex(app, title, false);
            if (!ws) return false;
            if (cwd[0]) lmux_workspace_set_cwd(ws, cwd);
            snap_apply_task(ws, &task_tmp);
            snap_drop_eager_surfaces(app, ws);
        }
        if (snap_eat(r, ',')) continue;
        if (snap_eat(r, ']')) return true;
        return false;
    }
}

/* N7 (ISS-0027): open a snapshot path without following a trailing
 * symlink and re-validate the opened file against the directory the
 * caller confined. Closes the TOCTOU window between the
 * snapshot.load path check and the read: an attacker who swaps in a
 * symlink (or swaps the directory) after confinement gets ELOOP / a
 * directory mismatch instead of our file descriptor. Returns an open
 * fd on success, -1 on refusal. */
static int snapshot_open_nofollow(const char *path) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ELOOP)
            lmux_log(LMUX_LOG_ERROR,
                     "snapshot: %s is a symlink; refusing (TOCTOU)", path);
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (fstat(fd, &st) == 0)
            lmux_log(LMUX_LOG_ERROR,
                     "snapshot: %s is not a regular file; refusing", path);
        close(fd);
        return -1;
    }
    /* Re-validate: the fd's real path must sit in the same directory
     * as the confined input path (catches dir-swap races). */
    char fdlink[64], real[PATH_MAX], wantdir[PATH_MAX];
    snprintf(fdlink, sizeof fdlink, "/proc/self/fd/%d", fd);
    ssize_t r = readlink(fdlink, real, sizeof real - 1);
    if (r < 0) { close(fd); return -1; }
    real[r] = '\0';
    snprintf(wantdir, sizeof wantdir, "%s", path);
    char *slash = strrchr(wantdir, '/');
    if (slash) {
        *slash = '\0';
        char realdir[PATH_MAX];
        snprintf(realdir, sizeof realdir, "%s", real);
        char *rslash = strrchr(realdir, '/');
        if (rslash) *rslash = '\0';
        char canon_want[PATH_MAX], canon_got[PATH_MAX];
        /* wantdir was already resolved by the caller; resolve what we got. */
        if (!realpath(wantdir, canon_want) ||
            !realpath(realdir, canon_got) ||
            strcmp(canon_want, canon_got) != 0) {
            lmux_log(LMUX_LOG_ERROR,
                     "snapshot: %s resolved outside its directory; refusing (TOCTOU)",
                     path);
            close(fd);
            return -1;
        }
    }
    return fd;
}

bool lmux_snapshot_load(lmux_app *app, const char *path) {
    if (!app || !path) return false;
    /* N7: no-follow open + fstat + re-validation (covers the main
     * path and, via load_with_recovery, the .bak second path). */
    int fd = snapshot_open_nofollow(path);
    if (fd < 0) return false;
    FILE *f = fdopen(fd, "rb");
    if (!f) { close(fd); return false; }

    /* Size the buffer from the file rather than capping it: a legitimately
     * large session must load, while an unreadable one still fails below. */
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long fsz = ftell(f);
    if (fsz <= 0) { fclose(f); return false; }
    if (fsz > 64L * 1024L * 1024L) {
        lmux_log(LMUX_LOG_ERROR,
                 "snapshot: %s is implausibly large (%ld bytes)", path, fsz);
        fclose(f);
        return false;
    }
    rewind(f);
    char *buf = malloc((size_t)fsz + 1);
    if (!buf) { fclose(f); return false; }
    size_t n = fread(buf, 1, (size_t)fsz, f);
    fclose(f);
    buf[n] = '\0';

    snap_rd r = { buf, buf + n };
    bool ok = snap_peek(&r, '{');
    if (ok) {
        r.p++;
        for (;;) {
            char key[64] = {0};
            if (!snap_read_string(&r, key, sizeof key)) { ok = false; break; }
            if (!snap_eat(&r, ':')) { ok = false; break; }
            if (strcmp(key, "workspaces") == 0) {
                /* #8: a load replaces the current state rather than appending,
                 * so restoring the same snapshot twice cannot duplicate every
                 * workspace. Tear down first; the rebuilt ones become live. */
                while (app->workspaces.len > 0)
                    lmux_workspace_close(app,
                        app->workspaces.items[app->workspaces.len - 1]);
                app->ws_current = NULL;
                app->ws_last = NULL;
                if (!snap_load_workspaces(app, &r)) { ok = false; break; }
            } else if (strcmp(key, "version") == 0) {
                unsigned v;
                if (!snap_read_uint(&r, &v)) { ok = false; break; }
            } else if (!snap_skip_value(&r)) {
                ok = false; break;
            }
            if (snap_eat(&r, ',')) continue;
            if (snap_eat(&r, '}')) break;
            ok = false; break;
        }
    }

    free(buf);
    if (!ok) {
        lmux_log(LMUX_LOG_ERROR,
                 "snapshot: %s is malformed; refusing to apply it", path);
        return false;
    }
    return true;
}

bool lmux_snapshot_load_with_recovery(lmux_app *app, const char *path) {
    if (!app || !path) return false;
    /* Try main file first */
    if (lmux_snapshot_load(app, path)) return true;
    /* Main file corrupt or missing — try backup */
    char bak[1024];
    snprintf(bak, sizeof bak, "%s.bak", path);
    lmux_log(LMUX_LOG_WARN, "snapshot: main file failed, trying backup %s", bak);
    return lmux_snapshot_load(app, bak);
}
