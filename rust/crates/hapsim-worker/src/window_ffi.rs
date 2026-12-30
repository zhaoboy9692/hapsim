#![allow(dead_code)]
//! Dynamic FFI binding to `native/window/libhapsim_window.dylib` (macOS Cocoa + 3-IOSurface + WKWebView)
//! with seamless cross-platform fallback on Linux ARM64 (pure headless/SHM presentation).

use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::path::{Path, PathBuf};
use std::ptr;

pub const HAPSIM_EV_TOUCH_DOWN: i32 = 1;
pub const HAPSIM_EV_TOUCH_UP: i32 = 2;
pub const HAPSIM_EV_TOUCH_MOVE: i32 = 3;
pub const HAPSIM_EV_WHEEL: i32 = 4;
pub const HAPSIM_EV_BACK: i32 = 5;
pub const HAPSIM_EV_HOME: i32 = 6;
pub const HAPSIM_EV_CLOSE: i32 = 7;
pub const HAPSIM_EV_CHAR: i32 = 8;
pub const HAPSIM_EV_KEY: i32 = 9;
pub const HAPSIM_EV_COMMAND: i32 = 10;
pub const HAPSIM_EV_TOUCH2_DOWN: i32 = 11;
pub const HAPSIM_EV_TOUCH2_MOVE: i32 = 12;
pub const HAPSIM_EV_TOUCH2_UP: i32 = 13;
pub const HAPSIM_EV_RESIZE: i32 = 14;

fn to_cstring_lossy(s: &str) -> CString {
    if !s.as_bytes().contains(&0) {
        if let Ok(cs) = CString::new(s) {
            return cs;
        }
    }
    let clean: Vec<u8> = s.bytes().filter(|&b| b != 0).collect();
    CString::new(clean).unwrap_or_else(|_| CString::new("").unwrap())
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct HapsimEvent {
    pub ev_type: i32,
    pub x: f32,
    pub y: f32,
    pub v: f32,
    pub nanos: u64,
}

#[repr(C)]
pub struct HapsimWindowConfig {
    pub width: i32,
    pub height: i32,
    pub scale: f32,
    pub headless: i32,
    pub window_mode: i32,
    pub float_on_top: i32,
    pub status_bar_px: i32,
    pub nav_bar_px: i32,
    pub title: *const c_char,
    pub subtitle: *const c_char,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct HapsimWindowStats {
    pub width: i32,
    pub height: i32,
    pub scale: f32,
    pub headless: i32,
    pub visible: i32,
    pub floating: i32,
    pub recording: i32,
    pub frames_presented: u64,
    pub vsync_count: u64,
    pub queue_dropped: u64,
    pub current_iosurface_id: u32,
}

pub type WebViewEventCb = extern "C" fn(web_id: i32, event_json: *const c_char, user_data: *mut c_void);

const RTLD_NOW: c_int = 0x2;
const RTLD_LOCAL: c_int = 0x4;

extern "C" {
    fn dlopen(filename: *const c_char, flag: c_int) -> *mut c_void;
    fn dlsym(handle: *mut c_void, symbol: *const c_char) -> *mut c_void;
    fn dlerror() -> *const c_char;
}

unsafe fn load_sym<T>(handle: *mut c_void, name: &str) -> Result<T, String> {
    let cname = CString::new(name).map_err(|_| format!("invalid symbol name {name}"))?;
    let p = dlsym(handle, cname.as_ptr());
    if p.is_null() {
        return Err(format!("missing symbol '{name}' in libhapsim_window"));
    }
    Ok(std::mem::transmute_copy(&p))
}

pub struct WindowLib {
    _handle: *mut c_void,
    fn_abi_version: extern "C" fn() -> c_int,
    fn_create: extern "C" fn(*const HapsimWindowConfig) -> c_int,
    fn_destroy: extern "C" fn(),
    fn_run_loop: extern "C" fn(),
    fn_pump_events: extern "C" fn(i32),
    fn_stop: extern "C" fn(),
    fn_present_bgra: extern "C" fn(*const u8, i32, i32, i32) -> c_int,
    fn_present_jpeg: Option<extern "C" fn(*const u8, usize) -> c_int>,
    fn_set_shm_out: extern "C" fn(*const c_char) -> c_int,
    fn_save_png: extern "C" fn(*const c_char) -> c_int,
    fn_record_start: Option<extern "C" fn(*const c_char) -> c_int>,
    fn_record_stop: Option<extern "C" fn() -> i64>,
    fn_post_event: extern "C" fn(i32, f32, f32, f32) -> c_int,
    fn_poll_event: extern "C" fn(*mut HapsimEvent) -> c_int,
    fn_resize: extern "C" fn(i32, i32, f32) -> c_int,
    fn_set_title: extern "C" fn(*const c_char, *const c_char),
    fn_set_mode: Option<extern "C" fn(i32)>,
    fn_set_float: Option<extern "C" fn(i32)>,
    fn_set_system_bars: Option<extern "C" fn(i32, i32, i32, i32)>,
    fn_set_cursor: Option<extern "C" fn(f32, f32, i32, i32)>,
    fn_get_stats: extern "C" fn(*mut HapsimWindowStats),
    fn_get_view_size: Option<extern "C" fn(*mut f32, *mut f32) -> c_int>,
    fn_inject_view_mouse: Option<extern "C" fn(i32, f32, f32) -> c_int>,
    fn_wv_set_cb: Option<extern "C" fn(WebViewEventCb, *mut c_void)>,
    fn_wv_create: Option<extern "C" fn(i32, f32, f32, f32, f32, *const c_char) -> c_int>,
    fn_wv_set_frame: Option<extern "C" fn(i32, f32, f32, f32, f32, f32, f32) -> c_int>,
    fn_wv_set_visible: Option<extern "C" fn(i32, i32) -> c_int>,
    fn_wv_set_ua: Option<extern "C" fn(i32, *const c_char) -> c_int>,
    fn_wv_load_url: Option<extern "C" fn(i32, *const c_char, *const c_char) -> c_int>,
    fn_wv_load_data: Option<extern "C" fn(i32, *const c_char, *const c_char, *const c_char, *const c_char) -> c_int>,
    fn_wv_eval_js: Option<extern "C" fn(i32, *const c_char, i64) -> c_int>,
    fn_wv_set_cookie: Option<extern "C" fn(*const c_char, *const c_char) -> c_int>,
    fn_wv_get_cookie: Option<extern "C" fn(*const c_char, *mut c_char, usize) -> c_int>,
    fn_wv_reg_proxy: Option<extern "C" fn(i32, *const c_char, *const c_char) -> c_int>,
    fn_wv_reply_bridge: Option<extern "C" fn(i32, i64, *const c_char) -> c_int>,
    fn_wv_reply_intercept: Option<extern "C" fn(i32, i64, c_int) -> c_int>,
    fn_wv_navigate: Option<extern "C" fn(i32, *const c_char) -> c_int>,
    fn_wv_destroy: Option<extern "C" fn(i32) -> c_int>,
}

// Safety: `libhapsim_window.dylib` documents thread-safe presentation, events, stats, and WebView ops.
unsafe impl Send for WindowLib {}
unsafe impl Sync for WindowLib {}

impl WindowLib {
    pub fn find_default_dylib() -> Option<PathBuf> {
        if let Ok(p) = std::env::var("HAPSIM_WINDOW_DYLIB") {
            let pb = PathBuf::from(p);
            if pb.exists() {
                return Some(pb);
            }
        }
        let mut candidates = vec![
            PathBuf::from("native/window/libhapsim_window.dylib"),
            PathBuf::from("../native/window/libhapsim_window.dylib"),
            PathBuf::from("../../native/window/libhapsim_window.dylib"),
        ];
        if let Ok(exe) = std::env::current_exe() {
            if let Some(dir) = exe.parent() {
                candidates.push(dir.join("libhapsim_window.dylib"));
                candidates.push(dir.join("../../../native/window/libhapsim_window.dylib"));
                candidates.push(dir.join("../../../../native/window/libhapsim_window.dylib"));
            }
        }
        candidates.into_iter().find(|p| p.exists())
    }

    pub fn load(path: &Path) -> Result<Self, String> {
        let cpath = CString::new(path.to_string_lossy().as_bytes())
            .map_err(|_| "invalid dylib path".to_string())?;
        let handle = unsafe { dlopen(cpath.as_ptr(), RTLD_NOW | RTLD_LOCAL) };
        if handle.is_null() {
            let err = unsafe {
                let p = dlerror();
                if p.is_null() {
                    "dlopen failed".to_string()
                } else {
                    CStr::from_ptr(p).to_string_lossy().into_owned()
                }
            };
            return Err(format!("dlopen({}) failed: {err}", path.display()));
        }

        unsafe {
            let lib = Self {
                _handle: handle,
                fn_abi_version: load_sym(handle, "hapsim_win_abi_version")?,
                fn_create: load_sym(handle, "hapsim_win_create")?,
                fn_destroy: load_sym(handle, "hapsim_win_destroy")?,
                fn_run_loop: load_sym(handle, "hapsim_win_run_loop")?,
                fn_pump_events: load_sym(handle, "hapsim_win_pump_events")?,
                fn_stop: load_sym(handle, "hapsim_win_stop")?,
                fn_present_bgra: load_sym(handle, "hapsim_win_present_bgra")?,
                fn_present_jpeg: load_sym(handle, "hapsim_win_present_jpeg").ok(),
                fn_set_shm_out: load_sym(handle, "hapsim_win_set_shm_out")?,
                fn_save_png: load_sym(handle, "hapsim_win_save_png")?,
                fn_record_start: load_sym(handle, "hapsim_win_record_start").ok(),
                fn_record_stop: load_sym(handle, "hapsim_win_record_stop").ok(),
                fn_post_event: load_sym(handle, "hapsim_win_post_event")?,
                fn_poll_event: load_sym(handle, "hapsim_win_poll_event")?,
                fn_resize: load_sym(handle, "hapsim_win_resize")?,
                fn_set_title: load_sym(handle, "hapsim_win_set_title")?,
                fn_set_mode: load_sym(handle, "hapsim_win_set_mode").ok(),
                fn_set_float: load_sym(handle, "hapsim_win_set_float").ok(),
                fn_set_system_bars: load_sym(handle, "hapsim_win_set_system_bars").ok(),
                fn_set_cursor: load_sym(handle, "hapsim_win_set_cursor").ok(),
                fn_get_stats: load_sym(handle, "hapsim_win_get_stats")?,
                fn_get_view_size: load_sym(handle, "hapsim_win_get_view_size").ok(),
                fn_inject_view_mouse: load_sym(handle, "hapsim_win_inject_view_mouse").ok(),
                fn_wv_set_cb: load_sym(handle, "hapsim_win_webview_set_callback").ok(),
                fn_wv_create: load_sym(handle, "hapsim_win_webview_create").ok(),
                fn_wv_set_frame: load_sym(handle, "hapsim_win_webview_set_frame").ok(),
                fn_wv_set_visible: load_sym(handle, "hapsim_win_webview_set_visible").ok(),
                fn_wv_set_ua: load_sym(handle, "hapsim_win_webview_set_user_agent").ok(),
                fn_wv_load_url: load_sym(handle, "hapsim_win_webview_load_url").ok(),
                fn_wv_load_data: load_sym(handle, "hapsim_win_webview_load_data").ok(),
                fn_wv_eval_js: load_sym(handle, "hapsim_win_webview_eval_js").ok(),
                fn_wv_set_cookie: load_sym(handle, "hapsim_win_webview_set_cookie").ok(),
                fn_wv_get_cookie: load_sym(handle, "hapsim_win_webview_get_cookie").ok(),
                fn_wv_reg_proxy: load_sym(handle, "hapsim_win_webview_register_proxy").ok(),
                fn_wv_reply_bridge: load_sym(handle, "hapsim_win_webview_reply_js_bridge").ok(),
                fn_wv_reply_intercept: load_sym(handle, "hapsim_win_webview_reply_load_intercept").ok(),
                fn_wv_navigate: load_sym(handle, "hapsim_win_webview_navigate").ok(),
                fn_wv_destroy: load_sym(handle, "hapsim_win_webview_destroy").ok(),
            };
            let abi = (lib.fn_abi_version)();
            if abi != 1 {
                return Err(format!("unsupported libhapsim_window ABI version {abi}"));
            }
            Ok(lib)
        }
    }

    pub fn create(
        &self,
        width: i32,
        height: i32,
        scale: f32,
        headless: bool,
        window_mode: i32,
        float_on_top: bool,
        title: &str,
        subtitle: &str,
    ) -> i32 {
        let ct = CString::new(title).unwrap_or_else(|_| CString::new("hapsim").unwrap());
        let cs = CString::new(subtitle).unwrap_or_else(|_| CString::new("").unwrap());
        let cfg = HapsimWindowConfig {
            width,
            height,
            scale,
            headless: if headless { 1 } else { 0 },
            window_mode,
            float_on_top: if float_on_top { 1 } else { 0 },
            status_bar_px: 0,
            nav_bar_px: 0,
            title: ct.as_ptr(),
            subtitle: if subtitle.is_empty() {
                ptr::null()
            } else {
                cs.as_ptr()
            },
        };
        (self.fn_create)(&cfg)
    }

    pub fn destroy(&self) {
        (self.fn_destroy)();
    }

    pub fn run_loop(&self) {
        (self.fn_run_loop)();
    }

    pub fn pump_events(&self, timeout_ms: i32) {
        (self.fn_pump_events)(timeout_ms);
    }

    pub fn stop(&self) {
        (self.fn_stop)();
    }

    pub fn present_bgra(&self, pixels: &[u8], width: i32, height: i32, stride: i32) -> i32 {
        (self.fn_present_bgra)(pixels.as_ptr(), width, height, stride)
    }

    pub fn set_shm_out(&self, path: &str) -> i32 {
        if let Ok(cp) = CString::new(path) {
            (self.fn_set_shm_out)(cp.as_ptr())
        } else {
            -1
        }
    }

    pub fn save_png(&self, path: &str) -> i32 {
        if let Ok(cp) = CString::new(path) {
            (self.fn_save_png)(cp.as_ptr())
        } else {
            -1
        }
    }

    pub fn post_event(&self, ev_type: i32, x: f32, y: f32, v: f32) -> i32 {
        (self.fn_post_event)(ev_type, x, y, v)
    }

    pub fn poll_event(&self) -> Option<HapsimEvent> {
        let mut ev = HapsimEvent::default();
        if (self.fn_poll_event)(&mut ev) != 0 {
            Some(ev)
        } else {
            None
        }
    }

    pub fn resize(&self, w: i32, h: i32, scale: f32) -> i32 {
        (self.fn_resize)(w, h, scale)
    }

    pub fn set_title(&self, title: &str, subtitle: &str) {
        let ct = CString::new(title).unwrap_or_else(|_| CString::new("hapsim").unwrap());
        let cs = CString::new(subtitle).unwrap_or_else(|_| CString::new("").unwrap());
        (self.fn_set_title)(
            ct.as_ptr(),
            if subtitle.is_empty() {
                ptr::null()
            } else {
                cs.as_ptr()
            },
        );
    }

    pub fn get_stats(&self) -> HapsimWindowStats {
        let mut st = HapsimWindowStats::default();
        (self.fn_get_stats)(&mut st);
        st
    }

    pub fn set_mode(&self, mode: i32) {
        if let Some(f) = self.fn_set_mode {
            f(mode);
        }
    }

    pub fn set_float(&self, enabled: bool) {
        if let Some(f) = self.fn_set_float {
            f(if enabled { 1 } else { 0 });
        }
    }

    pub fn set_system_bars(&self, status_px: i32, nav_px: i32, dark_status: bool, dark_nav: bool) {
        if let Some(f) = self.fn_set_system_bars {
            f(
                status_px,
                nav_px,
                if dark_status { 1 } else { 0 },
                if dark_nav { 1 } else { 0 },
            );
        }
    }

    pub fn set_cursor(&self, x: f32, y: f32, pressed: bool, hide: bool) {
        if let Some(f) = self.fn_set_cursor {
            f(x, y, if pressed { 1 } else { 0 }, if hide { 1 } else { 0 });
        }
    }

    pub fn get_view_size(&self) -> (f32, f32) {
        if let Some(f) = self.fn_get_view_size {
            let mut vw = 0.0f32;
            let mut vh = 0.0f32;
            if f(&mut vw, &mut vh) == 0 {
                return (vw, vh);
            }
        }
        let st = self.get_stats();
        let sc = if st.scale > 0.0 { st.scale } else { 1.0 };
        (st.width as f32 / sc, st.height as f32 / sc)
    }

    pub fn inject_view_mouse(&self, ev_type: i32, view_x: f32, view_y: f32) -> i32 {
        if let Some(f) = self.fn_inject_view_mouse {
            f(ev_type, view_x, view_y)
        } else {
            let st = self.get_stats();
            let sc = if st.scale > 0.0 { st.scale } else { 1.0 };
            self.post_event(ev_type, view_x * sc, view_y * sc, 0.0)
        }
    }

    pub fn record_start(&self, path: &str) -> i32 {
        if let Some(f) = self.fn_record_start {
            let cp = to_cstring_lossy(path);
            f(cp.as_ptr())
        } else {
            -1
        }
    }

    pub fn record_stop(&self) -> i64 {
        if let Some(f) = self.fn_record_stop {
            f()
        } else {
            -1
        }
    }

    pub fn present_jpeg(&self, jpeg: &[u8]) -> i32 {
        if let Some(f) = self.fn_present_jpeg {
            f(jpeg.as_ptr(), jpeg.len())
        } else {
            -1
        }
    }

    pub fn webview_set_callback(&self, cb: WebViewEventCb, user: *mut c_void) {
        if let Some(f) = self.fn_wv_set_cb {
            f(cb, user);
        }
    }

    pub fn webview_get_cookie(&self, url: &str) -> String {
        let Some(f) = self.fn_wv_get_cookie else {
            return String::new();
        };
        let cu = to_cstring_lossy(url);
        let mut buf = vec![0u8; 32768];
        let n = f(cu.as_ptr(), buf.as_mut_ptr() as *mut c_char, buf.len());
        if n <= 0 {
            return String::new();
        }
        let len = (n as usize).min(buf.len());
        if let Some(nul) = buf[..len].iter().position(|&b| b == 0) {
            String::from_utf8_lossy(&buf[..nul]).into_owned()
        } else {
            String::from_utf8_lossy(&buf[..len]).into_owned()
        }
    }

    pub fn dispatch_webview_cmd(&self, op: &str, web_id: i32, raw: &hapsim_ipc::JsonVal) -> i32 {
        match op {
            "create" => {
                if let Some(f) = self.fn_wv_create {
                    let x = raw.get_f64("x").unwrap_or(0.0) as f32;
                    let y = raw.get_f64("y").unwrap_or(0.0) as f32;
                    let w = raw.get_f64("w").or_else(|| raw.get_f64("width")).unwrap_or(1080.0) as f32;
                    let h = raw.get_f64("h").or_else(|| raw.get_f64("height")).unwrap_or(2340.0) as f32;
                    let ua = to_cstring_lossy(
                        raw.get_str("ua")
                            .or_else(|| raw.get_str("userAgent"))
                            .unwrap_or(""),
                    );
                    let rc = f(web_id, x, y, w, h, ua.as_ptr());
                    if let Some(vis) = raw.get_bool("visible") {
                        if !vis {
                            if let Some(fv) = self.fn_wv_set_visible {
                                fv(web_id, 0);
                            }
                        }
                    }
                    if let Some(url_str) = raw.get_str("url") {
                        if !url_str.is_empty() {
                            if let Some(fl) = self.fn_wv_load_url {
                                let cu = to_cstring_lossy(url_str);
                                let hdrs = raw
                                    .get("headers")
                                    .map(|hv| match hv {
                                        hapsim_ipc::JsonVal::Str(s) => s.clone(),
                                        other => other.to_json_string(),
                                    })
                                    .unwrap_or_default();
                                let ch = to_cstring_lossy(&hdrs);
                                fl(web_id, cu.as_ptr(), ch.as_ptr());
                            }
                        }
                    }
                    return rc;
                }
            }
            "setFrame" => {
                if let Some(f) = self.fn_wv_set_frame {
                    let x = raw.get_f64("x").unwrap_or(0.0) as f32;
                    let y = raw.get_f64("y").unwrap_or(0.0) as f32;
                    let w = raw.get_f64("w").or_else(|| raw.get_f64("width")).unwrap_or(0.0) as f32;
                    let h = raw.get_f64("h").or_else(|| raw.get_f64("height")).unwrap_or(0.0) as f32;
                    let ow = raw.get_f64("origW").unwrap_or(0.0) as f32;
                    let oh = raw.get_f64("origH").unwrap_or(0.0) as f32;
                    let rc = f(web_id, x, y, w, h, ow, oh);
                    if let Some(vis) = raw.get_bool("visible") {
                        if let Some(fv) = self.fn_wv_set_visible {
                            fv(web_id, if vis { 1 } else { 0 });
                        }
                    }
                    return rc;
                }
            }
            "setVisible" => {
                if let Some(f) = self.fn_wv_set_visible {
                    let vis = if raw.get_bool("visible").unwrap_or(true) { 1 } else { 0 };
                    return f(web_id, vis);
                }
            }
            "setUserAgent" => {
                if let Some(f) = self.fn_wv_set_ua {
                    let ua = to_cstring_lossy(
                        raw.get_str("ua")
                            .or_else(|| raw.get_str("userAgent"))
                            .unwrap_or(""),
                    );
                    return f(web_id, ua.as_ptr());
                }
            }
            "loadUrl" => {
                if let Some(f) = self.fn_wv_load_url {
                    let url = to_cstring_lossy(raw.get_str("url").unwrap_or(""));
                    let hdrs = raw
                        .get("headers")
                        .map(|hv| match hv {
                            hapsim_ipc::JsonVal::Str(s) => s.clone(),
                            other => other.to_json_string(),
                        })
                        .unwrap_or_default();
                    let ch = to_cstring_lossy(&hdrs);
                    return f(web_id, url.as_ptr(), ch.as_ptr());
                }
            }
            "loadData" | "loadHtml" => {
                if let Some(f) = self.fn_wv_load_data {
                    let data = to_cstring_lossy(
                        raw.get_str("data")
                            .or_else(|| raw.get_str("html"))
                            .unwrap_or(""),
                    );
                    let mime = to_cstring_lossy(raw.get_str("mimeType").unwrap_or("text/html"));
                    let enc = to_cstring_lossy(raw.get_str("encoding").unwrap_or("utf-8"));
                    let base = to_cstring_lossy(raw.get_str("baseUrl").unwrap_or("about:blank"));
                    return f(web_id, data.as_ptr(), mime.as_ptr(), enc.as_ptr(), base.as_ptr());
                }
            }
            "evalJs" => {
                if let Some(f) = self.fn_wv_eval_js {
                    let js = to_cstring_lossy(
                        raw.get_str("script")
                            .or_else(|| raw.get_str("js"))
                            .unwrap_or(""),
                    );
                    let req_id = raw.get_i64("reqId").unwrap_or(0);
                    return f(web_id, js.as_ptr(), req_id);
                }
            }
            "setCookie" => {
                if let Some(f) = self.fn_wv_set_cookie {
                    let url = to_cstring_lossy(raw.get_str("url").unwrap_or(""));
                    let ck = to_cstring_lossy(raw.get_str("cookie").unwrap_or(""));
                    return f(url.as_ptr(), ck.as_ptr());
                }
            }
            "registerProxy" | "registerJsProxy" => {
                if let Some(f) = self.fn_wv_reg_proxy {
                    let name = to_cstring_lossy(
                        raw.get_str("name")
                            .or_else(|| raw.get_str("object"))
                            .unwrap_or(""),
                    );
                    let meth = raw
                        .get("methods")
                        .map(|m| match m {
                            hapsim_ipc::JsonVal::Str(s) => s.clone(),
                            other => other.to_json_string(),
                        })
                        .unwrap_or_else(|| "[]".to_string());
                    let cm = to_cstring_lossy(&meth);
                    return f(web_id, name.as_ptr(), cm.as_ptr());
                }
            }
            "jsProxyResult" | "jsBridgeResult" | "replyJsBridge" => {
                if let Some(f) = self.fn_wv_reply_bridge {
                    let call_id = raw.get_i64("callId").unwrap_or(0);
                    let res = raw
                        .get_str("result")
                        .map(|s| s.to_string())
                        .or_else(|| raw.get("result").map(|v| v.to_json_string()))
                        .unwrap_or_default();
                    let cr = to_cstring_lossy(&res);
                    return f(web_id, call_id, cr.as_ptr());
                }
            }
            "replyLoadIntercept" => {
                if let Some(f) = self.fn_wv_reply_intercept {
                    let req_id = raw.get_i64("reqId").unwrap_or(0);
                    let block = raw
                        .get_bool("block")
                        .or_else(|| raw.get_bool("intercept"))
                        .unwrap_or(false);
                    return f(web_id, req_id, if block { 1 } else { 0 });
                }
                return 0;
            }
            "navigate" | "nav" => {
                if let Some(f) = self.fn_wv_navigate {
                    let act = to_cstring_lossy(raw.get_str("action").unwrap_or("reload"));
                    return f(web_id, act.as_ptr());
                }
            }
            "destroy" => {
                if let Some(f) = self.fn_wv_destroy {
                    return f(web_id);
                }
            }
            _ => {}
        }
        -1
    }
}
