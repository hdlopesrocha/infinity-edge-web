#pragma once

#include <android/asset_manager.h>
#include <android/native_window.h>

#include <array>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "ai.h"
#include "asset_loader.h"
#include "match.h"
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

  /** Gamepad state forwarded from the Kotlin platform adapter (left stick,
   *  right stick, right trigger, button bitmask, hat). */
  void setGamepadState(float lx, float ly, float rx, float ry, float rt, int buttons, float hatX, float hatY);
  /** Rotation-vector orientation in degrees from the Kotlin sensor adapter. */
  void setOrientation(float yaw, float pitch, float roll, bool tracking);
  /** Web HUD analog-stick visual (location of the touch stick/knee). */
  void setTouchStickVisual(bool visible, float backX, float backY, float knobX, float knobY) {
    touchStickVisible_ = visible;
    touchStickBackX_ = backX; touchStickBackY_ = backY;
    touchStickKnobX_ = knobX; touchStickKnobY_ = knobY;
  }

  bool inMenu() const;
  /** True while an Android text-input dialog is open; the native frame loop
   *  suspends GPU work so the UI thread / soft keyboard stay responsive. */
  bool promptOpen() const { return promptPending_; }
  bool isStereoVr() const { return stereoVr(); }
  void pollDialogs() { pollPromptResult(); }
  void openBriefing(const std::string& levelKey);
  bool isPointOverUI(float x, float y) const;

  VulkanRenderer& renderer() { return renderer_; }
  const VulkanRenderer& renderer() const { return renderer_; }
  /** Android PowerManager thermal status (0 none .. 6 shutdown). */
  void setThermalStatus(int status) { thermalStatus_ = std::max(0, std::min(6, status)); }
  /** Frame pacing interval driven by thermal state (1/60 or 1/30). */
  double targetFrameInterval() const { return thermalStatus_ >= 3 ? (1.0 / 30.0) : (1.0 / 60.0); }
  int thermalStatus() const { return thermalStatus_; }
  /** MainActivity onTrimMemory/onLowMemory: request a render-thread cache trim. */
  void requestMemoryTrim(int level) {
    int cur = memoryTrimLevel_.load();
    while (level > cur && !memoryTrimLevel_.compare_exchange_weak(cur, level)) {}
  }

  // Text/diagnostics for the Compose settings Activity / debug overlay.
  std::string summary() const;
  std::string deviceInfo;

  struct AimbotPreset {
    const char* id;
    const char* label;
    float angle;
    float distance;
    float threshold;
    float assist;
    bool shop;
  };

 private:
  enum class UiScreen {
    MainMenu, SinglePlayer, ModeCTF, ModeTT, ModeTracks, ModeKOTS, ModeSURV,
    Briefing, Settings, About, Message, Hangar, Social, Shop, Multiplayer, Room,
    Game, Paused, Result,
  };
  void applyPendingMemoryTrim();
  struct ServiceHighScore {
    std::string type, label, name, owner, value;
  };
  struct ServiceInboxMessage {
    std::string id, from, shortKey, text;
    long long created = 0;
  };
  struct ServiceRoom {
    std::string key, id, hostPubkey, host, game, type, title;
    int players = 1, maxPlayers = 8;
    long long created = 0;
    bool srv = false;
    bool protectedRoom = false;
  };
  struct ServiceRoomPlayer {
    std::string name, pubkey, team, lud16;
    bool mic = false, host = false, betAccepted = false;
  };
  struct ServiceRoomBot {
    std::string name, team, ai;
  };
  struct ServiceRoomChat {
    std::string from, text;
    long long at = 0;
    bool system = false;
  };
  struct HostGuest {
    std::string pubkey, name, team;
    ie::PlayerInput input;
    ie::PlayerView view;
    ie::SpaceShip* ship = nullptr;
    bool joined = false;
    bool spawned = false;
    bool inputNitro = false;
    bool needsRejoin = false;
    int64_t lastInputMs = 0;
    std::unique_ptr<ie::Command> savedIntelligence;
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
  struct FragmentFx {
    ie::Vec3 pos;
    ie::Vec3 vel;
    const ie::ModelData* model = nullptr;
    float scale = 1.0f;
    float life = 500.0f;
    float elapsed = 0.0f;
  };
  struct MenuIcon {
    std::string id;
    std::string label;
    std::string icon;
  };
  struct BriefingEntry {
    std::string name;
    std::string team;     // "team1", "team2", ...
    std::string aiLabel;  // empty for the player
    std::string aiAction; // raw AI id (AIGoRandomOffensive, ...)
    std::string model;
    std::string life;
    bool you = false;
    bool removable = false;
    bool added = false;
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
  void drawShipsOverlay();
  void drawShipAlpha(ie::SpaceShip* ship, const float camDir[3]);
  void renderMenusScene();
  void paintHud();
  void paintMenu();
  void paintSettings();
  void paintAbout();
  void paintPause();
  void paintResult();
  void uploadHud(int w, int h);
  bool initRenderer(ANativeWindow* window, std::string* err);
  void preloadRendererAssets();
  void recoverDeviceLost();

  // Native services (Nostr/social/shop/NWC/multiplayer lobby/net transport)
  void refreshServiceState();
  void pollPromptResult();
  void applyPromptResult(const std::string& value);
  void beginPrompt(const std::string& action, const std::string& title, const std::string& initial, int maxLen);
  void startPromptForRegion(const std::string& id);
  void cycleAimbot();
  void updateSliderFromX(const std::string& id, float lx);
  const AimbotPreset* currentAimbot() const;
  bool aimbotOwned(const std::string& id) const;
  void applyAimbotToGame();
  void loadScores();
  void saveScoreAndPublish();
  void updateVrCamera(RenderCamera* cam);
  bool currentVrLook(float* yaw, float* pitch, float* roll) const;
  void updateGaze(float dtSeconds);
  bool stereoVr() const { return vrEnabled_ && screen_ == UiScreen::Game; }
  void updateNet(float dtSeconds);
  void updateParty(float dtMs);
  void applyTeamColorsToGame();
  void partyPlayerColor(float out[3]) const;
  std::array<uint8_t, 3> menuAccent() const;
  int modelLodIndex(const ie::ModelData* md, float dist) const;
  std::string solidModelName(const ie::ModelData* md, float dist) const;
  std::string colorModelName(const ie::ModelData* md) const;
  float distanceFade(float dist) const;
  int smokeLimit() const;
  void updateDynamicQuality();
  void computeFramePercentiles();
  bool startNetGame();
  void stopNetGame(bool sendLeave);
  void netApplyScene(const std::vector<uint8_t>& payload);
  void netApplySnapshot(const std::vector<uint8_t>& payload);
  void netApplyEvents(const std::vector<uint8_t>& payload);
  void netApplyHud(const std::vector<uint8_t>& payload);
  void netApplyResult(const std::vector<uint8_t>& payload);
  void netSendInput();
  void netSendJoin();
  void handleMpRoomTick();
  void beginMpJoin(const std::string& key, const std::string& password);
  void beginHostRoom();
  bool loadRosterForLevel(const std::string& levelKey);
  void syncHostBots();
  void leaveMpRoom();
  void clearMpRoomLocal();
  void startHostMatch();
  void endHostMatch(bool sendResult, bool closeRoom);
  void processHostFrames();
  void hostStreamStep();
  void hostHandleJoin(struct HostGuest& g, const std::vector<uint8_t>& payload);
  void hostSendFrame(const std::string& pubkey, uint16_t type, const std::vector<uint8_t>& payload);
  void hostSendError(const std::string& pubkey, const std::string& message);
  void hostReleaseShip(struct HostGuest& g);
  void addLocalScore(const std::string& type, const std::string& save, const std::string& name,
                     int points, int timeMs, int score, bool control, long long atOverride = 0);
  void pruneLocalScores();
  struct GhostRecord {
    ie::Vec3 pos;
    ie::Quat rot;
    float timeMs = 0.0f;
  };
  void loadGhost(const std::string& file);
  bool saveGhost(const std::string& file);
  void captureGhost();
  void drawGhost();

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
  std::map<std::string, int> modelDetailCfg_;
  std::map<std::string, int> modelLodCount_;
  std::map<std::string, std::string> modelColorVariant_;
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
  ANativeWindow* window_ = nullptr;
  bool deviceLossHookTriggered_ = false;
  bool deviceRecoveryInProgress_ = false;
  int deviceRecoveryCount_ = 0;
  uint64_t frameCount_ = 0;
  float fps_ = 0.0f;
  float smoothedFrameMs_ = 16.67f;
  std::vector<float> frameSamplesMs_;
  float p50Ms_ = 0.0f, p95Ms_ = 0.0f, p99Ms_ = 0.0f;
  float workEmaMs_ = 0.0f;
  uint64_t lastDraws_ = 0, lastTris_ = 0, lastPipes_ = 0;
  uint64_t lastUploadBytes_ = 0;
  uint32_t lastUploadKb_ = 0;
  int lastVisible_ = 0, lastCulled_ = 0;
  std::array<int, 4> lodCounts_{0, 0, 0, 0};
  int thermalStatus_ = 0;
  std::atomic<int> memoryTrimLevel_{0};
  int qualityLevel_ = 0;
  int slowWindows_ = 0, fastWindows_ = 0;
  float rssMb_ = 0.0f;
  int netRttMs_ = -1;
  double netPingSentAt_ = -1.0;
  bool debugOverlay_ = false;
  bool debugFinish_ = false;
  std::string captureMode_;
  bool captureFrozen_ = false;
  bool captureLogged_ = false;
  bool sharpOverlayLogged_ = false;
  double hudTimer_ = 0.0;
  double logTimer_ = 0.0;
  ImageData hudImage_;

  // UI state
  UiScreen screen_ = UiScreen::MainMenu;
  UiScreen returnScreen_ = UiScreen::MainMenu;
  // Settings screen state (mirrors the Web Options model).
  int settingsTab_ = 0;
  int colorPickerIndex_ = -1;
  float dwellTime_ = 2.0f;
  float bkDwellTime_ = 2.0f;
  std::string activeSlider_;
  std::string gazeTarget_;
  std::string hoverRegion_;
  float gazeDwell_ = 0.0f;
  float gazeCooldown_ = 0.0f;
  float gazeX_ = 640.0f, gazeY_ = 360.0f, gazeProgress_ = 0.0f;
  bool gazeVisible_ = false;
  std::string username_ = "Infinity Fan";
  float distance_ = 192.0f;
  int detailLevel_ = 2;
  float musicVolume_ = 0.5f;
  bool partyMode_ = false;
  // Party mode beat tracker (port of src/game/party.ts).
  bool partyActive_ = false;
  float partyHue_ = 0.0f, partyShownHue_ = 0.0f, partyPulse_ = 0.0f;
  float partyEnergy_ = 0.0f, partyAverage_ = 0.0f;
  float partyBass_ = 0.0f, partyBassRise_ = 0.0f, partyBassAverage_ = 0.0f, partyBassPulse_ = 0.0f;
  float partyLastBeat_ = -1e9f, partyClock_ = 0.0f;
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
  std::string briefingSave_, briefingScoreType_;
  std::vector<BriefingEntry> briefingRoster_;
  std::string briefingFilterTeam_ = "";  // empty = all, else team id
  int briefingScroll_ = 0;
  int briefingMaxScroll_ = 0;
  int pointerStartScroll_ = 0;
  bool pointerDragged_ = false;
  int scrollDragTarget_ = 0;  // 1 briefing, 2 room roster, 3 room chat, 4 lobby list
  int roomRosterScroll_ = 0, roomRosterMaxScroll_ = 0;
  int roomChatScroll_ = 0, roomChatMaxScroll_ = 0;
  int lobbyScroll_ = 0, lobbyMaxScroll_ = 0;
  float roomRosterX_ = 0, roomRosterY_ = 0, roomRosterW_ = 0, roomRosterH_ = 0;
  float roomChatX_ = 0, roomChatY_ = 0, roomChatW_ = 0, roomChatH_ = 0;
  float lobbyListX_ = 0, lobbyListY_ = 0, lobbyListW_ = 0, lobbyListH_ = 0;
  std::string trackDiff_ = "easy";
  bool teamsMode_ = true;
  std::string messageTitle_;
  std::string messageBody_;
  std::string statusMessage_;
  double statusTimer_ = 0.0;
  // Hangar / aimbot / VR / scores / native service snapshot.
  std::string aimbotId_ = "rookie";
  bool vrEnabled_ = false;
  bool vrTracking_ = false;
  float vrRawYaw_ = 0.0f, vrRawPitch_ = 0.0f, vrRawRoll_ = 0.0f;
  float vrBaseYaw_ = 0.0f, vrBasePitch_ = 0.0f, vrBaseRoll_ = 0.0f;
  float vrDragYaw_ = 0.0f, vrDragPitch_ = 0.0f;
  float vrLastYaw_ = 0.0f, vrLastPitch_ = 0.0f, vrLastRoll_ = 0.0f;
  bool vrDragActive_ = false;
  float vrDragStartX_ = 0.0f, vrDragStartY_ = 0.0f, vrLastX_ = 0.0f, vrLastY_ = 0.0f;
  bool vrDownOnScene_ = false;
  float vrDownX_ = 0.0f, vrDownY_ = 0.0f;
  // Gamepad adapter snapshot (atomics updated by the Java UI thread).
  std::atomic<float> padLx_{0}, padLy_{0}, padRx_{0}, padRy_{0}, padRt_{0}, padHatX_{0}, padHatY_{0};
  std::atomic<int> padButtons_{0};
  std::atomic<bool> padPauseLatch_{false};
  bool padPauseHeld_ = false;
  bool padPausePressed_ = false;
  bool padActive_ = false;
  // Local score persistence (per mode/save; keeps up to 10 per-match runs
  // grouped by match timestamp, matching Web GameScore history).
  struct LocalScoreRun {
    std::string type, save, name;
    int points = 0, timeMs = 0, score = 0;
    bool control = false;
    long long at = 0;
  };
  std::vector<LocalScoreRun> localScores_;
  std::vector<GhostRecord> ghostRecords_;
  std::vector<GhostRecord> bestGhostRecords_;
  size_t ghostCursor_ = 0;
  double servicePollTimer_ = 0.0;
  bool serviceRefreshRequested_ = true;
  std::string identityNpub_, identityPubkey_, identityStatus_;
  bool identityRevealed_ = false;
  std::string identityNsecCache_;
  bool walletConnected_ = false;
  long long walletSats_ = -1;
  std::string walletStatus_, walletLud16_, nwcUriInput_, walletInvoice_;
  std::string musicName_;
  bool hasCustomMusic_ = false;
  std::string shopStatus_, shopSeller_;
  std::vector<std::string> ownedItems_;
  std::string socialStatus_;
  std::vector<ServiceHighScore> highScores_;
  std::vector<ServiceInboxMessage> inbox_;
  std::string socialTo_, socialBody_, identityInput_;
  std::string lobbyStatus_, relayStatus_, relaysCsv_;
  int mpMaxAgeHours_ = 6;
  std::vector<ServiceRoom> lobbyRooms_;
  // Native WebRTC room session mirrored from Kotlin MpClient status.
  bool mpInRoom_ = false;
  bool mpMatchStarted_ = false;
  bool mpConnected_ = false;
  bool mpSrv_ = false;
  bool mpHost_ = false;
  bool mpPaused_ = false;
  bool mpReconnecting_ = false;
  bool mpMicOn_ = false;
  bool mpProtected_ = false;
  bool mpBetAccepted_ = false;
  int mpStartCounter_ = 0;
  int mpMeIndex_ = 0;
  int mpMaxPlayers_ = 8;
  int mpBetAmount_ = 0;
  float mpMicLevel_ = 0.0f;
  std::string mpPhase_, mpStatus_, mpError_, mpRoomTitle_, mpRoomLevel_;
  std::string mpRoomId_, mpHostPubkey_;
  std::string mpBetError_, mpPausedBy_, mpSettlement_;
  std::vector<std::string> mpTeams_;
  std::string mpRosterFilter_ = "team1";
  int roomPickKind_ = 0;  // 1 player-team, 2 bot-team, 3 bot-ai
  int roomPickIndex_ = 0;
  std::vector<ServiceRoomPlayer> mpPlayers_;
  std::vector<ServiceRoomBot> mpBots_;
  std::vector<ServiceRoomChat> mpChat_;
  std::string pendingRoomKey_;
  // Host room creation form + native host match streamer.
  std::string mpCreateLevel_ = "ctf-easy";
  int mpCreateMax_ = 4;
  std::string mpCreatePassword_;
  bool mpHostingMatch_ = false;
  bool mpHostResultSent_ = false;
  bool applyHostRoster_ = false;
  std::unique_ptr<ie::MatchStream> hostStream_;
  ie::PlayerHooks hostHooks_;
  ie::TickEvents hostTickEvents_;
  std::map<std::string, HostGuest> hostGuests_;
  std::string netUrl_ = "ws://10.0.2.2:8091/game";
  std::string netLevel_ = "ctf-easy";
  // Prompt result wait state.
  bool promptPending_ = false;
  std::string promptAction_;
  // Native multiplayer (dedicated server renderer).
  bool netOpen_ = false;
  bool netActive_ = false;
  bool netJoining_ = false;
  bool netJoinSent_ = false;
  bool netOpenSeen_ = false;
  bool netSceneReady_ = false;
  bool netResultShown_ = false;
  std::map<uint32_t, ie::Abstract3D*> netObjects_;
  std::vector<ie::Team*> netTeams_;
  bool netHudValid_ = false;
  float netMatchLeft_ = -1.0f;
  int netCountdown_ = 0;
  std::string netDeathCause_;
  std::vector<std::pair<float, float>> netLifeBars_;
  bool netHasOutside_ = false;
  float netOutsideLeft_ = 0.0f, netOutsideTotal_ = 1.0f;
  bool netHasRespawn_ = false;
  float netRespawnLeft_ = 0.0f, netRespawnTotal_ = 1.0f;
  bool netMissileWarn_ = false, netLockOn_ = false;
  std::map<uint32_t, int> netShipPct_;
  double netSmokeTimer_ = 0.0;
  std::string netError_;
  std::string netStatus_;
  double netJoinTimer_ = 0.0;
  double netInputTimer_ = 0.0;
  double netPingTimer_ = 0.0;
  double netPauseTimer_ = 0.0;
  uint32_t netPingId_ = 1;
  uint32_t netPlayerId_ = 0;
  uint32_t netSelectedId_ = 0;
  float netHalf_ = 1024.0f;
  float netSpeed_ = 0.0f;
  int netHomings_ = 0;
  int netNitroPct_ = 0;
  bool netFinished_ = false;
  std::vector<std::string> netModelAliases_;
  std::vector<ie::SpaceObject*> netRespawnPool_;
  uint32_t netTick_ = 0;
  bool showMs_ = true;
  bool billboards_ = true;
  bool zoomBlur_ = true;
  bool touchStickVisible_ = false;
  float touchStickBackX_ = 0.0f, touchStickBackY_ = 0.0f;
  float touchStickKnobX_ = 0.0f, touchStickKnobY_ = 0.0f;
  bool netDropActive_ = false;
  float netDropX_ = 0.0f, netDropY_ = 0.0f, netDropW_ = 0.0f, netDropH_ = 0.0f;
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
  std::vector<FragmentFx> fragments_;
  uint32_t fxSeed_ = 0x13579bdfu;
  float gameTime_ = 0.0f;
  float shipSmokeAccum_ = 0.0f;
  float missileSmokeAccum_ = 0.0f;
  mutable RenderCamera lastCam_{};
  mutable float lastAimX_ = 640.0f;
  mutable float lastAimY_ = 360.0f;
  mutable bool lastLockOn_ = false;
};
