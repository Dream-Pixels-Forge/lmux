//! The attention queue (no GTK): agents waiting on the user, longest
//! waiting first. Ctrl+Shift+U walks it.

use lmux_client::AgentEntry;

/// Agents that need the user (blocked or failed), longest waiting first.
pub fn queue(agents: &[AgentEntry]) -> Vec<&AgentEntry> {
    let mut q: Vec<&AgentEntry> = agents.iter().filter(|a| a.state.needs_user()).collect();
    q.sort_by_key(|a| (a.since_ms, a.pane_id));
    q
}

/// The next agent to show after `current` (the pane on screen): the one
/// after it in the queue, wrapping, or the first when it is not queued.
pub fn next(agents: &[AgentEntry], current: Option<u32>) -> Option<&AgentEntry> {
    let q = queue(agents);
    let at = current.and_then(|c| q.iter().position(|a| a.pane_id == c));
    match at {
        Some(i) => q.get((i + 1) % q.len()).copied(),
        None => q.first().copied(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use lmux_client::AgentState;

    fn a(pane: u32, state: AgentState, since: i64) -> AgentEntry {
        AgentEntry {
            pane_id: pane,
            workspace_id: pane * 10,
            state,
            since_ms: since,
            ..Default::default()
        }
    }

    #[test]
    fn longest_waiting_first_and_only_those_needing_the_user() {
        let agents = [
            a(1, AgentState::Working, 1),
            a(2, AgentState::Blocked, 300),
            a(3, AgentState::Failed, 100),
            a(4, AgentState::Idle, 2),
            a(5, AgentState::Blocked, 200),
        ];
        let ids: Vec<u32> = queue(&agents).iter().map(|a| a.pane_id).collect();
        assert_eq!(ids, vec![3, 5, 2]);
    }

    #[test]
    fn walking_the_queue_wraps() {
        let agents = [a(2, AgentState::Blocked, 300), a(3, AgentState::Failed, 100)];
        assert_eq!(next(&agents, None).unwrap().pane_id, 3);
        assert_eq!(next(&agents, Some(9)).unwrap().pane_id, 3);
        assert_eq!(next(&agents, Some(3)).unwrap().pane_id, 2);
        assert_eq!(next(&agents, Some(2)).unwrap().pane_id, 3);
        assert!(next(&[a(1, AgentState::Working, 0)], None).is_none());
    }
}
