#pragma once

#include <android/asset_manager.h>
#include <android/native_window.h>

#include <array>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "asset_loader.h"
#include "ie/platform.hpp"
#include "ie/rhi.hpp"
#include "sim.h"
#include "vulkan_renderer.h"

/** Native engine host: owns the shared C++ simulation (ie::Game), input state,
 *  camera, visual effects, software-painted HUD/menu UI and the Vulkan
 *  renderer. GPU resources are fully recreatable when the Android surface goes
 *  away without touching the CPU game state. */
class EngineHost {
 public:
  EngineHost();
  ~EngineHost();

  bool init(AAssetManager* mgr, ANativeWindow* window, std::string* err);
  void shutdown();

  void setDataDir(const std::string& dir) { dataDir_ = dir; }
  void setWindow(ANativeWindow* window);
  void loseWindow();
  bool hasWindow() const { return renderer_.hasWindow(); }

  void tick(float dtSeconds);
  void render();
  void renderIfReady(float dtSeconds);

  void setInput(const ie::InputState& input) { input_ = input; }
  ie::InputState& mutableInput() { return input_; }
  void setScreenSize(float w, float h);

  /** Touch/pointer event in window pixels: phase 0 = down, 1 = move, 2 = up.
   *  Returns true when the UI consumed the pointer (menus / pause button). */
  bool onPointerEvent(float x, float y, int phase);
  /** Android back / Escape. Returns true when handled. */
  bool handleBack();

  bool inMenu() const;
  void openBriefing(const std::string& levelKey);
  bool isPointOverUI(float x, float y) const;

  VulkanRenderer& renderer() { return renderer_; }
  const VulkanRenderer& renderer() const { return renderer_; }

  // Text/diagnostics for the Compose settings Activity / debug overlay.
  std::string summary() const;
  std::string deviceInfo;

 private:
  enum class UiScreen {
    MainMenu, SinglePlayer, ModeCTF, ModeTT, ModeTracks, ModeKOTS, ModeSURV,
    Briefing, Settings, About, Message, Game, Paused, Result,
  };
  struct UiRegion {
    std::string id;
    float x = 0, y = 0, w = 0, h = 0;
  };
  struct FlareCfg {
    std::vector<ie::Vec3> engine;
    std::vector<ie::Vec3> color;
  };
  struct CloudBillboard {
    ie::Vec3 pos;
    int variant = 0;
    float size = 100.0f;
    float alpha = 0.2f;
  };
  struct SmokeParticle {
    ie::Vec3 pos;
    ie::Vec3 vel;
    float size0 = 0.3f;
    float size1 = 1.5f;
    float life = 1000.0f;
    float elapsed = 0.0f;
    float alpha0 = 1.0f;
    float turbulence = 0.6f;
    float seed = 0.0f;
    float tint[3] = {0.88f, 0.9f, 0.94f};
  };
  struct ExplosionFx {
    ie::Vec3 pos;
    float scale = 1.0f;
    float life = 650.0f;
    float elapsed = 0.0f;
  };
  struct MenuIcon {
    std::string id;
    std::string label;
    std::string icon;
  };
  struct BriefingEntry {
    std::string name;
    std::string team;    // "team1", "team2", ...
    std::string aiLabel; // empty for the player
    bool you = false;
    bool removable = false;
  };

  bool loadConfig();
  void loadSettings();
  void saveSettings();
  void startLevel(const std::string& key, bool menuBackground);
  void startBackgroundMenu();
  void loadLevelDecor(const std::string& key);
  void enterScreen(UiScreen screen);
  bool activateRegion(const std::string& id);
  void goBackScreen();
  void computeCamera(RenderCamera* cam, uint32_t w, uint32_t h);
  void updateEffects(float dtMs);
  float nextFxRandom();
  void spawnSmoke(float x, float y, float z, float vx, float vy, float vz,
                  float size0, float size1, float life, float alpha, float turbulence);
  void consumeGameEvents();
  void renderScene();
  void renderMenusScene();
  void paintHud();
  void paintMenu();
  void paintSettings();
  void paintAbout();
  void paintPause();
  void paintResult();
  void uploadHud(int w, int h);

  // Menu helpers
  void resetRegions();
  void addRegion(const std::string& id, float x, float y, float w, float h);
  std::vector<float> projectToCanvas(const ie::Vec3& p, bool* behind = nullptr) const;
  const ImageData* cpuImage(const std::string& file, bool flipY = false);

  AssetLoader assets_;
  VulkanRenderer renderer_;
  ie::ModelTable models_;
  ie::LevelTable levels_;
  std::unique_ptr<ie::Game> game_;
  std::string levelKey_;
  std::string levelTitle_;
  std::string dataDir_;
  ie::InputState input_;
  std::map<std::string, std::array<float, 3>> skyHsbTable_;
  float skyHsb_[3] = {0.0f, 1.0f, 1.0f};
  std::map<std::string, FlareCfg> flares_;
  std::map<std::string, std::string> voiceFiles_;
  std::map<std::string, std::string> voiceTexts_;
  float renderDistance_ = 192.0f;
  int detail_ = 2;
  uint32_t seed_ = 123456789u;
  ie::rhi::QualityProfile profile_;
  double accumulator_ = 0.0;
  float screenW_ = 1280.0f;
  float screenH_ = 720.0f;
  bool initialized_ = false;
  uint64_t frameCount_ = 0;
  float fps_ = 0.0f;
  float smoothedFrameMs_ = 16.67f;
  double hudTimer_ = 0.0;
  double logTimer_ = 0.0;
  ImageData hudImage_;

  // UI state
  UiScreen screen_ = UiScreen::MainMenu;
  UiScreen returnScreen_ = UiScreen::MainMenu;
  // Settings screen state (mirrors the Web Options model).
  int settingsTab_ = 0;
  std::string username_ = "Infinity Fan";
  float distance_ = 192.0f;
  int detailLevel_ = 2;
  float musicVolume_ = 0.5f;
  bool partyMode_ = false;
  bool axisX_ = false;
  bool axisY_ = false;
  uint32_t teamColors_[4] = {0x40e0d0u, 0xff0000u, 0x4dd9ffu, 0xff8ce6u};
  std::string bkUsername_;
  float bkDistance_ = 192.0f;
  int bkDetailLevel_ = 2;
  float bkMusicVolume_ = 0.5f;
  bool bkPartyMode_ = false;
  bool bkAxisX_ = false;
  bool bkAxisY_ = false;
  bool bkShowMs_ = true;
  bool bkBillboards_ = true;
  bool bkZoomBlur_ = true;
  uint32_t bkTeamColors_[4] = {0x40e0d0u, 0xff0000u, 0x4dd9ffu, 0xff8ce6u};
  // Pause / result state.
  UiScreen settingsReturn_ = UiScreen::MainMenu;
  bool gameFrozen_ = false;
  bool resultWon_ = false;
  bool resultDraw_ = false;
  std::string resultReward_;
  std::string resultMessage_;
  // Briefing screen state.
  std::string briefingLevel_;
  std::string briefingText_;
  std::vector<BriefingEntry> briefingRoster_;
  int briefingFilter_ = 0;  // 0 = all, 1 = team1, 2 = team2
  int briefingScroll_ = 0;
  int briefingMaxScroll_ = 0;
  int pointerStartScroll_ = 0;
  bool pointerDragged_ = false;
  std::string trackDiff_ = "easy";
  bool teamsMode_ = true;
  std::string messageTitle_;
  std::string messageBody_;
  std::string statusMessage_;
  double statusTimer_ = 0.0;
  bool showMs_ = true;
  bool billboards_ = true;
  bool zoomBlur_ = true;
  std::vector<UiRegion> regions_;
  std::string pressedRegion_;
  float pointerDownX_ = 0.0f;
  float pointerDownY_ = 0.0f;
  std::map<std::string, ImageData> cpuImages_;
  std::map<std::string, bool> cpuImageTried_;

  // Visual state
  std::vector<CloudBillboard> clouds_;
  std::vector<SmokeParticle> smoke_;
  std::vector<ExplosionFx> explosions_;
  uint32_t fxSeed_ = 0x13579bdfu;
  float gameTime_ = 0.0f;
  float shipSmokeAccum_ = 0.0f;
  float missileSmokeAccum_ = 0.0f;
  mutable RenderCamera lastCam_{};
  mutable float lastAimX_ = 640.0f;
  mutable float lastAimY_ = 360.0f;
  mutable bool lastLockOn_ = false;
};
