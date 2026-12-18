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
  // 0 = opaque (cull back), 1 = alpha blend (cull back), 2 = alpha blend double-sided.
  int mode = 0;
};

/** Native Vulkan renderer consuming the shared SPIR-V shaders and shared
 * assets. Six-stage offscreen pipeline (sky, models, billboards, blur, UI
 * composite, final composite) matching the Web renderer. */
class VulkanRenderer {
 public:
  VulkanRenderer();
  ~VulkanRenderer();

  bool init(ANativeWindow* window, const AssetLoader* assets, std::string* err);
  void shutdown();
  bool hasWindow() const { return window_ != nullptr; }
  bool deviceReady() const { return instance_ != VK_NULL_HANDLE && device_ != VK_NULL_HANDLE; }
  /** True when a Vulkan call failed with VK_ERROR_DEVICE_LOST. EngineHost
   *  observes this and rebuilds the renderer against the same ANativeWindow. */
  bool deviceLost() const { return deviceLost_; }
  /** Debug/automation hook: force the loss path on the next frame. */
  void simulateDeviceLost() { deviceLost_ = true; }
  /** Drop lazily loaded GPU textures not referenced by any loaded model or
   *  built-in "__" key (called under memory pressure; waits idle first). */
  size_t trimTextureCache();
  bool setWindow(ANativeWindow* window, std::string* err);
  void loseWindow();

  const ie::rhi::Capabilities& capabilities() const { return caps_; }
  const std::string& deviceInfo() const { return deviceInfo_; }

  /** Creates GPU resources for a model alias/name (JSON + material textures). */
  bool preloadModel(const std::string& name, std::string* err = nullptr);
  bool hasModel(const std::string& name) const { return models_.count(name) > 0; }
  void preloadTexture(const std::string& pathOrKey) { ensureTexture(pathOrKey); }

  struct PostSettings {
    float flare = 0.45f;
    float zoom = 0.0f;
    float zoomCenterX = 0.5f;
    float zoomCenterY = 0.5f;
    bool hasFocus = false;
    int zoomSamples = 16;
    float focusRect[4] = {0.0f, 0.0f, 1.0f, 1.0f};  // top-left normalized
    float focusTint[3] = {64 / 255.0f, 224 / 255.0f, 208 / 255.0f};
    float focusFeather = 0.16f;
    float focusStrength = 0.0f;
    float focusBorderPx = 0.0f;
  };
  void setPostSettings(const PostSettings& settings) { post_ = settings; }
  /** true: menus/pause/result painted into the Web-style UI FBO and mixed by
   *  the final composite. false: live-game HUD drawn straight over the final
   *  frame (matching Web's HudOverlay.draw after endFrame). */
  void setUiOverlayMode(bool overlay) { uiOverlayMode_ = overlay; }

  void setCamera(const RenderCamera& cam, const float skyHsb[3], float nearPlane = 0.1f, float farPlane = 192.0f);
  /** Desired presentation interval (seconds) for SwappyVk pacing (60/30 Hz). */
  void setSwapInterval(float seconds);
  const std::string& swappyStatus() const { return swappyStatus_; }
  /** Dynamic offscreen render-target scale (clamped 0.5-1.0); swapchain/UI
   *  stay full resolution. Recreates offscreen targets when changed. */
  void setRenderScale(float scale);
  float renderScale() const { return renderScale_; }
  void setSkyContrast(float contrast) { skyContrast_ = contrast; }
  void setTime(float seconds) { timeSeconds_ = seconds; }

  bool beginFrame();
  /** Hook invoked after the final composite pass (and HUD/UI overlay) with the
   *  eye viewport, while the command buffer is still recording: used for the
   *  Web-style sharp-ships overlay after zoom blur. Begin/end the overlay pass
   *  from the hook via beginSharpOverlay()/endSharpOverlay(). */
  using OverlayHook = std::function<void(float vx, float vy, float vw, float vh)>;
  bool endFrame(const OverlayHook& overlay = {});
  /** Stereo split-view (gyro VR fallback): after beginFrame/renderScene and
   *  endStereoEye(0,false), beginStereoEye starts the second eye's sky pass in
   *  the same command buffer; endStereoEye(1,true) composites the right half
   *  and submits/presents once. The overlay hook runs once per eye. */
  bool beginStereoEye();
  bool endStereoEye(int eye, bool lastEye, const OverlayHook& overlay = {});
  /** Begin/end the sharp overlay render pass on the current swapchain image:
   *  loads the composited colour, clears depth, and draws models/glows/plumes
   *  with their *_overlay pipelines (Web drawShipsSharp after zoom blur). */
  bool beginSharpOverlay(float vx, float vy, float vw, float vh);
  void endSharpOverlay();
  void drawSky(const std::string& modelName);
  void drawModel(const std::string& modelName, const DrawModelParams& params);
  void drawUnlitModel(const std::string& modelName, const std::string& texPath,
                      const float world[16], const float color[3], float alpha);
  void drawWallQuad(const float corners[4][3], float tiling, const std::string& texPath,
                    const float color[3], float alpha);
  void drawGlow(const float world[16], const float color[3], float intensity, float softness = 2.2f);
  void drawPlume(const float world[16], const float color[3], float intensity);
  void drawBillboard(const std::string& texPath, float cx, float cy, float cz, float size,
                     const float color[3], float alpha);
  void drawSmoke(float cx, float cy, float cz, float size, float alpha, float seed,
                 float age01, float turbulence, const float tint[3]);
  /** Flushes queued billboards then smoke (called before the UI overlay). */
  void flushEffects();
  void drawUiQuad(const std::string& textureKey);
  void drawUiQuadRect(const std::string& textureKey, float x, float y, float w, float h);
  /** Stages the RGBA8 HUD/menu overlay (1024x512) for the next frame; uploaded
   *  inside the frame command buffer (no vkQueueWaitIdle in the render loop). */
  bool setHudImage(const ImageData& image);
  /** Replaces the dynamic HUD/menu texture (RGBA8, top-left origin). */
  bool updateUiTexture(const std::string& key, const ImageData& image);

  struct Stats {
    uint64_t draws = 0;
    uint64_t triangles = 0;
    uint64_t pipelineSwitches = 0;
    uint64_t frameIndex = 0;
    /** Last completed GPU frame time in ms, or < 0 when timestamps are unavailable. */
    float gpuTimeMs = -1.0f;
    /** First-eye pass timings in ms (whole-frame total above also covers a
     *  second stereo eye); < 0 when timestamps are unavailable. */
    float gpuSkyMs = -1.0f;
    float gpuSceneMs = -1.0f;
    float gpuBillboardsMs = -1.0f;
    float gpuPostMs = -1.0f;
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
  struct Target {
    std::unique_ptr<Texture> tex;
    VkFramebuffer fb = VK_NULL_HANDLE;
    uint32_t w = 0;
    uint32_t h = 0;
  };
  /** All offscreen targets for one frame slot (double-buffered so the CPU can
   *  record frame N+1 while the GPU still samples frame N's targets). */
  struct Offscreen {
    Target sky, scene, bb;
    Target bright, blurA, blurB;
    Target flareA, flareB;
    Target focusA, focusB;
    Target depthCopy;
    VkImage sceneDepthImage = VK_NULL_HANDLE;
    VkDeviceMemory sceneDepthMemory = VK_NULL_HANDLE;
    VkImageView sceneDepthView = VK_NULL_HANDLE;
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
    Buffer dynVb;
    uint8_t* dynMapped = nullptr;
    VkDeviceSize dynCapacity = 0;
    VkDeviceSize dynOffset = 0;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
  };
  enum class VertexLayout { Model, Pos2, Bbq, Smoke };
  struct PendingSmoke {
    float vz = 0;
    float v[72];  // 6 vertices x 12 floats (pos3 uv2 data4 tint3)
  };

  // setup
  bool createInstance(std::string* err);
  bool pickDevice(std::string* err);
  bool createDevice(std::string* err);
  bool createSurface(ANativeWindow* window, std::string* err);
  bool createSwapchain(std::string* err);
  bool createRenderPass();
  bool createFramebuffers();
  bool createOffscreenTargets();
  void destroyOffscreenTargets();
  void updateRenderExtent();
  bool createRenderTarget(Target* out, uint32_t w, uint32_t h, VkRenderPass pass,
                          VkImageView extraAttach, std::string* err);
  void destroyTarget(Target* t);
  bool createPipelines(std::string* err);
  bool createFrames(std::string* err);
  void destroySwapchainResources();
  void destroyPipelines();
  void destroyFrames();
  void destroyAllResources();

  bool createPipeline(const std::string& key, const std::string& program,
                      VkPipelineColorBlendAttachmentState blend, bool depthTest,
                      bool depthWrite, VkCullModeFlags cull, VertexLayout layout,
                      VkRenderPass renderPass, std::string* err);

  // resources
  bool createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props,
                    Buffer* out, std::string* err);
  bool createDeviceBuffer(const void* data, VkDeviceSize size, VkBufferUsageFlags usage,
                          Buffer* out, std::string* err);
  bool createImage(uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage,
                   VkImage* image, VkDeviceMemory* mem, std::string* err, uint32_t mipLevels = 1);
  bool createImage3D(uint32_t w, uint32_t h, uint32_t d, VkFormat format, VkImageUsageFlags usage,
                     VkImage* image, VkDeviceMemory* mem, std::string* err);
  bool createTextureFromImage(const ImageData& img, Texture* out, const std::string& key, std::string* err);
  bool createTexture3DFromData(const uint8_t* rgba, uint32_t size, Texture* out, const std::string& key,
                               std::string* err);
  bool createGeneratedTextures(std::string* err);
  bool loadTexture(const std::string& path, Texture** out);
  Texture* ensureTexture(const std::string& pathOrKey);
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
  void recordDrawArrays(PipelineInfo* pipe, VkDescriptorSet set, const Buffer& vb, VkDeviceSize offset,
                        uint32_t count);
  bool beginSkyPass();
  bool finishEyeComposite(float x, float y, float w, float h, bool firstEye, bool lastEye,
                          const OverlayHook& overlay);
  void endActivePass();
  void ensureScenePass();
  void ensureBbPass();
  bool runPostPass(const std::string& pipelineKey, VkFramebuffer fb, uint32_t w, uint32_t h,
                   const std::vector<Texture*>& textures,
                   const std::function<void(uint8_t* block, const PipelineInfo* pipe)>& writeUbo);
  bool allocDynamic(const void* data, VkDeviceSize bytes, VkDeviceSize* offset);
  bool createMeshFromArrays(const std::vector<float>& interleaved, const std::vector<uint32_t>& indices,
                            Mesh* out, std::string* err);
  bool beginUbo(PipelineInfo* pipe, uint8_t** block, VkDeviceSize* offset);
  void drawWithUbo(PipelineInfo* pipe, uint8_t* block, const std::vector<Texture*>& tex,
                   VkBuffer vb, VkDeviceSize vbOffset, const Mesh* mesh, uint32_t count, bool indexed);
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
  VkExtent2D renderExtent_{0, 0};
  float renderScale_ = 1.0f;
  std::vector<VkImage> swapImages_;
  std::vector<VkImageView> swapViews_;
  VkRenderPass renderPass_ = VK_NULL_HANDLE;
  VkRenderPass renderPassLoad_ = VK_NULL_HANDLE;
  VkRenderPass skyPass_ = VK_NULL_HANDLE;
  VkRenderPass scenePass_ = VK_NULL_HANDLE;
  VkRenderPass bbPass_ = VK_NULL_HANDLE;
  VkRenderPass colorPass_ = VK_NULL_HANDLE;
  std::vector<VkFramebuffer> framebuffers_;
  std::vector<VkFramebuffer> framebuffersLoad_;
  Offscreen offscreen_[2];
  Offscreen& off() { return offscreen_[currentFrame_ % 2]; }
  const Offscreen& off() const { return offscreen_[currentFrame_ % 2]; }
  std::vector<VkImage> swapDepthImages_;
  std::vector<VkDeviceMemory> swapDepthMemories_;
  std::vector<VkImageView> swapDepthViews_;
  VkFormat depthFormat_ = VK_FORMAT_D24_UNORM_S8_UINT;

  std::map<std::string, PipelineInfo> pipelines_;
  std::map<std::string, std::unique_ptr<Model>> models_;
  std::map<std::string, std::unique_ptr<Texture>> textures_;
  Texture* fallback_ = nullptr;
  Texture* uiTexture_ = nullptr;
  std::unique_ptr<Texture> uiFrameTextures_[2];
  Buffer hudStaging_[2];
  ImageData pendingHud_;
  uint64_t hudVersion_ = 0;
  uint64_t uiFrameVersion_[2] = {0, 0};
  uint8_t uiFrameOverlayMode_[2] = {0, 0};
  bool uiOverlayMode_ = true;
  bool hudDirty_ = false;
  uint32_t hudWidth_ = 1024;
  uint32_t hudHeight_ = 512;

  static constexpr uint32_t kFramesInFlight = 2;
  Frame frames_[kFramesInFlight];
  uint32_t currentFrame_ = 0;
  uint32_t imageIndex_ = 0;
  bool frameActive_ = false;
  bool swapchainDirty_ = false;
  bool deviceLost_ = false;
  enum class ActivePass { None, Sky, Scene, Bb, Overlay };
  ActivePass activePass_ = ActivePass::None;
  bool scenePassDone_ = false;
  bool bbPassDone_ = false;
  PostSettings post_{};

  Buffer fullscreenVb_;
  Mesh plumeMesh_;
  Mesh glowMesh_;
  std::map<std::string, std::vector<float>> bbqBatches_;
  std::vector<PendingSmoke> smokeQuads_;
  float timeSeconds_ = 0.0f;
  float nearPlane_ = 0.1f;
  float farPlane_ = 192.0f;
  VkDescriptorSet pendingSets_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  uint32_t pendingSetCount_ = 0;
  RenderCamera cam_{};
  float skyHsb_[3] = {0, 1, 1};
  float skyContrast_ = 1.0f;
  Stats stats_;
  VkPipeline lastPipeline_ = VK_NULL_HANDLE;
  VkQueryPool gpuQueryPools_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  bool gpuTimestampSupported_ = false;
  bool swappyDeviceRegistered_ = false;
  bool swappySwapchainActive_ = false;
  uint64_t desiredSwapNs_ = 16666667ull;
  uint64_t appliedSwapNs_ = 0;
  std::string swappyStatus_ = "disabled";
  bool gpuQueryPending_[2] = {false, false};
  uint32_t gpuPassMask_[2] = {0, 0};
  float gpuTimestampPeriodNs_ = 1.0f;
  std::vector<VkFence> pendingFences_;
};
