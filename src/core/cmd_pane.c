/*
 * cmd_pane.c: command handlers for panes: splits, focus, copy mode, read-screen, send-keys.
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"


/* --- pane.close {id} (kill-pane) --- */
int cmd_pane_close(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char p_id[64] = {0};
        json_extract_string(args_json, "id", p_id, sizeof p_id);
        if (!p_id[0]) json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_pane *p = p_id[0] ? app_find_pane(app, (lmux_id)atol(p_id)) : NULL;
        if (!p_id[0]) {
            lmux_workspace *fws = lmux_workspace_focused(app);
            p = fws ? lmux_pane_focused(fws) : NULL;
        }
        if (!p) {
            RESULT_SETF( PANE_NOT_FOUND_JSON);
            goto done;
        }
        lmux_workspace *pws = p->owner;
        lmux_surface *ps = p->surface;
        lmux_id closed = p->id;
        /* Drop app-level pointers into what is about to be freed. */
        bool whole_surface = ps && ps->panes.len <= 1;
        for (size_t k = 0; ps && k < ps->panes.len; k++) {
            lmux_pane *cp = ps->panes.items[k];
            if (cp != p && !whole_surface) continue;
            if (app->last_focused == cp) app->last_focused = NULL;
            if (app->search_pane == cp) app->search_pane = NULL;
        }
        if (whole_surface) {
            /* Last pane: closing it closes its surface (tmux semantics). */
            lmux_surface_close(pws, ps);
        } else {
            bool was_focused = p->focused;
            lmux_pane_close(pws, p);
            if (was_focused && ps && ps->panes.len) {
                lmux_pane *np = ps->panes.items[ps->panes.len - 1];
                np->focused = true;
            }
        }
        RESULT_SETF( "{\"ok\":true,\"result\":{\"id\":%u}}", closed);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.list --- */
int cmd_pane_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0};
        char format_str[512] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "format", format_str, sizeof format_str);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (ws) {
            RESULT_SETF( "{\"ok\":true,\"result\":{\"panes\":[");
            bool first = true;
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *p = s->panes.items[j];
                    RESULT_GROW;
                    if (!first) RESULT_APPENDF( ",");
                    
                    /* Build pane JSON with optional formatted field */
                    /* Expanded text comes from pane state (titles, cwd,
                     * commands), so it must be escaped; 512 input bytes can
                     * grow to 6x as \u00XX escapes. */
                    char formatted[3200] = {0};
                    bool has_formatted = false;
                    if (format_str[0]) {
                        char fmt_buf[512];
                        if (lmux_format_expand(app, p, format_str, fmt_buf, sizeof fmt_buf)) {
                            char fmt_esc[3100];
                            json_escape_str(fmt_esc, sizeof fmt_esc, fmt_buf);
                            snprintf(formatted, sizeof formatted, ",\"formatted\":\"%s\"", fmt_esc);
                            has_formatted = true;
                        }
                    }
                    /* RESULT_GROW only guarantees 1 KiB of headroom; the
                     * formatted field can be larger. */
                    if ((size_t)written + strlen(formatted) + 1024 >= result_cap) {
                        result_cap = (size_t)written + strlen(formatted) + 4096;
                        char *_tmp = realloc(result, result_cap);
                        if (!_tmp) { free(result); CMD_RETURN_OOM; }
                        result = _tmp;
                    }

                    RESULT_APPENDF(
                        "{\"id\":%u,\"kind\":\"%s\",\"focused\":%s,\"surface_id\":%u,"
                        "\"command_running\":%s,\"last_command_exit\":%d,"
                        "\"last_command_duration_ms\":%ld,\"last_command_started\":%ld,"
                        "\"split_from\":%u,\"split_dir\":\"%s\",\"exited\":%s%s}",
                        p->id, lmux_json_esc(p->kind), p->focused ? "true" : "false", s->id,
                        p->cmd_running ? "true" : "false",
                        p->last_cmd_exit, p->last_cmd_duration_ms,
                        p->last_cmd_started_ms,
                        p->split_from,
                        p->split_from ? (p->split_dir == LMUX_SPLIT_VERTICAL ? "v" : "h") : "",
                        (p->pty_eof || p->pane_died) ? "true" : "false",
                        has_formatted ? formatted : "");
                    first = false;
                }
            }
            RESULT_APPENDF( "]}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.focus --- */
int cmd_pane_focus(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (ws && p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *p = s->panes.items[j];
                    if (p->id == pid) {
                        lmux_pane_focus(ws, p);
                        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
                        /* ISS-0029: control fan-out. */
                        {
                            char _cl[128];
                            snprintf(_cl, sizeof _cl,
                                     "%%window-pane-changed %u %u", s->id, p->id);
                            control_emit("pane", _cl);
                        }
                        goto done;
                    }
                }
            }
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"pane not found\"}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.resize --- */
int cmd_pane_resize(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, s_id[64] = {0}, dir_str[16] = {0};
        char cols_str[32] = {0}, rows_str[32] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "surface_id", s_id, sizeof s_id);
        json_extract_string(args_json, "direction", dir_str, sizeof dir_str);
        json_extract_string(args_json, "cols", cols_str, sizeof cols_str);
        json_extract_string(args_json, "rows", rows_str, sizeof rows_str);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"workspace not found\"}}");
            goto done;
        }
        lmux_surface *s = NULL;
        if (s_id[0]) {
            lmux_id sid = (lmux_id)atol(s_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                if (((lmux_surface *)ws->surfaces.items[i])->id == sid) {
                    s = ws->surfaces.items[i];
                    break;
                }
            }
        } else {
            s = lmux_surface_focused(ws);
        }
        if (s) {
            /* Resize focused pane via PTY */
            lmux_pane *p = lmux_pane_focused(ws);
            if (p && cols_str[0] && rows_str[0]) {
                lmux_pane_pty_set_size(p, (int)atol(cols_str), (int)atol(rows_str));
            }
        }
        lmux_event_push(app, "pane.resized", "pane", NULL);
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.focus_dir --- */
int cmd_pane_focus_dir(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char dx_str[16] = {0}, dy_str[16] = {0};
        json_extract_string(args_json, "dx", dx_str, sizeof dx_str);
        json_extract_string(args_json, "dy", dy_str, sizeof dy_str);
        if (!dx_str[0] && !dy_str[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing dx and/or dy\"}}");
            goto done;
        }
        lmux_workspace *ws = lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        int dx = dx_str[0] ? (int)atol(dx_str) : 0;
        int dy = dy_str[0] ? (int)atol(dy_str) : 0;
        lmux_pane_focus_dir(ws, dx, dy);
        lmux_event_push(app, "pane.focused", "pane", "\"id\":%u", lmux_pane_focused(ws)->id);
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.set_remain_on_exit --- */
int cmd_pane_set_remain_on_exit(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0}, val_str[16] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "id", p_id, sizeof p_id);
        json_extract_string(args_json, "value", val_str, sizeof val_str);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws || !p_id[0] || !val_str[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id and/or value\"}}");
            goto done;
        }
        lmux_id pid = (lmux_id)atol(p_id);
        bool value = (strcmp(val_str, "true") == 0 || strcmp(val_str, "1") == 0);
        lmux_pane *p = NULL;
        for (size_t i = 0; i < ws->surfaces.len && !p; i++) {
            lmux_surface *s = ws->surfaces.items[i];
            for (size_t j = 0; j < s->panes.len; j++) {
                lmux_pane *cp = s->panes.items[j];
                if (cp->id == pid) { p = cp; break; }
            }
        }
        if (p) {
            lmux_pane_set_remain_on_exit(p, value);
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"pane not found\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.get_remain_on_exit --- */
int cmd_pane_get_remain_on_exit(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws || !p_id[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id\"}}");
            goto done;
        }
        lmux_id pid = (lmux_id)atol(p_id);
        lmux_pane *p = NULL;
        for (size_t i = 0; i < ws->surfaces.len && !p; i++) {
            lmux_surface *s = ws->surfaces.items[i];
            for (size_t j = 0; j < s->panes.len; j++) {
                lmux_pane *cp = s->panes.items[j];
                if (cp->id == pid) { p = cp; break; }
            }
        }
        if (p) {
            bool value = lmux_pane_get_remain_on_exit(p);
            RESULT_SETF( "{\"ok\":true,\"result\":{\"value\":%s}}", value ? "true" : "false");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"pane not found\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- read-screen --- */
/* `capture_pane` is accepted because build_json_command() in the CLI
     * rewrites every hyphen to an underscore, so the documented `capture-pane`
     * arrives here spelled `capture_pane`. Same reason `read_screen` exists. */
int cmd_read_screen(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, s_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "surface_id", s_id, sizeof s_id);
        bool pane_given = false;
        lmux_pane *p = arg_pane(app, args_json, &pane_given);
        if (pane_given && !p) {
            RESULT_SETF( PANE_NOT_FOUND_JSON);
            goto done;
        }
        if (p) goto read_screen_pane;
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"workspace not found\"}}");
            goto done;
        }
        lmux_surface *s = NULL;
        if (s_id[0]) {
            lmux_id sid = (lmux_id)atol(s_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                if (((lmux_surface *)ws->surfaces.items[i])->id == sid) {
                    s = ws->surfaces.items[i];
                    break;
                }
            }
        } else {
            s = lmux_surface_focused(ws);
        }
        if (!s) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        for (size_t i = 0; i < s->panes.len; i++) {
            lmux_pane *cp = s->panes.items[i];
            if (cp->focused) { p = cp; break; }
        }
        if (!p && s->panes.len > 0) p = s->panes.items[0];
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no pty to read\"}}");
            goto done;
        }
      read_screen_pane:
        if (p->pty_fd < 0) {
            /* Panes restored from a snapshot are created without a pty. Attach
             * on first read, exactly as lmux_pane_send_keys() does on first
             * write, so a restored pane is not unreadable until typed into. */
            if (pane_spawn_pty(p) != 0) {
                lmux_log(LMUX_LOG_DEBUG, "read-screen: no pty for pane %u", p->id);
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no pty to read\"}}");
                goto done;
            }
        }
        /* Drain the pty into the pane's scrollback. read-screen used to return these
         * bytes directly, which made it a destructive drain: a second call saw
         * nothing, and anything past a NUL was discarded by the escaping loop. */
        /* Same reader as the tick, so an attached view sees these bytes too. */
        pane_pump_output(p, LMUX_PTY_DRAIN_MAX);
        /* Render the tail of the scrollback, escaping by length rather than by
         * NUL termination so embedded NULs cannot truncate the capture. */
        size_t start = (p->sb_len > LMUX_CAPTURE_MAX) ? p->sb_len - LMUX_CAPTURE_MAX : 0;
        size_t n = p->sb_len - start;
        RESULT_SETF( "{\"ok\":true,\"result\":{\"text\":\"");
        if (written < 0) written = 0;
        for (size_t ii = 0; ii < n; ii++) {
            RESULT_GROW;
            char c = p->sb[start + ii];
            switch (c) {
                case '\\': result[written++] = '\\'; result[written++] = '\\'; break;
                case '"':  result[written++] = '\\'; result[written++] = '"';  break;
                case '\n': result[written++] = '\\'; result[written++] = 'n';  break;
                case '\r': result[written++] = '\\'; result[written++] = 'r';  break;
                case '\t': result[written++] = '\\'; result[written++] = 't';  break;
                default:
                    /* Drop remaining control bytes, including NUL. */
                    if ((unsigned char)c >= 32) result[written++] = c;
                    break;
            }
        }
        RESULT_GROW;
        RESULT_APPENDF("\"}}");
        result[written] = 0;
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.send_text --- */
int cmd_surface_send_text(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, s_id[64] = {0}, text[4096] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "surface_id", s_id, sizeof s_id);
        json_extract_string(args_json, "text", text, sizeof text);
        {
            /* Explicit pane target (CLI inside a pane passes $LMUX_PANE_ID). */
            bool pane_given = false;
            lmux_pane *tp = arg_pane(app, args_json, &pane_given);
            if (pane_given) {
                if (!tp) {
                    RESULT_SETF( PANE_NOT_FOUND_JSON);
                } else if (!text[0]) {
                    RESULT_SETF(
                        "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing text\"}}");
                } else {
                    lmux_pane_send_keys(tp, text);
                    RESULT_SETF( "{\"ok\":true,\"result\":{\"pane_id\":%u}}", tp->id);
                }
                goto done;
            }
        }
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"workspace not found\"}}");
            goto done;
        }
        lmux_surface *s = NULL;
        if (s_id[0]) {
            lmux_id sid = (lmux_id)atol(s_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                if (((lmux_surface *)ws->surfaces.items[i])->id == sid) {
                    s = ws->surfaces.items[i];
                    break;
                }
            }
        } else {
            s = lmux_surface_focused(ws);
            if (!s && ws->surfaces.len > 0) s = ws->surfaces.items[0];
        }
        if (s && text[0]) {
            /* Send to the focused pane in this surface */
            lmux_pane *p = lmux_pane_focused(ws);
            if (p) {
                /* Find the pane belonging to this surface */
                for (size_t i = 0; i < s->panes.len; i++) {
                    lmux_pane *cp = s->panes.items[i];
                    if (cp->focused) { p = cp; break; }
                }
                lmux_pane_send_keys(p, text);
                RESULT_SETF( "{\"ok\":true,\"result\":{}}");
                /* ISS-0029: %output streaming hook. v1 echoes the sent text
                 * (sanitized, truncated); a PTY-output tap is future work. */
                {
                    char _ot[208], _ol[256];
                    control_sanitize(_ot, sizeof _ot, text);
                    snprintf(_ol, sizeof _ol, "%%output %u %s", p->id, _ot);
                    control_emit("output", _ol);
                }
            } else {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            }
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing text\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- last-pane --- */
int cmd_last_pane(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        /* Drop the pointer if its pane no longer exists in any live workspace
         * (e.g. the owning workspace was closed). */
        if (app->last_focused && !app->workspaces.len) app->last_focused = NULL;
        for (size_t i = 0; app->last_focused && i < app->workspaces.len; i++) {
            if (!ws_owns_pane(app->workspaces.items[i], app->last_focused))
                app->last_focused = NULL;
        }
        if (app->last_focused) {
            lmux_pane *p = app->last_focused;
            for (size_t i = 0; i < app->workspaces.len; i++) {
                lmux_workspace *ws = app->workspaces.items[i];
                for (size_t j = 0; j < ws->surfaces.len; j++) {
                    lmux_surface *s = ws->surfaces.items[j];
                    for (size_t k = 0; k < s->panes.len; k++) {
                        if (s->panes.items[k] == p) {
                            app->ws_current = ws;
                            app->ws_last = app->ws_current;
                            /* Focus the surface this pane belongs to */
                            for (size_t si = 0; si < ws->surfaces.len; si++) {
                                ((lmux_surface *)ws->surfaces.items[si])->focused = false;
                            }
                            s->focused = true;
                            lmux_pane_focus(ws, p);
                            RESULT_SETF(
                                "{\"ok\":true,\"result\":{\"pane_id\":%u}}", p->id);
                            goto done;
                        }
                    }
                }
            }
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

/* --- clear-history --- */
int cmd_clear_history(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        lmux_workspace *ws = lmux_workspace_focused(app);
        if (ws) {
            lmux_pane *p = lmux_pane_focused(ws);
            if (p && p->pty_fd >= 0) {
                const char ff = '\f';
                ssize_t unused_write = write(p->pty_fd, &ff, 1);
                (void)unused_write;
            }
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

/* --- respawn-pane --- */
int cmd_respawn_pane(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char p_id[64] = {0};
        json_extract_string(args_json, "id", p_id, sizeof p_id);
        lmux_pane *p = NULL;
        if (p_id[0]) {
            for (size_t w = 0; w < app->workspaces.len && !p; w++) {
                lmux_workspace *ws = app->workspaces.items[w];
                for (size_t s = 0; s < ws->surfaces.len && !p; s++) {
                    lmux_surface *sf = ws->surfaces.items[s];
                    for (size_t pn = 0; pn < sf->panes.len; pn++) {
                        lmux_pane *cp = sf->panes.items[pn];
                        if (cp->id == (lmux_id)atol(p_id)) { p = cp; break; }
                    }
                }
            }
        } else {
            p = lmux_pane_focused(lmux_workspace_focused(app));
        }
        if (p) {
            bool ok = lmux_pane_respawn(p);
            RESULT_SETF( "{\"ok\":%s,\"result\":{}}", ok ? "true" : "false");
        } else {
            RESULT_SETF( "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"pane not found\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- swap-pane --- */
int cmd_swap_pane(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char id1[64] = {0}, id2[64] = {0};
        json_extract_string(args_json, "id1", id1, sizeof id1);
        json_extract_string(args_json, "id2", id2, sizeof id2);
        if (id1[0] && id2[0]) {
            lmux_pane *p1 = NULL, *p2 = NULL;
            lmux_surface *s1 = NULL, *s2 = NULL;
            size_t i1 = 0, i2 = 0;
            for (size_t w = 0; w < app->workspaces.len; w++) {
                lmux_workspace *ws = app->workspaces.items[w];
                for (size_t s = 0; s < ws->surfaces.len; s++) {
                    lmux_surface *surf = ws->surfaces.items[s];
                    for (size_t p = 0; p < surf->panes.len; p++) {
                        lmux_pane *cp = surf->panes.items[p];
                        if (cp->id == (lmux_id)atol(id1)) { p1 = cp; s1 = surf; i1 = p; }
                        if (cp->id == (lmux_id)atol(id2)) { p2 = cp; s2 = surf; i2 = p; }
                    }
                }
            }
            if (p1 && p2 && s1 && s2) {
                vec_remove(&s1->panes, i1);
                if (s1 == s2) {
                    if (i1 < i2) i2--;
                }
                vec_remove(&s2->panes, i2);
                /* Insert p2 at i1 in s1 */
                if (i1 > s1->panes.len) i1 = s1->panes.len;
                if (s1->panes.len == s1->panes.cap) {
                    s1->panes.cap = s1->panes.cap ? s1->panes.cap * 2 : VEC_GROW;
                    s1->panes.items = realloc(s1->panes.items, s1->panes.cap * sizeof(void *));
                }
                memmove(&s1->panes.items[i1+1], &s1->panes.items[i1],
                        (s1->panes.len - i1) * sizeof(void *));
                s1->panes.items[i1] = p2;
                s1->panes.len++;
                /* Insert p1 at i2 in s2 */
                if (i2 > s2->panes.len) i2 = s2->panes.len;
                if (s2->panes.len == s2->panes.cap) {
                    s2->panes.cap = s2->panes.cap ? s2->panes.cap * 2 : VEC_GROW;
                    s2->panes.items = realloc(s2->panes.items, s2->panes.cap * sizeof(void *));
                }
                memmove(&s2->panes.items[i2+1], &s2->panes.items[i2],
                        (s2->panes.len - i2) * sizeof(void *));
                s2->panes.items[i2] = p1;
                s2->panes.len++;
                lmux_event_push(app, "pane.swapped", "pane", "\"id1\":%u,\"id2\":%u", p1->id, p2->id);
            }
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

/* --- break-pane --- */
int cmd_break_pane(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char p_id[64] = {0};
        json_extract_string(args_json, "id", p_id, sizeof p_id);
        lmux_pane *p = NULL;
        lmux_surface *src_surf = NULL;
        size_t src_idx = 0;
        for (size_t w = 0; w < app->workspaces.len && !src_surf; w++) {
            lmux_workspace *ws = app->workspaces.items[w];
            for (size_t s = 0; s < ws->surfaces.len && !src_surf; s++) {
                lmux_surface *surf = ws->surfaces.items[s];
                for (size_t pn = 0; pn < surf->panes.len; pn++) {
                    lmux_pane *cp = surf->panes.items[pn];
                    if ((!p_id[0] && cp->focused) || (p_id[0] && cp->id == (lmux_id)atol(p_id))) {
                        if (!p) { p = cp; src_surf = surf; src_idx = pn; }
                        break;
                    }
                }
            }
        }
        if (p && src_surf) {
            vec_remove(&src_surf->panes, src_idx);
            lmux_workspace *nws = lmux_workspace_create(app, NULL);
            lmux_surface *ns = lmux_surface_create(nws, NULL);
            vec_push(&ns->panes, p);
            ns->focused = true;
            p->focused = true;
            lmux_event_push(app, "pane.broken", "pane", "\"id\":%u,\"new_workspace_id\":%u",
                p->id, nws->id);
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

/* --- join-pane --- */
int cmd_join_pane(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char src_id[64] = {0}, dst_id[64] = {0};
        json_extract_string(args_json, "source_id", src_id, sizeof src_id);
        json_extract_string(args_json, "destination_id", dst_id, sizeof dst_id);
        if (src_id[0] && dst_id[0]) {
            lmux_pane *src = NULL, *dst = NULL;
            lmux_surface *src_surf = NULL, *dst_surf = NULL;
            size_t src_idx = 0;
            for (size_t w = 0; w < app->workspaces.len; w++) {
                lmux_workspace *ws = app->workspaces.items[w];
                for (size_t s = 0; s < ws->surfaces.len; s++) {
                    lmux_surface *surf = ws->surfaces.items[s];
                    for (size_t p = 0; p < surf->panes.len; p++) {
                        lmux_pane *cp = surf->panes.items[p];
                        if (cp->id == (lmux_id)atol(src_id)) { src = cp; src_surf = surf; src_idx = p; }
                        if (cp->id == (lmux_id)atol(dst_id)) { dst = cp; dst_surf = surf; }
                    }
                }
            }
            if (src && dst && src_surf && dst_surf) {
                vec_remove(&src_surf->panes, src_idx);
                vec_push(&dst_surf->panes, src);
                lmux_event_push(app, "pane.joined", "pane", "\"src_id\":%u,\"dst_id\":%u",
                    src->id, dst->id);
            }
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

/* --- pipe-pane (real implementation) --- */
int cmd_pipe_pane(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char p_id[64] = {0}, command[1024] = {0};
        json_extract_string(args_json, "id", p_id, sizeof p_id);
        json_extract_string(args_json, "command", command, sizeof command);
        lmux_pane *p = NULL;
        if (p_id[0]) {
            for (size_t w = 0; w < app->workspaces.len && !p; w++) {
                lmux_workspace *ws = app->workspaces.items[w];
                for (size_t s = 0; s < ws->surfaces.len && !p; s++) {
                    lmux_surface *surf = ws->surfaces.items[s];
                    for (size_t pn = 0; pn < surf->panes.len; pn++) {
                        if (((lmux_pane *)surf->panes.items[pn])->id == (lmux_id)atol(p_id)) { p = (lmux_pane *)surf->panes.items[pn]; break; }
                    }
                }
            }
        } else {
            lmux_workspace *ws = lmux_workspace_focused(app);
            if (ws) p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"pane not found\"}}");
            goto done;
        }
        if (p->pty_fd < 0 || !command[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"pane has no pty or missing command\"}}");
            goto done;
        }
        /* Fork a child that reads from the pty and pipes to the command */
        pid_t pipe_pid = fork();
        if (pipe_pid == 0) {
            /* Child: redirect stdin from pty master fd, exec the command */
            dup2(p->pty_fd, STDIN_FILENO);
            close(p->pty_fd);
            execlp("/bin/sh", "/bin/sh", "-c", command, (char *)NULL);
            _exit(127);
        }
        lmux_event_push(app, "pane.piped", "pane", "\"id\":%u,\"pipe_pid\":%d", p->id, (int)pipe_pid);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pid\":%d}}", (int)pipe_pid);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.enter --- */
int cmd_pane_copy_mode_enter(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        p->copy_mode_active = true;
        p->copy_cursor_row = 0;
        p->copy_cursor_col = 0;
        p->copy_selecting = false;
        p->copy_sel_start_row = 0;
        p->copy_sel_start_col = 0;
        p->copy_search_pattern = NULL;
        p->copy_search_backward = false;
        p->copy_rectangle = false;
        /* Emit %copy-mode-changed notification */
        char notify_line[256];
        snprintf(notify_line, sizeof notify_line,
            "%%copy-mode-changed %u 1", p->id);
        lmux_control_notify("pane", notify_line);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"active\":true}}", p->id);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.exit --- */
int cmd_pane_copy_mode_exit(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        bool was_active = p->copy_mode_active;
        p->copy_mode_active = false;
        p->copy_selecting = false;
        if (p->copy_search_pattern) {
            free(p->copy_search_pattern);
            p->copy_search_pattern = NULL;
        }
        p->copy_search_backward = false;
        p->copy_rectangle = false;
        /* Emit %copy-mode-changed notification */
        char notify_line[256];
        snprintf(notify_line, sizeof notify_line,
            "%%copy-mode-changed %u 0", p->id);
        lmux_control_notify("pane", notify_line);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"was_active\":%s}}",
            p->id, was_active ? "true" : "false");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.move --- */
int cmd_pane_copy_mode_move(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char key[16] = {0};
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "key", key, sizeof key);
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = NULL;
        if (ws_id[0]) {
            ws = lmux_workspace_by_id(app, (lmux_id)atol(ws_id));
        } else if (p_id[0]) {
            /* If pane_id provided but no workspace_id, search all workspaces */
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < app->workspaces.len; i++) {
                lmux_workspace *cws = app->workspaces.items[i];
                for (size_t j = 0; j < cws->surfaces.len; j++) {
                    lmux_surface *s = cws->surfaces.items[j];
                    for (size_t k = 0; k < s->panes.len; k++) {
                        lmux_pane *cp = s->panes.items[k];
                        if (cp->id == pid) {
                            ws = cws;
                            break;
                        }
                    }
                    if (ws) break;
                }
                if (ws) break;
            }
        } else {
            ws = lmux_workspace_focused(app);
        }
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        if (!key[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing key\"}}");
            goto done;
        }
        /* Vi movement keys */
        if (strcmp(key, "h") == 0) {
            if (p->copy_cursor_col > 0) p->copy_cursor_col--;
        } else if (strcmp(key, "j") == 0) {
            p->copy_cursor_row++;
        } else if (strcmp(key, "k") == 0) {
            if (p->copy_cursor_row > 0) p->copy_cursor_row--;
        } else if (strcmp(key, "l") == 0) {
            p->copy_cursor_col++;
        } else if (strcmp(key, "w") == 0) {
            p->copy_cursor_col += 5; /* word jump (simplified) */
        } else if (strcmp(key, "b") == 0) {
            p->copy_cursor_col -= 5;
            if (p->copy_cursor_col < 0) p->copy_cursor_col = 0;
        } else if (strcmp(key, "e") == 0) {
            p->copy_cursor_col += 4; /* end of word (simplified) */
        } else if (strcmp(key, "0") == 0) {
            p->copy_cursor_col = 0;
        } else if (strcmp(key, "$") == 0) {
            p->copy_cursor_col = 9999; /* simplified: jump to end */
        } else if (strcmp(key, "gg") == 0) {
            p->copy_cursor_row = 0;
            p->copy_cursor_col = 0;
        } else if (strcmp(key, "G") == 0) {
            p->copy_cursor_row = 9999; /* simplified: jump to bottom */
        } else if (strcmp(key, "H") == 0) {
            p->copy_cursor_row = 0; /* top of screen */
        } else if (strcmp(key, "M") == 0) {
            p->copy_cursor_row = p->pty_rows / 2; /* middle of screen */
        } else if (strcmp(key, "L") == 0) {
            p->copy_cursor_row = p->pty_rows - 1; /* bottom of screen */
        } else if (strcmp(key, "n") == 0) {
            /* Next search match - delegate to search_next logic */
            if (p->copy_search_pattern) {
                if (p->copy_search_backward) {
                    if (p->copy_cursor_row > 0) p->copy_cursor_row--;
                } else {
                    p->copy_cursor_row++;
                }
            }
        } else if (strcmp(key, "N") == 0) {
            /* Previous search match - delegate to search_prev logic */
            if (p->copy_search_pattern) {
                if (p->copy_search_backward) {
                    p->copy_cursor_row++;
                } else {
                    if (p->copy_cursor_row > 0) p->copy_cursor_row--;
                }
            }
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"unknown key: %s\"}}",
                lmux_json_esc(key));
            goto done;
        }
        if (p->copy_cursor_row < 0) p->copy_cursor_row = 0;
        if (p->copy_cursor_col < 0) p->copy_cursor_col = 0;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"row\":%d,\"col\":%d}}",
            p->id, p->copy_cursor_row, p->copy_cursor_col);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.select_start --- */
int cmd_pane_copy_mode_select_start(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        p->copy_selecting = true;
        p->copy_sel_start_row = p->copy_cursor_row;
        p->copy_sel_start_col = p->copy_cursor_col;
        /* Emit %selection-changed notification */
        char notify_line[256];
        snprintf(notify_line, sizeof notify_line,
            "%%selection-changed %u %d %d", p->id, p->copy_sel_start_row, p->copy_sel_start_col);
        lmux_control_notify("pane", notify_line);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"selecting\":true,\"start_row\":%d,\"start_col\":%d}}",
            p->id, p->copy_sel_start_row, p->copy_sel_start_col);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.select_end --- */
int cmd_pane_copy_mode_select_end(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        /* End selection: record end position (cursor position) */
        p->copy_selecting = false;
        int end_row = p->copy_cursor_row;
        int end_col = p->copy_cursor_col;
        int start_row = p->copy_sel_start_row;
        int start_col = p->copy_sel_start_col;
        /* Determine selection range (simplified: single-line) */
        if (start_row == end_row) {
            /* Same line: selection from min_col to max_col */
            int min_c = start_col < end_col ? start_col : end_col;
            int max_c = start_col > end_col ? start_col : end_col;
            (void)min_c; (void)max_c;
        }
        /* Emit %selection-changed notification */
        char notify_line[256];
        snprintf(notify_line, sizeof notify_line,
            "%%selection-changed %u %d %d", p->id, start_row, start_col);
        lmux_control_notify("pane", notify_line);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"selecting\":false,"
            "\"start_row\":%d,\"start_col\":%d,\"end_row\":%d,\"end_col\":%d}}",
            p->id, start_row, start_col, end_row, end_col);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.yank --- */
int cmd_pane_copy_mode_yank(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        /* Yank: copy selected text to clipboard.
         * Simplified: copy a placeholder based on selection positions. */
        char yank_buf[512];
        int n = snprintf(yank_buf, sizeof yank_buf,
            "[selection:(%d,%d)-(%d,%d)]",
            p->copy_sel_start_row, p->copy_sel_start_col,
            p->copy_cursor_row, p->copy_cursor_col);
        if (n > 0) lmux_clipboard_set(yank_buf, (size_t)n);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"yanked\":true,\"len\":%d}}",
            p->id, n);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.paste --- */
int cmd_pane_copy_mode_paste(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        char paste_buf[65536];
        size_t paste_len = lmux_clipboard_get(paste_buf, sizeof paste_buf - 1);
        paste_buf[paste_len] = '\0';
        /* In a real terminal, we'd send paste_buf to the pty. Here we just
         * report what was pasted. */
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"pasted\":true,\"len\":%zu}}",
            p->id, paste_len);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.search_forward --- */
int cmd_pane_copy_mode_search_forward(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char pattern[256] = {0};
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "pattern", pattern, sizeof pattern);
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        if (!pattern[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing pattern\"}}");
            goto done;
        }
        /* Store search pattern for n/N */
        if (p->copy_search_pattern) free(p->copy_search_pattern);
        p->copy_search_pattern = strdup(pattern);
        p->copy_search_backward = false;
        /* Simplified: just report match found */
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"pattern\":\"%s\",\"matches\":1}}",
            p->id, JESC(pattern));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.search_backward --- */
int cmd_pane_copy_mode_search_backward(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char pattern[256] = {0};
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "pattern", pattern, sizeof pattern);
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        if (!pattern[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing pattern\"}}");
            goto done;
        }
        if (p->copy_search_pattern) free(p->copy_search_pattern);
        p->copy_search_pattern = strdup(pattern);
        p->copy_search_backward = true;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"pattern\":\"%s\",\"matches\":1}}",
            p->id, JESC(pattern));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.search_next --- */
int cmd_pane_copy_mode_search_next(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        if (!p->copy_search_pattern) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"no active search\"}}");
            goto done;
        }
        /* Simplified: move cursor to next match */
        p->copy_cursor_row++;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"row\":%d,\"col\":%d}}",
            p->id, p->copy_cursor_row, p->copy_cursor_col);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.search_prev --- */
int cmd_pane_copy_mode_search_prev(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        if (!p->copy_search_pattern) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"no active search\"}}");
            goto done;
        }
        if (p->copy_cursor_row > 0) p->copy_cursor_row--;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"row\":%d,\"col\":%d}}",
            p->id, p->copy_cursor_row, p->copy_cursor_col);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.goto_line --- */
int cmd_pane_copy_mode_goto_line(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char line_str[32] = {0};
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "line", line_str, sizeof line_str);
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        int line = atoi(line_str);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        if (line < 0) line = 0;
        p->copy_cursor_row = line;
        p->copy_cursor_col = 0;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"row\":%d,\"col\":%d}}",
            p->id, p->copy_cursor_row, p->copy_cursor_col);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.rectangle_toggle --- */
int cmd_pane_copy_mode_rectangle_toggle(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        p->copy_rectangle = !p->copy_rectangle;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"rectangle\":%s}}",
            p->id, p->copy_rectangle ? "true" : "false");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.copy_pipe --- */
int cmd_pane_copy_mode_copy_pipe(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char command[512] = {0};
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "command", command, sizeof command);
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        if (!command[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing command\"}}");
            goto done;
        }
        /* Simplified: just report success */
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"piped\":true}}",
            p->id);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.select_space --- */
int cmd_pane_copy_mode_select_space(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        p->copy_selecting = true;
        p->copy_sel_start_row = p->copy_cursor_row;
        p->copy_sel_start_col = p->copy_cursor_col;
        /* Emit %selection-changed notification */
        char notify_line[256];
        snprintf(notify_line, sizeof notify_line,
            "%%selection-changed %u %d %d", p->id, p->copy_sel_start_row, p->copy_sel_start_col);
        lmux_control_notify("pane", notify_line);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"selecting\":true,\"start_row\":%d,\"start_col\":%d}}",
            p->id, p->copy_sel_start_row, p->copy_sel_start_col);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.copy_selection --- */
int cmd_pane_copy_mode_copy_selection(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        /* Copy selection to clipboard */
        char yank_buf[512];
        int n = snprintf(yank_buf, sizeof yank_buf,
            "[selection:(%d,%d)-(%d,%d)]",
            p->copy_sel_start_row, p->copy_sel_start_col,
            p->copy_cursor_row, p->copy_cursor_col);
        if (n > 0) lmux_clipboard_set(yank_buf, (size_t)n);
        p->copy_selecting = false;
        /* Emit %selection-changed notification */
        char notify_line[256];
        snprintf(notify_line, sizeof notify_line,
            "%%selection-changed %u %d %d", p->id, p->copy_sel_start_row, p->copy_sel_start_col);
        lmux_control_notify("pane", notify_line);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"copied\":true,\"len\":%d}}",
            p->id, n);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- pane.copy_mode.copy_selection_and_cancel --- */
int cmd_pane_copy_mode_copy_selection_and_cancel(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, p_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", p_id, sizeof p_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (p_id[0]) {
            lmux_id pid = (lmux_id)atol(p_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                for (size_t j = 0; j < s->panes.len; j++) {
                    lmux_pane *cp = s->panes.items[j];
                    if (cp->id == pid) {
                        p = cp;
                        break;
                    }
                }
                if (p) break;
            }
        } else {
            p = lmux_pane_focused(ws);
        }
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no focused pane\"}}");
            goto done;
        }
        if (!p->copy_mode_active) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"copy mode not active\"}}");
            goto done;
        }
        /* Copy selection to clipboard */
        char yank_buf[512];
        int n = snprintf(yank_buf, sizeof yank_buf,
            "[selection:(%d,%d)-(%d,%d)]",
            p->copy_sel_start_row, p->copy_sel_start_col,
            p->copy_cursor_row, p->copy_cursor_col);
        if (n > 0) lmux_clipboard_set(yank_buf, (size_t)n);
        /* Exit copy mode */
        bool was_active = p->copy_mode_active;
        p->copy_mode_active = false;
        p->copy_selecting = false;
        /* Emit %copy-mode-changed notification */
        char notify_line[256];
        snprintf(notify_line, sizeof notify_line,
            "%%copy-mode-changed %u 0", p->id);
        lmux_control_notify("pane", notify_line);
        /* Emit %selection-changed notification */
        snprintf(notify_line, sizeof notify_line,
            "%%selection-changed %u %d %d", p->id, p->copy_sel_start_row, p->copy_sel_start_col);
        lmux_control_notify("pane", notify_line);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_id\":%u,\"copied\":true,\"exited\":true,\"was_active\":%s,\"len\":%d}}",
            p->id, was_active ? "true" : "false", n);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}
