"""Sidebar markers for a workspace's agent state (no GTK, so it is testable).

The daemon's workspace.list gives each workspace an "agent" headline: the
agent pane that most needs the user (blocked first). attention_marker()
turns that and the workspace's notification flags into what its sidebar
row shows.
"""

# Sidebar marker per agent state: (glyph, CSS class). Blocked and failed
# need the user, so they outrank unread notifications; the rest only show
# when there is nothing unread.
AGENT_MARKERS = {
    "blocked": ("\u25cf", "waiting-indicator"),     # red dot
    "failed": ("\u2715", "agent-failed"),            # cross
    "working": ("\u25d0", "agent-working"),          # half circle
    "starting": ("\u25d0", "agent-working"),
    "idle": ("\u25cb", "agent-idle"),                # ring
    "done": ("\u2713", "agent-done"),                # check
}
URGENT_AGENT_STATES = ("blocked", "failed")
MARKER_CLASSES = ("unread-indicator", "waiting-indicator", "agent-failed",
                  "agent-working", "agent-idle", "agent-done")


def attention_marker(unread=False, waiting=False, last_notify="", agent=None):
    """What a workspace row shows: (glyph, css_class, preview, tooltip).

    The agent's state decides while it needs the user: a blocked agent keeps
    its red dot until the agent moves on, even after you open the workspace
    and its notifications are marked read. Without an urgent agent, unread
    notifications show as before, then the agent's calmer states.
    """
    agent = agent or {}
    state = agent.get("state") or ""
    name = agent.get("agent") or "agent"
    reason = agent.get("reason") or ""
    if state in URGENT_AGENT_STATES:
        glyph, css = AGENT_MARKERS[state]
        what = "needs you" if state == "blocked" else "failed"
        preview = f"{name}: {reason}" if reason else f"{name} {what}"
        return glyph, css, preview, f"{name} {what}"
    if waiting or unread:
        css = "waiting-indicator" if waiting else "unread-indicator"
        return "\u25cf", css, last_notify, "waiting for input" if waiting else "unread"
    if state in AGENT_MARKERS:
        glyph, css = AGENT_MARKERS[state]
        return glyph, css, "", f"{name} {state}"
    return "", None, "", ""
