// hapsim_window.h — Stable C ABI for the Apple Silicon macOS native Cocoa + IOSurface
// simulator window and headless offscreen framebuffer.
//
// Designed for zero-copy/single-copy BGRA presentation (3-IOSurface ring),
// 120fps CADisplayLink pacing, native touch/drag/pinch/wheel/keyboard/menu input,
// H.264 screen recording, PNG screenshot export, and headless CI operation.

#ifndef HAPSIM_WINDOW_H
#define HAPSIM_WINDOW_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HAPSIM_WINDOW_ABI_VERSION 1

// Window display modes (aligned with apksim --window)
typedef enum {
    HAPSIM_WIN_FRONT      = 0,  // Regular app, shown and focused
    HAPSIM_WIN_NOFOCUS    = 1,  // Shown on top without stealing focus
    HAPSIM_WIN_BACKGROUND = 2,  // Ordered behind other windows
    HAPSIM_WIN_MINIMIZED  = 3,  // Minimized to Dock
    HAPSIM_WIN_HIDDEN     = 4   // Hidden (ordered out)
} HapsimWindowMode;

// Input & lifecycle events captured from the Mac window or injected programmatically
typedef enum {
    HAPSIM_EV_NONE        = 0,
    HAPSIM_EV_TOUCH_DOWN  = 1,  // x, y in device pixels; v = pointer_id (0)
    HAPSIM_EV_TOUCH_UP    = 2,  // x, y in device pixels; v = pointer_id (0)
    HAPSIM_EV_TOUCH_MOVE  = 3,  // x, y in device pixels; v = pointer_id (0)
    HAPSIM_EV_WHEEL       = 4,  // x, y in device pixels; v = delta_y
    HAPSIM_EV_BACK        = 5,  // Escape / Cmd+Left / Device > Back / swipe back
    HAPSIM_EV_HOME        = 6,  // Cmd+Shift+H / Device > Home
    HAPSIM_EV_CLOSE       = 7,  // Window closed or Cmd+Q
    HAPSIM_EV_CHAR        = 8,  // x = flags (1=pasted), v = UTF-16 code unit
    HAPSIM_EV_KEY         = 9,  // x = modifiers bitmask, v = OHOS keycode
    HAPSIM_EV_COMMAND     = 10, // x = HapsimCommandTag
    HAPSIM_EV_TOUCH2_DOWN = 11, // Second finger (Option-drag / trackpad pinch)
    HAPSIM_EV_TOUCH2_MOVE = 12,
    HAPSIM_EV_TOUCH2_UP   = 13,
    HAPSIM_EV_RESIZE      = 14  // x = new_w px, y = new_h px, v = 1 if live drag finished
} HapsimEventType;

// Key modifier bitmask (aligned with OHOS / apksim)
typedef enum {
    HAPSIM_MOD_SHIFT = 0x1,
    HAPSIM_MOD_ALT   = 0x2,
    HAPSIM_MOD_CTRL  = 0x1000,
    HAPSIM_MOD_META  = 0x10000
} HapsimModifiers;

// Menu / shortcut command tags carried in HAPSIM_EV_COMMAND (event.x)
typedef enum {
    HAPSIM_CMD_SCREENSHOT      = 1,
    HAPSIM_CMD_RECORD_TOGGLE   = 2,
    HAPSIM_CMD_ROTATE_LEFT     = 3,
    HAPSIM_CMD_ROTATE_RIGHT    = 4,
    HAPSIM_CMD_APPEARANCE      = 5,
    HAPSIM_CMD_DEVICE_PHONE    = 6,
    HAPSIM_CMD_DEVICE_FOLDABLE = 7,
    HAPSIM_CMD_DEVICE_TABLET   = 8,
    HAPSIM_CMD_HOME            = 9,
    HAPSIM_CMD_BACK            = 10,
    HAPSIM_CMD_ZOOM_ACTUAL     = 11,
    HAPSIM_CMD_ZOOM_FIT        = 12,
    HAPSIM_CMD_ZOOM_IN         = 13,
    HAPSIM_CMD_ZOOM_OUT        = 14
} HapsimCommandTag;

typedef struct {
    int32_t  type;
    float    x;
    float    y;
    float    v;
    uint64_t nanos;  // CLOCK_UPTIME_RAW timestamp in nanoseconds
} HapsimEvent;

typedef struct {
    int32_t     width;        // Device framebuffer width in pixels (e.g. 412*3 = 1236 or 540)
    int32_t     height;       // Device framebuffer height in pixels
    float       scale;        // Device pixels per window point (e.g. 2.0 or 3.0)
    int32_t     headless;     // 1 = offscreen only (no AppKit/WindowServer), 0 = native Cocoa window
    int32_t     window_mode;  // HapsimWindowMode
    int32_t     float_on_top; // 1 = NSFloatingWindowLevel
    int32_t     status_bar_px;// Status bar overlay height in device px (0 = off)
    int32_t     nav_bar_px;   // Gesture handle overlay height in device px (0 = off)
    const char *title;        // Window title (UTF-8)
    const char *subtitle;     // Window subtitle / owner label (UTF-8, optional)
} HapsimWindowConfig;

typedef struct {
    int32_t  width;
    int32_t  height;
    float    scale;
    int32_t  headless;
    int32_t  visible;
    int32_t  floating;
    int32_t  recording;
    uint64_t frames_presented;
    uint64_t vsync_count;
    uint64_t queue_dropped;
    uint32_t current_iosurface_id;
} HapsimWindowStats;

// Lifecycle
int  hapsim_win_abi_version(void);
int  hapsim_win_create(const HapsimWindowConfig *cfg);
void hapsim_win_destroy(void);

// Run loop integration (windowed mode only; no-op in headless mode)
// - hapsim_win_run_loop: blocks the main thread inside [NSApp run] until hapsim_win_stop() is called.
// - hapsim_win_pump_events: drains pending AppKit events for up to timeout_ms without blocking indefinitely.
void hapsim_win_run_loop(void);
void hapsim_win_pump_events(int32_t timeout_ms);
void hapsim_win_stop(void);

// Frame presentation (thread-safe; callable from render/host thread)
// Pixel format: 32-bit BGRA (B, G, R, A in memory order, premultiplied alpha).
int  hapsim_win_present_bgra(const uint8_t *bgra, int32_t width, int32_t height, int32_t stride_bytes);
// Decode JPEG bytes directly via ImageIO into the 3-IOSurface BGRA ring (fast path for Previewer WS stream).
int  hapsim_win_present_jpeg(const uint8_t *jpeg_data, size_t jpeg_len);
// Present an existing IOSurface by its global/shared IOSurfaceID (zero-copy bridge for external renderers).
int  hapsim_win_present_iosurface_id(uint32_t surface_id);
// Attach/present a POSIX shared memory BGRA buffer (name e.g. "/hapsim_fb_<pid>").
int  hapsim_win_attach_shm(const char *shm_name, int32_t width, int32_t height);
int  hapsim_win_present_shm(void);
void hapsim_win_detach_shm(void);
// Mirror every presented frame atomically to an HFB1 file (32B header + BGRA) for `hapsim serve` / web_bridge.
int  hapsim_win_set_shm_out(const char *path);

// Snapshot & recording
// Writes the current presented BGRA frame as a lossless PNG file (works in BOTH headless & windowed modes).
int  hapsim_win_save_png(const char *path);
// Copies the latest BGRA frame into caller buffer (returns bytes copied or <0 on error).
int  hapsim_win_copy_bgra(uint8_t *out_buf, size_t buf_size, int32_t *out_w, int32_t *out_h);
// H.264 screen recording (.mp4 or .mov); returns 0 on success.
int  hapsim_win_record_start(const char *path);
// Stops recording; returns duration in milliseconds, or -1 if not recording.
int64_t hapsim_win_record_stop(void);

// Event queue (thread-safe)
int      hapsim_win_post_event(int32_t type, float x, float y, float v);
int      hapsim_win_poll_event(HapsimEvent *out_ev);
uint64_t hapsim_win_wait_event(uint64_t seen_seq, int32_t timeout_ms);
uint64_t hapsim_win_event_seq(void);

// Window & overlay controls (thread-safe)
int  hapsim_win_resize(int32_t width, int32_t height, float scale);
void hapsim_win_set_title(const char *title, const char *subtitle);
void hapsim_win_set_mode(int32_t mode);
void hapsim_win_set_float(int32_t enabled);
void hapsim_win_set_system_bars(int32_t status_px, int32_t nav_px, int32_t dark_status, int32_t dark_nav);
void hapsim_win_set_cursor(float x, float y, int32_t pressed, int32_t hide);
void hapsim_win_get_stats(HapsimWindowStats *out_stats);

// Coordinate mapping & view-space input injection (maps Cocoa contentView points -> current framebuffer px)
int  hapsim_win_get_view_size(float *out_view_w, float *out_view_h);
int  hapsim_win_map_view_point(float view_x, float view_y, float view_w, float view_h,
                               float *out_dev_x, float *out_dev_y);
int  hapsim_win_inject_view_mouse(int32_t ev_type, float view_x, float view_y);

// Native WKWebView overlay API (Route B: real macOS WebKit overlay on HapsimView)
// Event callback receives NDJSON-compatible single-line UTF-8 JSON:
//   {"event":"pageBegin|pageEnd|progress|title|error|loadIntercept|evalResult|jsBridge","webId":...}
typedef void (*HapsimWebViewEventCb)(int32_t web_id, const char *event_json, void *user_data);

void hapsim_win_webview_set_callback(HapsimWebViewEventCb cb, void *user_data);
int  hapsim_win_webview_create(int32_t web_id, float x, float y, float w, float h, const char *user_agent);
int  hapsim_win_webview_set_frame(int32_t web_id, float x, float y, float w, float h, float orig_w, float orig_h);
int  hapsim_win_webview_set_visible(int32_t web_id, int32_t visible);
int  hapsim_win_webview_set_user_agent(int32_t web_id, const char *user_agent);
int  hapsim_win_webview_load_url(int32_t web_id, const char *url, const char *headers_json);
int  hapsim_win_webview_load_data(int32_t web_id, const char *data, const char *mime_type,
                                  const char *encoding, const char *base_url);
int  hapsim_win_webview_eval_js(int32_t web_id, const char *script, int64_t req_id);
int  hapsim_win_webview_set_cookie(const char *url, const char *cookie_str);
int  hapsim_win_webview_get_cookie(const char *url, char *out_buf, size_t out_cap);
int  hapsim_win_webview_reply_load_intercept(int32_t web_id, int64_t req_id, int32_t intercept);
int  hapsim_win_webview_register_proxy(int32_t web_id, const char *obj_name, const char *methods_json);
int  hapsim_win_webview_reply_js_bridge(int32_t web_id, int64_t call_id, const char *result_json);
int  hapsim_win_webview_navigate(int32_t web_id, const char *action);
int  hapsim_win_webview_tap(float dev_x, float dev_y);
int  hapsim_win_webview_swipe(float x1, float y1, float x2, float y2);
int  hapsim_win_webview_destroy(int32_t web_id);

#ifdef __cplusplus
}
#endif

#endif // HAPSIM_WINDOW_H
