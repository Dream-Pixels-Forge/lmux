/*
 * cmd_workspace.c: command handlers for workspaces, surfaces (tabs) and windows.
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"


/* --- workspace.create --- */
int cmd_workspace_create(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char title[256] = "Workspace";
        char group[256] = {0};
        json_extract_string(args_json, "title", title, sizeof title);
        json_extract_string(args_json, "group", group, sizeof group);
        /* cwd: where its panes start (an existing absolute directory). */
        char cwd[1024] = {0};
        json_extract_string(args_json, "cwd", cwd, sizeof cwd);
        struct stat cst;
        if (cwd[0] && (cwd[0] != '/' || stat(cwd, &cst) != 0 || !S_ISDIR(cst.st_mode))) {
            RESULT_SETF("{\"ok\":false,\"error\":{\"code\":\"invalid_params\","
                        "\"message\":\"cwd must be an existing absolute directory\"}}");
            goto done;
        }

        lmux_workspace *ws = cwd[0] ? lmux_workspace_create_at(app, title, cwd, NULL)
                                    : lmux_workspace_create(app, title);
        if (ws) {
            /* If group specified, add workspace to session group */
            if (group[0]) {
                lmux_session_group *g = session_group_create(app, group);
                if (g) {
                    ws->group_id = g->id;
                    session_group_add_workspace(app, g->id, ws->id);
                    session_group_emit_control(app, g->id, "created");
                }
            }
            
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"id\":%u,\"title\":\"%s\"}}",
                ws->id, JESC(ws->title));
            lmux_event_push(app, "workspace.created", "workspace", "\"id\":%u,\"title\":\"%s\"", ws->id, lmux_json_esc(ws->title));
            /* ISS-0029: control fan-out (framing layer only, no dispatch). */
            {
                char _ct[256], _cl[320];
                control_sanitize(_ct, sizeof _ct, ws->title);
                snprintf(_cl, sizeof _cl, "%%session-changed %u %s", ws->id, _ct);
                control_emit("session", _cl);
            }
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"create_failed\",\"message\":\"failed to create workspace\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- workspace.list --- */
int cmd_workspace_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF( "{\"ok\":true,\"result\":{\"workspaces\":[");
        for (size_t i = 0; i < app->workspaces.len; i++) {
            lmux_workspace *ws = app->workspaces.items[i];
            RESULT_GROW;
            char _te[512], _ce[1024], _be[256], _le[1024];
            if (i > 0) RESULT_APPENDF( ",");
            /* unread/waiting/last_notify feed the sidebar's attention dot;
             * "agent" is the agent pane that most needs the user (blocked
             * first), which the sidebar shows over the notification flags. */
            RESULT_APPENDF(
                "{\"id\":%u,\"title\":\"%s\",\"cwd\":\"%s\",\"git_branch\":\"%s\","
                "\"unread\":%s,\"waiting\":%s,\"last_notify\":\"%s\",\"ports\":[%s],",
                ws->id,
                json_escape_str(_te, sizeof _te, ws->title),
                json_escape_str(_ce, sizeof _ce, ws->cwd),
                json_escape_str(_be, sizeof _be, ws->git_branch),
                ws->unread ? "true" : "false",
                ws->waiting ? "true" : "false",
                json_escape_str(_le, sizeof _le, ws->last_notify),
                ws->ports);
            int counts[LMUX_AGENT__COUNT];
            lmux_pane *ap = workspace_agent_headline(ws, counts);
            if (ap) {
                RESULT_APPENDF(
                    "\"agent\":{\"pane_id\":%u,\"agent\":\"%s\",\"state\":\"%s\","
                    "\"reason\":\"%s\",\"since_ms\":%ld,\"counts\":{",
                    ap->id, JESC(ap->agent_name),
                    lmux_agent_state_name((lmux_agent_state)ap->agent_state),
                    JESC(ap->agent_reason), ap->agent_since_ms);
                for (int k = 1; k < LMUX_AGENT__COUNT; k++)
                    RESULT_APPENDF("%s\"%s\":%d", k > 1 ? "," : "",
                                   lmux_agent_state_name((lmux_agent_state)k), counts[k]);
                RESULT_APPENDF("}}}");
            } else {
                RESULT_APPENDF("\"agent\":null}");
            }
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

/* --- workspace.close --- */
int cmd_workspace_close(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char id_str[64] = {0};
        json_extract_string(args_json, "id", id_str, sizeof id_str);
        if (id_str[0]) {
            lmux_id wid = (lmux_id)atol(id_str);
            lmux_workspace *ws = lmux_workspace_by_id(app, wid);
            if (ws) {
            lmux_event_push(app, "workspace.closed", "workspace", "\"id\":%u", wid);
                lmux_workspace_close(app, ws);
                RESULT_SETF( "{\"ok\":true,\"result\":{}}");
                /* ISS-0029: control fan-out. */
                {
                    char _cl[128];
                    snprintf(_cl, sizeof _cl, "%%session-changed %u closed", wid);
                    control_emit("session", _cl);
                }
            } else {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"workspace not found\"}}");
            }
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

/* --- workspace.select --- */
int cmd_workspace_select(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char id_str[64] = {0};
        json_extract_string(args_json, "id", id_str, sizeof id_str);
        if (id_str[0]) {
            lmux_id wid = (lmux_id)atol(id_str);
            lmux_workspace *ws = lmux_workspace_by_id(app, wid);
            if (ws) {
                for (size_t i = 0; i < app->workspaces.len; i++) {
                    ((lmux_workspace *)app->workspaces.items[i])->focused = false;
                }
                app->ws_last = app->ws_current;
                app->ws_current = ws;
                ws->focused = true;
                RESULT_SETF( "{\"ok\":true,\"result\":{}}");
                /* ISS-0029: control fan-out. */
                {
                    char _ct[256], _cl[320];
                    control_sanitize(_ct, sizeof _ct, ws->title);
                    snprintf(_cl, sizeof _cl, "%%session-changed %u %s", ws->id, _ct);
                    control_emit("session", _cl);
                }
            } else {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"workspace not found\"}}");
            }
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

/* --- workspace.current --- */
int cmd_workspace_current(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        lmux_workspace *ws = lmux_workspace_focused(app);
        if (ws) {
            char _te[512], _ce[1024], _be[256];
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"id\":%u,\"title\":\"%s\",\"cwd\":\"%s\",\"git_branch\":\"%s\"}}",
                ws->id,
                json_escape_str(_te, sizeof _te, ws->title),
                json_escape_str(_ce, sizeof _ce, ws->cwd),
                json_escape_str(_be, sizeof _be, ws->git_branch));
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

/* --- workspace.rename --- */
int cmd_workspace_rename(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char id_str[64] = {0}, title[256] = {0};
        json_extract_string(args_json, "id", id_str, sizeof id_str);
        json_extract_string(args_json, "title", title, sizeof title);
        if (id_str[0] && title[0]) {
            lmux_id wid = (lmux_id)atol(id_str);
            lmux_workspace *ws = lmux_workspace_by_id(app, wid);
            if (ws) {
                lmux_workspace_set_title(ws, title);
                RESULT_SETF( "{\"ok\":true,\"result\":{}}");
                /* ISS-0029: control fan-out. */
                {
                    char _ct[256], _cl[320];
                    control_sanitize(_ct, sizeof _ct, title);
                    snprintf(_cl, sizeof _cl, "%%session-changed %u %s", wid, _ct);
                    control_emit("session", _cl);
                }
            } else {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"workspace not found\"}}");
            }
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id and/or title\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.create --- */
int cmd_surface_create(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, title[128] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "title", title, sizeof title);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (ws) {
            lmux_surface *s = lmux_surface_create(ws, title[0] ? title : NULL);
            if (s) {
                lmux_pane *p0 = s->panes.len ? s->panes.items[0] : NULL;
                RESULT_SETF(
                    "{\"ok\":true,\"result\":{\"id\":%u,\"title\":\"%s\","
                    "\"workspace_id\":%u,\"pane_id\":%u}}",
                    s->id, JESC(s->title), ws->id, p0 ? p0->id : 0);
                /* ISS-0029: a new surface changes the layout. */
                {
                    char _cl[128];
                    snprintf(_cl, sizeof _cl, "%%layout-change %u %zu",
                             s->id, s->panes.len);
                    control_emit("layout", _cl);
                }
            } else {
                RESULT_SETF(
                    "{\"ok\":false,\"error\":{\"code\":\"create_failed\",\"message\":\"failed to create surface\"}}");
            }
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"workspace not found\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.list --- */
int cmd_surface_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (ws) {
            RESULT_SETF( "{\"ok\":true,\"result\":{\"surfaces\":[");
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                RESULT_GROW;
                char _se[512];
                if (i > 0) RESULT_APPENDF( ",");
                /* Count how many workspaces this surface is linked to */
                int linked_count = 1;  /* at least the current workspace */
                for (size_t j = 0; j < app->workspaces.len; j++) {
                    lmux_workspace *other_ws = app->workspaces.items[j];
                    if (other_ws == ws) continue;
                    for (size_t k = 0; k < other_ws->surfaces.len; k++) {
                        if (other_ws->surfaces.items[k] == s) {
                            linked_count++;
                            break;
                        }
                    }
                }
                RESULT_APPENDF(
                    "{\"id\":%u,\"title\":\"%s\",\"focused\":%s,\"linked_count\":%d}",
                    s->id, json_escape_str(_se, sizeof _se, s->title), s->focused ? "true" : "false", linked_count);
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

/* --- surface.link --- */
int cmd_surface_link(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        int surface_id = 0, target_ws_id = 0;
        json_extract_int(args_json, "surface_id", &surface_id);
        json_extract_int(args_json, "target_workspace_id", &target_ws_id);
        
        if (surface_id == 0 || target_ws_id == 0) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing surface_id or target_workspace_id\"}}");
            goto done;
        }
        
        /* Find the surface in any workspace using the public API */
        lmux_surface *surf = NULL;
        lmux_workspace *source_ws = NULL;
        for (size_t i = 0; i < app->workspaces.len; i++) {
            lmux_workspace *ws = app->workspaces.items[i];
            lmux_surface *s = lmux_surface_find_by_id(ws, (lmux_id)surface_id);
            if (s) {
                surf = s;
                source_ws = ws;
                break;
            }
        }
        
        if (!surf) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        
        lmux_workspace *target_ws = lmux_workspace_by_id(app, (lmux_id)target_ws_id);
        if (!target_ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"target workspace not found\"}}");
            goto done;
        }
        
        /* Check if both workspaces are in the same group */
        if (source_ws->group_id == 0 || target_ws->group_id == 0 || 
            source_ws->group_id != target_ws->group_id) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"workspaces must be in the same session group\"}}");
            goto done;
        }
        
        /* Check if surface is already linked to target workspace */
        for (size_t i = 0; i < target_ws->surfaces.len; i++) {
            if (target_ws->surfaces.items[i] == surf) {
                RESULT_SETF(
                    "{\"ok\":true,\"result\":{}}");  /* Already linked, idempotent */
                goto done;
            }
        }
        
        /* Link the surface to target workspace */
        vec_push(&target_ws->surfaces, surf);
        surf->ref_count++;  /* Increment reference count */
        
        /* Emit control notification */
        window_link_emit_control(app, (lmux_id)surface_id, (lmux_id)target_ws_id, true);
        
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.unlink --- */
int cmd_surface_unlink(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        int surface_id = 0, ws_id = 0;
        json_extract_int(args_json, "surface_id", &surface_id);
        json_extract_int(args_json, "workspace_id", &ws_id);
        
        if (surface_id == 0 || ws_id == 0) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing surface_id or workspace_id\"}}");
            goto done;
        }
        
        lmux_workspace *ws = lmux_workspace_by_id(app, (lmux_id)ws_id);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"workspace not found\"}}");
            goto done;
        }
        
        /* Find and remove the surface from this workspace's surfaces vector */
        for (size_t i = 0; i < ws->surfaces.len; i++) {
            lmux_surface *s = ws->surfaces.items[i];
            if (s->id == (lmux_id)surface_id) {
                vec_remove(&ws->surfaces, i);
                
                /* Decrement reference count and free if zero */
                s->ref_count--;
                if (s->ref_count <= 0) {
                    /* Free the surface and its panes */
                    for (size_t k = 0; k < s->panes.len; k++) {
                        pane_kill_pty(s->panes.items[k]);
                        pane_scrollback_free(s->panes.items[k]);
                        free(s->panes.items[k]);
                    }
                    free(s->panes.items);
                    free(s);
                }
                
                /* Emit control notification */
                window_link_emit_control(app, (lmux_id)surface_id, (lmux_id)ws_id, false);
                
                RESULT_SETF( "{\"ok\":true,\"result\":{}}");
                goto done;
            }
        }
        
        RESULT_SETF(
            "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not linked to this workspace\"}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.close --- */
int cmd_surface_close(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, s_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "id", s_id, sizeof s_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no workspaces\"}}");
            goto done;
        }
        if (s_id[0]) {
            lmux_id sid = (lmux_id)atol(s_id);
            for (size_t i = 0; i < ws->surfaces.len; i++) {
                lmux_surface *s = ws->surfaces.items[i];
                if (s->id == sid) {
                    lmux_surface_close(ws, s);
                    RESULT_SETF( "{\"ok\":true,\"result\":{}}");
                    /* ISS-0029: control fan-out. */
                    {
                        char _cl[128];
                        snprintf(_cl, sizeof _cl, "%%layout-change %u closed", sid);
                        control_emit("layout", _cl);
                    }
                    goto done;
                }
            }
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
        } else if (ws->surfaces.len > 0) {
            /* tmux-like default: close the focused surface. */
            lmux_surface *s = lmux_surface_focused(ws);
            if (!s) s = ws->surfaces.items[0];
            lmux_id cid = s->id;
            lmux_surface_close(ws, s);
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
            /* ISS-0029: control fan-out (id captured before close frees s). */
            {
                char _cl[128];
                snprintf(_cl, sizeof _cl, "%%layout-change %u closed", cid);
                control_emit("layout", _cl);
            }
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"no surfaces\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.split (pane.split) --- */
int cmd_surface_split(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, s_id[64] = {0}, dir_str[16] = {0}, command[512] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "surface_id", s_id, sizeof s_id);
        json_extract_string(args_json, "direction", dir_str, sizeof dir_str);
        json_extract_string(args_json, "command", command, sizeof command);
        bool pane_given = false;
        lmux_pane *target = arg_pane(app, args_json, &pane_given);
        if (pane_given && !target) {
            RESULT_SETF( PANE_NOT_FOUND_JSON);
            goto done;
        }
        lmux_workspace *ws = target ? target->owner
                           : ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"workspace not found\"}}");
            goto done;
        }
        lmux_surface *s = NULL;
        if (target) {
            s = target->surface;
        } else if (s_id[0]) {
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
        if (!s) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        lmux_split_dir dir = LMUX_SPLIT_HORIZONTAL;
        if (strcmp(dir_str, "vertical") == 0 || strcmp(dir_str, "v") == 0) {
            dir = LMUX_SPLIT_VERTICAL;
        }
        lmux_pane *p = pane_split_ex(ws, s, target, dir, command[0] ? command : NULL, true);
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"create_failed\",\"message\":\"failed to split\"}}");
            goto done;
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"id\":%u,\"kind\":\"%s\",\"surface_id\":%u,"
            "\"workspace_id\":%u,\"target_pane_id\":%u,\"direction\":\"%s\"}}",
            p->id, lmux_json_esc(p->kind), s->id, ws->id, p->split_from,
            dir == LMUX_SPLIT_VERTICAL ? "v" : "h");
        /* ISS-0029: control fan-out. */
        {
            char _cl[128];
            snprintf(_cl, sizeof _cl, "%%layout-change %u %zu",
                     s->id, s->panes.len);
            control_emit("layout", _cl);
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- workspace.refresh --- */
int cmd_workspace_refresh(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        lmux_workspace *ws = ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(ws_id))
                                      : lmux_workspace_focused(app);
        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"workspace not found\"}}");
            goto done;
        }
        lmux_workspace_refresh(ws);
        lmux_event_push(app, "workspace.refreshed", "workspace", "\"id\":%u", ws->id);
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.focus --- */
int cmd_surface_focus(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char s_id[64] = {0}, ws_id[64] = {0};
        json_extract_string(args_json, "id", s_id, sizeof s_id);
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        if (!s_id[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id\"}}");
            goto done;
        }
        lmux_id sid = (lmux_id)atol(s_id);
        lmux_surface *found = NULL;
        lmux_workspace *found_ws = NULL;
        if (ws_id[0]) {
            lmux_workspace *ws = lmux_workspace_by_id(app, (lmux_id)atol(ws_id));
            if (ws) {
                for (size_t i = 0; i < ws->surfaces.len; i++) {
                    if (((lmux_surface *)ws->surfaces.items[i])->id == sid) {
                        found = ws->surfaces.items[i];
                        found_ws = ws;
                        break;
                    }
                }
            }
        } else {
            for (size_t w = 0; w < app->workspaces.len && !found; w++) {
                lmux_workspace *ws = app->workspaces.items[w];
                for (size_t i = 0; i < ws->surfaces.len; i++) {
                    if (((lmux_surface *)ws->surfaces.items[i])->id == sid) {
                        found = ws->surfaces.items[i];
                        found_ws = ws;
                        break;
                    }
                }
            }
        }
        if (!found || !found_ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        for (size_t i = 0; i < found_ws->surfaces.len; i++) {
            ((lmux_surface *)found_ws->surfaces.items[i])->focused = false;
        }
        found->focused = true;
        lmux_event_push(app, "surface.focused", "surface", "\"id\":%u", found->id);
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.send_key --- */
int cmd_surface_send_key(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id[64] = {0}, s_id[64] = {0}, text[4096] = {0};
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "surface_id", s_id, sizeof s_id);
        json_extract_string(args_json, "text", text, sizeof text);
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
        if (!text[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing text\"}}");
            goto done;
        }
        lmux_pane *p = NULL;
        for (size_t i = 0; i < s->panes.len; i++) {
            lmux_pane *cp = s->panes.items[i];
            if (cp->focused) { p = cp; break; }
        }
        if (!p && s->panes.len > 0) p = s->panes.items[0];
        if (p) {
            lmux_pane_send_keys(p, text);
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no panes\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- workspace.reorder --- */
int cmd_workspace_reorder(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char from_str[64] = {0}, to_str[64] = {0};
        json_extract_string(args_json, "from_index", from_str, sizeof from_str);
        json_extract_string(args_json, "to_index", to_str, sizeof to_str);
        if (!from_str[0] || !to_str[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing from_index and/or to_index\"}}");
            goto done;
        }
        size_t from = (size_t)atol(from_str);
        size_t to = (size_t)atol(to_str);
        size_t len = app->workspaces.len;
        if (from >= len || to >= len) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"out_of_range\",\"message\":\"index out of range\"}}");
            goto done;
        }
        if (from == to) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
            goto done;
        }
        void *tmp = app->workspaces.items[from];
        if (from < to) {
            memmove(&app->workspaces.items[from], &app->workspaces.items[from + 1],
                    (to - from) * sizeof(void *));
        } else {
            memmove(&app->workspaces.items[to + 1], &app->workspaces.items[to],
                    (from - to) * sizeof(void *));
        }
        lmux_event_push(app, "workspace.reordered", "workspace", NULL);
        app->workspaces.items[to] = tmp;
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- move-surface --- */
int cmd_move_surface(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char s_id[64] = {0}, target_ws_id[64] = {0}, source_ws_id[64] = {0};
        json_extract_string(args_json, "id", s_id, sizeof s_id);
        json_extract_string(args_json, "target_workspace_id", target_ws_id, sizeof target_ws_id);
        json_extract_string(args_json, "workspace_id", source_ws_id, sizeof source_ws_id);
        if (!s_id[0] || !target_ws_id[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id and/or target_workspace_id\"}}");
            goto done;
        }
        lmux_id sid = (lmux_id)atol(s_id);
        lmux_workspace *src_ws = source_ws_id[0] ? lmux_workspace_by_id(app, (lmux_id)atol(source_ws_id))
                                                : NULL;
        lmux_workspace *dst_ws = lmux_workspace_by_id(app, (lmux_id)atol(target_ws_id));
        if (!dst_ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"target workspace not found\"}}");
            goto done;
        }
        lmux_surface *found_s = NULL;
        lmux_workspace *found_ws = NULL;
        /* Search workspaces for the surface */
        for (size_t w = 0; w < app->workspaces.len && !found_s; w++) {
            lmux_workspace *cws = app->workspaces.items[w];
            if (src_ws && cws != src_ws) continue;
            for (size_t i = 0; i < cws->surfaces.len; i++) {
                if (((lmux_surface *)cws->surfaces.items[i])->id == sid) {
                    found_s = cws->surfaces.items[i];
                    found_ws = cws;
                    break;
                }
            }
        }
        if (!found_s || !found_ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        if (found_ws == dst_ws) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
            goto done;
        }
        /* Remove from source workspace */
        for (size_t i = 0; i < found_ws->surfaces.len; i++) {
            if (found_ws->surfaces.items[i] == found_s) {
                vec_remove(&found_ws->surfaces, i);
                break;
            }
        }
        /* Add to target workspace */
        vec_push(&dst_ws->surfaces, found_s);
        lmux_event_push(app, "surface.moved", "surface", "\"id\":%u,\"target_ws\":%u", found_s->id, dst_ws->id);
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.rename --- */
int cmd_surface_rename(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char s_id[64] = {0}, title[256] = {0}, ws_id[64] = {0};
        json_extract_string(args_json, "id", s_id, sizeof s_id);
        json_extract_string(args_json, "title", title, sizeof title);
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        if (!s_id[0] || !title[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id and/or title\"}}");
            goto done;
        }
        lmux_id sid = (lmux_id)atol(s_id);
        lmux_surface *found = NULL;
        if (ws_id[0]) {
            lmux_workspace *ws = lmux_workspace_by_id(app, (lmux_id)atol(ws_id));
            if (ws) {
                for (size_t i = 0; i < ws->surfaces.len; i++) {
                    if (((lmux_surface *)ws->surfaces.items[i])->id == sid) {
                        found = ws->surfaces.items[i];
                        break;
                    }
                }
            }
        } else {
            for (size_t w = 0; w < app->workspaces.len && !found; w++) {
                lmux_workspace *ws = app->workspaces.items[w];
                for (size_t i = 0; i < ws->surfaces.len; i++) {
                    if (((lmux_surface *)ws->surfaces.items[i])->id == sid) {
                        found = ws->surfaces.items[i];
                        break;
                    }
                }
            }
        }
        if (!found) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        snprintf(found->title, sizeof found->title, "%s", title);
        lmux_event_push(app, "surface.renamed", "surface", "\"id\":%u,\"title\":\"%s\"", found->id, lmux_json_esc(title));
        RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.set_sync_panes --- */
int cmd_surface_set_sync_panes(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char s_id[64] = {0}, ws_id[64] = {0};
        bool enabled = false;
        lmux_id sid = 0;
        /* Try numeric id first, then string */
        int id_val = 0;
        if (json_extract_int(args_json, "id", &id_val)) {
            sid = (lmux_id)id_val;
        } else {
            json_extract_string(args_json, "id", s_id, sizeof s_id);
            if (s_id[0]) sid = (lmux_id)atol(s_id);
        }
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_bool(args_json, "enabled", &enabled);
        if (sid == 0) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id\"}}");
            goto done;
        }
        lmux_surface *found = NULL;
        if (ws_id[0]) {
            lmux_workspace *ws = lmux_workspace_by_id(app, (lmux_id)atol(ws_id));
            if (ws) {
                for (size_t i = 0; i < ws->surfaces.len; i++) {
                    if (((lmux_surface *)ws->surfaces.items[i])->id == sid) {
                        found = ws->surfaces.items[i];
                        break;
                    }
                }
            }
        } else {
            for (size_t w = 0; w < app->workspaces.len && !found; w++) {
                lmux_workspace *ws = app->workspaces.items[w];
                for (size_t i = 0; i < ws->surfaces.len; i++) {
                    if (((lmux_surface *)ws->surfaces.items[i])->id == sid) {
                        found = ws->surfaces.items[i];
                        break;
                    }
                }
            }
        }
        if (!found) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        if (found->synchronize_panes != enabled) {
            found->synchronize_panes = enabled;
            /* Fire hook */
            hook_dispatch_simple(app, "after-sync-panes-changed", found->id);
            /* Control notification: %synchronize-panes-changed <surface-id> <0|1> */
            {
                char line[128];
                snprintf(line, sizeof line, "%%synchronize-panes-changed %u %d", found->id, enabled ? 1 : 0);
                control_emit("pane", line);
            }
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"synchronize_panes\":%s}}", enabled ? "true" : "false");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.set_window_size --- */
int cmd_surface_set_window_size(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char s_id[64] = {0}, ws_id[64] = {0}, policy_str[32] = {0};
        lmux_id sid = 0;
        /* Try numeric id first, then string */
        int id_val = 0;
        if (json_extract_int(args_json, "id", &id_val)) {
            sid = (lmux_id)id_val;
        } else {
            json_extract_string(args_json, "id", s_id, sizeof s_id);
            if (s_id[0]) sid = (lmux_id)atol(s_id);
        }
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        json_extract_string(args_json, "policy", policy_str, sizeof policy_str);
        if (sid == 0 || !policy_str[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id and/or policy\"}}");
            goto done;
        }
        lmux_window_size_policy policy = LMUX_WINDOW_SIZE_MANUAL;
        if (strcmp(policy_str, "largest") == 0) policy = LMUX_WINDOW_SIZE_LARGEST;
        else if (strcmp(policy_str, "smallest") == 0) policy = LMUX_WINDOW_SIZE_SMALLEST;
        else if (strcmp(policy_str, "latest") == 0) policy = LMUX_WINDOW_SIZE_LATEST;
        else if (strcmp(policy_str, "manual") == 0) policy = LMUX_WINDOW_SIZE_MANUAL;
        else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"policy must be manual|largest|smallest|latest\"}}");
            goto done;
        }
        lmux_surface *found = NULL;
        if (ws_id[0]) {
            lmux_workspace *ws = lmux_workspace_by_id(app, (lmux_id)atol(ws_id));
            if (ws) {
                for (size_t i = 0; i < ws->surfaces.len; i++) {
                    if (((lmux_surface *)ws->surfaces.items[i])->id == sid) {
                        found = ws->surfaces.items[i];
                        break;
                    }
                }
            }
        } else {
            for (size_t w = 0; w < app->workspaces.len && !found; w++) {
                lmux_workspace *ws = app->workspaces.items[w];
                for (size_t i = 0; i < ws->surfaces.len; i++) {
                    if (((lmux_surface *)ws->surfaces.items[i])->id == sid) {
                        found = ws->surfaces.items[i];
                        break;
                    }
                }
            }
        }
        if (!found) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        if (found->window_size_policy != policy) {
            found->window_size_policy = policy;
            /* Fire hook */
            hook_dispatch_simple(app, "after-window-size-changed", found->id);
            /* Control notification: %window-size-changed <surface-id> <policy> */
            {
                char line[128];
                snprintf(line, sizeof line, "%%window-size-changed %u %d", found->id, policy);
                control_emit("pane", line);
            }
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"window_size_policy\":%d}}", policy);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- next-window --- */
int cmd_next_window(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (app->workspaces.len > 0) {
            size_t idx = 0;
            for (size_t i = 0; i < app->workspaces.len; i++) {
                if (app->workspaces.items[i] == app->ws_current) {
                    idx = (i + 1) % app->workspaces.len;
                    break;
                }
            }
            for (size_t i = 0; i < app->workspaces.len; i++) {
                ((lmux_workspace *)app->workspaces.items[i])->focused = false;
            }
            app->ws_last = app->ws_current;
            app->ws_current = app->workspaces.items[idx];
            app->ws_current->focused = true;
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

/* --- previous-window --- */
int cmd_previous_window(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (app->workspaces.len > 0) {
            size_t idx = 0;
            for (size_t i = 0; i < app->workspaces.len; i++) {
                if (app->workspaces.items[i] == app->ws_current) {
                    idx = (i + app->workspaces.len - 1) % app->workspaces.len;
                    break;
                }
            }
            for (size_t i = 0; i < app->workspaces.len; i++) {
                ((lmux_workspace *)app->workspaces.items[i])->focused = false;
            }
            app->ws_last = app->ws_current;
            app->ws_current = app->workspaces.items[idx];
            app->ws_current->focused = true;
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

/* --- last-window --- */
int cmd_last_window(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        if (app->ws_last) {
            for (size_t i = 0; i < app->workspaces.len; i++) {
                ((lmux_workspace *)app->workspaces.items[i])->focused = false;
            }
            app->ws_current = app->ws_last;
            app->ws_current->focused = true;
            app->ws_last = NULL;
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

/* --- reorder-surface --- */
int cmd_reorder_surface(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char s_id[64] = {0}, idx_str[16] = {0};
        json_extract_string(args_json, "id", s_id, sizeof s_id);
        json_extract_string(args_json, "index", idx_str, sizeof idx_str);
        if (s_id[0] && idx_str[0]) {
            size_t new_idx = (size_t)atol(idx_str);
            lmux_workspace *ws = lmux_workspace_focused(app);
            if (!ws && app->workspaces.len > 0) ws = app->workspaces.items[0];
            if (ws) {
                for (size_t i = 0; i < ws->surfaces.len; i++) {
                    lmux_surface *s = ws->surfaces.items[i];
                    if (s->id == (lmux_id)atol(s_id)) {
                        if (new_idx >= ws->surfaces.len) new_idx = ws->surfaces.len - 1;
                        if (i != new_idx) {
                            void *tmp = ws->surfaces.items[i];
                            if (i < new_idx) {
                                memmove(&ws->surfaces.items[i], &ws->surfaces.items[i + 1],
                                        (new_idx - i) * sizeof(void *));
                            } else {
                                memmove(&ws->surfaces.items[new_idx + 1], &ws->surfaces.items[new_idx],
                                        (i - new_idx) * sizeof(void *));
                            }
                            ws->surfaces.items[new_idx] = tmp;
                        }
                        break;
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

/* --- workspace.env --- */
int cmd_workspace_env(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_id_str[64] = {0}, key[256] = {0}, value[4096] = {0};
        json_extract_string(args_json, "workspace_id", ws_id_str, sizeof ws_id_str);
        json_extract_string(args_json, "key", key, sizeof key);
        json_extract_string(args_json, "value", value, sizeof value);

        lmux_workspace *ws = lmux_workspace_focused(app);
        if (ws_id_str[0]) ws = lmux_workspace_by_id(app, (lmux_id)atol(ws_id_str));

        if (!ws) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"workspace not found\"}}");
            goto done;
        }

        if (key[0] && value[0]) {
            /* Set: find existing or add */
            char entry[4352];
            snprintf(entry, sizeof entry, "%s=%s", key, value);
            int found = 0;
            for (size_t ei = 0; ei < ws->env_vars.len; ei++) {
                char *e = ws->env_vars.items[ei];
                size_t klen = strlen(key);
                if (strncmp(e, key, klen) == 0 && e[klen] == '=') {
                    free(e);
                    ws->env_vars.items[ei] = strdup(entry);
                    found = 1;
                    break;
                }
            }
            if (!found) vec_push(&ws->env_vars, strdup(entry));
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
            goto done;
        } else if (key[0]) {
            /* Get */
            char val[4096] = {0};
            for (size_t ei = 0; ei < ws->env_vars.len; ei++) {
                char *e = ws->env_vars.items[ei];
                size_t klen = strlen(key);
                if (strncmp(e, key, klen) == 0 && e[klen] == '=') {
                    snprintf(val, sizeof val, "%s", e + klen + 1);
                    break;
                }
            }
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"value\":\"%s\"}}", lmux_json_esc(val));
            goto done;
        } else {
            /* List all. Each key is cut at '=' BEFORE escaping: taking the
             * length from the raw string and applying it to the escaped one
             * printed the wrong length and could split an escape. */
            RESULT_SETF("{\"ok\":true,\"result\":{\"env\":[");
            for (size_t ei = 0; ei < ws->env_vars.len; ei++) {
                const char *kv = ws->env_vars.items[ei];
                const char *eq = strchr(kv, '=');
                char key[512];
                snprintf(key, sizeof key, "%.*s", eq ? (int)(eq - kv) : 0, kv);
                RESULT_APPENDF("%s{\"key\":\"%s\"}", ei ? "," : "", lmux_json_esc(key));
            }
            RESULT_APPENDF("]}}");
            goto done;
        }
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- workspace.group.create --- */
int cmd_workspace_group_create(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[128] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        if (!name[0] || !app->config) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name\"}}");
            goto done;
        }
        lmux_workspace_group *g = lmux_workspace_group_create(app->config, name);
        if (g) model_save_config(app);
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"name\":\"%s\"}}", lmux_json_esc(g ? g->name : name));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- workspace.group.list --- */
int cmd_workspace_group_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF( "{\"ok\":true,\"result\":{\"groups\":[");
        if (app->config) {
            for (size_t i = 0; i < app->config->workspace_groups.len; i++) {
                lmux_workspace_group *g = app->config->workspace_groups.items[i];
                RESULT_GROW;
                if (i > 0) RESULT_APPENDF( ",");
                RESULT_APPENDF(
                    "{\"name\":\"%s\",\"workspace_count\":%zu,\"workspace_ids\":[",
                    lmux_json_esc(g->name), g->workspace_ids.len);
                for (size_t j = 0; j < g->workspace_ids.len; j++) {
                    RESULT_GROW;
                    lmux_id *wid = g->workspace_ids.items[j];
                    RESULT_APPENDF(
                        "%s%u", j ? "," : "", (unsigned)*wid);
                }
                RESULT_GROW;
                RESULT_APPENDF( "]}");
            }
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

/* --- workspace.group.add --- */
int cmd_workspace_group_add(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[128] = {0}, ws_id_str[64] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        json_extract_string(args_json, "workspace_id", ws_id_str, sizeof ws_id_str);
        if (!name[0] || !ws_id_str[0] || !app->config) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name and/or workspace_id\"}}");
            goto done;
        }
        lmux_id wid = (lmux_id)atol(ws_id_str);
        bool ok = lmux_workspace_group_add(app->config, name, wid);
        if (ok) model_save_config(app);
        RESULT_SETF(
            "{\"ok\":%s,\"result\":{}}", ok ? "true" : "false");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- workspace.group.remove --- */
int cmd_workspace_group_remove(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[128] = {0}, ws_id_str[64] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        json_extract_string(args_json, "workspace_id", ws_id_str, sizeof ws_id_str);
        if (!name[0] || !ws_id_str[0] || !app->config) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing name and/or workspace_id\"}}");
            goto done;
        }
        lmux_id wid = (lmux_id)atol(ws_id_str);
        bool ok = lmux_workspace_group_remove(app->config, name, wid);
        if (ok) model_save_config(app);
        RESULT_SETF(
            "{\"ok\":%s,\"result\":{}}", ok ? "true" : "false");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- window commands --- */
int cmd_window_create(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char title[256] = {0};
        json_extract_string(args_json, "title", title, sizeof title);
        lmux_window *w = lmux_window_create(app, title[0] ? title : NULL);
        if (w) {
            RESULT_SETF(
                "{\"ok\":true,\"result\":{\"window_id\":%u,\"title\":\"%s\"}}",
                w->id, lmux_json_esc(w->title));
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"create_failed\",\"message\":\"could not create window\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_window_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        RESULT_SETF( "{\"ok\":true,\"result\":{\"windows\":[");
        for (size_t i = 0; i < app->windows.len; i++) {
            lmux_window *w = app->windows.items[i];
            if (i > 0) RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"id\":%u,\"title\":\"%s\",\"workspace_count\":%zu}",
                w->id, lmux_json_esc(w->title), w->workspace_count);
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

int cmd_window_close(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char w_id[64] = {0};
        json_extract_string(args_json, "id", w_id, sizeof w_id);
        if (!w_id[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id\"}}");
            goto done;
        }
        lmux_id wid = (lmux_id)atol(w_id);
        if (lmux_window_by_id(app, wid)) {
            lmux_window_close(app, wid);
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"window not found\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_window_focus(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char w_id[64] = {0};
        json_extract_string(args_json, "id", w_id, sizeof w_id);
        if (!w_id[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing id\"}}");
            goto done;
        }
        lmux_id wid = (lmux_id)atol(w_id);
        if (lmux_window_focus(app, wid)) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"window not found\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

int cmd_window_move_workspace(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char w_id[64] = {0}, ws_id[64] = {0};
        json_extract_string(args_json, "window_id", w_id, sizeof w_id);
        json_extract_string(args_json, "workspace_id", ws_id, sizeof ws_id);
        if (!w_id[0] || !ws_id[0]) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing window_id or workspace_id\"}}");
            goto done;
        }
        lmux_id wid = (lmux_id)atol(w_id);
        lmux_id wsid = (lmux_id)atol(ws_id);
        if (lmux_window_move_workspace(app, wid, wsid)) {
            RESULT_SETF( "{\"ok\":true,\"result\":{}}");
        } else {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"move_failed\",\"message\":\"could not move workspace\"}}");
        }
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.canvas.enable --- */
int cmd_surface_canvas_enable(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        /* Get surface ID from args, or use focused surface */
        char s_id_str[64] = {0};
        json_extract_string(args_json, "surface_id", s_id_str, sizeof s_id_str);
        lmux_id surface_id = s_id_str[0] ? (lmux_id)atol(s_id_str) : 0;
        lmux_surface *surf = NULL;
        if (surface_id) {
            /* Find surface by ID */
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->id == surface_id) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        } else {
            /* Use focused surface */
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->focused) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        }
        if (!surf) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        surf->canvas_mode = true;
        /* Initialize canvas_pane_count to current pane count if not set */
        if (surf->canvas_pane_count == 0) {
            surf->canvas_pane_count = (int)surf->panes.len;
            /* Default positions: grid layout */
            for (int i = 0; i < surf->canvas_pane_count && i < 64; i++) {
                int cols = 2;
                int col = i % cols;
                int row = i / cols;
                surf->canvas_pane_x[i] = col * 480;
                surf->canvas_pane_y[i] = row * 270;
                surf->canvas_pane_w[i] = 480;
                surf->canvas_pane_h[i] = 270;
                surf->canvas_pane_z[i] = i;
            }
        }
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"canvas_mode\":true}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.canvas.disable --- */
int cmd_surface_canvas_disable(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char s_id_str[64] = {0};
        json_extract_string(args_json, "surface_id", s_id_str, sizeof s_id_str);
        lmux_id surface_id = s_id_str[0] ? (lmux_id)atol(s_id_str) : 0;
        lmux_surface *surf = NULL;
        if (surface_id) {
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->id == surface_id) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        } else {
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->focused) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        }
        if (!surf) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        surf->canvas_mode = false;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"canvas_mode\":false}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.canvas.move_pane --- */
int cmd_surface_canvas_move_pane(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char s_id_str[64] = {0};
        char pane_idx_str[64] = {0};
        char x_str[64] = {0};
        char y_str[64] = {0};
        json_extract_string(args_json, "surface_id", s_id_str, sizeof s_id_str);
        json_extract_string(args_json, "pane_index", pane_idx_str, sizeof pane_idx_str);
        json_extract_string(args_json, "x", x_str, sizeof x_str);
        json_extract_string(args_json, "y", y_str, sizeof y_str);
        lmux_id surface_id = s_id_str[0] ? (lmux_id)atol(s_id_str) : 0;
        int pane_index = pane_idx_str[0] ? atoi(pane_idx_str) : -1;
        int x = x_str[0] ? atoi(x_str) : 0;
        int y = y_str[0] ? atoi(y_str) : 0;
        lmux_surface *surf = NULL;
        if (surface_id) {
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->id == surface_id) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        } else {
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->focused) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        }
        if (!surf) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        if (!surf->canvas_mode) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"canvas mode not enabled\"}}");
            goto done;
        }
        if (pane_index < 0 || pane_index >= 64 || pane_index >= surf->canvas_pane_count) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"invalid pane_index\"}}");
            goto done;
        }
        surf->canvas_pane_x[pane_index] = x;
        surf->canvas_pane_y[pane_index] = y;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_index\":%d,\"x\":%d,\"y\":%d}}",
            pane_index, x, y);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.canvas.resize_pane --- */
int cmd_surface_canvas_resize_pane(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char s_id_str[64] = {0};
        char pane_idx_str[64] = {0};
        char w_str[64] = {0};
        char h_str[64] = {0};
        json_extract_string(args_json, "surface_id", s_id_str, sizeof s_id_str);
        json_extract_string(args_json, "pane_index", pane_idx_str, sizeof pane_idx_str);
        json_extract_string(args_json, "w", w_str, sizeof w_str);
        json_extract_string(args_json, "h", h_str, sizeof h_str);
        lmux_id surface_id = s_id_str[0] ? (lmux_id)atol(s_id_str) : 0;
        int pane_index = pane_idx_str[0] ? atoi(pane_idx_str) : -1;
        int w = w_str[0] ? atoi(w_str) : 0;
        int h = h_str[0] ? atoi(h_str) : 0;
        lmux_surface *surf = NULL;
        if (surface_id) {
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->id == surface_id) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        } else {
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->focused) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        }
        if (!surf) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        if (!surf->canvas_mode) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"canvas mode not enabled\"}}");
            goto done;
        }
        if (pane_index < 0 || pane_index >= 64 || pane_index >= surf->canvas_pane_count) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"invalid pane_index\"}}");
            goto done;
        }
        if (w < 1 || h < 1) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"w and h must be positive\"}}");
            goto done;
        }
        surf->canvas_pane_w[pane_index] = w;
        surf->canvas_pane_h[pane_index] = h;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_index\":%d,\"w\":%d,\"h\":%d}}",
            pane_index, w, h);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.canvas.set_z --- */
int cmd_surface_canvas_set_z(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char s_id_str[64] = {0};
        char pane_idx_str[64] = {0};
        char z_str[64] = {0};
        json_extract_string(args_json, "surface_id", s_id_str, sizeof s_id_str);
        json_extract_string(args_json, "pane_index", pane_idx_str, sizeof pane_idx_str);
        json_extract_string(args_json, "z", z_str, sizeof z_str);
        lmux_id surface_id = s_id_str[0] ? (lmux_id)atol(s_id_str) : 0;
        int pane_index = pane_idx_str[0] ? atoi(pane_idx_str) : -1;
        int z = z_str[0] ? atoi(z_str) : 0;
        lmux_surface *surf = NULL;
        if (surface_id) {
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->id == surface_id) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        } else {
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->focused) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        }
        if (!surf) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        if (!surf->canvas_mode) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_state\",\"message\":\"canvas mode not enabled\"}}");
            goto done;
        }
        if (pane_index < 0 || pane_index >= 64 || pane_index >= surf->canvas_pane_count) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"invalid pane_index\"}}");
            goto done;
        }
        surf->canvas_pane_z[pane_index] = z;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_index\":%d,\"z\":%d}}",
            pane_index, z);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- surface.canvas.get_layout --- */
int cmd_surface_canvas_get_layout(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char s_id_str[64] = {0};
        json_extract_string(args_json, "surface_id", s_id_str, sizeof s_id_str);
        lmux_id surface_id = s_id_str[0] ? (lmux_id)atol(s_id_str) : 0;
        lmux_surface *surf = NULL;
        if (surface_id) {
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->id == surface_id) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        } else {
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->focused) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        }
        if (!surf) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        /* Build layout JSON */
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"canvas_mode\":%s,\"pane_count\":%d,\"panes\":[",
            surf->canvas_mode ? "true" : "false",
            surf->canvas_pane_count);
        for (int i = 0; i < surf->canvas_pane_count && i < 64; i++) {
            if (i > 0) RESULT_APPENDF( ",");
            RESULT_APPENDF(
                "{\"index\":%d,\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"z\":%d}",
                i,
                surf->canvas_pane_x[i],
                surf->canvas_pane_y[i],
                surf->canvas_pane_w[i],
                surf->canvas_pane_h[i],
                surf->canvas_pane_z[i]);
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

/* --- surface.canvas.set_layout --- */
int cmd_surface_canvas_set_layout(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char s_id_str[64] = {0};
        json_extract_string(args_json, "surface_id", s_id_str, sizeof s_id_str);
        lmux_id surface_id = s_id_str[0] ? (lmux_id)atol(s_id_str) : 0;
        lmux_surface *surf = NULL;
        if (surface_id) {
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->id == surface_id) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        } else {
            for (size_t wi = 0; wi < app->workspaces.len; wi++) {
                lmux_workspace *ws = (lmux_workspace *)app->workspaces.items[wi];
                for (size_t si = 0; si < ws->surfaces.len; si++) {
                    lmux_surface *s = (lmux_surface *)ws->surfaces.items[si];
                    if (s->focused) {
                        surf = s;
                        break;
                    }
                }
                if (surf) break;
            }
        }
        if (!surf) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"surface not found\"}}");
            goto done;
        }
        /* Parse panes array from args */
        const char *panes_arr = json_find_key(args_json, "panes");
        if (!panes_arr) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"missing panes array\"}}");
            goto done;
        }
        /* Find the opening bracket */
        const char *p = strchr(panes_arr, '[');
        if (!p) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"invalid panes array\"}}");
            goto done;
        }
        p++;
        int count = 0;
        while (*p && count < 64) {
            /* Skip whitespace */
            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
            if (*p != '{') break;
            /* Find matching brace */
            const char *obj_start = p;
            int depth = 1;
            p++;
            while (*p && depth > 0) {
                if (*p == '{') depth++;
                if (*p == '}') depth--;
                p++;
            }
            /* Parse object */
            char obj_buf[512];
            size_t obj_len = (size_t)(p - obj_start);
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
            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
            if (*p == ',') p++;
        }
        surf->canvas_pane_count = count;
        surf->canvas_mode = true;
        RESULT_SETF(
            "{\"ok\":true,\"result\":{\"pane_count\":%d}}", count);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}
