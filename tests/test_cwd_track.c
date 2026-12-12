/**
 * test_cwd_track.c — the workspace cwd tracker must not read a pane's
 * directory before the pane's child has exec'd.
 *
 * Between fork and exec the child is still a copy of the daemon, in the
 * daemon's directory (it chdirs just before exec). A tick that read its
 * cwd then moved the workspace's cwd to the daemon's, so every later pane
 * started there (seen once in CI: test_create_with_cwd_starts_panes_there).
 */
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

bool pid_has_execed(pid_t pid); /* src/core/task.c */

static int failures = 0;
#define CHECK(cond, what) do { \
    printf("  TEST %s ... %s\n", what, (cond) ? "PASS" : "FAIL"); \
    if (!(cond)) failures++; \
} while (0)

static void nap_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

int main(void) {
    printf("=== cwd tracking: fork vs exec ===\n");

    CHECK(!pid_has_execed(getpid()), "this process is its own program, not a new one");

    /* A child that never execs: what a pane is between fork and exec. */
    pid_t forked = fork();
    if (forked == 0) {
        for (;;) pause();
    }
    nap_ms(50);
    CHECK(!pid_has_execed(forked), "a forked child that has not exec'd is not read");

    /* A child that execs: what a pane's shell is a moment later. */
    pid_t execed = fork();
    if (execed == 0) {
        execlp("sleep", "sleep", "5", (char *)NULL);
        _exit(127);
    }
    bool seen = false;
    for (int i = 0; i < 100 && !seen; i++) {
        seen = pid_has_execed(execed);
        if (!seen) nap_ms(20);
    }
    CHECK(seen, "a child that exec'd is read");

    CHECK(!pid_has_execed(999999999), "a pid that does not exist is not read");

    kill(forked, SIGKILL);
    kill(execed, SIGKILL);
    waitpid(forked, NULL, 0);
    waitpid(execed, NULL, 0);

    printf("\n%s\n", failures ? "FAILED" : "All tests passed");
    return failures ? 1 : 0;
}
