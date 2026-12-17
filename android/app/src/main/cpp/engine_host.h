#pragma once

#include <android/asset_manager.h>
#include <android/native_window.h>

#include <memory>
#include <string>
#include <vector>

#include "asset_loader.h"
#include "ie/platform.hpp"
#include "ie/rhi.hpp"
#include "sim.h"
#include "vulkan_renderer.h"

/** Native engine host: owns the shared C++ simulation (ie::Game), input state,
 *  camera and the Vulkan renderer. GPU resources are fully recreatable when
 *  the Android surface goes away without touching the CPU game state. */
class EngineHost {
 public:
  EngineHost();
  ~EngineHost();

  bool init(AAssetManager* mgr, ANativeWindow* window, std::string* err);
  void shutdown();

  void setWindow(ANativeWindow* window);
  void loseWindow();
  bool hasWindow() const { return renderer_.hasWindow(); }

  void tick(float dtSeconds);
  void render();
  void renderIfReady(float dtSeconds);

  void setInput(const ie::InputState& input) { input_ = input; }
  ie::InputState& mutableInput() { return input_; }
  void setScreenSize(float w, float h) { screenW_ = w; screenH_ = h; }

  VulkanRenderer& renderer() { return renderer_; }
  const VulkanRenderer& renderer() const { return renderer_; }

  // Text/diagnostics for the Compose settings Activity / debug overlay.
  std::string summary() const;
  std::string deviceInfo;

 private:
  bool loadConfig();
  void startLevel(const std::string& key);
  void computeCamera(RenderCamera* cam, uint32_t w, uint32_t h);
  void drawHudTexture();

  AssetLoader assets_;
  VulkanRenderer renderer_;
  ie::ModelTable models_;
  ie::LevelTable levels_;
  std::unique_ptr<ie::Game> game_;
  std::string levelKey_;
  std::string levelTitle_;
  ie::InputState input_;
  float skyHsb_[3] = {0.0f, 1.0f, 1.0f};
  float renderDistance_ = 192.0f;
  int detail_ = 2;
  uint32_t seed_ = 123456789u;
  ie::rhi::QualityProfile profile_;
  double accumulator_ = 0.0;
  float screenW_ = 1280.0f;
  float screenH_ = 720.0f;
  bool initialized_ = false;
  uint64_t frameCount_ = 0;
  double fpsWindowTime_ = 0.0;
  uint32_t fpsFrames_ = 0;
  float fps_ = 0.0f;
  float lastHudUpdate_ = 0.0f;
  double hudTimer_ = 0.0;
  double logTimer_ = 0.0;
  float smoothedFrameMs_ = 16.67f;
  ImageData hudImage_;
};
