#!/usr/bin/env python3
"""Sidebar markers for agent state (gui/agent_markers.py; no GTK needed)."""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "gui"))
from agent_markers import attention_marker  # noqa: E402


def agent(state, name="claude", reason=""):
    return {"pane_id": 3, "agent": name, "state": state, "reason": reason}


class TestAttentionMarker(unittest.TestCase):
    def test_nothing_to_show(self):
        self.assertEqual(attention_marker(), ("", None, "", ""))

    def test_blocked_agent_stays_red_after_notifications_are_read(self):
        """The backlog bug: opening the workspace marks its notifications
        read, which used to clear the marker while the agent was blocked."""
        before = attention_marker(unread=True, waiting=True, last_notify="needs permission",
                                  agent=agent("blocked", reason="Bash: rm -rf build"))
        after = attention_marker(unread=False, waiting=False, last_notify="needs permission",
                                 agent=agent("blocked", reason="Bash: rm -rf build"))
        self.assertEqual(before, after)
        glyph, css, preview, tip = after
        self.assertEqual((glyph, css), ("●", "waiting-indicator"))
        self.assertEqual(preview, "claude: Bash: rm -rf build")
        self.assertEqual(tip, "claude needs you")

    def test_marker_clears_when_the_agent_moves_on(self):
        glyph, css, preview, _ = attention_marker(agent=agent("working"))
        self.assertEqual(css, "agent-working")
        self.assertEqual(preview, "")

    def test_failed_outranks_unread(self):
        _, css, preview, _ = attention_marker(unread=True, last_notify="hi",
                                              agent=agent("failed", name="codex"))
        self.assertEqual(css, "agent-failed")
        self.assertEqual(preview, "codex failed")

    def test_unread_outranks_calm_agent_states(self):
        for state in ("working", "idle", "done"):
            glyph, css, preview, _ = attention_marker(unread=True, last_notify="build ok",
                                                      agent=agent(state))
            self.assertEqual((glyph, css, preview), ("●", "unread-indicator", "build ok"),
                             state)

    def test_waiting_notification_without_agent_state(self):
        _, css, preview, tip = attention_marker(waiting=True, last_notify="approve?")
        self.assertEqual((css, preview, tip), ("waiting-indicator", "approve?", "waiting for input"))

    def test_each_state_has_a_distinct_look(self):
        seen = {s: attention_marker(agent=agent(s))[:2]
                for s in ("blocked", "failed", "working", "idle", "done")}
        self.assertEqual(len(set(seen.values())), 5, seen)


if __name__ == "__main__":
    unittest.main(verbosity=2)
