#!/usr/bin/env node
/**
 * build-core.mjs — Compile the lmux core C library (liblmux_core.a).
 *
 * Builds:
 *   src/core/model.c    — App lifecycle, workspaces, surfaces, windows
 *   src/core/dispatch.c, cmd_*.c and the other files split out of model.c
 *                         (see src/core/model_internal.h)
 *   src/core/osc.c      — OSC 9/99/777 terminal notification parser
 *   src/core/server.c   — Unix domain socket JSON protocol server
 *   src/core/control.c  — Control-mode framing + event fan-out (ISS-0029)
 *
 * Output: build/liblmux_core.a (static library)
 *
 * Usage: node scripts/build-core.mjs [--debug] [--sanitize]
 */

import { execSync } from "node:child_process";
import { existsSync, mkdirSync, rmSync } from "node:fs";
import { join, dirname } from "node:path";
import { fileURLToPath } from "node:url";

const __dirname = dirname(fileURLToPath(import.meta.url));
const ROOT = join(__dirname, "..");
const BUILD = join(ROOT, "build");

const debug = process.argv.includes("--debug");
const sanitize = process.argv.includes("--sanitize");
const CC = process.env.CC || "gcc";
const CFLAGS = [
    "-std=c17",
    "-Wall", "-Wextra", "-Wpedantic",
    "-fPIC",
    debug ? "-g -O0" : "-O2 -DNDEBUG",
    sanitize ? "-fsanitize=address,undefined -fno-omit-frame-pointer" : "",
    `-I${join(ROOT, "include")}`,
    // WebKit2GTK flags (optional — browser module)
    ...(function() {
        try {
            const pkg = execSync("pkg-config --cflags webkit2gtk-4.1 2>/dev/null", { encoding: "utf8" }).trim();
            return pkg ? pkg.split(" ") : [];
        } catch { return []; }
    })(),
].filter(Boolean).join(" ");

const sources = [
    join(ROOT, "src", "core", "json.c"),
    join(ROOT, "src", "core", "model.c"),
    join(ROOT, "src", "core", "util.c"),
    join(ROOT, "src", "core", "log.c"),
    join(ROOT, "src", "core", "events.c"),
    join(ROOT, "src", "core", "pane.c"),
    join(ROOT, "src", "core", "hooks.c"),
    join(ROOT, "src", "core", "buffer.c"),
    join(ROOT, "src", "core", "notify.c"),
    join(ROOT, "src", "core", "snapshot.c"),
    join(ROOT, "src", "core", "extras.c"),
    join(ROOT, "src", "core", "dispatch.c"),
    join(ROOT, "src", "core", "cmd_workspace.c"),
    join(ROOT, "src", "core", "cmd_pane.c"),
    join(ROOT, "src", "core", "cmd_hooks.c"),
    join(ROOT, "src", "core", "cmd_app.c"),
    join(ROOT, "src", "core", "agent_state.c"),
    join(ROOT, "src", "core", "task.c"),
    join(ROOT, "src", "core", "http_server.c"),
    join(ROOT, "src", "core", "osc.c"),
    join(ROOT, "src", "core", "server.c"),
    join(ROOT, "src", "core", "control.c"),
    join(ROOT, "src", "core", "config.c"),
    join(ROOT, "src", "core", "format.c"),
    join(ROOT, "src", "core", "registry.c"),
    join(ROOT, "src", "browser.c"),
];

if (!existsSync(BUILD)) mkdirSync(BUILD, { recursive: true });

const objects = [];
for (const src of sources) {
    const basename = src.replace(/\.c$/, "");
    const obj = join(BUILD, `${basename.split("/").pop()}.o`);
    const cmd = `${CC} ${CFLAGS} -c "${src}" -o "${obj}"`;
    console.log(`cc: ${basename.split("/").pop()}.c`);
    execSync(cmd, { stdio: "inherit", cwd: ROOT });
    objects.push(obj);
}

/* Archive into static library. */
const ar = process.env.AR || "ar";
const lib = join(BUILD, "liblmux_core.a");
/* Start from an empty archive: `ar rcs` only adds and replaces members, so
 * objects from another checkout (a file that no longer exists here) would
 * stay in the library and break the link. */
rmSync(lib, { force: true });
execSync(`${ar} rcs "${lib}" ${objects.join(" ")}`, { stdio: "inherit", cwd: ROOT });
console.log(`\n✓ ${lib}`);
