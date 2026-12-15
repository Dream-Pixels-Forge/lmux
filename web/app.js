// lmux web client (web/server.py serves it; THREAT-MODEL.md T6/T7).
// No inline script: the page's Content-Security-Policy allows scripts from
// this origin only.
'use strict';

// ── API helpers ──────────────────────────────────────

// ISS-0021: escape daemon-controlled strings before innerHTML.
// Daemon strings derive from terminal output (OSC titles, branch
// names), so they must never hit the DOM raw (stored-XSS).
function esc(s) {
    return String(s).replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;').replace(/"/g, '&quot;').replace(/'/g, '&#39;');
}

async function api(path, options = {}) {
    // The sign-in cookie authenticates (same-origin requests send it); the
    // page itself carries no token.
    options.credentials = 'same-origin';
    try {
        const resp = await fetch(path, options);
        return await resp.json();
    } catch (e) {
        return { ok: false, error: e.message };
    }
}

// ── Workspace tree ───────────────────────────────────

async function loadTree() {
    const data = await api('/api/tree');
    const el = document.getElementById('tree-content');
    if (!data.ok) {
        el.innerHTML = `<span class="error">${esc(data.error || 'Failed to load')}</span>`;
        return;
    }
    const tree = data.result || data;
    el.innerHTML = renderTree(tree);
}

function renderTree(node, depth = 0) {
    if (!node) return '';
    const indent = '  '.repeat(depth);
    let html = '';

    if (node.workspaces) {
        for (const ws of node.workspaces) {
            html += `<div class="tree-node workspace">${indent}<span class="icon">📁</span> ${esc(ws.title || 'WS-' + ws.id)}</div>`;
            if (ws.surfaces) {
                for (const sf of ws.surfaces) {
                    html += `<div class="tree-node surface">${indent}  <span class="icon">📄</span> ${esc(sf.title || 'Surface ' + sf.id)}</div>`;
                    if (sf.panes) {
                        for (const pane of sf.panes) {
                            html += `<div class="tree-node pane">${indent}    <span class="icon">💻</span> Pane ${esc(pane.id)}</div>`;
                        }
                    }
                }
            }
        }
    }
    return html || '<span class="empty">No workspaces</span>';
}

// ── Workspaces ───────────────────────────────────────

async function loadWorkspaces() {
    const data = await api('/api/workspaces');
    const el = document.getElementById('ws-list');
    if (!data.ok) {
        el.innerHTML = `<span class="error">${esc(data.error || 'Failed to load')}</span>`;
        return;
    }
    const ws = data.result || data;
    const list = ws.workspaces || [];
    if (list.length === 0) {
        el.innerHTML = '<span class="empty">No workspaces</span>';
        return;
    }
    el.innerHTML = list.map(w =>
        `<div class="ws-item">
            <span class="ws-title">${esc(w.title || 'WS-' + w.id)}</span>
            <span class="ws-id">#${esc(w.id)}</span>
            ${w.git_branch ? `<span class="ws-branch">${esc(w.git_branch)}</span>` : ''}
        </div>`
    ).join('');
}

// ── Agents ───────────────────────────────────────────

async function loadAgents() {
    const data = await api('/api/agents');
    const el = document.getElementById('agents-list');
    if (!data.ok) {
        el.innerHTML = `<span class="error">${esc(data.error || 'Failed to load')}</span>`;
        return;
    }
    const result = data.result || data;
    const agents = result.agents || [];
    if (agents.length === 0) {
        el.innerHTML = '<span class="empty">No agents running</span>';
        return;
    }
    el.innerHTML = agents.map(a =>
        `<div class="agent-item">
            <span class="agent-name">${esc(a.name || a.id)}</span>
            <span class="agent-status">${esc(a.status || 'unknown')}</span>
        </div>`
    ).join('');
}

// ── Notifications ────────────────────────────────────

async function loadNotifications() {
    const data = await api('/api/notifications');
    const el = document.getElementById('notif-list');
    if (!data.ok) {
        el.innerHTML = `<span class="error">${esc(data.error || 'Failed to load')}</span>`;
        return;
    }
    const result = data.result || data;
    const notifs = result.notifications || [];
    if (notifs.length === 0) {
        el.innerHTML = '<span class="empty">No notifications</span>';
        return;
    }
    el.innerHTML = notifs.slice(0, 20).map(n =>
        `<div class="notif-item ${n.read ? 'read' : 'unread'}">
            <span class="notif-text">${esc(n.text || n.message || '')}</span>
            <span class="notif-ws">WS-${esc(n.workspace_id || '?')}</span>
        </div>`
    ).join('');
}

// ── Command execution ────────────────────────────────

async function executeCommand() {
    const input = document.getElementById('cmd-input');
    const output = document.getElementById('cmd-output');
    const cmd = input.value.trim();
    if (!cmd) return;

    output.textContent = 'Executing...';
    const data = await api('/api/command', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ command: cmd, args: {} })
    });
    output.textContent = JSON.stringify(data, null, 2);
}

// Allow Enter key to execute
document.getElementById('cmd-input').addEventListener('keydown', (e) => {
    if (e.key === 'Enter') executeCommand();
});

// ── Event stream (SSE) ──────────────────────────────

function connectEvents() {
    const el = document.getElementById('events');
    const statusEl = document.getElementById('status');

    const source = new EventSource('/api/events');

    source.onopen = () => {
        statusEl.textContent = 'Connected';
        statusEl.className = 'status connected';
    };

    source.onmessage = (event) => {
        try {
            const data = JSON.parse(event.data);
            const line = document.createElement('div');
            line.className = 'event-line';
            line.textContent = `[${new Date().toLocaleTimeString()}] ${data.type || 'event'}: ${data.name || JSON.stringify(data).slice(0, 100)}`;
            el.appendChild(line);

            // Keep only last 100 events
            while (el.children.length > 100) {
                el.removeChild(el.firstChild);
            }

            // Auto-scroll
            el.scrollTop = el.scrollHeight;

            // Refresh data on relevant events
            if (data.name && (data.name.includes('workspace') || data.name.includes('surface'))) {
                loadTree();
                loadWorkspaces();
            }
        } catch (e) {
            // Ignore parse errors (keepalive pings)
        }
    };

    source.onerror = () => {
        statusEl.textContent = 'Disconnected';
        statusEl.className = 'status disconnected';
    };
}

// ── Init ─────────────────────────────────────────────

async function init() {
    await Promise.all([
        loadTree(),
        loadWorkspaces(),
        loadAgents(),
        loadNotifications()
    ]);
    connectEvents();

    // Refresh data every 10 seconds
    setInterval(() => {
        loadTree();
        loadWorkspaces();
        loadAgents();
        loadNotifications();
    }, 10000);
}

document.getElementById('cmd-btn').addEventListener('click', executeCommand);

// ── Terminal ─────────────────────────────────────────────
// The pane's output is written into xterm.js, which renders a terminal;
// it never reaches the page as HTML (THREAT-MODEL.md T6). No clipboard or
// links addon is loaded: OSC 52 from a pane cannot set the clipboard.

const term = new Terminal({ cursorBlink: true, scrollback: 5000,
                            fontFamily: 'ui-monospace, monospace', fontSize: 14 });
const fit = new FitAddon.FitAddon();
term.loadAddon(fit);
term.open(document.getElementById('term'));
fit.fit();

let termSession = null;
let termSource = null;

function b64encode(text) {
    let bin = '';
    for (const b of new TextEncoder().encode(text)) bin += String.fromCharCode(b);
    return btoa(bin);
}

function b64decode(s) {
    const bin = atob(s);
    const out = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
    return out;
}

function termStatus(text) {
    document.getElementById('term-status').textContent = text;
}

async function termPost(path, body) {
    if (!termSession) return;
    try {
        await fetch(path, {
            method: 'POST', credentials: 'same-origin',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify(Object.assign({ session: termSession }, body)),
        });
    } catch (e) { termStatus('Disconnected'); }
}

term.onData((d) => termPost('/api/term/input', { data: b64encode(d) }));
term.onResize(({ cols, rows }) => termPost('/api/term/resize', { cols, rows }));
window.addEventListener('resize', () => fit.fit());

async function loadPanes() {
    const data = await api('/api/panes');
    const sel = document.getElementById('term-pane');
    const keep = sel.value;
    sel.replaceChildren();
    for (const p of (data.result && data.result.panes) || []) {
        const opt = document.createElement('option');
        opt.value = String(p.id);
        opt.textContent = `${p.workspace} · pane ${p.id}`;  // text, never HTML
        sel.appendChild(opt);
    }
    if (keep) sel.value = keep;
}

function closeTerminal() {
    if (termSource) termSource.close();
    termSource = null;
    termSession = null;
}

function openTerminal() {
    const pane = document.getElementById('term-pane').value;
    if (!pane) return;
    closeTerminal();
    term.reset();
    termStatus('Connecting…');
    const src = new EventSource('/api/term/stream?pane_id=' + encodeURIComponent(pane));
    termSource = src;
    src.addEventListener('session', (e) => {
        termSession = e.data;
        termStatus('Pane ' + pane);
        fit.fit();
        termPost('/api/term/resize', { cols: term.cols, rows: term.rows });
        term.focus();
    });
    src.addEventListener('out', (e) => term.write(b64decode(e.data)));
    src.addEventListener('end', () => { termStatus('The pane closed'); closeTerminal(); });
    src.onerror = () => {
        // EventSource retries by itself; a retry is a new attach.
        if (termSource === src) { termStatus('Reconnecting…'); termSession = null; }
    };
}

document.getElementById('term-open').addEventListener('click', openTerminal);
loadPanes();

init();

// ── Pair a phone (Phase 5.3b) ──────────────────────────────
let pairTimer = null;

function drawQr(canvas, text) {
    const qr = qrcode(0, 'M');
    qr.addData(text);
    qr.make();
    const n = qr.getModuleCount();
    const quiet = 4;
    const scale = Math.floor(canvas.width / (n + 2 * quiet));
    const off = Math.floor((canvas.width - scale * n) / 2);
    const ctx = canvas.getContext('2d');
    ctx.fillStyle = '#fff';
    ctx.fillRect(0, 0, canvas.width, canvas.height);
    ctx.fillStyle = '#000';
    for (let r = 0; r < n; r++)
        for (let c = 0; c < n; c++)
            if (qr.isDark(r, c)) ctx.fillRect(off + c * scale, off + r * scale, scale, scale);
}

async function pairPhone() {
    const out = document.getElementById('pair-out');
    let res;
    try {
        res = await api('/api/pair/start', { method: 'POST', body: '{}' });
    } catch (e) {
        res = { ok: false };
    }
    if (!res || !res.ok) {
        out.hidden = false;
        document.getElementById('pair-left').textContent = 'Could not make a pairing code.';
        return;
    }
    const r = res.result;
    drawQr(document.getElementById('pair-qr'), r.qr);
    document.getElementById('pair-url').textContent = r.url;
    document.getElementById('pair-code').textContent = r.code;
    document.getElementById('pair-warn').hidden = !!r.reachable;
    out.hidden = false;
    clearInterval(pairTimer);
    const left = document.getElementById('pair-left');
    const tick = () => {
        const s = Math.round(r.expires - Date.now() / 1000);
        if (s <= 0) {
            clearInterval(pairTimer);
            out.hidden = true;
            return;
        }
        left.textContent = `Expires in ${s} s`;
    };
    tick();
    pairTimer = setInterval(tick, 1000);
}

document.getElementById('pair-btn').addEventListener('click', pairPhone);
