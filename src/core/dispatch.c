/*
 * dispatch.c: JSON request dispatch: the command table, dispatch_command and lmux_dispatch_json.
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"

/* Functions local to this file. */
static void dispatch_fire_command_error(lmux_app *app, const char *cmd,
                                        const char *error_code,
                                        const char *error_message);
static bool extract_error_details(const char *result, char *code_out, size_t code_cap,
                                  char *msg_out, size_t msg_cap);
static const char *removed_command_message(const char *cmd);
static int cmd_route_cmp(const void *key, const void *elem);
static const lmux_cmd_route *cmd_lookup(const char *cmd);
static char *dispatch_command(lmux_app *app, const char *cmd, const char *args_json);
static bool is_readonly_cmd(const char *cmd);
static char *make_error_response(const char *type, const char *title,
                                  const char *code, const char *detail,
                                  const char *trace_id);


/* Fire the command-error hook and emit control notification.
 * Called when a command dispatch results in an error. */
static void dispatch_fire_command_error(lmux_app *app, const char *cmd,
                                        const char *error_code,
                                        const char *error_message) {
    if (!app || !cmd || !error_code || !error_message) return;
    
    int slot = lmux_control_current_slot();
    int pane_id = slot >= 0 ? slot : 0;  // Use control slot as pane_id proxy
    
    /* Fire the hook: hook_dispatch_simple will find matching hooks and execute them */
    hook_dispatch_simple(app, "command-error", (lmux_id)pane_id);
    
    /* Emit control notification: %command-error <pane-id> <code> <message> */
    char line[512];
    snprintf(line, sizeof line, "%%command-error %d %s %s",
             pane_id, error_code, error_message);
    lmux_control_notify("hook", line);
}

/* Extract error code and message from a JSON error response.
 * Returns true if successful, false otherwise. */
static bool extract_error_details(const char *result, char *code_out, size_t code_cap,
                                  char *msg_out, size_t msg_cap) {
    if (!result || !code_out || !msg_out) return false;
    const char *code_start = strstr(result, "\"code\":\"");
    const char *msg_start = strstr(result, "\"message\":\"");
    if (!code_start || !msg_start) return false;
    code_start += 8;  /* skip "code":" */
    msg_start += 11;  /* skip "message":" */
    size_t i = 0;
    while (*code_start && *code_start != '"' && i + 1 < code_cap) code_out[i++] = *code_start++;
    code_out[i] = 0;
    i = 0;
    while (*msg_start && *msg_start != '"' && i + 1 < msg_cap) msg_out[i++] = *msg_start++;
    msg_out[i] = 0;
    return true;
}
/* Find a pane by id anywhere in the model. */
lmux_pane *app_find_pane(lmux_app *app, lmux_id id) {
    if (!app || !id) return NULL;
    for (size_t w = 0; w < app->workspaces.len; w++) {
        lmux_workspace *ws = app->workspaces.items[w];
        for (size_t i = 0; i < ws->surfaces.len; i++) {
            lmux_surface *s = ws->surfaces.items[i];
            for (size_t j = 0; j < s->panes.len; j++) {
                lmux_pane *p = s->panes.items[j];
                if (p->id == id) return p;
            }
        }
    }
    return NULL;
}

/* "pane_id" arg → pane, or NULL when absent/unknown. *missing tells which. */
lmux_pane *arg_pane(lmux_app *app, const char *args_json, bool *given) {
    char pid[64] = {0};
    json_extract_string(args_json, "pane_id", pid, sizeof pid);
    if (given) *given = pid[0] != 0;
    return pid[0] ? app_find_pane(app, (lmux_id)atol(pid)) : NULL;
}
int result_appendf(char **res, size_t *cap, int *written, const char *fmt, ...) {
    size_t w = *written > 0 ? (size_t)*written : 0;
    if (*cap == 0 || w >= *cap) w = *cap ? *cap - 1 : 0;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(*res + w, *cap - w, fmt, ap);
    va_end(ap);
    if (n < 0) { (*res)[w] = 0; *written = (int)w; return *written; }
    if ((size_t)n >= *cap - w) {
        size_t need = w + (size_t)n + 1;
        size_t ncap = *cap * 2 > need ? *cap * 2 : need + 4096;
        char *t = realloc(*res, ncap);
        if (!t) { (*res)[w] = 0; *written = (int)w; return *written; }
        *res = t;
        *cap = ncap;
        va_start(ap, fmt);
        vsnprintf(*res + w, *cap - w, fmt, ap);
        va_end(ap);
    }
    *written = (int)(w + (size_t)n);
    return *written;
}

/* Commands removed because they reported success without doing anything
 * (simulated weather, in-memory "cloud VMs", a dispatch that dispatched
 * nothing, push notifications that were never sent, an auth stub), and the
 * calendar/email importers, which moved to the optional lmux-feeds
 * extension (extensions/feeds/). They answer with code "removed" for one
 * release so scripts fail loudly instead of hitting "unknown_command".
 * Returns the message to send, or NULL if `cmd` was not removed. */
static const char *removed_command_message(const char *cmd) {
    static const struct { const char *prefix; bool exact; const char *msg; } gone[] = {
        { "calendar.", false, "moved to the optional lmux-feeds extension (extensions/feeds/README.md)" },
        { "email.",    false, "moved to the optional lmux-feeds extension (extensions/feeds/README.md)" },
        { "weather.",  false, "removed: it returned simulated weather data" },
        { "cloud.vms.", false, "removed: it created no real VMs" },
        { "companion.", false, "removed: it never contacted a device" },
        { "team.",     false, "removed: team.dispatch dispatched nothing" },
        { "auth",        true, "removed: the daemon's access control is the socket's SO_PEERCRED check" },
        { "auth_status", true, "removed: the daemon's access control is the socket's SO_PEERCRED check" },
        { "auth.login",  true, "removed: the daemon's access control is the socket's SO_PEERCRED check" },
        { "auth_login",  true, "removed: the daemon's access control is the socket's SO_PEERCRED check" },
        { "auth.logout", true, "removed: the daemon's access control is the socket's SO_PEERCRED check" },
        { "auth_logout", true, "removed: the daemon's access control is the socket's SO_PEERCRED check" },
    };
    for (size_t i = 0; i < sizeof gone / sizeof gone[0]; i++) {
        if (gone[i].exact ? strcmp(cmd, gone[i].prefix) == 0
                          : strncmp(cmd, gone[i].prefix, strlen(gone[i].prefix)) == 0)
            return gone[i].msg;
    }
    return NULL;
}

/* Sorted by name (byte order) for bsearch. One row per name; aliases share a handler. */
static const lmux_cmd_route cmd_table[] = {
    { "agent.hibernate", cmd_agent_hibernate },
    { "agent.hibernation.status", cmd_agent_hibernation_status },
    { "agent.list", cmd_agent_list },
    { "agent.report", cmd_agent_report },
    { "agent.resume", cmd_agent_resume },
    { "agent.spawn", cmd_agent_spawn },
    { "agent.states", cmd_agent_states },
    { "agent.stop", cmd_agent_stop },
    { "approval.answer", cmd_approval_answer },
    { "approval.away", cmd_approval_away },
    { "approval.cancel", cmd_approval_cancel },
    { "approval.get", cmd_approval_get },
    { "approval.list", cmd_approval_list },
    { "approval.request", cmd_approval_request },
    { "break-pane", cmd_break_pane },
    { "break_pane", cmd_break_pane },
    { "browser.click", cmd_browser_click },
    { "browser.evaluate", cmd_browser_evaluate },
    { "browser.fill", cmd_browser_fill },
    { "browser.import", cmd_browser_import },
    { "browser.list", cmd_browser_list },
    { "browser.open", cmd_browser_open },
    { "browser.screenshot", cmd_browser_screenshot },
    { "browser.snapshot", cmd_browser_snapshot },
    { "buffer.capture_pane", cmd_buffer_capture_pane },
    { "buffer.count", cmd_buffer_count },
    { "buffer.delete", cmd_buffer_delete },
    { "buffer.get", cmd_buffer_get },
    { "buffer.limit", cmd_buffer_limit },
    { "buffer.list", cmd_buffer_list },
    { "buffer.load", cmd_buffer_load },
    { "buffer.save", cmd_buffer_save },
    { "buffer.set", cmd_buffer_set },
    { "capabilities", cmd_capabilities },
    { "capture-pane", cmd_read_screen },
    { "capture_pane", cmd_read_screen },
    { "clear-history", cmd_clear_history },
    { "clear_history", cmd_clear_history },
    { "clipboard.clear", cmd_clipboard_clear },
    { "clipboard.copy", cmd_clipboard_copy },
    { "clipboard.list", cmd_clipboard_list },
    { "clipboard.paste", cmd_clipboard_paste },
    { "config.get", cmd_config_get },
    { "config.set", cmd_config_set },
    { "control.attach", cmd_control_attach },
    { "display-message", cmd_display_message },
    { "display_message", cmd_display_message },
    { "events", cmd_events },
    { "feed.entry.add", cmd_feed_entry_add },
    { "feed.entry.list", cmd_feed_entry_list },
    { "feed.panel.clear", cmd_feed_panel_clear },
    { "feed.panel.close", cmd_feed_panel_close },
    { "feed.panel.create", cmd_feed_panel_create },
    { "feed.panel.list", cmd_feed_panel_list },
    { "file_explorer.close", cmd_file_explorer_close },
    { "file_explorer.create_dir", cmd_file_explorer_create_dir },
    { "file_explorer.delete", cmd_file_explorer_delete },
    { "file_explorer.filter", cmd_file_explorer_filter },
    { "file_explorer.list", cmd_file_explorer_list },
    { "file_explorer.navigate", cmd_file_explorer_navigate },
    { "file_explorer.open", cmd_file_explorer_open },
    { "file_explorer.open_file", cmd_file_explorer_open_file },
    { "file_explorer.refresh", cmd_file_explorer_refresh },
    { "file_explorer.rename", cmd_file_explorer_rename },
    { "file_explorer.search", cmd_file_explorer_search },
    { "file_explorer.sort", cmd_file_explorer_sort },
    { "focus.history", cmd_focus_history },
    { "focus_history", cmd_focus_history },
    { "format", cmd_format },
    { "health.live", cmd_health_live },
    { "health.ready", cmd_health_ready },
    { "hello", cmd_hello },
    { "help", cmd_help },
    { "hooks.add", cmd_hooks_add },
    { "hooks.list", cmd_hooks_list },
    { "hooks.remove", cmd_hooks_remove },
    { "hooks_add", cmd_hooks_add },
    { "hooks_list", cmd_hooks_list },
    { "hooks_remove", cmd_hooks_remove },
    { "http.info", cmd_http_info },
    { "join-pane", cmd_join_pane },
    { "join_pane", cmd_join_pane },
    { "kill-pane", cmd_pane_close },
    { "kill_pane", cmd_pane_close },
    { "last-pane", cmd_last_pane },
    { "last-window", cmd_last_window },
    { "last_pane", cmd_last_pane },
    { "last_window", cmd_last_window },
    { "list-commands", cmd_list_commands },
    { "list_commands", cmd_list_commands },
    { "logs", cmd_logs },
    { "metrics", cmd_metrics },
    { "move-surface", cmd_move_surface },
    { "move_surface", cmd_move_surface },
    { "naming.suggest", cmd_naming_suggest },
    { "naming_suggest", cmd_naming_suggest },
    { "next-window", cmd_next_window },
    { "next_window", cmd_next_window },
    { "notification.clear", cmd_notification_clear },
    { "notification.create", cmd_notification_create },
    { "notification.hook", cmd_notification_hooks_add },
    { "notification.hook.list", cmd_notification_hook_list },
    { "notification.hook.remove", cmd_notification_hook_remove },
    { "notification.hooks.add", cmd_notification_hooks_add },
    { "notification.hooks.list", cmd_notification_hooks_list },
    { "notification.hooks.remove", cmd_notification_hooks_remove },
    { "notification.list", cmd_notification_list },
    { "notification.mark_read", cmd_notification_mark_read },
    { "notification.ring", cmd_notification_ring_add },
    { "notification.ring.add", cmd_notification_ring_add },
    { "notification.ring.clear", cmd_notification_ring_clear },
    { "notification.ring.list", cmd_notification_ring_list },
    { "notification_hook_list", cmd_notification_hook_list },
    { "notification_hook_remove", cmd_notification_hook_remove },
    { "pane.close", cmd_pane_close },
    { "pane.copy_mode.copy_pipe", cmd_pane_copy_mode_copy_pipe },
    { "pane.copy_mode.copy_selection", cmd_pane_copy_mode_copy_selection },
    { "pane.copy_mode.copy_selection_and_cancel", cmd_pane_copy_mode_copy_selection_and_cancel },
    { "pane.copy_mode.enter", cmd_pane_copy_mode_enter },
    { "pane.copy_mode.exit", cmd_pane_copy_mode_exit },
    { "pane.copy_mode.goto_line", cmd_pane_copy_mode_goto_line },
    { "pane.copy_mode.move", cmd_pane_copy_mode_move },
    { "pane.copy_mode.paste", cmd_pane_copy_mode_paste },
    { "pane.copy_mode.rectangle_toggle", cmd_pane_copy_mode_rectangle_toggle },
    { "pane.copy_mode.search_backward", cmd_pane_copy_mode_search_backward },
    { "pane.copy_mode.search_forward", cmd_pane_copy_mode_search_forward },
    { "pane.copy_mode.search_next", cmd_pane_copy_mode_search_next },
    { "pane.copy_mode.search_prev", cmd_pane_copy_mode_search_prev },
    { "pane.copy_mode.select_end", cmd_pane_copy_mode_select_end },
    { "pane.copy_mode.select_space", cmd_pane_copy_mode_select_space },
    { "pane.copy_mode.select_start", cmd_pane_copy_mode_select_start },
    { "pane.copy_mode.yank", cmd_pane_copy_mode_yank },
    { "pane.focus", cmd_pane_focus },
    { "pane.focus_dir", cmd_pane_focus_dir },
    { "pane.get_remain_on_exit", cmd_pane_get_remain_on_exit },
    { "pane.list", cmd_pane_list },
    { "pane.resize", cmd_pane_resize },
    { "pane.set_remain_on_exit", cmd_pane_set_remain_on_exit },
    { "ping", cmd_ping },
    { "pipe-pane", cmd_pipe_pane },
    { "pipe_pane", cmd_pipe_pane },
    { "previous-window", cmd_previous_window },
    { "previous_window", cmd_previous_window },
    { "profile.list", cmd_profile_list },
    { "profile.start", cmd_profile_start },
    { "profile.status", cmd_profile_status },
    { "profile.stop", cmd_profile_stop },
    { "read-screen", cmd_read_screen },
    { "read_screen", cmd_read_screen },
    { "refresh-client", cmd_refresh_client },
    { "refresh_client", cmd_refresh_client },
    { "reload-config", cmd_reload_config },
    { "reload_config", cmd_reload_config },
    { "reorder-surface", cmd_reorder_surface },
    { "reorder_surface", cmd_reorder_surface },
    { "respawn-pane", cmd_respawn_pane },
    { "respawn_pane", cmd_respawn_pane },
    { "search.cancel", cmd_search_cancel },
    { "search.next", cmd_search_next },
    { "search.prev", cmd_search_prev },
    { "search.start", cmd_search_start },
    { "search.status", cmd_search_status },
    { "send-keys", cmd_surface_send_text },
    { "send_keys", cmd_surface_send_text },
    { "session.group.list", cmd_session_group_list },
    { "session.restore", cmd_session_restore },
    { "session.save", cmd_session_save },
    { "snapshot.load", cmd_snapshot_load },
    { "snapshot.save", cmd_snapshot_save },
    { "ssh", cmd_ssh },
    { "ssh.connect", cmd_ssh_connect },
    { "ssh.disconnect", cmd_ssh_disconnect },
    { "ssh.list", cmd_ssh_list },
    { "ssh.session.create", cmd_ssh_session_create },
    { "ssh.session.kill", cmd_ssh_session_kill },
    { "ssh.session.list", cmd_ssh_session_list },
    { "ssh.session.restore", cmd_ssh_session_restore },
    { "ssh.session.save", cmd_ssh_session_save },
    { "ssh_connect", cmd_ssh_connect },
    { "ssh_disconnect", cmd_ssh_disconnect },
    { "ssh_list", cmd_ssh_list },
    { "surface.canvas.disable", cmd_surface_canvas_disable },
    { "surface.canvas.enable", cmd_surface_canvas_enable },
    { "surface.canvas.get_layout", cmd_surface_canvas_get_layout },
    { "surface.canvas.move_pane", cmd_surface_canvas_move_pane },
    { "surface.canvas.resize_pane", cmd_surface_canvas_resize_pane },
    { "surface.canvas.set_layout", cmd_surface_canvas_set_layout },
    { "surface.canvas.set_z", cmd_surface_canvas_set_z },
    { "surface.close", cmd_surface_close },
    { "surface.create", cmd_surface_create },
    { "surface.focus", cmd_surface_focus },
    { "surface.link", cmd_surface_link },
    { "surface.list", cmd_surface_list },
    { "surface.rename", cmd_surface_rename },
    { "surface.send_key", cmd_surface_send_key },
    { "surface.send_text", cmd_surface_send_text },
    { "surface.set_sync_panes", cmd_surface_set_sync_panes },
    { "surface.set_window_size", cmd_surface_set_window_size },
    { "surface.split", cmd_surface_split },
    { "surface.unlink", cmd_surface_unlink },
    { "swap-pane", cmd_swap_pane },
    { "swap_pane", cmd_swap_pane },
    { "task.create", cmd_task_create },
    { "task.get", cmd_task_get },
    { "task.list", cmd_task_list },
    { "task.remove", cmd_task_remove },
    { "template.create", cmd_template_create },
    { "template.delete", cmd_template_delete },
    { "template.list", cmd_template_list },
    { "template.save", cmd_template_save },
    { "tree", cmd_tree },
    { "wait-for", cmd_wait_for },
    { "wait_for", cmd_wait_for },
    { "window.close", cmd_window_close },
    { "window.create", cmd_window_create },
    { "window.focus", cmd_window_focus },
    { "window.list", cmd_window_list },
    { "window.move-workspace", cmd_window_move_workspace },
    { "window.move_workspace", cmd_window_move_workspace },
    { "workspace.close", cmd_workspace_close },
    { "workspace.create", cmd_workspace_create },
    { "workspace.current", cmd_workspace_current },
    { "workspace.env", cmd_workspace_env },
    { "workspace.group.add", cmd_workspace_group_add },
    { "workspace.group.create", cmd_workspace_group_create },
    { "workspace.group.list", cmd_workspace_group_list },
    { "workspace.group.remove", cmd_workspace_group_remove },
    { "workspace.list", cmd_workspace_list },
    { "workspace.refresh", cmd_workspace_refresh },
    { "workspace.rename", cmd_workspace_rename },
    { "workspace.reorder", cmd_workspace_reorder },
    { "workspace.select", cmd_workspace_select },
    { "workspace_env", cmd_workspace_env },
};

static int cmd_route_cmp(const void *key, const void *elem) {
    return strcmp((const char *)key, ((const lmux_cmd_route *)elem)->name);
}

static const lmux_cmd_route *cmd_lookup(const char *cmd) {
    if (!cmd) return NULL;
    return bsearch(cmd, cmd_table, sizeof cmd_table / sizeof cmd_table[0],
                   sizeof cmd_table[0], cmd_route_cmp);
}

bool lmux_dispatch_has(const char *name) {
    return cmd_lookup(name) != NULL;
}

size_t lmux_dispatch_names(const char **out, size_t cap) {
    size_t n = sizeof cmd_table / sizeof cmd_table[0];
    for (size_t i = 0; out && i < n && i < cap; i++) out[i] = cmd_table[i].name;
    return n;
}

static char *dispatch_command(lmux_app *app, const char *cmd, const char *args_json) {
    size_t result_cap = 16384;
    char *result = malloc(result_cap);
    int written = 0;
    if (!result) return strdup("{\"ok\":false,\"error\":{\"code\":\"oom\",\"message\":\"out of memory\"}}");

    {
        const char *gone = removed_command_message(cmd);
        if (gone) {
            RESULT_SETF(
                "{\"ok\":false,\"error\":{\"code\":\"removed\",\"message\":\"%s %s; see CHANGELOG.md\"}}",
                JESC(cmd), gone);
            goto done;
        }
    }

    /* Table dispatch (see cmd_table). */
    {
        const lmux_cmd_route *route = cmd_lookup(cmd);
        if (route) {
            lmux_cmd_ctx ctx = { app, cmd, args_json, result, result_cap, written };
            int rc = route->fn(&ctx);
            result = ctx.result;
            result_cap = ctx.result_cap;
            written = ctx.written;
            if (rc == CMD_OOM) return result;
            if (rc == CMD_DONE) goto done;
        }
    }

    /* --- unknown command --- */
    RESULT_SETF(
        "{\"ok\":false,\"error\":{\"code\":\"unknown_command\",\"message\":\"unknown command: %s\"}}",
        lmux_json_esc(cmd));

done:
    /* Fire command-error hook on error responses */
    if (result && strstr(result, "\"ok\":false") != NULL) {
        char error_code[64] = {0}, error_msg[256] = {0};
        if (extract_error_details(result, error_code, sizeof error_code,
                                  error_msg, sizeof error_msg)) {
            dispatch_fire_command_error(app, cmd, error_code, error_msg);
        }
    }
    
    /* ISS-0002: record every dispatched request in the log stream so
     * `logs` and /api/logs serve real history. lmux_log_request
     * previously had no callers, so the log file stayed empty. The
     * `logs` query itself is excluded: logging it would append a line
     * between the read and the response, so back-to-back identical
     * queries would never agree. */
    if (!cmd || strcmp(cmd, "logs") != 0) {
        lmux_log_request(NULL, cmd ? cmd : "",
            result && strstr(result, "\"ok\":true") != NULL, NULL);
    }
    return result;
}

static bool is_readonly_cmd(const char *cmd) {
    /* Read-only commands: queries that don't mutate model state. */
    static const char *ro[] = {
        "ping", "hello", "version", "capabilities",
        "health.live", "health.ready", "metrics",
        "workspace.list", "workspace.current", "workspace.focused",
        "workspace.count", "workspace.get_info",
        "surface.list", "surface.focused", "surface.count",
        "pane.list", "pane.focused", "pane.count", "pane.get_info",
        "format",
        "pane.copy_mode.enter", "pane.copy_mode.exit", "pane.copy_mode.move",
        "pane.copy_mode.select_start", "pane.copy_mode.select_end",
        "pane.copy_mode.yank", "pane.copy_mode.paste",
        "pane.copy_mode.search_forward", "pane.copy_mode.search_backward",
        "pane.copy_mode.search_next", "pane.copy_mode.search_prev",
        "pane.copy_mode.goto_line", "pane.copy_mode.rectangle_toggle",
        "pane.copy_mode.copy_pipe", "pane.copy_mode.select_space",
        "pane.copy_mode.copy_selection", "pane.copy_mode.copy_selection_and_cancel",
        "tree", "notification.list", "notification.count",
        "notification.ring.list", "notification.hook.list",
        "agent.list", "agent.get", "agent.states", "approval.list", "task.list", "task.get", "config.get",
        "events",
        "file_explorer.list", "file_explorer.search",
        "surface.canvas.get_layout",
        "search.status",
        "focus.history",
        "ssh.list", "hooks.list",
        "naming.suggest",
        "last_pane", "last_window", "next_window", "previous_window",
        "workspace.group.list",
        "clipboard.history",
        "template.list",
        "browser.list",
        "feed.panel.list",
        "profile.status",
    };
    for (size_t i = 0; i < sizeof ro / sizeof ro[0]; i++) {
        if (strcmp(cmd, ro[i]) == 0) return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* RFC 7807 Problem Details error response builder                      */
/* ------------------------------------------------------------------ */
/**
 * Build an RFC 7807-style JSON error response.
 * Returns a malloc'd string. Caller must free.
 *
 * Format: {"ok":false,"error":{"type":"...","title":"...","code":"...","detail":"...","trace_id":"..."}}
 */
static char *make_error_response(const char *type, const char *title,
                                  const char *code, const char *detail,
                                  const char *trace_id) {
    static const char fmt[] =
        "{\"ok\":false,\"error\":{\"type\":\"%s\",\"title\":\"%s\",\"code\":\"%s\",\"detail\":\"%s\",\"trace_id\":\"%s\"}}";
    const char *e_type  = lmux_json_esc(type ? type : "about:blank");
    const char *e_title = lmux_json_esc(title ? title : "Error");
    const char *e_code  = lmux_json_esc(code ? code : "unknown");
    const char *e_det   = lmux_json_esc(detail ? detail : "");
    const char *e_trace = lmux_json_esc(trace_id ? trace_id : "null");
    /* Size the buffer to the escaped text, so a long detail cannot be cut
     * off mid-JSON the way a fixed 1 KiB buffer could. */
    int need = snprintf(NULL, 0, fmt, e_type, e_title, e_code, e_det, e_trace);
    char *resp = need > 0 ? malloc((size_t)need + 1) : NULL;
    if (!resp) return strdup("{\"ok\":false,\"error\":{\"code\":\"oom\",\"title\":\"Out of Memory\"}}");
    snprintf(resp, (size_t)need + 1, fmt, e_type, e_title, e_code, e_det, e_trace);
    return resp;
}

static char *dispatch_v1_json(lmux_app *app, const char *json_request) {
    if (!app || !json_request) {
        dispatch_fire_command_error(app, "", "invalid_request", "null request");
        return make_error_response("urn:lmux:invalid-request", "Invalid Request",
                                    "invalid_request", "null request", NULL);
    }

    /* Enforce maximum request size (64KB). */
    size_t req_len = strlen(json_request);
    if (req_len > 65536) {
        dispatch_fire_command_error(app, "", "invalid_request", "request too large (max 64KB)");
        return make_error_response("urn:lmux:invalid-request", "Invalid Request",
                                    "invalid_request", "request too large (max 64KB)", NULL);
    }

    /* "cmd" and "args" are request-level fields: only the outermost object
     * counts, so a nested {"args":{"cmd":...}} can never pick the command. */
    char cmd[128] = {0};
    {
        const char *cv = json_find_toplevel_key(json_request, "cmd", NULL);
        if (cv) lmux_json_decode_string(cv, cmd, sizeof cmd);
    }

    if (!cmd[0]) {
        dispatch_fire_command_error(app, "", "invalid_request", "missing cmd field");
        return make_error_response("urn:lmux:invalid-request", "Invalid Request",
                                    "invalid_request", "missing cmd field", NULL);
    }

    /* Validate command name: alphanumeric, dots, underscores, hyphens only. */
    for (const char *p = cmd; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
            dispatch_fire_command_error(app, cmd, "invalid_request", "invalid cmd characters");
            return make_error_response("urn:lmux:invalid-request", "Invalid Request",
                                        "invalid_request", "invalid cmd characters", NULL);
        }
    }

    /* Extract args object (everything after "args":{) */
    const char *args_start = json_find_toplevel_key(json_request, "args", NULL);
    /* Dynamic args buffer: starts at 1KB, grows if needed (L5 fix) */
    size_t args_cap = 1024;
    char *args_buf = calloc(args_cap, 1);
    if (!args_buf) {
        dispatch_fire_command_error(app, cmd, "oom", "out of memory");
        return make_error_response("urn:lmux:internal-error", "Internal Error",
                                    "oom", "out of memory", NULL);
    }
    if (args_start) {
        /* Find matching brace, skipping braces inside JSON strings.
         * Enforce max nesting depth of 8 to prevent stack abuse. */
        #define MAX_JSON_DEPTH 8
        int depth = 0;
        int in_string = 0;
        size_t j = 0;
        for (const char *p = args_start; *p && j < args_cap - 1; p++) {
            if (j + 2 >= args_cap) {
                /* Grow buffer (L5 fix) */
                args_cap *= 2;
                char *tmp = realloc(args_buf, args_cap);
                if (!tmp) { free(args_buf); 
                    dispatch_fire_command_error(app, cmd, "oom", "out of memory");
                    return make_error_response("urn:lmux:internal-error", "Internal Error", "oom", "out of memory", NULL); }
                args_buf = tmp;
            }
            if (in_string) {
                args_buf[j++] = *p;
                if (*p == '\\' && *(p + 1)) {
                    /* skip escaped character */
                    p++;
                    if (*p && j < args_cap - 1) args_buf[j++] = *p;
                } else if (*p == '"') {
                    in_string = 0;
                }
            } else {
                if (*p == '"') {
                    in_string = 1;
                } else if (*p == '{') {
                    depth++;
                    if (depth > MAX_JSON_DEPTH) {
                        free(args_buf);
                        dispatch_fire_command_error(app, cmd, "invalid_request", "JSON nesting too deep (max 8)");
                        return make_error_response("urn:lmux:invalid-request", "Invalid Request",
                                                    "invalid_request", "JSON nesting too deep (max 8)", NULL);
                    }
                } else if (*p == '}') {
                    depth--;
                    if (depth < 0) break;
                }
                args_buf[j++] = *p;
                if (depth == 0) break;
            }
        }
        args_buf[j] = 0;
        #undef MAX_JSON_DEPTH
    }

    /* Use read-write lock: reads don't block concurrent reads (C1 fix). */
    char *response;
    if (is_readonly_cmd(cmd)) {
        pthread_rwlock_rdlock(&app->rw_lock);
        response = dispatch_command(app, cmd, args_buf);
        pthread_rwlock_unlock(&app->rw_lock);
    } else {
        pthread_rwlock_wrlock(&app->rw_lock);
        response = dispatch_command(app, cmd, args_buf);
        pthread_rwlock_unlock(&app->rw_lock);
    }
    free(args_buf);
    return response;
}

/* ---- Protocol v2 --------------------------------------------------------
 * Opt-in per request: {"v":2,"id":<string|integer>,"cmd":...,"args":{...}}.
 * The reply is the v1 reply with "v":2 and the request's "id" put first:
 *   {"v":2,"id":"r7","ok":true,"result":{...}}
 * so a client can match replies to requests and tell versions apart. A
 * request without "v" (or with "v":1) gets the v1 reply byte for byte, so
 * existing clients are unaffected. */

/* Prefix a reply object with "v":2 (and "id"). Takes ownership of `reply`. */
static char *v2_wrap(char *reply, const char *id_json) {
    if (!reply || reply[0] != '{') return reply;
    size_t len = strlen(reply);
    size_t extra = 16 + (id_json ? strlen(id_json) : 0);
    char *out = malloc(len + extra);
    if (!out) return reply;
    bool empty = reply[1] == '}';
    int n = id_json ? snprintf(out, extra, "{\"v\":2,\"id\":%s%s", id_json, empty ? "" : ",")
                    : snprintf(out, extra, "{\"v\":2%s", empty ? "" : ",");
    memcpy(out + n, reply + 1, len);              /* includes the NUL */
    free(reply);
    return out;
}

static char *v2_error(const char *id_json, const char *code, const char *message) {
    char *r = make_error_response("urn:lmux:invalid-request", "Invalid Request",
                                  code, message, NULL);
    return v2_wrap(r, id_json);
}

char *lmux_dispatch_json(lmux_app *app, const char *json_request) {
    if (!app || !json_request) return dispatch_v1_json(app, json_request);
    const char *vv = json_find_toplevel_key(json_request, "v", NULL);
    if (!vv) return dispatch_v1_json(app, json_request);

    /* "id": a string (re-escaped) or an integer, echoed as given. */
    char id_json[300] = {0};
    const char *iv = json_find_toplevel_key(json_request, "id", NULL);
    bool bad_id = false;
    if (iv && *iv == '"') {
        /* Up to 255 bytes, and short enough to echo escaped in id_json;
         * a longer id is refused rather than cut into invalid JSON. */
        char id[256];
        const char *close = iv + 1;
        while (*close && *close != '"') close += (*close == '\\' && close[1]) ? 2 : 1;
        if ((size_t)(close - iv) > sizeof id ||
            !lmux_json_decode_string(iv, id, sizeof id) ||
            lmux_json_escaped_size(id) + 2 > sizeof id_json)
            bad_id = true;
        else
            snprintf(id_json, sizeof id_json, "\"%s\"", lmux_json_esc(id));
    } else if (iv) {
        size_t k = (*iv == '-') ? 1 : 0;
        while (iv[k] >= '0' && iv[k] <= '9' && k < 19) k++;
        bool digits = k > (size_t)(*iv == '-');
        char after = iv[k];
        if (digits && (after == ',' || after == '}' || after == ' ' || after == '\t' ||
                       after == '\n' || after == '\r')) {
            memcpy(id_json, iv, k);
            id_json[k] = 0;
        } else {
            bad_id = true;
        }
    }
    const char *idp = id_json[0] ? id_json : NULL;

    int v = 0;
    if (*vv >= '0' && *vv <= '9') v = atoi(vv);
    if (v == 1) return dispatch_v1_json(app, json_request);   /* explicit v1 */
    if (v < 1 || v > LMUX_PROTOCOL_MAX) {
        dispatch_fire_command_error(app, "", "unsupported_version", "protocol version must be 1 or 2");
        return v2_error(idp, "unsupported_version", "protocol version must be 1 or 2");
    }
    if (bad_id) {
        dispatch_fire_command_error(app, "", "invalid_request", "id must be a string (max 255 bytes) or an integer");
        return v2_error(NULL, "invalid_request", "id must be a string (max 255 bytes) or an integer");
    }
    return v2_wrap(dispatch_v1_json(app, json_request), idp);
}
