//! `hapsim-worker` — Standalone native Rust per-App worker process.
//!
//! Design guarantees:
//!   - Zero GC and zero signal hijacking (never touches SIGSEGV/SIGBUS/SIGILL).
//!   - Zero-copy lock-free `hapsim-shm` triple-buffer consumer thread feeding BGRA pixels
//!     directly into `libhapsim_window.dylib` 3-IOSurface presentation (< 1 ms/frame).
//!   - Low-latency Unix Domain Socket NDJSON control server for Go control plane (`bin/hapsim`)
//!     handling touch/swipe/key/text/back/home/shot/info/stats/resize/title/webview/quit.
//!   - Native WKWebView event forwarding (Route B) via optional `--webview-sock` Unix socket.

mod previewer_bridge;
mod window_ffi;

use hapsim_ipc::{parse_json, ControlCmd, IpcServer, JsonVal, ReplyMsg};
use hapsim_shm::{ShmReader, ShmWriter, DEFAULT_SLOT_CAPACITY};
use previewer_bridge::{resolve_pipe_path, spawn_ws_drain, InputAction, InputDispatcher, PreviewerPipe};
use std::collections::BTreeMap;
use std::ffi::{c_char, c_void, CStr};
use std::io::{BufRead, BufReader, Write};
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};
use window_ffi::{
    HapsimEvent, WindowLib, HAPSIM_EV_BACK, HAPSIM_EV_CHAR, HAPSIM_EV_CLOSE, HAPSIM_EV_COMMAND,
    HAPSIM_EV_HOME, HAPSIM_EV_KEY, HAPSIM_EV_RESIZE, HAPSIM_EV_TOUCH_DOWN, HAPSIM_EV_TOUCH_MOVE,
    HAPSIM_EV_TOUCH_UP, HAPSIM_EV_WHEEL,
};

const HAPSIM_CMD_SCREENSHOT: i32 = 1;
const HAPSIM_CMD_APPEARANCE: i32 = 5;
const HAPSIM_CMD_BACK: i32 = 10;

static STOP_REQUESTED: AtomicBool = AtomicBool::new(false);

const SIGINT: i32 = 2;
const SIGTERM: i32 = 15;

extern "C" {
    fn signal(sig: i32, handler: extern "C" fn(i32)) -> usize;
    fn getppid() -> i32;
    fn kill(pid: i32, sig: i32) -> i32;
    fn _exit(status: i32) -> !;
}

#[cfg(target_os = "macos")]
mod kq_watchdog {
    use std::ffi::{c_int, c_long, c_short, c_uint, c_ushort, c_void};

    const EVFILT_PROC: c_short = -5;
    const EV_ADD: c_ushort = 0x0001;
    const EV_ONESHOT: c_ushort = 0x0010;
    const NOTE_EXIT: c_uint = 0x8000_0000;

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    struct Kevent {
        ident: usize,
        filter: c_short,
        flags: c_ushort,
        fflags: c_uint,
        data: isize,
        udata: *mut c_void,
    }

    #[repr(C)]
    struct Timespec {
        tv_sec: c_long,
        tv_nsec: c_long,
    }

    extern "C" {
        fn kqueue() -> c_int;
        fn kevent(
            kq: c_int,
            changelist: *const Kevent,
            nchanges: c_int,
            eventlist: *mut Kevent,
            nevents: c_int,
            timeout: *const Timespec,
        ) -> c_int;
        fn close(fd: c_int) -> c_int;
    }

    /// Blocks at 0% CPU until `pid` exits (or returns immediately if already dead).
    /// Returns `true` when kqueue confirmed exit, or `false` to fall back to polling.
    pub fn wait_pid_exit(pid: i32) -> bool {
        unsafe {
            let kq = kqueue();
            if kq < 0 {
                return false;
            }
            let kev = Kevent {
                ident: pid as usize,
                filter: EVFILT_PROC,
                flags: EV_ADD | EV_ONESHOT,
                fflags: NOTE_EXIT,
                data: 0,
                udata: std::ptr::null_mut(),
            };
            let mut out = Kevent::default();
            // Register and wait; returns -1/ESRCH immediately if parent already died.
            let n = kevent(kq, &kev, 1, &mut out, 1, std::ptr::null());
            close(kq);
            let _ = n;
            true
        }
    }
}

fn spawn_parent_watchdog() {
    if std::env::var("HAPSIM_NO_PARENT_WATCHDOG").ok().as_deref() == Some("1") {
        return;
    }
    let orig_ppid = unsafe { getppid() };
    let target_pid = std::env::var("HAPSIM_PARENT_PID")
        .ok()
        .and_then(|s| s.trim().parse::<i32>().ok())
        .filter(|&p| p > 1)
        .unwrap_or(orig_ppid);
    if target_pid <= 1 {
        return;
    }
    let watch_ppid_reparent = target_pid == orig_ppid;
    let _ = thread::Builder::new()
        .name("parent-watchdog".into())
        .spawn(move || {
            #[cfg(target_os = "macos")]
            {
                if kq_watchdog::wait_pid_exit(target_pid) {
                    if !STOP_REQUESTED.load(Ordering::Relaxed) {
                        STOP_REQUESTED.store(true, Ordering::SeqCst);
                        thread::sleep(Duration::from_millis(150));
                        unsafe { _exit(0) };
                    }
                    return;
                }
            }
            while !STOP_REQUESTED.load(Ordering::Relaxed) {
                let dead = unsafe { kill(target_pid, 0) != 0 }
                    || (watch_ppid_reparent && unsafe { getppid() } == 1);
                if dead {
                    STOP_REQUESTED.store(true, Ordering::SeqCst);
                    thread::sleep(Duration::from_millis(150));
                    unsafe { _exit(0) };
                }
                thread::sleep(Duration::from_millis(200));
            }
        });
}

extern "C" fn handle_termination_signal(_sig: i32) {
    STOP_REQUESTED.store(true, Ordering::SeqCst);
}

struct WorkerConfig {
    shm_path: PathBuf,
    control_sock: Option<PathBuf>,
    event_sock: Option<PathBuf>,
    webview_sock: Option<PathBuf>,
    previewer_pipe: Option<PathBuf>,
    previewer_sock_name: Option<String>,
    previewer_ws_port: Option<u16>,
    shm_out: Option<PathBuf>,
    window_dylib: Option<PathBuf>,
    width: i32,
    height: i32,
    orig_width: i32,
    orig_height: i32,
    scale: f32,
    headless: bool,
    window_mode: i32,
    float_on_top: bool,
    title: String,
    subtitle: String,
    slot_capacity: usize,
    bench_shm: bool,
    bench_frames: u32,
    self_test: bool,
}

impl Default for WorkerConfig {
    fn default() -> Self {
        Self {
            shm_path: PathBuf::new(),
            control_sock: None,
            event_sock: None,
            webview_sock: None,
            previewer_pipe: None,
            previewer_sock_name: None,
            previewer_ws_port: None,
            shm_out: None,
            window_dylib: None,
            width: 1080,
            height: 2340,
            orig_width: 0,
            orig_height: 0,
            scale: 3.0,
            headless: false,
            window_mode: 0,
            float_on_top: false,
            title: "hapsim".to_string(),
            subtitle: String::new(),
            slot_capacity: DEFAULT_SLOT_CAPACITY,
            bench_shm: false,
            bench_frames: 60,
            self_test: false,
        }
    }
}

fn parse_window_mode_arg(s: &str) -> Result<i32, String> {
    match s.trim().to_ascii_lowercase().as_str() {
        "0" | "front" | "normal" => Ok(0),
        "1" | "nofocus" | "no_focus" => Ok(1),
        "2" | "background" | "back" => Ok(2),
        "3" | "minimized" | "minimize" => Ok(3),
        "4" | "hidden" | "hide" => Ok(4),
        other => other
            .parse::<i32>()
            .map_err(|_| format!("invalid --window-mode: {other}")),
    }
}

fn parse_args() -> Result<WorkerConfig, String> {
    let mut cfg = WorkerConfig::default();
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut i = 0;
    while i < args.len() {
        let a = args[i].as_str();
        let next = |i: &mut usize, flag: &str| -> Result<String, String> {
            *i += 1;
            args.get(*i)
                .cloned()
                .ok_or_else(|| format!("missing value for {flag}"))
        };
        match a {
            "--shm" => cfg.shm_path = PathBuf::from(next(&mut i, a)?),
            "--control-sock" => cfg.control_sock = Some(PathBuf::from(next(&mut i, a)?)),
            "--event-sock" => cfg.event_sock = Some(PathBuf::from(next(&mut i, a)?)),
            "--webview-sock" => cfg.webview_sock = Some(PathBuf::from(next(&mut i, a)?)),
            "--previewer-pipe" => cfg.previewer_pipe = Some(PathBuf::from(next(&mut i, a)?)),
            "--previewer-sock-name" => cfg.previewer_sock_name = Some(next(&mut i, a)?),
            "--previewer-ws-port" => {
                cfg.previewer_ws_port = Some(
                    next(&mut i, a)?
                        .parse()
                        .map_err(|_| "invalid --previewer-ws-port".to_string())?,
                )
            }
            "--shm-out" => cfg.shm_out = Some(PathBuf::from(next(&mut i, a)?)),
            "--window-dylib" | "--window-lib" => {
                cfg.window_dylib = Some(PathBuf::from(next(&mut i, a)?))
            }
            "--width" => {
                cfg.width = next(&mut i, a)?
                    .parse()
                    .map_err(|_| "invalid --width".to_string())?
            }
            "--height" => {
                cfg.height = next(&mut i, a)?
                    .parse()
                    .map_err(|_| "invalid --height".to_string())?
            }
            "--orig-width" => {
                cfg.orig_width = next(&mut i, a)?
                    .parse()
                    .map_err(|_| "invalid --orig-width".to_string())?
            }
            "--orig-height" => {
                cfg.orig_height = next(&mut i, a)?
                    .parse()
                    .map_err(|_| "invalid --orig-height".to_string())?
            }
            "--scale" => {
                cfg.scale = next(&mut i, a)?
                    .parse()
                    .map_err(|_| "invalid --scale".to_string())?
            }
            "--headless" => cfg.headless = true,
            "--window-mode" => {
                let raw = next(&mut i, a)?;
                cfg.window_mode = parse_window_mode_arg(&raw)?;
            }
            "--float-on-top" => cfg.float_on_top = true,
            "--title" => cfg.title = next(&mut i, a)?,
            "--subtitle" => cfg.subtitle = next(&mut i, a)?,
            "--slot-bytes" => {
                cfg.slot_capacity = next(&mut i, a)?
                    .parse()
                    .map_err(|_| "invalid --slot-bytes".to_string())?
            }
            "--bench-shm" => cfg.bench_shm = true,
            "--bench-frames" => {
                cfg.bench_frames = next(&mut i, a)?
                    .parse()
                    .map_err(|_| "invalid --bench-frames".to_string())?
            }
            "--self-test" => cfg.self_test = true,
            "-h" | "--help" => {
                println!(
                    "Usage: hapsim-worker --shm PATH [--control-sock PATH] [--event-sock PATH]\n\
                     \x20                    [--webview-sock PATH] [--shm-out PATH] [--width 1080]\n\
                     \x20                    [--height 2340] [--scale 3.0] [--headless] [--window-mode 0..4]\n\
                     \x20                    [--float-on-top] [--title STR] [--subtitle STR]\n\
                     \x20                    [--window-dylib PATH] [--bench-shm [--bench-frames 60]] [--self-test]"
                );
                std::process::exit(0);
            }
            other => return Err(format!("unknown argument: {other}")),
        }
        i += 1;
    }
    Ok(cfg)
}

struct Metrics {
    frames_presented: AtomicU64,
    total_present_ns: AtomicU64,
    last_frame_w: AtomicU64,
    last_frame_h: AtomicU64,
    last_seq: AtomicU64,
    ui_last_heartbeat_ms: AtomicU64,
    ui_heartbeats: AtomicU64,
    ui_stall_count: AtomicU64,
    started: Instant,
}

impl Metrics {
    fn new() -> Self {
        Self {
            frames_presented: AtomicU64::new(0),
            total_present_ns: AtomicU64::new(0),
            last_frame_w: AtomicU64::new(0),
            last_frame_h: AtomicU64::new(0),
            last_seq: AtomicU64::new(0),
            ui_last_heartbeat_ms: AtomicU64::new(0),
            ui_heartbeats: AtomicU64::new(0),
            ui_stall_count: AtomicU64::new(0),
            started: Instant::now(),
        }
    }

    fn record_ui_heartbeat(&self, tick_elapsed: Duration) {
        let now_ms = self.started.elapsed().as_millis() as u64;
        self.ui_last_heartbeat_ms.store(now_ms, Ordering::Relaxed);
        self.ui_heartbeats.fetch_add(1, Ordering::Relaxed);
        if tick_elapsed > Duration::from_millis(150) {
            self.ui_stall_count.fetch_add(1, Ordering::Relaxed);
        }
    }
}

struct WebViewHub {
    clients: Mutex<Vec<UnixStream>>,
}

impl WebViewHub {
    fn new() -> Self {
        Self {
            clients: Mutex::new(Vec::new()),
        }
    }

    fn add_client(&self, stream: UnixStream) {
        if let Ok(mut list) = self.clients.lock() {
            list.push(stream);
        }
    }

    fn broadcast_line(&self, line: &str) {
        let Ok(mut list) = self.clients.lock() else {
            return;
        };
        let wire = if line.ends_with('\n') {
            line.to_string()
        } else {
            format!("{line}\n")
        };
        let bytes = wire.as_bytes();
        list.retain_mut(|s| s.write_all(bytes).is_ok() && s.flush().is_ok());
    }
}

extern "C" fn on_webview_event(web_id: i32, event_json: *const c_char, user_data: *mut c_void) {
    if event_json.is_null() || user_data.is_null() {
        return;
    }
    let raw_str = unsafe { CStr::from_ptr(event_json).to_string_lossy() };
    let wire = match parse_json(raw_str.trim()) {
        Ok(JsonVal::Object(mut obj)) => {
            let ev_name = obj
                .get("event")
                .and_then(|v| match v {
                    JsonVal::Str(s) => Some(s.clone()),
                    _ => None,
                })
                .or_else(|| {
                    obj.get("type").and_then(|v| match v {
                        JsonVal::Str(s) => Some(s.clone()),
                        _ => None,
                    })
                });
            if let Some(name) = ev_name {
                obj.entry("event".to_string())
                    .or_insert_with(|| JsonVal::Str(name.clone()));
                obj.entry("type".to_string())
                    .or_insert_with(|| JsonVal::Str(name));
            }
            obj.entry("webId".to_string())
                .or_insert(JsonVal::Int(web_id as i64));
            obj.entry("id".to_string())
                .or_insert(JsonVal::Int(web_id as i64));
            JsonVal::Object(obj).to_json_string()
        }
        _ => {
            let mut m = BTreeMap::new();
            m.insert("event".to_string(), JsonVal::Str("raw".into()));
            m.insert("type".to_string(), JsonVal::Str("raw".into()));
            m.insert("webId".to_string(), JsonVal::Int(web_id as i64));
            m.insert("id".to_string(), JsonVal::Int(web_id as i64));
            m.insert("raw".to_string(), JsonVal::Str(raw_str.into_owned()));
            JsonVal::Object(m).to_json_string()
        }
    };
    let hub = unsafe { &*(user_data as *const WebViewHub) };
    hub.broadcast_line(&wire);
}

fn spawn_webview_server(
    sock_path: PathBuf,
    win: Arc<WindowLib>,
    hub: Arc<WebViewHub>,
) -> thread::JoinHandle<()> {
    thread::spawn(move || {
        let srv = match IpcServer::bind(&sock_path) {
            Ok(s) => s,
            Err(e) => {
                eprintln!(
                    "[hapsim-worker] webview server bind({}) failed: {e}",
                    sock_path.display()
                );
                return;
            }
        };
        while !STOP_REQUESTED.load(Ordering::Relaxed) {
            match srv.try_accept() {
                Ok(Some(stream)) => {
                    let _ = stream.set_nonblocking(false);
                    let _ = stream.set_read_timeout(Some(Duration::from_millis(250)));
                    if let Ok(writer) = stream.try_clone() {
                        hub.add_client(writer);
                    }
                    let win_c = Arc::clone(&win);
                    let hub_c = Arc::clone(&hub);
                    thread::spawn(move || {
                        let mut reader = BufReader::new(stream);
                        let mut raw_buf: Vec<u8> = Vec::with_capacity(8192);
                        while !STOP_REQUESTED.load(Ordering::Relaxed) {
                            match reader.read_until(b'\n', &mut raw_buf) {
                                Ok(0) => break,
                                Ok(_) => {
                                    if !raw_buf.ends_with(b"\n") {
                                        continue;
                                    }
                                    let line_owned = String::from_utf8_lossy(&raw_buf);
                                    let trimmed = line_owned.trim();
                                    if !trimmed.is_empty() {
                                        match parse_json(trimmed) {
                                            Ok(val) => {
                                                let op = val
                                                    .get_str("op")
                                                    .or_else(|| val.get_str("cmd"))
                                                    .unwrap_or("");
                                                if !op.is_empty() {
                                                    let web_id = val
                                                        .get_i64("webId")
                                                        .or_else(|| val.get_i64("id"))
                                                        .unwrap_or(1)
                                                        as i32;
                                                    if op == "getCookie" {
                                                        let url = val.get_str("url").unwrap_or("").to_string();
                                                        let req_id = val.get_i64("reqId").unwrap_or(0);
                                                        let win_t = Arc::clone(&win_c);
                                                        let hub_t = Arc::clone(&hub_c);
                                                        thread::spawn(move || {
                                                            let ck = win_t.webview_get_cookie(&url);
                                                            let mut resp = BTreeMap::new();
                                                            resp.insert("event".into(), JsonVal::Str("cookieResult".into()));
                                                            resp.insert("type".into(), JsonVal::Str("cookieResult".into()));
                                                            resp.insert("reqId".into(), JsonVal::Int(req_id));
                                                            resp.insert("ok".into(), JsonVal::Bool(true));
                                                            resp.insert("url".into(), JsonVal::Str(url));
                                                            resp.insert("cookie".into(), JsonVal::Str(ck));
                                                            hub_t.broadcast_line(&JsonVal::Object(resp).to_json_string());
                                                        });
                                                    } else if op == "setCookie" {
                                                        let req_id_opt = val.get_i64("reqId");
                                                        let win_t = Arc::clone(&win_c);
                                                        let hub_t = Arc::clone(&hub_c);
                                                        let val_clone = val.clone();
                                                        thread::spawn(move || {
                                                            let rc = win_t.dispatch_webview_cmd("setCookie", web_id, &val_clone);
                                                            if let Some(req_id) = req_id_opt {
                                                                let mut resp = BTreeMap::new();
                                                                resp.insert("event".into(), JsonVal::Str("cookieSetResult".into()));
                                                                resp.insert("type".into(), JsonVal::Str("cookieSetResult".into()));
                                                                resp.insert("reqId".into(), JsonVal::Int(req_id));
                                                                resp.insert("ok".into(), JsonVal::Bool(rc == 0));
                                                                hub_t.broadcast_line(&JsonVal::Object(resp).to_json_string());
                                                            }
                                                        });
                                                    } else {
                                                        let _ = win_c.dispatch_webview_cmd(op, web_id, &val);
                                                    }
                                                }
                                            }
                                            Err(e) => {
                                                eprintln!(
                                                    "[hapsim-worker] webview ipc parse_json failed (len={}): {e}",
                                                    trimmed.len()
                                                );
                                            }
                                        }
                                    }
                                    raw_buf.clear();
                                    if raw_buf.capacity() > 256 * 1024 {
                                        raw_buf.shrink_to(8192);
                                    }
                                }
                                Err(e)
                                    if e.kind() == std::io::ErrorKind::WouldBlock
                                        || e.kind() == std::io::ErrorKind::TimedOut =>
                                {
                                    continue;
                                }
                                Err(_) => break,
                            }
                        }
                    });
                }
                Ok(None) => thread::sleep(Duration::from_millis(2)),
                Err(_) => thread::sleep(Duration::from_millis(10)),
            }
        }
    })
}

fn connect_event_sock_with_retry(path: &Path) -> Option<UnixStream> {
    for _ in 0..80 {
        if STOP_REQUESTED.load(Ordering::Relaxed) {
            return None;
        }
        if let Ok(s) = UnixStream::connect(path) {
            let _ = s.set_write_timeout(Some(Duration::from_millis(250)));
            return Some(s);
        }
        thread::sleep(Duration::from_millis(25));
    }
    eprintln!(
        "[hapsim-worker] warning: could not connect to --event-sock {}",
        path.display()
    );
    None
}

fn clean_f32(v: f32) -> f32 {
    if v.is_finite() {
        v
    } else {
        0.0
    }
}

fn send_window_event(ev_tx: &mut Option<UnixStream>, ev: &HapsimEvent) {
    let Some(ref mut s) = *ev_tx else {
        return;
    };
    let line = format!(
        "{{\"type\":{},\"x\":{},\"y\":{},\"v\":{},\"nanos\":{}}}\n",
        ev.ev_type,
        clean_f32(ev.x),
        clean_f32(ev.y),
        clean_f32(ev.v),
        ev.nanos
    );
    if s.write_all(line.as_bytes()).is_err() || s.flush().is_err() {
        *ev_tx = None;
    }
}

struct WorkerState {
    win: Option<Arc<WindowLib>>,
    metrics: Arc<Metrics>,
    pipe: Option<Arc<PreviewerPipe>>,
    input: Option<Arc<InputDispatcher>>,
}

fn build_stats_reply(id: u64, st_ctx: &WorkerState) -> ReplyMsg {
    let metrics = &st_ctx.metrics;
    let frames = metrics.frames_presented.load(Ordering::Relaxed);
    let total_ns = metrics.total_present_ns.load(Ordering::Relaxed);
    let avg_us = if frames > 0 {
        (total_ns as f64 / frames as f64) / 1000.0
    } else {
        0.0
    };
    let uptime_ms = metrics.started.elapsed().as_millis() as u64;
    let last_hb = metrics.ui_last_heartbeat_ms.load(Ordering::Relaxed);
    let hb_age_ms = uptime_ms.saturating_sub(last_hb);
    let (input_rtt_ms, max_input_rtt_ms, input_dispatched) = st_ctx
        .input
        .as_ref()
        .map(|i| i.stats())
        .unwrap_or((0.0, 0.0, 0));

    let mut r = ReplyMsg::ok(id)
        .with("pid", JsonVal::Int(std::process::id() as i64))
        .with("frames", JsonVal::Int(frames as i64))
        .with("lastSeq", JsonVal::Int(metrics.last_seq.load(Ordering::Relaxed) as i64))
        .with("width", JsonVal::Int(metrics.last_frame_w.load(Ordering::Relaxed) as i64))
        .with("height", JsonVal::Int(metrics.last_frame_h.load(Ordering::Relaxed) as i64))
        .with("avgPresentUs", JsonVal::Float(avg_us))
        .with("uptimeMs", JsonVal::Int(uptime_ms as i64))
        .with("uiHeartbeatAgeMs", JsonVal::Int(hb_age_ms as i64))
        .with("uiHeartbeats", JsonVal::Int(metrics.ui_heartbeats.load(Ordering::Relaxed) as i64))
        .with("uiStallCount", JsonVal::Int(metrics.ui_stall_count.load(Ordering::Relaxed) as i64))
        .with("inputRttMs", JsonVal::Float(input_rtt_ms))
        .with("maxInputRttMs", JsonVal::Float(max_input_rtt_ms))
        .with("inputDispatched", JsonVal::Int(input_dispatched as i64))
        .with(
            "pipeConnected",
            JsonVal::Bool(
                st_ctx
                    .pipe
                    .as_ref()
                    .map(|p| p.is_connected())
                    .unwrap_or(false),
            ),
        );
    if let Some(ref w) = st_ctx.win {
        let st = w.get_stats();
        let (vw, vh) = w.get_view_size();
        r = r
            .with("winWidth", JsonVal::Int(st.width as i64))
            .with("winHeight", JsonVal::Int(st.height as i64))
            .with("viewWidth", JsonVal::Float(vw as f64))
            .with("viewHeight", JsonVal::Float(vh as f64))
            .with("scale", JsonVal::Float(st.scale as f64))
            .with("visible", JsonVal::Bool(st.visible != 0))
            .with("floating", JsonVal::Bool(st.floating != 0))
            .with("recording", JsonVal::Bool(st.recording != 0))
            .with("headless", JsonVal::Bool(st.headless != 0))
            .with("winPresented", JsonVal::Int(st.frames_presented as i64))
            .with("vsyncCount", JsonVal::Int(st.vsync_count as i64))
            .with("iosurfaceId", JsonVal::Int(st.current_iosurface_id as i64));
    }
    r
}

fn handle_cmd(cmd: ControlCmd, ctx: &Arc<WorkerState>) -> ReplyMsg {
    let id = cmd.id();
    let win = ctx.win.as_ref();
    match cmd {
        ControlCmd::Ping { .. } => ReplyMsg::ok(id).with("pong", JsonVal::Str("hapsim-worker".into())),
        ControlCmd::Info { .. } | ControlCmd::Stats { .. } | ControlCmd::WindowStats { .. } => {
            build_stats_reply(id, ctx)
        }
        ControlCmd::Shot { path, .. } => {
            if path.is_empty() {
                return ReplyMsg::err(id, "shot requires path");
            }
            if let Some(w) = win {
                let rc = w.save_png(&path);
                if rc == 0 {
                    ReplyMsg::ok(id).with("path", JsonVal::Str(path))
                } else {
                    ReplyMsg::err(id, format!("hapsim_win_save_png failed rc={rc}"))
                }
            } else {
                ReplyMsg::err(id, "window backend unavailable")
            }
        }
        ControlCmd::Tap { x, y, .. } => {
            if let Some(ref p) = ctx.pipe {
                p.dispatch_tap(x, y);
            } else if let Some(w) = win {
                w.post_event(HAPSIM_EV_TOUCH_DOWN, x, y, 0.0);
                thread::sleep(Duration::from_millis(25));
                w.post_event(HAPSIM_EV_TOUCH_UP, x, y, 0.0);
            }
            ReplyMsg::ok(id)
        }
        ControlCmd::Touch {
            action,
            x,
            y,
            pointer_id,
            ..
        } => {
            if let Some(ref p) = ctx.pipe {
                let act = match action {
                    1 => "down",
                    2 => "up",
                    _ => "move",
                };
                p.dispatch_touch(act, x, y, false);
            } else if let Some(w) = win {
                let ev = match action {
                    1 => HAPSIM_EV_TOUCH_DOWN,
                    2 => HAPSIM_EV_TOUCH_UP,
                    _ => HAPSIM_EV_TOUCH_MOVE,
                };
                w.post_event(ev, x, y, pointer_id as f32);
            }
            ReplyMsg::ok(id)
        }
        ControlCmd::Swipe {
            x1,
            y1,
            x2,
            y2,
            duration_ms,
            ..
        } => {
            if let Some(ref p) = ctx.pipe {
                p.dispatch_swipe(x1, y1, x2, y2, duration_ms);
            } else if let Some(w) = win {
                let steps = (duration_ms / 16).clamp(3, 60);
                let step_delay = Duration::from_millis((duration_ms / steps).max(4) as u64);
                w.post_event(HAPSIM_EV_TOUCH_DOWN, x1, y1, 0.0);
                for s in 1..steps {
                    thread::sleep(step_delay);
                    let t = (s as f32) / (steps as f32);
                    w.post_event(
                        HAPSIM_EV_TOUCH_MOVE,
                        x1 + (x2 - x1) * t,
                        y1 + (y2 - y1) * t,
                        0.0,
                    );
                }
                thread::sleep(step_delay);
                w.post_event(HAPSIM_EV_TOUCH_UP, x2, y2, 0.0);
            }
            ReplyMsg::ok(id)
        }
        ControlCmd::Wheel { x, y, delta_y, .. } => {
            if let Some(ref p) = ctx.pipe {
                p.dispatch_wheel(x, y, delta_y);
            } else if let Some(w) = win {
                w.post_event(HAPSIM_EV_WHEEL, x, y, delta_y);
            }
            ReplyMsg::ok(id)
        }
        ControlCmd::Key {
            keycode,
            key_name,
            modifiers,
            ..
        } => {
            if let Some(ref p) = ctx.pipe {
                if !key_name.is_empty() {
                    p.dispatch_key_name(&key_name, modifiers, false);
                } else {
                    p.dispatch_keycode(keycode, modifiers, "", false);
                }
            } else if let Some(w) = win {
                w.post_event(HAPSIM_EV_KEY, modifiers as f32, 0.0, keycode as f32);
            }
            ReplyMsg::ok(id)
        }
        ControlCmd::Text { text, .. } => {
            if let Some(ref p) = ctx.pipe {
                p.dispatch_text(&text);
            } else if let Some(w) = win {
                for u in text.encode_utf16() {
                    w.post_event(HAPSIM_EV_CHAR, 1.0, 0.0, u as f32);
                }
            }
            ReplyMsg::ok(id)
        }
        ControlCmd::Back { .. } => {
            if let Some(ref p) = ctx.pipe {
                p.dispatch_back();
            } else if let Some(w) = win {
                w.post_event(HAPSIM_EV_BACK, 0.0, 0.0, 0.0);
            }
            ReplyMsg::ok(id)
        }
        ControlCmd::Home { .. } => {
            if let Some(w) = win {
                w.post_event(HAPSIM_EV_HOME, 0.0, 0.0, 0.0);
            }
            ReplyMsg::ok(id)
        }
        ControlCmd::Inspector { timeout_ms, .. } => {
            if let Some(ref p) = ctx.pipe {
                match p.query_inspector(Duration::from_millis(timeout_ms as u64)) {
                    Ok(raw) => ReplyMsg::ok(id).with("result", JsonVal::Str(raw)),
                    Err(e) => ReplyMsg::err(id, e),
                }
            } else {
                ReplyMsg::err(id, "previewer commandPipe not attached")
            }
        }
        ControlCmd::Appearance { mode, .. } => {
            if let Some(ref p) = ctx.pipe {
                let actual = p.set_appearance(&mode);
                ReplyMsg::ok(id).with("appearance", JsonVal::Str(actual))
            } else {
                ReplyMsg::err(id, "previewer commandPipe not attached")
            }
        }
        ControlCmd::Pipe {
            command,
            cmd_type,
            args,
            wait_reply,
            ..
        } => {
            if command.is_empty() {
                return ReplyMsg::err(id, "pipe requires command");
            }
            if let Some(ref p) = ctx.pipe {
                let rep = p.send(&command, &cmd_type, Some(args), wait_reply, Duration::from_secs(4));
                let mut r = ReplyMsg::ok(id);
                if let Some(v) = rep {
                    r = r.with("reply", v);
                }
                r
            } else {
                ReplyMsg::err(id, "previewer commandPipe not attached")
            }
        }
        ControlCmd::Resize {
            width,
            height,
            scale,
            ..
        } => {
            if let Some(ref p) = ctx.pipe {
                if width > 0 && height > 0 {
                    p.dispatch_resize(width as u32, height as u32);
                }
            }
            if let Some(w) = win {
                let rc = w.resize(width, height, scale);
                if rc == 0 {
                    ReplyMsg::ok(id)
                } else {
                    ReplyMsg::err(id, format!("resize failed rc={rc}"))
                }
            } else {
                ReplyMsg::ok(id)
            }
        }
        ControlCmd::SetTitle {
            title, subtitle, ..
        } => {
            if let Some(w) = win {
                w.set_title(&title, &subtitle);
            }
            ReplyMsg::ok(id)
        }
        ControlCmd::WindowMode {
            mode, float_on_top, ..
        } => {
            if let Some(w) = win {
                w.set_mode(mode);
                if let Some(fl) = float_on_top {
                    w.set_float(fl);
                }
            }
            ReplyMsg::ok(id).with("mode", JsonVal::Int(mode as i64))
        }
        ControlCmd::ViewClick { action, x, y, .. } => {
            if let Some(w) = win {
                if action == 0 {
                    w.inject_view_mouse(HAPSIM_EV_TOUCH_DOWN, x, y);
                    thread::sleep(Duration::from_millis(30));
                    w.inject_view_mouse(HAPSIM_EV_TOUCH_UP, x, y);
                } else {
                    let ev = match action {
                        1 => HAPSIM_EV_TOUCH_DOWN,
                        2 => HAPSIM_EV_TOUCH_UP,
                        _ => HAPSIM_EV_TOUCH_MOVE,
                    };
                    w.inject_view_mouse(ev, x, y);
                }
            }
            ReplyMsg::ok(id)
        }
        ControlCmd::Record { start, path, .. } => {
            if let Some(w) = win {
                if start {
                    if path.is_empty() {
                        return ReplyMsg::err(id, "record start requires path");
                    }
                    let rc = w.record_start(&path);
                    if rc == 0 {
                        ReplyMsg::ok(id).with("path", JsonVal::Str(path))
                    } else {
                        ReplyMsg::err(id, format!("record_start failed rc={rc}"))
                    }
                } else {
                    let dur_ms = w.record_stop();
                    ReplyMsg::ok(id).with("durationMs", JsonVal::Int(dur_ms))
                }
            } else {
                ReplyMsg::err(id, "window backend unavailable")
            }
        }
        ControlCmd::SystemBars {
            status_px,
            nav_px,
            dark_status,
            dark_nav,
            ..
        } => {
            if let Some(w) = win {
                w.set_system_bars(status_px, nav_px, dark_status, dark_nav);
            }
            ReplyMsg::ok(id)
        }
        ControlCmd::Cursor {
            x,
            y,
            pressed,
            hide,
            ..
        } => {
            if let Some(w) = win {
                w.set_cursor(x, y, pressed, hide);
            }
            ReplyMsg::ok(id)
        }
        ControlCmd::WebView { op, web_id, raw, .. } => {
            if let Some(w) = win {
                let rc = w.dispatch_webview_cmd(&op, web_id, &raw);
                if rc == 0 {
                    ReplyMsg::ok(id).with("webId", JsonVal::Int(web_id as i64))
                } else {
                    ReplyMsg::err(id, format!("webview '{op}' failed rc={rc}"))
                }
            } else {
                ReplyMsg::err(id, "window backend unavailable")
            }
        }
        ControlCmd::Quit { .. } => {
            STOP_REQUESTED.store(true, Ordering::SeqCst);
            ReplyMsg::ok(id).with("exiting", JsonVal::Bool(true))
        }
    }
}

fn spawn_client_handler(stream: UnixStream, ctx: Arc<WorkerState>) {
    thread::spawn(move || {
        let _ = stream.set_nonblocking(false);
        let _ = stream.set_read_timeout(Some(Duration::from_millis(250)));
        let mut writer = match stream.try_clone() {
            Ok(s) => s,
            Err(_) => return,
        };
        let mut reader = BufReader::new(stream);
        let mut raw_buf: Vec<u8> = Vec::with_capacity(4096);
        while !STOP_REQUESTED.load(Ordering::Relaxed) {
            match reader.read_until(b'\n', &mut raw_buf) {
                Ok(0) => break,
                Ok(_) => {
                    if !raw_buf.ends_with(b"\n") {
                        continue;
                    }
                    let line = String::from_utf8_lossy(&raw_buf);
                    let reply = match ControlCmd::decode_line(&line) {
                        Ok(cmd) => handle_cmd(cmd, &ctx),
                        Err(e) => ReplyMsg::err(0, e),
                    };
                    raw_buf.clear();
                    if raw_buf.capacity() > 256 * 1024 {
                        raw_buf.shrink_to(4096);
                    }
                    if writeln!(writer, "{}", reply.encode_json()).is_err() {
                        break;
                    }
                    let _ = writer.flush();
                }
                Err(e)
                    if e.kind() == std::io::ErrorKind::WouldBlock
                        || e.kind() == std::io::ErrorKind::TimedOut =>
                {
                    continue;
                }
                Err(_) => break,
            }
        }
    });
}

fn forward_window_events(
    win: &WindowLib,
    ev_tx: &mut Option<UnixStream>,
    pipe: Option<&Arc<PreviewerPipe>>,
    input: Option<&Arc<InputDispatcher>>,
) {
    // Keep PreviewerPipe's viewport dimensions strictly synchronized with the window's
    // authoritative framebuffer size (g_dev_w x g_dev_h) so mouse/wheel events never double-scale.
    if let Some(p) = pipe {
        let st = win.get_stats();
        if st.width > 0 && st.height > 0 {
            let (cur_w, cur_h) = p.viewport_size();
            if cur_w != st.width as u32 || cur_h != st.height as u32 {
                p.update_dims(st.width as u32, st.height as u32, 0, 0);
            }
        }
    }

    let mut pending_utf16: Vec<u16> = Vec::new();
    let flush_chars = |buf: &mut Vec<u16>| {
        if !buf.is_empty() {
            let text = String::from_utf16_lossy(buf);
            if !text.is_empty() {
                if let Some(inp) = input {
                    inp.enqueue(InputAction::Text(text));
                }
            }
            buf.clear();
        }
    };

    while let Some(ev) = win.poll_event() {
        send_window_event(ev_tx, &ev);
        if ev.ev_type == HAPSIM_EV_CHAR {
            let u = ev.v as u32;
            if (1..=0xFFFF).contains(&u) {
                pending_utf16.push(u as u16);
            }
            continue;
        }
        flush_chars(&mut pending_utf16);
        match ev.ev_type {
            HAPSIM_EV_CLOSE => {
                STOP_REQUESTED.store(true, Ordering::SeqCst);
                break;
            }
            HAPSIM_EV_TOUCH_DOWN => {
                if let Some(inp) = input {
                    inp.enqueue(InputAction::Touch {
                        action: "down",
                        x: ev.x,
                        y: ev.y,
                    });
                }
            }
            HAPSIM_EV_TOUCH_MOVE => {
                if let Some(inp) = input {
                    inp.enqueue(InputAction::Touch {
                        action: "move",
                        x: ev.x,
                        y: ev.y,
                    });
                }
            }
            HAPSIM_EV_TOUCH_UP => {
                if let Some(inp) = input {
                    inp.enqueue(InputAction::Touch {
                        action: "up",
                        x: ev.x,
                        y: ev.y,
                    });
                }
            }
            HAPSIM_EV_WHEEL => {
                if let Some(inp) = input {
                    inp.enqueue(InputAction::Wheel {
                        x: ev.x,
                        y: ev.y,
                        delta_y: ev.v,
                    });
                }
            }
            HAPSIM_EV_BACK => {
                if let Some(inp) = input {
                    inp.enqueue(InputAction::Back);
                }
            }
            HAPSIM_EV_KEY => {
                if let Some(inp) = input {
                    inp.enqueue(InputAction::KeyCode {
                        code: ev.v as i32,
                        mods: ev.x as i32,
                    });
                }
            }
            HAPSIM_EV_RESIZE => {
                let nw = (ev.x.round() as i32).max(180) as u32;
                let nh = (ev.y.round() as i32).max(180) as u32;
                if let Some(inp) = input {
                    inp.enqueue(InputAction::Resize { w: nw, h: nh });
                }
            }
            HAPSIM_EV_COMMAND => {
                let tag = ev.x.round() as i32;
                match tag {
                    HAPSIM_CMD_SCREENSHOT => {
                        let out = std::env::temp_dir().join(format!(
                            "hapsim_shot_{}.png",
                            std::time::SystemTime::now()
                                .duration_since(std::time::UNIX_EPOCH)
                                .map(|d| d.as_secs())
                                .unwrap_or(0)
                        ));
                        let _ = win.save_png(&out.to_string_lossy());
                        eprintln!("[hapsim-worker] saved screenshot: {}", out.display());
                    }
                    HAPSIM_CMD_APPEARANCE => {
                        if let Some(inp) = input {
                            inp.enqueue(InputAction::Appearance("toggle".into()));
                        }
                    }
                    HAPSIM_CMD_BACK => {
                        if let Some(inp) = input {
                            inp.enqueue(InputAction::Back);
                        }
                    }
                    _ => {}
                }
            }
            _ => {}
        }
    }
    flush_chars(&mut pending_utf16);
}

fn run_bench_shm(cfg: &WorkerConfig) -> Result<(), String> {
    let w = cfg.width as u32;
    let h = cfg.height as u32;
    let bytes = (w as usize) * (h as usize) * 4;
    let shm_path = if cfg.shm_path.as_os_str().is_empty() {
        std::env::temp_dir().join(format!("hapsim_worker_bench_{}.bin", std::process::id()))
    } else {
        cfg.shm_path.clone()
    };

    let mut writer = ShmWriter::create_ephemeral(&shm_path, cfg.slot_capacity)
        .map_err(|e| format!("ShmWriter::create failed: {e}"))?;
    let mut reader = ShmReader::open(&shm_path, false, cfg.slot_capacity)
        .map_err(|e| format!("ShmReader::open failed: {e}"))?;

    // Build realistic non-constant 1080x2340 BGRA frame
    let mut frame = vec![0u8; bytes];
    for (idx, px) in frame.chunks_exact_mut(4).enumerate() {
        px[0] = (idx & 0xFF) as u8;
        px[1] = ((idx >> 8) & 0xFF) as u8;
        px[2] = 0xCC;
        px[3] = 0xFF;
    }

    // Warm up all 3 ring slots (page fault once)
    for i in 0..3u64 {
        writer
            .write_bgra(&frame, w, h, i + 1)
            .map_err(|e| format!("warmup write: {e}"))?;
        let _ = reader.poll_next().ok_or("warmup read missed")?;
    }

    let iters = cfg.bench_frames.max(10);
    let t0 = Instant::now();
    for i in 0..iters {
        writer
            .write_bgra(&frame, w, h, (i + 100) as u64)
            .map_err(|e| format!("write failed: {e}"))?;
        let view = reader.poll_next().ok_or("reader missed frame")?;
        if view.pixels.len() != bytes || !view.is_consistent() {
            return Err("frame consistency check failed".to_string());
        }
    }
    let total = t0.elapsed();
    let avg_us = total.as_secs_f64() * 1e6 / (iters as f64);
    println!(
        "BENCH_SHM_OK dims={}x{} bytes={} frames={} total_ms={:.2} avg_us={:.1} fps={:.1}",
        w,
        h,
        bytes,
        iters,
        total.as_secs_f64() * 1000.0,
        avg_us,
        1e6 / avg_us
    );
    if avg_us >= 1000.0 {
        return Err(format!("avg frame write+read {avg_us:.1} us >= 1000 us target"));
    }
    Ok(())
}

fn run_self_test(cfg: &WorkerConfig) -> Result<(), String> {
    let shm_path = std::env::temp_dir().join(format!("hapsim_worker_st_{}.bin", std::process::id()));
    let sock_path = std::env::temp_dir().join(format!("hapsim_worker_st_{}.sock", std::process::id()));
    let shot_path = std::env::temp_dir().join(format!("hapsim_worker_st_{}.png", std::process::id()));

    let dylib_path = cfg
        .window_dylib
        .clone()
        .or_else(WindowLib::find_default_dylib)
        .ok_or("libhapsim_window.dylib not found (run make -C native/window)")?;
    let win = Arc::new(WindowLib::load(&dylib_path)?);
    let rc = win.create(cfg.width, cfg.height, cfg.scale, true, 0, false, "hapsim-self-test", "");
    if rc != 0 {
        return Err(format!("hapsim_win_create headless failed rc={rc}"));
    }

    let mut writer = ShmWriter::create_ephemeral(&shm_path, cfg.slot_capacity)
        .map_err(|e| format!("ShmWriter: {e}"))?;
    let mut reader = ShmReader::open(&shm_path, false, cfg.slot_capacity)
        .map_err(|e| format!("ShmReader: {e}"))?;
    let metrics = Arc::new(Metrics::new());

    // Push 3 real BGRA frames and present zero-copy via libhapsim_window headless backend
    let w = cfg.width as u32;
    let h = cfg.height as u32;
    let mut bgra = vec![0u8; (w * h * 4) as usize];
    for px in bgra.chunks_exact_mut(4) {
        px.copy_from_slice(&[0xE0, 0x7A, 0x20, 0xFF]); // vivid blue-orange
    }
    for i in 1..=3u64 {
        writer
            .write_bgra(&bgra, w, h, i * 16_000_000)
            .map_err(|e| format!("write_bgra: {e}"))?;
        let t0 = Instant::now();
        let view = reader.poll_next().ok_or("poll_next empty")?;
        let prc = win.present_bgra(
            view.pixels,
            view.meta.width as i32,
            view.meta.height as i32,
            view.meta.stride as i32,
        );
        if prc != 0 {
            return Err(format!("present_bgra rc={prc}"));
        }
        metrics.frames_presented.fetch_add(1, Ordering::Relaxed);
        metrics
            .total_present_ns
            .fetch_add(t0.elapsed().as_nanos() as u64, Ordering::Relaxed);
        metrics.last_seq.store(view.meta.seq, Ordering::Relaxed);
        metrics.last_frame_w.store(view.meta.width as u64, Ordering::Relaxed);
        metrics.last_frame_h.store(view.meta.height as u64, Ordering::Relaxed);
    }

    // Start IPC server and verify shot + info + window_stats + quit roundtrip over Unix Socket
    let srv = IpcServer::bind(&sock_path).map_err(|e| format!("IpcServer: {e}"))?;
    let st_ctx = Arc::new(WorkerState {
        win: Some(Arc::clone(&win)),
        metrics: Arc::clone(&metrics),
        pipe: None,
        input: None,
    });
    let st_ctx_s = Arc::clone(&st_ctx);
    let srv_thread = thread::spawn(move || {
        let deadline = Instant::now() + Duration::from_secs(3);
        while Instant::now() < deadline && !STOP_REQUESTED.load(Ordering::Relaxed) {
            if let Ok(Some(stream)) = srv.try_accept() {
                spawn_client_handler(stream, Arc::clone(&st_ctx_s));
                break;
            }
            thread::sleep(Duration::from_millis(2));
        }
        while !STOP_REQUESTED.load(Ordering::Relaxed) && Instant::now() < deadline {
            thread::sleep(Duration::from_millis(5));
        }
    });

    let mut client = hapsim_ipc::IpcClient::connect(&sock_path, Duration::from_secs(2))
        .map_err(|e| format!("IpcClient connect: {e}"))?;
    let info = client
        .send_cmd(&ControlCmd::Info { id: 1 })
        .map_err(|e| format!("info cmd: {e}"))?;
    if info.get_bool("ok") != Some(true) || info.get_i64("frames") != Some(3) {
        return Err(format!("unexpected info reply: {}", info.to_json_string()));
    }
    let shot = client
        .send_cmd(&ControlCmd::Shot {
            id: 2,
            path: shot_path.to_string_lossy().into_owned(),
        })
        .map_err(|e| format!("shot cmd: {e}"))?;
    if shot.get_bool("ok") != Some(true) {
        return Err(format!("shot failed: {}", shot.to_json_string()));
    }
    let png_meta = std::fs::metadata(&shot_path).map_err(|e| format!("png missing: {e}"))?;
    if png_meta.len() < 100 {
        return Err(format!("png unexpectedly small: {}B", png_meta.len()));
    }
    let _ = client.send_cmd(&ControlCmd::Quit { id: 3 });
    let _ = srv_thread.join();
    win.destroy();
    let _ = std::fs::remove_file(&shot_path);
    println!(
        "SELF_TEST_OK frames=3 png_bytes={} dims={}x{}",
        png_meta.len(),
        w,
        h
    );
    Ok(())
}

fn main() {
    unsafe {
        // Only register graceful shutdown signals; NEVER hijack SIGSEGV/SIGBUS/SIGILL!
        signal(SIGINT, handle_termination_signal);
        signal(SIGTERM, handle_termination_signal);
    }

    let cfg = match parse_args() {
        Ok(c) => c,
        Err(e) => {
            eprintln!("[hapsim-worker] {e}");
            std::process::exit(2);
        }
    };

    if cfg.bench_shm {
        if let Err(e) = run_bench_shm(&cfg) {
            eprintln!("[hapsim-worker] bench failed: {e}");
            std::process::exit(1);
        }
        return;
    }

    if cfg.self_test {
        if let Err(e) = run_self_test(&cfg) {
            eprintln!("[hapsim-worker] self-test failed: {e}");
            std::process::exit(1);
        }
        return;
    }

    if cfg.shm_path.as_os_str().is_empty() {
        eprintln!("[hapsim-worker] --shm PATH is required");
        std::process::exit(2);
    }

    spawn_parent_watchdog();

    let reader = match ShmReader::open(&cfg.shm_path, true, cfg.slot_capacity) {
        Ok(r) => r,
        Err(e) => {
            eprintln!("[hapsim-worker] ShmReader::open({}) failed: {e}", cfg.shm_path.display());
            std::process::exit(1);
        }
    };

    // Load native Cocoa/IOSurface window library on macOS if available
    let win: Option<Arc<WindowLib>> = cfg
        .window_dylib
        .clone()
        .or_else(WindowLib::find_default_dylib)
        .and_then(|p| match WindowLib::load(&p) {
            Ok(lib) => {
                let rc = lib.create(
                    cfg.width,
                    cfg.height,
                    cfg.scale,
                    cfg.headless,
                    cfg.window_mode,
                    cfg.float_on_top,
                    &cfg.title,
                    &cfg.subtitle,
                );
                if rc != 0 {
                    eprintln!("[hapsim-worker] hapsim_win_create failed rc={rc}");
                    None
                } else {
                    if let Some(ref so) = cfg.shm_out {
                        let _ = lib.set_shm_out(&so.to_string_lossy());
                    }
                    Some(Arc::new(lib))
                }
            }
            Err(e) => {
                eprintln!("[hapsim-worker] warning: {e} (running in pure SHM headless mode)");
                None
            }
        });

    let metrics = Arc::new(Metrics::new());
    let stop_flag = Arc::new(AtomicBool::new(false));

    // Optional native Previewer commandPipe server (zero-hop input/inspector/resize/appearance)
    let orig_w = if cfg.orig_width > 0 { cfg.orig_width } else { cfg.width };
    let orig_h = if cfg.orig_height > 0 { cfg.orig_height } else { cfg.height };
    let pipe = resolve_pipe_path(
        cfg.previewer_pipe.as_deref(),
        cfg.previewer_sock_name.as_deref(),
    )
    .and_then(|p| {
        match PreviewerPipe::bind(
            p.clone(),
            cfg.width.max(1) as u32,
            cfg.height.max(1) as u32,
            orig_w.max(1) as u32,
            orig_h.max(1) as u32,
            Arc::clone(&stop_flag),
        ) {
            Ok(pp) => {
                eprintln!("[hapsim-worker] commandPipe listening at {}", p.display());
                Some(pp)
            }
            Err(e) => {
                eprintln!("[hapsim-worker] commandPipe bind({}) failed: {e}", p.display());
                None
            }
        }
    });
    let input_disp = pipe.as_ref().map(|p| Arc::new(InputDispatcher::start(Arc::clone(p))));

    let worker_state = Arc::new(WorkerState {
        win: win.clone(),
        metrics: Arc::clone(&metrics),
        pipe: pipe.clone(),
        input: input_disp.clone(),
    });

    // Optional Previewer WebSocket drain thread (keeps Previewer state machine happy & JPEG fallback)
    let shm_frames_seen = Arc::new(AtomicU64::new(0));
    let ws_thread = cfg.previewer_ws_port.map(|port| {
        spawn_ws_drain(
            port,
            Arc::clone(&stop_flag),
            win.clone(),
            Arc::clone(&shm_frames_seen),
        )
    });

    // Optional WKWebView bidirectional Unix Socket SERVER (Previewer HAPSIM_WEBVIEW_SOCK connects here)
    let wv_hub = Arc::new(WebViewHub::new());
    let wv_cb_ptr: Option<*const WebViewHub> = if let Some(ref w) = win {
        if cfg.webview_sock.is_some() {
            let ptr = Arc::into_raw(Arc::clone(&wv_hub));
            w.webview_set_callback(on_webview_event, ptr as *mut c_void);
            Some(ptr)
        } else {
            None
        }
    } else {
        None
    };
    let webview_thread = match (&win, &cfg.webview_sock) {
        (Some(ref w), Some(ref wsock)) => {
            Some(spawn_webview_server(wsock.clone(), Arc::clone(w), Arc::clone(&wv_hub)))
        }
        _ => None,
    };

    // Optional window input event forwarder -> Go control plane (--event-sock)
    let mut ev_tx = cfg
        .event_sock
        .as_deref()
        .and_then(connect_event_sock_with_retry);

    // 1. Spawn zero-copy SHM frame consumer thread
    let win_frame = win.clone();
    let metrics_frame = Arc::clone(&metrics);
    let pipe_frame = pipe.clone();
    let shm_seen_frame = Arc::clone(&shm_frames_seen);
    let frame_thread = thread::spawn(move || {
        let mut reader = reader;
        while !STOP_REQUESTED.load(Ordering::Relaxed) {
            if let Some(view) = reader.wait_next(Duration::from_millis(4)) {
                let t0 = Instant::now();
                let fw = view.meta.width;
                let fh = view.meta.height;
                if let Some(ref w) = win_frame {
                    let _ = w.present_bgra(
                        view.pixels,
                        fw as i32,
                        fh as i32,
                        view.meta.stride as i32,
                    );
                }
                if let Some(ref p) = pipe_frame {
                    let (cur_w, cur_h) = p.viewport_size();
                    if fw > 0 && fh > 0 && (cur_w != fw || cur_h != fh) {
                        p.update_dims(fw, fh, 0, 0);
                    }
                }
                let dt = t0.elapsed().as_nanos() as u64;
                shm_seen_frame.fetch_add(1, Ordering::Relaxed);
                metrics_frame.frames_presented.fetch_add(1, Ordering::Relaxed);
                metrics_frame.total_present_ns.fetch_add(dt, Ordering::Relaxed);
                metrics_frame.last_seq.store(view.meta.seq, Ordering::Relaxed);
                metrics_frame.last_frame_w.store(fw as u64, Ordering::Relaxed);
                metrics_frame.last_frame_h.store(fh as u64, Ordering::Relaxed);
            }
        }
    });

    // 2. Spawn Unix Domain Socket IPC control server thread
    let ipc_thread = cfg.control_sock.clone().map(|sock_path| {
        let st_ipc = Arc::clone(&worker_state);
        thread::spawn(move || {
            let srv = match IpcServer::bind(&sock_path) {
                Ok(s) => s,
                Err(e) => {
                    eprintln!("[hapsim-worker] IpcServer::bind({}) failed: {e}", sock_path.display());
                    return;
                }
            };
            while !STOP_REQUESTED.load(Ordering::Relaxed) {
                match srv.try_accept() {
                    Ok(Some(stream)) => {
                        spawn_client_handler(stream, Arc::clone(&st_ipc));
                    }
                    Ok(None) => thread::sleep(Duration::from_millis(2)),
                    Err(_) => thread::sleep(Duration::from_millis(10)),
                }
            }
        })
    });

    eprintln!(
        "[hapsim-worker] ready pid={} shm={} headless={} dims={}x{}",
        std::process::id(),
        cfg.shm_path.display(),
        cfg.headless,
        cfg.width,
        cfg.height
    );

    // 3. Main thread drives Cocoa NSApp event loop (windowed) or drains posted events (headless)
    if let Some(ref w) = win {
        if !cfg.headless {
            while !STOP_REQUESTED.load(Ordering::Relaxed) {
                let tick_t0 = Instant::now();
                w.pump_events(8);
                forward_window_events(w, &mut ev_tx, pipe.as_ref(), input_disp.as_ref());
                metrics.record_ui_heartbeat(tick_t0.elapsed());
            }
        } else {
            while !STOP_REQUESTED.load(Ordering::Relaxed) {
                let tick_t0 = Instant::now();
                forward_window_events(w, &mut ev_tx, pipe.as_ref(), input_disp.as_ref());
                metrics.record_ui_heartbeat(tick_t0.elapsed());
                thread::sleep(Duration::from_millis(8));
            }
        }
    } else {
        while !STOP_REQUESTED.load(Ordering::Relaxed) {
            metrics.record_ui_heartbeat(Duration::from_millis(0));
            thread::sleep(Duration::from_millis(20));
        }
    }

    // Stop all background threads cleanly with bounded wait BEFORE tearing down window
    stop_flag.store(true, Ordering::SeqCst);
    if let Some(ref inp) = input_disp {
        inp.shutdown();
    }
    if let Some(ref p) = pipe {
        p.shutdown();
    }
    let join_bounded = |h: thread::JoinHandle<()>, ms: u64| {
        let dl = Instant::now() + Duration::from_millis(ms);
        while !h.is_finished() && Instant::now() < dl {
            thread::sleep(Duration::from_millis(2));
        }
        if h.is_finished() {
            let _ = h.join();
        }
    };
    join_bounded(frame_thread, 150);
    if let Some(t) = ipc_thread {
        join_bounded(t, 150);
    }
    if let Some(t) = webview_thread {
        join_bounded(t, 150);
    }
    drop(ws_thread);
    if let Some(ref p) = cfg.control_sock {
        let _ = std::fs::remove_file(p);
    }
    if let Some(ref p) = cfg.webview_sock {
        let _ = std::fs::remove_file(p);
    }
    if let Some(ref w) = win {
        w.stop();
        w.destroy();
    }
    if let Some(ptr) = wv_cb_ptr {
        unsafe {
            let _ = Arc::from_raw(ptr);
        }
    }
    std::process::exit(0);
}
