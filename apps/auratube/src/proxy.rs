use std::collections::HashMap;
use std::io::{BufRead, BufReader, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

const CHUNK_SIZE: u64 = 1024 * 1024; // 1 MiB bounded range for fast, stall-free CDN streaming

#[derive(Clone)]
pub struct ProxyEntry {
    pub url: String,
    pub user_agent: String,
    pub content_length: Option<u64>,
}

#[derive(Clone)]
pub struct StreamProxy {
    port: u16,
    next_id: Arc<AtomicU64>,
    entries: Arc<Mutex<HashMap<u64, ProxyEntry>>>,
}

impl StreamProxy {
    pub fn start() -> Result<Self, String> {
        let listener =
            TcpListener::bind("127.0.0.1:0").map_err(|e| format!("proxy bind failed: {e}"))?;
        let port = listener
            .local_addr()
            .map_err(|e| format!("local_addr failed: {e}"))?
            .port();

        let entries: Arc<Mutex<HashMap<u64, ProxyEntry>>> =
            Arc::new(Mutex::new(HashMap::new()));
        let entries_bg = Arc::clone(&entries);

        let agent = ureq::AgentBuilder::new()
            .timeout_connect(Duration::from_secs(8))
            .timeout_read(Duration::from_secs(15))
            .build();

        std::thread::spawn(move || {
            for stream in listener.incoming() {
                let Ok(stream) = stream else { continue };
                let e = Arc::clone(&entries_bg);
                let ag = agent.clone();
                std::thread::spawn(move || {
                    handle_client(stream, e, ag);
                });
            }
        });

        Ok(Self {
            port,
            next_id: Arc::new(AtomicU64::new(1)),
            entries,
        })
    }

    pub fn register(
        &self,
        url: String,
        user_agent: String,
        content_length: Option<u64>,
    ) -> String {
        let id = self.next_id.fetch_add(1, Ordering::Relaxed);
        let mut map = self.entries.lock().unwrap();
        if map.len() > 32 {
            let min_keep = id.saturating_sub(16);
            map.retain(|k, _| *k >= min_keep);
        }
        map.insert(
            id,
            ProxyEntry {
                url,
                user_agent,
                content_length,
            },
        );
        format!("http://127.0.0.1:{}/s/{id}", self.port)
    }
}

fn fetch_range(
    agent: &ureq::Agent,
    url: &str,
    ua: &str,
    start: u64,
    end: u64,
) -> Result<ureq::Response, ureq::Error> {
    agent
        .get(url)
        .set("User-Agent", ua)
        .set("Range", &format!("bytes={start}-{end}"))
        .call()
}

fn fetch_range_with_retry(
    agent: &ureq::Agent,
    url: &str,
    ua: &str,
    start: u64,
    end: u64,
) -> Result<ureq::Response, ureq::Error> {
    let delays_ms = [200u64, 500];
    let mut attempt = 0usize;
    loop {
        match fetch_range(agent, url, ua, start, end) {
            Ok(r) => return Ok(r),
            Err(ureq::Error::Status(code, resp)) if code == 403 || code == 416 => {
                return Err(ureq::Error::Status(code, resp));
            }
            Err(e) if attempt < delays_ms.len() => {
                let _ = e;
                std::thread::sleep(Duration::from_millis(delays_ms[attempt]));
                attempt += 1;
            }
            Err(e) => return Err(e),
        }
    }
}

fn handle_client(
    mut client: TcpStream,
    entries: Arc<Mutex<HashMap<u64, ProxyEntry>>>,
    agent: ureq::Agent,
) {
    let _ = client.set_nodelay(true);
    let Ok(reader_stream) = client.try_clone() else {
        return;
    };
    let mut reader = BufReader::new(reader_stream);

    let mut req_line = String::new();
    if reader.read_line(&mut req_line).is_err() || req_line.is_empty() {
        return;
    }
    let parts: Vec<&str> = req_line.split_whitespace().collect();
    if parts.len() < 2 {
        return;
    }
    let method = parts[0];
    let path = parts[1];
    let id: u64 = path
        .trim_start_matches("/s/")
        .split('?')
        .next()
        .and_then(|s| s.parse().ok())
        .unwrap_or(0);

    let mut range_hdr: Option<String> = None;
    loop {
        let mut line = String::new();
        if reader.read_line(&mut line).is_err() {
            return;
        }
        let trimmed = line.trim();
        if trimmed.is_empty() {
            break;
        }
        if let Some((k, v)) = trimmed.split_once(':') {
            if k.eq_ignore_ascii_case("range") {
                range_hdr = Some(v.trim().to_string());
            }
        }
    }

    let entry = {
        let map = entries.lock().unwrap();
        map.get(&id).cloned()
    };
    let Some(entry) = entry else {
        let _ = client.write_all(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        return;
    };

    let (req_start, req_end_opt) = parse_range(range_hdr.as_deref());
    if let Some(clen) = entry.content_length {
        if req_start >= clen {
            let _ = client.write_all(
                format!("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */{clen}\r\nContent-Length: 0\r\n\r\n").as_bytes(),
            );
            return;
        }
    }

    let mut first_end = match req_end_opt {
        Some(e) => e.min(req_start + CHUNK_SIZE - 1),
        None => req_start + CHUNK_SIZE - 1,
    };
    if let Some(clen) = entry.content_length {
        first_end = first_end.min(clen - 1);
    }

    let first_resp = match fetch_range_with_retry(&agent, &entry.url, &entry.user_agent, req_start, first_end) {
        Ok(r) => r,
        Err(ureq::Error::Status(code, _))
            if (code == 403 || code == 416) && first_end > req_start + 65535 =>
        {
            let fallback_end = (req_start + 65535).min(first_end);
            match fetch_range_with_retry(&agent, &entry.url, &entry.user_agent, req_start, fallback_end) {
                Ok(r) => r,
                Err(e) => {
                    eprintln!("proxy upstream error: {e}");
                    let _ = client.write_all(b"HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\n\r\n");
                    return;
                }
            }
        }
        Err(e) => {
            eprintln!("proxy upstream error: {e}");
            let _ = client.write_all(b"HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\n\r\n");
            return;
        }
    };

    let content_type = first_resp
        .header("Content-Type")
        .unwrap_or("application/octet-stream")
        .to_string();
    let total_len = entry
        .content_length
        .or_else(|| {
            first_resp
                .header("Content-Range")
                .and_then(parse_total_from_content_range)
        })
        .unwrap_or_else(|| {
            first_resp
                .header("Content-Length")
                .and_then(|s| s.parse::<u64>().ok())
                .unwrap_or(0)
        });

    if total_len == 0 || req_start >= total_len {
        let _ = client.write_all(b"HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\n\r\n");
        return;
    }

    let final_end = req_end_opt
        .map(|e| e.min(total_len - 1))
        .unwrap_or(total_len - 1);
    let resp_len = final_end - req_start + 1;

    let hdr = if range_hdr.is_some() {
        format!(
            "HTTP/1.1 206 Partial Content\r\nContent-Type: {content_type}\r\nAccept-Ranges: bytes\r\nContent-Range: bytes {req_start}-{final_end}/{total_len}\r\nContent-Length: {resp_len}\r\nConnection: close\r\n\r\n"
        )
    } else {
        format!(
            "HTTP/1.1 200 OK\r\nContent-Type: {content_type}\r\nAccept-Ranges: bytes\r\nContent-Length: {resp_len}\r\nConnection: close\r\n\r\n"
        )
    };
    if client.write_all(hdr.as_bytes()).is_err() {
        return;
    }
    if method.eq_ignore_ascii_case("HEAD") {
        return;
    }

    let mut cur = req_start;
    let mut stalled_retries = 0u32;
    let mut rdr = first_resp.into_reader();
    let mut buf = [0u8; 32768];
    loop {
        match rdr.read(&mut buf) {
            Ok(0) => break,
            Ok(n) => {
                if client.write_all(&buf[..n]).is_err() {
                    return;
                }
                cur += n as u64;
                stalled_retries = 0;
                if cur > final_end {
                    return;
                }
            }
            Err(e) => {
                eprintln!("proxy first-chunk read interrupted at {cur}: {e}");
                stalled_retries += 1;
                break;
            }
        }
    }

    while cur <= final_end {
        let end = (cur + CHUNK_SIZE - 1).min(final_end);
        let resp = match fetch_range_with_retry(&agent, &entry.url, &entry.user_agent, cur, end) {
            Ok(r) => r,
            Err(e) => {
                eprintln!("proxy chunk fetch error at {cur}-{end}: {e}");
                return;
            }
        };
        let mut r = resp.into_reader();
        let mut chunk_progressed = false;
        loop {
            match r.read(&mut buf) {
                Ok(0) => break,
                Ok(n) => {
                    if client.write_all(&buf[..n]).is_err() {
                        return;
                    }
                    cur += n as u64;
                    chunk_progressed = true;
                    stalled_retries = 0;
                    if cur > final_end {
                        return;
                    }
                }
                Err(e) => {
                    eprintln!("proxy chunk read interrupted at {cur}: {e}");
                    break;
                }
            }
        }
        if !chunk_progressed {
            stalled_retries += 1;
            if stalled_retries >= 5 {
                eprintln!("proxy aborted after {stalled_retries} stalled retries at {cur}");
                return;
            }
            std::thread::sleep(Duration::from_millis(250));
        }
    }
}

fn parse_range(hdr: Option<&str>) -> (u64, Option<u64>) {
    let Some(h) = hdr else {
        return (0, None);
    };
    let Some(rest) = h.strip_prefix("bytes=") else {
        return (0, None);
    };
    let mut it = rest.splitn(2, '-');
    let s = it.next().unwrap_or("").trim().parse::<u64>().unwrap_or(0);
    let e = it.next().unwrap_or("").trim().parse::<u64>().ok();
    (s, e)
}

fn parse_total_from_content_range(cr: &str) -> Option<u64> {
    let (_, total) = cr.split_once('/')?;
    total.trim().parse::<u64>().ok()
}
