/*
 * cmd_app.c: command handlers for everything else: config, logs, events, notifications, snapshots, agents, ssh, browser, files.
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"


/* --- session.group.list --- */
int cmd_session_group_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF( "{\"ok\":true,\"result\":{\"groups\":[");
        for (size_t i = 0; i < app->session_groups.len; i++) {
            lmux_session_group *g = app->session_groups.items[i];
            RESULT_GROW;
            if (i > 0) RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"id\":%u,\"name\":\"%s\",\"workspace_count\":%zu,\"synchronize_from\":%u}",
                g->id, JESC(g->name), g->workspace_ids.len, g->synchronize_from);
        }
        RESULT_APPENDF( "]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- notification.create --- */
int cmd_notification_create(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char text[1024] = {0};
        bool waiting = false;
        json_extract_string(args_json, "text", text, sizeof text);
        json_extract_bool(args_json, "waiting", &waiting);
        char ws_id[64] = {0}, pane_str[32] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", pane_str, sizeof pane_str);
        /* A pane (e.g. $LMUX_PANE_ID of the agent that raised it) pins the
         * notification to that pane and, unless given, its workspace. */
        lmux_pane *src_pane = pane_str[0] ? app_find_pane(app, (lmux_id)atol(pane_str)) : NULL;
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id)) : NULL;
        if (!ws && src_pane) ws = src_pane->owner;
        if (ws) lmux_workspace_notify(ws, text, waiting);
        else    lmux_notify(app, text, waiting);
        lmux_notification *created = app->notifications.len
            ? app->notifications.items[app->notifications.len - 1] : NULL;
        if (created && src_pane) created->pane_id = src_pane->id;
        /* Desktop notification for waiting (agent-input-required) alerts */
        if (waiting) {
            char dtitle[128];
            snprintf(dtitle, sizeof dtitle, "lmux");
            lmux_desktop_notify(dtitle, text);
        }
        lmux_event_push(app, "notification.created", "notification",
            "\"seq\":%llu,\"text\":\"%s\",\"waiting\":%s,"
            "\"workspace_id\":\"%s\",\"pane_id\":%u",
            (unsigned long long)app->notify_seq,
            lmux_json_esc(text),
            waiting ? "true" : "false",
            lmux_json_esc(created ? created->workspace_id : ""),
            created ? (unsigned)created->pane_id : 0u);
        RESULT_SETF( "{\"ok\":true,\"result\":{\"seq\":%llu}}",
                           (unsigned long long)app->notify_seq);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- notification.list --- */
int cmd_notification_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF( "{\"ok\":true,\"result\":{\"notifications\":[");
        for (size_t i = 0; i < app->notifications.len; i++) {
            const lmux_notification *n = app->notifications.items[i];
            char _ne[2048];
            RESULT_GROW;
            if (i > 0) RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"seq\":%llu,\"text\":\"%s\",\"waiting\":%s,\"created_at\":%lld,"
                "\"workspace_id\":\"%s\",\"pane_id\":%u}",
                (unsigned long long)n->seq, json_escape_str(_ne, sizeof _ne, n->text),
                n->waiting ? "true" : "false",
                (long long)n->created_at, lmux_json_esc(n->workspace_id), (unsigned)n->pane_id);
        }
        RESULT_APPENDF( "]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- notification.clear --- */
int cmd_notification_clear(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        for (size_t i = 0; i < app->notifications.len; i++) {
            free(app->notifications.items[i]);
        }
        app->notifications.len = 0;
        lmux_event_push(app, "notification.cleared", "notification", NULL);
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- notification.mark_read --- */
int cmd_notification_mark_read(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char seq_str[64] = {0}, mr_ws[32] = {0};
        json_extract_string(args_json, "seq", seq_str, sizeof seq_str);
        json_extract_string(args_json, "workspace_id", mr_ws, sizeof mr_ws);
        if (mr_ws[0]) {
            lmux_workspace *ws = lmux_workspace_by_id(app, (lmux_id)atol(mr_ws));
            if (!ws) {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"workspace not found\"}}");
                goto done;
            }
            workspace_mark_all_read(app, ws);
        } else if (seq_str[0]) {
            uint64_t seq = (uint64_t)atol(seq_str);
            lmux_notification_mark_read(app, seq);
        } else {
            for (size_t i = 0; i < app->notifications.len; i++) {
                lmux_notification *n = app->notifications.items[i];
                n->waiting = false;
            }
        }
        lmux_event_push(app, "notification.read", "notification", NULL);
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- notification.ring.add --- */
int cmd_notification_ring_add(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char pane_id_str[64] = {0}, reason[256] = {0};
        json_extract_string(args_json, "pane_id", pane_id_str, sizeof pane_id_str);
        json_extract_string(args_json, "reason", reason, sizeof reason);
        if (!pane_id_str[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing pane_id\"}}");
            goto done;
        }
        lmux_id pid = (lmux_id)atol(pane_id_str);
        if (lmux_notification_ring_add(app, pid, reason[0] ? reason : NULL)) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"ring_failed\",\"message\":\"could not add ring\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- notification.ring.clear --- */
int cmd_notification_ring_clear(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char pane_id_str[64] = {0};
        json_extract_string(args_json, "pane_id", pane_id_str, sizeof pane_id_str);
        if (!pane_id_str[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing pane_id\"}}");
            goto done;
        }
        lmux_id pid = (lmux_id)atol(pane_id_str);
        if (lmux_notification_ring_clear(app, pid)) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"ring not found\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- notification.ring.list --- */
int cmd_notification_ring_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        size_t count = lmux_notification_ring_count(app);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"count\":%zu}}", count);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- snapshot.save [path] --- */
int cmd_snapshot_save(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char req[1024] = {0};
        char root[1024];
        char resolved[2048];
        char esc[2048];

        /* #12 step 4: is_safe_path(path, NULL) rejected ".." but placed no
         * containment, so any absolute path was accepted and written. Confine
         * it to the data root, mirroring browser.screenshot. */
        lmux_data_root(root, sizeof root);

        json_extract_string(args_json, "path", req, sizeof req);
        if (!req[0]) {
            snprintf(resolved, sizeof resolved, "%s/snapshot.json", root);
        } else {
            if (req[0] == '~' || !is_safe_path(req, root)) {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"invalid_params\","
                    "\"message\":\"snapshot path must be relative and inside %s\"}}",
                    lmux_json_esc(root));
                goto done;
            }
            snprintf(resolved, sizeof resolved, "%s/%s", root, req);
        }
        if (!lmux_snapshot_save(app, resolved)) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"save_failed\",\"message\":\"failed to save snapshot\"}}");
            goto done;
        }
        json_escape_str(esc, sizeof esc, resolved);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"path\":\"%s\"}}", esc);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- snapshot.load [path] --- */
int cmd_snapshot_load(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char req[1024] = {0};
        char root[1024];
        char resolved[2048];
        char esc[2048];

        /* ISS-0003: confine exactly like snapshot.save. The old
         * is_safe_path(path, NULL) check rejected ".." but accepted any
         * absolute path, so a socket client could make the daemon read
         * arbitrary JSON files. Relative names resolve under the data
         * root; absolute paths are accepted only when they resolve
         * inside it (so the absolute path snapshot.save returns keeps
         * working); the default matches the save default. */
        lmux_data_root(root, sizeof root);

        json_extract_string(args_json, "path", req, sizeof req);
        if (!req[0]) {
            snprintf(resolved, sizeof resolved, "%s/snapshot.json", root);
        } else if (req[0] == '~') {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\","
                "\"message\":\"snapshot path must be relative and inside %s\"}}",
                lmux_json_esc(root));
            goto done;
        } else if (req[0] == '/') {
            if (!path_inside_root(req, root)) {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"invalid_params\","
                    "\"message\":\"snapshot path must be relative and inside %s\"}}",
                    lmux_json_esc(root));
                goto done;
            }
            snprintf(resolved, sizeof resolved, "%s", req);
        } else {
            if (!is_safe_path(req, root)) {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"invalid_params\","
                    "\"message\":\"snapshot path must be relative and inside %s\"}}",
                    lmux_json_esc(root));
                goto done;
            }
            snprintf(resolved, sizeof resolved, "%s/%s", root, req);
        }
        bool ok = lmux_snapshot_load(app, resolved);
        if (ok) {
            json_escape_str(esc, sizeof esc, resolved);
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"path\":\"%s\"}}", esc);
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"load_failed\",\"message\":\"failed to load snapshot\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- tree --- */
int cmd_tree(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        /* H4 fix: pre-allocate buffer based on workspace/surface/pane counts.
         * Estimated per-entry: ~80 bytes workspace + ~60 bytes surface + ~30 bytes pane. */
        size_t ws_count = app->workspaces.len;
        size_t total_panels = 0;
        for (size_t i = 0; i < ws_count; i++) {
            lmux_workspace *ws = app->workspaces.items[i];
            total_panels += 1 + ws->surfaces.len;
            for (size_t j = 0; j < ws->surfaces.len; j++) {
                total_panels += ((lmux_surface *)ws->surfaces.items[j])->panes.len;
            }
        }
        size_t est = 128 + ws_count * 80 + total_panels * 60;
        if (est > result_cap) {
            result_cap = est;
            char *tmp = realloc(result, result_cap);
            if (tmp) result = tmp;
        }
        /* Build hierarchy: workspaces -> surfaces -> panes */
        RESULT_SETF( "{\"ok\":true,\"result\":{\"windows\":[{\"id\":1,\"workspaces\":[");
        int first_ws = 1;
        for (size_t i = 0; i < ws_count; i++) {
            lmux_workspace *ws = app->workspaces.items[i];
            if (!first_ws) RESULT_APPENDF( ",");
            first_ws = 0;
            char _we[512];
            RESULT_APPENDF(
                "{\"id\":%u,\"title\":\"%s\",\"surfaces\":[", ws->id, json_escape_str(_we, sizeof _we, ws->title));
            int first_s = 1;
            for (size_t j = 0; j < ws->surfaces.len; j++) {
                lmux_surface *s = ws->surfaces.items[j];
                if (!first_s) RESULT_APPENDF( ",");
                first_s = 0;
                char _se[512];
                RESULT_APPENDF(
                    "{\"id\":%u,\"title\":\"%s\",\"panes\":[", s->id, json_escape_str(_se, sizeof _se, s->title));
                int first_p = 1;
                for (size_t k = 0; k < s->panes.len; k++) {
                    lmux_pane *p = s->panes.items[k];
                    if (!first_p) RESULT_APPENDF( ",");
                    first_p = 0;
                    RESULT_APPENDF(
                        "{\"id\":%u,\"pty_pid\":%d}", p->id, (int)p->child_pid);
                }
                RESULT_APPENDF( "]}");
            }
            RESULT_APPENDF( "]}");
        }
        RESULT_APPENDF( "]}]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- ssh --- */
int cmd_ssh(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char host[256] = {0}, port_str[16] = {0};
        json_extract_string(args_json, "host", host, sizeof host);
        json_extract_string(args_json, "port", port_str, sizeof port_str);

        if (!host[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing host\"}}");
            goto done;
        }

        int port = port_str[0] ? (int)atol(port_str) : 22;
        lmux_workspace *ws = lmux_workspace_ssh_create(app, host, port);

        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"create_failed\",\"message\":\"failed to create SSH workspace\"}}");
            goto done;
        }
        char _te[512], _he[512];
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"workspace_id\":%u,\"title\":\"%s\",\"command\":\"ssh %s\"}}",
            ws->id, json_escape_str(_te, sizeof _te, ws->title), json_escape_str(_he, sizeof _he, host));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- ping --- */
int cmd_ping(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"version\":\"%s\"}}", LMUX_VERSION);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- hello --- Protocol handshake. Reports the protocol versions the daemon
 * speaks and picks the highest one the client also lists in "versions"
 * (default: the highest the daemon speaks). See lmux_dispatch_json for v2. */
int cmd_hello(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        int protocol = LMUX_PROTOCOL_MAX;
        const char *vs = json_find_key(args_json, "versions");
        if (vs && *vs == '[') {
            bool has[LMUX_PROTOCOL_MAX + 1] = {false};
            for (const char *p = vs + 1; *p && *p != ']'; ) {
                if (*p >= '0' && *p <= '9') {
                    long n = strtol(p, (char **)&p, 10);
                    if (n >= 1 && n <= LMUX_PROTOCOL_MAX) has[n] = true;
                } else {
                    p++;
                }
            }
            protocol = 0;
            for (int v = LMUX_PROTOCOL_MAX; v >= 1 && !protocol; v--)
                if (has[v]) protocol = v;
            if (!protocol) {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"unsupported_version\","
                    "\"message\":\"no common protocol version; the daemon speaks 1 and 2\"}}");
                goto done;
            }
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"protocol\":%d,\"versions\":[1,2],"
            "\"server\":\"lmux\",\"version\":\"%s\",\"commands\":%zu,"
            "\"capabilities\":[\"request-id\",\"events.after_seq\",\"control-mode\","
            "\"pane.attach.fd\"%s]}}",
            protocol, LMUX_VERSION, lmux_dispatch_names(NULL, 0),
            lmux_http_server_port() > 0 ? ",\"http.logs\"" : "");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- health.live --- Process is responding. */
int cmd_health_live(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"status\":\"alive\",\"pid\":%d,\"uptime_seconds\":%ld}}",
            (int)getpid(), (long)(time(NULL) - app->start_time));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- health.ready --- All dependencies healthy. */
int cmd_health_ready(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        /* Check: app running, workspaces accessible, server listening. */
        bool ready = app->running && app->listen_fd >= 0;
        RESULT_SETF(
            "{\"ok\":%s,\"result\":{\"status\":\"%s\",\"workspaces\":%zu,\"surfaces\":%zu}}",
            ready ? "true" : "false",
            ready ? "ready" : "not_ready",
            app->workspaces.len,
            (size_t)0);  /* surface count summed below if needed */
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- metrics --- Server metrics (Prometheus-style). */
int cmd_metrics(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF(
            "{\"ok\":true,\"result\":{"
            "\"requests\":%llu,\"errors\":%llu,\"connections\":%llu,"
            "\"uptime_seconds\":%ld,\"workspaces\":%zu}}",
            (unsigned long long)app->metrics_requests,
            (unsigned long long)app->metrics_errors,
            (unsigned long long)app->metrics_connections,
            (long)(time(NULL) - app->start_time),
            app->workspaces.len);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- logs --- Show recent logs with optional follow via SSE. */
int cmd_logs(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        /* Optional level filter: debug|info|warn|error (case-insensitive).
         * Unknown/absent values return everything. */
        char level_arg[32] = {0};
        json_extract_string(args_json, "level", level_arg, sizeof level_arg);
        for (char *c = level_arg; *c; c++) *c = (char)tolower((unsigned char)*c);
        int min_level = -1;
        if (strcmp(level_arg, "debug") == 0) min_level = 0;
        else if (strcmp(level_arg, "info") == 0) min_level = 1;
        else if (strcmp(level_arg, "warn") == 0 || strcmp(level_arg, "warning") == 0) min_level = 2;
        else if (strcmp(level_arg, "error") == 0) min_level = 3;

        /* ISS-0007: honor the "limit" arg the CLI already sends
         * (default 200 preserves the old shape, clamp to 1000). */
        int log_limit = 200;
        json_extract_int(args_json, "limit", &log_limit);
        if (log_limit <= 0) log_limit = 200;
        if (log_limit > 1000) log_limit = 1000;

        /* Read log lines from the configured log file, or from the global log file path */
        char *log_file = app->config->log_file;
        int count = 0;
        int start = 0; /* ring-buffer head: oldest kept line */
        char line_buf[4096];
        char **lines = malloc(sizeof(char *) * (size_t)log_limit);
        if (!lines) {
            free(result);
            CMD_RETURN_OOM;
        }

        /* If no log file configured in config, try the global log file path */
        if (!log_file[0]) {
            log_file = g_log_file_path;
        }

        if (log_file[0]) {
            /* Read from log file */
            FILE *lf = fopen(log_file, "r");
            if (lf) {
                /* Read lines from the log file, keeping only the newest
                 * log_limit (ring buffer) — the old code returned the
                 * oldest 200. Bounded: at most log_limit lines held. */
                while (fgets(line_buf, sizeof(line_buf), lf) != NULL) {
                    /* Strip trailing newline */
                    size_t len = strlen(line_buf);
                    if (len > 0 && line_buf[len - 1] == '\n') {
                        line_buf[len - 1] = '\0';
                        len--;
                    }
                    /* Skip empty lines */
                    if (len == 0) {
                        continue;
                    }
                    /* Apply the level filter (ISS-0002); lines whose
                     * level cannot be determined are kept. */
                    if (min_level >= 0) {
                        int lvl = log_line_level(line_buf);
                        if (lvl >= 0 && lvl < min_level) {
                            continue;
                        }
                    }
                    /* Store the line (tail: evict oldest when full) */
                    char *dup = strdup(line_buf);
                    if (!dup) break;
                    if (count < log_limit) {
                        lines[count++] = dup;
                    } else {
                        free(lines[start]);
                        lines[start] = dup;
                        start = (start + 1) % log_limit;
                    }
                }
                fclose(lf);
            }
        }

        /* Build JSON response with lines (proper JSON strings, escaped). */
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"lines\":[");
        /* ISS-0010: grow the heap result buffer up front to the worst
         * case (each escaped line can approach 8KB plus quote/comma
         * bytes; +64 covers the trailing "]", sse_endpoint and "}}")
         * BEFORE emitting. Growing mid-loop while freeing each emitted
         * line meant a realloc failure at iteration k>=1 re-freed
         * slots already freed for j<k (double-free on the OOM path).
         * count<=1000 so the bound is ~8MB max — no size_t overflow
         * at these magnitudes. No lines are freed yet here, so the
         * OOM cleanup below cannot double-free. */
        {
            size_t need = (size_t)written + (size_t)count * (8192 + 4) + 64;
            if (need > result_cap) {
                char *_grow = realloc(result, need);
                if (!_grow) {
                    for (int f = 0; f < count; f++) free(lines[f]);
                    free(lines);
                    free(result);
                    CMD_RETURN_OOM;
                }
                result = _grow;
                result_cap = need;
            }
        }
        for (int k = 0; k < count; k++) {
            if (k > 0) RESULT_APPENDF( ",");
            /* Escape the line for JSON */
            char escaped[8192] = {0};
            int idx = (start + k) % log_limit;
            log_json_escape(lines[idx], escaped, sizeof(escaped));
            RESULT_APPENDF(
                "\"%s\"", escaped);
            free(lines[idx]);
        }
        free(lines);
        RESULT_APPENDF( "]");
        /* ISS-0006: advertise the SSE stream when the caller asked to
         * follow — the CLI only streams (sse_stream_logs) while this
         * endpoint is present in the response. */
        bool follow = false;
        json_extract_bool(args_json, "follow", &follow);
        if (follow) {
            RESULT_GROW;
            int http_port = lmux_http_server_port();
            if (http_port > 0) {
                RESULT_APPENDF(
                    ",\"sse_endpoint\":\"/api/logs/stream\",\"http_port\":%d,\"http_token\":\"%s\"",
                    http_port, lmux_http_server_token());
            } else {
                RESULT_APPENDF(
                    ",\"follow_unavailable\":\"the HTTP log server is off; start the daemon with --http-port N or LMUX_HTTP_PORT=N\"");
            }
        }
        RESULT_APPENDF( "}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- http.info --- Port and token of the optional HTTP log server.
     * Only same-UID peers reach this socket, so this is how the owner (and
     * nobody else) learns the token. */
int cmd_http_info(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        int http_port = lmux_http_server_port();
        if (http_port > 0) {
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"enabled\":true,\"port\":%d,\"token\":\"%s\","
                "\"url\":\"http://127.0.0.1:%d/api/logs?token=%s\"}}",
                http_port, lmux_http_server_token(), http_port, lmux_http_server_token());
        } else {
            RESULT_SETF("{\"ok\":true,\"result\":{\"enabled\":false}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- events --- */
int cmd_events(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name_filter[128] = {0}, cat_filter[128] = {0};
        char after_seq_str[32] = {0};
        json_extract_string(args_json, "name", name_filter, sizeof name_filter);
        json_extract_string(args_json, "category", cat_filter, sizeof cat_filter);
        json_extract_string(args_json, "after_seq", after_seq_str, sizeof after_seq_str);
        /* after_seq is emitted as a bare JSON number, so only digits may
         * pass; anything else could add fields to the reply (which the
         * server then re-reads to set up the stream). */
        for (const char *d = after_seq_str; *d; d++)
            if (*d < '0' || *d > '9') { after_seq_str[0] = 0; break; }
        RESULT_SETF("{\"ok\":true,\"result\":{\"stream\":\"events\"");
        if (name_filter[0])
            RESULT_APPENDF(",\"name_filter\":\"%s\"", lmux_json_esc(name_filter));
        if (cat_filter[0])
            RESULT_APPENDF(",\"category_filter\":\"%s\"", lmux_json_esc(cat_filter));
        if (after_seq_str[0])
            RESULT_APPENDF(",\"after_seq\":%s", after_seq_str);
        RESULT_APPENDF("}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- control.attach (ISS-0029) --- */
int cmd_control_attach(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        /* Persistence is handled by the server: when the first request on a
         * connection is control.attach, serve_client() keeps the connection
         * open and frames every reply as %begin/payload/%end. The dispatch
         * itself only acknowledges. One-shot clients get plain JSON. */
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"control\":true,\"protocol\":1}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- refresh-client (ISS-0029) --- */
int cmd_refresh_client(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char sub[256] = {0}, unsub[64] = {0}, flags[256] = {0};
        json_extract_string(args_json, "subscription", sub, sizeof sub);
        json_extract_string(args_json, "unsubscribe", unsub, sizeof unsub);
        json_extract_string(args_json, "flags", flags, sizeof flags);
        /* Accept the tmux form "-B name:what:format" / "-B name" too. */
        if (!sub[0] && !unsub[0] && flags[0]) {
            const char *b = strstr(flags, "-B");
            if (b) {
                b += 2;
                while (*b == ' ' || *b == '\t') b++;
                char spec[256] = {0};
                snprintf(spec, sizeof spec, "%s", b);
                /* Strip surrounding quotes the shell may have left. */
                size_t sl = strlen(spec);
                if (sl >= 2 && (spec[0] == '\'' || spec[0] == '"') &&
                    spec[sl - 1] == spec[0]) {
                    memmove(spec, spec + 1, sl - 2);
                    spec[sl - 2] = 0;
                }
                if (strchr(spec, ':')) snprintf(sub, sizeof sub, "%s", spec);
                else snprintf(unsub, sizeof unsub, "%s", spec);
            }
        }
        int slot = lmux_control_current_slot();
        if (sub[0]) {
            /* Split name:what:format (format optional). */
            char name[64] = {0}, what[128] = {0}, fmt[128] = {0};
            const char *c1 = strchr(sub, ':');
            if (c1) {
                size_t nl = (size_t)(c1 - sub);
                if (nl >= sizeof name) nl = sizeof name - 1;
                memcpy(name, sub, nl);
                const char *c2 = strchr(c1 + 1, ':');
                if (c2) {
                    size_t wl = (size_t)(c2 - (c1 + 1));
                    if (wl >= sizeof what) wl = sizeof what - 1;
                    memcpy(what, c1 + 1, wl);
                    snprintf(fmt, sizeof fmt, "%s", c2 + 1);
                } else {
                    snprintf(what, sizeof what, "%s", c1 + 1);
                }
            } else {
                snprintf(name, sizeof name, "%s", sub);
            }
            if (slot >= 0 && name[0]) {
                if (lmux_control_subscribe(slot, name, what, fmt) == 0) {
                    char _cl[128];
                    snprintf(_cl, sizeof _cl, "%%subscription-changed %s 1", name);
                    lmux_control_notify("subscription", _cl);
                    RESULT_SETF(
                        "{\"ok\":true,\"result\":{\"subscribed\":\"%s\"}}", lmux_json_esc(name));
                } else {
                    RESULT_SETF(
                        "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"subscribe failed\"}}");
                }
            } else if (slot < 0) {
                /* One-shot client: ack without effect. */
                RESULT_SETF(
                    "{\"ok\":true,\"result\":{\"subscribed\":\"%s\"}}",
                    lmux_json_esc(name[0] ? name : sub));
            } else {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing subscription name\"}}");
            }
            goto done;
        }
        if (unsub[0]) {
            if (slot >= 0) {
                lmux_control_unsubscribe(slot, unsub);
                char _cl[128];
                snprintf(_cl, sizeof _cl, "%%subscription-changed %s 0", unsub);
                lmux_control_notify("subscription", _cl);
            }
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"unsubscribed\":\"%s\"}}", lmux_json_esc(unsub));
            goto done;
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"subscriptions\":[]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- help / list commands --- */
int cmd_help(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"commands\":["
            "\"workspace.create\",\"workspace.list\",\"workspace.close\","
            "\"workspace.select\",\"workspace.current\",\"workspace.rename\","
            "\"workspace.reorder\",\"workspace.refresh\","
            "\"surface.create\",\"surface.list\",\"surface.close\",\"surface.split\","
            "\"surface.focus\",\"surface.send_text\",\"surface.send_key\","
            "\"surface.set_sync_panes\",\"surface.set_window_size\","
            "\"pane.list\",\"pane.focus\",\"pane.resize\",\"pane.focus_dir\","
            "\"notification.create\",\"notification.list\","
            "\"notification.clear\",\"notification.mark_read\","
            "\"notification.ring.add\",\"notification.ring.clear\",\"notification.ring.list\","
            "\"notification.hooks.add\",\"notification.hooks.remove\",\"notification.hooks.list\","
            "\"snapshot.save\",\"snapshot.load\",\"session.save\",\"session.restore\","
            "\"config.get\",\"config.set\",\"workspace.group.create\","
            "\"workspace.group.list\",\"workspace.group.add\",\"workspace.group.remove\","
            "\"agent.spawn\",\"agent.list\",\"agent.stop\","
            "\"read-screen\",\"capture-pane\","
            "\"display-message\",\"events\",\"capabilities\","
            "\"control.attach\",\"refresh-client\","
            "\"last-pane\",\"last-window\",\"move-surface\",\"surface.rename\","
            "\"next-window\",\"previous-window\",\"ping\",\"help\","
            "\"reload-config\",\"workspace.env\","
            "\"pipe-pane\",\"tree\",\"ssh\",\"wait-for\","
            "\"clear-history\",\"respawn-pane\",\"reorder-surface\","
            "\"swap-pane\",\"break-pane\",\"join-pane\""
            "]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- session.save --- */
int cmd_session_save(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        lmux_app_auto_save(app);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"path\":\"%s\"}}", lmux_json_esc(app->auto_save_path));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- session.restore --- */
int cmd_session_restore(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        lmux_app_auto_restore(app);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"path\":\"%s\"}}", lmux_json_esc(app->auto_save_path));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- config.get --- */
int cmd_config_get(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char key[256] = {0};
        json_extract_string(args_json, "key", key, sizeof key);
        if (!app->config) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"no_config\",\"message\":\"config not loaded\"}}");
            goto done;
        }
        if (!key[0]) {
            /* Return full config as JSON */
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"font_family\":\"%s\",\"font_size\":%d,"
                "\"theme\":\"%s\",\"scrollback_lines\":%d,"
                "\"show_sidebar\":%s,\"show_notifications_panel\":%s,"
                "\"auto_save_session\":%s,\"auto_save_interval_sec\":%d,"
                "\"default_shell\":\"%s\","
                "\"agent_claude_code\":\"%s\",\"agent_opencode\":\"%s\","
                "\"agent_codex\":\"%s\",\"agent_aider\":\"%s\",\"agent_goose\":\"%s\","
                "\"log_file\":\"%s\"}}",
                lmux_json_esc(app->config->font_family), app->config->font_size,
                lmux_json_esc(app->config->theme), app->config->scrollback_lines,
                app->config->show_sidebar ? "true" : "false",
                app->config->show_notifications_panel ? "true" : "false",
                app->config->auto_save_session ? "true" : "false",
                app->config->auto_save_interval_sec,
                lmux_json_esc(app->config->default_shell),
                lmux_json_esc(app->config->agent_paths[0]), lmux_json_esc(app->config->agent_paths[1]),
                lmux_json_esc(app->config->agent_paths[2]), lmux_json_esc(app->config->agent_paths[3]),
                lmux_json_esc(app->config->agent_paths[4]), lmux_json_esc(app->config->log_file));
        } else {
            /* Return single key value */
            char val[1024] = {0};
            if (strcmp(key, "font_family") == 0) snprintf(val, sizeof val, "\"%s\"", lmux_json_esc(app->config->font_family));
            else if (strcmp(key, "font_size") == 0) snprintf(val, sizeof val, "%d", app->config->font_size);
            else if (strcmp(key, "theme") == 0) snprintf(val, sizeof val, "\"%s\"", lmux_json_esc(app->config->theme));
            else if (strcmp(key, "scrollback_lines") == 0) snprintf(val, sizeof val, "%d", app->config->scrollback_lines);
            else if (strcmp(key, "show_sidebar") == 0) snprintf(val, sizeof val, "%s", app->config->show_sidebar ? "true" : "false");
            else if (strcmp(key, "auto_save_session") == 0) snprintf(val, sizeof val, "%s", app->config->auto_save_session ? "true" : "false");
            else if (strcmp(key, "auto_save_interval_sec") == 0) snprintf(val, sizeof val, "%d", app->config->auto_save_interval_sec);
            else if (strcmp(key, "default_shell") == 0) snprintf(val, sizeof val, "\"%s\"", lmux_json_esc(app->config->default_shell));
            else if (strcmp(key, "log_file") == 0) snprintf(val, sizeof val, "\"%s\"", lmux_json_esc(app->config->log_file));
        else snprintf(val, sizeof val, "null");
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"key\":\"%s\",\"value\":%s}}", lmux_json_esc(key), val);
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- config.set --- */
int cmd_config_set(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char key[256] = {0}, value[4096] = {0};
        json_extract_string(args_json, "key", key, sizeof key);
        json_extract_string(args_json, "value", value, sizeof value);
        if (!key[0] || !value[0] || !app->config) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing key and/or value\"}}");
            goto done;
        }
        if (strcmp(key, "font_family") == 0) snprintf(app->config->font_family, sizeof app->config->font_family, "%s", value);
        else if (strcmp(key, "font_size") == 0) app->config->font_size = (int)atol(value);
        else if (strcmp(key, "theme") == 0) {
            /* The GUI only offers dark/light (gui/main.py, gui/settings_ui.py)
             * and coerces anything else to light via
             *   set_active(0 if theme == "dark" else 1)
             * so an unvalidated value was accepted, persisted, then silently
             * ignored. Reject it at the boundary instead. */
            if (strcmp(value, "dark") != 0 && strcmp(value, "light") != 0) {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"theme must be 'dark' or 'light'\"}}");
                goto done;
            }
            snprintf(app->config->theme, sizeof app->config->theme, "%s", value);
        }
        else if (strcmp(key, "scrollback_lines") == 0) app->config->scrollback_lines = (int)atol(value);
        else if (strcmp(key, "show_sidebar") == 0) app->config->show_sidebar = (strcmp(value, "true") == 0);
        else if (strcmp(key, "show_notifications_panel") == 0) app->config->show_notifications_panel = (strcmp(value, "true") == 0);
        else if (strcmp(key, "auto_save_session") == 0) {
            app->config->auto_save_session = (strcmp(value, "true") == 0);
            app_apply_session_config(app);   /* takes effect now, not on restart */
        }
        else if (strcmp(key, "auto_save_interval_sec") == 0) {
            app->config->auto_save_interval_sec = (int)atol(value);
            app_apply_session_config(app);
        }
        else if (strcmp(key, "default_shell") == 0) snprintf(app->config->default_shell, sizeof app->config->default_shell, "%s", value);
        else if (strcmp(key, "agent_claude_code") == 0) snprintf(app->config->agent_paths[0], 512, "%s", value);
        else if (strcmp(key, "agent_opencode") == 0) snprintf(app->config->agent_paths[1], 512, "%s", value);
        else if (strcmp(key, "agent_codex") == 0) snprintf(app->config->agent_paths[2], 512, "%s", value);
        else if (strcmp(key, "agent_aider") == 0) snprintf(app->config->agent_paths[3], 512, "%s", value);
        else if (strcmp(key, "agent_goose") == 0) snprintf(app->config->agent_paths[4], 512, "%s", value);
        else if (strcmp(key, "log_file") == 0) {
            /* ISS-0023/N2: confine exactly like snapshot.load's absolute
             * branch — absolute-only inside the data root, reject ~ and
             * relative paths.  An unconstrained log_file lets a socket
             * client append daemon log lines to an arbitrary path
             * (authorized_keys-style target + newline injection, folded
             * above — defense in depth).  Startup-from-config-file keeps
             * the old behavior (operator-owned file); the socket boundary
             * is what must not choose paths. */
            char logroot[1024];
            lmux_data_root(logroot, sizeof logroot);
            if (value[0] == '~' || value[0] != '/' ||
                !path_inside_root(value, logroot)) {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"log_file must be absolute and inside %s\"}}",
                    lmux_json_esc(logroot));
                goto done;
            }
            snprintf(app->config->log_file, sizeof app->config->log_file, "%s", value);
            lmux_log_set_file(app->config->log_file);
        }
        else {
            /* #6: unknown keys used to fall through and still report
             * {"ok":true}, so typos silently discarded the value while
             * telling the user the setting had been applied. */
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"unknown config key\"}}");
            goto done;
        }
        /* Save config to disk */
        char cpath[512];
        lmux_config_path(cpath, sizeof cpath);
        lmux_config_save(app->config, cpath);
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- agent.spawn --- */
int cmd_agent_spawn(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[64] = {0}, command[1024] = {0}, ws_id_str[64] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        json_extract_string(args_json, "command", command, sizeof command);
        json_extract_string(args_json, "workspace_id", ws_id_str, sizeof ws_id_str);
        if (!name[0] || !command[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name and/or command\"}}");
            goto done;
        }
        lmux_workspace *ws = ws_id_str[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id_str))
                                          : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"workspace not found\"}}");
            goto done;
        }
        /* Find or create a surface for the agent */
        lmux_surface *s = lmux_surface_focused(ws);
        if (!s && ws->surfaces.len > 0) s = ws->surfaces.items[0];
        if (!s) s = lmux_surface_create(ws, name);
        if (!s) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"create_failed\",\"message\":\"failed to create surface\"}}");
            goto done;
        }
        /* Split a new pane with the agent command */
        lmux_pane *p = lmux_pane_split(ws, s, LMUX_SPLIT_HORIZONTAL, command, true);
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"create_failed\",\"message\":\"failed to create pane\"}}");
            goto done;
        }
        /* Create agent tracking entry */
        lmux_agent *ag = calloc(1, sizeof *ag);
        ag->id = app->next_agent_id++;
        snprintf(ag->name, sizeof ag->name, "%s", name);
        snprintf(ag->command, sizeof ag->command, "%s", command);
        ag->pid = p->child_pid;
        ag->status = p->child_pid > 0 ? 1 : 0;
        ag->workspace_id = ws->id;
        ag->pane_id = p->id;
        ag->started_at = time(NULL);
        vec_push(&app->agents, ag);
        lmux_event_push(app, "agent.spawned", "agent", "\"id\":%u,\"name\":\"%s\",\"pane_id\":%u", ag->id, lmux_json_esc(name), p->id);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"id\":%u,\"name\":\"%s\",\"pane_id\":%u,\"pid\":%d}}",
            ag->id, lmux_json_esc(name), p->id, (int)ag->pid);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- agent.list --- */
int cmd_agent_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF( "{\"ok\":true,\"result\":{\"agents\":[");
        for (size_t i = 0; i < app->agents.len; i++) {
            lmux_agent *ag = app->agents.items[i];
            RESULT_GROW;
            char _ne[256];
            if (i > 0) RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"id\":%u,\"name\":\"%s\",\"status\":%d,\"workspace_id\":%u,\"pane_id\":%u,\"pid\":%d,\"started_at\":%lld}",
                ag->id, json_escape_str(_ne, sizeof _ne, ag->name), ag->status, ag->workspace_id, ag->pane_id, (int)ag->pid, (long long)ag->started_at);
        }
        RESULT_APPENDF( "]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- agent.stop --- */
int cmd_agent_stop(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char id_str[64] = {0};
        json_extract_string(args_json, "id", id_str, sizeof id_str);
        if (!id_str[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id\"}}");
            goto done;
        }
        lmux_id aid = (lmux_id)atol(id_str);
        lmux_agent *found = NULL;
        for (size_t i = 0; i < app->agents.len; i++) {
            lmux_agent *ag = app->agents.items[i];
            if (ag->id == aid) { found = ag; break; }
        }
        if (!found) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"agent not found\"}}");
            goto done;
        }
        if (found->pid > 0) {
            kill(found->pid, SIGTERM);
            found->status = 0;
            found->pid = 0;
        }
        lmux_event_push(app, "agent.stopped", "agent", "\"id\":%u", found->id);
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- agent.hibernate --- */
int cmd_agent_hibernate(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char id_str[64] = {0};
        json_extract_string(args_json, "id", id_str, sizeof id_str);
        if (!id_str[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id\"}}");
            goto done;
        }
        lmux_id aid = (lmux_id)atol(id_str);
        if (lmux_agent_hibernate(app, aid)) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"hibernate_failed\",\"message\":\"could not hibernate agent\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- agent.resume --- */
int cmd_agent_resume(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char id_str[64] = {0};
        json_extract_string(args_json, "id", id_str, sizeof id_str);
        if (!id_str[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id\"}}");
            goto done;
        }
        lmux_id aid = (lmux_id)atol(id_str);
        if (lmux_agent_resume(app, aid)) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"resume_failed\",\"message\":\"could not resume agent\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- agent.hibernation.status --- */
int cmd_agent_hibernation_status(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        size_t hibernated = 0, active = 0;
        for (size_t i = 0; i < app->agents.len; i++) {
            lmux_agent *a = app->agents.items[i];
            if (a->hibernated) hibernated++;
            else if (a->pid > 0) active++;
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"hibernated\":%zu,\"active\":%zu,\"total\":%zu}}",
            hibernated, active, app->agents.len);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- reload-config (real implementation) --- */
int cmd_reload_config(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        bool ok = false;
        if (app->config) {
            char cpath[512];
            lmux_config_path(cpath, sizeof cpath);
            ok = lmux_config_load(app->config, cpath);
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"reloaded\":%s}}", ok ? "true" : "false");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- capabilities (updated) --- */
int cmd_capabilities(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"capabilities\":["
            "\"workspace.create\",\"workspace.list\",\"workspace.close\","
            "\"workspace.select\",\"workspace.current\",\"workspace.rename\","
            "\"workspace.reorder\",\"workspace.refresh\","
            "\"surface.create\",\"surface.list\",\"surface.close\",\"surface.split\","
            "\"surface.focus\",\"surface.send_text\",\"surface.send_key\","
            "\"surface.set_sync_panes\",\"surface.set_window_size\","
            "\"pane.list\",\"pane.focus\",\"pane.resize\",\"pane.focus_dir\","
            "\"notification.create\",\"notification.list\","
            "\"notification.clear\",\"notification.mark_read\","
            "\"notification.ring.add\",\"notification.ring.clear\",\"notification.ring.list\","
            "\"notification.hooks.add\",\"notification.hooks.remove\",\"notification.hooks.list\","
            "\"snapshot.save\",\"snapshot.load\",\"session.save\",\"session.restore\","
            "\"config.get\",\"config.set\","
            "\"workspace.group.create\",\"workspace.group.list\","
            "\"workspace.group.add\",\"workspace.group.remove\","
            "\"agent.spawn\",\"agent.list\",\"agent.stop\","
            "\"agent.hibernate\",\"agent.resume\",\"agent.hibernation.status\","
            "\"read-screen\",\"capture-pane\","
            "\"display-message\",\"events\",\"capabilities\","
            "\"control.attach\",\"refresh-client\","
            "\"last-pane\",\"last-window\",\"move-surface\",\"surface.rename\","
            "\"next-window\",\"previous-window\",\"ping\",\"help\","
            "\"reload-config\",\"workspace.env\","
            "\"pipe-pane\",\"tree\",\"ssh\",\"wait-for\","
            "\"clear-history\",\"respawn-pane\",\"reorder-surface\","
            "\"swap-pane\",\"break-pane\",\"join-pane\","
            "\"health.live\",\"health.ready\","
            "\"metrics\","
            "\"browser.open\",\"browser.snapshot\",\"browser.click\","
            "\"browser.fill\",\"browser.evaluate\",\"browser.screenshot\","
            "\"browser.list\",\"browser.import\","
            "\"window.create\",\"window.list\",\"window.close\","
            "\"window.focus\",\"window.move-workspace\","
            "\"ssh.session.create\",\"ssh.session.list\",\"ssh.session.kill\","
            "\"ssh.session.save\",\"ssh.session.restore\","
            "\"feed.panel.create\",\"feed.panel.list\",\"feed.panel.close\","
            "\"feed.entry.add\",\"feed.entry.list\",\"feed.panel.clear\","
            "\"search.start\",\"search.next\",\"search.prev\","
            "\"search.cancel\",\"search.status\","
            "\"clipboard.copy\",\"clipboard.paste\",\"clipboard.list\",\"clipboard.clear\","
            "\"template.list\",\"template.create\",\"template.save\",\"template.delete\","
            "\"profile.status\",\"profile.start\",\"profile.stop\",\"profile.list\""
            "]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- list-commands --- Table-driven command registry (M1a). */
int cmd_list_commands(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        size_t count = 0;
        const lmux_cmd_entry *entries = lmux_registry_all(&count);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"commands\":[");
        for (size_t i = 0; i < count; i++) {
            RESULT_GROW;
            if (i > 0) RESULT_APPENDF( ",");
            char _ne[128], _se[256];
            RESULT_APPENDF(
                "{\"name\":\"%s\",\"summary\":\"%s\"}",
                json_escape_str(_ne, sizeof _ne, entries[i].name),
                json_escape_str(_se, sizeof _se, entries[i].summary));
        }
        RESULT_APPENDF( "]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- browser commands --- */
int cmd_browser_open(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char url[2048] = {0};
        json_extract_string(args_json, "url", url, sizeof url);
        if (!url[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_args\",\"message\":\"url required\"}}");
            goto done;
        }
        /* Browser is managed by GUI — daemon just acknowledges */
        lmux_event_push(app, "browser.opened", "browser", "\"url\":\"%s\"", lmux_json_esc(url));
        RESULT_SETF( "{\"ok\":true,\"result\":{\"url\":\"%s\"}}", lmux_json_esc(url));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_browser_snapshot(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"status\":\"snapshot_not_implemented\"}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_browser_click(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char selector[512] = {0};
        json_extract_string(args_json, "selector", selector, sizeof selector);
        if (!selector[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_args\",\"message\":\"selector required\"}}");
            goto done;
        }
        lmux_event_push(app, "browser.clicked", "browser", "\"selector\":\"%s\"", lmux_json_esc(selector));
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_browser_fill(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char selector[512] = {0}, value[2048] = {0};
        json_extract_string(args_json, "selector", selector, sizeof selector);
        json_extract_string(args_json, "value", value, sizeof value);
        if (!selector[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_args\",\"message\":\"selector required\"}}");
            goto done;
        }
        lmux_event_push(app, "browser.filled", "browser",
            "\"selector\":\"%s\",\"value\":\"%s\"", lmux_json_esc(selector), lmux_json_esc(value));
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_browser_evaluate(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char js[4096] = {0};
        json_extract_string(args_json, "js", js, sizeof js);
        if (!js[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_args\",\"message\":\"js required\"}}");
            goto done;
        }
        /* Acknowledge — actual execution happens in GUI */
        lmux_event_push(app, "browser.evaluated", "browser", "\"js_length\":%zu", strlen(js));
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"status\":\"eval_queued\"}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* browser.screenshot (#12): the path used to be taken verbatim from the
     * request, so any same-UID socket client could make the daemon write to an
     * arbitrary location. Confine it to a cache root and reject anything that
     * escapes it. */
int cmd_browser_screenshot(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char req[1024] = {0};
        char root[1024];
        char resolved[2048];
        char esc[2048];

        browser_screenshot_root(root, sizeof root);

        json_extract_string(args_json, "path", req, sizeof req);
        if (!req[0]) {
            snprintf(resolved, sizeof resolved, "%s/screenshot.png", root);
        } else {
            /* A leading "~" is contained by the root, so it is not an escape,
             * but it is always a mistake (it would silently become
             * <root>/~/.bashrc). Reject it rather than quietly rewriting it. */
            if (req[0] == '~') {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"invalid_params\","
                    "\"message\":\"screenshot path must not start with '~'\"}}");
                goto done;
            }
            /* is_safe_path() with a base_dir rejects absolute paths, ".."
             * components, and anything not contained by base_dir. */
            if (!is_safe_path(req, root)) {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"invalid_params\","
                    "\"message\":\"screenshot path must be relative and inside %s\"}}",
                    lmux_json_esc(root));
                goto done;
            }
            snprintf(resolved, sizeof resolved, "%s/%s", root, req);
        }

        json_escape_str(esc, sizeof esc, resolved);
        lmux_event_push(app, "browser.screenshot", "browser", "\"path\":\"%s\"", esc);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"path\":\"%s\"}}", esc);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_browser_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"browsers\":[]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- template.list --- */
int cmd_template_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        /* Built-in templates */
        const char *builtins[] = {"development", "devops", "data-science", "web-dev", "minimal"};
        int nbuiltin = 5;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"templates\":[");
        for (int i = 0; i < nbuiltin; i++) {
            if (i > 0) RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"name\":\"%s\",\"type\":\"builtin\"}", lmux_json_esc(builtins[i]));
        }
        for (int i = 0; i < app->template_count; i++) {
            RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"name\":\"%s\",\"type\":\"custom\"}", lmux_json_esc(app->templates[i]));
        }
        RESULT_APPENDF( "]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- template.create --- */
int cmd_template_create(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[64] = {0};
        json_extract_string(args_json, "template", name, sizeof name);
        if (!name[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing template name\"}}");
            goto done;
        }

        /* Check if it's a built-in or custom template */
        bool found = false;
        const char *builtins[] = {"development", "devops", "data-science", "web-dev", "minimal"};
        for (int i = 0; i < 5; i++) {
            if (strcmp(name, builtins[i]) == 0) { found = true; break; }
        }
        if (!found) {
            for (int i = 0; i < app->template_count; i++) {
                if (strcmp(name, app->templates[i]) == 0) { found = true; break; }
            }
        }
        if (!found) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"template not found\"}}");
            goto done;
        }

        /* Create workspace with template-appropriate title */
        char ws_title[256];
        snprintf(ws_title, sizeof ws_title, "%s workspace", name);
        lmux_workspace *ws = lmux_workspace_create(app, ws_title);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"create_failed\",\"message\":\"could not create workspace\"}}");
            goto done;
        }

        /* Add template-specific surfaces */
        if (strcmp(name, "development") == 0 || strcmp(name, "devops") == 0) {
            /* Dev template: main + terminal + logs */
            lmux_surface *s2 = surface_new(ws);
            snprintf(s2->title, sizeof s2->title, "Terminal");
            vec_push(&ws->surfaces, s2);
            lmux_pane *p2 = pane_new(ws, s2, "terminal");
            vec_push(&s2->panes, p2);

            lmux_surface *s3 = surface_new(ws);
            snprintf(s3->title, sizeof s3->title, "Logs");
            vec_push(&ws->surfaces, s3);
            lmux_pane *p3 = pane_new(ws, s3, "terminal");
            vec_push(&s3->panes, p3);
        } else if (strcmp(name, "web-dev") == 0) {
            /* Web dev: editor + browser + terminal */
            lmux_surface *s2 = surface_new(ws);
            snprintf(s2->title, sizeof s2->title, "Browser");
            vec_push(&ws->surfaces, s2);
            lmux_pane *p2 = pane_new(ws, s2, "terminal");
            vec_push(&s2->panes, p2);

            lmux_surface *s3 = surface_new(ws);
            snprintf(s3->title, sizeof s3->title, "Terminal");
            vec_push(&ws->surfaces, s3);
            lmux_pane *p3 = pane_new(ws, s3, "terminal");
            vec_push(&s3->panes, p3);
        }

        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"workspace_id\":%u,\"title\":\"%s\",\"template\":\"%s\"}}",
            ws->id, JESC(ws_title), JESC(name));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- template.save --- */
int cmd_template_save(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[64] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        if (!name[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name\"}}");
            goto done;
        }
        if (app->template_count >= 32) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"limit_reached\",\"message\":\"too many templates\"}}");
            goto done;
        }
        snprintf(app->templates[app->template_count], sizeof app->templates[0], "%s", name);
        app->template_count++;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"name\":\"%s\"}}", JESC(name));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- template.delete --- */
int cmd_template_delete(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[64] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        if (!name[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name\"}}");
            goto done;
        }
        /* Cannot delete built-in templates */
        const char *builtins[] = {"development", "devops", "data-science", "web-dev", "minimal"};
        for (int i = 0; i < 5; i++) {
            if (strcmp(name, builtins[i]) == 0) {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"forbidden\",\"message\":\"cannot delete built-in template\"}}");
                goto done;
            }
        }
        /* Find and remove custom template */
        bool found = false;
        for (int i = 0; i < app->template_count; i++) {
            if (strcmp(name, app->templates[i]) == 0) {
                /* Shift remaining templates */
                for (int j = i; j < app->template_count - 1; j++) {
                    memmove(app->templates[j], app->templates[j + 1],
                            sizeof app->templates[0]);
                }
                app->template_count--;
                found = true;
                break;
            }
        }
        if (!found) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"template not found\"}}");
            goto done;
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- profile.status --- */
int cmd_profile_status(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        long elapsed = 0;
        if (app->profile_active) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            elapsed = (now.tv_sec - app->profile_start.tv_sec) * 1000 +
                      (now.tv_nsec - app->profile_start.tv_nsec) / 1000000;
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"active\":%s,\"label\":\"%s\",\"elapsed_ms\":%ld}}",
            app->profile_active ? "true" : "false",
            JESC(app->profile_label), elapsed);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- profile.start --- */
int cmd_profile_start(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char label[128] = {0};
        json_extract_string(args_json, "label", label, sizeof label);
        if (!label[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing label\"}}");
            goto done;
        }
        if (app->profile_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"already_active\",\"message\":\"profiling already active\"}}");
            goto done;
        }
        app->profile_active = true;
        snprintf(app->profile_label, sizeof app->profile_label, "%s", label);
        clock_gettime(CLOCK_MONOTONIC, &app->profile_start);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"label\":\"%s\"}}", JESC(label));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- profile.stop --- */
int cmd_profile_stop(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (!app->profile_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_active\",\"message\":\"no profiling session active\"}}");
            goto done;
        }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - app->profile_start.tv_sec) * 1000 +
                      (now.tv_nsec - app->profile_start.tv_nsec) / 1000000;

        /* Store result */
        int idx = app->profile_result_count % 32;
        snprintf(app->profile_results[idx].label, sizeof app->profile_results[idx].label,
            "%s", app->profile_label);
        app->profile_results[idx].elapsed_ms = elapsed;
        app->profile_result_count++;

        app->profile_active = false;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"label\":\"%s\",\"elapsed_ms\":%ld}}",
            JESC(app->profile_label), elapsed);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- profile.list --- */
int cmd_profile_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"results\":[");
        int count = app->profile_result_count < 32 ? app->profile_result_count : 32;
        int start = (app->profile_result_count - count + 32) % 32;
        for (int i = 0; i < count; i++) {
            int idx = (start + i) % 32;
            if (i > 0) RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"label\":\"%s\",\"elapsed_ms\":%ld}",
                JESC(app->profile_results[idx].label),
                app->profile_results[idx].elapsed_ms);
        }
        RESULT_APPENDF( "],\"count\":%d}}", count);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- browser.import --- */
int cmd_browser_import(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char source[64] = {0}, path[1024] = {0};
        json_extract_string(args_json, "source", source, sizeof source);
        json_extract_string(args_json, "path", path, sizeof path);

        if (!source[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing source\"}}");
            goto done;
        }
        if (!path[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing path\"}}");
            goto done;
        }

        /* Read file */
        FILE *fp = fopen(path, "r");
        if (!fp) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"file_error\",\"message\":\"cannot open file\"}}");
            goto done;
        }
        fseek(fp, 0, SEEK_END);
        long fsize = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (fsize <= 0 || fsize > 1024 * 1024) {
            fclose(fp);
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"file_error\",\"message\":\"file too large or empty\"}}");
            goto done;
        }
        char *fbuf = malloc(fsize + 1);
        if (!fbuf) { fclose(fp); goto done; }
        size_t fgot = fread(fbuf, 1, (size_t)fsize, fp);
        fbuf[fgot] = '\0';   /* short read: parse what we actually got */
        fclose(fp);

        /* Create feed panel */
        char panel_title[256];
        snprintf(panel_title, sizeof panel_title, "Imported from %s", source);
        lmux_feed_panel *panel = lmux_feed_panel_create(app, panel_title, "bookmark");
        if (!panel) {
            free(fbuf);
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"create_failed\",\"message\":\"could not create panel\"}}");
            goto done;
        }

        int count = 0;

        /* Parse bookmarks — support simple JSON array and Chrome format */
        if (strcmp(source, "chrome") == 0) {
            /* Chrome format: {roots:{bookmark_bar:{children:[...]}}} */
            /* Simple substring search for "url" fields in the JSON */
            const char *p = fbuf;
            while ((p = strstr(p, "\"url\"")) != NULL) {
                p += 5;
                /* Skip : and whitespace */
                while (*p == ' ' || *p == ':') p++;
                if (*p == '"') {
                    p++;
                    const char *end = strchr(p, '"');
                    if (end && end - p < 1024) {
                        char url[1024] = {0};
                        snprintf(url, (size_t)(end - p) + 1, "%s", p);
                        /* Find closest "name" before this url */
                        char name[256] = {0};
                        const char *name_search = fbuf;
                        const char *last_name = NULL;
                        while (name_search < p - 5) {
                            const char *n = strstr(name_search, "\"name\"");
                            if (!n || n >= p - 5) break;
                            last_name = n;
                            name_search = n + 6;
                        }
                        if (last_name) {
                            const char *np = last_name + 6;
                            while (*np == ' ' || *np == ':') np++;
                            if (*np == '"') {
                                np++;
                                const char *nend = strchr(np, '"');
                                if (nend && nend - np < 256)
                                    snprintf(name, (size_t)(nend - np) + 1, "%s", np);
                            }
                        }
                        if (!name[0]) snprintf(name, sizeof name, "Bookmark");

                        char text[1280];
                        snprintf(text, sizeof text, "[%s] %s", name, url);
                        lmux_feed_entry_add(app, panel->id, "bookmark", "chrome", text);
                        count++;
                    }
                }
            }
        } else {
            /* Simple format: [{title, url, folder}, ...] */
            const char *p = fbuf;
            while ((p = strstr(p, "\"url\"")) != NULL) {
                p += 5;
                while (*p == ' ' || *p == ':') p++;
                if (*p == '"') {
                    p++;
                    const char *end = strchr(p, '"');
                    if (end && end - p < 1024) {
                        char url[1024] = {0};
                        snprintf(url, (size_t)(end - p) + 1, "%s", p);

                        char title[256] = {0};
                        const char *ts = strstr(fbuf, "\"title\"");
                        if (ts && ts < p - 5) {
                            const char *tp = ts + 7;
                            while (*tp == ' ' || *tp == ':') tp++;
                            if (*tp == '"') {
                                tp++;
                                const char *tend = strchr(tp, '"');
                                if (tend && tend - tp < 256)
                                    snprintf(title, (size_t)(tend - tp) + 1, "%s", tp);
                            }
                        }
                        if (!title[0]) snprintf(title, sizeof title, "Bookmark");

                        char text[1280];
                        snprintf(text, sizeof text, "[%s] %s", title, url);
                        lmux_feed_entry_add(app, panel->id, "bookmark",
                            source[0] ? source : "json", text);
                        count++;
                    }
                }
            }
        }

        free(fbuf);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"panel_id\":%u,\"count\":%d}}",
            panel->id, count);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- SSH session commands --- */
int cmd_ssh_session_create(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char host[256] = {0}, user[128] = {0}, key_path[512] = {0};
        json_extract_string(args_json, "host", host, sizeof host);
        json_extract_string(args_json, "user", user, sizeof user);
        json_extract_string(args_json, "key_path", key_path, sizeof key_path);
        if (!host[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing host\"}}");
            goto done;
        }
        lmux_ssh_session *s = lmux_ssh_session_create(app, host,
            user[0] ? user : NULL, key_path[0] ? key_path : NULL);
        if (s) {
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"session_id\":%u,\"host\":\"%s\"}}",
                s->id, lmux_json_esc(s->host));
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"create_failed\",\"message\":\"could not create session\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_ssh_session_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF( "{\"ok\":true,\"result\":{\"sessions\":[");
        for (size_t i = 0; i < app->ssh_sessions.len; i++) {
            lmux_ssh_session *s = app->ssh_sessions.items[i];
            if (i > 0) RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"id\":%u,\"host\":\"%s\",\"user\":\"%s\",\"active\":%s}",
                s->id, lmux_json_esc(s->host), lmux_json_esc(s->user), s->active ? "true" : "false");
        }
        RESULT_APPENDF( "]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_ssh_session_kill(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char s_id[64] = {0};
        json_extract_string(args_json, "id", s_id, sizeof s_id);
        if (!s_id[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id\"}}");
            goto done;
        }
        lmux_id sid = (lmux_id)atol(s_id);
        if (lmux_ssh_session_kill(app, sid)) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"session not found\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_ssh_session_save(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char path[512] = {0};
        json_extract_string(args_json, "path", path, sizeof path);
        if (!path[0]) {
            const char *home = getenv("HOME");
            snprintf(path, sizeof path, "%s/.local/share/lmux/ssh_sessions.json",
                home ? home : "/tmp");
        }
        if (lmux_ssh_session_save(app, path)) {
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"path\":\"%s\"}}", lmux_json_esc(path));
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"save_failed\",\"message\":\"could not save sessions\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_ssh_session_restore(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char path[512] = {0};
        json_extract_string(args_json, "path", path, sizeof path);
        if (!path[0]) {
            const char *home = getenv("HOME");
            snprintf(path, sizeof path, "%s/.local/share/lmux/ssh_sessions.json",
                home ? home : "/tmp");
        }
        if (lmux_ssh_session_restore(app, path)) {
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"path\":\"%s\"}}", lmux_json_esc(path));
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"restore_failed\",\"message\":\"could not restore sessions\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- Feed panel commands --- */
int cmd_feed_panel_create(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char title[256] = {0}, filter[256] = {0};
        json_extract_string(args_json, "title", title, sizeof title);
        json_extract_string(args_json, "filter", filter, sizeof filter);
        lmux_feed_panel *p = lmux_feed_panel_create(app, title[0] ? title : NULL,
            filter[0] ? filter : NULL);
        if (p) {
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"panel_id\":%u,\"title\":\"%s\"}}",
                p->id, lmux_json_esc(p->title));
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"create_failed\",\"message\":\"could not create panel\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_feed_panel_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF( "{\"ok\":true,\"result\":{\"panels\":[");
        for (size_t i = 0; i < app->feed_panels.len; i++) {
            lmux_feed_panel *p = app->feed_panels.items[i];
            if (i > 0) RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"id\":%u,\"title\":\"%s\",\"filter\":\"%s\",\"entry_count\":%zu}",
                p->id, lmux_json_esc(p->title), lmux_json_esc(p->filter), lmux_feed_entry_count(app, p->id));
        }
        RESULT_APPENDF( "]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_feed_panel_close(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char p_id[64] = {0};
        json_extract_string(args_json, "id", p_id, sizeof p_id);
        if (!p_id[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id\"}}");
            goto done;
        }
        lmux_id pid = (lmux_id)atol(p_id);
        if (lmux_feed_panel_close(app, pid)) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"panel not found\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_feed_entry_add(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char p_id[64] = {0}, event_type[64] = {0}, source[128] = {0}, text[2048] = {0};
        json_extract_string(args_json, "panel_id", p_id, sizeof p_id);
        json_extract_string(args_json, "event_type", event_type, sizeof event_type);
        json_extract_string(args_json, "source", source, sizeof source);
        json_extract_string(args_json, "text", text, sizeof text);
        if (!p_id[0] || !text[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing panel_id or text\"}}");
            goto done;
        }
        lmux_id pid = (lmux_id)atol(p_id);
        if (lmux_feed_entry_add(app, pid, event_type[0] ? event_type : NULL,
            source[0] ? source : NULL, text)) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"add_failed\",\"message\":\"could not add entry\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_feed_entry_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char p_id[64] = {0};
        json_extract_string(args_json, "panel_id", p_id, sizeof p_id);
        if (!p_id[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing panel_id\"}}");
            goto done;
        }
        lmux_id pid = (lmux_id)atol(p_id);
        size_t count = lmux_feed_entry_count(app, pid);
        /* `entries` lets clients (such as the lmux-feeds extension) read a
         * panel back; `count` is kept for existing callers. */
        RESULT_SETF("{\"ok\":true,\"result\":{\"count\":%zu,\"entries\":[", count);
        size_t n = 0;
        for (size_t ei = 0; ei < app->feed_entries.len; ei++) {
            lmux_feed_entry *entry = app->feed_entries.items[ei];
            if (entry->panel_id != pid) continue;
            RESULT_APPENDF("%s{\"seq\":%llu,\"event_type\":\"%s\",\"source\":\"%s\",\"text\":\"%s\",\"timestamp\":%lld}",
                n++ ? "," : "", (unsigned long long)entry->seq, JESC(entry->event_type),
                JESC(entry->source), JESC(entry->text), (long long)entry->timestamp);
        }
        RESULT_APPENDF("]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_feed_panel_clear(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char p_id[64] = {0};
        json_extract_string(args_json, "panel_id", p_id, sizeof p_id);
        if (!p_id[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing panel_id\"}}");
            goto done;
        }
        lmux_id pid = (lmux_id)atol(p_id);
        if (lmux_feed_panel_clear(app, pid)) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"clear_failed\",\"message\":\"could not clear panel\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- file_explorer.navigate --- */
int cmd_file_explorer_navigate(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (!app->file_explorer.active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"file explorer not open\"}}");
            goto done;
        }
        char path[1024] = {0};
        json_extract_string(args_json, "path", path, sizeof path);
        if (!path[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing path\"}}");
            goto done;
        }
        /* Validate path exists and is a directory */
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"directory not found: %s\"}}",
                lmux_json_esc(path));
            goto done;
        }
        file_explorer_scan_dir(&app->file_explorer, path);
        file_explorer_apply_sort(&app->file_explorer);
        app->file_explorer.active = true;
        app->file_explorer.selected_index = 0;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"path\":\"%s\",\"count\":%d}}",
            JESC(app->file_explorer.current_path), app->file_explorer.entry_count);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- file_explorer.list --- */
int cmd_file_explorer_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (!app->file_explorer.active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"file explorer not open\"}}");
            goto done;
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"path\":\"%s\",\"entries\":[",
            JESC(app->file_explorer.current_path));
        int visible = 0;
        for (int i = 0; i < app->file_explorer.entry_count; i++) {
            lmux_file_entry *e = &app->file_explorer.entries[i];
            /* Apply filter */
            if (app->file_explorer.filter[0] &&
                !strcasestr(e->name, app->file_explorer.filter))
                continue;
            RESULT_GROW;
            char _ne[512], _pe[1024];
            if (visible > 0) RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"name\":\"%s\",\"path\":\"%s\",\"is_dir\":%s,\"size\":%lld,\"mtime\":%lld}",
                json_escape_str(_ne, sizeof _ne, e->name),
                json_escape_str(_pe, sizeof _pe, e->path),
                e->is_dir ? "true" : "false",
                (long long)e->size, (long long)e->mtime);
            visible++;
        }
        RESULT_APPENDF(
            "],\"count\":%d,\"selected\":%d,\"filter\":\"%s\",\"sort_mode\":%d}}",
            visible, app->file_explorer.selected_index,
            JESC(app->file_explorer.filter), app->file_explorer.sort_mode);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- file_explorer.open --- */
int cmd_file_explorer_open(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        /* Open file explorer at a path, or current path if not specified */
        char path[1024] = {0};
        json_extract_string(args_json, "path", path, sizeof path);
        if (!path[0]) {
            /* Default to "/" or current working directory */
            if (app->ws_current && app->ws_current->cwd[0]) {
                snprintf(path, sizeof path, "%s", app->ws_current->cwd);
            } else {
                snprintf(path, sizeof path, "/");
            }
        }
        /* Validate path exists and is a directory */
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"directory not found: %s\"}}",
                lmux_json_esc(path));
            goto done;
        }
        file_explorer_scan_dir(&app->file_explorer, path);
        file_explorer_apply_sort(&app->file_explorer);
        app->file_explorer.active = true;
        app->file_explorer.selected_index = 0;
        app->file_explorer.filter[0] = '\0';
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"path\":\"%s\",\"count\":%d}}",
            JESC(app->file_explorer.current_path), app->file_explorer.entry_count);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- file_explorer.refresh --- */
int cmd_file_explorer_refresh(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (!app->file_explorer.active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"file explorer not open\"}}");
            goto done;
        }
        /* Copy path before scan_dir overwrites current_path */
        char refresh_path[1024];
        snprintf(refresh_path, sizeof refresh_path, "%s", app->file_explorer.current_path);
        file_explorer_scan_dir(&app->file_explorer, refresh_path);
        file_explorer_apply_sort(&app->file_explorer);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"path\":\"%s\",\"count\":%d}}",
            JESC(app->file_explorer.current_path), app->file_explorer.entry_count);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- file_explorer.filter --- */
int cmd_file_explorer_filter(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (!app->file_explorer.active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"file explorer not open\"}}");
            goto done;
        }
        char filter[256] = {0};
        json_extract_string(args_json, "filter", filter, sizeof filter);
        snprintf(app->file_explorer.filter, sizeof app->file_explorer.filter, "%s", filter);
        app->file_explorer.selected_index = 0;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"filter\":\"%s\",\"count\":%d}}",
            JESC(app->file_explorer.filter), file_explorer_entry_count(&app->file_explorer));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- file_explorer.sort --- */
int cmd_file_explorer_sort(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (!app->file_explorer.active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"file explorer not open\"}}");
            goto done;
        }
        char mode[32] = {0};
        json_extract_string(args_json, "mode", mode, sizeof mode);
        if (strcmp(mode, "name") == 0) app->file_explorer.sort_mode = FILE_SORT_NAME;
        else if (strcmp(mode, "size") == 0) app->file_explorer.sort_mode = FILE_SORT_SIZE;
        else if (strcmp(mode, "time") == 0) app->file_explorer.sort_mode = FILE_SORT_TIME;
        else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"invalid sort mode: %s\"}}",
                lmux_json_esc(mode));
            goto done;
        }
        file_explorer_apply_sort(&app->file_explorer);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"sort_mode\":%d}}", app->file_explorer.sort_mode);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- file_explorer.open_file --- */
int cmd_file_explorer_open_file(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (!app->file_explorer.active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"file explorer not open\"}}");
            goto done;
        }
        char name[256] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        if (!name[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name\"}}");
            goto done;
        }
        /* Find the entry */
        int idx = -1;
        for (int i = 0; i < app->file_explorer.entry_count; i++) {
            if (strcmp(app->file_explorer.entries[i].name, name) == 0) {
                idx = i;
                break;
            }
        }
        if (idx < 0) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"entry not found: %s\"}}",
                lmux_json_esc(name));
            goto done;
        }
        lmux_file_entry *e = &app->file_explorer.entries[idx];
        if (e->is_dir) {
            /* Navigate into directory */
            file_explorer_scan_dir(&app->file_explorer, e->path);
            file_explorer_apply_sort(&app->file_explorer);
            app->file_explorer.selected_index = 0;
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"type\":\"directory\",\"path\":\"%s\",\"count\":%d}}",
                JESC(app->file_explorer.current_path), app->file_explorer.entry_count);
        } else {
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"type\":\"file\",\"name\":\"%s\",\"path\":\"%s\",\"size\":%lld}}",
                JESC(e->name), JESC(e->path), (long long)e->size);
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- file_explorer.create_dir --- */
int cmd_file_explorer_create_dir(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (!app->file_explorer.active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"file explorer not open\"}}");
            goto done;
        }
        char dirname[256] = {0};
        json_extract_string(args_json, "name", dirname, sizeof dirname);
        if (!dirname[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name\"}}");
            goto done;
        }
        /* Security: reject path traversal in directory name */
        if (!is_safe_path(dirname, app->file_explorer.current_path)) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"directory name contains traversal sequences\"}}");
            goto done;
        }
        /* Build full path */
        char fullpath[1024];
        if (app->file_explorer.current_path[strlen(app->file_explorer.current_path) - 1] == '/')
            snprintf(fullpath, sizeof fullpath, "%s%s", app->file_explorer.current_path, dirname);
        else
            snprintf(fullpath, sizeof fullpath, "%s/%s", app->file_explorer.current_path, dirname);
        if (mkdir(fullpath, 0755) != 0) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"create_failed\",\"message\":\"failed to create directory: %s\"}}",
                lmux_json_esc(dirname));
            goto done;
        }
        /* Refresh directory listing — copy path first since scan_dir overwrites current_path */
        {
            char _rp[1024];
            snprintf(_rp, sizeof _rp, "%s", app->file_explorer.current_path);
            file_explorer_scan_dir(&app->file_explorer, _rp);
        }
        file_explorer_apply_sort(&app->file_explorer);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"name\":\"%s\",\"path\":\"%s\"}}",
            JESC(dirname), JESC(fullpath));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- file_explorer.delete --- */
int cmd_file_explorer_delete(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (!app->file_explorer.active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"file explorer not open\"}}");
            goto done;
        }
        char name[256] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        if (!name[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name\"}}");
            goto done;
        }
        /* Security: reject path traversal in file name */
        if (strchr(name, '/') || strstr(name, "..")) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"file name contains path separators\"}}");
            goto done;
        }
        /* Find the entry */
        int idx = -1;
        for (int i = 0; i < app->file_explorer.entry_count; i++) {
            if (strcmp(app->file_explorer.entries[i].name, name) == 0) {
                idx = i;
                break;
            }
        }
        if (idx < 0) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"entry not found: %s\"}}",
                lmux_json_esc(name));
            goto done;
        }
        lmux_file_entry *e = &app->file_explorer.entries[idx];
        int ret;
        if (e->is_dir) {
            ret = rmdir(e->path);
        } else {
            ret = unlink(e->path);
        }
        if (ret != 0) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"delete_failed\",\"message\":\"failed to delete: %s\"}}",
                lmux_json_esc(name));
            goto done;
        }
        /* Refresh directory listing — copy path first since scan_dir overwrites current_path */
        {
            char _rp[1024];
            snprintf(_rp, sizeof _rp, "%s", app->file_explorer.current_path);
            file_explorer_scan_dir(&app->file_explorer, _rp);
        }
        file_explorer_apply_sort(&app->file_explorer);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"name\":\"%s\"}}", JESC(name));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- file_explorer.rename --- */
int cmd_file_explorer_rename(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (!app->file_explorer.active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"file explorer not open\"}}");
            goto done;
        }
        char old_name[256] = {0}, new_name[256] = {0};
        json_extract_string(args_json, "old_name", old_name, sizeof old_name);
        json_extract_string(args_json, "new_name", new_name, sizeof new_name);
        if (!old_name[0] || !new_name[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing old_name or new_name\"}}");
            goto done;
        }
        /* Security: reject path traversal in file names */
        if (strchr(old_name, '/') || strstr(old_name, "..") ||
            strchr(new_name, '/') || strstr(new_name, "..")) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"file name contains path separators\"}}");
            goto done;
        }
        /* Find the entry */
        int idx = -1;
        for (int i = 0; i < app->file_explorer.entry_count; i++) {
            if (strcmp(app->file_explorer.entries[i].name, old_name) == 0) {
                idx = i;
                break;
            }
        }
        if (idx < 0) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"entry not found: %s\"}}",
                lmux_json_esc(old_name));
            goto done;
        }
        lmux_file_entry *e = &app->file_explorer.entries[idx];
        /* Build new path */
        char newpath[1024];
        if (app->file_explorer.current_path[strlen(app->file_explorer.current_path) - 1] == '/')
            snprintf(newpath, sizeof newpath, "%s%s", app->file_explorer.current_path, new_name);
        else
            snprintf(newpath, sizeof newpath, "%s/%s", app->file_explorer.current_path, new_name);
        if (rename(e->path, newpath) != 0) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"rename_failed\",\"message\":\"failed to rename: %s\"}}",
                lmux_json_esc(old_name));
            goto done;
        }
        /* Refresh directory listing — copy path first since scan_dir overwrites current_path */
        {
            char _rp[1024];
            snprintf(_rp, sizeof _rp, "%s", app->file_explorer.current_path);
            file_explorer_scan_dir(&app->file_explorer, _rp);
        }
        file_explorer_apply_sort(&app->file_explorer);
        {
            char _old[256], _new[256];
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"old_name\":\"%s\",\"new_name\":\"%s\"}}",
                json_escape_str(_old, sizeof _old, old_name),
                json_escape_str(_new, sizeof _new, new_name));
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- file_explorer.search --- */
int cmd_file_explorer_search(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (!app->file_explorer.active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"file explorer not open\"}}");
            goto done;
        }
        char query[256] = {0};
        json_extract_string(args_json, "query", query, sizeof query);
        if (!query[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing query\"}}");
            goto done;
        }
        /* Search entries matching query */
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"query\":\"%s\",\"matches\":[", JESC(query));
        int match_count = 0;
        for (int i = 0; i < app->file_explorer.entry_count; i++) {
            lmux_file_entry *e = &app->file_explorer.entries[i];
            if (strcasestr(e->name, query)) {
                RESULT_GROW;
                char _ne[512], _pe[1024];
                if (match_count > 0) RESULT_APPENDF( ",");
                RESULT_APPENDF(
                    "{\"name\":\"%s\",\"path\":\"%s\",\"is_dir\":%s}",
                    json_escape_str(_ne, sizeof _ne, e->name),
                    json_escape_str(_pe, sizeof _pe, e->path),
                    e->is_dir ? "true" : "false");
                match_count++;
            }
        }
        RESULT_APPENDF( "],\"count\":%d}}", match_count);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- file_explorer.close --- */
int cmd_file_explorer_close(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        app->file_explorer.active = false;
        app->file_explorer.entry_count = 0;
        app->file_explorer.filter[0] = '\0';
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- search.start --- */
int cmd_search_start(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char query[256] = {0};
        json_extract_string(args_json, "query", query, sizeof query);
        bool case_sensitive = false;
        json_extract_bool(args_json, "case_sensitive", &case_sensitive);
        bool whole_words = false;
        json_extract_bool(args_json, "whole_words", &whole_words);
        bool regex = false;
        json_extract_bool(args_json, "regex", &regex);
        char scope[16] = "current";
        json_extract_string(args_json, "scope", scope, sizeof scope);

        if (!query[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing query\"}}");
            goto done;
        }

        lmux_workspace *ws = lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = lmux_pane_focused(ws);
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }

        /* Activate search */
        app->search_active = true;
        snprintf(app->search_query, sizeof app->search_query, "%s", query);
        app->search_case_sensitive = case_sensitive;
        app->search_whole_words = whole_words;
        app->search_regex = regex;
        snprintf(app->search_scope, sizeof app->search_scope, "%s", scope);
        app->search_pane = p;
        app->search_match_count = 0;  /* simplified: no actual content search */
        app->search_current_match = 0;

        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"query\":\"%s\",\"active\":true,"
            "\"case_sensitive\":%s,\"whole_words\":%s,\"regex\":%s,\"scope\":\"%s\"}}",
            p->id, JESC(query),
            case_sensitive ? "true" : "false",
            whole_words ? "true" : "false",
            regex ? "true" : "false",
            lmux_json_esc(scope));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- search.next --- */
int cmd_search_next(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (!app->search_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"no active search\"}}");
            goto done;
        }
        /* Move to next match (simplified: cycle through matches) */
        if (app->search_match_count > 0) {
            app->search_current_match = (app->search_current_match + 1) % app->search_match_count;
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"match_index\":%d,\"match_count\":%d}}",
            app->search_current_match, app->search_match_count);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- search.prev --- */
int cmd_search_prev(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (!app->search_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"no active search\"}}");
            goto done;
        }
        /* Move to previous match (simplified: cycle through matches) */
        if (app->search_match_count > 0) {
            app->search_current_match--;
            if (app->search_current_match < 0)
                app->search_current_match = app->search_match_count - 1;
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"match_index\":%d,\"match_count\":%d}}",
            app->search_current_match, app->search_match_count);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- search.cancel --- */
int cmd_search_cancel(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        bool was_active = app->search_active;
        app->search_active = false;
        app->search_query[0] = '\0';
        app->search_match_count = 0;
        app->search_current_match = 0;
        app->search_pane = NULL;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"active\":false,\"was_active\":%s}}",
            was_active ? "true" : "false");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- search.status --- */
int cmd_search_status(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (app->search_active) {
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"active\":true,\"query\":\"%s\","
                "\"match_count\":%d,\"current_match\":%d,"
                "\"case_sensitive\":%s,\"whole_words\":%s,\"regex\":%s,\"scope\":\"%s\"}}",
                JESC(app->search_query),
                app->search_match_count, app->search_current_match,
                app->search_case_sensitive ? "true" : "false",
                app->search_whole_words ? "true" : "false",
                app->search_regex ? "true" : "false",
                lmux_json_esc(app->search_scope));
        } else {
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"active\":false}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- previously advertised but never dispatched -------------------------
 * These names were listed in --help (and five in is_readonly_cmd) while
 * having no handler, so every one returned unknown_command. The
 * subsystems all existed; only the dispatch was missing. */
/* ssh.list — same payload as the already-working ssh.session.list */
int cmd_ssh_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF( "{\"ok\":true,\"result\":{\"sessions\":[");
        for (size_t i = 0; i < app->ssh_sessions.len; i++) {
            lmux_ssh_session *s = app->ssh_sessions.items[i];
            if (i > 0) RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"id\":%u,\"host\":\"%s\",\"user\":\"%s\",\"active\":%s}",
                s->id, lmux_json_esc(s->host), lmux_json_esc(s->user), s->active ? "true" : "false");
        }
        RESULT_APPENDF( "]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* ssh.connect <host> [user] [key] — create a session and attach it */
int cmd_ssh_connect(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char host[256] = {0}, user[128] = {0}, key[512] = {0}, pane_id[64] = {0};
        json_extract_string(args_json, "host", host, sizeof host);
        json_extract_string(args_json, "user", user, sizeof user);
        json_extract_string(args_json, "key_path", key, sizeof key);
        json_extract_string(args_json, "pane_id", pane_id, sizeof pane_id);
        if (!host[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"host required\"}}");
            goto done;
        }
        lmux_ssh_session *s = lmux_ssh_session_create(app, host,
                                                      user[0] ? user : NULL,
                                                      key[0] ? key : NULL);
        if (!s) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"internal\",\"message\":\"ssh session create failed\"}}");
            goto done;
        }
        if (pane_id[0]) lmux_ssh_session_attach(s, (lmux_id)atol(pane_id));
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"id\":%u,\"host\":\"%s\",\"user\":\"%s\"}}",
            s->id, lmux_json_esc(s->host), lmux_json_esc(s->user));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* ssh.disconnect <session_id> */
int cmd_ssh_disconnect(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char sid[64] = {0};
        json_extract_string(args_json, "session_id", sid, sizeof sid);
        if (!sid[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"session_id required\"}}");
            goto done;
        }
        if (!lmux_ssh_session_detach(app, (lmux_id)atol(sid))) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"ssh session not found\"}}");
            goto done;
        }
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* focus.history [count] — most recent focus changes, newest first */
int cmd_focus_history(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char nbuf[32] = {0};
        /* The CLI sends this argument as "count"; accept "n" too. */
        json_extract_string(args_json, "count", nbuf, sizeof nbuf);
        if (!nbuf[0])
            json_extract_string(args_json, "n", nbuf, sizeof nbuf);
        int want = nbuf[0] ? atoi(nbuf) : 20;
        if (want <= 0 || want > 100) want = 20;
        struct lmux_focus_entry entries[100];
        int got = lmux_focus_history_recent(&app->focus_history, want, entries);
        RESULT_GROW;
        RESULT_SETF( "{\"ok\":true,\"result\":{\"entries\":[");
        if (written < 0) written = 0;
        for (int i = 0; i < got; i++) {
            RESULT_GROW;
            RESULT_APPENDF(
                "%s{\"pane_id\":\"%s\",\"workspace_id\":\"%s\",\"timestamp\":%lld,"
                "\"duration_ms\":%lld}",
                i ? "," : "", lmux_json_esc(entries[i].pane_id), lmux_json_esc(entries[i].workspace_id),
                (long long)entries[i].timestamp, (long long)entries[i].duration_ms);
        }
        RESULT_GROW;
        RESULT_APPENDF( "]}}");
        result[written] = 0;
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* naming.suggest [cwd] — see the naming helpers above. */
int cmd_naming_suggest(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char cwd[1024] = {0};
        json_extract_string(args_json, "cwd", cwd, sizeof cwd);
        if (!cwd[0]) {
            /* Default to the focused workspace's first pane directory, else $HOME. */
            const char *home = getenv("HOME");
            snprintf(cwd, sizeof cwd, "%s", home ? home : "");
        }
        naming_fingerprint fp = naming_fingerprint_of(cwd);
        const char *cached = naming_cache_get(app, cwd, &fp);
        if (cached) {
            RESULT_GROW;
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"suggestions\":[%s]}}", cached);
            result[written] = 0;
            goto done;
        }
        char names[LMUX_NAMING_MAX_SUGGESTIONS][256];
        size_t n = 0;

        /* 1. git repo name (+ repo:branch) — skipped entirely when cwd is
         * provably not in a repository, so a plain directory costs no fork. */
        static const char *const GIT_TOPLEVEL[] = {"git", "rev-parse", "--show-toplevel", NULL};
        static const char *const GIT_BRANCH[] = {"git", "rev-parse", "--abbrev-ref", "HEAD", NULL};
        char toplevel[1024] = {0}, branch[256] = {0};
        if (naming_in_git_repo(cwd)) {
            naming_run(cwd, GIT_TOPLEVEL, toplevel, sizeof toplevel);
            if (toplevel[0]) {
                char repo[256] = {0};
                naming_basename(toplevel, repo, sizeof repo);
                naming_add(names, &n, repo);
                naming_run(cwd, GIT_BRANCH, branch, sizeof branch);
                if (branch[0] && strcmp(branch, "main") != 0 &&
                    strcmp(branch, "master") != 0) {
                    char combined[512];
                    snprintf(combined, sizeof combined, "%s:%s", repo, branch);
                    naming_add(names, &n, combined);
                }
            }
        }

        /* 2. package.json name */
        char pkg[256] = {0};
        naming_package_json_name(cwd, pkg, sizeof pkg);
        naming_add(names, &n, pkg);

        /* 3. directory basename */
        char base[256] = {0};
        naming_basename(cwd, base, sizeof base);
        naming_add(names, &n, base);

        /* 4. basename (project type) */
        const char *ptype = naming_project_type(cwd);
        if (ptype && base[0]) {
            char combined[512];
            snprintf(combined, sizeof combined, "%s (%s)", base, ptype);
            naming_add(names, &n, combined);
        }

        RESULT_GROW;
        RESULT_SETF( "{\"ok\":true,\"result\":{\"suggestions\":[");
        if (written < 0) written = 0;
        /* Build the comma-joined body once: it is both the response payload
         * and the value memoised for repeat calls. */
        char joined[1024] = {0};
        size_t jl = 0;
        for (size_t i = 0; i < n; i++) {
            char item[600];
            int k = snprintf(item, sizeof item, "%s\"%s\"",
                             i ? "," : "", lmux_json_esc(names[i]));
            if (k < 0 || (size_t)k >= sizeof item) continue;
            /* Only whole elements go into the cached copy: a truncated one
             * would be replayed later as invalid JSON. */
            if (jl + (size_t)k >= sizeof joined) break;
            memcpy(joined + jl, item, (size_t)k + 1);
            jl += (size_t)k;
            RESULT_APPENDF("%s", item);
        }
        naming_cache_store(app, cwd, joined, &fp);
        RESULT_GROW;
        RESULT_APPENDF( "]}}");
        result[written] = 0;
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}
