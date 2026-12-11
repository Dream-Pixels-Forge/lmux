// A stand-in for OpenCode or pi that loads lmux's plugin and fires events.
//
//   node fake_plugin_agent.mjs opencode|pi <plugin.js> [--pause SECONDS]
//
// It imports the file `lmux agent-hooks install` wrote and drives a session
// through it with the event shapes the real agent uses, so the plugin's own
// code reports each state to the daemon. Exits 0 at the end (lmux then marks
// an OpenCode session done; pi reports done itself on session_shutdown).
import { execFile } from "node:child_process";
import { copyFileSync, mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { pathToFileURL } from "node:url";

const [agent, pluginPath] = process.argv.slice(2);
const i = process.argv.indexOf("--pause");
const pause = (i > 0 ? Number(process.argv[i + 1]) : 0.3) * 1000;
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// Node 20 treats a bare .js as CommonJS; the real hosts load it as ESM.
const copy = join(mkdtempSync(join(tmpdir(), "lmux-plugin-")), "plugin.mjs");
copyFileSync(pluginPath, copy);
const mod = await import(pathToFileURL(copy).href);

const S = "ses_fake1";
if (agent === "opencode") {
  const hooks = await mod.LmuxAgentState({});
  const events = [
    { type: "session.status", properties: { sessionID: S, status: { type: "idle" } } },
    { type: "session.status", properties: { sessionID: S, status: { type: "busy" } } },
    { type: "permission.asked",
      properties: { id: "per_1", sessionID: S, permission: "bash", patterns: ["rm -rf build"] } },
    { type: "permission.replied", properties: { sessionID: S, requestID: "per_1", reply: "once" } },
    { type: "session.idle", properties: { sessionID: S } },
  ];
  for (const event of events) {
    await hooks.event({ event });
    await sleep(pause);
  }
} else if (agent === "pi") {
  const handlers = {};
  const pi = {
    on: (name, fn) => { (handlers[name] ||= []).push(fn); },
    // pi.exec(command, args, options): no shell; resolves with the result.
    exec: (cmd, args, opts) => new Promise((resolve) =>
      execFile(cmd, args, { timeout: opts && opts.timeout }, (err, stdout, stderr) =>
        resolve({ stdout, stderr, code: err ? (err.code ?? 1) : 0, killed: false }))),
  };
  mod.default(pi);
  const fire = async (name, e = {}) => {
    for (const fn of handlers[name] || []) await fn(e, {});
  };
  for (const [name, e] of [
    ["session_start", {}],
    ["agent_start", {}],
    ["ui_prompt_start", { kind: "confirm", title: "Run rm -rf build?" }],
    ["ui_prompt_end", { kind: "confirm" }],
    ["agent_settled", {}],
    ["session_shutdown", {}],
  ]) {
    await fire(name, e);
    await sleep(pause);
  }
} else {
  console.error(`unknown agent ${agent}`);
  process.exit(2);
}
