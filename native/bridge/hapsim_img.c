// hapsim_img.c - 超轻量 macOS ImageIO JPEG/PNG -> BGRA / PNG 解码库 (零外部 SDK 依赖)
// 供 Python PreviewerRuntime 通过 ctypes 毫秒级调用，不加载 libace_compatible.dylib。

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int hapsim_decode_image_to_bgra(const uint8_t *src_data, size_t src_len,
                                uint8_t *out_bgra, size_t out_cap,
                                int *out_w, int *out_h, size_t *out_needed) {
  if (!src_data || src_len == 0) return -1;
  CFDataRef cf_data = CFDataCreateWithBytesNoCopy(
      kCFAllocatorDefault, src_data, (CFIndex)src_len, kCFAllocatorNull);
  if (!cf_data) return -2;

  CGImageSourceRef src = CGImageSourceCreateWithData(cf_data, NULL);
  CFRelease(cf_data);
  if (!src) return -3;

  CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
  CFRelease(src);
  if (!img) return -4;

  size_t w = CGImageGetWidth(img);
  size_t h = CGImageGetHeight(img);
  size_t needed = w * h * 4;
  if (out_w) *out_w = (int)w;
  if (out_h) *out_h = (int)h;
  if (out_needed) *out_needed = needed;

  if (!out_bgra || out_cap < needed) {
    CGImageRelease(img);
    return 1;
  }

  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGBitmapInfo bi = (CGBitmapInfo)kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaPremultipliedFirst;
  CGContextRef ctx = CGBitmapContextCreate(out_bgra, w, h, 8, w * 4, cs, bi);
  CGColorSpaceRelease(cs);
  if (!ctx) {
    CGImageRelease(img);
    return -5;
  }

  CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), img);
  CGContextRelease(ctx);
  CGImageRelease(img);
  return 0;
}

int hapsim_save_jpeg_as_png(const uint8_t *jpeg_data, size_t jpeg_len, const char *png_path) {
  if (!jpeg_data || jpeg_len == 0 || !png_path || !png_path[0]) return -1;
  CFDataRef cf_data = CFDataCreateWithBytesNoCopy(
      kCFAllocatorDefault, jpeg_data, (CFIndex)jpeg_len, kCFAllocatorNull);
  if (!cf_data) return -2;
  CGImageSourceRef src = CGImageSourceCreateWithData(cf_data, NULL);
  CFRelease(cf_data);
  if (!src) return -3;
  CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
  CFRelease(src);
  if (!img) return -4;

  CFURLRef url = CFURLCreateFromFileSystemRepresentation(
      kCFAllocatorDefault, (const UInt8 *)png_path, (CFIndex)strlen(png_path), false);
  if (!url) {
    CGImageRelease(img);
    return -5;
  }
  CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
  CFRelease(url);
  if (!dst) {
    CGImageRelease(img);
    return -6;
  }
  CGImageDestinationAddImage(dst, img, NULL);
  bool ok = CGImageDestinationFinalize(dst);
  CFRelease(dst);
  CGImageRelease(img);
  return ok ? 0 : -7;
}
