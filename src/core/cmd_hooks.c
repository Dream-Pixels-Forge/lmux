/*
 * cmd_hooks.c: command handlers for hooks, paste buffers, the clipboard, wait-for and formats.
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"


/* --- buffer commands --- */
/* buffer.set - set buffer contents */
int cmd_buffer_set(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[64] = {0}, data[65536] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        json_extract_string(args_json, "data", data, sizeof data);
        
        int rc = lmux_buffer_set(app, name[0] ? name : NULL, data, strlen(data));
        if (rc == 0) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"set_failed\",\"message\":\"failed to set buffer\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* buffer.get - get buffer contents */
int cmd_buffer_get(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[64] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        if (!name[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name\"}}");
            goto done;
        }
        
        size_t size = lmux_buffer_get(app, name, NULL, 0);
        char *data = malloc(size + 1);
        if (!data) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"oom\",\"message\":\"out of memory\"}}");
            goto done;
        }
        lmux_buffer_get(app, name, data, size + 1);
        
        /* Escape for JSON */
        char escaped[65536];
        size_t esc_len = 0;
        for (size_t i = 0; i < size && esc_len < sizeof escaped - 6; i++) {
            char c = data[i];
            switch (c) {
                case '\\': escaped[esc_len++] = '\\'; escaped[esc_len++] = '\\'; break;
                case '"':  escaped[esc_len++] = '\\'; escaped[esc_len++] = '"';  break;
                case '\n': escaped[esc_len++] = '\\'; escaped[esc_len++] = 'n';  break;
                case '\r': escaped[esc_len++] = '\\'; escaped[esc_len++] = 'r';  break;
                case '\t': escaped[esc_len++] = '\\'; escaped[esc_len++] = 't';  break;
                default:
                    if ((unsigned char)c >= 32) escaped[esc_len++] = c;
                    break;
            }
        }
        escaped[esc_len] = '\0';
        free(data);
        
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"name\":\"%s\",\"data\":\"%s\",\"size\":%zu}}",
            lmux_json_esc(name), escaped, size);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* buffer.list - list all buffers */
int cmd_buffer_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char *names[256];
        size_t count = lmux_buffer_list(app, names, 256);
        
        RESULT_SETF( "{\"ok\":true,\"result\":{\"buffers\":[");
        for (size_t i = 0; i < count; i++) {
            lmux_buffer *buf = buffer_find(app, names[i]);
            RESULT_GROW;
            if (i > 0) RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"name\":\"%s\",\"size\":%zu}", lmux_json_esc(names[i]), buf ? buf->size : 0);
            free(names[i]);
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

/* buffer.delete - delete a buffer */
int cmd_buffer_delete(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[64] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        if (!name[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name\"}}");
            goto done;
        }
        
        bool rc = lmux_buffer_delete(app, name);
        RESULT_SETF( "{\"ok\":true,\"result\":{\"deleted\":%s}}", rc ? "true" : "false");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* buffer.save - save buffer to file */
int cmd_buffer_save(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[64] = {0}, path[512] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        json_extract_string(args_json, "path", path, sizeof path);
        if (!name[0] || !path[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name or path\"}}");
            goto done;
        }
        
        bool rc = lmux_buffer_save(app, name, path);
        RESULT_SETF( "{\"ok\":%s,\"result\":{}}", rc ? "true" : "false");
        if (!rc) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"save_failed\",\"message\":\"failed to save buffer\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* buffer.load - load buffer from file */
int cmd_buffer_load(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[64] = {0}, path[512] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        json_extract_string(args_json, "path", path, sizeof path);
        if (!name[0] || !path[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name or path\"}}");
            goto done;
        }
        
        bool rc = lmux_buffer_load(app, name, path);
        RESULT_SETF( "{\"ok\":%s,\"result\":{}}", rc ? "true" : "false");
        if (!rc) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"load_failed\",\"message\":\"failed to load buffer\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* buffer.capture_pane - capture pane content into buffer */
int cmd_buffer_capture_pane(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, s_id[64] = {0}, buf_name[64] = {0};
        char start_str[32] = {0}, end_str[32] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "surface_id", s_id, sizeof s_id);
        json_extract_string(args_json, "buffer_name", buf_name, sizeof buf_name);
        json_extract_string(args_json, "start_line", start_str, sizeof start_str);
        json_extract_string(args_json, "end_line", end_str, sizeof end_str);
        
        if (!buf_name[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing buffer_name\"}}");
            goto done;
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
        }
        if (!s) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        
        lmux_pane *p = NULL;
        for (size_t i = 0; i < s->panes.len; i++) {
            lmux_pane *cp = s->panes.items[i];
            if (cp->focused) { p = cp; break; }
        }
        if (!p && s->panes.len > 0) p = s->panes.items[0];
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no pane to capture\"}}");
            goto done;
        }
        
        long start_line = start_str[0] ? atol(start_str) : 0;
        long end_line = end_str[0] ? atol(end_str) : -1;
        
        int rc = lmux_buffer_capture_pane(app, p, buf_name, start_line, end_line);
        if (rc == 0) {
            RESULT_SETF( "{\"ok\":true,\"result\":{\"buffer_name\":\"%s\"}}", lmux_json_esc(buf_name));
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"capture_failed\",\"message\":\"failed to capture pane\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* buffer.limit - set/get buffer limit */
int cmd_buffer_limit(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char limit_str[32] = {0};
        json_extract_string(args_json, "limit", limit_str, sizeof limit_str);
        
        if (limit_str[0]) {
            size_t limit = (size_t)atol(limit_str);
            lmux_buffer_set_limit(app, limit);
        }
        
        size_t limit = lmux_buffer_get_limit(app);
        RESULT_SETF( "{\"ok\":true,\"result\":{\"limit\":%zu}}", limit);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* buffer.count - get buffer count */
int cmd_buffer_count(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        size_t count = lmux_buffer_count(app);
        RESULT_SETF( "{\"ok\":true,\"result\":{\"count\":%zu}}", count);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- notification.hooks.add --- */
int cmd_notification_hooks_add(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char event[64] = {0}, filter[256] = {0}, transform[512] = {0}, redirect[256] = {0};
        json_extract_string(args_json, "event", event, sizeof event);
        json_extract_string(args_json, "filter", filter, sizeof filter);
        json_extract_string(args_json, "transform", transform, sizeof transform);
        json_extract_string(args_json, "redirect", redirect, sizeof redirect);
        if (!event[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing event\"}}");
            goto done;
        }
        int idx = lmux_notification_hook_add(app, event,
            filter[0] ? filter : NULL,
            transform[0] ? transform : NULL,
            redirect[0] ? redirect : NULL);
        if (idx >= 0) {
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"index\":%d}}", idx);
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"hook_failed\",\"message\":\"could not add hook\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- notification.hooks.remove --- */
int cmd_notification_hooks_remove(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char event[64] = {0};
        json_extract_string(args_json, "event", event, sizeof event);
        if (!event[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing event\"}}");
            goto done;
        }
        if (lmux_notification_hook_remove(app, event)) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"hook not found\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- notification.hooks.list --- */
int cmd_notification_hooks_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        size_t count = lmux_notification_hook_count(app);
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

/* --- display-message --- */
int cmd_display_message(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char msg[1024] = {0};
        json_extract_string(args_json, "message", msg, sizeof msg);
        char _me[2048];
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"message\":\"%s\"}}", json_escape_str(_me, sizeof _me, msg));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- wait-for (real implementation with blocking barriers) --- */
int cmd_wait_for(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[256] = {0}, action[64] = {0};
        bool do_wake = false;
        json_extract_string(args_json, "name", name, sizeof name);
        json_extract_string(args_json, "action", action, sizeof action);
        json_extract_bool(args_json, "wake", &do_wake);
        if (!name[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name\"}}");
            goto done;
        }
        /* Find or create the wait point (extended) */
        lmux_wait_point_ext *wp = NULL;
        for (size_t i = 0; i < app->wait_points.len; i++) {
            lmux_wait_point_ext *w = app->wait_points.items[i];
            if (strcmp(w->name, name) == 0) { wp = w; break; }
        }
        if (!wp) {
            wp = wait_point_new(name);
            if (!wp) {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"internal_error\",\"message\":\"out of memory\"}}");
                goto done;
            }
            vec_push(&app->wait_points, wp);
        }
        int slot = lmux_control_current_slot();
        bool is_control = (slot >= 0);
        
        if (do_wake) {
            /* Wake all waiters on this channel (-U flag) */
            int woken = wait_point_wake_all(wp);
            char line[256];
            snprintf(line, sizeof line, "%%wait-for-wake %s %d", name, woken);
            lmux_control_notify("sync", line);
            lmux_event_push(app, "wait.wake", "sync", "\"name\":\"%s\",\"woken\":%d", lmux_json_esc(name), woken);
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"name\":\"%s\",\"woken\":%d,\"wake_count\":%u}}",
                lmux_json_esc(name), woken, wp->wake_count);
        } else if (action[0] && strcmp(action, "signal") == 0) {
            /* Legacy signal action (non-blocking, sets signaled flag) */
            pthread_mutex_lock(&wp->lock);
            wp->signaled = true;
            pthread_mutex_unlock(&wp->lock);
            lmux_event_push(app, "wait.signaled", "sync", "\"name\":\"%s\"", lmux_json_esc(name));
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"name\":\"%s\",\"signaled\":true}}", lmux_json_esc(name));
        } else if (action[0] && strcmp(action, "reset") == 0) {
            /* Reset the signaled flag */
            pthread_mutex_lock(&wp->lock);
            wp->signaled = false;
            pthread_mutex_unlock(&wp->lock);
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"name\":\"%s\",\"signaled\":false}}", lmux_json_esc(name));
        } else {
            /* Wait-for: register as waiter and block until woken (control mode only) */
            if (is_control) {
                /* Register this client as a waiter */
                if (!wait_point_register_waiter(wp, slot)) {
                    RESULT_SETF(
                        "{\"ok\":false,\"error\":{\"code\":\"busy\",\"message\":\"too many waiters on channel\"}}");
                    goto done;
                }
                /* Emit notification that a client is waiting */
                char line[256];
                int nwaiters;
                pthread_mutex_lock(&wp->lock);
                nwaiters = wp->nwaiters;
                pthread_mutex_unlock(&wp->lock);
                snprintf(line, sizeof line, "%%wait-for %s %d", name, nwaiters);
                lmux_control_notify("sync", line);
                
                /* Block until woken (infinite wait) */
                int wait_rc = wait_point_wait(wp, -1);
                /* Unregister after wake */
                wait_point_unregister_waiter(wp, slot);
                
                if (wait_rc == 0) {
                    RESULT_SETF(
                        "{\"ok\":true,\"result\":{\"name\":\"%s\",\"woken\":true,\"wake_count\":%u}}",
                        lmux_json_esc(name), wp->wake_count);
                } else {
                    RESULT_SETF(
                        "{\"ok\":false,\"error\":{\"code\":\"interrupted\",\"message\":\"wait interrupted\"}}");
                }
            } else {
                /* Non-control mode: non-blocking check */
                bool signaled;
                pthread_mutex_lock(&wp->lock);
                signaled = wp->signaled;
                pthread_mutex_unlock(&wp->lock);
                RESULT_SETF(
                    "{\"ok\":true,\"result\":{\"name\":\"%s\",\"signaled\":%s,\"wake_count\":%u}}",
                    lmux_json_esc(name), signaled ? "true" : "false", wp->wake_count);
            }
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- clipboard.copy --- */
int cmd_clipboard_copy(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char text[2048] = {0};
        json_extract_string(args_json, "text", text, sizeof text);
        if (!text[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing text\"}}");
            goto done;
        }
        int idx = app->clipboard_head;
        snprintf(app->clipboard[idx], sizeof app->clipboard[idx], "%s", text);
        app->clipboard_head = (app->clipboard_head + 1) % 100;
        if (app->clipboard_count < 100) app->clipboard_count++;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"index\":%d,\"count\":%d}}",
            idx, app->clipboard_count);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- clipboard.paste --- */
int cmd_clipboard_paste(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (app->clipboard_count == 0) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"empty\",\"message\":\"clipboard is empty\"}}");
            goto done;
        }
        int index = -1; /* -1 means most recent */
        /* Extract index parameter (a number, or a numeric string). It used
         * to be found with strstr, which also matched "index" inside a
         * string value. */
        char index_str[32] = {0};
        if (!json_extract_int(args_json, "index", &index) &&
            json_extract_string(args_json, "index", index_str, sizeof index_str)) {
            index = atoi(index_str);
        }
        int actual;
        if (index < 0) {
            /* Most recent = the slot before head */
            actual = (app->clipboard_head - 1 + 100) % 100;
        } else {
            if (index >= app->clipboard_count) {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"invalid_index\",\"message\":\"index out of range\"}}");
                goto done;
            }
            /* Convert logical index to physical: 0 = oldest */
            actual = (app->clipboard_head - app->clipboard_count + index + 100) % 100;
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"text\":\"%s\",\"index\":%d}}",
            JESC(app->clipboard[actual]), index < 0 ? app->clipboard_count - 1 : index);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- clipboard.list --- */
int cmd_clipboard_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"entries\":[");
        int start = (app->clipboard_head - app->clipboard_count + 100) % 100;
        for (int i = 0; i < app->clipboard_count; i++) {
            int idx = (start + i) % 100;
            if (i > 0) RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"index\":%d,\"text\":\"%s\"}", i, JESC(app->clipboard[idx]));
        }
        RESULT_APPENDF( "],\"count\":%d}}", app->clipboard_count);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- clipboard.clear --- */
int cmd_clipboard_clear(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        app->clipboard_count = 0;
        app->clipboard_head = 0;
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

/* --- format --- */
int cmd_format(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char template[1024] = {0};
        char ws_id[64] = {0};
        char pane_id_str[64] = {0};
        json_extract_string(args_json, "template", template, sizeof template);
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "pane_id", pane_id_str, sizeof pane_id_str);
        
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        if (pane_id_str[0]) {
            lmux_id pid = (lmux_id)atol(pane_id_str);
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
        
        char formatted[1024] = {0};
        if (lmux_format_expand(app, p, template, formatted, sizeof formatted)) {
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"formatted\":\"%s\"}}", lmux_json_esc(formatted));
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"format expansion failed\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* hooks.add <event> <script> */
int cmd_hooks_add(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ev[64] = {0}, command[512] = {0};
        json_extract_string(args_json, "event", ev, sizeof ev);
        /* The CLI advertises this as `hooks.add <event> <script>` and sends
         * the key "script"; accept "command" too for direct API callers. */
        json_extract_string(args_json, "script", command, sizeof command);
        if (!command[0])
            json_extract_string(args_json, "command", command, sizeof command);
        int e = hook_event_from_name(ev);
        if (e < 0 || !command[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"valid event and command required\"}}");
            goto done;
        }
        lmux_hook_script *h = hook_add(app, e, command);
        if (!h) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"internal\",\"message\":\"hooks registry full\"}}");
            goto done;
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"id\":%u,\"event\":\"%s\"}}",
            h->id, lmux_json_esc(HOOK_EVENT_NAMES[h->event]));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* hooks.list */
int cmd_hooks_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_GROW;
        RESULT_SETF( "{\"ok\":true,\"result\":{\"hooks\":[");
        if (written < 0) written = 0;
        for (size_t i = 0; i < app->hooks.len; i++) {
            lmux_hook_script *h = app->hooks.items[i];
            RESULT_GROW;
            RESULT_APPENDF(
                "%s{\"id\":%u,\"event\":\"%s\",\"command\":\"%s\"}",
                i ? "," : "", h->id, lmux_json_esc(HOOK_EVENT_NAMES[h->event]), lmux_json_esc(h->command));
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

/* hooks.remove <event> */
int cmd_hooks_remove(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ev[64] = {0};
        json_extract_string(args_json, "event", ev, sizeof ev);
        int e = hook_event_from_name(ev);
        if (e < 0) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"valid event required\"}}");
            goto done;
        }
        if (!hook_remove(app, e)) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no hook for that event\"}}");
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

/* notification.hook.list / notification.hook.remove — the singular
     * spellings advertised in --help; the plural forms dispatch above. */
int cmd_notification_hook_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF( "{\"ok\":true,\"result\":{\"hooks\":[");
        for (size_t i = 0; i < app->notification_hooks.len; i++) {
            lmux_notification_hook *h = app->notification_hooks.items[i];
            if (i > 0) RESULT_APPENDF( ",");
            /* lmux_notification_hook_remove() disables rather than deletes, so
             * surface `enabled` rather than implying the entry vanished. */
            RESULT_APPENDF(
                "{\"event\":\"%s\",\"filter\":\"%s\",\"transform\":\"%s\","
                "\"redirect\":\"%s\",\"enabled\":%s}",
                lmux_json_esc(h->event), lmux_json_esc(h->filter), lmux_json_esc(h->transform), lmux_json_esc(h->redirect),
                h->enabled ? "true" : "false");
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

int cmd_notification_hook_remove(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ev[128] = {0};
        json_extract_string(args_json, "event", ev, sizeof ev);
        if (!ev[0] || !lmux_notification_hook_remove(app, ev)) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no notification hook for that event\"}}");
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
