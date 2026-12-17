#include <android/log.h>
#include <android/input.h>
#include <android/keycodes.h>
#include <jni.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>

#include "engine_host.h"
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
  float logicalH() const { return 1280.0f * screenH / std::max(1.0f, screenW); }

  void toLogical(float x, float y, float* lx, float* ly) const {
    *lx = x * logicalW() / std::max(1.0f, screenW);
    *ly = y * logicalH() / std::max(1.0f, screenH);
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
        gTouch.pointers[id] = pos;
      }
      recomputeHostInput(host);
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
      gTouch.pointers.erase(id);
      if (id == gTouch.stickId) gTouch.stickId = -1;
      recomputeHostInput(host);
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
jclass gAudioClass = nullptr;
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

extern "C" JNIEXPORT void JNICALL
Java_com_infinityedge_game_MainActivity_nativeInitAudio(JNIEnv* env, jobject /*thiz*/) {
  env->GetJavaVM(&gAudioVm);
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
  const double targetFrame = 1.0 / 60.0;
  while (!app->destroyRequested) {
    int events = 0;
    android_poll_source* source = nullptr;
    while (ALooper_pollOnce(0, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0) {
      if (source) source->process(app, source);
      if (app->destroyRequested) break;
    }
    if (app->destroyRequested) break;
    drainInput(app, gHost.get());

    const double now = nowSeconds();
    if (gHost->hasWindow()) {
      if (now >= nextFrame) {
        float dt = static_cast<float>(now - last);
        last = now;
        if (dt > 0.1f) dt = 0.1f;
        gHost->renderIfReady(dt);
        nextFrame = now + targetFrame;
      } else {
        usleep(1000);
      }
    } else {
      // Keep pointer/keyboard handling alive while backgrounded; no rendering.
      usleep(8000);
    }
  }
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
