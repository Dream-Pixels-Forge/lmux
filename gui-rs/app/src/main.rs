//! lmux-gtk: the lmux GUI on GTK4, libadwaita and VTE (Phase 4).
//!
//! The daemon owns every terminal; this window renders them. The sidebar
//! lists workspaces with their agent state, and the content area attaches a
//! VTE to the selected workspace's focused pane (`pane.attach` passes its
//! pty). The event stream keeps the sidebar current.
//!
//! Usage: lmux-gtk [--socket PATH]

mod markers;

use adw::prelude::*;
use gtk::{gdk, glib};
use lmux_client::{Client, EventFilter, Workspace};
use std::cell::{Cell, RefCell};
use std::rc::Rc;
use std::time::Duration;
use vte::prelude::*;

const APP_ID: &str = "io.github.lmux.LmuxGtk";

const CSS: &str = "
.marker { font-weight: bold; min-width: 1.4em; }
.marker.waiting, .marker.agent-failed { color: #e5352a; }
.marker.unread { color: #e8a33d; }
.marker.agent-working { color: #4a9eff; }
.marker.agent-idle { color: alpha(currentColor, 0.55); }
.marker.agent-done { color: #3fb950; }
.preview { font-size: smaller; font-style: italic; color: #d98c2b; }
";

/// What the background threads tell the UI.
enum Msg {
    Workspaces(Result<Vec<Workspace>, String>),
    Changed,
}

struct Ui {
    client: Client,
    list: gtk::ListBox,
    stack: gtk::Stack,
    content: adw::NavigationPage,
    content_view: adw::ToolbarView,
    offline: adw::StatusPage,
    workspaces: RefCell<Vec<Workspace>>,
    shown_pane: Cell<u32>,
    home: String,
    tx: async_channel::Sender<Msg>,
}

impl Ui {
    /// Fetch the workspace list off the main thread.
    fn refresh(&self) {
        let (c, tx) = (self.client.clone(), self.tx.clone());
        std::thread::spawn(move || {
            let r = c.workspaces().map_err(|e| e.to_string());
            let _ = tx.send_blocking(Msg::Workspaces(r));
        });
    }

    fn show_workspaces(&self, result: Result<Vec<Workspace>, String>) {
        let wss = match result {
            Ok(w) => w,
            Err(e) => {
                self.offline.set_description(Some(&format!(
                    "{}\n\nStart it with <tt>lmux daemon</tt>; this window reconnects by itself.",
                    glib::markup_escape_text(&e)
                )));
                self.stack.set_visible_child_name("offline");
                self.shown_pane.set(0);
                return;
            }
        };
        self.stack.set_visible_child_name("main");
        let selected = self.selected_id();
        // Rebuilding the rows fires row-selected; keep the terminal as is.
        *self.workspaces.borrow_mut() = wss.clone();
        while let Some(row) = self.list.row_at_index(0) {
            self.list.remove(&row);
        }
        for ws in &wss {
            self.list.append(&workspace_row(ws, &self.home));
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

    /// Show the selected workspace's focused pane (attach once per pane).
    fn open_selected(&self) {
        let Some(id) = self.selected_id() else { return };
        let title = self
            .workspaces
            .borrow()
            .iter()
            .find(|w| w.id == id)
            .map(|w| w.title.clone())
            .unwrap_or_default();
        self.content.set_title(&title);
        let panes = match self.client.panes(id) {
            Ok(p) => p,
            Err(e) => return self.show_message(&format!("cannot list panes: {e}")),
        };
        let Some(pane) = panes.iter().find(|p| p.focused).or(panes.first()) else {
            return self.show_message("this workspace has no panes");
        };
        if self.shown_pane.get() == pane.id {
            return;
        }
        let attached =
            self.client.attach_pane(pane.id).map_err(|e| e.to_string()).and_then(|(_res, fd)| {
                vte::Pty::foreign_sync(fd, None::<&gtk::gio::Cancellable>)
                    .map_err(|e| e.to_string())
            });
        match attached {
            Ok(pty) => {
                let term = vte::Terminal::new();
                term.set_hexpand(true);
                term.set_vexpand(true);
                term.set_pty(Some(&pty));
                self.content_view.set_content(Some(&term));
                term.grab_focus();
                self.shown_pane.set(pane.id);
                let _ = self.client.select_workspace(id);
            }
            Err(e) => self.show_message(&format!("cannot attach to pane {}: {e}", pane.id)),
        }
    }

    fn show_message(&self, text: &str) {
        self.shown_pane.set(0);
        let page = adw::StatusPage::builder().title("Nothing to show").description(text).build();
        self.content_view.set_content(Some(&page));
    }
}

fn workspace_row(ws: &Workspace, home: &str) -> gtk::ListBoxRow {
    let m = markers::attention_marker(ws);
    let marker = gtk::Label::builder().label(m.glyph).valign(gtk::Align::Start).build();
    marker.add_css_class("marker");
    if let Some(css) = m.css {
        marker.add_css_class(css);
    }
    if !m.tooltip.is_empty() {
        marker.set_tooltip_text(Some(&m.tooltip));
    }
    let text = gtk::Box::new(gtk::Orientation::Vertical, 2);
    text.append(
        &gtk::Label::builder()
            .label(&ws.title)
            .xalign(0.0)
            .ellipsize(gtk::pango::EllipsizeMode::End)
            .build(),
    );
    let sub = markers::subtitle(ws, home);
    if !sub.is_empty() {
        let l = gtk::Label::builder()
            .label(&sub)
            .xalign(0.0)
            .ellipsize(gtk::pango::EllipsizeMode::Middle)
            .build();
        l.add_css_class("dim-label");
        l.add_css_class("caption");
        text.append(&l);
    }
    if !m.preview.is_empty() {
        let l = gtk::Label::builder()
            .label(&m.preview)
            .xalign(0.0)
            .ellipsize(gtk::pango::EllipsizeMode::End)
            .build();
        l.add_css_class("preview");
        text.append(&l);
    }
    let hbox = gtk::Box::builder()
        .orientation(gtk::Orientation::Horizontal)
        .spacing(8)
        .margin_top(8)
        .margin_bottom(8)
        .margin_start(8)
        .margin_end(8)
        .build();
    hbox.append(&marker);
    hbox.append(&text);
    gtk::ListBoxRow::builder().child(&hbox).build()
}

/// Follow the daemon's events; on any change that affects the sidebar, ask
/// for a refresh. Reconnects with backoff when the daemon goes away.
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
    sidebar_view.add_top_bar(&adw::HeaderBar::new());
    sidebar_view.set_content(Some(&gtk::ScrolledWindow::builder().child(&list).build()));
    let sidebar = adw::NavigationPage::builder().title("Workspaces").child(&sidebar_view).build();

    let content_view = adw::ToolbarView::new();
    content_view.add_top_bar(&adw::HeaderBar::new());
    let content = adw::NavigationPage::builder().title("lmux").child(&content_view).build();

    let split = adw::NavigationSplitView::builder()
        .sidebar(&sidebar)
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
        stack,
        content,
        content_view,
        offline,
        workspaces: RefCell::new(Vec::new()),
        shown_pane: Cell::new(0),
        home: std::env::var("HOME").unwrap_or_default(),
        tx: tx.clone(),
    });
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
                    Msg::Changed => {
                        // Coalesce a burst of events into one refresh.
                        while let Ok(Msg::Changed) = rx.try_recv() {}
                        ui.refresh();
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
    let app = adw::Application::builder().application_id(APP_ID).build();
    app.connect_activate(move |app| build(app, client.clone()));
    app.run_with_args::<&str>(&[])
}
