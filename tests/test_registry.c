/**
 * test_registry.c — Unit tests for the lmux command registry (M1a).
 *
 * The registry is table-driven and additive: it describes the commands the
 * daemon can dispatch without replacing the dispatch chain itself.
 */
#define LMUX_INTERNAL
#include "lmux.h"
#include <stdio.h>
#include <string.h>

static int tests_run = 0;
static int tests_pass = 0;
static int tests_fail = 0;

#define TEST(name) do { \
    tests_run++; \
    printf("  TEST %s ... ", name); \
    fflush(stdout); \
} while (0)

#define PASS() do { \
    tests_pass++; \
    printf("PASS\n"); \
} while (0)

#define FAIL(fmt, ...) do { \
    tests_fail++; \
    printf("FAIL: " fmt "\n", ##__VA_ARGS__); \
} while (0)

#define ASSERT(cond, msg) do { \
    if (!(cond)) { FAIL("%s (line %d)", msg, __LINE__); return; } \
} while (0)

static void test_all_returns_nonempty_table(void) {
    TEST("registry_all returns a non-empty table");
    size_t count = 0;
    const lmux_cmd_entry *entries = lmux_registry_all(&count);
    ASSERT(entries != NULL, "registry_all must return a non-NULL pointer");
    ASSERT(count > 0, "registry_all must report a non-zero count");
    PASS();
}

static void test_get_known_command(void) {
    TEST("registry_get finds workspace.create");
    const lmux_cmd_entry *e = lmux_registry_get("workspace.create");
    ASSERT(e != NULL, "workspace.create must be present in the registry");
    ASSERT(strcmp(e->name, "workspace.create") == 0, "entry name must match");
    ASSERT(e->summary != NULL && e->summary[0] != '\0',
           "entry summary must be non-empty");
    PASS();
}

static void test_get_list_commands(void) {
    TEST("registry_get finds list-commands");
    const lmux_cmd_entry *e = lmux_registry_get("list-commands");
    ASSERT(e != NULL, "list-commands must be present in the registry");
    ASSERT(strcmp(e->name, "list-commands") == 0, "entry name must match");
    PASS();
}

static void test_get_unknown_command(void) {
    TEST("registry_get returns NULL for unknown command");
    ASSERT(lmux_registry_get("does-not-exist") == NULL,
           "unknown command must return NULL");
    ASSERT(lmux_registry_get(NULL) == NULL, "NULL name must return NULL");
    PASS();
}

/* Every command the registry advertises (list-commands, --help) must have a
 * handler in the dispatch table, and the table must be sorted for bsearch. */
static void test_registry_commands_are_routed(void) {
    TEST("every registry command has a dispatch handler");
    size_t count = 0;
    const lmux_cmd_entry *entries = lmux_registry_all(&count);
    /* Handled outside dispatch_command: the server answers pane.attach itself
     * (it passes an fd over SCM_RIGHTS), and the CLI runs agent.wait by
     * polling agent.states. */
    static const char *outside[] = { "pane.attach", "agent.wait", NULL };
    for (size_t i = 0; i < count; i++) {
        bool skip = false;
        for (int k = 0; outside[k]; k++) skip |= strcmp(entries[i].name, outside[k]) == 0;
        if (skip) continue;
        if (!lmux_dispatch_has(entries[i].name)) {
            printf("FAIL: %s is listed but has no handler\n", entries[i].name);
            tests_fail++;
            return;
        }
    }
    PASS();
}

static void test_dispatch_table_sorted(void) {
    TEST("dispatch table is sorted and has no duplicate names");
    const char *names[512];
    size_t n = lmux_dispatch_names(names, 512);
    ASSERT(n > 100 && n <= 512, "unexpected dispatch table size");
    for (size_t i = 1; i < n; i++) {
        ASSERT(strcmp(names[i - 1], names[i]) < 0, "table out of order or duplicate");
    }
    ASSERT(!lmux_dispatch_has("does-not-exist") && !lmux_dispatch_has(NULL),
           "unknown names must not route");
    PASS();
}

/* ──────────────────────────────────────────────
 * Main
 * ────────────────────────────────────────────── */

int main(void) {
    printf("lmux Command Registry Unit Tests\n");
    printf("=================================\n\n");

    test_all_returns_nonempty_table();
    test_get_known_command();
    test_get_list_commands();
    test_get_unknown_command();
    test_registry_commands_are_routed();
    test_dispatch_table_sorted();

    printf("\n=================================\n");
    printf("Tests: %d passed, %d failed, %d total\n\n",
           tests_pass, tests_fail, tests_run);

    return tests_fail > 0 ? 1 : 0;
}
