//! Typed replies. Every field has a default, so a daemon that adds or
//! drops a field does not break the GUI.

use serde::Deserialize;
use serde_json::Value;
use std::collections::HashMap;

/// One row of `workspace.list`.
#[derive(Clone, Debug, Default, Deserialize, PartialEq)]
#[serde(default)]
pub struct Workspace {
    pub id: u32,
    pub title: String,
    pub cwd: String,
    pub git_branch: String,
    pub unread: bool,
    pub waiting: bool,
    pub last_notify: String,
    pub ports: Vec<u16>,
    /// The agent pane that most needs the user (blocked first), if any.
    pub agent: Option<AgentHeadline>,
}

#[derive(Clone, Debug, Default, Deserialize, PartialEq)]
#[serde(default)]
pub struct AgentHeadline {
    pub pane_id: u32,
    pub agent: String,
    pub state: AgentState,
    pub reason: String,
    pub since_ms: i64,
    pub counts: HashMap<String, u32>,
}

/// An agent's state, as the daemon names it.
#[derive(Clone, Copy, Debug, Default, Deserialize, PartialEq, Eq, Hash)]
#[serde(rename_all = "lowercase")]
pub enum AgentState {
    #[default]
    None,
    Starting,
    Working,
    Blocked,
    Idle,
    Done,
    Failed,
    #[serde(other)]
    Unknown,
}

impl AgentState {
    /// True when the agent is waiting on the user.
    pub fn needs_user(self) -> bool {
        matches!(self, AgentState::Blocked | AgentState::Failed)
    }

    pub fn as_str(self) -> &'static str {
        match self {
            AgentState::None => "none",
            AgentState::Starting => "starting",
            AgentState::Working => "working",
            AgentState::Blocked => "blocked",
            AgentState::Idle => "idle",
            AgentState::Done => "done",
            AgentState::Failed => "failed",
            AgentState::Unknown => "unknown",
        }
    }
}

/// One row of `pane.list`.
#[derive(Clone, Debug, Default, Deserialize, PartialEq)]
#[serde(default)]
pub struct Pane {
    pub id: u32,
    pub kind: String,
    pub focused: bool,
    pub surface_id: u32,
    pub split_from: u32,
    pub split_dir: String,
    pub exited: bool,
    pub command_running: bool,
}

/// One row of `surface.list`: a tab.
#[derive(Clone, Debug, Default, Deserialize, PartialEq)]
#[serde(default)]
pub struct Surface {
    pub id: u32,
    pub title: String,
    pub focused: bool,
}

/// One row of `task.list`.
#[derive(Clone, Debug, Default, Deserialize, PartialEq)]
#[serde(default)]
pub struct Task {
    pub name: String,
    pub title: String,
    pub repo: String,
    pub root: String,
    pub branch: String,
    pub checked_out: String,
    pub base: String,
    pub agent: String,
    pub created: u64,
    pub workspace_id: u32,
    pub pane_id: u32,
    pub root_exists: bool,
    pub agent_state: AgentState,
    pub agent_reason: String,
    pub ports: Vec<u16>,
}

/// `agent.states`.
#[derive(Clone, Debug, Default, Deserialize, PartialEq)]
#[serde(default)]
pub struct AgentStates {
    pub agents: Vec<AgentEntry>,
    pub counts: HashMap<String, u32>,
}

#[derive(Clone, Debug, Default, Deserialize, PartialEq)]
#[serde(default)]
pub struct AgentEntry {
    pub pane_id: u32,
    pub workspace_id: u32,
    pub workspace: String,
    pub surface_id: u32,
    pub agent: String,
    pub state: AgentState,
    pub reason: String,
    pub session_id: String,
    pub since_ms: i64,
    pub age_ms: i64,
    pub source: String,
}

/// A line of the event stream: `{"type":"event","name":...,"data":{...}}`,
/// or the subscription's `{"type":"ack",...}`.
#[derive(Clone, Debug, Default, Deserialize, PartialEq)]
#[serde(default)]
pub struct Event {
    #[serde(rename = "type")]
    pub kind: String,
    pub name: String,
    pub category: String,
    pub seq: u64,
    pub data: Value,
}

impl Event {
    pub fn is_ack(&self) -> bool {
        self.kind == "ack"
    }
}

/// The settings `config.get` returns (the GUI edits a few of them).
#[derive(Clone, Debug, Default, Deserialize, PartialEq)]
#[serde(default)]
pub struct Config {
    pub font_family: String,
    pub font_size: i32,
    /// "dark" or "light".
    pub theme: String,
    pub scrollback_lines: i32,
    pub show_sidebar: bool,
    pub auto_save_session: bool,
    pub auto_save_interval_sec: i32,
    pub default_shell: String,
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn workspace_row_from_the_daemon() {
        let w: Workspace = serde_json::from_str(
            r#"{"id":3,"title":"api","cwd":"/src/api","git_branch":"main","unread":false,
                "waiting":false,"last_notify":"","ports":[3000,5173],
                "agent":{"pane_id":7,"agent":"claude","state":"blocked","reason":"Bash",
                         "since_ms":1,"counts":{"blocked":1,"working":2}}}"#,
        )
        .unwrap();
        assert_eq!(w.ports, vec![3000, 5173]);
        let a = w.agent.unwrap();
        assert_eq!(a.state, AgentState::Blocked);
        assert!(a.state.needs_user());
        assert_eq!(a.counts["working"], 2);
    }

    #[test]
    fn missing_and_new_fields_are_fine() {
        let w: Workspace = serde_json::from_str(r#"{"id":1,"agent":null,"future":42}"#).unwrap();
        assert_eq!(w.id, 1);
        assert!(w.agent.is_none());
        let s: AgentState = serde_json::from_str(r#""hibernating""#).unwrap();
        assert_eq!(s, AgentState::Unknown);
    }
}
