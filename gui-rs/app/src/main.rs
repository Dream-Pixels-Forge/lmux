//! lmux-gtk: the lmux GUI on GTK4, libadwaita and VTE (Phase 4).
//!
//! The daemon owns every terminal; this window renders them. The sidebar
//! lists workspaces (tasks get a badge) with their agent state. The content
//! shows the selected workspace: its tabs, each tab's splits, and a VTE per
//! pane attached to the daemon's pty. The event stream keeps both current.
//!
//! Keys (as in the GTK3 GUI): Ctrl+Shift+N new workspace, Ctrl+Shift+T new
//! tab, Ctrl+Shift+W close tab, Ctrl+Shift+E split below, Ctrl+Shift+D split
//! beside, Ctrl+Shift+X close pane, Ctrl+Shift+arrows move focus,
//! Ctrl+Shift+S sidebar, Ctrl+Shift+Q quit. New here: Ctrl+Shift+U jumps to
//! the next agent waiting on you (longest waiting first), Ctrl+Shift+Z zooms
//! the focused pane, Ctrl+K or Ctrl+Shift+P opens the command palette,
//! Ctrl+Shift+G shows what the workspace's task changed, Ctrl+, settings.
//!
//! Usage: lmux-gtk [--socket PATH]

mod attention;
mod autostart;
mod diff;
mod diffview;
mod fuzzy;
mod layout;
mod markers;
mod palette;
mod remote;
mod settings;
mod sidebar;
mod view;

use adw::prelude::*;
use gtk::{gdk, gio, glib};
use layout::Dir;
use lmux_client::{
    AgentState, AgentStates, Client, Config, EventFilter, Pane, Surface, Task, Workspace,
};
use std::cell::{Cell, RefCell};
use std::collections::HashMap;
use std::rc::Rc;
use std::time::Duration;
use view::WorkspaceView;

const APP_ID: &str = "io.github.lmux.LmuxGtk";

const CSS: &str = "
.marker { font-weight: bold; min-width: 1.4em; }
.marker.waiting, .marker.agent-failed { color: #e5352a; }
.marker.unread { color: #e8a33d; }
.marker.agent-working { color: #4a9eff; }
.marker.agent-idle { color: alpha(currentColor, 0.55); }
.marker.agent-done { color: #3fb950; }
.preview { font-size: smaller; font-style: italic; color: #d98c2b; }
.attention { color: #e5352a; font-weight: bold; }
.task-badge { font-size: smaller; padding: 0 6px; border-radius: 6px;
              background: alpha(currentColor, 0.1); }
";

/// What the background threads tell the UI.
enum Msg {
    Workspaces(Result<Listing, String>),
    Layout(u32, Result<(Vec<Surface>, Vec<Pane>), String>),
    /// Something changed: the sidebar and the shown workspace need a look.
    Changed,
    /// Agent states, fetched for the attention key.
    Attention(Result<AgentStates, String>),
    /// The daemon's settings, fetched at start.
    Config(Config),
    /// --remote: the SSH tunnel is up (None) or why it is not.
    Tunnel(Option<String>),
}

/// The sidebar's data: workspaces, tasks, and each task's changes (by root).
type Listing = (Vec<Workspace>, Vec<Task>, HashMap<String, diff::Totals>);

struct Ui {
    client: Client,
    list: gtk::ListBox,
    split: adw::NavigationSplitView,
    stack: gtk::Stack,
    content: adw::NavigationPage,
    views: gtk::Stack,
    offline: adw::StatusPage,
    workspaces: RefCell<Vec<Workspace>>,
    tasks: RefCell<Vec<Task>>,
    config: Rc<RefCell<Config>>,
    /// When the process started, for LMUX_GTK_TIMING=1 (startup time).
    started: std::time::Instant,
    timed: Cell<bool>,
    /// Ourselves, for callbacks that must not keep the window alive.
    me: RefCell<std::rc::Weak<Ui>>,
    open: RefCell<HashMap<u32, Rc<WorkspaceView>>>,
    home: String,
    /// --remote: the host. Its paths are not this machine's (T15).
    remote: Option<String>,
    tunnel_error: RefCell<Option<String>>,
    tx: async_channel::Sender<Msg>,
    /// "N need you" in the header; jumps like Ctrl+Shift+U.
    attention: gtk::Button,
    /// A pane to show once its workspace's layout has arrived.
    pending_reveal: Cell<Option<(u32, u32)>>,
}

impl Ui {
    fn spawn(&self, f: impl FnOnce(&Client) -> Msg + Send + 'static) {
        let (c, tx) = (self.client.clone(), self.tx.clone());
        std::thread::spawn(move || {
            let _ = tx.send_blocking(f(&c));
        });
    }

    fn refresh(&self) {
        // A remote daemon's task paths are on its machine, not this one:
        // no local git on them (THREAT-MODEL.md T15).
        let local = self.remote.is_none();
        self.spawn(move |c| {
            Msg::Workspaces(
                c.workspaces()
                    .map(|w| {
                        let tasks = c.tasks().unwrap_or_default();
                        let changes = tasks
                            .iter()
                            .filter(|_| local)
                            .filter_map(|t| {
                                diff::task_totals(&t.root, &t.base).map(|d| (t.root.clone(), d))
                            })
                            .collect();
                        (w, tasks, changes)
                    })
                    .map_err(|e| e.to_string()),
            )
        });
        if let Some(id) = self.selected_id() {
            self.refresh_layout(id);
        }
    }

    fn refresh_layout(&self, id: u32) {
        self.spawn(move |c| Msg::Layout(id, c.layout(id).map_err(|e| e.to_string())));
    }

    fn show_workspaces(&self, result: Result<Listing, String>) {
        let (wss, tasks, changes) = match result {
            Ok(r) => r,
            Err(e) => {
                let text = match (&self.remote, self.tunnel_error.borrow().as_ref()) {
                    (Some(_), Some(t)) => format!(
                        "{}\n\nThe agents keep running there; this window reconnects by itself.",
                        glib::markup_escape_text(t)
                    ),
                    (Some(_), None) => format!(
                        "{}\n\nThe agents keep running there; this window reconnects by itself.",
                        glib::markup_escape_text(&e)
                    ),
                    (None, _) => format!(
                        "{}\n\nStart it with <tt>lmux daemon</tt>; this window reconnects by itself.",
                        glib::markup_escape_text(&e)
                    ),
                };
                self.offline.set_description(Some(&text));
                self.stack.set_visible_child_name("offline");
                // Terminals of a daemon that went away are dead: start over.
                for (_, v) in self.open.borrow_mut().drain() {
                    self.views.remove(&v.root);
                }
                return;
            }
        };
        self.stack.set_visible_child_name("main");
        self.show_attention_count(&wss);
        let selected = self.selected_id();
        *self.workspaces.borrow_mut() = wss.clone();
        while let Some(row) = self.list.row_at_index(0) {
            self.list.remove(&row);
        }
        for ws in &wss {
            let task = tasks.iter().find(|t| t.workspace_id == ws.id);
            let stats = task.and_then(|t| changes.get(&t.root).copied());
            self.list.append(&sidebar::row(ws, task, stats, &self.home));
        }
        *self.tasks.borrow_mut() = tasks;
        // Views of closed workspaces go.
        let gone: Vec<u32> = self
            .open
            .borrow()
            .keys()
            .filter(|id| !wss.iter().any(|w| w.id == **id))
            .copied()
            .collect();
        for id in gone {
            if let Some(v) = self.open.borrow_mut().remove(&id) {
                self.views.remove(&v.root);
            }
        }
        let index = selected.and_then(|id| wss.iter().position(|w| w.id == id)).unwrap_or(0);
        if let Some(row) = self.list.row_at_index(index as i32) {
            self.list.select_row(Some(&row));
        }
    }

    fn selected_id(&self) -> Option<u32> {
        let row = self.list.selected_row()?;
        self.workspaces.borrow().get(row.index() as usize).map(|w| w.id)
    }

    fn current_view(&self) -> Option<Rc<WorkspaceView>> {
        self.selected_id().and_then(|id| self.open.borrow().get(&id).cloned())
    }

    /// Show the selected workspace (creating its view the first time).
    fn open_selected(&self) {
        let Some(id) = self.selected_id() else { return };
        let existing = self.open.borrow().get(&id).cloned();
        let view = existing.unwrap_or_else(|| {
            let v = WorkspaceView::new(id, self.client.clone(), self.config.clone());
            self.views.add_named(&v.root, Some(&id.to_string()));
            self.open.borrow_mut().insert(id, v.clone());
            v
        });
        self.views.set_visible_child(&view.root);
        self.split.set_show_content(true);
        self.show_title();
        self.refresh_layout(id);
        let c = self.client.clone();
        std::thread::spawn(move || {
            let _ = c.select_workspace(id);
        });
    }

    fn apply_layout(&self, id: u32, r: Result<(Vec<Surface>, Vec<Pane>), String>) {
        let Some(view) = self.open.borrow().get(&id).cloned() else { return };
        match r {
            Ok((surfaces, panes)) => {
                let first = view.focused_pane.get() == 0;
                view.sync(&surfaces, &panes, first);
                self.report_startup(&view, panes.len());
                self.show_title(); // sync may have ended a zoom
                if let Some((ws, pane)) = self.pending_reveal.get() {
                    if ws == id {
                        self.pending_reveal.set(None);
                        view.reveal_pane(pane);
                    }
                }
            }
            Err(e) => eprintln!("lmux-gtk: workspace {id}: {e}"),
        }
    }

    // ── actions ───────────────────────────────────────────────────

    fn split(&self, vertical: bool) {
        let Some(v) = self.current_view() else {
            eprintln!("lmux-gtk: split: no workspace shown");
            return;
        };
        let (ws, pane) = (v.id, v.focused_pane.get());
        if pane == 0 {
            eprintln!("lmux-gtk: split: no focused pane in workspace {ws}");
            return;
        }
        self.spawn(move |c| match c.split_pane(ws, pane, vertical) {
            Ok(_) => Msg::Changed,
            Err(e) => Msg::Layout(ws, Err(e.to_string())),
        });
    }

    fn close_pane(&self) {
        let Some(v) = self.current_view() else { return };
        let pane = v.focused_pane.get();
        if pane == 0 {
            return;
        }
        v.focused_pane.set(0);
        self.spawn(move |c| {
            let _ = c.close_pane(pane);
            Msg::Changed
        });
    }

    fn new_tab(&self) {
        let Some(v) = self.current_view() else { return };
        let ws = v.id;
        self.spawn(move |c| {
            let _ = c.create_surface(ws, "Shell");
            Msg::Changed
        });
    }

    fn close_tab(&self) {
        let Some(v) = self.current_view() else { return };
        let (ws, Some(sid)) = (v.id, v.current_surface()) else { return };
        self.spawn(move |c| {
            let _ = c.close_surface(ws, sid);
            Msg::Changed
        });
    }

    /// The header button: how many agents wait on the user, everywhere.
    fn show_attention_count(&self, wss: &[Workspace]) {
        let n: u32 = wss
            .iter()
            .filter_map(|w| w.agent.as_ref())
            .map(|h| {
                [AgentState::Blocked, AgentState::Failed]
                    .iter()
                    .map(|s| h.counts.get(s.as_str()).copied().unwrap_or(0))
                    .sum::<u32>()
            })
            .sum();
        self.attention.set_visible(n > 0);
        self.attention.set_label(&format!("{n} need{} you", if n == 1 { "s" } else { "" }));
    }

    fn next_attention(&self) {
        self.spawn(|c| Msg::Attention(c.agent_states().map_err(|e| e.to_string())));
    }

    /// Go to the next agent waiting on the user after the one on screen.
    fn show_attention(&self, r: Result<AgentStates, String>) {
        let states = match r {
            Ok(s) => s,
            Err(e) => return eprintln!("lmux-gtk: agent states: {e}"),
        };
        let current = self.current_view().map(|v| v.focused_pane.get()).filter(|p| *p != 0);
        let Some(a) = attention::next(&states.agents, current) else { return };
        let (ws, pane) = (a.workspace_id, a.pane_id);
        if self.selected_id() == Some(ws) {
            if let Some(v) = self.current_view() {
                v.reveal_pane(pane);
            }
            return;
        }
        // Another workspace: select it; its layout arrives, then the pane shows.
        self.pending_reveal.set(Some((ws, pane)));
        let index = self.workspaces.borrow().iter().position(|w| w.id == ws);
        if let Some(row) = index.and_then(|i| self.list.row_at_index(i as i32)) {
            self.list.select_row(Some(&row));
        }
    }

    fn zoom(&self) {
        if let Some(v) = self.current_view() {
            v.toggle_zoom();
        }
        self.show_title();
    }

    /// The content header: the workspace's title, marked while zoomed.
    fn show_title(&self) {
        let Some(id) = self.selected_id() else { return };
        let title = self.workspaces.borrow().iter().find(|w| w.id == id).map(|w| w.title.clone());
        let zoomed = self.current_view().is_some_and(|v| v.is_zoomed());
        let title = title.unwrap_or_default();
        self.content.set_title(&if zoomed { format!("{title} (zoomed)") } else { title });
    }

    fn palette(&self) {
        let mut items: Vec<palette::Item> = ACTIONS
            .iter()
            .filter(|a| !a.label.is_empty())
            .map(|a| {
                let (list, name) = (self.list.clone(), a.name);
                palette::Item {
                    label: a.label.to_string(),
                    hint: a.key.to_string(),
                    run: Rc::new(move || {
                        let _ = list.activate_action(&format!("win.{name}"), None);
                    }),
                }
            })
            .collect();
        for (i, ws) in self.workspaces.borrow().iter().enumerate() {
            let list = self.list.clone();
            items.push(palette::Item {
                label: format!("Go to {}", ws.title),
                hint: "workspace".into(),
                run: Rc::new(move || {
                    if let Some(row) = list.row_at_index(i as i32) {
                        list.select_row(Some(&row));
                    }
                }),
            });
        }
        self.refocus_after(&palette::open(&self.stack, items));
    }

    /// Ctrl+Shift+G: the shown workspace's changes. A task is diffed
    /// against its base branch; any other workspace, against HEAD in its cwd.
    fn show_changes(&self) {
        let Some(id) = self.selected_id() else { return };
        if let Some(host) = &self.remote {
            // Its paths are on that machine: no local git on them (T15).
            let d = adw::AlertDialog::new(
                Some("Changes are not available here yet"),
                Some(&format!(
                    "This workspace is on {host}. Run lmux task diff there, for example in one of its panes."
                )),
            );
            d.add_response("ok", "OK");
            d.present(Some(&self.stack));
            return;
        }
        let ws = self.workspaces.borrow().iter().find(|w| w.id == id).cloned();
        let Some(ws) = ws else { return };
        let task = self.tasks.borrow().iter().find(|t| t.workspace_id == id).cloned();
        let (root, base) = match task {
            Some(t) => (t.root, t.base),
            None => (ws.cwd.clone(), String::new()),
        };
        if root.is_empty() {
            return;
        }
        self.refocus_after(&diffview::open(&self.stack, &ws.title, root.into(), base));
    }

    fn open_settings(self: &Rc<Self>) {
        let ui = Rc::downgrade(self);
        let on_change: settings::OnChange = Rc::new(move |c: &Config| {
            if let Some(ui) = ui.upgrade() {
                ui.apply_config(c.clone());
            }
        });
        let current = self.config.borrow().clone();
        self.refocus_after(&settings::open(&self.stack, self.client.clone(), current, on_change));
    }

    /// LMUX_GTK_TIMING=1: print the time from start to the first frame
    /// that shows the first workspace's terminals, all attached.
    fn report_startup(&self, view: &WorkspaceView, panes: usize) {
        if self.timed.replace(true) {
            return;
        }
        let started = self.started;
        view.root.add_tick_callback(move |_, _| {
            eprintln!("lmux-gtk: ready in {} ms ({panes} panes)", started.elapsed().as_millis());
            glib::ControlFlow::Break
        });
    }

    /// When `dialog` closes, the keyboard goes back to the shown terminal
    /// (GTK may otherwise leave it on a header button).
    fn refocus_after(&self, dialog: &adw::Dialog) {
        let ui = self.me.borrow().clone();
        dialog.connect_closed(move |_| {
            let Some(v) = ui.upgrade().and_then(|u| u.current_view()) else { return };
            let p = v.focused_pane.get();
            if p != 0 {
                v.focus_pane(p);
            }
        });
    }

    fn apply_config(&self, c: Config) {
        settings::apply_theme(&c);
        *self.config.borrow_mut() = c;
        for v in self.open.borrow().values() {
            v.restyle();
        }
    }

    fn new_workspace(&self) {
        let n = self.workspaces.borrow().len() + 1;
        self.spawn(move |c| {
            let _ = c.create_workspace(&format!("Workspace {n}"));
            Msg::Changed
        });
    }
}

/// Follow the daemon's events; on any change the GUI draws, ask for a
/// refresh. Reconnects with backoff when the daemon goes away.
fn watch_events(
    client: Client,
    tx: async_channel::Sender<Msg>,
    remote: Option<std::sync::Arc<remote::Remote>>,
) {
    const PREFIXES: [&str; 6] =
        ["workspace.", "pane.", "surface.", "agent.", "task.", "notification."];
    std::thread::spawn(move || {
        // Started from a launcher with no daemon running: start one. A
        // remote one is started over SSH by the tunnel's probe instead.
        if remote.is_none() && autostart::ensure(&client, Duration::from_secs(3)) {
            let _ = tx.send_blocking(Msg::Changed);
        }
        let mut backoff = Duration::from_millis(500);
        loop {
            // --remote: (re)start the tunnel first; a lost network ends it.
            if let Some(r) = &remote {
                let up = r.ensure();
                let _ = tx.send_blocking(Msg::Tunnel(up.err()));
            }
            if let Ok(events) = client.events(EventFilter::default()) {
                backoff = Duration::from_millis(500);
                let _ = tx.send_blocking(Msg::Changed);
                for e in events {
                    let Ok(e) = e else { break };
                    let relevant = PREFIXES.iter().any(|p| e.name.starts_with(p));
                    if relevant && tx.send_blocking(Msg::Changed).is_err() {
                        return;
                    }
                }
            }
            if tx.is_closed() {
                return;
            }
            let _ = tx.send_blocking(Msg::Changed); // shows the offline page
            std::thread::sleep(backoff);
            backoff = (backoff * 2).min(Duration::from_secs(10));
        }
    });
}

/// A window action: its name, key, what it does, and its palette label
/// (empty: not in the palette).
struct Action {
    name: &'static str,
    accels: &'static [&'static str],
    key: &'static str,
    label: &'static str,
    run: fn(&Rc<Ui>),
}

const fn act(
    name: &'static str,
    accels: &'static [&'static str],
    key: &'static str,
    label: &'static str,
    run: fn(&Rc<Ui>),
) -> Action {
    Action { name, accels, key, label, run }
}

const ACTIONS: &[Action] = &[
    act("new-workspace", &["<Ctrl><Shift>n"], "Ctrl+Shift+N", "New workspace", |u| {
        u.new_workspace()
    }),
    act("new-tab", &["<Ctrl><Shift>t"], "Ctrl+Shift+T", "New tab", |u| u.new_tab()),
    act("close-tab", &["<Ctrl><Shift>w"], "Ctrl+Shift+W", "Close tab", |u| u.close_tab()),
    act("split-below", &["<Ctrl><Shift>e"], "Ctrl+Shift+E", "Split below", |u| u.split(true)),
    act("split-beside", &["<Ctrl><Shift>d"], "Ctrl+Shift+D", "Split beside", |u| u.split(false)),
    act("close-pane", &["<Ctrl><Shift>x"], "Ctrl+Shift+X", "Close pane", |u| u.close_pane()),
    act("zoom", &["<Ctrl><Shift>z"], "Ctrl+Shift+Z", "Zoom pane", |u| u.zoom()),
    act("next-attention", &["<Ctrl><Shift>u"], "Ctrl+Shift+U", "Next agent waiting on you", |u| {
        u.next_attention()
    }),
    act("palette", &["<Ctrl>k", "<Ctrl><Shift>p"], "Ctrl+K", "", |u| u.palette()),
    act("show-changes", &["<Ctrl><Shift>g"], "Ctrl+Shift+G", "Show changes", |u| u.show_changes()),
    act("settings", &["<Ctrl>comma"], "Ctrl+,", "Settings", |u| u.open_settings()),
    act("focus-up", &["<Ctrl><Shift>Up"], "Ctrl+Shift+Up", "Focus pane above", |u| {
        move_focus(u, Dir::Up)
    }),
    act("focus-down", &["<Ctrl><Shift>Down"], "Ctrl+Shift+Down", "Focus pane below", |u| {
        move_focus(u, Dir::Down)
    }),
    act("focus-left", &["<Ctrl><Shift>Left"], "Ctrl+Shift+Left", "Focus pane left", |u| {
        move_focus(u, Dir::Left)
    }),
    act("focus-right", &["<Ctrl><Shift>Right"], "Ctrl+Shift+Right", "Focus pane right", |u| {
        move_focus(u, Dir::Right)
    }),
    act("toggle-sidebar", &["<Ctrl><Shift>s"], "Ctrl+Shift+S", "Toggle sidebar", |u| {
        u.split.set_collapsed(!u.split.is_collapsed());
        u.split.set_show_content(true);
    }),
];

fn add_actions(app: &adw::Application, window: &adw::ApplicationWindow, ui: &Rc<Ui>) {
    for a in ACTIONS {
        let action = gio::SimpleAction::new(a.name, None);
        let (ui, run) = (ui.clone(), a.run);
        action.connect_activate(move |_, _| run(&ui));
        window.add_action(&action);
        app.set_accels_for_action(&format!("win.{}", a.name), a.accels);
    }
    let quit = gio::SimpleAction::new("quit", None);
    let a = app.clone();
    quit.connect_activate(move |_, _| a.quit());
    app.add_action(&quit);
    app.set_accels_for_action("app.quit", &["<Ctrl><Shift>q"]);
}

fn move_focus(ui: &Ui, dir: Dir) {
    if let Some(v) = ui.current_view() {
        v.move_focus(dir);
    }
}

fn build(
    app: &adw::Application,
    client: Client,
    started: std::time::Instant,
    remote: Option<std::sync::Arc<remote::Remote>>,
) {
    let provider = gtk::CssProvider::new();
    provider.load_from_string(CSS);
    gtk::style_context_add_provider_for_display(
        &gdk::Display::default().expect("a display"),
        &provider,
        gtk::STYLE_PROVIDER_PRIORITY_APPLICATION,
    );

    let list = gtk::ListBox::new();
    list.add_css_class("navigation-sidebar");
    let sidebar_view = adw::ToolbarView::new();
    let sidebar_header = adw::HeaderBar::new();
    let add = gtk::Button::from_icon_name("list-add-symbolic");
    add.set_tooltip_text(Some("New workspace (Ctrl+Shift+N)"));
    add.set_action_name(Some("win.new-workspace"));
    sidebar_header.pack_start(&add);
    let prefs = gtk::Button::from_icon_name("emblem-system-symbolic");
    prefs.set_tooltip_text(Some("Settings (Ctrl+,)"));
    prefs.set_action_name(Some("win.settings"));
    sidebar_header.pack_end(&prefs);
    sidebar_view.add_top_bar(&sidebar_header);
    sidebar_view.set_content(Some(&gtk::ScrolledWindow::builder().child(&list).build()));
    let sidebar_page =
        adw::NavigationPage::builder().title("Workspaces").child(&sidebar_view).build();

    let views = gtk::Stack::new();
    let content_view = adw::ToolbarView::new();
    let content_header = adw::HeaderBar::new();
    for (icon, action, tip) in [
        ("view-dual-symbolic", "win.split-beside", "Split beside (Ctrl+Shift+D)"),
        ("view-paged-symbolic", "win.split-below", "Split below (Ctrl+Shift+E)"),
        ("tab-new-symbolic", "win.new-tab", "New tab (Ctrl+Shift+T)"),
        ("document-edit-symbolic", "win.show-changes", "Changes (Ctrl+Shift+G)"),
    ] {
        let b = gtk::Button::from_icon_name(icon);
        b.set_action_name(Some(action));
        b.set_tooltip_text(Some(tip));
        content_header.pack_end(&b);
    }
    let attention = gtk::Button::builder()
        .action_name("win.next-attention")
        .tooltip_text("Go to the next agent waiting on you (Ctrl+Shift+U)")
        .visible(false)
        .build();
    attention.add_css_class("attention");
    content_header.pack_start(&attention);
    content_view.add_top_bar(&content_header);
    content_view.set_content(Some(&views));
    let content = adw::NavigationPage::builder().title("lmux").child(&content_view).build();

    let split = adw::NavigationSplitView::builder()
        .sidebar(&sidebar_page)
        .content(&content)
        .min_sidebar_width(240.0)
        .build();

    let offline = adw::StatusPage::builder()
        .icon_name("network-offline-symbolic")
        .title(match &remote {
            Some(r) => format!("Cannot reach lmux on {}", r.host()),
            None => "The lmux daemon is not running".into(),
        })
        .build();
    let stack = gtk::Stack::new();
    stack.add_named(&split, Some("main"));
    stack.add_named(&offline, Some("offline"));

    let window = adw::ApplicationWindow::builder()
        .application(app)
        .title("lmux")
        .default_width(1280)
        .default_height(820)
        .content(&stack)
        .build();

    let (tx, rx) = async_channel::unbounded();
    let ui = Rc::new(Ui {
        client: client.clone(),
        list: list.clone(),
        split,
        stack,
        content,
        views,
        offline,
        workspaces: RefCell::new(Vec::new()),
        tasks: RefCell::new(Vec::new()),
        config: Rc::new(RefCell::new(Config::default())),
        me: RefCell::new(std::rc::Weak::new()),
        started,
        timed: Cell::new(!std::env::var("LMUX_GTK_TIMING").is_ok_and(|v| v == "1")),
        open: RefCell::new(HashMap::new()),
        home: std::env::var("HOME").unwrap_or_default(),
        remote: remote.as_ref().map(|r| r.host().to_string()),
        tunnel_error: RefCell::new(None),
        tx: tx.clone(),
        attention,
        pending_reveal: Cell::new(None),
    });
    *ui.me.borrow_mut() = Rc::downgrade(&ui);
    add_actions(app, &window, &ui);
    {
        let ui = ui.clone();
        list.connect_row_selected(move |_, row| {
            if row.is_some() {
                ui.open_selected();
            }
        });
    }
    {
        let ui = ui.clone();
        glib::spawn_future_local(async move {
            while let Ok(msg) = rx.recv().await {
                match msg {
                    Msg::Workspaces(r) => ui.show_workspaces(r),
                    Msg::Layout(id, r) => ui.apply_layout(id, r),
                    Msg::Attention(r) => ui.show_attention(r),
                    Msg::Config(c) => ui.apply_config(c),
                    Msg::Tunnel(e) => *ui.tunnel_error.borrow_mut() = e,
                    Msg::Changed => {
                        // Coalesce a burst of events into one refresh.
                        let mut other = Vec::new();
                        while let Ok(m) = rx.try_recv() {
                            if !matches!(m, Msg::Changed) {
                                other.push(m);
                            }
                        }
                        ui.refresh();
                        for m in other {
                            match m {
                                Msg::Workspaces(r) => ui.show_workspaces(r),
                                Msg::Layout(id, r) => ui.apply_layout(id, r),
                                Msg::Attention(r) => ui.show_attention(r),
                                Msg::Config(c) => ui.apply_config(c),
                                Msg::Tunnel(e) => *ui.tunnel_error.borrow_mut() = e,
                                Msg::Changed => {}
                            }
                        }
                    }
                }
            }
        });
    }
    if let Some(r) = &remote {
        window.set_title(Some(&format!("lmux — {}", r.host())));
    }
    watch_events(client, tx, remote);
    // Settings first, so the first terminals get the configured font.
    ui.spawn(|c| Msg::Config(c.config().unwrap_or_default()));
    ui.refresh();
    window.present();
}

fn main() -> glib::ExitCode {
    let started = std::time::Instant::now();
    let mut args = std::env::args().skip(1);
    let mut client = Client::default();
    let mut remote = None;
    let mut stream = false;
    while let Some(a) = args.next() {
        match a.as_str() {
            "--remote" => match args.next() {
                Some(h) if !h.is_empty() && !h.starts_with('-') => {
                    let r = std::sync::Arc::new(remote::Remote::new(&h));
                    client = Client::new(r.local_socket());
                    remote = Some(r);
                }
                _ => {
                    eprintln!("lmux-gtk: --remote needs a host ([user@]host)");
                    return glib::ExitCode::FAILURE;
                }
            },
            // Attach panes as a byte stream even locally (what --remote
            // does; used to test it without SSH).
            "--stream-attach" => stream = true,
            "--socket" => match args.next() {
                Some(p) => client = Client::new(p),
                None => {
                    eprintln!("lmux-gtk: --socket needs a path");
                    return glib::ExitCode::FAILURE;
                }
            },
            "-h" | "--help" => {
                println!("Usage: lmux-gtk [--socket PATH | --remote [USER@]HOST]");
                return glib::ExitCode::SUCCESS;
            }
            other => {
                eprintln!("lmux-gtk: unknown argument {other}");
                return glib::ExitCode::FAILURE;
            }
        }
    }
    let app = adw::Application::builder()
        .application_id(APP_ID)
        .flags(gio::ApplicationFlags::NON_UNIQUE)
        .build();
    let client = client.stream_attach(stream || remote.is_some());
    app.connect_activate(move |app| build(app, client.clone(), started, remote.clone()));
    app.run_with_args::<&str>(&[])
}
