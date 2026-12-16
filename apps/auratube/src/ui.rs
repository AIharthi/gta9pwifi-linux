use crate::cookies::CookieStore;
use crate::innertube::{
    AccountInfo, FeedPage, FeedTab, InnerTubeClient, StreamQuality, VideoDetails, VideoItem,
};
use crate::mpv::{current_fbo, MpvPlayer};
use crate::thermal::read_soc_temp_c;
use gdk4::Texture;
use glib::clone;
use gtk4::prelude::*;
use gtk4::{
    Align, Application, ApplicationWindow, Box as GtkBox, Button, ContentFit, CssProvider,
    FlowBox, GestureClick, GLArea, Label, Orientation, Overlay, Picture, Popover, ProgressBar,
    Scale, ScrolledWindow, SearchEntry, SelectionMode, Spinner, Stack, StackTransitionType,
};
use std::cell::{Cell, RefCell};
use std::collections::{HashMap, VecDeque};
use std::process::Command;
use std::rc::Rc;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::time::{Duration, Instant};

const STYLE_CSS: &str = include_str!("style.css");
const MAX_THUMB_CACHE: usize = 120;

struct ThumbJob {
    gen: u64,
    url: String,
    pic: glib::SendWeakRef<Picture>,
}

enum UiEvent {
    ThumbLoaded {
        url: String,
        bytes: Vec<u8>,
        pic: glib::SendWeakRef<Picture>,
    },
    Account(AccountInfo),
    FeedLoaded {
        gen: u64,
        res: Result<FeedPage, String>,
        append: bool,
        search_query: Option<String>,
    },
    StreamsResolved {
        video_id: String,
        res: Result<Vec<StreamQuality>, String>,
    },
    NextLoaded {
        video_id: String,
        details: VideoDetails,
    },
    Liked(bool),
    Subscribed(bool),
    AuthFinished,
}

struct ThumbCache {
    map: HashMap<String, Texture>,
    order: VecDeque<String>,
}

impl ThumbCache {
    fn new() -> Self {
        Self {
            map: HashMap::new(),
            order: VecDeque::new(),
        }
    }

    fn get(&self, url: &str) -> Option<Texture> {
        self.map.get(url).cloned()
    }

    fn insert(&mut self, url: String, tex: Texture) {
        if self.map.contains_key(&url) {
            return;
        }
        if self.order.len() >= MAX_THUMB_CACHE {
            if let Some(old) = self.order.pop_front() {
                self.map.remove(&old);
            }
        }
        self.order.push_back(url.clone());
        self.map.insert(url, tex);
    }
}

struct AppState {
    client: InnerTubeClient,
    cookies: RefCell<CookieStore>,
    account: RefCell<AccountInfo>,
    active_tab: Cell<FeedTab>,
    feed_gen: Arc<AtomicU64>,
    continuation: RefCell<Option<String>>,
    thumb_cache: RefCell<ThumbCache>,
    thumb_tx: mpsc::Sender<ThumbJob>,
    ui_tx: mpsc::Sender<UiEvent>,
    cool_mode: Cell<bool>,
    fullscreen: Cell<bool>,
    drawer_open: Cell<bool>,
    hud_visible: Cell<bool>,
    hud_gen: Cell<u64>,
    sleep_end: Cell<Option<Instant>>,
    scrubbing: Cell<bool>,
    current_video_id: RefCell<Option<String>>,
    current_channel_id: RefCell<Option<String>>,
    liked: Cell<bool>,
    subscribed: Cell<bool>,
    qualities: RefCell<Vec<StreamQuality>>,
    quality_idx: Cell<usize>,
    speed_idx: Cell<usize>,
    mpv: Arc<MpvPlayer>,
}

pub fn build_ui(app: &Application, initial_play: Option<String>, start_fullscreen: bool) {
    let provider = CssProvider::new();
    provider.load_from_string(STYLE_CSS);
    if let Some(display) = gdk4::Display::default() {
        gtk4::style_context_add_provider_for_display(
            &display,
            &provider,
            gtk4::STYLE_PROVIDER_PRIORITY_APPLICATION,
        );
    }

    let mpv = Arc::new(MpvPlayer::new().expect("Failed to initialize libmpv"));
    let client = InnerTubeClient::new();
    let cookies = CookieStore::load();
    let feed_gen = Arc::new(AtomicU64::new(1));
    let (ui_tx, ui_rx) = mpsc::channel::<UiEvent>();

    // Bounded 6-worker thumbnail pool
    let (thumb_tx, thumb_rx) = mpsc::channel::<ThumbJob>();
    let thumb_rx = Arc::new(Mutex::new(thumb_rx));
    for _ in 0..6 {
        let rx = Arc::clone(&thumb_rx);
        let c = client.clone();
        let fg = Arc::clone(&feed_gen);
        let utx = ui_tx.clone();
        std::thread::spawn(move || loop {
            let job = {
                let guard = rx.lock().unwrap();
                guard.recv()
            };
            let Ok(job) = job else {
                break;
            };
            if job.gen != fg.load(Ordering::Relaxed) {
                continue;
            }
            let bytes = match c.http_get_bytes(&job.url) {
                Ok(b) => b,
                Err(e) => {
                    eprintln!("thumb GET error ({}): {e}", job.url);
                    continue;
                }
            };
            if job.gen != fg.load(Ordering::Relaxed) {
                continue;
            }
            let _ = utx.send(UiEvent::ThumbLoaded {
                url: job.url,
                bytes,
                pic: job.pic,
            });
        });
    }

    let state = Rc::new(AppState {
        client: client.clone(),
        cookies: RefCell::new(cookies),
        account: RefCell::new(AccountInfo::default()),
        active_tab: Cell::new(FeedTab::Home),
        feed_gen,
        continuation: RefCell::new(None),
        thumb_cache: RefCell::new(ThumbCache::new()),
        thumb_tx,
        ui_tx: ui_tx.clone(),
        cool_mode: Cell::new(true),
        fullscreen: Cell::new(false),
        drawer_open: Cell::new(true),
        hud_visible: Cell::new(true),
        hud_gen: Cell::new(0),
        sleep_end: Cell::new(None),
        scrubbing: Cell::new(false),
        current_video_id: RefCell::new(None),
        current_channel_id: RefCell::new(None),
        liked: Cell::new(false),
        subscribed: Cell::new(false),
        qualities: RefCell::new(Vec::new()),
        quality_idx: Cell::new(0),
        speed_idx: Cell::new(0),
        mpv: Arc::clone(&mpv),
    });

    let win = ApplicationWindow::builder()
        .application(app)
        .title("AuraTube")
        .default_width(1280)
        .default_height(800)
        .build();
    win.add_css_class("aura-root");

    let root = GtkBox::new(Orientation::Horizontal, 0);
    win.set_child(Some(&root));

    // === LEFT FLOATING DOCK ===
    let dock = GtkBox::new(Orientation::Vertical, 8);
    dock.add_css_class("aura-dock");
    dock.set_width_request(84);

    let brand = Label::new(Some("▶"));
    brand.add_css_class("aura-brand");
    brand.set_halign(Align::Center);
    dock.append(&brand);

    let btn_home = make_dock_button("⌂", "Home", true);
    let btn_subs = make_dock_button("☰", "Subs", false);
    let btn_hist = make_dock_button("◷", "History", false);
    let btn_liked = make_dock_button("♥", "Liked", false);
    let btn_music = make_dock_button("♫", "Music", false);

    dock.append(&btn_home);
    dock.append(&btn_subs);
    dock.append(&btn_hist);
    dock.append(&btn_liked);
    dock.append(&btn_music);

    let spacer = GtkBox::new(Orientation::Vertical, 0);
    spacer.set_vexpand(true);
    dock.append(&spacer);

    let sleep_btn = Button::with_label("☾ Sleep");
    sleep_btn.add_css_class("sleep-pill");
    dock.append(&sleep_btn);

    let account_btn = Button::with_label("Sign In");
    account_btn.add_css_class("account-pill");
    dock.append(&account_btn);

    let thermal_btn = Button::with_label(&format!("❄ {}°C", read_soc_temp_c()));
    thermal_btn.add_css_class("thermal-pill");
    dock.append(&thermal_btn);

    root.append(&dock);

    // Sleep Timer Popover
    let sleep_pop = Popover::new();
    sleep_pop.set_parent(&sleep_btn);
    let sleep_box = GtkBox::new(Orientation::Vertical, 8);
    sleep_box.set_margin_start(12);
    sleep_box.set_margin_end(12);
    sleep_box.set_margin_top(12);
    sleep_box.set_margin_bottom(12);
    let sleep_status_lbl = Label::new(Some("Auto power-off timer"));
    sleep_status_lbl.add_css_class("card-title");
    sleep_box.append(&sleep_status_lbl);

    let sleep_grid = GtkBox::new(Orientation::Horizontal, 6);
    let mut sleep_preset_btns: Vec<(u64, Button)> = Vec::new();
    for mins in [15u64, 30, 45, 60, 90] {
        let b = Button::with_label(&format!("{mins}m"));
        b.add_css_class("pill-btn");
        sleep_grid.append(&b);
        sleep_preset_btns.push((mins, b));
    }
    sleep_box.append(&sleep_grid);

    let sleep_cancel_btn = Button::with_label("Cancel Timer");
    sleep_cancel_btn.add_css_class("pill-btn");
    sleep_cancel_btn.set_visible(false);
    sleep_box.append(&sleep_cancel_btn);
    sleep_pop.set_child(Some(&sleep_box));

    // Account Popover
    let acc_pop = Popover::new();
    acc_pop.set_parent(&account_btn);
    let acc_box = GtkBox::new(Orientation::Vertical, 10);
    acc_box.set_margin_start(12);
    acc_box.set_margin_end(12);
    acc_box.set_margin_top(12);
    acc_box.set_margin_bottom(12);
    let acc_status_lbl = Label::new(Some("Not signed in"));
    let acc_signin_btn = Button::with_label("Sign In / Switch Google Account");
    acc_signin_btn.add_css_class("pill-btn");
    acc_signin_btn.add_css_class("pill-btn-primary");
    let acc_signout_btn = Button::with_label("Sign Out");
    acc_signout_btn.add_css_class("pill-btn");
    acc_box.append(&acc_status_lbl);
    acc_box.append(&acc_signin_btn);
    acc_box.append(&acc_signout_btn);
    acc_pop.set_child(Some(&acc_box));

    // === MAIN STACK (Browse <-> Theatre Player) ===
    let stack = Stack::new();
    stack.set_transition_type(StackTransitionType::Crossfade);
    stack.set_transition_duration(180);
    stack.set_hexpand(true);
    stack.set_vexpand(true);
    root.append(&stack);

    // --- BROWSE VIEW ---
    let browse_box = GtkBox::new(Orientation::Vertical, 8);
    let header = GtkBox::new(Orientation::Horizontal, 10);
    header.add_css_class("browse-header");

    let search_entry = SearchEntry::new();
    search_entry.set_placeholder_text(Some("Search YouTube..."));
    search_entry.set_hexpand(true);
    search_entry.add_css_class("aura-search");

    let search_btn = Button::with_label("Search");
    search_btn.add_css_class("pill-btn");
    search_btn.add_css_class("pill-btn-primary");

    let refresh_btn = Button::with_label("↻");
    refresh_btn.add_css_class("pill-btn");

    let browse_spinner = Spinner::new();
    browse_spinner.set_visible(false);

    header.append(&search_entry);
    header.append(&search_btn);
    header.append(&refresh_btn);
    header.append(&browse_spinner);
    browse_box.append(&header);

    // Category filter chips
    let chips_row = GtkBox::new(Orientation::Horizontal, 8);
    chips_row.set_margin_start(14);
    chips_row.set_margin_end(14);
    chips_row.set_margin_bottom(4);
    let chip_names = ["All", "Gaming", "Music", "Tech", "Podcasts", "Arabic"];
    let mut chip_btns: Vec<Button> = Vec::new();
    for (idx, name) in chip_names.iter().enumerate() {
        let b = Button::with_label(name);
        b.add_css_class("chip-btn");
        if idx == 0 {
            b.add_css_class("chip-btn-active");
        }
        chips_row.append(&b);
        chip_btns.push(b);
    }
    browse_box.append(&chips_row);

    let feed_status = Label::new(Some("Loading feed..."));
    feed_status.add_css_class("card-meta");
    feed_status.set_halign(Align::Start);
    feed_status.set_margin_start(16);
    browse_box.append(&feed_status);

    let browse_scroll = ScrolledWindow::new();
    browse_scroll.set_vexpand(true);
    browse_scroll.set_hexpand(true);

    let flow_container = GtkBox::new(Orientation::Vertical, 12);
    flow_container.set_margin_start(12);
    flow_container.set_margin_end(12);
    flow_container.set_margin_bottom(18);

    let flow = FlowBox::new();
    flow.set_valign(Align::Start);
    flow.set_min_children_per_line(2);
    flow.set_max_children_per_line(3);
    flow.set_column_spacing(12);
    flow.set_row_spacing(12);
    flow.set_homogeneous(true);
    flow.set_selection_mode(SelectionMode::None);

    let load_more_btn = Button::with_label("Load More Videos");
    load_more_btn.add_css_class("pill-btn");
    load_more_btn.set_halign(Align::Center);
    load_more_btn.set_visible(false);

    flow_container.append(&flow);
    flow_container.append(&load_more_btn);
    browse_scroll.set_child(Some(&flow_container));
    browse_box.append(&browse_scroll);

    stack.add_named(&browse_box, Some("browse"));

    // --- THEATRE PLAYER VIEW ---
    let player_root = GtkBox::new(Orientation::Horizontal, 0);
    let stage_overlay = Overlay::new();
    stage_overlay.add_css_class("player-stage");
    stage_overlay.set_hexpand(true);
    stage_overlay.set_vexpand(true);
    stage_overlay.set_size_request(640, -1);

    let gl_area = GLArea::new();
    gl_area.set_allowed_apis(gdk4::GLAPI::GLES);
    gl_area.set_hexpand(true);
    gl_area.set_vexpand(true);
    gl_area.set_auto_render(false);
    stage_overlay.set_child(Some(&gl_area));

    {
        let mpv_realize = Arc::clone(&mpv);
        gl_area.connect_realize(move |area| {
            area.make_current();
            if let Some(err) = area.error() {
                eprintln!("GLArea realize error: {err}");
                return;
            }
            let weak_area: glib::SendWeakRef<GLArea> = area.downgrade().into();
            if let Err(e) = mpv_realize.init_gl_render(move || {
                let weak = weak_area.clone();
                glib::MainContext::default().invoke(move || {
                    if let Some(a) = weak.upgrade() {
                        a.queue_render();
                    }
                });
            }) {
                eprintln!("mpv init_gl_render error: {e}");
            } else {
                area.queue_render();
            }
        });

        let mpv_render = Arc::clone(&mpv);
        gl_area.connect_render(move |area, _ctx| {
            let scale = area.scale_factor();
            let w = area.width() * scale;
            let h = area.height() * scale;
            mpv_render.render(current_fbo(), w, h);
            glib::Propagation::Stop
        });

        let mpv_unrealize = Arc::clone(&mpv);
        gl_area.connect_unrealize(move |area| {
            area.make_current();
            mpv_unrealize.free_render();
        });
    }

    let player_spinner = Spinner::new();
    player_spinner.set_size_request(48, 48);
    player_spinner.set_halign(Align::Center);
    player_spinner.set_valign(Align::Center);
    player_spinner.set_visible(false);
    stage_overlay.add_overlay(&player_spinner);

    // Floating Touch HUD
    let hud_box = GtkBox::new(Orientation::Vertical, 0);
    hud_box.set_hexpand(true);
    hud_box.set_vexpand(true);

    let hud_top = GtkBox::new(Orientation::Horizontal, 8);
    hud_top.add_css_class("hud-bar");
    let back_btn = Button::with_label("← Back");
    back_btn.add_css_class("hud-btn");
    let hud_title = Label::new(Some(""));
    hud_title.set_hexpand(true);
    hud_title.set_halign(Align::Start);
    hud_title.set_ellipsize(gtk4::pango::EllipsizeMode::End);
    let quality_btn = Button::with_label("720p");
    quality_btn.add_css_class("hud-btn");
    let speed_btn = Button::with_label("1.0x");
    speed_btn.add_css_class("hud-btn");
    let hud_thermal_lbl = Label::new(Some(&format!("❄ {}°C", read_soc_temp_c())));
    hud_thermal_lbl.add_css_class("thermal-pill");
    let hud_sleep_lbl = Label::new(Some(""));
    hud_sleep_lbl.add_css_class("sleep-pill");
    hud_sleep_lbl.add_css_class("sleep-pill-active");
    hud_sleep_lbl.set_visible(false);
    let drawer_btn = Button::with_label("❯");
    drawer_btn.add_css_class("hud-btn");
    let fs_btn = Button::with_label("⛶");
    fs_btn.add_css_class("hud-btn");

    hud_top.append(&back_btn);
    hud_top.append(&hud_title);
    hud_top.append(&quality_btn);
    hud_top.append(&speed_btn);
    hud_top.append(&hud_sleep_lbl);
    hud_top.append(&hud_thermal_lbl);
    hud_top.append(&drawer_btn);
    hud_top.append(&fs_btn);

    let hud_center = GtkBox::new(Orientation::Horizontal, 24);
    hud_center.set_halign(Align::Center);
    hud_center.set_valign(Align::Center);
    hud_center.set_vexpand(true);
    let rew_btn = Button::with_label("⏪ 10s");
    rew_btn.add_css_class("hud-seek-btn");
    let play_pause_btn = Button::with_label("❚❚");
    play_pause_btn.add_css_class("hud-play-btn");
    let fwd_btn = Button::with_label("10s ⏩");
    fwd_btn.add_css_class("hud-seek-btn");
    hud_center.append(&rew_btn);
    hud_center.append(&play_pause_btn);
    hud_center.append(&fwd_btn);

    let hud_bottom = GtkBox::new(Orientation::Horizontal, 12);
    hud_bottom.add_css_class("hud-bar");
    let time_lbl = Label::new(Some("0:00 / 0:00"));
    time_lbl.add_css_class("card-meta");
    let seek_scale = Scale::with_range(Orientation::Horizontal, 0.0, 100.0, 1.0);
    seek_scale.set_hexpand(true);
    seek_scale.set_draw_value(false);
    seek_scale.add_css_class("hud-scale");
    hud_bottom.append(&seek_scale);
    hud_bottom.append(&time_lbl);

    hud_box.append(&hud_top);
    hud_box.append(&hud_center);
    hud_box.append(&hud_bottom);
    stage_overlay.add_overlay(&hud_box);

    player_root.append(&stage_overlay);

    // Right Drawer (Info + Like/Sub + Up Next)
    let drawer = GtkBox::new(Orientation::Vertical, 10);
    drawer.add_css_class("player-drawer");
    drawer.set_width_request(290);
    drawer.set_hexpand(false);
    drawer.set_halign(Align::End);

    let drawer_title = Label::new(Some(""));
    drawer_title.add_css_class("card-title");
    drawer_title.set_wrap(true);
    drawer_title.set_wrap_mode(gtk4::pango::WrapMode::WordChar);
    drawer_title.set_lines(3);
    drawer_title.set_width_chars(1);
    drawer_title.set_max_width_chars(24);
    drawer_title.set_ellipsize(gtk4::pango::EllipsizeMode::End);
    drawer_title.set_halign(Align::Fill);
    drawer_title.set_xalign(0.0);

    let drawer_meta = Label::new(Some(""));
    drawer_meta.add_css_class("card-meta");
    drawer_meta.set_wrap(true);
    drawer_meta.set_wrap_mode(gtk4::pango::WrapMode::WordChar);
    drawer_meta.set_lines(2);
    drawer_meta.set_width_chars(1);
    drawer_meta.set_max_width_chars(26);
    drawer_meta.set_ellipsize(gtk4::pango::EllipsizeMode::End);
    drawer_meta.set_halign(Align::Fill);
    drawer_meta.set_xalign(0.0);

    let action_row = GtkBox::new(Orientation::Horizontal, 8);
    action_row.set_homogeneous(true);
    let like_btn = Button::with_label("♥ Like");
    like_btn.add_css_class("pill-btn");
    like_btn.add_css_class("drawer-action-btn");
    like_btn.set_hexpand(true);
    let sub_btn = Button::with_label("+ Subscribe");
    sub_btn.add_css_class("pill-btn");
    sub_btn.add_css_class("drawer-action-btn");
    sub_btn.set_hexpand(true);
    action_row.append(&like_btn);
    action_row.append(&sub_btn);

    let upnext_hdr = Label::new(Some("Up Next"));
    upnext_hdr.add_css_class("card-title");
    upnext_hdr.set_halign(Align::Start);

    let upnext_scroll = ScrolledWindow::new();
    upnext_scroll.set_hscrollbar_policy(gtk4::PolicyType::External);
    upnext_scroll.set_propagate_natural_width(false);
    upnext_scroll.set_vexpand(true);
    let upnext_list = GtkBox::new(Orientation::Vertical, 8);
    upnext_scroll.set_child(Some(&upnext_list));

    drawer.append(&drawer_title);
    drawer.append(&drawer_meta);
    drawer.append(&action_row);
    drawer.append(&upnext_hdr);
    drawer.append(&upnext_scroll);

    player_root.append(&drawer);
    stack.add_named(&player_root, Some("player"));

    let schedule_hud_autohide: Rc<dyn Fn()> = {
        let st = Rc::clone(&state);
        let hb = hud_box.clone();
        let stack_w = stack.clone();
        Rc::new(move || {
            let g = st.hud_gen.get().wrapping_add(1);
            st.hud_gen.set(g);
            let st_c = Rc::clone(&st);
            let hb_c = hb.clone();
            let stack_c = stack_w.clone();
            glib::timeout_add_local_once(Duration::from_secs(3), move || {
                if st_c.hud_gen.get() == g
                    && stack_c.visible_child_name().as_deref() == Some("player")
                    && !st_c.mpv.is_paused()
                    && !st_c.scrubbing.get()
                {
                    st_c.hud_visible.set(false);
                    hb_c.set_visible(false);
                }
            });
        })
    };

    let tap = GestureClick::new();
    tap.set_button(1);
    tap.connect_released(clone!(
        #[strong]
        state,
        #[strong]
        schedule_hud_autohide,
        #[weak]
        stage_overlay,
        #[weak]
        hud_box,
        #[weak]
        hud_top,
        #[weak]
        hud_bottom,
        move |_, _, x, y| {
            if state.hud_visible.get() {
                if let Some(picked) = stage_overlay.pick(x, y, gtk4::PickFlags::DEFAULT) {
                    if is_hud_control(
                        &picked,
                        hud_top.upcast_ref::<gtk4::Widget>(),
                        hud_bottom.upcast_ref::<gtk4::Widget>(),
                    ) {
                        schedule_hud_autohide();
                        return;
                    }
                }
                let g = state.hud_gen.get().wrapping_add(1);
                state.hud_gen.set(g);
                state.hud_visible.set(false);
                hud_box.set_visible(false);
            } else {
                state.hud_visible.set(true);
                hud_box.set_visible(true);
                schedule_hud_autohide();
            }
        }
    ));
    stage_overlay.add_controller(tap);

    // === CORE UI ACTIONS ===
    let refresh_account_ui: Rc<dyn Fn()> = {
        let st = Rc::clone(&state);
        Rc::new(move || {
            let ck = st.cookies.borrow().clone();
            let c = st.client.clone();
            let tx = st.ui_tx.clone();
            std::thread::spawn(move || {
                let info = c.fetch_account_info(&ck);
                let _ = tx.send(UiEvent::Account(info));
            });
        })
    };

    let play_video_slot: Rc<RefCell<Option<Rc<dyn Fn(VideoItem)>>>> = Rc::new(RefCell::new(None));
    let play_video: Rc<dyn Fn(VideoItem)>;
    {
        let st = Rc::clone(&state);
        let stack_w = stack.clone();
        let p_spin = player_spinner.clone();
        let h_title = hud_title.clone();
        let d_title = drawer_title.clone();
        let d_meta = drawer_meta.clone();
        let u_list = upnext_list.clone();
        let l_btn = like_btn.clone();
        let s_btn = sub_btn.clone();
        let hb = hud_box.clone();

        let pv: Rc<dyn Fn(VideoItem)> = Rc::new(move |item: VideoItem| {
            let vid = item.video_id.clone();
            *st.current_video_id.borrow_mut() = Some(vid.clone());
            *st.current_channel_id.borrow_mut() = item.channel_id.clone();
            st.liked.set(false);
            st.subscribed.set(false);
            l_btn.set_label("♥ Like");
            l_btn.remove_css_class("pill-btn-primary");
            s_btn.set_label("+ Subscribe");
            s_btn.remove_css_class("pill-btn-primary");
            st.hud_visible.set(true);
            hb.set_visible(true);

            h_title.set_text(&item.title);
            d_title.set_text(&item.title);
            d_meta.set_text(&format!("{}  •  {}", item.channel, item.views));
            p_spin.set_visible(true);
            p_spin.start();

            while let Some(ch) = u_list.first_child() {
                u_list.remove(&ch);
            }
            stack_w.set_visible_child_name("player");

            let ck = st.cookies.borrow().clone();
            let c1 = st.client.clone();
            let tx1 = st.ui_tx.clone();
            let vid1 = vid.clone();
            std::thread::spawn(move || {
                let res = c1.resolve_streams(&vid1, &ck);
                let _ = tx1.send(UiEvent::StreamsResolved { video_id: vid1, res });
            });

            let ck2 = st.cookies.borrow().clone();
            let c2 = st.client.clone();
            let tx2 = st.ui_tx.clone();
            std::thread::spawn(move || {
                if let Ok(details) = c2.fetch_next(&vid, &ck2) {
                    let _ = tx2.send(UiEvent::NextLoaded {
                        video_id: vid,
                        details,
                    });
                }
            });
        });
        *play_video_slot.borrow_mut() = Some(Rc::clone(&pv));
        play_video = pv;
    }

    let load_items_into_flow: Rc<dyn Fn(Vec<VideoItem>, bool)> = {
        let st = Rc::clone(&state);
        let fl = flow.clone();
        let pv = Rc::clone(&play_video);
        Rc::new(move |items: Vec<VideoItem>, append: bool| {
            if !append {
                while let Some(ch) = fl.first_child() {
                    fl.remove(&ch);
                }
            }
            let gen = st.feed_gen.load(Ordering::Relaxed);
            for item in items {
                let card_btn = Button::new();
                card_btn.add_css_class("video-card");

                let vbox = GtkBox::new(Orientation::Vertical, 6);
                let ov = Overlay::new();
                let pic = Picture::new();
                pic.set_size_request(280, 158);
                pic.set_content_fit(ContentFit::Cover);
                pic.add_css_class("thumb-frame");

                if let Some(tex) = st.thumb_cache.borrow().get(&item.thumb_url) {
                    pic.set_paintable(Some(&tex));
                } else {
                    let _ = st.thumb_tx.send(ThumbJob {
                        gen,
                        url: item.thumb_url.clone(),
                        pic: pic.downgrade().into(),
                    });
                }
                ov.set_child(Some(&pic));

                if !item.duration.is_empty() {
                    let dur = Label::new(Some(&item.duration));
                    dur.add_css_class("duration-badge");
                    dur.set_halign(Align::End);
                    dur.set_valign(Align::End);
                    ov.add_overlay(&dur);
                }

                if let Some(pct) = item.progress_pct {
                    let pb = ProgressBar::new();
                    pb.set_fraction((pct as f64) / 100.0);
                    pb.add_css_class("watched-bar");
                    pb.set_valign(Align::End);
                    ov.add_overlay(&pb);
                }

                let title = Label::new(Some(&item.title));
                title.add_css_class("card-title");
                title.set_lines(2);
                title.set_wrap(true);
                title.set_xalign(0.0);
                title.set_ellipsize(gtk4::pango::EllipsizeMode::End);

                let meta_txt = if item.views.is_empty() {
                    item.channel.clone()
                } else if item.published.is_empty() {
                    format!("{}  •  {}", item.channel, item.views)
                } else {
                    format!("{}  •  {}  •  {}", item.channel, item.views, item.published)
                };
                let meta = Label::new(Some(&meta_txt));
                meta.add_css_class("card-meta");
                meta.set_xalign(0.0);
                meta.set_ellipsize(gtk4::pango::EllipsizeMode::End);

                vbox.append(&ov);
                vbox.append(&title);
                vbox.append(&meta);
                card_btn.set_child(Some(&vbox));

                let item_c = item.clone();
                let pv_c = Rc::clone(&pv);
                card_btn.connect_clicked(move |_| {
                    pv_c(item_c.clone());
                });
                fl.insert(&card_btn, -1);
            }
        })
    };

    let fetch_tab_feed: Rc<dyn Fn(FeedTab)> = {
        let st = Rc::clone(&state);
        let spin = browse_spinner.clone();
        let fstatus = feed_status.clone();
        let lm_btn = load_more_btn.clone();
        let stack_w = stack.clone();
        Rc::new(move |tab: FeedTab| {
            st.active_tab.set(tab);
            stack_w.set_visible_child_name("browse");
            let gen = st.feed_gen.fetch_add(1, Ordering::Relaxed) + 1;
            spin.set_visible(true);
            spin.start();
            lm_btn.set_visible(false);
            fstatus.set_text("Loading...");

            let ck = st.cookies.borrow().clone();
            let c = st.client.clone();
            let tx = st.ui_tx.clone();
            std::thread::spawn(move || {
                let res = c.fetch_feed(tab, &ck);
                let _ = tx.send(UiEvent::FeedLoaded {
                    gen,
                    res,
                    append: false,
                    search_query: None,
                });
            });
        })
    };

    let run_search: Rc<dyn Fn(String)> = {
        let st = Rc::clone(&state);
        let spin = browse_spinner.clone();
        let fstatus = feed_status.clone();
        let lm_btn = load_more_btn.clone();
        let stack_w = stack.clone();
        Rc::new(move |q: String| {
            let q = q.trim().to_string();
            if q.is_empty() {
                return;
            }
            stack_w.set_visible_child_name("browse");
            let gen = st.feed_gen.fetch_add(1, Ordering::Relaxed) + 1;
            spin.set_visible(true);
            spin.start();
            lm_btn.set_visible(false);
            fstatus.set_text(&format!("Searching \"{q}\"..."));

            let ck = st.cookies.borrow().clone();
            let c = st.client.clone();
            let tx = st.ui_tx.clone();
            std::thread::spawn(move || {
                let res = c.search(&q, &ck);
                let _ = tx.send(UiEvent::FeedLoaded {
                    gen,
                    res,
                    append: false,
                    search_query: Some(q),
                });
            });
        })
    };

    // === DRAIN BACKGROUND UI EVENTS ON MAIN THREAD ===
    {
        let st = Rc::clone(&state);
        let acc_btn = account_btn.clone();
        let acc_lbl = acc_status_lbl.clone();
        let signout_b = acc_signout_btn.clone();
        let b_spin = browse_spinner.clone();
        let f_status = feed_status.clone();
        let lm_btn = load_more_btn.clone();
        let ld_flow = Rc::clone(&load_items_into_flow);
        let p_spin = player_spinner.clone();
        let q_btn = quality_btn.clone();
        let h_title = hud_title.clone();
        let d_title = drawer_title.clone();
        let d_meta = drawer_meta.clone();
        let u_list = upnext_list.clone();
        let pv_slot = Rc::clone(&play_video_slot);
        let l_btn = like_btn.clone();
        let s_btn = sub_btn.clone();
        let ra_ui = Rc::clone(&refresh_account_ui);
        let ft_feed = Rc::clone(&fetch_tab_feed);
        let sched_hud = Rc::clone(&schedule_hud_autohide);

        glib::timeout_add_local(Duration::from_millis(20), move || {
            while let Ok(ev) = ui_rx.try_recv() {
                match ev {
                    UiEvent::ThumbLoaded { url, bytes, pic } => {
                        if let Some(tex) = decode_texture(&bytes) {
                            st.thumb_cache.borrow_mut().insert(url, tex.clone());
                            if let Some(p) = pic.upgrade() {
                                p.set_paintable(Some(&tex));
                            }
                        }
                    }
                    UiEvent::Account(info) => {
                        if info.signed_in {
                            let short = if !info.handle.is_empty() {
                                info.handle.clone()
                            } else {
                                info.name.clone()
                            };
                            acc_btn.set_label(&short);
                            acc_btn.add_css_class("account-pill-signed");
                            acc_lbl.set_text(&format!("Signed in: {} {}", info.name, info.handle));
                            signout_b.set_visible(true);
                        } else {
                            acc_btn.set_label("Sign In");
                            acc_btn.remove_css_class("account-pill-signed");
                            acc_lbl.set_text("Not signed in");
                            signout_b.set_visible(false);
                        }
                        *st.account.borrow_mut() = info;
                    }
                    UiEvent::FeedLoaded {
                        gen,
                        res,
                        append,
                        search_query,
                    } => {
                        if gen != st.feed_gen.load(Ordering::Relaxed) {
                            continue;
                        }
                        b_spin.stop();
                        b_spin.set_visible(false);
                        match res {
                            Ok(page) => {
                                let count = page.items.len();
                                *st.continuation.borrow_mut() = page.continuation.clone();
                                lm_btn.set_visible(page.continuation.is_some());
                                if let Some(q) = search_query {
                                    f_status.set_text(&format!("{count} results for \"{q}\""));
                                } else if !append {
                                    f_status.set_text(&format!("{count} videos"));
                                }
                                ld_flow(page.items, append);
                            }
                            Err(e) => {
                                eprintln!("fetch_feed error: {e}");
                                f_status.set_text(&format!("Failed: {e}"));
                            }
                        }
                    }
                    UiEvent::StreamsResolved { video_id, res } => {
                        if st.current_video_id.borrow().as_deref() != Some(&video_id) {
                            continue;
                        }
                        p_spin.stop();
                        p_spin.set_visible(false);
                        match res {
                            Ok(quals) if !quals.is_empty() => {
                                let target_h = if st.cool_mode.get() { 720 } else { 1080 };
                                let idx = quals
                                    .iter()
                                    .position(|q| q.height <= target_h)
                                    .unwrap_or(0);
                                q_btn.set_label(&quals[idx].label);
                                st.mpv.set_cool_mode(st.cool_mode.get());
                                st.mpv.load_stream(&quals[idx], 0.0);
                                st.quality_idx.set(idx);
                                *st.qualities.borrow_mut() = quals;
                                sched_hud();
                            }
                            Ok(_) => {
                                h_title.set_text("No playable stream found");
                            }
                            Err(e) => {
                                h_title.set_text(&format!("Error: {e}"));
                            }
                        }
                    }
                    UiEvent::NextLoaded { video_id, details } => {
                        if st.current_video_id.borrow().as_deref() != Some(&video_id) {
                            continue;
                        }
                        if !details.title.is_empty() {
                            h_title.set_text(&details.title);
                            d_title.set_text(&details.title);
                        }
                        if !details.channel.is_empty() {
                            d_meta.set_text(&format!(
                                "{}  •  {}  •  {}",
                                details.channel, details.views, details.published
                            ));
                        }
                        if details.channel_id.is_some() {
                            *st.current_channel_id.borrow_mut() = details.channel_id;
                        }
                        for rel in details.related.into_iter().take(15) {
                            let row_btn = Button::new();
                            row_btn.add_css_class("upnext-row");
                            let rbox = GtkBox::new(Orientation::Horizontal, 8);
                            let pic = Picture::new();
                            pic.set_size_request(96, 54);
                            pic.set_content_fit(ContentFit::Cover);
                            pic.add_css_class("thumb-frame");
                            if let Some(tex) = st.thumb_cache.borrow().get(&rel.thumb_url) {
                                pic.set_paintable(Some(&tex));
                            } else {
                                let _ = st.thumb_tx.send(ThumbJob {
                                    gen: st.feed_gen.load(Ordering::Relaxed),
                                    url: rel.thumb_url.clone(),
                                    pic: pic.downgrade().into(),
                                });
                            }
                            let tbox = GtkBox::new(Orientation::Vertical, 2);
                            tbox.set_hexpand(true);
                            let tl = Label::new(Some(&rel.title));
                            tl.add_css_class("card-title");
                            tl.set_width_chars(1);
                            tl.set_max_width_chars(16);
                            tl.set_wrap(true);
                            tl.set_wrap_mode(gtk4::pango::WrapMode::WordChar);
                            tl.set_lines(2);
                            tl.set_xalign(0.0);
                            tl.set_ellipsize(gtk4::pango::EllipsizeMode::End);
                            let ml = Label::new(Some(&format!("{} • {}", rel.channel, rel.duration)));
                            ml.add_css_class("card-meta");
                            ml.set_width_chars(1);
                            ml.set_max_width_chars(18);
                            ml.set_xalign(0.0);
                            ml.set_ellipsize(gtk4::pango::EllipsizeMode::End);
                            tbox.append(&tl);
                            tbox.append(&ml);
                            rbox.append(&pic);
                            rbox.append(&tbox);
                            row_btn.set_child(Some(&rbox));
                            let rel_c = rel.clone();
                            let pvr = Rc::clone(&pv_slot);
                            row_btn.connect_clicked(move |_| {
                                if let Some(ref f) = *pvr.borrow() {
                                    f(rel_c.clone());
                                }
                            });
                            u_list.append(&row_btn);
                        }
                    }
                    UiEvent::Liked(next) => {
                        st.liked.set(next);
                        if next {
                            l_btn.set_label("♥ Liked");
                            l_btn.add_css_class("pill-btn-primary");
                        } else {
                            l_btn.set_label("♥ Like");
                            l_btn.remove_css_class("pill-btn-primary");
                        }
                    }
                    UiEvent::Subscribed(next) => {
                        st.subscribed.set(next);
                        if next {
                            s_btn.set_label("✓ Subscribed");
                            s_btn.add_css_class("pill-btn-primary");
                        } else {
                            s_btn.set_label("+ Subscribe");
                            s_btn.remove_css_class("pill-btn-primary");
                        }
                    }
                    UiEvent::AuthFinished => {
                        *st.cookies.borrow_mut() = CookieStore::load();
                        ra_ui();
                        ft_feed(FeedTab::Home);
                    }
                }
            }
            glib::ControlFlow::Continue
        });
    }

    // === WIRE EVENTS ===
    let dock_tabs = [
        (&btn_home, FeedTab::Home),
        (&btn_subs, FeedTab::Subs),
        (&btn_hist, FeedTab::History),
        (&btn_liked, FeedTab::Liked),
        (&btn_music, FeedTab::Music),
    ];
    let dock_list: Vec<Button> = dock_tabs.iter().map(|(b, _)| (*b).clone()).collect();
    for (btn, tab) in dock_tabs {
        let dl = dock_list.clone();
        let ft = Rc::clone(&fetch_tab_feed);
        btn.connect_clicked(move |me| {
            for b in &dl {
                b.remove_css_class("dock-btn-active");
            }
            me.add_css_class("dock-btn-active");
            ft(tab);
        });
    }

    search_entry.connect_activate(clone!(
        #[strong]
        run_search,
        move |e| {
            run_search(e.text().to_string());
        }
    ));
    search_btn.connect_clicked(clone!(
        #[strong]
        run_search,
        #[weak]
        search_entry,
        move |_| {
            run_search(search_entry.text().to_string());
        }
    ));
    refresh_btn.connect_clicked(clone!(
        #[strong]
        state,
        #[strong]
        fetch_tab_feed,
        move |_| {
            fetch_tab_feed(state.active_tab.get());
        }
    ));

    for (idx, cb) in chip_btns.iter().enumerate() {
        let all_c = chip_btns.clone();
        let name = chip_names[idx].to_string();
        let ft = Rc::clone(&fetch_tab_feed);
        let rs = Rc::clone(&run_search);
        let st = Rc::clone(&state);
        cb.connect_clicked(move |me| {
            for b in &all_c {
                b.remove_css_class("chip-btn-active");
            }
            me.add_css_class("chip-btn-active");
            if name == "All" {
                ft(st.active_tab.get());
            } else {
                rs(name.clone());
            }
        });
    }

    load_more_btn.connect_clicked(clone!(
        #[strong]
        state,
        #[weak]
        browse_spinner,
        #[weak]
        load_more_btn,
        move |_| {
            let Some(tok) = state.continuation.borrow().clone() else {
                return;
            };
            let gen = state.feed_gen.load(Ordering::Relaxed);
            browse_spinner.set_visible(true);
            browse_spinner.start();
            load_more_btn.set_visible(false);
            let ck = state.cookies.borrow().clone();
            let c = state.client.clone();
            let tx = state.ui_tx.clone();
            std::thread::spawn(move || {
                let res = c.fetch_continuation(&tok, &ck);
                let _ = tx.send(UiEvent::FeedLoaded {
                    gen,
                    res,
                    append: true,
                    search_query: None,
                });
            });
        }
    ));

    account_btn.connect_clicked(clone!(
        #[weak]
        acc_pop,
        move |_| {
            acc_pop.popup();
        }
    ));
    acc_signout_btn.connect_clicked(clone!(
        #[strong]
        state,
        #[strong]
        refresh_account_ui,
        #[strong]
        fetch_tab_feed,
        #[weak]
        acc_pop,
        move |_| {
            acc_pop.popdown();
            CookieStore::sign_out();
            *state.cookies.borrow_mut() = CookieStore::load();
            refresh_account_ui();
            fetch_tab_feed(FeedTab::Home);
        }
    ));
    acc_signin_btn.connect_clicked(clone!(
        #[strong]
        state,
        #[weak]
        acc_pop,
        move |_| {
            acc_pop.popdown();
            let tx = state.ui_tx.clone();
            std::thread::spawn(move || {
                let _ = Command::new("/usr/local/bin/auratube-auth").status();
                let _ = tx.send(UiEvent::AuthFinished);
            });
        }
    ));

    thermal_btn.connect_clicked(clone!(
        #[strong]
        state,
        move |b| {
            let next = !state.cool_mode.get();
            state.cool_mode.set(next);
            state.mpv.set_cool_mode(next);
            let t = read_soc_temp_c();
            let prefix = if next { "❄" } else { "🔥" };
            b.set_label(&format!("{prefix} {t}°C"));
        }
    ));

    let set_fullscreen: Rc<dyn Fn(bool)> = {
        let st = Rc::clone(&state);
        let w = win.clone();
        let dk = dock.clone();
        let dr = drawer.clone();
        let so = stage_overlay.clone();
        let db = drawer_btn.clone();
        let fb = fs_btn.clone();
        let hb = hud_box.clone();
        let sched_hud = Rc::clone(&schedule_hud_autohide);
        Rc::new(move |fs: bool| {
            st.fullscreen.set(fs);
            if fs {
                w.fullscreen();
                so.add_css_class("player-stage-fs");
                fb.set_label("↙");
            } else {
                w.unfullscreen();
                so.remove_css_class("player-stage-fs");
                fb.set_label("⛶");
            }
            st.hud_visible.set(true);
            hb.set_visible(true);
            sched_hud();
            dk.set_visible(!fs);
            dr.set_visible(!fs && st.drawer_open.get());
            db.set_visible(!fs);
        })
    };

    drawer_btn.connect_clicked(clone!(
        #[strong]
        state,
        #[strong]
        schedule_hud_autohide,
        #[weak]
        drawer,
        move |b| {
            let next = !state.drawer_open.get();
            state.drawer_open.set(next);
            drawer.set_visible(next && !state.fullscreen.get());
            b.set_label(if next { "❯" } else { "❮" });
            schedule_hud_autohide();
        }
    ));

    back_btn.connect_clicked(clone!(
        #[strong]
        state,
        #[strong]
        set_fullscreen,
        #[weak]
        stack,
        move |_| {
            state.mpv.stop();
            set_fullscreen(false);
            stack.set_visible_child_name("browse");
        }
    ));

    play_pause_btn.connect_clicked(clone!(
        #[strong]
        state,
        #[strong]
        schedule_hud_autohide,
        move |b| {
            state.mpv.toggle_pause();
            b.set_label(if state.mpv.is_paused() { "▶" } else { "❚❚" });
            schedule_hud_autohide();
        }
    ));

    rew_btn.connect_clicked(clone!(
        #[strong]
        state,
        #[strong]
        schedule_hud_autohide,
        move |_| {
            state.mpv.seek_relative(-10.0);
            schedule_hud_autohide();
        }
    ));

    fwd_btn.connect_clicked(clone!(
        #[strong]
        state,
        #[strong]
        schedule_hud_autohide,
        move |_| {
            state.mpv.seek_relative(10.0);
            schedule_hud_autohide();
        }
    ));

    quality_btn.connect_clicked(clone!(
        #[strong]
        state,
        #[strong]
        schedule_hud_autohide,
        move |b| {
            let quals = state.qualities.borrow();
            if quals.len() <= 1 {
                return;
            }
            let next = (state.quality_idx.get() + 1) % quals.len();
            state.quality_idx.set(next);
            let pos = state.mpv.time_pos();
            b.set_label(&quals[next].label);
            state.mpv.load_stream(&quals[next], pos);
            schedule_hud_autohide();
        }
    ));

    speed_btn.connect_clicked(clone!(
        #[strong]
        state,
        #[strong]
        schedule_hud_autohide,
        move |b| {
            let speeds = [1.0, 1.25, 1.5, 2.0, 0.75];
            let next = (state.speed_idx.get() + 1) % speeds.len();
            state.speed_idx.set(next);
            let sp = speeds[next];
            state.mpv.set_speed(sp);
            b.set_label(&format!("{sp:.2}x"));
            schedule_hud_autohide();
        }
    ));

    fs_btn.connect_clicked(clone!(
        #[strong]
        state,
        #[strong]
        set_fullscreen,
        move |_| {
            set_fullscreen(!state.fullscreen.get());
        }
    ));

    sleep_btn.connect_clicked(clone!(
        #[weak]
        sleep_pop,
        move |_| {
            sleep_pop.popup();
        }
    ));

    for (mins, b) in sleep_preset_btns {
        b.connect_clicked(clone!(
            #[strong]
            state,
            #[weak]
            sleep_btn,
            #[weak]
            sleep_cancel_btn,
            #[weak]
            sleep_status_lbl,
            #[weak]
            hud_sleep_lbl,
            #[weak]
            sleep_pop,
            move |_| {
                let deadline = Instant::now() + Duration::from_secs(mins * 60);
                state.sleep_end.set(Some(deadline));
                let txt = format!("☾ {mins}m");
                sleep_btn.set_label(&txt);
                sleep_btn.add_css_class("sleep-pill-active");
                sleep_status_lbl.set_text(&format!("Powering off in {mins:02}:00"));
                sleep_cancel_btn.set_visible(true);
                hud_sleep_lbl.set_text(&txt);
                hud_sleep_lbl.set_visible(true);
                sleep_pop.popdown();
            }
        ));
    }

    sleep_cancel_btn.connect_clicked(clone!(
        #[strong]
        state,
        #[weak]
        sleep_btn,
        #[weak]
        sleep_cancel_btn,
        #[weak]
        sleep_status_lbl,
        #[weak]
        hud_sleep_lbl,
        #[weak]
        sleep_pop,
        move |_| {
            state.sleep_end.set(None);
            sleep_btn.set_label("☾ Sleep");
            sleep_btn.remove_css_class("sleep-pill-active");
            sleep_status_lbl.set_text("Auto power-off timer");
            sleep_cancel_btn.set_visible(false);
            hud_sleep_lbl.set_visible(false);
            sleep_pop.popdown();
        }
    ));

    seek_scale.connect_change_value(clone!(
        #[strong]
        state,
        #[strong]
        schedule_hud_autohide,
        move |_, _, val| {
            state.scrubbing.set(true);
            state.mpv.seek_absolute(val);
            schedule_hud_autohide();
            let st_c = Rc::clone(&state);
            let sched_c = Rc::clone(&schedule_hud_autohide);
            glib::timeout_add_local_once(Duration::from_millis(300), move || {
                st_c.scrubbing.set(false);
                sched_c();
            });
            glib::Propagation::Proceed
        }
    ));

    like_btn.connect_clicked(clone!(
        #[strong]
        state,
        move |_| {
            let Some(vid) = state.current_video_id.borrow().clone() else {
                return;
            };
            let next = !state.liked.get();
            let ck = state.cookies.borrow().clone();
            let c = state.client.clone();
            let tx = state.ui_tx.clone();
            std::thread::spawn(move || {
                if c.like_video(&vid, !next, &ck).is_ok() {
                    let _ = tx.send(UiEvent::Liked(next));
                }
            });
        }
    ));

    sub_btn.connect_clicked(clone!(
        #[strong]
        state,
        move |_| {
            let Some(cid) = state.current_channel_id.borrow().clone() else {
                return;
            };
            let next = !state.subscribed.get();
            let ck = state.cookies.borrow().clone();
            let c = state.client.clone();
            let tx = state.ui_tx.clone();
            std::thread::spawn(move || {
                if c.subscribe_channel(&cid, !next, &ck).is_ok() {
                    let _ = tx.send(UiEvent::Subscribed(next));
                }
            });
        }
    ));

    // 500ms Player scrubber + play/pause state timer
    glib::timeout_add_local(
        Duration::from_millis(500),
        clone!(
            #[strong]
            state,
            #[weak]
            seek_scale,
            #[weak]
            time_lbl,
            #[weak]
            play_pause_btn,
            #[weak]
            stack,
            #[upgrade_or]
            glib::ControlFlow::Break,
            move || {
                if stack.visible_child_name().as_deref() == Some("player") && !state.mpv.is_idle() {
                    let pos = state.mpv.time_pos();
                    let dur = state.mpv.duration();
                    if dur > 1.0 && !state.scrubbing.get() {
                        seek_scale.set_range(0.0, dur);
                        seek_scale.set_value(pos.clamp(0.0, dur));
                    }
                    time_lbl.set_text(&format!("{} / {}", fmt_time(pos), fmt_time(dur)));
                    play_pause_btn.set_label(if state.mpv.is_paused() { "▶" } else { "❚❚" });
                }
                glib::ControlFlow::Continue
            }
        ),
    );

    // 4s Thermal monitor timer
    glib::timeout_add_local(
        Duration::from_secs(4),
        clone!(
            #[strong]
            state,
            #[weak]
            thermal_btn,
            #[weak]
            hud_thermal_lbl,
            #[upgrade_or]
            glib::ControlFlow::Break,
            move || {
                let t = read_soc_temp_c();
                let prefix = if state.cool_mode.get() { "❄" } else { "🔥" };
                let txt = format!("{prefix} {t}°C");
                thermal_btn.set_label(&txt);
                hud_thermal_lbl.set_text(&txt);
                for w in [
                    thermal_btn.upcast_ref::<gtk4::Widget>(),
                    hud_thermal_lbl.upcast_ref::<gtk4::Widget>(),
                ] {
                    w.remove_css_class("thermal-warm");
                    w.remove_css_class("thermal-hot");
                    if t >= 62 {
                        w.add_css_class("thermal-hot");
                    } else if t >= 50 {
                        w.add_css_class("thermal-warm");
                    }
                }
                glib::ControlFlow::Continue
            }
        ),
    );

    // 1s Sleep timer countdown
    glib::timeout_add_local(
        Duration::from_secs(1),
        clone!(
            #[strong]
            state,
            #[weak]
            sleep_btn,
            #[weak]
            sleep_cancel_btn,
            #[weak]
            sleep_status_lbl,
            #[weak]
            hud_sleep_lbl,
            #[upgrade_or]
            glib::ControlFlow::Break,
            move || {
                if let Some(deadline) = state.sleep_end.get() {
                    let now = Instant::now();
                    if now >= deadline {
                        state.sleep_end.set(None);
                        sleep_btn.set_label("☾ Sleep");
                        sleep_btn.remove_css_class("sleep-pill-active");
                        sleep_cancel_btn.set_visible(false);
                        hud_sleep_lbl.set_visible(false);
                        state.mpv.stop();
                        if Command::new("systemctl").args(["poweroff", "-i"]).spawn().is_err() {
                            let _ = Command::new("systemctl").arg("poweroff").spawn();
                        }
                        return glib::ControlFlow::Break;
                    }
                    let rem = deadline.duration_since(now).as_secs();
                    let mins = rem / 60;
                    let secs = rem % 60;
                    let short = if rem >= 60 {
                        format!("☾ {}m", (rem + 59) / 60)
                    } else {
                        format!("☾ {rem}s")
                    };
                    sleep_btn.set_label(&short);
                    hud_sleep_lbl.set_text(&short);
                    hud_sleep_lbl.set_visible(true);
                    sleep_status_lbl.set_text(&format!("Powering off in {mins:02}:{secs:02}"));
                }
                glib::ControlFlow::Continue
            }
        ),
    );

    win.present();
    refresh_account_ui();
    if let Some(vid) = initial_play {
        play_video(VideoItem {
            video_id: vid,
            title: "Loading video...".to_string(),
            channel: String::new(),
            channel_id: None,
            views: String::new(),
            published: String::new(),
            duration: String::new(),
            thumb_url: String::new(),
            progress_pct: None,
        });
        if start_fullscreen {
            set_fullscreen(true);
        }
    } else {
        fetch_tab_feed(FeedTab::Home);
    }
}

fn make_dock_button(icon: &str, text: &str, active: bool) -> Button {
    let b = Button::new();
    b.add_css_class("dock-btn");
    if active {
        b.add_css_class("dock-btn-active");
    }
    let vbox = GtkBox::new(Orientation::Vertical, 2);
    let i_lbl = Label::new(Some(icon));
    i_lbl.add_css_class("dock-icon");
    let t_lbl = Label::new(Some(text));
    t_lbl.add_css_class("dock-label");
    vbox.append(&i_lbl);
    vbox.append(&t_lbl);
    b.set_child(Some(&vbox));
    b
}

fn decode_texture(bytes: &[u8]) -> Option<Texture> {
    let gb = glib::Bytes::from(bytes);
    match Texture::from_bytes(&gb) {
        Ok(t) => Some(t),
        Err(e) => {
            eprintln!("Texture::from_bytes error: {e}");
            None
        }
    }
}

fn is_hud_control(
    start: &gtk4::Widget,
    hud_top: &gtk4::Widget,
    hud_bottom: &gtk4::Widget,
) -> bool {
    let mut cur = Some(start.clone());
    while let Some(w) = cur {
        if &w == hud_top || &w == hud_bottom || w.is::<Button>() || w.is::<Scale>() {
            return true;
        }
        cur = w.parent();
    }
    false
}

fn fmt_time(sec: f64) -> String {
    if !sec.is_finite() || sec < 0.0 {
        return "0:00".to_string();
    }
    let s = sec as u64;
    let h = s / 3600;
    let m = (s % 3600) / 60;
    let rem = s % 60;
    if h > 0 {
        format!("{h}:{m:02}:{rem:02}")
    } else {
        format!("{m}:{rem:02}")
    }
}
