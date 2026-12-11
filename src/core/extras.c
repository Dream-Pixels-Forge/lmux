/*
 * extras.c: file explorer, project naming, ssh sessions, feed panels, focus history, agents, browser stubs.
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"

/* Functions local to this file. */
static int file_compare_name(const void *a, const void *b);
static int file_compare_size(const void *a, const void *b);
static int file_compare_time(const void *a, const void *b);
static void naming_stat_ts(const char *path, bool *present,
                           struct timespec *ts);
static bool naming_fingerprint_eq(const naming_fingerprint *a,
                                  const naming_fingerprint *b);
static bool naming_find_dotgit(const char *cwd, char *gitpath, size_t cap);


/* Root directory browser.screenshot is confined to (#12). Kept under the
 * user's cache dir so a screenshot write can never reach a shell profile, an
 * autostart entry, or a systemd unit. */
void browser_screenshot_root(char *buf, size_t cap) {
    const char *xdg_cache = getenv("XDG_CACHE_HOME");
    if (xdg_cache && xdg_cache[0]) {
        snprintf(buf, cap, "%s/lmux/screenshots", xdg_cache);
        return;
    }
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(buf, cap, "%s/.cache/lmux/screenshots", home);
        return;
    }
    snprintf(buf, cap, "/tmp/lmux-screenshots-%ld", (long)getuid());
}

/* Scan a directory and populate the file explorer entries.
 * Returns the number of entries found. */
int file_explorer_scan_dir(lmux_file_explorer *fe, const char *path) {
    DIR *dir = opendir(path);
    if (!dir) return 0;

    fe->entry_count = 0;
    snprintf(fe->current_path, sizeof fe->current_path, "%s", path);

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && fe->entry_count < MAX_FILE_ENTRIES) {
        /* Skip . and .. */
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;

        lmux_file_entry *e = &fe->entries[fe->entry_count];
        snprintf(e->name, sizeof e->name, "%s", ent->d_name);

        /* Build full path */
        if (path[strlen(path) - 1] == '/')
            snprintf(e->path, sizeof e->path, "%s%s", path, ent->d_name);
        else
            snprintf(e->path, sizeof e->path, "%s/%s", path, ent->d_name);

        /* Stat for metadata */
        struct stat st;
        if (stat(e->path, &st) == 0) {
            e->is_dir = S_ISDIR(st.st_mode);
            e->size = (int64_t)st.st_size;
            e->mtime = st.st_mtime;
        } else {
            e->is_dir = false;
            e->size = 0;
            e->mtime = 0;
        }

        fe->entry_count++;
    }
    closedir(dir);
    return fe->entry_count;
}

/* Compare functions for qsort */
static int file_compare_name(const void *a, const void *b) {
    const lmux_file_entry *ea = a, *eb = b;
    /* Directories first */
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    return strcasecmp(ea->name, eb->name);
}

static int file_compare_size(const void *a, const void *b) {
    const lmux_file_entry *ea = a, *eb = b;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    if (ea->size < eb->size) return 1;
    if (ea->size > eb->size) return -1;
    return strcasecmp(ea->name, eb->name);
}

static int file_compare_time(const void *a, const void *b) {
    const lmux_file_entry *ea = a, *eb = b;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    if (ea->mtime < eb->mtime) return 1;
    if (ea->mtime > eb->mtime) return -1;
    return strcasecmp(ea->name, eb->name);
}

/* Apply sort to file explorer entries */
void file_explorer_apply_sort(lmux_file_explorer *fe) {
    if (fe->entry_count <= 1) return;
    switch (fe->sort_mode) {
        case FILE_SORT_SIZE:
            qsort(fe->entries, fe->entry_count, sizeof(lmux_file_entry), file_compare_size);
            break;
        case FILE_SORT_TIME:
            qsort(fe->entries, fe->entry_count, sizeof(lmux_file_entry), file_compare_time);
            break;
        case FILE_SORT_NAME:
        default:
            qsort(fe->entries, fe->entry_count, sizeof(lmux_file_entry), file_compare_name);
            break;
    }
}

/* Get count of visible entries (after filter) */
int file_explorer_entry_count(const lmux_file_explorer *fe) {
    if (!fe->filter[0]) return fe->entry_count;
    int count = 0;
    for (int i = 0; i < fe->entry_count; i++) {
        if (strcasestr(fe->entries[i].name, fe->filter))
            count++;
    }
    return count;
}

static void naming_stat_ts(const char *path, bool *present,
                           struct timespec *ts) {
    struct stat st;
    if (stat(path, &st) == 0) { *present = true; *ts = st.st_mtim; }
    else { *present = false; ts->tv_sec = 0; ts->tv_nsec = 0; }
}

static bool naming_fingerprint_eq(const naming_fingerprint *a,
                                  const naming_fingerprint *b) {
    return a->in_repo == b->in_repo &&
           a->head_known == b->head_known &&
           a->pkg_present == b->pkg_present &&
           a->head_mtime.tv_sec == b->head_mtime.tv_sec &&
           a->head_mtime.tv_nsec == b->head_mtime.tv_nsec &&
           a->pkg_mtime.tv_sec == b->pkg_mtime.tv_sec &&
           a->pkg_mtime.tv_nsec == b->pkg_mtime.tv_nsec;
}

/* Replace the matching entry, or append/evict-oldest when full. */
void naming_cache_store(lmux_app *app, const char *cwd,
                               const char *text, const naming_fingerprint *fp) {
    if (!app || !cwd || !text || !fp) return;
    for (size_t i = 0; i < app->naming_cache.len; i++) {
        naming_cache_entry *e = app->naming_cache.items[i];
        if (strcmp(e->cwd, cwd) == 0) {
            snprintf(e->text, sizeof e->text, "%s", text);
            e->fp = *fp;
            e->when = time(NULL);
            return;
        }
    }
    if (app->naming_cache.len >= LMUX_NAMING_CACHE_MAX) {
        size_t oldest = 0;
        for (size_t i = 1; i < app->naming_cache.len; i++)
            if (((naming_cache_entry *)app->naming_cache.items[i])->when <
                ((naming_cache_entry *)app->naming_cache.items[oldest])->when)
                oldest = i;
        free(app->naming_cache.items[oldest]);
        app->naming_cache.items[oldest] =
            app->naming_cache.items[app->naming_cache.len - 1];
        app->naming_cache.len--;
    }
    naming_cache_entry *e = calloc(1, sizeof *e);
    if (!e) return;
    snprintf(e->cwd, sizeof e->cwd, "%s", cwd);
    snprintf(e->text, sizeof e->text, "%s", text);
    e->fp = *fp;
    e->when = time(NULL);
    vec_push(&app->naming_cache, e);
}

const char *naming_cache_get(lmux_app *app, const char *cwd,
                                    const naming_fingerprint *fp) {
    if (!app || !cwd || !fp) return NULL;
    for (size_t i = 0; i < app->naming_cache.len; i++) {
        naming_cache_entry *e = app->naming_cache.items[i];
        if (strcmp(e->cwd, cwd) == 0 && naming_fingerprint_eq(&e->fp, fp))
            return e->text;
    }
    return NULL;
}

void naming_cache_free_all(lmux_app *app) {
    for (size_t i = 0; i < app->naming_cache.len; i++)
        free(app->naming_cache.items[i]);
    free(app->naming_cache.items);
    app->naming_cache.items = NULL;
    app->naming_cache.len = 0;
}

void lmux_browser_open_url(lmux_pane *p, const char *url) {
    if (!p || !url) return;
    snprintf(p->url, sizeof p->url, "%s", url);
    /* The host actually navigates the WebKit view. */
    lmux_log(LMUX_LOG_INFO, "browser open: %s", url);
}

char *lmux_browser_eval_js(lmux_pane *p, const char *script) {
    (void)p; (void)script;
    /* The host evaluates via WebKit's run_javascript. */
    return strdup("{\"ok\":false,\"error\":{\"code\":\"no_browser\",\"message\":\"no browser backend in headless build\"}}");
}

char *lmux_browser_snapshot(lmux_pane *p) {
    (void)p;
    return strdup("{\"tree\":[]}");
}

/* ------------------------------------------------------------------ */
/* Persistent SSH PTY                                                   */
/* ------------------------------------------------------------------ */

lmux_ssh_session *lmux_ssh_session_create(lmux_app *app, const char *host,
                                            const char *user, const char *key_path) {
    if (!app || !host) return NULL;

    lmux_ssh_session *s = calloc(1, sizeof(*s));
    if (!s) return NULL;

    s->id = ++app->next_ssh_session_id;
    if (host) strncpy(s->host, host, sizeof(s->host) - 1);
    if (user) strncpy(s->user, user, sizeof(s->user) - 1);
    if (key_path) strncpy(s->key_path, key_path, sizeof(s->key_path) - 1);
    s->ssh_pid = -1;
    s->connected_at = time(NULL);
    s->last_activity = time(NULL);
    s->active = true;

    /* Generate session file path */
    const char *home = getenv("HOME");
    snprintf(s->session_file, sizeof(s->session_file),
        "%s/.local/share/lmux/ssh_session_%u.json",
        home ? home : "/tmp", s->id);

    if (app->ssh_sessions.len == app->ssh_sessions.cap) {
        app->ssh_sessions.cap = app->ssh_sessions.cap ? app->ssh_sessions.cap * 2 : VEC_GROW;
        app->ssh_sessions.items = realloc(app->ssh_sessions.items,
            app->ssh_sessions.cap * sizeof(void *));
    }
    app->ssh_sessions.items[app->ssh_sessions.len++] = s;

    lmux_event_push(app, "ssh.session_created", "ssh",
        "\"session_id\":%u,\"host\":\"%s\",\"user\":\"%s\"", s->id, lmux_json_esc(s->host), lmux_json_esc(s->user));
    return s;
}

bool lmux_ssh_session_attach(lmux_ssh_session *s, lmux_id pane_id) {
    if (!s || !pane_id) return false;
    snprintf(s->pane_id_str, sizeof(s->pane_id_str), "%u", pane_id);
    lmux_event_push(NULL, "ssh.session_attached", "ssh",
        "{\"session_id\":%u,\"pane_id\":%u}", s->id, pane_id);
    return true;
}

bool lmux_ssh_session_detach(lmux_app *app, lmux_id session_id) {
    if (!app || !session_id) return false;
    for (size_t i = 0; i < app->ssh_sessions.len; i++) {
        lmux_ssh_session *s = app->ssh_sessions.items[i];
        if (s->id == session_id) {
            s->pane_id_str[0] = 0;
            lmux_event_push(app, "ssh.session_detached", "ssh",
                "{\"session_id\":%u}", session_id);
            return true;
        }
    }
    return false;
}

bool lmux_ssh_session_kill(lmux_app *app, lmux_id session_id) {
    if (!app || !session_id) return false;
    for (size_t i = 0; i < app->ssh_sessions.len; i++) {
        lmux_ssh_session *s = app->ssh_sessions.items[i];
        if (s->id == session_id) {
            if (s->ssh_pid > 0) {
                kill(s->ssh_pid, SIGTERM);
                usleep(100000);  /* 100ms grace period */
                if (kill(s->ssh_pid, 0) == 0) {
                    kill(s->ssh_pid, SIGKILL);
                }
            }
            s->active = false;
            lmux_event_push(app, "ssh.session_killed", "ssh",
                "{\"session_id\":%u}", session_id);
            return true;
        }
    }
    return false;
}

size_t lmux_ssh_session_count(lmux_app *app) {
    if (!app) return 0;
    return app->ssh_sessions.len;
}

const lmux_ssh_session *lmux_ssh_session_at(lmux_app *app, size_t index) {
    if (!app || index >= app->ssh_sessions.len) return NULL;
    return app->ssh_sessions.items[index];
}

bool lmux_ssh_session_save(lmux_app *app, const char *path) {
    if (!app || !path) return false;
    /* Security: validate path to prevent traversal attacks */
    if (!is_safe_path(path, NULL)) {
        lmux_log(LMUX_LOG_WARN, "ssh: session save rejected, path contains traversal: %s", path);
        return false;
    }
    FILE *f = fopen(path, "w");
    if (!f) return false;
    fprintf(f, "{\"sessions\":[");
    for (size_t i = 0; i < app->ssh_sessions.len; i++) {
        lmux_ssh_session *s = app->ssh_sessions.items[i];
        if (i > 0) fprintf(f, ",");
        fprintf(f,
            "{\"id\":%u,\"host\":\"%s\",\"user\":\"%s\",\"key_path\":\"%s\","
            "\"pane_id\":\"%s\",\"active\":%s}",
            s->id, s->host, s->user, s->key_path,
            s->pane_id_str, s->active ? "true" : "false");
    }
    fprintf(f, "]}");
    fclose(f);
    return true;
}

bool lmux_ssh_session_restore(lmux_app *app, const char *path) {
    if (!app || !path) return false;
    /* Security: validate path to prevent traversal attacks */
    if (!is_safe_path(path, NULL)) {
        lmux_log(LMUX_LOG_WARN, "ssh: session restore rejected, path contains traversal: %s", path);
        return false;
    }
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char buf[65536];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    if (n == 0) return false;
    buf[n] = 0;

    /* Parse sessions from JSON */
    const char *p = strstr(buf, "\"sessions\":[");
    if (!p) return false;
    p += 12;

    while (*p && *p != ']') {
        while (*p && *p != '{') p++;
        if (*p != '{') break;

        char host[256] = {0}, user[128] = {0}, key_path[512] = {0};
        /* Simple extraction */
        const char *end = strchr(p, '}');
        if (!end) break;
        size_t len = end - p + 1;
        char block[2048] = {0};
        if (len < sizeof block) {
            memcpy(block, p, len);
            block[len] = 0;
            json_extract_string(block, "host", host, sizeof host);
            json_extract_string(block, "user", user, sizeof user);
            json_extract_string(block, "key_path", key_path, sizeof key_path);
        }

        if (host[0]) {
            lmux_ssh_session *s = lmux_ssh_session_create(app, host, user, key_path[0] ? key_path : NULL);
            if (s) {
                char pane_str[64] = {0};
                json_extract_string(block, "pane_id", pane_str, sizeof pane_str);
                if (pane_str[0]) {
                    snprintf(s->pane_id_str, sizeof(s->pane_id_str), "%s", pane_str);
                }
            }
        }

        p = end + 1;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Feed Panel                                                           */
/* ------------------------------------------------------------------ */

lmux_feed_panel *lmux_feed_panel_create(lmux_app *app, const char *title, const char *filter) {
    if (!app) return NULL;

    lmux_feed_panel *p = calloc(1, sizeof(*p));
    if (!p) return NULL;

    p->id = ++app->next_feed_panel_id;
    if (title) strncpy(p->title, title, sizeof(p->title) - 1);
    else snprintf(p->title, sizeof(p->title), "Feed %zu", app->feed_panels.len + 1);
    if (filter) strncpy(p->filter, filter, sizeof(p->filter) - 1);
    p->max_entries = 1000;
    p->auto_scroll = true;
    p->created_at = time(NULL);

    if (app->feed_panels.len == app->feed_panels.cap) {
        app->feed_panels.cap = app->feed_panels.cap ? app->feed_panels.cap * 2 : VEC_GROW;
        app->feed_panels.items = realloc(app->feed_panels.items,
            app->feed_panels.cap * sizeof(void *));
    }
    app->feed_panels.items[app->feed_panels.len++] = p;

    lmux_event_push(app, "feed.panel_created", "feed",
        "\"panel_id\":%u,\"title\":\"%s\"", p->id, lmux_json_esc(p->title));
    return p;
}

bool lmux_feed_panel_close(lmux_app *app, lmux_id panel_id) {
    if (!app || !panel_id) return false;
    for (size_t i = 0; i < app->feed_panels.len; i++) {
        lmux_feed_panel *p = app->feed_panels.items[i];
        if (p->id == panel_id) {
            lmux_event_push(app, "feed.panel_closed", "feed",
                "{\"panel_id\":%u}", panel_id);
            free(p);
            for (size_t j = i; j < app->feed_panels.len - 1; j++) {
                app->feed_panels.items[j] = app->feed_panels.items[j + 1];
            }
            app->feed_panels.len--;
            return true;
        }
    }
    return false;
}

lmux_feed_panel *lmux_feed_panel_by_id(lmux_app *app, lmux_id id) {
    if (!app || !id) return NULL;
    for (size_t i = 0; i < app->feed_panels.len; i++) {
        lmux_feed_panel *p = app->feed_panels.items[i];
        if (p->id == id) return p;
    }
    return NULL;
}

size_t lmux_feed_panel_count(lmux_app *app) {
    if (!app) return 0;
    return app->feed_panels.len;
}

const lmux_feed_panel *lmux_feed_panel_at(lmux_app *app, size_t index) {
    if (!app || index >= app->feed_panels.len) return NULL;
    return app->feed_panels.items[index];
}

bool lmux_feed_entry_add(lmux_app *app, lmux_id panel_id, const char *event_type,
                          const char *source, const char *text) {
    if (!app || !panel_id || !text) return false;

    lmux_feed_panel *panel = lmux_feed_panel_by_id(app, panel_id);
    if (!panel) return false;

    lmux_feed_entry *e = calloc(1, sizeof(*e));
    if (!e) return false;

    e->panel_id = panel_id;
    e->seq = app->event_seq + 1;
    if (event_type) strncpy(e->event_type, event_type, sizeof(e->event_type) - 1);
    if (source) strncpy(e->source, source, sizeof(e->source) - 1);
    strncpy(e->text, text, sizeof(e->text) - 1);
    e->timestamp = time(NULL);

    if (app->feed_entries.len == app->feed_entries.cap) {
        app->feed_entries.cap = app->feed_entries.cap ? app->feed_entries.cap * 2 : VEC_GROW;
        app->feed_entries.items = realloc(app->feed_entries.items,
            app->feed_entries.cap * sizeof(void *));
    }
    app->feed_entries.items[app->feed_entries.len++] = e;

    /* Trim old entries if over max */
    if (panel->max_entries > 0) {
        size_t count = 0;
        for (size_t i = 0; i < app->feed_entries.len; i++) {
            lmux_feed_entry *entry = app->feed_entries.items[i];
            if (entry->panel_id == panel_id) count++;
        }
        while (count > panel->max_entries) {
            for (size_t i = 0; i < app->feed_entries.len; i++) {
                lmux_feed_entry *entry = app->feed_entries.items[i];
                if (entry->panel_id == panel_id) {
                    free(entry);
                    for (size_t j = i; j < app->feed_entries.len - 1; j++) {
                        app->feed_entries.items[j] = app->feed_entries.items[j + 1];
                    }
                    app->feed_entries.len--;
                    count--;
                    break;
                }
            }
        }
    }

    return true;
}

size_t lmux_feed_entry_count(lmux_app *app, lmux_id panel_id) {
    if (!app || !panel_id) return 0;
    size_t count = 0;
    for (size_t i = 0; i < app->feed_entries.len; i++) {
        if (((lmux_feed_entry *)app->feed_entries.items[i])->panel_id == panel_id) count++;
    }
    return count;
}

const lmux_feed_entry *lmux_feed_entry_at(lmux_app *app, lmux_id panel_id, size_t index) {
    if (!app || !panel_id) return NULL;
    size_t count = 0;
    for (size_t i = 0; i < app->feed_entries.len; i++) {
        lmux_feed_entry *e = app->feed_entries.items[i];
        if (e->panel_id == panel_id) {
            if (count == index) return e;
            count++;
        }
    }
    return NULL;
}

bool lmux_feed_panel_clear(lmux_app *app, lmux_id panel_id) {
    if (!app || !panel_id) return false;
    for (size_t i = app->feed_entries.len; i > 0; i--) {
        lmux_feed_entry *e = app->feed_entries.items[i - 1];
        if (e->panel_id == panel_id) {
            free(e);
            for (size_t j = i - 1; j < app->feed_entries.len - 1; j++) {
                app->feed_entries.items[j] = app->feed_entries.items[j + 1];
            }
            app->feed_entries.len--;
        }
    }
    return true;
}

void lmux_workspace_refresh(lmux_workspace *ws) {
    if (!ws || !ws->cwd[0]) return;

    /* Validate cwd to prevent shell injection: only allow safe characters */
    for (const char *p = ws->cwd; *p; p++) {
        unsigned char c = (unsigned char)*p;
        /* Allow: alphanumeric, /, ., _, -, ~, space (for paths) */
        if (c >= 'a' && c <= 'z') continue;
        if (c >= 'A' && c <= 'Z') continue;
        if (c >= '0' && c <= '9') continue;
        if (c == '/' || c == '.' || c == '_' || c == '-' || c == '~') continue;
        if (c == ' ' || c == '\t') continue; /* allow spaces in paths */
        /* Reject everything else */
        lmux_log(LMUX_LOG_WARN, "refresh: cwd contains unsafe character '%c', skipping", c);
        return;
    }

    /* H1 fix: batch git branch + PR into a single shell invocation.
     * Output format: "branch\npr_number_or_empty" */
    char git_cmd[1280];
    snprintf(git_cmd, sizeof git_cmd,
             "cd '%s' && git rev-parse --abbrev-ref HEAD 2>/dev/null && "
             "git rev-parse --abbrev-ref HEAD 2>/dev/null | "
             "xargs -I{} gh pr view --json number --jq '.number // empty' --head {} 2>/dev/null",
             ws->cwd);
    FILE *f = popen(git_cmd, "r");
    if (f) {
        char branch[128] = {0};
        char pr_num[64] = {0};
        /* Read branch (first line) */
        if (fgets(branch, sizeof branch, f)) {
            /* Strip trailing newline */
            size_t len = strlen(branch);
            while (len > 0 && (branch[len-1] == '\n' || branch[len-1] == '\r')) branch[--len] = 0;
            if (len > 0) snprintf(ws->git_branch, sizeof ws->git_branch, "%s", branch);
        }
        /* Read PR number (second line) */
        if (fgets(pr_num, sizeof pr_num, f)) {
            size_t len = strlen(pr_num);
            while (len > 0 && (pr_num[len-1] == '\n' || pr_num[len-1] == '\r')) pr_num[--len] = 0;
            if (len > 0) snprintf(ws->pr_label, sizeof ws->pr_label, "PR #%.57s", pr_num);
            else ws->pr_label[0] = 0;
        } else {
            ws->pr_label[0] = 0;
        }
        pclose(f);
    }

    /* Listening ports via /proc/net/tcp (state 0x0A = LISTEN). */
    char ports_buf[256] = {0};
    FILE *tcp_f = fopen("/proc/net/tcp", "r");
    if (tcp_f) {
        char line[512];
        bool first = true;
        /* Skip header */
        if (read_line(tcp_f, line, sizeof line)) {
            while (read_line(tcp_f, line, sizeof line)) {
                char *save = NULL;
                strtok_r(line, " \t", &save);
                char *la = strtok_r(NULL, " \t", &save);
                if (!la) continue;
                char *colon = strchr(la, ':');
                if (!colon) continue;
                unsigned int sport = (unsigned int)strtoul(colon + 1, NULL, 16);
                strtok_r(NULL, " \t", &save);
                char *st = strtok_r(NULL, " \t", &save);
                if (!st) continue;
                unsigned int state = (unsigned int)strtoul(st, NULL, 16);
                if (state == 0x0A) {
                    if (!first) strncat(ports_buf, ",", sizeof ports_buf - strlen(ports_buf) - 1);
                    char p[16];
                    snprintf(p, sizeof p, "%u", sport);
                    strncat(ports_buf, p, sizeof ports_buf - strlen(ports_buf) - 1);
                    first = false;
                }
            }
        }
        fclose(tcp_f);
    }
    if (ports_buf[0]) {
        snprintf(ws->ports, sizeof ws->ports, "%s", ports_buf);
    }
}

/* Project-type markers, mirroring _PROJECT_MARKERS in gui/auto_naming.py. */
static const char *const NAMING_MARKERS[][2] = {
    {"package.json", "node"},   {"Cargo.toml", "rust"},
    {"go.mod", "go"},           {"pyproject.toml", "python"},
    {"setup.py", "python"},     {"Gemfile", "ruby"},
    {"pom.xml", "java"},        {"build.gradle", "java"},
    {"Makefile", "c"},          {"CMakeLists.txt", "cpp"},
};

/* Run a command in `cwd`, capturing up to cap-1 bytes of stdout. */
void naming_run(const char *cwd, const char *const argv[],
                       char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    int fds[2];
    if (pipe(fds) != 0) return;
    pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); return; }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        close(fds[1]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) { dup2(devnull, STDERR_FILENO); close(devnull); }
        if (cwd && cwd[0] && chdir(cwd) != 0) _exit(127);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(fds[1]);
    size_t n = 0;
    ssize_t r;
    while (n + 1 < cap && (r = read(fds[0], out + n, cap - 1 - n)) > 0) n += (size_t)r;
    out[n] = 0;
    close(fds[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) out[0] = 0;
    /* Trim trailing newline. */
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r'))
        out[--len] = 0;
}

/* Directory basename, mirroring os.path.basename(cwd.rstrip(os.sep)). */
void naming_basename(const char *cwd, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    size_t len = strlen(cwd);
    while (len > 1 && cwd[len - 1] == '/') len--;
    size_t start = 0;
    for (size_t i = 0; i < len; i++) if (cwd[i] == '/') start = i + 1;
    if (len > start) snprintf(out, cap, "%.*s", (int)(len - start), cwd + start);
}

void naming_add(char names[][256], size_t *n, const char *name) {
    if (!name || !name[0] || *n >= LMUX_NAMING_MAX_SUGGESTIONS) return;
    if (strlen(name) >= 64) return;              /* GUI's `len(name) < 64` */
    for (size_t i = 0; i < *n; i++)
        if (strcmp(names[i], name) == 0) return; /* GUI's `seen` set */
    snprintf(names[*n], 256, "%s", name);
    (*n)++;
}

/* Extract "name" from a package.json. Only a top-level "name" counts; a nested
 * one (in "scripts", "dependencies", ...) is ignored, matching the GUI's
 * json.load() behaviour. Degrades to "no suggestion" on anything malformed
 * rather than failing the command. */
void naming_package_json_name(const char *cwd, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    char path[1024];
    snprintf(path, sizeof path, "%s/package.json", cwd);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    if (n == 0) return;
    buf[n] = 0;
    const char *v = json_find_toplevel_key(buf, "name", NULL);
    if (!v || *v != '"') return;
    v++;
    size_t len = 0;
    while (v[len] && v[len] != '"' && len < cap - 1) {
        if (v[len] == '\\' && v[len + 1]) len++;   /* skip escaped char */
        len++;
    }
    if (len == 0) return;
    memcpy(out, v, len);
    out[len] = 0;
    /* GUI strips a leading "@scope/". */
    if (out[0] == '@') {
        char *slash = strchr(out, '/');
        if (slash) memmove(out, slash + 1, strlen(slash));
    }
}

const char *naming_project_type(const char *cwd) {
    static char path[1024];
    for (size_t i = 0; i < sizeof NAMING_MARKERS / sizeof NAMING_MARKERS[0]; i++) {
        snprintf(path, sizeof path, "%s/%s", cwd, NAMING_MARKERS[i][0]);
        if (access(path, F_OK) == 0) return NAMING_MARKERS[i][1];
    }
    return NULL;
}

/* Walk up from `cwd` looking for a `.git` entry, the way git itself discovers
 * a work tree. Lets naming.suggest skip forking `git` when the answer is
 * certainly "no". GIT_DIR is honoured because git respects it and a plain
 * parent walk would miss it. When `gitpath` is non-NULL the located `.git`
 * path is copied into it. */
static bool naming_find_dotgit(const char *cwd, char *gitpath, size_t cap) {
    const char *gd = getenv("GIT_DIR");
    if (gd) {
        if (gitpath && cap) snprintf(gitpath, cap, "%s", gd);
        return true;
    }
    if (!cwd || !cwd[0]) return false;
    char dir[2048];
    if (snprintf(dir, sizeof dir, "%s", cwd) >= (int)sizeof dir)
        return true;                    /* pathologically long; let git decide */
    for (;;) {
        char probe[2200];
        snprintf(probe, sizeof probe, "%s/.git", dir);
        if (access(probe, F_OK) == 0) {
            if (gitpath && cap) snprintf(gitpath, cap, "%s", probe);
            return true;
        }
        size_t len = strlen(dir);
        while (len > 1 && dir[len - 1] == '/') dir[--len] = 0;
        if (len == 0 || strcmp(dir, "/") == 0) return false;
        char *slash = strrchr(dir, '/');
        if (!slash) return false;
        if (slash == dir) dir[1] = 0;   /* direct child of root */
        else *slash = 0;
    }
}

bool naming_in_git_repo(const char *cwd) {
    return naming_find_dotgit(cwd, NULL, 0);
}

/* Fingerprint the state naming.suggest's output depends on. Cheap (stat only,
 * no fork). A `.git` path that could not be resolved (pathologically long
 * cwd) yields head_known == false on both sides, so caching still works. */
naming_fingerprint naming_fingerprint_of(const char *cwd) {
    naming_fingerprint fp = {0};
    if (!cwd) return fp;
    char pkg[1200];
    snprintf(pkg, sizeof pkg, "%s/package.json", cwd);
    naming_stat_ts(pkg, &fp.pkg_present, &fp.pkg_mtime);
    char git[2200];
    if (naming_find_dotgit(cwd, git, sizeof git) && git[0]) {
        fp.in_repo = true;
        char head[2400];
        snprintf(head, sizeof head, "%s/HEAD", git);
        struct stat st;
        if (stat(head, &st) == 0) {
            fp.head_known = true;
            fp.head_mtime = st.st_mtim;
        } else if (stat(git, &st) == 0) {
            /* .git may be a file (linked work tree) or HEAD unreadable. */
            fp.head_known = true;
            fp.head_mtime = st.st_mtim;
        }
    }
    return fp;
}

/* ------------------------------------------------------------------ */
/* Agent management (stubs — full implementation planned)             */
/* ------------------------------------------------------------------ */

lmux_id lmux_agent_spawn(lmux_app *app, const char *name, const char *command, lmux_id workspace_id) {
    (void)workspace_id;
    if (!app || !name || !command) return 0;
    lmux_agent *a = calloc(1, sizeof *a);
    a->id = app->next_agent_id++;
    snprintf(a->name, sizeof a->name, "%s", name);
    snprintf(a->command, sizeof a->command, "%s", command);
    a->pid = 0;
    a->status = 0;  /* stopped */
    a->workspace_id = workspace_id;
    a->started_at = time(NULL);
    vec_push(&app->agents, a);
    return a->id;
}

lmux_agent **lmux_agent_list(lmux_app *app, size_t *out_count) {
    if (!app) { *out_count = 0; return NULL; }
    *out_count = app->agents.len;
    if (app->agents.len == 0) return NULL;
    lmux_agent **list = malloc(app->agents.len * sizeof *list);
    for (size_t i = 0; i < app->agents.len; i++) {
        list[i] = app->agents.items[i];
    }
    return list;
}

bool lmux_agent_stop(lmux_app *app, lmux_id agent_id) {
    if (!app) return false;
    for (size_t i = 0; i < app->agents.len; i++) {
        lmux_agent *a = app->agents.items[i];
        if (a && a->id == agent_id) {
            if (a->pid > 0) kill(a->pid, SIGTERM);
            a->status = 0;
            return true;
        }
    }
    return false;
}

lmux_agent *lmux_agent_get(lmux_app *app, lmux_id agent_id) {
    if (!app) return NULL;
    for (size_t i = 0; i < app->agents.len; i++) {
        lmux_agent *a = app->agents.items[i];
        if (a && a->id == agent_id) return a;
    }
    return NULL;
}

void lmux_agent_update_status(lmux_app *app, pid_t pid, int status) {
    if (!app) return;
    for (size_t i = 0; i < app->agents.len; i++) {
        lmux_agent *a = app->agents.items[i];
        if (a && a->pid == pid) {
            a->status = status;
            if (status == 0) a->pid = 0;
        }
    }
}

bool lmux_agent_hibernate(lmux_app *app, lmux_id agent_id) {
    if (!app) return false;
    for (size_t i = 0; i < app->agents.len; i++) {
        lmux_agent *a = app->agents.items[i];
        if (a && a->id == agent_id) {
            if (a->hibernated || a->pid <= 0) return false;

            /* Save command for resume */
            if (a->command[0]) {
                snprintf(a->resume_cmd, sizeof(a->resume_cmd), "%s", a->command);
            }

            /* Kill the process */
            kill(a->pid, SIGTERM);
            usleep(100000);  /* 100ms grace period */
            if (kill(a->pid, 0) == 0) {
                kill(a->pid, SIGKILL);  /* force kill if still alive */
            }

            a->hibernated = true;
            a->hibernated_at = time(NULL);
            a->pid = 0;
            a->status = 0;

            lmux_event_push(app, "agent.hibernated", "agent", "\"id\":%u,\"name\":\"%s\"", a->id, lmux_json_esc(a->name));
            return true;
        }
    }
    return false;
}

bool lmux_agent_resume(lmux_app *app, lmux_id agent_id) {
    if (!app) return false;
    for (size_t i = 0; i < app->agents.len; i++) {
        lmux_agent *a = app->agents.items[i];
        if (a && a->id == agent_id) {
            if (!a->hibernated) return false;

            /* Restart with saved command */
            const char *cmd = a->resume_cmd[0] ? a->resume_cmd : a->command;
            if (!cmd[0]) return false;

            pid_t pid = fork();
            if (pid == 0) {
                /* Child: exec the command */
                execl("/bin/sh", "sh", "-c", cmd, NULL);
                _exit(127);
            } else if (pid > 0) {
                a->pid = pid;
                a->hibernated = false;
                a->status = 1;
                a->last_activity = time(NULL);

                lmux_event_push(app, "agent.resumed", "agent", "\"id\":%u,\"name\":\"%s\"", a->id, lmux_json_esc(a->name));
                return true;
            }
        }
    }
    return false;
}

void lmux_hibernation_check(lmux_app *app) {
    if (!app) return;
    time_t now = time(NULL);

    for (size_t i = 0; i < app->agents.len; i++) {
        lmux_agent *a = app->agents.items[i];
        if (!a || a->hibernated || a->pid <= 0) continue;

        /* Auto-hibernate if idle too long */
        if (a->last_activity > 0 && (now - a->last_activity) >= HIBERNATE_AFTER_SECONDS) {
            lmux_agent_hibernate(app, a->id);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Focus history                                                      */
/* ------------------------------------------------------------------ */

void lmux_focus_history_init(struct lmux_focus_history *h) {
    if (!h) return;
    memset(h, 0, sizeof(*h));
}

void lmux_focus_history_push(struct lmux_focus_history *h,
                             const char *pane_id,
                             const char *workspace_id) {
    if (!h || !pane_id || !workspace_id) return;
    time_t now = time(NULL);

    /* Update the previous entry's duration if there is one */
    if (h->count > 0) {
        int prev_idx = (h->head - 1 + 100) % 100;
        struct lmux_focus_entry *prev = &h->entries[prev_idx];
        if (prev->timestamp > 0) {
            int64_t diff_ms = (int64_t)difftime(now, prev->timestamp) * 1000;
            if (diff_ms < 0) diff_ms = 0;
            prev->duration_ms = diff_ms;
        }
    }

    /* Write new entry */
    struct lmux_focus_entry *e = &h->entries[h->head];
    memset(e, 0, sizeof(*e));
    snprintf(e->pane_id, sizeof(e->pane_id), "%s", pane_id);
    snprintf(e->workspace_id, sizeof(e->workspace_id), "%s", workspace_id);
    e->timestamp = now;
    e->duration_ms = 0;

    h->head = (h->head + 1) % 100;
    if (h->count < 100) h->count++;
}

int lmux_focus_history_recent(struct lmux_focus_history *h,
                               int n,
                               struct lmux_focus_entry *out) {
    if (!h || !out || n <= 0) return 0;
    if (n > h->count) n = h->count;

    /* Walk backwards from head, most recent first */
    int written = 0;
    for (int i = 0; i < n; i++) {
        int idx = (h->head - 1 - i + 100) % 100;
        memcpy(&out[written], &h->entries[idx], sizeof(struct lmux_focus_entry));
        written++;
    }
    return written;
}

void lmux_focus_history_clear(struct lmux_focus_history *h) {
    if (!h) return;
    memset(h, 0, sizeof(*h));
}
