// Thin rendering hardware interface shared by the WebGL 2 and Vulkan backends.
//
// This is deliberately a capability/description layer, not a virtual call per
// draw: concrete backends (WebGL2 in TypeScript, Vulkan in C++) own their
// command recording and resource caches. Feature selection and quality
// profiles are driven by the runtime capabilities below, never by GPU names.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ie {
namespace rhi {

enum class Backend : uint8_t { Vulkan, OpenGLES, WebGL2 };

struct FormatSupport {
  bool rgba8 = true;
  bool rg8 = false;
  bool rg16f = false;
  bool rgba16f = false;
  bool r32f = false;
  bool depth24 = true;
  bool depth32f = false;
  bool stencil8 = true;
  bool bc7 = false;
  bool etc2 = false;
  bool astc4x4 = false;
  bool astc6x6 = false;
};

struct Capabilities {
  Backend backend = Backend::Vulkan;
  std::string deviceName;
  std::string apiVersion;  // e.g. "Vulkan 1.1"
  uint32_t vendorId = 0;
  uint32_t deviceId = 0;

  // Shader / pipeline.
  bool compute = false;
  bool indirectDraw = false;
  bool instancing = true;
  bool multiview = false;
  bool geometryShader = false;
  bool tessellation = false;
  bool wideLines = false;
  bool samplerAnisotropy = false;
  bool rgb10a2 = false;
  bool sRGBFramebuffer = false;

  // Limits.
  uint32_t maxTexture2D = 4096;
  uint32_t maxTexture3D = 512;
  uint32_t maxTextureArrayLayers = 256;
  uint32_t maxColorAttachments = 4;
  uint32_t maxUniformBufferSize = 65536;
  uint32_t maxPushConstantsSize = 128;
  uint32_t maxFramesInFlight = 2;
  uint64_t deviceMemoryBytes = 0;
  uint64_t deviceMemoryBudgetBytes = 0;

  FormatSupport formats;
  std::vector<std::string> extensions;

  bool supports(Backend b) const { return backend == b; }
};

/** Loads a bounded set of shared/config/device-profiles.json values. */
struct QualityProfile {
  std::string name;
  float renderScale = 1.0f;
  int targetFps = 60;
  int msaa = 0;
  bool motionBlur = true;
  bool lensFlare = true;
  bool focusVeil = true;
  int shadowResolution = 0;
  float shadowDistance = 0;
  float lodDistanceScale = 1.0f;
  float particleScale = 1.0f;
  std::string postQuality = "high";
  int textureBudgetMb = 256;
  float drawDistanceScale = 1.0f;
};

enum class Feature : uint8_t {
  FloatVelocityTarget,
  Sampler3D,
  ComputeCulling,
  IndirectDraw,
  Instancing,
  Multiview,
  AstcTexture,
  MsaaRenderTarget,
  MotionBlur,
};

inline bool hasFeature(const Capabilities& c, Feature f) {
  switch (f) {
    case Feature::FloatVelocityTarget: return c.formats.rg16f;
    case Feature::Sampler3D: return c.maxTexture3D > 0;
    case Feature::ComputeCulling: return c.compute;
    case Feature::IndirectDraw: return c.indirectDraw;
    case Feature::Instancing: return c.instancing;
    case Feature::Multiview: return c.multiview;
    case Feature::AstcTexture: return c.formats.astc4x4 || c.formats.astc6x6;
    case Feature::MsaaRenderTarget: return c.maxColorAttachments > 1;
    case Feature::MotionBlur: return c.formats.rg16f;
  }
  return false;
}

/** Minimal lifecycle contract implemented by each graphics backend. */
class Device {
 public:
  virtual ~Device() = default;
  virtual const Capabilities& capabilities() const = 0;
  virtual bool initialized() const = 0;
  /** Recreates swapchain/surface-bound resources only; CPU game state stays. */
  virtual void onSurfaceResized(uint32_t width, uint32_t height) = 0;
  /** Called when the surface/context is lost; resources are rebuilt later. */
  virtual void onSurfaceLost() = 0;
};

}  // namespace rhi
}  // namespace ie
