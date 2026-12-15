// lmux phone page (Phase 5.3b): pairing, then the prompts waiting while
// you are away, each with Allow and Deny. Data from the daemon is only
// ever set as textContent, never parsed as HTML.
'use strict';

(function pairPage() {
    const input = document.getElementById('pair-code');
    if (!input) return;
    // The QR code carries the pairing code in the URL fragment, which the
    // browser never sends to the server. Move it into the form and drop it
    // from the address bar and history.
    if (location.hash.length > 1) {
        input.value = decodeURIComponent(location.hash.slice(1));
        history.replaceState(null, '', location.pathname);
    }
})();

(function approvalsPage() {
    const list = document.getElementById('list');
    const away = document.getElementById('away');
    if (!list) return;
    let busy = false;

    function el(tag, cls, text) {
        const e = document.createElement(tag);
        if (cls) e.className = cls;
        if (text !== undefined) e.textContent = text;
        return e;
    }

    function ago(ms) {
        const s = Math.max(0, Math.round((Date.now() - ms) / 1000));
        if (s < 60) return s + ' s ago';
        if (s < 3600) return Math.round(s / 60) + ' min ago';
        return Math.round(s / 3600) + ' h ago';
    }

    async function answer(a, verdict, card) {
        if (busy) return;
        busy = true;
        card.classList.add('sending');
        try {
            const r = await fetch('/phone/api/answer', {
                method: 'POST',
                headers: { 'Content-Type': 'application/json' },
                body: JSON.stringify({ id: a.id, prompt_hash: a.prompt_hash, answer: verdict }),
            });
            if (r.status === 401) { location.href = '/phone/pair'; return; }
            const res = await r.json();
            if (!res.ok) {
                // stale / not_found / conflict: the prompt moved on; show what is there now.
                card.replaceChildren(el('p', 'note', 'That prompt changed or was already answered.'));
            }
        } catch (e) {
            card.classList.remove('sending');
        } finally {
            busy = false;
            setTimeout(refresh, 300);
        }
    }

    function render(r) {
        away.textContent = r.away ? 'Away: on' : 'Away: off';
        away.className = 'status ' + (r.away ? 'on' : 'off');
        list.replaceChildren();
        if (!r.approvals.length) {
            list.append(el('p', 'note', r.away
                ? 'Nothing is waiting.'
                : 'Away is off: agents ask on the computer. Turn it on there with "lmux away on".'));
            return;
        }
        for (const a of r.approvals) {
            const card = el('section', 'approval');
            const head = el('div', 'approval-head');
            head.append(el('strong', '', a.tool || 'Permission'),
                        el('span', 'meta', `${a.agent} · pane ${a.pane_id} · ${ago(a.since_ms)}`));
            card.append(head);
            if (a.summary) card.append(el('pre', 'summary', a.summary));
            const row = el('div', 'buttons');
            const allow = el('button', 'allow', 'Allow');
            const deny = el('button', 'deny', 'Deny');
            allow.addEventListener('click', () => answer(a, 'allow', card));
            deny.addEventListener('click', () => answer(a, 'deny', card));
            row.append(deny, allow);
            card.append(row);
            list.append(card);
        }
    }

    async function refresh() {
        if (busy) return;
        try {
            const r = await fetch('/phone/api/approvals', { cache: 'no-store' });
            if (r.status === 401) { location.href = '/phone/pair'; return; }
            const res = await r.json();
            if (res.ok) render(res.result);
        } catch (e) {
            away.textContent = 'Offline';
            away.className = 'status off';
        }
    }

    refresh();
    setInterval(() => { if (!document.hidden) refresh(); }, 2000);
    document.addEventListener('visibilitychange', () => { if (!document.hidden) refresh(); });
})();
