//! What a workspace's sidebar row shows for its agent and notifications.
//! A port of gui/agent_markers.py; no GTK, so it is unit-tested.

use lmux_client::{AgentState, Workspace};

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Marker {
    pub glyph: &'static str,
    /// CSS class; the stylesheet colours it.
    pub css: Option<&'static str>,
    /// One-line preview under the title ("" for none).
    pub preview: String,
    pub tooltip: String,
}

fn agent_marker(state: AgentState) -> Option<(&'static str, &'static str)> {
    Some(match state {
        AgentState::Blocked => ("●", "waiting"),
        AgentState::Failed => ("✕", "agent-failed"),
        AgentState::Working | AgentState::Starting => ("◐", "agent-working"),
        AgentState::Idle => ("○", "agent-idle"),
        AgentState::Done => ("✓", "agent-done"),
        _ => return None,
    })
}

/// The agent's state decides while it needs the user: a blocked agent keeps
/// its red dot until it moves on, even after the workspace is opened and its
/// notifications are marked read. Otherwise unread notifications show, then
/// the agent's calmer states.
pub fn attention_marker(ws: &Workspace) -> Marker {
    let (state, name, reason) = match &ws.agent {
        Some(a) => (
            a.state,
            if a.agent.is_empty() { "agent" } else { a.agent.as_str() },
            a.reason.as_str(),
        ),
        None => (AgentState::None, "agent", ""),
    };
    if state.needs_user() {
        let (glyph, css) = agent_marker(state).unwrap();
        let what = if state == AgentState::Blocked { "needs you" } else { "failed" };
        let preview =
            if reason.is_empty() { format!("{name} {what}") } else { format!("{name}: {reason}") };
        return Marker { glyph, css: Some(css), preview, tooltip: format!("{name} {what}") };
    }
    if ws.waiting || ws.unread {
        return Marker {
            glyph: "●",
            css: Some(if ws.waiting { "waiting" } else { "unread" }),
            preview: ws.last_notify.clone(),
            tooltip: if ws.waiting { "waiting for input" } else { "unread" }.into(),
        };
    }
    match agent_marker(state) {
        Some((glyph, css)) => Marker {
            glyph,
            css: Some(css),
            preview: String::new(),
            tooltip: format!("{name} {}", state.as_str()),
        },
        None => Marker { glyph: "", css: None, preview: String::new(), tooltip: String::new() },
    }
}

/// Second line of a row: branch, then the directory with $HOME as ~, then ports.
pub fn subtitle(ws: &Workspace, home: &str) -> String {
    let mut parts = Vec::new();
    if !ws.git_branch.is_empty() {
        parts.push(ws.git_branch.clone());
    }
    if !ws.cwd.is_empty() {
        let cwd = match ws.cwd.strip_prefix(home) {
            Some(rest) if !home.is_empty() && (rest.is_empty() || rest.starts_with('/')) => {
                format!("~{rest}")
            }
            _ => ws.cwd.clone(),
        };
        parts.push(cwd);
    }
    if !ws.ports.is_empty() {
        let p: Vec<String> = ws.ports.iter().map(|p| format!(":{p}")).collect();
        parts.push(p.join(" "));
    }
    parts.join(" · ")
}

#[cfg(test)]
mod tests {
    use super::*;
    use lmux_client::AgentHeadline;

    fn ws(state: AgentState, reason: &str) -> Workspace {
        Workspace {
            agent: (state != AgentState::None).then(|| AgentHeadline {
                agent: "claude".into(),
                state,
                reason: reason.into(),
                ..Default::default()
            }),
            ..Default::default()
        }
    }

    #[test]
    fn blocked_agent_stays_red_after_notifications_are_read() {
        let mut w = ws(AgentState::Blocked, "Bash: rm -rf build");
        w.unread = true;
        w.waiting = true;
        let before = attention_marker(&w);
        w.unread = false;
        w.waiting = false;
        assert_eq!(attention_marker(&w), before);
        assert_eq!(before.css, Some("waiting"));
        assert_eq!(before.preview, "claude: Bash: rm -rf build");
        assert_eq!(before.tooltip, "claude needs you");
    }

    #[test]
    fn failed_outranks_unread_and_unread_outranks_calm_states() {
        let mut w = ws(AgentState::Failed, "");
        w.unread = true;
        assert_eq!(attention_marker(&w).css, Some("agent-failed"));
        assert_eq!(attention_marker(&w).preview, "claude failed");
        for s in [AgentState::Working, AgentState::Idle, AgentState::Done] {
            let mut w = ws(s, "");
            w.unread = true;
            w.last_notify = "build ok".into();
            let m = attention_marker(&w);
            assert_eq!((m.css, m.preview.as_str()), (Some("unread"), "build ok"), "{s:?}");
        }
    }

    #[test]
    fn each_state_looks_different_and_none_is_blank() {
        let looks: std::collections::HashSet<_> = [
            AgentState::Blocked,
            AgentState::Failed,
            AgentState::Working,
            AgentState::Idle,
            AgentState::Done,
        ]
        .into_iter()
        .map(|s| {
            let m = attention_marker(&ws(s, ""));
            (m.glyph, m.css)
        })
        .collect();
        assert_eq!(looks.len(), 5);
        assert_eq!(attention_marker(&Workspace::default()).glyph, "");
    }

    #[test]
    fn subtitle_shortens_home_and_lists_ports() {
        let w = Workspace {
            git_branch: "lmux/fix".into(),
            cwd: "/home/u/src/app".into(),
            ports: vec![3000, 5173],
            ..Default::default()
        };
        assert_eq!(subtitle(&w, "/home/u"), "lmux/fix · ~/src/app · :3000 :5173");
        let other = Workspace { cwd: "/home/user2/x".into(), ..Default::default() };
        assert_eq!(subtitle(&other, "/home/u"), "/home/user2/x");
    }
}
