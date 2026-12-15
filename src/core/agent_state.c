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

static const char *agent_source_name(int src) {
    return src == LMUX_AGENT_SRC_HOOK ? "hook"
         : src == LMUX_AGENT_SRC_HEURISTIC ? "heuristic" : "none";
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
        "\"state\":\"%s\",\"prev\":\"%s\",\"reason\":\"%s\",\"since_ms\":%ld,"
        "\"source\":\"%s\"",
        p->id, p->owner ? p->owner->id : 0, p->surface ? p->surface->id : 0,
        lmux_json_esc(p->agent_name), lmux_agent_state_name(s),
        lmux_agent_state_name(prev), lmux_json_esc(p->agent_reason), p->agent_since_ms,
        agent_source_name(p->agent_source));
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

/* How much a state needs the user, for picking a workspace's headline. */
static int state_urgency(int s) {
    switch (s) {
    case LMUX_AGENT_BLOCKED:  return 6;
    case LMUX_AGENT_FAILED:   return 5;
    case LMUX_AGENT_WORKING:  return 4;
    case LMUX_AGENT_STARTING: return 3;
    case LMUX_AGENT_IDLE:     return 2;
    case LMUX_AGENT_DONE:     return 1;
    default:                  return 0;
    }
}

/* The workspace's agent pane that most needs the user (blocked first, then
 * failed, working, ...; the longest-waiting wins a tie), or NULL. Counts per
 * state go to `counts` (LMUX_AGENT__COUNT entries) when given. */
lmux_pane *workspace_agent_headline(lmux_workspace *ws, int *counts) {
    lmux_pane *best = NULL;
    if (counts) memset(counts, 0, sizeof(int) * LMUX_AGENT__COUNT);
    if (!ws) return NULL;
    for (size_t si = 0; si < ws->surfaces.len; si++) {
        lmux_surface *sf = ws->surfaces.items[si];
        for (size_t pi = 0; pi < sf->panes.len; pi++) {
            lmux_pane *p = sf->panes.items[pi];
            if (p->agent_state <= LMUX_AGENT_NONE || p->agent_state >= LMUX_AGENT__COUNT) continue;
            if (counts) counts[p->agent_state]++;
            int u = state_urgency(p->agent_state);
            int bu = best ? state_urgency(best->agent_state) : -1;
            if (u > bu || (u == bu && p->agent_since_ms < best->agent_since_ms)) best = p;
        }
    }
    return best;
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
        p->agent_source = LMUX_AGENT_SRC_HOOK;   /* hooks override the fallback */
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
                        "\"session_id\":\"%s\",\"since_ms\":%ld,\"age_ms\":%ld,\"source\":\"%s\"}",
                        n++ ? "," : "", p->id, ws->id, JESC(ws->title), sf->id,
                        JESC(p->agent_name), lmux_agent_state_name((lmux_agent_state)p->agent_state),
                        JESC(p->agent_reason), JESC(p->agent_session), p->agent_since_ms,
                        now - p->agent_since_ms, agent_source_name(p->agent_source));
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

/* ------------------------------------------------------------------ */
/* Fallback for agents without hooks                                   */
/*                                                                     */
/* An agent whose hooks are not installed still shows up: when a known */
/* agent is the pane's foreground process, its state is inferred from  */
/* the pane: output that is not just the echo of typing means working, */
/* an OSC 9/99/777 notification means it wants the user (blocked) until */
/* the user types, and quiet means idle. A hook report on the pane      */
/* turns this off for good: hooks know better.                          */
/*                                                                     */
/* The pty reader runs under the model's read lock (read-screen pumps  */
/* output), so it only records times and the notification text here;   */
/* pane_agent_tick(), under the write lock, acts on them.               */
/* ------------------------------------------------------------------ */

#define AGENT_PROBE_MS    500   /* how often to look at the foreground   */
#define AGENT_ECHO_MS     400   /* output this soon after input is echo  */
#define AGENT_QUIET_MS   2000   /* this long without output means idle   */

static const char *const KNOWN_AGENTS[] = {
    "claude", "codex", "gemini", "opencode", "pi", "aider", "goose", "amp",
    "cursor-agent", "qwen", "crush", "copilot", NULL,
};

/* Script-host binaries whose first argument is the program that matters. */
static const char *const HOSTS[] = {
    "node", "bun", "deno", "python", "python3", "sh", "bash", "npx", NULL,
};

/* Install paths of npm-packaged agents (argv[1] of node or bun). */
static const struct { const char *needle, *agent; } PACKAGES[] = {
    {"claude-code", "claude"}, {"gemini-cli", "gemini"}, {"/codex", "codex"},
    {"opencode", "opencode"}, {"pi-coding-agent", "pi"}, {"/qwen-code", "qwen"},
    {NULL, NULL},
};

static bool in_list(const char *s, const char *const *list) {
    for (int i = 0; list[i]; i++)
        if (strcmp(s, list[i]) == 0) return true;
    return false;
}

static const char *base_name(const char *path) {
    const char *b = strrchr(path, '/');
    return b ? b + 1 : path;
}

/* Name of the known agent in the pane's foreground process group, or NULL. */
static const char *foreground_agent(lmux_pane *p) {
    if (p->pty_fd < 0 || p->pty_eof) return NULL;
    pid_t pg = tcgetpgrp(p->pty_fd);
    if (pg <= 0) return NULL;
    char path[64], buf[1024];
    snprintf(path, sizeof path, "/proc/%d/cmdline", (int)pg);
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    if (n == 0) return NULL;
    buf[n] = 0;
    const char *argv0 = buf;
    const char *argv1 = strlen(argv0) + 1 < n ? argv0 + strlen(argv0) + 1 : "";
    const char *b0 = base_name(argv0);
    for (int i = 0; KNOWN_AGENTS[i]; i++)
        if (strcmp(b0, KNOWN_AGENTS[i]) == 0) return KNOWN_AGENTS[i];
    if (!in_list(b0, HOSTS) || !argv1[0]) return NULL;
    const char *b1 = base_name(argv1);
    for (int i = 0; KNOWN_AGENTS[i]; i++)
        if (strcmp(b1, KNOWN_AGENTS[i]) == 0) return KNOWN_AGENTS[i];
    for (int i = 0; PACKAGES[i].needle; i++)
        if (strstr(argv1, PACKAGES[i].needle)) return PACKAGES[i].agent;
    return NULL;
}

void pane_agent_note_output(lmux_pane *p) {
    if (!p) return;
    long now = now_mono_ms();
    /* Typing into a TUI makes it redraw; that is not the agent working. */
    if (now - p->agent_in_ms > AGENT_ECHO_MS) p->agent_out_ms = now;
}

void pane_agent_note_input(lmux_pane *p) {
    if (p) p->agent_in_ms = now_mono_ms();
}

void pane_agent_note_osc(lmux_pane *p, const char *text, bool waiting) {
    if (!p || !text) return;
    snprintf(p->osc_pending, sizeof p->osc_pending, "%s", text);
    p->osc_pending_set = true;
    p->osc_pending_waiting = waiting;
}

void pane_agent_tick(lmux_app *app, lmux_pane *p) {
    if (!app || !p) return;
    long now = now_mono_ms();
    if (p->osc_pending_set) {
        p->osc_pending_set = false;
        p->agent_attn_ms = now;
        lmux_pane_notify(app, p, NULL, p->osc_pending, p->osc_pending_waiting, "osc");
    }
    if (p->agent_source == LMUX_AGENT_SRC_HOOK) return;
    if (p->pane_died || p->pty_eof) {
        /* The process is gone: pane_agent_on_exit() has the last word. */
        p->agent_fg[0] = 0;
        return;
    }

    if (now - p->agent_probe_ms >= AGENT_PROBE_MS) {
        p->agent_probe_ms = now;
        const char *fg = foreground_agent(p);
        if (!fg && p->agent_fg[0]) {
            /* The agent left the foreground (back at the shell prompt). */
            p->agent_fg[0] = 0;
            if (p->agent_source == LMUX_AGENT_SRC_HEURISTIC &&
                p->agent_state != LMUX_AGENT_DONE && p->agent_state != LMUX_AGENT_FAILED)
                pane_set_agent_state(app, p, LMUX_AGENT_DONE, NULL, "agent exited", NULL);
        } else if (fg && strcmp(fg, p->agent_fg) != 0) {
            snprintf(p->agent_fg, sizeof p->agent_fg, "%s", fg);
            p->agent_source = LMUX_AGENT_SRC_HEURISTIC;
        }
    }
    if (!p->agent_fg[0] || p->agent_source != LMUX_AGENT_SRC_HEURISTIC) return;

    lmux_agent_state s;
    const char *reason = "";
    if (p->agent_attn_ms > p->agent_in_ms) {
        s = LMUX_AGENT_BLOCKED;   /* asked for attention, no reply yet */
        reason = p->agent_state == LMUX_AGENT_BLOCKED ? p->agent_reason : p->osc_pending;
    } else if ((p->agent_out_ms && now - p->agent_out_ms < AGENT_QUIET_MS) ||
               (p->agent_state == LMUX_AGENT_BLOCKED) ||
               (p->agent_state == LMUX_AGENT_WORKING && now - p->agent_in_ms < AGENT_QUIET_MS &&
                p->agent_attn_ms && p->agent_in_ms > p->agent_attn_ms)) {
        /* Output, or the user just answered a request: it goes back to work
         * (its first redraw is hidden by the echo window). */
        s = LMUX_AGENT_WORKING;
    } else {
        s = LMUX_AGENT_IDLE;
    }
    char why[sizeof p->agent_reason];
    snprintf(why, sizeof why, "%s", reason);
    pane_set_agent_state(app, p, s, p->agent_fg, why, NULL);
}

/* ------------------------------------------------------------------ *
 * Approvals (Phase 5.3a, THREAT-MODEL T10/T11)
 *
 * While the user is away, an agent's permission prompt can be answered
 * from elsewhere (the phone page in 5.3b, or `lmux approvals` here). The
 * hook (`lmux agent report blocked --decide`) registers the prompt with
 * approval.request and polls approval.get; an answer goes back to the agent
 * only as the hook's structured decision, never as keystrokes.
 *
 * - Nothing is registered unless away is on: otherwise the hook returns at
 *   once with no decision and the agent shows its own dialog.
 * - Each prompt has a fresh id and a hash over its id, pane, agent, tool and
 *   summary. An answer must carry both, so it applies only to the prompt the
 *   answering screen showed (T11). The hash binds; it is not a secret.
 * - Turning away off withdraws every pending prompt: the hooks return with
 *   no decision and the desktop dialog takes over.
 * - A client running inside the prompt's own pane cannot answer it (checked
 *   by process ancestry: defence in depth, not a boundary, since a process
 *   can leave the tree).
 * ------------------------------------------------------------------ */

#define APPROVAL_MAX 32
#define APPROVAL_TTL_MS (15L * 60 * 1000)   /* above any hook timeout */

typedef enum { APPR_FREE = 0, APPR_PENDING, APPR_ALLOW, APPR_DENY, APPR_WITHDRAWN } appr_state;

typedef struct {
    appr_state state;
    unsigned   id;
    lmux_id    pane_id;
    long       created_ms;
    char       agent[32];
    char       tool[64];
    char       summary[512];
    char       hash[17];
    char       message[256];   /* deny reason passed to the agent */
} approval;

static pthread_mutex_t g_appr_lock = PTHREAD_MUTEX_INITIALIZER;
static approval g_appr[APPROVAL_MAX];
static unsigned g_appr_next = 1;
static bool g_away = false;

static const char *appr_state_name(appr_state s) {
    switch (s) {
    case APPR_PENDING:   return "pending";
    case APPR_ALLOW:     return "allow";
    case APPR_DENY:      return "deny";
    case APPR_WITHDRAWN: return "withdrawn";
    default:             return "none";
    }
}

static void fnv_mix(uint64_t *h, const char *s) {
    for (; *s; s++) { *h ^= (unsigned char)*s; *h *= 1099511628211ULL; }
    *h ^= 0x1f; *h *= 1099511628211ULL;   /* field separator */
}

static void approval_hash(approval *a) {
    uint64_t h = 14695981039346656037ULL;
    char num[64];
    snprintf(num, sizeof num, "%u|%u|%ld", a->id, (unsigned)a->pane_id, a->created_ms);
    fnv_mix(&h, num);
    fnv_mix(&h, a->agent);
    fnv_mix(&h, a->tool);
    fnv_mix(&h, a->summary);
    snprintf(a->hash, sizeof a->hash, "%016llx", (unsigned long long)h);
}

/* Drop prompts whose hook can no longer be waiting. Caller holds the lock. */
static void approvals_expire(long now) {
    for (int i = 0; i < APPROVAL_MAX; i++)
        if (g_appr[i].state != APPR_FREE && now - g_appr[i].created_ms > APPROVAL_TTL_MS)
            g_appr[i].state = APPR_FREE;
}

static approval *approval_find(unsigned id) {
    for (int i = 0; i < APPROVAL_MAX; i++)
        if (g_appr[i].state != APPR_FREE && g_appr[i].id == id) return &g_appr[i];
    return NULL;
}

/* Is `pid` the pane's process or one of its descendants? */
static bool pid_in_pane_tree(pid_t pid, pid_t root) {
    if (pid <= 0 || root <= 0) return false;
    for (int depth = 0; depth < 64 && pid > 1; depth++) {
        if (pid == root) return true;
        char path[64], buf[512];
        snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
        FILE *f = fopen(path, "r");
        if (!f) return false;
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        const char *rp = strrchr(buf, ')');   /* comm may hold spaces or ')' */
        int ppid = 0;
        char st;
        if (!rp || sscanf(rp + 1, " %c %d", &st, &ppid) != 2) return false;
        pid = (pid_t)ppid;
    }
    return false;
}

static unsigned arg_uint(const char *args_json, const char *key) {
    char s[32] = {0};
    int v = 0;
    if (json_extract_string(args_json, key, s, sizeof s)) return (unsigned)strtoul(s, NULL, 10);
    if (lmux_json_extract_int(args_json, key, &v) && v > 0) return (unsigned)v;
    return 0;
}

/* --- approval.away --- {on?}: set or read the away switch. */
int cmd_approval_away(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char on_s[16] = {0};
        bool on_b = false, set = false, on = false;
        if (lmux_json_extract_bool(args_json, "on", &on_b)) { set = true; on = on_b; }
        else if (json_extract_string(args_json, "on", on_s, sizeof on_s)) {
            if (!strcmp(on_s, "on") || !strcmp(on_s, "true") || !strcmp(on_s, "1")) { set = true; on = true; }
            else if (!strcmp(on_s, "off") || !strcmp(on_s, "false") || !strcmp(on_s, "0")) { set = true; on = false; }
            else {
                RESULT_SETF("{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":\"on must be on or off\"}}");
                goto done;
            }
        }
        int withdrawn = 0;
        pthread_mutex_lock(&g_appr_lock);
        bool prev = g_away;
        if (set) {
            g_away = on;
            if (!on)
                for (int i = 0; i < APPROVAL_MAX; i++)
                    if (g_appr[i].state == APPR_PENDING) { g_appr[i].state = APPR_WITHDRAWN; withdrawn++; }
        }
        bool now_away = g_away;
        pthread_mutex_unlock(&g_appr_lock);
        if (set && prev != now_away)
            lmux_event_push(app, "approval.away", "agent", "\"away\":%s,\"withdrawn\":%d",
                            now_away ? "true" : "false", withdrawn);
        RESULT_SETF("{\"ok\":true,\"result\":{\"away\":%s,\"withdrawn\":%d}}",
                    now_away ? "true" : "false", withdrawn);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- approval.request --- {pane_id, agent, tool, summary}: from the hook.
 * Registers the prompt only while away is on. */
int cmd_approval_request(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        approval a;
        memset(&a, 0, sizeof a);
        json_extract_string(args_json, "agent", a.agent, sizeof a.agent);
        json_extract_string(args_json, "tool", a.tool, sizeof a.tool);
        json_extract_string(args_json, "summary", a.summary, sizeof a.summary);
        bool given = false;
        lmux_pane *p = arg_pane(app, args_json, &given);
        if (!given || !p) {
            RESULT_SETF(PANE_NOT_FOUND_JSON);
            goto done;
        }
        a.pane_id = p->id;
        long now = now_wall_ms();
        pthread_mutex_lock(&g_appr_lock);
        approvals_expire(now);
        approval *slot = NULL;
        if (g_away)
            for (int i = 0; i < APPROVAL_MAX && !slot; i++)
                if (g_appr[i].state == APPR_FREE) slot = &g_appr[i];
        if (slot) {
            a.state = APPR_PENDING;
            a.id = g_appr_next++;
            if (!g_appr_next) g_appr_next = 1;
            a.created_ms = now;
            approval_hash(&a);
            *slot = a;
        }
        bool away = g_away;
        pthread_mutex_unlock(&g_appr_lock);
        if (!slot) {
            RESULT_SETF("{\"ok\":true,\"result\":{\"pending\":false,\"away\":%s}}", away ? "true" : "false");
            goto done;
        }
        lmux_event_push(app, "approval.requested", "agent",
            "\"id\":%u,\"pane_id\":%u,\"agent\":\"%s\",\"tool\":\"%s\",\"summary\":\"%s\","
            "\"prompt_hash\":\"%s\",\"since_ms\":%ld",
            a.id, (unsigned)a.pane_id, lmux_json_esc(a.agent), lmux_json_esc(a.tool),
            lmux_json_esc(a.summary), a.hash, a.created_ms);
        RESULT_SETF("{\"ok\":true,\"result\":{\"pending\":true,\"id\":%u,\"prompt_hash\":\"%s\"}}",
                    a.id, a.hash);
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- approval.get --- {id}: the hook polls its prompt. A final state is
 * returned once and the prompt is then forgotten. */
int cmd_approval_get(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        unsigned id = arg_uint(args_json, "id");
        char msg[256] = {0};
        pthread_mutex_lock(&g_appr_lock);
        approvals_expire(now_wall_ms());
        approval *a = approval_find(id);
        appr_state st = a ? a->state : APPR_FREE;
        if (a && st != APPR_PENDING) {
            snprintf(msg, sizeof msg, "%s", a->message);
            a->state = APPR_FREE;
        }
        pthread_mutex_unlock(&g_appr_lock);
        if (st == APPR_FREE) {
            RESULT_SETF("{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"no such approval\"}}");
            goto done;
        }
        RESULT_SETF("{\"ok\":true,\"result\":{\"id\":%u,\"state\":\"%s\",\"message\":\"%s\"}}",
                    id, appr_state_name(st), lmux_json_esc(msg));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- approval.cancel --- {id}: the hook gave up (timeout or interrupt). */
int cmd_approval_cancel(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        unsigned id = arg_uint(args_json, "id");
        pthread_mutex_lock(&g_appr_lock);
        approval *a = approval_find(id);
        bool found = a != NULL;
        if (a) a->state = APPR_FREE;
        pthread_mutex_unlock(&g_appr_lock);
        if (found)
            lmux_event_push(app, "approval.resolved", "agent", "\"id\":%u,\"state\":\"cancelled\"", id);
        RESULT_SETF("{\"ok\":true,\"result\":{\"id\":%u,\"cancelled\":%s}}", id, found ? "true" : "false");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- approval.list --- pending prompts, oldest first, and the away switch. */
int cmd_approval_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        approval snap[APPROVAL_MAX];
        int n = 0;
        pthread_mutex_lock(&g_appr_lock);
        approvals_expire(now_wall_ms());
        for (int i = 0; i < APPROVAL_MAX; i++)
            if (g_appr[i].state == APPR_PENDING) snap[n++] = g_appr[i];
        bool away = g_away;
        pthread_mutex_unlock(&g_appr_lock);
        for (int i = 1; i < n; i++)   /* insertion sort by id: oldest first */
            for (int j = i; j > 0 && snap[j - 1].id > snap[j].id; j--) {
                approval t = snap[j]; snap[j] = snap[j - 1]; snap[j - 1] = t;
            }
        RESULT_SETF("{\"ok\":true,\"result\":{\"away\":%s,\"approvals\":[", away ? "true" : "false");
        for (int i = 0; i < n; i++)
            RESULT_APPENDF("%s{\"id\":%u,\"pane_id\":%u,\"agent\":\"%s\",\"tool\":\"%s\","
                           "\"summary\":\"%s\",\"prompt_hash\":\"%s\",\"since_ms\":%ld}",
                           i ? "," : "", snap[i].id, (unsigned)snap[i].pane_id,
                           lmux_json_esc(snap[i].agent), lmux_json_esc(snap[i].tool),
                           lmux_json_esc(snap[i].summary), snap[i].hash, snap[i].created_ms);
        RESULT_APPENDF("]}}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- approval.answer --- {id, prompt_hash, answer: allow|deny, message?} */
int cmd_approval_answer(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        unsigned id = arg_uint(args_json, "id");
        char hash[32] = {0}, answer[16] = {0}, message[256] = {0};
        json_extract_string(args_json, "prompt_hash", hash, sizeof hash);
        json_extract_string(args_json, "answer", answer, sizeof answer);
        json_extract_string(args_json, "message", message, sizeof message);
        appr_state want = !strcmp(answer, "allow") ? APPR_ALLOW
                        : !strcmp(answer, "deny")  ? APPR_DENY : APPR_FREE;
        if (!id || !hash[0] || want == APPR_FREE) {
            RESULT_SETF("{\"ok\":false,\"error\":{\"code\":\"invalid_params\",\"message\":"
                        "\"approval.answer needs id, prompt_hash and answer (allow or deny)\"}}");
            goto done;
        }
        pthread_mutex_lock(&g_appr_lock);
        approvals_expire(now_wall_ms());
        approval *a = approval_find(id);
        const char *err = NULL, *code = NULL;
        lmux_id pane_id = 0;
        if (!a)                                { code = "not_found"; err = "no such approval (answered, withdrawn or expired)"; }
        else if (a->state != APPR_PENDING)     { code = "conflict";  err = "this prompt was already answered"; }
        else if (strcmp(a->hash, hash) != 0)   { code = "stale";     err = "prompt_hash does not match this prompt"; }
        else pane_id = a->pane_id;
        pthread_mutex_unlock(&g_appr_lock);
        if (!err) {
            /* Ancestry is read without the lock: /proc reads can block. */
            lmux_pane *p = app_find_pane(app, pane_id);
            if (p && pid_in_pane_tree(lmux_tl_peer_pid, p->child_pid)) {
                code = "forbidden";
                err = "a process in the prompt's own pane cannot answer it";
            }
        }
        if (!err) {
            pthread_mutex_lock(&g_appr_lock);
            a = approval_find(id);
            if (!a || a->state != APPR_PENDING || strcmp(a->hash, hash) != 0) {
                code = "conflict"; err = "the prompt changed while answering";
            } else {
                a->state = want;
                snprintf(a->message, sizeof a->message, "%s", message);
            }
            pthread_mutex_unlock(&g_appr_lock);
        }
        if (err) {
            RESULT_SETF("{\"ok\":false,\"error\":{\"code\":\"%s\",\"message\":\"%s\"}}", code, err);
            goto done;
        }
        lmux_event_push(app, "approval.resolved", "agent", "\"id\":%u,\"pane_id\":%u,\"state\":\"%s\"",
                        id, (unsigned)pane_id, appr_state_name(want));
        RESULT_SETF("{\"ok\":true,\"result\":{\"id\":%u,\"state\":\"%s\"}}", id, appr_state_name(want));
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}
