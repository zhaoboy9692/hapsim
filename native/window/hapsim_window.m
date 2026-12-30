// hapsim_window.m — Native Apple Silicon macOS Cocoa + IOSurface simulator window
// and headless offscreen framebuffer for hapsim.
//
// Architecture inspired by apksim's native/simwindow.m:
//   - 3-IOSurface BGRA ring for tear-free single-copy presentation to WindowServer
//   - Direct IOSurfaceID presentation for zero-copy external/Previewer renderers
//   - POSIX shared-memory BGRA ring attachment
//   - Lock-protected 4096-entry input event queue with condvar wakeup
//   - Full macOS menus, status bar / gesture bar overlays, touch cursor, H.264 recording,
//     and lossless PNG screenshot export via ImageIO (works headless and windowed)

#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <IOSurface/IOSurface.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <CoreMedia/CoreMedia.h>
#import <WebKit/WebKit.h>

#include "hapsim_window.h"
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// ---------------------------------------------------------------- event queue

#define QUEUE_SIZE 4096

static HapsimEvent g_queue[QUEUE_SIZE];
static int g_q_head = 0;
static int g_q_tail = 0;
static uint64_t g_q_seq = 0;
static uint64_t g_q_dropped = 0;
static pthread_mutex_t g_q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_q_cond = PTHREAD_COND_INITIALIZER;

static void post_event_locked(int32_t type, float x, float y, float v) {
    // Coalesce pending resize events so live window drags never backlog.
    if (type == HAPSIM_EV_RESIZE) {
        for (int i = g_q_head; i != g_q_tail; i = (i + 1) % QUEUE_SIZE) {
            if (g_queue[i].type == HAPSIM_EV_RESIZE) {
                g_queue[i].x = x;
                g_queue[i].y = y;
                if (v != 0.0f) g_queue[i].v = v;
                g_queue[i].nanos = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                g_q_seq++;
                pthread_cond_broadcast(&g_q_cond);
                return;
            }
        }
    }
    // Coalesce consecutive touch moves so high-frequency 120Hz drags/sliders never backlog.
    int count = (g_q_tail - g_q_head + QUEUE_SIZE) % QUEUE_SIZE;
    if ((type == HAPSIM_EV_TOUCH_MOVE || type == HAPSIM_EV_TOUCH2_MOVE) && count >= 2) {
        int prev = (g_q_tail - 1 + QUEUE_SIZE) % QUEUE_SIZE;
        if (g_queue[prev].type == type && g_queue[prev].v == v) {
            g_queue[prev].x = x;
            g_queue[prev].y = y;
            g_queue[prev].nanos = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            g_q_seq++;
            pthread_cond_broadcast(&g_q_cond);
            return;
        }
    }
    int next = (g_q_tail + 1) % QUEUE_SIZE;
    if (next == g_q_head) {
        g_q_dropped++;
    } else {
        g_queue[g_q_tail] = (HapsimEvent){
            .type = type,
            .x = x,
            .y = y,
            .v = v,
            .nanos = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
        };
        g_q_tail = next;
    }
    g_q_seq++;
    pthread_cond_broadcast(&g_q_cond);
}

int hapsim_win_post_event(int32_t type, float x, float y, float v) {
    pthread_mutex_lock(&g_q_lock);
    post_event_locked(type, x, y, v);
    pthread_mutex_unlock(&g_q_lock);
    return 0;
}

int hapsim_win_poll_event(HapsimEvent *out_ev) {
    if (!out_ev) return -1;
    pthread_mutex_lock(&g_q_lock);
    int has = 0;
    if (g_q_head != g_q_tail) {
        *out_ev = g_queue[g_q_head];
        g_q_head = (g_q_head + 1) % QUEUE_SIZE;
        has = 1;
    }
    pthread_mutex_unlock(&g_q_lock);
    return has;
}

uint64_t hapsim_win_wait_event(uint64_t seen_seq, int32_t timeout_ms) {
    pthread_mutex_lock(&g_q_lock);
    if (g_q_seq == seen_seq && timeout_ms > 0) {
        struct timespec rel = {
            .tv_sec = timeout_ms / 1000,
            .tv_nsec = (long)(timeout_ms % 1000) * 1000000L
        };
        pthread_cond_timedwait_relative_np(&g_q_cond, &g_q_lock, &rel);
    }
    uint64_t now = g_q_seq;
    pthread_mutex_unlock(&g_q_lock);
    return now;
}

uint64_t hapsim_win_event_seq(void) {
    pthread_mutex_lock(&g_q_lock);
    uint64_t now = g_q_seq;
    pthread_mutex_unlock(&g_q_lock);
    return now;
}

// ---------------------------------------------------------------- framebuffer & IOSurface ring

#define RING_COUNT 3

static pthread_mutex_t g_fb_lock = PTHREAD_MUTEX_INITIALIZER;
static IOSurfaceRef g_surfaces[RING_COUNT] = {NULL, NULL, NULL};
static int g_next_surface = 0;
static uint32_t g_last_surface_id = 0;
static uint8_t *g_latest_bgra = NULL;
static size_t g_latest_cap = 0;
static pthread_mutex_t g_jpeg_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *g_jpeg_decode_buf = NULL;
static size_t g_jpeg_decode_cap = 0;
static int32_t g_dev_w = 0;
static int32_t g_dev_h = 0;
static float g_scale = 2.0f;
static float g_open_scale = 2.0f;
static float g_view_w = 0.0f;
static float g_view_h = 0.0f;
static int32_t g_headless = 1;
static int32_t g_created = 0;
static uint64_t g_frames_presented = 0;
static uint64_t g_vsync_count = 0;

// Optional POSIX shared memory input
static int g_shm_fd = -1;
static uint8_t *g_shm_ptr = NULL;
static size_t g_shm_size = 0;
static int32_t g_shm_w = 0;
static int32_t g_shm_h = 0;

// Optional HFB1 shared-file mirror output (32B header + BGRA) for `hapsim serve`
static char g_shm_out_path[1024] = {0};

static void write_hfb1_mirror(const uint8_t *bgra, int32_t w, int32_t h, uint64_t seq) {
    if (!g_shm_out_path[0] || !bgra || w <= 0 || h <= 0) return;
    char tmp_path[1040];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", g_shm_out_path, (int)getpid());
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;

    struct __attribute__((packed)) {
        char     magic[4];
        uint32_t version;
        uint64_t seq;
        uint32_t width;
        uint32_t height;
        uint32_t stride;
        uint32_t format;
    } hdr = {
        .magic = {'H', 'F', 'B', '1'},
        .version = 1,
        .seq = seq,
        .width = (uint32_t)w,
        .height = (uint32_t)h,
        .stride = (uint32_t)(w * 4),
        .format = 0x42475241u,
    };

    size_t px_bytes = (size_t)w * (size_t)h * 4;
    ssize_t w1 = write(fd, &hdr, sizeof(hdr));
    ssize_t w2 = 0;
    if (w1 == (ssize_t)sizeof(hdr)) {
        size_t done = 0;
        while (done < px_bytes) {
            ssize_t n = write(fd, bgra + done, px_bytes - done);
            if (n <= 0) break;
            done += (size_t)n;
        }
        w2 = (ssize_t)done;
    }
    close(fd);
    if (w1 == (ssize_t)sizeof(hdr) && (size_t)w2 == px_bytes) {
        rename(tmp_path, g_shm_out_path);
    } else {
        unlink(tmp_path);
    }
}

// Screen recording (AVAssetWriter H.264)
static pthread_mutex_t g_rec_lock = PTHREAD_MUTEX_INITIALIZER;
static AVAssetWriter *g_rec_writer = nil;
static AVAssetWriterInputPixelBufferAdaptor *g_rec_adaptor = nil;
static CVPixelBufferRef g_rec_last_buf = NULL;
static CMTime g_rec_last_time;
static uint64_t g_rec_start_ns = 0;
static uint64_t g_rec_last_ns = 0;
static int32_t g_rec_w = 0;
static int32_t g_rec_h = 0;

// Cocoa UI state (main thread only when !g_headless)
static const CGFloat kBottomNavBarHeight = 34.0;
static NSWindow *g_window = nil;
static NSView *g_root_view = nil;
static NSView *g_sim_view = nil;
static NSView *g_canvas_view = nil;
static NSView *g_nav_bar = nil;
static NSView *g_nav_sep = nil;
static NSButton *g_nav_back_btn = nil;
static NSButton *g_nav_home_btn = nil;
static id g_key_monitor = nil;
static IOSurfaceRef g_pending_surf = NULL;
static BOOL g_pending_size_changed = NO;
static int32_t g_pending_pw = 0;
static int32_t g_pending_ph = 0;
static _Atomic(int) g_present_scheduled = 0;
static _Atomic(int) g_win_active = 1;
static _Atomic(int) g_win_occluded = 0;
static _Atomic(uint64_t) g_win_open_ns = 0;
static _Atomic(uint64_t) g_last_bg_present_ns = 0;
static _Atomic(uint64_t) g_throttled_frames = 0;
static CALayer *g_frame_layer = nil;
static CALayer *g_bars_layer = nil;
static CALayer *g_status_layer = nil;
static CATextLayer *g_clock_layer = nil;
static CALayer *g_wifi_layer = nil;
static CALayer *g_battery_layer = nil;
static CALayer *g_handle_layer = nil;
static CALayer *g_cursor_layer = nil;
static NSTimer *g_clock_timer = nil;
static CADisplayLink *g_display_link API_AVAILABLE(macos(14.0)) = nil;
static id g_activity_token = nil;
static NSMenuItem *g_float_item = nil;
static BOOL g_float_on_top = NO;
static BOOL g_self_resizing = NO;
static BOOL g_pinned_for_resize = NO;
static int32_t g_launch_mode = HAPSIM_WIN_FRONT;
static int32_t g_status_px = 0;
static int32_t g_nav_px = 0;
static int32_t g_dark_status = 0;
static int32_t g_dark_nav = 0;
static NSRunningApplication *g_launched_over = nil;

static void on_main(dispatch_block_t block) {
    if (g_headless) return;
    if ([NSThread isMainThread]) {
        block();
        return;
    }
    CFRunLoopRef main_rl = CFRunLoopGetMain();
    CFRunLoopPerformBlock(main_rl, kCFRunLoopCommonModes, block);
    CFRunLoopWakeUp(main_rl);
}

static void free_surfaces_locked(void) {
    for (int i = 0; i < RING_COUNT; i++) {
        if (g_surfaces[i]) {
            CFRelease(g_surfaces[i]);
            g_surfaces[i] = NULL;
        }
    }
    g_next_surface = 0;
    g_last_surface_id = 0;
}

static int alloc_surfaces_locked(int32_t w, int32_t h) {
    free_surfaces_locked();
    if (w <= 0 || h <= 0) return -1;
    @autoreleasepool {
        NSDictionary *props = @{
            (id)kIOSurfaceWidth : @(w),
            (id)kIOSurfaceHeight : @(h),
            (id)kIOSurfaceBytesPerElement : @4,
            (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA'),
        };
        for (int i = 0; i < RING_COUNT; i++) {
            g_surfaces[i] = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            if (!g_surfaces[i]) {
                free_surfaces_locked();
                return -1;
            }
        }
    }
    size_t need = (size_t)w * (size_t)h * 4;
    if (need > g_latest_cap) {
        uint8_t *nb = (uint8_t *)realloc(g_latest_bgra, need);
        if (!nb) return -1;
        g_latest_bgra = nb;
        g_latest_cap = need;
    }
    memset(g_latest_bgra, 0, need);
    g_dev_w = w;
    g_dev_h = h;
    return 0;
}

// ---------------------------------------------------------------- screen recording

static void record_bgra_frame(const uint8_t *bgra, int32_t w, int32_t h) {
    pthread_mutex_lock(&g_rec_lock);
    if (g_rec_writer && g_rec_adaptor.assetWriterInput.readyForMoreMediaData &&
        w == g_rec_w && h == g_rec_h) {
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (!g_rec_start_ns) g_rec_start_ns = now;
        if (g_rec_last_ns == 0 || (now - g_rec_last_ns) >= 16000000ULL) {
            CVPixelBufferRef pb = NULL;
            if (CVPixelBufferPoolCreatePixelBuffer(NULL, g_rec_adaptor.pixelBufferPool, &pb) == kCVReturnSuccess) {
                CVPixelBufferLockBaseAddress(pb, 0);
                uint8_t *dst = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
                size_t ds = CVPixelBufferGetBytesPerRow(pb);
                size_t row = (size_t)w * 4;
                for (int32_t y = 0; y < h; y++) {
                    memcpy(dst + (size_t)y * ds, bgra + (size_t)y * row, row);
                }
                CVPixelBufferUnlockBaseAddress(pb, 0);
                g_rec_last_time = CMTimeMake((int64_t)(now - g_rec_start_ns), 1000000000);
                [g_rec_adaptor appendPixelBuffer:pb withPresentationTime:g_rec_last_time];
                if (g_rec_last_buf) CVPixelBufferRelease(g_rec_last_buf);
                g_rec_last_buf = pb;
                g_rec_last_ns = now;
            }
        }
    }
    pthread_mutex_unlock(&g_rec_lock);
}

int hapsim_win_record_start(const char *path) {
    if (!path || !*path) return -1;
    pthread_mutex_lock(&g_fb_lock);
    int32_t w = g_dev_w, h = g_dev_h;
    size_t sz = (size_t)w * (size_t)h * 4;
    uint8_t *snap = (g_latest_bgra && sz > 0) ? (uint8_t *)malloc(sz) : NULL;
    if (snap) memcpy(snap, g_latest_bgra, sz);
    pthread_mutex_unlock(&g_fb_lock);

    if (w <= 0 || h <= 0) {
        free(snap);
        return -1;
    }

    int rc = 0;
    @autoreleasepool {
        NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
        pthread_mutex_lock(&g_rec_lock);
        if (g_rec_writer) {
            rc = -2;
        } else {
            NSError *err = nil;
            [[NSFileManager defaultManager] removeItemAtURL:url error:nil];
            AVFileType ftype = [url.pathExtension.lowercaseString isEqualToString:@"mp4"]
                                   ? AVFileTypeMPEG4
                                   : AVFileTypeQuickTimeMovie;
            AVAssetWriter *writer = [AVAssetWriter assetWriterWithURL:url fileType:ftype error:&err];
            NSDictionary *settings = @{
                AVVideoCodecKey : AVVideoCodecTypeH264,
                AVVideoWidthKey : @(w),
                AVVideoHeightKey : @(h),
            };
            AVAssetWriterInput *input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo
                                                                           outputSettings:settings];
            input.expectsMediaDataInRealTime = YES;
            NSDictionary *attrs = @{
                (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
                (id)kCVPixelBufferWidthKey : @(w),
                (id)kCVPixelBufferHeightKey : @(h),
            };
            AVAssetWriterInputPixelBufferAdaptor *ad =
                [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:input
                                                                                 sourcePixelBufferAttributes:attrs];
            if (!writer || ![writer canAddInput:input]) {
                rc = -3;
            } else {
                [writer addInput:input];
                [writer startWriting];
                [writer startSessionAtSourceTime:kCMTimeZero];
                g_rec_writer = writer;
                g_rec_adaptor = ad;
                g_rec_start_ns = 0;
                g_rec_last_ns = 0;
                g_rec_w = w;
                g_rec_h = h;
                if (g_rec_last_buf) {
                    CVPixelBufferRelease(g_rec_last_buf);
                    g_rec_last_buf = NULL;
                }
                g_rec_last_time = kCMTimeZero;
            }
        }
        pthread_mutex_unlock(&g_rec_lock);
    }

    if (rc == 0 && snap) {
        record_bgra_frame(snap, w, h);
    }
    free(snap);
    return rc;
}

int64_t hapsim_win_record_stop(void) {
    pthread_mutex_lock(&g_fb_lock);
    int32_t w = g_dev_w, h = g_dev_h;
    size_t sz = (size_t)w * (size_t)h * 4;
    uint8_t *snap = (g_latest_bgra && sz > 0) ? (uint8_t *)malloc(sz) : NULL;
    if (snap) memcpy(snap, g_latest_bgra, sz);
    pthread_mutex_unlock(&g_fb_lock);

    pthread_mutex_lock(&g_rec_lock);
    g_rec_last_ns = 0;
    pthread_mutex_unlock(&g_rec_lock);
    if (snap) {
        record_bgra_frame(snap, w, h);
        free(snap);
    }

    int64_t duration_ms = -1;
    @autoreleasepool {
        pthread_mutex_lock(&g_rec_lock);
        AVAssetWriter *writer = g_rec_writer;
        AVAssetWriterInputPixelBufferAdaptor *ad = g_rec_adaptor;
        CVPixelBufferRef held = g_rec_last_buf;
        CMTime last_t = g_rec_last_time;
        uint64_t start_ns = g_rec_start_ns;
        g_rec_writer = nil;
        g_rec_adaptor = nil;
        g_rec_last_buf = NULL;
        pthread_mutex_unlock(&g_rec_lock);

        if (writer) {
            uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            CMTime end = CMTimeMake((int64_t)(now - (start_ns ? start_ns : now)), 1000000000);
            if (held) {
                CMTime t = CMTimeSubtract(end, CMTimeMake(1000000, 1000000000));
                if (CMTimeCompare(t, last_t) > 0 && ad.assetWriterInput.readyForMoreMediaData) {
                    [ad appendPixelBuffer:held withPresentationTime:t];
                }
                CVPixelBufferRelease(held);
            }
            [writer.inputs.firstObject markAsFinished];
            [writer endSessionAtSourceTime:end];
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            [writer finishWritingWithCompletionHandler:^{
                dispatch_semaphore_signal(done);
            }];
            dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
            duration_ms = (int64_t)(CMTimeGetSeconds(end) * 1000.0);
        }
    }
    return duration_ms;
}

// ---------------------------------------------------------------- Cocoa helpers

static void flush_latest_frame_now_main(void);

static void apply_window_mode_main(int32_t mode) {
    NSWindow *w = g_window;
    if (!w) return;
    if (mode != HAPSIM_WIN_HIDDEN && NSApp.hidden) {
        [NSApp unhideWithoutActivation];
    }
    if (mode != HAPSIM_WIN_HIDDEN && mode != HAPSIM_WIN_MINIMIZED && w.miniaturized) {
        [w deminiaturize:nil];
    }
    switch (mode) {
        case HAPSIM_WIN_FRONT:
            atomic_store(&g_win_active, 1);
            atomic_store(&g_win_occluded, 0);
            atomic_store(&g_last_bg_present_ns, 0);
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            [w makeKeyAndOrderFront:nil];
            [w orderFrontRegardless];
            [NSApp activateIgnoringOtherApps:YES];
            flush_latest_frame_now_main();
            break;
        case HAPSIM_WIN_NOFOCUS:
            atomic_store(&g_win_occluded, 0);
            atomic_store(&g_last_bg_present_ns, 0);
            [w orderFrontRegardless];
            flush_latest_frame_now_main();
            break;
        case HAPSIM_WIN_BACKGROUND:
            atomic_store(&g_win_active, 0);
            atomic_store(&g_win_occluded, 0);
            [w orderBack:nil];
            break;
        case HAPSIM_WIN_MINIMIZED:
            atomic_store(&g_win_active, 0);
            atomic_store(&g_win_occluded, 1);
            if (!w.visible && !w.miniaturized) [w orderBack:nil];
            [w miniaturize:nil];
            break;
        case HAPSIM_WIN_HIDDEN:
            atomic_store(&g_win_active, 0);
            atomic_store(&g_win_occluded, 1);
            [w orderOut:nil];
            break;
    }
}

static void apply_float_main(void) {
    if (g_float_item) {
        g_float_item.state = g_float_on_top ? NSControlStateValueOn : NSControlStateValueOff;
    }
    NSWindow *w = g_window;
    if (!w || (w.styleMask & NSWindowStyleMaskFullScreen)) return;
    NSWindowCollectionBehavior b = NSWindowCollectionBehaviorDefault;
    if (g_float_on_top) {
        b = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
        if (@available(macOS 13.0, *)) {
            b |= NSWindowCollectionBehaviorCanJoinAllApplications;
        }
    }
    w.collectionBehavior = b;
    w.level = g_float_on_top ? NSFloatingWindowLevel : NSNormalWindowLevel;
}

static CGImageRef sf_symbol_image(NSString *name, NSColor *color, CGFloat pts) {
    NSImage *img = [NSImage imageWithSystemSymbolName:name accessibilityDescription:nil];
    if (!img) return NULL;
    NSImageSymbolConfiguration *cfg = [[NSImageSymbolConfiguration configurationWithPointSize:pts
                                                                                       weight:NSFontWeightSemibold]
        configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationWithPaletteColors:@[ color ]]];
    img = [img imageWithSymbolConfiguration:cfg];
    NSRect r = NSMakeRect(0, 0, img.size.width, img.size.height);
    return [img CGImageForProposedRect:&r context:nil hints:nil];
}

static void update_clock_main(void) {
    if (!g_clock_layer) return;
    NSDateFormatter *f = [[NSDateFormatter alloc] init];
    f.dateFormat = @"H:mm";
    g_clock_layer.string = [f stringFromDate:[NSDate date]];
}

static void layout_system_bars_main(void) {
    if (!g_frame_layer) return;
    CGFloat W = g_frame_layer.bounds.size.width;
    CGFloat H = g_frame_layer.bounds.size.height;
    if (W <= 1.0 || H <= 1.0) {
        CGFloat sc = g_scale > 0.1f ? g_scale : 2.0f;
        W = g_dev_w / sc;
        H = g_dev_h / sc;
    }
    CGFloat sx = (g_dev_w > 0 && W > 1.0) ? ((CGFloat)g_dev_w / W) : (g_scale > 0.1f ? g_scale : 2.0f);
    CGFloat sh = g_status_px > 0 ? fmin(32.0, fmax(16.0, g_status_px / sx)) : 0.0;
    CGFloat nh = g_nav_px > 0 ? fmin(24.0, fmax(12.0, g_nav_px / sx)) : 0.0;

    if (!g_bars_layer && sh <= 0 && nh <= 0) return;

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (!g_bars_layer) {
        CGFloat backing = g_window.backingScaleFactor ?: 2.0;
        g_bars_layer = [CALayer layer];
        g_bars_layer.zPosition = 10;
        [g_frame_layer addSublayer:g_bars_layer];

        g_status_layer = [CALayer layer];
        [g_bars_layer addSublayer:g_status_layer];

        g_clock_layer = [CATextLayer layer];
        g_clock_layer.font = (__bridge CFTypeRef)[NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium];
        g_clock_layer.fontSize = 12;
        g_clock_layer.contentsScale = backing;
        [g_status_layer addSublayer:g_clock_layer];

        g_wifi_layer = [CALayer layer];
        g_wifi_layer.contentsGravity = kCAGravityResizeAspect;
        g_wifi_layer.contentsScale = backing;
        [g_status_layer addSublayer:g_wifi_layer];

        g_battery_layer = [CALayer layer];
        g_battery_layer.contentsGravity = kCAGravityResizeAspect;
        g_battery_layer.contentsScale = backing;
        [g_status_layer addSublayer:g_battery_layer];

        g_handle_layer = [CALayer layer];
        g_handle_layer.cornerRadius = 2.0;
        [g_bars_layer addSublayer:g_handle_layer];

        update_clock_main();
        g_clock_timer = [NSTimer scheduledTimerWithTimeInterval:5.0 repeats:YES block:^(NSTimer *t) {
            update_clock_main();
        }];
    }

    g_bars_layer.frame = g_frame_layer.bounds;
    g_status_layer.hidden = (sh <= 0);
    g_status_layer.frame = CGRectMake(0, 0, W, sh);
    g_clock_layer.frame = CGRectMake(16, (sh - 15) / 2.0, 56, 16);
    g_battery_layer.frame = CGRectMake(W - 40, (sh - 12) / 2.0, 24, 12);
    g_wifi_layer.frame = CGRectMake(W - 60, (sh - 11) / 2.0, 15, 11);

    g_handle_layer.hidden = (nh <= 0);
    g_handle_layer.frame = CGRectMake((W - 108) / 2.0, H - nh / 2.0 - 2.0, 108, 4);

    NSColor *fg = g_dark_status ? [NSColor colorWithWhite:0.1 alpha:1.0] : [NSColor whiteColor];
    g_clock_layer.foregroundColor = fg.CGColor;
    g_wifi_layer.contents = (__bridge id)sf_symbol_image(@"wifi", fg, 10);
    g_battery_layer.contents = (__bridge id)sf_symbol_image(@"battery.100percent", fg, 11);
    g_handle_layer.backgroundColor = (g_dark_nav ? [NSColor colorWithWhite:0.0 alpha:0.7]
                                                 : [NSColor colorWithWhite:1.0 alpha:0.85]).CGColor;
    [CATransaction commit];
}

static void layout_webviews_main(void);
static void destroy_all_webviews_main(void);
static void composite_webviews_into_bgra(uint8_t *bgra, int32_t dev_w, int32_t dev_h);
static void perform_smart_back_main(void);
static void flush_latest_frame_now_main(void);

static void layout_root_and_sim_view_main(void) {
    if (!g_root_view || !g_sim_view) return;
    NSSize rb = g_root_view.bounds.size;
    CGFloat navH = g_nav_bar ? kBottomNavBarHeight : 0.0;
    CGFloat simW = fmax(1.0, rb.width);
    CGFloat simH = fmax(1.0, rb.height - navH);
    g_sim_view.frame = NSMakeRect(0.0, 0.0, simW, simH);
    if (g_canvas_view) g_canvas_view.frame = g_sim_view.bounds;
    if (g_frame_layer) g_frame_layer.frame = g_sim_view.bounds;
    if (g_nav_bar) {
        g_nav_bar.frame = NSMakeRect(0.0, simH, simW, navH);
        if (g_nav_sep) {
            g_nav_sep.frame = NSMakeRect(0.0, 0.0, simW, 1.0);
        }
        CGFloat btnW = 54.0, btnH = 26.0;
        CGFloat gap = fmin(56.0, fmax(24.0, simW * 0.14));
        CGFloat cy = (navH - btnH) * 0.5;
        CGFloat mid = simW * 0.5;
        if (g_nav_back_btn) {
            g_nav_back_btn.frame = NSMakeRect(round(mid - gap * 0.5 - btnW), round(cy), btnW, btnH);
        }
        if (g_nav_home_btn) {
            g_nav_home_btn.frame = NSMakeRect(round(mid + gap * 0.5), round(cy), btnW, btnH);
        }
    }
    pthread_mutex_lock(&g_fb_lock);
    int32_t dw = g_dev_w;
    pthread_mutex_unlock(&g_fb_lock);
    if (simW > 1.0 && dw > 0) {
        g_scale = (float)((double)dw / (double)simW);
        g_view_w = (float)simW;
        g_view_h = (float)simH;
    }
    layout_system_bars_main();
    layout_webviews_main();
}

static void sync_window_scale_main(int32_t new_w, int32_t new_h, BOOL adapt_aspect) {
    if (!g_window || !g_sim_view || new_w <= 0 || new_h <= 0) return;
    NSSize cur = g_sim_view.bounds.size;
    if (cur.width <= 1.0 || cur.height <= 1.0) return;

    if (adapt_aspect) {
        double old_ratio = cur.width / cur.height;
        double new_ratio = (double)new_w / (double)new_h;
        if (fabs(old_ratio - new_ratio) / fmax(old_ratio, new_ratio) > 0.05) {
            // Aspect changed (e.g. portrait <-> landscape rotation): keep comfortable window area inside screen
            NSRect visible = (g_window.screen ?: NSScreen.mainScreen).visibleFrame;
            CGFloat title_bar = g_window.frame.size.height - [g_window contentRectForFrameRect:g_window.frame].size.height;
            CGFloat navH = g_nav_bar ? kBottomNavBarHeight : 0.0;
            CGFloat target_w = cur.height;  // swap dimensions on rotation
            CGFloat target_h = target_w / (CGFloat)new_ratio;
            if (visible.size.width > 0 && visible.size.height > (title_bar + navH)) {
                CGFloat max_w = visible.size.width * 0.92;
                CGFloat max_h = (visible.size.height - title_bar - navH) * 0.92;
                CGFloat clamp_s = fmin(1.0, fmin(max_w / fmax(1.0, target_w), max_h / fmax(1.0, target_h)));
                target_w *= clamp_s;
                target_h *= clamp_s;
            }
            g_self_resizing = YES;
            [g_window setContentSize:NSMakeSize(target_w, target_h + navH)];
            layout_root_and_sim_view_main();
            g_self_resizing = NO;
            cur = g_sim_view.bounds.size;
        }
    }
    if (cur.width > 1.0) {
        g_scale = (float)((double)new_w / (double)cur.width);
        g_open_scale = g_scale;
        g_view_w = (float)cur.width;
        g_view_h = (float)cur.height;
    }
    layout_system_bars_main();
    layout_webviews_main();
}

static NSPoint map_view_to_device_raw(CGFloat vx, CGFloat vy, CGFloat vw, CGFloat vh, int32_t dw, int32_t dh) {
    if (vw <= 0.5 || vh <= 0.5 || dw <= 0 || dh <= 0) {
        return NSMakePoint(vx * g_scale, vy * g_scale);
    }
    double dx = ((double)vx / (double)vw) * (double)dw;
    double dy = ((double)vy / (double)vh) * (double)dh;
    if (dx < 0.0) dx = 0.0;
    if (dy < 0.0) dy = 0.0;
    if (dx > (double)(dw - 1)) dx = (double)(dw - 1);
    if (dy > (double)(dh - 1)) dy = (double)(dh - 1);
    return NSMakePoint((CGFloat)dx, (CGFloat)dy);
}

static NSPoint view_to_device_point(NSView *view, NSPoint p) {
    NSSize b = view.bounds.size;
    pthread_mutex_lock(&g_fb_lock);
    int32_t dw = g_dev_w;
    int32_t dh = g_dev_h;
    pthread_mutex_unlock(&g_fb_lock);
    return map_view_to_device_raw(p.x, p.y, b.width, b.height, dw, dh);
}

static void apply_zoom_main(int how) {
    NSWindow *win = g_window;
    if (!win || g_dev_w <= 0 || g_dev_h <= 0) return;
    float s = g_scale;
    NSRect visible = (win.screen ?: NSScreen.mainScreen).visibleFrame;
    CGFloat title_bar = win.frame.size.height - [win contentRectForFrameRect:win.frame].size.height;
    CGFloat navH = g_nav_bar ? kBottomNavBarHeight : 0.0;
    switch (how) {
        case 0: s = g_open_scale; break;
        case 1:
            if (visible.size.height > (title_bar + navH) && visible.size.width > 0) {
                s = fmaxf((float)g_dev_h / (float)(visible.size.height - title_bar - navH),
                          (float)g_dev_w / (float)visible.size.width);
            }
            break;
        case 2: s = g_scale / 1.25f; break;
        case 3: s = g_scale * 1.25f; break;
    }
    if (s < g_open_scale / 2.5f) s = g_open_scale / 2.5f;
    if (s > g_open_scale * 4.0f) s = g_open_scale * 4.0f;
    g_scale = s;
    g_self_resizing = YES;
    [win setContentSize:NSMakeSize(g_dev_w / g_scale, g_dev_h / g_scale + navH)];
    layout_root_and_sim_view_main();
    g_self_resizing = NO;
}

// ---------------------------------------------------------------- HapsimMenuTarget & HapsimView

@interface HapsimMenuTarget : NSObject <NSApplicationDelegate>
@end

@implementation HapsimMenuTarget
- (void)fireCommand:(NSMenuItem *)item {
    int tag = (int)item.tag;
    if (tag == HAPSIM_CMD_HOME) {
        hapsim_win_post_event(HAPSIM_EV_HOME, 0, 0, 0);
    } else if (tag == HAPSIM_CMD_BACK) {
        perform_smart_back_main();
    } else {
        hapsim_win_post_event(HAPSIM_EV_COMMAND, (float)tag, 0, 0);
    }
}
- (void)navBackClicked:(id)sender {
    (void)sender;
    perform_smart_back_main();
}
- (void)navHomeClicked:(id)sender {
    (void)sender;
    hapsim_win_post_event(HAPSIM_EV_HOME, 0, 0, 0);
}
- (void)fireZoom:(NSMenuItem *)item {
    apply_zoom_main((int)item.tag);
}
- (void)toggleFloat:(NSMenuItem *)item {
    g_float_on_top = !g_float_on_top;
    apply_float_main();
}
- (void)quitApp:(id)sender {
    hapsim_win_post_event(HAPSIM_EV_CLOSE, 0, 0, 0);
    [NSApp stop:nil];
    NSEvent *dummy = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                        location:NSZeroPoint
                                   modifierFlags:0
                                       timestamp:0
                                    windowNumber:0
                                         context:nil
                                         subtype:0
                                           data1:0
                                           data2:0];
    [NSApp postEvent:dummy atStart:YES];
}
- (void)applicationDidFinishLaunching:(NSNotification *)n {
    if (g_launch_mode != HAPSIM_WIN_FRONT) {
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    }
    apply_window_mode_main(g_launch_mode);
    if (g_launch_mode != HAPSIM_WIN_FRONT && NSApp.active && g_launched_over && !g_launched_over.terminated) {
        if (@available(macOS 14.0, *)) {
            [NSApp yieldActivationToApplication:g_launched_over];
        }
    }
}
- (BOOL)applicationShouldHandleReopen:(NSApplication *)app hasVisibleWindows:(BOOL)visible {
    if (g_window && (!g_window.visible || g_window.miniaturized)) {
        apply_window_mode_main(HAPSIM_WIN_FRONT);
    }
    return NO;
}
@end

static HapsimMenuTarget *g_menu_target = nil;

// Container view holding g_sim_view (exact device aspect ratio) above g_nav_bar (34pt).
@interface HapsimRootView : NSView
@end

@implementation HapsimRootView
- (BOOL)isFlipped { return YES; }
@end

// Dedicated layer-hosting canvas subview placed strictly underneath WKWebView overlays.
// Returns nil from hitTest: so all mouse events fall through to parent HapsimView.
@interface HapsimCanvasView : NSView
@end

@implementation HapsimCanvasView
- (BOOL)isFlipped { return YES; }
- (NSView *)hitTest:(NSPoint)point { return nil; }
@end

@interface HapsimView : NSView <NSWindowDelegate>
@end

@implementation HapsimView {
    BOOL _twoFingers;
    NSPoint _fingerCenter;
    BOOL _gestureActive;
    CGFloat _gestureDist;
    CGFloat _gestureAngle;
    BOOL _wheelDragActive;
    CGFloat _wheelCurX;
    CGFloat _wheelCurY;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)event { return YES; }

- (void)onVsync:(CADisplayLink *)link API_AVAILABLE(macos(14.0)) {
    g_vsync_count++;
}

- (NSPoint)devicePoint:(NSEvent *)e {
    NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    return view_to_device_point(self, p);
}

- (void)mouseDown:(NSEvent *)e {
    atomic_store(&g_win_active, 1);
    atomic_store(&g_win_occluded, 0);
    atomic_store(&g_last_bg_present_ns, 0);
    [self.window makeFirstResponder:self];
    NSPoint p = [self devicePoint:e];
    if (e.modifierFlags & NSEventModifierFlagOption) {
        _twoFingers = YES;
        _fingerCenter = NSMakePoint(g_dev_w / 2.0, g_dev_h / 2.0);
        hapsim_win_post_event(HAPSIM_EV_TOUCH2_DOWN, (float)p.x, (float)p.y, 1.0f);
        return;
    }
    hapsim_win_post_event(HAPSIM_EV_TOUCH_DOWN, (float)p.x, (float)p.y, 0.0f);
}

- (void)mouseDragged:(NSEvent *)e {
    NSPoint p = [self devicePoint:e];
    if (_twoFingers) {
        hapsim_win_post_event(HAPSIM_EV_TOUCH2_MOVE, (float)p.x, (float)p.y, 1.0f);
        return;
    }
    hapsim_win_post_event(HAPSIM_EV_TOUCH_MOVE, (float)p.x, (float)p.y, 0.0f);
}

- (void)mouseUp:(NSEvent *)e {
    NSPoint p = [self devicePoint:e];
    if (_twoFingers) {
        _twoFingers = NO;
        hapsim_win_post_event(HAPSIM_EV_TOUCH2_UP, (float)p.x, (float)p.y, 1.0f);
        return;
    }
    hapsim_win_post_event(HAPSIM_EV_TOUCH_UP, (float)p.x, (float)p.y, 0.0f);
}

- (void)rightMouseUp:(NSEvent *)e {
    // Right-click triggers Back (WKWebView goBack first, else HarmonyOS Back).
    perform_smart_back_main();
}

- (void)scrollWheel:(NSEvent *)e {
    NSPoint p = [self devicePoint:e];
    // Trackpad two-finger scroll (precise deltas with NSEventPhase): translate directly into a
    // single continuous touch drag (DOWN -> MOVE* -> UP) so ArkUI Swiper / List (e.g. Douyin /
    // Kuaishou vertical video feeds) tracks fingers 1:1 and snaps cleanly to the next video.
    if (e.hasPreciseScrollingDeltas &&
        (e.phase != NSEventPhaseNone || e.momentumPhase != NSEventPhaseNone)) {
        // Ignore macOS momentum coasting so we never interrupt ArkUI Swiper's own snap animation.
        if (e.momentumPhase != NSEventPhaseNone) {
            if (_wheelDragActive) {
                hapsim_win_post_event(HAPSIM_EV_TOUCH_UP, (float)_wheelCurX, (float)_wheelCurY, 0.0f);
                _wheelDragActive = NO;
            }
            return;
        }
        NSSize b = self.bounds.size;
        pthread_mutex_lock(&g_fb_lock);
        int32_t dw = g_dev_w;
        int32_t dh = g_dev_h;
        pthread_mutex_unlock(&g_fb_lock);
        double sx = (b.width > 1.0 && dw > 0) ? ((double)dw / (double)b.width) : (double)g_scale;
        double sy = (b.height > 1.0 && dh > 0) ? ((double)dh / (double)b.height) : (double)g_scale;
        double dx_dev = (double)e.scrollingDeltaX * sx * 1.35;
        double dy_dev = (double)e.scrollingDeltaY * sy * 1.35;

        if (e.phase == NSEventPhaseBegan || (e.phase == NSEventPhaseChanged && !_wheelDragActive)) {
            _wheelDragActive = YES;
            _wheelCurX = p.x;
            _wheelCurY = p.y;
            hapsim_win_post_event(HAPSIM_EV_TOUCH_DOWN, (float)_wheelCurX, (float)_wheelCurY, 0.0f);
        }
        if (_wheelDragActive && (dx_dev != 0.0 || dy_dev != 0.0)) {
            _wheelCurX = fmin((double)(dw > 2 ? dw - 2 : 1), fmax(1.0, _wheelCurX + dx_dev));
            _wheelCurY = fmin((double)(dh > 2 ? dh - 2 : 1), fmax(1.0, _wheelCurY + dy_dev));
            hapsim_win_post_event(HAPSIM_EV_TOUCH_MOVE, (float)_wheelCurX, (float)_wheelCurY, 0.0f);
        }
        if (e.phase == NSEventPhaseEnded || e.phase == NSEventPhaseCancelled) {
            if (_wheelDragActive) {
                hapsim_win_post_event(HAPSIM_EV_TOUCH_UP, (float)_wheelCurX, (float)_wheelCurY, 0.0f);
                _wheelDragActive = NO;
            }
        }
        return;
    }

    // Discrete mouse wheel notches: forward EV_WHEEL for timed smooth swipe emulation.
    float dy = e.hasPreciseScrollingDeltas ? (float)(e.scrollingDeltaY / 24.0) : (float)e.scrollingDeltaY;
    if (dy != 0.0f) {
        hapsim_win_post_event(HAPSIM_EV_WHEEL, (float)p.x, (float)p.y, dy);
    }
}

- (void)trackpadGesture:(NSEvent *)e magnify:(CGFloat)m rotate:(CGFloat)deg {
    NSPoint c = _gestureActive ? _fingerCenter : [self convertPoint:e.locationInWindow fromView:nil];
    if (e.phase == NSEventPhaseBegan || !_gestureActive) {
        _gestureActive = YES;
        _fingerCenter = c;
        _gestureDist = 160.0;
        _gestureAngle = 0.0;
        NSPoint dp0 = view_to_device_point(self, NSMakePoint(c.x - _gestureDist / 2.0, c.y));
        hapsim_win_post_event(HAPSIM_EV_TOUCH2_DOWN, (float)dp0.x, (float)dp0.y, 1.0f);
    }
    _gestureDist = fmax(20.0, _gestureDist * (1.0 + m));
    _gestureAngle -= deg * M_PI / 180.0;
    NSPoint dp = view_to_device_point(
        self, NSMakePoint(c.x - cos(_gestureAngle) * _gestureDist / 2.0,
                          c.y - sin(_gestureAngle) * _gestureDist / 2.0));
    BOOL ended = (e.phase == NSEventPhaseEnded || e.phase == NSEventPhaseCancelled);
    hapsim_win_post_event(ended ? HAPSIM_EV_TOUCH2_UP : HAPSIM_EV_TOUCH2_MOVE, (float)dp.x, (float)dp.y, 1.0f);
    if (ended) _gestureActive = NO;
}

- (void)magnifyWithEvent:(NSEvent *)e { [self trackpadGesture:e magnify:e.magnification rotate:0]; }
- (void)rotateWithEvent:(NSEvent *)e { [self trackpadGesture:e magnify:0 rotate:e.rotation]; }

- (BOOL)performKeyEquivalent:(NSEvent *)e {
    NSEventModifierFlags flags = e.modifierFlags;
    if (!(flags & NSEventModifierFlagCommand)) return [super performKeyEquivalent:e];
    if (flags & (NSEventModifierFlagControl | NSEventModifierFlagOption)) {
        return [super performKeyEquivalent:e];
    }
    BOOL shift = (flags & NSEventModifierFlagShift) != 0;
    NSString *key = e.charactersIgnoringModifiers.lowercaseString;
    if (!shift) {
        if ([key isEqualToString:@"v"]) {
            // Forward Cmd+V as OHOS Meta+V (2076 + 2038) -> triggers ArkUI native HandleOnPaste()
            // backed by macOS NSPasteboard (supports digits, ASCII, CJK, and full Unicode).
            hapsim_win_post_event(HAPSIM_EV_KEY, (float)HAPSIM_MOD_META, 0.0f, 2038.0f);
            return YES;
        }
        if ([key isEqualToString:@"a"]) {
            // Note: Cmd+Shift+A is preserved for menu "Toggle Dark Appearance".
            hapsim_win_post_event(HAPSIM_EV_KEY, (float)HAPSIM_MOD_META, 0.0f, 2017.0f);
            return YES;
        }
        if ([key isEqualToString:@"c"]) {
            hapsim_win_post_event(HAPSIM_EV_KEY, (float)HAPSIM_MOD_META, 0.0f, 2019.0f);
            return YES;
        }
        if ([key isEqualToString:@"x"]) {
            hapsim_win_post_event(HAPSIM_EV_KEY, (float)HAPSIM_MOD_META, 0.0f, 2040.0f);
            return YES;
        }
    }
    if ([key isEqualToString:@"z"]) {
        int32_t mods = HAPSIM_MOD_META | (shift ? HAPSIM_MOD_SHIFT : 0);
        hapsim_win_post_event(HAPSIM_EV_KEY, (float)mods, 0.0f, 2042.0f);
        return YES;
    }
    return [super performKeyEquivalent:e];
}

static int32_t translate_mods(NSEventModifierFlags f) {
    int32_t m = 0;
    if (f & NSEventModifierFlagShift)   m |= HAPSIM_MOD_SHIFT;
    if (f & NSEventModifierFlagOption)  m |= HAPSIM_MOD_ALT;
    if (f & NSEventModifierFlagControl) m |= HAPSIM_MOD_CTRL;
    if (f & NSEventModifierFlagCommand) m |= HAPSIM_MOD_META;
    return m;
}

- (void)keyDown:(NSEvent *)e {
    if (e.modifierFlags & NSEventModifierFlagCommand) return;
    int32_t mods = translate_mods(e.modifierFlags);
    // OHOS MultimodalInput / ArkUI Previewer KeyCode constants (verified on ArkUI TextInput)
    int32_t code = 0;
    switch (e.keyCode) {
        case 53: perform_smart_back_main(); return; // Esc -> Smart Back (WKWebView goBack or OHOS Back)
        case 51: code = 2071; break; // Mac Delete (Backspace, delete left) -> ArkUI 2071
        case 117: code = 2055; break; // Mac Fn+Delete (Forward delete, delete right) -> ArkUI 2055
        case 36: case 76: code = 2054; break; // Return / Numpad Enter -> KEYCODE_ENTER
        case 48: code = 2049; break; // Tab -> KEYCODE_TAB
        case 115: code = 2081; break; // Home -> KEYCODE_MOVE_HOME
        case 119: code = 2082; break; // End -> KEYCODE_MOVE_END
        case 116: code = 2068; break; // Page Up
        case 121: code = 2069; break; // Page Down
        case 126: code = 2012; break; // DPAD_UP
        case 125: code = 2013; break; // DPAD_DOWN
        case 123: code = 2014; break; // DPAD_LEFT
        case 124: code = 2015; break; // DPAD_RIGHT
    }
    if (code) {
        hapsim_win_post_event(HAPSIM_EV_KEY, (float)mods, 0.0f, (float)code);
        return;
    }
    // Map Ctrl+A/C/X/V/Z to Meta+... shortcuts so both Cmd and Ctrl muscle memory work in ArkUI TextInput
    if (mods & HAPSIM_MOD_CTRL) {
        NSString *ign = e.charactersIgnoringModifiers.lowercaseString;
        if (ign.length == 1) {
            unichar c = [ign characterAtIndex:0];
            if (c == 'a' || c == 'c' || c == 'v' || c == 'x' || c == 'z') {
                int32_t kc = 2017 + (int32_t)(c - 'a');
                int32_t out_mods = HAPSIM_MOD_META | (mods & HAPSIM_MOD_SHIFT);
                hapsim_win_post_event(HAPSIM_EV_KEY, (float)out_mods, 0.0f, (float)kc);
                return;
            }
        }
        return;
    }
    NSString *s = e.characters;
    for (NSUInteger i = 0; i < s.length; i++) {
        unichar u = [s characterAtIndex:i];
        uint32_t cp = (uint32_t)u;
        if (u >= 0xD800 && u <= 0xDBFF && (i + 1) < s.length) {
            unichar u2 = [s characterAtIndex:i + 1];
            if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                cp = 0x10000u + (((uint32_t)(u - 0xD800) << 10) | (uint32_t)(u2 - 0xDC00));
                i++;
            }
        }
        if (cp < 0x20u || cp == 0x7Fu || (cp >= 0xF700u && cp <= 0xF8FFu)) {
            continue;
        }
        hapsim_win_post_event(HAPSIM_EV_CHAR, 0.0f, 0.0f, (float)cp);
    }
}

- (void)windowWillStartLiveResize:(NSNotification *)n {
    g_pinned_for_resize = YES;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    g_frame_layer.contentsGravity = kCAGravityResize;
    [CATransaction commit];
}

- (NSSize)windowWillResize:(NSWindow *)sender toSize:(NSSize)frameSize {
    if (g_self_resizing) return frameSize;
    pthread_mutex_lock(&g_fb_lock);
    int32_t dw = g_dev_w, dh = g_dev_h;
    pthread_mutex_unlock(&g_fb_lock);
    if (dw <= 0 || dh <= 0) return frameSize;
    CGFloat navH = g_nav_bar ? kBottomNavBarHeight : 0.0;
    NSRect curContent = [sender contentRectForFrameRect:sender.frame];
    CGFloat chromeW = sender.frame.size.width - curContent.size.width;
    CGFloat chromeH = sender.frame.size.height - curContent.size.height;
    CGFloat reqCW = fmax(180.0, frameSize.width - chromeW);
    CGFloat reqCH = fmax(180.0 + navH, frameSize.height - chromeH);
    CGFloat simH = fmax(160.0, reqCH - navH);
    double ratio = (double)dw / (double)dh;
    CGFloat curSimW = curContent.size.width;
    CGFloat curSimH = fmax(1.0, curContent.size.height - navH);
    CGFloat finalW, finalH;
    if (fabs(reqCW - curSimW) >= fabs(simH - curSimH)) {
        finalW = reqCW;
        finalH = fmax(160.0, finalW / (CGFloat)ratio);
    } else {
        finalH = simH;
        finalW = fmax(180.0, finalH * (CGFloat)ratio);
    }
    return NSMakeSize(round(finalW + chromeW), round(finalH + navH + chromeH));
}

- (void)windowDidResize:(NSNotification *)n {
    if (g_root_view && g_sim_view) {
        layout_root_and_sim_view_main();
    }
}

- (void)windowDidEndLiveResize:(NSNotification *)n {
    g_pinned_for_resize = NO;
    [self windowDidResize:n];
}

- (void)windowDidExitFullScreen:(NSNotification *)n {
    apply_float_main();
}

- (void)windowDidBecomeKey:(NSNotification *)n {
    atomic_store(&g_win_active, 1);
    atomic_store(&g_win_occluded, 0);
    atomic_store(&g_last_bg_present_ns, 0);
    flush_latest_frame_now_main();
}

- (void)windowDidResignKey:(NSNotification *)n {
    atomic_store(&g_win_active, 0);
}

- (void)windowDidMiniaturize:(NSNotification *)n {
    atomic_store(&g_win_active, 0);
    atomic_store(&g_win_occluded, 1);
}

- (void)windowDidDeminiaturize:(NSNotification *)n {
    atomic_store(&g_win_occluded, 0);
    atomic_store(&g_last_bg_present_ns, 0);
    flush_latest_frame_now_main();
}

- (void)windowDidChangeOcclusionState:(NSNotification *)n {
    if (!g_window) return;
    BOOL vis = (g_window.occlusionState & NSWindowOcclusionStateVisible) != 0;
    int prev = atomic_exchange(&g_win_occluded, vis ? 0 : 1);
    if (vis && prev == 1) {
        atomic_store(&g_last_bg_present_ns, 0);
        flush_latest_frame_now_main();
    }
}

- (void)windowWillClose:(NSNotification *)n {
    hapsim_win_post_event(HAPSIM_EV_CLOSE, 0, 0, 0);
    [NSApp stop:nil];
}
@end

static NSMenu *add_submenu(NSMenu *bar, NSString *title) {
    NSMenuItem *top = [[NSMenuItem alloc] init];
    NSMenu *m = [[NSMenu alloc] initWithTitle:title];
    top.submenu = m;
    [bar addItem:top];
    return m;
}

static NSMenuItem *add_cmd_item(NSMenu *m, NSString *title, int tag, NSString *key, NSEventModifierFlags mods) {
    NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:title
                                                action:@selector(fireCommand:)
                                         keyEquivalent:(key ?: @"")];
    it.keyEquivalentModifierMask = mods;
    it.target = g_menu_target;
    it.tag = tag;
    [m addItem:it];
    return it;
}

static void build_menus_main(NSMenu *bar) {
    NSMenu *fileM = add_submenu(bar, @"File");
    add_cmd_item(fileM, @"Save Screen", HAPSIM_CMD_SCREENSHOT, @"s", NSEventModifierFlagCommand);
    add_cmd_item(fileM, @"Record Screen", HAPSIM_CMD_RECORD_TOGGLE, @"r", NSEventModifierFlagCommand);

    NSMenu *devM = add_submenu(bar, @"Device");
    add_cmd_item(devM, @"Phone", HAPSIM_CMD_DEVICE_PHONE, @"1", NSEventModifierFlagCommand | NSEventModifierFlagShift);
    add_cmd_item(devM, @"Foldable", HAPSIM_CMD_DEVICE_FOLDABLE, @"2", NSEventModifierFlagCommand | NSEventModifierFlagShift);
    add_cmd_item(devM, @"Tablet", HAPSIM_CMD_DEVICE_TABLET, @"3", NSEventModifierFlagCommand | NSEventModifierFlagShift);
    [devM addItem:[NSMenuItem separatorItem]];
    add_cmd_item(devM, @"Back", HAPSIM_CMD_BACK, @"b", NSEventModifierFlagCommand | NSEventModifierFlagShift);
    add_cmd_item(devM, @"Home", HAPSIM_CMD_HOME, @"h", NSEventModifierFlagCommand | NSEventModifierFlagShift);
    [devM addItem:[NSMenuItem separatorItem]];
    add_cmd_item(devM, @"Rotate Left", HAPSIM_CMD_ROTATE_LEFT, [NSString stringWithFormat:@"%C", (unichar)NSLeftArrowFunctionKey], NSEventModifierFlagCommand);
    add_cmd_item(devM, @"Rotate Right", HAPSIM_CMD_ROTATE_RIGHT, [NSString stringWithFormat:@"%C", (unichar)NSRightArrowFunctionKey], NSEventModifierFlagCommand);

    NSMenu *featM = add_submenu(bar, @"Features");
    add_cmd_item(featM, @"Toggle Dark Appearance", HAPSIM_CMD_APPEARANCE, @"a", NSEventModifierFlagCommand | NSEventModifierFlagShift);

    NSMenu *winM = add_submenu(bar, @"Window");
    NSMenuItem *zActual = [[NSMenuItem alloc] initWithTitle:@"Actual Size" action:@selector(fireZoom:) keyEquivalent:@"1"];
    zActual.tag = 0; zActual.target = g_menu_target; [winM addItem:zActual];
    NSMenuItem *zFit = [[NSMenuItem alloc] initWithTitle:@"Fit Screen" action:@selector(fireZoom:) keyEquivalent:@"3"];
    zFit.tag = 1; zFit.target = g_menu_target; [winM addItem:zFit];
    NSMenuItem *zIn = [[NSMenuItem alloc] initWithTitle:@"Zoom In" action:@selector(fireZoom:) keyEquivalent:@"="];
    zIn.tag = 2; zIn.target = g_menu_target; [winM addItem:zIn];
    NSMenuItem *zOut = [[NSMenuItem alloc] initWithTitle:@"Zoom Out" action:@selector(fireZoom:) keyEquivalent:@"-"];
    zOut.tag = 3; zOut.target = g_menu_target; [winM addItem:zOut];
    [winM addItem:[NSMenuItem separatorItem]];
    g_float_item = [[NSMenuItem alloc] initWithTitle:@"Float on Top" action:@selector(toggleFloat:) keyEquivalent:@"t"];
    g_float_item.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagOption;
    g_float_item.target = g_menu_target;
    [winM addItem:g_float_item];
}

static void open_window_main(int32_t w, int32_t h, float scale, NSString *title, NSString *subtitle, int32_t mode) {
    [NSApplication sharedApplication];
    g_launch_mode = mode;
    g_launched_over = NSWorkspace.sharedWorkspace.frontmostApplication;
    [NSApp setActivationPolicy:(mode == HAPSIM_WIN_FRONT ? NSApplicationActivationPolicyRegular
                                                         : NSApplicationActivationPolicyAccessory)];

    g_activity_token = [NSProcessInfo.processInfo
        beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                          reason:@"HarmonyOS app running in hapsim"];

    g_menu_target = [[HapsimMenuTarget alloc] init];
    NSMenu *bar = [[NSMenu alloc] init];
    NSMenuItem *appItem = [[NSMenuItem alloc] init];
    [bar addItem:appItem];
    NSMenu *appMenu = [[NSMenu alloc] init];
    [appMenu addItemWithTitle:@"Hide hapsim" action:@selector(hide:) keyEquivalent:@"h"];
    [appMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *quit = [appMenu addItemWithTitle:@"Quit hapsim" action:@selector(quitApp:) keyEquivalent:@"q"];
    quit.target = g_menu_target;
    appItem.submenu = appMenu;
    build_menus_main(bar);
    NSApp.mainMenu = bar;
    NSApp.delegate = g_menu_target;

    CGFloat navH = kBottomNavBarHeight;
    CGFloat cw = w / scale;
    CGFloat ch = h / scale;
    NSRect frame = NSMakeRect(100, 100, cw, ch + navH);
    NSWindow *win = [[NSWindow alloc]
        initWithContentRect:frame
                  styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                             NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
                    backing:NSBackingStoreBuffered
                      defer:NO];
    win.title = title ?: @"hapsim";
    if (subtitle.length > 0) win.subtitle = subtitle;
    win.releasedWhenClosed = NO;
    win.contentMinSize = NSMakeSize(180, 180 + navH);

    // Zoom out to fit if the device framebuffer + bottom nav bar exceeds the Mac's visible screen.
    NSRect visible = (win.screen ?: NSScreen.mainScreen).visibleFrame;
    CGFloat title_bar = win.frame.size.height - frame.size.height;
    if (visible.size.width > 0 && visible.size.height > (title_bar + navH)) {
        float fit = fmaxf((float)h / (float)(visible.size.height - title_bar - navH),
                          (float)w / (float)visible.size.width);
        if (fit > scale) {
            g_scale = scale = fit;
            g_self_resizing = YES;
            [win setContentSize:NSMakeSize(w / scale, h / scale + navH)];
            g_self_resizing = NO;
        }
    }

    CGFloat simW = w / scale;
    CGFloat simH = h / scale;
    HapsimRootView *root = [[HapsimRootView alloc] initWithFrame:NSMakeRect(0, 0, simW, simH + navH)];
    root.wantsLayer = YES;

    HapsimView *view = [[HapsimView alloc] initWithFrame:NSMakeRect(0, 0, simW, simH)];
    view.wantsLayer = YES;

    HapsimCanvasView *canvas = [[HapsimCanvasView alloc] initWithFrame:view.bounds];
    canvas.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    canvas.wantsLayer = YES;
    g_frame_layer = [CALayer layer];
    g_frame_layer.frame = canvas.bounds;
    g_frame_layer.contentsGravity = kCAGravityResize;
    g_frame_layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    g_frame_layer.opaque = YES;
    g_frame_layer.geometryFlipped = NO;
    canvas.layer = g_frame_layer;
    [view addSubview:canvas];
    [root addSubview:view];

    // Minimalist native macOS bottom navigation bar (Back / Home) placed strictly below g_sim_view
    // so screen coordinates and WKWebView overlays stay 100% pixel-accurate with zero offset.
    NSVisualEffectView *navBar = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, simH, simW, navH)];
    navBar.material = NSVisualEffectMaterialHeaderView;
    navBar.blendingMode = NSVisualEffectBlendingModeWithinWindow;
    navBar.state = NSVisualEffectStateFollowsWindowActiveState;
    navBar.wantsLayer = YES;

    NSView *sep = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, simW, 1.0)];
    sep.wantsLayer = YES;
    sep.layer.backgroundColor = [NSColor separatorColor].CGColor;
    [navBar addSubview:sep];

    NSButton *backBtn = [NSButton buttonWithTitle:@"" target:g_menu_target action:@selector(navBackClicked:)];
    backBtn.bordered = NO;
    backBtn.bezelStyle = NSBezelStyleTexturedRounded;
    backBtn.toolTip = @"返回 (Esc)";
    NSImage *backImg = [NSImage imageWithSystemSymbolName:@"chevron.backward" accessibilityDescription:@"Back"];
    if (backImg) {
        NSImageSymbolConfiguration *sc = [NSImageSymbolConfiguration configurationWithPointSize:14 weight:NSFontWeightMedium];
        backBtn.image = [backImg imageWithSymbolConfiguration:sc];
        backBtn.imagePosition = NSImageOnly;
    } else {
        backBtn.title = @"◀";
    }
    backBtn.contentTintColor = [NSColor labelColor];
    [navBar addSubview:backBtn];

    NSButton *homeBtn = [NSButton buttonWithTitle:@"" target:g_menu_target action:@selector(navHomeClicked:)];
    homeBtn.bordered = NO;
    homeBtn.bezelStyle = NSBezelStyleTexturedRounded;
    homeBtn.toolTip = @"主页 (⌘⇧H)";
    NSImage *homeImg = [NSImage imageWithSystemSymbolName:@"circle" accessibilityDescription:@"Home"];
    if (homeImg) {
        NSImageSymbolConfiguration *sc = [NSImageSymbolConfiguration configurationWithPointSize:13 weight:NSFontWeightMedium];
        homeBtn.image = [homeImg imageWithSymbolConfiguration:sc];
        homeBtn.imagePosition = NSImageOnly;
    } else {
        homeBtn.title = @"●";
    }
    homeBtn.contentTintColor = [NSColor labelColor];
    [navBar addSubview:homeBtn];

    [root addSubview:navBar];

    win.contentView = root;
    win.delegate = view;
    [win makeFirstResponder:view];
    g_root_view = root;
    g_sim_view = view;
    g_canvas_view = canvas;
    g_nav_bar = navBar;
    g_nav_sep = sep;
    g_nav_back_btn = backBtn;
    g_nav_home_btn = homeBtn;
    g_window = win;

    // Global Esc key monitor so pressing Esc triggers Smart Back even when a WKWebView has focus.
    if (g_key_monitor) {
        [NSEvent removeMonitor:g_key_monitor];
        g_key_monitor = nil;
    }
    g_key_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown
                                                          handler:^NSEvent * _Nullable(NSEvent *ev) {
        if (ev.window == g_window && ev.keyCode == 53) {
            NSEventModifierFlags mods = ev.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl | NSEventModifierFlagOption);
            if (mods == 0) {
                perform_smart_back_main();
                return nil;
            }
        }
        return ev;
    }];

    layout_root_and_sim_view_main();
    g_open_scale = g_scale;
    atomic_store(&g_win_open_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    atomic_store(&g_win_active, (mode == HAPSIM_WIN_FRONT) ? 1 : 0);
    atomic_store(&g_win_occluded, (mode == HAPSIM_WIN_MINIMIZED || mode == HAPSIM_WIN_HIDDEN) ? 1 : 0);
    atomic_store(&g_last_bg_present_ns, 0);
    atomic_store(&g_throttled_frames, 0);

    if (@available(macOS 14.0, *)) {
        g_display_link = [view displayLinkWithTarget:view selector:@selector(onVsync:)];
        [g_display_link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
    }

    layout_system_bars_main();
    apply_float_main();
    if (mode == HAPSIM_WIN_FRONT) {
        apply_window_mode_main(mode);
    }
}

// ---------------------------------------------------------------- public C ABI

int hapsim_win_abi_version(void) {
    return HAPSIM_WINDOW_ABI_VERSION;
}

int hapsim_win_create(const HapsimWindowConfig *cfg) {
    if (!cfg || cfg->width <= 0 || cfg->height <= 0) return -1;

    pthread_mutex_lock(&g_fb_lock);
    if (g_created) {
        pthread_mutex_unlock(&g_fb_lock);
        return -2;
    }
    g_headless = cfg->headless ? 1 : 0;
    g_scale = cfg->scale > 0.1f ? cfg->scale : 2.0f;
    g_open_scale = g_scale;
    g_view_w = (float)cfg->width / g_scale;
    g_view_h = (float)cfg->height / g_scale;
    g_status_px = cfg->status_bar_px;
    g_nav_px = cfg->nav_bar_px;
    g_float_on_top = cfg->float_on_top ? YES : NO;
    g_frames_presented = 0;
    g_vsync_count = 0;

    if (alloc_surfaces_locked(cfg->width, cfg->height) != 0) {
        pthread_mutex_unlock(&g_fb_lock);
        return -3;
    }
    g_created = 1;
    pthread_mutex_unlock(&g_fb_lock);

    // Reset event queue
    pthread_mutex_lock(&g_q_lock);
    g_q_head = g_q_tail = 0;
    g_q_dropped = 0;
    pthread_mutex_unlock(&g_q_lock);

    if (!g_headless) {
        NSString *title = cfg->title ? [NSString stringWithUTF8String:cfg->title] : @"hapsim";
        NSString *sub = cfg->subtitle ? [NSString stringWithUTF8String:cfg->subtitle] : nil;
        int32_t mode = cfg->window_mode;
        int32_t w = cfg->width, h = cfg->height;
        float sc = g_scale;
        if ([NSThread isMainThread]) {
            open_window_main(w, h, sc, title, sub, mode);
        } else {
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            on_main(^{
                open_window_main(w, h, sc, title, sub, mode);
                dispatch_semaphore_signal(sem);
            });
            dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
        }
    }
    return 0;
}

void hapsim_win_destroy(void) {
    if (g_rec_writer) {
        hapsim_win_record_stop();
    }
    hapsim_win_detach_shm();

    if (!g_headless) {
        on_main(^{
            if (g_key_monitor) {
                [NSEvent removeMonitor:g_key_monitor];
                g_key_monitor = nil;
            }
            destroy_all_webviews_main();
            if (@available(macOS 14.0, *)) {
                [g_display_link invalidate];
                g_display_link = nil;
            }
            [g_clock_timer invalidate];
            g_clock_timer = nil;
            [g_window close];
            g_window = nil;
            g_root_view = nil;
            g_sim_view = nil;
            g_canvas_view = nil;
            g_nav_bar = nil;
            g_nav_sep = nil;
            g_nav_back_btn = nil;
            g_nav_home_btn = nil;
            g_frame_layer = nil;
            g_bars_layer = nil;
            g_status_layer = nil;
            g_clock_layer = nil;
            g_wifi_layer = nil;
            g_battery_layer = nil;
            g_handle_layer = nil;
            g_cursor_layer = nil;
            if (g_activity_token) {
                [NSProcessInfo.processInfo endActivity:g_activity_token];
                g_activity_token = nil;
            }
        });
    }

    pthread_mutex_lock(&g_fb_lock);
    if (g_pending_surf) {
        CFRelease(g_pending_surf);
        g_pending_surf = NULL;
    }
    atomic_store(&g_present_scheduled, 0);
    free_surfaces_locked();
    free(g_latest_bgra);
    g_latest_bgra = NULL;
    g_latest_cap = 0;
    g_dev_w = g_dev_h = 0;
    g_shm_out_path[0] = '\0';
    g_created = 0;
    pthread_mutex_unlock(&g_fb_lock);

    pthread_mutex_lock(&g_jpeg_lock);
    free(g_jpeg_decode_buf);
    g_jpeg_decode_buf = NULL;
    g_jpeg_decode_cap = 0;
    pthread_mutex_unlock(&g_jpeg_lock);
}

void hapsim_win_run_loop(void) {
    if (g_headless) return;
    @autoreleasepool {
        [NSApp finishLaunching];
        [NSApp run];
    }
}

void hapsim_win_pump_events(int32_t timeout_ms) {
    if (g_headless) {
        @autoreleasepool {
            NSDate *until = timeout_ms > 0
                                ? [NSDate dateWithTimeIntervalSinceNow:(double)timeout_ms / 1000.0]
                                : [NSDate distantPast];
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode beforeDate:until];
        }
        return;
    }
    @autoreleasepool {
        static BOOL finished_launch = NO;
        if (!finished_launch) {
            [NSApp finishLaunching];
            finished_launch = YES;
        }
        NSDate *until = timeout_ms > 0
                            ? [NSDate dateWithTimeIntervalSinceNow:(double)timeout_ms / 1000.0]
                            : [NSDate distantPast];
        NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                         untilDate:until
                                            inMode:NSDefaultRunLoopMode
                                           dequeue:YES];
        while (ev) {
            [NSApp sendEvent:ev];
            ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                    untilDate:[NSDate distantPast]
                                       inMode:NSDefaultRunLoopMode
                                      dequeue:YES];
        }
        [NSApp updateWindows];
    }
}

void hapsim_win_stop(void) {
    if (g_headless) return;
    on_main(^{
        [NSApp stop:nil];
        NSEvent *dummy = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                            location:NSZeroPoint
                                       modifierFlags:0
                                           timestamp:0
                                        windowNumber:0
                                             context:nil
                                             subtype:0
                                               data1:0
                                               data2:0];
        [NSApp postEvent:dummy atStart:YES];
    });
}

// Coalesce high-rate frame presentations onto the main thread: always present only the
// latest IOSurface and drop superseded intermediate frames without blocking WindowServer.
static void schedule_present_surface_locked(IOSurfaceRef surf, int32_t pw, int32_t ph, BOOL size_changed) {
    if (g_headless || !surf) return;
    CFRetain(surf);
    if (g_pending_surf) {
        CFRelease(g_pending_surf);
    }
    g_pending_surf = surf;
    g_pending_pw = pw;
    g_pending_ph = ph;
    if (size_changed) g_pending_size_changed = YES;

    int expected = 0;
    if (atomic_compare_exchange_strong(&g_present_scheduled, &expected, 1)) {
        on_main(^{
            atomic_store(&g_present_scheduled, 0);
            pthread_mutex_lock(&g_fb_lock);
            IOSurfaceRef s = g_pending_surf;
            g_pending_surf = NULL;
            int32_t rw = g_pending_pw;
            int32_t rh = g_pending_ph;
            BOOL sc = g_pending_size_changed;
            g_pending_size_changed = NO;
            pthread_mutex_unlock(&g_fb_lock);

            if (!s) return;
            if (sc) {
                sync_window_scale_main(rw, rh, YES);
            }
            if (g_frame_layer) {
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                g_frame_layer.contents = (__bridge id)s;
                if (g_pinned_for_resize && !g_window.inLiveResize) {
                    g_frame_layer.contentsGravity = kCAGravityResize;
                    g_pinned_for_resize = NO;
                }
                [CATransaction commit];
            }
            CFRelease(s);
        });
    }
}

static void flush_latest_frame_now_main(void) {
    if (g_headless || !g_frame_layer) return;
    pthread_mutex_lock(&g_fb_lock);
    if (!g_created || !g_latest_bgra || g_dev_w <= 0 || g_dev_h <= 0 || !g_surfaces[0]) {
        pthread_mutex_unlock(&g_fb_lock);
        return;
    }
    int32_t w = g_dev_w, h = g_dev_h;
    IOSurfaceRef surf = g_surfaces[g_next_surface];
    g_next_surface = (g_next_surface + 1) % RING_COUNT;
    g_last_surface_id = IOSurfaceGetID(surf);
    IOSurfaceLock(surf, 0, NULL);
    uint8_t *dst = (uint8_t *)IOSurfaceGetBaseAddress(surf);
    size_t dst_stride = IOSurfaceGetBytesPerRow(surf);
    size_t row = (size_t)w * 4;
    if (dst_stride == row) {
        memcpy(dst, g_latest_bgra, row * (size_t)h);
    } else {
        for (int32_t y = 0; y < h; y++) {
            memcpy(dst + (size_t)y * dst_stride, g_latest_bgra + (size_t)y * row, row);
        }
    }
    IOSurfaceUnlock(surf, 0, NULL);
    CFRetain(surf);
    pthread_mutex_unlock(&g_fb_lock);

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    g_frame_layer.contents = (__bridge id)surf;
    [CATransaction commit];
    CFRelease(surf);
}

int hapsim_win_present_bgra(const uint8_t *bgra, int32_t width, int32_t height, int32_t stride_bytes) {
    if (!bgra || width <= 0 || height <= 0) return -1;
    if (stride_bytes <= 0) stride_bytes = width * 4;
    if (stride_bytes < width * 4) return -1;

    pthread_mutex_lock(&g_fb_lock);
    if (!g_created) {
        pthread_mutex_unlock(&g_fb_lock);
        return -2;
    }
    int32_t old_w = g_dev_w, old_h = g_dev_h;
    int size_changed = (width != old_w || height != old_h);
    if (size_changed) {
        if (g_headless && g_view_w > 1.0f) {
            g_scale = (float)((double)width / (double)g_view_w);
            g_open_scale = g_scale;
        }
        if (alloc_surfaces_locked(width, height) != 0) {
            pthread_mutex_unlock(&g_fb_lock);
            return -3;
        }
    }

    size_t row = (size_t)width * 4;
    // Always keep g_latest_bgra fresh for ctl shot / instant focus resume;
    // throttle IOSurface + WindowServer presentation when window is unfocused (~10fps)
    // or minimized/occluded (~2fps) so multi-window setups keep foreground 120fps silky smooth.
    BOOL skip_display = NO;
    if (!g_headless && !size_changed && g_frames_presented >= 8 &&
        !g_rec_writer && g_shm_out_path[0] == '\0') {
        int active = atomic_load(&g_win_active);
        if (!active) {
            uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            uint64_t open_ns = atomic_load(&g_win_open_ns);
            if (now_ns > open_ns && (now_ns - open_ns) >= 3000000000ULL) {
                int occluded = atomic_load(&g_win_occluded);
                uint64_t min_interval = occluded ? 500000000ULL : 100000000ULL;
                uint64_t last_ns = atomic_load(&g_last_bg_present_ns);
                if (last_ns != 0 && now_ns > last_ns && (now_ns - last_ns) < min_interval) {
                    skip_display = YES;
                } else {
                    atomic_store(&g_last_bg_present_ns, now_ns);
                }
            }
        }
    }

    if (skip_display) {
        // Still keep g_latest_bgra up-to-date when not fully occluded (or at most every frame
        // when visible) without locking IOSurface or waking WindowServer / main thread.
        if (!atomic_load(&g_win_occluded)) {
            if ((size_t)stride_bytes == row) {
                memcpy(g_latest_bgra, bgra, row * (size_t)height);
            } else {
                for (int32_t y = 0; y < height; y++) {
                    memcpy(g_latest_bgra + (size_t)y * row, bgra + (size_t)y * (size_t)stride_bytes, row);
                }
            }
        }
        g_frames_presented++;
        atomic_fetch_add(&g_throttled_frames, 1);
        pthread_mutex_unlock(&g_fb_lock);
        return 0;
    }

    IOSurfaceRef surf = g_surfaces[g_next_surface];
    g_next_surface = (g_next_surface + 1) % RING_COUNT;
    g_last_surface_id = IOSurfaceGetID(surf);

    IOSurfaceLock(surf, 0, NULL);
    uint8_t *dst = (uint8_t *)IOSurfaceGetBaseAddress(surf);
    size_t dst_stride = IOSurfaceGetBytesPerRow(surf);
    if (dst_stride == row && (size_t)stride_bytes == row) {
        memcpy(dst, bgra, row * (size_t)height);
        memcpy(g_latest_bgra, bgra, row * (size_t)height);
    } else {
        for (int32_t y = 0; y < height; y++) {
            const uint8_t *src_row = bgra + (size_t)y * (size_t)stride_bytes;
            memcpy(dst + (size_t)y * dst_stride, src_row, row);
            memcpy(g_latest_bgra + (size_t)y * row, src_row, row);
        }
    }
    IOSurfaceUnlock(surf, 0, NULL);
    g_frames_presented++;
    uint64_t seq_now = g_frames_presented;

    if (g_rec_writer) {
        record_bgra_frame(g_latest_bgra, width, height);
    }

    int has_shm_out = g_shm_out_path[0] != '\0';
    uint8_t *shm_copy = NULL;
    if (has_shm_out) {
        size_t tot = (size_t)width * (size_t)height * 4;
        shm_copy = (uint8_t *)malloc(tot);
        if (shm_copy) memcpy(shm_copy, g_latest_bgra, tot);
    }

    schedule_present_surface_locked(surf, width, height, size_changed ? YES : NO);
    pthread_mutex_unlock(&g_fb_lock);

    if (shm_copy) {
        write_hfb1_mirror(shm_copy, width, height, seq_now);
        free(shm_copy);
    }
    return 0;
}

int hapsim_win_present_jpeg(const uint8_t *jpeg_data, size_t jpeg_len) {
    if (!jpeg_data || jpeg_len < 4) return -1;
    int rc = -2;
    @autoreleasepool {
        CFDataRef cfdata = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, jpeg_data, (CFIndex)jpeg_len, kCFAllocatorNull);
        if (!cfdata) return -2;
        CGImageSourceRef src = CGImageSourceCreateWithData(cfdata, NULL);
        if (src) {
            CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
            if (img) {
                int32_t w = (int32_t)CGImageGetWidth(img);
                int32_t h = (int32_t)CGImageGetHeight(img);
                if (w > 0 && h > 0) {
                    size_t stride = (size_t)w * 4;
                    size_t need = stride * (size_t)h;
                    pthread_mutex_lock(&g_jpeg_lock);
                    if (need > g_jpeg_decode_cap) {
                        uint8_t *nb = (uint8_t *)realloc(g_jpeg_decode_buf, need);
                        if (nb) {
                            g_jpeg_decode_buf = nb;
                            g_jpeg_decode_cap = need;
                        }
                    }
                    uint8_t *bgra = (need <= g_jpeg_decode_cap) ? g_jpeg_decode_buf : NULL;
                    if (bgra) {
                        static CGColorSpaceRef s_rgb_cs = NULL;
                        if (!s_rgb_cs) s_rgb_cs = CGColorSpaceCreateDeviceRGB();
                        CGContextRef ctx = CGBitmapContextCreate(
                            bgra, (size_t)w, (size_t)h, 8, stride, s_rgb_cs,
                            (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst));
                        if (ctx) {
                            CGContextSetBlendMode(ctx, kCGBlendModeCopy);
                            CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), img);
                            CGContextRelease(ctx);
                            rc = hapsim_win_present_bgra(bgra, w, h, (int32_t)stride);
                        } else {
                            rc = -5;
                        }
                    } else {
                        rc = -4;
                    }
                    pthread_mutex_unlock(&g_jpeg_lock);
                } else {
                    rc = -3;
                }
                CGImageRelease(img);
            }
            CFRelease(src);
        }
        CFRelease(cfdata);
    }
    return rc;
}

int hapsim_win_set_shm_out(const char *path) {
    pthread_mutex_lock(&g_fb_lock);
    if (!path || !*path) {
        g_shm_out_path[0] = '\0';
    } else {
        snprintf(g_shm_out_path, sizeof(g_shm_out_path), "%s", path);
    }
    pthread_mutex_unlock(&g_fb_lock);
    return 0;
}

int hapsim_win_present_iosurface_id(uint32_t surface_id) {
    if (surface_id == 0) return -1;
    IOSurfaceRef surf = IOSurfaceLookup(surface_id);
    if (!surf) return -2;

    int32_t w = (int32_t)IOSurfaceGetWidth(surf);
    int32_t h = (int32_t)IOSurfaceGetHeight(surf);
    if (w <= 0 || h <= 0) {
        CFRelease(surf);
        return -3;
    }

    pthread_mutex_lock(&g_fb_lock);
    if (!g_created) {
        pthread_mutex_unlock(&g_fb_lock);
        CFRelease(surf);
        return -4;
    }
    size_t need = (size_t)w * (size_t)h * 4;
    if (need > g_latest_cap) {
        uint8_t *nb = (uint8_t *)realloc(g_latest_bgra, need);
        if (!nb) {
            pthread_mutex_unlock(&g_fb_lock);
            CFRelease(surf);
            return -5;
        }
        g_latest_bgra = nb;
        g_latest_cap = need;
    }
    int size_changed = (w != g_dev_w || h != g_dev_h);
    g_dev_w = w;
    g_dev_h = h;
    g_last_surface_id = surface_id;

    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *src = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
    size_t s_stride = IOSurfaceGetBytesPerRow(surf);
    size_t row = (size_t)w * 4;
    for (int32_t y = 0; y < h; y++) {
        memcpy(g_latest_bgra + (size_t)y * row, src + (size_t)y * s_stride, row);
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    g_frames_presented++;
    if (g_rec_writer) {
        record_bgra_frame(g_latest_bgra, w, h);
    }
    schedule_present_surface_locked(surf, w, h, size_changed ? YES : NO);
    pthread_mutex_unlock(&g_fb_lock);
    CFRelease(surf);
    return 0;
}

int hapsim_win_attach_shm(const char *shm_name, int32_t width, int32_t height) {
    if (!shm_name || width <= 0 || height <= 0) return -1;
    hapsim_win_detach_shm();

    int fd = shm_open(shm_name, O_RDONLY, 0);
    if (fd < 0) return -2;
    size_t sz = (size_t)width * (size_t)height * 4;
    void *ptr = mmap(NULL, sz, PROT_READ, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        return -3;
    }
    pthread_mutex_lock(&g_fb_lock);
    g_shm_fd = fd;
    g_shm_ptr = (uint8_t *)ptr;
    g_shm_size = sz;
    g_shm_w = width;
    g_shm_h = height;
    pthread_mutex_unlock(&g_fb_lock);
    return 0;
}

int hapsim_win_present_shm(void) {
    pthread_mutex_lock(&g_fb_lock);
    const uint8_t *ptr = g_shm_ptr;
    int32_t w = g_shm_w, h = g_shm_h;
    pthread_mutex_unlock(&g_fb_lock);
    if (!ptr || w <= 0 || h <= 0) return -1;
    return hapsim_win_present_bgra(ptr, w, h, w * 4);
}

void hapsim_win_detach_shm(void) {
    pthread_mutex_lock(&g_fb_lock);
    if (g_shm_ptr) {
        munmap(g_shm_ptr, g_shm_size);
        g_shm_ptr = NULL;
    }
    if (g_shm_fd >= 0) {
        close(g_shm_fd);
        g_shm_fd = -1;
    }
    g_shm_size = 0;
    g_shm_w = g_shm_h = 0;
    pthread_mutex_unlock(&g_fb_lock);
}

int hapsim_win_copy_bgra(uint8_t *out_buf, size_t buf_size, int32_t *out_w, int32_t *out_h) {
    pthread_mutex_lock(&g_fb_lock);
    if (!g_created || !g_latest_bgra || g_dev_w <= 0 || g_dev_h <= 0) {
        pthread_mutex_unlock(&g_fb_lock);
        return -1;
    }
    size_t need = (size_t)g_dev_w * (size_t)g_dev_h * 4;
    if (out_w) *out_w = g_dev_w;
    if (out_h) *out_h = g_dev_h;
    if (!out_buf || buf_size < need) {
        pthread_mutex_unlock(&g_fb_lock);
        return -2;
    }
    memcpy(out_buf, g_latest_bgra, need);
    pthread_mutex_unlock(&g_fb_lock);
    return (int)need;
}

int hapsim_win_save_png(const char *path) {
    if (!path || !*path) return -1;

    pthread_mutex_lock(&g_fb_lock);
    if (!g_created || !g_latest_bgra || g_dev_w <= 0 || g_dev_h <= 0) {
        pthread_mutex_unlock(&g_fb_lock);
        return -2;
    }
    int32_t w = g_dev_w, h = g_dev_h;
    size_t sz = (size_t)w * (size_t)h * 4;
    uint8_t *copy = (uint8_t *)malloc(sz);
    if (!copy) {
        pthread_mutex_unlock(&g_fb_lock);
        return -3;
    }
    memcpy(copy, g_latest_bgra, sz);
    pthread_mutex_unlock(&g_fb_lock);

    composite_webviews_into_bgra(copy, w, h);

    int rc = 0;
    @autoreleasepool {
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, copy, sz, NULL);
        CGImageRef img = CGImageCreate(
            (size_t)w, (size_t)h, 8, 32, (size_t)w * 4, cs,
            (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst),
            dp, NULL, false, kCGRenderingIntentDefault);
        if (!img) {
            rc = -4;
        } else {
            NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
            CGImageDestinationRef dest =
                CGImageDestinationCreateWithURL((__bridge CFURLRef)url,
                                                (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
            if (!dest) {
                rc = -5;
            } else {
                CGImageDestinationAddImage(dest, img, NULL);
                if (!CGImageDestinationFinalize(dest)) {
                    rc = -6;
                }
                CFRelease(dest);
            }
            CGImageRelease(img);
        }
        CGDataProviderRelease(dp);
        CGColorSpaceRelease(cs);
    }
    free(copy);
    return rc;
}

int hapsim_win_resize(int32_t width, int32_t height, float scale) {
    if (width <= 0 || height <= 0) return -1;
    pthread_mutex_lock(&g_fb_lock);
    if (!g_created) {
        pthread_mutex_unlock(&g_fb_lock);
        return -2;
    }
    if (scale > 0.1f) {
        g_scale = scale;
        g_open_scale = scale;
    }
    g_view_w = (float)width / g_scale;
    g_view_h = (float)height / g_scale;
    int rc = alloc_surfaces_locked(width, height);
    float sc = g_scale;
    pthread_mutex_unlock(&g_fb_lock);
    if (rc != 0) return rc;

    if (!g_headless) {
        on_main(^{
            if (!g_window) return;
            CGFloat navH = g_nav_bar ? kBottomNavBarHeight : 0.0;
            CGFloat cw = width / sc;
            CGFloat ch = height / sc;
            NSRect visible = (g_window.screen ?: NSScreen.mainScreen).visibleFrame;
            CGFloat title_bar = g_window.frame.size.height - [g_window contentRectForFrameRect:g_window.frame].size.height;
            if (visible.size.width > 0 && visible.size.height > (title_bar + navH)) {
                CGFloat max_w = visible.size.width * 0.92;
                CGFloat max_h = (visible.size.height - title_bar - navH) * 0.92;
                CGFloat clamp_s = fmin(1.0, fmin(max_w / fmax(1.0, cw), max_h / fmax(1.0, ch)));
                cw *= clamp_s;
                ch *= clamp_s;
            }
            g_self_resizing = YES;
            [g_window setContentSize:NSMakeSize(cw, ch + navH)];
            layout_root_and_sim_view_main();
            g_self_resizing = NO;
        });
    }
    return 0;
}

void hapsim_win_set_title(const char *title, const char *subtitle) {
    if (g_headless) return;
    NSString *t = title ? [NSString stringWithUTF8String:title] : nil;
    NSString *s = subtitle ? [NSString stringWithUTF8String:subtitle] : nil;
    on_main(^{
        if (!g_window) return;
        if (t) g_window.title = t;
        if (s) g_window.subtitle = s;
    });
}

void hapsim_win_set_mode(int32_t mode) {
    if (g_headless) return;
    on_main(^{
        apply_window_mode_main(mode);
    });
}

void hapsim_win_set_float(int32_t enabled) {
    g_float_on_top = enabled ? YES : NO;
    if (g_headless) return;
    on_main(^{
        apply_float_main();
    });
}

void hapsim_win_set_system_bars(int32_t status_px, int32_t nav_px, int32_t dark_status, int32_t dark_nav) {
    g_status_px = status_px;
    g_nav_px = nav_px;
    g_dark_status = dark_status;
    g_dark_nav = dark_nav;
    if (g_headless) return;
    on_main(^{
        layout_system_bars_main();
    });
}

void hapsim_win_set_cursor(float x, float y, int32_t pressed, int32_t hide) {
    if (g_headless) return;
    on_main(^{
        if (!g_frame_layer || (!g_cursor_layer && hide)) return;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (!g_cursor_layer) {
            g_cursor_layer = [CALayer layer];
            g_cursor_layer.borderColor = NSColor.whiteColor.CGColor;
            g_cursor_layer.borderWidth = 2.0;
            g_cursor_layer.backgroundColor = [NSColor colorWithRed:0.14 green:0.42 blue:0.96 alpha:0.75].CGColor;
            g_cursor_layer.shadowOpacity = 0.6f;
            g_cursor_layer.shadowRadius = 2.0;
            g_cursor_layer.shadowOffset = CGSizeZero;
            g_cursor_layer.zPosition = 30;
            [g_frame_layer addSublayer:g_cursor_layer];
        }
        [g_cursor_layer removeAllAnimations];
        g_cursor_layer.hidden = hide ? YES : NO;
        if (!hide) {
            CGFloat r = pressed ? 10.0 : 14.0;
            g_cursor_layer.bounds = CGRectMake(0, 0, r * 2.0, r * 2.0);
            g_cursor_layer.cornerRadius = r;
            NSSize b = g_sim_view ? g_sim_view.bounds.size : g_frame_layer.bounds.size;
            pthread_mutex_lock(&g_fb_lock);
            int32_t dw = g_dev_w, dh = g_dev_h;
            pthread_mutex_unlock(&g_fb_lock);
            CGFloat vx = (dw > 0 && b.width > 1.0) ? ((CGFloat)x * b.width / (CGFloat)dw) : (x / g_scale);
            CGFloat vy = (dh > 0 && b.height > 1.0) ? ((CGFloat)y * b.height / (CGFloat)dh) : (y / g_scale);
            g_cursor_layer.position = CGPointMake(vx, vy);
            g_cursor_layer.opacity = pressed ? 1.0f : 0.0f;
            if (!pressed) {
                CABasicAnimation *fade = [CABasicAnimation animationWithKeyPath:@"opacity"];
                fade.fromValue = @1.0;
                fade.toValue = @0.0;
                fade.duration = 0.45;
                [g_cursor_layer addAnimation:fade forKey:@"release"];
            }
        }
        [CATransaction commit];
    });
}

void hapsim_win_get_stats(HapsimWindowStats *out_stats) {
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    pthread_mutex_lock(&g_fb_lock);
    out_stats->width = g_dev_w;
    out_stats->height = g_dev_h;
    out_stats->scale = g_scale;
    out_stats->headless = g_headless;
    out_stats->floating = g_float_on_top ? 1 : 0;
    out_stats->frames_presented = g_frames_presented;
    out_stats->vsync_count = g_vsync_count;
    out_stats->current_iosurface_id = g_last_surface_id;
    pthread_mutex_unlock(&g_fb_lock);

    pthread_mutex_lock(&g_q_lock);
    out_stats->queue_dropped = g_q_dropped;
    pthread_mutex_unlock(&g_q_lock);

    pthread_mutex_lock(&g_rec_lock);
    out_stats->recording = g_rec_writer ? 1 : 0;
    pthread_mutex_unlock(&g_rec_lock);

    out_stats->visible = (!g_headless && g_window && g_window.visible) ? 1 : 0;
}

int hapsim_win_get_view_size(float *out_view_w, float *out_view_h) {
    if (!out_view_w || !out_view_h) return -1;
    pthread_mutex_lock(&g_fb_lock);
    if (!g_created) {
        pthread_mutex_unlock(&g_fb_lock);
        return -2;
    }
    int32_t dw = g_dev_w, dh = g_dev_h;
    float sc = g_scale > 0.1f ? g_scale : 1.0f;
    float cached_vw = g_view_w, cached_vh = g_view_h;
    int32_t hl = g_headless;
    pthread_mutex_unlock(&g_fb_lock);

    if (hl) {
        *out_view_w = (cached_vw > 0.5f) ? cached_vw : ((float)dw / sc);
        *out_view_h = (cached_vh > 0.5f) ? cached_vh : ((float)dh / sc);
        return 0;
    }

    __block NSSize sz = NSZeroSize;
    if ([NSThread isMainThread]) {
        sz = g_sim_view ? g_sim_view.bounds.size : NSZeroSize;
    } else {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        on_main(^{
            sz = g_sim_view ? g_sim_view.bounds.size : NSZeroSize;
            dispatch_semaphore_signal(sem);
        });
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC));
    }
    if (sz.width <= 0.5 || sz.height <= 0.5) {
        *out_view_w = (float)dw / sc;
        *out_view_h = (float)dh / sc;
    } else {
        *out_view_w = (float)sz.width;
        *out_view_h = (float)sz.height;
    }
    return 0;
}

int hapsim_win_map_view_point(float view_x, float view_y, float view_w, float view_h,
                              float *out_dev_x, float *out_dev_y) {
    if (!out_dev_x || !out_dev_y) return -1;
    pthread_mutex_lock(&g_fb_lock);
    int32_t dw = g_dev_w, dh = g_dev_h;
    int32_t ok = g_created;
    pthread_mutex_unlock(&g_fb_lock);
    if (!ok || dw <= 0 || dh <= 0) return -2;
    NSPoint dp = map_view_to_device_raw(view_x, view_y, view_w, view_h, dw, dh);
    *out_dev_x = (float)dp.x;
    *out_dev_y = (float)dp.y;
    return 0;
}

int hapsim_win_inject_view_mouse(int32_t ev_type, float view_x, float view_y) {
    float vw = 0.0f, vh = 0.0f;
    if (hapsim_win_get_view_size(&vw, &vh) != 0) return -1;
    float dx = 0.0f, dy = 0.0f;
    if (hapsim_win_map_view_point(view_x, view_y, vw, vh, &dx, &dy) != 0) return -2;
    return hapsim_win_post_event(ev_type, dx, dy, 0.0f);
}

// ---------------------------------------------------------------- Native WKWebView Overlay

static pthread_mutex_t g_wv_cb_lock = PTHREAD_MUTEX_INITIALIZER;
static HapsimWebViewEventCb g_wv_cb = NULL;
static void *g_wv_cb_ud = NULL;
static NSMutableDictionary<NSNumber *, id> *g_webviews = nil; // main-thread only
static pthread_mutex_t g_cookie_jar_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSString *, NSHTTPCookie *> *g_cookie_jar = nil;

static void cookie_jar_put(NSHTTPCookie *ck) {
    if (!ck || !ck.name) return;
    NSString *key = [NSString stringWithFormat:@"%@|%@|%@",
                     (ck.domain.lowercaseString ?: @""),
                     (ck.path ?: @"/"),
                     ck.name];
    pthread_mutex_lock(&g_cookie_jar_lock);
    if (!g_cookie_jar) g_cookie_jar = [NSMutableDictionary dictionary];
    g_cookie_jar[key] = ck;
    pthread_mutex_unlock(&g_cookie_jar_lock);
}

static NSArray<NSHTTPCookie *> *cookie_jar_snapshot(void) {
    pthread_mutex_lock(&g_cookie_jar_lock);
    NSArray<NSHTTPCookie *> *arr = g_cookie_jar ? [g_cookie_jar.allValues copy] : @[];
    pthread_mutex_unlock(&g_cookie_jar_lock);
    return arr;
}

static dispatch_group_t get_cookie_barrier_group(void) {
    static dispatch_group_t s_group = nil;
    static dispatch_once_t s_once;
    dispatch_once(&s_once, ^{
        s_group = dispatch_group_create();
    });
    return s_group;
}

static NSString *strip_javascript_scheme(NSString *raw) {
    if (!raw) return @"";
    NSString *trimmed = [raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if (trimmed.length >= 11) {
        NSString *pfx = [trimmed substringToIndex:11];
        if ([pfx caseInsensitiveCompare:@"javascript:"] == NSOrderedSame) {
            return [trimmed substringFromIndex:11];
        }
    }
    return raw;
}

static BOOL is_javascript_url(NSString *raw) {
    if (!raw) return NO;
    NSString *trimmed = [raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    return trimmed.length >= 11 &&
           [[trimmed substringToIndex:11] caseInsensitiveCompare:@"javascript:"] == NSOrderedSame;
}

static BOOL is_standard_web_scheme(NSString *scheme) {
    if (!scheme || scheme.length == 0) return YES;
    NSString *low = scheme.lowercaseString;
    return [low isEqualToString:@"http"] ||
           [low isEqualToString:@"https"] ||
           [low isEqualToString:@"about"] ||
           [low isEqualToString:@"data"] ||
           [low isEqualToString:@"file"] ||
           [low isEqualToString:@"blob"];
}

static BOOL cookie_matches_url(NSHTTPCookie *ck, NSURL *url) {
    if (!ck || !url) return NO;
    if (ck.expiresDate && [ck.expiresDate timeIntervalSinceNow] < 0) return NO;
    if (ck.isSecure && ![url.scheme.lowercaseString isEqualToString:@"https"]) return NO;

    NSString *host = url.host.lowercaseString ?: @"";
    NSString *ckDom = ck.domain.lowercaseString ?: @"";
    if (ckDom.length > 0 && host.length > 0) {
        if ([ckDom hasPrefix:@"."]) {
            NSString *bare = [ckDom substringFromIndex:1];
            if (![host isEqualToString:bare] && ![host hasSuffix:ckDom]) return NO;
        } else {
            if (![host isEqualToString:ckDom] && ![host hasSuffix:[@"." stringByAppendingString:ckDom]]) return NO;
        }
    }
    NSString *urlPath = url.path.length > 0 ? url.path : @"/";
    NSString *ckPath = ck.path.length > 0 ? ck.path : @"/";
    if (![ckPath isEqualToString:@"/"] && ![urlPath hasPrefix:ckPath]) return NO;
    return YES;
}

static void emit_webview_event(int32_t web_id, NSDictionary *payload) {
    if (!payload) return;
    pthread_mutex_lock(&g_wv_cb_lock);
    HapsimWebViewEventCb cb = g_wv_cb;
    void *ud = g_wv_cb_ud;
    pthread_mutex_unlock(&g_wv_cb_lock);
    if (!cb) return;

    NSError *err = nil;
    NSData *jsonData = [NSJSONSerialization dataWithJSONObject:payload options:0 error:&err];
    if (!jsonData || err) return;
    NSString *jsonStr = [[NSString alloc] initWithData:jsonData encoding:NSUTF8StringEncoding];
    if (!jsonStr) return;
    cb(web_id, jsonStr.UTF8String, ud);
}

@interface HapsimPendingSchemeTask : NSObject
@property (nonatomic, strong) id<WKURLSchemeTask> task;
@property (nonatomic, copy) NSString *origUrl;
@property (nonatomic, copy) NSString *method;
@property (nonatomic, assign) BOOL stopped;
@property (nonatomic, assign) BOOL finished;
@end

@implementation HapsimPendingSchemeTask
@end

@interface HapsimWebViewBox : NSObject <WKNavigationDelegate, WKUIDelegate, WKScriptMessageHandler, WKURLSchemeHandler>
@property (nonatomic, assign) int32_t webId;
@property (nonatomic, strong) WKWebView *webView;
@property (nonatomic, assign) float devX;
@property (nonatomic, assign) float devY;
@property (nonatomic, assign) float devW;
@property (nonatomic, assign) float devH;
@property (nonatomic, assign) float origW;
@property (nonatomic, assign) float origH;
@property (nonatomic, assign) BOOL visible;
@property (nonatomic, assign) BOOL hasFrame;
@property (nonatomic, assign) BOOL observing;
@property (nonatomic, strong) NSMutableDictionary<NSNumber *, void (^)(NSString *)> *pendingPrompts;
@property (nonatomic, assign) int64_t nextSyncCallId;
@property (nonatomic, strong) NSMutableDictionary<NSString *, NSString *> *extraHeaders;
@property (nonatomic, copy) NSString *lastReplayedHeaderUrl;
@property (nonatomic, strong) NSMutableDictionary<NSNumber *, void (^)(WKNavigationActionPolicy)> *pendingIntercepts;
@property (nonatomic, assign) int64_t nextInterceptReqId;
@property (nonatomic, strong) NSMutableDictionary<NSNumber *, HapsimPendingSchemeTask *> *pendingSchemeTasks;
@property (nonatomic, assign) int64_t nextSchemeCallId;
@end

@implementation HapsimWebViewBox

- (void)attachObservers {
    if (self.observing || !self.webView) return;
    [self.webView addObserver:self forKeyPath:@"estimatedProgress" options:NSKeyValueObservingOptionNew context:NULL];
    [self.webView addObserver:self forKeyPath:@"title" options:NSKeyValueObservingOptionNew context:NULL];
    self.observing = YES;
}

- (void)detachObservers {
    if (!self.observing || !self.webView) return;
    @try {
        [self.webView removeObserver:self forKeyPath:@"estimatedProgress"];
        [self.webView removeObserver:self forKeyPath:@"title"];
    } @catch (NSException *ex) {
        (void)ex;
    }
    self.observing = NO;
}

- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context {
    if (object != self.webView) return;
    if ([keyPath isEqualToString:@"estimatedProgress"]) {
        int pct = (int)llround(self.webView.estimatedProgress * 100.0);
        emit_webview_event(self.webId, @{
            @"event" : @"progress",
            @"webId" : @(self.webId),
            @"progress" : @(pct),
        });
    } else if ([keyPath isEqualToString:@"title"]) {
        NSString *t = self.webView.title ?: @"";
        emit_webview_event(self.webId, @{
            @"event" : @"title",
            @"webId" : @(self.webId),
            @"title" : t,
        });
    }
}

- (void)userContentController:(WKUserContentController *)userContentController
      didReceiveScriptMessage:(WKScriptMessage *)message {
    id body = message.body;
    if ([body isKindOfClass:[NSDictionary class]]) {
        NSMutableDictionary *ev = [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)body];
        ev[@"event"] = @"jsBridge";
        ev[@"webId"] = @(self.webId);
        emit_webview_event(self.webId, ev);
    } else if (body) {
        emit_webview_event(self.webId, @{
            @"event" : @"jsBridge",
            @"webId" : @(self.webId),
            @"payload" : [body description],
        });
    }
}

- (void)webView:(WKWebView *)webView
    decidePolicyForNavigationAction:(WKNavigationAction *)navigationAction
                    decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler {
    NSURL *reqUrl = navigationAction.request.URL;
    NSString *urlStr = reqUrl.absoluteString ?: @"";
    NSString *scheme = reqUrl.scheme ?: @"";
    BOOL isMainFrame = navigationAction.targetFrame ? navigationAction.targetFrame.isMainFrame : YES;
    BOOL customScheme = (scheme.length > 0 && !is_standard_web_scheme(scheme));

    emit_webview_event(self.webId, @{
        @"event" : @"loadIntercept",
        @"webId" : @(self.webId),
        @"url" : urlStr,
        @"scheme" : scheme,
        @"isCustomScheme" : @(customScheme),
        @"isMainFrame" : @(isMainFrame),
    });

    // Intercept custom app schemes (e.g. weixin://, weixinpreinject://, ctrip://)
    // cleanly without triggering WebKit NSURLErrorUnsupportedURL (-1002).
    if (customScheme) {
        decisionHandler(WKNavigationActionPolicyCancel);
        return;
    }

    // Preserve extra headers across cross-origin / same-origin main-frame navigations when absent.
    // Use case-insensitive valueForHTTPHeaderField: and a single-shot replay guard to avoid
    // infinite Cancel+loadRequest loops when WebKit normalizes header case or strips forbidden headers.
    if (isMainFrame && self.extraHeaders.count > 0 && reqUrl &&
        ([scheme.lowercaseString isEqualToString:@"http"] || [scheme.lowercaseString isEqualToString:@"https"]) &&
        (!self.lastReplayedHeaderUrl || ![self.lastReplayedHeaderUrl isEqualToString:urlStr])) {
        __block BOOL needReplay = NO;
        NSURLRequest *origReq = navigationAction.request;
        [self.extraHeaders enumerateKeysAndObjectsUsingBlock:^(NSString *k, NSString *v, BOOL *stop) {
            NSString *kl = k.lowercaseString;
            if ([kl isEqualToString:@"cookie"] || [kl isEqualToString:@"host"] ||
                [kl isEqualToString:@"content-length"] || [kl isEqualToString:@"user-agent"] ||
                [kl isEqualToString:@"referer"] || [kl isEqualToString:@"origin"] ||
                [kl isEqualToString:@"accept-encoding"] || [kl isEqualToString:@"connection"] ||
                [kl hasPrefix:@"sec-"]) {
                return;
            }
            if (![origReq valueForHTTPHeaderField:k] && v.length > 0) {
                needReplay = YES;
                *stop = YES;
            }
        }];
        if (needReplay && [origReq.HTTPMethod.uppercaseString isEqualToString:@"GET"]) {
            NSMutableURLRequest *mut = [origReq mutableCopy];
            [self.extraHeaders enumerateKeysAndObjectsUsingBlock:^(NSString *k, NSString *v, BOOL *stop) {
                NSString *kl = k.lowercaseString;
                if ([kl isEqualToString:@"cookie"] || [kl isEqualToString:@"host"] ||
                    [kl isEqualToString:@"content-length"] || [kl isEqualToString:@"user-agent"] ||
                    [kl isEqualToString:@"referer"] || [kl isEqualToString:@"origin"] ||
                    [kl isEqualToString:@"accept-encoding"] || [kl isEqualToString:@"connection"] ||
                    [kl hasPrefix:@"sec-"]) {
                    return;
                }
                if (![mut valueForHTTPHeaderField:k] && v.length > 0) {
                    [mut setValue:v forHTTPHeaderField:k];
                }
            }];
            self.lastReplayedHeaderUrl = urlStr;
            decisionHandler(WKNavigationActionPolicyCancel);
            [webView loadRequest:mut];
            return;
        }
    } else if (isMainFrame && self.lastReplayedHeaderUrl && [self.lastReplayedHeaderUrl isEqualToString:urlStr]) {
        self.lastReplayedHeaderUrl = nil;
    }

    if (!navigationAction.targetFrame && urlStr.length > 0) {
        [webView loadRequest:navigationAction.request];
        decisionHandler(WKNavigationActionPolicyCancel);
        return;
    }
    decisionHandler(WKNavigationActionPolicyAllow);
}

static void apply_webview_page_zoom_main(HapsimWebViewBox *box);

- (void)webView:(WKWebView *)webView didCommitNavigation:(WKNavigation *)navigation {
    apply_webview_page_zoom_main(self);
    // Emit pageBegin on didCommitNavigation (NOT didStartProvisionalNavigation), matching
    // Chromium/ArkWeb semantics: the new document's JS window + AtDocumentStart user scripts
    // are committed, so JS injected in onPageBegin (e.g. WeChat wrapJS -> window.__wx)
    // survives into didFinishNavigation / onPageEnd instead of being wiped with about:blank.
    emit_webview_event(self.webId, @{
        @"event" : @"pageBegin",
        @"webId" : @(self.webId),
        @"url" : (webView.URL.absoluteString ?: @""),
    });
}

- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation {
    emit_webview_event(self.webId, @{
        @"event" : @"pageEnd",
        @"webId" : @(self.webId),
        @"url" : (webView.URL.absoluteString ?: @""),
        @"title" : (webView.title ?: @""),
    });
}

- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    emit_webview_event(self.webId, @{
        @"event" : @"error",
        @"webId" : @(self.webId),
        @"url" : (webView.URL.absoluteString ?: @""),
        @"code" : @(error.code),
        @"message" : (error.localizedDescription ?: @""),
    });
}

- (void)webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    emit_webview_event(self.webId, @{
        @"event" : @"error",
        @"webId" : @(self.webId),
        @"url" : (webView.URL.absoluteString ?: @""),
        @"code" : @(error.code),
        @"message" : (error.localizedDescription ?: @""),
    });
}

- (WKWebView *)webView:(WKWebView *)webView
    createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
               forNavigationAction:(WKNavigationAction *)navigationAction
                    windowFeatures:(WKWindowFeatures *)windowFeatures {
    if (!navigationAction.targetFrame.isMainFrame && navigationAction.request.URL) {
        [webView loadRequest:navigationAction.request];
    }
    return nil;
}

- (void)webView:(WKWebView *)webView
    runJavaScriptAlertPanelWithMessage:(NSString *)message
                      initiatedByFrame:(WKFrameInfo *)frame
                     completionHandler:(void (^)(void))completionHandler {
    emit_webview_event(self.webId, @{
        @"event" : @"alert",
        @"webId" : @(self.webId),
        @"message" : (message ?: @""),
    });
    completionHandler();
}

- (void)webView:(WKWebView *)webView
    runJavaScriptConfirmPanelWithMessage:(NSString *)message
                        initiatedByFrame:(WKFrameInfo *)frame
                       completionHandler:(void (^)(BOOL))completionHandler {
    completionHandler(YES);
}

- (void)webView:(WKWebView *)webView
    runJavaScriptTextInputPanelWithPrompt:(NSString *)prompt
                              defaultText:(NSString *)defaultText
                         initiatedByFrame:(WKFrameInfo *)frame
                        completionHandler:(void (^)(NSString * _Nullable))completionHandler {
    static NSString *const kPrefix = @"__hapsim_sync_proxy__:";
    if (!prompt || ![prompt hasPrefix:kPrefix]) {
        pthread_mutex_lock(&g_wv_cb_lock);
        BOOL hasCb = (g_wv_cb != NULL);
        pthread_mutex_unlock(&g_wv_cb_lock);
        if (!hasCb) {
            completionHandler(defaultText ?: @"");
            return;
        }
        if (!self.pendingPrompts) {
            self.pendingPrompts = [NSMutableDictionary dictionary];
        }
        if (self.nextSyncCallId < 100000) {
            self.nextSyncCallId = 100000;
        }
        int64_t cid = ++self.nextSyncCallId;
        NSString *fallback = defaultText ?: @"";
        self.pendingPrompts[@(cid)] = [completionHandler copy];

        // 2.5s safety timeout so an unhandled prompt never hangs WebKit JS thread
        __weak HapsimWebViewBox *weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            HapsimWebViewBox *strongSelf = weakSelf;
            if (!strongSelf || !strongSelf.pendingPrompts) return;
            void (^cb)(NSString *) = strongSelf.pendingPrompts[@(cid)];
            if (cb) {
                [strongSelf.pendingPrompts removeObjectForKey:@(cid)];
                cb(fallback);
            }
        });

        emit_webview_event(self.webId, @{
            @"event" : @"prompt",
            @"webId" : @(self.webId),
            @"url" : (webView.URL.absoluteString ?: @""),
            @"message" : (prompt ?: @""),
            @"defaultValue" : fallback,
            @"callId" : @(cid),
        });
        return;
    }
    NSString *jsonPart = [prompt substringFromIndex:kPrefix.length];
    NSData *jd = [jsonPart dataUsingEncoding:NSUTF8StringEncoding];
    id parsed = jd ? [NSJSONSerialization JSONObjectWithData:jd options:0 error:nil] : nil;
    if (![parsed isKindOfClass:[NSDictionary class]]) {
        completionHandler(@"");
        return;
    }
    NSDictionary *req = (NSDictionary *)parsed;
    if (!self.pendingPrompts) {
        self.pendingPrompts = [NSMutableDictionary dictionary];
    }
    if (self.nextSyncCallId < 100000) {
        self.nextSyncCallId = 100000;
    }
    int64_t cid = ++self.nextSyncCallId;
    self.pendingPrompts[@(cid)] = [completionHandler copy];

    // 2.0s safety timeout so a missing reply never hangs the WebKit JS thread
    __weak HapsimWebViewBox *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2.0 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        HapsimWebViewBox *strongSelf = weakSelf;
        if (!strongSelf || !strongSelf.pendingPrompts) return;
        void (^cb)(NSString *) = strongSelf.pendingPrompts[@(cid)];
        if (cb) {
            [strongSelf.pendingPrompts removeObjectForKey:@(cid)];
            cb(@"");
        }
    });

    emit_webview_event(self.webId, @{
        @"event" : @"jsBridge",
        @"webId" : @(self.webId),
        @"object" : (req[@"object"] ?: @""),
        @"method" : (req[@"method"] ?: @""),
        @"args" : ([req[@"args"] isKindOfClass:[NSArray class]] ? req[@"args"] : @[]),
        @"callId" : @(cid),
        @"sync" : @YES,
    });
}

- (void)finishSchemeTask:(HapsimPendingSchemeTask *)item
              statusCode:(NSInteger)statusCode
                mimeType:(NSString *)mimeType
                    body:(NSData *)body
            extraHeaders:(NSDictionary<NSString *, NSString *> *)extraHeaders {
    if (!item || item.stopped || item.finished || !item.task) return;
    item.finished = YES;
    NSURL *respUrl = item.task.request.URL ?: [NSURL URLWithString:@"about:blank"];
    NSMutableDictionary<NSString *, NSString *> *hdrs = [NSMutableDictionary dictionary];
    hdrs[@"Content-Type"] = (mimeType.length > 0) ? mimeType : @"application/octet-stream";
    hdrs[@"Content-Length"] = [NSString stringWithFormat:@"%lu", (unsigned long)(body ? body.length : 0)];
    hdrs[@"Access-Control-Allow-Origin"] = @"*";
    hdrs[@"Cache-Control"] = @"no-store";
    if ([extraHeaders isKindOfClass:[NSDictionary class]]) {
        [extraHeaders enumerateKeysAndObjectsUsingBlock:^(NSString *k, NSString *v, BOOL *stop) {
            if ([k isKindOfClass:[NSString class]] && [v isKindOfClass:[NSString class]] && k.length > 0) {
                hdrs[k] = v;
            }
        }];
    }
    NSHTTPURLResponse *resp = [[NSHTTPURLResponse alloc] initWithURL:respUrl
                                                          statusCode:(statusCode > 0 ? statusCode : 200)
                                                         HTTPVersion:@"HTTP/1.1"
                                                        headerFields:hdrs];
    @try {
        [item.task didReceiveResponse:resp];
        if (body.length > 0) {
            [item.task didReceiveData:body];
        }
        [item.task didFinish];
    } @catch (NSException *ex) {
        (void)ex;
    }
}

- (void)fallbackSchemeTaskToNetwork:(HapsimPendingSchemeTask *)item {
    if (!item || item.stopped || item.finished) return;
    NSString *orig = item.origUrl ?: @"";
    NSURL *u = [NSURL URLWithString:orig];
    NSString *sch = u.scheme.lowercaseString ?: @"";
    if (!u || (![sch isEqualToString:@"http"] && ![sch isEqualToString:@"https"])) {
        [self finishSchemeTask:item statusCode:404 mimeType:@"text/plain" body:[NSData data] extraHeaders:nil];
        return;
    }
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:u];
    req.HTTPMethod = (item.method.length > 0) ? item.method : @"GET";
    if (self.webView.customUserAgent.length > 0) {
        [req setValue:self.webView.customUserAgent forHTTPHeaderField:@"User-Agent"];
    }
    __weak HapsimWebViewBox *weakSelf = self;
    NSURLSessionDataTask *dt = [[NSURLSession sharedSession]
        dataTaskWithRequest:req
          completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
              dispatch_async(dispatch_get_main_queue(), ^{
                  HapsimWebViewBox *strongSelf = weakSelf;
                  if (!strongSelf || item.stopped || item.finished) return;
                  if (error) {
                      item.finished = YES;
                      @try { [item.task didFailWithError:error]; } @catch (NSException *ex) { (void)ex; }
                      return;
                  }
                  NSInteger code = 200;
                  NSString *mime = response.MIMEType ?: @"application/octet-stream";
                  if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
                      code = ((NSHTTPURLResponse *)response).statusCode;
                  }
                  [strongSelf finishSchemeTask:item statusCode:code mimeType:mime body:(data ?: [NSData data]) extraHeaders:nil];
              });
          }];
    [dt resume];
}

- (void)webView:(WKWebView *)webView startURLSchemeTask:(id<WKURLSchemeTask>)urlSchemeTask {
    (void)webView;
    NSURL *reqUrl = urlSchemeTask.request.URL;
    NSString *origUrl = reqUrl.absoluteString ?: @"";
    if ([reqUrl.scheme.lowercaseString isEqualToString:@"hapsim-res"]) {
        NSURLComponents *comps = [NSURLComponents componentsWithURL:reqUrl resolvingAgainstBaseURL:NO];
        for (NSURLQueryItem *qi in comps.queryItems) {
            if ([qi.name isEqualToString:@"u"] && qi.value.length > 0) {
                origUrl = qi.value;
                break;
            }
        }
    }
    NSString *method = urlSchemeTask.request.HTTPMethod ?: @"GET";
    HapsimPendingSchemeTask *item = [[HapsimPendingSchemeTask alloc] init];
    item.task = urlSchemeTask;
    item.origUrl = origUrl;
    item.method = method;

    pthread_mutex_lock(&g_wv_cb_lock);
    BOOL hasCb = (g_wv_cb != NULL);
    pthread_mutex_unlock(&g_wv_cb_lock);
    if (!hasCb) {
        [self fallbackSchemeTaskToNetwork:item];
        return;
    }
    if (!self.pendingSchemeTasks) {
        self.pendingSchemeTasks = [NSMutableDictionary dictionary];
    }
    if (self.nextSchemeCallId < 2000000) {
        self.nextSchemeCallId = 2000000;
    }
    int64_t cid = ++self.nextSchemeCallId;
    self.pendingSchemeTasks[@(cid)] = item;

    __weak HapsimWebViewBox *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5.0 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        HapsimWebViewBox *strongSelf = weakSelf;
        if (!strongSelf || !strongSelf.pendingSchemeTasks) return;
        HapsimPendingSchemeTask *pend = strongSelf.pendingSchemeTasks[@(cid)];
        if (pend) {
            [strongSelf.pendingSchemeTasks removeObjectForKey:@(cid)];
            [strongSelf fallbackSchemeTaskToNetwork:pend];
        }
    });

    emit_webview_event(self.webId, @{
        @"event" : @"jsBridge",
        @"webId" : @(self.webId),
        @"object" : @"__hapsim_subresource__",
        @"method" : @"intercept",
        @"args" : @[ origUrl, method ],
        @"callId" : @(cid),
        @"sync" : @NO,
    });
}

- (void)webView:(WKWebView *)webView stopURLSchemeTask:(id<WKURLSchemeTask>)urlSchemeTask {
    (void)webView;
    if (!self.pendingSchemeTasks.count) return;
    NSNumber *foundKey = nil;
    for (NSNumber *k in self.pendingSchemeTasks) {
        HapsimPendingSchemeTask *item = self.pendingSchemeTasks[k];
        if (item.task == urlSchemeTask) {
            item.stopped = YES;
            foundKey = k;
            break;
        }
    }
    if (foundKey) {
        [self.pendingSchemeTasks removeObjectForKey:foundKey];
    }
}

@end

static NSRect compute_webview_view_rect(HapsimWebViewBox *box) {
    pthread_mutex_lock(&g_fb_lock);
    float dw = (box.origW > 1.0f) ? box.origW : (float)(g_dev_w > 0 ? g_dev_w : 1080);
    float dh = (box.origH > 1.0f) ? box.origH : (float)(g_dev_h > 0 ? g_dev_h : 2340);
    float vw = g_view_w;
    float vh = g_view_h;
    float sc = g_scale > 0.1f ? g_scale : 2.0f;
    pthread_mutex_unlock(&g_fb_lock);

    if (!g_headless && g_sim_view && g_sim_view.bounds.size.width > 1.0) {
        vw = (float)g_sim_view.bounds.size.width;
        vh = (float)g_sim_view.bounds.size.height;
    } else if (vw <= 1.0f || vh <= 1.0f) {
        vw = dw / sc;
        vh = dh / sc;
    }
    CGFloat rx = (CGFloat)box.devX * (CGFloat)vw / (CGFloat)dw;
    CGFloat ry = (CGFloat)box.devY * (CGFloat)vh / (CGFloat)dh;
    CGFloat rw = (CGFloat)box.devW * (CGFloat)vw / (CGFloat)dw;
    CGFloat rh = (CGFloat)box.devH * (CGFloat)vh / (CGFloat)dh;
    if (rw < 1.0) rw = vw;
    if (rh < 1.0) rh = vh;
    return NSMakeRect(rx, ry, rw, rh);
}

static BOOL webview_frame_onscreen(HapsimWebViewBox *box) {
    if (!box || !box.hasFrame) return NO;
    if (box.devW < 4.0f || box.devH < 4.0f) return NO;
    pthread_mutex_lock(&g_fb_lock);
    float ow = (box.origW > 1.0f) ? box.origW : (float)(g_dev_w > 0 ? g_dev_w : 1080);
    float oh = (box.origH > 1.0f) ? box.origH : (float)(g_dev_h > 0 ? g_dev_h : 2340);
    pthread_mutex_unlock(&g_fb_lock);
    if (box.devX + box.devW <= 0.0f || box.devX >= ow) return NO;
    if (box.devY + box.devH <= 0.0f || box.devY >= oh) return NO;
    return YES;
}

static CGFloat compute_webview_page_zoom(HapsimWebViewBox *box) {
    pthread_mutex_lock(&g_fb_lock);
    float dw = (box && box.origW > 1.0f) ? box.origW : (float)(g_dev_w > 0 ? g_dev_w : 1080);
    float dh = (box && box.origH > 1.0f) ? box.origH : (float)(g_dev_h > 0 ? g_dev_h : 2340);
    float vw = g_view_w;
    float sc = g_scale > 0.1f ? g_scale : 2.0f;
    pthread_mutex_unlock(&g_fb_lock);

    if (!g_headless && g_sim_view && g_sim_view.bounds.size.width > 1.0) {
        vw = (float)g_sim_view.bounds.size.width;
    } else if (vw <= 1.0f) {
        vw = dw / sc;
    }
    // Keep WKWebView's internal CSS viewport width locked to the HarmonyOS logical device
    // width (origW / dpr, e.g. 1080 / 3 = 360px) regardless of macOS screen-fit or window
    // resizing, preventing rpx vs % / wx-swiper / px layout drift and card clipping.
    float min_dim = fminf(dw, dh);
    float dpr = (min_dim >= 900.0f) ? 3.0f : ((min_dim >= 600.0f) ? 2.0f : 1.0f);
    double logical_w = (double)dw / (double)dpr;
    if (logical_w < 120.0 || vw < 10.0f) return 1.0;
    if (fabs((double)vw - logical_w) < 0.25) return 1.0;
    // Add tiny +0.01px denominator slack so WebKit's floor(frameW / pageZoom) never under-shoots
    // logical_w by 1px due to IEEE-754 rounding (e.g. 350.3 / (350.3/360) -> 359 instead of 360).
    double zoom = (double)vw / (logical_w + 0.01);
    if (zoom < 0.25) zoom = 0.25;
    if (zoom > 4.0) zoom = 4.0;
    return (CGFloat)zoom;
}

static void apply_webview_page_zoom_main(HapsimWebViewBox *box) {
    if (!box || !box.webView) return;
    if ([box.webView respondsToSelector:@selector(setPageZoom:)]) {
        CGFloat z = compute_webview_page_zoom(box);
        if (fabs(box.webView.pageZoom - z) > 0.001) {
            box.webView.pageZoom = z;
        }
    }
}

static void layout_webviews_main(void) {
    if (!g_webviews) return;
    for (HapsimWebViewBox *box in g_webviews.allValues) {
        if (!box.webView) continue;
        BOOL show = box.visible && webview_frame_onscreen(box);
        if (show) {
            box.webView.frame = compute_webview_view_rect(box);
            apply_webview_page_zoom_main(box);
        }
        box.webView.hidden = !show;
    }
}

static void destroy_one_webview_main(HapsimWebViewBox *box) {
    if (!box) return;
    if (box.pendingPrompts.count > 0) {
        NSArray *cbs = [box.pendingPrompts.allValues copy];
        [box.pendingPrompts removeAllObjects];
        for (void (^cb)(NSString *) in cbs) {
            cb(@"");
        }
    }
    if (box.pendingIntercepts.count > 0) {
        NSArray *icbs = [box.pendingIntercepts.allValues copy];
        [box.pendingIntercepts removeAllObjects];
        for (void (^cb)(WKNavigationActionPolicy) in icbs) {
            cb(WKNavigationActionPolicyCancel);
        }
    }
    if (box.pendingSchemeTasks.count > 0) {
        for (HapsimPendingSchemeTask *st in box.pendingSchemeTasks.allValues) {
            st.stopped = YES;
        }
        [box.pendingSchemeTasks removeAllObjects];
    }
    [box detachObservers];
    if (box.webView) {
        [box.webView stopLoading];
        [box.webView.configuration.userContentController removeScriptMessageHandlerForName:@"hapsimBridge"];
        box.webView.navigationDelegate = nil;
        box.webView.UIDelegate = nil;
        [box.webView removeFromSuperview];
        box.webView = nil;
    }
}

static void destroy_all_webviews_main(void) {
    if (!g_webviews) return;
    NSArray *vals = [g_webviews.allValues copy];
    [g_webviews removeAllObjects];
    for (HapsimWebViewBox *box in vals) {
        destroy_one_webview_main(box);
    }
}

void hapsim_win_webview_set_callback(HapsimWebViewEventCb cb, void *user_data) {
    pthread_mutex_lock(&g_wv_cb_lock);
    g_wv_cb = cb;
    g_wv_cb_ud = user_data;
    pthread_mutex_unlock(&g_wv_cb_lock);
}

int hapsim_win_webview_create(int32_t web_id, float x, float y, float w, float h, const char *user_agent) {
    if (web_id <= 0) return -1;
    NSString *uaStr = (user_agent && *user_agent) ? [NSString stringWithUTF8String:user_agent] : nil;
    on_main(^{
        if (!g_webviews) g_webviews = [NSMutableDictionary dictionary];
        HapsimWebViewBox *old = g_webviews[@(web_id)];
        if (old) {
            destroy_one_webview_main(old);
            [g_webviews removeObjectForKey:@(web_id)];
        }
        WKWebViewConfiguration *cfg = [[WKWebViewConfiguration alloc] init];
        cfg.websiteDataStore = [WKWebsiteDataStore defaultDataStore];
        if ([cfg respondsToSelector:@selector(defaultWebpagePreferences)]) {
            cfg.defaultWebpagePreferences.allowsContentJavaScript = YES;
        }
        // Enable local Hybrid file:// apps (e.g. Hainan Airlines offline hybrid bundle)
        // to read sibling assets and invoke XHR/fetch across directories inside the app sandbox.
        @try {
            [cfg.preferences setValue:@YES forKey:@"allowFileAccessFromFileURLs"];
            [cfg setValue:@YES forKey:@"allowUniversalAccessFromFileURLs"];
        } @catch (NSException *ex) {
            (void)ex;
        }
        WKUserContentController *ucc = [[WKUserContentController alloc] init];
        NSString *bootJs =
            @"(function(){"
             "if(window.__hapsimBooted) return; window.__hapsimBooted=true;"
             "window.__hapsimCallSeq=0; window.__hapsimPending={};"
             "window.__hapsimInvoke=function(obj,method,args){"
             "  return new Promise(function(resolve){"
             "    var cid=++window.__hapsimCallSeq;"
             "    window.__hapsimPending[cid]=resolve;"
             "    try{ window.webkit.messageHandlers.hapsimBridge.postMessage("
             "      {object:obj,method:method,args:Array.prototype.slice.call(args||[]),callId:cid}"
             "    ); }catch(e){ delete window.__hapsimPending[cid]; resolve(undefined); }"
             "  });"
             "};"
             "window.__hapsimResolve=function(cid,resJson){"
             "  var fn=window.__hapsimPending[cid];"
             "  if(!fn) return; delete window.__hapsimPending[cid];"
             "  try{ fn(resJson!==undefined && resJson!==null ? JSON.parse(resJson) : undefined); }"
             "  catch(e){ fn(resJson); }"
             "};"
             // Transparent macOS Mouse -> Mobile TouchEvent bridge (injected into main frame + all iframes).
             // 1. Tracks open & closed ShadowRoots via WeakMap without changing attachShadow() return semantics.
             // 2. Resolves deepest hit target across composedPath() + nested ShadowRoots so WeChat Mini Program
             //    custom components (Exparser/Glass-Easel ShadowDOM) receive touchstart/touchend on the real button
             //    instead of the retargeted outer Shadow Host.
             // 3. Exposes window.__hapsimResolveDeepTarget & window.__hapsimFireTouch for control-port tap parity.
             "try{"
             "  var __shadowMap=(typeof WeakMap==='function')?new WeakMap():null;"
             "  if(__shadowMap&&typeof Element==='function'&&Element.prototype&&typeof Element.prototype.attachShadow==='function'){"
             "    var __origAttachShadow=Element.prototype.attachShadow;"
             "    Element.prototype.attachShadow=function(init){"
             "      var sr=__origAttachShadow.call(this,init);"
             "      try{ if(sr){ __shadowMap.set(this,sr); if(typeof window.__hapsimObserveRoot==='function') window.__hapsimObserveRoot(sr); } }catch(_){}"
             "      return sr;"
             "    };"
             "  }"
             "  if(!('ontouchstart' in window)){ window.ontouchstart=null; }"
             "  if(!('ontouchmove' in window)){ window.ontouchmove=null; }"
             "  if(!('ontouchend' in window)){ window.ontouchend=null; }"
             "  try{"
             "    if(!navigator.maxTouchPoints || navigator.maxTouchPoints < 1){"
             "      Object.defineProperty(navigator,'maxTouchPoints',{get:function(){return 5;},configurable:true});"
             "    }"
             "  }catch(_){}"
             "  function resolveDeepTarget(baseEl, cx, cy, ev){"
             "    var cur=null;"
             "    if(ev&&typeof ev.composedPath==='function'){"
             "      try{"
             "        var cp=ev.composedPath();"
             "        if(cp&&cp.length>0&&cp[0]&&(cp[0].nodeType===1||cp[0].nodeType===3)) cur=cp[0];"
             "      }catch(_){}"
             "    }"
             "    if(!cur) cur=baseEl||document.body;"
             "    for(var d=0;d<24&&cur;d++){"
             "      if(cur.nodeType!==1) break;"
             "      var sr=cur.shadowRoot||(__shadowMap?__shadowMap.get(cur):null);"
             "      if(!sr||typeof sr.elementFromPoint!=='function') break;"
             "      var inner=null;"
             "      try{ inner=sr.elementFromPoint(cx,cy); }catch(_){ inner=null; }"
             "      if(!inner||inner===cur) break;"
             "      cur=inner;"
             "    }"
             "    return cur||baseEl||document.body;"
             "  }"
             "  function mkTouchList(arr){"
             "    var a = arr ? arr.slice() : [];"
             "    a.item = function(i){ return (i>=0 && i<a.length) ? a[i] : null; };"
             "    return a;"
             "  }"
             "  function mkTouch(target, e, force){"
             "    var cx=typeof e.clientX==='number'?e.clientX:0, cy=typeof e.clientY==='number'?e.clientY:0;"
             "    var px=typeof e.pageX==='number'?e.pageX:(cx+(window.scrollX||0));"
             "    var py=typeof e.pageY==='number'?e.pageY:(cy+(window.scrollY||0));"
             "    var sx=typeof e.screenX==='number'?e.screenX:cx;"
             "    var sy=typeof e.screenY==='number'?e.screenY:cy;"
             "    if(typeof window.Touch==='function'){"
             "      try{ return new window.Touch({identifier:1,target:target,clientX:cx,clientY:cy,pageX:px,pageY:py,screenX:sx,screenY:sy,radiusX:12,radiusY:12,rotationAngle:0,force:force}); }catch(_){}"
             "    }"
             "    return {identifier:1,target:target,clientX:cx,clientY:cy,pageX:px,pageY:py,screenX:sx,screenY:sy,radiusX:12,radiusY:12,rotationAngle:0,force:force};"
             "  }"
             "  function fireTouch(type, target, e, active){"
             "    var t=mkTouch(target, e, active?1:0);"
             "    var activeList=active?mkTouchList([t]):mkTouchList([]);"
             "    var changedList=mkTouchList([t]);"
             "    var ev=null;"
             "    if(typeof window.TouchEvent==='function'){"
             "      try{"
             "        ev=new window.TouchEvent(type,{bubbles:true,cancelable:(type!=='touchcancel'),composed:true,view:window,touches:activeList,targetTouches:activeList,changedTouches:changedList});"
             "      }catch(_){ ev=null; }"
             "    }"
             "    if(!ev){"
             "      ev=new Event(type,{bubbles:true,cancelable:(type!=='touchcancel'),composed:true});"
             "      try{"
             "        Object.defineProperty(ev,'touches',{value:activeList});"
             "        Object.defineProperty(ev,'targetTouches',{value:activeList});"
             "        Object.defineProperty(ev,'changedTouches',{value:changedList});"
             "        Object.defineProperty(ev,'clientX',{value:t.clientX});"
             "        Object.defineProperty(ev,'clientY',{value:t.clientY});"
             "        Object.defineProperty(ev,'pageX',{value:t.pageX});"
             "        Object.defineProperty(ev,'pageY',{value:t.pageY});"
             "        Object.defineProperty(ev,'screenX',{value:t.screenX});"
             "        Object.defineProperty(ev,'screenY',{value:t.screenY});"
             "      }catch(_){}"
             "    }"
             "    target.dispatchEvent(ev);"
             "    return !!ev.defaultPrevented;"
             "  }"
             "  window.__hapsimResolveDeepTarget=resolveDeepTarget;"
             "  window.__hapsimFireTouch=fireTouch;"
             "  var __tDown=false, __tTarget=null, __tConsumed=false, __tLastX=0, __tLastY=0;"
             "  window.addEventListener('mousedown',function(e){"
             "    if(!e.isTrusted || e.button!==0) return;"
             "    __tDown=true; __tConsumed=false; __tLastX=e.clientX; __tLastY=e.clientY;"
             "    __tTarget=resolveDeepTarget(e.target||document.body, e.clientX, e.clientY, e);"
             "    try{ if(fireTouch('touchstart', __tTarget, e, true)){ __tConsumed=true; } }catch(_){}"
             "  }, true);"
             "  window.addEventListener('mousemove',function(e){"
             "    if(!__tDown || !__tTarget || !e.isTrusted) return;"
             "    if((e.buttons & 1)===0){"
             "      var lt=__tTarget; __tDown=false; __tTarget=null; __tConsumed=false;"
             "      try{ fireTouch('touchend', lt, e, false); }catch(_){}"
             "      return;"
             "    }"
             "    if(e.clientX===__tLastX && e.clientY===__tLastY) return;"
             "    __tLastX=e.clientX; __tLastY=e.clientY;"
             "    var prev=false;"
             "    try{ prev=fireTouch('touchmove', __tTarget, e, true); }catch(_){}"
             "    if(prev || __tConsumed){"
             "      __tConsumed=true;"
             "      try{ e.preventDefault(); }catch(_){}"
             "    }"
             "  }, true);"
             "  window.addEventListener('mouseup',function(e){"
             "    if(!__tDown || !__tTarget || !e.isTrusted) return;"
             "    var lt=__tTarget; __tDown=false; __tTarget=null; __tConsumed=false;"
             "    try{ fireTouch('touchend', lt, e, false); }catch(_){}"
             "  }, true);"
             "  window.addEventListener('dragstart',function(e){"
             "    if(__tDown && __tConsumed){ try{ e.preventDefault(); }catch(_){} }"
             "  }, true);"
             "}catch(_){}"
             // Generic ArkWeb <embed type="native/video"> in-place HTML5 <video> renderer.
             // Renders native-embed videos inside WKWebView at exact DOM z-order (preserving all
             // overlay UI controls above the video) with hardware decoding, audio playback, and
             // full playback lifecycle event feedback.
             "try{"
             "  var __evMap=Object.create(null);"
             "  function __evFindEmbed(vid){"
             "    var s=String(vid);"
             "    var visited=new Set();"
             "    function scan(root){"
             "      if(!root||visited.has(root)) return null;"
             "      visited.add(root);"
             "      if(root.querySelectorAll){"
             "        var list=root.querySelectorAll('embed');"
             "        for(var i=0;i<list.length;i++){"
             "          var em=list[i];"
             "          var t=(em.getAttribute('type')||'').toLowerCase();"
             "          if(t.indexOf('video')<0 && (em.getAttribute('embed-type')||'')!=='video') continue;"
             "          if(em.getAttribute('embed-id')===s || em.getAttribute('src')===s || em.id===s) return em;"
             "        }"
             "        var all=root.querySelectorAll('*');"
             "        for(var j=0;j<all.length;j++){"
             "          var el=all[j];"
             "          var sr=el.shadowRoot||(__shadowMap?__shadowMap.get(el):null);"
             "          if(sr){ var hit=scan(sr); if(hit) return hit; }"
             "        }"
             "      }"
             "      return null;"
             "    }"
             "    return scan(document);"
             "  }"
             "  function __evEmit(st, evName, extra){"
             "    try{"
             "      var b=window.WeixinJSBridge;"
             "      if(!b||typeof b.subscribeHandler!=='function') return;"
             "      var payload=Object.assign({data:st.dataStr||JSON.stringify({viewId:st.viewId})}, extra||{});"
             "      b.subscribeHandler(evName, payload);"
             "    }catch(_){}"
             "  }"
             "  function __evFit(v){"
             "    if(v==='fill'||v==='cover'||v==='contain') return v;"
             "    return 'contain';"
             "  }"
             "  function __evMount(st){"
             "    if(st.video && st.video.isConnected) return st.video;"
             "    var em=__evFindEmbed(st.viewId);"
             "    if(!em||!em.parentNode) return null;"
             "    st.embed=em;"
             "    var par=em.parentNode;"
             "    try{"
             "      var cs=window.getComputedStyle(par);"
             "      if(cs && cs.position==='static') par.style.position='relative';"
             "    }catch(_){}"
             "    var v=st.video;"
             "    if(!v){"
             "      v=document.createElement('video');"
             "      v.setAttribute('playsinline','');"
             "      v.setAttribute('webkit-playsinline','');"
             "      v.setAttribute('x5-playsinline','');"
             "      v.preload='auto';"
             "      v.controls=false;"
             "      v.style.cssText='position:absolute;top:0;left:0;width:100%;height:100%;background:#000;pointer-events:none;object-fit:contain;';"
             "      st.lastTu=0;"
             "      v.addEventListener('loadedmetadata',function(){"
             "        __evEmit(st,'onXWebVideoLoadedMetaData',{duration:isFinite(v.duration)?v.duration:0,width:v.videoWidth||0,height:v.videoHeight||0,type:'loadedmetadata'});"
             "      });"
             "      v.addEventListener('play',function(){"
             "        __evEmit(st,'onXWebVideoPlay',{timeStamp:Date.now(),type:'play'});"
             "      });"
             "      v.addEventListener('playing',function(){"
             "        __evEmit(st,'onXWebVideoPlay',{timeStamp:Date.now(),type:'play'});"
             "      });"
             "      v.addEventListener('pause',function(){"
             "        __evEmit(st,'onXWebVideoPause',{type:'pause'});"
             "      });"
             "      v.addEventListener('waiting',function(){"
             "        __evEmit(st,'onXWebVideoWaiting',{type:'waiting'});"
             "      });"
             "      v.addEventListener('timeupdate',function(){"
             "        var now=Date.now(); if(now-st.lastTu<240) return; st.lastTu=now;"
             "        __evEmit(st,'onXWebVideoTimeUpdate',{position:v.currentTime||0,duration:isFinite(v.duration)?v.duration:0,type:'timeupdate'});"
             "      });"
             "      v.addEventListener('progress',function(){"
             "        var pct=0; try{ if(v.buffered.length>0&&v.duration>0) pct=Math.min(100,Math.round(v.buffered.end(v.buffered.length-1)*100/v.duration)); }catch(_){}"
             "        __evEmit(st,'onXWebVideoProgress',{buffered:pct,type:'progress'});"
             "      });"
             "      v.addEventListener('ended',function(){"
             "        __evEmit(st,'onXWebVideoEnded',{type:'ended'});"
             "      });"
             "      v.addEventListener('seeked',function(){"
             "        __evEmit(st,'onXWebVideoSeekComplete',{position:v.currentTime||0,type:'seekcomplete'});"
             "      });"
             "      v.addEventListener('error',function(){"
             "        var code=(v.error&&v.error.code)||-1;"
             "        __evEmit(st,'onXWebVideoError',{errMsg:'MEDIA_ERR_'+code,type:'error'});"
             "      });"
             "      st.video=v;"
             "    }"
             "    try{ em.style.opacity='0'; em.style.pointerEvents='none'; }catch(_){}"
             "    par.insertBefore(v, em.nextSibling);"
             "    return v;"
             "  }"
             "  function __evApply(st, opts){"
             "    if(!opts||typeof opts!=='object') return;"
             "    if(typeof opts.data==='string'&&opts.data) st.dataStr=opts.data;"
             "    if(typeof opts.objectFit==='string') st.objectFit=__evFit(opts.objectFit);"
             "    if(typeof opts.muted==='boolean') st.muted=opts.muted;"
             "    if(typeof opts.loop==='boolean') st.loop=opts.loop;"
             "    if(typeof opts.autoplay==='boolean') st.autoplay=opts.autoplay;"
             "    if(typeof opts.hide==='boolean') st.hide=opts.hide;"
             "    if(typeof opts.poster==='string') st.poster=opts.poster;"
             "    if(typeof opts.initialTime==='number'&&isFinite(opts.initialTime)) st.initialTime=opts.initialTime;"
             "    var url=typeof opts.filePath==='string'?opts.filePath.trim():(typeof opts.src==='string'?opts.src.trim():'');"
             "    var srcChanged=false;"
             "    if(url && url!==st.src){ st.src=url; srcChanged=true; }"
             "    var v=__evMount(st);"
             "    if(!v){"
             "      if(!st.retryTimer){"
             "        st.retryCount=0;"
             "        st.retryTimer=setInterval(function(){"
             "          st.retryCount++;"
             "          if(__evMount(st)){ clearInterval(st.retryTimer); st.retryTimer=0; __evApply(st,{}); }"
             "          else if(st.retryCount>=25){ clearInterval(st.retryTimer); st.retryTimer=0; }"
             "        },80);"
             "      }"
             "      return;"
             "    }"
             "    v.style.objectFit=st.objectFit||'contain';"
             "    v.style.display=st.hide?'none':'block';"
             "    v.muted=!!st.muted;"
             "    v.loop=!!st.loop;"
             "    if(st.poster) v.poster=st.poster;"
             "    if(st.src && (srcChanged || !v.getAttribute('src'))){"
             "      if(/^(https?:|blob:|data:|file:)/i.test(st.src)){"
             "        v.src=st.src;"
             "        if(st.initialTime>0){ try{ v.currentTime=st.initialTime; }catch(_){} }"
             "        try{ v.load(); }catch(_){}"
             "      }"
             "    }"
             "    if(st.hide){ try{ v.pause(); }catch(_){} }"
             "    else if((st.autoplay || st.wantPlay) && v.getAttribute('src')){"
             "      var p=v.play();"
             "      if(p&&typeof p.catch==='function'){"
             "        p.catch(function(){ v.muted=true; var p2=v.play(); if(p2&&p2.catch) p2.catch(function(){}); });"
             "      }"
             "    }"
             "  }"
             "  function __evUpsert(vid, opts){"
             "    var k=String(vid);"
             "    var st=__evMap[k];"
             "    if(!st){ st=__evMap[k]={viewId:vid,dataStr:'',src:'',objectFit:'contain',muted:false,loop:false,autoplay:false,hide:false,wantPlay:false,poster:'',initialTime:0,video:null,embed:null,retryTimer:0,retryCount:0,lastTu:0}; }"
             "    __evApply(st, opts);"
             "    return st;"
             "  }"
             "  function __evOperate(vid, opType, data){"
             "    var st=__evMap[String(vid)]; if(!st) return;"
             "    var v=__evMount(st); if(!v) return;"
             "    if(opType==='play'){"
             "      st.wantPlay=true;"
             "      var p=v.play();"
             "      if(p&&typeof p.catch==='function'){ p.catch(function(){ v.muted=true; var p2=v.play(); if(p2&&p2.catch) p2.catch(function(){}); }); }"
             "    }else if(opType==='pause'){"
             "      st.wantPlay=false; try{ v.pause(); }catch(_){}"
             "    }else if(opType==='stop'){"
             "      st.wantPlay=false; try{ v.pause(); v.currentTime=0; }catch(_){}"
             "    }else if(opType==='seek'){"
             "      var pos=Array.isArray(data)&&data.length>0?Number(data[0]):NaN;"
             "      if(isFinite(pos)){ try{ v.currentTime=Math.max(0,pos); }catch(_){} }"
             "    }else if(opType==='playbackRate'){"
             "      var rt=Array.isArray(data)&&data.length>0?Number(data[0]):NaN;"
             "      if(isFinite(rt)&&rt>0){ try{ v.playbackRate=rt; }catch(_){} }"
             "    }"
             "  }"
             "  function __evRemove(vid){"
             "    var k=String(vid); var st=__evMap[k]; if(!st) return;"
             "    delete __evMap[k];"
             "    if(st.retryTimer){ clearInterval(st.retryTimer); st.retryTimer=0; }"
             "    if(st.video){"
             "      try{ st.video.pause(); st.video.removeAttribute('src'); st.video.load(); }catch(_){}"
             "      try{ if(st.video.parentNode) st.video.parentNode.removeChild(st.video); }catch(_){}"
             "      st.video=null;"
             "    }"
             "  }"
             "  window.__hapsimEmbedVideo={upsert:__evUpsert,operate:__evOperate,remove:__evRemove,map:__evMap};"
             "  window.__hapsimOnProxyInvoke=function(objName, method, args){"
             "    try{"
             "      var api='', rawParams=null;"
             "      if(method==='invokeHandler' && args && args.length>=2){"
             "        api=String(args[0]||''); rawParams=args[1];"
             "      }else if(method==='_call' && args && args.length>=3 && String(args[1]||'')==='invokeHandler'){"
             "        var a2=args[2];"
             "        if(Array.isArray(a2)&&a2.length>=2){ api=String(a2[0]||''); rawParams=a2[1]; }"
             "        else if(typeof a2==='string'){ api=a2; rawParams=args[3]; }"
             "      }"
             "      if(!api) return;"
             "      if(api!=='insertXWebVideo'&&api!=='updateXWebVideo'&&api!=='operateXWebVideo'&&api!=='removeXWebVideo') return;"
             "      var p=(typeof rawParams==='string')?JSON.parse(rawParams):(rawParams&&typeof rawParams==='object'?rawParams:null);"
             "      if(!p||p.viewId===undefined||p.viewId===null) return;"
             "      if(api==='insertXWebVideo'||api==='updateXWebVideo'){ __evUpsert(p.viewId, p); }"
             "      else if(api==='operateXWebVideo'){ __evOperate(p.viewId, String(p.type||''), p.data); }"
             "      else if(api==='removeXWebVideo'){ __evRemove(p.viewId); }"
             "    }catch(_){}"
             "  };"
             "}catch(_){}"
             // Generic virtual-origin subresource interceptor for loadData(..., baseURL) documents:
             // Routes same-origin subresources (<img>, CSS background-image url(), @font-face,
             // <link>, fetch, XHR) through hapsim-res://proxy?u=... so ArkUI Web.onInterceptRequest
             // serves packaged local assets (PNG/JPG/SVG/WOFF/CSS) while external CDN URLs bypass untouched.
             "try{"
             "  function __rwUrl(raw){"
             "    if(typeof raw!=='string') return raw;"
             "    var s=raw.trim();"
             "    if(!s) return raw;"
             "    var low=s.toLowerCase();"
             "    if(low.indexOf('hapsim-res:')===0||low.indexOf('data:')===0||low.indexOf('blob:')===0||"
             "       low.indexOf('javascript:')===0||low.indexOf('about:')===0||low.indexOf('wxfile:')===0||"
             "       low.indexOf('wdfile:')===0||s.charAt(0)==='#') return raw;"
             "    if(low.indexOf('http://wxfile.open.weixin.qq.com/')===0||low.indexOf('https://wxfile.open.weixin.qq.com/')===0){"
             "      return 'hapsim-res://proxy?u='+encodeURIComponent(s);"
             "    }"
             "    var origin=window.__hapsimInterceptOrigin;"
             "    if(!origin) return raw;"
             "    try{"
             "      var abs=new URL(s, document.baseURI||window.location.href);"
             "      if(abs.origin===origin){"
             "        return 'hapsim-res://proxy?u='+encodeURIComponent(abs.href);"
             "      }"
             "    }catch(_){}"
             "    return raw;"
             "  }"
             "  function __rwCss(css){"
             "    if(typeof css!=='string'||css.indexOf('url(')<0) return css;"
             "    return css.replace(/url\\(\\s*(['\"]?)([^)'\"]+)\\1\\s*\\)/gi,function(m,q,u){"
             "      var nu=__rwUrl(u);"
             "      return (nu===u)?m:('url(\"'+nu+'\")');"
             "    });"
             "  }"
             "  window.__hapsimRewriteSubresourceUrl=__rwUrl;"
             "  window.__hapsimRewriteCssUrls=__rwCss;"
             "  function __patchProp(proto,prop){"
             "    if(!proto) return;"
             "    var d=Object.getOwnPropertyDescriptor(proto,prop);"
             "    if(!d||!d.set||!d.configurable) return;"
             "    Object.defineProperty(proto,prop,{"
             "      get:d.get,"
             "      set:function(v){ return d.set.call(this, typeof v==='string'?__rwUrl(v):v); },"
             "      enumerable:d.enumerable, configurable:true"
             "    });"
             "  }"
             "  __patchProp(typeof HTMLImageElement!=='undefined'&&HTMLImageElement.prototype,'src');"
             "  __patchProp(typeof HTMLScriptElement!=='undefined'&&HTMLScriptElement.prototype,'src');"
             "  __patchProp(typeof HTMLLinkElement!=='undefined'&&HTMLLinkElement.prototype,'href');"
             "  __patchProp(typeof HTMLMediaElement!=='undefined'&&HTMLMediaElement.prototype,'src');"
             "  __patchProp(typeof HTMLVideoElement!=='undefined'&&HTMLVideoElement.prototype,'poster');"
             "  if(typeof Element!=='undefined'&&Element.prototype&&Element.prototype.setAttribute){"
             "    var __origSetAttr=Element.prototype.setAttribute;"
             "    Element.prototype.setAttribute=function(name,val){"
             "      if(typeof name==='string'&&typeof val==='string'&&window.__hapsimInterceptOrigin){"
             "        var ln=name.toLowerCase();"
             "        if(ln==='src'||ln==='poster'||(ln==='href'&&this.tagName==='LINK')){"
             "          val=__rwUrl(val);"
             "        }else if(ln==='style'&&val.indexOf('url(')>=0){"
             "          val=__rwCss(val);"
             "        }"
             "      }"
             "      return __origSetAttr.call(this,name,val);"
             "    };"
             "  }"
             "  var __styleProtos=[];"
             "  if(typeof CSSStyleProperties!=='undefined'&&CSSStyleProperties.prototype) __styleProtos.push(CSSStyleProperties.prototype);"
             "  if(typeof CSSStyleDeclaration!=='undefined'&&CSSStyleDeclaration.prototype) __styleProtos.push(CSSStyleDeclaration.prototype);"
             "  __styleProtos.forEach(function(__sp){"
             "    if(__sp.setProperty&&!__sp.__hapsimSetPropHooked){"
             "      __sp.__hapsimSetPropHooked=true;"
             "      var __origSetProp=__sp.setProperty;"
             "      __sp.setProperty=function(p,v,pri){"
             "        if(typeof v==='string'&&v.indexOf('url(')>=0) v=__rwCss(v);"
             "        return __origSetProp.call(this,p,v,pri);"
             "      };"
             "    }"
             "    ['backgroundImage','background','maskImage','webkitMaskImage','listStyleImage','cssText'].forEach(function(k){"
             "      var d=Object.getOwnPropertyDescriptor(__sp,k);"
             "      if(!d||!d.set||!d.configurable) return;"
             "      Object.defineProperty(__sp,k,{"
             "        get:d.get,"
             "        set:function(v){ return d.set.call(this,(typeof v==='string'&&v.indexOf('url(')>=0)?__rwCss(v):v); },"
             "        enumerable:d.enumerable, configurable:true"
             "      });"
             "    });"
             "  });"
             "  if(typeof CSSStyleSheet!=='undefined'&&CSSStyleSheet.prototype&&CSSStyleSheet.prototype.insertRule){"
             "    var __origInsertRule=CSSStyleSheet.prototype.insertRule;"
             "    CSSStyleSheet.prototype.insertRule=function(rule,idx){"
             "      if(typeof rule==='string'&&window.__hapsimInterceptOrigin&&rule.indexOf('url(')>=0) rule=__rwCss(rule);"
             "      return __origInsertRule.call(this,rule,idx);"
             "    };"
             "  }"
  // Handle virtual-origin / wxfile:// fetch() directly via hapsimBridge -> Response
  // (WebKit Fetch API rejects non-http(s) custom URL schemes even when WKURLSchemeHandler is registered).
  "  if(typeof window.fetch==='function'){"
             "    var __origFetch=window.fetch;"
             "    window.fetch=function(input,init){"
             "      var rawUrl=(typeof input==='string')?input:(input&&typeof input.url==='string'?input.url:'');"
             "      var needInt=false, absHref='';"
             "      if(rawUrl){"
             "        var low=rawUrl.trim().toLowerCase();"
             "        if(low.indexOf('wxfile:')===0||low.indexOf('wdfile:')===0){ needInt=true; absHref=rawUrl.trim(); }"
             "        else if(window.__hapsimInterceptOrigin&&low.indexOf('data:')!==0&&low.indexOf('blob:')!==0&&low.indexOf('hapsim-res:')!==0){"
             "          try{ var u=new URL(rawUrl, document.baseURI||window.location.href); if(u.origin===window.__hapsimInterceptOrigin){ needInt=true; absHref=u.href; } }catch(_){}"
             "        }"
             "      }"
             "      if(!needInt || typeof window.__hapsimInvoke!=='function'){"
             "        return __origFetch.call(this,input,init);"
             "      }"
             "      var m=(init&&init.method)?String(init.method):((input&&input.method)?String(input.method):'GET');"
             "      var selfWin=this;"
             "      return window.__hapsimInvoke('__hapsim_subresource__','intercept',[absHref,m]).then(function(res){"
             "        if(res&&res.hit){"
             "          var bodyData=res.data||'';"
             "          if(res.isBase64&&typeof atob==='function'){"
             "            var bin=atob(bodyData); var u8=new Uint8Array(bin.length);"
             "            for(var bi=0;bi<bin.length;bi++) u8[bi]=bin.charCodeAt(bi);"
             "            bodyData=u8;"
             "          }"
             "          var hdrs={'Content-Type':res.mimeType||'application/octet-stream'};"
             "          if(res.headers&&typeof res.headers==='object'){ for(var hk in res.headers) hdrs[hk]=res.headers[hk]; }"
             "          return new Response(bodyData,{status:res.status||res.code||200,headers:hdrs});"
             "        }"
             "        return __origFetch.call(selfWin,input,init);"
             "      });"
             "    };"
             "  }"
  // Note: XMLHttpRequest in WebKit rejects non-http(s) custom URL schemes even with WKURLSchemeHandler,
  // so only rewrite DOM/CSS subresources (<img>/<link>/<script>/<style>/background-image) via hapsim-res://
  // and handle virtual-origin fetch() via hapsimBridge -> Response above.
             "  function __scanNode(n){"
             "    if(!n||!window.__hapsimInterceptOrigin) return;"
             "    if(n.nodeType===1){"
             "      var tag=n.tagName;"
             "      if(tag==='IMG'||tag==='SCRIPT'||tag==='VIDEO'||tag==='AUDIO'){"
             "        var s=n.getAttribute('src');"
             "        if(s){ var ns=__rwUrl(s); if(ns!==s) n.setAttribute('src',ns); }"
             "      }else if(tag==='LINK'){"
             "        var h=n.getAttribute('href');"
             "        if(h){ var nh=__rwUrl(h); if(nh!==h) n.setAttribute('href',nh); }"
             "      }else if(tag==='STYLE'){"
             "        var tc=n.textContent;"
             "        if(tc&&tc.indexOf('url(')>=0){ var ntc=__rwCss(tc); if(ntc!==tc) n.textContent=ntc; }"
             "      }"
             "      var st=n.getAttribute('style');"
             "      if(st&&st.indexOf('url(')>=0){ var nst=__rwCss(st); if(nst!==st) n.setAttribute('style',nst); }"
             "      if(n.children&&n.children.length){ for(var i=0;i<n.children.length;i++) __scanNode(n.children[i]); }"
             "    }"
             "  }"
             "  var __obsSet=(typeof WeakSet==='function')?new WeakSet():null;"
             "  function __observeRoot(root){"
             "    if(!root||typeof MutationObserver!=='function') return;"
             "    if(__obsSet){ if(__obsSet.has(root)) return; __obsSet.add(root); }"
             "    try{"
             "      var mo=new MutationObserver(function(muts){"
             "        if(!window.__hapsimInterceptOrigin) return;"
             "        for(var i=0;i<muts.length;i++){"
             "          var m=muts[i];"
             "          if(m.type==='attributes'){ __scanNode(m.target); }"
             "          else if(m.type==='childList'){"
             "            for(var j=0;j<m.addedNodes.length;j++) __scanNode(m.addedNodes[j]);"
             "          }"
             "        }"
             "      });"
             "      mo.observe(root,{childList:true,subtree:true,attributes:true,attributeFilter:['src','href','style','poster']});"
             "    }catch(_){}"
             "  }"
             "  window.__hapsimObserveRoot=__observeRoot;"
             "  __observeRoot(document);"
             "}catch(_){}"
             "})();";
        WKUserScript *bootScript = [[WKUserScript alloc] initWithSource:bootJs
                                                          injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                       forMainFrameOnly:NO];
        [ucc addUserScript:bootScript];
        cfg.userContentController = ucc;
        cfg.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeNone;

        HapsimWebViewBox *box = [[HapsimWebViewBox alloc] init];
        box.webId = web_id;
        box.devX = x;
        box.devY = y;
        box.devW = w;
        box.devH = h;
        box.origW = 0;
        box.origH = 0;
        box.visible = YES;
        // Start hidden until a real onscreen setFrame arrives from the ArkUI layout/RSNode.
        // Prevents background prewarm WebViews (e.g. Pinduoduo sjs_blank_page.html) from
        // covering the entire app window with a blank white overlay.
        box.hasFrame = NO;

        // Register generic custom URL scheme handlers before creating WKWebView so virtual
        // same-origin subresources (hapsim-res://) and sandbox file schemes (wxfile://, wdfile://)
        // flow cleanly into ArkUI Web.onInterceptRequest without touching external CDN traffic.
        for (NSString *sch in @[ @"hapsim-res", @"wxfile", @"wdfile" ]) {
            @try {
                if (![WKWebView handlesURLScheme:sch]) {
                    [cfg setURLSchemeHandler:box forURLScheme:sch];
                }
            } @catch (NSException *ex) {
                (void)ex;
            }
        }

        [ucc addScriptMessageHandler:box name:@"hapsimBridge"];
        NSRect rect = compute_webview_view_rect(box);
        WKWebView *wv = [[WKWebView alloc] initWithFrame:rect configuration:cfg];
        wv.wantsLayer = YES;
        wv.layer.zPosition = 20;
        wv.navigationDelegate = box;
        wv.UIDelegate = box;
        wv.autoresizingMask = NSViewNotSizable;
        if (uaStr.length > 0) {
            wv.customUserAgent = uaStr;
        }
        box.webView = wv;
        apply_webview_page_zoom_main(box);
        [box attachObservers];

        if (!g_headless && g_sim_view) {
            // Always append to the top of g_sim_view.subviews so newer WebViews (e.g. Web[2]
            // opened after dismissing Web[1]) stack strictly above both g_canvas_view and older WebViews.
            [g_sim_view addSubview:wv];
            wv.hidden = YES;
        }
        g_webviews[@(web_id)] = box;
    });
    return 0;
}

int hapsim_win_webview_set_frame(int32_t web_id, float x, float y, float w, float h, float orig_w, float orig_h) {
    if (web_id <= 0) return -1;
    on_main(^{
        HapsimWebViewBox *box = g_webviews ? g_webviews[@(web_id)] : nil;
        if (!box || !box.webView) return;
        box.devX = x;
        box.devY = y;
        box.devW = w;
        box.devH = h;
        if (orig_w > 1.0f && orig_h > 1.0f) {
            box.origW = orig_w;
            box.origH = orig_h;
        }
        box.hasFrame = (w >= 4.0f && h >= 4.0f);
        BOOL wasHidden = box.webView.hidden;
        BOOL show = box.visible && webview_frame_onscreen(box);
        if (show) {
            box.webView.frame = compute_webview_view_rect(box);
            apply_webview_page_zoom_main(box);
            if (wasHidden && !g_headless && g_sim_view && box.webView.superview == g_sim_view) {
                [g_sim_view addSubview:box.webView positioned:NSWindowAbove relativeTo:nil];
            }
        }
        box.webView.hidden = !show;
    });
    return 0;
}

int hapsim_win_webview_set_visible(int32_t web_id, int32_t visible) {
    if (web_id <= 0) return -1;
    on_main(^{
        HapsimWebViewBox *box = g_webviews ? g_webviews[@(web_id)] : nil;
        if (!box || !box.webView) return;
        BOOL wasHidden = box.webView.hidden;
        box.visible = visible ? YES : NO;
        BOOL show = box.visible && webview_frame_onscreen(box);
        if (show) {
            box.webView.frame = compute_webview_view_rect(box);
            apply_webview_page_zoom_main(box);
            if (wasHidden && !g_headless && g_sim_view && box.webView.superview == g_sim_view) {
                [g_sim_view addSubview:box.webView positioned:NSWindowAbove relativeTo:nil];
            }
        }
        box.webView.hidden = !show;
    });
    return 0;
}

int hapsim_win_webview_set_user_agent(int32_t web_id, const char *user_agent) {
    if (web_id <= 0 || !user_agent) return -1;
    NSString *ua = [NSString stringWithUTF8String:user_agent];
    on_main(^{
        HapsimWebViewBox *box = g_webviews ? g_webviews[@(web_id)] : nil;
        if (!box || !box.webView) return;
        box.webView.customUserAgent = ua;
    });
    return 0;
}

int hapsim_win_webview_load_url(int32_t web_id, const char *url, const char *headers_json) {
    if (web_id <= 0 || !url || !*url) return -1;
    NSString *uStr = [NSString stringWithUTF8String:url];
    NSString *hStr = (headers_json && *headers_json) ? [NSString stringWithUTF8String:headers_json] : nil;

    // Support javascript:... pseudo-URLs cleanly via evaluateJavaScript
    if (is_javascript_url(uStr)) {
        NSString *code = strip_javascript_scheme(uStr);
        on_main(^{
            HapsimWebViewBox *box = g_webviews ? g_webviews[@(web_id)] : nil;
            if (!box || !box.webView) return;
            [box.webView evaluateJavaScript:code completionHandler:nil];
        });
        return 0;
    }

    on_main(^{
        // Serialize behind any pending WKHTTPCookieStore setCookie writes (prevents uuid_failed race!)
        dispatch_group_notify(get_cookie_barrier_group(), dispatch_get_main_queue(), ^{
            HapsimWebViewBox *box = g_webviews ? g_webviews[@(web_id)] : nil;
            if (!box || !box.webView) return;
            NSURL *nsurl = [NSURL URLWithString:uStr];
            if (!nsurl) {
                NSString *enc = [uStr stringByAddingPercentEncodingWithAllowedCharacters:[NSCharacterSet URLFragmentAllowedCharacterSet]];
                if (enc) nsurl = [NSURL URLWithString:enc];
            }
            if (!nsurl) return;
            if (nsurl.isFileURL && nsurl.path.length > 0) {
                // Strip ?query/#fragment before walking up to sandbox root so allowingReadAccessToURL
                // is always a clean directory file URL (e.g. file:///.../files/ instead of file:///.../?needUiInit=1).
                NSURL *pureFile = [NSURL fileURLWithPath:nsurl.path isDirectory:NO];
                NSURL *accessDir = [pureFile URLByDeletingLastPathComponent];
                for (int up = 0; up < 5 && accessDir; up++) {
                    NSString *last = accessDir.lastPathComponent;
                    if ([last isEqualToString:@"files"] || [last isEqualToString:@"el2"] ||
                        [last isEqualToString:@"el1"] || [last isEqualToString:@"previewer"]) {
                        break;
                    }
                    NSURL *parent = [accessDir URLByDeletingLastPathComponent];
                    if (!parent || [parent.path isEqualToString:@"/"]) break;
                    accessDir = parent;
                }
                [box.webView loadFileURL:nsurl allowingReadAccessToURL:(accessDir ?: [pureFile URLByDeletingLastPathComponent])];
                return;
            }
            NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsurl];
            if (hStr.length > 0) {
                NSData *hd = [hStr dataUsingEncoding:NSUTF8StringEncoding];
                id obj = hd ? [NSJSONSerialization JSONObjectWithData:hd options:0 error:nil] : nil;
                if ([obj isKindOfClass:[NSDictionary class]]) {
                    if (!box.extraHeaders) box.extraHeaders = [NSMutableDictionary dictionary];
                    [(NSDictionary *)obj enumerateKeysAndObjectsUsingBlock:^(id k, id v, BOOL *stop) {
                        if ([k isKindOfClass:[NSString class]] && [v isKindOfClass:[NSString class]]) {
                            NSString *ks = (NSString *)k;
                            NSString *vs = (NSString *)v;
                            if ([ks caseInsensitiveCompare:@"User-Agent"] == NSOrderedSame && vs.length > 0) {
                                box.webView.customUserAgent = vs;
                            }
                            box.extraHeaders[ks] = vs;
                            [req setValue:vs forHTTPHeaderField:ks];
                        }
                    }];
                }
            }
            [box.webView loadRequest:req];
        });
    });
    return 0;
}

int hapsim_win_webview_load_data(int32_t web_id, const char *data, const char *mime_type,
                                 const char *encoding, const char *base_url) {
    if (web_id <= 0 || !data) return -1;
    NSString *htmlStr = [NSString stringWithUTF8String:data];
    NSString *mimeStr = (mime_type && *mime_type) ? [NSString stringWithUTF8String:mime_type] : @"text/html";
    NSString *encStr = (encoding && *encoding) ? [NSString stringWithUTF8String:encoding] : @"utf-8";
    NSString *baseStr = (base_url && *base_url) ? [NSString stringWithUTF8String:base_url] : @"about:blank";
    on_main(^{
        dispatch_group_notify(get_cookie_barrier_group(), dispatch_get_main_queue(), ^{
            HapsimWebViewBox *box = g_webviews ? g_webviews[@(web_id)] : nil;
            if (!box || !box.webView) return;
            NSURL *burl = [NSURL URLWithString:baseStr];
            if ([mimeStr.lowercaseString containsString:@"html"]) {
                NSString *finalHtml = htmlStr ?: @"";
                if (burl && burl.host.length > 0 &&
                    ([burl.scheme.lowercaseString isEqualToString:@"http"] ||
                     [burl.scheme.lowercaseString isEqualToString:@"https"])) {
                    NSString *origin = burl.port
                        ? [NSString stringWithFormat:@"%@://%@:%@", burl.scheme.lowercaseString, burl.host, burl.port]
                        : [NSString stringWithFormat:@"%@://%@", burl.scheme.lowercaseString, burl.host];
                    NSData *jod = [NSJSONSerialization dataWithJSONObject:@[ origin ] options:0 error:nil];
                    NSString *jarr = jod ? [[NSString alloc] initWithData:jod encoding:NSUTF8StringEncoding] : @"[\"\"]";
                    NSString *tag = [NSString stringWithFormat:@"<script>window.__hapsimInterceptOrigin=(%@)[0];</script>", jarr];
                    NSRange headR = [finalHtml rangeOfString:@"<head" options:NSCaseInsensitiveSearch];
                    if (headR.location != NSNotFound) {
                        NSRange closeR = [finalHtml rangeOfString:@">" options:0
                                                            range:NSMakeRange(headR.location, finalHtml.length - headR.location)];
                        if (closeR.location != NSNotFound) {
                            NSUInteger pos = closeR.location + 1;
                            finalHtml = [NSString stringWithFormat:@"%@%@%@",
                                         [finalHtml substringToIndex:pos], tag, [finalHtml substringFromIndex:pos]];
                        } else {
                            finalHtml = [tag stringByAppendingString:finalHtml];
                        }
                    } else {
                        finalHtml = [tag stringByAppendingString:finalHtml];
                    }
                    // Allow our generic custom scheme proxy (hapsim-res:, wxfile:, wdfile:)
                    // alongside 'self' in inline CSP meta tags so virtual-origin scripts/styles/images
                    // are never blocked by strict "script-src 'self'" policies.
                    if ([finalHtml rangeOfString:@"Content-Security-Policy" options:NSCaseInsensitiveSearch].location != NSNotFound &&
                        [finalHtml rangeOfString:@"hapsim-res:" options:NSCaseInsensitiveSearch].location == NSNotFound) {
                        NSRegularExpression *cspRe = [NSRegularExpression
                            regularExpressionWithPattern:@"(default-src|script-src|img-src|style-src|connect-src)\\s+"
                                                 options:NSRegularExpressionCaseInsensitive
                                                   error:nil];
                        if (cspRe) {
                            finalHtml = [cspRe stringByReplacingMatchesInString:finalHtml
                                                                        options:0
                                                                          range:NSMakeRange(0, finalHtml.length)
                                                                   withTemplate:@"$1 hapsim-res: wxfile: wdfile: "];
                        }
                    }
                }
                [box.webView loadHTMLString:finalHtml baseURL:burl];
            } else {
                NSData *raw = [htmlStr dataUsingEncoding:NSUTF8StringEncoding] ?: [NSData data];
                [box.webView loadData:raw MIMEType:mimeStr characterEncodingName:encStr baseURL:(burl ?: [NSURL URLWithString:@"about:blank"])];
            }
        });
    });
    return 0;
}

int hapsim_win_webview_eval_js(int32_t web_id, const char *script, int64_t req_id) {
    if (web_id <= 0 || !script) return -1;
    NSString *js = strip_javascript_scheme([NSString stringWithUTF8String:script]);
    on_main(^{
        HapsimWebViewBox *box = g_webviews ? g_webviews[@(web_id)] : nil;
        if (!box || !box.webView) {
            emit_webview_event(web_id, @{
                @"event" : @"evalResult",
                @"webId" : @(web_id),
                @"reqId" : @(req_id),
                @"error" : @"webview not found",
            });
            return;
        }
        [box.webView evaluateJavaScript:js completionHandler:^(id result, NSError *error) {
            // WKErrorJavaScriptResultTypeIsUnsupported (code 5) means the script executed successfully
            // but its completion value is non-JSON-bridgeable (e.g. `$gwx_XC_1 = function(...) {}`).
            // Treat it as a successful void/null result matching Chromium/ArkWeb runJavaScript semantics.
            BOOL isUnsupportedResult = (error != nil &&
                                        [error.domain isEqualToString:WKErrorDomain] &&
                                        error.code == WKErrorJavaScriptResultTypeIsUnsupported);
            if (error && !isUnsupportedResult) {
                emit_webview_event(web_id, @{
                    @"event" : @"evalResult",
                    @"webId" : @(web_id),
                    @"reqId" : @(req_id),
                    @"error" : (error.localizedDescription ?: @"eval error"),
                });
            } else {
                id val = (isUnsupportedResult || !result) ? [NSNull null] : result;
                if (![val isKindOfClass:[NSString class]] &&
                    ![val isKindOfClass:[NSNumber class]] &&
                    ![val isKindOfClass:[NSArray class]] &&
                    ![val isKindOfClass:[NSDictionary class]] &&
                    val != [NSNull null]) {
                    val = [val description];
                }
                emit_webview_event(web_id, @{
                    @"event" : @"evalResult",
                    @"webId" : @(web_id),
                    @"reqId" : @(req_id),
                    @"result" : val,
                });
            }
        }];
    });
    return 0;
}

static NSArray<NSHTTPCookie *> *parse_cookies_for_url(NSURL *nsurl, NSString *cStr) {
    if (!nsurl || !cStr || cStr.length == 0) return @[];
    NSMutableArray<NSHTTPCookie *> *toSet = [NSMutableArray array];
    NSArray<NSHTTPCookie *> *parsed = [NSHTTPCookie cookiesWithResponseHeaderFields:@{@"Set-Cookie" : cStr}
                                                                              forURL:nsurl];
    if (parsed.count > 0) {
        [toSet addObjectsFromArray:parsed];
    }
    // Also handle semicolon-separated "k1=v1; k2=v2" cookie strings (e.g. ArkWeb configCookieSync)
    static NSSet<NSString *> *attrKeys = nil;
    static dispatch_once_t s_attr_once;
    dispatch_once(&s_attr_once, ^{
        attrKeys = [NSSet setWithObjects:@"path", @"domain", @"expires", @"max-age",
                    @"secure", @"httponly", @"samesite", @"version", @"comment", @"priority", nil];
    });
    NSMutableSet<NSString *> *seenNames = [NSMutableSet set];
    for (NSHTTPCookie *ck in toSet) {
        if (ck.name) [seenNames addObject:ck.name];
    }
    NSArray<NSString *> *segs = [cStr componentsSeparatedByString:@";"];
    for (NSString *seg in segs) {
        NSString *t = [seg stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        NSRange eq = [t rangeOfString:@"="];
        if (eq.location == NSNotFound || eq.location == 0) continue;
        NSString *k = [[t substringToIndex:eq.location] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        if (k.length == 0 || [attrKeys containsObject:k.lowercaseString] || [seenNames containsObject:k]) continue;
        NSString *v = [[t substringFromIndex:eq.location + 1] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        NSMutableDictionary *props = [NSMutableDictionary dictionary];
        props[NSHTTPCookieName] = k;
        props[NSHTTPCookieValue] = v ?: @"";
        props[NSHTTPCookieDomain] = nsurl.host ?: @"localhost";
        props[NSHTTPCookiePath] = @"/";
        if ([nsurl.scheme.lowercaseString isEqualToString:@"https"]) {
            props[NSHTTPCookieSecure] = @"TRUE";
        }
        NSHTTPCookie *extra = [NSHTTPCookie cookieWithProperties:props];
        if (extra) {
            [toSet addObject:extra];
            [seenNames addObject:k];
        }
    }
    return toSet;
}

int hapsim_win_webview_set_cookie(const char *url, const char *cookie_str) {
    if (!url || !*url || !cookie_str || !*cookie_str) return -1;
    NSString *uStr = [NSString stringWithUTF8String:url];
    NSString *cStr = [NSString stringWithUTF8String:cookie_str];
    NSURL *nsurl = [NSURL URLWithString:uStr];
    if (!nsurl) return -1;

    // Synchronously parse and record in thread-safe jar before scheduling WKHTTPCookieStore write
    NSArray<NSHTTPCookie *> *toSet = parse_cookies_for_url(nsurl, cStr);
    for (NSHTTPCookie *ck in toSet) {
        cookie_jar_put(ck);
    }
    if (toSet.count == 0 || g_headless) return 0;

    dispatch_group_t grp = get_cookie_barrier_group();
    // Enter barrier BEFORE hopping to main queue so any subsequent loadUrl waits for WKHTTPCookieStore commit!
    // Each setCookie leave is guarded by an atomic once flag + 500ms timeout so a stalled WebKit
    // NetworkProcess callback can never permanently deadlock loadUrl/loadData.
    dispatch_group_enter(grp);
    on_main(^{
        WKHTTPCookieStore *store = WKWebsiteDataStore.defaultDataStore.httpCookieStore;
        for (NSHTTPCookie *ck in toSet) {
            dispatch_group_enter(grp);
            __block _Atomic(int) left = 0;
            void (^leaveOnce)(void) = ^{
                int expected = 0;
                if (atomic_compare_exchange_strong(&left, &expected, 1)) {
                    dispatch_group_leave(grp);
                }
            };
            [store setCookie:ck completionHandler:^{
                leaveOnce();
            }];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(500 * NSEC_PER_MSEC)),
                           dispatch_get_main_queue(), ^{
                leaveOnce();
            });
        }
        dispatch_group_leave(grp);
    });
    return 0;
}

int hapsim_win_webview_get_cookie(const char *url, char *out_buf, size_t out_cap) {
    if (!url || !*url || !out_buf || out_cap == 0) return -1;
    out_buf[0] = '\0';
    NSString *uStr = [NSString stringWithUTF8String:url];
    NSURL *nsurl = [NSURL URLWithString:uStr];
    if (!nsurl) return -1;

    dispatch_group_t grp = get_cookie_barrier_group();
    __block NSArray<NSHTTPCookie *> *wkCookies = nil;
    __block BOOL done = NO;

    // Only query WKHTTPCookieStore when a WKWebView exists (or main loop is active);
    // always merge with our authoritative g_cookie_jar so cookies set before NetworkProcess
    // spins up are never lost, while WKHTTPCookieStore server/JS cookies take precedence.
    if ([NSThread isMainThread]) {
        dispatch_group_notify(grp, dispatch_get_main_queue(), ^{
            WKHTTPCookieStore *store = WKWebsiteDataStore.defaultDataStore.httpCookieStore;
            [store getAllCookies:^(NSArray<NSHTTPCookie *> *cookies) {
                wkCookies = [cookies copy];
                done = YES;
            }];
        });
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:0.5];
        while (!done && [deadline timeIntervalSinceNow] > 0) {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
        }
    } else {
        dispatch_group_wait(grp, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.0 * NSEC_PER_SEC)));
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_main_queue(), ^{
            WKHTTPCookieStore *store = WKWebsiteDataStore.defaultDataStore.httpCookieStore;
            [store getAllCookies:^(NSArray<NSHTTPCookie *> *cookies) {
                wkCookies = [cookies copy];
                done = YES;
                dispatch_semaphore_signal(sem);
            }];
        });
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.0 * NSEC_PER_SEC)));
    }

    NSMutableDictionary<NSString *, NSString *> *merged = [NSMutableDictionary dictionary];
    NSMutableArray<NSString *> *order = [NSMutableArray array];
    void (^collect)(NSArray<NSHTTPCookie *> *) = ^(NSArray<NSHTTPCookie *> *list) {
        for (NSHTTPCookie *ck in list) {
            if (!cookie_matches_url(ck, nsurl)) continue;
            if (!merged[ck.name]) [order addObject:ck.name];
            merged[ck.name] = ck.value ?: @"";
        }
    };
    collect(cookie_jar_snapshot());
    if (wkCookies.count > 0) {
        collect(wkCookies);
    }
    NSMutableArray<NSString *> *pairs = [NSMutableArray arrayWithCapacity:order.count];
    for (NSString *k in order) {
        [pairs addObject:[NSString stringWithFormat:@"%@=%@", k, merged[k]]];
    }
    NSString *resultStr = [pairs componentsJoinedByString:@"; "];

    const char *utf8 = resultStr ? resultStr.UTF8String : "";
    size_t len = strlen(utf8);
    if (len >= out_cap) len = out_cap - 1;
    memcpy(out_buf, utf8, len);
    out_buf[len] = '\0';
    return (int)len;
}

int hapsim_win_webview_reply_load_intercept(int32_t web_id, int64_t req_id, int32_t intercept) {
    if (web_id <= 0) return -1;
    on_main(^{
        HapsimWebViewBox *box = g_webviews ? g_webviews[@(web_id)] : nil;
        if (!box || !box.pendingIntercepts) return;
        void (^cb)(WKNavigationActionPolicy) = box.pendingIntercepts[@(req_id)];
        if (cb) {
            [box.pendingIntercepts removeObjectForKey:@(req_id)];
            cb(intercept ? WKNavigationActionPolicyCancel : WKNavigationActionPolicyAllow);
        }
    });
    return 0;
}

int hapsim_win_webview_register_proxy(int32_t web_id, const char *obj_name, const char *methods_json) {
    if (web_id <= 0 || !obj_name || !*obj_name) return -1;
    NSString *objStr = [NSString stringWithUTF8String:obj_name];
    NSString *methJson = (methods_json && *methods_json) ? [NSString stringWithUTF8String:methods_json] : @"[]";
    on_main(^{
        HapsimWebViewBox *box = g_webviews ? g_webviews[@(web_id)] : nil;
        if (!box || !box.webView) return;
        NSData *objData = [NSJSONSerialization dataWithJSONObject:@[ objStr ] options:0 error:nil];
        NSString *objArrJs = objData ? [[NSString alloc] initWithData:objData encoding:NSUTF8StringEncoding] : @"[\"\"]";
        NSString *js = [NSString stringWithFormat:
            @"(function(){"
             "var objName=(%@)[0]; var methods=%@;"
             "if(!window[objName]) window[objName]={};"
             "(Array.isArray(methods)?methods:[]).forEach(function(m){"
             "  window[objName][m]=function(){"
             "    var argsArr=Array.prototype.slice.call(arguments);"
             "    var payload=JSON.stringify({object:objName,method:m,args:argsArr});"
             "    var raw=window.prompt('__hapsim_sync_proxy__:'+payload);"
             "    if(typeof window.__hapsimOnProxyInvoke==='function'){try{window.__hapsimOnProxyInvoke(objName,m,argsArr);}catch(_){}}"
             "    if(raw===null||raw===undefined||raw==='') return undefined;"
             "    try{ return JSON.parse(raw); }catch(e){ return raw; }"
             "  };"
             "});"
             "})();",
            objArrJs, methJson];
        WKUserScript *us = [[WKUserScript alloc] initWithSource:js
                                                  injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                               forMainFrameOnly:NO];
        [box.webView.configuration.userContentController addUserScript:us];
        [box.webView evaluateJavaScript:js completionHandler:nil];
    });
    return 0;
}

int hapsim_win_webview_reply_js_bridge(int32_t web_id, int64_t call_id, const char *result_json) {
    if (web_id <= 0) return -1;
    NSString *resStr = (result_json && *result_json) ? [NSString stringWithUTF8String:result_json] : @"";
    on_main(^{
        HapsimWebViewBox *box = g_webviews ? g_webviews[@(web_id)] : nil;
        if (!box) return;
        if (box.pendingSchemeTasks) {
            HapsimPendingSchemeTask *st = box.pendingSchemeTasks[@(call_id)];
            if (st) {
                [box.pendingSchemeTasks removeObjectForKey:@(call_id)];
                if (st.stopped || st.finished) return;
                NSData *jd = [resStr dataUsingEncoding:NSUTF8StringEncoding];
                id parsed = jd ? [NSJSONSerialization JSONObjectWithData:jd options:0 error:nil] : nil;
                if ([parsed isKindOfClass:[NSDictionary class]] && [((NSDictionary *)parsed)[@"hit"] boolValue]) {
                    NSDictionary *d = (NSDictionary *)parsed;
                    NSString *dataStr = [d[@"data"] isKindOfClass:[NSString class]] ? d[@"data"] : @"";
                    BOOL isB64 = [d[@"isBase64"] boolValue];
                    NSData *body = isB64
                        ? [[NSData alloc] initWithBase64EncodedString:dataStr
                                                              options:NSDataBase64DecodingIgnoreUnknownCharacters]
                        : [dataStr dataUsingEncoding:NSUTF8StringEncoding];
                    NSString *mime = [d[@"mimeType"] isKindOfClass:[NSString class]] ? d[@"mimeType"] : @"application/octet-stream";
                    NSInteger code = [d[@"code"] respondsToSelector:@selector(integerValue)] ? [d[@"code"] integerValue] : 200;
                    NSDictionary *hdrs = [d[@"headers"] isKindOfClass:[NSDictionary class]] ? d[@"headers"] : nil;
                    [box finishSchemeTask:st statusCode:code mimeType:mime body:(body ?: [NSData data]) extraHeaders:hdrs];
                } else {
                    [box fallbackSchemeTaskToNetwork:st];
                }
                return;
            }
        }
        if (box.pendingPrompts) {
            void (^cb)(NSString *) = box.pendingPrompts[@(call_id)];
            if (cb) {
                [box.pendingPrompts removeObjectForKey:@(call_id)];
                cb(resStr ?: @"");
                return;
            }
        }
        if (!box.webView) return;
        NSData *arrData = [NSJSONSerialization dataWithJSONObject:@[ resStr ?: @"null" ] options:0 error:nil];
        NSString *arrJs = arrData ? [[NSString alloc] initWithData:arrData encoding:NSUTF8StringEncoding] : @"[\"null\"]";
        NSString *js = [NSString stringWithFormat:@"window.__hapsimResolve && window.__hapsimResolve(%lld, (%@)[0]);",
                        (long long)call_id, arrJs];
        [box.webView evaluateJavaScript:js completionHandler:nil];
    });
    return 0;
}

static WKWebView *top_visible_webview_main(void) {
    if (g_headless || !g_webviews || g_webviews.count == 0) return nil;
    if (g_sim_view) {
        for (NSView *sv in [g_sim_view.subviews reverseObjectEnumerator]) {
            if (![sv isKindOfClass:[WKWebView class]]) continue;
            for (HapsimWebViewBox *box in g_webviews.allValues) {
                if (box.webView == (WKWebView *)sv && box.visible && !box.webView.hidden &&
                    webview_frame_onscreen(box)) {
                    return box.webView;
                }
            }
        }
    }
    return nil;
}

static void perform_smart_back_main(void) {
    WKWebView *wv = top_visible_webview_main();
    if (wv && wv.canGoBack) {
        [wv goBack];
        return;
    }
    hapsim_win_post_event(HAPSIM_EV_BACK, 0, 0, 0);
}

static HapsimWebViewBox *hit_test_webview_main(float dev_x, float dev_y, float *out_u, float *out_v) {
    if (g_headless || !g_webviews || g_webviews.count == 0) return nil;
    pthread_mutex_lock(&g_fb_lock);
    float dw = (float)(g_dev_w > 0 ? g_dev_w : 1080);
    float dh = (float)(g_dev_h > 0 ? g_dev_h : 2340);
    pthread_mutex_unlock(&g_fb_lock);

    // Build candidate list in visual top-to-bottom z-order (reverse subview order)
    NSMutableArray<HapsimWebViewBox *> *ordered = [NSMutableArray array];
    if (g_sim_view) {
        for (NSView *sv in [g_sim_view.subviews reverseObjectEnumerator]) {
            if (![sv isKindOfClass:[WKWebView class]]) continue;
            for (HapsimWebViewBox *box in g_webviews.allValues) {
                if (box.webView == (WKWebView *)sv) {
                    [ordered addObject:box];
                    break;
                }
            }
        }
    }
    // Fallback for any boxes not yet matched
    for (HapsimWebViewBox *box in g_webviews.allValues) {
        if (![ordered containsObject:box]) {
            [ordered addObject:box];
        }
    }

    for (HapsimWebViewBox *box in ordered) {
        if (!box || !box.webView || !box.visible || box.webView.hidden) continue;
        if (!webview_frame_onscreen(box)) continue;
        float ow = (box.origW > 1.0f) ? box.origW : dw;
        float oh = (box.origH > 1.0f) ? box.origH : dh;
        float fx = (dw > 1.0f) ? (dev_x * ow / dw) : dev_x;
        float fy = (dh > 1.0f) ? (dev_y * oh / dh) : dev_y;
        if (fx >= box.devX && fx <= (box.devX + box.devW) &&
            fy >= box.devY && fy <= (box.devY + box.devH) &&
            box.devW >= 4.0f && box.devH >= 4.0f) {
            if (out_u) *out_u = fminf(1.0f, fmaxf(0.0f, (fx - box.devX) / box.devW));
            if (out_v) *out_v = fminf(1.0f, fmaxf(0.0f, (fy - box.devY) / box.devH));
            return box;
        }
    }
    return nil;
}

static void dispatch_fallback_nsevent_click_main(WKWebView *wv, float u, float v) {
    if (!wv || !wv.window) return;
    NSRect b = wv.bounds;
    NSPoint localPt = NSMakePoint((CGFloat)u * b.size.width, (CGFloat)v * b.size.height);
    if (!wv.isFlipped) {
        localPt.y = b.size.height - localPt.y;
    }
    NSPoint winPt = [wv convertPoint:localPt toView:nil];
    NSView *hit = [wv hitTest:[wv convertPoint:localPt toView:wv.superview]];
    if (!hit) hit = wv;
    NSTimeInterval ts = NSProcessInfo.processInfo.systemUptime;
    NSEvent *downEv = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown
                                         location:winPt
                                    modifierFlags:0
                                        timestamp:ts
                                     windowNumber:wv.window.windowNumber
                                          context:nil
                                      eventNumber:0
                                       clickCount:1
                                         pressure:1.0f];
    NSEvent *upEv = [NSEvent mouseEventWithType:NSEventTypeLeftMouseUp
                                       location:winPt
                                  modifierFlags:0
                                      timestamp:ts + 0.025
                                   windowNumber:wv.window.windowNumber
                                        context:nil
                                    eventNumber:0
                                     clickCount:1
                                       pressure:0.0f];
    if (downEv) [hit mouseDown:downEv];
    if (upEv) [hit mouseUp:upEv];
}

int hapsim_win_webview_tap(float dev_x, float dev_y) {
    if (g_headless) return 1;
    __block int rc = 1;
    void (^work)(void) = ^{
        float u = 0.0f, v = 0.0f;
        HapsimWebViewBox *box = hit_test_webview_main(dev_x, dev_y, &u, &v);
        if (!box || !box.webView) {
            rc = 1;
            return;
        }
        rc = 0;
        WKWebView *wv = box.webView;
        NSString *js = [NSString stringWithFormat:
            @"(function(u,v){"
             "var doc=document,win=window;"
             "var cx=Math.max(0,Math.min((win.innerWidth||1)-1,u*(win.innerWidth||1)));"
             "var cy=Math.max(0,Math.min((win.innerHeight||1)-1,v*(win.innerHeight||1)));"
             "var el=doc.elementFromPoint(cx,cy);"
             "var depth=0;"
             "while(el&&el.tagName==='IFRAME'&&depth<4){"
             "  try{"
             "    var idoc=el.contentDocument,iwin=el.contentWindow;"
             "    if(!idoc||!iwin) break;"
             "    var r=el.getBoundingClientRect();"
             "    cx=cx-r.left; cy=cy-r.top;"
             "    var inner=idoc.elementFromPoint(cx,cy);"
             "    if(!inner) break;"
             "    doc=idoc; win=iwin; el=inner; depth++;"
             "  }catch(e){ return 'cross-origin-iframe'; }"
             "}"
             "if(el&&typeof win.__hapsimResolveDeepTarget==='function'){"
             "  el=win.__hapsimResolveDeepTarget(el,cx,cy,null);"
             "}"
             "if(!el) return 'no-element';"
             "var common={bubbles:true,cancelable:true,composed:true,view:win,"
             "  clientX:cx,clientY:cy,pageX:cx+(win.scrollX||0),pageY:cy+(win.scrollY||0),screenX:cx,screenY:cy,button:0,buttons:1};"
             "try{ if(typeof win.PointerEvent==='function'){"
             "  el.dispatchEvent(new win.PointerEvent('pointerdown',Object.assign({pointerId:1,pointerType:'touch',isPrimary:true},common)));"
             "} }catch(_){}"
             "try{"
             "  if(typeof win.__hapsimFireTouch==='function'){"
             "    win.__hapsimFireTouch('touchstart',el,common,true);"
             "  }else if(typeof win.Touch==='function'&&typeof win.TouchEvent==='function'){"
             "    var t=new win.Touch({identifier:1,target:el,clientX:cx,clientY:cy,pageX:cx+win.scrollX,pageY:cy+win.scrollY,radiusX:4,radiusY:4,force:1});"
             "    el.dispatchEvent(new win.TouchEvent('touchstart',{bubbles:true,cancelable:true,composed:true,touches:[t],targetTouches:[t],changedTouches:[t]}));"
             "  }"
             "}catch(_){}"
             "try{ el.dispatchEvent(new win.MouseEvent('mousedown',common)); }catch(_){}"
             "try{ if(typeof el.focus==='function') el.focus(); }catch(_){}"
             "var up=Object.assign({},common,{buttons:0});"
             "try{"
             "  if(typeof win.__hapsimFireTouch==='function'){"
             "    win.__hapsimFireTouch('touchend',el,up,false);"
             "  }else if(typeof win.Touch==='function'&&typeof win.TouchEvent==='function'){"
             "    var t2=new win.Touch({identifier:1,target:el,clientX:cx,clientY:cy,pageX:cx+win.scrollX,pageY:cy+win.scrollY,radiusX:4,radiusY:4,force:0});"
             "    el.dispatchEvent(new win.TouchEvent('touchend',{bubbles:true,cancelable:true,composed:true,touches:[],targetTouches:[],changedTouches:[t2]}));"
             "  }"
             "}catch(_){}"
             "try{ if(typeof win.PointerEvent==='function'){"
             "  el.dispatchEvent(new win.PointerEvent('pointerup',Object.assign({pointerId:1,pointerType:'touch',isPrimary:true},up)));"
             "} }catch(_){}"
             "try{ el.dispatchEvent(new win.MouseEvent('mouseup',up)); }catch(_){}"
             "var target=el;"
             "if(typeof target.click!=='function'&&target.closest){"
             "  target=target.closest('a,button,label,input,[role=button]')||target;"
             "}"
             "if(typeof target.click==='function'){ target.click(); }"
             "else{ try{ el.dispatchEvent(new win.MouseEvent('click',up)); }catch(_){} }"
             "return 'ok:'+(el.tagName||'')+(el.id?('#'+el.id):'')+':'+String(el.innerText||el.value||'').trim().slice(0,24);"
             "})(%.6f,%.6f);",
            (double)u, (double)v];
        int32_t hitId = box.webId;
        [wv evaluateJavaScript:js completionHandler:^(id res, NSError *err) {
            NSString *rstr = (!err && [res isKindOfClass:[NSString class]]) ? (NSString *)res : (err.localizedDescription ?: @"");
            fprintf(stderr, "[hapsim-window] webview_tap webId=%d dev=(%.1f,%.1f) uv=(%.3f,%.3f) -> %s\n",
                    hitId, dev_x, dev_y, u, v, rstr.UTF8String);
            if (!err && [res isKindOfClass:[NSString class]] &&
                [(NSString *)res isEqualToString:@"cross-origin-iframe"]) {
                dispatch_fallback_nsevent_click_main(wv, u, v);
            }
        }];
    };

    if ([NSThread isMainThread]) {
        work();
    } else {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_main_queue(), ^{
            work();
            dispatch_semaphore_signal(sem);
        });
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(300 * NSEC_PER_MSEC)));
    }
    return rc;
}

int hapsim_win_webview_swipe(float x1, float y1, float x2, float y2) {
    if (g_headless) return 1;
    __block int rc = 1;
    void (^work)(void) = ^{
        float u1 = 0.0f, v1 = 0.0f;
        HapsimWebViewBox *box = hit_test_webview_main(x1, y1, &u1, &v1);
        if (!box || !box.webView) {
            rc = 1;
            return;
        }
        rc = 0;
        pthread_mutex_lock(&g_fb_lock);
        float dw = (float)(g_dev_w > 0 ? g_dev_w : 1080);
        float dh = (float)(g_dev_h > 0 ? g_dev_h : 2340);
        pthread_mutex_unlock(&g_fb_lock);
        float ow = (box.origW > 1.0f) ? box.origW : dw;
        float oh = (box.origH > 1.0f) ? box.origH : dh;
        float fx2 = (dw > 1.0f) ? (x2 * ow / dw) : x2;
        float fy2 = (dh > 1.0f) ? (y2 * oh / dh) : y2;
        float u2 = (fx2 - box.devX) / fmaxf(1.0f, box.devW);
        float v2 = (fy2 - box.devY) / fmaxf(1.0f, box.devH);
        // Finger drags up (v2 < v1) -> page scrolls down (positive scrollDeltaY)
        float du = u1 - u2;
        float dv = v1 - v2;
        BOOL horizontalDrag = (fabsf(x2 - x1) > fabsf(y2 - y1) * 1.4f && fabsf(x2 - x1) > 24.0f);
        NSString *js = [NSString stringWithFormat:
            @"(function(u1,v1,u2,v2,du,dv,isHoriz){"
             "var win=window, doc=document;"
             "var x1=Math.max(0,Math.min((win.innerWidth||1)-1,u1*(win.innerWidth||1)));"
             "var y1=Math.max(0,Math.min((win.innerHeight||1)-1,v1*(win.innerHeight||1)));"
             "var x2=Math.max(0,Math.min((win.innerWidth||1)-1,u2*(win.innerWidth||1)));"
             "var y2=Math.max(0,Math.min((win.innerHeight||1)-1,v2*(win.innerHeight||1)));"
             "var el=doc.elementFromPoint(x1,y1);"
             "var depth=0;"
             "while(el&&el.tagName==='IFRAME'&&depth<4){"
             "  try{"
             "    var idoc=el.contentDocument, iwin=el.contentWindow;"
             "    if(!idoc||!iwin) break;"
             "    var r=el.getBoundingClientRect();"
             "    x1-=r.left; y1-=r.top; x2-=r.left; y2-=r.top;"
             "    var inner=idoc.elementFromPoint(x1,y1);"
             "    if(!inner) break;"
             "    doc=idoc; win=iwin; el=inner; depth++;"
             "  }catch(e){ break; }"
             "}"
             "var isSlider=isHoriz;"
             "for(var p=el,k=0;p&&k<4&&!isSlider;p=p.parentElement,k++){"
             "  var sig=String((p.id||'')+' '+(p.className||'')).toLowerCase();"
             "  if(/slide|slider|nc_iconfont|btn_slide|captcha|drag|verify/.test(sig)) isSlider=true;"
             "}"
             "if(isSlider && el){"
             "  function mkTL(a){ a.item=function(i){return a[i]||null;}; return a; }"
             "  function fireAll(phase, cx, cy){"
             "    var active=(phase!=='end');"
             "    var t={identifier:1,target:el,clientX:cx,clientY:cy,pageX:cx+(win.scrollX||0),pageY:cy+(win.scrollY||0),screenX:cx,screenY:cy,radiusX:12,radiusY:12,force:active?1:0};"
             "    if(typeof win.Touch==='function'){ try{ t=new win.Touch(t); }catch(_){} }"
             "    var tl=active?mkTL([t]):mkTL([]), cl=mkTL([t]);"
             "    var tt=phase==='start'?'touchstart':(phase==='move'?'touchmove':'touchend');"
             "    var mt=phase==='start'?'mousedown':(phase==='move'?'mousemove':'mouseup');"
             "    var pt=phase==='start'?'pointerdown':(phase==='move'?'pointermove':'pointerup');"
             "    var mopt={bubbles:true,cancelable:true,composed:true,view:win,clientX:cx,clientY:cy,screenX:cx,screenY:cy,button:0,buttons:active?1:0};"
             "    try{ if(typeof win.PointerEvent==='function') el.dispatchEvent(new win.PointerEvent(pt,Object.assign({pointerId:1,pointerType:'touch',isPrimary:true},mopt))); }catch(_){}"
             "    try{"
             "      var tev=typeof win.TouchEvent==='function'?new win.TouchEvent(tt,{bubbles:true,cancelable:true,composed:true,view:win,touches:tl,targetTouches:tl,changedTouches:cl}):null;"
             "      if(!tev){ tev=new Event(tt,{bubbles:true,cancelable:true,composed:true}); Object.defineProperty(tev,'touches',{value:tl}); Object.defineProperty(tev,'targetTouches',{value:tl}); Object.defineProperty(tev,'changedTouches',{value:cl}); }"
             "      el.dispatchEvent(tev);"
             "    }catch(_){}"
             "    try{ el.dispatchEvent(new win.MouseEvent(mt,mopt)); }catch(_){}"
             "  }"
             "  fireAll('start', x1, y1);"
             "  var steps=8, idx=1;"
             "  function step(){"
             "    var f=idx/steps;"
             "    var cx=x1+(x2-x1)*f, cy=y1+(y2-y1)*f;"
             "    if(idx<steps){ fireAll('move', cx, cy); idx++; setTimeout(step, 10); }"
             "    else { fireAll('move', x2, y2); fireAll('end', x2, y2); }"
             "  }"
             "  setTimeout(step, 10);"
             "  return 'slider';"
             "}"
             "var dx=du*(win.innerWidth||1), dy=dv*(win.innerHeight||1);"
             "var sc=el;"
             "while(sc&&sc!==doc.body&&sc!==doc.documentElement){"
             "  var st=win.getComputedStyle(sc);"
             "  if((sc.scrollHeight>sc.clientHeight+2&&(st.overflowY==='auto'||st.overflowY==='scroll'))||"
             "     (sc.scrollWidth>sc.clientWidth+2&&(st.overflowX==='auto'||st.overflowX==='scroll'))){"
             "    sc.scrollBy(dx,dy); return 'el';"
             "  }"
             "  sc=sc.parentElement;"
             "}"
             "win.scrollBy(dx,dy); return 'win';"
             "})(%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%s);",
            (double)u1, (double)v1, (double)u2, (double)v2, (double)du, (double)dv,
            horizontalDrag ? "true" : "false"];
        [box.webView evaluateJavaScript:js completionHandler:nil];
    };

    if ([NSThread isMainThread]) {
        work();
    } else {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_main_queue(), ^{
            work();
            dispatch_semaphore_signal(sem);
        });
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(300 * NSEC_PER_MSEC)));
    }
    return rc;
}

int hapsim_win_webview_navigate(int32_t web_id, const char *action) {
    if (!action || !*action) return -1;
    // Support hit-tested tap/swipe routing via existing navigate IPC channel:
    //   "tap:<dev_x>,<dev_y>" / "swipe:<x1>,<y1>,<x2>,<y2>"
    // Returns 0 if an active visible WKWebView handled the input, 1 if no WebView was hit.
    if (strncmp(action, "tap:", 4) == 0) {
        float dx = 0.0f, dy = 0.0f;
        if (sscanf(action + 4, "%f,%f", &dx, &dy) == 2) {
            return hapsim_win_webview_tap(dx, dy);
        }
        return -1;
    }
    if (strncmp(action, "swipe:", 6) == 0) {
        float x1 = 0.0f, y1 = 0.0f, x2 = 0.0f, y2 = 0.0f;
        if (sscanf(action + 6, "%f,%f,%f,%f", &x1, &y1, &x2, &y2) == 4) {
            return hapsim_win_webview_swipe(x1, y1, x2, y2);
        }
        return -1;
    }
    if (web_id <= 0) return -1;
    NSString *act = [NSString stringWithUTF8String:action];
    on_main(^{
        HapsimWebViewBox *box = g_webviews ? g_webviews[@(web_id)] : nil;
        if (!box || !box.webView) return;
        if ([act isEqualToString:@"back"]) {
            if (box.webView.canGoBack) [box.webView goBack];
        } else if ([act isEqualToString:@"forward"]) {
            if (box.webView.canGoForward) [box.webView goForward];
        } else if ([act isEqualToString:@"reload"]) {
            [box.webView reload];
        } else if ([act isEqualToString:@"stop"]) {
            [box.webView stopLoading];
        }
    });
    return 0;
}

int hapsim_win_webview_destroy(int32_t web_id) {
    if (web_id <= 0) return -1;
    on_main(^{
        if (!g_webviews) return;
        HapsimWebViewBox *box = g_webviews[@(web_id)];
        if (box) {
            destroy_one_webview_main(box);
            [g_webviews removeObjectForKey:@(web_id)];
        }
    });
    return 0;
}

static void composite_webviews_into_bgra(uint8_t *bgra, int32_t dev_w, int32_t dev_h) {
    if (!bgra || dev_w <= 0 || dev_h <= 0 || g_headless) return;

    __block NSMutableArray<NSDictionary *> *snaps = [NSMutableArray array];
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block BOOL finished = NO;

    void (^collectBlock)(void) = ^{
        if (!g_webviews || g_webviews.count == 0) {
            finished = YES;
            dispatch_semaphore_signal(sem);
            return;
        }
        // Collect visible WebViews in strict bottom-to-top subview z-order so newer top WebViews
        // always composite above older/exiting WebViews.
        NSMutableArray<HapsimWebViewBox *> *ordered = [NSMutableArray array];
        if (g_sim_view) {
            for (NSView *sv in g_sim_view.subviews) {
                if (![sv isKindOfClass:[WKWebView class]]) continue;
                for (HapsimWebViewBox *box in g_webviews.allValues) {
                    if (box.webView == (WKWebView *)sv) {
                        [ordered addObject:box];
                        break;
                    }
                }
            }
        }
        for (HapsimWebViewBox *box in g_webviews.allValues) {
            if (![ordered containsObject:box]) {
                [ordered addObject:box];
            }
        }
        NSMutableArray<HapsimWebViewBox *> *visibleBoxes = [NSMutableArray array];
        for (HapsimWebViewBox *box in ordered) {
            if (box.visible && box.webView && !box.webView.hidden &&
                box.webView.bounds.size.width >= 2.0 && box.webView.bounds.size.height >= 2.0) {
                [visibleBoxes addObject:box];
            }
        }
        if (visibleBoxes.count == 0) {
            finished = YES;
            dispatch_semaphore_signal(sem);
            return;
        }
        __block NSInteger remaining = (NSInteger)visibleBoxes.count;
        NSUInteger zIdx = 0;
        for (HapsimWebViewBox *box in visibleBoxes) {
            NSUInteger myZ = zIdx++;
            WKSnapshotConfiguration *scfg = [[WKSnapshotConfiguration alloc] init];
            scfg.rect = box.webView.bounds;
            float ow = (box.origW > 1.0f) ? box.origW : (float)dev_w;
            float oh = (box.origH > 1.0f) ? box.origH : (float)dev_h;
            CGFloat dx = (CGFloat)box.devX * (CGFloat)dev_w / (CGFloat)ow;
            CGFloat dy = (CGFloat)box.devY * (CGFloat)dev_h / (CGFloat)oh;
            CGFloat dw = (CGFloat)box.devW * (CGFloat)dev_w / (CGFloat)ow;
            CGFloat dh = (CGFloat)box.devH * (CGFloat)dev_h / (CGFloat)oh;
            if (dw < 2.0) dw = (CGFloat)dev_w;
            if (dh < 2.0) dh = (CGFloat)dev_h;
            scfg.snapshotWidth = @(fmin((CGFloat)dev_w, fmax(64.0, dw)));

            [box.webView takeSnapshotWithConfiguration:scfg completionHandler:^(NSImage *img, NSError *err) {
                if (!err && img) {
                    CGImageRef cg = [img CGImageForProposedRect:NULL context:nil hints:nil];
                    if (cg) {
                        CGImageRetain(cg);
                        [snaps addObject:@{
                            @"z" : @(myZ),
                            @"cg" : [NSValue valueWithPointer:cg],
                            @"rect" : [NSValue valueWithRect:NSMakeRect(dx, dy, dw, dh)],
                        }];
                    }
                }
                remaining--;
                if (remaining <= 0) {
                    finished = YES;
                    dispatch_semaphore_signal(sem);
                }
            }];
        }
    };

    if ([NSThread isMainThread]) {
        collectBlock();
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:0.5];
        while (!finished && [deadline timeIntervalSinceNow] > 0) {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
    } else {
        dispatch_async(dispatch_get_main_queue(), collectBlock);
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.6 * NSEC_PER_SEC)));
    }

    if (snaps.count == 0) return;
    [snaps sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
        return [a[@"z"] compare:b[@"z"]];
    }];

    @autoreleasepool {
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(
            bgra, (size_t)dev_w, (size_t)dev_h, 8, (size_t)dev_w * 4, cs,
            (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst));
        if (ctx) {
            for (NSDictionary *item in snaps) {
                CGImageRef cg = (CGImageRef)[(NSValue *)item[@"cg"] pointerValue];
                NSRect r = [(NSValue *)item[@"rect"] rectValue];
                if (cg) {
                    // CGBitmapContext has bottom-left origin; flip Y from top-left device coords
                    CGRect dst = CGRectMake(r.origin.x, (CGFloat)dev_h - r.origin.y - r.size.height, r.size.width, r.size.height);
                    CGContextDrawImage(ctx, dst, cg);
                    CGImageRelease(cg);
                }
            }
            CGContextRelease(ctx);
        } else {
            for (NSDictionary *item in snaps) {
                CGImageRef cg = (CGImageRef)[(NSValue *)item[@"cg"] pointerValue];
                if (cg) CGImageRelease(cg);
            }
        }
        CGColorSpaceRelease(cs);
    }
}
