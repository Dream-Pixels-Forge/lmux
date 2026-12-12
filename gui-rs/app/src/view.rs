//! One workspace on screen: its tabs (surfaces) in an `adw::TabView`, each
//! tab's panes in a tree of `gtk::Paned` rebuilt from the daemon's splits
//! (layout.rs), and one VTE per pane attached to the daemon's pty.
//!
//! Terminals are cached by pane id and moved, not re-attached, when the
//! tree is rebuilt; a pane that is gone from the daemon is dropped, which
//! closes our view of it.

use crate::layout::{self, Dir, Node};
use adw::prelude::*;
use lmux_client::{Client, Pane, Surface};
use std::cell::{Cell, RefCell};
use std::collections::HashMap;
use std::rc::Rc;
use vte::prelude::*;

pub struct WorkspaceView {
    pub id: u32,
    pub root: gtk::Box,
    tabs: adw::TabView,
    pages: RefCell<HashMap<u32, adw::TabPage>>,
    /// The split tree each tab shows now; a tab is rebuilt only when its
    /// tree changes (rebuilding moves terminals and drops their focus).
    trees: RefCell<HashMap<u32, Option<Node>>>,
    terminals: RefCell<HashMap<u32, vte::Terminal>>,
    /// The pane that last had keyboard focus here.
    pub focused_pane: Cell<u32>,
    client: Client,
    /// Ignore our own tab changes while syncing from the daemon.
    syncing: Cell<bool>,
}

impl WorkspaceView {
    pub fn new(id: u32, client: Client) -> Rc<Self> {
        let tabs = adw::TabView::new();
        let bar = adw::TabBar::builder().view(&tabs).autohide(true).build();
        let root = gtk::Box::new(gtk::Orientation::Vertical, 0);
        root.append(&bar);
        tabs.set_vexpand(true);
        root.append(&tabs);
        let v = Rc::new(WorkspaceView {
            id,
            root,
            tabs,
            pages: RefCell::new(HashMap::new()),
            trees: RefCell::new(HashMap::new()),
            terminals: RefCell::new(HashMap::new()),
            focused_pane: Cell::new(0),
            client,
            syncing: Cell::new(false),
        });
        {
            let w = Rc::downgrade(&v);
            v.tabs.connect_selected_page_notify(move |tabs| {
                let (Some(v), Some(page)) = (w.upgrade(), tabs.selected_page()) else { return };
                if v.syncing.get() {
                    return;
                }
                if let Some(sid) = v.surface_of(&page) {
                    let (c, ws) = (v.client.clone(), v.id);
                    std::thread::spawn(move || {
                        let _ = c.focus_surface(ws, sid);
                    });
                }
            });
        }
        {
            // Closing a tab with its × closes the surface in the daemon; the
            // daemon's event then removes the page.
            let w = Rc::downgrade(&v);
            v.tabs.connect_close_page(move |tabs, page| {
                if let Some(v) = w.upgrade() {
                    if !v.syncing.get() {
                        if let Some(sid) = v.surface_of(page) {
                            let (c, ws) = (v.client.clone(), v.id);
                            std::thread::spawn(move || {
                                let _ = c.close_surface(ws, sid);
                            });
                            tabs.close_page_finish(page, false);
                            return glib::Propagation::Stop;
                        }
                    }
                }
                tabs.close_page_finish(page, true);
                glib::Propagation::Stop
            });
        }
        v
    }

    fn surface_of(&self, page: &adw::TabPage) -> Option<u32> {
        self.pages.borrow().iter().find(|(_, p)| *p == page).map(|(id, _)| *id)
    }

    /// The selected tab's surface id.
    pub fn current_surface(&self) -> Option<u32> {
        self.tabs.selected_page().and_then(|p| self.surface_of(&p))
    }

    /// Make the screen match the daemon: tabs, then each tab's split tree.
    /// `first` focuses the daemon's focused pane (on first show).
    pub fn sync(self: &Rc<Self>, surfaces: &[Surface], panes: &[Pane], first: bool) {
        self.syncing.set(true);
        // Tabs.
        let live: Vec<u32> = surfaces.iter().map(|s| s.id).collect();
        let gone: Vec<(u32, adw::TabPage)> = self
            .pages
            .borrow()
            .iter()
            .filter(|(id, _)| !live.contains(id))
            .map(|(id, p)| (*id, p.clone()))
            .collect();
        for (id, page) in gone {
            self.pages.borrow_mut().remove(&id);
            self.tabs.close_page(&page);
        }
        for s in surfaces {
            let page = self.pages.borrow().get(&s.id).cloned();
            let page = page.unwrap_or_else(|| {
                let holder = gtk::Box::new(gtk::Orientation::Vertical, 0);
                let p = self.tabs.append(&holder);
                self.pages.borrow_mut().insert(s.id, p.clone());
                p
            });
            page.set_title(if s.title.is_empty() { "Shell" } else { &s.title });
            if s.focused && self.tabs.selected_page().as_ref() != Some(&page) {
                self.tabs.set_selected_page(&page);
            }
        }
        // Terminals of panes that are gone.
        let live_panes: Vec<u32> = panes.iter().map(|p| p.id).collect();
        self.terminals.borrow_mut().retain(|id, t| {
            let keep = live_panes.contains(id);
            if !keep {
                detach(t.upcast_ref());
            }
            keep
        });
        // Each tab's split tree, rebuilt only when it changed.
        self.trees.borrow_mut().retain(|id, _| live.contains(id));
        let had_focus = self.focus_in_current_tab().then(|| self.focused_pane.get());
        for s in surfaces {
            let mine: Vec<&Pane> = panes.iter().filter(|p| p.surface_id == s.id).collect();
            let tree = layout::build(&mine);
            if self.trees.borrow().get(&s.id) == Some(&tree) {
                continue;
            }
            let Some(page) = self.pages.borrow().get(&s.id).cloned() else { continue };
            let holder: gtk::Box = page.child().downcast().expect("tab holder");
            let widget = match &tree {
                Some(t) => self.widget_for(t),
                None => adw::StatusPage::builder().title("No panes").build().upcast(),
            };
            while let Some(c) = holder.first_child() {
                holder.remove(&c);
            }
            widget.set_vexpand(true);
            holder.append(&widget);
            self.trees.borrow_mut().insert(s.id, tree);
        }
        // A rebuild moved the focused terminal: give it its focus back.
        if let Some(p) = had_focus.filter(|p| *p != 0 && self.terminals.borrow().contains_key(p)) {
            if !self.focus_in_current_tab() {
                self.focus_pane(p);
            }
        }
        // Focus the daemon's focused pane on first show, and whenever the
        // keyboard focus is not inside the shown tab (its pane closed, the
        // tab changed or was closed): typing must always reach a terminal.
        if first || !self.focus_in_current_tab() {
            let focus = panes
                .iter()
                .find(|p| p.focused && Some(p.surface_id) == self.current_surface())
                .or_else(|| panes.iter().find(|p| Some(p.surface_id) == self.current_surface()));
            if let Some(p) = focus {
                self.focus_pane(p.id);
            }
        }
        self.syncing.set(false);
    }

    fn widget_for(self: &Rc<Self>, node: &Node) -> gtk::Widget {
        match node {
            Node::Leaf(id) => self.terminal(*id),
            Node::Split { vertical, first, second } => {
                let paned = gtk::Paned::builder()
                    .orientation(if *vertical {
                        gtk::Orientation::Vertical
                    } else {
                        gtk::Orientation::Horizontal
                    })
                    .wide_handle(true)
                    .resize_start_child(true)
                    .resize_end_child(true)
                    .shrink_start_child(false)
                    .shrink_end_child(false)
                    .build();
                paned.set_start_child(Some(&self.widget_for(first)));
                paned.set_end_child(Some(&self.widget_for(second)));
                // Split evenly once the size is known (not before: at 2x
                // scale an early position left a sliver).
                paned.connect_map(|p| {
                    let p = p.clone();
                    glib::idle_add_local_once(move || {
                        let size = if p.orientation() == gtk::Orientation::Vertical {
                            p.height()
                        } else {
                            p.width()
                        };
                        if size > 0 && !p.is_position_set() {
                            p.set_position(size / 2);
                        }
                    });
                });
                paned.upcast()
            }
        }
    }

    /// The pane's terminal, attaching it on first use.
    fn terminal(self: &Rc<Self>, pane_id: u32) -> gtk::Widget {
        if let Some(t) = self.terminals.borrow().get(&pane_id) {
            detach(t.upcast_ref());
            return t.clone().upcast();
        }
        let term = vte::Terminal::new();
        term.set_hexpand(true);
        term.set_vexpand(true);
        term.set_scrollback_lines(10_000);
        match self.client.attach_pane(pane_id).map_err(|e| e.to_string()).and_then(|(_, fd)| {
            vte::Pty::foreign_sync(fd, None::<&gtk::gio::Cancellable>).map_err(|e| e.to_string())
        }) {
            Ok(pty) => term.set_pty(Some(&pty)),
            Err(e) => term
                .feed(format!("\r\n[lmux: cannot attach to pane {pane_id}: {e}]\r\n").as_bytes()),
        }
        let focus = gtk::EventControllerFocus::new();
        let w = Rc::downgrade(self);
        focus.connect_enter(move |_| {
            let Some(v) = w.upgrade() else { return };
            if v.focused_pane.replace(pane_id) != pane_id {
                let (c, ws) = (v.client.clone(), v.id);
                std::thread::spawn(move || {
                    let _ = c.focus_pane(ws, pane_id);
                });
            }
        });
        term.add_controller(focus);
        self.terminals.borrow_mut().insert(pane_id, term.clone());
        term.upcast()
    }

    fn focus_in_current_tab(&self) -> bool {
        let Some(page) = self.tabs.selected_page() else { return false };
        let Some(win) = self.root.root() else { return false };
        let Some(focused) = win.focus() else { return false };
        focused.is_ancestor(&page.child()) || focused == page.child()
    }

    pub fn focus_pane(&self, pane_id: u32) {
        if let Some(t) = self.terminals.borrow().get(&pane_id) {
            t.grab_focus();
            self.focused_pane.set(pane_id);
        }
    }

    /// Move focus to the pane beside the focused one, by screen position.
    pub fn move_focus(&self, dir: Dir) {
        let Some(page) = self.tabs.selected_page() else { return };
        let holder = page.child();
        let rects: Vec<(u32, layout::Rect)> = self
            .terminals
            .borrow()
            .iter()
            .filter(|(_, t)| t.is_ancestor(&holder))
            .filter_map(|(id, t)| {
                let b = t.compute_bounds(&holder)?;
                Some((*id, (b.x() as f64, b.y() as f64, b.width() as f64, b.height() as f64)))
            })
            .collect();
        if let Some(next) = layout::neighbor(&rects, self.focused_pane.get(), dir) {
            self.focus_pane(next);
        }
    }
}

/// Take a widget out of whatever container holds it, so it can be put
/// into a new tree.
fn detach(w: &gtk::Widget) {
    let Some(parent) = w.parent() else { return };
    if let Some(p) = parent.downcast_ref::<gtk::Paned>() {
        if p.start_child().as_ref() == Some(w) {
            p.set_start_child(None::<&gtk::Widget>);
        } else {
            p.set_end_child(None::<&gtk::Widget>);
        }
    } else if let Some(b) = parent.downcast_ref::<gtk::Box>() {
        b.remove(w);
    } else {
        w.unparent();
    }
}

use gtk::glib;
