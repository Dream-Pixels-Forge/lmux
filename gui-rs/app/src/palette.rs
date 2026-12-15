//! The command palette (Ctrl+K or Ctrl+Shift+P): a search box over the
//! window's actions and the workspaces, ranked by fuzzy.rs. Enter runs the
//! top row (or the selected one); Escape closes.

use crate::fuzzy;
use adw::prelude::*;
use std::rc::Rc;

pub struct Item {
    pub label: String,
    /// Shown dimmed on the right: a key, or what kind of item it is.
    pub hint: String,
    pub run: Rc<dyn Fn()>,
}

pub fn open(parent: &impl IsA<gtk::Widget>, items: Vec<Item>) -> adw::Dialog {
    let items = Rc::new(items);
    // No search delay: the list must match what was typed by the time
    // Enter arrives, however fast that is.
    let entry = gtk::SearchEntry::builder()
        .placeholder_text("Type a command or a workspace")
        .search_delay(0)
        .build();
    let list = gtk::ListBox::new();
    list.add_css_class("boxed-list");
    let scroller = gtk::ScrolledWindow::builder()
        .child(&list)
        .min_content_height(320)
        .max_content_height(420)
        .propagate_natural_height(true)
        .build();
    let body = gtk::Box::builder()
        .orientation(gtk::Orientation::Vertical)
        .spacing(12)
        .margin_top(12)
        .margin_bottom(12)
        .margin_start(12)
        .margin_end(12)
        .build();
    body.append(&entry);
    body.append(&scroller);
    let dialog = adw::Dialog::builder().title("Commands").content_width(560).child(&body).build();

    // Rows in ranked order; `shown` maps row index to item index, and
    // `ranked_for` is the text they were ranked for.
    let shown = Rc::new(std::cell::RefCell::new(Vec::<usize>::new()));
    let ranked_for = Rc::new(std::cell::RefCell::new(String::new()));
    let fill = {
        let (items, list, shown, last) =
            (items.clone(), list.clone(), shown.clone(), ranked_for.clone());
        move |query: &str| {
            *last.borrow_mut() = query.to_string();
            while let Some(r) = list.row_at_index(0) {
                list.remove(&r);
            }
            let labels: Vec<&str> = items.iter().map(|i| i.label.as_str()).collect();
            let order = fuzzy::rank(query, &labels);
            for &i in &order {
                let row = gtk::Box::new(gtk::Orientation::Horizontal, 12);
                row.set_margin_top(8);
                row.set_margin_bottom(8);
                row.set_margin_start(12);
                row.set_margin_end(12);
                row.append(
                    &gtk::Label::builder().label(&items[i].label).xalign(0.0).hexpand(true).build(),
                );
                let hint = gtk::Label::new(Some(&items[i].hint));
                hint.add_css_class("dim-label");
                row.append(&hint);
                // Rows never take the keyboard: it stays in the search box.
                list.append(&gtk::ListBoxRow::builder().child(&row).focusable(false).build());
            }
            if let Some(first) = list.row_at_index(0) {
                list.select_row(Some(&first));
            }
            *shown.borrow_mut() = order;
        }
    };
    fill("");

    let run_row = {
        let (items, shown, dialog) = (items.clone(), shown.clone(), dialog.clone());
        move |index: i32| {
            let Some(&i) = shown.borrow().get(index as usize) else { return };
            dialog.close();
            (items[i].run)();
        }
    };
    {
        let fill = fill.clone();
        entry.connect_search_changed(move |e| fill(&e.text()));
    }
    {
        let (list, run_row, fill) = (list.clone(), run_row.clone(), fill.clone());
        entry.connect_activate(move |e| {
            // Enter can beat search-changed: rank for the text as it is now,
            // or the first row of an older list would run.
            if *ranked_for.borrow() != e.text().as_str() {
                fill(&e.text());
            }
            let index = list.selected_row().map(|r| r.index()).unwrap_or(0);
            run_row(index);
        });
    }
    list.connect_row_activated(move |_, row| run_row(row.index()));
    {
        // Up/Down in the entry move the selection.
        let keys = gtk::EventControllerKey::new();
        let list = list.clone();
        keys.connect_key_pressed(move |_, key, _, _| {
            let step = match key {
                gtk::gdk::Key::Down => 1,
                gtk::gdk::Key::Up => -1,
                _ => return gtk::glib::Propagation::Proceed,
            };
            let at = list.selected_row().map(|r| r.index()).unwrap_or(0);
            // Select only: the keyboard stays in the search box.
            if let Some(r) = list.row_at_index((at + step).max(0)) {
                list.select_row(Some(&r));
            }
            gtk::glib::Propagation::Stop
        });
        entry.add_controller(keys);
    }
    // The dialog picks its own focus once mapped and would pick the first
    // row (so Enter ran it, whatever was typed): name the search box. Grab
    // it now as well, so keys typed while the dialog opens go there.
    dialog.set_focus(Some(&entry));
    dialog.present(Some(parent));
    entry.grab_focus();
    dialog
}
