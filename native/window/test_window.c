// test_window.c — C-level self-test for libhapsim_window.dylib
// Verifies ABI version, headless BGRA frame presentation, IOSurface allocation,
// PNG export (magic + IHDR dimensions), framebuffer readback, resize, and event queue.

#include "hapsim_window.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

typedef struct {
    int page_ended;
    int eval_fn_done;
    int eval_fn_had_error;
    int eval_shadow_done;
    int eval_shadow_ok;
    int eval_video_done;
    int eval_video_ok;
    int eval_subres_done;
    int eval_subres_ok;
    int eval_zoom_done;
    int eval_zoom_ok;
    int subres_hits;
    int subres_local_img_hit;
    int subres_shadow_css_hit;
    int subres_wxfile_hit;
    int subres_wxfile_http_hit;
    int subres_fetch_hit;
    char shadow_detail[256];
    char video_detail[256];
    char subres_detail[256];
    char zoom_detail[256];
} WvTestState;

static long long extract_json_int_field(const char *json, const char *key) {
    if (!json || !key) return 0;
    const char *p = strstr(json, key);
    if (!p) return 0;
    p += strlen(key);
    while (*p == ' ' || *p == ':' || *p == '"') p++;
    return strtoll(p, NULL, 10);
}

static void wv_test_cb(int32_t web_id, const char *event_json, void *user_data) {
    WvTestState *st = (WvTestState *)user_data;
    if (!st || !event_json) return;
    if (strstr(event_json, "\"__hapsim_subresource__\"")) {
        long long cid = extract_json_int_field(event_json, "\"callId\"");
        st->subres_hits++;
        // Valid 1x1 red PNG in base64
        static const char *kPng1x1B64 =
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==";
        char reply[1024];
        if (strstr(event_json, "bill@2x.png")) {
            st->subres_local_img_hit = 1;
            snprintf(reply, sizeof(reply),
                     "{\"hit\":true,\"code\":200,\"mimeType\":\"image/png\",\"isBase64\":true,\"data\":\"%s\"}",
                     kPng1x1B64);
            hapsim_win_webview_reply_js_bridge(web_id, (int64_t)cid, reply);
        } else if (strstr(event_json, "flow@2x.png")) {
            st->subres_shadow_css_hit = 1;
            snprintf(reply, sizeof(reply),
                     "{\"hit\":true,\"code\":200,\"mimeType\":\"image/png\",\"isBase64\":true,\"data\":\"%s\"}",
                     kPng1x1B64);
            hapsim_win_webview_reply_js_bridge(web_id, (int64_t)cid, reply);
        } else if (strstr(event_json, "wxfile://usr/icon.png") || strstr(event_json, "wxfile:\\/\\/usr\\/icon.png")) {
            st->subres_wxfile_hit = 1;
            snprintf(reply, sizeof(reply),
                     "{\"hit\":true,\"code\":200,\"mimeType\":\"image/png\",\"isBase64\":true,\"data\":\"%s\"}",
                     kPng1x1B64);
            hapsim_win_webview_reply_js_bridge(web_id, (int64_t)cid, reply);
        } else if (strstr(event_json, "wxfile.open.weixin.qq.com")) {
            st->subres_wxfile_http_hit = 1;
            snprintf(reply, sizeof(reply),
                     "{\"hit\":true,\"code\":200,\"mimeType\":\"image/png\",\"isBase64\":true,\"data\":\"%s\"}",
                     kPng1x1B64);
            hapsim_win_webview_reply_js_bridge(web_id, (int64_t)cid, reply);
        } else if (strstr(event_json, "local.json")) {
            st->subres_fetch_hit = 1;
            snprintf(reply, sizeof(reply),
                     "{\"hit\":true,\"code\":200,\"mimeType\":\"application/json\",\"isBase64\":false,\"data\":\"{\\\"balance\\\":\\\"88.50\\\"}\"}");
            hapsim_win_webview_reply_js_bridge(web_id, (int64_t)cid, reply);
        } else {
            hapsim_win_webview_reply_js_bridge(web_id, (int64_t)cid, "{\"hit\":false}");
        }
        return;
    }
    if (strstr(event_json, "\"event\":\"pageEnd\"") || strstr(event_json, "\"event\" : \"pageEnd\"")) {
        st->page_ended = 1;
    }
    if (strstr(event_json, "\"reqId\":701") || strstr(event_json, "\"reqId\" : 701")) {
        st->eval_fn_done = 1;
        if (strstr(event_json, "\"error\"")) st->eval_fn_had_error = 1;
    }
    if (strstr(event_json, "\"reqId\":702") || strstr(event_json, "\"reqId\" : 702")) {
        st->eval_shadow_done = 1;
        snprintf(st->shadow_detail, sizeof(st->shadow_detail), "%s", event_json);
        if (strstr(event_json, "SHADOW_OK")) st->eval_shadow_ok = 1;
    }
    if (strstr(event_json, "\"reqId\":703") || strstr(event_json, "\"reqId\" : 703")) {
        st->eval_video_done = 1;
        snprintf(st->video_detail, sizeof(st->video_detail), "%s", event_json);
        if (strstr(event_json, "VIDEO_EMBED_OK")) st->eval_video_ok = 1;
    }
    if (strstr(event_json, "\"reqId\":704") || strstr(event_json, "\"reqId\" : 704")) {
        st->eval_subres_done = 1;
        snprintf(st->subres_detail, sizeof(st->subres_detail), "%s", event_json);
        if (strstr(event_json, "SUBRES_OK")) st->eval_subres_ok = 1;
    }
    if (strstr(event_json, "\"reqId\":705") || strstr(event_json, "\"reqId\" : 705")) {
        st->eval_zoom_done = 1;
        snprintf(st->zoom_detail, sizeof(st->zoom_detail), "%s", event_json);
        if (strstr(event_json, "ZOOM_CSP_OK")) st->eval_zoom_ok = 1;
    }
}

int main(void) {
    printf("[test_window] ABI version: %d\n", hapsim_win_abi_version());
    assert(hapsim_win_abi_version() == HAPSIM_WINDOW_ABI_VERSION);

    const int W = 360, H = 640;
    HapsimWindowConfig cfg = {
        .width = W,
        .height = H,
        .scale = 2.0f,
        .headless = 1,
        .window_mode = HAPSIM_WIN_HIDDEN,
        .float_on_top = 0,
        .status_bar_px = 44,
        .nav_bar_px = 28,
        .title = "hapsim test",
        .subtitle = "smoke"
    };
    assert(hapsim_win_create(&cfg) == 0);

    // Fill a distinct BGRA gradient test pattern
    uint8_t *fb = (uint8_t *)malloc((size_t)W * H * 4);
    assert(fb != NULL);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            size_t i = ((size_t)y * W + x) * 4;
            fb[i + 0] = (uint8_t)((x * 255) / W);       // B
            fb[i + 1] = (uint8_t)((y * 255) / H);       // G
            fb[i + 2] = (uint8_t)(0x40 + ((x + y) & 0x7f)); // R
            fb[i + 3] = 0xFF;                           // A
        }
    }
    assert(hapsim_win_present_bgra(fb, W, H, W * 4) == 0);

    // Readback check
    uint8_t *rb = (uint8_t *)malloc((size_t)W * H * 4);
    int32_t rw = 0, rh = 0;
    int copied = hapsim_win_copy_bgra(rb, (size_t)W * H * 4, &rw, &rh);
    assert(copied == W * H * 4);
    assert(rw == W && rh == H);
    assert(memcmp(fb, rb, (size_t)W * H * 4) == 0);

    // Save PNG & verify PNG header + dimensions
    char tmp_png[] = "/tmp/hapsim_win_test_XXXXXX.png";
    int fd = mkstemps(tmp_png, 4);
    assert(fd >= 0);
    close(fd);
    assert(hapsim_win_save_png(tmp_png) == 0);

    FILE *f = fopen(tmp_png, "rb");
    assert(f != NULL);
    uint8_t hdr[24];
    assert(fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr));
    // Also read full PNG bytes and feed them into hapsim_win_present_jpeg (ImageIO handles both JPEG & PNG)
    fseek(f, 0, SEEK_END);
    long png_sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *png_buf = (uint8_t *)malloc((size_t)png_sz);
    assert(png_buf && fread(png_buf, 1, (size_t)png_sz, f) == (size_t)png_sz);
    fclose(f);
    unlink(tmp_png);

    const uint8_t png_sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    assert(memcmp(hdr, png_sig, 8) == 0);
    assert(memcmp(hdr + 12, "IHDR", 4) == 0);
    assert(read_be32(hdr + 16) == (uint32_t)W);
    assert(read_be32(hdr + 20) == (uint32_t)H);

    // Test HFB1 SHM mirror + ImageIO decode path (verifying top-down orientation!)
    char tmp_shm[] = "/tmp/hapsim_win_shm_XXXXXX.hfb1";
    int sfd = mkstemps(tmp_shm, 5);
    assert(sfd >= 0);
    close(sfd);
    assert(hapsim_win_set_shm_out(tmp_shm) == 0);
    assert(hapsim_win_present_jpeg(png_buf, (size_t)png_sz) == 0);
    free(png_buf);

    int32_t dw = 0, dh = 0;
    assert(hapsim_win_copy_bgra(rb, (size_t)W * H * 4, &dw, &dh) == W * H * 4);
    assert(dw == W && dh == H);
    // Verify top-left pixel (0,0) and bottom-right pixel (W-1, H-1) match original fb (no vertical flip!)
    assert(memcmp(rb, fb, 4) == 0);
    size_t last_px = ((size_t)(H - 1) * W + (W - 1)) * 4;
    assert(memcmp(rb + last_px, fb + last_px, 4) == 0);

    FILE *sf = fopen(tmp_shm, "rb");
    assert(sf != NULL);
    uint8_t shdr[32];
    assert(fread(shdr, 1, 32, sf) == 32);
    fseek(sf, 0, SEEK_END);
    long shm_sz = ftell(sf);
    fclose(sf);
    unlink(tmp_shm);
    assert(memcmp(shdr, "HFB1", 4) == 0);
    assert(shm_sz == 32L + (long)W * H * 4);
    assert(hapsim_win_set_shm_out(NULL) == 0);

    // Event queue check
    uint64_t seq0 = hapsim_win_event_seq();
    assert(hapsim_win_post_event(HAPSIM_EV_TOUCH_DOWN, 123.5f, 456.0f, 0.0f) == 0);
    assert(hapsim_win_post_event(HAPSIM_EV_TOUCH_UP, 123.5f, 456.0f, 0.0f) == 0);
    assert(hapsim_win_event_seq() == seq0 + 2);

    HapsimEvent ev;
    assert(hapsim_win_poll_event(&ev) == 1);
    assert(ev.type == HAPSIM_EV_TOUCH_DOWN && ev.x == 123.5f && ev.y == 456.0f && ev.nanos > 0);
    assert(hapsim_win_poll_event(&ev) == 1);
    assert(ev.type == HAPSIM_EV_TOUCH_UP);
    assert(hapsim_win_poll_event(&ev) == 0);

    // Resize check
    assert(hapsim_win_resize(640, 360, 2.0f) == 0);
    HapsimWindowStats st;
    hapsim_win_get_stats(&st);
    assert(st.width == 640 && st.height == 360 && st.headless == 1 && st.frames_presented == 2);

    free(fb);
    free(rb);
    hapsim_win_destroy();

    // High-DPI frame upscale & coordinate mapping check (reproduces 412x892 window receiving 1080x2340 frame)
    HapsimWindowConfig hcfg = {
        .width = 412,
        .height = 892,
        .scale = 1.25f,
        .headless = 1,
        .window_mode = HAPSIM_WIN_HIDDEN,
        .title = "hapsim coord test",
    };
    assert(hapsim_win_create(&hcfg) == 0);
    float vw0 = 0.0f, vh0 = 0.0f;
    assert(hapsim_win_get_view_size(&vw0, &vh0) == 0);
    assert(vw0 > 329.0f && vw0 < 330.2f && vh0 > 713.0f && vh0 < 714.2f);

    // Push a 1080x2340 frame (as Previewer sends for Meituan / Huawei Calculator)
    const int HW = 1080, HH = 2340;
    uint8_t *hfb = (uint8_t *)calloc((size_t)HW * HH * 4, 1);
    assert(hfb != NULL);
    assert(hapsim_win_present_bgra(hfb, HW, HH, HW * 4) == 0);
    free(hfb);

    // Clicking Meituan "同意" center in 412x892 view points (540/1080 * 329.6, 1701/2340 * 713.6)
    float vx_agree = vw0 * (540.0f / 1080.0f);
    float vy_agree = vh0 * (1701.0f / 2340.0f);
    assert(hapsim_win_inject_view_mouse(HAPSIM_EV_TOUCH_DOWN, vx_agree, vy_agree) == 0);
    assert(hapsim_win_inject_view_mouse(HAPSIM_EV_TOUCH_UP, vx_agree, vy_agree) == 0);
    HapsimEvent mev;
    assert(hapsim_win_poll_event(&mev) == 1 && mev.type == HAPSIM_EV_TOUCH_DOWN);
    assert(mev.x >= 539.0f && mev.x <= 541.0f && mev.y >= 1700.0f && mev.y <= 1702.0f);
    assert(hapsim_win_poll_event(&mev) == 1 && mev.type == HAPSIM_EV_TOUCH_UP);

    // Verify user-reproduced click point (223/1.25, 644/1.25) maps to ~(584, 1689)
    float dx = 0.0f, dy = 0.0f;
    assert(hapsim_win_map_view_point(223.0f / 1.25f, 644.0f / 1.25f, vw0, vh0, &dx, &dy) == 0);
    assert(dx >= 583.0f && dx <= 586.0f && dy >= 1688.0f && dy <= 1691.0f);

    // Verify arbitrary resized window (e.g. dragged to 500x1083 points) & landscape rotation (2340x1080)
    assert(hapsim_win_map_view_point(250.0f, 541.5f, 500.0f, 1083.0f, &dx, &dy) == 0);
    assert(dx >= 539.0f && dx <= 541.0f && dy >= 1169.0f && dy <= 1171.0f);

    assert(hapsim_win_resize(2340, 1080, 3.0f) == 0);
    assert(hapsim_win_map_view_point(390.0f, 180.0f, 780.0f, 360.0f, &dx, &dy) == 0);
    assert(dx >= 1169.0f && dx <= 1171.0f && dy >= 539.0f && dy <= 541.0f);

    // WebView cookie write barrier + synchronous get_cookie + javascript: stripping check
    assert(hapsim_win_webview_set_cookie("https://weixin110.qq.com/security/", "wx_uuid=test_123; Path=/; Secure") == 0);
    assert(hapsim_win_webview_set_cookie("https://weixin110.qq.com/security/", "a=1; b=2") == 0);
    char ck_buf[1024];
    int ck_len = hapsim_win_webview_get_cookie("https://weixin110.qq.com/security/check", ck_buf, sizeof(ck_buf));
    assert(ck_len > 0);
    assert(strstr(ck_buf, "wx_uuid=test_123") != NULL);
    assert(strstr(ck_buf, "a=1") != NULL && strstr(ck_buf, "b=2") != NULL);
    assert(hapsim_win_webview_reply_load_intercept(1, 999, 0) == 0);
    // Verify file:// URL with query string and unencoded chars does not fail/crash
    assert(hapsim_win_webview_load_url(1, "file:///tmp/result_page/80214362/app.html?needUiInit=1&query=666", NULL) == 0);
    // No active visible WKWebView in headless mode -> tap/swipe must return 1 (pass through to Previewer)
    assert(hapsim_win_webview_tap(800.0f, 2170.0f) == 1);
    assert(hapsim_win_webview_swipe(540.0f, 1800.0f, 540.0f, 600.0f) == 1);
    assert(hapsim_win_webview_navigate(1, "tap:800.0,2170.0") == 1);
    assert(hapsim_win_webview_navigate(1, "swipe:540.0,1800.0,540.0,600.0") == 1);
    hapsim_win_destroy();

    // Real WKWebView self-test in hidden Cocoa window mode (headless=0, HAPSIM_WIN_HIDDEN):
    // 1. WKErrorJavaScriptResultTypeIsUnsupported (code 5) from `$gwx_XC_1 = function(){}` must succeed without error.
    // 2. bootJs resolveDeepTarget + fireTouch must pierce nested open + closed ShadowRoots to the inner button.
    // 3. Multi-WKWebView re-show z-order promotion works cleanly without crash.
    HapsimWindowConfig wcfg = cfg;
    wcfg.headless = 0;
    wcfg.window_mode = HAPSIM_WIN_HIDDEN;
    assert(hapsim_win_create(&wcfg) == 0);

    WvTestState wvs;
    memset(&wvs, 0, sizeof(wvs));
    hapsim_win_webview_set_callback(wv_test_cb, &wvs);
    assert(hapsim_win_webview_create(7, 0.0f, 0.0f, (float)W, (float)H, "HapsimTestUA") == 0);
    assert(hapsim_win_webview_create(8, 0.0f, 0.0f, (float)W, (float)H, "HapsimTestUA") == 0);
    assert(hapsim_win_webview_set_frame(8, 0.0f, 0.0f, (float)W, (float)H, (float)W, (float)H) == 0);
    assert(hapsim_win_webview_set_visible(8, 1) == 0);
    assert(hapsim_win_webview_set_visible(8, 0) == 0);
    assert(hapsim_win_webview_set_frame(7, 0.0f, 0.0f, (float)W, (float)H, (float)W, (float)H) == 0);
    assert(hapsim_win_webview_set_visible(7, 1) == 0);
    const char *shadow_html =
        "<!doctype html><html><head>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<meta http-equiv='Content-Security-Policy' content=\"script-src 'self' 'unsafe-inline' 'unsafe-eval'; img-src 'self' data: https:;\">"
        "</head><body style='margin:0;padding:0'>"
        "<div id='outer' style='width:300px;height:300px'></div>"
        "<script>"
        "var outer=document.getElementById('outer');"
        "var sr1=outer.attachShadow({mode:'open'});"
        "var mid=document.createElement('div');"
        "mid.style.cssText='width:240px;height:240px';"
        "sr1.appendChild(mid);"
        "var sr2=mid.attachShadow({mode:'closed'});"
        "var btn=document.createElement('button');"
        "btn.id='deepBtn'; btn.style.cssText='width:200px;height:100px;display:block';"
        "btn.textContent='TAP';"
        "window.__hits=[];"
        "btn.addEventListener('touchstart',function(e){window.__hits.push('ts:'+e.target.id);});"
        "btn.addEventListener('touchend',function(e){window.__hits.push('te:'+e.target.id+':'+e.touches.length+':'+e.changedTouches.length);});"
        "sr2.appendChild(btn);"
        "</script></body></html>";
    assert(hapsim_win_webview_load_data(7, shadow_html, "text/html", "utf-8", "https://servicewechat.com/preload/page-frame.html") == 0);
    for (int i = 0; i < 200 && !wvs.page_ended; i++) {
        hapsim_win_pump_events(25);
    }
    assert(wvs.page_ended == 1);

    // Test 1: function-valued expression triggers WKErrorJavaScriptResultTypeIsUnsupported (code 5) -> must succeed!
    assert(hapsim_win_webview_eval_js(7, "$gwx_XC_1=function(a){return a+1;}", 701) == 0);
    for (int i = 0; i < 120 && !wvs.eval_fn_done; i++) {
        hapsim_win_pump_events(25);
    }
    assert(wvs.eval_fn_done == 1);
    assert(wvs.eval_fn_had_error == 0);

    // Test 2: resolveDeepTarget pierces open -> closed ShadowRoot to #deepBtn and fireTouch delivers touchstart+touchend!
    const char *shadow_probe_js =
        "(function(){"
        "var okFn = (typeof $gwx_XC_1 === 'function' && $gwx_XC_1(41) === 42);"
        "var el = window.__hapsimResolveDeepTarget(document.getElementById('outer'), 50, 50, null);"
        "var id = el ? el.id : 'none';"
        "window.__hapsimFireTouch('touchstart', el, {clientX:50,clientY:50}, true);"
        "window.__hapsimFireTouch('touchend', el, {clientX:50,clientY:50}, false);"
        "var hits = (window.__hits || []).join(',');"
        "return (okFn && id === 'deepBtn' && hits === 'ts:deepBtn,te:deepBtn:0:1') ? 'SHADOW_OK' : ('FAIL:' + okFn + ':' + id + ':' + hits);"
        "})()";
    assert(hapsim_win_webview_eval_js(7, shadow_probe_js, 702) == 0);
    for (int i = 0; i < 120 && !wvs.eval_shadow_done; i++) {
        hapsim_win_pump_events(25);
    }
    assert(wvs.eval_shadow_done == 1);
    if (!wvs.eval_shadow_ok) {
        fprintf(stderr, "[test_window] shadow probe failed: %s\n", wvs.shadow_detail);
    }
    assert(wvs.eval_shadow_ok == 1);
    // Test 3: control-port hapsim_win_webview_tap routes to top-most visible WebView 7 and returns 0
    assert(hapsim_win_webview_tap(80.0f, 80.0f) == 0);
    hapsim_win_pump_events(50);

    // Test 4: ArkWeb <embed type="native/video"> in-place HTML5 <video> renderer end-to-end
    const char *embed_video_probe_js =
        "(function(){"
        "var box=document.createElement('div');"
        "box.style.cssText='width:300px;height:200px';"
        "var em=document.createElement('embed');"
        "em.setAttribute('type','native/video');"
        "em.setAttribute('embed-id','901');"
        "em.setAttribute('src','901');"
        "box.appendChild(em); document.body.appendChild(box);"
        "window.__hapsimOnProxyInvoke('WeixinJSCoreNative','invokeHandler',['insertXWebVideo',JSON.stringify({viewId:901,filePath:'https://example.com/demo.mp4',objectFit:'cover',muted:true,loop:true,autoplay:false})]);"
        "var v=box.querySelector('video');"
        "var mounted=!!(v && v.getAttribute('src')==='https://example.com/demo.mp4' && v.style.objectFit==='cover' && v.muted===true && v.loop===true);"
        "window.__hapsimOnProxyInvoke('__WeixinJSBridgeNativeProxy__','_call',['WeixinJSCore','invokeHandler',['operateXWebVideo',JSON.stringify({viewId:901,type:'playbackRate',data:[1.5]})]]);"
        "var rateOk=!!(v && Math.abs(v.playbackRate-1.5)<0.01);"
        "window.__hapsimOnProxyInvoke('WeixinJSCoreNative','invokeHandler',['removeXWebVideo',JSON.stringify({viewId:901})]);"
        "var removed=!box.querySelector('video');"
        "return (mounted && rateOk && removed) ? 'VIDEO_EMBED_OK' : ('FAIL:'+mounted+':'+rateOk+':'+removed);"
        "})()";
    assert(hapsim_win_webview_eval_js(7, embed_video_probe_js, 703) == 0);
    for (int i = 0; i < 120 && !wvs.eval_video_done; i++) {
        hapsim_win_pump_events(25);
    }
    assert(wvs.eval_video_done == 1);
    if (!wvs.eval_video_ok) {
        fprintf(stderr, "[test_window] video embed probe failed: %s\n", wvs.video_detail);
    }
    assert(wvs.eval_video_ok == 1);

    // Test 5: Virtual-origin subresource interception (<img>, synchronous CSSStyleProperties
    // backgroundImage setter before DOM attachment, wxfile:// + http://wxfile.open.weixin.qq.com/,
    // fetch(), and external CDN passthrough)
    const char *subres_kickoff_js =
        "(function(){"
        "window.__subResState={img1:0,img2:0,img3:0,bal:'',cssSyncRw:false,cdnBypass:false};"
        "window.__subResState.cdnBypass=(window.__hapsimRewriteSubresourceUrl('https://cdn.example.com/a.png')==='https://cdn.example.com/a.png');"
        "var i1=new Image();"
        "i1.onload=function(){window.__subResState.img1=i1.naturalWidth;};"
        "i1.src='/Images/bill@2x.png';"
        "document.body.appendChild(i1);"
        "var i2=new Image();"
        "i2.onload=function(){window.__subResState.img2=i2.naturalWidth;};"
        "i2.src='wxfile://usr/icon.png';"
        "document.body.appendChild(i2);"
        "var i3=new Image();"
        "i3.onload=function(){window.__subResState.img3=i3.naturalWidth;};"
        "i3.src='http://wxfile.open.weixin.qq.com/usr/avatar.png';"
        "document.body.appendChild(i3);"
        "var host=document.createElement('div');"
        "var sr=host.attachShadow({mode:'open'});"
        "var bg=document.createElement('div');"
        "bg.style.width='16px'; bg.style.height='16px';"
        "bg.style.backgroundImage='url(\"/Images/flow@2x.png\")';"
        "window.__subResState.cssSyncRw=(bg.style.backgroundImage.indexOf('hapsim-res://proxy?u=')>=0);"
        "sr.appendChild(bg); document.body.appendChild(host);"
        "fetch('/api/local.json').then(function(r){return r.json();}).then(function(j){window.__subResState.bal=j.balance||'';});"
        "return 'KICKED';"
        "})()";
    assert(hapsim_win_webview_eval_js(7, subres_kickoff_js, 709) == 0);
    for (int i = 0; i < 160 && !(wvs.subres_local_img_hit && wvs.subres_shadow_css_hit && wvs.subres_wxfile_hit && wvs.subres_wxfile_http_hit && wvs.subres_fetch_hit); i++) {
        hapsim_win_pump_events(25);
    }
    // Give WebKit a couple runloop ticks to decode the 1x1 PNGs & resolve fetch Promise
    for (int i = 0; i < 20; i++) {
        hapsim_win_pump_events(20);
    }
    const char *subres_check_js =
        "(function(){"
        "var s=window.__subResState||{};"
        "return (s.img1===1 && s.img2===1 && s.img3===1 && s.bal==='88.50' && s.cssSyncRw && s.cdnBypass)"
        "  ? 'SUBRES_OK' : ('FAIL:'+JSON.stringify(s));"
        "})()";
    assert(hapsim_win_webview_eval_js(7, subres_check_js, 704) == 0);
    for (int i = 0; i < 120 && !wvs.eval_subres_done; i++) {
        hapsim_win_pump_events(25);
    }
    assert(wvs.eval_subres_done == 1);
    if (!wvs.eval_subres_ok || !wvs.subres_local_img_hit || !wvs.subres_shadow_css_hit ||
        !wvs.subres_wxfile_hit || !wvs.subres_wxfile_http_hit || !wvs.subres_fetch_hit) {
        fprintf(stderr, "[test_window] subres probe failed: detail=%s hits=%d img=%d css=%d wxfile=%d wxfileHttp=%d fetch=%d\n",
                wvs.subres_detail, wvs.subres_hits, wvs.subres_local_img_hit,
                wvs.subres_shadow_css_hit, wvs.subres_wxfile_hit, wvs.subres_wxfile_http_hit, wvs.subres_fetch_hit);
    }
    assert(wvs.subres_local_img_hit == 1);
    assert(wvs.subres_shadow_css_hit == 1);
    assert(wvs.subres_wxfile_hit == 1);
    assert(wvs.subres_wxfile_http_hit == 1);
    assert(wvs.subres_fetch_hit == 1);
    assert(wvs.eval_subres_ok == 1);

    // Test 6: pageZoom locks CSS viewport width to HarmonyOS logical device width (origW / dpr = 360px)
    // even when macOS window sim_view is scaled to 180pt (half width), and CSP meta permits hapsim-res:.
    assert(hapsim_win_webview_set_frame(7, 0.0f, 0.0f, 1080.0f, 2340.0f, 1080.0f, 2340.0f) == 0);
    for (int i = 0; i < 12; i++) {
        hapsim_win_pump_events(20);
    }
    const char *zoom_csp_probe_js =
        "(function(){"
        "var iw=window.innerWidth, cw=document.documentElement.clientWidth;"
        "var meta=document.querySelector('meta[http-equiv=\"Content-Security-Policy\"]');"
        "var csp=meta ? (meta.getAttribute('content')||'') : '';"
        "var cspOk=(csp.indexOf('hapsim-res:')>=0);"
        "return (iw===360 && cw===360 && cspOk) ? 'ZOOM_CSP_OK' : ('FAIL:iw='+iw+',cw='+cw+',csp='+csp);"
        "})()";
    assert(hapsim_win_webview_eval_js(7, zoom_csp_probe_js, 705) == 0);
    for (int i = 0; i < 120 && !wvs.eval_zoom_done; i++) {
        hapsim_win_pump_events(25);
    }
    assert(wvs.eval_zoom_done == 1);
    if (!wvs.eval_zoom_ok) {
        fprintf(stderr, "[test_window] zoom/csp probe failed: %s\n", wvs.zoom_detail);
    }
    assert(wvs.eval_zoom_ok == 1);

    assert(hapsim_win_webview_destroy(7) == 0);
    assert(hapsim_win_webview_destroy(8) == 0);
    hapsim_win_webview_set_callback(NULL, NULL);

    hapsim_win_destroy();
    printf("[test_window] ALL PASS (PNG %dx%d + HiDPI Coord + WebView Cookie/Tap/Code5/ShadowDOM/EmbedVideo/Subresource/PageZoom+CSP OK)\n", W, H);
    return 0;
}
