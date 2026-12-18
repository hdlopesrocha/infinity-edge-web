#include <android/log.h>
#include <android/input.h>
#include <android/keycodes.h>
#include <jni.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>

#include "engine_host.h"
#include "performance_hint.h"
#include "platform_services.h"
#include "game-activity/GameActivityEvents.h"
#include "game-activity/native_app_glue/android_native_app_glue.h"

void ieAudioPause(bool paused);
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "InfinityEdge", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "InfinityEdge", __VA_ARGS__)

namespace {

std::unique_ptr<EngineHost> gHost;
std::string gDeviceInfo;

double nowSeconds() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

bool gStereoVr = false;

struct TouchState {
  std::map<int32_t, std::pair<float, float>> pointers;  // window pixels
  std::set<int32_t> uiPointers;
  int32_t stickId = -1;
  float stickOriginX = 0;  // logical canvas pixels
  float stickOriginY = 0;
  float accelValue = 0;    // persisted cruise throttle (Web analogAcel.touchValue)
  float screenW = 1280.0f;
  float screenH = 720.0f;

  float logicalW() const { return 1280.0f; }
  float logicalH() const {
    return 1280.0f * screenH / std::max(1.0f, screenW) * (gStereoVr ? 2.0f : 1.0f);
  }

  void toLogical(float x, float y, float* lx, float* ly) const {
    if (gStereoVr) {
      // Stereo split-view: both eye halves map to the duplicated per-eye HUD
      // layout (logical 1280 x logicalH()); controls in either eye work.
      const float ew = std::max(1.0f, screenW * 0.5f);
      const float ex = x >= ew ? x - ew : x;
      *lx = std::max(0.0f, std::min(ew - 1.0f, ex)) * logicalW() / ew;
      *ly = std::max(0.0f, std::min(std::max(1.0f, screenH - 1.0f), y)) * logicalH() /
            std::max(1.0f, screenH);
    } else {
      *lx = x * logicalW() / std::max(1.0f, screenW);
      *ly = y * logicalH() / std::max(1.0f, screenH);
    }
  }

  void clearPointers(ie::InputState& in) {
    pointers.clear();
    uiPointers.clear();
    stickId = -1;
    in.steerX = in.steerY = 0;
    in.fire = in.homing = in.nitro = false;
    in.throttle = accelValue;
  }
} gTouch;

std::map<int32_t, bool> gKeys;

inline float deadzoneAxis(float v) {
  if (std::fabs(v) < 0.1f) return 0.0f;
  return v < 0 ? (v + 0.1f) * 1.1111f : (v - 0.1f) * 1.1111f;
}

/** Recompute the shared simulation input from keyboard + touch state using the
 *  Web Control layout: analog stick on the left (origin at press), three
 *  right-hand buttons, and the vertical accelerator track on the far right. */
void recomputeInput(ie::InputState& in) {
  const float w = gTouch.logicalW();
  const float h = gTouch.logicalH();
  bool fireTouch = false, homingTouch = false, nitroTouch = false;
  for (const auto& kv : gTouch.pointers) {
    float lx = 0, ly = 0;
    gTouch.toLogical(kv.second.first, kv.second.second, &lx, &ly);
    // Accelerator track: Area (W-96, H-400, 96x400), Back (W-48, H-352, 16x304).
    if (lx >= w - 96.0f && lx <= w && ly >= h - 400.0f && ly <= h) {
      const float backBottom = h - 48.0f;
      const float backH = 304.0f;
      gTouch.accelValue = std::clamp((backBottom - ly) / backH, 0.0f, 1.0f);
    }
    // TouchButton layout: x = W-224, size 96; rows from bottom: 1 fire, 2 homing, 3 nitro.
    if (lx >= w - 224.0f && lx <= w - 128.0f) {
      if (ly >= h - 128.0f && ly <= h - 32.0f) fireTouch = true;
      else if (ly >= h - 256.0f && ly <= h - 160.0f) homingTouch = true;
      else if (ly >= h - 384.0f && ly <= h - 288.0f) nitroTouch = true;
    }
  }
  // Analog stick: left 2/3 of the screen; vector relative to the press origin / 128.
  float sx = 0, sy = 0;
  if (gTouch.stickId >= 0) {
    auto it = gTouch.pointers.find(gTouch.stickId);
    if (it != gTouch.pointers.end()) {
      float lx = 0, ly = 0;
      gTouch.toLogical(it->second.first, it->second.second, &lx, &ly);
      sx = deadzoneAxis(std::clamp((lx - gTouch.stickOriginX) / 128.0f, -1.0f, 1.0f));
      sy = deadzoneAxis(std::clamp((ly - gTouch.stickOriginY) / 128.0f, -1.0f, 1.0f));
    } else {
      gTouch.stickId = -1;
    }
  }
  bool keyFire = gKeys[AKEYCODE_SPACE];
  bool keyHoming = gKeys[AKEYCODE_M];
  bool keyNitro = gKeys[AKEYCODE_SHIFT_LEFT] || gKeys[AKEYCODE_SHIFT_RIGHT] ||
                   gKeys[AKEYCODE_N] || gKeys[AKEYCODE_B];
  if (gTouch.stickId < 0) {
    // Web keyboard: A/Left = -1, D/Right = +1; W/Up = -1, S/Down = +1.
    if (gKeys[AKEYCODE_A] || gKeys[AKEYCODE_DPAD_LEFT]) sx -= 1.0f;
    if (gKeys[AKEYCODE_D] || gKeys[AKEYCODE_DPAD_RIGHT]) sx += 1.0f;
    if (gKeys[AKEYCODE_W] || gKeys[AKEYCODE_DPAD_UP]) sy -= 1.0f;
    if (gKeys[AKEYCODE_S] || gKeys[AKEYCODE_DPAD_DOWN]) sy += 1.0f;
  }
  in.steerX = sx;
  in.steerY = sy;
  in.fire = keyFire || fireTouch;
  in.homing = keyHoming || homingTouch;
  in.nitro = keyNitro || nitroTouch;
  in.throttle = gKeys[AKEYCODE_C] ? 1.0f : gTouch.accelValue;
  in.pause = false;
}

void recomputeHostInput(EngineHost* host) {
  if (!host) return;
  ie::InputState& in = host->mutableInput();
  recomputeInput(in);
}

/** Push the Web HUD analog-stick backdrop/knob position (logical canvas px). */
void syncStickVisual(EngineHost* host) {
  if (!host || gTouch.stickId < 0) return;
  auto it = gTouch.pointers.find(gTouch.stickId);
  if (it == gTouch.pointers.end()) return;
  float lx = 0.0f, ly = 0.0f;
  gTouch.toLogical(it->second.first, it->second.second, &lx, &ly);
  const float vx = deadzoneAxis(std::clamp((lx - gTouch.stickOriginX) / 128.0f, -1.0f, 1.0f));
  const float vy = deadzoneAxis(std::clamp((ly - gTouch.stickOriginY) / 128.0f, -1.0f, 1.0f));
  host->setTouchStickVisual(true, gTouch.stickOriginX - 128.0f, gTouch.stickOriginY - 128.0f,
                            gTouch.stickOriginX + 128.0f * vx - 48.0f,
                            gTouch.stickOriginY + 128.0f * vy - 48.0f);
}

void handleTouch(EngineHost* host, const GameActivityMotionEvent& ev) {
  if (!host) return;
  const int32_t action = ev.action & AMOTION_EVENT_ACTION_MASK;
  auto pointerAt = [&](uint32_t idx) -> std::pair<int32_t, std::pair<float, float>> {
    if (idx >= ev.pointerCount) return {-1, {0, 0}};
    const auto& p = ev.pointers[idx];
    return {p.id, {GameActivityPointerAxes_getX(&p), GameActivityPointerAxes_getY(&p)}};
  };
  auto changedIndex = [&]() -> uint32_t {
    if (action != AMOTION_EVENT_ACTION_POINTER_DOWN && action != AMOTION_EVENT_ACTION_POINTER_UP) return 0;
    return static_cast<uint32_t>(ev.action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
           AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
  };
  switch (action) {
    case AMOTION_EVENT_ACTION_DOWN:
    case AMOTION_EVENT_ACTION_POINTER_DOWN: {
      auto [id, pos] = pointerAt(changedIndex());
      if (id < 0) break;
      if (host->onPointerEvent(pos.first, pos.second, 0)) {
        gTouch.uiPointers.insert(id);
        break;
      }
      gTouch.pointers[id] = pos;
      float lx = 0, ly = 0;
      gTouch.toLogical(pos.first, pos.second, &lx, &ly);
      // Stick grabs the press origin if the touch starts in the left 2/3.
      if (gTouch.stickId < 0 && lx <= gTouch.logicalW() * 2.0f / 3.0f) {
        gTouch.stickId = id;
        gTouch.stickOriginX = lx;
        gTouch.stickOriginY = ly;
      }
      recomputeHostInput(host);
      syncStickVisual(host);
      break;
    }
    case AMOTION_EVENT_ACTION_MOVE: {
      for (uint32_t i = 0; i < ev.pointerCount; ++i) {
        auto [id, pos] = pointerAt(i);
        if (id < 0) continue;
        if (gTouch.uiPointers.count(id)) {
          host->onPointerEvent(pos.first, pos.second, 1);
          continue;
        }
        // Mouse/trackpad hover (ACTION_HOVER_MOVE or pointer move without a
        // pressed UI touch) drives the menu hover highlight.
        if (gTouch.uiPointers.empty()) host->onPointerEvent(pos.first, pos.second, 3);
        gTouch.pointers[id] = pos;
      }
      recomputeHostInput(host);
      syncStickVisual(host);
      break;
    }
    case AMOTION_EVENT_ACTION_UP:
    case AMOTION_EVENT_ACTION_POINTER_UP: {
      auto [id, pos] = pointerAt(changedIndex());
      if (id < 0) break;
      if (gTouch.uiPointers.erase(id)) {
        host->onPointerEvent(pos.first, pos.second, 2);
        break;
      }
      if (id == gTouch.stickId) syncStickVisual(host);
      gTouch.pointers.erase(id);
      if (id == gTouch.stickId) gTouch.stickId = -1;
      recomputeHostInput(host);
      break;
    }
    case AMOTION_EVENT_ACTION_HOVER_MOVE: {
      if (ev.pointerCount > 0) {
        auto [id, pos] = pointerAt(0);
        (void)id;
        host->onPointerEvent(pos.first, pos.second, 3);
      }
      break;
    }
    case AMOTION_EVENT_ACTION_CANCEL: {
      ie::InputState& in = host->mutableInput();
      gTouch.clearPointers(in);
      break;
    }
    default:
      break;
  }
}

void handleKey(EngineHost* host, const GameActivityKeyEvent& ev) {
  if (!host) return;
  if (ev.action != AKEY_EVENT_ACTION_DOWN && ev.action != AKEY_EVENT_ACTION_UP) return;
  const bool down = ev.action == AKEY_EVENT_ACTION_DOWN;
  if ((ev.keyCode == AKEYCODE_BACK || ev.keyCode == AKEYCODE_ESCAPE) && down) {
    gKeys[ev.keyCode] = false;
    host->handleBack();
    return;
  }
  gKeys[ev.keyCode] = down;
  recomputeHostInput(host);
}

void drainInput(struct android_app* app, EngineHost* host) {
  android_input_buffer* input = android_app_swap_input_buffers(app);
  if (!input) return;
  for (uint64_t i = 0; i < input->motionEventsCount; ++i) {
    handleTouch(host, input->motionEvents[i]);
  }
  for (uint64_t i = 0; i < input->keyEventsCount; ++i) {
    handleKey(host, input->keyEvents[i]);
  }
  android_app_clear_motion_events(input);
  android_app_clear_key_events(input);
}

void updateScreenSize(struct android_app* app, EngineHost* host) {
  if (!app || !app->window || !host) return;
  const int32_t w = ANativeWindow_getWidth(app->window);
  const int32_t h = ANativeWindow_getHeight(app->window);
  if (w > 0 && h > 0) {
    host->setScreenSize(static_cast<float>(w), static_cast<float>(h));
    gTouch.screenW = static_cast<float>(w);
    gTouch.screenH = static_cast<float>(h);
  }
}

void onAppCmd(struct android_app* app, int32_t cmd) {
  EngineHost* host = gHost.get();
  if (!host) return;
  switch (cmd) {
    case APP_CMD_INIT_WINDOW:
      LOGI("APP_CMD_INIT_WINDOW");
      if (app->window) {
        updateScreenSize(app, host);
        host->setWindow(app->window);
      }
      break;
    case APP_CMD_TERM_WINDOW:
      LOGI("APP_CMD_TERM_WINDOW");
      gTouch.clearPointers(host->mutableInput());
      host->loseWindow();
      break;
    case APP_CMD_WINDOW_RESIZED:
    case APP_CMD_WINDOW_REDRAW_NEEDED:
    case APP_CMD_CONTENT_RECT_CHANGED:
    case APP_CMD_CONFIG_CHANGED:
      updateScreenSize(app, host);
      break;
    case APP_CMD_PAUSE:
    case APP_CMD_LOST_FOCUS: {
      gKeys.clear();
      gTouch.clearPointers(host->mutableInput());
      ieAudioPause(true);
      break;
    }
    case APP_CMD_RESUME:
    case APP_CMD_GAINED_FOCUS:
      ieAudioPause(false);
      break;
    case APP_CMD_DESTROY:
      break;
    default:
      break;
  }
}

/** Minimal Vulkan capability query for the Compose diagnostics Activity. */
std::string queryVulkanInfo() {
  if (!gDeviceInfo.empty()) return gDeviceInfo;
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "InfinityEdge";
  app.apiVersion = VK_API_VERSION_1_1;
  const char* exts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  ici.enabledExtensionCount = 2;
  ici.ppEnabledExtensionNames = exts;
  VkInstance inst = VK_NULL_HANDLE;
  if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) return "Vulkan instance creation failed";
  uint32_t count = 0;
  vkEnumeratePhysicalDevices(inst, &count, nullptr);
  std::string out = "Vulkan devices: " + std::to_string(count) + "\n";
  if (count > 0) {
    std::vector<VkPhysicalDevice> devs(count);
    vkEnumeratePhysicalDevices(inst, &count, devs.data());
    for (VkPhysicalDevice pd : devs) {
      VkPhysicalDeviceProperties p{};
      vkGetPhysicalDeviceProperties(pd, &p);
      out += std::string("  ") + p.deviceName + " | Vulkan " + std::to_string(VK_VERSION_MAJOR(p.apiVersion)) +
             "." + std::to_string(VK_VERSION_MINOR(p.apiVersion)) +
             " | maxTex " + std::to_string(p.limits.maxImageDimension2D) + "\n";
    }
  }
  vkDestroyInstance(inst, nullptr);
  return out;
}

}  // namespace

// ------------------------------------------------------------- audio bridge
JavaVM* gAudioVm = nullptr;
std::atomic<float> gMusicEnergy{0.0f};
std::atomic<float> gMusicBass{0.0f};
jclass gAudioClass = nullptr;
jclass gServicesClassPreloaded = nullptr;
jobject gActivityRef = nullptr;
jmethodID gAudioPlaySfx = nullptr;
jmethodID gAudioSetMusicVolume = nullptr;
jmethodID gAudioStartMusic = nullptr;
jmethodID gAudioPauseMusic = nullptr;

JNIEnv* audioEnv() {
  if (!gAudioVm) return nullptr;
  JNIEnv* env = nullptr;
  const jint r = gAudioVm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
  if (r == JNI_OK) return env;
  if (r == JNI_EDETACHED) {
    if (gAudioVm->AttachCurrentThread(&env, nullptr) != JNI_OK) return nullptr;
  }
  return env;
}

bool ieSwappyJni(JNIEnv** env, jobject* activity) {
  if (!env || !activity) return false;
  JNIEnv* e = audioEnv();
  if (!e || !gActivityRef) return false;
  *env = e;
  *activity = gActivityRef;
  return true;
}

extern "C" JNIEXPORT void JNICALL
Java_com_infinityedge_game_MainActivity_nativeInitAudio(JNIEnv* env, jobject thiz) {
  env->GetJavaVM(&gAudioVm);
  if (thiz) {
    if (gActivityRef) env->DeleteGlobalRef(gActivityRef);
    gActivityRef = env->NewGlobalRef(thiz);
  }
  // Resolve app classes here, on a Java-created thread: FindClass from a
  // native thread attached later uses the bootstrap loader and cannot see
  // application classes.
  if (!gServicesClassPreloaded) {
    jclass localSvc = env->FindClass("com/infinityedge/game/GameServices");
    if (localSvc) {
      gServicesClassPreloaded = static_cast<jclass>(env->NewGlobalRef(localSvc));
      env->DeleteLocalRef(localSvc);
    } else if (env->ExceptionCheck()) {
      env->ExceptionClear();
    }
  }
  if (gAudioClass) return;
  jclass local = env->FindClass("com/infinityedge/game/AudioEngine");
  if (!local) return;
  gAudioClass = static_cast<jclass>(env->NewGlobalRef(local));
  gAudioPlaySfx = env->GetStaticMethodID(gAudioClass, "playSfx", "(Ljava/lang/String;FF)V");
  gAudioSetMusicVolume = env->GetStaticMethodID(gAudioClass, "setMusicVolume", "(F)V");
  gAudioStartMusic = env->GetStaticMethodID(gAudioClass, "startMusic", "()V");
  gAudioPauseMusic = env->GetStaticMethodID(gAudioClass, "pauseMusic", "(Z)V");
}

void ieAudioPlay(const std::string& name, float volume, float pan) {
  JNIEnv* env = audioEnv();
  if (!env || !gAudioClass || !gAudioPlaySfx) return;
  jstring js = env->NewStringUTF(name.c_str());
  if (!js) return;
  env->CallStaticVoidMethod(gAudioClass, gAudioPlaySfx, js, volume, pan);
  env->DeleteLocalRef(js);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void ieAudioSetMusicVolume(float volume) {
  JNIEnv* env = audioEnv();
  if (!env || !gAudioClass || !gAudioSetMusicVolume) return;
  env->CallStaticVoidMethod(gAudioClass, gAudioSetMusicVolume, volume);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void ieAudioStartMusic() {
  JNIEnv* env = audioEnv();
  if (!env || !gAudioClass || !gAudioStartMusic) return;
  env->CallStaticVoidMethod(gAudioClass, gAudioStartMusic);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void ieAudioPause(bool paused) {
  JNIEnv* env = audioEnv();
  if (!env || !gAudioClass || !gAudioPauseMusic) return;
  env->CallStaticVoidMethod(gAudioClass, gAudioPauseMusic, static_cast<jboolean>(paused));
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void ieAudioMusicLevels(float* energy, float* bass) {
  if (energy) *energy = gMusicEnergy.load(std::memory_order_relaxed);
  if (bass) *bass = gMusicBass.load(std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_infinityedge_game_AudioEngine_nativeSetMusicLevels(JNIEnv*, jobject,
    jfloat energy, jfloat bass) {
  gMusicEnergy.store(std::max(0.0f, std::min(1.0f, static_cast<float>(energy))),
                     std::memory_order_relaxed);
  gMusicBass.store(std::max(0.0f, std::min(1.0f, static_cast<float>(bass))),
                   std::memory_order_relaxed);
}


// ---------------------------------------------------------- services bridge
namespace {
struct ServicesJni {
  bool tried = false;
  jclass cls = nullptr;
  jmethodID statusJson = nullptr;
  jmethodID identityNsec = nullptr;
  jmethodID importIdentity = nullptr;
  jmethodID copyNpub = nullptr;
  jmethodID copyNsec = nullptr;
  jmethodID walletConnect = nullptr;
  jmethodID walletDisconnect = nullptr;
  jmethodID walletRefresh = nullptr;
  jmethodID walletMakeInvoice = nullptr;
  jmethodID shopPurchase = nullptr;
  jmethodID shopClearOwnership = nullptr;
  jmethodID socialRefresh = nullptr;
  jmethodID socialSend = nullptr;
  jmethodID publishScore = nullptr;
  jmethodID lobbyDeleteRoom = nullptr;
  jmethodID lobbyRefresh = nullptr;
  jmethodID mpSetMaxAge = nullptr;
  jmethodID relaysText = nullptr;
  jmethodID setRelays = nullptr;
  jmethodID pickMusicFile = nullptr;
  jmethodID resetMusicFile = nullptr;
  jmethodID promptText = nullptr;
  jmethodID takePromptResult = nullptr;
  jmethodID setIdentityStatus = nullptr;
  jmethodID netConnect = nullptr;
  jmethodID netDisconnect = nullptr;
  jmethodID netSend = nullptr;
  jmethodID netPollFrame = nullptr;
  jmethodID mpJoin = nullptr;
  jmethodID mpLeave = nullptr;
  jmethodID mpSendChat = nullptr;
  jmethodID mpSetTeam = nullptr;
  jmethodID mpSetMic = nullptr;
  jmethodID mpToggleBet = nullptr;
  jmethodID mpHostCreate = nullptr;
  jmethodID mpHostSetBots = nullptr;
  jmethodID mpHostStart = nullptr;
  jmethodID mpHostCycleBet = nullptr;
  jmethodID mpHostSetTeam = nullptr;
  jmethodID mpHostKick = nullptr;
  jmethodID mpHostSettle = nullptr;
  jmethodID mpHostSend = nullptr;
  jmethodID mpHostPollFrame = nullptr;
  jmethodID mpHostPollEvent = nullptr;
  jmethodID mpHostDropMissing = nullptr;
  jmethodID mpReconnectGuest = nullptr;
  jmethodID setUsername = nullptr;
};
ServicesJni gSvc;

ServicesJni* servicesJni(JNIEnv* env) {
  if (gSvc.cls) return &gSvc;
  if (gSvc.tried) return nullptr;
  gSvc.tried = true;
  if (gServicesClassPreloaded) {
    gSvc.cls = gServicesClassPreloaded;
  } else {
    jclass local = env->FindClass("com/infinityedge/game/GameServices");
    if (!local) { if (env->ExceptionCheck()) env->ExceptionClear(); return nullptr; }
    gSvc.cls = static_cast<jclass>(env->NewGlobalRef(local));
    env->DeleteLocalRef(local);
  }
  auto m = [&](const char* name, const char* sig) {
    jmethodID id = env->GetStaticMethodID(gSvc.cls, name, sig);
    if (!id && env->ExceptionCheck()) env->ExceptionClear();
    return id;
  };
  gSvc.statusJson = m("statusJson", "()Ljava/lang/String;");
  gSvc.identityNsec = m("identityNsec", "()Ljava/lang/String;");
  gSvc.importIdentity = m("importIdentity", "(Ljava/lang/String;)Z");
  gSvc.copyNpub = m("copyNpub", "()Z");
  gSvc.copyNsec = m("copyNsec", "()Z");
  gSvc.walletConnect = m("walletConnect", "(Ljava/lang/String;)Z");
  gSvc.walletDisconnect = m("walletDisconnect", "()V");
  gSvc.walletRefresh = m("walletRefresh", "()V");
  gSvc.walletMakeInvoice = m("walletMakeInvoice", "(I)V");
  gSvc.shopPurchase = m("shopPurchase", "(Ljava/lang/String;)V");
  gSvc.shopClearOwnership = m("shopClearOwnership", "()V");
  gSvc.socialRefresh = m("socialRefresh", "()V");
  gSvc.socialSend = m("socialSend", "(Ljava/lang/String;Ljava/lang/String;)V");
  gSvc.publishScore = m("publishScore", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;III)V");
  gSvc.lobbyDeleteRoom = m("lobbyDeleteRoom", "(Ljava/lang/String;Ljava/lang/String;)V");
  gSvc.lobbyRefresh = m("lobbyRefresh", "()V");
  gSvc.mpSetMaxAge = m("mpSetMaxAge", "(I)V");
  gSvc.relaysText = m("relaysText", "()Ljava/lang/String;");
  gSvc.setRelays = m("setRelays", "(Ljava/lang/String;)Z");
  gSvc.pickMusicFile = m("pickMusicFile", "()V");
  gSvc.resetMusicFile = m("resetMusicFile", "()V");
  gSvc.promptText = m("promptText", "(Ljava/lang/String;Ljava/lang/String;I)V");
  gSvc.takePromptResult = m("takePromptResult", "()Ljava/lang/String;");
  gSvc.setIdentityStatus = m("setIdentityStatus", "(Ljava/lang/String;)V");
  gSvc.netConnect = m("netConnect", "(Ljava/lang/String;)V");
  gSvc.netDisconnect = m("netDisconnect", "()V");
  gSvc.netSend = m("netSend", "([B)Z");
  gSvc.netPollFrame = m("netPollFrame", "()[B");
  gSvc.mpJoin = m("mpJoin", "(Ljava/lang/String;Ljava/lang/String;)Z");
  gSvc.mpLeave = m("mpLeave", "()V");
  gSvc.mpSendChat = m("mpSendChat", "(Ljava/lang/String;)V");
  gSvc.mpSetTeam = m("mpSetTeam", "(Ljava/lang/String;)V");
  gSvc.mpSetMic = m("mpSetMic", "(Z)V");
  gSvc.mpToggleBet = m("mpToggleBet", "()V");
  gSvc.mpHostCreate = m("mpHostCreate", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;ILjava/lang/String;Ljava/lang/String;Ljava/lang/String;)Z");
  gSvc.mpHostSetBots = m("mpHostSetBots", "(Ljava/lang/String;)V");
  gSvc.mpHostStart = m("mpHostStart", "()Z");
  gSvc.mpHostCycleBet = m("mpHostCycleBet", "()V");
  gSvc.mpHostSetTeam = m("mpHostSetTeam", "(ILjava/lang/String;)V");
  gSvc.mpHostKick = m("mpHostKick", "(I)V");
  gSvc.mpHostSettle = m("mpHostSettle", "(ZZ)V");
  gSvc.mpHostSend = m("mpHostSend", "(Ljava/lang/String;[B)Z");
  gSvc.mpHostPollFrame = m("mpHostPollFrame", "()Ljava/lang/String;");
  gSvc.mpHostPollEvent = m("mpHostPollEvent", "()Ljava/lang/String;");
  gSvc.mpHostDropMissing = m("mpHostDropMissing", "()V");
  gSvc.mpReconnectGuest = m("mpReconnectGuest", "()Z");
  gSvc.setUsername = m("setUsername", "(Ljava/lang/String;)V");
  return &gSvc;
}

std::string jstr(JNIEnv* env, jstring js) {
  if (!js) return std::string();
  const char* utf = env->GetStringUTFChars(js, nullptr);
  std::string out = utf ? utf : "";
  if (utf) env->ReleaseStringUTFChars(js, utf);
  return out;
}

jstring toJstr(JNIEnv* env, const std::string& s) {
  return env->NewStringUTF(s.c_str());
}
}  // namespace

namespace ieandroid {

std::string servicesStatusJson() {
  JNIEnv* env = audioEnv();
  if (!env) return "{}";
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->statusJson) return "{}";
  jstring js = static_cast<jstring>(env->CallStaticObjectMethod(svc->cls, svc->statusJson));
  std::string out = jstr(env, js);
  if (js) env->DeleteLocalRef(js);
  if (env->ExceptionCheck()) env->ExceptionClear();
  return out;
}

std::string identityNsec() {
  JNIEnv* env = audioEnv();
  if (!env) return "";
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->identityNsec) return "";
  jstring js = static_cast<jstring>(env->CallStaticObjectMethod(svc->cls, svc->identityNsec));
  std::string out = jstr(env, js);
  if (js) env->DeleteLocalRef(js);
  if (env->ExceptionCheck()) env->ExceptionClear();
  return out;
}

bool importIdentity(const std::string& input) {
  JNIEnv* env = audioEnv();
  if (!env) return false;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->importIdentity) return false;
  jstring a = toJstr(env, input);
  jboolean ok = env->CallStaticBooleanMethod(svc->cls, svc->importIdentity, a);
  env->DeleteLocalRef(a);
  if (env->ExceptionCheck()) { env->ExceptionClear(); return false; }
  return ok == JNI_TRUE;
}

static bool callNoArgBool(jmethodID id) {
  JNIEnv* env = audioEnv();
  if (!env) return false;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !id) return false;
  jboolean ok = env->CallStaticBooleanMethod(svc->cls, id);
  if (env->ExceptionCheck()) { env->ExceptionClear(); return false; }
  return ok == JNI_TRUE;
}

bool copyNpub() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  return env && svc && svc->copyNpub && callNoArgBool(svc->copyNpub);
}
bool copyNsec() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  return env && svc && svc->copyNsec && callNoArgBool(svc->copyNsec);
}

bool walletConnect(const std::string& uri) {
  JNIEnv* env = audioEnv();
  if (!env) return false;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->walletConnect) return false;
  jstring a = toJstr(env, uri);
  jboolean ok = env->CallStaticBooleanMethod(svc->cls, svc->walletConnect, a);
  env->DeleteLocalRef(a);
  if (env->ExceptionCheck()) { env->ExceptionClear(); return false; }
  return ok == JNI_TRUE;
}

static void callVoidNoArg(jmethodID id) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !id) return;
  env->CallStaticVoidMethod(svc->cls, id);
  if (env->ExceptionCheck()) env->ExceptionClear();
}
void walletDisconnect() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  if (env && svc) callVoidNoArg(svc->walletDisconnect);
}
void walletRefresh() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  if (env && svc) callVoidNoArg(svc->walletRefresh);
}
void walletMakeInvoice(int amountSats) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->walletMakeInvoice) return;
  env->CallStaticVoidMethod(svc->cls, svc->walletMakeInvoice, static_cast<jint>(amountSats));
  if (env->ExceptionCheck()) env->ExceptionClear();
}
void socialRefresh() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  if (env && svc) callVoidNoArg(svc->socialRefresh);
}
void lobbyRefresh() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  if (env && svc) callVoidNoArg(svc->lobbyRefresh);
}
void mpSetMaxAge(int hours) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpSetMaxAge) return;
  env->CallStaticVoidMethod(svc->cls, svc->mpSetMaxAge, static_cast<jint>(hours));
  if (env->ExceptionCheck()) env->ExceptionClear();
}
std::string relaysText() {
  JNIEnv* env = audioEnv();
  if (!env) return "";
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->relaysText) return "";
  jstring js = static_cast<jstring>(env->CallStaticObjectMethod(svc->cls, svc->relaysText));
  std::string out = jstr(env, js);
  if (js) env->DeleteLocalRef(js);
  if (env->ExceptionCheck()) env->ExceptionClear();
  return out;
}
bool setRelays(const std::string& csv) {
  JNIEnv* env = audioEnv();
  if (!env) return false;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->setRelays) return false;
  jstring a = toJstr(env, csv);
  jboolean ok = env->CallStaticBooleanMethod(svc->cls, svc->setRelays, a);
  env->DeleteLocalRef(a);
  if (env->ExceptionCheck()) { env->ExceptionClear(); return false; }
  return ok == JNI_TRUE;
}
void pickMusicFile() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  if (env && svc) callVoidNoArg(svc->pickMusicFile);
}
void resetMusicFile() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  if (env && svc) callVoidNoArg(svc->resetMusicFile);
}
void shopClearOwnership() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  if (env && svc) callVoidNoArg(svc->shopClearOwnership);
}

void shopPurchase(const std::string& itemId) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->shopPurchase) return;
  jstring a = toJstr(env, itemId);
  env->CallStaticVoidMethod(svc->cls, svc->shopPurchase, a);
  env->DeleteLocalRef(a);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void socialSend(const std::string& to, const std::string& body) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->socialSend) return;
  jstring a = toJstr(env, to);
  jstring b = toJstr(env, body);
  env->CallStaticVoidMethod(svc->cls, svc->socialSend, a, b);
  env->DeleteLocalRef(a); env->DeleteLocalRef(b);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void publishScore(const std::string& type, const std::string& save, const std::string& name,
                  int points, int timeMs, int score) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->publishScore) return;
  jstring a = toJstr(env, type);
  jstring b = toJstr(env, save);
  jstring c = toJstr(env, name);
  env->CallStaticVoidMethod(svc->cls, svc->publishScore, a, b, c,
                            static_cast<jint>(points), static_cast<jint>(timeMs), static_cast<jint>(score));
  env->DeleteLocalRef(a); env->DeleteLocalRef(b); env->DeleteLocalRef(c);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void lobbyDeleteRoom(const std::string& hostPubkey, const std::string& id) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->lobbyDeleteRoom) return;
  jstring a = toJstr(env, hostPubkey);
  jstring b = toJstr(env, id);
  env->CallStaticVoidMethod(svc->cls, svc->lobbyDeleteRoom, a, b);
  env->DeleteLocalRef(a); env->DeleteLocalRef(b);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void promptText(const std::string& title, const std::string& initial, int maxLength) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->promptText) return;
  jstring a = toJstr(env, title);
  jstring b = toJstr(env, initial);
  env->CallStaticVoidMethod(svc->cls, svc->promptText, a, b, static_cast<jint>(maxLength));
  env->DeleteLocalRef(a); env->DeleteLocalRef(b);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

bool takePromptResult(std::string* out) {
  JNIEnv* env = audioEnv();
  if (!env) return false;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->takePromptResult) return false;
  jstring js = static_cast<jstring>(env->CallStaticObjectMethod(svc->cls, svc->takePromptResult));
  if (env->ExceptionCheck()) { env->ExceptionClear(); if (js) env->DeleteLocalRef(js); return false; }
  if (!js) return false;
  if (out) *out = jstr(env, js);
  env->DeleteLocalRef(js);
  return true;
}

void setIdentityStatus(const std::string& text) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->setIdentityStatus) return;
  jstring a = toJstr(env, text);
  env->CallStaticVoidMethod(svc->cls, svc->setIdentityStatus, a);
  env->DeleteLocalRef(a);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void netConnect(const std::string& url) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->netConnect) return;
  jstring a = toJstr(env, url);
  env->CallStaticVoidMethod(svc->cls, svc->netConnect, a);
  env->DeleteLocalRef(a);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void netDisconnect() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  if (env && svc) callVoidNoArg(svc->netDisconnect);
}

bool netSend(const std::vector<uint8_t>& bytes) {
  JNIEnv* env = audioEnv();
  if (!env || bytes.empty()) return false;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->netSend) return false;
  jbyteArray arr = env->NewByteArray(static_cast<jsize>(bytes.size()));
  if (!arr) return false;
  env->SetByteArrayRegion(arr, 0, static_cast<jsize>(bytes.size()),
                          reinterpret_cast<const jbyte*>(bytes.data()));
  jboolean ok = env->CallStaticBooleanMethod(svc->cls, svc->netSend, arr);
  env->DeleteLocalRef(arr);
  if (env->ExceptionCheck()) { env->ExceptionClear(); return false; }
  return ok == JNI_TRUE;
}

bool netPollFrame(std::vector<uint8_t>* out) {
  JNIEnv* env = audioEnv();
  if (!env) return false;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->netPollFrame) return false;
  jbyteArray arr = static_cast<jbyteArray>(env->CallStaticObjectMethod(svc->cls, svc->netPollFrame));
  if (env->ExceptionCheck()) { env->ExceptionClear(); if (arr) env->DeleteLocalRef(arr); return false; }
  if (!arr) return false;
  const jsize n = env->GetArrayLength(arr);
  if (out) {
    out->resize(static_cast<size_t>(n));
    if (n > 0) env->GetByteArrayRegion(arr, 0, n, reinterpret_cast<jbyte*>(out->data()));
  }
  env->DeleteLocalRef(arr);
  return true;
}

bool mpJoin(const std::string& roomKey, const std::string& password) {
  JNIEnv* env = audioEnv();
  if (!env) return false;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpJoin) return false;
  jstring a = toJstr(env, roomKey);
  jstring b = toJstr(env, password);
  jboolean ok = env->CallStaticBooleanMethod(svc->cls, svc->mpJoin, a, b);
  env->DeleteLocalRef(a); env->DeleteLocalRef(b);
  if (env->ExceptionCheck()) { env->ExceptionClear(); return false; }
  return ok == JNI_TRUE;
}

void mpLeave() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  if (env && svc) callVoidNoArg(svc->mpLeave);
}

void mpSendChat(const std::string& text) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpSendChat) return;
  jstring a = toJstr(env, text);
  env->CallStaticVoidMethod(svc->cls, svc->mpSendChat, a);
  env->DeleteLocalRef(a);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void mpSetTeam(const std::string& team) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpSetTeam) return;
  jstring a = toJstr(env, team);
  env->CallStaticVoidMethod(svc->cls, svc->mpSetTeam, a);
  env->DeleteLocalRef(a);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void mpSetMic(bool on) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpSetMic) return;
  env->CallStaticVoidMethod(svc->cls, svc->mpSetMic, static_cast<jboolean>(on));
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void mpToggleBet() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  if (env && svc) callVoidNoArg(svc->mpToggleBet);
}

bool mpHostCreate(const std::string& level, const std::string& title, const std::string& type,
                  int maxPlayers, const std::string& password, const std::string& teamsCsv,
                  const std::string& botsJson) {
  JNIEnv* env = audioEnv();
  if (!env) return false;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpHostCreate) return false;
  jstring a = toJstr(env, level), b = toJstr(env, title), c = toJstr(env, type);
  jstring d = toJstr(env, password), e = toJstr(env, teamsCsv), f = toJstr(env, botsJson);
  jboolean ok = env->CallStaticBooleanMethod(svc->cls, svc->mpHostCreate, a, b, c,
                                             static_cast<jint>(maxPlayers), d, e, f);
  env->DeleteLocalRef(a); env->DeleteLocalRef(b); env->DeleteLocalRef(c);
  env->DeleteLocalRef(d); env->DeleteLocalRef(e); env->DeleteLocalRef(f);
  if (env->ExceptionCheck()) { env->ExceptionClear(); return false; }
  return ok == JNI_TRUE;
}

void mpHostSetBots(const std::string& json) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpHostSetBots) return;
  jstring a = toJstr(env, json);
  env->CallStaticVoidMethod(svc->cls, svc->mpHostSetBots, a);
  env->DeleteLocalRef(a);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

bool mpHostStart() {
  JNIEnv* env = audioEnv();
  if (!env) return false;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpHostStart) return false;
  jboolean ok = env->CallStaticBooleanMethod(svc->cls, svc->mpHostStart);
  if (env->ExceptionCheck()) { env->ExceptionClear(); return false; }
  return ok == JNI_TRUE;
}

void mpHostCycleBet() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  if (env && svc) callVoidNoArg(svc->mpHostCycleBet);
}

void mpHostSetTeam(int index, const std::string& team) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpHostSetTeam) return;
  jstring a = toJstr(env, team);
  env->CallStaticVoidMethod(svc->cls, svc->mpHostSetTeam, static_cast<jint>(index), a);
  env->DeleteLocalRef(a);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void mpHostKick(int index) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpHostKick) return;
  env->CallStaticVoidMethod(svc->cls, svc->mpHostKick, static_cast<jint>(index));
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void mpHostSettle(bool won, bool draw) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpHostSettle) return;
  env->CallStaticVoidMethod(svc->cls, svc->mpHostSettle,
                            static_cast<jboolean>(won), static_cast<jboolean>(draw));
  if (env->ExceptionCheck()) env->ExceptionClear();
}

bool mpHostSend(const std::string& pubkey, const std::vector<uint8_t>& bytes) {
  JNIEnv* env = audioEnv();
  if (!env || bytes.empty()) return false;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpHostSend) return false;
  jstring a = toJstr(env, pubkey);
  jbyteArray arr = env->NewByteArray(static_cast<jsize>(bytes.size()));
  if (!arr) { env->DeleteLocalRef(a); return false; }
  env->SetByteArrayRegion(arr, 0, static_cast<jsize>(bytes.size()),
                          reinterpret_cast<const jbyte*>(bytes.data()));
  jboolean ok = env->CallStaticBooleanMethod(svc->cls, svc->mpHostSend, a, arr);
  env->DeleteLocalRef(a); env->DeleteLocalRef(arr);
  if (env->ExceptionCheck()) { env->ExceptionClear(); return false; }
  return ok == JNI_TRUE;
}

bool mpHostPollFrame(std::string* outJson) {
  JNIEnv* env = audioEnv();
  if (!env) return false;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpHostPollFrame) return false;
  jstring js = static_cast<jstring>(env->CallStaticObjectMethod(svc->cls, svc->mpHostPollFrame));
  if (env->ExceptionCheck()) { env->ExceptionClear(); if (js) env->DeleteLocalRef(js); return false; }
  if (!js) return false;
  if (outJson) *outJson = jstr(env, js);
  env->DeleteLocalRef(js);
  return true;
}

bool mpHostPollEvent(std::string* outJson) {
  JNIEnv* env = audioEnv();
  if (!env) return false;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->mpHostPollEvent) return false;
  jstring js = static_cast<jstring>(env->CallStaticObjectMethod(svc->cls, svc->mpHostPollEvent));
  if (env->ExceptionCheck()) { env->ExceptionClear(); if (js) env->DeleteLocalRef(js); return false; }
  if (!js) return false;
  if (outJson) *outJson = jstr(env, js);
  env->DeleteLocalRef(js);
  return true;
}

void mpHostDropMissing() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  if (env && svc) callVoidNoArg(svc->mpHostDropMissing);
}

bool mpReconnectGuest() {
  JNIEnv* env = audioEnv(); ServicesJni* svc = servicesJni(env);
  if (!env || !svc || !svc->mpReconnectGuest) return false;
  jboolean ok = env->CallStaticBooleanMethod(svc->cls, svc->mpReconnectGuest);
  if (env->ExceptionCheck()) { env->ExceptionClear(); return false; }
  return ok == JNI_TRUE;
}

void setUsername(const std::string& name) {
  JNIEnv* env = audioEnv();
  if (!env) return;
  ServicesJni* svc = servicesJni(env);
  if (!svc || !svc->setUsername) return;
  jstring a = toJstr(env, name);
  env->CallStaticVoidMethod(svc->cls, svc->setUsername, a);
  env->DeleteLocalRef(a);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

}  // namespace ieandroid

extern "C" JNIEXPORT void JNICALL
Java_com_infinityedge_game_MainActivity_nativeSetGamepad(JNIEnv*, jobject,
    jfloat lx, jfloat ly, jfloat rx, jfloat ry, jfloat rt, jint buttons, jfloat hatX, jfloat hatY) {
  if (gHost) gHost->setGamepadState(lx, ly, rx, ry, rt, buttons, hatX, hatY);
}

extern "C" JNIEXPORT void JNICALL
Java_com_infinityedge_game_MainActivity_nativeSetOrientation(JNIEnv*, jobject,
    jfloat yaw, jfloat pitch, jfloat roll, jboolean tracking) {
  if (gHost) gHost->setOrientation(yaw, pitch, roll, tracking != JNI_FALSE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_infinityedge_game_MainActivity_nativeSetThermalStatus(JNIEnv*, jobject, jint status) {
  if (gHost) gHost->setThermalStatus(static_cast<int>(status));
}

extern "C" JNIEXPORT void JNICALL
Java_com_infinityedge_game_MainActivity_nativeTrimMemory(JNIEnv*, jobject, jint level) {
  if (gHost) gHost->requestMemoryTrim(static_cast<int>(level));
}

extern "C" JNIEXPORT void JNICALL
Java_com_infinityedge_game_MainActivity_nativePointerHover(JNIEnv*, jobject, jfloat x, jfloat y) {
  if (gHost) gHost->onPointerEvent(static_cast<float>(x), static_cast<float>(y), 3);
}

extern "C" void android_main(struct android_app* app) {
  app->onAppCmd = onAppCmd;
  gHost = std::make_unique<EngineHost>();
  if (app->activity && app->activity->internalDataPath)
    gHost->setDataDir(app->activity->internalDataPath);
  gTouch.clearPointers(gHost->mutableInput());
  std::string err;
  // The renderer initializes device/model assets without a window; the
  // swapchain/pipelines are created when APP_CMD_INIT_WINDOW arrives.
  if (!gHost->init(app->activity->assetManager, nullptr, &err)) {
    LOGE("EngineHost init failed: %s", err.c_str());
  } else {
    gDeviceInfo = gHost->deviceInfo;
  }

  double last = nowSeconds();
  double nextFrame = last;
  PerformanceHintSession adpf;
  bool adpfTried = false;
  while (!app->destroyRequested) {
    int events = 0;
    android_poll_source* source = nullptr;
    while (ALooper_pollOnce(0, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0) {
      if (source) source->process(app, source);
      if (app->destroyRequested) break;
    }
    if (app->destroyRequested) break;
    gStereoVr = gHost && gHost->isStereoVr();
    drainInput(app, gHost.get());

    if (gHost && gHost->promptOpen()) {
      gHost->pollDialogs();
      usleep(20000);
      continue;
    }

    const double now = nowSeconds();
    if (gHost->hasWindow()) {
      if (now >= nextFrame) {
        float dt = static_cast<float>(now - last);
        last = now;
        if (dt > 0.1f) dt = 0.1f;
        const double workStart = nowSeconds();
        gHost->renderIfReady(dt);
        const double workEnd = nowSeconds();
        if (!adpfTried) {
          adpfTried = true;
          adpf.init(static_cast<int32_t>(syscall(__NR_gettid)),
                    static_cast<int64_t>(gHost->targetFrameInterval() * 1.0e9));
        }
        if (adpf.active()) {
          adpf.updateTargetNs(static_cast<int64_t>(gHost->targetFrameInterval() * 1.0e9));
          adpf.setPowerEfficiency(gHost->thermalStatus() >= 2);
          adpf.reportActualNs(static_cast<int64_t>((workEnd - workStart) * 1.0e9));
        }
        nextFrame = now + (gHost ? gHost->targetFrameInterval() : (1.0 / 60.0));
      } else {
        usleep(1000);
      }
    } else {
      // Keep pointer/keyboard handling alive while backgrounded; no rendering.
      usleep(8000);
    }
  }
  adpf.close();
  if (gHost) gHost->shutdown();
  gHost.reset();
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_infinityedge_game_SettingsActivity_nativeDeviceInfo(JNIEnv* env, jobject /*thiz*/) {
  std::string info = queryVulkanInfo();
  info += "\nEngine: shared C++17 ie::core + Vulkan renderer\n";
  info += "Game data: shared/assets + shared/config\n";
  return env->NewStringUTF(info.c_str());
}
