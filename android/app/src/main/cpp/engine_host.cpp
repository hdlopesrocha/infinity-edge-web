#include "engine_host.h"

#include <android/log.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <ctime>
#include <cstdio>

#include "ie/config_loader.hpp"
#include "stb_easy_font.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "InfinityEdge", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "InfinityEdge", __VA_ARGS__)

namespace {

constexpr float kPi = 3.14159265358979323846f;

double now() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

void mat4Multiply(float out[16], const float a[16], const float b[16]) {
  float tmp[16];
  for (int c = 0; c < 4; ++c) {
    for (int r = 0; r < 4; ++r) {
      tmp[c * 4 + r] = a[0 * 4 + r] * b[c * 4 + 0] + a[1 * 4 + r] * b[c * 4 + 1] +
                       a[2 * 4 + r] * b[c * 4 + 2] + a[3 * 4 + r] * b[c * 4 + 3];
    }
  }
  std::memcpy(out, tmp, sizeof(tmp));
}

void mat4LookAt(float out[16], const float eye[3], const float center[3], const float up[3]) {
  auto norm = [](float v[3]) {
    const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1e-8f) { v[0] /= l; v[1] /= l; v[2] /= l; }
  };
  auto cross = [](const float a[3], const float b[3], float o[3]) {
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
  };
  auto dot = [](const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
  float f[3] = {center[0] - eye[0], center[1] - eye[1], center[2] - eye[2]};
  norm(f);
  float s[3];
  cross(f, up, s);
  norm(s);
  float u[3];
  cross(s, f, u);
  std::memset(out, 0, sizeof(float) * 16);
  out[0] = s[0]; out[1] = u[0]; out[2] = -f[0]; out[3] = 0;
  out[4] = s[1]; out[5] = u[1]; out[6] = -f[1]; out[7] = 0;
  out[8] = s[2]; out[9] = u[2]; out[10] = -f[2]; out[11] = 0;
  out[12] = -dot(s, eye);
  out[13] = -dot(u, eye);
  out[14] = dot(f, eye);
  out[15] = 1;
}

void mat4PerspectiveVulkan(float out[16], float fovy, float aspect, float nearZ, float farZ) {
  std::memset(out, 0, sizeof(float) * 16);
  const float f = 1.0f / std::tan(fovy * 0.5f);
  out[0] = f / aspect;
  // Vulkan clip space has Y down; negate the Y projection (Y-flip).
  out[5] = -f;
  out[10] = farZ / (nearZ - farZ);
  out[11] = -1.0f;
  out[14] = nearZ * farZ / (nearZ - farZ);
}

void composeObjectMatrix(float out[16], const ie::Vec3& pos, const ie::Quat& q, float scale) {
  const float x = q.x, y = q.y, z = q.z, w = q.w;
  const float x2 = x + x, y2 = y + y, z2 = z + z;
  const float xx = x * x2, xy = x * y2, xz = x * z2;
  const float yy = y * y2, yz = y * z2, zz = z * z2;
  const float wx = w * x2, wy = w * y2, wz = w * z2;
  const float sx = scale, sy = scale, sz = scale;
  out[0] = (1 - (yy + zz)) * sx;
  out[1] = (xy + wz) * sx;
  out[2] = (xz - wy) * sx;
  out[3] = 0;
  out[4] = (xy - wz) * sy;
  out[5] = (1 - (xx + zz)) * sy;
  out[6] = (yz + wx) * sy;
  out[7] = 0;
  out[8] = (xz + wy) * sz;
  out[9] = (yz - wx) * sz;
  out[10] = (1 - (xx + yy)) * sz;
  out[11] = 0;
  out[12] = pos.x;
  out[13] = pos.y;
  out[14] = pos.z;
  out[15] = 1;
}

struct Frustum {
  float planes[6][4];
};

void extractFrustum(const float m[16], Frustum* f) {
  auto row = [&](int r) {
    return std::array<float, 4>{m[0 * 4 + r], m[1 * 4 + r], m[2 * 4 + r], m[3 * 4 + r]};
  };
  const auto r0 = row(0), r1 = row(1), r2 = row(2), r3 = row(3);
  auto setPlane = [&](int i, float a, float b, float c, float d) {
    const float l = std::sqrt(a * a + b * b + c * c);
    const float inv = l > 1e-8f ? 1.0f / l : 1.0f;
    f->planes[i][0] = a * inv;
    f->planes[i][1] = b * inv;
    f->planes[i][2] = c * inv;
    f->planes[i][3] = d * inv;
  };
  setPlane(0, r3[0] - r0[0], r3[1] - r0[1], r3[2] - r0[2], r3[3] - r0[3]);  // right
  setPlane(1, r3[0] + r0[0], r3[1] + r0[1], r3[2] + r0[2], r3[3] + r0[3]);  // left
  setPlane(2, r3[0] + r1[0], r3[1] + r1[1], r3[2] + r1[2], r3[3] + r1[3]);  // bottom
  setPlane(3, r3[0] - r1[0], r3[1] - r1[1], r3[2] - r1[2], r3[3] - r1[3]);  // top
  setPlane(4, r3[0] - r2[0], r3[1] - r2[1], r3[2] - r2[2], r3[3] - r2[3]);  // far
  setPlane(5, r3[0] + r2[0], r3[1] + r2[1], r3[2] + r2[2], r3[3] + r2[3]);  // near
}

bool sphereVisible(const Frustum& f, float x, float y, float z, float r) {
  for (int i = 0; i < 6; ++i) {
    if (f.planes[i][0] * x + f.planes[i][1] * y + f.planes[i][2] * z + f.planes[i][3] < -r) return false;
  }
  return true;
}

std::string systemProp(const char* name) {
  char buf[PROP_VALUE_MAX] = {0};
  const int len = __system_property_get(name, buf);
  return len > 0 ? std::string(buf, static_cast<size_t>(len)) : std::string();
}

}  // namespace

EngineHost::EngineHost() : assets_(nullptr) {}
EngineHost::~EngineHost() { shutdown(); }

bool EngineHost::init(AAssetManager* mgr, ANativeWindow* window, std::string* err) {
  assets_ = AssetLoader(mgr);
  // load config JSON (shared/config, packaged as root config/...)
  std::string graphicsText;
  if (assets_.readText("config/graphics.json", &graphicsText)) {
    try {
      ie::Json g = ie::Json::parse(graphicsText);
      const ie::Json& sky = g["skyHsb"]["Sky1"];
      if (sky.isArray() && sky.items().size() == 3) {
        skyHsb_[0] = static_cast<float>(sky.items()[0].asNumber(0));
        skyHsb_[1] = static_cast<float>(sky.items()[1].asNumber(1));
        skyHsb_[2] = static_cast<float>(sky.items()[2].asNumber(1));
      }
      renderDistance_ = static_cast<float>(g["renderDefaults"]["distance"].asNumber(192));
      detail_ = g["renderDefaults"]["detail"].asInt(2);
    } catch (const std::exception& e) {
      LOGE("graphics config parse: %s", e.what());
    }
  }
  std::string gameplayText;
  if (assets_.readText("config/gameplay.json", &gameplayText)) {
    try {
      ie::Json g = ie::Json::parse(gameplayText);
      seed_ = static_cast<uint32_t>(g["defaultSeed"].asInt(123456789));
    } catch (const std::exception&) {
    }
  }

  // Shared simulation model table + levels, read directly from APK assets.
  std::string simText;
  if (!assets_.readText("assets/models/SIM.json", &simText)) {
    if (err) *err = "missing assets/models/SIM.json";
    return false;
  }
  if (!models_.loadFromText(simText, err)) return false;
  ie::LevelTable::Reader levelReader = [this](const std::string& file, std::string* out) {
    return assets_.readText("assets/levels/" + file, out);
  };
  if (!levels_.loadFromReader(levelReader, err)) return false;

  if (!renderer_.init(window, &assets_, err)) return false;
  deviceInfo = renderer_.deviceInfo();

  // Device capability-driven quality profile (shared/config/device-profiles.json).
  std::string profilesText;
  if (assets_.readText("config/device-profiles.json", &profilesText)) {
    std::vector<ie::rhi::QualityProfile> profiles;
    std::string perr;
    if (ie::loadDeviceProfiles(profilesText, &profiles, &perr)) {
      profile_ = ie::selectQualityProfile(profiles, renderer_.capabilities(), 16.0f);
      LOGI("quality profile: %s (renderScale %.2f, fps %d)", profile_.name.c_str(), profile_.renderScale,
           profile_.targetFps);
    } else {
      LOGE("device profiles: %s", perr.c_str());
    }
  }

  // Preload every renderable model used by the simulation model table + sky.
  for (const std::string& alias : models_.aliases()) {
    const ie::ModelData* md = models_.get(alias);
    if (!md) continue;
    if (!renderer_.hasModel(md->name)) {
      std::string merr;
      if (!renderer_.preloadModel(md->name, &merr)) {
        LOGI("model %s not loaded: %s", md->name.c_str(), merr.c_str());
      }
    }
  }
  if (!renderer_.hasModel("Sky1")) renderer_.preloadModel("Sky1", nullptr);

  std::string prop = systemProp("debug.ie.level");
  levelKey_ = prop.empty() ? "ctf-easy" : prop;
  if (!levels_.get(levelKey_)) levelKey_ = "tt-easy-01";
  input_.throttle = 1.0f;
  startLevel(levelKey_);
  hudImage_.width = 1024;
  hudImage_.height = 64;
  hudImage_.rgba.assign(1024 * 64 * 4, 0);
  drawHudTexture();
  renderer_.setHudImage(hudImage_);
  initialized_ = true;
  LOGI("engine host ready: level=%s, models=%zu", levelKey_.c_str(), models_.aliases().size());
  return true;
}

void EngineHost::startLevel(const std::string& key) {
  const ie::Level* level = levels_.get(key);
  if (!level) return;
  levelKey_ = key;
  levelTitle_ = level->name;
  game_ = std::make_unique<ie::Game>(&models_, seed_);
  game_->playerDistance = renderDistance_;
  game_->axisX = false;
  game_->axisY = false;
  if (!game_->create(*level)) {
    LOGE("Game::create failed for %s", key.c_str());
    game_.reset();
    return;
  }
  if (!game_->selected) {
    for (ie::Abstract3D* o : game_->map.live) {
      if (auto* s = dynamic_cast<ie::SpaceShip*>(o)) {
        game_->selected = s;
        break;
      }
    }
  }
  accumulator_ = 0.0;
}

void EngineHost::shutdown() {
  renderer_.shutdown();
  game_.reset();
  initialized_ = false;
}

void EngineHost::setWindow(ANativeWindow* window) {
  if (!window) {
    loseWindow();
    return;
  }
  if (!initialized_ || !renderer_.deviceReady()) {
    LOGE("setWindow ignored: engine host is not initialized");
    return;
  }
  if (renderer_.hasWindow()) {
    renderer_.loseWindow();
  }
  std::string err;
  if (!renderer_.setWindow(window, &err)) {
    LOGE("renderer setWindow failed: %s", err.c_str());
  }
}

void EngineHost::loseWindow() {
  renderer_.loseWindow();
}

void EngineHost::tick(float dtSeconds) {
  if (!game_) return;
  if (dtSeconds < 0) dtSeconds = 0;
  if (dtSeconds > 0.1f) dtSeconds = 0.1f;
  game_->input.stickX = input_.steerX;
  game_->input.stickY = input_.steerY;
  game_->input.throttle = input_.throttle;
  game_->input.fire = input_.fire;
  game_->input.homing = input_.homing;
  game_->input.nitro = input_.nitro;
  game_->axisX = input_.axisX;
  game_->axisY = input_.axisY;
  accumulator_ += dtSeconds;
  const double step = 1.0 / 30.0;
  int steps = 0;
  while (accumulator_ >= step && steps < 4) {
    game_->update(static_cast<float>(step * 1000.0));
    accumulator_ -= step;
    ++steps;
  }
  // Events are consumed by the audio adapter in Phase 5; clear to bound memory.
  game_->sfx.clear();
  game_->voices.clear();
  game_->explosions.clear();
}

void EngineHost::computeCamera(RenderCamera* cam, uint32_t w, uint32_t h) {
  float pos[3], center[3], up[3];
  if (game_ && game_->selected && game_->selected->active) {
    const ie::SpaceObject* o = game_->selected;
    // Camera.lookAtObject with neutral stick: local pitch bias pi/16.
    const ie::Quat local = ie::ypr(0.0f, kPi / 16.0f, 0.0f);
    const ie::Quat q = ie::qmul(o->rot, local);
    const ie::Vec3 dir = ie::dirFromQuat(q);
    pos[0] = o->pos.x - dir.x * 6.0f;
    pos[1] = o->pos.y - dir.y * 6.0f;
    pos[2] = o->pos.z - dir.z * 6.0f;
    center[0] = o->pos.x + o->dir.x * renderDistance_;
    center[1] = o->pos.y + o->dir.y * renderDistance_;
    center[2] = o->pos.z + o->dir.z * renderDistance_;
    // side = normalize(cross(dir, objDir)); up = normalize(cross(side, dir))
    float s[3] = {dir.y * o->dir.z - dir.z * o->dir.y,
                  dir.z * o->dir.x - dir.x * o->dir.z,
                  dir.x * o->dir.y - dir.y * o->dir.x};
    float sl = std::sqrt(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
    if (sl < 1e-6f) { s[0] = 1; s[1] = 0; s[2] = 0; sl = 1; }
    s[0] /= sl; s[1] /= sl; s[2] /= sl;
    float u[3] = {s[1] * dir.z - s[2] * dir.y,
                  s[2] * dir.x - s[0] * dir.z,
                  s[0] * dir.y - s[1] * dir.x};
    float ul = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
    if (ul < 1e-6f) { u[0] = 0; u[1] = 1; u[2] = 0; ul = 1; }
    u[0] /= ul; u[1] /= ul; u[2] /= ul;
    const float d = u[0] * o->side.x + u[1] * o->side.y + u[2] * o->side.z;
    up[0] = u[0] - 2.0f * d * o->side.x;
    up[1] = u[1] - 2.0f * d * o->side.y;
    up[2] = u[2] - 2.0f * d * o->side.z;
    const float upl = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
    if (upl > 1e-6f) { up[0] /= upl; up[1] /= upl; up[2] /= upl; }
  } else {
    pos[0] = 0; pos[1] = 30; pos[2] = -60;
    center[0] = 0; center[1] = 0; center[2] = 0;
    up[0] = 0; up[1] = 1; up[2] = 0;
  }
  mat4LookAt(cam->view, pos, center, up);
  const float aspect = static_cast<float>(w) / static_cast<float>(std::max(1u, h));
  mat4PerspectiveVulkan(cam->proj, kPi / 4.0f, aspect, 0.1f, renderDistance_);
  cam->pos[0] = pos[0];
  cam->pos[1] = pos[1];
  cam->pos[2] = pos[2];
}

void EngineHost::render() {
  if (!initialized_ || !game_ || !renderer_.hasWindow()) return;
  const uint32_t w = static_cast<uint32_t>(std::max(1.0f, screenW_));
  const uint32_t h = static_cast<uint32_t>(std::max(1.0f, screenH_));
  // Use the actual surface extent for aspect ratio.
  RenderCamera cam{};
  computeCamera(&cam, w, h);
  renderer_.setCamera(cam, skyHsb_);
  if (!renderer_.beginFrame()) return;
  renderer_.drawSky("Sky1");

  Frustum frustum{};
  float vp[16];
  mat4Multiply(vp, cam.proj, cam.view);
  extractFrustum(vp, &frustum);

  for (ie::Abstract3D* obj : game_->map.live) {
    if (!obj || !obj->active || obj->destroyed) continue;
    auto* o = dynamic_cast<ie::Object3D*>(obj);
    if (!o || !o->model) continue;  // Decor/cloud billboards handled by the billboard pass
    if (!sphereVisible(frustum, o->sx, o->sy, o->sz, o->sradius)) continue;
    const std::string& name = o->model->name;
    if (!renderer_.hasModel(name)) {
      if (!renderer_.preloadModel(name, nullptr)) continue;
    }
    DrawModelParams p{};
    composeObjectMatrix(p.world, o->pos, o->rot, o->scale);
    p.emissive[0] = o->color.x;
    p.emissive[1] = o->color.y;
    p.emissive[2] = o->color.z;
    p.alpha = o->alpha;
    p.light = true;
    renderer_.drawModel(name, p);
  }
  const float hudH = std::min(60.0f, screenH_ * 0.14f);
  renderer_.drawUiQuadRect("__hud__", 0.0f, 0.0f, screenW_, hudH);
  renderer_.endFrame();
  ++frameCount_;
}

void EngineHost::renderIfReady(float dtSeconds) {
  const double t0 = now();
  tick(dtSeconds);
  render();
  const double elapsedMs = (now() - t0) * 1000.0;
  smoothedFrameMs_ = smoothedFrameMs_ * 0.9f + static_cast<float>(std::max(0.0, elapsedMs)) * 0.1f;
  if (dtSeconds > 0) {
    const float inst = 1.0f / dtSeconds;
    fps_ = fps_ <= 0 ? inst : fps_ * 0.9f + inst * 0.1f;
  }
  hudTimer_ += dtSeconds;
  logTimer_ += dtSeconds;
  if (hudTimer_ >= 0.25) {
    hudTimer_ = 0.0;
    drawHudTexture();
    renderer_.setHudImage(hudImage_);
  }
  if (logTimer_ >= 3.0) {
    logTimer_ = 0.0;
    LOGI("fps=%.1f cpu=%.2fms draws=%llu tris=%llu frame=%llu", fps_, smoothedFrameMs_,
         static_cast<unsigned long long>(renderer_.stats().draws),
         static_cast<unsigned long long>(renderer_.stats().triangles),
         static_cast<unsigned long long>(frameCount_));
  }
}

void EngineHost::drawHudTexture() {
  const int W = hudImage_.width;
  const int H = hudImage_.height;
  if (static_cast<int>(hudImage_.rgba.size()) != W * H * 4) hudImage_.rgba.assign(W * H * 4, 0);
  // Dark translucent strip.
  for (int y = 0; y < H; ++y) {
    for (int x = 0; x < W; ++x) {
      uint8_t* p = hudImage_.rgba.data() + (y * W + x) * 4;
      p[0] = 4;
      p[1] = 8;
      p[2] = 14;
      p[3] = y < 56 ? 190 : 0;
    }
  }
  auto rasterize = [&](int ox, int oy, int scale, const std::string& text, uint8_t cr, uint8_t cg, uint8_t cb) {
    static char buffer[65536];
    std::string mutableText = text;
    unsigned char color[4] = {255, 255, 255, 255};
    const int quads = stb_easy_font_print(0.0f, 0.0f, const_cast<char*>(mutableText.c_str()), color, buffer, sizeof(buffer));
    const float* v = reinterpret_cast<const float*>(buffer);
    for (int q = 0; q < quads; ++q) {
      float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
      for (int k = 0; k < 4; ++k) {
        const float px = v[(q * 4 + k) * 4 + 0];
        const float py = v[(q * 4 + k) * 4 + 1];
        minx = std::min(minx, px);
        maxx = std::max(maxx, px);
        miny = std::min(miny, py);
        maxy = std::max(maxy, py);
      }
      const int x0 = std::max(0, ox + static_cast<int>(minx * scale));
      const int x1 = std::min(W, ox + static_cast<int>(std::ceil(maxx * scale)));
      const int y0 = std::max(0, oy + static_cast<int>(miny * scale));
      const int y1 = std::min(H, oy + static_cast<int>(std::ceil(maxy * scale)));
      for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
          uint8_t* p = hudImage_.rgba.data() + (y * W + x) * 4;
          p[0] = cr; p[1] = cg; p[2] = cb; p[3] = 255;
        }
      }
    }
  };
  std::string line1 = "IE NATIVE  " + levelKey_;
  if (game_ && game_->selected) {
    const ie::SpaceObject* sel = game_->selected;
    const float speed = ie::vlen(sel->vel);
    const float hp = sel->life ? sel->life->percentage() * 100.0f : 0.0f;
    float points = sel->team ? sel->team->points : 0.0f;
    float leftSec = game_->matchTimeMs > 0 && sel->team ? (game_->matchTimeMs - sel->team->timeMs) / 1000.0f : -1.0f;
    char buf[256];
    std::snprintf(buf, sizeof(buf), "  HP %d%%  SPD %.1f  SCORE %.0f  TIME %.0fs  FPS %.0f  DRAW %llu",
                  static_cast<int>(hp), speed, points, leftSec, fps_,
                  static_cast<unsigned long long>(renderer_.stats().draws));
    line1 += buf;
  }
  rasterize(10, 6, 2, line1, 235, 245, 255);
  std::string line2 = "L-STICK STEER   RIGHT: BOTTOM FIRE / MID HOMING / TOP NITRO   KEYS: WASD SPACE E Q";
  rasterize(10, 32, 2, line2, 140, 220, 215);
}

std::string EngineHost::summary() const {
  std::string s;
  s += "Level: " + levelKey_ + " (" + levelTitle_ + ")\n";
  s += "Simulation: shared C++17 ie::Game\n";
  s += "Quality profile: " + (profile_.name.empty() ? std::string("default") : profile_.name) + "\n";
  s += "Device: " + deviceInfo + "\n";
  s += "Frames: " + std::to_string(frameCount_) + "  FPS: " + std::to_string(static_cast<int>(fps_)) +
       "  cpu ms: " + std::to_string(smoothedFrameMs_) + "\n";
  s += "Draws last frame: " + std::to_string(renderer_.stats().draws) +
       "  triangles: " + std::to_string(renderer_.stats().triangles);
  return s;
}
