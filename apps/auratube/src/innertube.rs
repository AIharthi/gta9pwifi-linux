use crate::cookies::CookieStore;
use serde_json::{json, Value};
use std::collections::HashSet;
use std::sync::{Arc, Mutex};
use std::time::Duration;

const WEB_CLIENT_NAME: &str = "WEB";
const WEB_CLIENT_VERSION: &str = "2.20261201.01.00";
const WEB_UA: &str = "Mozilla/5.0 (X11; Linux aarch64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/134.0.0.0 Safari/537.36";

const SAFARI_UA: &str = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/17.6 Safari/605.1.15";

struct PlayerClientSpec<'a> {
    client_name: &'a str,
    client_id: &'a str,
    client_version: &'a str,
    user_agent: &'a str,
    device_make: Option<&'a str>,
    device_model: Option<&'a str>,
    os_name: Option<&'a str>,
    os_version: Option<&'a str>,
}

const IOS_PRODUCER_SPEC: PlayerClientSpec<'static> = PlayerClientSpec {
    client_name: "IOS_PRODUCER",
    client_id: "92",
    client_version: "0.147.945",
    user_agent: "com.google.ios.youtubeproducer/0.147.945 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)",
    device_make: Some("Apple"),
    device_model: Some("iPhone16,2"),
    os_name: Some("iPhone"),
    os_version: Some("18.3.2.22D82"),
};

const VISIONOS_SPEC: PlayerClientSpec<'static> = PlayerClientSpec {
    client_name: "VISIONOS",
    client_id: "101",
    client_version: "1.02",
    user_agent: "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15",
    device_make: Some("Apple"),
    device_model: Some("RealityDevice17,1"),
    os_name: Some("visionOS"),
    os_version: Some("26.5.23O471"),
};

const IOS_FALLBACK_SPEC: PlayerClientSpec<'static> = PlayerClientSpec {
    client_name: "IOS",
    client_id: "5",
    client_version: "21.26.4",
    user_agent: "com.google.ios.youtube/21.26.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)",
    device_make: Some("Apple"),
    device_model: Some("iPhone16,2"),
    os_name: Some("iPhone"),
    os_version: Some("18.3.2.22D82"),
};

const WEB_SAFARI_SPEC: PlayerClientSpec<'static> = PlayerClientSpec {
    client_name: WEB_CLIENT_NAME,
    client_id: "1",
    client_version: WEB_CLIENT_VERSION,
    user_agent: SAFARI_UA,
    device_make: None,
    device_model: None,
    os_name: None,
    os_version: None,
};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FeedTab {
    Home,
    Subs,
    History,
    Liked,
    Music,
}

#[derive(Clone, Debug)]
pub struct VideoItem {
    pub video_id: String,
    pub title: String,
    pub channel: String,
    pub channel_id: Option<String>,
    pub views: String,
    pub published: String,
    pub duration: String,
    pub thumb_url: String,
    pub progress_pct: Option<u8>,
}

#[derive(Clone, Debug)]
pub struct FeedPage {
    pub items: Vec<VideoItem>,
    pub continuation: Option<String>,
}

#[derive(Clone, Debug, Default)]
pub struct AccountInfo {
    pub signed_in: bool,
    pub name: String,
    pub handle: String,
}

#[derive(Clone, Debug)]
pub struct StreamQuality {
    pub label: String,
    pub height: u32,
    pub video_url: String,
    pub video_len: Option<u64>,
    pub audio_url: Option<String>,
    pub audio_len: Option<u64>,
    pub user_agent: String,
    #[allow(dead_code)]
    pub is_hls: bool,
}

#[derive(Clone, Debug, Default)]
pub struct VideoDetails {
    pub title: String,
    pub channel: String,
    pub channel_id: Option<String>,
    pub views: String,
    pub published: String,
    pub related: Vec<VideoItem>,
}

#[derive(Clone)]
pub struct InnerTubeClient {
    agent: ureq::Agent,
    visitor_data: Arc<Mutex<Option<String>>>,
}

impl InnerTubeClient {
    pub fn new() -> Self {
        let agent = ureq::AgentBuilder::new()
            .timeout_connect(Duration::from_secs(8))
            .timeout_read(Duration::from_secs(12))
            .build();
        Self {
            agent,
            visitor_data: Arc::new(Mutex::new(None)),
        }
    }

    fn fetch_visitor_data(&self) -> Option<String> {
        if let Some(cached) = self.visitor_data.lock().unwrap().clone() {
            return Some(cached);
        }
        let resp = self
            .agent
            .get("https://www.youtube.com/sw.js_data")
            .set("User-Agent", WEB_UA)
            .call()
            .ok()?;
        let body = resp.into_string().ok()?;
        let trimmed = body.strip_prefix(")]}'").unwrap_or(&body).trim();
        let val: Value = serde_json::from_str(trimmed).ok()?;
        let vd = val
            .pointer("/0/2/0/0/13")
            .and_then(|v| v.as_str())
            .map(|s| s.to_string())?;
        *self.visitor_data.lock().unwrap() = Some(vd.clone());
        Some(vd)
    }

    pub fn http_get_bytes(&self, url: &str) -> Result<Vec<u8>, String> {
        let resp = self
            .agent
            .get(url)
            .set("User-Agent", WEB_UA)
            .call()
            .map_err(|e| format!("GET failed: {e}"))?;
        let mut reader = resp.into_reader();
        let mut buf = Vec::with_capacity(32 * 1024);
        std::io::Read::read_to_end(&mut reader, &mut buf)
            .map_err(|e| format!("read failed: {e}"))?;
        Ok(buf)
    }

    fn web_context(&self) -> Value {
        json!({
            "client": {
                "clientName": WEB_CLIENT_NAME,
                "clientVersion": WEB_CLIENT_VERSION,
                "hl": "en",
                "gl": "US"
            }
        })
    }

    fn post_web(&self, endpoint: &str, body: Value, cookies: &CookieStore) -> Result<Value, String> {
        let url = format!("https://www.youtube.com/youtubei/v1/{endpoint}?prettyPrint=false");
        let mut req = self
            .agent
            .post(&url)
            .set("Content-Type", "application/json")
            .set("User-Agent", WEB_UA)
            .set("Origin", "https://www.youtube.com")
            .set("X-Origin", "https://www.youtube.com")
            .set("X-YouTube-Client-Name", "1")
            .set("X-YouTube-Client-Version", WEB_CLIENT_VERSION);

        if let Some(ck) = cookies.cookie_header() {
            req = req.set("Cookie", &ck);
        }
        if let Some(auth) = cookies.sapisidhash() {
            req = req.set("Authorization", &auth);
        }

        let resp = req
            .send_json(body)
            .map_err(|e| format!("InnerTube {endpoint} failed: {e}"))?;
        resp.into_json::<Value>()
            .map_err(|e| format!("JSON parse {endpoint} failed: {e}"))
    }

    pub fn fetch_account_info(&self, cookies: &CookieStore) -> AccountInfo {
        if !cookies.is_signed_in() {
            return AccountInfo::default();
        }
        let Ok(val) = self.post_web(
            "account/account_menu",
            json!({ "context": self.web_context() }),
            cookies,
        ) else {
            return AccountInfo {
                signed_in: true,
                name: "Google Account".to_string(),
                handle: "Signed In".to_string(),
            };
        };

        let mut hdrs = Vec::new();
        find_all_by_key(&val, "activeAccountHeaderRenderer", &mut hdrs);
        if let Some(h) = hdrs.first() {
            let name = h
                .pointer("/accountName/simpleText")
                .and_then(|v| v.as_str())
                .unwrap_or("Google Account")
                .to_string();
            let handle = h
                .pointer("/channelHandle/simpleText")
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .to_string();
            return AccountInfo {
                signed_in: true,
                name,
                handle,
            };
        }

        AccountInfo {
            signed_in: true,
            name: "Google Account".to_string(),
            handle: "Signed In".to_string(),
        }
    }

    pub fn fetch_feed(&self, tab: FeedTab, cookies: &CookieStore) -> Result<FeedPage, String> {
        let browse_id = match tab {
            FeedTab::Home => {
                if cookies.is_signed_in() {
                    "FEwhat_to_watch"
                } else {
                    "UC-9-kyTW8ZkZNDHQJ6FgpwQ"
                }
            }
            FeedTab::Subs => "FEsubscriptions",
            FeedTab::History => "FEhistory",
            FeedTab::Liked => "VLLL",
            FeedTab::Music => "UC-9-kyTW8ZkZNDHQJ6FgpwQ",
        };

        let val = self.post_web(
            "browse",
            json!({
                "context": self.web_context(),
                "browseId": browse_id
            }),
            cookies,
        )?;
        let mut page = extract_videos_and_continuation(&val);
        if tab == FeedTab::Home && page.items.is_empty() {
            let fallback = self.post_web(
                "browse",
                json!({
                    "context": self.web_context(),
                    "browseId": "UC-9-kyTW8ZkZNDHQJ6FgpwQ"
                }),
                cookies,
            )?;
            page = extract_videos_and_continuation(&fallback);
        }
        Ok(page)
    }

    pub fn fetch_continuation(&self, token: &str, cookies: &CookieStore) -> Result<FeedPage, String> {
        let val = self.post_web(
            "browse",
            json!({
                "context": self.web_context(),
                "continuation": token
            }),
            cookies,
        )?;
        Ok(extract_videos_and_continuation(&val))
    }

    pub fn search(&self, query: &str, cookies: &CookieStore) -> Result<FeedPage, String> {
        let val = self.post_web(
            "search",
            json!({
                "context": self.web_context(),
                "query": query
            }),
            cookies,
        )?;
        Ok(extract_videos_and_continuation(&val))
    }

    pub fn fetch_next(&self, video_id: &str, cookies: &CookieStore) -> Result<VideoDetails, String> {
        let val = self.post_web(
            "next",
            json!({
                "context": self.web_context(),
                "videoId": video_id
            }),
            cookies,
        )?;

        let mut primary = Vec::new();
        find_all_by_key(&val, "videoPrimaryInfoRenderer", &mut primary);
        let mut secondary = Vec::new();
        find_all_by_key(&val, "videoSecondaryInfoRenderer", &mut secondary);

        let title = primary
            .first()
            .and_then(|p| text_of(p.get("title")))
            .unwrap_or_default();
        let views = primary
            .first()
            .and_then(|p| {
                text_of(p.pointer("/viewCount/videoViewCountRenderer/shortViewCount"))
                    .or_else(|| text_of(p.pointer("/viewCount/videoViewCountRenderer/viewCount")))
            })
            .unwrap_or_default();
        let published = primary
            .first()
            .and_then(|p| text_of(p.get("relativeDateText").or_else(|| p.get("dateText"))))
            .unwrap_or_default();

        let owner = secondary
            .first()
            .and_then(|s| s.pointer("/owner/videoOwnerRenderer"));
        let channel = owner
            .and_then(|o| text_of(o.get("title")))
            .unwrap_or_default();
        let channel_id = owner
            .and_then(|o| o.pointer("/navigationEndpoint/browseEndpoint/browseId"))
            .and_then(|v| v.as_str())
            .map(|s| s.to_string());

        let related = extract_videos_and_continuation(&val)
            .items
            .into_iter()
            .filter(|v| v.video_id != video_id)
            .collect();

        Ok(VideoDetails {
            title,
            channel,
            channel_id,
            views,
            published,
            related,
        })
    }

    pub fn like_video(
        &self,
        video_id: &str,
        remove: bool,
        cookies: &CookieStore,
    ) -> Result<(), String> {
        if !cookies.is_signed_in() {
            return Err("Sign in required".to_string());
        }
        let ep = if remove { "like/removelike" } else { "like/like" };
        self.post_web(
            ep,
            json!({
                "context": self.web_context(),
                "target": { "videoId": video_id }
            }),
            cookies,
        )?;
        Ok(())
    }

    pub fn subscribe_channel(
        &self,
        channel_id: &str,
        unsubscribe: bool,
        cookies: &CookieStore,
    ) -> Result<(), String> {
        if !cookies.is_signed_in() {
            return Err("Sign in required".to_string());
        }
        let ep = if unsubscribe {
            "subscription/unsubscribe"
        } else {
            "subscription/subscribe"
        };
        self.post_web(
            ep,
            json!({
                "context": self.web_context(),
                "channelIds": [channel_id]
            }),
            cookies,
        )?;
        Ok(())
    }

    pub fn resolve_streams(
        &self,
        video_id: &str,
        cookies: &CookieStore,
    ) -> Result<Vec<StreamQuality>, String> {
        for spec in [&IOS_PRODUCER_SPEC, &VISIONOS_SPEC, &IOS_FALLBACK_SPEC] {
            if let Ok(q) = self.try_player_client(video_id, spec, None) {
                if !q.is_empty() {
                    return Ok(q);
                }
            }
        }
        if cookies.is_signed_in() {
            if let Ok(q) = self.try_player_client(video_id, &WEB_SAFARI_SPEC, Some(cookies)) {
                if !q.is_empty() {
                    return Ok(q);
                }
            }
        }
        Err("No playable stream found for this video".to_string())
    }

    fn try_player_client(
        &self,
        video_id: &str,
        spec: &PlayerClientSpec<'_>,
        cookies: Option<&CookieStore>,
    ) -> Result<Vec<StreamQuality>, String> {
        let ua = spec.user_agent;
        let vd = if cookies.is_none() {
            self.fetch_visitor_data()
        } else {
            None
        };

        let mut req = self
            .agent
            .post("https://www.youtube.com/youtubei/v1/player?prettyPrint=false")
            .set("Content-Type", "application/json")
            .set("User-Agent", ua)
            .set("X-YouTube-Client-Name", spec.client_id)
            .set("X-YouTube-Client-Version", spec.client_version);

        if let Some(ref v) = vd {
            req = req.set("X-Goog-Visitor-Id", v);
        }

        if let Some(ck_store) = cookies {
            req = req
                .set("Origin", "https://www.youtube.com")
                .set("X-Origin", "https://www.youtube.com");
            if let Some(ck) = ck_store.cookie_header() {
                req = req.set("Cookie", &ck);
            }
            if let Some(auth) = ck_store.sapisidhash() {
                req = req.set("Authorization", &auth);
            }
        }

        let mut client_obj = serde_json::Map::new();
        client_obj.insert("clientName".to_string(), json!(spec.client_name));
        client_obj.insert("clientVersion".to_string(), json!(spec.client_version));
        client_obj.insert("hl".to_string(), json!("en"));
        client_obj.insert("gl".to_string(), json!("US"));
        if let Some(make) = spec.device_make {
            client_obj.insert("deviceMake".to_string(), json!(make));
        }
        if let Some(model) = spec.device_model {
            client_obj.insert("deviceModel".to_string(), json!(model));
        }
        if let Some(os) = spec.os_name {
            client_obj.insert("osName".to_string(), json!(os));
        }
        if let Some(os_ver) = spec.os_version {
            client_obj.insert("osVersion".to_string(), json!(os_ver));
        }
        if let Some(ref v) = vd {
            client_obj.insert("visitorData".to_string(), json!(v));
        }

        let resp = req
            .send_json(json!({
                "context": {
                    "client": Value::Object(client_obj)
                },
                "videoId": video_id,
                "contentCheckOk": true,
                "racyCheckOk": true
            }))
            .map_err(|e| format!("player {}: {e}", spec.client_name))?;

        let val: Value = resp.into_json().map_err(|e| format!("json: {e}"))?;
        let status = val
            .pointer("/playabilityStatus/status")
            .and_then(|v| v.as_str())
            .unwrap_or("");
        if status != "OK" {
            let reason = val
                .pointer("/playabilityStatus/reason")
                .and_then(|v| v.as_str())
                .unwrap_or(status);
            return Err(format!("{} status={status}: {reason}", spec.client_name));
        }

        let sd = val
            .get("streamingData")
            .ok_or_else(|| "no streamingData".to_string())?;
        let adaptive = sd
            .get("adaptiveFormats")
            .and_then(|v| v.as_array())
            .cloned()
            .unwrap_or_default();

        // Pick best original-language AAC audio (or Opus fallback)
        let audio = pick_best_audio(&adaptive);

        // Collect H.264 (avc1) video tracks keyed by height, preferring <=30fps for low heat
        let mut by_height: std::collections::BTreeMap<u32, (u32, String, Option<u64>)> =
            std::collections::BTreeMap::new();
        for f in &adaptive {
            let mime = f.get("mimeType").and_then(|v| v.as_str()).unwrap_or("");
            if !mime.contains("avc1") {
                continue;
            }
            let Some(url) = f.get("url").and_then(|v| v.as_str()) else {
                continue;
            };
            let height = f.get("height").and_then(|v| v.as_u64()).unwrap_or(0) as u32;
            if height < 360 || height > 1080 {
                continue;
            }
            let vlen = f
                .get("contentLength")
                .and_then(|v| v.as_str())
                .and_then(|s| s.parse::<u64>().ok());
            let fps = f.get("fps").and_then(|v| v.as_u64()).unwrap_or(30) as u32;
            match by_height.get(&height) {
                None => {
                    by_height.insert(height, (fps, url.to_string(), vlen));
                }
                Some((cur_fps, _, _)) => {
                    // Prefer 24-30fps over 60fps for thermal efficiency on SM6375
                    if *cur_fps > 30 && fps <= 30 {
                        by_height.insert(height, (fps, url.to_string(), vlen));
                    }
                }
            }
        }

        let mut qualities = Vec::new();
        if let Some((a_url, a_len)) = audio {
            for (h, (_fps, vurl, vlen)) in by_height.into_iter().rev() {
                qualities.push(StreamQuality {
                    label: format!("{h}p"),
                    height: h,
                    video_url: vurl,
                    video_len: vlen,
                    audio_url: Some(a_url.clone()),
                    audio_len: a_len,
                    user_agent: ua.to_string(),
                    is_hls: false,
                });
            }
        }

        if qualities.is_empty() {
            if let Some(hls) = sd.get("hlsManifestUrl").and_then(|v| v.as_str()) {
                qualities.push(StreamQuality {
                    label: "Auto (HLS)".to_string(),
                    height: 720,
                    video_url: hls.to_string(),
                    video_len: None,
                    audio_url: None,
                    audio_len: None,
                    user_agent: ua.to_string(),
                    is_hls: true,
                });
            } else if let Some(fmts) = sd.get("formats").and_then(|v| v.as_array()) {
                for f in fmts {
                    if let Some(url) = f.get("url").and_then(|v| v.as_str()) {
                        let h = f.get("height").and_then(|v| v.as_u64()).unwrap_or(360) as u32;
                        let vlen = f
                            .get("contentLength")
                            .and_then(|v| v.as_str())
                            .and_then(|s| s.parse::<u64>().ok());
                        qualities.push(StreamQuality {
                            label: format!("{h}p"),
                            height: h,
                            video_url: url.to_string(),
                            video_len: vlen,
                            audio_url: None,
                            audio_len: None,
                            user_agent: ua.to_string(),
                            is_hls: false,
                        });
                    }
                }
            }
        }

        Ok(qualities)
    }
}

fn pick_best_audio(adaptive: &[Value]) -> Option<(String, Option<u64>)> {
    let mut best: Option<(i32, u64, String, Option<u64>)> = None;
    for f in adaptive {
        let mime = f.get("mimeType").and_then(|v| v.as_str()).unwrap_or("");
        let is_aac = mime.contains("mp4a");
        let is_opus = mime.contains("opus");
        if !is_aac && !is_opus {
            continue;
        }
        let Some(url) = f.get("url").and_then(|v| v.as_str()) else {
            continue;
        };
        let track = f.get("audioTrack");
        let is_auto_dubbed = track
            .and_then(|t| t.get("isAutoDubbed"))
            .and_then(|v| v.as_bool())
            .unwrap_or(false);
        let disp = track
            .and_then(|t| t.get("displayName"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_lowercase();
        let is_default = track
            .and_then(|t| t.get("audioIsDefault"))
            .and_then(|v| v.as_bool())
            .unwrap_or(false);

        let tier = if is_auto_dubbed {
            0
        } else if disp.contains("original") || url.contains("acont%3Doriginal") {
            4
        } else if track.is_none() {
            3
        } else if is_default {
            2
        } else {
            1
        };

        let codec_bonus = if is_aac { 10 } else { 0 };
        let score = tier * 100 + codec_bonus;
        let br = f.get("bitrate").and_then(|v| v.as_u64()).unwrap_or(0);
        let clen = f
            .get("contentLength")
            .and_then(|v| v.as_str())
            .and_then(|s| s.parse::<u64>().ok());
        let replace = match &best {
            None => true,
            Some((bs, bbr, _, _)) => (score, br) > (*bs, *bbr),
        };
        if replace {
            best = Some((score, br, url.to_string(), clen));
        }
    }
    best.map(|(_, _, u, l)| (u, l))
}

fn extract_videos_and_continuation(root: &Value) -> FeedPage {
    let mut items = Vec::new();
    let mut seen = HashSet::new();
    let mut cont: Option<String> = None;
    walk_feed(root, &mut items, &mut seen, &mut cont);
    FeedPage {
        items,
        continuation: cont,
    }
}

fn walk_feed(
    v: &Value,
    items: &mut Vec<VideoItem>,
    seen: &mut HashSet<String>,
    cont: &mut Option<String>,
) {
    match v {
        Value::Object(map) => {
            if let Some(lu) = map.get("lockupViewModel") {
                if let Some(item) = parse_lockup(lu) {
                    if seen.insert(item.video_id.clone()) {
                        items.push(item);
                    }
                }
                return;
            }
            for key in [
                "videoRenderer",
                "compactVideoRenderer",
                "playlistVideoRenderer",
                "gridVideoRenderer",
            ] {
                if let Some(vr) = map.get(key) {
                    if let Some(item) = parse_legacy_renderer(vr) {
                        if seen.insert(item.video_id.clone()) {
                            items.push(item);
                        }
                    }
                    return;
                }
            }
            if let Some(tok) = v
                .pointer("/continuationCommand/token")
                .and_then(|t| t.as_str())
            {
                if !tok.is_empty() {
                    *cont = Some(tok.to_string());
                }
            }
            for val in map.values() {
                walk_feed(val, items, seen, cont);
            }
        }
        Value::Array(arr) => {
            for val in arr {
                walk_feed(val, items, seen, cont);
            }
        }
        _ => {}
    }
}

fn parse_lockup(lu: &Value) -> Option<VideoItem> {
    let ctype = lu.get("contentType").and_then(|v| v.as_str()).unwrap_or("");
    if ctype.contains("PLAYLIST") {
        return None;
    }
    let vid = lu.get("contentId").and_then(|v| v.as_str())?;
    if vid.len() != 11 {
        return None;
    }

    let meta = lu.pointer("/metadata/lockupMetadataViewModel")?;
    let title = meta
        .pointer("/title/content")
        .and_then(|v| v.as_str())?
        .to_string();

    let channel_id = meta
        .pointer("/image/decoratedAvatarViewModel/rendererContext/commandContext/onTap/innertubeCommand/browseEndpoint/browseId")
        .and_then(|v| v.as_str())
        .map(|s| s.to_string());

    let mut channel = String::new();
    let mut views = String::new();
    let mut published = String::new();

    if let Some(rows) = meta
        .pointer("/metadata/contentMetadataViewModel/metadataRows")
        .and_then(|v| v.as_array())
    {
        if let Some(r0) = rows.first() {
            if let Some(parts) = r0.get("metadataParts").and_then(|v| v.as_array()) {
                if let Some(c) = parts
                    .first()
                    .and_then(|p| p.pointer("/text/content"))
                    .and_then(|v| v.as_str())
                {
                    channel = c.to_string();
                }
            }
        }
        if let Some(r1) = rows.get(1) {
            if let Some(parts) = r1.get("metadataParts").and_then(|v| v.as_array()) {
                if let Some(vw) = parts
                    .first()
                    .and_then(|p| p.pointer("/text/content"))
                    .and_then(|v| v.as_str())
                {
                    views = vw.to_string();
                }
                if let Some(pb) = parts
                    .get(1)
                    .and_then(|p| p.pointer("/text/content"))
                    .and_then(|v| v.as_str())
                {
                    published = pb.to_string();
                }
            }
        }
    }

    let thumb_url = pick_thumb_url(
        lu.pointer("/contentImage/thumbnailViewModel/image/sources"),
        vid,
    );

    let mut duration = String::new();
    let mut progress_pct = None;
    if let Some(overlays) = lu
        .pointer("/contentImage/thumbnailViewModel/overlays")
        .and_then(|v| v.as_array())
    {
        for ov in overlays {
            if let Some(bot) = ov.get("thumbnailBottomOverlayViewModel") {
                if let Some(pct) = bot
                    .pointer("/progressBar/thumbnailOverlayProgressBarViewModel/startPercent")
                    .and_then(|v| v.as_u64())
                {
                    progress_pct = Some(pct.min(100) as u8);
                }
                if let Some(badges) = bot.get("badges").and_then(|v| v.as_array()) {
                    for b in badges {
                        if let Some(txt) = b
                            .pointer("/thumbnailBadgeViewModel/text")
                            .and_then(|v| v.as_str())
                        {
                            if !txt.is_empty() {
                                duration = txt.to_string();
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    Some(VideoItem {
        video_id: vid.to_string(),
        title,
        channel,
        channel_id,
        views,
        published,
        duration,
        thumb_url,
        progress_pct,
    })
}

fn parse_legacy_renderer(vr: &Value) -> Option<VideoItem> {
    let vid = vr.get("videoId").and_then(|v| v.as_str())?;
    if vid.len() != 11 {
        return None;
    }
    let title = text_of(vr.get("title"))?;
    let channel = text_of(
        vr.get("ownerText")
            .or_else(|| vr.get("shortBylineText"))
            .or_else(|| vr.get("longBylineText")),
    )
    .unwrap_or_default();
    let channel_id = vr
        .pointer("/ownerText/runs/0/navigationEndpoint/browseEndpoint/browseId")
        .or_else(|| vr.pointer("/shortBylineText/runs/0/navigationEndpoint/browseEndpoint/browseId"))
        .and_then(|v| v.as_str())
        .map(|s| s.to_string());
    let views = text_of(vr.get("shortViewCountText").or_else(|| vr.get("viewCountText")))
        .unwrap_or_default();
    let published = text_of(vr.get("publishedTimeText")).unwrap_or_default();
    let duration = text_of(vr.get("lengthText")).unwrap_or_default();
    let thumb_url = pick_thumb_url(vr.pointer("/thumbnail/thumbnails"), vid);

    Some(VideoItem {
        video_id: vid.to_string(),
        title,
        channel,
        channel_id,
        views,
        published,
        duration,
        thumb_url,
        progress_pct: None,
    })
}

fn pick_thumb_url(_sources: Option<&Value>, vid: &str) -> String {
    format!("https://i.ytimg.com/vi/{vid}/mqdefault.jpg")
}

fn text_of(v: Option<&Value>) -> Option<String> {
    let v = v?;
    if let Some(s) = v.get("simpleText").and_then(|x| x.as_str()) {
        return Some(s.to_string());
    }
    if let Some(s) = v.get("content").and_then(|x| x.as_str()) {
        return Some(s.to_string());
    }
    if let Some(runs) = v.get("runs").and_then(|x| x.as_array()) {
        let mut out = String::new();
        for r in runs {
            if let Some(t) = r.get("text").and_then(|x| x.as_str()) {
                out.push_str(t);
            }
        }
        if !out.is_empty() {
            return Some(out);
        }
    }
    None
}

fn find_all_by_key<'a>(v: &'a Value, key: &str, out: &mut Vec<&'a Value>) {
    match v {
        Value::Object(map) => {
            if let Some(found) = map.get(key) {
                out.push(found);
            }
            for val in map.values() {
                find_all_by_key(val, key, out);
            }
        }
        Value::Array(arr) => {
            for val in arr {
                find_all_by_key(val, key, out);
            }
        }
        _ => {}
    }
}
