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
#include <string>

#include "engine_host.h"
#include "game-activity/GameActivityEvents.h"
#include "game-activity/native_app_glue/android_native_app_glue.h"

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
  std::map<int32_t, std::pair<float, float>> pointers;
  int32_t stickId = -1;
  float stickOriginX = 0;
  float stickOriginY = 0;
  int32_t fireId = -1;
  int32_t homingId = -1;
  int32_t nitroId = -1;
  float screenW = 1280.0f;
  float screenH = 720.0f;

  void clearAll(ie::InputState& in) {
    pointers.clear();
    stickId = fireId = homingId = nitroId = -1;
    in.steerX = in.steerY = 0;
    in.fire = in.homing = in.nitro = false;
  }
} gTouch;

std::map<int32_t, bool> gKeys;

void updateKeyInput(ie::InputState& in, int32_t keyCode, bool down) {
  gKeys[keyCode] = down;
  float sx = 0, sy = 0;
  if (gKeys[AKEYCODE_A] || gKeys[AKEYCODE_DPAD_LEFT]) sx -= 1;
  if (gKeys[AKEYCODE_D] || gKeys[AKEYCODE_DPAD_RIGHT]) sx += 1;
  if (gKeys[AKEYCODE_W] || gKeys[AKEYCODE_DPAD_UP]) sy += 1;
  if (gKeys[AKEYCODE_S] || gKeys[AKEYCODE_DPAD_DOWN]) sy -= 1;
  if (gTouch.stickId < 0) {
    in.steerX = sx;
    in.steerY = sy;
  }
  in.fire = gKeys[AKEYCODE_SPACE] || gTouch.fireId >= 0;
  in.homing = gKeys[AKEYCODE_E] || gTouch.homingId >= 0;
  in.nitro = gKeys[AKEYCODE_Q] || gTouch.nitroId >= 0;
  in.pause = gKeys[AKEYCODE_ESCAPE];
}

void handleTouch(EngineHost* host, const GameActivityMotionEvent& ev) {
  if (!host) return;
  ie::InputState& in = host->mutableInput();
  const float w = gTouch.screenW > 1 ? gTouch.screenW : 1280.0f;
  const float h = gTouch.screenH > 1 ? gTouch.screenH : 720.0f;
  const int32_t action = ev.action & AMOTION_EVENT_ACTION_MASK;
  auto pointerAt = [&](uint32_t idx) -> std::pair<int32_t, std::pair<float, float>> {
    if (idx >= ev.pointerCount) return {-1, {0, 0}};
    const auto& p = ev.pointers[idx];
    return {p.id, {GameActivityPointerAxes_getX(&p), GameActivityPointerAxes_getY(&p)}};
  };
  auto stickVector = [&]() {
    if (gTouch.stickId < 0) {
      in.steerX = 0;
      in.steerY = 0;
      return;
    }
    auto it = gTouch.pointers.find(gTouch.stickId);
    if (it == gTouch.pointers.end()) return;
    const float dx = it->second.first - gTouch.stickOriginX;
    const float dy = it->second.second - gTouch.stickOriginY;
    const float radius = std::min(w, h) * 0.16f;
    float vx = std::clamp(dx / radius, -1.0f, 1.0f);
    float vy = std::clamp(-dy / radius, -1.0f, 1.0f);
    auto dead = [](float v) {
      if (std::fabs(v) < 0.1f) return 0.0f;
      return v < 0 ? (v + 0.1f) * 1.1111f : (v - 0.1f) * 1.1111f;
    };
    in.steerX = dead(vx);
    in.steerY = dead(vy);
  };
  switch (action) {
    case AMOTION_EVENT_ACTION_DOWN:
    case AMOTION_EVENT_ACTION_POINTER_DOWN: {
      uint32_t idx = 0;
      if (action == AMOTION_EVENT_ACTION_POINTER_DOWN) {
        idx = static_cast<uint32_t>(ev.action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
              AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
      }
      auto [id, pos] = pointerAt(idx);
      if (id < 0) break;
      gTouch.pointers[id] = pos;
      if (pos.first < w * 0.45f && gTouch.stickId < 0) {
        gTouch.stickId = id;
        gTouch.stickOriginX = pos.first;
        gTouch.stickOriginY = pos.second;
      } else {
        // Right-hand action zones (vertical thirds of the right area).
        const float ny = pos.second / h;
        if (ny > 0.58f) gTouch.fireId = id;
        else if (ny > 0.30f) gTouch.homingId = id;
        else gTouch.nitroId = id;
      }
      stickVector();
      in.fire = gTouch.fireId >= 0 || gKeys[AKEYCODE_SPACE];
      in.homing = gTouch.homingId >= 0 || gKeys[AKEYCODE_E];
      in.nitro = gTouch.nitroId >= 0 || gKeys[AKEYCODE_Q];
      break;
    }
    case AMOTION_EVENT_ACTION_MOVE: {
      for (uint32_t i = 0; i < ev.pointerCount; ++i) {
        auto [id, pos] = pointerAt(i);
        if (id >= 0) gTouch.pointers[id] = pos;
      }
      stickVector();
      break;
    }
    case AMOTION_EVENT_ACTION_UP:
    case AMOTION_EVENT_ACTION_POINTER_UP: {
      uint32_t idx = 0;
      if (action == AMOTION_EVENT_ACTION_POINTER_UP) {
        idx = static_cast<uint32_t>(ev.action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
              AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
      }
      auto [id, pos] = pointerAt(idx);
      if (id < 0) break;
      gTouch.pointers.erase(id);
      if (id == gTouch.stickId) {
        gTouch.stickId = -1;
        in.steerX = 0;
        in.steerY = 0;
      }
      if (id == gTouch.fireId) gTouch.fireId = -1;
      if (id == gTouch.homingId) gTouch.homingId = -1;
      if (id == gTouch.nitroId) gTouch.nitroId = -1;
      in.fire = gTouch.fireId >= 0 || gKeys[AKEYCODE_SPACE];
      in.homing = gTouch.homingId >= 0 || gKeys[AKEYCODE_E];
      in.nitro = gTouch.nitroId >= 0 || gKeys[AKEYCODE_Q];
      break;
    }
    case AMOTION_EVENT_ACTION_CANCEL:
      gTouch.clearAll(in);
      break;
    default:
      break;
  }
}

void handleKey(EngineHost* host, const GameActivityKeyEvent& ev) {
  if (!host) return;
  ie::InputState& in = host->mutableInput();
  const bool down = ev.action == AKEY_EVENT_ACTION_DOWN;
  if (ev.action != AKEY_EVENT_ACTION_DOWN && ev.action != AKEY_EVENT_ACTION_UP) return;
  updateKeyInput(in, ev.keyCode, down);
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
      gTouch.clearAll(host->mutableInput());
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
      ie::InputState neutral{};
      neutral.throttle = 1.0f;
      host->setInput(neutral);
      gTouch.clearAll(host->mutableInput());
      break;
    }
    case APP_CMD_RESUME:
    case APP_CMD_GAINED_FOCUS:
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

extern "C" void android_main(struct android_app* app) {
  app->onAppCmd = onAppCmd;
  gHost = std::make_unique<EngineHost>();
  gTouch.clearAll(gHost->mutableInput());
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
