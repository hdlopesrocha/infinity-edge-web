#include "vulkan_renderer.h"

#include <android/log.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <set>

#include "platform_services.h"
#include "swappy/swappyVk.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "InfinityEdge", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "InfinityEdge", __VA_ARGS__)

namespace {

void setErr(std::string* err, const std::string& msg) {
  if (err) *err = msg;
}

VkResult vkCheck(VkResult r, const char* what, std::string* err) {
  if (r != VK_SUCCESS) {
    LOGE("%s failed: %d", what, static_cast<int>(r));
    if (err) *err = std::string(what) + " failed (" + std::to_string(static_cast<int>(r)) + ")";
  }
  return r;
}

const char* kVertSpv = ".vert.spv";
const char* kFragSpv = ".frag.spv";

// ------------------------------------------------------------ Perlin noise
void makePerm(uint32_t seed, uint8_t p[512]) {
  uint8_t base[256];
  for (int i = 0; i < 256; ++i) base[i] = static_cast<uint8_t>(i);
  uint32_t s = seed;
  auto next = [&]() {
    s = s * 1664525u + 1013904223u;
    return s;
  };
  for (int i = 255; i > 0; --i) {
    const int j = static_cast<int>(next() % static_cast<uint32_t>(i + 1));
    const uint8_t t = base[i];
    base[i] = base[j];
    base[j] = t;
  }
  for (int i = 0; i < 512; ++i) p[i] = base[i & 255];
}

float fade(float t) { return t * t * t * (t * (t * 6 - 15) + 10); }
float lerp(float a, float b, float t) { return a + (b - a) * t; }

float grad3(int hash, float x, float y, float z) {
  const int h = hash & 15;
  const float u = h < 8 ? x : y;
  const float v = h < 4 ? y : (h == 12 || h == 14 ? x : z);
  return ((h & 1) == 0 ? u : -u) + ((h & 2) == 0 ? v : -v);
}

float perlin3(float x, float y, float z, const uint8_t p[512], int period = 256) {
  const int fx = static_cast<int>(std::floor(x)), fy = static_cast<int>(std::floor(y)), fz = static_cast<int>(std::floor(z));
  auto wrap = [period](int v) { int r = v % period; return r < 0 ? r + period : r; };
  const int X = wrap(fx), Y = wrap(fy), Z = wrap(fz);
  const float xf = x - fx, yf = y - fy, zf = z - fz;
  const float u = fade(xf), v = fade(yf), w = fade(zf);
  const int A = p[X] + Y, AA = p[A & 255] + Z, AB = p[(A + 1) & 255] + Z;
  const int B = p[(X + 1) & 255] + Y, BA = p[B & 255] + Z, BB = p[(B + 1) & 255] + Z;
  const float x1 = lerp(grad3(p[AA & 255], xf, yf, zf), grad3(p[BA & 255], xf - 1, yf, zf), u);
  const float x2 = lerp(grad3(p[AB & 255], xf, yf - 1, zf), grad3(p[BB & 255], xf - 1, yf - 1, zf), u);
  const float y1 = lerp(x1, x2, v);
  const float x3 = lerp(grad3(p[(AA + 1) & 255], xf, yf, zf - 1), grad3(p[(BA + 1) & 255], xf - 1, yf, zf - 1), u);
  const float x4 = lerp(grad3(p[(AB + 1) & 255], xf, yf - 1, zf - 1), grad3(p[(BB + 1) & 255], xf - 1, yf - 1, zf - 1), u);
  const float y2 = lerp(x3, x4, v);
  return lerp(y1, y2, w);
}

float fbm3(float x, float y, float z, const uint8_t p[512], int octaves = 4) {
  float sum = 0, amp = 0.5f, f = 1, norm = 0;
  for (int o = 0; o < octaves; ++o) {
    sum += amp * perlin3(x * f, y * f, z * f, p);
    norm += amp;
    amp *= 0.5f;
    f *= 2;
  }
  return sum / norm;
}

float smoothstepf(float e0, float e1, float x) {
  const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
  return t * t * (3 - 2 * t);
}

float perlinCloudAlpha(float u, float v, const uint8_t p[512], float z) {
  const float dx = u * 2 - 1, dy = v * 2 - 1;
  const float r = std::sqrt(dx * dx + dy * dy);
  const float warp = fbm3(u * 1.25f + 0.3f, v * 1.25f + 0.7f, z + 2, p, 3);
  const float rr = r * (0.8f + 0.42f * warp);
  const float detail = fbm3(u * 3.4f + 1.1f, v * 3.4f + 2.7f, z, p, 6);
  const float fine = fbm3(u * 7 + 4.2f, v * 7 + 0.9f, z + 4.3f, p, 4);
  const float shape = 0.5f + 0.5f * (detail * 0.7f + fine * 0.3f);
  const float mask = 1 - smoothstepf(0.12f, 0.92f, rr);
  return smoothstepf(0.45f, 0.58f, shape + 0.06f * mask) * mask;
}

void fillPassDeps(VkSubpassDependency deps[2]) {
  deps[0] = {};
  deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
  deps[0].dstSubpass = 0;
  // Subpass dependencies only name graphics-pipeline stages (transfer work
  // is recorded outside render passes); including TRANSFER_BIT here trips
  // VkRenderPass validation on strict drivers.
  deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
  deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
  deps[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
  deps[1] = {};
  deps[1].srcSubpass = 0;
  deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
  deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
  deps[1].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
  deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  deps[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
}

}  // namespace

VulkanRenderer::VulkanRenderer() = default;
VulkanRenderer::~VulkanRenderer() { shutdown(); }

bool VulkanRenderer::init(ANativeWindow* window, const AssetLoader* assets, std::string* err) {
  assets_ = assets;
  std::string layoutText;
  if (!assets_->readText("shaders/shader_layout.json", &layoutText)) {
    setErr(err, "missing shaders/shader_layout.json");
    return false;
  }
  try {
    shaderLayout_ = ie::Json::parse(layoutText);
  } catch (const std::exception& e) {
    setErr(err, std::string("shader_layout.json: ") + e.what());
    return false;
  }
  if (!createInstance(err)) return false;
  if (!pickDevice(err)) return false;
  if (!createDevice(err)) return false;
  if (!createFrames(err)) return false;
  // Fullscreen triangle (-1,-1), (3,-1), (-1,3) for UI/post quads.
  {
    const float tri[6] = {-1, -1, 3, -1, -1, 3};
    if (!createDeviceBuffer(tri, sizeof(tri), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &fullscreenVb_, err)) {
      return false;
    }
  }
  // Static unit billboard quad: corners (-1,-1),(-1,1),(1,-1),(-1,1),(1,1),(1,-1).
  {
    const float quad[12] = {-1, -1, -1, 1, 1, -1, -1, 1, 1, 1, 1, -1};
    if (!createDeviceBuffer(quad, sizeof(quad), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &bbqQuadVb_, err)) {
      return false;
    }
  }
  // Double-buffered dynamic HUD textures (one per frame in flight).
  for (int i = 0; i < 2; ++i) {
    ImageData blank;
    blank.width = static_cast<int>(hudWidth_);
    blank.height = static_cast<int>(hudHeight_);
    blank.rgba.assign(static_cast<size_t>(hudWidth_) * hudHeight_ * 4, 0);
    auto t = std::make_unique<Texture>();
    std::string terr;
    if (!createTextureFromImage(blank, t.get(), "__hud__", &terr)) {
      setErr(err, "HUD texture init: " + terr);
      return false;
    }
    uiFrameTextures_[i] = std::move(t);
  }
  // Generated 3D Perlin noise + cloud sprites (shared by smoke/plume/clouds).
  if (!createGeneratedTextures(err)) return false;
  // Additive plume cone and glow sphere meshes (same shapes as the Web Draw).
  {
    std::vector<float> pos, nor, uv;
    std::vector<uint32_t> idx;
    const int segments = 14;
    for (int i = 0; i <= segments; ++i) {
      const float a = (static_cast<float>(i) / segments) * 6.28318530718f;
      const float cx = std::cos(a), cz = std::sin(a);
      const float base[8] = {cx * 0.5f, 0, cz * 0.5f, cx, 0.35f, cz, static_cast<float>(i) / segments, 0};
      const float tip[8] = {cx * 0.06f, 1, cz * 0.06f, cx, 0.9f, cz, static_cast<float>(i) / segments, 1};
      pos.insert(pos.end(), base, base + 8);
      pos.insert(pos.end(), tip, tip + 8);
    }
    for (int i = 0; i < segments; ++i) {
      const uint32_t a = i * 2, b = a + 1, c = a + 2, d = a + 3;
      idx.insert(idx.end(), {a, c, b, b, c, d});
    }
    if (!createMeshFromArrays(pos, idx, &plumeMesh_, err)) return false;

    pos.clear(); idx.clear();
    const int rings = 8, segs = 12;
    for (int y = 0; y <= rings; ++y) {
      const float v = static_cast<float>(y) / rings;
      const float phi = v * 3.14159265358979323846f;
      for (int x = 0; x <= segs; ++x) {
        const float u = static_cast<float>(x) / segs;
        const float theta = u * 6.28318530717958647692f;
        const float nx = std::sin(phi) * std::cos(theta);
        const float ny = std::cos(phi);
        const float nz = std::sin(phi) * std::sin(theta);
        const float vert[8] = {nx, ny, nz, nx, ny, nz, u, v};
        pos.insert(pos.end(), vert, vert + 8);
      }
    }
    for (int y = 0; y < rings; ++y) {
      for (int x = 0; x < segs; ++x) {
        const uint32_t a = y * (segs + 1) + x;
        const uint32_t b = a + segs + 1;
        idx.insert(idx.end(), {a, b, a + 1, a + 1, b, b + 1});
      }
    }
    if (!createMeshFromArrays(pos, idx, &glowMesh_, err)) return false;
  }
  if (!setWindow(window, err)) return false;
  LOGI("Vulkan renderer initialized: %s", deviceInfo_.c_str());
  return true;
}

bool VulkanRenderer::createInstance(std::string* err) {
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "InfinityEdge";
  app.applicationVersion = VK_MAKE_VERSION(1, 0, 1);
  app.pEngineName = "InfinityEdge Native";
  app.engineVersion = VK_MAKE_VERSION(1, 0, 0);
  app.apiVersion = VK_API_VERSION_1_1;

  const char* exts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  ici.enabledExtensionCount = 2;
  ici.ppEnabledExtensionNames = exts;
  return vkCheck(vkCreateInstance(&ici, nullptr, &instance_), "vkCreateInstance", err) == VK_SUCCESS;
}

bool VulkanRenderer::pickDevice(std::string* err) {
  uint32_t count = 0;
  vkEnumeratePhysicalDevices(instance_, &count, nullptr);
  if (count == 0) {
    setErr(err, "no Vulkan physical device");
    return false;
  }
  std::vector<VkPhysicalDevice> devices(count);
  vkEnumeratePhysicalDevices(instance_, &count, devices.data());
  for (VkPhysicalDevice pd : devices) {
    uint32_t qcount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcount, nullptr);
    std::vector<VkQueueFamilyProperties> qprops(qcount);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcount, qprops.data());
    int graphics = -1;
    for (uint32_t i = 0; i < qcount; ++i) {
      if (qprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
        graphics = static_cast<int>(i);
        break;
      }
    }
    if (graphics < 0) continue;
    // Find a surface-compatible queue.
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(pd, &props);
    if (props.apiVersion < VK_API_VERSION_1_0) continue;
    physical_ = pd;
    queueFamily_ = static_cast<uint32_t>(graphics);
    gpuTimestampSupported_ = qprops[graphics].timestampValidBits > 0 &&
                             props.limits.timestampPeriod > 0.0f;
    gpuTimestampPeriodNs_ = props.limits.timestampPeriod > 0.0f ? props.limits.timestampPeriod : 1.0f;
    caps_ = ie::rhi::Capabilities{};
    caps_.backend = ie::rhi::Backend::Vulkan;
    caps_.deviceName = props.deviceName;
    caps_.vendorId = props.vendorID;
    caps_.deviceId = props.deviceID;
    caps_.apiVersion = "Vulkan " + std::to_string(VK_VERSION_MAJOR(props.apiVersion)) + "." +
                       std::to_string(VK_VERSION_MINOR(props.apiVersion));
    caps_.maxTexture2D = props.limits.maxImageDimension2D;
    caps_.maxTexture3D = props.limits.maxImageDimension3D;
    caps_.maxTextureArrayLayers = props.limits.maxImageArrayLayers;
    caps_.maxColorAttachments = props.limits.maxColorAttachments;
    caps_.maxUniformBufferSize = props.limits.maxUniformBufferRange;
    caps_.maxPushConstantsSize = props.limits.maxPushConstantsSize;
    caps_.maxFramesInFlight = kFramesInFlight;

    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(pd, &features);
    caps_.samplerAnisotropy = features.samplerAnisotropy == VK_TRUE;
    caps_.wideLines = features.wideLines == VK_TRUE;
    caps_.geometryShader = features.geometryShader == VK_TRUE;
    caps_.tessellation = features.tessellationShader == VK_TRUE;

    // Device extensions (swapchain + optional features).
    uint32_t ecount = 0;
    vkEnumerateDeviceExtensionProperties(pd, nullptr, &ecount, nullptr);
    std::vector<VkExtensionProperties> eprops(ecount);
    vkEnumerateDeviceExtensionProperties(pd, nullptr, &ecount, eprops.data());
    bool hasSwapchain = false;
    for (const auto& e : eprops) {
      caps_.extensions.emplace_back(e.extensionName);
      if (std::strcmp(e.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) hasSwapchain = true;
    }
    if (!hasSwapchain) {
      physical_ = VK_NULL_HANDLE;
      continue;
    }

    auto formatBits = [&](VkFormat f) {
      VkFormatProperties fp{};
      vkGetPhysicalDeviceFormatProperties(pd, f, &fp);
      return fp.optimalTilingFeatures;
    };
    caps_.formats.rgba8 = (formatBits(VK_FORMAT_R8G8B8A8_UNORM) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    caps_.formats.rg8 = (formatBits(VK_FORMAT_R8G8_UNORM) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    caps_.formats.rg16f = (formatBits(VK_FORMAT_R16G16_SFLOAT) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
    caps_.formats.rgba16f = (formatBits(VK_FORMAT_R16G16B16A16_SFLOAT) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
    caps_.formats.r32f = (formatBits(VK_FORMAT_R32_SFLOAT) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
    caps_.formats.depth24 = (formatBits(VK_FORMAT_D24_UNORM_S8_UINT) & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
    caps_.formats.depth32f = (formatBits(VK_FORMAT_D32_SFLOAT) & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
    caps_.formats.bc7 = (formatBits(VK_FORMAT_BC7_UNORM_BLOCK) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    caps_.formats.etc2 = (formatBits(VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    caps_.formats.astc4x4 = (formatBits(VK_FORMAT_ASTC_4x4_UNORM_BLOCK) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    caps_.formats.astc6x6 = (formatBits(VK_FORMAT_ASTC_6x6_UNORM_BLOCK) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;

    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    memProps_ = mp;
    uint64_t heapBytes = 0;
    for (uint32_t i = 0; i < mp.memoryHeapCount; ++i) {
      if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) heapBytes += mp.memoryHeaps[i].size;
    }
    caps_.deviceMemoryBytes = heapBytes;
    caps_.deviceMemoryBudgetBytes = heapBytes;

    deviceInfo_ = caps_.deviceName + " | " + caps_.apiVersion +
                  (caps_.formats.rg16f ? " | RG16F" : "") +
                  (caps_.formats.astc4x4 ? " | ASTC4x4" : "") +
                  (caps_.formats.etc2 ? " | ETC2" : "");
    return true;
  }
  setErr(err, "no suitable Vulkan device (graphics + swapchain)");
  return false;
}

bool VulkanRenderer::createDevice(std::string* err) {
  const float priority = 1.0f;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = queueFamily_;
  qci.queueCount = 1;
  qci.pQueuePriorities = &priority;
  // Ask SwappyVk which device extensions it wants (e.g. display timing) and
  // enable them alongside VK_KHR_swapchain.
  uint32_t availCount = 0;
  vkEnumerateDeviceExtensionProperties(physical_, nullptr, &availCount, nullptr);
  std::vector<VkExtensionProperties> availProps(availCount);
  if (availCount) vkEnumerateDeviceExtensionProperties(physical_, nullptr, &availCount, availProps.data());
  uint32_t swappyExtCount = 0;
  SwappyVk_determineDeviceExtensions(physical_, availCount, availProps.data(), &swappyExtCount, nullptr);
  std::vector<std::vector<char>> swappyExtStorage(
      swappyExtCount, std::vector<char>(VK_MAX_EXTENSION_NAME_SIZE + 1, '\0'));
  std::vector<char*> swappyExtNames(swappyExtCount, nullptr);
  for (uint32_t i = 0; i < swappyExtCount; ++i) swappyExtNames[i] = swappyExtStorage[i].data();
  if (swappyExtCount) {
    SwappyVk_determineDeviceExtensions(physical_, availCount, availProps.data(), &swappyExtCount,
                                       swappyExtNames.data());
  }
  std::vector<const char*> exts = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  for (uint32_t i = 0; i < swappyExtCount; ++i) {
    const char* name = swappyExtNames[i];
    if (name && name[0] && std::strcmp(name, VK_KHR_SWAPCHAIN_EXTENSION_NAME) != 0) exts.push_back(name);
  }
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  dci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
  dci.ppEnabledExtensionNames = exts.data();
  if (vkCheck(vkCreateDevice(physical_, &dci, nullptr, &device_), "vkCreateDevice", err) != VK_SUCCESS) {
    return false;
  }
  vkGetDeviceQueue(device_, queueFamily_, 0, &queue_);
  SwappyVk_setQueueFamilyIndex(device_, queue_, queueFamily_);
  swappyDeviceRegistered_ = true;
  SwappyVk_setAutoSwapInterval(false);
  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.queueFamilyIndex = queueFamily_;
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  if (vkCheck(vkCreateCommandPool(device_, &pci, nullptr, &commandPool_), "vkCreateCommandPool", err) != VK_SUCCESS) {
    return false;
  }
  {
    VkCommandBufferAllocateInfo uai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    uai.commandPool = commandPool_;
    uai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    uai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(device_, &uai, &uploadCmd_) != VK_SUCCESS) {
      setErr(err, "upload command buffer allocation failed");
      return false;
    }
    VkFenceCreateInfo ufi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    ufi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    if (vkCreateFence(device_, &ufi, nullptr, &uploadFence_) != VK_SUCCESS) {
      setErr(err, "upload fence creation failed");
      return false;
    }
    VkPipelineCacheCreateInfo pcci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    if (vkCreatePipelineCache(device_, &pcci, nullptr, &pipelineCache_) != VK_SUCCESS) {
      LOGE("pipeline cache creation failed; pipelines will compile without cache");
      pipelineCache_ = VK_NULL_HANDLE;
    }
  }
  if (gpuTimestampSupported_) {
    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpci.queryCount = 6;  // frame start/end + first-eye sky/scene/bb/post-end
    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
      if (vkCreateQueryPool(device_, &qpci, nullptr, &gpuQueryPools_[i]) != VK_SUCCESS) {
        for (uint32_t j = 0; j < kFramesInFlight; ++j) {
          if (gpuQueryPools_[j]) {
            vkDestroyQueryPool(device_, gpuQueryPools_[j], nullptr);
            gpuQueryPools_[j] = VK_NULL_HANDLE;
          }
        }
        gpuTimestampSupported_ = false;
        break;
      }
    }
  }
  LOGI("GPU timestamps: %s", gpuTimestampSupported_ ? "enabled" : "unavailable");
  return true;
}

bool VulkanRenderer::createSurface(ANativeWindow* window, std::string* err) {
  VkAndroidSurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
  sci.window = window;
  if (vkCheck(vkCreateAndroidSurfaceKHR(instance_, &sci, nullptr, &surface_), "vkCreateAndroidSurfaceKHR", err) != VK_SUCCESS) {
    return false;
  }
  VkBool32 supported = VK_FALSE;
  vkGetPhysicalDeviceSurfaceSupportKHR(physical_, queueFamily_, surface_, &supported);
  if (!supported) {
    setErr(err, "queue family cannot present to Android surface");
    return false;
  }
  return true;
}

bool VulkanRenderer::createSwapchain(std::string* err) {
  VkSurfaceCapabilitiesKHR sc{};
  vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, surface_, &sc);
  uint32_t fcount = 0;
  vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &fcount, nullptr);
  std::vector<VkSurfaceFormatKHR> formats(fcount);
  vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &fcount, formats.data());
  if (formats.empty()) {
    setErr(err, "surface has no formats");
    return false;
  }
  VkSurfaceFormatKHR chosen = formats[0];
  const VkFormat wanted[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB};
  for (VkFormat w : wanted) {
    for (const auto& f : formats) {
      if (f.format == w) {
        chosen = f;
        break;
      }
    }
    if (chosen.format == w) break;
  }
  // Prefer UNORM presentation to match WebGL's non-sRGB output behaviour.
  for (const auto& f : formats) {
    if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) {
      chosen = f;
      break;
    }
  }
  swapFormat_ = chosen.format;

  VkExtent2D ext = sc.currentExtent;
  if (sc.currentExtent.width == 0 || sc.currentExtent.width == UINT32_MAX) {
    ext.width = static_cast<uint32_t>(ANativeWindow_getWidth(window_));
    ext.height = static_cast<uint32_t>(ANativeWindow_getHeight(window_));
  }
  ext.width = std::max(sc.minImageExtent.width, std::min(sc.maxImageExtent.width, ext.width));
  ext.height = std::max(sc.minImageExtent.height, std::min(sc.maxImageExtent.height, ext.height));
  if (ext.width == 0) ext.width = 1;
  if (ext.height == 0) ext.height = 1;
  extent_ = ext;

  uint32_t imgCount = sc.minImageCount + 1;
  if (sc.maxImageCount > 0 && imgCount > sc.maxImageCount) imgCount = sc.maxImageCount;

  VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
  ci.surface = surface_;
  ci.minImageCount = imgCount;
  ci.imageFormat = chosen.format;
  ci.imageColorSpace = chosen.colorSpace;
  ci.imageExtent = ext;
  ci.imageArrayLayers = 1;
  ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
  ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  // FIFO is universally supported and gives stable frame pacing.
  ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
  ci.clipped = VK_TRUE;
  ci.oldSwapchain = swapchain_;
  if (vkCheck(vkCreateSwapchainKHR(device_, &ci, nullptr, &swapchain_), "vkCreateSwapchainKHR", err) != VK_SUCCESS) {
    return false;
  }
  if (ci.oldSwapchain) {
    vkDestroySwapchainKHR(device_, ci.oldSwapchain, nullptr);
  }
  // Frame pacing via Android Game SDK SwappyVk (Choreographer + presentation
  // timing); falls back to vkQueuePresentKHR when JNI context/Swappy is absent.
  swappySwapchainActive_ = false;
  appliedSwapNs_ = 0;
  {
    JNIEnv* senv = nullptr;
    jobject sactivity = nullptr;
    if (ieSwappyJni(&senv, &sactivity)) {
      uint64_t refreshNs = 0;
      const bool valid = SwappyVk_initAndGetRefreshCycleDuration(senv, sactivity, physical_, device_, swapchain_,
                                                                  &refreshNs);
      if (senv && senv->ExceptionCheck()) senv->ExceptionClear();
      SwappyVk_setWindow(device_, swapchain_, window_);
      SwappyVk_setSwapIntervalNS(device_, swapchain_, desiredSwapNs_);
      appliedSwapNs_ = desiredSwapNs_;
      swappySwapchainActive_ = true;
      swappyStatus_ = valid ? "enabled" : "enabled (refresh unverified)";
      LOGI("Swappy frame pacing enabled: refresh=%s%.2fms swap=%.2fms", valid ? "" : "unverified ",
           static_cast<double>(refreshNs) / 1.0e6, static_cast<double>(desiredSwapNs_) / 1.0e6);
    } else {
      swappyStatus_ = "disabled (no JNI activity)";
      LOGI("Swappy frame pacing disabled: no JNI activity context");
    }
  }
  uint32_t count = 0;
  vkGetSwapchainImagesKHR(device_, swapchain_, &count, nullptr);
  swapImages_.resize(count);
  vkGetSwapchainImagesKHR(device_, swapchain_, &count, swapImages_.data());
  swapViews_.resize(count);
  for (uint32_t i = 0; i < count; ++i) {
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = swapImages_[i];
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = swapFormat_;
    vci.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                      VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(device_, &vci, nullptr, &swapViews_[i]) != VK_SUCCESS) {
      setErr(err, "swapchain image view failed");
      return false;
    }
  }

  // One depth image per swapchain image so double-buffered frames never race
  // on the composite pass's depth attachment.
  depthFormat_ = VK_FORMAT_D24_UNORM_S8_UINT;
  VkFormatProperties fp{};
  vkGetPhysicalDeviceFormatProperties(physical_, depthFormat_, &fp);
  if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
    depthFormat_ = VK_FORMAT_D32_SFLOAT;
  }
  swapDepthImages_.assign(swapImages_.size(), VK_NULL_HANDLE);
  swapDepthMemories_.assign(swapImages_.size(), VK_NULL_HANDLE);
  swapDepthMemoryOffsets_.assign(swapImages_.size(), 0);
  swapDepthMemorySizes_.assign(swapImages_.size(), 0);
  swapDepthViews_.assign(swapImages_.size(), VK_NULL_HANDLE);
  for (size_t i = 0; i < swapImages_.size(); ++i) {
    if (!createImage(ext.width, ext.height, depthFormat_,
                     VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                     &swapDepthImages_[i], &swapDepthMemories_[i], err, 1,
                     &swapDepthMemoryOffsets_[i], &swapDepthMemorySizes_[i])) {
      return false;
    }
    VkImageViewCreateInfo dci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    dci.image = swapDepthImages_[i];
    dci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    dci.format = depthFormat_;
    dci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(device_, &dci, nullptr, &swapDepthViews_[i]) != VK_SUCCESS) {
      setErr(err, "depth image view failed");
      return false;
    }
  }
  return true;
}

bool VulkanRenderer::createRenderPass() {
  // Swapchain composite pass (colour + unused depth, presents to the surface).
  {
    VkAttachmentDescription atts[2]{};
    atts[0].format = swapFormat_;
    atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[0].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    atts[1].format = depthFormat_;
    atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    atts[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depthRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &colorRef;
    sub.pDepthStencilAttachment = &depthRef;
    VkSubpassDependency deps[2];
    fillPassDeps(deps);
    VkRenderPassCreateInfo rci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rci.attachmentCount = 2;
    rci.pAttachments = atts;
    rci.subpassCount = 1;
    rci.pSubpasses = &sub;
    rci.dependencyCount = 2;
    rci.pDependencies = deps;
    if (vkCreateRenderPass(device_, &rci, nullptr, &renderPass_) != VK_SUCCESS) return false;
  }
  // Same swapchain pass with LOAD_OP_LOAD so the second stereo eye can draw
  // into the right half without clearing the first eye's left half.
  {
    VkAttachmentDescription atts[2]{};
    atts[0].format = swapFormat_;
    atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[0].initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    atts[0].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    atts[1].format = depthFormat_;
    atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    atts[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depthRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &colorRef;
    sub.pDepthStencilAttachment = &depthRef;
    VkSubpassDependency deps[2];
    fillPassDeps(deps);
    VkRenderPassCreateInfo rci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rci.attachmentCount = 2;
    rci.pAttachments = atts;
    rci.subpassCount = 1;
    rci.pSubpasses = &sub;
    rci.dependencyCount = 2;
    rci.pDependencies = deps;
    if (vkCreateRenderPass(device_, &rci, nullptr, &renderPassLoad_) != VK_SUCCESS) return false;
  }
  // Offscreen colour-only pass (sky, blur, bright, focus scene, post targets).
  auto makeColorPass = [&](VkRenderPass* out, bool withDepth, bool loadDepth, VkImageLayout initColor,
                           VkImageLayout finalColor, VkImageLayout initDepth, VkImageLayout finalDepth,
                           bool storeDepth) -> bool {
    VkAttachmentDescription atts[2]{};
    uint32_t count = 1;
    atts[0].format = VK_FORMAT_R8G8B8A8_UNORM;
    atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[0].initialLayout = initColor;
    atts[0].finalLayout = finalColor;
    if (withDepth) {
      count = 2;
      atts[1].format = depthFormat_;
      atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
      atts[1].loadOp = loadDepth ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
      atts[1].storeOp = storeDepth ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
      atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      atts[1].initialLayout = initDepth;
      atts[1].finalLayout = finalDepth;
    }
    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depthRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &colorRef;
    if (withDepth) sub.pDepthStencilAttachment = &depthRef;
    VkSubpassDependency deps[2];
    fillPassDeps(deps);
    VkRenderPassCreateInfo rci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rci.attachmentCount = count;
    rci.pAttachments = atts;
    rci.subpassCount = 1;
    rci.pSubpasses = &sub;
    rci.dependencyCount = 2;
    rci.pDependencies = deps;
    return vkCreateRenderPass(device_, &rci, nullptr, out) == VK_SUCCESS;
  };
  // Sky: colour only.
  if (!makeColorPass(&skyPass_, false, false, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_UNDEFINED, false)) return false;
  // Scene models: transparent colour clear + opaque depth clear/store.
  if (!makeColorPass(&scenePass_, true, false, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, true)) return false;
  // Billboards/smoke: colour clear, depth loaded from the scene pass.
  if (!makeColorPass(&bbPass_, true, true, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                     VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, false)) return false;
  // Post-processing colour targets.
  if (!makeColorPass(&colorPass_, false, false, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_UNDEFINED, false)) return false;
  return true;
}

void VulkanRenderer::updateRenderExtent() {
  const float s = std::clamp(renderScale_, 0.5f, 1.0f);
  renderExtent_.width = std::max(1u, static_cast<uint32_t>(std::lround(extent_.width * s)));
  renderExtent_.height = std::max(1u, static_cast<uint32_t>(std::lround(extent_.height * s)));
}

bool VulkanRenderer::createFramebuffers() {
  framebuffers_.resize(swapViews_.size());
  framebuffersLoad_.resize(swapViews_.size());
  for (size_t i = 0; i < swapViews_.size(); ++i) {
    VkImageView views[2] = {swapViews_[i], swapDepthViews_[i]};
    VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fci.renderPass = renderPass_;
    fci.attachmentCount = 2;
    fci.pAttachments = views;
    fci.width = extent_.width;
    fci.height = extent_.height;
    fci.layers = 1;
    if (vkCreateFramebuffer(device_, &fci, nullptr, &framebuffers_[i]) != VK_SUCCESS) return false;
    fci.renderPass = renderPassLoad_;
    if (vkCreateFramebuffer(device_, &fci, nullptr, &framebuffersLoad_[i]) != VK_SUCCESS) return false;
  }
  updateRenderExtent();
  return createOffscreenTargets();
}

bool VulkanRenderer::createOffscreenTargets() {
  std::string err;
  const uint32_t w = renderExtent_.width, h = renderExtent_.height;
  const uint32_t hw = std::max(1u, w >> 1), hh = std::max(1u, h >> 1);
  const uint32_t qw = std::max(1u, w >> 2), qh = std::max(1u, h >> 2);
  for (uint32_t slot = 0; slot < kFramesInFlight; ++slot) {
    Offscreen& o = offscreen_[slot];
    // Scene/BB depth is sized to the dynamic render extent; the swapchain
    // composite framebuffers keep their own per-image full-res depth.
    if (!createImage(w, h, depthFormat_,
                     VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                     &o.sceneDepthImage, &o.sceneDepthMemory, &err, 1,
                     &o.sceneDepthMemoryOffset, &o.sceneDepthMemorySize)) {
      LOGE("scene depth creation failed: %s", err.c_str());
      destroyOffscreenTargets();
      return false;
    }
    VkImageViewCreateInfo sdci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    sdci.image = o.sceneDepthImage;
    sdci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    sdci.format = depthFormat_;
    sdci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(device_, &sdci, nullptr, &o.sceneDepthView) != VK_SUCCESS) {
      LOGE("scene depth view failed");
      destroyOffscreenTargets();
      return false;
    }
    if (!createRenderTarget(&o.sky, w, h, skyPass_, VK_NULL_HANDLE, &err) ||
        !createRenderTarget(&o.scene, w, h, scenePass_, o.sceneDepthView, &err) ||
        !createRenderTarget(&o.bb, w, h, bbPass_, o.sceneDepthView, &err) ||
        !createRenderTarget(&o.bright, hw, hh, colorPass_, VK_NULL_HANDLE, &err) ||
        !createRenderTarget(&o.blurA, hw, hh, colorPass_, VK_NULL_HANDLE, &err) ||
        !createRenderTarget(&o.blurB, hw, hh, colorPass_, VK_NULL_HANDLE, &err) ||
        !createRenderTarget(&o.flareA, qw, qh, colorPass_, VK_NULL_HANDLE, &err) ||
        !createRenderTarget(&o.flareB, qw, qh, colorPass_, VK_NULL_HANDLE, &err) ||
        !createRenderTarget(&o.focusA, qw, qh, colorPass_, VK_NULL_HANDLE, &err) ||
        !createRenderTarget(&o.focusB, qw, qh, colorPass_, VK_NULL_HANDLE, &err)) {
      LOGE("render target creation failed: %s", err.c_str());
      destroyOffscreenTargets();
      return false;
    }
    // Sampled copy of the opaque depth for soft-particle smoke (Web post.blitDepth).
    VkFormatProperties dfp{};
    vkGetPhysicalDeviceFormatProperties(physical_, depthFormat_, &dfp);
    if (dfp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) {
      auto dt = std::make_unique<Texture>();
      if (createImage(w, h, depthFormat_, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                      &dt->image, &dt->memory, &err, 1,
                      &dt->memoryOffset, &dt->memorySize)) {
        dt->width = static_cast<int>(w);
        dt->height = static_cast<int>(h);
        dt->key = "__depthcopy";
        VkImageViewCreateInfo dvci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        dvci.image = dt->image;
        dvci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        dvci.format = depthFormat_;
        dvci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(device_, &dvci, nullptr, &dt->view) == VK_SUCCESS) {
          VkSamplerCreateInfo dsci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
          dsci.magFilter = VK_FILTER_NEAREST;
          dsci.minFilter = VK_FILTER_NEAREST;
          dsci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
          dsci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
          dsci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
          dsci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
          dsci.maxLod = 0.0f;
          if (vkCreateSampler(device_, &dsci, nullptr, &dt->sampler) == VK_SUCCESS) {
            o.depthCopy.tex = std::move(dt);
            o.depthCopy.w = w;
            o.depthCopy.h = h;
          }
        }
        if (!o.depthCopy.tex) destroyTexture(dt.release());
      }
    }
  }
  // Put every target into SHADER_READ_ONLY_OPTIMAL before the next frame so
  // descriptor bindings are valid even for branches not taken (flare/focus).
  queueUpload([&](VkCommandBuffer cmd) {
    for (uint32_t slot = 0; slot < kFramesInFlight; ++slot) {
      Offscreen& o = offscreen_[slot];
      Target* all[] = {&o.sky, &o.scene, &o.bb, &o.bright, &o.blurA,
                       &o.blurB, &o.flareA, &o.flareB, &o.focusA, &o.focusB};
      for (Target* t : all) {
        if (!t->tex || !t->tex->image) continue;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = t->tex->image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);
      }
    }
  });
  return true;
}

void VulkanRenderer::destroyOffscreenTargets() {
  if (device_ == VK_NULL_HANDLE) return;
  // Cached descriptor sets reference the target image views; invalidate them
  // before any target is destroyed (callers wait for the device first).
  resetDescriptorCaches();
  for (Offscreen& o : offscreen_) {
    destroyTarget(&o.sky);
    destroyTarget(&o.scene);
    destroyTarget(&o.bb);
    destroyTarget(&o.bright);
    destroyTarget(&o.blurA);
    destroyTarget(&o.blurB);
    destroyTarget(&o.flareA);
    destroyTarget(&o.flareB);
    destroyTarget(&o.focusA);
    destroyTarget(&o.focusB);
    destroyTarget(&o.depthCopy);
    if (o.sceneDepthView) { vkDestroyImageView(device_, o.sceneDepthView, nullptr); o.sceneDepthView = VK_NULL_HANDLE; }
    if (o.sceneDepthImage) { vkDestroyImage(device_, o.sceneDepthImage, nullptr); o.sceneDepthImage = VK_NULL_HANDLE; }
    if (o.sceneDepthMemory) {
      if (imageMemoryBytes_ >= o.sceneDepthMemorySize) imageMemoryBytes_ -= o.sceneDepthMemorySize;
      freeSubMemory(o.sceneDepthMemory, o.sceneDepthMemoryOffset, o.sceneDepthMemorySize);
      o.sceneDepthMemory = VK_NULL_HANDLE;
      o.sceneDepthMemoryOffset = o.sceneDepthMemorySize = 0;
    }
  }
}

void VulkanRenderer::setRenderScale(float scale) {
  const float s = std::clamp(scale, 0.5f, 1.0f);
  if (std::fabs(s - renderScale_) < 0.004f) return;
  renderScale_ = s;
  if (!window_ || device_ == VK_NULL_HANDLE || !offscreen_[0].sky.fb) return;
  vkDeviceWaitIdle(device_);
  resetDescriptorCaches();
  destroyOffscreenTargets();
  updateRenderExtent();
  if (!createOffscreenTargets()) {
    LOGE("setRenderScale(%0.2f) failed to recreate offscreen targets", renderScale_);
  } else {
    LOGI("render scale -> %.2f (%ux%u offscreen)", renderScale_, renderExtent_.width, renderExtent_.height);
  }
}

bool VulkanRenderer::createRenderTarget(Target* out, uint32_t w, uint32_t h, VkRenderPass pass,
                                        VkImageView extraAttach, std::string* err) {
  auto tex = std::make_unique<Texture>();
  if (!createImage(w, h, VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   &tex->image, &tex->memory, err, 1,
                   &tex->memoryOffset, &tex->memorySize)) {
    return false;
  }
  tex->width = static_cast<int>(w);
  tex->height = static_cast<int>(h);
  VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vci.image = tex->image;
  vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vci.format = VK_FORMAT_R8G8B8A8_UNORM;
  vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  if (vkCreateImageView(device_, &vci, nullptr, &tex->view) != VK_SUCCESS) {
    destroyTexture(tex.release());
    setErr(err, "render target view failed");
    return false;
  }
  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sci.magFilter = VK_FILTER_LINEAR;
  sci.minFilter = VK_FILTER_LINEAR;
  sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sci.maxLod = 0.0f;
  if (vkCreateSampler(device_, &sci, nullptr, &tex->sampler) != VK_SUCCESS) {
    destroyTexture(tex.release());
    setErr(err, "render target sampler failed");
    return false;
  }
  VkImageView views[2] = {tex->view, extraAttach};
  VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
  fci.renderPass = pass;
  fci.attachmentCount = extraAttach != VK_NULL_HANDLE ? 2u : 1u;
  fci.pAttachments = views;
  fci.width = w;
  fci.height = h;
  fci.layers = 1;
  if (vkCreateFramebuffer(device_, &fci, nullptr, &out->fb) != VK_SUCCESS) {
    destroyTexture(tex.release());
    setErr(err, "render target framebuffer failed");
    return false;
  }
  out->tex = std::move(tex);
  out->w = w;
  out->h = h;
  return true;
}

void VulkanRenderer::destroyTarget(Target* t) {
  if (t->fb) {
    vkDestroyFramebuffer(device_, t->fb, nullptr);
    t->fb = VK_NULL_HANDLE;
  }
  if (t->tex) destroyTexture(t->tex.release());
  t->w = t->h = 0;
}

bool VulkanRenderer::createPipeline(const std::string& key, const std::string& program,
                                    VkPipelineColorBlendAttachmentState blend, bool depthTest,
                                    bool depthWrite, VkCullModeFlags cull, VertexLayout layout,
                                    VkRenderPass renderPass, std::string* err) {
  PipelineInfo info;
  info.program = program;
  const ie::Json& jp = shaderLayout_["programs"][program];
  if (!jp.isObject()) {
    setErr(err, "shader_layout missing program " + program);
    return false;
  }
  // UBO layout.
  if (jp["ubo"].isObject()) {
    info.hasUbo = true;
    info.uboSize = static_cast<uint32_t>(jp["ubo"]["size"].asNumber(0));
    for (const ie::Json& m : jp["ubo"]["members"].items()) {
      UniformMember um;
      um.name = m["name"].asString();
      um.type = m["type"].asString();
      um.offset = static_cast<uint32_t>(m["offset"].asNumber(0));
      um.size = static_cast<uint32_t>(m["size"].asNumber(0));
      info.memberIndex.emplace(um.name, static_cast<uint32_t>(info.members.size()));
      info.members.push_back(std::move(um));
    }
  }
  for (const ie::Json& s : jp["samplers"].items()) {
    SamplerSlot slot;
    slot.name = s["name"].asString();
    slot.type = s["type"].asString();
    slot.set = static_cast<uint32_t>(s["set"].asNumber(1));
    slot.binding = static_cast<uint32_t>(s["binding"].asNumber(0));
    info.samplers.push_back(std::move(slot));
  }

  // Descriptor set layouts.
  info.setLayoutCount = 0;
  if (info.hasUbo) {
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = 1;
    lci.pBindings = &b;
    if (vkCreateDescriptorSetLayout(device_, &lci, nullptr, &info.setLayouts[0]) != VK_SUCCESS) {
      setErr(err, "descriptor set layout 0 failed");
      return false;
    }
    info.setLayoutCount = 1;
  }
  if (!info.samplers.empty()) {
    std::vector<VkDescriptorSetLayoutBinding> binds;
    for (const auto& s : info.samplers) {
      VkDescriptorSetLayoutBinding b{};
      b.binding = s.binding;
      b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      b.descriptorCount = 1;
      b.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
      binds.push_back(b);
    }
    VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = static_cast<uint32_t>(binds.size());
    lci.pBindings = binds.data();
    if (vkCreateDescriptorSetLayout(device_, &lci, nullptr, &info.setLayouts[1]) != VK_SUCCESS) {
      setErr(err, "descriptor set layout 1 failed");
      return false;
    }
    if (!info.hasUbo) {
      // Vulkan requires set indices contiguous from 0 in a pipeline layout; if a
      // program has samplers but no UBO (ui_cursor etc.) move samplers to set 0.
      // Our active ui_quad has no UBO and one sampler, so remap to set 0.
      vkDestroyDescriptorSetLayout(device_, info.setLayouts[1], nullptr);
      info.setLayouts[0] = VK_NULL_HANDLE;
      // Recreate as set 0 (the generated GLSL still uses set=1, so this is a
      // future compatibility path; for now ui_quad only has samplers at set=1
      // and we include an empty set 0 descriptor layout below).
      VkDescriptorSetLayoutCreateInfo empty{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      if (vkCreateDescriptorSetLayout(device_, &empty, nullptr, &info.setLayouts[0]) != VK_SUCCESS) {
        setErr(err, "empty set layout failed");
        return false;
      }
      VkDescriptorSetLayoutBinding sb{};
      sb.binding = info.samplers[0].binding;
      sb.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      sb.descriptorCount = 1;
      sb.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
      std::vector<VkDescriptorSetLayoutBinding> sbinds;
      for (const auto& s : info.samplers) {
        VkDescriptorSetLayoutBinding x = sb;
        x.binding = s.binding;
        sbinds.push_back(x);
      }
      VkDescriptorSetLayoutCreateInfo lci2{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      lci2.bindingCount = static_cast<uint32_t>(sbinds.size());
      lci2.pBindings = sbinds.data();
      if (vkCreateDescriptorSetLayout(device_, &lci2, nullptr, &info.setLayouts[1]) != VK_SUCCESS) {
        setErr(err, "descriptor set layout 1 failed (2)");
        return false;
      }
      info.setLayoutCount = 2;
    } else {
      info.setLayoutCount = 2;
    }
  }
  VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.setLayoutCount = info.setLayoutCount;
  plci.pSetLayouts = info.setLayouts;
  if (vkCreatePipelineLayout(device_, &plci, nullptr, &info.layout) != VK_SUCCESS) {
    setErr(err, "pipeline layout failed: " + key);
    return false;
  }

  // Shader modules from assets.
  std::vector<uint8_t> vsBytes, fsBytes;
  if (!assets_->readBinary("shaders/" + program + kVertSpv, &vsBytes) ||
      !assets_->readBinary("shaders/" + program + kFragSpv, &fsBytes)) {
    setErr(err, "missing SPIR-V for " + program);
    return false;
  }
  auto makeModule = [&](const std::vector<uint8_t>& bytes) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes.size();
    ci.pCode = reinterpret_cast<const uint32_t*>(bytes.data());
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(device_, &ci, nullptr, &m);
    return m;
  };
  VkShaderModule vmod = makeModule(vsBytes);
  VkShaderModule fmod = makeModule(fsBytes);
  if (!vmod || !fmod) {
    setErr(err, "shader module creation failed: " + key);
    return false;
  }
  VkPipelineShaderStageCreateInfo stages[2]{};
  stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  stages[0].module = vmod;
  stages[0].pName = "main";
  stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  stages[1].module = fmod;
  stages[1].pName = "main";

  VkVertexInputBindingDescription binds[2]{};
  binds[0].binding = 0;
  binds[0].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
  uint32_t bindingCount = 1;
  std::vector<VkVertexInputAttributeDescription> attrs;
  switch (layout) {
    case VertexLayout::Model:
      binds[0].stride = 32;
      attrs = {{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
               {1, 0, VK_FORMAT_R32G32B32_SFLOAT, 12},
               {2, 0, VK_FORMAT_R32G32_SFLOAT, 24}};
      break;
    case VertexLayout::Pos2:
      binds[0].stride = 8;
      attrs = {{0, 0, VK_FORMAT_R32G32_SFLOAT, 0}};
      break;
    case VertexLayout::Bbq:
      // Static quad on binding 0, per-instance centre/colour/size on binding 1.
      bindingCount = 2;
      binds[0].stride = 8;
      binds[1].binding = 1;
      binds[1].stride = 32;
      binds[1].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
      attrs = {{0, 0, VK_FORMAT_R32G32_SFLOAT, 0},
               {1, 1, VK_FORMAT_R32G32B32_SFLOAT, 0},
               {2, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 12},
               {3, 1, VK_FORMAT_R32_SFLOAT, 28}};
      break;
    case VertexLayout::Smoke:
      binds[0].stride = 48;
      attrs = {{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
               {2, 0, VK_FORMAT_R32G32_SFLOAT, 12},
               {3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 20},
               {4, 0, VK_FORMAT_R32G32B32_SFLOAT, 36}};
      break;
  }
  VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  vi.vertexBindingDescriptionCount = bindingCount;
  vi.pVertexBindingDescriptions = binds;
  vi.vertexAttributeDescriptionCount = static_cast<uint32_t>(attrs.size());
  vi.pVertexAttributeDescriptions = attrs.data();

  VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

  VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  vp.viewportCount = 1;
  vp.scissorCount = 1;

  VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  rs.cullMode = cull;
  rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
  rs.lineWidth = 1.0f;

  VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

  VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
  ds.depthTestEnable = depthTest ? VK_TRUE : VK_FALSE;
  ds.depthWriteEnable = depthWrite ? VK_TRUE : VK_FALSE;
  ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

  VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  cb.attachmentCount = 1;
  cb.pAttachments = &blend;

  VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dsi{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  dsi.dynamicStateCount = 2;
  dsi.pDynamicStates = dyn;

  VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  pci.stageCount = 2;
  pci.pStages = stages;
  pci.pVertexInputState = &vi;
  pci.pInputAssemblyState = &ia;
  pci.pViewportState = &vp;
  pci.pRasterizationState = &rs;
  pci.pMultisampleState = &ms;
  pci.pDepthStencilState = &ds;
  pci.pColorBlendState = &cb;
  pci.pDynamicState = &dsi;
  pci.layout = info.layout;
  pci.renderPass = renderPass;
  pci.subpass = 0;
  VkResult r = vkCreateGraphicsPipelines(device_, pipelineCache_, 1, &pci, nullptr, &info.pipeline);
  vkDestroyShaderModule(device_, vmod, nullptr);
  vkDestroyShaderModule(device_, fmod, nullptr);
  if (r != VK_SUCCESS) {
    setErr(err, "vkCreateGraphicsPipelines failed: " + key);
    return false;
  }
  pipelines_[key] = info;
  return true;
}

bool VulkanRenderer::createPipelines(std::string* err) {
  VkPipelineColorBlendAttachmentState blendOff{};
  blendOff.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                            VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  blendOff.blendEnable = VK_FALSE;
  // Web uses gl.blendFunc(SRC_ALPHA, ONE_MINUS_SRC_ALPHA) for both colour and
  // alpha on the transparent models target; replicate that response.
  VkPipelineColorBlendAttachmentState blendOn = blendOff;
  blendOn.blendEnable = VK_TRUE;
  blendOn.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
  blendOn.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  blendOn.colorBlendOp = VK_BLEND_OP_ADD;
  blendOn.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
  blendOn.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  blendOn.alphaBlendOp = VK_BLEND_OP_ADD;
  VkPipelineColorBlendAttachmentState additive = blendOff;
  additive.blendEnable = VK_TRUE;
  additive.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
  additive.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
  additive.colorBlendOp = VK_BLEND_OP_ADD;
  additive.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
  additive.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
  additive.alphaBlendOp = VK_BLEND_OP_ADD;

  // Sky pass pipeline.
  if (!createPipeline("unlit_sky", "unlit", blendOff, false, false, VK_CULL_MODE_NONE,
                      VertexLayout::Model, skyPass_, err)) return false;
  // Scene models/effects pass.
  if (!createPipeline("lit_opaque", "lit", blendOff, true, true, VK_CULL_MODE_BACK_BIT,
                      VertexLayout::Model, scenePass_, err)) return false;
  if (!createPipeline("lit_blend", "lit", blendOn, true, false, VK_CULL_MODE_BACK_BIT,
                      VertexLayout::Model, scenePass_, err)) return false;
  if (!createPipeline("lit_blend_nocull", "lit", blendOn, true, false, VK_CULL_MODE_NONE,
                      VertexLayout::Model, scenePass_, err)) return false;
  if (!createPipeline("unlit", "unlit", blendOff, true, true, VK_CULL_MODE_BACK_BIT,
                      VertexLayout::Model, scenePass_, err)) return false;
  if (!createPipeline("unlit_blend", "unlit", blendOn, true, false, VK_CULL_MODE_NONE,
                      VertexLayout::Model, scenePass_, err)) return false;
  if (!createPipeline("plume", "plume", additive, true, false, VK_CULL_MODE_NONE,
                      VertexLayout::Model, scenePass_, err)) return false;
  if (!createPipeline("glow", "glow", additive, true, false, VK_CULL_MODE_NONE,
                      VertexLayout::Model, scenePass_, err)) return false;
  // Billboards/smoke pass (shares scene depth).
  if (!createPipeline("bbq", "bbq", additive, true, false, VK_CULL_MODE_NONE,
                      VertexLayout::Bbq, bbPass_, err)) return false;
  if (!createPipeline("smoke", "smoke", blendOn, true, false, VK_CULL_MODE_NONE,
                      VertexLayout::Smoke, bbPass_, err)) return false;
  // Offscreen post passes.
  if (!createPipeline("post_bright", "post_bright", blendOff, false, false, VK_CULL_MODE_NONE,
                      VertexLayout::Pos2, colorPass_, err)) return false;
  if (!createPipeline("post_blur", "post_blur", blendOff, false, false, VK_CULL_MODE_NONE,
                      VertexLayout::Pos2, colorPass_, err)) return false;
  if (!createPipeline("post_focus_scene", "post_focus_scene", blendOff, false, false,
                      VK_CULL_MODE_NONE, VertexLayout::Pos2, colorPass_, err)) return false;
  // Final composite to swapchain + legacy UI quad (unused by main frame now).
  if (!createPipeline("post_composite", "post_composite", blendOff, false, false,
                      VK_CULL_MODE_NONE, VertexLayout::Pos2, renderPass_, err)) return false;
  if (!createPipeline("ui_quad", "ui_quad", blendOn, false, false, VK_CULL_MODE_NONE,
                      VertexLayout::Pos2, renderPass_, err)) return false;
  // Load-op variants for the second eye of stereo split-view VR.
  if (!createPipeline("post_composite_load", "post_composite", blendOff, false, false,
                      VK_CULL_MODE_NONE, VertexLayout::Pos2, renderPassLoad_, err)) return false;
  if (!createPipeline("ui_quad_load", "ui_quad", blendOn, false, false, VK_CULL_MODE_NONE,
                      VertexLayout::Pos2, renderPassLoad_, err)) return false;
  // Sharp-ships overlay pass after zoom blur (Web GameInstance.drawShipsSharp).
  // Bound to renderPassLoad_ (colour LOAD + depth CLEAR) on the swapchain.
  if (!createPipeline("lit_opaque_overlay", "lit", blendOff, true, true, VK_CULL_MODE_BACK_BIT,
                      VertexLayout::Model, renderPassLoad_, err)) return false;
  if (!createPipeline("lit_blend_overlay", "lit", blendOn, true, false, VK_CULL_MODE_BACK_BIT,
                      VertexLayout::Model, renderPassLoad_, err)) return false;
  if (!createPipeline("lit_blend_nocull_overlay", "lit", blendOn, true, false, VK_CULL_MODE_NONE,
                      VertexLayout::Model, renderPassLoad_, err)) return false;
  if (!createPipeline("glow_overlay", "glow", additive, true, false, VK_CULL_MODE_NONE,
                      VertexLayout::Model, renderPassLoad_, err)) return false;
  if (!createPipeline("plume_overlay", "plume", additive, true, false, VK_CULL_MODE_NONE,
                      VertexLayout::Model, renderPassLoad_, err)) return false;
  return true;
}

bool VulkanRenderer::createFrames(std::string* err) {
  for (uint32_t i = 0; i < kFramesInFlight; ++i) {
    Frame& f = frames_[i];
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = commandPool_;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(device_, &ai, &f.cmd) != VK_SUCCESS) {
      setErr(err, "command buffer alloc failed");
      return false;
    }
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    vkCreateSemaphore(device_, &si, nullptr, &f.imageAvailable);
    vkCreateSemaphore(device_, &si, nullptr, &f.renderFinished);
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(device_, &fi, nullptr, &f.fence);
    // 1 MiB UBO / 4 MiB dynamic vertex arena per frame are ample for the
    // draw counts bounded by the octree + batch paths, and cut persistent
    // host-visible memory by 14 MiB versus the old 4+8 MiB rings.
    f.uboCapacity = 1024 * 1024;
    if (!createBuffer(f.uboCapacity, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &f.ubo, err)) {
      return false;
    }
    f.uboMapped = f.ubo.mapped;
    f.dynCapacity = 4 * 1024 * 1024;
    if (!createBuffer(f.dynCapacity, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &f.dynVb, err)) {
      return false;
    }
    f.dynMapped = f.dynVb.mapped;
    VkDescriptorPoolSize sizes[2] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4096},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096},
    };
    if (!createBuffer(static_cast<VkDeviceSize>(hudWidth_) * hudHeight_ * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &hudStaging_[i], err)) {
      return false;
    }
    VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pci.maxSets = 4096;
    pci.poolSizeCount = 2;
    pci.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(device_, &pci, nullptr, &f.descPool) != VK_SUCCESS) {
      setErr(err, "descriptor pool failed");
      return false;
    }
  }
  return true;
}

void VulkanRenderer::destroyPipelines() {
  resetDescriptorCaches();
  for (auto& kv : pipelines_) {
    PipelineInfo& p = kv.second;
    if (p.pipeline) vkDestroyPipeline(device_, p.pipeline, nullptr);
    if (p.layout) vkDestroyPipelineLayout(device_, p.layout, nullptr);
    for (uint32_t i = 0; i < p.setLayoutCount && i < 2; ++i) {
      if (p.setLayouts[i]) vkDestroyDescriptorSetLayout(device_, p.setLayouts[i], nullptr);
    }
  }
  pipelines_.clear();
}

void VulkanRenderer::destroySwapchainResources() {
  if (device_ == VK_NULL_HANDLE) return;
  // Complete any open/submitted upload batch before tearing down resources its
  // command buffer may reference. During init this also flushes the startup
  // asset uploads queued before setWindow() lost the (still empty) window.
  if (!deviceLost_) {
    flushUploads(true);
  } else {
    destroyUploadResources();
  }
  vkDeviceWaitIdle(device_);
  destroyPipelines();
  activePass_ = ActivePass::None;
  frameActive_ = false;
  for (auto fb : framebuffers_) vkDestroyFramebuffer(device_, fb, nullptr);
  framebuffers_.clear();
  for (auto fb : framebuffersLoad_) vkDestroyFramebuffer(device_, fb, nullptr);
  framebuffersLoad_.clear();
  destroyOffscreenTargets();
  auto killPass = [&](VkRenderPass& p) {
    if (p) { vkDestroyRenderPass(device_, p, nullptr); p = VK_NULL_HANDLE; }
  };
  killPass(renderPass_);
  killPass(renderPassLoad_);
  killPass(skyPass_);
  killPass(scenePass_);
  killPass(bbPass_);
  killPass(colorPass_);
  for (VkImageView v : swapDepthViews_) if (v) vkDestroyImageView(device_, v, nullptr);
  for (size_t i = 0; i < swapDepthImages_.size(); ++i) {
    if (swapDepthImages_[i]) vkDestroyImage(device_, swapDepthImages_[i], nullptr);
    if (swapDepthMemories_[i]) {
      const VkDeviceSize sz = i < swapDepthMemorySizes_.size() ? swapDepthMemorySizes_[i] : 0;
      if (imageMemoryBytes_ >= sz) imageMemoryBytes_ -= sz;
      freeSubMemory(swapDepthMemories_[i],
                    i < swapDepthMemoryOffsets_.size() ? swapDepthMemoryOffsets_[i] : 0, sz);
    }
  }
  swapDepthViews_.clear();
  swapDepthImages_.clear();
  swapDepthMemories_.clear();
  swapDepthMemoryOffsets_.clear();
  swapDepthMemorySizes_.clear();
  for (auto v : swapViews_) vkDestroyImageView(device_, v, nullptr);
  swapViews_.clear();
  swapImages_.clear();
  if (swapchain_) {
    if (swappySwapchainActive_) {
      SwappyVk_destroySwapchain(device_, swapchain_);
      swappySwapchainActive_ = false;
      appliedSwapNs_ = 0;
      swappyStatus_ = "disabled";
    }
    vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
  }
}

void VulkanRenderer::destroyFrames() {
  for (uint32_t i = 0; i < kFramesInFlight; ++i) {
    Frame& f = frames_[i];
    f.uboMapped = nullptr;
    destroyBuffer(&f.ubo);
    f.dynMapped = nullptr;
    destroyBuffer(&f.dynVb);
    destroyBuffer(&hudStaging_[i]);
    if (f.imageAvailable) vkDestroySemaphore(device_, f.imageAvailable, nullptr);
    if (f.renderFinished) vkDestroySemaphore(device_, f.renderFinished, nullptr);
    if (f.fence) vkDestroyFence(device_, f.fence, nullptr);
    if (f.descPool) vkDestroyDescriptorPool(device_, f.descPool, nullptr);
    f = Frame{};
  }
}

bool VulkanRenderer::setWindow(ANativeWindow* window, std::string* err) {
  if (!deviceReady()) {
    setErr(err, "renderer not initialized");
    return false;
  }
  loseWindow();
  window_ = window;
  if (!window_) return true;
  if (!createSurface(window, err)) return false;
  if (!createSwapchain(err)) return false;
  if (!createRenderPass()) {
    setErr(err, "render pass failed");
    return false;
  }
  if (!createFramebuffers()) {
    setErr(err, "framebuffers failed");
    return false;
  }
  if (!createPipelines(err)) return false;
  swapchainDirty_ = false;
  return true;
}

void VulkanRenderer::loseWindow() {
  if (device_ != VK_NULL_HANDLE) vkDeviceWaitIdle(device_);
  destroySwapchainResources();
  if (surface_ && instance_) {
    vkDestroySurfaceKHR(instance_, surface_, nullptr);
    surface_ = VK_NULL_HANDLE;
  }
  window_ = nullptr;
}

void VulkanRenderer::destroyAllResources() {
  if (device_ != VK_NULL_HANDLE) vkDeviceWaitIdle(device_);
  deviceLost_ = false;
  swapchainDirty_ = false;
  gpuQueryPending_[0] = gpuQueryPending_[1] = false;
  gpuPassMask_[0] = gpuPassMask_[1] = 0;
  currentFrame_ = 0;
  imageIndex_ = 0;
  frameActive_ = false;
  activePass_ = ActivePass::None;
  scenePassDone_ = false;
  bbPassDone_ = false;
  lastPipeline_ = VK_NULL_HANDLE;
  bbqBatches_.clear();
  smokeQuads_.clear();
  uiFrameVersion_[0] = uiFrameVersion_[1] = 0;
  uiFrameOverlayMode_[0] = uiFrameOverlayMode_[1] = 0;
  stats_ = Stats{};
  destroySwapchainResources();
  destroyPipelines();
  destroyFrames();
  destroyUploadResources();
  for (auto& kv : models_) {
    for (auto& m : kv.second->meshes) {
      destroyBuffer(&m.vertex);
      destroyBuffer(&m.index);
    }
  }
  models_.clear();
  for (auto& kv : textures_) destroyTexture(kv.second.release());
  textures_.clear();
  for (int i = 0; i < 2; ++i) {
    if (uiFrameTextures_[i]) destroyTexture(uiFrameTextures_[i].release());
    uiFrameTextures_[i].reset();
  }
  fallback_ = nullptr;
  uiTexture_ = nullptr;
  destroyBuffer(&fullscreenVb_);
  destroyBuffer(&bbqQuadVb_);
  destroyBuffer(&plumeMesh_.vertex);
  destroyBuffer(&plumeMesh_.index);
  destroyBuffer(&glowMesh_.vertex);
  destroyBuffer(&glowMesh_.index);
  if (surface_ && instance_) { vkDestroySurfaceKHR(instance_, surface_, nullptr); surface_ = VK_NULL_HANDLE; }
  for (VkQueryPool& pool : gpuQueryPools_) {
    if (pool) { vkDestroyQueryPool(device_, pool, nullptr); pool = VK_NULL_HANDLE; }
  }
  gpuQueryPending_[0] = gpuQueryPending_[1] = false;
  gpuPassMask_[0] = gpuPassMask_[1] = 0;
  if (pipelineCache_) { vkDestroyPipelineCache(device_, pipelineCache_, nullptr); pipelineCache_ = VK_NULL_HANDLE; }
  if (commandPool_) { vkDestroyCommandPool(device_, commandPool_, nullptr); commandPool_ = VK_NULL_HANDLE; uploadCmd_ = VK_NULL_HANDLE; }
  if (uploadFence_) { vkDestroyFence(device_, uploadFence_, nullptr); uploadFence_ = VK_NULL_HANDLE; }
  destroyMemoryBlocks();
  if (device_) {
    if (swappyDeviceRegistered_) {
      SwappyVk_destroyDevice(device_);
      swappyDeviceRegistered_ = false;
    }
    vkDestroyDevice(device_, nullptr);
    device_ = VK_NULL_HANDLE;
  }
  swappyDeviceRegistered_ = false;
  swappySwapchainActive_ = false;
  appliedSwapNs_ = 0;
  swappyStatus_ = "disabled";
  if (instance_) { vkDestroyInstance(instance_, nullptr); instance_ = VK_NULL_HANDLE; }
}

void VulkanRenderer::shutdown() {
  destroyAllResources();
  assets_ = nullptr;
  window_ = nullptr;
}

uint32_t VulkanRenderer::findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags props) const {
  for (uint32_t i = 0; i < memProps_.memoryTypeCount; ++i) {
    if ((typeBits & (1u << i)) && ((memProps_.memoryTypes[i].propertyFlags & props) == props)) {
      return i;
    }
  }
  return UINT32_MAX;
}

// Simple block suballocator (VMA-style): resources share large VkDeviceMemory
// blocks per memory type with aligned free-list reuse and coalescing. All
// host-visible blocks are mapped once and never unmapped while suballocations
// live; device-local blocks are never mapped.
bool VulkanRenderer::allocateSubMemory(const VkMemoryRequirements& req, VkMemoryPropertyFlags props,
                                       VkDeviceMemory* mem, VkDeviceSize* offset, VkDeviceSize* size) {
  const uint32_t type = findMemoryType(req.memoryTypeBits, props);
  if (type == UINT32_MAX) return false;
  const VkDeviceSize alignment = std::max<VkDeviceSize>(1, req.alignment);
  const VkDeviceSize need = req.size;
  auto alignUp = [](VkDeviceSize v, VkDeviceSize a) { return (v + a - 1) / a * a; };
  const bool hostVisible = (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
  for (MemoryBlock& block : memoryBlocks_) {
    if (block.typeIndex != type) continue;
    // Keep host-mapped and device-only suballocation pools separate so a
    // device resource is never placed in a persistently mapped block (and a
    // host block is always mapped at block creation on unified-memory GPUs).
    if ((block.mapped != nullptr) != hostVisible) continue;
    for (size_t i = 0; i < block.freeRanges.size(); ++i) {
      MemoryRange& r = block.freeRanges[i];
      const VkDeviceSize off = alignUp(r.offset, alignment);
      if (off + need > r.offset + r.size) continue;
      const VkDeviceSize end = r.offset + r.size;
      if (off == r.offset) {
        if (off + need == end) {
          block.freeRanges.erase(block.freeRanges.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
          r.size = end - (off + need);
          r.offset = off + need;
        }
      } else if (off + need == end) {
        r.size = off - r.offset;
      } else {
        MemoryRange tail{off + need, end - (off + need)};
        r.size = off - r.offset;
        block.freeRanges.insert(block.freeRanges.begin() + static_cast<std::ptrdiff_t>(i) + 1, tail);
      }
      *mem = block.memory;
      *offset = off;
      *size = need;
      memoryUsedBytes_ += need;
      return true;
    }
  }
  // New block. Keep blocks large enough to amortize vkAllocateMemory but
  // never much larger than a single huge resource.
  const VkDeviceSize baseBlock = hostVisible ? (8u * 1024u * 1024u) : (16u * 1024u * 1024u);
  VkDeviceSize blockSize = std::max(baseBlock, alignUp(need + alignment, 4096));
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = blockSize;
  mai.memoryTypeIndex = type;
  VkDeviceMemory memHandle = VK_NULL_HANDLE;
  if (vkAllocateMemory(device_, &mai, nullptr, &memHandle) != VK_SUCCESS) {
    // Retry at the exact size if a large block fails (low-memory devices).
    blockSize = alignUp(need + alignment, 4096);
    mai.allocationSize = blockSize;
    if (vkAllocateMemory(device_, &mai, nullptr, &memHandle) != VK_SUCCESS) return false;
  }
  MemoryBlock block;
  block.memory = memHandle;
  block.size = blockSize;
  block.typeIndex = type;
  if (hostVisible) {
    void* mapped = nullptr;
    if (vkMapMemory(device_, memHandle, 0, blockSize, 0, &mapped) != VK_SUCCESS) {
      vkFreeMemory(device_, memHandle, nullptr);
      return false;
    }
    block.mapped = static_cast<uint8_t*>(mapped);
  }
  memoryBlocks_.push_back(std::move(block));
  MemoryBlock& b = memoryBlocks_.back();
  const VkDeviceSize off = alignUp(0, alignment);
  const VkDeviceSize end = b.size;
  if (off + need < end) b.freeRanges.push_back({off + need, end - (off + need)});
  memoryAllocatedBytes_ += b.size;
  memoryUsedBytes_ += need;
  *mem = b.memory;
  *offset = off;
  *size = need;
  return true;
}

void VulkanRenderer::freeSubMemory(VkDeviceMemory mem, VkDeviceSize offset, VkDeviceSize size) {
  if (!mem || size == 0) return;
  for (MemoryBlock& block : memoryBlocks_) {
    if (block.memory != mem) continue;
    MemoryRange add{offset, size};
    auto it = block.freeRanges.begin();
    while (it != block.freeRanges.end() && it->offset < add.offset) ++it;
    it = block.freeRanges.insert(it, add);
    // Coalesce with next then previous.
    if (it + 1 != block.freeRanges.end() && it->offset + it->size == (it + 1)->offset) {
      it->size += (it + 1)->size;
      block.freeRanges.erase(it + 1);
    }
    if (it != block.freeRanges.begin() && (it - 1)->offset + (it - 1)->size == it->offset) {
      (it - 1)->size += it->size;
      block.freeRanges.erase(it);
    }
    if (memoryUsedBytes_ >= size) memoryUsedBytes_ -= size;
    return;
  }
}

void VulkanRenderer::destroyMemoryBlocks() {
  if (device_ == VK_NULL_HANDLE) return;
  for (MemoryBlock& block : memoryBlocks_) {
    if (block.memory) vkFreeMemory(device_, block.memory, nullptr);
  }
  memoryBlocks_.clear();
  memoryAllocatedBytes_ = 0;
  memoryUsedBytes_ = 0;
  bufferMemoryBytes_ = 0;
  imageMemoryBytes_ = 0;
}

void VulkanRenderer::updateMemoryStats() {
  stats_.gpuMemoryAllocatedBytes = memoryAllocatedBytes_;
  stats_.gpuMemoryUsedBytes = memoryUsedBytes_;
  stats_.gpuMemoryBlocks = memoryBlocks_.size();
  stats_.gpuBufferBytes = bufferMemoryBytes_;
  stats_.gpuImageBytes = imageMemoryBytes_;
}

bool VulkanRenderer::createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props,
                                  Buffer* out, std::string* err) {
  out->size = size;
  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bci.size = size;
  bci.usage = usage;
  bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (vkCheck(vkCreateBuffer(device_, &bci, nullptr, &out->buffer), "vkCreateBuffer", err) != VK_SUCCESS) {
    return false;
  }
  VkMemoryRequirements req{};
  vkGetBufferMemoryRequirements(device_, out->buffer, &req);
  if (!allocateSubMemory(req, props, &out->memory, &out->memoryOffset, &out->memorySize)) {
    vkDestroyBuffer(device_, out->buffer, nullptr);
    out->buffer = VK_NULL_HANDLE;
    setErr(err, "buffer memory allocation failed");
    return false;
  }
  if (vkBindBufferMemory(device_, out->buffer, out->memory, out->memoryOffset) != VK_SUCCESS) {
    vkDestroyBuffer(device_, out->buffer, nullptr);
    out->buffer = VK_NULL_HANDLE;
    freeSubMemory(out->memory, out->memoryOffset, out->memorySize);
    out->memory = VK_NULL_HANDLE;
    setErr(err, "vkBindBufferMemory failed");
    return false;
  }
  if ((props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) {
    for (MemoryBlock& block : memoryBlocks_) {
      if (block.memory == out->memory) { out->mapped = block.mapped ? block.mapped + out->memoryOffset : nullptr; break; }
    }
    if (!out->mapped) {
      vkDestroyBuffer(device_, out->buffer, nullptr);
      out->buffer = VK_NULL_HANDLE;
      freeSubMemory(out->memory, out->memoryOffset, out->memorySize);
      out->memory = VK_NULL_HANDLE;
      setErr(err, "host-visible buffer mapping unavailable");
      return false;
    }
  }
  bufferMemoryBytes_ += req.size;
  return true;
}

bool VulkanRenderer::submitImmediate(const std::function<void(VkCommandBuffer)>& fn) {
  // Kept only for rare setup paths that must observe completion before
  // returning; content streaming and frame-time work use queueUpload/flush.
  if (!queueUpload(fn)) return false;
  return flushUploads(true);
}

bool VulkanRenderer::ensureUploadCommand() {
  if (uploadActive_) return true;
  if (!device_ || uploadCmd_ == VK_NULL_HANDLE || uploadFence_ == VK_NULL_HANDLE) return false;
  if (uploadFencePending_) {
    // Only wait for the previous upload batch's fence (never the whole queue)
    // before reusing its command buffer and destroying its staging buffers.
    vkWaitForFences(device_, 1, &uploadFence_, VK_TRUE, UINT64_MAX);
    uploadFencePending_ = false;
    for (Buffer& s : uploadStaging_) destroyBuffer(&s);
    uploadStaging_.clear();
  }
  if (vkResetFences(device_, 1, &uploadFence_) != VK_SUCCESS) return false;
  if (vkResetCommandBuffer(uploadCmd_, 0) != VK_SUCCESS) return false;
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(uploadCmd_, &bi) != VK_SUCCESS) return false;
  uploadActive_ = true;
  return true;
}

bool VulkanRenderer::queueUpload(const std::function<void(VkCommandBuffer)>& fn) {
  if (!ensureUploadCommand()) return false;
  fn(uploadCmd_);
  return true;
}

bool VulkanRenderer::flushUploads(bool wait) {
  if (uploadActive_) {
    vkEndCommandBuffer(uploadCmd_);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &uploadCmd_;
    VkResult r = vkQueueSubmit(queue_, 1, &si, uploadFence_);
    uploadActive_ = false;
    if (r != VK_SUCCESS) {
      LOGE("upload queue submit failed: %d", static_cast<int>(r));
      for (Buffer& s : uploadStaging_) destroyBuffer(&s);
      uploadStaging_.clear();
      uploadFencePending_ = false;
      return false;
    }
    uploadFencePending_ = true;
  }
  if (wait && uploadFencePending_) {
    vkWaitForFences(device_, 1, &uploadFence_, VK_TRUE, UINT64_MAX);
    uploadFencePending_ = false;
    for (Buffer& s : uploadStaging_) destroyBuffer(&s);
    uploadStaging_.clear();
  }
  return true;
}

void VulkanRenderer::destroyUploadResources() {
  if (device_ == VK_NULL_HANDLE) return;
  if (uploadActive_) {
    // Discard an unsubmitted upload batch: its command buffer may name
    // resources that are about to be destroyed by swapchain/device teardown.
    if (uploadCmd_ != VK_NULL_HANDLE) {
      vkEndCommandBuffer(uploadCmd_);
      vkResetCommandBuffer(uploadCmd_, 0);
    }
    uploadActive_ = false;
  }
  if (uploadFencePending_ && uploadFence_ != VK_NULL_HANDLE) {
    vkWaitForFences(device_, 1, &uploadFence_, VK_TRUE, UINT64_MAX);
    uploadFencePending_ = false;
  }
  for (Buffer& s : uploadStaging_) destroyBuffer(&s);
  uploadStaging_.clear();
}

bool VulkanRenderer::createDeviceBuffer(const void* data, VkDeviceSize size, VkBufferUsageFlags usage,
                                        Buffer* out, std::string* err) {
  Buffer deviceBuf;
  if (!createBuffer(size, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &deviceBuf, err)) {
    return false;
  }
  if (!data || size == 0) {
    *out = deviceBuf;
    return true;
  }
  Buffer staging;
  if (!createBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                    &staging, err)) {
    destroyBuffer(&deviceBuf);
    return false;
  }
  std::memcpy(staging.mapped, data, size);
  bool ok = queueUpload([&](VkCommandBuffer cmd) {
    VkBufferCopy copy{0, 0, size};
    vkCmdCopyBuffer(cmd, staging.buffer, deviceBuf.buffer, 1, &copy);
  });
  if (!ok) {
    destroyBuffer(&staging);
    destroyBuffer(&deviceBuf);
    setErr(err, "buffer upload failed");
    return false;
  }
  // Staging memory stays alive until the upload fence signals; this removes
  // the vkQueueWaitIdle that previously stalled every model/texture upload.
  uploadStaging_.push_back(staging);
  stats_.uploadBytes += size;
  *out = deviceBuf;
  return true;
}

bool VulkanRenderer::createImage(uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage,
                                 VkImage* image, VkDeviceMemory* mem, std::string* err, uint32_t mipLevels,
                                 VkDeviceSize* outOffset, VkDeviceSize* outSize) {
  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = format;
  ici.extent = {w, h, 1};
  ici.mipLevels = std::max(1u, mipLevels);
  ici.arrayLayers = 1;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (vkCheck(vkCreateImage(device_, &ici, nullptr, image), "vkCreateImage", err) != VK_SUCCESS) return false;
  VkMemoryRequirements req{};
  vkGetImageMemoryRequirements(device_, *image, &req);
  VkDeviceSize off = 0, sz = 0;
  if (!allocateSubMemory(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, mem, &off, &sz)) {
    vkDestroyImage(device_, *image, nullptr);
    *image = VK_NULL_HANDLE;
    setErr(err, "image memory allocation failed");
    return false;
  }
  if (vkBindImageMemory(device_, *image, *mem, off) != VK_SUCCESS) {
    vkDestroyImage(device_, *image, nullptr);
    *image = VK_NULL_HANDLE;
    freeSubMemory(*mem, off, sz);
    *mem = VK_NULL_HANDLE;
    setErr(err, "vkBindImageMemory failed");
    return false;
  }
  if (outOffset) *outOffset = off;
  if (outSize) *outSize = sz;
  imageMemoryBytes_ += req.size;
  return true;
}

bool VulkanRenderer::createImage3D(uint32_t w, uint32_t h, uint32_t d, VkFormat format,
                                   VkImageUsageFlags usage, VkImage* image, VkDeviceMemory* mem,
                                   std::string* err, VkDeviceSize* outOffset, VkDeviceSize* outSize) {
  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType = VK_IMAGE_TYPE_3D;
  ici.format = format;
  ici.extent = {w, h, d};
  ici.mipLevels = 1;
  ici.arrayLayers = 1;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (vkCheck(vkCreateImage(device_, &ici, nullptr, image), "vkCreateImage(3D)", err) != VK_SUCCESS) return false;
  VkMemoryRequirements req{};
  vkGetImageMemoryRequirements(device_, *image, &req);
  VkDeviceSize off = 0, sz = 0;
  if (!allocateSubMemory(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, mem, &off, &sz)) {
    vkDestroyImage(device_, *image, nullptr);
    *image = VK_NULL_HANDLE;
    setErr(err, "3D image memory allocation failed");
    return false;
  }
  if (vkBindImageMemory(device_, *image, *mem, off) != VK_SUCCESS) {
    vkDestroyImage(device_, *image, nullptr);
    *image = VK_NULL_HANDLE;
    freeSubMemory(*mem, off, sz);
    *mem = VK_NULL_HANDLE;
    setErr(err, "vkBindImageMemory failed (3D)");
    return false;
  }
  if (outOffset) *outOffset = off;
  if (outSize) *outSize = sz;
  imageMemoryBytes_ += req.size;
  return true;
}

bool VulkanRenderer::createTexture3DFromData(const uint8_t* rgba, uint32_t size, Texture* out,
                                             const std::string& key, std::string* err) {
  out->width = static_cast<int>(size);
  out->height = static_cast<int>(size);
  out->key = key;
  if (!createImage3D(size, size, size, VK_FORMAT_R8G8B8A8_UNORM,
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                     &out->image, &out->memory, err,
                     &out->memoryOffset, &out->memorySize)) {
    return false;
  }
  const VkDeviceSize bytes = static_cast<VkDeviceSize>(size) * size * size * 4;
  Buffer staging;
  if (!createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                    &staging, err)) {
    return false;
  }
  std::memcpy(staging.mapped, rgba, static_cast<size_t>(bytes));
  bool ok = queueUpload([&](VkCommandBuffer cmd) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = out->image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {size, size, size};
    vkCmdCopyBufferToImage(cmd, staging.buffer, out->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);
  });
  if (!ok) {
    destroyBuffer(&staging);
    setErr(err, "3D texture upload failed");
    return false;
  }
  uploadStaging_.push_back(staging);
  stats_.uploadBytes += bytes;
  VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vci.image = out->image;
  vci.viewType = VK_IMAGE_VIEW_TYPE_3D;
  vci.format = VK_FORMAT_R8G8B8A8_UNORM;
  vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  if (vkCreateImageView(device_, &vci, nullptr, &out->view) != VK_SUCCESS) {
    setErr(err, "3D texture view failed");
    return false;
  }
  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sci.magFilter = VK_FILTER_LINEAR;
  sci.minFilter = VK_FILTER_LINEAR;
  sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
  sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  sci.maxLod = 0.0f;
  if (vkCreateSampler(device_, &sci, nullptr, &out->sampler) != VK_SUCCESS) {
    setErr(err, "3D sampler creation failed");
    return false;
  }
  return true;
}

bool VulkanRenderer::createGeneratedTextures(std::string* err) {
  // Tileable RGBA 3D noise: R = Perlin fBm, G = ridged |Perlin|, B = coarse
  // Perlin; identical to Web src/engine/noise.ts.
  {
    const uint32_t size = 48;
    uint8_t perm[512];
    makePerm(1337, perm);
    std::vector<uint8_t> data(static_cast<size_t>(size) * size * size * 4);
    const float scale = 4.0f / size;
    size_t i = 0;
    for (uint32_t z = 0; z < size; ++z) {
      for (uint32_t y = 0; y < size; ++y) {
        for (uint32_t x = 0; x < size; ++x) {
          const float px = x * scale, py = y * scale, pz = z * scale;
          const float fbm = fbm3(px, py, pz, perm, 4);
          const float ridged = 1 - std::fabs(perlin3(px * 2, py * 2, pz * 2, perm));
          const float coarse = perlin3(px * 0.5f, py * 0.5f, pz * 0.5f, perm);
          data[i++] = static_cast<uint8_t>(std::lround((fbm * 0.5f + 0.5f) * 255));
          data[i++] = static_cast<uint8_t>(std::lround(ridged * 255));
          data[i++] = static_cast<uint8_t>(std::lround((coarse * 0.5f + 0.5f) * 255));
          data[i++] = 255;
        }
      }
    }
    auto t = std::make_unique<Texture>();
    if (!createTexture3DFromData(data.data(), size, t.get(), "__noise3d", err)) return false;
    textures_["__noise3d"] = std::move(t);
  }
  // Seven 128x128 Perlin cloud sprites for additive cloud billboards.
  for (int variant = 0; variant < 7; ++variant) {
    uint8_t perm[512];
    makePerm(0x1e3du + static_cast<uint32_t>(variant) * 0x9e3779b1u, perm);
    const float z = variant * 13.7f + 0.5f;
    ImageData img;
    img.width = 128;
    img.height = 128;
    img.rgba.resize(128 * 128 * 4);
    size_t i = 0;
    for (int y = 0; y < 128; ++y) {
      for (int x = 0; x < 128; ++x) {
        const float a = perlinCloudAlpha(x / 127.0f, y / 127.0f, perm, z);
        img.rgba[i++] = 150;
        img.rgba[i++] = 150;
        img.rgba[i++] = 150;
        img.rgba[i++] = static_cast<uint8_t>(std::lround(a * 255));
      }
    }
    auto t = std::make_unique<Texture>();
    const std::string key = "__cloud" + std::to_string(variant);
    if (!createTextureFromImage(img, t.get(), key, err)) return false;
    textures_[key] = std::move(t);
  }
  // 1x1 transparent texture bound as uUI while the live HUD is drawn after
  // the composite (Web keeps the HUD out of the uiFbo round-trip).
  {
    ImageData clear;
    clear.width = 1;
    clear.height = 1;
    clear.rgba = {0, 0, 0, 0};
    auto t = std::make_unique<Texture>();
    if (!createTextureFromImage(clear, t.get(), "__transparent", err)) return false;
    textures_["__transparent"] = std::move(t);
  }
  // 1x1 white fallback also serves as the soft-particle depth dummy when no
  // depth copy is bound (scene depth treated as far).
  {
    ImageData white;
    white.width = 1;
    white.height = 1;
    white.rgba = {255, 255, 255, 255};
    auto t = std::make_unique<Texture>();
    if (!createTextureFromImage(white, t.get(), "__foreground", err)) return false;
    textures_["__foreground"] = std::move(t);
  }
  return true;
}

VulkanRenderer::Texture* VulkanRenderer::ensureTexture(const std::string& pathOrKey) {
  if (pathOrKey.empty()) return fallbackTexture();
  auto it = textures_.find(pathOrKey);
  if (it != textures_.end()) return it->second.get();
  Texture* t = fallbackTexture();
  loadTexture(pathOrKey, &t);
  return t ? t : fallbackTexture();
}

void VulkanRenderer::destroyTexture(Texture* t) {
  if (!t) return;
  if (t->view) vkDestroyImageView(device_, t->view, nullptr);
  if (t->sampler) vkDestroySampler(device_, t->sampler, nullptr);
  if (t->image) vkDestroyImage(device_, t->image, nullptr);
  if (t->memory) {
    if (imageMemoryBytes_ >= t->memorySize) imageMemoryBytes_ -= t->memorySize;
    freeSubMemory(t->memory, t->memoryOffset, t->memorySize);
  }
  delete t;
}

size_t VulkanRenderer::trimTextureCache() {
  if (!device_ || deviceLost_) return 0;
  std::set<Texture*> referenced;
  if (fallback_) referenced.insert(fallback_);
  if (uiTexture_) referenced.insert(uiTexture_);
  for (const auto& kv : models_) {
    if (!kv.second) continue;
    for (Texture* t : kv.second->materialTextures) if (t) referenced.insert(t);
  }
  vkDeviceWaitIdle(device_);
  resetDescriptorCaches();
  size_t cleared = 0;
  for (auto it = textures_.begin(); it != textures_.end();) {
    Texture* t = it->second.get();
    if (!t || it->first.rfind("__", 0) == 0 || referenced.count(t)) {
      ++it;
      continue;
    }
    destroyTexture(it->second.release());
    it = textures_.erase(it);
    ++cleared;
  }
  if (cleared) LOGI("texture cache trim: cleared %zu lazy GPU textures", cleared);
  return cleared;
}

void VulkanRenderer::destroyBuffer(Buffer* b) {
  if (!b) return;
  if (b->buffer) vkDestroyBuffer(device_, b->buffer, nullptr);
  if (b->memory) {
    if (bufferMemoryBytes_ >= b->memorySize) bufferMemoryBytes_ -= b->memorySize;
    freeSubMemory(b->memory, b->memoryOffset, b->memorySize);
  }
  b->buffer = VK_NULL_HANDLE;
  b->memory = VK_NULL_HANDLE;
  b->size = 0;
  b->memoryOffset = b->memorySize = 0;
  b->mapped = nullptr;
}

bool VulkanRenderer::createMeshFromArrays(const std::vector<float>& interleaved,
                                         const std::vector<uint32_t>& indices, Mesh* out,
                                         std::string* err) {
  out->indexCount = static_cast<uint32_t>(indices.size());
  if (!createDeviceBuffer(interleaved.data(), interleaved.size() * sizeof(float),
                          VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &out->vertex, err)) {
    return false;
  }
  if (!createDeviceBuffer(indices.data(), indices.size() * sizeof(uint32_t),
                          VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &out->index, err)) {
    destroyBuffer(&out->vertex);
    return false;
  }
  return true;
}

bool VulkanRenderer::allocDynamic(const void* data, VkDeviceSize bytes, VkDeviceSize* offset) {
  if (!frameActive_ || bytes == 0) return false;
  Frame& f = frames_[currentFrame_];
  const VkDeviceSize aligned = (f.dynOffset + 3) & ~3ull;
  if (aligned + bytes > f.dynCapacity) {
    LOGE("dynamic vertex arena exhausted (%llu + %llu > %llu)",
         static_cast<unsigned long long>(aligned), static_cast<unsigned long long>(bytes),
         static_cast<unsigned long long>(f.dynCapacity));
    return false;
  }
  std::memcpy(f.dynMapped + aligned, data, static_cast<size_t>(bytes));
  *offset = aligned;
  f.dynOffset = aligned + bytes;
  return true;
}

bool VulkanRenderer::beginUbo(PipelineInfo* pipe, uint8_t** block, VkDeviceSize* offset) {
  Frame& f = frames_[currentFrame_];
  const VkDeviceSize aligned = (f.uboOffset + 255) & ~255ull;
  const VkDeviceSize size = std::max<uint32_t>(pipe->uboSize, 16);
  const VkDeviceSize padded = (size + 255) & ~255ull;
  if (aligned + padded > f.uboCapacity) return false;
  *offset = aligned;
  *block = f.uboMapped + aligned;
  std::memset(*block, 0, static_cast<size_t>(size));
  f.uboOffset = aligned + padded;
  return true;
}

void VulkanRenderer::recordDrawArrays(PipelineInfo* pipe, VkDescriptorSet /*set*/, const Buffer& vb,
                                      VkDeviceSize offset, uint32_t count) {
  if (!frameActive_ || !pipe) return;
  VkCommandBuffer c = cmd();
  vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->pipeline);
  if (pipe->pipeline != lastPipeline_) { lastPipeline_ = pipe->pipeline; stats_.pipelineSwitches++; }
  uint32_t dynCount = pendingHasDynamicOffset_ ? 1u : 0u;
  vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->layout, 0,
                          pendingSetCount_, pendingSets_, dynCount,
                          dynCount ? &pendingDynamicOffset_ : nullptr);
  vkCmdBindVertexBuffers(c, 0, 1, &vb.buffer, &offset);
  vkCmdDraw(c, count, 1, 0, 0);
  stats_.draws++;
  stats_.triangles += count / 3;
}

void VulkanRenderer::recordDrawArraysInstanced(PipelineInfo* pipe, VkDescriptorSet /*set*/,
                                               const Buffer& vb, VkDeviceSize vbOffset,
                                               uint32_t vertexCount, const Buffer& instanceVb,
                                               VkDeviceSize instanceOffset, uint32_t instanceCount) {
  if (!frameActive_ || !pipe) return;
  VkCommandBuffer c = cmd();
  vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->pipeline);
  if (pipe->pipeline != lastPipeline_) { lastPipeline_ = pipe->pipeline; stats_.pipelineSwitches++; }
  uint32_t dynCount = pendingHasDynamicOffset_ ? 1u : 0u;
  vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->layout, 0,
                          pendingSetCount_, pendingSets_, dynCount,
                          dynCount ? &pendingDynamicOffset_ : nullptr);
  VkBuffer vbs[2] = {vb.buffer, instanceVb.buffer};
  VkDeviceSize offs[2] = {vbOffset, instanceOffset};
  vkCmdBindVertexBuffers(c, 0, 2, vbs, offs);
  vkCmdDraw(c, vertexCount, instanceCount, 0, 0);
  stats_.draws++;
  stats_.triangles += static_cast<uint64_t>(instanceCount) * (vertexCount / 3);
}

bool VulkanRenderer::createTextureFromImage(const ImageData& img, Texture* out, const std::string& key,
                                            std::string* err) {
  if (img.width <= 0 || img.height <= 0) {
    setErr(err, "empty image");
    return false;
  }
  out->width = img.width;
  out->height = img.height;
  out->key = key;
  // Web uploadTexture generates a full mipmap chain (LINEAR_MIPMAP_LINEAR) for
  // all image assets; UI/generated "__" textures stay level 0 as on Web.
  uint32_t mipLevels = 1;
  const uint32_t width = static_cast<uint32_t>(img.width);
  const uint32_t height = static_cast<uint32_t>(img.height);
  if (key.rfind("__", 0) != 0 && std::max(width, height) > 1) {
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(physical_, VK_FORMAT_R8G8B8A8_UNORM, &fp);
    const bool canBlit = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
                         (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
    if (canBlit) {
      uint32_t dim = std::max(width, height);
      while (dim > 1) { dim >>= 1; ++mipLevels; }
    }
  }
  if (!createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   &out->image, &out->memory, err, mipLevels,
                   &out->memoryOffset, &out->memorySize)) {
    return false;
  }
  const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4;
  Buffer staging;
  if (!createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                    &staging, err)) {
    return false;
  }
  std::memcpy(staging.mapped, img.rgba.data(), bytes);
  bool ok = queueUpload([&](VkCommandBuffer cmd) {
    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.srcAccessMask = 0;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = out->image;
    bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &bar);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {width, height, 1};
    vkCmdCopyBufferToImage(cmd, staging.buffer, out->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    if (mipLevels > 1) {
      uint32_t sw = width, sh = height;
      for (uint32_t i = 1; i < mipLevels; ++i) {
        VkImageMemoryBarrier srcBar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        srcBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        srcBar.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        srcBar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        srcBar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        srcBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        srcBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        srcBar.image = out->image;
        srcBar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &srcBar);
        const uint32_t dw = std::max(1u, width >> i);
        const uint32_t dh = std::max(1u, height >> i);
        VkImageBlit region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, 1};
        region.srcOffsets[0] = {0, 0, 0};
        region.srcOffsets[1] = {static_cast<int32_t>(sw), static_cast<int32_t>(sh), 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1};
        region.dstOffsets[0] = {0, 0, 0};
        region.dstOffsets[1] = {static_cast<int32_t>(dw), static_cast<int32_t>(dh), 1};
        vkCmdBlitImage(cmd, out->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       out->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_LINEAR);
        sw = dw; sh = dh;
      }
    }
    for (uint32_t i = 0; i < mipLevels; ++i) {
      const bool srcLevel = mipLevels > 1 && i < mipLevels - 1;
      VkImageMemoryBarrier post{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      post.srcAccessMask = srcLevel ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
      post.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      post.oldLayout = srcLevel ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      post.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      post.image = out->image;
      post.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, i, 1, 0, 1};
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                           0, nullptr, 0, nullptr, 1, &post);
    }
  });
  if (!ok) {
    destroyBuffer(&staging);
    setErr(err, "texture upload failed");
    return false;
  }
  uploadStaging_.push_back(staging);
  stats_.uploadBytes += bytes;
  VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vci.image = out->image;
  vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vci.format = VK_FORMAT_R8G8B8A8_UNORM;
  vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, 1};
  if (vkCreateImageView(device_, &vci, nullptr, &out->view) != VK_SUCCESS) {
    setErr(err, "texture view failed");
    return false;
  }
  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sci.magFilter = VK_FILTER_LINEAR;
  sci.minFilter = VK_FILTER_LINEAR;
  sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
  sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
  sci.maxLod = static_cast<float>(mipLevels - 1);
  if (vkCreateSampler(device_, &sci, nullptr, &out->sampler) != VK_SUCCESS) {
    setErr(err, "sampler creation failed");
    return false;
  }
  return true;
}

VulkanRenderer::Texture* VulkanRenderer::fallbackTexture() {
  if (fallback_) return fallback_;
  ImageData white;
  white.width = 1;
  white.height = 1;
  white.rgba = {255, 255, 255, 255};
  auto t = std::make_unique<Texture>();
  std::string err;
  if (!createTextureFromImage(white, t.get(), "__white__", &err)) {
    LOGE("fallback texture failed: %s", err.c_str());
    return nullptr;
  }
  fallback_ = t.get();
  textures_["__white__"] = std::move(t);
  return fallback_;
}

bool VulkanRenderer::loadTexture(const std::string& path, Texture** out) {
  auto it = textures_.find(path);
  if (it != textures_.end()) {
    *out = it->second.get();
    return true;
  }
  ImageData img;
  if (!assets_->loadImage(path, &img, true)) {
    *out = fallbackTexture();
    return false;
  }
  // Match browser image-element uploads with UNPACK_PREMULTIPLY_ALPHA_WEBGL
  // false: fully transparent pixels lose their hidden RGB (zero), while
  // partially transparent pixels keep their colour. Several shared assets
  // (_flare2, _hexagon) rely on RGB being masked by alpha (e.g. the post
  // composite samples .r/.g of the flare shape without multiplying alpha).
  for (size_t i = 0; i < static_cast<size_t>(img.width) * img.height; ++i) {
    if (img.rgba[i * 4 + 3] == 0) {
      img.rgba[i * 4 + 0] = 0;
      img.rgba[i * 4 + 1] = 0;
      img.rgba[i * 4 + 2] = 0;
    }
  }
  auto t = std::make_unique<Texture>();
  std::string err;
  if (!createTextureFromImage(img, t.get(), path, &err)) {
    LOGE("texture %s: %s", path.c_str(), err.c_str());
    *out = fallbackTexture();
    return false;
  }
  *out = t.get();
  textures_[path] = std::move(t);
  return true;
}

bool VulkanRenderer::loadModel(const std::string& name, std::string* err) {
  if (models_.count(name)) return true;
  std::string text;
  if (!assets_->readText("assets/models/" + name + ".json", &text)) {
    if (!assets_->readText("assets/models/" + name + "_color.json", &text)) {
      // Some aliases use a different file base (e.g. adShield -> AddonShield).
      setErr(err, "model not found: " + name);
      return false;
    }
  }
  ie::Json root;
  try {
    root = ie::Json::parse(text);
  } catch (const std::exception& e) {
    setErr(err, std::string("model ") + name + ": " + e.what());
    return false;
  }
  auto model = std::make_unique<Model>();
  std::map<std::string, int> matIndex;
  const ie::Json& mats = root["materials"];
  for (size_t i = 0; i < mats.items().size(); ++i) {
    const ie::Json& m = mats.items()[i];
    matIndex[m["name"].asString()] = static_cast<int>(i);
    float alpha = static_cast<float>(m["alpha"].asNumber(1.0));
    std::string texPath = m["texture"].asString();
    Texture* tex = fallbackTexture();
    if (!texPath.empty()) {
      if (!loadTexture(texPath, &tex)) tex = fallbackTexture();
    }
    model->materialTextures.push_back(tex);
    model->materialAlpha.push_back(alpha);
  }
  if (model->materialTextures.empty()) {
    model->materialTextures.push_back(fallbackTexture());
    model->materialAlpha.push_back(1.0f);
  }
  for (const ie::Json& meshJson : root["meshes"].items()) {
    const auto& posItems = meshJson["positions"].items();
    const size_t vertexCount = posItems.size() / 3;
    if (vertexCount == 0) continue;
    std::vector<float> positions(vertexCount * 3);
    for (size_t i = 0; i < positions.size(); ++i) positions[i] = static_cast<float>(posItems[i].asNumber());
    const auto& idxItems = meshJson["indices"].items();
    std::vector<uint32_t> indices(idxItems.size());
    for (size_t i = 0; i < indices.size(); ++i) indices[i] = static_cast<uint32_t>(idxItems[i].asNumber());
    // Shared XNA content is clockwise; WebGL loader swaps the 2nd/3rd index on
    // upload to match GL's CCW front-face. Do the same here.
    for (size_t i = 0; i + 2 < indices.size(); i += 3) std::swap(indices[i + 1], indices[i + 2]);
    std::vector<float> normals;
    const auto& nItems = meshJson["normals"].items();
    if (nItems.size() == positions.size()) {
      normals.resize(nItems.size());
      for (size_t i = 0; i < normals.size(); ++i) normals[i] = static_cast<float>(nItems[i].asNumber());
    } else {
      normals.assign(positions.size(), 0.0f);
      for (size_t i = 0; i + 2 < indices.size(); i += 3) {
        const uint32_t ia = indices[i] * 3, ib = indices[i + 1] * 3, ic = indices[i + 2] * 3;
        const float abx = positions[ib] - positions[ia], aby = positions[ib + 1] - positions[ia + 1], abz = positions[ib + 2] - positions[ia + 2];
        const float acx = positions[ic] - positions[ia], acy = positions[ic + 1] - positions[ia + 1], acz = positions[ic + 2] - positions[ia + 2];
        float nx = aby * acz - abz * acy, ny = abz * acx - abx * acz, nz = abx * acy - aby * acx;
        const float l = std::sqrt(nx * nx + ny * ny + nz * nz) + 1e-10f;
        nx /= l; ny /= l; nz /= l;
        normals[ia] += nx; normals[ia + 1] += ny; normals[ia + 2] += nz;
        normals[ib] += nx; normals[ib + 1] += ny; normals[ib + 2] += nz;
        normals[ic] += nx; normals[ic + 1] += ny; normals[ic + 2] += nz;
      }
      for (size_t i = 0; i < vertexCount; ++i) {
        const float nx = normals[i * 3], ny = normals[i * 3 + 1], nz = normals[i * 3 + 2];
        const float l = std::sqrt(nx * nx + ny * ny + nz * nz) + 1e-10f;
        normals[i * 3] /= l; normals[i * 3 + 1] /= l; normals[i * 3 + 2] /= l;
      }
    }
    std::vector<float> uvs;
    const auto& uvItems = meshJson["uvs"].items();
    if (uvItems.size() == vertexCount * 2) {
      uvs.resize(uvItems.size());
      for (size_t i = 0; i < uvs.size(); ++i) uvs[i] = static_cast<float>(uvItems[i].asNumber());
    } else {
      uvs.assign(vertexCount * 2, 0.0f);
    }
    std::vector<float> verts(vertexCount * 8);
    for (size_t i = 0; i < vertexCount; ++i) {
      float* v = verts.data() + i * 8;
      v[0] = positions[i * 3]; v[1] = positions[i * 3 + 1]; v[2] = positions[i * 3 + 2];
      v[3] = normals[i * 3]; v[4] = normals[i * 3 + 1]; v[5] = normals[i * 3 + 2];
      v[6] = uvs[i * 2]; v[7] = uvs[i * 2 + 1];
    }
    Mesh mesh;
    const std::string matName = meshJson["material"].asString();
    auto mit = matIndex.find(matName);
    mesh.materialIndex = mit == matIndex.end() ? 0u : static_cast<uint32_t>(mit->second);
    mesh.indexCount = static_cast<uint32_t>(indices.size());
    std::string subErr;
    if (!createDeviceBuffer(verts.data(), verts.size() * sizeof(float), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                            &mesh.vertex, &subErr) ||
        !createDeviceBuffer(indices.data(), indices.size() * sizeof(uint32_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                            &mesh.index, &subErr)) {
      setErr(err, std::string("model ") + name + ": " + subErr);
      return false;
    }
    model->meshes.push_back(mesh);
  }
  models_[name] = std::move(model);
  return true;
}

bool VulkanRenderer::preloadModel(const std::string& name, std::string* err) {
  if (!device_) return false;
  static const std::map<std::string, std::string> kAliasFiles = {
      {"adRepair", "AddonRepair"}, {"adShield", "AddonShield"},
      {"adNitro", "AddonNitro"}, {"adHomingMissile", "AddonHomingMissile"},
  };
  std::string fileBase = name;
  auto it = kAliasFiles.find(name);
  if (it != kAliasFiles.end()) fileBase = it->second;
  return loadModel(fileBase, err);
}

void VulkanRenderer::setSwapInterval(float seconds) {
  if (seconds <= 0.0f) seconds = 1.0f / 60.0f;
  uint64_t ns = static_cast<uint64_t>(static_cast<double>(seconds) * 1.0e9 + 0.5);
  if (ns < 8333333ull) ns = 8333333ull;
  if (ns > 100000000ull) ns = 100000000ull;
  const uint64_t diff = ns > desiredSwapNs_ ? ns - desiredSwapNs_ : desiredSwapNs_ - ns;
  if (diff < 1000ull) return;  // float 1/60 rounding: keep the exact first value
  desiredSwapNs_ = ns;
}

void VulkanRenderer::setCamera(const RenderCamera& cam, const float skyHsb[3], float nearPlane, float farPlane) {
  cam_ = cam;
  nearPlane_ = nearPlane;
  farPlane_ = farPlane;
  if (skyHsb) {
    skyHsb_[0] = skyHsb[0];
    skyHsb_[1] = skyHsb[1];
    skyHsb_[2] = skyHsb[2];
  }
}

void VulkanRenderer::endActivePass() {
  if (activePass_ != ActivePass::None) {
    const ActivePass ended = activePass_;
    vkCmdEndRenderPass(cmd());
    activePass_ = ActivePass::None;
    const uint32_t slot = currentFrame_ % kFramesInFlight;
    VkQueryPool pool = gpuQueryPools_[slot];
    if (pool != VK_NULL_HANDLE) {
      uint32_t idx = 0;
      if (ended == ActivePass::Sky) idx = 1;
      else if (ended == ActivePass::Scene) idx = 2;
      else if (ended == ActivePass::Bb) idx = 3;
      if (idx != 0 && !(gpuPassMask_[slot] & (1u << idx))) {
        gpuPassMask_[slot] |= 1u << idx;
        vkCmdWriteTimestamp(cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, idx);
      }
    }
  }
}

void VulkanRenderer::ensureScenePass() {
  if (activePass_ == ActivePass::Scene) return;
  if (activePass_ != ActivePass::Sky && activePass_ != ActivePass::None) return;
  if (activePass_ == ActivePass::Sky) endActivePass();
  if (scenePassDone_ || !off().scene.fb) return;
  VkClearValue clears[2]{};
  clears[0].color = {{0.0f, 0.0f, 0.0f, 0.0f}};
  clears[1].depthStencil = {1.0f, 0};
  VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rp.renderPass = scenePass_;
  rp.framebuffer = off().scene.fb;
  rp.renderArea = {{0, 0}, renderExtent_};
  rp.clearValueCount = 2;
  rp.pClearValues = clears;
  vkCmdBeginRenderPass(cmd(), &rp, VK_SUBPASS_CONTENTS_INLINE);
  VkViewport vp{0.0f, 0.0f, static_cast<float>(renderExtent_.width), static_cast<float>(renderExtent_.height), 0.0f, 1.0f};
  VkRect2D sc{{0, 0}, renderExtent_};
  vkCmdSetViewport(cmd(), 0, 1, &vp);
  vkCmdSetScissor(cmd(), 0, 1, &sc);
  activePass_ = ActivePass::Scene;
  scenePassDone_ = true;
}

void VulkanRenderer::ensureBbPass() {
  if (activePass_ == ActivePass::Bb) return;
  ensureScenePass();
  if (activePass_ == ActivePass::Scene) endActivePass();
  if (bbPassDone_ || !off().bb.fb) return;
  // Copy the opaque depth to the sampled depth target so smoke can soft-fade
  // against geometry (blog post.blitDepth; no feedback because bb samples the
  // copy, not the active depth attachment).
  if (off().depthCopy.tex && off().sceneDepthImage) {
    VkImageMemoryBarrier pre[2]{};
    pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    pre[0].oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    pre[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[0].image = off().sceneDepthImage;
    pre[0].subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre[1].srcAccessMask = 0;
    pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    pre[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    pre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[1].image = off().depthCopy.tex->image;
    pre[1].subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                  VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, pre);
    VkImageCopy reg{};
    reg.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    reg.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    reg.extent = {renderExtent_.width, renderExtent_.height, 1};
    vkCmdCopyImage(cmd(), off().sceneDepthImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   off().depthCopy.tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    VkImageMemoryBarrier post[2]{};
    post[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    post[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    post[0].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    post[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    post[0].newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    post[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post[0].image = off().sceneDepthImage;
    post[0].subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    post[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    post[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    post[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    post[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    post[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    post[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post[1].image = off().depthCopy.tex->image;
    post[1].subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                             VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 2, post);
  }
  VkClearValue clears[2]{};
  clears[0].color = {{0.0f, 0.0f, 0.0f, 0.0f}};
  clears[1].depthStencil = {1.0f, 0};
  VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rp.renderPass = bbPass_;
  rp.framebuffer = off().bb.fb;
  rp.renderArea = {{0, 0}, renderExtent_};
  rp.clearValueCount = 2;
  rp.pClearValues = clears;
  vkCmdBeginRenderPass(cmd(), &rp, VK_SUBPASS_CONTENTS_INLINE);
  VkViewport vp{0.0f, 0.0f, static_cast<float>(renderExtent_.width), static_cast<float>(renderExtent_.height), 0.0f, 1.0f};
  VkRect2D sc{{0, 0}, renderExtent_};
  vkCmdSetViewport(cmd(), 0, 1, &vp);
  vkCmdSetScissor(cmd(), 0, 1, &sc);
  activePass_ = ActivePass::Bb;
  bbPassDone_ = true;
}

bool VulkanRenderer::beginFrame() {
  if (!device_ || !window_ || deviceLost_) return false;
  if (swapchainDirty_) {
    if (!setWindow(window_, nullptr)) return false;
  }
  if (swappySwapchainActive_ && desiredSwapNs_ != appliedSwapNs_) {
    SwappyVk_setSwapIntervalNS(device_, swapchain_, desiredSwapNs_);
    appliedSwapNs_ = desiredSwapNs_;
    LOGI("Swappy swap interval -> %.2fms", static_cast<double>(desiredSwapNs_) / 1.0e6);
  }
  const uint32_t slot = currentFrame_ % kFramesInFlight;
  VkQueryPool pool = gpuQueryPools_[slot];
  Frame& f = frames_[slot];
  const VkResult wr = vkWaitForFences(device_, 1, &f.fence, VK_TRUE, UINT64_MAX);
  if (wr == VK_ERROR_DEVICE_LOST) {
    LOGE("vkWaitForFences: VK_ERROR_DEVICE_LOST");
    deviceLost_ = true;
    return false;
  }
  vkResetFences(device_, 1, &f.fence);
  if (pool != VK_NULL_HANDLE && gpuQueryPending_[slot]) {
    uint64_t ts[6] = {0, 0, 0, 0, 0, 0};
    const VkResult qr = vkGetQueryPoolResults(device_, pool, 0, 6, sizeof(ts), ts,
                                              sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    gpuQueryPending_[slot] = false;
    if (qr == VK_ERROR_DEVICE_LOST) {
      LOGE("vkGetQueryPoolResults: VK_ERROR_DEVICE_LOST");
      deviceLost_ = true;
      return false;
    }
    auto msBetween = [&](uint64_t a, uint64_t b, float* out) {
      if (b >= a) {
        *out = static_cast<float>(
            static_cast<double>(b - a) * static_cast<double>(gpuTimestampPeriodNs_) / 1.0e6);
      }
    };
    if (qr == VK_SUCCESS && ts[5] >= ts[0]) {
      msBetween(ts[0], ts[5], &stats_.gpuTimeMs);
      msBetween(ts[0], ts[1], &stats_.gpuSkyMs);
      msBetween(ts[1], ts[2], &stats_.gpuSceneMs);
      msBetween(ts[2], ts[3], &stats_.gpuBillboardsMs);
      msBetween(ts[3], ts[4], &stats_.gpuPostMs);
    }
  }

  VkResult ar = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX, f.imageAvailable, VK_NULL_HANDLE, &imageIndex_);
  if (ar == VK_ERROR_DEVICE_LOST) {
    LOGE("vkAcquireNextImageKHR: VK_ERROR_DEVICE_LOST");
    deviceLost_ = true;
    return false;
  }
  if (ar == VK_ERROR_OUT_OF_DATE_KHR || ar == VK_SUBOPTIMAL_KHR) {
    if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
      if (!setWindow(window_, nullptr)) return false;
      vkWaitForFences(device_, 1, &f.fence, VK_TRUE, UINT64_MAX);
      vkResetFences(device_, 1, &f.fence);
      ar = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX, f.imageAvailable, VK_NULL_HANDLE, &imageIndex_);
      if (ar == VK_ERROR_DEVICE_LOST) {
        LOGE("vkAcquireNextImageKHR (recreate): VK_ERROR_DEVICE_LOST");
        deviceLost_ = true;
        return false;
      }
    }
  }
  if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) return false;

  // Descriptor sets are cached per frame slot across frames (dynamic UBO
  // offset), so the descriptor pool is not reset here.
  vkResetCommandBuffer(f.cmd, 0);
  f.uboOffset = 0;
  f.dynOffset = 0;
  pendingHasDynamicOffset_ = false;
  pendingDynamicOffset_ = 0;
  for (auto& kv : bbqBatches_) kv.second.clear();
  bbqHasInstances_ = false;
  smokeQuads_.clear();
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(f.cmd, &bi);
  gpuPassMask_[slot] = 0;
  if (pool != VK_NULL_HANDLE) {
    vkCmdResetQueryPool(f.cmd, pool, 0, 6);
    vkCmdWriteTimestamp(f.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool, 0);
  }

  // Upload the latest software-painted UI into this frame slot. Each slot
  // tracks the HUD version it contains, so successive frames never alternate
  // between a fresh texture and a stale one (the old flicker source).
  const uint8_t overlayMode = uiOverlayMode_ ? 1 : 0;
  if (hudVersion_ != 0 && pendingHud_.width == static_cast<int>(hudWidth_) &&
      pendingHud_.height == static_cast<int>(hudHeight_) &&
      (uiFrameVersion_[currentFrame_] != hudVersion_ || uiFrameOverlayMode_[currentFrame_] != overlayMode)) {
    Texture* dst = uiFrameTextures_[currentFrame_].get();
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(hudWidth_) * hudHeight_ * 4;
    uint8_t* out = hudStaging_[currentFrame_].mapped;
    if (overlayMode) {
      // Web ScreenOverlay draws the menu canvas into transparent uiFbo with
      // SRC_ALPHA blending (colour*a, alpha^2); composite then mixes by alpha.
      const size_t count = static_cast<size_t>(hudWidth_) * hudHeight_;
      const uint8_t* src = pendingHud_.rgba.data();
      for (size_t i = 0; i < count; ++i) {
        const uint32_t a = src[i * 4 + 3];
        const uint32_t a2 = (a * a + 127u) / 255u;
        out[i * 4 + 0] = static_cast<uint8_t>((src[i * 4 + 0] * a + 127u) / 255u);
        out[i * 4 + 1] = static_cast<uint8_t>((src[i * 4 + 1] * a + 127u) / 255u);
        out[i * 4 + 2] = static_cast<uint8_t>((src[i * 4 + 2] * a + 127u) / 255u);
        out[i * 4 + 3] = static_cast<uint8_t>(a2);
      }
    } else {
      // Live HUD: straight RGBA (Web HudOverlay.draw passes the canvas texture
      // straight through SRC_ALPHA blending after the composite).
      std::memcpy(out, pendingHud_.rgba.data(), static_cast<size_t>(bytes));
    }
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = dst->image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {hudWidth_, hudHeight_, 1};
    vkCmdCopyBufferToImage(f.cmd, hudStaging_[currentFrame_].buffer, dst->image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);
    uiFrameVersion_[currentFrame_] = hudVersion_;
    uiFrameOverlayMode_[currentFrame_] = overlayMode;
    stats_.uploadBytes += bytes;
  }
  hudDirty_ = false;

  activePass_ = ActivePass::None;
  scenePassDone_ = false;
  bbPassDone_ = false;
  frameActive_ = true;
  stats_.draws = 0;
  stats_.triangles = 0;
  stats_.pipelineSwitches = 0;
  lastPipeline_ = VK_NULL_HANDLE;
  updateMemoryStats();

  // Stage 1: sky target (colour only, never blurred).
  return beginSkyPass();
}

bool VulkanRenderer::beginSkyPass() {
  if (!off().sky.fb || !frameActive_) return false;
  VkClearValue clear{};
  clear.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
  VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rp.renderPass = skyPass_;
  rp.framebuffer = off().sky.fb;
  rp.renderArea = {{0, 0}, renderExtent_};
  rp.clearValueCount = 1;
  rp.pClearValues = &clear;
  vkCmdBeginRenderPass(cmd(), &rp, VK_SUBPASS_CONTENTS_INLINE);
  VkViewport vp{0.0f, 0.0f, static_cast<float>(renderExtent_.width), static_cast<float>(renderExtent_.height), 0.0f, 1.0f};
  VkRect2D sc{{0, 0}, renderExtent_};
  vkCmdSetViewport(cmd(), 0, 1, &vp);
  vkCmdSetScissor(cmd(), 0, 1, &sc);
  activePass_ = ActivePass::Sky;
  scenePassDone_ = false;
  bbPassDone_ = false;
  return true;
}
bool VulkanRenderer::runPostPass(const std::string& pipelineKey, VkFramebuffer fb, uint32_t w, uint32_t h,
                                 std::initializer_list<Texture*> textures,
                                 const std::function<void(uint8_t* block, const PipelineInfo* pipe)>& writeUbo) {
  if (!frameActive_ || !fb) return false;
  auto pit = pipelines_.find(pipelineKey);
  if (pit == pipelines_.end()) return false;
  PipelineInfo* pipe = &pit->second;
  Frame& f = frames_[currentFrame_];
  uint8_t* block = nullptr;
  VkDeviceSize offset = 0;
  if (pipe->hasUbo) {
    if (!beginUbo(pipe, &block, &offset)) return false;
    if (writeUbo) writeUbo(block, pipe);
  }
  VkClearValue clear{};
  clear.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
  VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rp.renderPass = colorPass_;
  rp.framebuffer = fb;
  rp.renderArea = {{0, 0}, {w, h}};
  rp.clearValueCount = 1;
  rp.pClearValues = &clear;
  vkCmdBeginRenderPass(cmd(), &rp, VK_SUBPASS_CONTENTS_INLINE);
  VkViewport vp{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
  VkRect2D sc{{0, 0}, {w, h}};
  vkCmdSetViewport(cmd(), 0, 1, &vp);
  vkCmdSetScissor(cmd(), 0, 1, &sc);
  VkDescriptorSet set = VK_NULL_HANDLE;
  if (!allocateDescriptorSet(pipe, f.ubo, offset, pipe->hasUbo ? pipe->uboSize : 16, textures, &set)) {
    vkCmdEndRenderPass(cmd());
    return false;
  }
  recordDrawArrays(pipe, set, fullscreenVb_, 0, 3);
  vkCmdEndRenderPass(cmd());
  return true;
}

bool VulkanRenderer::allocateDescriptorSet(PipelineInfo* pipe, const Buffer& ubo, VkDeviceSize uboOffset,
                                           uint32_t uboRange, std::initializer_list<Texture*> textures,
                                           VkDescriptorSet* out) {
  Frame& f = frames_[currentFrame_];
  const size_t textureCount = textures.size();
  uint64_t key = 1469598103934665603ull;
  auto mix = [&key](uint64_t v) {
    key ^= v;
    key *= 1099511628211ull;
  };
  mix(reinterpret_cast<uintptr_t>(pipe));
  mix(pipe->setLayoutCount);
  mix(static_cast<uint64_t>(textureCount));
  for (Texture* t : textures) mix(reinterpret_cast<uintptr_t>(t));

  auto hit = f.descCache.find(key);
  if (hit != f.descCache.end()) {
    pendingSets_[0] = hit->second.sets[0];
    pendingSets_[1] = pipe->setLayoutCount > 1 ? hit->second.sets[1] : VK_NULL_HANDLE;
    pendingSetCount_ = pipe->setLayoutCount;
    pendingHasDynamicOffset_ = pipe->hasUbo;
    pendingDynamicOffset_ = static_cast<uint32_t>(uboOffset);
    *out = hit->second.sets[0];
    return true;
  }

  VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  ai.descriptorPool = f.descPool;
  ai.descriptorSetCount = pipe->setLayoutCount;
  ai.pSetLayouts = pipe->setLayouts;
  VkDescriptorSet sets[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  if (vkAllocateDescriptorSets(device_, &ai, sets) != VK_SUCCESS) return false;

  std::vector<VkWriteDescriptorSet> writes;
  writes.reserve(1 + pipe->samplers.size());
  VkDescriptorBufferInfo bi{};
  VkDescriptorImageInfo imageInfos[8]{};
  if (pipe->hasUbo) {
    // Dynamic offset is supplied at bind time, so the descriptor itself only
    // names (buffer, 0, range) once and stays valid for every draw.
    bi.buffer = ubo.buffer;
    bi.offset = 0;
    bi.range = uboRange;
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = sets[0];
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    w.pBufferInfo = &bi;
    writes.push_back(w);
  }
  if (!pipe->samplers.empty()) {
    for (size_t i = 0; i < pipe->samplers.size() && i < 8; ++i) {
      Texture* t = i < textureCount && textures.begin()[i] ? textures.begin()[i] : fallbackTexture();
      imageInfos[i].sampler = t ? t->sampler : VK_NULL_HANDLE;
      imageInfos[i].imageView = t ? t->view : VK_NULL_HANDLE;
      imageInfos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      w.dstSet = sets[1];
      w.dstBinding = pipe->samplers[i].binding;
      w.descriptorCount = 1;
      w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      w.pImageInfo = &imageInfos[i];
      writes.push_back(w);
    }
  }
  if (!writes.empty()) {
    vkUpdateDescriptorSets(device_, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
  }
  CachedDescriptor cached;
  cached.sets[0] = sets[0];
  cached.sets[1] = pipe->setLayoutCount > 1 ? sets[1] : VK_NULL_HANDLE;
  f.descCache.emplace(key, cached);
  pendingSets_[0] = sets[0];
  pendingSets_[1] = cached.sets[1];
  pendingSetCount_ = pipe->setLayoutCount;
  pendingHasDynamicOffset_ = pipe->hasUbo;
  pendingDynamicOffset_ = static_cast<uint32_t>(uboOffset);
  *out = sets[0];
  return true;
}

void VulkanRenderer::resetDescriptorCaches() {
  if (device_ == VK_NULL_HANDLE) return;
  for (Frame& f : frames_) {
    f.descCache.clear();
    if (f.descPool) vkResetDescriptorPool(device_, f.descPool, 0);
  }
  pendingSets_[0] = pendingSets_[1] = VK_NULL_HANDLE;
  pendingSetCount_ = 0;
  pendingHasDynamicOffset_ = false;
  pendingDynamicOffset_ = 0;
}

void VulkanRenderer::recordDraw(PipelineInfo* pipe, VkDescriptorSet /*set*/, const Mesh* mesh, uint32_t vertexCount, bool indexed) {
  if (!frameActive_ || !pipe) return;
  VkCommandBuffer c = cmd();
  vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->pipeline);
  if (pipe->pipeline != lastPipeline_) { lastPipeline_ = pipe->pipeline; stats_.pipelineSwitches++; }
  uint32_t dynCount = pendingHasDynamicOffset_ ? 1u : 0u;
  vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->layout, 0,
                          pendingSetCount_, pendingSets_, dynCount,
                          dynCount ? &pendingDynamicOffset_ : nullptr);
  if (indexed && mesh) {
    VkDeviceSize off = 0;
    vkCmdBindVertexBuffers(c, 0, 1, &mesh->vertex.buffer, &off);
    vkCmdBindIndexBuffer(c, mesh->index.buffer, 0, VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(c, mesh->indexCount, 1, 0, 0, 0);
    stats_.draws++;
    stats_.triangles += mesh->indexCount / 3;
  } else if (vertexCount > 0) {
    VkDeviceSize off = 0;
    Buffer* vb = &fullscreenVb_;
    vkCmdBindVertexBuffers(c, 0, 1, &vb->buffer, &off);
    vkCmdDraw(c, vertexCount, 1, 0, 0);
    stats_.draws++;
    stats_.triangles += vertexCount / 3;
  }
}


void VulkanRenderer::drawSky(const std::string& modelName) {
  if (!frameActive_ || activePass_ != ActivePass::Sky) return;
  auto pit = pipelines_.find("unlit_sky");
  if (pit == pipelines_.end()) return;
  PipelineInfo* pipe = &pit->second;
  auto mit = models_.find(modelName);
  if (mit == models_.end()) {
    if (!loadModel(modelName, nullptr)) return;
    mit = models_.find(modelName);
    if (mit == models_.end()) return;
  }
  Model* model = mit->second.get();
  Texture* tex = model->materialTextures.empty() ? fallbackTexture() : model->materialTextures[0];
  Frame& f = frames_[currentFrame_];
  const VkDeviceSize offset = (f.uboOffset + 255) & ~255ull;
  f.uboOffset = offset + (pipe->uboSize + 255) / 256 * 256;
  if (f.uboOffset > f.uboCapacity) return;
  uint8_t* block = f.uboMapped + offset;
  std::memset(block, 0, pipe->uboSize);
  auto writeF = [&](const char* name, float v) {
    if (const auto* m = pipe->member(name)) std::memcpy(block + m->offset, &v, sizeof(float));
  };
  auto writeV3 = [&](const char* name, float x, float y, float z) {
    if (const auto* m = pipe->member(name)) {
      float v[3] = {x, y, z};
      std::memcpy(block + m->offset, v, 12);
    }
  };
  auto writeM4 = [&](const char* name, const float* m4) {
    if (const auto* m = pipe->member(name)) std::memcpy(block + m->offset, m4, 64);
  };
  auto writeB = [&](const char* name, bool v) {
    if (const auto* m = pipe->member(name)) {
      uint32_t u = v ? 1u : 0u;
      std::memcpy(block + m->offset, &u, 4);
    }
  };
  float identity[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
  float skyWorld[16];
  std::memcpy(skyWorld, identity, sizeof(identity));
  skyWorld[12] = cam_.pos[0];
  skyWorld[13] = cam_.pos[1];
  skyWorld[14] = cam_.pos[2];
  writeM4("uWorld", skyWorld);
  writeM4("uView", cam_.view);
  writeM4("uProj", cam_.proj);
  writeF("uHue", skyHsb_[0]);
  writeF("uSat", skyHsb_[1]);
  writeF("uVal", skyHsb_[2]);
  writeF("uContrast", skyContrast_);
  writeV3("uColor", 1.0f, 1.0f, 1.0f);
  writeF("uAlpha", 1.0f);
  writeB("uHasTex", true);
  VkDescriptorSet set = VK_NULL_HANDLE;
  if (!allocateDescriptorSet(pipe, f.ubo, offset, pipe->uboSize, {tex}, &set)) return;
  for (const auto& mesh : model->meshes) recordDraw(pipe, set, &mesh, 0, true);
}

void VulkanRenderer::drawModel(const std::string& modelName, const DrawModelParams& params) {
  if (!frameActive_ || activePass_ == ActivePass::Bb) return;
  const bool overlay = activePass_ == ActivePass::Overlay;
  if (!overlay) {
    ensureScenePass();
    if (activePass_ != ActivePass::Scene) return;
  }
  auto mit = models_.find(modelName);
  if (mit == models_.end()) {
    if (!loadModel(modelName, nullptr)) return;
    mit = models_.find(modelName);
    if (mit == models_.end()) return;
  }
  Model* model = mit->second.get();
  const char* key = !overlay
      ? (params.mode == 2 ? "lit_blend_nocull"
                          : (params.mode == 1 || params.alpha < 0.999f) ? "lit_blend" : "lit_opaque")
      : (params.mode == 2 ? "lit_blend_nocull_overlay"
                          : (params.mode == 1 || params.alpha < 0.999f) ? "lit_blend_overlay"
                                                                       : "lit_opaque_overlay");
  auto pit = pipelines_.find(key);
  if (pit == pipelines_.end()) return;
  PipelineInfo* pipe = &pit->second;
  Frame& f = frames_[currentFrame_];
  const VkDeviceSize offset = (f.uboOffset + 255) & ~255ull;
  f.uboOffset = offset + (pipe->uboSize + 255) / 256 * 256;
  if (f.uboOffset > f.uboCapacity) return;
  uint8_t* block = f.uboMapped + offset;
  std::memset(block, 0, pipe->uboSize);
  auto findMember = [&](const char* name) -> const UniformMember* {
    return pipe->member(name);
  };
  auto writeF = [&](const char* name, float v) {
    if (const auto* m = findMember(name)) std::memcpy(block + m->offset, &v, sizeof(float));
  };
  auto writeV3 = [&](const char* name, float a, float b, float c) {
    if (const auto* m = findMember(name)) { float v[3] = {a, b, c}; std::memcpy(block + m->offset, v, 12); }
  };
  auto writeM4 = [&](const char* name, const float* m4) {
    if (const auto* m = findMember(name)) std::memcpy(block + m->offset, m4, 64);
  };
  auto writeB = [&](const char* name, bool v) {
    if (const auto* m = findMember(name)) { uint32_t u = v ? 1u : 0u; std::memcpy(block + m->offset, &u, 4); }
  };
  float invT[16];
  // Inverse-transpose of world (general 4x4 inverse; upper-left 3x3 transpose
  // is enough for normals, but the full matrix is simple to build here).
  {
    const float* m = params.world;
    float inv[16];
    inv[0] = m[5]*(m[10]*m[15]-m[11]*m[14]) - m[6]*(m[9]*m[15]-m[11]*m[13]) + m[7]*(m[9]*m[14]-m[10]*m[13]);
    inv[1] = -(m[1]*(m[10]*m[15]-m[11]*m[14]) - m[2]*(m[9]*m[15]-m[11]*m[13]) + m[3]*(m[9]*m[14]-m[10]*m[13]));
    inv[2] = m[1]*(m[6]*m[15]-m[7]*m[14]) - m[2]*(m[5]*m[15]-m[7]*m[13]) + m[3]*(m[5]*m[14]-m[6]*m[13]);
    inv[3] = -(m[1]*(m[6]*m[11]-m[7]*m[10]) - m[2]*(m[5]*m[11]-m[7]*m[9]) + m[3]*(m[5]*m[10]-m[6]*m[9]));
    inv[4] = -(m[4]*(m[10]*m[15]-m[11]*m[14]) - m[6]*(m[8]*m[15]-m[11]*m[12]) + m[7]*(m[8]*m[14]-m[10]*m[12]));
    inv[5] = m[0]*(m[10]*m[15]-m[11]*m[14]) - m[2]*(m[8]*m[15]-m[11]*m[12]) + m[3]*(m[8]*m[14]-m[10]*m[12]);
    inv[6] = -(m[0]*(m[6]*m[15]-m[7]*m[14]) - m[2]*(m[4]*m[15]-m[7]*m[12]) + m[3]*(m[4]*m[14]-m[6]*m[12]));
    inv[7] = m[0]*(m[6]*m[11]-m[7]*m[10]) - m[2]*(m[4]*m[11]-m[7]*m[8]) + m[3]*(m[4]*m[10]-m[6]*m[8]);
    inv[8] = m[4]*(m[9]*m[15]-m[11]*m[13]) - m[5]*(m[8]*m[15]-m[11]*m[12]) + m[7]*(m[8]*m[13]-m[9]*m[12]);
    inv[9] = -(m[0]*(m[9]*m[15]-m[11]*m[13]) - m[1]*(m[8]*m[15]-m[11]*m[12]) + m[3]*(m[8]*m[13]-m[9]*m[12]));
    inv[10] = m[0]*(m[5]*m[15]-m[7]*m[13]) - m[1]*(m[4]*m[15]-m[7]*m[12]) + m[3]*(m[4]*m[13]-m[5]*m[12]);
    inv[11] = -(m[0]*(m[5]*m[11]-m[7]*m[9]) - m[1]*(m[4]*m[11]-m[7]*m[8]) + m[3]*(m[4]*m[9]-m[5]*m[8]));
    inv[12] = -(m[4]*(m[9]*m[14]-m[10]*m[13]) - m[5]*(m[8]*m[14]-m[10]*m[12]) + m[6]*(m[8]*m[13]-m[9]*m[12]));
    inv[13] = m[0]*(m[9]*m[14]-m[10]*m[13]) - m[1]*(m[8]*m[14]-m[10]*m[12]) + m[2]*(m[8]*m[13]-m[9]*m[12]);
    inv[14] = -(m[0]*(m[5]*m[14]-m[6]*m[13]) - m[1]*(m[4]*m[14]-m[6]*m[12]) + m[2]*(m[4]*m[13]-m[5]*m[12]));
    inv[15] = m[0]*(m[5]*m[10]-m[6]*m[9]) - m[1]*(m[4]*m[10]-m[6]*m[8]) + m[2]*(m[4]*m[9]-m[5]*m[8]);
    float det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (std::fabs(det) > 1e-20f) {
      const float id = 1.0f / det;
      for (int i = 0; i < 16; ++i) inv[i] *= id;
    }
    // transpose
    for (int r = 0; r < 4; ++r)
      for (int c = 0; c < 4; ++c)
        invT[c * 4 + r] = inv[r * 4 + c];
  }
  writeM4("uWorld", params.world);
  writeM4("uView", cam_.view);
  writeM4("uProj", cam_.proj);
  if (findMember("uWorldInvT")) writeM4("uWorldInvT", invT);
  writeV3("uAmbient", 0.001f, 0.001f, 0.001f);
  writeV3("uLightDir", 0.0f, 1.0f, 0.0f);
  if (params.light) {
    writeV3("uLightDiffuse", 1.0f, 1.0f, 1.0f);
    writeV3("uLightSpec", 0.6784314f, 0.8470588f, 0.9019608f);
  } else {
    writeV3("uLightDiffuse", 0.0f, 0.0f, 0.0f);
    writeV3("uLightSpec", 0.0f, 0.0f, 0.0f);
  }
  writeV3("uDiffuse", 1.0f, 1.0f, 1.0f);
  writeV3("uEmissive", params.emissive[0], params.emissive[1], params.emissive[2]);
  writeV3("uCamPos", cam_.pos[0], cam_.pos[1], cam_.pos[2]);
  writeV3("uTint", params.tint[0], params.tint[1], params.tint[2]);
  writeF("uShininess", 1024.0f);
  writeF("uHue", params.hue);
  writeB("uHasTex", true);
  for (const auto& mesh : model->meshes) {
    Texture* tex = fallbackTexture();
    float matAlpha = 1.0f;
    if (mesh.materialIndex < model->materialTextures.size()) {
      tex = model->materialTextures[mesh.materialIndex] ? model->materialTextures[mesh.materialIndex] : fallbackTexture();
      matAlpha = model->materialAlpha[mesh.materialIndex];
    }
    writeF("uAlpha", params.alpha * matAlpha);
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (!allocateDescriptorSet(pipe, f.ubo, offset, pipe->uboSize, {tex}, &set)) return;
    recordDraw(pipe, set, &mesh, 0, true);
  }
}

bool VulkanRenderer::updateUiTexture(const std::string& key, const ImageData& image) {
  if (!device_) return false;
  vkDeviceWaitIdle(device_);
  resetDescriptorCaches();
  auto it = textures_.find(key);
  if (it == textures_.end() || it->second->width != image.width || it->second->height != image.height) {
    if (it != textures_.end()) {
      destroyTexture(it->second.release());
      textures_.erase(it);
    }
    auto t = std::make_unique<Texture>();
    std::string err;
    if (!createTextureFromImage(image, t.get(), key, &err)) return false;
    uiTexture_ = t.get();
    textures_[key] = std::move(t);
    return true;
  }
  // For now dynamic UI textures are recreated (keeps layout transitions
  // simple); HUD generation is throttled by the caller.
  destroyTexture(it->second.release());
  textures_.erase(it);
  auto t = std::make_unique<Texture>();
  std::string err;
  if (!createTextureFromImage(image, t.get(), key, &err)) return false;
  uiTexture_ = t.get();
  textures_[key] = std::move(t);
  return true;
}

VulkanRenderer::Texture* VulkanRenderer::textureByKey(const std::string& key) {
  auto it = textures_.find(key);
  return it == textures_.end() ? fallbackTexture() : it->second.get();
}

namespace {
inline const char* kTypeName(float) { return "float"; }
}

void VulkanRenderer::drawUnlitModel(const std::string& modelName, const std::string& texPath,
                                    const float world[16], const float color[3], float alpha) {
  if (!frameActive_ || activePass_ == ActivePass::Bb) return;
  ensureScenePass();
  if (activePass_ != ActivePass::Scene) return;
  auto mit = models_.find(modelName);
  if (mit == models_.end()) {
    if (!loadModel(modelName, nullptr)) return;
    mit = models_.find(modelName);
    if (mit == models_.end()) return;
  }
  Model* model = mit->second.get();
  auto pit = pipelines_.find(alpha < 0.999f ? "unlit_blend" : "unlit");
  if (pit == pipelines_.end()) return;
  PipelineInfo* pipe = &pit->second;
  uint8_t* block = nullptr;
  VkDeviceSize offset = 0;
  if (!beginUbo(pipe, &block, &offset)) return;
  auto member = [&](const char* name) -> const UniformMember* {
    return pipe->member(name);
  };
  auto wf = [&](const char* n, float v) { if (auto* m = member(n)) std::memcpy(block + m->offset, &v, 4); };
  auto wb = [&](const char* n, bool v) { if (auto* m = member(n)) { uint32_t u = v ? 1u : 0u; std::memcpy(block + m->offset, &u, 4); } };
  auto wm = [&](const char* n, const float* m4) { if (auto* m = member(n)) std::memcpy(block + m->offset, m4, 64); };
  auto wv = [&](const char* n, const float* v3) { if (auto* m = member(n)) std::memcpy(block + m->offset, v3, 12); };
  wm("uWorld", world);
  wm("uView", cam_.view);
  wm("uProj", cam_.proj);
  wv("uColor", color);
  wf("uAlpha", alpha);
  wf("uHue", 0.0f);
  wf("uSat", 1.0f);
  wf("uVal", 1.0f);
  wf("uContrast", 1.0f);
  wb("uHasTex", !texPath.empty());
  Texture* tex = ensureTexture(texPath);
  Frame& f = frames_[currentFrame_];
  VkDescriptorSet set = VK_NULL_HANDLE;
  if (!allocateDescriptorSet(pipe, f.ubo, offset, pipe->uboSize, {tex}, &set)) return;
  for (const auto& mesh : model->meshes) recordDraw(pipe, set, &mesh, 0, true);
}

void VulkanRenderer::drawWallQuad(const float corners[4][3], float tiling, const std::string& texPath,
                                  const float color[3], float alpha) {
  if (!frameActive_ || activePass_ == ActivePass::Bb) return;
  ensureScenePass();
  if (activePass_ != ActivePass::Scene) return;
  auto pit = pipelines_.find("unlit_blend");
  if (pit == pipelines_.end()) return;
  PipelineInfo* pipe = &pit->second;
  const float uv[4][2] = {{0, 0}, {0, tiling}, {tiling, tiling}, {0, tiling}};
  const int idx[6] = {0, 1, 2, 0, 2, 3};
  float verts[6 * 8];
  for (int k = 0; k < 6; ++k) {
    const int c = idx[k];
    float* v = verts + k * 8;
    v[0] = corners[c][0]; v[1] = corners[c][1]; v[2] = corners[c][2];
    v[3] = 0; v[4] = 0; v[5] = 0;
    v[6] = uv[c][0]; v[7] = uv[c][1];
  }
  VkDeviceSize vbOffset = 0;
  if (!allocDynamic(verts, sizeof(verts), &vbOffset)) return;
  uint8_t* block = nullptr;
  VkDeviceSize offset = 0;
  if (!beginUbo(pipe, &block, &offset)) return;
  auto member = [&](const char* name) -> const UniformMember* {
    return pipe->member(name);
  };
  auto wf = [&](const char* n, float v) { if (auto* m = member(n)) std::memcpy(block + m->offset, &v, 4); };
  auto wb = [&](const char* n, bool v) { if (auto* m = member(n)) { uint32_t u = v ? 1u : 0u; std::memcpy(block + m->offset, &u, 4); } };
  auto wm = [&](const char* n, const float* m4) { if (auto* m = member(n)) std::memcpy(block + m->offset, m4, 64); };
  auto wv = [&](const char* n, const float* v3) { if (auto* m = member(n)) std::memcpy(block + m->offset, v3, 12); };
  static const float identity[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
  wm("uWorld", identity);
  wm("uView", cam_.view);
  wm("uProj", cam_.proj);
  wv("uColor", color);
  wf("uAlpha", alpha);
  wf("uHue", 0.0f); wf("uSat", 1.0f); wf("uVal", 1.0f); wf("uContrast", 1.0f);
  wb("uHasTex", true);
  Texture* tex = ensureTexture(texPath);
  Frame& f = frames_[currentFrame_];
  VkDescriptorSet set = VK_NULL_HANDLE;
  if (!allocateDescriptorSet(pipe, f.ubo, offset, pipe->uboSize, {tex}, &set)) return;
  recordDrawArrays(pipe, set, f.dynVb, vbOffset, 6);
}

void VulkanRenderer::drawGlow(const float world[16], const float color[3], float intensity, float softness) {
  if (!frameActive_ || intensity <= 0.002f || !glowMesh_.vertex.buffer) return;
  if (activePass_ == ActivePass::Bb) return;
  const bool overlay = activePass_ == ActivePass::Overlay;
  if (!overlay) {
    ensureScenePass();
    if (activePass_ != ActivePass::Scene) return;
  }
  auto pit = pipelines_.find(overlay ? "glow_overlay" : "glow");
  if (pit == pipelines_.end()) return;
  PipelineInfo* pipe = &pit->second;
  uint8_t* block = nullptr;
  VkDeviceSize offset = 0;
  if (!beginUbo(pipe, &block, &offset)) return;
  auto member = [&](const char* name) -> const UniformMember* {
    return pipe->member(name);
  };
  auto wf = [&](const char* n, float v) { if (auto* m = member(n)) std::memcpy(block + m->offset, &v, 4); };
  auto wm = [&](const char* n, const float* m4) { if (auto* m = member(n)) std::memcpy(block + m->offset, m4, 64); };
  auto wv = [&](const char* n, const float* v3) { if (auto* m = member(n)) std::memcpy(block + m->offset, v3, 12); };
  wm("uWorld", world);
  wm("uView", cam_.view);
  wm("uProj", cam_.proj);
  wv("uCamPos", cam_.pos);
  wv("uColor", color);
  wf("uIntensity", intensity);
  wf("uSoftness", softness);
  Frame& f = frames_[currentFrame_];
  VkDescriptorSet set = VK_NULL_HANDLE;
  if (!allocateDescriptorSet(pipe, f.ubo, offset, pipe->uboSize, {}, &set)) return;
  recordDraw(pipe, set, &glowMesh_, 0, true);
}

void VulkanRenderer::drawPlume(const float world[16], const float color[3], float intensity) {
  if (!frameActive_ || intensity <= 0.002f || !plumeMesh_.vertex.buffer) return;
  if (activePass_ == ActivePass::Bb) return;
  const bool overlay = activePass_ == ActivePass::Overlay;
  if (!overlay) {
    ensureScenePass();
    if (activePass_ != ActivePass::Scene) return;
  }
  auto pit = pipelines_.find(overlay ? "plume_overlay" : "plume");
  if (pit == pipelines_.end()) return;
  PipelineInfo* pipe = &pit->second;
  uint8_t* block = nullptr;
  VkDeviceSize offset = 0;
  if (!beginUbo(pipe, &block, &offset)) return;
  auto member = [&](const char* name) -> const UniformMember* {
    return pipe->member(name);
  };
  auto wf = [&](const char* n, float v) { if (auto* m = member(n)) std::memcpy(block + m->offset, &v, 4); };
  auto wm = [&](const char* n, const float* m4) { if (auto* m = member(n)) std::memcpy(block + m->offset, m4, 64); };
  auto wv = [&](const char* n, const float* v3) { if (auto* m = member(n)) std::memcpy(block + m->offset, v3, 12); };
  wm("uWorld", world);
  wm("uView", cam_.view);
  wm("uProj", cam_.proj);
  wv("uCamPos", cam_.pos);
  wv("uColor", color);
  wf("uIntensity", intensity);
  wf("uTime", timeSeconds_);
  Texture* noise = ensureTexture("__noise3d");
  Frame& f = frames_[currentFrame_];
  VkDescriptorSet set = VK_NULL_HANDLE;
  if (!allocateDescriptorSet(pipe, f.ubo, offset, pipe->uboSize, {noise}, &set)) return;
  recordDraw(pipe, set, &plumeMesh_, 0, true);
}

void VulkanRenderer::drawBillboard(const std::string& texPath, float cx, float cy, float cz, float size,
                                   const float color[3], float alpha) {
  if (!frameActive_ || alpha <= 0.001f || size <= 0) return;
  // One 8-float instance; the shared bbq vertex shader expands the static
  // corner quad against the view basis (identical algorithm to WebGL2).
  auto& batch = bbqBatches_[texPath];
  batch.insert(batch.end(), {cx, cy, cz, color[0], color[1], color[2], alpha, size});
  bbqHasInstances_ = true;
}

void VulkanRenderer::drawSmoke(float cx, float cy, float cz, float size, float alpha, float seed,
                               float age01, float turbulence, const float tint[3]) {
  if (!frameActive_ || alpha <= 0.003f || size <= 0) return;
  const float* v = cam_.view;
  const float sx = v[0], sy = v[4], sz = v[8];
  const float ux = v[1], uy = v[5], uz = v[9];
  const float s = size;
  const float c[4][3] = {
      {cx + (-ux - sx) * s, cy + (-uy - sy) * s, cz + (-uz - sz) * s},
      {cx + (ux - sx) * s, cy + (uy - sy) * s, cz + (uz - sz) * s},
      {cx + (-ux + sx) * s, cy + (-uy + sy) * s, cz + (-uz + sz) * s},
      {cx + (ux + sx) * s, cy + (uy + sy) * s, cz + (uz + sz) * s},
  };
  const float uv[4][2] = {{0, 0}, {0, 1}, {1, 0}, {1, 1}};
  const int idx[6] = {0, 1, 2, 1, 3, 2};
  PendingSmoke q;
  q.vz = v[2] * cx + v[6] * cy + v[10] * cz + v[14];
  int out = 0;
  for (int i = 0; i < 6; ++i) {
    const int k = idx[i];
    q.v[out++] = c[k][0]; q.v[out++] = c[k][1]; q.v[out++] = c[k][2];
    q.v[out++] = uv[k][0]; q.v[out++] = uv[k][1];
    q.v[out++] = seed; q.v[out++] = age01; q.v[out++] = alpha; q.v[out++] = turbulence;
    q.v[out++] = tint[0]; q.v[out++] = tint[1]; q.v[out++] = tint[2];
  }
  smokeQuads_.push_back(q);
}

void VulkanRenderer::flushEffects() {
  if (!frameActive_) return;
  ensureBbPass();
  if (activePass_ != ActivePass::Bb) return;
  Frame& f = frames_[currentFrame_];
  // Billboards: one instanced draw per texture batch (static unit quad +
  // per-instance centre/colour/size; 8 floats instead of 54 expanded).
  if (bbqHasInstances_) {
    auto pit = pipelines_.find("bbq");
    if (pit != pipelines_.end()) {
      PipelineInfo* pipe = &pit->second;
      for (auto& kv : bbqBatches_) {
        const std::vector<float>& instances = kv.second;
        if (instances.empty() || (instances.size() % kBbqFloats) != 0) continue;
        VkDeviceSize vbOffset = 0;
        if (!allocDynamic(instances.data(), instances.size() * sizeof(float), &vbOffset)) continue;
        uint8_t* block = nullptr;
        VkDeviceSize offset = 0;
        if (!beginUbo(pipe, &block, &offset)) continue;
        auto member = [&](const char* name) -> const UniformMember* {
          for (const auto& m : pipe->members) if (m.name == name) return &m;
          return nullptr;
        };
        if (auto* m = member("uView")) std::memcpy(block + m->offset, cam_.view, 64);
        if (auto* m = member("uProj")) std::memcpy(block + m->offset, cam_.proj, 64);
        Texture* tex = ensureTexture(kv.first);
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (!allocateDescriptorSet(pipe, f.ubo, offset, pipe->uboSize, {tex}, &set)) continue;
        recordDrawArraysInstanced(pipe, set, bbqQuadVb_, 0, 6, f.dynVb, vbOffset,
                                  static_cast<uint32_t>(instances.size() / kBbqFloats));
      }
    }
    bbqHasInstances_ = false;
    // Keep map entries/vector capacities for the next frame; only sizes reset.
    for (auto& kv : bbqBatches_) kv.second.clear();
  }
  // Smoke: alpha blended, far-to-near sorted, 3D noise + depth textures.
  if (!smokeQuads_.empty()) {
    auto pit = pipelines_.find("smoke");
    if (pit != pipelines_.end()) {
      PipelineInfo* pipe = &pit->second;
      std::sort(smokeQuads_.begin(), smokeQuads_.end(),
                [](const PendingSmoke& a, const PendingSmoke& b) { return a.vz < b.vz; });
      std::vector<float>& flat = smokeScratch_;
      flat.clear();
      if (flat.capacity() < smokeQuads_.size() * 72) flat.reserve(smokeQuads_.size() * 72);
      for (const auto& q : smokeQuads_) flat.insert(flat.end(), q.v, q.v + 72);
      VkDeviceSize vbOffset = 0;
      if (allocDynamic(flat.data(), flat.size() * sizeof(float), &vbOffset)) {
        uint8_t* block = nullptr;
        VkDeviceSize offset = 0;
        if (beginUbo(pipe, &block, &offset)) {
          auto member = [&](const char* name) -> const UniformMember* {
            for (const auto& m : pipe->members) if (m.name == name) return &m;
            return nullptr;
          };
          auto wf = [&](const char* n, float v) { if (auto* m = member(n)) std::memcpy(block + m->offset, &v, 4); };
          auto wm = [&](const char* n, const float* m4) { if (auto* m = member(n)) std::memcpy(block + m->offset, m4, 64); };
          wm("uView", cam_.view);
          wm("uProj", cam_.proj);
          wf("uTime", timeSeconds_);
          wf("uNear", nearPlane_);
          wf("uFar", farPlane_);
          wf("uFreq", 0.09f);
          wf("uSoftness", 1.4f);
          wf("uDensity", 1.45f);
          Texture* noise = ensureTexture("__noise3d");
          Texture* depth = off().depthCopy.tex ? off().depthCopy.tex.get() : ensureTexture("__foreground");
          VkDescriptorSet set = VK_NULL_HANDLE;
          if (allocateDescriptorSet(pipe, f.ubo, offset, pipe->uboSize, {noise, depth}, &set)) {
            recordDrawArrays(pipe, set, f.dynVb, vbOffset,
                             static_cast<uint32_t>(smokeQuads_.size() * 6));
          }
        }
      }
    }
    smokeQuads_.clear();
  }
}

void VulkanRenderer::drawUiQuad(const std::string& textureKey) {
  if (!frameActive_ || activePass_ != ActivePass::None) return;
  auto pit = pipelines_.find("ui_quad");
  if (pit == pipelines_.end()) return;
  PipelineInfo* pipe = &pit->second;
  Frame& f = frames_[currentFrame_];
  Texture* tex = textureByKey(textureKey);
  VkDescriptorSet set = VK_NULL_HANDLE;
  if (!allocateDescriptorSet(pipe, f.ubo, 0, 1, {tex}, &set)) return;
  recordDraw(pipe, set, nullptr, 3, false);
}

bool VulkanRenderer::setHudImage(const ImageData& image) {
  if (image.width != static_cast<int>(hudWidth_) || image.height != static_cast<int>(hudHeight_)) return false;
  pendingHud_ = image;
  ++hudVersion_;
  hudDirty_ = true;
  return true;
}

void VulkanRenderer::drawUiQuadRect(const std::string& textureKey, float x, float y, float w, float h) {
  if (!frameActive_ || !device_ || activePass_ != ActivePass::None) return;
  auto pit = pipelines_.find("ui_quad");
  if (pit == pipelines_.end()) return;
  PipelineInfo* pipe = &pit->second;
  Frame& f = frames_[currentFrame_];
  Texture* tex = textureKey == "__hud__" && uiFrameTextures_[currentFrame_]
                     ? uiFrameTextures_[currentFrame_].get()
                     : textureByKey(textureKey);
  VkDescriptorSet set = VK_NULL_HANDLE;
  if (!allocateDescriptorSet(pipe, f.ubo, 0, 1, {tex}, &set)) return;
  VkViewport vp{x, y, w, h, 0.0f, 1.0f};
  VkRect2D sc{{static_cast<int32_t>(std::max(0.0f, x)), static_cast<int32_t>(std::max(0.0f, y))},
              {static_cast<uint32_t>(std::max(1.0f, w)), static_cast<uint32_t>(std::max(1.0f, h))}};
  vkCmdSetViewport(cmd(), 0, 1, &vp);
  vkCmdSetScissor(cmd(), 0, 1, &sc);
  recordDraw(pipe, set, nullptr, 3, false);
  VkViewport full{0.0f, 0.0f, static_cast<float>(extent_.width), static_cast<float>(extent_.height), 0.0f, 1.0f};
  VkRect2D fullSc{{0, 0}, extent_};
  vkCmdSetViewport(cmd(), 0, 1, &full);
  vkCmdSetScissor(cmd(), 0, 1, &fullSc);
}

bool VulkanRenderer::endFrame(const OverlayHook& overlay) {
  if (!frameActive_) return false;
  return finishEyeComposite(0.0f, 0.0f, static_cast<float>(extent_.width), static_cast<float>(extent_.height), true, true,
                            overlay);
}

bool VulkanRenderer::beginStereoEye() {
  if (!frameActive_) return false;
  if (activePass_ != ActivePass::None) return false;
  return beginSkyPass();
}

bool VulkanRenderer::endStereoEye(int eye, bool lastEye, const OverlayHook& overlay) {
  if (!frameActive_) return false;
  const float fullW = static_cast<float>(extent_.width);
  const float halfW = static_cast<float>((extent_.width + 1) / 2);
  const float x = eye == 0 ? 0.0f : halfW;
  const float w = eye == 0 ? halfW : fullW - halfW;
  return finishEyeComposite(x, 0.0f, w, static_cast<float>(extent_.height), eye == 0, lastEye, overlay);
}

bool VulkanRenderer::beginSharpOverlay(float vx, float vy, float vw, float vh) {
  if (!frameActive_ || activePass_ != ActivePass::None || !window_ || imageIndex_ >= swapImages_.size()) return false;
  if (!renderPassLoad_ || imageIndex_ >= framebuffersLoad_.size() ||
      framebuffersLoad_[imageIndex_] == VK_NULL_HANDLE) return false;
  VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  bar.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  bar.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  bar.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  bar.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  bar.image = swapImages_[imageIndex_];
  bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &bar);
  VkClearValue clears[2]{};
  clears[0].color = {{0.0f, 0.0f, 0.0f, 0.0f}};
  clears[1].depthStencil = {1.0f, 0};
  VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rp.renderPass = renderPassLoad_;
  rp.framebuffer = framebuffersLoad_[imageIndex_];
  rp.renderArea = {{0, 0}, extent_};
  rp.clearValueCount = 2;
  rp.pClearValues = clears;
  vkCmdBeginRenderPass(cmd(), &rp, VK_SUBPASS_CONTENTS_INLINE);
  VkViewport vp{vx, vy, vw, vh, 0.0f, 1.0f};
  VkRect2D sc{{static_cast<int32_t>(vx), static_cast<int32_t>(vy)},
              {static_cast<uint32_t>(vw), static_cast<uint32_t>(vh)}};
  vkCmdSetViewport(cmd(), 0, 1, &vp);
  vkCmdSetScissor(cmd(), 0, 1, &sc);
  activePass_ = ActivePass::Overlay;
  return true;
}

void VulkanRenderer::endSharpOverlay() {
  if (activePass_ == ActivePass::Overlay) endActivePass();
}

bool VulkanRenderer::finishEyeComposite(float vx, float vy, float vw, float vh, bool firstEye, bool lastEye,
                                        const OverlayHook& overlay) {
  if (!frameActive_) return false;
  if (activePass_ == ActivePass::Sky || activePass_ == ActivePass::Scene || activePass_ == ActivePass::None) {
    ensureBbPass();
  }
  endActivePass();
  const uint32_t slot = currentFrame_ % kFramesInFlight;
  VkQueryPool pool = gpuQueryPools_[slot];
  Frame& f = frames_[slot];
  const uint32_t w = renderExtent_.width, h = renderExtent_.height;
  const uint32_t hw = std::max(1u, w >> 1), hh = std::max(1u, h >> 1);
  const uint32_t qw = std::max(1u, w >> 2), qh = std::max(1u, h >> 2);
  Texture* skyTex = off().sky.tex.get();
  Texture* sceneTex = off().scene.tex.get();
  Texture* bbTex = off().bb.tex.get();
  if (!skyTex || !sceneTex || !bbTex) {
    frameActive_ = false;
    return false;
  }
  const std::string flarePath = "assets/textures/_flare2.png";
  ensureTexture(flarePath);
  Texture* flareTex = nullptr;
  auto fit = textures_.find(flarePath);
  if (fit != textures_.end()) flareTex = fit->second.get();
  const float flare = (flareTex && post_.flare > 0.001f) ? post_.flare : 0.0f;

  auto writeVec2 = [](uint8_t* block, const PipelineInfo* pipe, const char* name, float x, float y) {
    if (const auto* m = pipe->member(name)) {
      float v[2] = {x, y};
      std::memcpy(block + m->offset, v, 8);
    }
  };

  // Lens flare: bright pass + small separable blur (quarter res).
  if (flare > 0.0f) {
    runPostPass("post_bright", off().flareA.fb, qw, qh, {sceneTex},
                [](uint8_t* block, const PipelineInfo* pipe) {
                  if (const auto* m = pipe->member("uThreshold")) {
                    const float v = 0.8f;
                    std::memcpy(block + m->offset, &v, 4);
                  }
                });
    runPostPass("post_blur", off().flareB.fb, qw, qh, {off().flareA.tex.get()},
                [&](uint8_t* block, const PipelineInfo* pipe) {
                  writeVec2(block, pipe, "uDir", 1.5f / static_cast<float>(qw), 0.0f);
                });
    runPostPass("post_blur", off().flareA.fb, qw, qh, {off().flareB.tex.get()},
                [&](uint8_t* block, const PipelineInfo* pipe) {
                  writeVec2(block, pipe, "uDir", 0.0f, 1.5f / static_cast<float>(qh));
                });
  }

  // Stage 4: blur the models target (half res) exactly like Web post.present().
  runPostPass("post_blur", off().bright.fb, hw, hh, {sceneTex},
              [&](uint8_t* block, const PipelineInfo* pipe) {
                writeVec2(block, pipe, "uDir", 0.0f, 0.0f);
              });
  runPostPass("post_blur", off().blurA.fb, hw, hh, {off().bright.tex.get()},
              [&](uint8_t* block, const PipelineInfo* pipe) {
                writeVec2(block, pipe, "uDir", 2.4f / static_cast<float>(hw), 0.0f);
              });
  // The old chain also rendered a vertical half-res pass into blurB then
  // immediately overwrote blurB with this wider diagonal blur; drop the dead
  // pass. When lens flare is off bloom samples blurA, so skip the diagonal
  // pass as well (exact same sampled outputs).
  if (flare > 0.0f) {
    runPostPass("post_blur", off().blurB.fb, hw, hh, {off().blurA.tex.get()},
                [&](uint8_t* block, const PipelineInfo* pipe) {
                  writeVec2(block, pipe, "uDir", 6.0f / static_cast<float>(hw), 6.0f / static_cast<float>(hh));
                });
  }
  Texture* bloomTex = flare > 0.0f ? off().blurB.tex.get() : off().blurA.tex.get();

  // Focus veil: quarter-res world copy + separable blur.
  const float focusStrength = post_.hasFocus ? std::clamp(post_.focusStrength, 0.0f, 1.0f) : 0.0f;
  if (focusStrength > 0.0f) {
    runPostPass("post_focus_scene", off().focusA.fb, qw, qh,
                {skyTex, sceneTex, bloomTex, bbTex}, nullptr);
    runPostPass("post_blur", off().focusB.fb, qw, qh, {off().focusA.tex.get()},
                [&](uint8_t* block, const PipelineInfo* pipe) {
                  writeVec2(block, pipe, "uDir", 2.6f / static_cast<float>(qw), 0.0f);
                });
    runPostPass("post_blur", off().focusA.fb, qw, qh, {off().focusB.tex.get()},
                [&](uint8_t* block, const PipelineInfo* pipe) {
                  writeVec2(block, pipe, "uDir", 0.0f, 2.6f / static_cast<float>(qh));
                });
  }

  // Stage 6: composite 1+4+2+3+5 into the swapchain image (or eye viewport).
  auto cit = pipelines_.find(firstEye ? "post_composite" : "post_composite_load");
  if (cit == pipelines_.end()) {
    frameActive_ = false;
    return false;
  }
  PipelineInfo* comp = &cit->second;
  uint8_t* block = nullptr;
  VkDeviceSize offset = 0;
  if (!beginUbo(comp, &block, &offset)) {
    frameActive_ = false;
    return false;
  }
  auto member = [&](const char* name) -> const UniformMember* {
    return comp->member(name);
  };
  auto wf = [&](const char* n, float v) { if (auto* m = member(n)) std::memcpy(block + m->offset, &v, 4); };
  auto wi = [&](const char* n, int v) { if (auto* m = member(n)) std::memcpy(block + m->offset, &v, 4); };
  auto wv2 = [&](const char* n, float x, float y) {
    if (auto* m = member(n)) { float v[2] = {x, y}; std::memcpy(block + m->offset, v, 8); }
  };
  auto wv3 = [&](const char* n, float x, float y, float z) {
    if (auto* m = member(n)) { float v[3] = {x, y, z}; std::memcpy(block + m->offset, v, 12); }
  };
  auto wv4 = [&](const char* n, float x, float y, float z, float ww) {
    if (auto* m = member(n)) { float v[4] = {x, y, z, ww}; std::memcpy(block + m->offset, v, 16); }
  };
  wv4("uUIRect", 0.0f, 0.0f, 1.0f, 1.0f);
  const float* fr = post_.hasFocus ? post_.focusRect : nullptr;
  wv4("uFocusRect", fr ? fr[0] : 0.0f, fr ? fr[1] : 0.0f, fr ? fr[2] : 1.0f, fr ? fr[3] : 1.0f);
  wf("uFocusQuadOn", 0.0f);
  wv2("uFocusQuad0", 0.0f, 0.0f);
  wv2("uFocusQuad1", 0.0f, 0.0f);
  wv2("uFocusQuad2", 0.0f, 0.0f);
  wv2("uFocusQuad3", 0.0f, 0.0f);
  wv3("uFocusTint", post_.focusTint[0], post_.focusTint[1], post_.focusTint[2]);
  wf("uFocusAspect", static_cast<float>(w) / static_cast<float>(std::max(1u, h)));
  wf("uFocusFeather", std::max(1e-4f, post_.focusFeather));
  wf("uFocusStrength", focusStrength);
  wv2("uFocusView", static_cast<float>(w), static_cast<float>(h));
  wf("uFocusBorderPx", std::max(0.0f, post_.focusBorderPx));
  wf("uFlare", flare);
  wf("uExposureKnee", 0.55f);
  wv2("uZoomCenter", post_.zoomCenterX, post_.zoomCenterY);
  wf("uZoom", std::max(0.0f, post_.zoom));
  wi("uZoomSamples", std::max(2, std::min(16, post_.zoomSamples)));

  VkDescriptorSet compSet = VK_NULL_HANDLE;
  Texture* transparentTex = fallbackTexture();
  {
    auto tit = textures_.find("__transparent");
    if (tit != textures_.end()) transparentTex = tit->second.get();
  }
  Texture* hudTex = uiFrameTextures_[currentFrame_] ? uiFrameTextures_[currentFrame_].get() : fallbackTexture();
  Texture* compTextures[] = {
      skyTex,
      sceneTex,
      bloomTex,
      off().flareA.tex.get(),
      bbTex,
      uiOverlayMode_ ? hudTex : transparentTex,
      off().focusA.tex.get(),
      flareTex ? flareTex : fallbackTexture(),
  };
  // initializer_list from a stack array would need a loop; descriptor helper
  // takes the 8 fixed post slots through a small inline sequence below.
  if (!allocateDescriptorSet(comp, f.ubo, offset, comp->uboSize,
                             {compTextures[0], compTextures[1], compTextures[2], compTextures[3],
                              compTextures[4], compTextures[5], compTextures[6], compTextures[7]},
                             &compSet)) {
    frameActive_ = false;
    return false;
  }
  VkClearValue clears[2]{};
  clears[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
  clears[1].depthStencil = {1.0f, 0};
  VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rp.renderPass = firstEye ? renderPass_ : renderPassLoad_;
  rp.framebuffer = firstEye ? framebuffers_[imageIndex_] : framebuffersLoad_[imageIndex_];
  rp.renderArea = {{0, 0}, extent_};
  rp.clearValueCount = 2;
  rp.pClearValues = clears;
  vkCmdBeginRenderPass(f.cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
  VkViewport vp{vx, vy, vw, vh, 0.0f, 1.0f};
  VkRect2D sc{{static_cast<int32_t>(vx), static_cast<int32_t>(vy)},
              {static_cast<uint32_t>(vw), static_cast<uint32_t>(vh)}};
  vkCmdSetViewport(f.cmd, 0, 1, &vp);
  vkCmdSetScissor(f.cmd, 0, 1, &sc);
  recordDrawArrays(comp, compSet, fullscreenVb_, 0, 3);
  // Live-game HUD: straight-alpha overlay drawn after the composite (Web
  // GameCanvas calls drawHudTo(null, ...) after renderer.endFrame()).
  if (!uiOverlayMode_) {
    auto uit = pipelines_.find(firstEye ? "ui_quad" : "ui_quad_load");
    if (uit != pipelines_.end()) {
      PipelineInfo* uip = &uit->second;
      VkDescriptorSet uiSet = VK_NULL_HANDLE;
      if (allocateDescriptorSet(uip, f.ubo, 0, 16, {hudTex}, &uiSet)) {
        recordDrawArrays(uip, uiSet, fullscreenVb_, 0, 3);
      }
    }
  }
  vkCmdEndRenderPass(f.cmd);
  activePass_ = ActivePass::None;
  if (overlay) overlay(vx, vy, vw, vh);
  if (pool != VK_NULL_HANDLE && firstEye && !(gpuPassMask_[slot] & (1u << 4))) {
    gpuPassMask_[slot] |= 1u << 4;
    vkCmdWriteTimestamp(f.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, 4);
  }
  if (!lastEye) {
    // Keep the command buffer and swapchain image open for the next eye.
    scenePassDone_ = false;
    bbPassDone_ = false;
    return true;
  }
  if (pool != VK_NULL_HANDLE) {
    vkCmdWriteTimestamp(f.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, 5);
  }

  vkEndCommandBuffer(f.cmd);
  // Staged asset uploads accumulate in one upload command buffer and are
  // submitted/waited once per batch at the frame boundary (fence wait, never
  // vkQueueWaitIdle) so all buffers/textures are ready for this frame and the
  // staging suballocations can be retired safely.
  flushUploads(true);
  VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = 1;
  si.pWaitSemaphores = &f.imageAvailable;
  si.pWaitDstStageMask = &waitStage;
  si.commandBufferCount = 1;
  si.pCommandBuffers = &f.cmd;
  si.signalSemaphoreCount = 1;
  si.pSignalSemaphores = &f.renderFinished;
  VkResult sr = vkQueueSubmit(queue_, 1, &si, f.fence);
  if (sr == VK_ERROR_DEVICE_LOST) {
    LOGE("vkQueueSubmit: VK_ERROR_DEVICE_LOST");
    deviceLost_ = true;
    frameActive_ = false;
    return false;
  }
  if (sr != VK_SUCCESS) {
    LOGE("vkQueueSubmit failed: %d", sr);
    frameActive_ = false;
    return false;
  }
  if (pool != VK_NULL_HANDLE) gpuQueryPending_[slot] = true;
  VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
  pi.waitSemaphoreCount = 1;
  pi.pWaitSemaphores = &f.renderFinished;
  pi.swapchainCount = 1;
  pi.pSwapchains = &swapchain_;
  pi.pImageIndices = &imageIndex_;
  VkResult pr = swappySwapchainActive_ ? SwappyVk_queuePresent(queue_, &pi) : vkQueuePresentKHR(queue_, &pi);
  if (pr == VK_ERROR_DEVICE_LOST) {
    LOGE("vkQueuePresentKHR: VK_ERROR_DEVICE_LOST");
    deviceLost_ = true;
    frameActive_ = false;
    return false;
  }
  if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) swapchainDirty_ = true;
  currentFrame_ = (currentFrame_ + 1) % kFramesInFlight;
  stats_.frameIndex++;
  frameActive_ = false;
  return true;
}
