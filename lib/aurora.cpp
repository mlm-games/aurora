#include <aurora/aurora.h>
#include <aurora/aurora_readback.h>
#include <aurora/time.hpp>

#include <cstring>

#ifdef AURORA_ENABLE_GX
#include "gfx/resources.hpp"
#include "gfx/frame.hpp"
#include "gfx/efb.hpp"
#include "gfx/present_target.hpp"
#include "gfx/recording.hpp"
#include "gfx/render_worker.hpp"
#include "gx/command_processor.hpp"
#include "gx/fifo.hpp"
#include "gx/gx.hpp"
#include "gx/texture.hpp"
#include "imgui.hpp"
#include "webgpu/gpu.hpp"
#include "webgpu/gpu_prof.hpp"
#include <webgpu/webgpu_cpp.h>
#endif

#ifdef AURORA_ENABLE_RMLUI
#include "rmlui.hpp"
#endif

#include "gamepad.hpp"
#include "internal.hpp"
#include "thread.hpp"
#include "window.hpp"
#include "input/lifecycle.hpp"

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_init.h>
#include <magic_enum.hpp>
#include <mutex>

#include "system_info.hpp"
#include "tracy/Tracy.hpp"

namespace aurora {
AuroraFrameCallback g_frameCallback = nullptr;
wgpu::Texture g_hostPresentTexture;
AuroraConfig g_config;
bool g_hosted = false;
uint32_t g_sdlCustomEventsStart;
char g_gameName[4];

namespace {
constexpr Module Log{"aurora"};

#ifdef AURORA_ENABLE_GX
// GPU
using webgpu::g_device;
using webgpu::g_queue;

gx::fifo::ProcessingMode to_fifo_processing_mode(AuroraGxProcessingMode mode) noexcept {
  switch (mode) {
  case GX_PROCESSING_INLINE:
    return gx::fifo::ProcessingMode::Inline;
  case GX_PROCESSING_DRAIN:
    return gx::fifo::ProcessingMode::Drain;
  case GX_PROCESSING_THREAD:
  default:
    return gx::fifo::ProcessingMode::Thread;
  }
}
#endif

#ifdef AURORA_ENABLE_GX
constexpr std::array PreferredBackendOrder{
#ifdef ENABLE_BACKEND_WEBGPU
    BACKEND_WEBGPU,
#endif
#ifdef DAWN_ENABLE_BACKEND_D3D12
    BACKEND_D3D12,
#endif
#ifdef DAWN_ENABLE_BACKEND_METAL
    BACKEND_METAL,
#endif
#ifdef DAWN_ENABLE_BACKEND_VULKAN
    BACKEND_VULKAN,
#endif
#ifdef DAWN_ENABLE_BACKEND_D3D11
    BACKEND_D3D11,
#endif
// #ifdef DAWN_ENABLE_BACKEND_DESKTOP_GL
//     BACKEND_OPENGL,
// #endif
#ifdef DAWN_ENABLE_BACKEND_OPENGLES
    BACKEND_OPENGLES,
#endif
#ifdef DAWN_ENABLE_BACKEND_NULL
    BACKEND_NULL,
#endif
};
#else
constexpr std::array<AuroraBackend, 0> PreferredBackendOrder{};
#endif

std::mutex g_surfaceChangeMutex;
bool g_initialFrame = false;
bool g_gamepadInitialized = false;
#ifdef AURORA_ENABLE_GX
bool g_imguiFrame = false;

void initialize_ui(const AuroraWindowSize& size) {
  if (gfx::xfb_target() == gfx::InvalidPresentTarget) {
    return;
  }

  if (!imgui::is_initialized() && (window::get_sdl_window() || g_config.imGuiInitCallback)) {
    imgui::create_context();
    if (g_config.imGuiInitCallback) {
      g_config.imGuiInitCallback(&size);
    }
    imgui::initialize();
  }

#ifdef AURORA_ENABLE_RMLUI
  if (!rmlui::is_initialized()) {
    rmlui::initialize(size);
  }
#endif
}
#endif

AuroraInfo initialize(int argc, char* argv[], const AuroraConfig& config) noexcept {
  g_config = config;
  g_hosted = std::getenv("DUSK_HOST_HIDDEN") != nullptr;
  Log.info("Aurora initializing");
  log_system_information();
  if (g_config.appName == nullptr) {
    g_config.appName = "Aurora";
  } else {
    g_config.appName = strdup(g_config.appName);
  }
  if (g_config.userPath == nullptr) {
    g_config.userPath = SDL_GetPrefPath(nullptr, g_config.appName);
  } else {
    g_config.userPath = strdup(g_config.userPath);
  }
  if (g_config.cachePath == nullptr) {
    g_config.cachePath = SDL_GetPrefPath(nullptr, g_config.appName);
  } else {
    g_config.cachePath = strdup(g_config.cachePath);
  }
  if (g_config.resourcesPath == nullptr) {
    g_config.resourcesPath = SDL_GetBasePath();
  } else {
    g_config.resourcesPath = strdup(g_config.resourcesPath);
  }
  if (g_config.msaa == 0) {
    g_config.msaa = 1;
  }
  if (g_config.maxTextureAnisotropy == 0) {
    g_config.maxTextureAnisotropy = 16;
  }
  const bool managedWindow = g_config.surface.type == AURORA_SURFACE_SDL_MANAGED;
#ifdef AURORA_ENABLE_GX
  gfx::efb::initialize(g_config.surface);
#endif
  AURORA_ASSERT(window::initialize(), "Error initializing window");

  g_sdlCustomEventsStart = 0;
  if (SDL_WasInit(SDL_INIT_EVENTS)) {
    g_sdlCustomEventsStart = SDL_RegisterEvents(static_cast<int>(window::CustomEvent::End));
    AURORA_ASSERT(g_sdlCustomEventsStart != static_cast<uint32_t>(-1), "Failed to allocate user events: {}",
                  SDL_GetError());
  }
  AURORA_ASSERT(window::initialize_event_watch(), "Error initializing SDL event watch");

#ifdef AURORA_ENABLE_GX
  /* Attempt to create a window using the calling application's desired backend */
  AuroraBackend selectedBackend = config.desiredBackend;
  const auto tryBackend = [&](AuroraBackend backend) {
    if (managedWindow && !window::create_window(backend)) {
      return false;
    }
    if (webgpu::initialize(backend, config.allowCpuAdapter)) {
      return true;
    }
    if (managedWindow) {
      window::destroy_window();
    }
    return false;
  };
  bool initialized = selectedBackend != BACKEND_AUTO && tryBackend(selectedBackend);
  if (!initialized) {
    for (const auto backend : PreferredBackendOrder) {
      selectedBackend = backend;
      if (tryBackend(backend)) {
        initialized = true;
        break;
      }
    }
  }
  AURORA_ASSERT(initialized, "Error initializing graphics for surface type {}", static_cast<int>(config.surface.type));

  // Initialize SDL_Renderer for ImGui when we can't use a Dawn backend
  if (managedWindow && webgpu::g_backendType == wgpu::BackendType::Null) {
    AURORA_ASSERT(window::create_renderer(), "Failed to initialize SDL renderer: {}", SDL_GetError());
  }
#else
  AuroraBackend selectedBackend = BACKEND_NULL;
  if (managedWindow) {
    AURORA_ASSERT(window::create_window(BACKEND_NULL), "Error creating window: {}", SDL_GetError());
    AURORA_ASSERT(window::create_renderer(), "Failed to initialize SDL renderer: {}", SDL_GetError());
  }
#endif

  window::show_window();
  thread::set_current({
      .name = "Main thread",
      .affinity = thread::Affinity::SharedCache,
  });

#ifdef AURORA_ENABLE_GX
  gfx::initialize();
  gx::fifo::init(to_fifo_processing_mode(g_config.gxProcessingMode));
#endif
  const auto size = window::get_window_size();
  Log.info("Using framebuffer size {}x{} scale {}", size.fb_width, size.fb_height, size.scale);
#ifdef AURORA_ENABLE_GX
  initialize_ui(size);
#endif

  g_initialFrame = true;
  g_config.desiredBackend = selectedBackend;
  return {
      .backend = selectedBackend,
      .userPath = g_config.userPath,
      .cachePath = g_config.cachePath,
      .window = window::get_sdl_window(),
      .windowSize = size,
  };
}

void shutdown() noexcept {
  if (input::detail::wpad_shutdown) {
    input::detail::wpad_shutdown();
  }
#ifdef AURORA_ENABLE_GX
  gx::fifo::shutdown();
  gfx::render_worker::synchronize();
#ifdef AURORA_ENABLE_RMLUI
  rmlui::shutdown();
#endif
  imgui::shutdown();
  g_hostPresentTexture = {};
  gfx::shutdown();
  webgpu::shutdown();
#endif
  if (g_gamepadInitialized) {
    gamepad::shutdown();
  }
  g_gamepadInitialized = false;
  window::shutdown();
}

const AuroraEvent* update() noexcept {
  ZoneScoped;
  if (g_initialFrame) {
    g_initialFrame = false;
    if (window::surface_type() != AURORA_SURFACE_HEADLESS) {
      gamepad::initialize();
      g_gamepadInitialized = true;
    }
  }
  const auto* events = window::poll_events();
  if (input::detail::wpad_update) {
    input::detail::wpad_update();
  }
  return events;
}

bool begin_frame() noexcept {
  ZoneScoped;
#ifdef AURORA_ENABLE_GX
  if (!window::prepare_frame()) {
    return false;
  }

  // Apply pending viewport policy before beginning the frame
  gx::update();
  if (!gfx::begin_frame()) {
    return false;
  }

  const auto size = window::get_window_size();
  initialize_ui(size);
  g_imguiFrame = gfx::efb::applied_state().xfb.state && imgui::is_initialized();
  if (g_imguiFrame) {
    imgui::new_frame(size);
  }
  gx::fifo::begin_frame();
#endif
  return true;
}

#ifdef AURORA_ENABLE_GX
namespace {
using aurora::webgpu::create_copy_bind_group;
using aurora::webgpu::copy_pipeline;
using aurora::webgpu::create_render_texture;
using aurora::webgpu::resample;
using aurora::webgpu::resample_uniform;

webgpu::TextureWithSampler g_hostResample;
wgpu::Buffer g_hostResampleUniforms;

uint32_t scissor_coord(float value, uint32_t extent) {
  const auto clamped = std::clamp(value, 0.f, static_cast<float>(extent));
  return static_cast<uint32_t>(std::lround(clamped));
}

// The host owns the surface, so the frame lands in a texture the host reads back
// with aurora_read_swapchain_rgba8. Resample then blit, as the surface targets
// do, so the configured resampler still applies.
void present_to_host(wgpu::CommandEncoder& encoder, const wgpu::BindGroup& rmlBindGroup, bool rmlOverlay,
                     const imgui::DrawData& drawData) {
  const auto efb = gfx::efb::applied_state();
  const uint32_t targetWidth = efb.xfb.size.native_fb_width;
  const uint32_t targetHeight = efb.xfb.size.native_fb_height;
  const auto format = gfx::color_format();
  if (!g_hostPresentTexture || g_hostPresentTexture.GetWidth() != targetWidth ||
      g_hostPresentTexture.GetHeight() != targetHeight) {
    const wgpu::TextureDescriptor descriptor{
        .label = "Aurora host presentation",
        .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc,
        .size = {targetWidth, targetHeight, 1},
        .format = format,
    };
    g_hostPresentTexture = g_device.CreateTexture(&descriptor);
  }
  if (!g_hostPresentTexture) {
    return;
  }

  auto source = gfx::detail::xfb_present_source();
  const auto viewport = webgpu::calculate_present_viewport(efb.xfb.size.native_fb_width, efb.xfb.size.native_fb_height,
                                                          source.size.width, source.size.height);
  const auto width = std::max(1u, static_cast<uint32_t>(std::lround(viewport.width)));
  const auto height = std::max(1u, static_cast<uint32_t>(std::lround(viewport.height)));
  if (!g_hostResample.view || g_hostResample.size.width != width || g_hostResample.size.height != height ||
      g_hostResample.format != format) {
    g_hostResample = webgpu::create_render_texture(width, height, false);
  }
  if (g_hostResample.view) {
    if (!g_hostResampleUniforms) {
      const wgpu::BufferDescriptor descriptor{
          .label = "Aurora host resample uniforms",
          .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst,
          .size = AURORA_ALIGN(sizeof(webgpu::ResampleUniformBlock), 16),
      };
      g_hostResampleUniforms = g_device.CreateBuffer(&descriptor);
    }
    if (g_hostResampleUniforms) {
      const auto uniforms = webgpu::resample_uniform(width, height);
      g_queue.WriteBuffer(g_hostResampleUniforms, 0, &uniforms, sizeof(uniforms));
      webgpu::resample(encoder, source, g_hostResample, g_hostResampleUniforms, 0);
      source = g_hostResample;
    }
  }

  const wgpu::RenderPassColorAttachment attachment{
      .view = g_hostPresentTexture.CreateView(),
      .loadOp = wgpu::LoadOp::Clear,
      .storeOp = wgpu::StoreOp::Store,
  };
  const wgpu::RenderPassDescriptor passDescriptor{
      .label = "Host present",
      .colorAttachmentCount = 1,
      .colorAttachments = &attachment,
  };
  auto pass = encoder.BeginRenderPass(&passDescriptor);
  pass.SetViewport(viewport.left, viewport.top, viewport.width, viewport.height, 0.f, 1.f);
  const auto x = scissor_coord(std::floor(viewport.left), targetWidth);
  const auto y = scissor_coord(std::floor(viewport.top), targetHeight);
  pass.SetScissorRect(x, y, scissor_coord(std::ceil(viewport.left + viewport.width), targetWidth) - x,
                      scissor_coord(std::ceil(viewport.top + viewport.height), targetHeight) - y);
  pass.SetPipeline(webgpu::copy_pipeline(format));
  pass.SetBindGroup(0, rmlBindGroup && !rmlOverlay ? rmlBindGroup : webgpu::create_copy_bind_group(source));
  pass.Draw(3);
  if (rmlBindGroup && rmlOverlay) {
    pass.SetPipeline(webgpu::copy_pipeline(format, true));
    pass.SetBindGroup(0, rmlBindGroup);
    pass.Draw(3);
  }
  if (drawData) {
    const wgpu::RenderPassColorAttachment overlayAttachment{
        .view = g_hostPresentTexture.CreateView(),
        .loadOp = wgpu::LoadOp::Load,
        .storeOp = wgpu::StoreOp::Store,
    };
    const wgpu::RenderPassDescriptor overlayDescriptor{
        .label = "Host present ImGui",
        .colorAttachmentCount = 1,
        .colorAttachments = &overlayAttachment,
    };
    auto overlay = encoder.BeginRenderPass(&overlayDescriptor);
    overlay.SetViewport(0.f, 0.f, static_cast<float>(targetWidth), static_cast<float>(targetHeight), 0.f, 1.f);
    imgui::render(overlay, drawData);
    overlay.End();
  }
  pass.End();
}
}  // namespace
#endif

void end_frame() noexcept {
  ZoneScoped;
#ifdef AURORA_ENABLE_GX
  gx::fifo::drain();
  gx::fifo::end_frame();
  gx::texture::end_frame();
  gfx::finish();
  imgui::DrawData drawData;
  if (g_imguiFrame) {
    drawData = imgui::freeze();
    g_imguiFrame = false;
  }
  const auto efb = gfx::efb::applied_state();
  wgpu::BindGroup rmlBindGroup;
  bool rmlOverlay = false;
#ifdef AURORA_ENABLE_RMLUI
  if (efb.xfb.state && efb.xfb.size.native_fb_width && efb.xfb.size.native_fb_height && rmlui::is_initialized()) {
    const auto source = gfx::detail::xfb_present_source();
    const auto viewport = webgpu::calculate_present_viewport(
        efb.xfb.size.native_fb_width, efb.xfb.size.native_fb_height, source.size.width, source.size.height);
    auto rmlFrame = rmlui::record_frame(viewport, source);
    rmlBindGroup = std::move(rmlFrame.bindGroup);
    rmlOverlay = rmlFrame.overlay;
  }
#endif
  if (!g_hosted) {
    gfx::detail::record_xfb_present(std::move(drawData), std::move(rmlBindGroup), rmlOverlay);
  }
  gfx::end_frame([drawData, rmlBindGroup, rmlOverlay](
                     wgpu::CommandEncoder& encoder, std::vector<gfx::AfterSubmitCallback> callbacks) {
    if (g_hosted) {
      present_to_host(encoder, rmlBindGroup, rmlOverlay, drawData);
    }

    constexpr wgpu::CommandBufferDescriptor cmdBufDescriptor{.label = "Redraw command buffer"};
    const auto commands = encoder.Finish(&cmdBufDescriptor);
    {
      ZoneScopedN("Queue Submit");
      g_queue.Submit(1, &commands);
    }
    if (g_hosted && g_frameCallback != nullptr) {
      g_frameCallback();
    }
    webgpu::gpu_prof::after_submit();
    for (auto& callback : callbacks) {
      callback();
    }
  });

    TracyPlotConfig("aurora: lastVertSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastUniformSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastIndexSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastStorageSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastTextureUploadSize", tracy::PlotFormatType::Memory, false, true, 0);

    const auto& stats = gfx::detail::resources().stats;
    TracyPlot("aurora: queuedPipelines", static_cast<int64_t>(stats.queuedPipelines));
    TracyPlot("aurora: createdPipelines", static_cast<int64_t>(stats.createdPipelines));
    TracyPlot("aurora: drawCallCount", static_cast<int64_t>(stats.drawCallCount));
    TracyPlot("aurora: mergedDrawCallCount", static_cast<int64_t>(stats.mergedDrawCallCount));
    TracyPlot("aurora: lastVertSize", static_cast<int64_t>(stats.lastVertSize));
    TracyPlot("aurora: lastUniformSize", static_cast<int64_t>(stats.lastUniformSize));
    TracyPlot("aurora: lastIndexSize", static_cast<int64_t>(stats.lastIndexSize));
    TracyPlot("aurora: lastStorageSize", static_cast<int64_t>(stats.lastStorageSize));
    TracyPlot("aurora: lastTextureUploadSize", static_cast<int64_t>(stats.lastTextureUploadSize));

#endif
}
} // namespace
} // namespace aurora

// C API bindings
AuroraInfo aurora_initialize(int argc, char* argv[], const AuroraConfig* config) {
  return aurora::initialize(argc, argv, *config);
}
void aurora_shutdown() { aurora::shutdown(); }
const AuroraEvent* aurora_update() { return aurora::update(); }
bool aurora_begin_frame() { return aurora::begin_frame(); }
void aurora_end_frame() { aurora::end_frame(); }
static bool read_frame_rgba8(uint8_t* dst, uint32_t capacity, uint32_t* width, uint32_t* height, bool usePresent) {
#ifdef AURORA_ENABLE_GX
  using namespace aurora::webgpu;
  if (dst == nullptr || width == nullptr || height == nullptr || !aurora::webgpu::g_device ||
      !aurora::webgpu::g_queue) {
    return false;
  }
  aurora::webgpu::TextureWithSampler source;
  if (usePresent) {
    if (!aurora::g_hostPresentTexture) {
      return false;
    }
    source.texture = aurora::g_hostPresentTexture;
    source.size.width = aurora::g_hostPresentTexture.GetWidth();
    source.size.height = aurora::g_hostPresentTexture.GetHeight();
    source.format = aurora::gfx::color_format();
  } else {
    source = aurora::gfx::detail::xfb_present_source();
    if (!source.texture || source.size.width == 0 || source.size.height == 0) {
      return false;
    }
  }
  const uint32_t w = source.size.width;
  const uint32_t h = source.size.height;
  if (w * h * 4 > capacity) {
    return false;
  }
  const uint32_t bytesPerRow = ((w * 4 + 255) / 256) * 256;
  const wgpu::BufferDescriptor readbackDescriptor{
      .label = "Aurora host frame readback",
      .usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead,
      .size = static_cast<uint64_t>(bytesPerRow) * h,
  };
  auto readback = g_device.CreateBuffer(&readbackDescriptor);
  auto encoder = g_device.CreateCommandEncoder();
  const wgpu::TexelCopyTextureInfo sourceInfo{
      .texture = source.texture,
      .aspect = wgpu::TextureAspect::All,
  };
  const wgpu::TexelCopyBufferInfo destinationInfo{
      .layout = {.bytesPerRow = bytesPerRow, .rowsPerImage = h},
      .buffer = readback,
  };
  const wgpu::Extent3D size{.width = w, .height = h, .depthOrArrayLayers = 1};
  encoder.CopyTextureToBuffer(&sourceInfo, &destinationInfo, &size);
  const wgpu::CommandBufferDescriptor descriptor{};
  const auto commands = encoder.Finish(&descriptor);
  const wgpu::CommandBuffer* submitList = &commands;
  g_queue.Submit(1, submitList);
  bool mapped = false;
  const auto future = readback.MapAsync(
      wgpu::MapMode::Read, 0, readbackDescriptor.size, wgpu::CallbackMode::WaitAnyOnly,
      [&mapped](wgpu::MapAsyncStatus status, wgpu::StringView) { mapped = status == wgpu::MapAsyncStatus::Success; });
  g_instance.WaitAny(future, UINT64_MAX);
  if (!mapped) {
    return false;
  }
  const auto* pixels = static_cast<const uint8_t*>(readback.GetConstMappedRange());
  const bool bgra = source.format == wgpu::TextureFormat::BGRA8Unorm ||
                      source.format == wgpu::TextureFormat::BGRA8UnormSrgb;
  for (uint32_t y = 0; y < h; ++y) {
    const auto* row = pixels + static_cast<size_t>(y) * bytesPerRow;
    auto* out = dst + static_cast<size_t>(y) * w * 4;
    if (bgra) {
      for (uint32_t x = 0; x < w; ++x) {
        out[x * 4] = row[x * 4 + 2];
        out[x * 4 + 1] = row[x * 4 + 1];
        out[x * 4 + 2] = row[x * 4];
        out[x * 4 + 3] = 255;
      }
    } else {
      memcpy(out, row, w * 4);
      for (uint32_t x = 0; x < w; ++x) {
        out[x * 4 + 3] = 255;
      }
    }
  }
  readback.Unmap();
  readback.Destroy();
  *width = w;
  *height = h;
  return true;
#else
  (void)dst;
  (void)capacity;
  (void)width;
  (void)height;
  return false;
#endif
}
bool aurora_read_frame_rgba8(uint8_t* dst, uint32_t capacity, uint32_t* width, uint32_t* height) {
  return read_frame_rgba8(dst, capacity, width, height, false);
}
bool aurora_read_swapchain_rgba8(uint8_t* dst, uint32_t capacity, uint32_t* width, uint32_t* height) {
  return read_frame_rgba8(dst, capacity, width, height, true);
}
void aurora_set_frame_callback(AuroraFrameCallback callback) { aurora::g_frameCallback = callback; }
AuroraBackend aurora_get_backend() { return aurora::g_config.desiredBackend; }
const AuroraBackend* aurora_get_available_backends(size_t* count) {
  if (count != nullptr) {
    *count = aurora::PreferredBackendOrder.size();
  }
  return aurora::PreferredBackendOrder.data();
}
void aurora_set_log_level(AuroraLogLevel level) { aurora::g_config.logLevel = level; }
void aurora_set_pause_on_focus_lost(bool value) { aurora::g_config.pauseOnFocusLost = value; }
void aurora_set_background_input(bool value) {
  aurora::g_config.allowJoystickBackgroundEvents = value;
  aurora::window::set_background_input(value);
}
void aurora_set_resampler(AuroraSampler sampler) {
#ifdef AURORA_ENABLE_GX
  aurora::webgpu::set_resampler(sampler);
#else
  (void)sampler;
#endif
}
void aurora_set_timescale(float scale) { aurora::time::set_scale(scale); }
float aurora_get_timescale() { return aurora::time::scale(); }

namespace aurora::input::detail {
void (*wpad_update)() = nullptr;
void (*wpad_shutdown)() = nullptr;
} // namespace aurora::input::detail
