/*
 * buffer.c: named paste buffers and the clipboard.
 *
 * Split out of model.c; shared types and prototypes are in model_internal.h.
 */
#include "model_internal.h"

/* Functions local to this file. */
static int buffer_find_index(lmux_app *app, const char *name);
static void buffer_next_auto_name(lmux_app *app, char *out, size_t cap);
static void buffer_evict_oldest(lmux_app *app);
static void buffer_emit_created(lmux_app *app, const char *name);
static void buffer_emit_changed(lmux_app *app, const char *name);


/* ----- Clipboard (static, shared across panes) ----- */

static char lmux_clipboard_buf[65536];
static size_t lmux_clipboard_len = 0;

void lmux_clipboard_set(const char *text, size_t len) {
    if (len > sizeof(lmux_clipboard_buf) - 1)
        len = sizeof(lmux_clipboard_buf) - 1;
    memcpy(lmux_clipboard_buf, text, len);
    lmux_clipboard_buf[len] = '\0';
    lmux_clipboard_len = len;
}

size_t lmux_clipboard_get(char *out, size_t cap) {
    size_t n = lmux_clipboard_len < cap ? lmux_clipboard_len : cap;
    if (n > 0) memcpy(out, lmux_clipboard_buf, n);
    return n;
}
/* ----- Paste Buffers (named buffers per-app) ----- */
 
/* Find buffer by name, returns index or -1 */
static int buffer_find_index(lmux_app *app, const char *name) {
    if (!app || !name) return -1;
    for (size_t i = 0; i < app->buffers.len; i++) {
        lmux_buffer *b = app->buffers.items[i];
        if (strcmp(b->name, name) == 0) return (int)i;
    }
    return -1;
}
 
/* Get buffer by name, returns pointer or NULL */
lmux_buffer *buffer_find(lmux_app *app, const char *name) {
    int idx = buffer_find_index(app, name);
    return idx >= 0 ? app->buffers.items[idx] : NULL;
}
 
/* Generate next auto-name (buffer0001, buffer0002, ...) */
static void buffer_next_auto_name(lmux_app *app, char *out, size_t cap) {
    if (!app) return;
    for (;;) {
        snprintf(out, cap, "buffer%04u", app->next_buffer_num++);
        if (buffer_find(app, out) == NULL) break;
        /* Wrap around if we somehow exhausted all 9999 names */
        if (app->next_buffer_num > 9999) app->next_buffer_num = 1;
    }
}
 
/* Evict oldest buffer (FIFO) when limit exceeded */
static void buffer_evict_oldest(lmux_app *app) {
    if (!app || app->buffers.len == 0) return;
    if (app->buffer_limit == 0) return; /* unlimited */
    if (app->buffers.len < app->buffer_limit) return;
    
    /* Find oldest by created_at */
    size_t oldest_idx = 0;
    time_t oldest_time = ((lmux_buffer *)app->buffers.items[0])->created_at;
    for (size_t i = 1; i < app->buffers.len; i++) {
        lmux_buffer *b = app->buffers.items[i];
        if (b->created_at < oldest_time) {
            oldest_time = b->created_at;
            oldest_idx = i;
        }
    }
    
    /* Emit buffer-deleted notification before freeing */
    lmux_buffer *oldest = app->buffers.items[oldest_idx];
    char line[256];
    snprintf(line, sizeof line, "%%buffer-deleted %s", oldest->name);
    control_emit("buffer", line);
    
    /* Push event to queue */
    char event_json[512];
    snprintf(event_json, sizeof event_json,
             "\"event\":\"buffer-deleted\",\"name\":\"%s\"", lmux_json_esc(oldest->name));
    lmux_event_push(app, "buffer-deleted", "buffer", "%s", event_json);
    
    /* Free and remove */
    free(oldest->data);
    free(oldest);
    vec_remove(&app->buffers, oldest_idx);
}
 
/* Emit buffer-created notification */
static void buffer_emit_created(lmux_app *app, const char *name) {
    char line[256];
    snprintf(line, sizeof line, "%%buffer-created %s", name);
    control_emit("buffer", line);
    
    char event_json[512];
    snprintf(event_json, sizeof event_json,
             "\"event\":\"buffer-created\",\"name\":\"%s\"", lmux_json_esc(name));
    lmux_event_push(app, "buffer-created", "buffer", "%s", event_json);
}
 
/* Emit buffer-changed notification */
static void buffer_emit_changed(lmux_app *app, const char *name) {
    char line[256];
    snprintf(line, sizeof line, "%%buffer-changed %s", name);
    control_emit("buffer", line);
    
    char event_json[512];
    snprintf(event_json, sizeof event_json,
             "\"event\":\"buffer-changed\",\"name\":\"%s\"", lmux_json_esc(name));
    lmux_event_push(app, "buffer-changed", "buffer", "%s", event_json);
}
 
/* Public API: Set buffer contents */
int lmux_buffer_set(lmux_app *app, const char *name, const char *data, size_t size) {
    if (!app || !data) return -1;
    
    char buffer_name[64];
    bool is_new = false;
    lmux_buffer *buf = NULL;
    
    if (name && name[0]) {
        /* Explicit name */
        buf = buffer_find(app, name);
        if (!buf) {
            is_new = true;
        }
    } else {
        /* Auto-generate name */
        buffer_next_auto_name(app, buffer_name, sizeof buffer_name);
        name = buffer_name;
        is_new = true;
    }
    
    if (is_new) {
        /* Check limit and evict if needed */
        buffer_evict_oldest(app);
        
        buf = calloc(1, sizeof *buf);
        if (!buf) return -1;
        snprintf(buf->name, sizeof buf->name, "%s", name);
        buf->created_at = time(NULL);
        vec_push(&app->buffers, buf);
    }
    
    /* Free old data if any */
    if (buf->data) free(buf->data);
    
    /* Allocate and copy new data */
    buf->data = malloc(size + 1);
    if (!buf->data) return -1;
    memcpy(buf->data, data, size);
    buf->data[size] = '\0';
    buf->size = size;
    
    /* Emit notification */
    if (is_new) {
        buffer_emit_created(app, name);
    } else {
        buffer_emit_changed(app, name);
    }
    
    return 0;
}
 
/* Public API: Get buffer contents */
size_t lmux_buffer_get(lmux_app *app, const char *name, char *out, size_t cap) {
    if (!app || !name) return 0;
    
    lmux_buffer *buf = buffer_find(app, name);
    if (!buf || !buf->data) return 0;
    
    if (!out) return buf->size;
    
    size_t n = buf->size < cap ? buf->size : cap;
    memcpy(out, buf->data, n);
    if (n < cap) out[n] = '\0';
    return n;
}
 
/* Public API: Delete buffer by name */
bool lmux_buffer_delete(lmux_app *app, const char *name) {
    if (!app || !name) return false;
    
    int idx = buffer_find_index(app, name);
    if (idx < 0) return false;
    
    lmux_buffer *buf = app->buffers.items[idx];
    
    /* Emit buffer-deleted notification */
    char line[256];
    snprintf(line, sizeof line, "%%buffer-deleted %s", buf->name);
    control_emit("buffer", line);
    
    char event_json[512];
    snprintf(event_json, sizeof event_json,
             "\"event\":\"buffer-deleted\",\"name\":\"%s\"", lmux_json_esc(buf->name));
    lmux_event_push(app, "buffer-deleted", "buffer", "%s", event_json);
    
    /* Free and remove */
    free(buf->data);
    free(buf);
    vec_remove(&app->buffers, idx);
    return true;
}
 
/* Public API: List all buffer names */
size_t lmux_buffer_list(lmux_app *app, char **out_names, size_t max_names) {
    if (!app || !out_names || max_names == 0) return 0;
    
    size_t count = 0;
    for (size_t i = 0; i < app->buffers.len && count < max_names; i++) {
        lmux_buffer *buf = app->buffers.items[i];
        out_names[count] = strdup(buf->name);
        if (out_names[count]) count++;
    }
    return count;
}
 
/* Public API: Get buffer count */
size_t lmux_buffer_count(lmux_app *app) {
    if (!app) return 0;
    return app->buffers.len;
}
 
/* Public API: Set buffer limit */
void lmux_buffer_set_limit(lmux_app *app, size_t limit) {
    if (!app) return;
    app->buffer_limit = limit;
    /* Evict excess buffers */
    while (app->buffers.len > limit && limit > 0) {
        buffer_evict_oldest(app);
    }
}
 
/* Public API: Get buffer limit */
size_t lmux_buffer_get_limit(lmux_app *app) {
    if (!app) return 0;
    return app->buffer_limit;
}
 
/* Public API: Save buffer to file */
bool lmux_buffer_save(lmux_app *app, const char *name, const char *path) {
    if (!app || !name || !path) return false;
    
    lmux_buffer *buf = buffer_find(app, name);
    if (!buf || !buf->data) return false;
    
    FILE *f = fopen(path, "w");
    if (!f) return false;
    
    size_t written = fwrite(buf->data, 1, buf->size, f);
    fclose(f);
    
    return written == buf->size;
}
 
/* Public API: Load buffer from file */
bool lmux_buffer_load(lmux_app *app, const char *name, const char *path) {
    if (!app || !name || !path) return false;
    
    FILE *f = fopen(path, "r");
    if (!f) return false;
    
    /* Get file size */
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsize < 0) { fclose(f); return false; }
    
    /* Read file */
    char *data = malloc(fsize + 1);
    if (!data) { fclose(f); return false; }
    size_t read = fread(data, 1, fsize, f);
    fclose(f);
    data[read] = '\0';
    
    /* Set buffer (will create or overwrite) */
    int rc = lmux_buffer_set(app, name, data, read);
    free(data);
    
    return rc == 0;
}
 
/* Public API: Capture pane content into a buffer.
 * start_line/end_line specify range (negative values count from end, like tmux -S/-E).
 * -S 0 means from first line, -S -10 means last 10 lines.
 * -E -1 means to end, -E 5 means up to line 5.
 * Returns 0 on success, -1 on error. */
int lmux_buffer_capture_pane(lmux_app *app, lmux_pane *pane, const char *buffer_name,
                             long start_line, long end_line) {
    if (!app || !pane || !buffer_name) return -1;
    
    /* Ensure pane has a pty and scrollback is up to date */
    if (pane->pty_fd < 0) {
        if (pane_spawn_pty(pane) != 0) {
            return -1;
        }
    }
    
    /* Drain any pending pty output into scrollback */
    char chunk[4096];
    int flags = fcntl(pane->pty_fd, F_GETFL, 0);
    fcntl(pane->pty_fd, F_SETFL, flags | O_NONBLOCK);
    size_t drained = 0;
    ssize_t r;
    while ((r = read(pane->pty_fd, chunk, sizeof chunk)) > 0) {
        pane_scrollback_append(pane, chunk, (size_t)r);
        pane_osc133_feed(pane, chunk, (size_t)r);
        drained += (size_t)r;
        if (drained >= LMUX_PTY_DRAIN_MAX) break;
    }
    fcntl(pane->pty_fd, F_SETFL, flags);
    
    /* Get scrollback content */
    if (!pane->sb || pane->sb_len == 0) {
        /* Empty scrollback - create empty buffer */
        return lmux_buffer_set(app, buffer_name, "", 0);
    }
    
    /* Parse scrollback into lines */
    char *sb = pane->sb;
    size_t sb_len = pane->sb_len;
    
    /* Count lines and record line start offsets */
    size_t line_count = 0;
    size_t *line_starts = NULL;
    size_t line_starts_cap = 0;
    
    for (size_t i = 0; i < sb_len; i++) {
        if (i == 0 || sb[i - 1] == '\n') {
            if (line_count >= line_starts_cap) {
                line_starts_cap = line_starts_cap ? line_starts_cap * 2 : 128;
                size_t *new_starts = realloc(line_starts, line_starts_cap * sizeof(size_t));
                if (!new_starts) { free(line_starts); return -1; }
                line_starts = new_starts;
            }
            line_starts[line_count++] = i;
        }
    }
    
    /* Handle negative indices (count from end) */
    long start_idx = start_line;
    long end_idx = end_line;
    
    if (start_idx < 0) start_idx = (long)line_count + start_idx;
    if (end_idx < 0) end_idx = (long)line_count + end_idx + 1;  /* +1 because end is inclusive in tmux */
    
    /* Clamp to valid range */
    if (start_idx < 0) start_idx = 0;
    if (end_idx < 0) end_idx = 0;
    if (start_idx >= (long)line_count) start_idx = line_count - 1;
    if (end_idx >= (long)line_count) end_idx = line_count - 1;
    if (start_idx > end_idx) { free(line_starts); return -1; }
    
    /* Build output from selected lines */
    size_t total_size = 0;
    for (long i = start_idx; i <= end_idx; i++) {
        size_t line_start = line_starts[i];
        size_t line_end = (i + 1 < (long)line_count) ? line_starts[i + 1] : sb_len;
        total_size += line_end - line_start;
    }
    
    char *output = malloc(total_size + 1);
    if (!output) { free(line_starts); return -1; }
    
    size_t pos = 0;
    for (long i = start_idx; i <= end_idx; i++) {
        size_t line_start = line_starts[i];
        size_t line_end = (i + 1 < (long)line_count) ? line_starts[i + 1] : sb_len;
        size_t line_len = line_end - line_start;
        memcpy(output + pos, sb + line_start, line_len);
        pos += line_len;
    }
    output[pos] = '\0';
    
    free(line_starts);
    
    /* Store in buffer */
    int rc = lmux_buffer_set(app, buffer_name, output, pos);
    free(output);
    
    return rc;
}
 

/* Public API: Check if a buffer exists */
bool lmux_buffer_exists(lmux_app *app, const char *name) {
    if (!app || !name) return false;
    return buffer_find(app, name) != NULL;
}

/* Public API: Get buffer size (returns SIZE_MAX if not found) */
size_t lmux_buffer_get_size(lmux_app *app, const char *name) {
    if (!app || !name) return SIZE_MAX;
    lmux_buffer *buf = buffer_find(app, name);
    if (!buf || !buf->data) return SIZE_MAX;
    return buf->size;
}
