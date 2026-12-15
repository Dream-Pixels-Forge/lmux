//! Settings (Ctrl+,): the daemon's config.json, edited through
//! `config.set` so the daemon validates and saves each value. The window
//! applies a change once the daemon has taken it.

use adw::prelude::*;
use gtk::{gio, glib};
use lmux_client::{Client, Config};
use std::rc::Rc;

/// Called with the new settings after the daemon accepted a change.
pub type OnChange = Rc<dyn Fn(&Config)>;

pub fn font(c: &Config) -> gtk::pango::FontDescription {
    let family = if c.font_family.is_empty() { "Monospace" } else { &c.font_family };
    let size = if c.font_size > 0 { c.font_size } else { 11 };
    gtk::pango::FontDescription::from_string(&format!("{family} {size}"))
}

pub fn apply_theme(c: &Config) {
    let scheme = match c.theme.as_str() {
        "light" => adw::ColorScheme::ForceLight,
        "dark" => adw::ColorScheme::ForceDark,
        _ => adw::ColorScheme::Default,
    };
    adw::StyleManager::default().set_color_scheme(scheme);
}

pub fn open(
    parent: &impl IsA<gtk::Widget>,
    client: Client,
    current: Config,
    on_change: OnChange,
) -> adw::Dialog {
    let dialog = adw::PreferencesDialog::new();
    dialog.set_title("Settings");
    let page = adw::PreferencesPage::new();
    dialog.add(&page);

    // Send one change; on success update `state` and tell the window.
    let state = Rc::new(std::cell::RefCell::new(current.clone()));
    let set = {
        let (dialog, state) = (dialog.clone(), state.clone());
        Rc::new(move |key: &'static str, value: String, update: fn(&mut Config, &str)| {
            let (c, dialog, state, on_change) =
                (client.clone(), dialog.clone(), state.clone(), on_change.clone());
            glib::spawn_future_local(async move {
                let v = value.clone();
                let r =
                    gio::spawn_blocking(move || c.set_config(key, &v).map_err(|e| e.to_string()))
                        .await
                        .unwrap_or_else(|_| Err("the request crashed".into()));
                match r {
                    Ok(()) => {
                        update(&mut state.borrow_mut(), &value);
                        on_change(&state.borrow());
                    }
                    Err(e) => dialog.add_toast(adw::Toast::new(&format!("Not saved: {e}"))),
                }
            });
        })
    };

    let look = adw::PreferencesGroup::builder().title("Terminal").build();
    let theme = adw::ComboRow::builder()
        .title("Theme")
        .model(&gtk::StringList::new(&["Dark", "Light"]))
        .selected(u32::from(current.theme == "light"))
        .build();
    {
        let set = set.clone();
        theme.connect_selected_notify(move |r| {
            let v = if r.selected() == 1 { "light" } else { "dark" };
            set("theme", v.into(), |c, v| c.theme = v.into());
        });
    }
    look.add(&theme);

    let font_button = gtk::FontDialogButton::builder()
        .dialog(&gtk::FontDialog::builder().title("Terminal font").build())
        .font_desc(&font(&current))
        .level(gtk::FontLevel::Font)
        .valign(gtk::Align::Center)
        .build();
    let font_row = adw::ActionRow::builder().title("Font").build();
    font_row.add_suffix(&font_button);
    {
        let set = set.clone();
        font_button.connect_font_desc_notify(move |b| {
            let Some(d) = b.font_desc() else { return };
            if let Some(family) = d.family() {
                set("font_family", family.to_string(), |c, v| c.font_family = v.into());
            }
            let size = d.size() / gtk::pango::SCALE;
            if size > 0 {
                set("font_size", size.to_string(), |c, v| c.font_size = v.parse().unwrap_or(11));
            }
        });
    }
    look.add(&font_row);

    let scrollback = adw::SpinRow::builder()
        .title("Scrollback lines")
        .adjustment(&gtk::Adjustment::new(
            f64::from(current.scrollback_lines.max(0)),
            0.0,
            1_000_000.0,
            1000.0,
            10_000.0,
            0.0,
        ))
        .build();
    {
        let set = set.clone();
        scrollback.connect_value_notify(move |r| {
            set("scrollback_lines", (r.value() as i64).to_string(), |c, v| {
                c.scrollback_lines = v.parse().unwrap_or(10_000)
            });
        });
    }
    look.add(&scrollback);
    page.add(&look);

    let session = adw::PreferencesGroup::builder()
        .title("Session")
        .description("Kept by the daemon, for every client.")
        .build();
    let autosave = adw::SwitchRow::builder()
        .title("Save the session")
        .subtitle("Workspaces, tabs and splits come back after a restart")
        .active(current.auto_save_session)
        .build();
    {
        let set = set.clone();
        autosave.connect_active_notify(move |r| {
            set("auto_save_session", r.is_active().to_string(), |c, v| {
                c.auto_save_session = v == "true"
            });
        });
    }
    session.add(&autosave);
    let interval = adw::SpinRow::builder()
        .title("Save every (seconds)")
        .adjustment(&gtk::Adjustment::new(
            f64::from(current.auto_save_interval_sec.max(5)),
            5.0,
            3600.0,
            5.0,
            60.0,
            0.0,
        ))
        .build();
    autosave.bind_property("active", &interval, "sensitive").sync_create().build();
    {
        let set = set.clone();
        interval.connect_value_notify(move |r| {
            set("auto_save_interval_sec", (r.value() as i64).to_string(), |c, v| {
                c.auto_save_interval_sec = v.parse().unwrap_or(30)
            });
        });
    }
    session.add(&interval);
    let shell = adw::EntryRow::builder()
        .title("Shell for new panes")
        .text(&current.default_shell)
        .show_apply_button(true)
        .build();
    {
        let set = set.clone();
        shell.connect_apply(move |r| {
            set("default_shell", r.text().to_string(), |c, v| c.default_shell = v.into());
        });
    }
    session.add(&shell);
    page.add(&session);

    dialog.present(Some(parent));
    dialog.upcast()
}
