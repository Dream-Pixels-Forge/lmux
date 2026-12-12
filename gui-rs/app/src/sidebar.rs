//! Sidebar rows: one card per workspace, with its agent marker, a task
//! badge and branch when the workspace is a task, and the latest message.

use crate::{diff, markers};
use lmux_client::{Task, Workspace};

pub fn row(
    ws: &Workspace,
    task: Option<&Task>,
    changes: Option<diff::Totals>,
    home: &str,
) -> gtk::ListBoxRow {
    use gtk::prelude::*;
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
    let head = gtk::Box::new(gtk::Orientation::Horizontal, 6);
    head.append(
        &gtk::Label::builder()
            .label(&ws.title)
            .xalign(0.0)
            .hexpand(true)
            .ellipsize(gtk::pango::EllipsizeMode::End)
            .build(),
    );
    if let Some(t) = task {
        let badge = gtk::Label::new(Some(if t.agent.is_empty() { "task" } else { &t.agent }));
        badge.add_css_class("task-badge");
        badge.set_tooltip_text(Some(&format!("task {} in {}", t.name, t.root)));
        head.append(&badge);
    }
    if let Some(t) = changes.filter(|t| t.files > 0) {
        let l = gtk::Label::builder()
            .use_markup(true)
            .label(format!(
                "<span foreground='#2ea043'>+{}</span> <span foreground='#e5534b'>\u{2212}{}</span>",
                t.added, t.removed
            ))
            .tooltip_text(format!(
                "{} file{} changed (Ctrl+Shift+G)",
                t.files,
                if t.files == 1 { "" } else { "s" }
            ))
            .build();
        l.add_css_class("caption");
        head.append(&l);
    }
    text.append(&head);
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
