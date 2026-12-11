/*
 * log.c: daemon logging (text/JSON, rotation, request log).
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"

/* Functions local to this file. */
static int log_json_enabled(void);
static void lmux_log_rotate_if_needed(size_t incoming);
static void lmux_log_to_file(const char *line);


/* Global log level shared by all apps in process. */
static lmux_log_level g_log_level = LMUX_LOG_INFO;

/* JSON logging mode: enabled via LMUX_LOG_JSON=1 environment variable. */
static int g_log_json = -1;  /* -1 = not checked yet */

static int log_json_enabled(void) {
    if (g_log_json < 0) {
        const char *val = getenv("LMUX_LOG_JSON");
        g_log_json = (val && (strcmp(val, "1") == 0 || strcmp(val, "true") == 0)) ? 1 : 0;
    }
    return g_log_json;
}

/* Escape a string for safe inclusion in a JSON string value.
 * Writes to `out` (capacity `cap`), returns bytes written (excluding NUL). */
size_t log_json_escape(const char *in, char *out, size_t cap) {
    size_t j = 0;
    for (const char *p = in; *p && j + 1 < cap; p++) {
        char c = *p;
        if (c == '"' || c == '\\') {
            if (j + 2 >= cap) break;
            out[j++] = '\\';
            out[j++] = c;
        } else if ((unsigned char)c < 0x20) {
            if (j + 6 >= cap) break;
            j += (size_t)snprintf(out + j, cap - j, "\\u%04x", (unsigned char)c);
        } else {
            out[j++] = c;
        }
    }
    out[j] = 0;
    return j;
}

/* Classify a log line by level for the `logs` level filter (ISS-0002).
 * Handles the JSON form ("level":"info"), the legacy "[lmux INFO ]"
 * form, and the earlier "[timestamp] [level]" file form. Returns 0-3,
 * or -1 when no level can be determined (unknown lines are kept by
 * the filter rather than dropped). */
int log_line_level(const char *line) {
    if (!line) return -1;
    /* JSON: "level":"<name>" */
    const char *p = strstr(line, "\"level\"");
    if (p) {
        p = strchr(p + 7, '"');
        if (p) {
            p++;
            char name[16] = {0};
            size_t k = 0;
            while (*p && *p != '"' && k < sizeof name - 1)
                name[k++] = (char)tolower((unsigned char)*p++);
            if (strcmp(name, "debug") == 0) return 0;
            if (strcmp(name, "info") == 0) return 1;
            if (strcmp(name, "warn") == 0 || strcmp(name, "warning") == 0) return 2;
            if (strcmp(name, "error") == 0) return 3;
        }
    }
    /* Text forms: scan case-insensitively (debug/warn/error first so a
     * message that merely mentions another level still classifies). */
    char lower[256];
    size_t n = strlen(line);
    if (n > sizeof lower - 1) n = sizeof lower - 1;
    for (size_t i = 0; i < n; i++)
        lower[i] = (char)tolower((unsigned char)line[i]);
    lower[n] = 0;
    if (strstr(lower, "debug")) return 0;
    if (strstr(lower, "warn")) return 2;
    if (strstr(lower, "error")) return 3;
    if (strstr(lower, "info")) return 1;
    return -1;
}

void lmux_log_set_level(lmux_log_level level) {
    g_log_level = level;
}

void lmux_log_set_file(const char *path)
{
    if (path) {
        snprintf(g_log_file_path, sizeof g_log_file_path, "%s", path);
    } else {
        g_log_file_path[0] = '\0';
    }
}

/* Log rotation limits (ISS-0002: configured via log_max_size_mb /
 * log_max_files, applied from the config at startup). */
static long g_log_max_bytes = 10L * 1024L * 1024L;
static int g_log_max_files = 5;

void lmux_log_set_json(bool enabled) {
    g_log_json = enabled ? 1 : 0;
}

void lmux_log_set_rotation(int max_size_mb, int max_files) {
    if (max_size_mb > 0) g_log_max_bytes = (long)max_size_mb * 1024L * 1024L;
    if (max_files > 0) g_log_max_files = max_files;
}

/* Rotate the log file when the incoming write would exceed the size cap.
 * Keeps main + (max_files - 1) rotated siblings (.1 newest). Called with
 * the file closed; reopens are the caller's job (fopen "a" per write). */
static void lmux_log_rotate_if_needed(size_t incoming) {
    if (!g_log_file_path[0]) return;
    if (g_log_max_bytes <= 0 || g_log_max_files <= 1) return;
    struct stat st;
    if (stat(g_log_file_path, &st) != 0) return;
    if ((long)(st.st_size + (off_t)incoming) <= g_log_max_bytes) return;
    /* Shift siblings down: drop .{max-1}, .{i-1} -> .{i}, main -> .1. */
    char oldp[1024], newp[1024];
    snprintf(oldp, sizeof oldp, "%s.%d", g_log_file_path, g_log_max_files - 1);
    unlink(oldp);
    for (int i = g_log_max_files - 1; i >= 2; i--) {
        snprintf(oldp, sizeof oldp, "%s.%d", g_log_file_path, i - 1);
        snprintf(newp, sizeof newp, "%s.%d", g_log_file_path, i);
        rename(oldp, newp);
    }
    snprintf(newp, sizeof newp, "%s.1", g_log_file_path);
    rename(g_log_file_path, newp);
}

/* Append one already-formatted line (with trailing '\n') to the log file,
 * rotating first when the size cap would be exceeded. */
static void lmux_log_to_file(const char *line) {
    if (!g_log_file_path[0] || !line) return;
    lmux_log_rotate_if_needed(strlen(line));
    FILE *lf = fopen(g_log_file_path, "a");
    if (lf) {
        fputs(line, lf);
        fclose(lf);
    }
}

void lmux_log(lmux_log_level level, const char *fmt, ...) {
    if (level < g_log_level) return;
    static const char *names[] = {"DEBUG", "INFO ", "WARN ", "ERROR"};
    static const char *json_levels[] = {"debug", "info", "warn", "error"};

    /* Format the message once; both sinks share it. */
    char msg_buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg_buf, sizeof msg_buf, fmt, ap);
    va_end(ap);

    /* ISS-0023/N2: client-controlled strings (titles, paths,
     * notification text) reach this sink via %s.  Fold CR/LF so one
     * log call always emits one line — otherwise a hostile title
     * forges extra lines (authorized_keys-style injection into
     * anything tailing the file).  Central fold covers every call
     * site at once; the JSON sink escapes independently. */
    for (char *s = msg_buf; *s; s++) {
        if (*s == '\n' || *s == '\r') *s = ' ';
    }

    time_t now = time(NULL);
    struct tm tm_buf;
    struct tm *tm = localtime_r(&now, &tm_buf);
    char timestamp[32];
    strftime(timestamp, sizeof timestamp, "%Y-%m-%dT%H:%M:%S", tm);

    if (log_json_enabled()) {
        /* JSON structured log: {"timestamp":"...","level":"...","message":"...","service":"lmux"} */
        char escaped[8192];
        log_json_escape(msg_buf, escaped, sizeof escaped);

        char line[12288];
        snprintf(line, sizeof line,
            "{\"timestamp\":\"%s\",\"level\":\"%s\",\"message\":\"%s\",\"service\":\"lmux\"}\n",
            timestamp, json_levels[level], escaped);
        fputs(line, stderr);
        lmux_log_to_file(line);
    } else {
        /* Legacy plain-text format */
        char line[8192];
        snprintf(line, sizeof line, "[lmux %s] %s\n", names[level], msg_buf);
        fputs(line, stderr);
        lmux_log_to_file(line);
    }
}

/**
 * Log a request/response with a correlation ID for distributed tracing.
 *
 * @param request_id  Unique ID for this request (e.g., "req-12345").
 * @param cmd         The command name (e.g., "workspace.create").
 * @param ok          Whether the request succeeded.
 * @param detail      Optional detail message (can be NULL).
 */
void lmux_log_request(const char *request_id, const char *cmd, bool ok, const char *detail) {
    if (g_log_level > LMUX_LOG_INFO) return;

    /* ISS-0023/N2: detail may carry client text — fold CR/LF into a
     * scratch copy so the emitted line stays single even in the legacy
     * plain-text branch (the JSON branch escapes independently). */
    char detail_flat[1024] = {0};
    if (detail && detail[0]) {
        snprintf(detail_flat, sizeof detail_flat, "%s", detail);
        for (char *s = detail_flat; *s; s++) {
            if (*s == '\n' || *s == '\r') *s = ' ';
        }
        detail = detail_flat;
    }

    /* Build the line once; stderr and the log file share it so `logs`
     * and /api/logs can serve request history (ISS-0002). */
    char line[2048];
    if (log_json_enabled()) {
        time_t now = time(NULL);
        struct tm tm_buf;
        struct tm *tm = localtime_r(&now, &tm_buf);
        char timestamp[32];
        strftime(timestamp, sizeof timestamp, "%Y-%m-%dT%H:%M:%S", tm);

        char cmd_escaped[256], detail_escaped[512];
        log_json_escape(cmd ? cmd : "", cmd_escaped, sizeof cmd_escaped);
        log_json_escape(detail ? detail : "", detail_escaped, sizeof detail_escaped);

        int n = snprintf(line, sizeof line,
            "{\"timestamp\":\"%s\",\"level\":\"info\",\"service\":\"lmux\","
            "\"trace_id\":\"%s\",\"cmd\":\"%s\",\"ok\":%s",
            timestamp, request_id ? request_id : "null", cmd_escaped,
            ok ? "true" : "false");
        if (detail && detail[0] && n > 0 && (size_t)n < sizeof line) {
            snprintf(line + n, sizeof line - (size_t)n,
                ",\"detail\":\"%s\"", detail_escaped);
        }
        strncat(line, "}\n", sizeof line - strlen(line) - 1);
    } else {
        /* Legacy format */
        snprintf(line, sizeof line, "[lmux INFO ] %s: %s %s\n",
                request_id ? request_id : "-", cmd ? cmd : "-",
                ok ? "OK" : "FAIL");
    }
    fputs(line, stderr);
    lmux_log_to_file(line);
}


const char *lmux_app_get_log_file(const lmux_app *app) {
    if (!app || !app->config) return "";
    return app->config->log_file;
}
