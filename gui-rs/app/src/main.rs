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
//! Ctrl+Shift+S sidebar, Ctrl+Shift+Q quit.
//!
//! Usage: lmux-gtk [--socket PATH]

mod layout;
mod markers;
mod sidebar;
mod view;

use adw::prelude::*;
use gtk::{gdk, gio, glib};
use layout::Dir;
use lmux_client::{Client, EventFilter, Pane, Surface, Task, Workspace};
use std::cell::RefCell;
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
.task-badge { font-size: smaller; padding: 0 6px; border-radius: 6px;
              background: alpha(currentColor, 0.1); }
";

/// What the background threads tell the UI.
enum Msg {
    Workspaces(Result<(Vec<Workspace>, Vec<Task>), String>),
    Layout(u32, Result<(Vec<Surface>, Vec<Pane>), String>),
    /// Something changed: the sidebar and the shown workspace need a look.
    Changed,
}

struct Ui {
    client: Client,
    list: gtk::ListBox,
    split: adw::NavigationSplitView,
    stack: gtk::Stack,
    content: adw::NavigationPage,
    views: gtk::Stack,
    offline: adw::StatusPage,
    workspaces: RefCell<Vec<Workspace>>,
    open: RefCell<HashMap<u32, Rc<WorkspaceView>>>,
    home: String,
    tx: async_channel::Sender<Msg>,
}

impl Ui {
    fn spawn(&self, f: impl FnOnce(&Client) -> Msg + Send + 'static) {
        let (c, tx) = (self.client.clone(), self.tx.clone());
        std::thread::spawn(move || {
            let _ = tx.send_blocking(f(&c));
        });
    }

    fn refresh(&self) {
        self.spawn(|c| {
            Msg::Workspaces(
                c.workspaces()
                    .map(|w| (w, c.tasks().unwrap_or_default()))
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

    fn show_workspaces(&self, result: Result<(Vec<Workspace>, Vec<Task>), String>) {
        let (wss, tasks) = match result {
            Ok(r) => r,
            Err(e) => {
                self.offline.set_description(Some(&format!(
                    "{}\n\nStart it with <tt>lmux daemon</tt>; this window reconnects by itself.",
                    glib::markup_escape_text(&e)
                )));
                self.stack.set_visible_child_name("offline");
                // Terminals of a daemon that went away are dead: start over.
                for (_, v) in self.open.borrow_mut().drain() {
                    self.views.remove(&v.root);
                }
                return;
            }
        };
        self.stack.set_visible_child_name("main");
        let selected = self.selected_id();
        *self.workspaces.borrow_mut() = wss.clone();
        while let Some(row) = self.list.row_at_index(0) {
            self.list.remove(&row);
        }
        for ws in &wss {
            let task = tasks.iter().find(|t| t.workspace_id == ws.id);
            self.list.append(&sidebar::row(ws, task, &self.home));
        }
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
        let title = self.workspaces.borrow().iter().find(|w| w.id == id).map(|w| w.title.clone());
        self.content.set_title(&title.unwrap_or_default());
        let existing = self.open.borrow().get(&id).cloned();
        let view = existing.unwrap_or_else(|| {
            let v = WorkspaceView::new(id, self.client.clone());
            self.views.add_named(&v.root, Some(&id.to_string()));
            self.open.borrow_mut().insert(id, v.clone());
            v
        });
        self.views.set_visible_child(&view.root);
        self.split.set_show_content(true);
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
fn watch_events(client: Client, tx: async_channel::Sender<Msg>) {
    const PREFIXES: [&str; 6] =
        ["workspace.", "pane.", "surface.", "agent.", "task.", "notification."];
    std::thread::spawn(move || {
        let mut backoff = Duration::from_millis(500);
        loop {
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

fn add_actions(app: &adw::Application, window: &adw::ApplicationWindow, ui: &Rc<Ui>) {
    type Act = fn(&Ui);
    let table: [(&str, &str, Act); 11] = [
        ("new-workspace", "<Ctrl><Shift>n", |u| u.new_workspace()),
        ("new-tab", "<Ctrl><Shift>t", |u| u.new_tab()),
        ("close-tab", "<Ctrl><Shift>w", |u| u.close_tab()),
        ("split-below", "<Ctrl><Shift>e", |u| u.split(true)),
        ("split-beside", "<Ctrl><Shift>d", |u| u.split(false)),
        ("close-pane", "<Ctrl><Shift>x", |u| u.close_pane()),
        ("focus-up", "<Ctrl><Shift>Up", |u| move_focus(u, Dir::Up)),
        ("focus-down", "<Ctrl><Shift>Down", |u| move_focus(u, Dir::Down)),
        ("focus-left", "<Ctrl><Shift>Left", |u| move_focus(u, Dir::Left)),
        ("focus-right", "<Ctrl><Shift>Right", |u| move_focus(u, Dir::Right)),
        ("toggle-sidebar", "<Ctrl><Shift>s", |u| {
            u.split.set_collapsed(!u.split.is_collapsed());
            u.split.set_show_content(true);
        }),
    ];
    for (name, accel, f) in table {
        let action = gio::SimpleAction::new(name, None);
        let ui = ui.clone();
        action.connect_activate(move |_, _| f(&ui));
        window.add_action(&action);
        app.set_accels_for_action(&format!("win.{name}"), &[accel]);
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

fn build(app: &adw::Application, client: Client) {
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
    ] {
        let b = gtk::Button::from_icon_name(icon);
        b.set_action_name(Some(action));
        b.set_tooltip_text(Some(tip));
        content_header.pack_end(&b);
    }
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
        .title("The lmux daemon is not running")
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
        open: RefCell::new(HashMap::new()),
        home: std::env::var("HOME").unwrap_or_default(),
        tx: tx.clone(),
    });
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
                                Msg::Changed => {}
                            }
                        }
                    }
                }
            }
        });
    }
    watch_events(client, tx);
    ui.refresh();
    window.present();
}

fn main() -> glib::ExitCode {
    let mut args = std::env::args().skip(1);
    let mut client = Client::default();
    while let Some(a) = args.next() {
        match a.as_str() {
            "--socket" => match args.next() {
                Some(p) => client = Client::new(p),
                None => {
                    eprintln!("lmux-gtk: --socket needs a path");
                    return glib::ExitCode::FAILURE;
                }
            },
            "-h" | "--help" => {
                println!("Usage: lmux-gtk [--socket PATH]");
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
    app.connect_activate(move |app| build(app, client.clone()));
    app.run_with_args::<&str>(&[])
}
