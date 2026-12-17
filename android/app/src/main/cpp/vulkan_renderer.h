#pragma once

#include <android/native_window.h>
#ifndef VK_USE_PLATFORM_ANDROID_KHR
#define VK_USE_PLATFORM_ANDROID_KHR 1
#endif
#include <vulkan/vulkan.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "asset_loader.h"
#include "ie/rhi.hpp"
#include "json.h"

struct RenderCamera {
  float view[16];
  float proj[16];
  float pos[3];
};

struct DrawModelParams {
  float world[16];
  float emissive[3] = {0.2f, 0.2f, 0.2f};
  float alpha = 1.0f;
  float tint[3] = {1.0f, 1.0f, 1.0f};
  float hue = 0.0f;
  bool light = true;
};

/** Native Vulkan renderer consuming the shared SPIR-V shaders and shared
 * assets. One forward render pass initially (sky, models, UI); post chain and
 * instancing are tracked in docs/PLATFORM_PARITY.md. */
class VulkanRenderer {
 public:
  VulkanRenderer();
  ~VulkanRenderer();

  bool init(ANativeWindow* window, const AssetLoader* assets, std::string* err);
  void shutdown();
  bool hasWindow() const { return window_ != nullptr; }
  bool deviceReady() const { return instance_ != VK_NULL_HANDLE && device_ != VK_NULL_HANDLE; }
  bool setWindow(ANativeWindow* window, std::string* err);
  void loseWindow();

  const ie::rhi::Capabilities& capabilities() const { return caps_; }
  const std::string& deviceInfo() const { return deviceInfo_; }

  /** Creates GPU resources for a model alias/name (JSON + material textures). */
  bool preloadModel(const std::string& name, std::string* err = nullptr);
  bool hasModel(const std::string& name) const { return models_.count(name) > 0; }

  void setCamera(const RenderCamera& cam, const float skyHsb[3]);

  bool beginFrame();
  bool endFrame();
  void drawSky(const std::string& modelName);
  void drawModel(const std::string& modelName, const DrawModelParams& params);
  void drawUiQuad(const std::string& textureKey);
  void drawUiQuadRect(const std::string& textureKey, float x, float y, float w, float h);
  /** Stages the RGBA8 HUD strip (1024x64) for the next frame; uploaded inside
   *  the frame command buffer (no vkQueueWaitIdle in the render loop). */
  bool setHudImage(const ImageData& image);
  /** Replaces the dynamic HUD/menu texture (RGBA8, top-left origin). */
  bool updateUiTexture(const std::string& key, const ImageData& image);

  struct Stats {
    uint64_t draws = 0;
    uint64_t triangles = 0;
    uint64_t frameIndex = 0;
  };
  const Stats& stats() const { return stats_; }

 private:
  struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
  };
  struct Texture {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    int width = 0;
    int height = 0;
    bool dynamic = false;
    std::string key;
  };
  struct Mesh {
    Buffer vertex;
    Buffer index;
    uint32_t indexCount = 0;
    uint32_t materialIndex = 0;
  };
  struct Model {
    std::vector<Mesh> meshes;
    std::vector<Texture*> materialTextures;
    std::vector<float> materialAlpha;
    VkDeviceSize vertexBytes = 0;
  };
  struct UniformMember {
    std::string name;
    std::string type;
    uint32_t offset = 0;
    uint32_t size = 0;
  };
  struct SamplerSlot {
    std::string name;
    std::string type;
    uint32_t set = 1;
    uint32_t binding = 0;
  };
  struct PipelineInfo {
    std::string program;
    VkDescriptorSetLayout setLayouts[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    uint32_t setLayoutCount = 1;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint32_t uboSize = 0;
    std::vector<UniformMember> members;
    std::vector<SamplerSlot> samplers;
    bool hasUbo = false;
  };
  struct Frame {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkSemaphore imageAvailable = VK_NULL_HANDLE;
    VkSemaphore renderFinished = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    Buffer ubo;
    uint8_t* uboMapped = nullptr;
    VkDeviceSize uboCapacity = 0;
    VkDeviceSize uboOffset = 0;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
  };

  // setup
  bool createInstance(std::string* err);
  bool pickDevice(std::string* err);
  bool createDevice(std::string* err);
  bool createSurface(ANativeWindow* window, std::string* err);
  bool createSwapchain(std::string* err);
  bool createRenderPass();
  bool createFramebuffers();
  bool createPipelines(std::string* err);
  bool createFrames(std::string* err);
  void destroySwapchainResources();
  void destroyPipelines();
  void destroyFrames();
  void destroyAllResources();

  bool createPipeline(const std::string& key, const std::string& program,
                      VkPipelineColorBlendAttachmentState blend, bool depthTest,
                      bool depthWrite, VkCullModeFlags cull, uint32_t vertexStride,
                      std::string* err);

  // resources
  bool createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props,
                    Buffer* out, std::string* err);
  bool createDeviceBuffer(const void* data, VkDeviceSize size, VkBufferUsageFlags usage,
                          Buffer* out, std::string* err);
  bool createImage(uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage,
                   VkImage* image, VkDeviceMemory* mem, std::string* err);
  bool createTextureFromImage(const ImageData& img, Texture* out, const std::string& key, std::string* err);
  bool loadTexture(const std::string& path, Texture** out);
  Texture* fallbackTexture();
  bool loadModel(const std::string& name, std::string* err);
  void destroyTexture(Texture* t);
  void destroyBuffer(Buffer* b);
  bool submitImmediate(const std::function<void(VkCommandBuffer)>& fn);

  // drawing
  bool allocateDescriptorSet(PipelineInfo* pipe, const Buffer& ubo, VkDeviceSize uboOffset,
                             uint32_t uboRange, const std::vector<Texture*>& textures,
                             VkDescriptorSet* out);
  void recordDraw(PipelineInfo* pipe, VkDescriptorSet set, const Mesh* mesh, uint32_t vertexCount, bool indexed);
  VkCommandBuffer cmd() const { return frames_[currentFrame_].cmd; }
  Texture* textureByKey(const std::string& key);

  // state
  const AssetLoader* assets_ = nullptr;
  ANativeWindow* window_ = nullptr;
  ie::rhi::Capabilities caps_;
  std::string deviceInfo_;
  ie::Json shaderLayout_;

  VkInstance instance_ = VK_NULL_HANDLE;
  VkSurfaceKHR surface_ = VK_NULL_HANDLE;
  VkPhysicalDevice physical_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  uint32_t queueFamily_ = 0;
  VkCommandPool commandPool_ = VK_NULL_HANDLE;

  VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
  VkFormat swapFormat_ = VK_FORMAT_B8G8R8A8_UNORM;
  VkExtent2D extent_{0, 0};
  std::vector<VkImage> swapImages_;
  std::vector<VkImageView> swapViews_;
  VkRenderPass renderPass_ = VK_NULL_HANDLE;
  std::vector<VkFramebuffer> framebuffers_;
  VkImage depthImage_ = VK_NULL_HANDLE;
  VkDeviceMemory depthMemory_ = VK_NULL_HANDLE;
  VkImageView depthView_ = VK_NULL_HANDLE;
  VkFormat depthFormat_ = VK_FORMAT_D24_UNORM_S8_UINT;

  std::map<std::string, PipelineInfo> pipelines_;
  std::map<std::string, std::unique_ptr<Model>> models_;
  std::map<std::string, std::unique_ptr<Texture>> textures_;
  Texture* fallback_ = nullptr;
  Texture* uiTexture_ = nullptr;
  std::unique_ptr<Texture> uiFrameTextures_[2];
  Buffer hudStaging_[2];
  ImageData pendingHud_;
  bool hudDirty_ = false;
  uint32_t hudWidth_ = 1024;
  uint32_t hudHeight_ = 64;

  static constexpr uint32_t kFramesInFlight = 2;
  Frame frames_[kFramesInFlight];
  uint32_t currentFrame_ = 0;
  uint32_t imageIndex_ = 0;
  bool frameActive_ = false;
  bool swapchainDirty_ = false;

  Buffer fullscreenVb_;
  VkDescriptorSet pendingSets_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  uint32_t pendingSetCount_ = 0;
  RenderCamera cam_{};
  float skyHsb_[3] = {0, 1, 1};
  Stats stats_;
  std::vector<VkFence> pendingFences_;
};
