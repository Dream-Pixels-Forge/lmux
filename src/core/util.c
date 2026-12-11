/*
 * util.c: small shared helpers: vectors, safe paths, the data directory, clocks.
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"


/* ----- Path safety validation ----- */

/**
 * Check if a path is safe (no traversal attacks).
 * Rejects paths containing ".." components, absolute paths when a base
 * directory is specified, and null bytes.
 *
 * @param path       The path to validate.
 * @param base_dir   Optional base directory (if NULL, only checks for ".." and null bytes).
 * @return true if the path is safe, false if it contains traversal sequences.
 */
bool is_safe_path(const char *path, const char *base_dir) {
    if (!path || !path[0]) return false;

    /* Reject ".." components */
    const char *p = path;
    while (*p) {
        if (p[0] == '.' && p[1] == '.') {
            /* Check for ".." as a complete component */
            if ((p == path || *(p - 1) == '/') &&
                (p[2] == '/' || p[2] == '\0')) {
                return false;
            }
        }
        /* Advance to next component */
        while (*p && *p != '/') p++;
        if (*p == '/') p++;
    }

    /* If base_dir specified, reject absolute paths and verify containment */
    if (base_dir && base_dir[0]) {
        if (path[0] == '/') return false;

        /* Build resolved path: base_dir + "/" + path */
        char resolved[2048];
        snprintf(resolved, sizeof resolved, "%s/%s", base_dir, path);

        /* Normalize: resolve . and .. without following symlinks (best-effort) */
        char norm[2048];
        size_t ni = 0;
        const char *rp = resolved;
        while (*rp && ni < sizeof norm - 1) {
            if (rp[0] == '/' && rp[1] == '/') { rp++; continue; }
            if (rp[0] == '.' && (rp[1] == '/' || rp[1] == '\0')) { rp += (rp[1] == '/') ? 2 : 1; continue; }
            norm[ni++] = *rp++;
        }
        norm[ni] = 0;

        /* Check that normalized path starts with base_dir */
        size_t blen = strlen(base_dir);
        if (blen > 0 && strncmp(norm, base_dir, blen) != 0) return false;
        if (blen > 0 && norm[blen] != '/' && norm[blen] != '\0') return false;
    }

    return true;
}

bool vec_push(vec_t *v, void *item) {
    if (v->len == v->cap) {
        v->cap = v->cap ? v->cap * 2 : VEC_GROW;
        void *new_items = realloc(v->items, v->cap * sizeof(void *));
        if (!new_items) return false;
        v->items = new_items;
    }
    v->items[v->len++] = item;
    return true;
}

void vec_remove(vec_t *v, size_t idx) {
    if (idx >= v->len) return;
    memmove(&v->items[idx], &v->items[idx + 1],
            (v->len - idx - 1) * sizeof(void *));
    v->len--;
}


/* True when absolute path `abs` resolves inside directory `root`
 * (ISS-0003: snapshot.load confinement). Uses realpath() when the file
 * exists so a symlink pointing outside cannot smuggle a path in, and
 * falls back to a lexical component walk otherwise. Comparison is
 * component-wise, so a sibling directory that merely shares a name
 * prefix ("lmux-evil" vs "lmux") is not accepted. */
bool path_inside_root(const char *abs, const char *root) {
    if (!abs || abs[0] != '/' || !root || !root[0]) return false;
    char canon[2048];
    const char *check = abs;
    /* NB: the realpath() buffer must be PATH_MAX; anything smaller
     * aborts under _FORTIFY_SOURCE even for short paths. Automatic
     * storage (not static): dispatch runs on server threads. */
    char via_link[PATH_MAX];
    if (realpath(abs, via_link)) {
        check = via_link;
    }
    /* Lexically normalize `check` into `canon`, resolving "." and "..". */
    const char *parts[512];
    size_t np = 0;
    char work[2048];
    snprintf(work, sizeof work, "%s", check);
    for (char *tok = strtok(work, "/"); tok; tok = strtok(NULL, "/")) {
        if (strcmp(tok, ".") == 0 || tok[0] == '\0') continue;
        if (strcmp(tok, "..") == 0) {
            if (np == 0) return false; /* escapes the filesystem root */
            np--;
            continue;
        }
        if (np >= sizeof parts / sizeof parts[0]) return false;
        parts[np++] = tok;
    }
    size_t ci = 0;
    for (size_t i = 0; i < np; i++) {
        if (ci >= sizeof canon) return false;
        ci += (size_t)snprintf(canon + ci, sizeof canon - ci, "/%s", parts[i]);
        if (ci >= sizeof canon) return false;
    }
    if (ci == 0) { canon[0] = '/'; canon[1] = 0; ci = 1; }
    /* Normalize `root` the same way for a component-wise comparison. */
    const char *rparts[512];
    size_t nr = 0;
    char rwork[1024];
    snprintf(rwork, sizeof rwork, "%s", root);
    for (char *tok = strtok(rwork, "/"); tok; tok = strtok(NULL, "/")) {
        if (strcmp(tok, ".") == 0 || tok[0] == '\0') continue;
        if (strcmp(tok, "..") == 0) {
            if (nr == 0) return false;
            nr--;
            continue;
        }
        if (nr >= sizeof rparts / sizeof rparts[0]) return false;
        rparts[nr++] = tok;
    }
    if (np <= nr) return false; /* must be strictly inside, not root itself */
    char rcanon[1024];
    size_t ri = 0;
    for (size_t i = 0; i < nr; i++) {
        if (ri >= sizeof rcanon) return false;
        ri += (size_t)snprintf(rcanon + ri, sizeof rcanon - ri, "/%s", rparts[i]);
        if (ri >= sizeof rcanon) return false;
    }
    if (strncmp(canon, rcanon, ri) != 0) return false;
    return canon[ri] == '/';
}

/* Root directory snapshot.save is confined to (#12 step 4). Mirrors the
 * browser_screenshot_root() policy so there is exactly one shape for "a path a
 * socket client may not choose". */
void lmux_data_root(char *buf, size_t cap) {
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && xdg[0]) { snprintf(buf, cap, "%s/lmux", xdg); return; }
    const char *home = getenv("HOME");
    if (home && home[0]) { snprintf(buf, cap, "%s/.local/share/lmux", home); return; }
    snprintf(buf, cap, "/tmp/lmux");
}

/* ----- Data paths ----- */
void lmux_data_path(char *buf, size_t cap, const char *file) {
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg) snprintf(buf, cap, "%s/lmux/%s", xdg, file);
    else {
        const char *home = getenv("HOME");
        if (home) snprintf(buf, cap, "%s/.local/share/lmux/%s", home, file);
        else snprintf(buf, cap, "/tmp/lmux/%s", file);
    }
}

/* ---- OSC 133 shell-integration telemetry (ISS-0037) ---- */

long now_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

long now_wall_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* ------------------------------------------------------------------ */
/* Workspace refresh                                                   */
/* ------------------------------------------------------------------ */

/* Read a line from a FILE stream into a fixed buffer. Returns buf on success, NULL on EOF/error. */
char *read_line(FILE *f, char *buf, size_t cap) {
    if (!fgets(buf, (int)cap, f)) return NULL;
    size_t n = strlen(buf);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
    return buf;
}
/* ------------------------------------------------------------------ */
/* Snapshot persistence                                                */
/* ------------------------------------------------------------------ */

/* Create every missing directory in `path`. mkdir() is not recursive, and
 * lmux_snapshot_save() previously created nothing at all, so moving the
 * default save location under the data root would have made it fail silently
 * on any machine without ~/.local/share/lmux. */
void lmux_mkpath(const char *path) {
    char buf[2048];
    snprintf(buf, sizeof buf, "%s", path);
    char *leaf = strrchr(buf, '/');
    if (!leaf) return;
    *leaf = '\0';
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        mkdir(buf, 0755);   /* EEXIST is success for our purposes */
        *p = '/';
    }
    mkdir(buf, 0755);
}
