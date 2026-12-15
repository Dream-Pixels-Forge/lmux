//! The diff dialog (Ctrl+Shift+G): what the shown workspace's task changed.
//! Changed files on the left with their line counts, the selected file's
//! diff on the right, coloured. Git runs off the main thread (diff.rs).

use crate::diff::{self, FileStat, Line};
use adw::prelude::*;
use gtk::{gio, glib};
use std::path::PathBuf;
use std::rc::Rc;

pub fn open(
    parent: &impl IsA<gtk::Widget>,
    title: &str,
    root: PathBuf,
    base: String,
) -> adw::Dialog {
    let files = gtk::ListBox::new();
    files.add_css_class("navigation-sidebar");
    files.set_selection_mode(gtk::SelectionMode::Browse);
    let text = gtk::TextView::builder()
        .editable(false)
        .cursor_visible(false)
        .monospace(true)
        .wrap_mode(gtk::WrapMode::None)
        .left_margin(8)
        .top_margin(6)
        .build();
    let buffer = text.buffer();
    for (name, fg, bg) in [
        ("added", "#2ea043", "rgba(46,160,67,0.12)"),
        ("removed", "#e5534b", "rgba(229,83,75,0.12)"),
        ("hunk", "#4a9eff", "rgba(74,158,255,0.08)"),
    ] {
        buffer.create_tag(Some(name), &[("foreground", &fg), ("paragraph-background", &bg)]);
    }
    buffer.create_tag(Some("header"), &[("weight", &700i32)]);

    let status = gtk::Label::builder().label("Reading the repository…").xalign(0.0).build();
    status.add_css_class("dim-label");
    let left = gtk::ScrolledWindow::builder()
        .child(&files)
        .hscrollbar_policy(gtk::PolicyType::Never)
        .width_request(300)
        .build();
    let right = gtk::ScrolledWindow::builder().child(&text).hexpand(true).build();
    let paned = gtk::Paned::builder()
        .orientation(gtk::Orientation::Horizontal)
        .start_child(&left)
        .end_child(&right)
        .resize_start_child(false)
        .shrink_start_child(false)
        .position(300)
        .vexpand(true)
        .build();
    let body = gtk::Box::new(gtk::Orientation::Vertical, 0);
    let header = adw::HeaderBar::new();
    body.append(&header);
    status.set_margin_start(12);
    status.set_margin_bottom(6);
    body.append(&status);
    body.append(&paned);
    let dialog = adw::Dialog::builder()
        .title(format!("Changes · {title}"))
        .content_width(1100)
        .content_height(720)
        .child(&body)
        .build();
    dialog.present(Some(parent));

    let root = Rc::new(root);
    let loaded: Rc<std::cell::RefCell<(String, Vec<FileStat>)>> = Rc::default();
    {
        // Show the selected file's diff.
        let (root, loaded, buffer) = (root.clone(), loaded.clone(), buffer.clone());
        files.connect_row_selected(move |_, row| {
            let Some(row) = row else { return };
            let (since, f) = {
                let l = loaded.borrow();
                let Some(f) = l.1.get(row.index() as usize) else { return };
                (l.0.clone(), f.clone())
            };
            let (root, buffer) = ((*root).clone(), buffer.clone());
            glib::spawn_future_local(async move {
                let r = gio::spawn_blocking(move || diff::file_diff(&root, &since, &f)).await;
                let text = match r {
                    Ok(Ok(d)) => d,
                    Ok(Err(e)) => format!("git: {e}"),
                    Err(_) => "git crashed".into(),
                };
                show_diff(&buffer, &text);
            });
        });
    }
    let (files2, status2) = (files.clone(), status.clone());
    let root2 = (*root).clone();
    glib::spawn_future_local(async move {
        let r = gio::spawn_blocking(move || {
            let since = diff::base_commit(&root2, &base)?;
            let files = diff::files(&root2, &since)?;
            Ok::<_, String>((since, files))
        })
        .await;
        let (since, list) = match r {
            Ok(Ok(v)) => v,
            Ok(Err(e)) => return status2.set_label(&format!("Cannot read the changes: {e}")),
            Err(_) => return status2.set_label("Cannot read the changes"),
        };
        let t = diff::totals(&list);
        status2.set_label(&if t.files == 0 {
            "No changes.".to_string()
        } else {
            format!(
                "{} file{} changed, {} since {}",
                t.files,
                if t.files == 1 { "" } else { "s" },
                diff::summary(t),
                &since[..since.len().min(10)]
            )
        });
        for f in &list {
            files2.append(&file_row(f));
        }
        *loaded.borrow_mut() = (since, list);
        if let Some(first) = files2.row_at_index(0) {
            files2.select_row(Some(&first));
        }
    });
    dialog
}

fn file_row(f: &FileStat) -> gtk::Box {
    let row = gtk::Box::new(gtk::Orientation::Horizontal, 8);
    row.set_margin_top(4);
    row.set_margin_bottom(4);
    let (dir, name) = match f.path.rsplit_once('/') {
        Some((d, n)) => (format!("{d}/"), n.to_string()),
        None => (String::new(), f.path.clone()),
    };
    let label = gtk::Label::builder()
        .use_markup(true)
        .label(format!(
            "<span alpha='60%'>{}</span>{}",
            glib::markup_escape_text(&dir),
            glib::markup_escape_text(&name)
        ))
        .xalign(0.0)
        .hexpand(true)
        .ellipsize(gtk::pango::EllipsizeMode::Start)
        .tooltip_text(&f.path)
        .build();
    row.append(&label);
    let counts = match (f.added, f.removed) {
        _ if f.untracked => format!(
            "<span foreground='#2ea043'>new +{}</span>",
            f.added.map_or("?".into(), |n| n.to_string())
        ),
        (Some(a), Some(r)) => {
            format!("<span foreground='#2ea043'>+{a}</span> <span foreground='#e5534b'>\u{2212}{r}</span>")
        }
        _ => "binary".into(),
    };
    let c = gtk::Label::builder().use_markup(true).label(counts).build();
    c.add_css_class("caption");
    row.append(&c);
    row
}

fn show_diff(buffer: &gtk::TextBuffer, text: &str) {
    buffer.set_text("");
    let mut end = buffer.end_iter();
    for line in text.lines() {
        let tag = match diff::classify(line) {
            Line::Added => Some("added"),
            Line::Removed => Some("removed"),
            Line::Hunk => Some("hunk"),
            Line::Header => Some("header"),
            Line::Context => None,
        };
        let s = format!("{line}\n");
        match tag {
            Some(t) => buffer.insert_with_tags_by_name(&mut end, &s, &[t]),
            None => buffer.insert(&mut end, &s),
        }
    }
}
