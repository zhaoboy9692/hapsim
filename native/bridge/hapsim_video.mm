// hapsim_video.mm - RenderService CPU Skia 原位 XComponent 真视频帧渲染引擎
//
// 核心原理（零 __TEXT 代码页修改，纯标准 Mach-O __DATA,__interpose + 公开符号）：
// 1. 节点绑定（JS XComponent.create() -> C++ hapsim_video.bindCurrentNode(surfaceId)）：
//    通过 libace_compatible.dylib 公开导出符号：
//      ViewStackProcessor::GetInstance() -> GetMainFrameNode()
//      -> ComponentSnapshot::GetRsNode(RefPtr<FrameNode>) -> RSNode::id_ (+0x330)
//    获取当前 ArkUI 占位节点的真实 uint64_t RSNodeId，并与 surfaceId 双向绑定，
//    同时调用 libhapsim_elf.dylib 的 ohos_video_register_surface(surfaceId, w, h) 同步视口尺寸。
// 2. 跨库渲染钩子（librender_service_client -> librender_service_base 跨 dylib stub）：
//    使用标准 __DATA,__interpose 拦截三个跨库公开符号：
//      - RSPaintFilterCanvas::SaveAllStatus(SaveType)
//      - RSRenderNode::ApplyAlphaAndBoundsGeometry(RSPaintFilterCanvas&)
//      - RSPaintFilterCanvas::RestoreStatus(const SaveStatus&)
//    在 XComponent 节点的变换/透明度/圆角裁剪/自身背景色已 apply 之后、子节点与后续兄弟节点
//    （点赞/评论/标题/底栏）绘制之前，从 RSRenderNode::id_ (+0x1a0) 命中绑定表，读取实时
//    boundsGeo (+0xfa0 -> width +0x14, height +0x18)，使用 lib2d_graphics.dylib 公开导出的
//    Drawing::Bitmap::InstallPixels + Drawing::Image::BuildFromBitmap + CoreCanvas::DrawImageRect
//    将最新 RGBA8888 视频帧按 cover/contain/fill 精确画到当前 RSPaintFilterCanvas！
//    - 视频天然位于 XComponent 原生 z-order 图层，点赞/评论/标题/底栏 100% 叠在视频上方；
//    - Swiper 上下滑动切视频时，Canvas 矩阵变换与裁剪自动跟手，零错位零残影；
//    - Mac 窗口 / shot / serve 三端天然 100% 一致。
// 3. 帧提交总线与高帧率刷新驱动：
//    - 自动向 libhapsim_elf.dylib 注册 ohos_video_set_frame_callback，无缝承接 OH_NativeWindow
//      FlushBuffer（CPU 软解）与 ANGLE Metal EGL/GLESv3 eglSwapBuffers（GPU 渲染）实时视频帧；
//    - 同步导出 C API hapsim_video_submit_frame(...) 及内置 NAPI 模块 hapsim_video 供 JS/AVPlayer 使用；
//    - 收到新帧后以 <=60fps 节流调用公开导出单例 RSRTRefreshCallback::Instance().ExecuteRefresh()
//      唤醒 RSRenderThread::RequestNextVSync()，即使无触控操作也能持续流畅播放视频。

#import <Foundation/Foundation.h>

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "../elf/ohos_elf.h"

#define HAPSIM_VIDEO_INTERPOSE(replacement, replacee)                                  \
  __attribute__((used)) static struct {                                                \
    const void *rep;                                                                   \
    const void *orig;                                                                  \
  } _hapsim_video_interpose_##replacement __attribute__((section("__DATA,__interpose"))) = { \
      (const void *)(replacement), (const void *)(replacee)                            \
  }

// ============================================================================
// 1. OpenHarmony Runtime / RenderService / 2D Graphics 公开导出符号声明
// ============================================================================
namespace {

struct AceRefPtrRaw {
  void *ptr;
  AceRefPtrRaw() : ptr(nullptr) {}
  explicit AceRefPtrRaw(void *p) : ptr(p) {}
  AceRefPtrRaw(const AceRefPtrRaw &o) : ptr(o.ptr) {}
  ~AceRefPtrRaw() {}
};

// RSPaintFilterCanvas::SaveStatus: 12 字节平凡 POD，ARM64 AAPCS64 通过 x0+x1 返回
struct RsSaveStatus {
  uint32_t canvas_save_count;
  uint32_t alpha_save_count;
  uint32_t env_save_count;
};
static_assert(sizeof(RsSaveStatus) == 12, "RsSaveStatus must be 12 bytes");

// OHOS::Rosen::Drawing::RectF (16 bytes: left, top, right, bottom)
struct DrawingRectF {
  float left;
  float top;
  float right;
  float bottom;
};
static_assert(sizeof(DrawingRectF) == 16, "DrawingRectF must be 16 bytes");

// OHOS::Rosen::Drawing::ImageInfo (32 bytes, 实锤自 SkiaImageInfo::ConvertToSkImageInfo 0x1f38c)
// ColorType: 4 = RGBA_8888 (SkColorType 4), 5 = BGRA_8888 (SkColorType 6)
// AlphaType: 1 = OPAQUE, 2 = PREMUL, 3 = UNPREMUL
struct DrawingImageInfo {
  int32_t width;
  int32_t height;
  uint32_t color_type;
  uint32_t alpha_type;
  void *color_space_ptr;
  void *color_space_ctrl;
};
static_assert(sizeof(DrawingImageInfo) == 32, "DrawingImageInfo must be 32 bytes");

// OHOS::Rosen::Drawing::SamplingOptions (20 bytes, 实锤自 SkiaCanvas::DrawImageRect 0x23800)
struct DrawingSamplingOptions {
  uint8_t use_cubic;
  uint8_t pad[3];
  int32_t filter_mode;   // 0 = NEAREST, 1 = LINEAR
  int32_t mipmap_mode;   // 0 = NONE
  float cubic_b;
  float cubic_c;
};
static_assert(sizeof(DrawingSamplingOptions) == 20, "DrawingSamplingOptions must be 20 bytes");

// OHOS::Rosen::Drawing::Bitmap & Image 对象存储体（反汇编实锤均为 24 字节: vptr + shared_ptr<Impl>）
struct alignas(8) DrawingBitmapStorage {
  uint8_t raw[24];
};
struct alignas(8) DrawingImageStorage {
  uint8_t raw[24];
};

// OHOS::MMI::PointerEvent / KeyEvent 实锤布局（反汇编自 Previewer MouseInputImpl::DispatchOsTouchEvent
// 0x100033350 与 KeyInputImpl::DispatchOsKeyEvent 0x100032ad4）
static constexpr size_t kMmiPointerIdOffset = 0x00;       // int32_t id
static constexpr size_t kMmiPointerXOffset = 0x04;        // float x
static constexpr size_t kMmiPointerYOffset = 0x08;        // float y
static constexpr size_t kMmiPointerTypeOffset = 0x28;     // uint64_t TouchType (0=DOWN,1=UP,2=MOVE,3=CANCEL)
static constexpr size_t kMmiPointerTimeOffset = 0x38;     // int64_t monotonic ns
static constexpr size_t kMmiKeyCodeOffset = 0x00;         // int32_t KeyCode
static constexpr size_t kMmiKeyActionOffset = 0x10;       // int32_t KeyAction (0=UNKNOWN,1=CANCEL,2=DOWN,3=UP)
static constexpr size_t kMmiKeyTimeOffset = 0x38;         // int64_t monotonic ns

// RSProperties / RSRenderNode / RSNode 偏移（运行时从公开函数机器码自动探测，零版本硬编码）
static size_t g_rs_node_id_offset = 0x330;               // RSNode::RSNode: str x22, [x19, #imm]
static size_t g_rs_render_node_id_offset = 0x178;        // RSRenderNode::RSRenderNode: str x21, [x19, #imm]
static size_t g_rs_render_node_bounds_geo_offset = 0xfd8; // ApplyAlphaAndBoundsGeometry: ldr x0, [x0, #imm]
static size_t g_rs_render_node_props_offset = 0xed8;     // ApplyAlphaAndBoundsGeometry: add x20, x20, #imm
static size_t g_rs_props_bg_color_offset = 0x538;        // RSProperties::SetBackgroundColor: ldr x9, [x19, #imm]
static size_t g_rs_props_has_deco_offset = 0x550;        // RSProperties::SetBackgroundColor: ldrb w8, [x0, #imm] (optional<Decoration>)
static constexpr size_t kBoundsGeoWidthOffset = 0x14;    // RSProperties::GetBoundsSize: ldur d0, [x9, #0x14]
static constexpr size_t kBoundsGeoHeightOffset = 0x18;
static pthread_once_t g_rs_offsets_once = PTHREAD_ONCE_INIT;

static bool decode_arm64_ldr_str_uimm64(uint32_t insn, uint32_t opcode_mask, uint32_t opcode_val,
                                        uint32_t expected_rt, uint32_t expected_rn, size_t &out_off) {
  if ((insn & opcode_mask) != opcode_val) return false;
  uint32_t rt = insn & 0x1Fu;
  uint32_t rn = (insn >> 5) & 0x1Fu;
  if (rt != expected_rt || rn != expected_rn) return false;
  uint32_t imm12 = (insn >> 10) & 0xFFFu;
  out_off = static_cast<size_t>(imm12) * 8u;
  return true;
}

static void detect_rs_offsets_impl() {
  // 1) RSNode::id_: scan RSNode::RSNode(bool, uint64_t, ...) for `str x22, [x19, #imm]`
  void *sym_rsnode_ctor = dlsym(RTLD_DEFAULT,
      "_ZN4OHOS5Rosen6RSNodeC2EbybNSt3__110shared_ptrINS0_11RSUIContextEEEb");
  if (sym_rsnode_ctor) {
    const uint32_t *code = reinterpret_cast<const uint32_t *>(sym_rsnode_ctor);
    for (int i = 0; i < 64; i++) {
      size_t off = 0;
      if (decode_arm64_ldr_str_uimm64(code[i], 0xFFC00000u, 0xF9000000u, 22, 19, off) &&
          off >= 0x100 && off <= 0x800) {
        g_rs_node_id_offset = off;
        break;
      }
    }
  }
  // 2) RSRenderNode::id_: scan RSRenderNode::RSRenderNode(uint64_t, ...) for `str x21, [x19, #imm]`
  void *sym_rnode_ctor = dlsym(RTLD_DEFAULT,
      "_ZN4OHOS5Rosen12RSRenderNodeC2EyRKNSt3__18weak_ptrINS0_9RSContextEEEb");
  if (sym_rnode_ctor) {
    const uint32_t *code = reinterpret_cast<const uint32_t *>(sym_rnode_ctor);
    for (int i = 0; i < 96; i++) {
      size_t off = 0;
      if (decode_arm64_ldr_str_uimm64(code[i], 0xFFC00000u, 0xF9000000u, 21, 19, off) &&
          off >= 0x80 && off <= 0x400) {
        g_rs_render_node_id_offset = off;
        break;
      }
    }
  }
  // 3) RSRenderNode::boundsGeo_ & renderProperties_: scan ApplyAlphaAndBoundsGeometry
  void *sym_apply = dlsym(RTLD_DEFAULT,
      "_ZN4OHOS5Rosen12RSRenderNode27ApplyAlphaAndBoundsGeometryERNS0_19RSPaintFilterCanvasE");
  if (sym_apply) {
    const uint32_t *code = reinterpret_cast<const uint32_t *>(sym_apply);
    for (int i = 0; i < 24; i++) {
      size_t off = 0;
      if (decode_arm64_ldr_str_uimm64(code[i], 0xFFC00000u, 0xF9400000u, 0, 0, off) &&
          off >= 0x800 && off <= 0x2000) {
        g_rs_render_node_bounds_geo_offset = off;
        break;
      }
    }
    // `add x20, x20, #imm` (64-bit ADD immediate, sh=0, Rn=20, Rd=20)
    for (int i = 0; i < 40; i++) {
      uint32_t insn = code[i];
      if ((insn & 0xFFC003FFu) == 0x91000294u) {
        size_t off = static_cast<size_t>((insn >> 10) & 0xFFFu);
        if (off >= 0x400 && off <= 0x1800) {
          g_rs_render_node_props_offset = off;
          break;
        }
      }
    }
  }
  // 4) RSProperties::bgColor_ & optional<Decoration>::has_value_: scan SetBackgroundColor
  void *sym_setbg = dlsym(RTLD_DEFAULT,
      "_ZN4OHOS5Rosen12RSProperties18SetBackgroundColorENS0_7RSColorE");
  if (sym_setbg) {
    const uint32_t *code = reinterpret_cast<const uint32_t *>(sym_setbg);
    for (int i = 0; i < 32; i++) {
      uint32_t insn = code[i];
      // `ldrb w8, [x0, #imm]`
      if ((insn & 0xFFC003FFu) == 0x39400008u) {
        size_t off = static_cast<size_t>((insn >> 10) & 0xFFFu);
        if (off >= 0x100 && off <= 0x1000) {
          g_rs_props_has_deco_offset = off;
        }
      }
      size_t off = 0;
      if (decode_arm64_ldr_str_uimm64(insn, 0xFFC00000u, 0xF9400000u, 9, 19, off) &&
          off >= 0x100 && off <= 0x1000) {
        g_rs_props_bg_color_offset = off;
        break;
      }
    }
  }
  fprintf(stderr,
          "[hapsim-video] detected RenderService offsets: RSNode::id=+0x%zx RSRenderNode::id=+0x%zx boundsGeo=+0x%zx props=+0x%zx bgColor=+0x%zx hasDeco=+0x%zx\n",
          g_rs_node_id_offset, g_rs_render_node_id_offset, g_rs_render_node_bounds_geo_offset,
          g_rs_render_node_props_offset, g_rs_props_bg_color_offset, g_rs_props_has_deco_offset);
}

static inline void ensure_rs_offsets_detected() {
  pthread_once(&g_rs_offsets_once, detect_rs_offsets_impl);
}

static constexpr uint32_t kDrawingColorTypeRgba8888 = 4;
static constexpr uint32_t kDrawingAlphaTypeOpaque = 1;
static constexpr uint32_t kDrawingAlphaTypePremul = 2;
static constexpr int32_t kDrawingClipOpIntersect = 1;
static constexpr int32_t kDrawingSrcRectConstraintFast = 1;

}  // namespace

// OHOS::Rosen::Drawing::Matrix 对象存储体（外部链接，24 字节: vptr + shared_ptr<MatrixImpl>）
struct alignas(8) HapsimDrawingMatrixStorage {
  uint8_t raw[24];
  HapsimDrawingMatrixStorage() { memset(raw, 0, sizeof(raw)); }
  ~HapsimDrawingMatrixStorage() {
    void **vptr = *reinterpret_cast<void ***>(raw);
    if (vptr && vptr[0]) {
      using DtorFn = void (*)(void *);
      reinterpret_cast<DtorFn>(vptr[0])(raw);
    }
  }
  HapsimDrawingMatrixStorage(const HapsimDrawingMatrixStorage &) = delete;
  HapsimDrawingMatrixStorage &operator=(const HapsimDrawingMatrixStorage &) = delete;
};
static_assert(sizeof(HapsimDrawingMatrixStorage) == 24, "HapsimDrawingMatrixStorage must be 24 bytes");
static_assert(!std::is_trivially_destructible<HapsimDrawingMatrixStorage>::value,
              "HapsimDrawingMatrixStorage must be non-trivially destructible for ARM64 x8 sret ABI");

extern "C" {
int hapsim_video_bind_rs_node(uint64_t surface_id, uint64_t rs_node_id,
                              int32_t width, int32_t height);
void hapsim_video_unbind_surface(uint64_t surface_id);
int hapsim_video_submit_frame(uint64_t surface_id, const uint8_t *rgba,
                              int32_t width, int32_t height, int32_t stride,
                              int64_t timestamp_ns);
int hapsim_video_dispatch_touch(uint64_t surface_id, int32_t type, float x, float y,
                                float screen_x, float screen_y, int32_t pointer_id,
                                int64_t timestamp_ns);
int hapsim_video_dispatch_key(uint64_t surface_id, int32_t action, int32_t code,
                              int64_t timestamp_ns);
void *hapsim_bridge_find_or_load_elf_napi_reg(const char *library_name);

// libace_compatible.dylib
void *ace_view_stack_get_instance(void)
    asm("__ZN4OHOS3Ace2NG18ViewStackProcessor11GetInstanceEv");
void *ace_view_stack_get_main_frame_node(const void *stack)
    asm("__ZNK4OHOS3Ace2NG18ViewStackProcessor16GetMainFrameNodeEv");

// librender_service_base.dylib
void rs_render_node_apply_alpha_and_bounds_geometry(void *render_node, void *canvas)
    asm("__ZN4OHOS5Rosen12RSRenderNode27ApplyAlphaAndBoundsGeometryERNS0_19RSPaintFilterCanvasE");
RsSaveStatus rs_paint_filter_canvas_save_all_status(void *canvas, int32_t save_type)
    asm("__ZN4OHOS5Rosen19RSPaintFilterCanvas13SaveAllStatusENS1_8SaveTypeE");
void rs_paint_filter_canvas_restore_status(void *canvas, const RsSaveStatus *status)
    asm("__ZN4OHOS5Rosen19RSPaintFilterCanvas13RestoreStatusERKNS1_10SaveStatusE");
void *rs_rt_refresh_callback_instance(void)
    asm("__ZN4OHOS5Rosen19RSRTRefreshCallback8InstanceEv");
void rs_rt_refresh_callback_execute_refresh(void *instance)
    asm("__ZN4OHOS5Rosen19RSRTRefreshCallback14ExecuteRefreshEv");
void rs_render_node_set_dirty(void *render_node, bool force_add_to_active_list)
    asm("__ZN4OHOS5Rosen12RSRenderNode8SetDirtyEb");
void *rs_transaction_proxy_get_instance(void)
    asm("__ZN4OHOS5Rosen18RSTransactionProxy11GetInstanceEv");
void rs_transaction_proxy_flush_implicit(void *proxy, uint64_t timestamp, const std::string *ability_name,
                                         bool vsync, uint64_t command_id)
    asm("__ZN4OHOS5Rosen18RSTransactionProxy24FlushImplicitTransactionEyRKNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEEby");
// librender_service_client.dylib
void rs_node_set_alpha(void *rs_node, float alpha)
    asm("__ZN4OHOS5Rosen6RSNode8SetAlphaEf");
void rs_canvas_save(void *canvas)
    asm("__ZN4OHOS5Rosen23RSPaintFilterCanvasBase4SaveEv");
void rs_canvas_restore(void *canvas)
    asm("__ZN4OHOS5Rosen23RSPaintFilterCanvasBase7RestoreEv");
void rs_canvas_clip_rect(void *canvas, const DrawingRectF *rect, int32_t clip_op, bool do_aa)
    asm("__ZN4OHOS5Rosen23RSPaintFilterCanvasBase8ClipRectERKNS0_7Drawing5RectFENS2_6ClipOpEb");
void rs_canvas_draw_image_rect5(void *canvas, const DrawingImageStorage *image,
                                const DrawingRectF *src, const DrawingRectF *dst,
                                const DrawingSamplingOptions *sampling, int32_t constraint)
    asm("__ZN4OHOS5Rosen23RSPaintFilterCanvasBase13DrawImageRectERKNS0_7Drawing5ImageERKNS2_5RectFES8_RKNS2_15SamplingOptionsENS2_17SrcRectConstraintE");

// lib2d_graphics.dylib
void drawing_bitmap_ctor(DrawingBitmapStorage *self)
    asm("__ZN4OHOS5Rosen7Drawing6BitmapC1Ev");
void drawing_bitmap_dtor(DrawingBitmapStorage *self)
    asm("__ZN4OHOS5Rosen7Drawing6BitmapD1Ev");
bool drawing_bitmap_install_pixels(DrawingBitmapStorage *self, const DrawingImageInfo *info,
                                   void *pixels, size_t row_bytes,
                                   void (*release_proc)(void *, void *), void *context)
    asm("__ZN4OHOS5Rosen7Drawing6Bitmap13InstallPixelsERKNS1_9ImageInfoEPvmPFvS6_S6_ES6_");
void drawing_image_ctor(DrawingImageStorage *self)
    asm("__ZN4OHOS5Rosen7Drawing5ImageC1Ev");
bool drawing_image_build_from_bitmap(DrawingImageStorage *self, const DrawingBitmapStorage *bitmap)
    asm("__ZN4OHOS5Rosen7Drawing5Image15BuildFromBitmapERKNS1_6BitmapE");
float drawing_matrix_get(const HapsimDrawingMatrixStorage *self, int index)
    asm("__ZNK4OHOS5Rosen7Drawing6Matrix3GetEi");

// libpreviewer_window.dylib (窗口指针与按键分发入口，用于向 XComponent / xweb_0 透传触摸与按键)
void window_impl_consume_pointer_event(void *win, const std::shared_ptr<void> *pointer_event)
    asm("__ZN4OHOS5Rosen10WindowImpl19ConsumePointerEventERKNSt3__110shared_ptrINS_3MMI12PointerEventEEE");
void window_impl_consume_key_event(void *win, const std::shared_ptr<void> *key_event)
    asm("__ZN4OHOS5Rosen10WindowImpl15ConsumeKeyEventERKNSt3__110shared_ptrINS_3MMI8KeyEventEEE");
}

// 非 C 链接声明（返回非平凡 C++ 对象，采用 ARM64 x8 间接返回 ABI）
extern HapsimDrawingMatrixStorage rs_canvas_get_total_matrix(const void *canvas)
    asm("__ZNK4OHOS5Rosen23RSPaintFilterCanvasBase14GetTotalMatrixEv");
// 返回 std::shared_ptr<void>，参数为 const RefPtr<FrameNode>&，即指向裸 FrameNode* 的指针
extern std::shared_ptr<void> ace_component_snapshot_get_rs_node(const void *frame_node_ref)
    asm("__ZN4OHOS3Ace2NG17ComponentSnapshot9GetRsNodeERKNS0_6RefPtrINS1_9FrameNodeEEE");

// ============================================================================
// 2. 视频表面状态管理（多路并发安全 + 与 libhapsim_elf.dylib 双向同步）
// ============================================================================
namespace {

static constexpr int32_t kMaxVideoDim = 4096;
static constexpr int kAspectCover = 0;
static constexpr int kAspectContain = 1;
static constexpr int kAspectFill = 2;

struct VideoSurfaceState {
  uint64_t surface_id = 0;
  uint64_t rs_node_id = 0;
  std::weak_ptr<void> weak_rs_node;
  std::atomic<uint32_t> dirty_toggle{0};
  void *native_xcomponent = nullptr;  // 可选由 libhapsim_elf.dylib 创建的 OH_NativeXComponent*
  int aspect_mode = kAspectCover;
  int32_t render_w = 0;
  int32_t render_h = 0;

  // 实时屏幕物理坐标矩形（由 RenderService GetTotalMatrix 自动追踪或 setSurfaceRect 更新）
  float screen_x = 0.0f;
  float screen_y = 0.0f;
  float screen_w = 0.0f;
  float screen_h = 0.0f;
  bool has_screen_rect = false;
  uint64_t last_draw_order = 0;
  uint64_t occluded_frame_id = 0;
  int occluded_streak = 0;
  bool occluded_by_xc = false;
  int64_t occluded_by_arkui_ns = 0;
  int64_t occluded_by_overlay_ns = 0;
  int64_t prev_draw_ns = 0;
  int64_t last_draw_ns = 0;
  float last_alpha = 1.0f;
  int64_t last_js_touch_ns = 0;

  // 双缓冲像素区（frame_mu 保护；渲染时快速拷贝/交换，绝不阻塞解码线程）
  pthread_mutex_t frame_mu = PTHREAD_MUTEX_INITIALIZER;
  std::vector<uint8_t> rgba;
  int32_t frame_w = 0;
  int32_t frame_h = 0;
  int32_t frame_stride = 0;
  uint64_t submit_count = 0;
  uint64_t draw_count = 0;
  uint64_t latest_seq = 0;
  uint64_t last_drawn_seq = 0;
  bool has_alpha = false;
  bool logged_first_draw = false;

  ~VideoSurfaceState() {
    pthread_mutex_destroy(&frame_mu);
  }
};

static pthread_mutex_t g_mgr_mu = PTHREAD_MUTEX_INITIALIZER;
static std::unordered_map<uint64_t, std::shared_ptr<VideoSurfaceState>> g_by_surface;
static std::unordered_map<uint64_t, std::shared_ptr<VideoSurfaceState>> g_by_rs_node;
static std::atomic<uint64_t> g_next_surface_id{100001};
static std::atomic<size_t> g_bound_rs_count{0};
static std::atomic<size_t> g_native_xc_count{0};
static std::atomic<uint64_t> g_total_submitted{0};
static std::atomic<uint64_t> g_total_drawn{0};
static std::atomic<uint64_t> g_draw_order_seq{0};
static std::atomic<uint64_t> g_total_touch_dispatched{0};
static std::atomic<uint64_t> g_total_key_dispatched{0};
static std::atomic<uint64_t> g_captured_touch_surface{0};
static std::atomic<uint64_t> g_focused_xc_surface{0};
static std::atomic<int64_t> g_last_refresh_ns{0};
static std::atomic<bool> g_need_more_refresh{false};

// 可选注册给 hapsim_webview.mm 的矩形、活跃绘制、遮挡与指针事件观察者
typedef void (*HapsimVideoRectObserver)(uint64_t surface_id, float x, float y, float w, float h);
typedef void (*HapsimVideoDrawObserver)(uint64_t surface_id, float x, float y, float w, float h, int64_t now_ns);
typedef void (*HapsimVideoOccludeObserver)(uint64_t surface_id, int64_t now_ns);
typedef bool (*HapsimVideoPointerObserver)(uint64_t surface_id, int32_t type, float local_x,
                                           float local_y, float screen_x, float screen_y);
static HapsimVideoRectObserver g_rect_observer = nullptr;
static HapsimVideoDrawObserver g_draw_observer = nullptr;
static HapsimVideoOccludeObserver g_occlude_observer = nullptr;
static HapsimVideoPointerObserver g_pointer_observer = nullptr;
static std::atomic<int64_t> g_rs_last_activity_ns{0};

// 可选同步给 libhapsim_elf.dylib（由 hapsim_bridge.cpp 在 init_elf_bridge_locked 注入）
static void (*g_elf_register_surface)(uint64_t, int32_t, int32_t) = nullptr;
static void (*g_elf_unregister_surface)(uint64_t) = nullptr;
static void *(*g_elf_xcomponent_create)(const char *, uint64_t, int32_t, int32_t) = nullptr;
static void (*g_elf_xcomponent_resize)(void *, int32_t, int32_t) = nullptr;
static void (*g_elf_xcomponent_destroy)(void *) = nullptr;
static void (*g_elf_xcomponent_set_offset)(void *, double, double) = nullptr;
static void (*g_elf_xcomponent_dispatch_touch)(void *, int32_t, float, float, float, float, int32_t, int64_t) = nullptr;
static void (*g_elf_xcomponent_dispatch_key)(void *, int32_t, int32_t, int64_t) = nullptr;

static int64_t monotonic_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

static pthread_mutex_t g_tx_mu = PTHREAD_MUTEX_INITIALIZER;

static void trigger_render_refresh(const std::shared_ptr<VideoSurfaceState> &st, bool force_now) {
  int64_t now = monotonic_ns();
  int64_t prev = g_last_refresh_ns.load(std::memory_order_relaxed);
  // 节流至 ~60fps (15ms)，避免高频写帧淹没 VSync 队列；同时标记待补刷防止丢失最后一帧
  if (!force_now && (now - prev) < 15000000LL) {
    g_need_more_refresh.store(true, std::memory_order_release);
    return;
  }
  g_last_refresh_ns.store(now, std::memory_order_relaxed);
  g_need_more_refresh.store(false, std::memory_order_release);

  // 通过官方 RSNode::SetAlpha (0.9999f <-> 1.0f，8-bit 下像素零差异) + RSTransactionProxy
  // 发出合法 RS 事务并刷新，自动标脏对应 RSRenderNode 并唤醒 RSRenderThread 绘出下一帧！
  bool flushed = false;
  if (st) {
    std::shared_ptr<void> rs_node = st->weak_rs_node.lock();
    if (rs_node) {
      uint32_t t = st->dirty_toggle.fetch_add(1, std::memory_order_relaxed);
      float a = (t & 1u) ? 1.0f : 0.9999f;
      pthread_mutex_lock(&g_tx_mu);
      rs_node_set_alpha(rs_node.get(), a);
      void *proxy = rs_transaction_proxy_get_instance();
      if (proxy) {
        static const std::string kEmptyAbilityName;
        rs_transaction_proxy_flush_implicit(proxy, static_cast<uint64_t>(now), &kEmptyAbilityName, false, 0);
        flushed = true;
      }
      pthread_mutex_unlock(&g_tx_mu);
    }
  }
  if (!flushed) {
    void *cb = rs_rt_refresh_callback_instance();
    if (cb) {
      rs_rt_refresh_callback_execute_refresh(cb);
    }
  }
}

static std::shared_ptr<VideoSurfaceState> get_or_create_surface_locked(uint64_t surface_id) {
  auto it = g_by_surface.find(surface_id);
  if (it != g_by_surface.end()) return it->second;
  auto st = std::make_shared<VideoSurfaceState>();
  st->surface_id = surface_id;
  g_by_surface[surface_id] = st;
  return st;
}

static std::shared_ptr<VideoSurfaceState> lookup_by_rs_node(uint64_t rs_node_id) {
  if (rs_node_id == 0 || g_bound_rs_count.load(std::memory_order_acquire) == 0) return nullptr;
  pthread_mutex_lock(&g_mgr_mu);
  auto it = g_by_rs_node.find(rs_node_id);
  std::shared_ptr<VideoSurfaceState> res = (it != g_by_rs_node.end()) ? it->second : nullptr;
  pthread_mutex_unlock(&g_mgr_mu);
  return res;
}

static uint64_t parse_surface_id_str(const std::string &s) {
  if (s.empty()) return 0;
  char *endp = nullptr;
  unsigned long long v = strtoull(s.c_str(), &endp, 10);
  if (endp == s.c_str()) return 0;
  return static_cast<uint64_t>(v);
}

// 从当前 RSRenderNode 安全读取实时 bounds 宽高
static bool read_render_node_bounds(const void *render_node, float &out_w, float &out_h) {
  if (!render_node) return false;
  ensure_rs_offsets_detected();
  const void *bounds_geo = *reinterpret_cast<const void *const *>(
      static_cast<const uint8_t *>(render_node) + g_rs_render_node_bounds_geo_offset);
  if (!bounds_geo) return false;
  float w = *reinterpret_cast<const float *>(
      static_cast<const uint8_t *>(bounds_geo) + kBoundsGeoWidthOffset);
  float h = *reinterpret_cast<const float *>(
      static_cast<const uint8_t *>(bounds_geo) + kBoundsGeoHeightOffset);
  if (!isfinite(w) || !isfinite(h) || w <= 0.5f || h <= 0.5f || w > 16384.0f || h > 16384.0f) {
    return false;
  }
  out_w = w;
  out_h = h;
  return true;
}

// 在当前 RSPaintFilterCanvas（已应用该 XComponent 节点的矩阵/透明度/圆角裁剪）上原位绘制视频帧
static void draw_surface_to_canvas(const std::shared_ptr<VideoSurfaceState> &st,
                                   void *render_node, void *canvas, float dst_w, float dst_h) {
  if (!st || !canvas || dst_w <= 0.5f || dst_h <= 0.5f) return;

  // 拷贝当前最新帧（或复用线程局部缓冲避免每帧重新分配堆内存）
  static thread_local std::vector<uint8_t> t_draw_rgba;
  int32_t fw = 0, fh = 0, stride = 0;
  bool has_alpha = false;
  int aspect_mode = st->aspect_mode;
  uint64_t seq = 0;
  bool log_first = false;

  pthread_mutex_lock(&st->frame_mu);
  if (st->frame_w > 0 && st->frame_h > 0 && !st->rgba.empty()) {
    fw = st->frame_w;
    fh = st->frame_h;
    stride = st->frame_stride;
    has_alpha = st->has_alpha;
    seq = st->latest_seq;
    size_t bytes = st->rgba.size();
    t_draw_rgba.resize(bytes);
    memcpy(t_draw_rgba.data(), st->rgba.data(), bytes);
    st->draw_count++;
    st->last_drawn_seq = seq;
    if (!st->logged_first_draw) {
      st->logged_first_draw = true;
      log_first = true;
    }
  }
  pthread_mutex_unlock(&st->frame_mu);

  // 自动从 RSPaintFilterCanvasBase::GetTotalMatrix() 读取该 XComponent 的精确屏幕物理矩形，
  // 供 WindowImpl::ConsumePointerEvent 精准命中测试并同步 OH_NativeXComponent_GetXComponentOffset。
  {
    HapsimDrawingMatrixStorage mat = rs_canvas_get_total_matrix(canvas);
    float sx = drawing_matrix_get(&mat, 0);
    float tx = drawing_matrix_get(&mat, 2);
    float sy = drawing_matrix_get(&mat, 4);
    float ty = drawing_matrix_get(&mat, 5);
    if (isfinite(sx) && isfinite(sy) && isfinite(tx) && isfinite(ty)) {
      if (fabsf(sx) < 1e-4f) sx = 1.0f;
      if (fabsf(sy) < 1e-4f) sy = 1.0f;
      float abs_w = fabsf(dst_w * sx);
      float abs_h = fabsf(dst_h * sy);
      if (abs_w > 0.5f && abs_h > 0.5f) {
        bool off_changed = false;
        void *xc_for_off = nullptr;
        int64_t draw_now_ns = monotonic_ns();
        float cur_alpha = 1.0f;
        {
          using GetAlphaFn = float (*)(const void *);
          static GetAlphaFn fn_alpha = reinterpret_cast<GetAlphaFn>(
              dlsym(RTLD_DEFAULT, "_ZNK4OHOS5Rosen19RSPaintFilterCanvas8GetAlphaEv"));
          if (fn_alpha) {
            float a = fn_alpha(canvas);
            if (isfinite(a)) cur_alpha = a;
          }
        }
        uint64_t order_val = g_draw_order_seq.fetch_add(1, std::memory_order_relaxed) + 1;
        struct OccludedNotify {
          uint64_t sid;
          float x, y, w, h;
        };
        std::vector<OccludedNotify> newly_occluded;
        pthread_mutex_lock(&g_mgr_mu);
        int64_t prev_self_draw_ns = st->last_draw_ns;
        if (!st->has_screen_rect ||
            fabsf(st->screen_x - tx) > 0.5f || fabsf(st->screen_y - ty) > 0.5f ||
            fabsf(st->screen_w - abs_w) > 0.5f || fabsf(st->screen_h - abs_h) > 0.5f) {
          off_changed = true;
        }
        bool alpha_changed = fabsf(st->last_alpha - cur_alpha) > 0.01f;
        st->screen_x = tx;
        st->screen_y = ty;
        st->screen_w = abs_w;
        st->screen_h = abs_h;
        st->has_screen_rect = true;
        st->last_draw_order = order_val;
        if (st->last_draw_ns > 0 && (draw_now_ns - st->last_draw_ns) >= 6000000LL) {
          st->prev_draw_ns = st->last_draw_ns;
        }
        st->last_draw_ns = draw_now_ns;
        st->last_alpha = cur_alpha;
        xc_for_off = st->native_xcomponent;
        // Same-frame Painter's Order + Alpha Punch-Through occlusion detection:
        // Flutter OHOS PlatformView stacks WebViews UNDER its fullscreen RGBA XComponent and
        // punches a transparent hole (alpha == 0) in the XComponent framebuffer where a visible
        // WebView should show through, while painting opaque pixels (alpha >= 240) over hidden
        // background/prewarmed WebViews. Sample a 5x5 grid inside the overlap rect of t_draw_rgba
        // (< 100ns) so visible PlatformViews (transparent hole) ALWAYS show and occluded ones hide!
        if (xc_for_off && st->submit_count > 0 && cur_alpha > 0.95f && prev_self_draw_ns > 0 &&
            fw > 0 && fh > 0 && stride >= fw * 4 && !t_draw_rgba.empty()) {
          for (const auto &kv : g_by_surface) {
            const auto &other = kv.second;
            if (!other || other.get() == st.get() || other->native_xcomponent != nullptr) continue;
            if (other->last_draw_order == 0 || other->last_draw_order >= order_val) continue;
            if (!other->has_screen_rect || other->screen_w < 4.0f || other->screen_h < 4.0f) continue;
            if (other->last_draw_ns < prev_self_draw_ns) continue;
            int64_t dt_before = draw_now_ns - other->last_draw_ns;
            int64_t dt_after_prev = other->last_draw_ns - prev_self_draw_ns;
            if (dt_before < 0 || dt_before > 3000000LL || dt_before * 4 >= dt_after_prev) {
              continue;
            }
            float ix0 = fmaxf(tx, other->screen_x);
            float iy0 = fmaxf(ty, other->screen_y);
            float ix1 = fminf(tx + abs_w, other->screen_x + other->screen_w);
            float iy1 = fminf(ty + abs_h, other->screen_y + other->screen_h);
            if (ix1 > ix0 && iy1 > iy0) {
              float inter = (ix1 - ix0) * (iy1 - iy0);
              float oarea = other->screen_w * other->screen_h;
              if (oarea > 1.0f && (inter / oarea) >= 0.85f) {
                int opaque_cnt = 0;
                int total_cnt = 0;
                uint8_t ref_r = 0, ref_g = 0, ref_b = 0;
                bool has_ref = false;
                int mild_diff = 0;
                int strong_diff = 0;
                for (int gy = 0; gy < 9; gy++) {
                  float fy = iy0 + (iy1 - iy0) * (0.08f + 0.105f * static_cast<float>(gy));
                  int py = static_cast<int>(((fy - ty) / abs_h) * static_cast<float>(fh));
                  if (py < 0) py = 0;
                  if (py >= fh) py = fh - 1;
                  for (int gx = 0; gx < 9; gx++) {
                    float fx = ix0 + (ix1 - ix0) * (0.08f + 0.105f * static_cast<float>(gx));
                    int px = static_cast<int>(((fx - tx) / abs_w) * static_cast<float>(fw));
                    if (px < 0) px = 0;
                    if (px >= fw) px = fw - 1;
                    size_t base = static_cast<size_t>(py) * static_cast<size_t>(stride) +
                                  static_cast<size_t>(px) * 4u;
                    if (base + 3u < t_draw_rgba.size()) {
                      uint8_t r = t_draw_rgba[base + 0u];
                      uint8_t g = t_draw_rgba[base + 1u];
                      uint8_t b = t_draw_rgba[base + 2u];
                      uint8_t a = t_draw_rgba[base + 3u];
                      total_cnt++;
                      if (a >= 240u) opaque_cnt++;
                      if (!has_ref) {
                        ref_r = r;
                        ref_g = g;
                        ref_b = b;
                        has_ref = true;
                      } else {
                        int dr = abs(static_cast<int>(r) - static_cast<int>(ref_r));
                        int dg = abs(static_cast<int>(g) - static_cast<int>(ref_g));
                        int db = abs(static_cast<int>(b) - static_cast<int>(ref_b));
                        int md = std::max(dr, std::max(dg, db));
                        if (md >= 6) mild_diff++;
                        if (md >= 24) strong_diff++;
                      }
                    }
                  }
                }
                // Only treat the XComponent as occluding the underlying WebView when the overlap
                // region is BOTH opaque (>=80% alpha>=240) AND contains real non-uniform UI pixels
                // (9x9 grid: >=3 mild-diff samples (e.g. light-gray cards on white city picker) or
                // >=1 strong-diff sample (text/icons)). Truly uniform solid placeholder holes
                // left by Flutter for visible PlatformViews (e.g. GDPR WebView) have 0 diff.
                bool solid_opaque_cover =
                    (total_cnt > 0 && opaque_cnt * 100 >= total_cnt * 80 &&
                     (mild_diff >= 3 || strong_diff >= 1));
                if (solid_opaque_cover) {
                  other->occluded_streak++;
                  other->occluded_frame_id = static_cast<uint64_t>(draw_now_ns);
                  if (other->occluded_streak >= 2) {
                    bool was_occ = other->occluded_by_xc;
                    other->occluded_by_xc = true;
                    if (!was_occ) {
                      newly_occluded.push_back(
                          {other->surface_id, other->screen_x, other->screen_y, other->screen_w, other->screen_h});
                    }
                  }
                } else {
                  bool was_occ = other->occluded_by_xc;
                  other->occluded_streak = 0;
                  other->occluded_by_xc = false;
                  if (was_occ) {
                    newly_occluded.push_back(
                        {other->surface_id, other->screen_x, other->screen_y, other->screen_w, other->screen_h});
                  }
                }
              }
            }
          }
        } else if (!xc_for_off) {
          bool above_xc_this_frame = false;
          for (const auto &kv : g_by_surface) {
            const auto &other = kv.second;
            if (!other || !other->native_xcomponent) continue;
            int64_t dt_after_xc = draw_now_ns - other->last_draw_ns;
            if (other->last_draw_order < order_val && dt_after_xc >= 0 && dt_after_xc < 3000000LL) {
              above_xc_this_frame = true;
              break;
            }
          }
          if (above_xc_this_frame) {
            st->occluded_streak = 0;
            st->occluded_by_xc = false;
          }
        }
        pthread_mutex_unlock(&g_mgr_mu);
        {
          static int s_wv_trace = -1;
          if (s_wv_trace < 0) {
            const char *e = getenv("HAPSIM_WEBVIEW_TRACE");
            s_wv_trace = (e && e[0] == '1') ? 1 : 0;
          }
          if (s_wv_trace && (off_changed || alpha_changed || !newly_occluded.empty() || (order_val % 30 == 0))) {
            fprintf(stderr,
                    "[hapsim-video-trace] sid=%llu is_xc=%d order=%llu alpha=%.3f rect=%.0f,%.0f %.0fx%.0f newly_occ=%zu\n",
                    static_cast<unsigned long long>(st->surface_id),
                    xc_for_off ? 1 : 0,
                    static_cast<unsigned long long>(order_val),
                    cur_alpha, tx, ty, abs_w, abs_h, newly_occluded.size());
          }
        }
        if (off_changed && xc_for_off && g_elf_xcomponent_set_offset) {
          g_elf_xcomponent_set_offset(xc_for_off, static_cast<double>(tx), static_cast<double>(ty));
        }
        if (off_changed && g_rect_observer) {
          g_rect_observer(st->surface_id, tx, ty, abs_w, abs_h);
        }
        if (g_draw_observer) {
          g_draw_observer(st->surface_id, tx, ty, abs_w, abs_h, draw_now_ns);
          for (const auto &occ : newly_occluded) {
            g_draw_observer(occ.sid, occ.x, occ.y, occ.w, occ.h, draw_now_ns);
          }
        }
      }
    }
  }

  // 更新节点实测宽高（并在变化时同步通知 libhapsim_elf.dylib 及 OH_NativeXComponent）
  int32_t rw = static_cast<int32_t>(lroundf(dst_w));
  int32_t rh = static_cast<int32_t>(lroundf(dst_h));
  if (rw > 0 && rh > 0 && (st->render_w != rw || st->render_h != rh)) {
    st->render_w = rw;
    st->render_h = rh;
    if (g_elf_register_surface) {
      g_elf_register_surface(st->surface_id, rw, rh);
    }
    if (g_elf_xcomponent_resize && st->native_xcomponent) {
      g_elf_xcomponent_resize(st->native_xcomponent, rw, rh);
    }
  }

  if (fw <= 0 || fh <= 0 || stride < fw * 4) return;

  // 计算 srcRect 与 dstRect（支持 cover / contain / fill）
  DrawingRectF src = {0.0f, 0.0f, static_cast<float>(fw), static_cast<float>(fh)};
  DrawingRectF dst = {0.0f, 0.0f, dst_w, dst_h};
  DrawingRectF clip = {0.0f, 0.0f, dst_w, dst_h};

  float src_aspect = static_cast<float>(fw) / static_cast<float>(fh);
  float dst_aspect = dst_w / dst_h;
  if (aspect_mode == kAspectCover) {
    // 类似抖音/快手全屏：等比居中裁切填满 XComponent，无黑边
    if (src_aspect > dst_aspect) {
      float crop_w = static_cast<float>(fh) * dst_aspect;
      float dx = (static_cast<float>(fw) - crop_w) * 0.5f;
      src.left = dx;
      src.right = dx + crop_w;
    } else if (src_aspect < dst_aspect) {
      float crop_h = static_cast<float>(fw) / dst_aspect;
      float dy = (static_cast<float>(fh) - crop_h) * 0.5f;
      src.top = dy;
      src.bottom = dy + crop_h;
    }
  } else if (aspect_mode == kAspectContain) {
    // 保持比例居中显示（节点自带黑底自动充当黑边）
    if (src_aspect > dst_aspect) {
      float fit_h = dst_w / src_aspect;
      float dy = (dst_h - fit_h) * 0.5f;
      dst.top = dy;
      dst.bottom = dy + fit_h;
    } else if (src_aspect < dst_aspect) {
      float fit_w = dst_h * src_aspect;
      float dx = (dst_w - fit_w) * 0.5f;
      dst.left = dx;
      dst.right = dx + fit_w;
    }
  }

  // 通过 lib2d_graphics.dylib CPU Skia 零拷贝贴图
  DrawingBitmapStorage bmp;
  memset(&bmp, 0, sizeof(bmp));
  drawing_bitmap_ctor(&bmp);

  DrawingImageInfo info;
  info.width = fw;
  info.height = fh;
  info.color_type = kDrawingColorTypeRgba8888;
  info.alpha_type = has_alpha ? kDrawingAlphaTypePremul : kDrawingAlphaTypeOpaque;
  info.color_space_ptr = nullptr;
  info.color_space_ctrl = nullptr;

  bool ok_install = drawing_bitmap_install_pixels(&bmp, &info, t_draw_rgba.data(),
                                                  static_cast<size_t>(stride), nullptr, nullptr);
  if (ok_install) {
    DrawingImageStorage img;
    memset(&img, 0, sizeof(img));
    drawing_image_ctor(&img);
    if (drawing_image_build_from_bitmap(&img, &bmp)) {
      DrawingSamplingOptions sampling = {0, {0, 0, 0}, 1 /* LINEAR */, 0 /* NONE */, 0.0f, 0.0f};
      rs_canvas_save(canvas);
      rs_canvas_clip_rect(canvas, &clip, kDrawingClipOpIntersect, false);
      rs_canvas_draw_image_rect5(canvas, &img, &src, &dst, &sampling,
                                 kDrawingSrcRectConstraintFast);
      rs_canvas_restore(canvas);
      g_total_drawn.fetch_add(1, std::memory_order_relaxed);
      if (log_first) {
        fprintf(stderr,
                "[hapsim-video] FIRST FRAME DRAWN: surfaceId=%llu rsNodeId=%llu frame=%dx%d -> dst=%.1fx%.1f aspect=%d\n",
                static_cast<unsigned long long>(st->surface_id),
                static_cast<unsigned long long>(st->rs_node_id),
                fw, fh, dst_w, dst_h, aspect_mode);
      }
    }
    // 调用 Drawing::Image::~Image() (vtable[0] D1Ev)，零内存泄漏
    void **vptr = *reinterpret_cast<void ***>(&img);
    if (vptr && vptr[0]) {
      using DtorFn = void (*)(void *);
      reinterpret_cast<DtorFn>(vptr[0])(&img);
    }
  }
  drawing_bitmap_dtor(&bmp);

  // 若绘制期间又有新帧到达（且刚才被 15ms 节流合并），立刻再约一次 VSync，保证绝不丢尾帧
  (void)render_node;
  if (g_need_more_refresh.exchange(false, std::memory_order_acq_rel)) {
    trigger_render_refresh(st, true);
  }
}

// ============================================================================
// 3. RenderService 跨 dylib 渲染拦截（__DATA,__interpose）
//    时序保证：视频在节点黑底与圆角裁剪之后、子节点与后续兄弟节点（点赞/评论/标题）之前绘制！
// ============================================================================
struct PendingVideoDraw {
  void *canvas;
  void *render_node;
  std::shared_ptr<VideoSurfaceState> surface;
  int save_depth;
  float dst_w;
  float dst_h;
  bool drawn;
};

static constexpr int kMaxVideoStack = 16;
static thread_local int t_canvas_save_depth = 0;
static thread_local PendingVideoDraw t_video_stack[kMaxVideoStack];
static thread_local int t_video_stack_top = 0;

static void flush_top_pending_if_matching(void *canvas) {
  if (t_video_stack_top <= 0) return;
  PendingVideoDraw &top = t_video_stack[t_video_stack_top - 1];
  if (!top.drawn && top.canvas == canvas) {
    top.drawn = true;
    draw_surface_to_canvas(top.surface, top.render_node, top.canvas, top.dst_w, top.dst_h);
  }
}

static RsSaveStatus hapsim_rs_save_all_status(void *canvas, int32_t save_type) {
  RsSaveStatus st = rs_paint_filter_canvas_save_all_status(canvas, save_type);
  if (g_bound_rs_count.load(std::memory_order_relaxed) > 0 || t_video_stack_top > 0) {
    t_canvas_save_depth++;
  }
  return st;
}

static void hapsim_rs_apply_alpha_and_bounds(void *render_node, void *canvas) {
  // 若外层刚好是已绑定视频的 XComponent 节点且此时进入了它的子节点：
  // 在应用子节点矩阵前立刻先画父节点视频，确保任何子节点都叠在视频上方！
  if (t_video_stack_top > 0) {
    flush_top_pending_if_matching(canvas);
  }

  rs_render_node_apply_alpha_and_bounds_geometry(render_node, canvas);

  if (!render_node || !canvas || g_bound_rs_count.load(std::memory_order_acquire) == 0) {
    return;
  }

  // 记录主窗口 RenderService 最近一次活跃遍历渲染树的时间戳（仅在顶层外节点轻量记录）
  if (t_canvas_save_depth <= 2) {
    g_rs_last_activity_ns.store(monotonic_ns(), std::memory_order_relaxed);
  }

  ensure_rs_offsets_detected();
  uint64_t rs_node_id = *reinterpret_cast<const uint64_t *>(
      static_cast<const uint8_t *>(render_node) + g_rs_render_node_id_offset);
  auto surf = lookup_by_rs_node(rs_node_id);
  if (!surf) {
    // 若当前不在任何表面子树内，检查该上层普通 ArkUI 节点是否遮挡了底层表面：
    // 1) 对 native XComponent（如全屏地图/Skyline）：高不透明度背景 (bg_alpha>=200, cur_alpha>=0.8) 覆盖 >=85% -> 阻断触摸穿透；
    // 2) 对 WKWebView 浮层表面 (native_xcomponent == nullptr)：
    //    - 半透明全屏弹窗蒙层 (eff_alpha >= 0.15, 如授权/隐私/Dialog/Sheet rgba(0,0,0,0.4~0.6)) 覆盖 >=65%；
    //    - 或大面积不透明弹窗/新页 (eff_alpha >= 0.80, 宽>=70% 且覆盖 >=45%)；
    //    命中后 0ms 同帧立即触发 g_occlude_observer 退避隐藏原生 WKWebView 浮层，弹窗关闭后自动恢复可见！
    if (t_video_stack_top == 0 && g_bound_rs_count.load(std::memory_order_relaxed) > 0) {
      const uint8_t *props_ptr = static_cast<const uint8_t *>(render_node) + g_rs_render_node_props_offset;
      uint8_t has_deco = *(props_ptr + g_rs_props_has_deco_offset);
      int16_t bg_alpha = has_deco
          ? *reinterpret_cast<const int16_t *>(props_ptr + g_rs_props_bg_color_offset)
          : 0;
      if (bg_alpha >= 38) {
        float nw = 0.0f, nh = 0.0f;
        if (read_render_node_bounds(render_node, nw, nh) && nw >= 120.0f && nh >= 120.0f) {
          float cur_alpha = 1.0f;
          using GetAlphaFn = float (*)(const void *);
          static GetAlphaFn fn_alpha = reinterpret_cast<GetAlphaFn>(
              dlsym(RTLD_DEFAULT, "_ZNK4OHOS5Rosen19RSPaintFilterCanvas8GetAlphaEv"));
          if (fn_alpha) {
            float a = fn_alpha(canvas);
            if (isfinite(a)) cur_alpha = a;
          }
          float eff_alpha = (static_cast<float>(bg_alpha) / 255.0f) * cur_alpha;
          if (eff_alpha >= 0.15f) {
            HapsimDrawingMatrixStorage mat = rs_canvas_get_total_matrix(canvas);
            float sx = drawing_matrix_get(&mat, 0);
            float tx = drawing_matrix_get(&mat, 2);
            float sy = drawing_matrix_get(&mat, 4);
            float ty = drawing_matrix_get(&mat, 5);
            if (isfinite(sx) && isfinite(sy) && isfinite(tx) && isfinite(ty)) {
              if (fabsf(sx) < 1e-4f) sx = 1.0f;
              if (fabsf(sy) < 1e-4f) sy = 1.0f;
              float abs_w = fabsf(nw * sx);
              float abs_h = fabsf(nh * sy);
              if (abs_w >= 120.0f && abs_h >= 120.0f) {
                int64_t now_ns = monotonic_ns();
                std::vector<uint64_t> newly_overlay_occluded;
                pthread_mutex_lock(&g_mgr_mu);
                for (const auto &kv : g_by_surface) {
                  const auto &st = kv.second;
                  if (!st || !st->has_screen_rect) continue;
                  if (st->screen_w < 4.0f || st->screen_h < 4.0f) continue;
                  if (st->last_draw_ns <= 0) continue;
                  int64_t dt_before = now_ns - st->last_draw_ns;
                  if (dt_before < 0 || dt_before > 16000000LL) continue;
                  // 按目标表面落在可见视口 (x>=0, y>=0) 内的面积计算遮挡比例
                  float vx0 = fmaxf(0.0f, st->screen_x);
                  float vy0 = fmaxf(0.0f, st->screen_y);
                  float vx1 = st->screen_x + st->screen_w;
                  float vy1 = st->screen_y + st->screen_h;
                  float vw = vx1 - vx0;
                  float vh = vy1 - vy0;
                  float varea = (vw > 0.0f && vh > 0.0f) ? (vw * vh) : 0.0f;
                  float ix0 = fmaxf(tx, vx0);
                  float iy0 = fmaxf(ty, vy0);
                  float ix1 = fminf(tx + abs_w, vx1);
                  float iy1 = fminf(ty + abs_h, vy1);
                  if (ix1 > ix0 && iy1 > iy0 && varea > 1.0f) {
                    float inter = (ix1 - ix0) * (iy1 - iy0);
                    float ratio = inter / varea;
                    if (st->native_xcomponent) {
                      if (bg_alpha >= 200 && cur_alpha >= 0.8f && ratio >= 0.85f) {
                        st->occluded_by_arkui_ns = now_ns;
                      }
                    } else {
                      bool hit_scrim = (eff_alpha >= 0.15f && ratio >= 0.65f);
                      bool hit_card = (eff_alpha >= 0.80f && ratio >= 0.45f && abs_w >= vw * 0.70f);
                      if (hit_scrim || hit_card) {
                        bool was_occ = (st->occluded_by_overlay_ns > 0 &&
                                        st->occluded_by_overlay_ns >= st->prev_draw_ns);
                        st->occluded_by_overlay_ns = now_ns;
                        if (!was_occ) {
                          newly_overlay_occluded.push_back(st->surface_id);
                        }
                      }
                    }
                  }
                }
                pthread_mutex_unlock(&g_mgr_mu);
                if (g_occlude_observer && !newly_overlay_occluded.empty()) {
                  for (uint64_t sid : newly_overlay_occluded) {
                    g_occlude_observer(sid, now_ns);
                  }
                }
              }
            }
          }
        }
      }
    }
    return;
  }

  float w = 0.0f, h = 0.0f;
  if (!read_render_node_bounds(render_node, w, h)) return;

  if (t_video_stack_top < kMaxVideoStack) {
    PendingVideoDraw &slot = t_video_stack[t_video_stack_top++];
    slot.canvas = canvas;
    slot.render_node = render_node;
    slot.surface = std::move(surf);
    slot.save_depth = t_canvas_save_depth;
    slot.dst_w = w;
    slot.dst_h = h;
    slot.drawn = false;
  }
}

static void hapsim_rs_restore_status(void *canvas, const RsSaveStatus *status) {
  if (t_video_stack_top > 0) {
    PendingVideoDraw &top = t_video_stack[t_video_stack_top - 1];
    if (top.canvas == canvas && top.save_depth == t_canvas_save_depth) {
      if (!top.drawn) {
        top.drawn = true;
        draw_surface_to_canvas(top.surface, top.render_node, top.canvas, top.dst_w, top.dst_h);
      }
      top.surface.reset();
      t_video_stack_top--;
    }
  }
  if (t_canvas_save_depth > 0) {
    t_canvas_save_depth--;
  }
  rs_paint_filter_canvas_restore_status(canvas, status);
}

HAPSIM_VIDEO_INTERPOSE(hapsim_rs_save_all_status, rs_paint_filter_canvas_save_all_status);
HAPSIM_VIDEO_INTERPOSE(hapsim_rs_apply_alpha_and_bounds, rs_render_node_apply_alpha_and_bounds_geometry);
HAPSIM_VIDEO_INTERPOSE(hapsim_rs_restore_status, rs_paint_filter_canvas_restore_status);

// ============================================================================
// 3.5 WindowImpl 输入事件拦截：自动将窗口触摸/拖拽/按键透传给命中的 OH_NativeXComponent (xweb_0 等)
// ============================================================================
static bool is_xc_occluded_by_arkui(const std::shared_ptr<VideoSurfaceState> &st) {
  if (!st || !st->native_xcomponent) return false;
  if (st->last_draw_ns <= 0) return false;
  // 1) 在该 XComponent 最近一次绘制的同一帧中，紧随其后出现了覆盖可见区 >=85% 的高不透明度 ArkUI 节点：
  // 即使画面随后静止不重绘也保持遮挡；一旦上层页面退出并重绘 XComponent（last_draw_ns > occluded_by_arkui_ns），
  // 立刻零延迟解除遮挡。
  if (st->occluded_by_arkui_ns > 0 && st->occluded_by_arkui_ns >= st->last_draw_ns) {
    return true;
  }
  // 2) 若 RenderService 持续渲染新页面超过 250ms 而该 XComponent 完全未在渲染树中出现，
  // 说明该节点已被导航压栈/隐藏（画面静止时 rs_now 不前进，零误判）。
  int64_t rs_now = g_rs_last_activity_ns.load(std::memory_order_relaxed);
  if (rs_now > 0 && (rs_now - st->last_draw_ns) > 250000000LL) {
    return true;
  }
  return false;
}

static std::shared_ptr<VideoSurfaceState> pick_surface_for_touch(float px, float py, int32_t type,
                                                                 bool require_native_xc) {
  // DOWN (0) 按最顶层绘制顺序做屏幕矩形命中测试；MOVE/UP/CANCEL 延续已捕获表面（保证拖拽滑块不丢触点）
  uint64_t cap_sid = g_captured_touch_surface.load(std::memory_order_acquire);
  pthread_mutex_lock(&g_mgr_mu);
  std::shared_ptr<VideoSurfaceState> chosen;
  if (type != 0 && cap_sid != 0) {
    auto it = g_by_surface.find(cap_sid);
    if (it != g_by_surface.end() && it->second &&
        (!require_native_xc || it->second->native_xcomponent) &&
        !is_xc_occluded_by_arkui(it->second)) {
      chosen = it->second;
    }
  }
  if (!chosen && type == 0) {
    uint64_t best_order = 0;
    for (const auto &kv : g_by_surface) {
      const auto &st = kv.second;
      if (!st) continue;
      if (require_native_xc && !st->native_xcomponent) continue;
      if (is_xc_occluded_by_arkui(st)) continue;
      float rx = st->has_screen_rect ? st->screen_x : 0.0f;
      float ry = st->has_screen_rect ? st->screen_y : 0.0f;
      float rw = st->has_screen_rect ? st->screen_w : static_cast<float>(st->render_w);
      float rh = st->has_screen_rect ? st->screen_h : static_cast<float>(st->render_h);
      if (rw <= 0.5f || rh <= 0.5f) continue;
      if (px >= rx && px <= rx + rw && py >= ry && py <= ry + rh) {
        if (!chosen || st->last_draw_order >= best_order) {
          chosen = st;
          best_order = st->last_draw_order;
        }
      }
    }
    if (chosen) {
      g_captured_touch_surface.store(chosen->surface_id, std::memory_order_release);
      if (chosen->native_xcomponent) {
        g_focused_xc_surface.store(chosen->surface_id, std::memory_order_release);
      }
    } else {
      g_captured_touch_surface.store(0, std::memory_order_release);
    }
  }
  if (type == 1 || type == 3) {
    g_captured_touch_surface.store(0, std::memory_order_release);
  }
  pthread_mutex_unlock(&g_mgr_mu);
  return chosen;
}

static pthread_mutex_t g_win_vtbl_mu = PTHREAD_MUTEX_INITIALIZER;
static void **g_orig_win_vtbl = nullptr;
// OpenHarmony 6.0-Release OHOS::Rosen::WindowImpl vtable 实测 295 槽 (2360B)，留足 512 槽防截断
static void *g_cloned_win_vtbl_buf[512] = {nullptr};
using WinConsumePointerFn = void (*)(void *, const std::shared_ptr<void> *);
using WinConsumeKeyFn = void (*)(void *, const std::shared_ptr<void> *);
static WinConsumePointerFn g_orig_win_consume_pointer = nullptr;
static WinConsumeKeyFn g_orig_win_consume_key = nullptr;

static void hapsim_window_consume_pointer_event(void *win, const std::shared_ptr<void> *pointer_event) {
  // 1) 先正常走原厂 ArkUI 窗口派发（保障原生返回按钮、弹窗、手势 100% 正常工作）
  if (g_orig_win_consume_pointer) {
    g_orig_win_consume_pointer(win, pointer_event);
  } else {
    window_impl_consume_pointer_event(win, pointer_event);
  }

  if (!pointer_event || !(*pointer_event)) return;
  bool has_xc = (g_elf_xcomponent_dispatch_touch != nullptr &&
                 g_native_xc_count.load(std::memory_order_acquire) > 0);
  bool has_obs = (g_pointer_observer != nullptr &&
                  g_bound_rs_count.load(std::memory_order_acquire) > 0);
  if (!has_xc && !has_obs) return;

  const uint8_t *ev = static_cast<const uint8_t *>(pointer_event->get());
  int32_t pid = *reinterpret_cast<const int32_t *>(ev + kMmiPointerIdOffset);
  float px = *reinterpret_cast<const float *>(ev + kMmiPointerXOffset);
  float py = *reinterpret_cast<const float *>(ev + kMmiPointerYOffset);
  uint64_t raw_type = *reinterpret_cast<const uint64_t *>(ev + kMmiPointerTypeOffset);
  int64_t ts_ns = *reinterpret_cast<const int64_t *>(ev + kMmiPointerTimeOffset);
  if (raw_type > 3) return;  // 0=DOWN, 1=UP, 2=MOVE, 3=CANCEL
  if (!isfinite(px) || !isfinite(py)) return;
  int32_t touch_type = static_cast<int32_t>(raw_type);

  auto st = pick_surface_for_touch(px, py, touch_type, !has_obs);
  if (!st) return;

  float ox = st->has_screen_rect ? st->screen_x : 0.0f;
  float oy = st->has_screen_rect ? st->screen_y : 0.0f;
  float local_x = px - ox;
  float local_y = py - oy;

  // 先让注册了指针观察者的离屏 WebView 认领
  if (has_obs && g_pointer_observer(st->surface_id, touch_type, local_x, local_y, px, py)) {
    return;
  }
  if (!has_xc || !st->native_xcomponent) return;

  // 若 JS Stack.onTouch 在 20ms 内刚刚已主动转发同表面事件，跳过重复转发
  int64_t now_ns = monotonic_ns();
  if (now_ns - st->last_js_touch_ns < 20000000LL) return;

  hapsim_video_dispatch_touch(st->surface_id, touch_type, local_x, local_y, px, py,
                              pid, ts_ns > 0 ? ts_ns : now_ns);
}

static void hapsim_window_consume_key_event(void *win, const std::shared_ptr<void> *key_event) {
  if (g_orig_win_consume_key) {
    g_orig_win_consume_key(win, key_event);
  } else {
    window_impl_consume_key_event(win, key_event);
  }

  if (!key_event || !(*key_event) || !g_elf_xcomponent_dispatch_key) return;
  uint64_t focus_sid = g_focused_xc_surface.load(std::memory_order_acquire);
  if (focus_sid == 0) return;
  {
    pthread_mutex_lock(&g_mgr_mu);
    auto it = g_by_surface.find(focus_sid);
    bool occ = (it != g_by_surface.end() && is_xc_occluded_by_arkui(it->second));
    pthread_mutex_unlock(&g_mgr_mu);
    if (occ) return;
  }

  const uint8_t *ev = static_cast<const uint8_t *>(key_event->get());
  int32_t code = *reinterpret_cast<const int32_t *>(ev + kMmiKeyCodeOffset);
  int32_t action = *reinterpret_cast<const int32_t *>(ev + kMmiKeyActionOffset);
  int64_t ts_ns = *reinterpret_cast<const int64_t *>(ev + kMmiKeyTimeOffset);
  // OHOS MMI KeyAction: 2=DOWN -> XComponent 0=DOWN, 3=UP -> XComponent 1=UP
  int32_t xc_action = (action == 2) ? 0 : (action == 3 ? 1 : -1);
  if (xc_action < 0) return;
  hapsim_video_dispatch_key(focus_sid, xc_action, code, ts_ns > 0 ? ts_ns : monotonic_ns());
}

extern "C" void hapsim_video_hook_window_vtable(void *win) {
  if (!win) return;
  pthread_mutex_lock(&g_win_vtbl_mu);
  void **cur_vtbl = *reinterpret_cast<void ***>(win);
  if (!cur_vtbl || cur_vtbl == &g_cloned_win_vtbl_buf[2]) {
    pthread_mutex_unlock(&g_win_vtbl_mu);
    return;
  }
  if (!g_orig_win_vtbl) {
    void *sym_ptr = dlsym(RTLD_DEFAULT,
        "_ZN4OHOS5Rosen10WindowImpl19ConsumePointerEventERKNSt3__110shared_ptrINS_3MMI12PointerEventEEE");
    void *sym_key = dlsym(RTLD_DEFAULT,
        "_ZN4OHOS5Rosen10WindowImpl15ConsumeKeyEventERKNSt3__110shared_ptrINS_3MMI8KeyEventEEE");
    int ptr_slot = -1, key_slot = -1;
    for (int i = 0; i < 310; i++) {
      if (sym_ptr && cur_vtbl[i] == sym_ptr) ptr_slot = i;
      if (sym_key && cur_vtbl[i] == sym_key) key_slot = i;
    }
    if (ptr_slot >= 0 || key_slot >= 0) {
      // 拷贝 320 槽 (2560B > 实测 295 槽)，不跨段尾页
      memcpy(g_cloned_win_vtbl_buf, cur_vtbl - 2, 320 * sizeof(void *));
      g_orig_win_vtbl = cur_vtbl;
      if (ptr_slot >= 0) {
        g_orig_win_consume_pointer = reinterpret_cast<WinConsumePointerFn>(sym_ptr);
        g_cloned_win_vtbl_buf[2 + ptr_slot] = reinterpret_cast<void *>(&hapsim_window_consume_pointer_event);
      }
      if (key_slot >= 0) {
        g_orig_win_consume_key = reinterpret_cast<WinConsumeKeyFn>(sym_key);
        g_cloned_win_vtbl_buf[2 + key_slot] = reinterpret_cast<void *>(&hapsim_window_consume_key_event);
      }
      fprintf(stderr,
              "[hapsim-video] hooked WindowImpl input vtable (ConsumePointer=slot %d, ConsumeKey=slot %d)\n",
              ptr_slot, key_slot);
    }
  }
  if (g_orig_win_vtbl && cur_vtbl == g_orig_win_vtbl) {
    *reinterpret_cast<void ***>(win) = &g_cloned_win_vtbl_buf[2];
  }
  pthread_mutex_unlock(&g_win_vtbl_mu);
}

// ============================================================================
// 4. NAPI 辅助封装（内置模块 `hapsim_video`）
// ============================================================================
using NapiStatus = int;
using NapiEnv = void *;
using NapiValue = void *;
using NapiCbInfo = void *;

struct VideoNapiPropDesc {
  const char *utf8name;
  NapiValue name;
  NapiValue (*method)(NapiEnv, NapiCbInfo);
  NapiValue (*getter)(NapiEnv, NapiCbInfo);
  NapiValue (*setter)(NapiEnv, NapiCbInfo);
  NapiValue value;
  uint32_t attributes;
  void *data;
};

struct VideoNapiApi {
  NapiStatus (*get_cb_info)(NapiEnv, NapiCbInfo, size_t *, NapiValue *, NapiValue *, void **) = nullptr;
  NapiStatus (*typeof_val)(NapiEnv, NapiValue, int *) = nullptr;
  NapiStatus (*get_value_string_utf8)(NapiEnv, NapiValue, char *, size_t, size_t *) = nullptr;
  NapiStatus (*get_value_int32)(NapiEnv, NapiValue, int32_t *) = nullptr;
  NapiStatus (*get_value_double)(NapiEnv, NapiValue, double *) = nullptr;
  NapiStatus (*is_arraybuffer)(NapiEnv, NapiValue, bool *) = nullptr;
  NapiStatus (*get_arraybuffer_info)(NapiEnv, NapiValue, void **, size_t *) = nullptr;
  NapiStatus (*is_typedarray)(NapiEnv, NapiValue, bool *) = nullptr;
  NapiStatus (*get_typedarray_info)(NapiEnv, NapiValue, int *, size_t *, void **, NapiValue *, size_t *) = nullptr;
  NapiStatus (*create_string_utf8)(NapiEnv, const char *, size_t, NapiValue *) = nullptr;
  NapiStatus (*create_int32)(NapiEnv, int32_t, NapiValue *) = nullptr;
  NapiStatus (*create_double)(NapiEnv, double, NapiValue *) = nullptr;
  NapiStatus (*get_boolean)(NapiEnv, bool, NapiValue *) = nullptr;
  NapiStatus (*create_object)(NapiEnv, NapiValue *) = nullptr;
  NapiStatus (*create_array_with_length)(NapiEnv, size_t, NapiValue *) = nullptr;
  NapiStatus (*set_element)(NapiEnv, NapiValue, uint32_t, NapiValue) = nullptr;
  NapiStatus (*set_named_property)(NapiEnv, NapiValue, const char *, NapiValue) = nullptr;
  NapiStatus (*wrap_obj)(NapiEnv, NapiValue, void *, void (*)(NapiEnv, void *, void *), void *, void **) = nullptr;
  NapiStatus (*define_properties)(NapiEnv, NapiValue, size_t, const VideoNapiPropDesc *) = nullptr;
  NapiStatus (*get_undefined)(NapiEnv, NapiValue *) = nullptr;
  NapiStatus (*create_threadsafe_function)(NapiEnv, NapiValue, NapiValue, NapiValue, size_t, size_t,
                                           void *, void (*)(NapiEnv, void *, void *), void *,
                                           void (*)(NapiEnv, NapiValue, void *, void *), void **) = nullptr;
  NapiStatus (*call_threadsafe_function)(void *, void *, int) = nullptr;
};

static VideoNapiApi g_vn;
static bool g_video_napi_registered = false;

struct XcInputEvent {
  bool is_key = false;
  uint64_t surface_id = 0;
  int32_t type_or_action = 0;
  float x = 0.0f;
  float y = 0.0f;
  float screen_x = 0.0f;
  float screen_y = 0.0f;
  int32_t id_or_code = 0;
  int64_t timestamp_ns = 0;
};

static pthread_mutex_t g_xc_tsfn_mu = PTHREAD_MUTEX_INITIALIZER;
static void *g_xc_input_tsfn = nullptr;
static pthread_t g_js_main_thread;
static std::atomic<bool> g_has_js_main_thread{false};

static void dispatch_xc_touch_direct(uint64_t surface_id, int32_t type, float x, float y,
                                     float screen_x, float screen_y, int32_t pointer_id,
                                     int64_t timestamp_ns) {
  if (surface_id == 0 || !g_elf_xcomponent_dispatch_touch) return;
  void *xc = nullptr;
  pthread_mutex_lock(&g_mgr_mu);
  auto it = g_by_surface.find(surface_id);
  if (it != g_by_surface.end() && it->second) {
    xc = it->second->native_xcomponent;
  }
  pthread_mutex_unlock(&g_mgr_mu);
  if (!xc) return;

  uint64_t seq = g_total_touch_dispatched.fetch_add(1, std::memory_order_relaxed) + 1;
  if (seq <= 8 || type == 0 || type == 1) {
    fprintf(stderr,
            "[hapsim-video] XComponent touch -> surfaceId=%llu type=%d local=(%.1f,%.1f) screen=(%.1f,%.1f) id=%d\n",
            static_cast<unsigned long long>(surface_id), type, x, y, screen_x, screen_y, pointer_id);
  }
  g_elf_xcomponent_dispatch_touch(xc, type, x, y, screen_x, screen_y, pointer_id, timestamp_ns);
}

static void dispatch_xc_key_direct(uint64_t surface_id, int32_t action, int32_t code,
                                   int64_t timestamp_ns) {
  if (surface_id == 0 || !g_elf_xcomponent_dispatch_key) return;
  void *xc = nullptr;
  pthread_mutex_lock(&g_mgr_mu);
  auto it = g_by_surface.find(surface_id);
  if (it != g_by_surface.end() && it->second) {
    xc = it->second->native_xcomponent;
  }
  pthread_mutex_unlock(&g_mgr_mu);
  if (!xc) return;

  g_total_key_dispatched.fetch_add(1, std::memory_order_relaxed);
  fprintf(stderr,
          "[hapsim-video] XComponent key -> surfaceId=%llu action=%d code=%d\n",
          static_cast<unsigned long long>(surface_id), action, code);
  g_elf_xcomponent_dispatch_key(xc, action, code, timestamp_ns);
}

static void xc_input_on_main_thread(NapiEnv /*env*/, NapiValue /*js_cb*/, void * /*ctx*/, void *data) {
  auto *ev = static_cast<XcInputEvent *>(data);
  if (!ev) return;
  if (ev->is_key) {
    dispatch_xc_key_direct(ev->surface_id, ev->type_or_action, ev->id_or_code, ev->timestamp_ns);
  } else {
    dispatch_xc_touch_direct(ev->surface_id, ev->type_or_action, ev->x, ev->y,
                             ev->screen_x, ev->screen_y, ev->id_or_code, ev->timestamp_ns);
  }
  delete ev;
}

static void ensure_xc_input_tsfn_on_main(NapiEnv env) {
  if (!env || !g_vn.create_threadsafe_function || !g_vn.create_string_utf8) return;
  pthread_mutex_lock(&g_xc_tsfn_mu);
  if (!g_xc_input_tsfn) {
    NapiValue res_name = nullptr;
    if (g_vn.create_string_utf8(env, "hapsim_xc_input", 15, &res_name) == 0 && res_name) {
      void *tsfn = nullptr;
      if (g_vn.create_threadsafe_function(env, nullptr, nullptr, res_name, 0, 1,
                                          nullptr, nullptr, nullptr,
                                          xc_input_on_main_thread, &tsfn) == 0 && tsfn) {
        g_xc_input_tsfn = tsfn;
        g_js_main_thread = pthread_self();
        g_has_js_main_thread.store(true, std::memory_order_release);
      }
    }
  }
  pthread_mutex_unlock(&g_xc_tsfn_mu);
}

static bool resolve_video_napi() {
  if (g_vn.define_properties && g_vn.create_object) return true;
  g_vn.get_cb_info = (decltype(g_vn.get_cb_info))dlsym(RTLD_DEFAULT, "napi_get_cb_info");
  g_vn.typeof_val = (decltype(g_vn.typeof_val))dlsym(RTLD_DEFAULT, "napi_typeof");
  g_vn.get_value_string_utf8 = (decltype(g_vn.get_value_string_utf8))dlsym(RTLD_DEFAULT, "napi_get_value_string_utf8");
  g_vn.get_value_int32 = (decltype(g_vn.get_value_int32))dlsym(RTLD_DEFAULT, "napi_get_value_int32");
  g_vn.get_value_double = (decltype(g_vn.get_value_double))dlsym(RTLD_DEFAULT, "napi_get_value_double");
  g_vn.is_arraybuffer = (decltype(g_vn.is_arraybuffer))dlsym(RTLD_DEFAULT, "napi_is_arraybuffer");
  g_vn.get_arraybuffer_info = (decltype(g_vn.get_arraybuffer_info))dlsym(RTLD_DEFAULT, "napi_get_arraybuffer_info");
  g_vn.is_typedarray = (decltype(g_vn.is_typedarray))dlsym(RTLD_DEFAULT, "napi_is_typedarray");
  g_vn.get_typedarray_info = (decltype(g_vn.get_typedarray_info))dlsym(RTLD_DEFAULT, "napi_get_typedarray_info");
  g_vn.create_string_utf8 = (decltype(g_vn.create_string_utf8))dlsym(RTLD_DEFAULT, "napi_create_string_utf8");
  g_vn.create_int32 = (decltype(g_vn.create_int32))dlsym(RTLD_DEFAULT, "napi_create_int32");
  g_vn.create_double = (decltype(g_vn.create_double))dlsym(RTLD_DEFAULT, "napi_create_double");
  g_vn.get_boolean = (decltype(g_vn.get_boolean))dlsym(RTLD_DEFAULT, "napi_get_boolean");
  g_vn.create_object = (decltype(g_vn.create_object))dlsym(RTLD_DEFAULT, "napi_create_object");
  g_vn.create_array_with_length = (decltype(g_vn.create_array_with_length))dlsym(RTLD_DEFAULT, "napi_create_array_with_length");
  g_vn.set_element = (decltype(g_vn.set_element))dlsym(RTLD_DEFAULT, "napi_set_element");
  g_vn.set_named_property = (decltype(g_vn.set_named_property))dlsym(RTLD_DEFAULT, "napi_set_named_property");
  g_vn.wrap_obj = (decltype(g_vn.wrap_obj))dlsym(RTLD_DEFAULT, "napi_wrap");
  g_vn.define_properties = (decltype(g_vn.define_properties))dlsym(RTLD_DEFAULT, "napi_define_properties");
  g_vn.get_undefined = (decltype(g_vn.get_undefined))dlsym(RTLD_DEFAULT, "napi_get_undefined");
  g_vn.create_threadsafe_function =
      (decltype(g_vn.create_threadsafe_function))dlsym(RTLD_DEFAULT, "napi_create_threadsafe_function");
  g_vn.call_threadsafe_function =
      (decltype(g_vn.call_threadsafe_function))dlsym(RTLD_DEFAULT, "napi_call_threadsafe_function");
  return g_vn.define_properties != nullptr && g_vn.create_object != nullptr;
}

static bool extract_utf8(NapiEnv env, NapiValue val, std::string &out) {
  if (!val || !g_vn.typeof_val || !g_vn.get_value_string_utf8) return false;
  int vt = -1;
  if (g_vn.typeof_val(env, val, &vt) != 0) return false;
  if (vt == 4 /* napi_string */) {
    size_t len = 0;
    if (g_vn.get_value_string_utf8(env, val, nullptr, 0, &len) != 0) return false;
    out.resize(len + 1);
    size_t copied = 0;
    if (g_vn.get_value_string_utf8(env, val, &out[0], len + 1, &copied) != 0) return false;
    out.resize(copied);
    return true;
  }
  if (vt == 3 /* napi_number */ && g_vn.get_value_double) {
    double d = 0;
    if (g_vn.get_value_double(env, val, &d) == 0 && isfinite(d) && d >= 0) {
      char buf[64];
      snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(d));
      out = buf;
      return true;
    }
  }
  return false;
}

static uint64_t extract_surface_id(NapiEnv env, NapiValue val) {
  std::string s;
  if (!extract_utf8(env, val, s)) return 0;
  return parse_surface_id_str(s);
}

static int32_t extract_i32(NapiEnv env, NapiValue val, int32_t fallback) {
  if (!val || !g_vn.typeof_val || !g_vn.get_value_int32) return fallback;
  int vt = -1;
  if (g_vn.typeof_val(env, val, &vt) != 0 || vt != 3) return fallback;
  int32_t v = fallback;
  if (g_vn.get_value_int32(env, val, &v) != 0) return fallback;
  return v;
}

static double extract_f64(NapiEnv env, NapiValue val, double fallback) {
  if (!val || !g_vn.typeof_val || !g_vn.get_value_double) return fallback;
  int vt = -1;
  if (g_vn.typeof_val(env, val, &vt) != 0 || vt != 3) return fallback;
  double v = fallback;
  if (g_vn.get_value_double(env, val, &v) != 0 || !isfinite(v)) return fallback;
  return v;
}

static NapiValue make_str(NapiEnv env, const std::string &s) {
  NapiValue out = nullptr;
  g_vn.create_string_utf8(env, s.c_str(), s.size(), &out);
  return out;
}

static void set_prop_str(NapiEnv env, NapiValue obj, const char *k, const std::string &v) {
  g_vn.set_named_property(env, obj, k, make_str(env, v));
}

static void set_prop_i32(NapiEnv env, NapiValue obj, const char *k, int32_t v) {
  NapiValue nv = nullptr;
  g_vn.create_int32(env, v, &nv);
  g_vn.set_named_property(env, obj, k, nv);
}

static void set_prop_u64(NapiEnv env, NapiValue obj, const char *k, uint64_t v) {
  NapiValue nv = nullptr;
  g_vn.create_double(env, static_cast<double>(v), &nv);
  g_vn.set_named_property(env, obj, k, nv);
}

static void set_prop_bool(NapiEnv env, NapiValue obj, const char *k, bool v) {
  NapiValue nv = nullptr;
  g_vn.get_boolean(env, v, &nv);
  g_vn.set_named_property(env, obj, k, nv);
}

// 辅助生成高对比度动态测试彩条（随 frame_idx 水平滚动的白色亮条 + RGB 三段色块）
static void generate_test_pattern_rgba(std::vector<uint8_t> &out, int32_t w, int32_t h,
                                       int32_t frame_idx, int32_t variant) {
  out.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
  int32_t band_x = (w > 0) ? ((frame_idx * 17) % w) : 0;
  int32_t band_w = std::max<int32_t>(8, w / 10);
  for (int32_t y = 0; y < h; y++) {
    uint8_t *row = out.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
    int32_t third = (h > 0) ? (y * 3 / h) : 0;
    uint8_t base_r = 0, base_g = 0, base_b = 0;
    if ((variant & 1) == 0) {
      // 样式 0：上鲜绿 / 中亮青 / 下暖橙（高辨识度区分视频通道 1）
      if (third == 0) {
        base_r = 32; base_g = 210; base_b = 72;
      } else if (third == 1) {
        base_r = 24; base_g = 156; base_b = 245;
      } else {
        base_r = 245; base_g = 140; base_b = 28;
      }
    } else {
      // 样式 1：上亮紫 / 中金黄 / 下品红（高辨识度区分 Swiper 切换后的视频通道 2）
      if (third == 0) {
        base_r = 165; base_g = 48; base_b = 240;
      } else if (third == 1) {
        base_r = 245; base_g = 215; base_b = 30;
      } else {
        base_r = 235; base_g = 42; base_b = 148;
      }
    }
    for (int32_t x = 0; x < w; x++) {
      uint8_t r = base_r, g = base_g, b = base_b;
      int32_t dist = (x - band_x + w) % w;
      if (dist < band_w) {
        r = 250; g = 250; b = 250;
      }
      row[x * 4 + 0] = r;
      row[x * 4 + 1] = g;
      row[x * 4 + 2] = b;
      row[x * 4 + 3] = 255;
    }
  }
}

// ============================================================================
// 5. 内置 NAPI 方法实现
// ============================================================================
static NapiValue napi_video_alloc_surface_id(NapiEnv env, NapiCbInfo /*info*/) {
  uint64_t sid = g_next_surface_id.fetch_add(1, std::memory_order_relaxed);
  pthread_mutex_lock(&g_mgr_mu);
  get_or_create_surface_locked(sid);
  pthread_mutex_unlock(&g_mgr_mu);
  return make_str(env, std::to_string(sid));
}

static NapiValue napi_video_bind_current_node(NapiEnv env, NapiCbInfo info) {
  size_t argc = 3;
  NapiValue argv[3] = {nullptr, nullptr, nullptr};
  g_vn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);

  uint64_t surface_id = (argc >= 1) ? extract_surface_id(env, argv[0]) : 0;
  int32_t init_w = (argc >= 2) ? extract_i32(env, argv[1], 0) : 0;
  int32_t init_h = (argc >= 3) ? extract_i32(env, argv[2], 0) : 0;
  if (surface_id == 0) {
    surface_id = g_next_surface_id.fetch_add(1, std::memory_order_relaxed);
  }

  uint64_t rs_node_id = 0;
  std::shared_ptr<void> bound_rs_node;
  void *vsp = ace_view_stack_get_instance();
  void *frame_node = vsp ? ace_view_stack_get_main_frame_node(vsp) : nullptr;
  if (frame_node) {
    ensure_rs_offsets_detected();
    AceRefPtrRaw ref(frame_node);
    bound_rs_node = ace_component_snapshot_get_rs_node(&ref);
    if (bound_rs_node) {
      rs_node_id = *reinterpret_cast<const uint64_t *>(
          static_cast<const uint8_t *>(bound_rs_node.get()) + g_rs_node_id_offset);
    }
  }

  bool ok = (rs_node_id != 0);
  if (ok) {
    hapsim_video_bind_rs_node(surface_id, rs_node_id, init_w, init_h);
    pthread_mutex_lock(&g_mgr_mu);
    auto it = g_by_surface.find(surface_id);
    if (it != g_by_surface.end()) {
      it->second->weak_rs_node = bound_rs_node;
    }
    pthread_mutex_unlock(&g_mgr_mu);
  } else {
    fprintf(stderr,
            "[hapsim-video] bindCurrentNode failed: surfaceId=%llu vsp=%p frameNode=%p\n",
            static_cast<unsigned long long>(surface_id), vsp, frame_node);
  }

  NapiValue ret = nullptr;
  g_vn.create_object(env, &ret);
  set_prop_bool(env, ret, "ok", ok);
  set_prop_str(env, ret, "surfaceId", std::to_string(surface_id));
  set_prop_str(env, ret, "rsNodeId", std::to_string(rs_node_id));
  return ret;
}

static NapiValue napi_video_unbind_surface(NapiEnv env, NapiCbInfo info) {
  size_t argc = 1;
  NapiValue argv[1] = {nullptr};
  g_vn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  uint64_t sid = (argc >= 1) ? extract_surface_id(env, argv[0]) : 0;
  if (sid != 0) {
    hapsim_video_unbind_surface(sid);
  }
  NapiValue ret = nullptr;
  g_vn.get_boolean(env, sid != 0, &ret);
  return ret;
}

static NapiValue napi_video_set_surface_size(NapiEnv env, NapiCbInfo info) {
  size_t argc = 3;
  NapiValue argv[3] = {nullptr, nullptr, nullptr};
  g_vn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  uint64_t sid = (argc >= 1) ? extract_surface_id(env, argv[0]) : 0;
  int32_t w = (argc >= 2) ? extract_i32(env, argv[1], 0) : 0;
  int32_t h = (argc >= 3) ? extract_i32(env, argv[2], 0) : 0;
  if (sid != 0 && w > 0 && h > 0) {
    pthread_mutex_lock(&g_mgr_mu);
    auto st = get_or_create_surface_locked(sid);
    st->render_w = w;
    st->render_h = h;
    pthread_mutex_unlock(&g_mgr_mu);
    if (g_elf_register_surface) {
      g_elf_register_surface(sid, w, h);
    }
  }
  NapiValue ret = nullptr;
  g_vn.get_boolean(env, sid != 0 && w > 0 && h > 0, &ret);
  return ret;
}

static NapiValue napi_video_set_surface_rect(NapiEnv env, NapiCbInfo info) {
  size_t argc = 5;
  NapiValue argv[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
  g_vn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  uint64_t sid = (argc >= 1) ? extract_surface_id(env, argv[0]) : 0;
  double ox = (argc >= 2) ? extract_f64(env, argv[1], 0.0) : 0.0;
  double oy = (argc >= 3) ? extract_f64(env, argv[2], 0.0) : 0.0;
  int32_t w = (argc >= 4) ? extract_i32(env, argv[3], 0) : 0;
  int32_t h = (argc >= 5) ? extract_i32(env, argv[4], 0) : 0;
  void *xc = nullptr;
  if (sid != 0) {
    pthread_mutex_lock(&g_mgr_mu);
    auto st = get_or_create_surface_locked(sid);
    st->screen_x = static_cast<float>(ox);
    st->screen_y = static_cast<float>(oy);
    if (w > 0 && h > 0) {
      st->render_w = w;
      st->render_h = h;
      st->screen_w = static_cast<float>(w);
      st->screen_h = static_cast<float>(h);
      st->has_screen_rect = true;
    }
    xc = st->native_xcomponent;
    pthread_mutex_unlock(&g_mgr_mu);
    if (w > 0 && h > 0 && g_elf_register_surface) g_elf_register_surface(sid, w, h);
    if (xc && g_elf_xcomponent_set_offset) g_elf_xcomponent_set_offset(xc, ox, oy);
    if (xc && w > 0 && h > 0 && g_elf_xcomponent_resize) g_elf_xcomponent_resize(xc, w, h);
  }
  NapiValue ret = nullptr;
  g_vn.get_boolean(env, sid != 0, &ret);
  return ret;
}

static NapiValue napi_video_dispatch_touch(NapiEnv env, NapiCbInfo info) {
  size_t argc = 8;
  NapiValue argv[8] = {nullptr};
  g_vn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  uint64_t sid = (argc >= 1) ? extract_surface_id(env, argv[0]) : 0;
  int32_t type = (argc >= 2) ? extract_i32(env, argv[1], 0) : 0;
  float x = static_cast<float>((argc >= 3) ? extract_f64(env, argv[2], 0.0) : 0.0);
  float y = static_cast<float>((argc >= 4) ? extract_f64(env, argv[3], 0.0) : 0.0);
  float sx = static_cast<float>((argc >= 5) ? extract_f64(env, argv[4], x) : x);
  float sy = static_cast<float>((argc >= 6) ? extract_f64(env, argv[5], y) : y);
  int32_t pid = (argc >= 7) ? extract_i32(env, argv[6], 0) : 0;
  int64_t ts = (argc >= 8) ? static_cast<int64_t>(extract_f64(env, argv[7], 0.0)) : monotonic_ns();
  if (sid != 0) {
    pthread_mutex_lock(&g_mgr_mu);
    auto it = g_by_surface.find(sid);
    if (it != g_by_surface.end() && it->second) {
      it->second->last_js_touch_ns = monotonic_ns();
    }
    pthread_mutex_unlock(&g_mgr_mu);
  }
  int rc = hapsim_video_dispatch_touch(sid, type, x, y, sx, sy, pid, ts > 0 ? ts : monotonic_ns());
  NapiValue ret = nullptr;
  g_vn.get_boolean(env, rc == 0, &ret);
  return ret;
}

static NapiValue napi_video_dispatch_key(NapiEnv env, NapiCbInfo info) {
  size_t argc = 4;
  NapiValue argv[4] = {nullptr};
  g_vn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  uint64_t sid = (argc >= 1) ? extract_surface_id(env, argv[0]) : 0;
  int32_t action = (argc >= 2) ? extract_i32(env, argv[1], 0) : 0;
  int32_t code = (argc >= 3) ? extract_i32(env, argv[2], 0) : 0;
  int64_t ts = (argc >= 4) ? static_cast<int64_t>(extract_f64(env, argv[3], 0.0)) : monotonic_ns();
  int rc = hapsim_video_dispatch_key(sid, action, code, ts > 0 ? ts : monotonic_ns());
  NapiValue ret = nullptr;
  g_vn.get_boolean(env, rc == 0, &ret);
  return ret;
}

static NapiValue napi_video_set_aspect_mode(NapiEnv env, NapiCbInfo info) {
  size_t argc = 2;
  NapiValue argv[2] = {nullptr, nullptr};
  g_vn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  uint64_t sid = (argc >= 1) ? extract_surface_id(env, argv[0]) : 0;
  std::string mode;
  if (argc >= 2) extract_utf8(env, argv[1], mode);
  int m = kAspectCover;
  if (mode == "contain") m = kAspectContain;
  else if (mode == "fill") m = kAspectFill;
  if (sid != 0) {
    std::shared_ptr<VideoSurfaceState> st;
    pthread_mutex_lock(&g_mgr_mu);
    st = get_or_create_surface_locked(sid);
    st->aspect_mode = m;
    pthread_mutex_unlock(&g_mgr_mu);
    trigger_render_refresh(st, true);
  }
  NapiValue ret = nullptr;
  g_vn.get_boolean(env, sid != 0, &ret);
  return ret;
}

static NapiValue napi_video_submit_rgba_frame(NapiEnv env, NapiCbInfo info) {
  size_t argc = 5;
  NapiValue argv[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
  g_vn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);

  uint64_t sid = (argc >= 1) ? extract_surface_id(env, argv[0]) : 0;
  int32_t w = (argc >= 3) ? extract_i32(env, argv[2], 0) : 0;
  int32_t h = (argc >= 4) ? extract_i32(env, argv[3], 0) : 0;
  int32_t stride = (argc >= 5) ? extract_i32(env, argv[4], w * 4) : (w * 4);

  const uint8_t *data = nullptr;
  size_t byte_len = 0;
  if (argc >= 2 && argv[1]) {
    bool is_ab = false, is_ta = false;
    if (g_vn.is_arraybuffer && g_vn.is_arraybuffer(env, argv[1], &is_ab) == 0 && is_ab) {
      void *p = nullptr;
      if (g_vn.get_arraybuffer_info(env, argv[1], &p, &byte_len) == 0) {
        data = static_cast<const uint8_t *>(p);
      }
    } else if (g_vn.is_typedarray && g_vn.is_typedarray(env, argv[1], &is_ta) == 0 && is_ta) {
      int ta_type = 0;
      size_t ta_len = 0, ta_off = 0;
      void *p = nullptr;
      NapiValue ab = nullptr;
      if (g_vn.get_typedarray_info(env, argv[1], &ta_type, &ta_len, &p, &ab, &ta_off) == 0) {
        data = static_cast<const uint8_t *>(p);
        // 统一按 uint8 字节数保守估算（常见为 Uint8Array/Uint8ClampedArray）
        size_t elem_sz = (ta_type == 0 || ta_type == 1 || ta_type == 2) ? 1 :
                         (ta_type == 3 || ta_type == 4) ? 2 :
                         (ta_type == 5 || ta_type == 6 || ta_type == 7) ? 4 : 8;
        byte_len = ta_len * elem_sz;
      }
    }
  }

  int rc = -1;
  if (sid != 0 && data && w > 0 && h > 0 && stride >= w * 4 &&
      byte_len >= static_cast<size_t>(stride) * static_cast<size_t>(h)) {
    rc = hapsim_video_submit_frame(sid, data, w, h, stride, monotonic_ns());
  }

  NapiValue ret = nullptr;
  g_vn.get_boolean(env, rc == 0, &ret);
  return ret;
}

static NapiValue napi_video_submit_test_pattern(NapiEnv env, NapiCbInfo info) {
  size_t argc = 5;
  NapiValue argv[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
  g_vn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);

  uint64_t sid = (argc >= 1) ? extract_surface_id(env, argv[0]) : 0;
  int32_t w = (argc >= 2) ? extract_i32(env, argv[1], 320) : 320;
  int32_t h = (argc >= 3) ? extract_i32(env, argv[2], 568) : 568;
  int32_t frame_idx = (argc >= 4) ? extract_i32(env, argv[3], 0) : 0;
  int32_t variant = (argc >= 5) ? extract_i32(env, argv[4], 0) : 0;
  w = std::max<int32_t>(16, std::min<int32_t>(w, kMaxVideoDim));
  h = std::max<int32_t>(16, std::min<int32_t>(h, kMaxVideoDim));

  int rc = -1;
  if (sid != 0) {
    std::vector<uint8_t> rgba;
    generate_test_pattern_rgba(rgba, w, h, frame_idx, variant);
    rc = hapsim_video_submit_frame(sid, rgba.data(), w, h, w * 4, monotonic_ns());
  }
  NapiValue ret = nullptr;
  g_vn.get_boolean(env, rc == 0, &ret);
  return ret;
}

static NapiValue napi_video_request_frame(NapiEnv env, NapiCbInfo /*info*/) {
  std::shared_ptr<VideoSurfaceState> any_st;
  pthread_mutex_lock(&g_mgr_mu);
  if (!g_by_rs_node.empty()) any_st = g_by_rs_node.begin()->second;
  pthread_mutex_unlock(&g_mgr_mu);
  trigger_render_refresh(any_st, true);
  NapiValue ret = nullptr;
  g_vn.get_boolean(env, true, &ret);
  return ret;
}

static NapiValue napi_video_get_stats(NapiEnv env, NapiCbInfo /*info*/) {
  NapiValue root = nullptr;
  g_vn.create_object(env, &root);
  set_prop_u64(env, root, "boundSurfaces", g_bound_rs_count.load(std::memory_order_relaxed));
  set_prop_u64(env, root, "nativeXComponents", g_native_xc_count.load(std::memory_order_relaxed));
  set_prop_u64(env, root, "totalFramesSubmitted", g_total_submitted.load(std::memory_order_relaxed));
  set_prop_u64(env, root, "totalFramesDrawn", g_total_drawn.load(std::memory_order_relaxed));
  set_prop_u64(env, root, "totalTouchDispatched", g_total_touch_dispatched.load(std::memory_order_relaxed));
  set_prop_u64(env, root, "totalKeyDispatched", g_total_key_dispatched.load(std::memory_order_relaxed));

  std::vector<std::shared_ptr<VideoSurfaceState>> list;
  pthread_mutex_lock(&g_mgr_mu);
  list.reserve(g_by_surface.size());
  for (const auto &kv : g_by_surface) {
    list.push_back(kv.second);
  }
  pthread_mutex_unlock(&g_mgr_mu);

  NapiValue arr = nullptr;
  g_vn.create_array_with_length(env, list.size(), &arr);
  for (size_t i = 0; i < list.size(); i++) {
    const auto &st = list[i];
    NapiValue item = nullptr;
    g_vn.create_object(env, &item);
    set_prop_str(env, item, "surfaceId", std::to_string(st->surface_id));
    set_prop_str(env, item, "rsNodeId", std::to_string(st->rs_node_id));
    set_prop_i32(env, item, "renderW", st->render_w);
    set_prop_i32(env, item, "renderH", st->render_h);
    set_prop_i32(env, item, "screenX", static_cast<int32_t>(lroundf(st->screen_x)));
    set_prop_i32(env, item, "screenY", static_cast<int32_t>(lroundf(st->screen_y)));
    set_prop_i32(env, item, "screenW", static_cast<int32_t>(lroundf(st->screen_w)));
    set_prop_i32(env, item, "screenH", static_cast<int32_t>(lroundf(st->screen_h)));
    set_prop_bool(env, item, "hasNativeXComponent", st->native_xcomponent != nullptr);
    pthread_mutex_lock(&st->frame_mu);
    set_prop_i32(env, item, "frameW", st->frame_w);
    set_prop_i32(env, item, "frameH", st->frame_h);
    set_prop_u64(env, item, "submitCount", st->submit_count);
    set_prop_u64(env, item, "drawCount", st->draw_count);
    pthread_mutex_unlock(&st->frame_mu);
    g_vn.set_element(env, arr, static_cast<uint32_t>(i), item);
  }
  g_vn.set_named_property(env, root, "surfaces", arr);
  return root;
}

// 后台线程推帧压测器（模拟真实解码器在非 UI pthread 上高频推帧，检验线程安全与并发渲染）
struct BgStreamArgs {
  uint64_t surface_id;
  int32_t w;
  int32_t h;
  int32_t variant;
  int32_t fps;
  int32_t count;
};

static void *bg_stream_thread_main(void *arg) {
  std::unique_ptr<BgStreamArgs> a(static_cast<BgStreamArgs *>(arg));
  useconds_t sleep_us = static_cast<useconds_t>(1000000 / std::max<int32_t>(1, std::min<int32_t>(a->fps, 60)));
  std::vector<uint8_t> rgba;
  for (int32_t i = 0; i < a->count; i++) {
    generate_test_pattern_rgba(rgba, a->w, a->h, i + 1, a->variant);
    hapsim_video_submit_frame(a->surface_id, rgba.data(), a->w, a->h, a->w * 4, monotonic_ns());
    usleep(sleep_us);
  }
  return nullptr;
}

static NapiValue napi_video_start_bg_test_stream(NapiEnv env, NapiCbInfo info) {
  size_t argc = 6;
  NapiValue argv[6] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
  g_vn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  uint64_t sid = (argc >= 1) ? extract_surface_id(env, argv[0]) : 0;
  int32_t w = std::max<int32_t>(16, std::min<int32_t>((argc >= 2) ? extract_i32(env, argv[1], 360) : 360, kMaxVideoDim));
  int32_t h = std::max<int32_t>(16, std::min<int32_t>((argc >= 3) ? extract_i32(env, argv[2], 780) : 780, kMaxVideoDim));
  int32_t variant = (argc >= 4) ? extract_i32(env, argv[3], 0) : 0;
  int32_t fps = (argc >= 5) ? extract_i32(env, argv[4], 30) : 30;
  int32_t count = std::max<int32_t>(1, std::min<int32_t>((argc >= 6) ? extract_i32(env, argv[5], 30) : 30, 300));
  bool ok = false;
  if (sid != 0) {
    auto *args = new BgStreamArgs{sid, w, h, variant, fps, count};
    pthread_t tid;
    if (pthread_create(&tid, nullptr, bg_stream_thread_main, args) == 0) {
      pthread_detach(tid);
      ok = true;
    } else {
      delete args;
    }
  }
  NapiValue ret = nullptr;
  g_vn.get_boolean(env, ok, &ret);
  return ret;
}

static void noop_xcomponent_finalize(NapiEnv /*env*/, void * /*data*/, void * /*hint*/) {}

// OHOS 标准 XComponent({ id, type, libraryname }) 原生桥接：
// 1. 先查找/按需加载 libraryname 对应的 ELF .so（同时确保 libhapsim_elf.dylib 已初始化并绑定 g_elf_xcomponent_*）；
// 2. 通过 libhapsim_elf.dylib 创建绑定 surfaceId 的真 OH_NativeXComponent*；
// 3. 用 napi_wrap（必须传非空 finalize_cb，实锤 libace_napi._napi_wrap 0x294f0 拒收 NULL！）
//    挂到 exports["__NATIVE_XCOMPONENT_OBJ__"]；
// 4. 调用该 ELF .so 的 nm_register_func(env, exports)，
//    触发快手 libAemonPlayerNapi.so / 抖音 libttplayer.so 的 OH_NativeXComponent_RegisterCallback！
static NapiValue napi_video_attach_xcomponent_library(NapiEnv env, NapiCbInfo info) {
  size_t argc = 5;
  NapiValue argv[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
  g_vn.get_cb_info(env, info, &argc, argv, nullptr, nullptr);

  NapiValue exports = nullptr;
  g_vn.create_object(env, &exports);

  std::string xcomp_id, lib_name;
  if (argc >= 1) extract_utf8(env, argv[0], xcomp_id);
  uint64_t sid = (argc >= 2) ? extract_surface_id(env, argv[1]) : 0;
  if (argc >= 3) extract_utf8(env, argv[2], lib_name);
  int32_t w = (argc >= 4) ? extract_i32(env, argv[3], 1080) : 1080;
  int32_t h = (argc >= 5) ? extract_i32(env, argv[4], 1920) : 1920;

  if (sid == 0 || lib_name.empty()) {
    return exports;
  }

  void *reg_raw = hapsim_bridge_find_or_load_elf_napi_reg(lib_name.c_str());

  void *xc_ptr = nullptr;
  if (g_elf_xcomponent_create) {
    xc_ptr = g_elf_xcomponent_create(xcomp_id.c_str(), sid, w, h);
    if (xc_ptr) {
      pthread_mutex_lock(&g_mgr_mu);
      auto st = get_or_create_surface_locked(sid);
      if (st->native_xcomponent && st->native_xcomponent != xc_ptr && g_elf_xcomponent_destroy) {
        g_elf_xcomponent_destroy(st->native_xcomponent);
      }
      bool was_null = (st->native_xcomponent == nullptr);
      st->native_xcomponent = xc_ptr;
      if (was_null) g_native_xc_count.fetch_add(1, std::memory_order_release);
      if (g_focused_xc_surface.load(std::memory_order_relaxed) == 0) {
        g_focused_xc_surface.store(sid, std::memory_order_release);
      }
      pthread_mutex_unlock(&g_mgr_mu);
    }
  }

  NapiStatus wrap_st = -1;
  if (xc_ptr && g_vn.wrap_obj) {
    NapiValue xc_obj = nullptr;
    g_vn.create_object(env, &xc_obj);
    wrap_st = g_vn.wrap_obj(env, xc_obj, xc_ptr, noop_xcomponent_finalize, nullptr, nullptr);
    g_vn.set_named_property(env, exports, "__NATIVE_XCOMPONENT_OBJ__", xc_obj);
  }

  if (reg_raw) {
    using RegFn = NapiValue (*)(NapiEnv, NapiValue);
    fprintf(stderr,
            "[hapsim-video] attachXComponentLibrary: id='%s' surfaceId=%llu lib='%s' xc=%p wrap_st=%d reg=%p\n",
            xcomp_id.c_str(), static_cast<unsigned long long>(sid), lib_name.c_str(),
            xc_ptr, wrap_st, reg_raw);
    NapiValue res = reinterpret_cast<RegFn>(reg_raw)(env, exports);
    return res ? res : exports;
  }
  fprintf(stderr,
          "[hapsim-video] attachXComponentLibrary: library '%s' not found (id='%s' surfaceId=%llu xc=%p wrap_st=%d)\n",
          lib_name.c_str(), xcomp_id.c_str(), static_cast<unsigned long long>(sid), xc_ptr, wrap_st);
  return exports;
}

static NapiValue hapsim_video_napi_init(NapiEnv env, NapiValue exports) {
  if (!resolve_video_napi()) return exports;
  ensure_xc_input_tsfn_on_main(env);
  VideoNapiPropDesc props[] = {
      {"allocSurfaceId", nullptr, napi_video_alloc_surface_id, nullptr, nullptr, nullptr, 0, nullptr},
      {"bindCurrentNode", nullptr, napi_video_bind_current_node, nullptr, nullptr, nullptr, 0, nullptr},
      {"unbindSurface", nullptr, napi_video_unbind_surface, nullptr, nullptr, nullptr, 0, nullptr},
      {"setSurfaceSize", nullptr, napi_video_set_surface_size, nullptr, nullptr, nullptr, 0, nullptr},
      {"setSurfaceRect", nullptr, napi_video_set_surface_rect, nullptr, nullptr, nullptr, 0, nullptr},
      {"setAspectMode", nullptr, napi_video_set_aspect_mode, nullptr, nullptr, nullptr, 0, nullptr},
      {"dispatchTouch", nullptr, napi_video_dispatch_touch, nullptr, nullptr, nullptr, 0, nullptr},
      {"dispatchKey", nullptr, napi_video_dispatch_key, nullptr, nullptr, nullptr, 0, nullptr},
      {"submitRgbaFrame", nullptr, napi_video_submit_rgba_frame, nullptr, nullptr, nullptr, 0, nullptr},
      {"submitTestPattern", nullptr, napi_video_submit_test_pattern, nullptr, nullptr, nullptr, 0, nullptr},
      {"startBgTestStream", nullptr, napi_video_start_bg_test_stream, nullptr, nullptr, nullptr, 0, nullptr},
      {"attachXComponentLibrary", nullptr, napi_video_attach_xcomponent_library, nullptr, nullptr, nullptr, 0, nullptr},
      {"requestFrame", nullptr, napi_video_request_frame, nullptr, nullptr, nullptr, 0, nullptr},
      {"getStats", nullptr, napi_video_get_stats, nullptr, nullptr, nullptr, 0, nullptr},
  };
  g_vn.define_properties(env, exports, sizeof(props) / sizeof(props[0]), props);
  return exports;
}

static OhosNapiModule g_video_sys_mod = {
    1, 0, "", (ohos_napi_addon_register_func)hapsim_video_napi_init, "hapsim_video",
    nullptr, {nullptr, nullptr, nullptr, nullptr}
};
static OhosNapiModule g_video_app_mod = {
    1, 0, "", (ohos_napi_addon_register_func)hapsim_video_napi_init, "default/hapsim_video",
    nullptr, {nullptr, nullptr, nullptr, nullptr}
};

// libhapsim_elf.dylib 回调适配：直接承接 OH_NativeWindow FlushBuffer 与 ANGLE Metal eglSwapBuffers
static void on_elf_video_frame_cb(uint64_t surface_id, const uint8_t *rgba,
                                  int32_t width, int32_t height, int32_t stride,
                                  int64_t timestamp_ns, void * /*user*/) {
  hapsim_video_submit_frame(surface_id, rgba, width, height, stride, timestamp_ns);
}

}  // namespace

// ============================================================================
// 6. 对外公开 C API（供 libhapsim_bridge / libhapsim_elf / 媒体后端直调）
// ============================================================================
extern "C" {

__attribute__((visibility("default")))
int hapsim_video_bind_rs_node(uint64_t surface_id, uint64_t rs_node_id,
                              int32_t width, int32_t height) {
  if (surface_id == 0 || rs_node_id == 0) return -1;
  pthread_mutex_lock(&g_mgr_mu);
  auto st = get_or_create_surface_locked(surface_id);
  if (st->rs_node_id != 0 && st->rs_node_id != rs_node_id) {
    auto old_it = g_by_rs_node.find(st->rs_node_id);
    if (old_it != g_by_rs_node.end() && old_it->second == st) {
      g_by_rs_node.erase(old_it);
    }
  }
  st->rs_node_id = rs_node_id;
  if (width > 0 && width <= kMaxVideoDim) st->render_w = width;
  if (height > 0 && height <= kMaxVideoDim) st->render_h = height;
  g_by_rs_node[rs_node_id] = st;
  g_bound_rs_count.store(g_by_rs_node.size(), std::memory_order_release);
  bool has_frame = (st->latest_seq > 0);
  int32_t sync_w = st->render_w;
  int32_t sync_h = st->render_h;
  pthread_mutex_unlock(&g_mgr_mu);

  if (g_elf_register_surface) {
    g_elf_register_surface(surface_id, sync_w, sync_h);
  }
  fprintf(stderr,
          "[hapsim-video] bound surfaceId=%llu <-> rsNodeId=%llu (%dx%d, totalBound=%zu)\n",
          static_cast<unsigned long long>(surface_id),
          static_cast<unsigned long long>(rs_node_id),
          sync_w, sync_h, g_bound_rs_count.load(std::memory_order_relaxed));
  if (has_frame) {
    trigger_render_refresh(st, true);
  }
  return 0;
}

__attribute__((visibility("default")))
void hapsim_video_unbind_surface(uint64_t surface_id) {
  if (surface_id == 0) return;
  std::shared_ptr<VideoSurfaceState> removed;
  pthread_mutex_lock(&g_mgr_mu);
  auto it = g_by_surface.find(surface_id);
  if (it != g_by_surface.end()) {
    removed = it->second;
    uint64_t rsid = it->second->rs_node_id;
    if (rsid != 0) {
      auto rit = g_by_rs_node.find(rsid);
      if (rit != g_by_rs_node.end() && rit->second == it->second) {
        g_by_rs_node.erase(rit);
      }
    }
    g_by_surface.erase(it);
    g_bound_rs_count.store(g_by_rs_node.size(), std::memory_order_release);
  }
  pthread_mutex_unlock(&g_mgr_mu);

  if (removed && removed->native_xcomponent) {
    size_t prev_cnt = g_native_xc_count.load(std::memory_order_relaxed);
    if (prev_cnt > 0) g_native_xc_count.fetch_sub(1, std::memory_order_release);
    if (g_captured_touch_surface.load(std::memory_order_relaxed) == surface_id) {
      g_captured_touch_surface.store(0, std::memory_order_release);
    }
    if (g_focused_xc_surface.load(std::memory_order_relaxed) == surface_id) {
      g_focused_xc_surface.store(0, std::memory_order_release);
    }
    if (g_elf_xcomponent_destroy) {
      g_elf_xcomponent_destroy(removed->native_xcomponent);
    }
    removed->native_xcomponent = nullptr;
  }
  if (g_elf_unregister_surface) {
    g_elf_unregister_surface(surface_id);
  }
  trigger_render_refresh(removed, true);
}

__attribute__((visibility("default")))
int hapsim_video_submit_frame(uint64_t surface_id, const uint8_t *rgba,
                              int32_t width, int32_t height, int32_t stride,
                              int64_t /*timestamp_ns*/) {
  if (surface_id == 0 || !rgba || width <= 0 || height <= 0 ||
      width > kMaxVideoDim || height > kMaxVideoDim) {
    return -1;
  }
  if (stride <= 0) stride = width * 4;
  if (stride < width * 4) return -1;

  std::shared_ptr<VideoSurfaceState> st;
  pthread_mutex_lock(&g_mgr_mu);
  st = get_or_create_surface_locked(surface_id);
  bool is_bound = (st->rs_node_id != 0);
  pthread_mutex_unlock(&g_mgr_mu);

  size_t tight_stride = static_cast<size_t>(width) * 4u;
  size_t total_bytes = tight_stride * static_cast<size_t>(height);

  pthread_mutex_lock(&st->frame_mu);
  st->rgba.resize(total_bytes);
  if (static_cast<size_t>(stride) == tight_stride) {
    memcpy(st->rgba.data(), rgba, total_bytes);
  } else {
    for (int32_t y = 0; y < height; y++) {
      memcpy(st->rgba.data() + static_cast<size_t>(y) * tight_stride,
             rgba + static_cast<size_t>(y) * static_cast<size_t>(stride),
             tight_stride);
    }
  }
  st->frame_w = width;
  st->frame_h = height;
  st->frame_stride = static_cast<int32_t>(tight_stride);
  st->submit_count++;
  st->latest_seq++;
  bool first_submit = (st->submit_count == 1);
  pthread_mutex_unlock(&st->frame_mu);

  g_total_submitted.fetch_add(1, std::memory_order_relaxed);
  if (first_submit) {
    fprintf(stderr,
            "[hapsim-video] first frame submitted: surfaceId=%llu %dx%d bound=%d\n",
            static_cast<unsigned long long>(surface_id), width, height, is_bound ? 1 : 0);
  }

  if (is_bound) {
    trigger_render_refresh(st, first_submit);
  }
  return 0;
}

__attribute__((visibility("default")))
int hapsim_video_dispatch_touch(uint64_t surface_id, int32_t type, float x, float y,
                                float screen_x, float screen_y, int32_t pointer_id,
                                int64_t timestamp_ns) {
  if (surface_id == 0 || !g_elf_xcomponent_dispatch_touch) return -1;
  bool on_main = !g_has_js_main_thread.load(std::memory_order_acquire) ||
                 pthread_equal(pthread_self(), g_js_main_thread);
  if (!on_main && g_vn.call_threadsafe_function) {
    void *tsfn = nullptr;
    pthread_mutex_lock(&g_xc_tsfn_mu);
    tsfn = g_xc_input_tsfn;
    pthread_mutex_unlock(&g_xc_tsfn_mu);
    if (tsfn) {
      auto *ev = new XcInputEvent();
      ev->is_key = false;
      ev->surface_id = surface_id;
      ev->type_or_action = type;
      ev->x = x;
      ev->y = y;
      ev->screen_x = screen_x;
      ev->screen_y = screen_y;
      ev->id_or_code = pointer_id;
      ev->timestamp_ns = timestamp_ns;
      if (g_vn.call_threadsafe_function(tsfn, ev, 0 /* napi_tsfn_nonblocking */) == 0) {
        return 0;
      }
      delete ev;
      return -1;
    }
  }
  dispatch_xc_touch_direct(surface_id, type, x, y, screen_x, screen_y, pointer_id, timestamp_ns);
  return 0;
}

__attribute__((visibility("default")))
int hapsim_video_dispatch_key(uint64_t surface_id, int32_t action, int32_t code,
                              int64_t timestamp_ns) {
  if (surface_id == 0 || !g_elf_xcomponent_dispatch_key) return -1;
  bool on_main = !g_has_js_main_thread.load(std::memory_order_acquire) ||
                 pthread_equal(pthread_self(), g_js_main_thread);
  if (!on_main && g_vn.call_threadsafe_function) {
    void *tsfn = nullptr;
    pthread_mutex_lock(&g_xc_tsfn_mu);
    tsfn = g_xc_input_tsfn;
    pthread_mutex_unlock(&g_xc_tsfn_mu);
    if (tsfn) {
      auto *ev = new XcInputEvent();
      ev->is_key = true;
      ev->surface_id = surface_id;
      ev->type_or_action = action;
      ev->id_or_code = code;
      ev->timestamp_ns = timestamp_ns;
      if (g_vn.call_threadsafe_function(tsfn, ev, 0 /* napi_tsfn_nonblocking */) == 0) {
        return 0;
      }
      delete ev;
      return -1;
    }
  }
  dispatch_xc_key_direct(surface_id, action, code, timestamp_ns);
  return 0;
}

void hapsim_video_attach_elf_handle(void *elf_handle) {
  if (!elf_handle) return;
  auto set_cb = (void (*)(OhosVideoFrameCallback, void *))dlsym(elf_handle, "ohos_video_set_frame_callback");
  g_elf_register_surface = (void (*)(uint64_t, int32_t, int32_t))dlsym(elf_handle, "ohos_video_register_surface");
  g_elf_unregister_surface = (void (*)(uint64_t))dlsym(elf_handle, "ohos_video_unregister_surface");
  g_elf_xcomponent_create = (void *(*)(const char *, uint64_t, int32_t, int32_t))dlsym(elf_handle, "ohos_xcomponent_create");
  g_elf_xcomponent_resize = (void (*)(void *, int32_t, int32_t))dlsym(elf_handle, "ohos_xcomponent_resize");
  g_elf_xcomponent_destroy = (void (*)(void *))dlsym(elf_handle, "ohos_xcomponent_destroy");
  g_elf_xcomponent_set_offset = (void (*)(void *, double, double))dlsym(elf_handle, "ohos_xcomponent_set_offset");
  g_elf_xcomponent_dispatch_touch =
      (void (*)(void *, int32_t, float, float, float, float, int32_t, int64_t))
          dlsym(elf_handle, "ohos_xcomponent_dispatch_touch");
  g_elf_xcomponent_dispatch_key =
      (void (*)(void *, int32_t, int32_t, int64_t))dlsym(elf_handle, "ohos_xcomponent_dispatch_key");
  if (set_cb) {
    set_cb(on_elf_video_frame_cb, nullptr);
    fprintf(stderr,
            "[hapsim-video] attached to libhapsim_elf video bus (set_cb=%p reg=%p unreg=%p xc_create=%p xc_touch=%p xc_key=%p)\n",
            (void *)set_cb, (void *)g_elf_register_surface, (void *)g_elf_unregister_surface,
            (void *)g_elf_xcomponent_create, (void *)g_elf_xcomponent_dispatch_touch,
            (void *)g_elf_xcomponent_dispatch_key);
  }
  // 将已提前创建的 surface 尺寸同步给 ELF 视频总线
  if (g_elf_register_surface) {
    pthread_mutex_lock(&g_mgr_mu);
    for (const auto &kv : g_by_surface) {
      if (kv.second->render_w > 0 && kv.second->render_h > 0) {
        g_elf_register_surface(kv.first, kv.second->render_w, kv.second->render_h);
      }
    }
    pthread_mutex_unlock(&g_mgr_mu);
  }
}

void hapsim_video_set_rect_observer(HapsimVideoRectObserver cb) {
  g_rect_observer = cb;
}

void hapsim_video_set_draw_observer(HapsimVideoDrawObserver cb) {
  g_draw_observer = cb;
}

void hapsim_video_set_occlude_observer(HapsimVideoOccludeObserver cb) {
  g_occlude_observer = cb;
}

int64_t hapsim_video_get_last_rs_activity_ns(void) {
  return g_rs_last_activity_ns.load(std::memory_order_relaxed);
}

void hapsim_video_request_surface_refresh(uint64_t surface_id) {
  if (surface_id == 0) return;
  std::shared_ptr<VideoSurfaceState> st;
  pthread_mutex_lock(&g_mgr_mu);
  auto it = g_by_surface.find(surface_id);
  if (it != g_by_surface.end()) st = it->second;
  pthread_mutex_unlock(&g_mgr_mu);
  if (st) {
    trigger_render_refresh(st, true);
  }
}

int hapsim_video_is_surface_occluded(uint64_t surface_id) {
  if (surface_id == 0) return 0;
  int occluded = 0;
  int64_t now_ns = monotonic_ns();
  pthread_mutex_lock(&g_mgr_mu);
  auto it = g_by_surface.find(surface_id);
  if (it != g_by_surface.end() && it->second) {
    const auto &st = it->second;
    if (st->last_alpha < 0.02f) {
      occluded = 1;
    } else if (st->occluded_by_xc) {
      occluded = 1;
    } else if (st->occluded_by_overlay_ns > 0) {
      if (st->occluded_by_overlay_ns >= st->last_draw_ns) {
        // Same frame: overlay painted AFTER this surface.
        occluded = 1;
      } else if (st->occluded_by_overlay_ns >= st->prev_draw_ns &&
                 (now_ns - st->last_draw_ns) < 45000000LL) {
        // Previous frame was occluded and current frame just drew the surface;
        // hold hidden briefly until current frame finishes painting any overlay above it.
        occluded = 1;
      }
    }
  }
  pthread_mutex_unlock(&g_mgr_mu);
  return occluded;
}

void hapsim_video_set_pointer_observer(HapsimVideoPointerObserver cb) {
  g_pointer_observer = cb;
}

uint64_t hapsim_video_alloc_surface_id_c(void) {
  uint64_t sid = g_next_surface_id.fetch_add(1, std::memory_order_relaxed);
  pthread_mutex_lock(&g_mgr_mu);
  get_or_create_surface_locked(sid);
  pthread_mutex_unlock(&g_mgr_mu);
  return sid;
}

uint64_t hapsim_video_bind_current_frame_node(uint64_t surface_id, int32_t init_w, int32_t init_h) {
  if (surface_id == 0) return 0;
  uint64_t rs_node_id = 0;
  std::shared_ptr<void> bound_rs_node;
  void *vsp = ace_view_stack_get_instance();
  void *frame_node = vsp ? ace_view_stack_get_main_frame_node(vsp) : nullptr;
  if (frame_node) {
    ensure_rs_offsets_detected();
    AceRefPtrRaw ref(frame_node);
    bound_rs_node = ace_component_snapshot_get_rs_node(&ref);
    if (bound_rs_node) {
      rs_node_id = *reinterpret_cast<const uint64_t *>(
          static_cast<const uint8_t *>(bound_rs_node.get()) + g_rs_node_id_offset);
    }
  }
  if (rs_node_id != 0) {
    hapsim_video_bind_rs_node(surface_id, rs_node_id, init_w, init_h);
    pthread_mutex_lock(&g_mgr_mu);
    auto it = g_by_surface.find(surface_id);
    if (it != g_by_surface.end()) {
      it->second->weak_rs_node = bound_rs_node;
    }
    pthread_mutex_unlock(&g_mgr_mu);
  }
  return rs_node_id;
}

void hapsim_register_video_module(void) {
  if (g_video_napi_registered) return;
  auto reg_fn = (void (*)(OhosNapiModule *))dlsym(RTLD_DEFAULT, "napi_module_register");
  if (!reg_fn) return;
  resolve_video_napi();
  g_video_napi_registered = true;
  reg_fn(&g_video_sys_mod);
  reg_fn(&g_video_app_mod);
  fprintf(stderr, "[hapsim-video] registered builtin NAPI module 'hapsim_video'\n");
}

}  // extern "C"
