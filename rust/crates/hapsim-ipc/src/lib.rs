//! Low-latency NDJSON control/input/WebView IPC over Unix Domain Sockets.
//!
//! Zero external crate dependencies: self-contained RFC 8259 JSON parser/serializer and
//! Unix socket NDJSON framing shared between the Go control plane (`bin/hapsim`) and
//! `hapsim-worker`.

use std::collections::BTreeMap;
use std::fmt;
use std::io::{self, BufRead, BufReader, Write};
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};
use std::time::Duration;

#[derive(Debug, Clone, PartialEq)]
pub enum JsonVal {
    Null,
    Bool(bool),
    Int(i64),
    Float(f64),
    Str(String),
    Array(Vec<JsonVal>),
    Object(BTreeMap<String, JsonVal>),
}

impl JsonVal {
    pub fn as_str(&self) -> Option<&str> {
        match self {
            JsonVal::Str(s) => Some(s.as_str()),
            _ => None,
        }
    }

    pub fn as_i64(&self) -> Option<i64> {
        match self {
            JsonVal::Int(n) => Some(*n),
            JsonVal::Float(f) => Some(*f as i64),
            _ => None,
        }
    }

    pub fn as_f64(&self) -> Option<f64> {
        match self {
            JsonVal::Float(f) => Some(*f),
            JsonVal::Int(n) => Some(*n as f64),
            _ => None,
        }
    }

    pub fn as_bool(&self) -> Option<bool> {
        match self {
            JsonVal::Bool(b) => Some(*b),
            JsonVal::Int(n) => Some(*n != 0),
            _ => None,
        }
    }

    pub fn as_object(&self) -> Option<&BTreeMap<String, JsonVal>> {
        match self {
            JsonVal::Object(m) => Some(m),
            _ => None,
        }
    }

    pub fn get(&self, key: &str) -> Option<&JsonVal> {
        self.as_object().and_then(|m| m.get(key))
    }

    pub fn get_str(&self, key: &str) -> Option<&str> {
        self.get(key).and_then(JsonVal::as_str)
    }

    pub fn get_i64(&self, key: &str) -> Option<i64> {
        self.get(key).and_then(JsonVal::as_i64)
    }

    pub fn get_f64(&self, key: &str) -> Option<f64> {
        self.get(key).and_then(JsonVal::as_f64)
    }

    pub fn get_bool(&self, key: &str) -> Option<bool> {
        self.get(key).and_then(JsonVal::as_bool)
    }

    pub fn to_json_string(&self) -> String {
        let mut out = String::with_capacity(128);
        self.write_json(&mut out);
        out
    }

    fn write_json(&self, out: &mut String) {
        match self {
            JsonVal::Null => out.push_str("null"),
            JsonVal::Bool(b) => out.push_str(if *b { "true" } else { "false" }),
            JsonVal::Int(n) => out.push_str(&n.to_string()),
            JsonVal::Float(f) => {
                if f.is_finite() {
                    out.push_str(&f.to_string());
                } else {
                    out.push_str("null");
                }
            }
            JsonVal::Str(s) => write_escaped_str(out, s),
            JsonVal::Array(arr) => {
                out.push('[');
                for (i, item) in arr.iter().enumerate() {
                    if i > 0 {
                        out.push(',');
                    }
                    item.write_json(out);
                }
                out.push(']');
            }
            JsonVal::Object(map) => {
                out.push('{');
                for (i, (k, v)) in map.iter().enumerate() {
                    if i > 0 {
                        out.push(',');
                    }
                    write_escaped_str(out, k);
                    out.push(':');
                    v.write_json(out);
                }
                out.push('}');
            }
        }
    }
}

pub fn write_escaped_str(out: &mut String, s: &str) {
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            '\x08' => out.push_str("\\b"),
            '\x0C' => out.push_str("\\f"),
            c if (c as u32) < 0x20 => {
                out.push_str(&format!("\\u{:04x}", c as u32));
            }
            c => out.push(c),
        }
    }
    out.push('"');
}

struct JsonParser<'a> {
    bytes: &'a [u8],
    pos: usize,
}

impl<'a> JsonParser<'a> {
    fn new(input: &'a str) -> Self {
        Self {
            bytes: input.as_bytes(),
            pos: 0,
        }
    }

    fn skip_ws(&mut self) {
        while self.pos < self.bytes.len() {
            match self.bytes[self.pos] {
                b' ' | b'\t' | b'\r' | b'\n' => self.pos += 1,
                _ => break,
            }
        }
    }

    fn peek(&self) -> Option<u8> {
        self.bytes.get(self.pos).copied()
    }

    fn parse_val(&mut self) -> Result<JsonVal, String> {
        self.skip_ws();
        match self.peek().ok_or_else(|| "unexpected EOF".to_string())? {
            b'{' => self.parse_object(),
            b'[' => self.parse_array(),
            b'"' => self.parse_string().map(JsonVal::Str),
            b't' => self.expect_lit(b"true", JsonVal::Bool(true)),
            b'f' => self.expect_lit(b"false", JsonVal::Bool(false)),
            b'n' => self.expect_lit(b"null", JsonVal::Null),
            b'-' | b'0'..=b'9' => self.parse_number(),
            c => Err(format!("unexpected byte '{}' at {}", c as char, self.pos)),
        }
    }

    fn expect_lit(&mut self, lit: &[u8], val: JsonVal) -> Result<JsonVal, String> {
        if self.bytes[self.pos..].starts_with(lit) {
            self.pos += lit.len();
            Ok(val)
        } else {
            Err(format!("invalid literal at {}", self.pos))
        }
    }

    fn parse_string(&mut self) -> Result<String, String> {
        if self.peek() != Some(b'"') {
            return Err("expected '\"'".to_string());
        }
        self.pos += 1;
        let mut out = String::new();
        while self.pos < self.bytes.len() {
            let b = self.bytes[self.pos];
            self.pos += 1;
            match b {
                b'"' => return Ok(out),
                b'\\' => {
                    if self.pos >= self.bytes.len() {
                        return Err("unterminated escape".to_string());
                    }
                    let esc = self.bytes[self.pos];
                    self.pos += 1;
                    match esc {
                        b'"' => out.push('"'),
                        b'\\' => out.push('\\'),
                        b'/' => out.push('/'),
                        b'b' => out.push('\x08'),
                        b'f' => out.push('\x0C'),
                        b'n' => out.push('\n'),
                        b'r' => out.push('\r'),
                        b't' => out.push('\t'),
                        b'u' => {
                            if self.pos + 4 > self.bytes.len() {
                                return Err("short \\u escape".to_string());
                            }
                            let hex = std::str::from_utf8(&self.bytes[self.pos..self.pos + 4])
                                .map_err(|_| "invalid utf8 in \\u")?;
                            let code = u16::from_str_radix(hex, 16)
                                .map_err(|_| "invalid hex in \\u")?;
                            self.pos += 4;
                            if (0xD800..=0xDBFF).contains(&code)
                                && self.pos + 6 <= self.bytes.len()
                                && &self.bytes[self.pos..self.pos + 2] == b"\\u"
                            {
                                let hex2 =
                                    std::str::from_utf8(&self.bytes[self.pos + 2..self.pos + 6])
                                        .map_err(|_| "invalid utf8 in surrogate")?;
                                if let Ok(low) = u16::from_str_radix(hex2, 16) {
                                    if (0xDC00..=0xDFFF).contains(&low) {
                                        self.pos += 6;
                                        let cp = 0x10000
                                            + (((code as u32 - 0xD800) << 10)
                                                | (low as u32 - 0xDC00));
                                        if let Some(ch) = char::from_u32(cp) {
                                            out.push(ch);
                                            continue;
                                        }
                                    }
                                }
                            }
                            if let Some(ch) = char::from_u32(code as u32) {
                                out.push(ch);
                            }
                        }
                        other => out.push(other as char),
                    }
                }
                _ => {
                    // O(N) chunk copy up to next quote/backslash (both ASCII < 0x80,
                    // so UTF-8 codepoint boundaries are always preserved).
                    let start = self.pos - 1;
                    while self.pos < self.bytes.len() {
                        let nb = self.bytes[self.pos];
                        if nb == b'"' || nb == b'\\' {
                            break;
                        }
                        self.pos += 1;
                    }
                    let s = std::str::from_utf8(&self.bytes[start..self.pos])
                        .map_err(|_| "invalid utf8 in string")?;
                    out.push_str(s);
                }
            }
        }
        Err("unterminated string".to_string())
    }

    fn parse_number(&mut self) -> Result<JsonVal, String> {
        let start = self.pos;
        if self.peek() == Some(b'-') {
            self.pos += 1;
        }
        let mut is_float = false;
        while let Some(b) = self.peek() {
            match b {
                b'0'..=b'9' => self.pos += 1,
                b'.' | b'e' | b'E' => {
                    is_float = true;
                    self.pos += 1;
                    if matches!(b, b'e' | b'E') && matches!(self.peek(), Some(b'+' | b'-')) {
                        self.pos += 1;
                    }
                }
                _ => break,
            }
        }
        let slice = std::str::from_utf8(&self.bytes[start..self.pos])
            .map_err(|_| "invalid number utf8")?;
        if is_float {
            slice
                .parse::<f64>()
                .map(JsonVal::Float)
                .map_err(|e| format!("bad float '{slice}': {e}"))
        } else {
            slice
                .parse::<i64>()
                .map(JsonVal::Int)
                .or_else(|_| slice.parse::<f64>().map(JsonVal::Float))
                .map_err(|e| format!("bad int '{slice}': {e}"))
        }
    }

    fn parse_array(&mut self) -> Result<JsonVal, String> {
        self.pos += 1; // '['
        let mut arr = Vec::new();
        self.skip_ws();
        if self.peek() == Some(b']') {
            self.pos += 1;
            return Ok(JsonVal::Array(arr));
        }
        loop {
            arr.push(self.parse_val()?);
            self.skip_ws();
            match self.peek() {
                Some(b',') => self.pos += 1,
                Some(b']') => {
                    self.pos += 1;
                    return Ok(JsonVal::Array(arr));
                }
                _ => return Err(format!("expected ',' or ']' at {}", self.pos)),
            }
        }
    }

    fn parse_object(&mut self) -> Result<JsonVal, String> {
        self.pos += 1; // '{'
        let mut map = BTreeMap::new();
        self.skip_ws();
        if self.peek() == Some(b'}') {
            self.pos += 1;
            return Ok(JsonVal::Object(map));
        }
        loop {
            self.skip_ws();
            let key = self.parse_string()?;
            self.skip_ws();
            if self.peek() != Some(b':') {
                return Err(format!("expected ':' at {}", self.pos));
            }
            self.pos += 1;
            let val = self.parse_val()?;
            map.insert(key, val);
            self.skip_ws();
            match self.peek() {
                Some(b',') => self.pos += 1,
                Some(b'}') => {
                    self.pos += 1;
                    return Ok(JsonVal::Object(map));
                }
                _ => return Err(format!("expected ',' or '}}' at {}", self.pos)),
            }
        }
    }
}

pub fn parse_json(line: &str) -> Result<JsonVal, String> {
    let mut p = JsonParser::new(line);
    let val = p.parse_val()?;
    p.skip_ws();
    if p.pos != p.bytes.len() {
        return Err(format!("trailing bytes at {}", p.pos));
    }
    Ok(val)
}

/// Strongly-typed control commands from Go control plane -> `hapsim-worker`.
#[derive(Debug, Clone, PartialEq)]
pub enum ControlCmd {
    Ping {
        id: u64,
    },
    Info {
        id: u64,
    },
    Stats {
        id: u64,
    },
    Shot {
        id: u64,
        path: String,
    },
    Tap {
        id: u64,
        x: f32,
        y: f32,
    },
    Touch {
        id: u64,
        action: i32, // 1=down, 2=up, 3=move
        x: f32,
        y: f32,
        pointer_id: i32,
    },
    Swipe {
        id: u64,
        x1: f32,
        y1: f32,
        x2: f32,
        y2: f32,
        duration_ms: u32,
    },
    Key {
        id: u64,
        keycode: i32,
        key_name: String,
        modifiers: i32,
    },
    Wheel {
        id: u64,
        x: f32,
        y: f32,
        delta_y: f32,
    },
    Inspector {
        id: u64,
        timeout_ms: u32,
    },
    Appearance {
        id: u64,
        mode: String,
    },
    Pipe {
        id: u64,
        command: String,
        cmd_type: String,
        args: JsonVal,
        wait_reply: bool,
    },
    Text {
        id: u64,
        text: String,
    },
    Back {
        id: u64,
    },
    Home {
        id: u64,
    },
    Resize {
        id: u64,
        width: i32,
        height: i32,
        scale: f32,
    },
    SetTitle {
        id: u64,
        title: String,
        subtitle: String,
    },
    WindowMode {
        id: u64,
        mode: i32,
        float_on_top: Option<bool>,
    },
    ViewClick {
        id: u64,
        action: i32, // 0=full click (down+up), 1=down, 2=up, 3=move
        x: f32,
        y: f32,
    },
    WindowStats {
        id: u64,
    },
    Record {
        id: u64,
        start: bool,
        path: String,
    },
    SystemBars {
        id: u64,
        status_px: i32,
        nav_px: i32,
        dark_status: bool,
        dark_nav: bool,
    },
    Cursor {
        id: u64,
        x: f32,
        y: f32,
        pressed: bool,
        hide: bool,
    },
    WebView {
        id: u64,
        op: String,
        web_id: i32,
        raw: JsonVal,
    },
    Quit {
        id: u64,
    },
}

fn parse_window_mode_str(s: &str) -> i32 {
    match s.trim().to_ascii_lowercase().as_str() {
        "0" | "front" | "normal" => 0,
        "1" | "nofocus" | "no_focus" => 1,
        "2" | "background" | "back" => 2,
        "3" | "minimized" | "minimize" => 3,
        "4" | "hidden" | "hide" => 4,
        _ => s.trim().parse::<i32>().unwrap_or(0),
    }
}

impl ControlCmd {
    pub fn id(&self) -> u64 {
        match self {
            ControlCmd::Ping { id }
            | ControlCmd::Info { id }
            | ControlCmd::Stats { id }
            | ControlCmd::Shot { id, .. }
            | ControlCmd::Tap { id, .. }
            | ControlCmd::Touch { id, .. }
            | ControlCmd::Swipe { id, .. }
            | ControlCmd::Key { id, .. }
            | ControlCmd::Wheel { id, .. }
            | ControlCmd::Inspector { id, .. }
            | ControlCmd::Appearance { id, .. }
            | ControlCmd::Pipe { id, .. }
            | ControlCmd::Text { id, .. }
            | ControlCmd::Back { id }
            | ControlCmd::Home { id }
            | ControlCmd::Resize { id, .. }
            | ControlCmd::SetTitle { id, .. }
            | ControlCmd::WindowMode { id, .. }
            | ControlCmd::ViewClick { id, .. }
            | ControlCmd::WindowStats { id }
            | ControlCmd::Record { id, .. }
            | ControlCmd::SystemBars { id, .. }
            | ControlCmd::Cursor { id, .. }
            | ControlCmd::WebView { id, .. }
            | ControlCmd::Quit { id } => *id,
        }
    }

    pub fn decode_line(line: &str) -> Result<Self, String> {
        let trimmed = line.trim();
        if trimmed.is_empty() {
            return Err("empty line".to_string());
        }
        // Also support plain text ctl line syntax (`info`, `shot /path.png`, `tap X Y`, `quit`)
        if !trimmed.starts_with('{') {
            return Self::decode_text_line(trimmed);
        }
        let v = parse_json(trimmed)?;
        let id = v.get_i64("id").unwrap_or(0) as u64;
        let op = v
            .get_str("cmd")
            .or_else(|| v.get_str("op"))
            .ok_or_else(|| "missing cmd/op field".to_string())?;
        match op {
            "ping" => Ok(ControlCmd::Ping { id }),
            "info" => Ok(ControlCmd::Info { id }),
            "stats" => Ok(ControlCmd::Stats { id }),
            "shot" | "screenshot" => Ok(ControlCmd::Shot {
                id,
                path: v.get_str("path").unwrap_or("").to_string(),
            }),
            "tap" => Ok(ControlCmd::Tap {
                id,
                x: v.get_f64("x").unwrap_or(0.0) as f32,
                y: v.get_f64("y").unwrap_or(0.0) as f32,
            }),
            "touch" => Ok(ControlCmd::Touch {
                id,
                action: v.get_i64("action").unwrap_or(1) as i32,
                x: v.get_f64("x").unwrap_or(0.0) as f32,
                y: v.get_f64("y").unwrap_or(0.0) as f32,
                pointer_id: v.get_i64("pointerId").unwrap_or(0) as i32,
            }),
            "swipe" => Ok(ControlCmd::Swipe {
                id,
                x1: v.get_f64("x1").unwrap_or(0.0) as f32,
                y1: v.get_f64("y1").unwrap_or(0.0) as f32,
                x2: v.get_f64("x2").unwrap_or(0.0) as f32,
                y2: v.get_f64("y2").unwrap_or(0.0) as f32,
                duration_ms: v.get_i64("durationMs").unwrap_or(300).max(16) as u32,
            }),
            "key" => Ok(ControlCmd::Key {
                id,
                keycode: v.get_i64("keycode").or_else(|| v.get_i64("code")).unwrap_or(0) as i32,
                key_name: v
                    .get_str("key")
                    .or_else(|| v.get_str("name"))
                    .unwrap_or("")
                    .to_string(),
                modifiers: v.get_i64("modifiers").unwrap_or(0) as i32,
            }),
            "wheel" | "scroll" => Ok(ControlCmd::Wheel {
                id,
                x: v.get_f64("x").unwrap_or(540.0) as f32,
                y: v.get_f64("y").unwrap_or(1170.0) as f32,
                delta_y: v
                    .get_f64("deltaY")
                    .or_else(|| v.get_f64("delta"))
                    .or_else(|| v.get_f64("dy"))
                    .unwrap_or(-3.0) as f32,
            }),
            "inspector" | "tree" | "nodes" => Ok(ControlCmd::Inspector {
                id,
                timeout_ms: v.get_i64("timeoutMs").unwrap_or(4000).clamp(200, 15000) as u32,
            }),
            "appearance" | "colorMode" | "color_mode" => Ok(ControlCmd::Appearance {
                id,
                mode: v.get_str("mode").unwrap_or("toggle").to_string(),
            }),
            "pipe" | "previewer" => Ok(ControlCmd::Pipe {
                id,
                command: v.get_str("command").unwrap_or("").to_string(),
                cmd_type: v.get_str("type").unwrap_or("action").to_string(),
                args: v
                    .get("args")
                    .cloned()
                    .unwrap_or_else(|| JsonVal::Object(BTreeMap::new())),
                wait_reply: v.get_bool("wait").unwrap_or(true),
            }),
            "text" | "type" => Ok(ControlCmd::Text {
                id,
                text: v.get_str("text").unwrap_or("").to_string(),
            }),
            "back" => Ok(ControlCmd::Back { id }),
            "home" => Ok(ControlCmd::Home { id }),
            "resize" => Ok(ControlCmd::Resize {
                id,
                width: v.get_i64("width").unwrap_or(0) as i32,
                height: v.get_i64("height").unwrap_or(0) as i32,
                scale: v.get_f64("scale").unwrap_or(3.0) as f32,
            }),
            "setTitle" | "title" => Ok(ControlCmd::SetTitle {
                id,
                title: v.get_str("title").unwrap_or("").to_string(),
                subtitle: v.get_str("subtitle").unwrap_or("").to_string(),
            }),
            "window_mode" | "windowMode" | "setMode" | "mode" => {
                let mode = v
                    .get_i64("mode")
                    .map(|n| n as i32)
                    .or_else(|| v.get_str("mode").map(parse_window_mode_str))
                    .unwrap_or(0);
                let float_on_top = v
                    .get_bool("float")
                    .or_else(|| v.get_bool("floatOnTop"));
                Ok(ControlCmd::WindowMode {
                    id,
                    mode,
                    float_on_top,
                })
            }
            "view_click" | "viewClick" | "injectViewMouse" => {
                let action = v
                    .get_i64("action")
                    .map(|n| n as i32)
                    .or_else(|| match v.get_str("action") {
                        Some("down") => Some(1),
                        Some("up") => Some(2),
                        Some("move") => Some(3),
                        _ => None,
                    })
                    .unwrap_or(0);
                let x = v.get_f64("x").or_else(|| v.get_f64("viewX")).unwrap_or(0.0) as f32;
                let y = v.get_f64("y").or_else(|| v.get_f64("viewY")).unwrap_or(0.0) as f32;
                Ok(ControlCmd::ViewClick { id, action, x, y })
            }
            "window_stats" | "windowStats" => Ok(ControlCmd::WindowStats { id }),
            "record" => {
                let act = v.get_str("action").unwrap_or("start");
                let start = !matches!(act, "stop" | "end");
                Ok(ControlCmd::Record {
                    id,
                    start,
                    path: v.get_str("path").unwrap_or("").to_string(),
                })
            }
            "system_bars" | "systemBars" => Ok(ControlCmd::SystemBars {
                id,
                status_px: v.get_i64("statusPx").unwrap_or(0) as i32,
                nav_px: v.get_i64("navPx").unwrap_or(0) as i32,
                dark_status: v.get_bool("darkStatus").unwrap_or(false),
                dark_nav: v.get_bool("darkNav").unwrap_or(false),
            }),
            "cursor" => Ok(ControlCmd::Cursor {
                id,
                x: v.get_f64("x").unwrap_or(0.0) as f32,
                y: v.get_f64("y").unwrap_or(0.0) as f32,
                pressed: v.get_bool("pressed").unwrap_or(false),
                hide: v.get_bool("hide").unwrap_or(false),
            }),
            "webview" | "create" | "setFrame" | "setVisible" | "setUserAgent" | "loadUrl"
            | "loadData" | "loadHtml" | "evalJs" | "setCookie" | "registerProxy"
            | "registerJsProxy" | "jsProxyResult" | "jsBridgeResult" | "replyJsBridge"
            | "navigate" | "nav" | "destroy" => {
                let web_id = v
                    .get_i64("webId")
                    .or_else(|| v.get_i64("id"))
                    .unwrap_or(0) as i32;
                let wop = if op == "webview" {
                    v.get_str("action").unwrap_or("").to_string()
                } else {
                    op.to_string()
                };
                Ok(ControlCmd::WebView {
                    id,
                    op: wop,
                    web_id,
                    raw: v,
                })
            }
            "quit" | "stop" => Ok(ControlCmd::Quit { id }),
            other => Err(format!("unknown cmd '{other}'")),
        }
    }

    fn decode_text_line(line: &str) -> Result<Self, String> {
        let mut parts = line.split_whitespace();
        let cmd = parts.next().ok_or_else(|| "empty command".to_string())?;
        match cmd {
            "ping" => Ok(ControlCmd::Ping { id: 0 }),
            "info" => Ok(ControlCmd::Info { id: 0 }),
            "stats" => Ok(ControlCmd::Stats { id: 0 }),
            "window_stats" | "windowStats" => Ok(ControlCmd::WindowStats { id: 0 }),
            "window_mode" | "windowMode" => {
                let m = parts.next().map(parse_window_mode_str).unwrap_or(0);
                Ok(ControlCmd::WindowMode {
                    id: 0,
                    mode: m,
                    float_on_top: None,
                })
            }
            "view_click" | "viewClick" => {
                let x = parts
                    .next()
                    .and_then(|s| s.parse::<f32>().ok())
                    .ok_or_else(|| "view_click requires x y".to_string())?;
                let y = parts
                    .next()
                    .and_then(|s| s.parse::<f32>().ok())
                    .ok_or_else(|| "view_click requires x y".to_string())?;
                Ok(ControlCmd::ViewClick {
                    id: 0,
                    action: 0,
                    x,
                    y,
                })
            }
            "record" => {
                let sub = parts.next().unwrap_or("stop");
                let start = !matches!(sub, "stop" | "end");
                let path = parts.next().unwrap_or("").to_string();
                Ok(ControlCmd::Record { id: 0, start, path })
            }
            "back" => Ok(ControlCmd::Back { id: 0 }),
            "home" => Ok(ControlCmd::Home { id: 0 }),
            "quit" | "stop" => Ok(ControlCmd::Quit { id: 0 }),
            "shot" => {
                let path = line[4..].trim().to_string();
                Ok(ControlCmd::Shot { id: 0, path })
            }
            "tap" => {
                let x = parts
                    .next()
                    .and_then(|s| s.parse::<f32>().ok())
                    .ok_or_else(|| "tap requires x y".to_string())?;
                let y = parts
                    .next()
                    .and_then(|s| s.parse::<f32>().ok())
                    .ok_or_else(|| "tap requires x y".to_string())?;
                Ok(ControlCmd::Tap { id: 0, x, y })
            }
            "swipe" => {
                let x1 = parts.next().and_then(|s| s.parse::<f32>().ok()).unwrap_or(0.0);
                let y1 = parts.next().and_then(|s| s.parse::<f32>().ok()).unwrap_or(0.0);
                let x2 = parts.next().and_then(|s| s.parse::<f32>().ok()).unwrap_or(0.0);
                let y2 = parts.next().and_then(|s| s.parse::<f32>().ok()).unwrap_or(0.0);
                let dur = parts.next().and_then(|s| s.parse::<u32>().ok()).unwrap_or(300);
                Ok(ControlCmd::Swipe {
                    id: 0,
                    x1,
                    y1,
                    x2,
                    y2,
                    duration_ms: dur,
                })
            }
            "text" | "type" => Ok(ControlCmd::Text {
                id: 0,
                text: line[cmd.len()..].trim_start().to_string(),
            }),
            "key" => {
                let k = parts.next().unwrap_or("").to_string();
                let mods = parts.next().and_then(|s| s.parse::<i32>().ok()).unwrap_or(0);
                let code = k.parse::<i32>().unwrap_or(0);
                Ok(ControlCmd::Key {
                    id: 0,
                    keycode: code,
                    key_name: k,
                    modifiers: mods,
                })
            }
            "wheel" | "scroll" => {
                let x = parts.next().and_then(|s| s.parse::<f32>().ok()).unwrap_or(540.0);
                let y = parts.next().and_then(|s| s.parse::<f32>().ok()).unwrap_or(1170.0);
                let dy = parts.next().and_then(|s| s.parse::<f32>().ok()).unwrap_or(-3.0);
                Ok(ControlCmd::Wheel {
                    id: 0,
                    x,
                    y,
                    delta_y: dy,
                })
            }
            "inspector" | "tree" | "nodes" => Ok(ControlCmd::Inspector {
                id: 0,
                timeout_ms: 4000,
            }),
            "appearance" => Ok(ControlCmd::Appearance {
                id: 0,
                mode: parts.next().unwrap_or("toggle").to_string(),
            }),
            other => Err(format!("unknown text cmd '{other}'")),
        }
    }

    pub fn encode_json(&self) -> String {
        let mut m = BTreeMap::new();
        m.insert("id".to_string(), JsonVal::Int(self.id() as i64));
        match self {
            ControlCmd::Ping { .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("ping".into()));
            }
            ControlCmd::Info { .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("info".into()));
            }
            ControlCmd::Stats { .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("stats".into()));
            }
            ControlCmd::Shot { path, .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("shot".into()));
                m.insert("path".to_string(), JsonVal::Str(path.clone()));
            }
            ControlCmd::Tap { x, y, .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("tap".into()));
                m.insert("x".to_string(), JsonVal::Float(*x as f64));
                m.insert("y".to_string(), JsonVal::Float(*y as f64));
            }
            ControlCmd::Touch {
                action,
                x,
                y,
                pointer_id,
                ..
            } => {
                m.insert("cmd".to_string(), JsonVal::Str("touch".into()));
                m.insert("action".to_string(), JsonVal::Int(*action as i64));
                m.insert("x".to_string(), JsonVal::Float(*x as f64));
                m.insert("y".to_string(), JsonVal::Float(*y as f64));
                m.insert("pointerId".to_string(), JsonVal::Int(*pointer_id as i64));
            }
            ControlCmd::Swipe {
                x1,
                y1,
                x2,
                y2,
                duration_ms,
                ..
            } => {
                m.insert("cmd".to_string(), JsonVal::Str("swipe".into()));
                m.insert("x1".to_string(), JsonVal::Float(*x1 as f64));
                m.insert("y1".to_string(), JsonVal::Float(*y1 as f64));
                m.insert("x2".to_string(), JsonVal::Float(*x2 as f64));
                m.insert("y2".to_string(), JsonVal::Float(*y2 as f64));
                m.insert("durationMs".to_string(), JsonVal::Int(*duration_ms as i64));
            }
            ControlCmd::Key {
                keycode,
                key_name,
                modifiers,
                ..
            } => {
                m.insert("cmd".to_string(), JsonVal::Str("key".into()));
                m.insert("keycode".to_string(), JsonVal::Int(*keycode as i64));
                if !key_name.is_empty() {
                    m.insert("key".to_string(), JsonVal::Str(key_name.clone()));
                }
                m.insert("modifiers".to_string(), JsonVal::Int(*modifiers as i64));
            }
            ControlCmd::Wheel { x, y, delta_y, .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("wheel".into()));
                m.insert("x".to_string(), JsonVal::Float(*x as f64));
                m.insert("y".to_string(), JsonVal::Float(*y as f64));
                m.insert("deltaY".to_string(), JsonVal::Float(*delta_y as f64));
            }
            ControlCmd::Inspector { timeout_ms, .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("inspector".into()));
                m.insert("timeoutMs".to_string(), JsonVal::Int(*timeout_ms as i64));
            }
            ControlCmd::Appearance { mode, .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("appearance".into()));
                m.insert("mode".to_string(), JsonVal::Str(mode.clone()));
            }
            ControlCmd::Pipe {
                command,
                cmd_type,
                args,
                wait_reply,
                ..
            } => {
                m.insert("cmd".to_string(), JsonVal::Str("pipe".into()));
                m.insert("command".to_string(), JsonVal::Str(command.clone()));
                m.insert("type".to_string(), JsonVal::Str(cmd_type.clone()));
                m.insert("args".to_string(), args.clone());
                m.insert("wait".to_string(), JsonVal::Bool(*wait_reply));
            }
            ControlCmd::Text { text, .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("text".into()));
                m.insert("text".to_string(), JsonVal::Str(text.clone()));
            }
            ControlCmd::Back { .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("back".into()));
            }
            ControlCmd::Home { .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("home".into()));
            }
            ControlCmd::Resize {
                width,
                height,
                scale,
                ..
            } => {
                m.insert("cmd".to_string(), JsonVal::Str("resize".into()));
                m.insert("width".to_string(), JsonVal::Int(*width as i64));
                m.insert("height".to_string(), JsonVal::Int(*height as i64));
                m.insert("scale".to_string(), JsonVal::Float(*scale as f64));
            }
            ControlCmd::SetTitle {
                title, subtitle, ..
            } => {
                m.insert("cmd".to_string(), JsonVal::Str("setTitle".into()));
                m.insert("title".to_string(), JsonVal::Str(title.clone()));
                m.insert("subtitle".to_string(), JsonVal::Str(subtitle.clone()));
            }
            ControlCmd::WindowMode {
                mode, float_on_top, ..
            } => {
                m.insert("cmd".to_string(), JsonVal::Str("window_mode".into()));
                m.insert("mode".to_string(), JsonVal::Int(*mode as i64));
                if let Some(f) = float_on_top {
                    m.insert("float".to_string(), JsonVal::Bool(*f));
                }
            }
            ControlCmd::ViewClick { action, x, y, .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("view_click".into()));
                m.insert("action".to_string(), JsonVal::Int(*action as i64));
                m.insert("x".to_string(), JsonVal::Float(*x as f64));
                m.insert("y".to_string(), JsonVal::Float(*y as f64));
            }
            ControlCmd::WindowStats { .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("window_stats".into()));
            }
            ControlCmd::Record { start, path, .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("record".into()));
                m.insert(
                    "action".to_string(),
                    JsonVal::Str(if *start { "start" } else { "stop" }.into()),
                );
                if !path.is_empty() {
                    m.insert("path".to_string(), JsonVal::Str(path.clone()));
                }
            }
            ControlCmd::SystemBars {
                status_px,
                nav_px,
                dark_status,
                dark_nav,
                ..
            } => {
                m.insert("cmd".to_string(), JsonVal::Str("system_bars".into()));
                m.insert("statusPx".to_string(), JsonVal::Int(*status_px as i64));
                m.insert("navPx".to_string(), JsonVal::Int(*nav_px as i64));
                m.insert("darkStatus".to_string(), JsonVal::Bool(*dark_status));
                m.insert("darkNav".to_string(), JsonVal::Bool(*dark_nav));
            }
            ControlCmd::Cursor {
                x,
                y,
                pressed,
                hide,
                ..
            } => {
                m.insert("cmd".to_string(), JsonVal::Str("cursor".into()));
                m.insert("x".to_string(), JsonVal::Float(*x as f64));
                m.insert("y".to_string(), JsonVal::Float(*y as f64));
                m.insert("pressed".to_string(), JsonVal::Bool(*pressed));
                m.insert("hide".to_string(), JsonVal::Bool(*hide));
            }
            ControlCmd::WebView { raw, .. } => return raw.to_json_string(),
            ControlCmd::Quit { .. } => {
                m.insert("cmd".to_string(), JsonVal::Str("quit".into()));
            }
        }
        JsonVal::Object(m).to_json_string()
    }
}

/// Reply/event messages from `hapsim-worker` -> Go control plane.
#[derive(Debug, Clone)]
pub struct ReplyMsg {
    pub id: u64,
    pub ok: bool,
    pub error: Option<String>,
    pub fields: BTreeMap<String, JsonVal>,
}

impl ReplyMsg {
    pub fn ok(id: u64) -> Self {
        Self {
            id,
            ok: true,
            error: None,
            fields: BTreeMap::new(),
        }
    }

    pub fn err(id: u64, msg: impl Into<String>) -> Self {
        Self {
            id,
            ok: false,
            error: Some(msg.into()),
            fields: BTreeMap::new(),
        }
    }

    pub fn with(mut self, k: impl Into<String>, v: JsonVal) -> Self {
        self.fields.insert(k.into(), v);
        self
    }

    pub fn encode_json(&self) -> String {
        let mut m = self.fields.clone();
        m.insert("id".to_string(), JsonVal::Int(self.id as i64));
        m.insert("ok".to_string(), JsonVal::Bool(self.ok));
        if let Some(ref e) = self.error {
            m.insert("error".to_string(), JsonVal::Str(e.clone()));
        }
        JsonVal::Object(m).to_json_string()
    }
}

impl fmt::Display for ReplyMsg {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.encode_json())
    }
}

/// Unix Domain Socket NDJSON server with automatic stale-socket cleanup.
pub struct IpcServer {
    listener: UnixListener,
    path: PathBuf,
}

impl IpcServer {
    pub fn bind<P: AsRef<Path>>(path: P) -> io::Result<Self> {
        let p = path.as_ref().to_path_buf();
        if p.exists() {
            let _ = std::fs::remove_file(&p);
        }
        if let Some(parent) = p.parent() {
            let _ = std::fs::create_dir_all(parent);
        }
        let listener = UnixListener::bind(&p)?;
        listener.set_nonblocking(true)?;
        Ok(Self { listener, path: p })
    }

    pub fn path(&self) -> &Path {
        &self.path
    }

    pub fn try_accept(&self) -> io::Result<Option<UnixStream>> {
        match self.listener.accept() {
            Ok((stream, _)) => Ok(Some(stream)),
            Err(e) if e.kind() == io::ErrorKind::WouldBlock => Ok(None),
            Err(e) => Err(e),
        }
    }
}

impl Drop for IpcServer {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.path);
    }
}

/// Helper for single-request or persistent client communication over Unix socket.
pub struct IpcClient {
    reader: BufReader<UnixStream>,
    writer: UnixStream,
}

impl IpcClient {
    pub fn connect<P: AsRef<Path>>(path: P, timeout: Duration) -> io::Result<Self> {
        let stream = UnixStream::connect(path)?;
        stream.set_read_timeout(Some(timeout))?;
        stream.set_write_timeout(Some(timeout))?;
        let writer = stream.try_clone()?;
        Ok(Self {
            reader: BufReader::new(stream),
            writer,
        })
    }

    pub fn send_cmd(&mut self, cmd: &ControlCmd) -> io::Result<JsonVal> {
        let mut line = cmd.encode_json();
        line.push('\n');
        self.writer.write_all(line.as_bytes())?;
        self.writer.flush()?;
        let mut resp = String::new();
        let n = self.reader.read_line(&mut resp)?;
        if n == 0 {
            return Err(io::Error::new(io::ErrorKind::UnexpectedEof, "ipc closed"));
        }
        parse_json(resp.trim()).map_err(|e| io::Error::new(io::ErrorKind::InvalidData, e))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn json_roundtrip_all_types_and_unicode() {
        let raw = r#"{"cmd":"text","id":42,"text":"微信\n\"测试\"","arr":[1,2.5,true,false,null]}"#;
        let v = parse_json(raw).unwrap();
        assert_eq!(v.get_str("cmd"), Some("text"));
        assert_eq!(v.get_i64("id"), Some(42));
        assert_eq!(v.get_str("text"), Some("微信\n\"测试\""));
        let re = parse_json(&v.to_json_string()).unwrap();
        assert_eq!(v, re);
    }

    #[test]
    fn control_cmd_json_and_text_decode() {
        let c1 = ControlCmd::Tap {
            id: 7,
            x: 540.5,
            y: 1170.0,
        };
        let dec = ControlCmd::decode_line(&c1.encode_json()).unwrap();
        assert_eq!(dec, c1);

        let c2 = ControlCmd::decode_line("swipe 540 1800 540 400 250").unwrap();
        assert_eq!(
            c2,
            ControlCmd::Swipe {
                id: 0,
                x1: 540.0,
                y1: 1800.0,
                x2: 540.0,
                y2: 400.0,
                duration_ms: 250
            }
        );

        let c3 = ControlCmd::decode_line(r#"{"op":"evalJs","webId":1,"reqId":9,"script":"1+1"}"#)
            .unwrap();
        match c3 {
            ControlCmd::WebView { op, web_id, .. } => {
                assert_eq!(op, "evalJs");
                assert_eq!(web_id, 1);
            }
            _ => panic!("expected WebView"),
        }

        assert_eq!(
            ControlCmd::decode_line(r#"{"id":11,"cmd":"window_mode","mode":"nofocus","float":true}"#).unwrap(),
            ControlCmd::WindowMode { id: 11, mode: 1, float_on_top: Some(true) }
        );
        assert_eq!(
            ControlCmd::decode_line("view_click 180 420").unwrap(),
            ControlCmd::ViewClick { id: 0, action: 0, x: 180.0, y: 420.0 }
        );
        assert_eq!(
            ControlCmd::decode_line("window_stats").unwrap(),
            ControlCmd::WindowStats { id: 0 }
        );
    }

    #[test]
    fn unix_socket_ipc_roundtrip() {
        let sock = std::env::temp_dir().join(format!(
            "hapsim_ipc_test_{}.sock",
            std::process::id()
        ));
        let srv = IpcServer::bind(&sock).unwrap();
        let sock_c = sock.clone();

        let t = std::thread::spawn(move || {
            let mut client = IpcClient::connect(&sock_c, Duration::from_secs(2)).unwrap();
            let resp = client.send_cmd(&ControlCmd::Ping { id: 99 }).unwrap();
            assert_eq!(resp.get_bool("ok"), Some(true));
            assert_eq!(resp.get_i64("id"), Some(99));
            assert_eq!(resp.get_str("pong"), Some("hapsim-worker"));
        });

        let stream = loop {
            if let Some(s) = srv.try_accept().unwrap() {
                break s;
            }
            std::thread::sleep(Duration::from_millis(2));
        };
        stream.set_nonblocking(false).unwrap();
        let mut reader = BufReader::new(stream.try_clone().unwrap());
        let mut writer = stream;
        let mut line = String::new();
        reader.read_line(&mut line).unwrap();
        let cmd = ControlCmd::decode_line(&line).unwrap();
        assert_eq!(cmd, ControlCmd::Ping { id: 99 });
        let reply = ReplyMsg::ok(cmd.id()).with("pong", JsonVal::Str("hapsim-worker".into()));
        writeln!(writer, "{}", reply.encode_json()).unwrap();
        writer.flush().unwrap();
        t.join().unwrap();
    }

    #[test]
    fn parse_large_utf8_json_linear_time() {
        let mut script = String::with_capacity(2 * 1024 * 1024);
        let chunk = "window.__cb({\"city\":\"北京首都国际机场\",\"code\":\"PEK\",\"msg\":\"hello\\\"world\\/ok\"});";
        while script.len() < 1_600_000 {
            script.push_str(chunk);
        }
        let mut obj = BTreeMap::new();
        obj.insert("cmd".into(), JsonVal::Str("evalJs".into()));
        obj.insert("id".into(), JsonVal::Int(2));
        obj.insert("reqId".into(), JsonVal::Int(77));
        obj.insert("script".into(), JsonVal::Str(script.clone()));
        let wire = JsonVal::Object(obj).to_json_string();

        let t0 = std::time::Instant::now();
        let parsed = parse_json(&wire).expect("large json must parse");
        let elapsed = t0.elapsed();
        assert_eq!(parsed.get_str("cmd"), Some("evalJs"));
        assert_eq!(parsed.get_i64("id"), Some(2));
        assert_eq!(parsed.get_i64("reqId"), Some(77));
        assert_eq!(parsed.get_str("script"), Some(script.as_str()));
        assert!(
            elapsed < Duration::from_millis(500),
            "parse_json on 1.6MB UTF-8 payload took {:?} (expected < 500ms)",
            elapsed
        );
    }
}
