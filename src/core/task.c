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

/* True once `pid` runs a program of its own. Between fork and exec a
 * pane's child is still a copy of the daemon, sitting in the daemon's
 * directory: it chdirs to the workspace just before exec. Its cwd says
 * nothing about the pane yet. (Read as the daemon's: a tick that landed in
 * that window used to move a new workspace's cwd to the daemon's, and
 * every pane opened after it started there.) */
bool pid_has_execed(pid_t pid) {
    char link[64], exe[4096], self[4096];
    snprintf(link, sizeof link, "/proc/%d/exe", (int)pid);
    ssize_t n = readlink(link, exe, sizeof exe - 1);
    if (n <= 0) return false; /* gone, or not readable: no answer */
    exe[n] = 0;
    ssize_t m = readlink("/proc/self/exe", self, sizeof self - 1);
    if (m <= 0) return true;
    self[m] = 0;
    return strcmp(exe, self) != 0;
}

/* The working directory of the process in the foreground of `p`'s pty
 * (the shell, or whatever it runs), or false. */
static bool pane_live_cwd(lmux_pane *p, char *out, size_t cap) {
    if (!p || p->pty_fd < 0 || p->pty_eof) return false;
    pid_t pg = tcgetpgrp(p->pty_fd);
    if (pg <= 0) pg = p->child_pid;
    if (pg <= 0) return false;
    if (!pid_has_execed(pg)) return false;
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
        "\"agent_state\":\"%s\",\"agent_reason\":\"%s\",\"ports\":[%s]}",
        JESC(ws->task.name), JESC(ws->title), JESC(ws->task.repo), JESC(ws->task.root),
        JESC(ws->task.branch), JESC(live), JESC(ws->task.base), JESC(ws->task.agent),
        ws->task.created, ws->id, first ? first->id : 0u,
        access(ws->task.root, F_OK) == 0 ? "true" : "false",
        lmux_agent_state_name(ap ? (lmux_agent_state)ap->agent_state : LMUX_AGENT_NONE),
        ap ? JESC(ap->agent_reason) : "", ws->ports);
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

/* ------------------------------------------------------------------ */
/* Listening ports per workspace                                       */
/*                                                                     */
/* A dev server started in a pane (npm run dev, cargo run, ...) stays  */
/* in the session of the pane's shell, which forkpty made a session    */
/* leader. Every few seconds: map LISTEN sockets (/proc/net/tcp, tcp6) */
/* to their inodes, find processes whose session is a pane's, and read */
/* their fds for those inodes. ws->ports becomes "3000,5173".          */
/* ------------------------------------------------------------------ */

#define PORT_SCAN_MS 3000
#define MAX_LISTEN   512

typedef struct { unsigned long inode; unsigned port; } listen_sock;

static size_t read_listeners(listen_sock *out, size_t cap) {
    size_t n = 0;
    static const char *const files[] = {"/proc/net/tcp", "/proc/net/tcp6", NULL};
    for (int fi = 0; files[fi]; fi++) {
        FILE *f = fopen(files[fi], "r");
        if (!f) continue;
        char line[512];
        if (!fgets(line, sizeof line, f)) { fclose(f); continue; }   /* header */
        while (n < cap && fgets(line, sizeof line, f)) {
            char local[128], st[8];
            unsigned long inode = 0;
            /* sl local rem st tx:rx tr:when retrnsmt uid timeout inode */
            if (sscanf(line, " %*s %127s %*s %7s %*s %*s %*s %*s %*s %lu",
                       local, st, &inode) != 3)
                continue;
            if (strcmp(st, "0A") != 0 || inode == 0) continue;   /* LISTEN */
            char *colon = strrchr(local, ':');
            if (!colon) continue;
            out[n].inode = inode;
            out[n].port = (unsigned)strtoul(colon + 1, NULL, 16);
            n++;
        }
        fclose(f);
    }
    return n;
}

/* Session id of a process, from /proc/<pid>/stat, or -1. */
static long proc_session(const char *pid) {
    char path[64], buf[512];
    snprintf(path, sizeof path, "/proc/%s/stat", pid);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    char *rp = strrchr(buf, ')');      /* the command name may hold spaces */
    if (!rp) return -1;
    long ppid, pgrp, sid;
    char state;
    if (sscanf(rp + 1, " %c %ld %ld %ld", &state, &ppid, &pgrp, &sid) != 4) return -1;
    return sid;
}

static void add_port(char *list, size_t cap, unsigned port) {
    char p[16];
    snprintf(p, sizeof p, "%u", port);
    /* Keep it a sorted, unique comma list. */
    unsigned vals[64];
    size_t nv = 0;
    for (char *s = list; *s && nv < 63;) {
        vals[nv++] = (unsigned)strtoul(s, &s, 10);
        if (*s == ',') s++;
    }
    for (size_t i = 0; i < nv; i++) if (vals[i] == port) return;
    vals[nv++] = port;
    for (size_t i = 1; i < nv; i++)
        for (size_t j = i; j > 0 && vals[j - 1] > vals[j]; j--) {
            unsigned t = vals[j]; vals[j] = vals[j - 1]; vals[j - 1] = t;
        }
    size_t w = 0;
    list[0] = 0;
    for (size_t i = 0; i < nv && w + 8 < cap; i++)
        w += (size_t)snprintf(list + w, cap - w, "%s%u", i ? "," : "", vals[i]);
}

/* Called from the tick under the write lock. */
void app_scan_ports(lmux_app *app) {
    static long last;
    long now = now_mono_ms();
    if (!app || now - last < PORT_SCAN_MS) return;
    last = now;

    /* Pane sessions -> workspace. */
    size_t ns = 0, cap = 64;
    struct { pid_t sid; size_t ws; } *sess = malloc(cap * sizeof *sess);
    if (!sess) return;
    for (size_t w = 0; w < app->workspaces.len; w++) {
        lmux_workspace *ws = app->workspaces.items[w];
        for (size_t s = 0; s < ws->surfaces.len; s++) {
            lmux_surface *sf = ws->surfaces.items[s];
            for (size_t p = 0; p < sf->panes.len; p++) {
                lmux_pane *pn = sf->panes.items[p];
                if (pn->child_pid <= 0 || pn->pty_eof) continue;
                if (ns == cap) {
                    void *t = realloc(sess, (cap *= 2) * sizeof *sess);
                    if (!t) { free(sess); return; }
                    sess = t;
                }
                sess[ns].sid = pn->child_pid;
                sess[ns].ws = w;
                ns++;
            }
        }
    }
    char (*found)[sizeof ((lmux_workspace *)0)->ports] =
        calloc(app->workspaces.len ? app->workspaces.len : 1, sizeof *found);
    listen_sock *ls = malloc(MAX_LISTEN * sizeof *ls);
    size_t nl = (found && ls && ns) ? read_listeners(ls, MAX_LISTEN) : 0;

    if (nl) {
        DIR *proc = opendir("/proc");
        struct dirent *de;
        while (proc && (de = readdir(proc)) != NULL) {
            if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
            long sid = proc_session(de->d_name);
            if (sid <= 0) continue;
            size_t wsi = (size_t)-1;
            for (size_t i = 0; i < ns; i++)
                if (sess[i].sid == (pid_t)sid) { wsi = sess[i].ws; break; }
            if (wsi == (size_t)-1) continue;
            char fdpath[64];
            snprintf(fdpath, sizeof fdpath, "/proc/%s/fd", de->d_name);
            DIR *fds = opendir(fdpath);
            struct dirent *fe;
            while (fds && (fe = readdir(fds)) != NULL) {
                if (fe->d_name[0] == '.') continue;
                char lpath[320], target[64];
                snprintf(lpath, sizeof lpath, "%s/%s", fdpath, fe->d_name);
                ssize_t tl = readlink(lpath, target, sizeof target - 1);
                if (tl <= 0) continue;
                target[tl] = 0;
                unsigned long inode;
                if (sscanf(target, "socket:[%lu]", &inode) != 1) continue;
                for (size_t i = 0; i < nl; i++)
                    if (ls[i].inode == inode)
                        add_port(found[wsi], sizeof found[wsi], ls[i].port);
            }
            if (fds) closedir(fds);
        }
        if (proc) closedir(proc);
    }
    for (size_t w = 0; found && w < app->workspaces.len; w++) {
        lmux_workspace *ws = app->workspaces.items[w];
        if (strcmp(ws->ports, found[w]) == 0) continue;
        snprintf(ws->ports, sizeof ws->ports, "%s", found[w]);
        lmux_event_push(app, "workspace.updated", "workspace",
                        "\"id\":%u,\"cwd\":\"%s\",\"git_branch\":\"%s\",\"ports\":[%s]",
                        ws->id, lmux_json_esc(ws->cwd), lmux_json_esc(ws->git_branch),
                        ws->ports);
    }
    free(found);
    free(ls);
    free(sess);
}
