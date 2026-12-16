mod cookies;
mod innertube;
mod mpv;
mod proxy;
mod thermal;
mod ui;

use gtk4::prelude::*;
use gtk4::{gio, Application};

fn main() -> glib::ExitCode {
    let args: Vec<String> = std::env::args().collect();
    let mut initial_play: Option<String> = None;
    let mut start_fullscreen = false;
    let mut i = 1;
    while i < args.len() {
        if args[i] == "--play" && i + 1 < args.len() {
            initial_play = Some(args[i + 1].clone());
            i += 2;
        } else if args[i] == "--fullscreen" {
            start_fullscreen = true;
            i += 1;
        } else {
            i += 1;
        }
    }

    let app = Application::builder()
        .application_id("com.aharthi.AuraTube")
        .flags(gio::ApplicationFlags::NON_UNIQUE)
        .build();

    let play_clone = initial_play.clone();
    app.connect_activate(move |app| {
        ui::build_ui(app, play_clone.clone(), start_fullscreen);
    });

    app.run_with_args::<&str>(&[])
}
