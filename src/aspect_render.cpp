#include <atomic>
#include <bit>
#include <cstdint>

#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include "aspect_ratio.h"
#include "guest_map.h"
#include "save_diagnostics.h"
#include "settings.h"
#include "upscaling.h"

namespace {

mua::AspectRatio ConfiguredAspect() {
  static const mua::AspectRatio aspect = mua::ParseAspectRatio(REXCVAR_GET(mua_aspect_ratio));
  return aspect;
}

mua::WindowSize UpscaledBackBufferFor(mua::WindowSize canvas) {
  return mua::UpscaledBackBuffer(REXCVAR_GET(mua_native_1080p) ? mua::kNative1080p : canvas, mua::ActiveUpscaler(),
                                 mua::ParseUpscaleQuality(REXCVAR_GET(mua_upscale_quality)));
}

std::atomic<bool> g_back_buffer_upscaled{false};

}  // namespace

// Codegen midasm hooks (overrides.toml) in the device creation, where the title sets up an HD video mode: the back
// buffer size is in r11 and r10, and the display aspect in f13.
void mua_aspect_back_buffer(PPCRegister& width, PPCRegister& height) {
  const mua::AspectRatio aspect = ConfiguredAspect();
  if (width.s32 != mua::kHdBackBufferWidth || height.s32 != mua::kHdBackBufferHeight) {
    if (aspect != mua::AspectRatio::k16x9 || mua::ActiveUpscaler() != mua::Upscaler::kOff) {
      REXLOG_WARN("Guest back buffer is {}x{}, not the expected {}x{}; keeping it", width.s32, height.s32,
                  mua::kHdBackBufferWidth, mua::kHdBackBufferHeight);
    }
    return;
  }
  const mua::WindowSize canvas{mua::BackBufferWidthFor(aspect, width.s32, height.s32), height.s32};
  const mua::WindowSize back_buffer = UpscaledBackBufferFor(canvas);
  if (back_buffer.width != width.s32 || back_buffer.height != height.s32) {
    width.s64 = back_buffer.width;
    height.s64 = back_buffer.height;
    g_back_buffer_upscaled = back_buffer.width != canvas.width || back_buffer.height != canvas.height;
    REXLOG_INFO("Guest back buffer: {}x{} ({}, canvas {}x{})", back_buffer.width, back_buffer.height,
                mua::InfoFor(aspect).key, canvas.width, canvas.height);
  }
}

// Codegen midasm hook (overrides.toml) in the engine's D3D presentation parameters, where a fullscreen back buffer
// that matches no supported display mode falls back to the video mode (MUA1 sub_824FE4C8, Gold sub_825186D0,
// MUA2 sub_82271DF8 — same mode-list scan and native fallback in all three, just renamed registers in MUA2).
void mua_upscale_device_back_buffer(PPCRegister& width, PPCRegister& height) {
  if (!g_back_buffer_upscaled) {
    return;
  }
  const mua::WindowSize canvas = mua::VideoModeSize(ConfiguredAspect());
  if (width.s32 != canvas.width || height.s32 != canvas.height) {
    REXLOG_WARN("Device back buffer falls back to {}x{}, not the expected {}x{}; keeping it", width.s32, height.s32,
                canvas.width, canvas.height);
    return;
  }
  const mua::WindowSize back_buffer = UpscaledBackBufferFor(canvas);
  width.s64 = back_buffer.width;
  height.s64 = back_buffer.height;
  REXLOG_INFO("Guest back buffer: device {}x{} instead of display mode {}x{}", back_buffer.width, back_buffer.height,
              canvas.width, canvas.height);
}

void mua_aspect_display_aspect(PPCRegister& game_aspect) {
  const mua::AspectRatio aspect = ConfiguredAspect();
  const double display_aspect = mua::DisplayAspectFor(aspect, game_aspect.f64);
  if (display_aspect != game_aspect.f64) {
    game_aspect.f64 = display_aspect;
    REXLOG_INFO("Guest display aspect: {:.4f} ({})", display_aspect, mua::InfoFor(aspect).key);
  }
}

#if MUA_GUEST_HAS_TEXT_SCALE
REX_EXTERN(MUA_GUEST_ORIGINAL(MUA_GUEST_TEXT_SCALE));

// Stores what one back buffer pixel measures on the display's 512x384 canvas, which only the text code reads. Text is
// placed on that canvas but its glyphs have a size in pixels, so in a back buffer of another size than the game's 720
// lines it would come out smaller (1080p) or larger (FSR 1's reduced ones). Measured as if there were 720 lines, it
// keeps its size.
REX_HOOK_RAW(MUA_GUEST_TEXT_SCALE) {
  constexpr uint32_t kBackBufferHeight = 488;
  constexpr uint32_t kPixelWidth = 520;
  constexpr uint32_t kPixelHeight = 524;
  const uint32_t display = ctx.r3.u32;
  MUA_GUEST_ORIGINAL(MUA_GUEST_TEXT_SCALE)(ctx, base);
  const uint32_t height = mua::LoadBE32(base, display + kBackBufferHeight);
  if (!g_back_buffer_upscaled || !height) {
    return;
  }
  const float scale = float(height) / float(mua::kHdBackBufferHeight);
  for (const uint32_t offset : {kPixelWidth, kPixelHeight}) {
    const float pixel = std::bit_cast<float>(mua::LoadBE32(base, display + offset));
    mua::StoreBE32(base, display + offset, std::bit_cast<uint32_t>(pixel * scale));
  }
  REXLOG_INFO("Guest text: drawn for {} lines in a back buffer of {}", mua::kHdBackBufferHeight, height);
}

REX_EXTERN(MUA_GUEST_ORIGINAL(MUA_GUEST_IS_HD_DISPLAY));

// Whether the back buffer has at least 720 lines, or the title loads its small standard-definition fonts. FSR 1's
// reduced back buffers stand for the HD picture they are scaled up to.
REX_HOOK_RAW(MUA_GUEST_IS_HD_DISPLAY) {
  if (g_back_buffer_upscaled) {
    ctx.r3.u64 = 1;
    return;
  }
  MUA_GUEST_ORIGINAL(MUA_GUEST_IS_HD_DISPLAY)(ctx, base);
}
#endif  // MUA_GUEST_HAS_TEXT_SCALE
