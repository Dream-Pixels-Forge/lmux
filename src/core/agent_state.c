/*
 * agent_state.c: per-pane agent state (working, blocked, idle, ...).
 *
 * Agents report their own state through hooks that run `lmux agent.report`
 * inside the pane (LMUX_PANE_ID is set there). Each change is pushed as an
 * "agent.state" event, so the GUI and `lmux agent.wait` see it at once.
 */
#include "model_internal.h"

static const char *const STATE_NAMES[LMUX_AGENT__COUNT] = {
    "none", "starting", "working", "blocked", "idle", "done", "failed",
};

const char *lmux_agent_state_name(lmux_agent_state s) {
    return (s >= 0 && s < LMUX_AGENT__COUNT) ? STATE_NAMES[s] : "none";
}

bool lmux_agent_state_parse(const char *name, lmux_agent_state *out) {
    if (!name) return false;
    for (int i = 0; i < LMUX_AGENT__COUNT; i++) {
        if (strcmp(name, STATE_NAMES[i]) == 0) {
            if (out) *out = (lmux_agent_state)i;
            return true;
        }
    }
    return false;
}

/* Set a pane's agent state. Emits "agent.state" when the state, agent or
 * reason changes. Returns true if anything changed. */
bool pane_set_agent_state(lmux_app *app, lmux_pane *p, lmux_agent_state s,
                          const char *agent, const char *reason, const char *session) {
    if (!app || !p) return false;
    lmux_agent_state prev = (lmux_agent_state)p->agent_state;
    bool changed = prev != s;
    if (agent && agent[0] && strcmp(agent, p->agent_name) != 0) {
        snprintf(p->agent_name, sizeof p->agent_name, "%s", agent);
        changed = true;
    }
    const char *r = reason ? reason : "";
    if (strcmp(r, p->agent_reason) != 0) {
        snprintf(p->agent_reason, sizeof p->agent_reason, "%s", r);
        changed = true;
    }
    if (session && session[0])
        snprintf(p->agent_session, sizeof p->agent_session, "%s", session);
    if (!changed) return false;
    if (prev != s || !p->agent_since_ms) p->agent_since_ms = now_wall_ms();
    p->agent_state = s;
    lmux_event_push(app, "agent.state", "agent",
        "\"pane_id\":%u,\"workspace_id\":%u,\"surface_id\":%u,\"agent\":\"%s\","
        "\"state\":\"%s\",\"prev\":\"%s\",\"reason\":\"%s\",\"since_ms\":%ld",
        p->id, p->owner ? p->owner->id : 0, p->surface ? p->surface->id : 0,
        lmux_json_esc(p->agent_name), lmux_agent_state_name(s),
        lmux_agent_state_name(prev), lmux_json_esc(p->agent_reason), p->agent_since_ms);
    return true;
}

/* The pane's process exited: a reporting agent is done (exit 0) or failed. */
void pane_agent_on_exit(lmux_app *app, lmux_pane *p, int exit_code) {
    if (!p || p->agent_state == LMUX_AGENT_NONE ||
        p->agent_state == LMUX_AGENT_DONE || p->agent_state == LMUX_AGENT_FAILED)
        return;
    char why[64];
    snprintf(why, sizeof why, "process exited (%d)", exit_code);
    pane_set_agent_state(app, p, exit_code == 0 ? LMUX_AGENT_DONE : LMUX_AGENT_FAILED,
                         NULL, why, NULL);
}

/* --- agent.report --- {state, pane_id?, agent?, reason?, session_id?}
 * Called by an agent's hooks. pane_id defaults to the focused pane, but the
 * CLI always fills it from $LMUX_PANE_ID. */
int cmd_agent_report(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char state_s[32] = {0}, agent[32] = {0}, reason[256] = {0}, session[96] = {0};
        json_extract_string(args_json, "state", state_s, sizeof state_s);
        json_extract_string(args_json, "agent", agent, sizeof agent);
        json_extract_string(args_json, "reason", reason, sizeof reason);
        json_extract_string(args_json, "session_id", session, sizeof session);
        lmux_agent_state s;
        if (!lmux_agent_state_parse(state_s, &s) || s == LMUX_AGENT_NONE) {
            RESULT_SETF("{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":"
                        "\"state must be starting, working, blocked, idle, done or failed\"}}");
            goto done;
        }
        bool given = false;
        lmux_pane *p = arg_pane(app, args_json, &given);
        if (!given) {
            lmux_workspace *fws = lmux_workspace_focused(app);
            p = fws ? lmux_pane_focused(fws) : NULL;
        }
        if (!p) {
            RESULT_SETF(PANE_NOT_FOUND_JSON);
            goto done;
        }
        lmux_agent_state prev = (lmux_agent_state)p->agent_state;
        bool changed = pane_set_agent_state(app, p, s, agent, reason, session);
        RESULT_SETF("{\"ok\":true,\"result\":{\"pane_id\":%u,\"state\":\"%s\",\"prev\":\"%s\",\"changed\":%s}}",
                    p->id, lmux_agent_state_name(s), lmux_agent_state_name(prev),
                    changed ? "true" : "false");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- agent.states --- {workspace_id?, pane_id?, state?}: every pane with an agent
 * state, oldest change first within each state, plus counts per state. */
int cmd_agent_states(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char ws_s[32] = {0}, pane_s[32] = {0}, filter_s[32] = {0};
        json_extract_string(args_json, "workspace_id", ws_s, sizeof ws_s);
        json_extract_string(args_json, "pane_id", pane_s, sizeof pane_s);
        json_extract_string(args_json, "state", filter_s, sizeof filter_s);
        lmux_agent_state filter = LMUX_AGENT_NONE;
        if (filter_s[0] && !lmux_agent_state_parse(filter_s, &filter)) {
            RESULT_SETF("{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"unknown state\"}}");
            goto done;
        }
        lmux_id ws_filter = ws_s[0] ? (lmux_id)atol(ws_s) : 0;
        lmux_id pane_filter = pane_s[0] ? (lmux_id)atol(pane_s) : 0;
        long now = now_wall_ms();
        int counts[LMUX_AGENT__COUNT] = {0};
        int n = 0;
        RESULT_SETF("{\"ok\":true,\"result\":{\"agents\":[");
        for (size_t wi = 0; wi < app->workspaces.len; wi++) {
            lmux_workspace *ws = app->workspaces.items[wi];
            if (ws_filter && ws->id != ws_filter) continue;
            for (size_t si = 0; si < ws->surfaces.len; si++) {
                lmux_surface *sf = ws->surfaces.items[si];
                for (size_t pi = 0; pi < sf->panes.len; pi++) {
                    lmux_pane *p = sf->panes.items[pi];
                    if (p->agent_state == LMUX_AGENT_NONE) continue;
                    if (pane_filter && p->id != pane_filter) continue;
                    counts[p->agent_state]++;
                    if (filter && p->agent_state != (int)filter) continue;
                    RESULT_APPENDF("%s{\"pane_id\":%u,\"workspace_id\":%u,\"workspace\":\"%s\","
                        "\"surface_id\":%u,\"agent\":\"%s\",\"state\":\"%s\",\"reason\":\"%s\","
                        "\"session_id\":\"%s\",\"since_ms\":%ld,\"age_ms\":%ld}",
                        n++ ? "," : "", p->id, ws->id, JESC(ws->title), sf->id,
                        JESC(p->agent_name), lmux_agent_state_name((lmux_agent_state)p->agent_state),
                        JESC(p->agent_reason), JESC(p->agent_session), p->agent_since_ms,
                        now - p->agent_since_ms);
                }
            }
        }
        RESULT_APPENDF("],\"counts\":{");
        for (int i = 1; i < LMUX_AGENT__COUNT; i++)
            RESULT_APPENDF("%s\"%s\":%d", i > 1 ? "," : "", lmux_agent_state_name((lmux_agent_state)i), counts[i]);
        RESULT_APPENDF("}}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}
