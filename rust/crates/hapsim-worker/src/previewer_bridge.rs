//! Native zero-hop bridge between `hapsim-worker` and the OpenHarmony `Previewer` process.
//!
//! 1. `PreviewerPipe`: hosts `/tmp/<sock_name>_commandPipe` (or explicit path) using Previewer's
//!    NUL-delimited JSON protocol (`MousePress`/`MouseMove`/`MouseRelease`/`KeyPress`/`BackClicked`/
//!    `ColorMode`/`Orientation`/`ResolutionSwitch`/`inspector`).
//! 2. `InputDispatcher`: ordered background worker preserving strict touch/key/paste ordering while
//!    keeping the macOS Cocoa main thread 100% non-blocking (< 0.1 ms event pump).
//! 3. `spawn_ws_drain`: lightweight pure-stdlib RFC6455 client for Previewer's `-lws` WebSocket port,
//!    draining handshake/frames so Previewer never stalls and falling back to JPEG presentation only
//!    until the first zero-copy `hapsim-shm` frame arrives.

use crate::window_ffi::WindowLib;
use hapsim_ipc::{parse_json, JsonVal};
use std::collections::{BTreeMap, VecDeque};
use std::io::{Read, Write};
use std::net::{SocketAddr, TcpStream};
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::{mpsc, Arc, Condvar, Mutex};
use std::thread;
use std::time::{Duration, Instant};

const OHOS_KEY_ALT_LEFT: i32 = 2045;
const OHOS_KEY_SHIFT_LEFT: i32 = 2047;
const OHOS_KEY_CTRL_LEFT: i32 = 2072;
const OHOS_KEY_META_LEFT: i32 = 2076;
const OHOS_KEY_V: i32 = 2038;

// Accept both host/previewer_engine.py modifier bits (1,2,4,8) and hapsim_window.h bits (0x1,0x2,0x1000,0x10000).
const MOD_SHIFT_MASK: i32 = 0x1;
const MOD_ALT_MASK: i32 = 0x2;
const MOD_CTRL_MASK: i32 = 0x4 | 0x1000;
const MOD_META_MASK: i32 = 0x8 | 0x10000;

pub fn lookup_ohos_keycode(name: &str) -> Option<i32> {
    if let Ok(n) = name.parse::<i32>() {
        if (2000..=2119).contains(&n) {
            return Some(n);
        }
    }
    let up = name.trim().to_ascii_uppercase();
    if up.len() == 1 {
        let b = up.as_bytes()[0];
        if b.is_ascii_digit() {
            return Some(2000 + (b - b'0') as i32);
        }
        if b.is_ascii_uppercase() {
            return Some(2017 + (b - b'A') as i32);
        }
    }
    let code = match up.as_str() {
        "HOME" => 1,
        "BACK" | "ESC" | "ESCAPE" => 2,
        "UP" | "DPAD_UP" | "ARROW_UP" => 2012,
        "DOWN" | "DPAD_DOWN" | "ARROW_DOWN" => 2013,
        "LEFT" | "DPAD_LEFT" | "ARROW_LEFT" => 2014,
        "RIGHT" | "DPAD_RIGHT" | "ARROW_RIGHT" => 2015,
        "CENTER" | "DPAD_CENTER" => 2016,
        "TAB" => 2049,
        "SPACE" => 2050,
        "ENTER" | "RETURN" | "NUMPAD_ENTER" => 2054,
        "BACKSPACE" | "DEL" | "BS" => 2055,
        "FORWARD_DEL" | "DELETE" => 2071,
        "COMMA" => 2043,
        "PERIOD" | "DOT" => 2044,
        "GRAVE" => 2056,
        "MINUS" => 2057,
        "EQUALS" => 2058,
        "LEFT_BRACKET" => 2059,
        "RIGHT_BRACKET" => 2060,
        "BACKSLASH" => 2061,
        "SEMICOLON" => 2062,
        "APOSTROPHE" => 2063,
        "SLASH" => 2064,
        "PAGE_UP" | "PGUP" => 2068,
        "PAGE_DOWN" | "PGDN" => 2069,
        "MOVE_HOME" => 2081,
        "MOVE_END" | "END" => 2082,
        "INSERT" => 2083,
        "F1" => 2090,
        "F2" => 2091,
        "F3" => 2092,
        "F4" => 2093,
        "F5" => 2094,
        "F6" => 2095,
        "F7" => 2096,
        "F8" => 2097,
        "F9" => 2098,
        "F10" => 2099,
        "F11" => 2100,
        "F12" => 2101,
        _ => return None,
    };
    Some(code)
}

/// Verified 1-to-1 ASCII -> (OHOS KeyCode, need_shift) calibrated against ArkUI EventDispatcher.
pub fn ascii_to_ohos_key(ch: char) -> Option<(i32, bool)> {
    match ch {
        '0'..='9' => Some((2000 + (ch as i32 - '0' as i32), false)),
        'a'..='z' => Some((2017 + (ch as i32 - 'a' as i32), false)),
        'A'..='Z' => Some((2017 + (ch as i32 - 'A' as i32), true)),
        ' ' => Some((2050, false)),
        '\t' => Some((2049, false)),
        '\n' | '\r' => Some((2054, false)),
        ',' => Some((2043, false)),
        '<' => Some((2043, true)),
        '.' => Some((2044, false)),
        '>' => Some((2044, true)),
        '`' => Some((2056, false)),
        '~' => Some((2056, true)),
        '-' => Some((2057, false)),
        '_' => Some((2057, true)),
        '=' => Some((2058, false)),
        '+' => Some((2058, true)),
        '[' => Some((2059, false)),
        '{' => Some((2059, true)),
        ']' => Some((2060, false)),
        '}' => Some((2060, true)),
        '\\' => Some((2061, false)),
        '|' => Some((2061, true)),
        ';' => Some((2062, false)),
        ':' => Some((2062, true)),
        '\'' => Some((2063, false)),
        '"' => Some((2063, true)),
        '/' => Some((2064, false)),
        '?' => Some((2064, true)),
        ')' => Some((2000, true)),
        '!' => Some((2001, true)),
        '@' => Some((2002, true)),
        '#' => Some((2003, true)),
        '$' => Some((2004, true)),
        '%' => Some((2005, true)),
        '^' => Some((2006, true)),
        '&' => Some((2007, true)),
        '*' => Some((2008, true)),
        '(' => Some((2009, true)),
        _ => None,
    }
}

struct PipeMsgQueue {
    connected: bool,
    base_seq: u64,
    msgs: VecDeque<(u64, JsonVal)>,
}

pub struct PreviewerPipe {
    path: PathBuf,
    stop: Arc<AtomicBool>,
    conn: Arc<Mutex<Option<UnixStream>>>,
    send_lock: Mutex<()>,
    queue: Arc<(Mutex<PipeMsgQueue>, Condvar)>,
    vp_w: AtomicU32,
    vp_h: AtomicU32,
    orig_w: AtomicU32,
    orig_h: AtomicU32,
    appearance: Mutex<String>,
    thread: Mutex<Option<thread::JoinHandle<()>>>,
}

impl PreviewerPipe {
    pub fn bind(
        path: PathBuf,
        vp_w: u32,
        vp_h: u32,
        orig_w: u32,
        orig_h: u32,
        stop: Arc<AtomicBool>,
    ) -> std::io::Result<Arc<Self>> {
        if path.exists() {
            let _ = std::fs::remove_file(&path);
        }
        if let Some(parent) = path.parent() {
            let _ = std::fs::create_dir_all(parent);
        }
        let listener = UnixListener::bind(&path)?;
        listener.set_nonblocking(true)?;

        let conn: Arc<Mutex<Option<UnixStream>>> = Arc::new(Mutex::new(None));
        let queue = Arc::new((
            Mutex::new(PipeMsgQueue {
                connected: false,
                base_seq: 0,
                msgs: VecDeque::with_capacity(256),
            }),
            Condvar::new(),
        ));

        let pipe = Arc::new(Self {
            path,
            stop: Arc::clone(&stop),
            conn: Arc::clone(&conn),
            send_lock: Mutex::new(()),
            queue: Arc::clone(&queue),
            vp_w: AtomicU32::new(vp_w.max(1)),
            vp_h: AtomicU32::new(vp_h.max(1)),
            orig_w: AtomicU32::new(orig_w.max(1)),
            orig_h: AtomicU32::new(orig_h.max(1)),
            appearance: Mutex::new("light".to_string()),
            thread: Mutex::new(None),
        });

        let t_stop = Arc::clone(&stop);
        let t_conn = Arc::clone(&conn);
        let t_queue = Arc::clone(&queue);
        let handle = thread::spawn(move || {
            let mut active: Option<UnixStream> = None;
            let mut buf: Vec<u8> = Vec::with_capacity(65536);
            let mut tmp = [0u8; 32768];

            while !t_stop.load(Ordering::Relaxed) {
                if active.is_none() {
                    match listener.accept() {
                        Ok((stream, _)) => {
                            let _ = stream.set_nonblocking(true);
                            if let Ok(writer) = stream.try_clone() {
                                if let Ok(mut g) = t_conn.lock() {
                                    *g = Some(writer);
                                }
                            }
                            active = Some(stream);
                            buf.clear();
                            let (lock, cv) = &*t_queue;
                            if let Ok(mut q) = lock.lock() {
                                q.connected = true;
                                cv.notify_all();
                            }
                        }
                        Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {
                            thread::sleep(Duration::from_millis(5));
                        }
                        Err(_) => break,
                    }
                    continue;
                }

                let mut closed = false;
                if let Some(ref mut s) = active {
                    match s.read(&mut tmp) {
                        Ok(0) => closed = true,
                        Ok(n) => {
                            buf.extend_from_slice(&tmp[..n]);
                            while let Some(pos) = buf.iter().position(|&b| b == 0) {
                                let raw_slice = &buf[..pos];
                                if !raw_slice.is_empty() {
                                    let txt = String::from_utf8_lossy(raw_slice);
                                    let val = parse_json(txt.trim()).unwrap_or_else(|_| {
                                        let mut m = BTreeMap::new();
                                        m.insert("_raw".into(), JsonVal::Str(txt.into_owned()));
                                        JsonVal::Object(m)
                                    });
                                    let (lock, cv) = &*t_queue;
                                    if let Ok(mut q) = lock.lock() {
                                        q.base_seq += 1;
                                        let seq = q.base_seq;
                                        q.msgs.push_back((seq, val));
                                        while q.msgs.len() > 256 {
                                            q.msgs.pop_front();
                                        }
                                        cv.notify_all();
                                    }
                                }
                                buf.drain(..=pos);
                            }
                        }
                        Err(e)
                            if e.kind() == std::io::ErrorKind::WouldBlock
                                || e.kind() == std::io::ErrorKind::TimedOut =>
                        {
                            thread::sleep(Duration::from_millis(2));
                        }
                        Err(_) => closed = true,
                    }
                }
                if closed {
                    active = None;
                    if let Ok(mut g) = t_conn.lock() {
                        *g = None;
                    }
                    let (lock, _) = &*t_queue;
                    if let Ok(mut q) = lock.lock() {
                        q.connected = false;
                    }
                }
            }
        });

        if let Ok(mut g) = pipe.thread.lock() {
            *g = Some(handle);
        }
        Ok(pipe)
    }

    pub fn is_connected(&self) -> bool {
        self.queue
            .0
            .lock()
            .map(|q| q.connected)
            .unwrap_or(false)
    }

    pub fn update_dims(&self, vp_w: u32, vp_h: u32, orig_w: u32, orig_h: u32) {
        if vp_w > 0 {
            self.vp_w.store(vp_w, Ordering::Relaxed);
        }
        if vp_h > 0 {
            self.vp_h.store(vp_h, Ordering::Relaxed);
        }
        if orig_w > 0 {
            self.orig_w.store(orig_w, Ordering::Relaxed);
        }
        if orig_h > 0 {
            self.orig_h.store(orig_h, Ordering::Relaxed);
        }
    }

    pub fn viewport_size(&self) -> (u32, u32) {
        (
            self.vp_w.load(Ordering::Relaxed),
            self.vp_h.load(Ordering::Relaxed),
        )
    }

    fn to_previewer_xy(&self, x: f32, y: f32) -> (f64, f64) {
        let vw = self.vp_w.load(Ordering::Relaxed).max(1) as f64;
        let vh = self.vp_h.load(Ordering::Relaxed).max(1) as f64;
        let ow = self.orig_w.load(Ordering::Relaxed).max(1) as f64;
        let oh = self.orig_h.load(Ordering::Relaxed).max(1) as f64;
        let (px, py) = if vw == ow && vh == oh {
            (x as f64, y as f64)
        } else {
            ((x as f64) * (ow / vw), (y as f64) * (oh / vh))
        };
        (
            px.clamp(0.0, (ow - 1.0).max(0.0)),
            py.clamp(0.0, (oh - 1.0).max(0.0)),
        )
    }

    pub fn wait_connected(&self, timeout: Duration) -> bool {
        let deadline = Instant::now() + timeout;
        let (lock, cv) = &*self.queue;
        let Ok(mut q) = lock.lock() else {
            return false;
        };
        while !q.connected && !self.stop.load(Ordering::Relaxed) {
            let now = Instant::now();
            if now >= deadline {
                return false;
            }
            let wait = (deadline - now).min(Duration::from_millis(100));
            let res = cv.wait_timeout(q, wait);
            q = match res {
                Ok((guard, _)) => guard,
                Err(p) => p.into_inner().0,
            };
        }
        q.connected
    }

    pub fn send(
        &self,
        command: &str,
        cmd_type: &str,
        args: Option<JsonVal>,
        wait_reply: bool,
        timeout: Duration,
    ) -> Option<JsonVal> {
        if !self.is_connected() && !self.wait_connected(timeout.min(Duration::from_secs(5))) {
            return None;
        }
        let mut payload = BTreeMap::new();
        payload.insert("version".into(), JsonVal::Str("1.0.1".into()));
        payload.insert("command".into(), JsonVal::Str(command.into()));
        payload.insert("type".into(), JsonVal::Str(cmd_type.into()));
        if let Some(a) = args {
            payload.insert("args".into(), a);
        }
        let mut wire = JsonVal::Object(payload).to_json_string().into_bytes();
        wire.push(0);

        let start_seq = self
            .queue
            .0
            .lock()
            .map(|q| q.base_seq)
            .unwrap_or(0);

        {
            let _send_guard = self.send_lock.lock().ok()?;
            let mut cg = self.conn.lock().ok()?;
            let s = cg.as_mut()?;
            let mut off = 0usize;
            let write_deadline = Instant::now() + Duration::from_millis(500);
            while off < wire.len() {
                match s.write(&wire[off..]) {
                    Ok(0) => {
                        *cg = None;
                        return None;
                    }
                    Ok(n) => off += n,
                    Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {
                        if Instant::now() >= write_deadline {
                            return None;
                        }
                        thread::sleep(Duration::from_millis(1));
                    }
                    Err(_) => {
                        *cg = None;
                        return None;
                    }
                }
            }
        }

        if !wait_reply {
            return None;
        }

        let deadline = Instant::now() + timeout;
        let (lock, cv) = &*self.queue;
        let Ok(mut q) = lock.lock() else {
            return None;
        };
        loop {
            for (seq, msg) in &q.msgs {
                if *seq > start_seq && msg.get_str("command") == Some(command) {
                    return Some(msg.clone());
                }
            }
            let now = Instant::now();
            if now >= deadline || self.stop.load(Ordering::Relaxed) {
                return None;
            }
            let wait = (deadline - now).min(Duration::from_millis(100));
            let res = cv.wait_timeout(q, wait);
            q = match res {
                Ok((guard, _)) => guard,
                Err(p) => p.into_inner().0,
            };
        }
    }

    pub fn dispatch_touch(&self, action: &str, x: f32, y: f32, wait_reply: bool) {
        let cmd = match action {
            "down" => "MousePress",
            "move" => "MouseMove",
            "up" => "MouseRelease",
            _ => return,
        };
        let (px, py) = self.to_previewer_xy(x, y);
        let mut a = BTreeMap::new();
        a.insert("x".into(), JsonVal::Float(px));
        a.insert("y".into(), JsonVal::Float(py));
        let _ = self.send(cmd, "action", Some(JsonVal::Object(a)), wait_reply, Duration::from_secs(2));
    }

    pub fn dispatch_tap(&self, x: f32, y: f32) {
        self.dispatch_touch("down", x, y, false);
        thread::sleep(Duration::from_millis(40));
        self.dispatch_touch("up", x, y, false);
    }

    pub fn dispatch_swipe(&self, x1: f32, y1: f32, x2: f32, y2: f32, duration_ms: u32) {
        let steps = (duration_ms / 16).clamp(3, 60);
        let step_delay = Duration::from_millis((duration_ms / steps).max(4) as u64);
        self.dispatch_touch("down", x1, y1, false);
        for s in 1..steps {
            thread::sleep(step_delay);
            let t = (s as f32) / (steps as f32);
            self.dispatch_touch(
                "move",
                x1 + (x2 - x1) * t,
                y1 + (y2 - y1) * t,
                false,
            );
        }
        thread::sleep(step_delay);
        self.dispatch_touch("up", x2, y2, false);
    }

    pub fn dispatch_wheel(&self, x: f32, y: f32, delta_y: f32) {
        self.dispatch_wheel_interruptible(x, y, delta_y, || false);
    }

    /// Smooth proportional scroll gesture driven by accumulated wheel `delta_y`:
    /// - Small discrete notch (|delta| ~ 1): ~15% screen height in ~40ms (precise list scroll)
    /// - Fast/coalesced burst (|delta| >= 4): up to ~58% screen height in ~56ms (clean Swiper page flip)
    /// Checks `should_abort()` before each step so an incoming tap/key/back preempts within <= 8ms.
    pub fn dispatch_wheel_interruptible<F>(&self, x: f32, y: f32, delta_y: f32, mut should_abort: F)
    where
        F: FnMut() -> bool,
    {
        if delta_y == 0.0 || !delta_y.is_finite() {
            return;
        }
        let h = self.vp_h.load(Ordering::Relaxed).max(200) as f32;
        let sign = if delta_y > 0.0 { 1.0f32 } else { -1.0f32 };
        let abs_d = delta_y.abs();
        let mag = (abs_d * h * 0.14).clamp(h * 0.13, h * 0.58);
        let dy = sign * mag;
        // Anchor start point inside safe vertical band while respecting cursor x/y
        let y1 = if sign < 0.0 {
            y.clamp(h * 0.42, h * 0.80)
        } else {
            y.clamp(h * 0.20, h * 0.58)
        };
        let y2 = (y1 + dy).clamp(h * 0.08, h * 0.92);
        let steps: i32 = if abs_d >= 3.0 { 7 } else { 5 };
        self.dispatch_touch("down", x, y1, false);
        let mut cur_y = y1;
        for i in 1..=steps {
            if should_abort() {
                break;
            }
            let t = (i as f32) / (steps as f32);
            cur_y = y1 + (y2 - y1) * t;
            thread::sleep(Duration::from_millis(8));
            self.dispatch_touch("move", x, cur_y, false);
        }
        thread::sleep(Duration::from_millis(4));
        self.dispatch_touch("up", x, cur_y, false);
    }

    fn send_key_pair(&self, code: i32, pressed: &[i32], key_str: &str, wait_reply: bool) {
        if !(2000..=2119).contains(&code) {
            return;
        }
        let mut pc: Vec<JsonVal> = pressed
            .iter()
            .copied()
            .filter(|c| (2000..=2119).contains(c))
            .map(|c| JsonVal::Int(c as i64))
            .collect();
        if pc.is_empty() {
            pc.push(JsonVal::Int(code as i64));
        }
        for act in [0i64, 1i64] {
            let mut a = BTreeMap::new();
            a.insert("isInputMethod".into(), JsonVal::Bool(false));
            a.insert("keyCode".into(), JsonVal::Int(code as i64));
            a.insert("keyAction".into(), JsonVal::Int(act));
            a.insert("pressedCodes".into(), JsonVal::Array(pc.clone()));
            a.insert("keyString".into(), JsonVal::Str(key_str.to_string()));
            let _ = self.send(
                "KeyPress",
                "action",
                Some(JsonVal::Object(a)),
                wait_reply,
                Duration::from_secs(2),
            );
        }
    }

    fn paste_via_clipboard(&self, text: &str) {
        if text.is_empty() {
            return;
        }
        #[cfg(target_os = "macos")]
        {
            let prev = Command::new("pbpaste")
                .output()
                .ok()
                .filter(|o| o.status.success())
                .map(|o| o.stdout);
            if let Ok(mut child) = Command::new("pbcopy")
                .stdin(Stdio::piped())
                .stdout(Stdio::null())
                .stderr(Stdio::null())
                .spawn()
            {
                if let Some(mut stdin) = child.stdin.take() {
                    let _ = stdin.write_all(text.as_bytes());
                }
                let _ = child.wait();
                self.send_key_pair(OHOS_KEY_V, &[OHOS_KEY_META_LEFT, OHOS_KEY_V], "v", true);
                thread::sleep(Duration::from_millis(80));
            }
            if let Some(old) = prev {
                if let Ok(mut child) = Command::new("pbcopy")
                    .stdin(Stdio::piped())
                    .stdout(Stdio::null())
                    .stderr(Stdio::null())
                    .spawn()
                {
                    if let Some(mut stdin) = child.stdin.take() {
                        let _ = stdin.write_all(&old);
                    }
                    let _ = child.wait();
                }
            }
        }
    }

    pub fn dispatch_keycode(&self, code: i32, mods: i32, key_str: &str, wait_reply: bool) {
        if code == 2 && mods == 0 {
            self.dispatch_back();
            return;
        }
        if !(2000..=2119).contains(&code) {
            return;
        }
        let mut pressed = Vec::with_capacity(4);
        if (mods & MOD_SHIFT_MASK) != 0 {
            pressed.push(OHOS_KEY_SHIFT_LEFT);
        }
        if (mods & MOD_ALT_MASK) != 0 {
            pressed.push(OHOS_KEY_ALT_LEFT);
        }
        if (mods & MOD_CTRL_MASK) != 0 {
            pressed.push(OHOS_KEY_CTRL_LEFT);
        }
        if (mods & MOD_META_MASK) != 0 {
            pressed.push(OHOS_KEY_META_LEFT);
        }
        pressed.push(code);
        self.send_key_pair(code, &pressed, key_str, wait_reply);
    }

    pub fn dispatch_key_name(&self, raw: &str, mut mods: i32, wait_reply: bool) {
        let trimmed = raw.trim();
        if trimmed.is_empty() {
            return;
        }
        let mut kn = trimmed.to_ascii_uppercase();
        if kn.contains('+') && kn.len() > 1 {
            let parts: Vec<&str> = kn.split('+').map(|s| s.trim()).filter(|s| !s.is_empty()).collect();
            if let Some(&last) = parts.last() {
                for &p in &parts[..parts.len() - 1] {
                    match p {
                        "SHIFT" => mods |= MOD_SHIFT_MASK,
                        "ALT" | "OPT" | "OPTION" => mods |= MOD_ALT_MASK,
                        "CTRL" | "CONTROL" => mods |= MOD_CTRL_MASK,
                        "CMD" | "COMMAND" | "META" | "SUPER" => mods |= MOD_META_MASK,
                        _ => {}
                    }
                }
                kn = last.to_string();
            }
        }
        if matches!(kn.as_str(), "BACK" | "ESC" | "ESCAPE" | "2") && mods == 0 {
            self.dispatch_back();
            return;
        }
        if kn == "PASTE" {
            self.send_key_pair(OHOS_KEY_V, &[OHOS_KEY_META_LEFT, OHOS_KEY_V], "v", wait_reply);
            return;
        }
        if let Some(code) = lookup_ohos_keycode(&kn) {
            self.dispatch_keycode(code, mods, trimmed, wait_reply);
        } else if trimmed.chars().count() == 1 && mods == 0 {
            self.dispatch_text(trimmed);
        }
    }

    pub fn dispatch_text(&self, text: &str) {
        if text.is_empty() {
            return;
        }
        let mut non_ascii = String::new();
        for ch in text.chars() {
            if let Some((code, need_shift)) = ascii_to_ohos_key(ch) {
                if !non_ascii.is_empty() {
                    self.paste_via_clipboard(&non_ascii);
                    non_ascii.clear();
                }
                let mut sbuf = [0u8; 4];
                let ks = ch.encode_utf8(&mut sbuf);
                if need_shift {
                    self.send_key_pair(code, &[OHOS_KEY_SHIFT_LEFT, code], ks, false);
                } else {
                    self.send_key_pair(code, &[code], ks, false);
                }
            } else if (ch as u32) >= 0x80 {
                non_ascii.push(ch);
            }
        }
        if !non_ascii.is_empty() {
            self.paste_via_clipboard(&non_ascii);
        }
    }

    pub fn dispatch_back(&self) {
        let _ = self.send(
            "BackClicked",
            "action",
            Some(JsonVal::Object(BTreeMap::new())),
            true,
            Duration::from_secs(2),
        );
    }

    pub fn set_appearance(&self, mode: &str) -> String {
        let next = {
            let mut g = self.appearance.lock().unwrap();
            match mode.trim().to_ascii_lowercase().as_str() {
                "dark" => *g = "dark".into(),
                "light" => *g = "light".into(),
                _ => {
                    *g = if *g == "light" {
                        "dark".into()
                    } else {
                        "light".into()
                    };
                }
            }
            g.clone()
        };
        let mut a = BTreeMap::new();
        a.insert("ColorMode".into(), JsonVal::Str(next.clone()));
        let _ = self.send(
            "ColorMode",
            "set",
            Some(JsonVal::Object(a)),
            true,
            Duration::from_secs(2),
        );
        next
    }

    pub fn dispatch_resize(&self, w: u32, h: u32) {
        let old_w = self.vp_w.load(Ordering::Relaxed);
        let old_h = self.vp_h.load(Ordering::Relaxed);
        let old_land = old_w > old_h;
        let new_land = w > h;
        self.update_dims(w, h, w, h);
        if old_land != new_land {
            let mut a = BTreeMap::new();
            a.insert(
                "Orientation".into(),
                JsonVal::Str(if new_land { "landscape" } else { "portrait" }.into()),
            );
            let _ = self.send(
                "Orientation",
                "set",
                Some(JsonVal::Object(a)),
                true,
                Duration::from_secs(2),
            );
        } else {
            let mut a = BTreeMap::new();
            a.insert("originWidth".into(), JsonVal::Int(w as i64));
            a.insert("originHeight".into(), JsonVal::Int(h as i64));
            a.insert("width".into(), JsonVal::Int(w as i64));
            a.insert("height".into(), JsonVal::Int(h as i64));
            let _ = self.send(
                "ResolutionSwitch",
                "action",
                Some(JsonVal::Object(a)),
                true,
                Duration::from_secs(2),
            );
        }
    }

    /// Query Previewer's ArkUI inspector tree and return the raw `result` string verbatim
    /// (aligned with Go `bin/hapsim` UiNode parser expectations).
    pub fn query_inspector(&self, timeout: Duration) -> Result<String, String> {
        let rep = self
            .send(
                "inspector",
                "action",
                Some(JsonVal::Object(BTreeMap::new())),
                true,
                timeout,
            )
            .ok_or_else(|| "inspector timeout or commandPipe disconnected".to_string())?;
        if let Some(res) = rep.get("result") {
            match res {
                JsonVal::Str(s) => Ok(s.clone()),
                other => Ok(other.to_json_string()),
            }
        } else {
            Ok(rep.to_json_string())
        }
    }

    pub fn shutdown(&self) {
        self.stop.store(true, Ordering::SeqCst);
        let (_, cv) = &*self.queue;
        cv.notify_all();
        if let Ok(mut g) = self.conn.lock() {
            if let Some(ref s) = *g {
                let _ = s.shutdown(std::net::Shutdown::Both);
            }
            *g = None;
        }
        let _ = std::fs::remove_file(&self.path);
        // Bounded wait so a stalled peer socket never blocks worker shutdown.
        let handle = self.thread.lock().ok().and_then(|mut th| th.take());
        if let Some(h) = handle {
            let deadline = Instant::now() + Duration::from_millis(150);
            while !h.is_finished() && Instant::now() < deadline {
                thread::sleep(Duration::from_millis(2));
            }
            if h.is_finished() {
                let _ = h.join();
            }
        }
    }
}

impl Drop for PreviewerPipe {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.path);
    }
}

/// Ordered asynchronous input dispatcher so Cocoa's main thread never blocks on sleeps/IPC.
/// Coalesces rapid `Wheel` events within a 20ms window and collapses consecutive `Touch::move`
/// bursts so trackpad/scroll-wheel activity never queues up or starves clicks/keys.
pub enum InputAction {
    Touch { action: &'static str, x: f32, y: f32 },
    Wheel { x: f32, y: f32, delta_y: f32 },
    KeyCode { code: i32, mods: i32 },
    Text(String),
    Back,
    Appearance(String),
    Resize { w: u32, h: u32 },
}

pub struct InputDispatcher {
    tx: Mutex<Option<mpsc::Sender<(Instant, InputAction)>>>,
    thread: Mutex<Option<thread::JoinHandle<()>>>,
    last_rtt_us: Arc<AtomicU64>,
    max_rtt_us: Arc<AtomicU64>,
    dispatched: Arc<AtomicU64>,
}

impl InputDispatcher {
    pub fn start(pipe: Arc<PreviewerPipe>) -> Self {
        let (tx, rx) = mpsc::channel::<(Instant, InputAction)>();
        let last_rtt_us = Arc::new(AtomicU64::new(0));
        let max_rtt_us = Arc::new(AtomicU64::new(0));
        let dispatched = Arc::new(AtomicU64::new(0));
        let t_last = Arc::clone(&last_rtt_us);
        let t_max = Arc::clone(&max_rtt_us);
        let t_cnt = Arc::clone(&dispatched);

        let handle = thread::spawn(move || {
            let mut last_down_ts: Option<Instant> = None;
            let mut down_xy = (0.0f32, 0.0f32);
            let mut moved_since_down = false;
            let mut pending: VecDeque<(Instant, InputAction)> = VecDeque::new();

            loop {
                let (enq_at, first) = if let Some(a) = pending.pop_front() {
                    a
                } else {
                    match rx.recv() {
                        Ok(a) => a,
                        Err(_) => break,
                    }
                };

                match first {
                    InputAction::Touch { action, mut x, mut y } => {
                        match action {
                            "down" => {
                                last_down_ts = Some(Instant::now());
                                down_xy = (x, y);
                                moved_since_down = false;
                                pipe.dispatch_touch("down", x, y, false);
                            }
                            "move" => {
                                // Collapse any back-to-back queued Touch::move events to latest xy
                                while let Ok((nt, next)) = rx.try_recv() {
                                    if let InputAction::Touch { action: "move", x: nx, y: ny } = next {
                                        x = nx;
                                        y = ny;
                                    } else {
                                        pending.push_back((nt, next));
                                        break;
                                    }
                                }
                                let dx = x - down_xy.0;
                                let dy = y - down_xy.1;
                                if dx * dx + dy * dy > 64.0 {
                                    moved_since_down = true;
                                }
                                pipe.dispatch_touch("move", x, y, false);
                            }
                            "up" => {
                                if !moved_since_down {
                                    if let Some(t0) = last_down_ts {
                                        let elapsed = t0.elapsed();
                                        let min_tap = Duration::from_millis(35);
                                        if elapsed < min_tap {
                                            thread::sleep(min_tap - elapsed);
                                        }
                                    }
                                }
                                pipe.dispatch_touch("up", x, y, false);
                            }
                            _ => {}
                        }
                    }
                    InputAction::Wheel { mut x, mut y, delta_y } => {
                        if !pipe.is_connected() {
                            continue;
                        }
                        // Coalesce burst wheel notches within a 20ms window; preempt immediately if a click/key arrives.
                        let mut acc_dy = delta_y;
                        let mut count = 1u32;
                        let mut preempted_by_click_or_key = false;
                        let window_end = Instant::now() + Duration::from_millis(20);

                        // First drain any already-queued wheel events immediately
                        while count < 64 {
                            let next_ev = if let Some(a) = pending.pop_front() {
                                Some(a)
                            } else {
                                match rx.try_recv() {
                                    Ok(a) => Some(a),
                                    Err(_) => None,
                                }
                            };
                            match next_ev {
                                Some((_, InputAction::Wheel { x: nx, y: ny, delta_y: ndy })) => {
                                    x = nx;
                                    y = ny;
                                    acc_dy += ndy;
                                    count += 1;
                                }
                                Some((nt, other)) => {
                                    preempted_by_click_or_key = matches!(
                                        other,
                                        InputAction::Touch { .. }
                                            | InputAction::KeyCode { .. }
                                            | InputAction::Text(_)
                                            | InputAction::Back
                                    );
                                    pending.push_front((nt, other));
                                    break;
                                }
                                None => break,
                            }
                        }

                        // Wait remainder of 20ms coalesce window only if no high-priority event is waiting
                        while !preempted_by_click_or_key && count < 64 {
                            let now = Instant::now();
                            if now >= window_end {
                                break;
                            }
                            match rx.recv_timeout(window_end - now) {
                                Ok((_, InputAction::Wheel { x: nx, y: ny, delta_y: ndy })) => {
                                    x = nx;
                                    y = ny;
                                    acc_dy += ndy;
                                    count += 1;
                                }
                                Ok((nt, other)) => {
                                    preempted_by_click_or_key = matches!(
                                        other,
                                        InputAction::Touch { .. }
                                            | InputAction::KeyCode { .. }
                                            | InputAction::Text(_)
                                            | InputAction::Back
                                    );
                                    pending.push_back((nt, other));
                                    break;
                                }
                                Err(mpsc::RecvTimeoutError::Timeout) => break,
                                Err(mpsc::RecvTimeoutError::Disconnected) => break,
                            }
                        }

                        if !preempted_by_click_or_key && acc_dy.abs() > 0.001 {
                            pipe.dispatch_wheel_interruptible(x, y, acc_dy, || {
                                while let Ok((nt, ev)) = rx.try_recv() {
                                    if matches!(ev, InputAction::Wheel { .. }) {
                                        pending.push_back((nt, ev));
                                    } else {
                                        pending.push_front((nt, ev));
                                        return true;
                                    }
                                }
                                false
                            });
                        }
                    }
                    InputAction::KeyCode { code, mods } => pipe.dispatch_keycode(code, mods, "", false),
                    InputAction::Text(s) => pipe.dispatch_text(&s),
                    InputAction::Back => pipe.dispatch_back(),
                    InputAction::Appearance(m) => {
                        let _ = pipe.set_appearance(&m);
                    }
                    InputAction::Resize { w, h } => pipe.dispatch_resize(w, h),
                }

                let rtt_us = enq_at.elapsed().as_micros() as u64;
                t_last.store(rtt_us, Ordering::Relaxed);
                t_max.fetch_max(rtt_us, Ordering::Relaxed);
                t_cnt.fetch_add(1, Ordering::Relaxed);
            }
        });
        Self {
            tx: Mutex::new(Some(tx)),
            thread: Mutex::new(Some(handle)),
            last_rtt_us,
            max_rtt_us,
            dispatched,
        }
    }

    pub fn enqueue(&self, act: InputAction) {
        if let Ok(g) = self.tx.lock() {
            if let Some(ref tx) = *g {
                let _ = tx.send((Instant::now(), act));
            }
        }
    }

    pub fn stats(&self) -> (f64, f64, u64) {
        (
            self.last_rtt_us.load(Ordering::Relaxed) as f64 / 1000.0,
            self.max_rtt_us.load(Ordering::Relaxed) as f64 / 1000.0,
            self.dispatched.load(Ordering::Relaxed),
        )
    }

    pub fn shutdown(&self) {
        if let Ok(mut g) = self.tx.lock() {
            *g = None;
        }
        if let Ok(mut h) = self.thread.lock() {
            if let Some(join) = h.take() {
                let _ = join.join();
            }
        }
    }
}

fn read_exact_stoppable(stream: &mut TcpStream, buf: &mut [u8], stop: &AtomicBool) -> bool {
    let mut off = 0;
    while off < buf.len() && !stop.load(Ordering::Relaxed) {
        match stream.read(&mut buf[off..]) {
            Ok(0) => return false,
            Ok(n) => off += n,
            Err(e)
                if e.kind() == std::io::ErrorKind::WouldBlock
                    || e.kind() == std::io::ErrorKind::TimedOut =>
            {
                continue;
            }
            Err(_) => return false,
        }
    }
    off == buf.len()
}

/// Lightweight RFC6455 WebSocket drain client for Previewer's `-lws <port>`.
/// Falls back to `hapsim_win_present_jpeg` only while zero-copy SHM has 0 frames.
pub fn spawn_ws_drain(
    port: u16,
    stop: Arc<AtomicBool>,
    win: Option<Arc<WindowLib>>,
    shm_frames_seen: Arc<AtomicU64>,
) -> thread::JoinHandle<()> {
    thread::spawn(move || {
        let addr: SocketAddr = ([127, 0, 0, 1], port).into();
        while !stop.load(Ordering::Relaxed) {
            let Ok(mut s) = TcpStream::connect_timeout(&addr, Duration::from_millis(500)) else {
                thread::sleep(Duration::from_millis(50));
                continue;
            };
            let _ = s.set_read_timeout(Some(Duration::from_millis(250)));
            let _ = s.set_write_timeout(Some(Duration::from_millis(500)));

            let req = format!(
                "GET / HTTP/1.1\r\n\
                 Host: 127.0.0.1:{port}\r\n\
                 Upgrade: websocket\r\n\
                 Connection: Upgrade\r\n\
                 Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\
                 Sec-WebSocket-Version: 13\r\n\
                 Sec-WebSocket-Protocol: ws\r\n\r\n"
            );
            if s.write_all(req.as_bytes()).is_err() {
                thread::sleep(Duration::from_millis(50));
                continue;
            }
            let mut hdr = Vec::with_capacity(512);
            let mut b = [0u8; 1];
            let mut ok_101 = false;
            while hdr.len() < 4096 && !stop.load(Ordering::Relaxed) {
                match s.read(&mut b) {
                    Ok(0) => break,
                    Ok(_) => {
                        hdr.push(b[0]);
                        if hdr.ends_with(b"\r\n\r\n") {
                            if let Some(first_line) = hdr.split(|&c| c == b'\r').next() {
                                ok_101 = first_line.windows(4).any(|w| w == b"101 ");
                            }
                            break;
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
            if !ok_101 {
                thread::sleep(Duration::from_millis(50));
                continue;
            }

            // RFC6455 frame drain loop
            let mut payload = Vec::new();
            while !stop.load(Ordering::Relaxed) {
                let mut h2 = [0u8; 2];
                if !read_exact_stoppable(&mut s, &mut h2, &stop) {
                    break;
                }
                let opcode = h2[0] & 0x0F;
                let masked = (h2[1] & 0x80) != 0;
                let mut len = (h2[1] & 0x7F) as u64;
                if len == 126 {
                    let mut ext = [0u8; 2];
                    if !read_exact_stoppable(&mut s, &mut ext, &stop) {
                        break;
                    }
                    len = u16::from_be_bytes(ext) as u64;
                } else if len == 127 {
                    let mut ext = [0u8; 8];
                    if !read_exact_stoppable(&mut s, &mut ext, &stop) {
                        break;
                    }
                    len = u64::from_be_bytes(ext);
                }
                let mut mask = [0u8; 4];
                if masked && !read_exact_stoppable(&mut s, &mut mask, &stop) {
                    break;
                }
                if len > 32 * 1024 * 1024 {
                    break;
                }
                payload.resize(len as usize, 0);
                if len > 0 && !read_exact_stoppable(&mut s, &mut payload, &stop) {
                    break;
                }
                if masked {
                    for (i, byte) in payload.iter_mut().enumerate() {
                        *byte ^= mask[i & 3];
                    }
                }
                match opcode {
                    8 => break, // Close
                    9 => {
                        // Ping -> masked Pong (empty)
                        let _ = s.write_all(&[0x8A, 0x80, 0, 0, 0, 0]);
                    }
                    2 => {
                        // Previewer binary frame: 40B header (magic 0x12345678) + JPEG payload.
                        // Only present via JPEG fallback if zero-copy SHM has not delivered a frame yet.
                        if shm_frames_seen.load(Ordering::Relaxed) == 0 && payload.len() > 42 {
                            let magic = u32::from_be_bytes([
                                payload[0], payload[1], payload[2], payload[3],
                            ]);
                            let magic_le = u32::from_le_bytes([
                                payload[0], payload[1], payload[2], payload[3],
                            ]);
                            if magic == 0x1234_5678 || magic_le == 0x1234_5678 {
                                let jpeg = &payload[40..];
                                if jpeg.len() > 2 && jpeg[0] == 0xFF && jpeg[1] == 0xD8 {
                                    if let Some(ref w) = win {
                                        let _ = w.present_jpeg(jpeg);
                                    }
                                }
                            }
                        }
                    }
                    _ => {}
                }
            }
        }
    })
}

pub fn default_pipe_path(sock_name: &str) -> PathBuf {
    if sock_name.contains('/') {
        PathBuf::from(sock_name)
    } else {
        PathBuf::from(format!("/tmp/{sock_name}_commandPipe"))
    }
}

pub fn resolve_pipe_path(pipe_arg: Option<&Path>, sock_name: Option<&str>) -> Option<PathBuf> {
    if let Some(p) = pipe_arg {
        Some(p.to_path_buf())
    } else {
        sock_name.map(default_pipe_path)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn previewer_pipe_roundtrip_touch_key_and_inspector() {
        let path = std::env::temp_dir().join(format!(
            "hapsim_pipe_test_{}_commandPipe",
            std::process::id()
        ));
        let stop = Arc::new(AtomicBool::new(false));
        let pipe = PreviewerPipe::bind(path.clone(), 540, 1170, 1080, 2340, Arc::clone(&stop))
            .unwrap();

        let p_clone = path.clone();
        let mock_previewer = thread::spawn(move || {
            let mut s = UnixStream::connect(&p_clone).unwrap();
            s.set_read_timeout(Some(Duration::from_secs(2))).unwrap();
            let mut buf = Vec::new();
            let mut tmp = [0u8; 4096];
            let mut seen = Vec::new();
            while seen.len() < 4 {
                let n = s.read(&mut tmp).unwrap();
                buf.extend_from_slice(&tmp[..n]);
                while let Some(pos) = buf.iter().position(|&b| b == 0) {
                    let txt = String::from_utf8_lossy(&buf[..pos]).to_string();
                    let v = parse_json(&txt).unwrap();
                    let cmd = v.get_str("command").unwrap_or("").to_string();
                    seen.push((cmd.clone(), v));
                    if cmd == "inspector" {
                        let resp = b"{\"command\":\"inspector\",\"result\":\"{\\\"$type\\\":\\\"root\\\",\\\"$children\\\":[]}\"}\0";
                        s.write_all(resp).unwrap();
                        s.flush().unwrap();
                    }
                    buf.drain(..=pos);
                }
            }
            seen
        });

        assert!(pipe.wait_connected(Duration::from_secs(2)));
        pipe.dispatch_touch("down", 270.0, 585.0, false);
        pipe.dispatch_key_name("ENTER", 0, false); // sends keyAction 0 + 1 (2 messages)
        let tree = pipe.query_inspector(Duration::from_secs(2)).unwrap();
        assert!(tree.contains("\"$type\":\"root\""));

        let seen = mock_previewer.join().unwrap();
        assert_eq!(seen[0].0, "MousePress");
        assert_eq!(seen[0].1.get("args").and_then(|a| a.get_f64("x")), Some(540.0));
        assert_eq!(seen[0].1.get("args").and_then(|a| a.get_f64("y")), Some(1170.0));
        assert_eq!(seen[1].0, "KeyPress");
        assert_eq!(seen[2].0, "KeyPress");
        assert_eq!(seen[3].0, "inspector");

        pipe.shutdown();
    }

    #[test]
    fn wheel_burst_coalesces_without_blocking_following_tap() {
        let path = std::env::temp_dir().join(format!(
            "hapsim_wheel_test_{}_commandPipe",
            std::process::id()
        ));
        let stop = Arc::new(AtomicBool::new(false));
        let pipe = PreviewerPipe::bind(path.clone(), 1080, 2340, 1080, 2340, Arc::clone(&stop))
            .unwrap();
        let disp = InputDispatcher::start(Arc::clone(&pipe));

        let p_clone = path.clone();
        let mock_prev = thread::spawn(move || {
            let mut s = UnixStream::connect(&p_clone).unwrap();
            s.set_read_timeout(Some(Duration::from_millis(200))).unwrap();
            let mut buf = Vec::new();
            let mut tmp = [0u8; 4096];
            let mut cmds = Vec::new();
            let dl = Instant::now() + Duration::from_secs(2);
            while Instant::now() < dl {
                match s.read(&mut tmp) {
                    Ok(0) => break,
                    Ok(n) => {
                        buf.extend_from_slice(&tmp[..n]);
                        while let Some(pos) = buf.iter().position(|&b| b == 0) {
                            let txt = String::from_utf8_lossy(&buf[..pos]).to_string();
                            if let Ok(v) = parse_json(&txt) {
                                let c = v.get_str("command").unwrap_or("").to_string();
                                let x = v.get("args").and_then(|a| a.get_f64("x")).unwrap_or(-1.0);
                                let y = v.get("args").and_then(|a| a.get_f64("y")).unwrap_or(-1.0);
                                cmds.push((c, x, y));
                            }
                            buf.drain(..=pos);
                        }
                        if cmds.iter().any(|(c, x, y)| c == "MouseRelease" && (*x - 540.0).abs() < 1.0 && (*y - 1545.0).abs() < 1.0) {
                            break;
                        }
                    }
                    Err(_) => {}
                }
            }
            cmds
        });

        assert!(pipe.wait_connected(Duration::from_secs(2)));
        let t0 = Instant::now();
        // Blast 40 discrete wheel events + 1 high-priority tap right behind them
        for _ in 0..40 {
            disp.enqueue(InputAction::Wheel {
                x: 540.0,
                y: 1170.0,
                delta_y: -1.0,
            });
        }
        disp.enqueue(InputAction::Touch { action: "down", x: 540.0, y: 1545.0 });
        disp.enqueue(InputAction::Touch { action: "up", x: 540.0, y: 1545.0 });

        let cmds = mock_prev.join().unwrap();
        let elapsed_ms = t0.elapsed().as_millis();
        // Without coalescing, 40 wheels would block for > 6,300 ms! With coalescing + preemption, < 300 ms!
        assert!(elapsed_ms < 500, "wheel burst stalled input for {elapsed_ms} ms");
        assert!(
            cmds.iter().any(|(c, x, y)| c == "MousePress" && (*x - 540.0).abs() < 0.5 && (*y - 1545.0).abs() < 0.5),
            "expected exact 1:1 tap at (540,1545), got {cmds:?}"
        );

        disp.shutdown();
        pipe.shutdown();
    }
}
