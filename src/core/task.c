/*
 * task.c: tasks (a workspace bound to a git worktree and branch) and each
 * workspace's live working directory and branch.
 *
 * The git work itself (worktree add/remove, branches) is done by the CLI
 * (`lmux task`, gui/lmux_tasks.py) as the user, outside the daemon: a
 * checkout can take seconds and dispatch holds the model lock. The daemon
 * keeps the registry: which workspace is which task, persisted in the
 * snapshot, and it starts the task's panes in its worktree.
 */
#include "model_internal.h"

#include <termios.h>

#define CWD_PROBE_MS 1000

/* ------------------------------------------------------------------ */
/* Git HEAD without forking                                            */
/* ------------------------------------------------------------------ */

static bool read_small_file(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    out[n] = 0;
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) out[--n] = 0;
    return n > 0;
}

/* The branch checked out in the repository or worktree containing `dir`:
 * reads .git/HEAD (a worktree's .git is a file naming its gitdir). A
 * detached HEAD gives the first 7 characters of the commit. */
bool git_head_branch(const char *dir, char *out, size_t cap) {
    if (!dir || !dir[0] || !out || cap == 0) return false;
    out[0] = 0;
    char cur[1024];
    snprintf(cur, sizeof cur, "%s", dir);
    for (int depth = 0; depth < 64 && cur[0]; depth++) {
        char dotgit[1100], head_path[2200], buf[1100];
        snprintf(dotgit, sizeof dotgit, "%s/.git", cur);
        struct stat st;
        if (stat(dotgit, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                snprintf(head_path, sizeof head_path, "%s/HEAD", dotgit);
            } else if (read_small_file(dotgit, buf, sizeof buf) &&
                       strncmp(buf, "gitdir: ", 8) == 0) {
                const char *gd = buf + 8;
                if (gd[0] == '/') snprintf(head_path, sizeof head_path, "%s/HEAD", gd);
                else snprintf(head_path, sizeof head_path, "%s/%s/HEAD", cur, gd);
            } else {
                return false;
            }
            char head[512];
            if (!read_small_file(head_path, head, sizeof head)) return false;
            if (strncmp(head, "ref: refs/heads/", 16) == 0)
                snprintf(out, cap, "%s", head + 16);
            else if (strncmp(head, "ref: ", 5) == 0)
                snprintf(out, cap, "%s", head + 5);
            else
                snprintf(out, cap, "%.7s", head);
            return out[0] != 0;
        }
        char *slash = strrchr(cur, '/');
        if (!slash) break;
        if (slash == cur) {
            if (cur[1] == 0) break;   /* checked "/" already */
            cur[1] = 0;
        } else {
            *slash = 0;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Live working directory                                              */
/* ------------------------------------------------------------------ */

/* The working directory of the process in the foreground of `p`'s pty
 * (the shell, or whatever it runs), or false. */
static bool pane_live_cwd(lmux_pane *p, char *out, size_t cap) {
    if (!p || p->pty_fd < 0 || p->pty_eof) return false;
    pid_t pg = tcgetpgrp(p->pty_fd);
    if (pg <= 0) pg = p->child_pid;
    if (pg <= 0) return false;
    char link[64];
    snprintf(link, sizeof link, "/proc/%d/cwd", (int)pg);
    ssize_t n = readlink(link, out, cap - 1);
    if (n <= 0) return false;
    out[n] = 0;
    return true;
}

/* Called from the tick under the write lock: keep ws->cwd on the focused
 * pane's directory (unless it is a task, whose cwd is its worktree) and
 * ws->git_branch on what is checked out there. One event per change. */
void workspace_track_cwd(lmux_app *app, lmux_workspace *ws) {
    if (!app || !ws) return;
    long now = now_mono_ms();
    if (now - ws->cwd_probe_ms < CWD_PROBE_MS) return;
    ws->cwd_probe_ms = now;
    bool changed = false;
    if (!ws->cwd_fixed) {
        char live[1024];
        lmux_pane *p = lmux_pane_focused(ws);
        if (p && pane_live_cwd(p, live, sizeof live) && strcmp(live, ws->cwd) != 0) {
            snprintf(ws->cwd, sizeof ws->cwd, "%s", live);
            changed = true;
        }
    }
    char branch[128];
    if (!git_head_branch(ws->cwd, branch, sizeof branch)) branch[0] = 0;
    if (strcmp(branch, ws->git_branch) != 0) {
        snprintf(ws->git_branch, sizeof ws->git_branch, "%s", branch);
        ws->pr_label[0] = 0;   /* belonged to the old branch */
        changed = true;
    }
    if (changed)
        lmux_event_push(app, "workspace.updated", "workspace",
                        "\"id\":%u,\"cwd\":\"%s\",\"git_branch\":\"%s\"",
                        ws->id, lmux_json_esc(ws->cwd), lmux_json_esc(ws->git_branch));
}

/* A workspace whose panes start in `cwd` and whose first pane runs
 * `command` (default: the user's shell). */
lmux_workspace *lmux_workspace_create_at(lmux_app *a, const char *title,
                                         const char *cwd, const char *command) {
    lmux_workspace *ws = workspace_create_ex(a, title, false);
    if (!ws) return NULL;
    if (cwd && cwd[0]) lmux_workspace_set_cwd(ws, cwd);
    lmux_surface *s = ws->surfaces.len ? ws->surfaces.items[0] : NULL;
    lmux_pane *p = (s && s->panes.len) ? s->panes.items[0] : NULL;
    if (p) {
        if (command && command[0]) snprintf(p->command, sizeof p->command, "%s", command);
        pane_spawn_pty(p);
    }
    return ws;
}

/* ------------------------------------------------------------------ */
/* Task registry                                                       */
/* ------------------------------------------------------------------ */

static bool valid_task_name(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n > 63 || s[0] == '.' || s[0] == '-') return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return false;
    }
    return true;
}

static lmux_workspace *task_by_name(lmux_app *app, const char *name) {
    for (size_t i = 0; i < app->workspaces.len; i++) {
        lmux_workspace *ws = app->workspaces.items[i];
        if (ws->task.on && strcmp(ws->task.name, name) == 0) return ws;
    }
    return NULL;
}

static void task_json(char **res, size_t *cap, int *written, lmux_workspace *ws) {
    char live[128];
    if (!git_head_branch(ws->task.root, live, sizeof live)) live[0] = 0;
    lmux_pane *ap = workspace_agent_headline(ws, NULL);
    lmux_pane *first = NULL;
    if (ws->surfaces.len) {
        lmux_surface *s = ws->surfaces.items[0];
        if (s->panes.len) first = s->panes.items[0];
    }
    result_appendf(res, cap, written,
        "{\"name\":\"%s\",\"title\":\"%s\",\"repo\":\"%s\",\"root\":\"%s\","
        "\"branch\":\"%s\",\"checked_out\":\"%s\",\"base\":\"%s\",\"agent\":\"%s\","
        "\"created\":%u,\"workspace_id\":%u,\"pane_id\":%u,\"root_exists\":%s,"
        "\"agent_state\":\"%s\",\"agent_reason\":\"%s\"}",
        JESC(ws->task.name), JESC(ws->title), JESC(ws->task.repo), JESC(ws->task.root),
        JESC(ws->task.branch), JESC(live), JESC(ws->task.base), JESC(ws->task.agent),
        ws->task.created, ws->id, first ? first->id : 0u,
        access(ws->task.root, F_OK) == 0 ? "true" : "false",
        lmux_agent_state_name(ap ? (lmux_agent_state)ap->agent_state : LMUX_AGENT_NONE),
        ap ? JESC(ap->agent_reason) : "");
}

#define TASK_ERR(code, msg) \
    RESULT_SETF("{\"ok\":false,\"error\":{\"code\":\"" code "\",\"message\":\"%s\"}}", msg)

/* --- task.create --- {name, repo, root, branch, base?, agent?, title?, command?}
 * Registers a worktree the CLI made as a task: a workspace rooted there
 * whose first pane runs `command` (the agent) or the user's shell. */
int cmd_task_create(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[64] = {0}, repo[1024] = {0}, root[1024] = {0}, branch[128] = {0};
        char base[128] = {0}, agent[32] = {0}, title[256] = {0}, command[1024] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        json_extract_string(args_json, "repo", repo, sizeof repo);
        json_extract_string(args_json, "root", root, sizeof root);
        json_extract_string(args_json, "branch", branch, sizeof branch);
        json_extract_string(args_json, "base", base, sizeof base);
        json_extract_string(args_json, "agent", agent, sizeof agent);
        json_extract_string(args_json, "title", title, sizeof title);
        json_extract_string(args_json, "command", command, sizeof command);
        struct stat st;
        if (!valid_task_name(name)) {
            TASK_ERR("invalid_params", "name must be 1-63 of a-z 0-9 . _ - (not starting with . or -)");
            goto done;
        }
        if (task_by_name(app, name)) {
            TASK_ERR("exists", "a task with this name exists");
            goto done;
        }
        if (root[0] != '/' || stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) {
            TASK_ERR("invalid_params", "root must be an existing absolute directory");
            goto done;
        }
        if (repo[0] && repo[0] != '/') {
            TASK_ERR("invalid_params", "repo must be an absolute path");
            goto done;
        }
        lmux_workspace *ws = lmux_workspace_create_at(app, title[0] ? title : name, root, command);
        if (!ws) {
            TASK_ERR("create_failed", "could not create the workspace");
            goto done;
        }
        ws->task.on = true;
        ws->cwd_fixed = true;   /* a task's cwd is its worktree */
        snprintf(ws->task.name, sizeof ws->task.name, "%s", name);
        snprintf(ws->task.repo, sizeof ws->task.repo, "%s", repo);
        snprintf(ws->task.root, sizeof ws->task.root, "%s", root);
        snprintf(ws->task.branch, sizeof ws->task.branch, "%s", branch);
        snprintf(ws->task.base, sizeof ws->task.base, "%s", base);
        snprintf(ws->task.agent, sizeof ws->task.agent, "%s", agent);
        ws->task.created = (unsigned)time(NULL);
        git_head_branch(root, ws->git_branch, sizeof ws->git_branch);
        lmux_event_push(app, "workspace.created", "workspace", "\"id\":%u,\"title\":\"%s\"",
                        ws->id, lmux_json_esc(ws->title));
        lmux_event_push(app, "task.created", "task", "\"name\":\"%s\",\"workspace_id\":%u",
                        lmux_json_esc(name), ws->id);
        RESULT_SETF("{\"ok\":true,\"result\":");
        task_json(&result, &result_cap, &written, ws);
        RESULT_APPENDF("}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- task.list --- {repo?}: every task, with its live branch and agent. */
int cmd_task_list(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char repo[1024] = {0};
        json_extract_string(args_json, "repo", repo, sizeof repo);
        RESULT_SETF("{\"ok\":true,\"result\":{\"tasks\":[");
        int n = 0;
        for (size_t i = 0; i < app->workspaces.len; i++) {
            lmux_workspace *ws = app->workspaces.items[i];
            if (!ws->task.on) continue;
            if (repo[0] && strcmp(repo, ws->task.repo) != 0) continue;
            if (n++) RESULT_APPENDF(",");
            task_json(&result, &result_cap, &written, ws);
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

/* --- task.get --- {name} */
int cmd_task_get(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[64] = {0};
        json_extract_string(args_json, "name", name, sizeof name);
        lmux_workspace *ws = task_by_name(app, name);
        if (!ws) {
            TASK_ERR("not_found", "no such task");
            goto done;
        }
        RESULT_SETF("{\"ok\":true,\"result\":");
        task_json(&result, &result_cap, &written, ws);
        RESULT_APPENDF("}");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}

/* --- task.remove --- {name, keep_workspace?}: forget the task and close
 * its workspace (its panes are killed). The CLI removes the worktree. */
int cmd_task_remove(lmux_cmd_ctx *c) {
    CMD_BEGIN
    {
        char name[64] = {0};
        bool keep = false;
        json_extract_string(args_json, "name", name, sizeof name);
        json_extract_bool(args_json, "keep_workspace", &keep);
        lmux_workspace *ws = task_by_name(app, name);
        if (!ws) {
            TASK_ERR("not_found", "no such task");
            goto done;
        }
        lmux_id wid = ws->id;
        if (keep) {
            memset(&ws->task, 0, sizeof ws->task);
            ws->cwd_fixed = false;
        } else {
            lmux_event_push(app, "workspace.closed", "workspace", "\"id\":%u", wid);
            lmux_workspace_close(app, ws);
        }
        lmux_event_push(app, "task.removed", "task", "\"name\":\"%s\",\"workspace_id\":%u",
                        lmux_json_esc(name), wid);
        RESULT_SETF("{\"ok\":true,\"result\":{\"name\":\"%s\",\"workspace_id\":%u,\"closed\":%s}}",
                    JESC(name), wid, keep ? "false" : "true");
        goto done;
    }
    CMD_SAVE;
    return CMD_FALLTHROUGH;
done:
    CMD_SAVE;
    return CMD_DONE;
}
