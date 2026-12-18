#include "engine_host.h"

#include <android/log.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <set>
#include <sstream>

#include "ie/config_loader.hpp"
#include "json.h"
#include "platform_services.h"
#include "proto.h"
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

void ieAudioPlay(const std::string& name, float volume, float pan);
void ieAudioSetMusicVolume(float volume);
void ieAudioStartMusic();
void ieAudioPause(bool paused);
void ieAudioMusicLevels(float* energy, float* bass);

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "InfinityEdge", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "InfinityEdge", __VA_ARGS__)

namespace {

constexpr float kPi = 3.14159265358979323846f;

double nowSeconds() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

// --------------------------------------------------------------- matrix math
void mat4Identity(float m[16]) {
  std::memset(m, 0, sizeof(float) * 16);
  m[0] = m[5] = m[10] = m[15] = 1.0f;
}

void mat4Mul(float out[16], const float a[16], const float b[16]) {
  float tmp[16];
  for (int c = 0; c < 4; ++c) {
    for (int r = 0; r < 4; ++r) {
      tmp[c * 4 + r] = a[0 * 4 + r] * b[c * 4 + 0] + a[1 * 4 + r] * b[c * 4 + 1] +
                       a[2 * 4 + r] * b[c * 4 + 2] + a[3 * 4 + r] * b[c * 4 + 3];
    }
  }
  std::memcpy(out, tmp, sizeof(tmp));
}

void mat4Translate(float out[16], float x, float y, float z) {
  mat4Identity(out);
  out[12] = x; out[13] = y; out[14] = z;
}

void mat4Scale(float out[16], float x, float y, float z) {
  mat4Identity(out);
  out[0] = x; out[5] = y; out[10] = z;
}

void mat4FromQuat(float out[16], const ie::Quat& q) {
  const float x = q.x, y = q.y, z = q.z, w = q.w;
  const float x2 = x + x, y2 = y + y, z2 = z + z;
  const float xx = x * x2, xy = x * y2, xz = x * z2;
  const float yy = y * y2, yz = y * z2, zz = z * z2;
  const float wx = w * x2, wy = w * y2, wz = w * z2;
  mat4Identity(out);
  out[0] = 1 - (yy + zz); out[1] = xy + wz; out[2] = xz - wy;
  out[4] = xy - wz; out[5] = 1 - (xx + zz); out[6] = yz + wx;
  out[8] = xz + wy; out[9] = yz - wx; out[10] = 1 - (xx + yy);
}

void mat4Compose(float out[16], const ie::Vec3& pos, const ie::Quat& q, float scale) {
  mat4FromQuat(out, q);
  out[0] *= scale; out[1] *= scale; out[2] *= scale;
  out[4] *= scale; out[5] *= scale; out[6] *= scale;
  out[8] *= scale; out[9] *= scale; out[10] *= scale;
  out[12] = pos.x; out[13] = pos.y; out[14] = pos.z;
}

void mat4RotX(float out[16], float rad) {
  mat4Identity(out);
  const float c = std::cos(rad), s = std::sin(rad);
  out[5] = c; out[6] = s; out[9] = -s; out[10] = c;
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
  out[5] = -f;  // Vulkan Y-down clip space
  out[10] = farZ / (nearZ - farZ);
  out[11] = -1.0f;
  out[14] = nearZ * farZ / (nearZ - farZ);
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
    f->planes[i][0] = a * inv; f->planes[i][1] = b * inv;
    f->planes[i][2] = c * inv; f->planes[i][3] = d * inv;
  };
  setPlane(0, r3[0] - r0[0], r3[1] - r0[1], r3[2] - r0[2], r3[3] - r0[3]);
  setPlane(1, r3[0] + r0[0], r3[1] + r0[1], r3[2] + r0[2], r3[3] + r0[3]);
  setPlane(2, r3[0] + r1[0], r3[1] + r1[1], r3[2] + r1[2], r3[3] + r1[3]);
  setPlane(3, r3[0] - r1[0], r3[1] - r1[1], r3[2] - r1[2], r3[3] - r1[3]);
  setPlane(4, r3[0] - r2[0], r3[1] - r2[1], r3[2] - r2[2], r3[3] - r2[3]);
  setPlane(5, r3[0] + r2[0], r3[1] + r2[1], r3[2] + r2[2], r3[3] + r2[3]);
}

bool sphereVisible(const Frustum& f, float x, float y, float z, float r) {
  for (int i = 0; i < 6; ++i) {
    if (f.planes[i][0] * x + f.planes[i][1] * y + f.planes[i][2] * z + f.planes[i][3] < -r) return false;
  }
  return true;
}

void spinBackdropObjects(ie::Game& game, float dtMs) {
  const float step = std::min(0.25f, (dtMs / 1000.0f) * (kPi / 10.0f));  // 18 deg/s, Web spinBackdrop
  if (step <= 0.0f) return;
  const ie::Quat yaw = ie::ypr(step, 0.0f, 0.0f);
  std::vector<ie::SpaceObject*> seen;
  auto spin = [&](ie::SpaceObject* obj) {
    if (!obj) return;
    if (!dynamic_cast<ie::SpaceShip*>(obj) && !dynamic_cast<ie::Base*>(obj)) return;
    if (std::find(seen.begin(), seen.end(), obj) != seen.end()) return;
    seen.push_back(obj);
    obj->rot = ie::qmul(yaw, obj->rot);
    obj->update();
  };
  for (auto& kv : game.teams) {
    for (ie::SpaceObject* o : kv.second->objects) spin(o);
    spin(kv.second->base);
  }
}

std::string systemProp(const char* name) {
  char buf[PROP_VALUE_MAX] = {0};
  const int len = __system_property_get(name, buf);
  return len > 0 ? std::string(buf, static_cast<size_t>(len)) : std::string();
}

std::string teamDisplayName(const std::string& name) {
  if (name.rfind("team", 0) == 0 && name.size() > 4) return "Team " + name.substr(4);
  if (name.empty()) return name;
  std::string out = name;
  out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
  return out;
}

std::string formatTimeMs(float ms) {
  const long v = static_cast<long>(std::floor(ms));
  const long h = v / 3600000;
  const long m = (v % 3600000) / 60000;
  const long s = (v % 60000) / 1000;
  const long mmm = v % 1000;
  char buf[64];
  if (h != 0) std::snprintf(buf, sizeof(buf), "%02ld:%02ld:%02ld.%03ld", h, m, s, mmm);
  else std::snprintf(buf, sizeof(buf), "%02ld:%02ld.%03ld", m, s, mmm);
  return buf;
}

std::string formatClockMs(float ms) {
  const long total = std::max(0L, static_cast<long>(std::floor(ms / 1000.0f)));
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%ld:%02ld", total / 60, total % 60);
  return buf;
}

float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

std::string satsLabel(long long sats) {
  const std::string sym = "\xE2\x9A\xA1";
  if (sats < 0) return sym + " \xE2\x80\x94";
  char buf[48];
  std::snprintf(buf, sizeof(buf), "%lld", sats);
  std::string digits(buf);
  // group with commas
  for (int i = static_cast<int>(digits.size()) - 3; i > 0; i -= 3) digits.insert(static_cast<size_t>(i), ",");
  return sym + " " + digits;
}

std::string oneDecimal(float v) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.1f s", v);
  return buf;
}

std::string replaceAllTabs(std::string s) {
  for (char& c : s) if (c == '\t' || c == '\n' || c == '\r') c = ' ';
  return s;
}

std::string shortNpubOf(const std::string& s) {
  if (s.size() <= 16) return s;
  return s.substr(0, 12) + "\xE2\x80\xA6" + s.substr(s.size() - 4);
}

// Aimbot presets mirrored from src/game/aimbot.ts.
const EngineHost::AimbotPreset kAimbotPresets[] = {
    {"rookie", "Rookie", 0.7f, 192.0f, 0.55f, 0.9f, false},
    {"pilot", "Pilot", 0.85f, 144.0f, 0.35f, 0.7f, false},
    {"ace", "Ace", 0.95f, 96.0f, 0.15f, 0.5f, false},
    {"sniper", "Sniper", 0.6f, 224.0f, 0.65f, 0.95f, true},
    {"oracle", "Oracle", 0.5f, 256.0f, 0.75f, 1.0f, true},
    {"deadeye", "Deadeye", 0.4f, 288.0f, 0.85f, 1.1f, true},
};
const char* kBotAiIds[] = {"AIGoRandomOffensive", "AIHunt", "AIFlagCap", "AIFlagProt",
                           "AIBodyGuard", "AISpawnKiller", "AIKingOfHill"};
const char* kBotAiLabels[] = {"Skirmisher", "Hunter", "Flag Runner", "Flag Guard",
                              "Escort", "Base Raider", "Hill Holder"};
constexpr int kBotAiCount = 7;

const char* botAiLabelFor(const char* id) {
  for (int i = 0; i < kBotAiCount; ++i) if (std::strcmp(kBotAiIds[i], id) == 0) return kBotAiLabels[i];
  return id;
}

// --------------------------------------------------------------- TTF fonts
struct UiFont {
  std::vector<uint8_t> data;
  stbtt_fontinfo info{};
  bool ok = false;
};

struct GlyphKey {
  uint8_t font = 0;
  uint16_t h16 = 0;
  uint8_t ratio = 0;
  uint32_t cp = 0;
  bool operator<(const GlyphKey& o) const {
    if (font != o.font) return font < o.font;
    if (h16 != o.h16) return h16 < o.h16;
    if (ratio != o.ratio) return ratio < o.ratio;
    return cp < o.cp;
  }
};

struct GlyphBitmap {
  int w = 0, h = 0, xoff = 0, yoff = 0;
  float advancePx = 0.0f;
  std::vector<uint8_t> pixels;
};

UiFont gUiFonts[4];
std::map<GlyphKey, GlyphBitmap> gGlyphCache;

bool initUiFonts(AssetLoader* assets) {
  const char* paths[4] = {
      "assets/fonts/DejaVuSans.ttf", "assets/fonts/DejaVuSans-Bold.ttf",
      "assets/fonts/NotoSans-Regular.ttf", "assets/fonts/NotoSans-Bold.ttf"};
  bool any = false;
  for (int i = 0; i < 4; ++i) {
    gUiFonts[i] = UiFont{};
    if (!assets || !assets->readBinary(paths[i], &gUiFonts[i].data) || gUiFonts[i].data.empty()) {
      LOGI("font not found: %s", paths[i]);
      continue;
    }
    const int offset = stbtt_GetFontOffsetForIndex(gUiFonts[i].data.data(), 0);
    if (offset >= 0 && stbtt_InitFont(&gUiFonts[i].info, gUiFonts[i].data.data(), offset)) {
      gUiFonts[i].ok = true;
      any = true;
    }
  }
  gGlyphCache.clear();
  return any;
}

std::vector<uint32_t> decodeUtf8(const std::string& s) {
  std::vector<uint32_t> out;
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    uint32_t cp = '?';
    size_t n = 1;
    if (c < 0x80) { cp = c; }
    else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
      cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3F);
      n = 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
      cp = ((c & 0x0F) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 6) |
           (static_cast<unsigned char>(s[i + 2]) & 0x3F);
      n = 3;
    } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
      cp = ((c & 0x07) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 12) |
           ((static_cast<unsigned char>(s[i + 2]) & 0x3F) << 6) |
           (static_cast<unsigned char>(s[i + 3]) & 0x3F);
      n = 4;
    }
    out.push_back(cp);
    i += n;
  }
  return out;
}

// ------------------------------------------------------------ software canvas
class Painter {
 public:
  Painter(ImageData& img, float logicalW, float logicalH, bool fitUniform)
      : img_(img), W_(img.width), H_(img.height), lw_(logicalW), lh_(logicalH) {
    if (fitUniform) {
      s_ = std::min(static_cast<float>(W_) / lw_, static_cast<float>(H_) / lh_);
      sx_ = sy_ = s_;
      ox_ = (W_ - lw_ * s_) * 0.5f;
      oy_ = (H_ - lh_ * s_) * 0.5f;
    } else {
      sx_ = W_ / lw_;
      sy_ = H_ / lh_;
      ox_ = oy_ = 0;
    }
  }

  void setFamily(int family) { fontFamily_ = family; }
  /** Restrict subsequent painting to a logical-space rectangle (menu lists). */
  void setClip(float x, float y, float w, float h) {
    clipOn_ = true;
    clipX0_ = static_cast<int>(std::floor(ox_ + x * sx_));
    clipY0_ = static_cast<int>(std::floor(oy_ + y * sy_));
    clipX1_ = static_cast<int>(std::ceil(ox_ + (x + w) * sx_));
    clipY1_ = static_cast<int>(std::ceil(oy_ + (y + h) * sy_));
  }
  void clearClip() { clipOn_ = false; }
  int width() const { return W_; }
  int height() const { return H_; }
  float sx() const { return sx_; }
  float sy() const { return sy_; }

  void fillAll(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    for (int y = 0; y < H_; ++y) {
      for (int x = 0; x < W_; ++x) blendPixel(x, y, r, g, b, a);
    }
  }

  void clearTransparent() {
    std::fill(img_.rgba.begin(), img_.rgba.end(), static_cast<uint8_t>(0));
  }

  /** Straight-alpha source-over (Canvas2D semantics); the GPU then composites
   *  the uploaded RGBA texture with SRC_ALPHA, ONE_MINUS_SRC_ALPHA. */
  void blendPixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (x < 0 || y < 0 || x >= W_ || y >= H_ || a == 0) return;
    if (clipOn_ && (x < clipX0_ || y < clipY0_ || x >= clipX1_ || y >= clipY1_)) return;
    uint8_t* p = img_.rgba.data() + (y * W_ + x) * 4;
    if (a == 255) {
      p[0] = r; p[1] = g; p[2] = b; p[3] = 255;
      return;
    }
    const uint32_t da = p[3];
    if (da == 0) {
      p[0] = r; p[1] = g; p[2] = b; p[3] = a;
      return;
    }
    const uint32_t ia = 255u - a;
    const uint32_t outA = a + (da * ia + 127u) / 255u;
    const uint32_t den = outA * 255u;
    const uint32_t half = den / 2u;
    p[0] = static_cast<uint8_t>((static_cast<uint32_t>(r) * a * 255u + static_cast<uint32_t>(p[0]) * da * ia + half) / den);
    p[1] = static_cast<uint8_t>((static_cast<uint32_t>(g) * a * 255u + static_cast<uint32_t>(p[1]) * da * ia + half) / den);
    p[2] = static_cast<uint8_t>((static_cast<uint32_t>(b) * a * 255u + static_cast<uint32_t>(p[2]) * da * ia + half) / den);
    p[3] = static_cast<uint8_t>(outA);
  }

  void fillRect(float x, float y, float w, float h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const int x0 = static_cast<int>(std::floor(ox_ + x * sx_));
    const int y0 = static_cast<int>(std::floor(oy_ + y * sy_));
    const int x1 = static_cast<int>(std::ceil(ox_ + (x + w) * sx_));
    const int y1 = static_cast<int>(std::ceil(oy_ + (y + h) * sy_));
    for (int py = std::max(0, y0); py < std::min(H_, y1); ++py) {
      for (int px = std::max(0, x0); px < std::min(W_, x1); ++px) blendPixel(px, py, r, g, b, a);
    }
  }

  void strokeRect(float x, float y, float w, float h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const float t = std::max(1.0f, 1.0f / std::max(0.001f, sx_));
    fillRect(x, y, w, t, r, g, b, a);
    fillRect(x, y + h - t, w, t, r, g, b, a);
    fillRect(x, y, t, h, r, g, b, a);
    fillRect(x + w - t, y, t, h, r, g, b, a);
  }

  /** Anti-aliased thick line between two logical points. */
  void drawLine(float x0, float y0, float x1, float y1, float width, uint8_t r, uint8_t g, uint8_t b,
                uint8_t a = 255) {
    const float bx0 = ox_ + x0 * sx_, by0 = oy_ + y0 * sy_;
    const float bx1 = ox_ + x1 * sx_, by1 = oy_ + y1 * sy_;
    const float hw = std::max(0.5f, width * 0.5f * std::min(sx_, sy_));
    const int minx = std::max(0, static_cast<int>(std::floor(std::min(bx0, bx1) - hw - 1)));
    const int maxx = std::min(W_ - 1, static_cast<int>(std::ceil(std::max(bx0, bx1) + hw + 1)));
    const int miny = std::max(0, static_cast<int>(std::floor(std::min(by0, by1) - hw - 1)));
    const int maxy = std::min(H_ - 1, static_cast<int>(std::ceil(std::max(by0, by1) + hw + 1)));
    const float dx = bx1 - bx0, dy = by1 - by0;
    const float len2 = dx * dx + dy * dy;
    for (int py = miny; py <= maxy; ++py) {
      for (int px = minx; px <= maxx; ++px) {
        const float fx = px + 0.5f, fy = py + 0.5f;
        float t = len2 > 1e-6f ? ((fx - bx0) * dx + (fy - by0) * dy) / len2 : 0.0f;
        t = clampf(t, 0.0f, 1.0f);
        const float qx = bx0 + dx * t, qy = by0 + dy * t;
        const float dist = std::sqrt((fx - qx) * (fx - qx) + (fy - qy) * (fy - qy));
        const float cov = clampf(hw + 0.5f - dist, 0.0f, 1.0f);
        if (cov <= 0.0f) continue;
        blendPixel(px, py, r, g, b, static_cast<uint8_t>(clampf(a * cov, 0.0f, 255.0f)));
      }
    }
  }

  /** Filled circle. */
  void fillCircle(float cx, float cy, float radius, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    const float bcx = ox_ + cx * sx_, bcy = oy_ + cy * sy_;
    const float brx = radius * sx_, bry = radius * sy_;
    const int minx = std::max(0, static_cast<int>(std::floor(bcx - brx - 1)));
    const int maxx = std::min(W_ - 1, static_cast<int>(std::ceil(bcx + brx + 1)));
    const int miny = std::max(0, static_cast<int>(std::floor(bcy - bry - 1)));
    const int maxy = std::min(H_ - 1, static_cast<int>(std::ceil(bcy + bry + 1)));
    for (int py = miny; py <= maxy; ++py) {
      for (int px = minx; px <= maxx; ++px) {
        const float nx = (px + 0.5f - bcx) / std::max(0.001f, brx);
        const float ny = (py + 0.5f - bcy) / std::max(0.001f, bry);
        const float d = std::sqrt(nx * nx + ny * ny);
        const float cov = clampf((1.0f - d) * std::min(brx, bry) + 0.5f, 0.0f, 1.0f);
        if (cov <= 0.0f) continue;
        blendPixel(px, py, r, g, b, static_cast<uint8_t>(clampf(a * cov, 0.0f, 255.0f)));
      }
    }
  }

  void drawImage(const ImageData& src, float x, float y, float w, float h, uint8_t alpha = 255,
                 const float* tint = nullptr, const float* border = nullptr) {
    if (src.width <= 0 || src.height <= 0) return;
    const int x0 = static_cast<int>(std::floor(ox_ + x * sx_));
    const int y0 = static_cast<int>(std::floor(oy_ + y * sy_));
    const int x1 = static_cast<int>(std::ceil(ox_ + (x + w) * sx_));
    const int y1 = static_cast<int>(std::ceil(oy_ + (y + h) * sy_));
    const float dw = std::max(1.0f, static_cast<float>(x1 - x0));
    const float dh = std::max(1.0f, static_cast<float>(y1 - y0));
    // Enemy identification ring: flood-fill the transparent exterior from the
    // image border and mark a 1px contour on alpha pixels (Web innerBorder).
    // The old neighbor-alpha test misclassified interior transparent details as
    // border, leaving icons as outlines only.
    std::vector<uint8_t> ringMask;
    if (border) {
      const int sw = src.width, sh = src.height;
      ringMask.assign(static_cast<size_t>(sw) * sh, 0);
      std::vector<uint8_t> outside(static_cast<size_t>(sw) * sh, 0);
      std::vector<int> queue;
      queue.reserve(static_cast<size_t>(sw) * sh / 4 + 8);
      auto push = [&](int px, int py) {
        if (px < 0 || py < 0 || px >= sw || py >= sh) return;
        const int idx = py * sw + px;
        if (outside[idx] || src.rgba[static_cast<size_t>(idx) * 4 + 3] > 8) return;
        outside[idx] = 1;
        queue.push_back(idx);
      };
      for (int x = 0; x < sw; ++x) { push(x, 0); push(x, sh - 1); }
      for (int y = 1; y < sh - 1; ++y) { push(0, y); push(sw - 1, y); }
      for (size_t qi = 0; qi < queue.size(); ++qi) {
        const int idx = queue[qi];
        const int qx = idx % sw, qy = idx / sw;
        push(qx - 1, qy); push(qx + 1, qy); push(qx, qy - 1); push(qx, qy + 1);
      }
      auto isOutside = [&](int px, int py) {
        if (px < 0 || py < 0 || px >= sw || py >= sh) return true;
        return outside[static_cast<size_t>(py) * sw + px] != 0;
      };
      for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
          const int idx = y * sw + x;
          if (src.rgba[static_cast<size_t>(idx) * 4 + 3] <= 8) continue;
          if (isOutside(x - 1, y) || isOutside(x + 1, y) || isOutside(x, y - 1) || isOutside(x, y + 1) ||
              isOutside(x - 1, y - 1) || isOutside(x + 1, y - 1) || isOutside(x - 1, y + 1) ||
              isOutside(x + 1, y + 1)) {
            ringMask[idx] = 1;
          }
        }
      }
    }
    auto sample = [&](float u, float v, float out[4]) {
      const float fx = clampf(u, 0.0f, 1.0f) * (src.width - 1);
      const float fy = clampf(v, 0.0f, 1.0f) * (src.height - 1);
      const int ix = static_cast<int>(fx), iy = static_cast<int>(fy);
      const float tx = fx - ix, ty = fy - iy;
      const int ix1 = std::min(src.width - 1, ix + 1);
      const int iy1 = std::min(src.height - 1, iy + 1);
      const uint8_t* p00 = src.rgba.data() + (iy * src.width + ix) * 4;
      const uint8_t* p10 = src.rgba.data() + (iy * src.width + ix1) * 4;
      const uint8_t* p01 = src.rgba.data() + (iy1 * src.width + ix) * 4;
      const uint8_t* p11 = src.rgba.data() + (iy1 * src.width + ix1) * 4;
      for (int k = 0; k < 4; ++k) {
        const float a = p00[k] * (1 - tx) + p10[k] * tx;
        const float b = p01[k] * (1 - tx) + p11[k] * tx;
        out[k] = a * (1 - ty) + b * ty;
      }
    };
    for (int py = std::max(0, y0); py < std::min(H_, y1); ++py) {
      for (int px = std::max(0, x0); px < std::min(W_, x1); ++px) {
        const float u = ((px - x0) + 0.5f) / dw;
        const float v = ((py - y0) + 0.5f) / dh;
        float c[4];
        sample(u, v, c);
        bool isRing = false;
        if (!ringMask.empty()) {
          const int sxi = std::min(src.width - 1, std::max(0, static_cast<int>(std::lround(clampf(u, 0.0f, 1.0f) * (src.width - 1)))));
          const int syj = std::min(src.height - 1, std::max(0, static_cast<int>(std::lround(clampf(v, 0.0f, 1.0f) * (src.height - 1)))));
          isRing = ringMask[static_cast<size_t>(syj) * src.width + sxi] != 0;
        }
        if (!isRing && c[3] <= 0.5f) continue;
        int r, g, b;
        if (isRing) {
          r = static_cast<int>(clampf(border[0], 0, 1) * 255);
          g = static_cast<int>(clampf(border[1], 0, 1) * 255);
          b = static_cast<int>(clampf(border[2], 0, 1) * 255);
        } else if (tint) {
          r = static_cast<int>(clampf(tint[0], 0, 1) * 255);
          g = static_cast<int>(clampf(tint[1], 0, 1) * 255);
          b = static_cast<int>(clampf(tint[2], 0, 1) * 255);
        } else {
          r = static_cast<int>(c[0]); g = static_cast<int>(c[1]); b = static_cast<int>(c[2]);
        }
        const uint8_t a = isRing ? alpha
                                 : static_cast<uint8_t>(clampf(c[3] * alpha / 255.0f, 0, 255));
        blendPixel(px, py, static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b), a);
      }
    }
  }

  /** Text via stb_truetype (DejaVu Sans, same face as the Web UI). yTop is
   *  the top of the line box in logical units; align 0=left, 1=center, 2=right. */
  float text(const std::string& str, float x, float yTop, float size, uint8_t r, uint8_t g, uint8_t b,
             uint8_t a = 255, int align = 0, bool shadow = false, bool bold = true) {
    if (str.empty() || size <= 0.0f) return 0.0f;
    int fi = fontFamily_ * 2 + (bold ? 1 : 0);
    if (!gUiFonts[fi].ok) fi = fontFamily_ * 2;
    if (!gUiFonts[fi].ok) fi = bold ? 1 : 0;
    if (!gUiFonts[fi].ok) fi = 0;
    if (!gUiFonts[fi].ok) return 0.0f;
    const stbtt_fontinfo& info = gUiFonts[fi].info;
    const float scaleY = stbtt_ScaleForMappingEmToPixels(&info, std::max(1.0f, size * sy_));
    const float scaleX = scaleY * (sx_ / std::max(0.0001f, sy_));
    int capX0 = 0, capY0 = 0, capX1 = 0, capY1 = 0;
    stbtt_GetCodepointBox(&info, 'H', &capX0, &capY0, &capX1, &capY1);
    const float capHeightPx = std::fabs(static_cast<float>(capY1 - capY0)) * scaleY;
    const std::vector<uint32_t> cps = decodeUtf8(str);
    const float toLogical = scaleY / std::max(0.0001f, sy_);
    // Measure.
    float widthLogical = 0.0f;
    int prevCp = 0;
    for (uint32_t cp : cps) {
      int adv = 0, lsb = 0;
      stbtt_GetCodepointHMetrics(&info, static_cast<int>(cp), &adv, &lsb);
      float advance = adv * (scaleX / std::max(0.0001f, sx_));
      if (prevCp) advance += stbtt_GetCodepointKernAdvance(&info, prevCp, static_cast<int>(cp)) * (scaleX / std::max(0.0001f, sx_));
      widthLogical += advance;
      prevCp = static_cast<int>(cp);
    }
    float startX = x;
    if (align == 1) startX = x - widthLogical * 0.5f;
    else if (align == 2) startX = x - widthLogical;
    // Centre capital glyphs on yTop + size/2 (matches Canvas2D middle/top
    // text placement closely for both menu and HUD labels).
    const float centerOffset = (fontFamily_ == 1 ? 0.425f : 0.5f) * size;
    const float baselineBmp = oy_ + (yTop + centerOffset) * sy_ + capHeightPx * 0.5f;
    const float penStartBmp = ox_ + startX * sx_;
    const uint16_t h16 = static_cast<uint16_t>(std::min(65535.0f, std::round(size * sy_ * 4.0f)));
    const uint8_t ratio = static_cast<uint8_t>(std::min(255.0f, std::max(1.0f, std::round((sx_ / std::max(0.0001f, sy_)) * 16.0f))));
    auto drawPass = [&](float dxBmp, float dyBmp, uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca) {
      float penX = penStartBmp + dxBmp;
      const float baseline = baselineBmp + dyBmp;
      int prev = 0;
      for (uint32_t cp : cps) {
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&info, static_cast<int>(cp), &adv, &lsb);
        if (prev) penX += stbtt_GetCodepointKernAdvance(&info, prev, static_cast<int>(cp)) * scaleX;
        GlyphKey key{static_cast<uint8_t>(fi), h16, ratio, cp};
        auto git = gGlyphCache.find(key);
        if (git == gGlyphCache.end()) {
          GlyphBitmap gb;
          gb.advancePx = adv * scaleX;
          if (cp != ' ' && cp != '\t' && cp != '\n') {
            int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            stbtt_GetCodepointBitmapBox(&info, static_cast<int>(cp), scaleX, scaleY, &x0, &y0, &x1, &y1);
            gb.w = std::max(0, x1 - x0);
            gb.h = std::max(0, y1 - y0);
            gb.xoff = x0;
            gb.yoff = y0;
            if (gb.w > 0 && gb.h > 0) {
              gb.pixels.assign(static_cast<size_t>(gb.w) * gb.h, 0);
              stbtt_MakeCodepointBitmap(&info, gb.pixels.data(), gb.w, gb.h, gb.w, scaleX, scaleY, static_cast<int>(cp));
            }
          }
          git = gGlyphCache.emplace(key, std::move(gb)).first;
        }
        const GlyphBitmap& gb = git->second;
        if (!gb.pixels.empty()) {
          const int gx = static_cast<int>(std::floor(penX + gb.xoff + 0.5f));
          const int gy = static_cast<int>(std::floor(baseline + gb.yoff + 0.5f));
          for (int row = 0; row < gb.h; ++row) {
            const int py = gy + row;
            if (py < 0 || py >= H_) continue;
            const uint8_t* srcRow = gb.pixels.data() + static_cast<size_t>(row) * gb.w;
            for (int col = 0; col < gb.w; ++col) {
              const uint8_t cov = srcRow[col];
              if (cov == 0) continue;
              const int px = gx + col;
              if (px < 0 || px >= W_) continue;
              const uint8_t pa = static_cast<uint8_t>((static_cast<uint32_t>(cov) * ca + 127u) / 255u);
              blendPixel(px, py, cr, cg, cb, pa);
            }
          }
        }
        penX += gb.advancePx;
        prev = static_cast<int>(cp);
      }
    };
    if (shadow) {
      // Approximate Canvas2D shadowBlur (soft dark halo): 8-direction ring plus
      // a soft centre pass, scaled with the font size.
      const float rad = std::max(1.0f, std::min(10.0f, size * (fontFamily_ == 1 ? 0.085f : 0.06f)));
      const uint8_t sa = static_cast<uint8_t>(std::max(0, std::min(255, static_cast<int>(a * 0.34f))));
      for (int k = 0; k < 8; ++k) {
        const float ang = static_cast<float>(k) * (2.0f * kPi / 8.0f);
        drawPass(std::cos(ang) * rad * sx_, std::sin(ang) * rad * sy_, 0, 0, 0, sa);
      }
      drawPass(0.0f, 0.0f, 0, 0, 0, static_cast<uint8_t>(std::max(0, std::min(255, static_cast<int>(a * 0.55f)))));
      drawPass(0.0f, 1.0f * sy_, 0, 0, 0, static_cast<uint8_t>(std::max(0, std::min(255, static_cast<int>(a * 0.5f)))));
    }
    drawPass(0.0f, 0.0f, r, g, b, a);
    return widthLogical;
  }

  /** Width of a string in logical units without painting it. */
  float measureText(const std::string& str, float size, bool bold = true) {
    if (str.empty() || size <= 0.0f) return 0.0f;
    int fi = fontFamily_ * 2 + (bold ? 1 : 0);
    if (!gUiFonts[fi].ok) fi = fontFamily_ * 2;
    if (!gUiFonts[fi].ok) fi = bold ? 1 : 0;
    if (!gUiFonts[fi].ok) fi = 0;
    if (!gUiFonts[fi].ok) return 0.0f;
    const stbtt_fontinfo& info = gUiFonts[fi].info;
    const float scaleY = stbtt_ScaleForMappingEmToPixels(&info, std::max(1.0f, size * sy_));
    const float scaleX = scaleY * (sx_ / std::max(0.0001f, sy_));
    const std::vector<uint32_t> cps = decodeUtf8(str);
    float width = 0.0f;
    int prev = 0;
    for (uint32_t cp : cps) {
      int adv = 0, lsb = 0;
      stbtt_GetCodepointHMetrics(&info, static_cast<int>(cp), &adv, &lsb);
      width += adv * (scaleX / std::max(0.0001f, sx_));
      if (prev) width += stbtt_GetCodepointKernAdvance(&info, prev, static_cast<int>(cp)) * (scaleX / std::max(0.0001f, sx_));
      prev = static_cast<int>(cp);
    }
    return width;
  }

 private:
  ImageData& img_;
  int W_, H_;
  float lw_, lh_, sx_, sy_, s_, ox_, oy_;
  int fontFamily_ = 0;
  bool clipOn_ = false;
  int clipX0_ = 0, clipY0_ = 0, clipX1_ = 0, clipY1_ = 0;
};

struct PointerMark {
  float x = 0, y = 0, w = 32, h = 32;
  std::string icon;
  bool over = false;
  bool enemy = false;
  float color[3] = {1, 1, 1};
  std::string label;
};

struct PartyRgb { float r = 0, g = 0, b = 0; };

PartyRgb rgbFromHex(uint32_t v) {
  return PartyRgb{static_cast<float>((v >> 16) & 0xff) / 255.0f,
                  static_cast<float>((v >> 8) & 0xff) / 255.0f,
                  static_cast<float>(v & 0xff) / 255.0f};
}

void rgbToHsv(const PartyRgb& c, float* h, float* s, float* v) {
  const float mx = std::max(c.r, std::max(c.g, c.b));
  const float mn = std::min(c.r, std::min(c.g, c.b));
  const float d = mx - mn;
  float hh = 0.0f;
  if (d > 1e-8f) {
    if (mx == c.r) hh = std::fmod((c.g - c.b) / d, 6.0f);
    else if (mx == c.g) hh = (c.b - c.r) / d + 2.0f;
    else hh = (c.r - c.g) / d + 4.0f;
    hh /= 6.0f;
    if (hh < 0.0f) hh += 1.0f;
  }
  *h = hh;
  *s = mx > 0.0f ? d / mx : 0.0f;
  *v = mx;
}

PartyRgb hsvToRgb(float h, float s, float v) {
  h = std::fmod(h, 1.0f);
  if (h < 0.0f) h += 1.0f;
  s = std::max(0.0f, std::min(1.0f, s));
  v = std::max(0.0f, std::min(1.0f, v));
  const float hh = h * 6.0f;
  const int i = static_cast<int>(std::floor(hh));
  const float f = hh - static_cast<float>(i);
  const float p = v * (1.0f - s);
  const float q = v * (1.0f - f * s);
  const float t = v * (1.0f - (1.0f - f) * s);
  switch (((i % 6) + 6) % 6) {
    case 0: return {v, t, p};
    case 1: return {q, v, p};
    case 2: return {p, v, t};
    case 3: return {p, q, v};
    case 4: return {t, p, v};
    default: return {v, p, q};
  }
}

PartyRgb partyHueShift(const PartyRgb& c, float turns) {
  float h, s, v;
  rgbToHsv(c, &h, &s, &v);
  h = std::fmod(h + turns, 1.0f);
  if (h < 0.0f) h += 1.0f;
  return hsvToRgb(h, s, v);
}

PartyRgb avoidCloseHues(PartyRgb color, const std::vector<PartyRgb>& avoid, float minSeparation = 0.09f) {
  float h, s, v;
  rgbToHsv(color, &h, &s, &v);
  if (s < 0.15f) return color;
  std::vector<float> forbidden;
  for (const PartyRgb& a : avoid) {
    float ah, as, av;
    rgbToHsv(a, &ah, &as, &av);
    if (as < 0.25f) continue;
    forbidden.push_back(ah);
  }
  if (forbidden.empty()) return color;
  float hh = h;
  for (int iter = 0; iter < 6; ++iter) {
    bool changed = false;
    for (float f : forbidden) {
      float diff = hh - f;
      diff -= std::round(diff);
      if (std::fabs(diff) < minSeparation) {
        hh = f + (diff >= 0.0f ? 1.0f : -1.0f) * minSeparation;
        changed = true;
      }
    }
    if (!changed) break;
  }
  hh = std::fmod(hh, 1.0f);
  if (hh < 0.0f) hh += 1.0f;
  return hsvToRgb(hh, s, v);
}

}  // namespace

// ============================================================================
namespace {
bool decodeBase64(const std::string& in, std::vector<uint8_t>* out) {
  static int8_t table[256];
  static bool init = false;
  if (!init) {
    std::fill(std::begin(table), std::end(table), static_cast<int8_t>(-1));
    const char* chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (int i = 0; i < 64; ++i) table[static_cast<unsigned char>(chars[i])] = static_cast<int8_t>(i);
    init = true;
  }
  out->clear();
  if (in.empty()) return true;
  out->reserve(in.size() * 3 / 4);
  int value = 0, bits = -8;
  for (unsigned char c : in) {
    if (c == '=') break;
    const int8_t d = table[c];
    if (d < 0) continue;
    value = (value << 6) | d;
    bits += 6;
    if (bits >= 0) {
      out->push_back(static_cast<uint8_t>((value >> bits) & 0xff));
      bits -= 8;
    }
  }
  return true;
}

int64_t hostNowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
}  // namespace

EngineHost::EngineHost() : assets_(nullptr) {}
void EngineHost::updateParty(float dtMs) {
  if (!partyMode_) {
    partyActive_ = false;
    partyHue_ = partyShownHue_ = partyPulse_ = 0.0f;
    partyEnergy_ = partyAverage_ = 0.0f;
    partyBass_ = partyBassRise_ = partyBassAverage_ = partyBassPulse_ = 0.0f;
    partyLastBeat_ = -1e9f;
    partyClock_ = 0.0f;
    return;
  }
  float energy = 0.0f, bassIn = 0.0f;
  ieAudioMusicLevels(&energy, &bassIn);
  const float dt = std::max(0.0f, std::min(100.0f, dtMs));
  partyActive_ = true;
  partyClock_ += dt;
  partyEnergy_ = clampf(energy, 0.0f, 1.0f);
  const float bass = clampf(bassIn, 0.0f, 1.0f);
  partyBassRise_ = bass - partyBass_;
  partyBass_ = bass;
  partyAverage_ += (partyEnergy_ - partyAverage_) * (1.0f - std::exp(-dt / 180.0f));
  partyBassAverage_ += (partyBass_ - partyBassAverage_) * (1.0f - std::exp(-dt / 160.0f));
  const bool beat = partyBass_ > 0.06f && partyBassRise_ > 0.05f &&
                    partyClock_ - partyLastBeat_ > 140.0f;
  if (beat) {
    partyLastBeat_ = partyClock_;
    partyBassPulse_ = clampf(partyBass_, 0.0f, 1.0f);
    const float hit = clampf(partyBass_ * 0.5f + partyBassPulse_ * 0.5f, 0.0f, 1.0f);
    partyHue_ = std::fmod(partyHue_ + 0.09f + hit * 0.46f, 1.0f);
    partyPulse_ = 1.0f;
  } else {
    partyPulse_ *= std::exp(-dt / 160.0f);
    partyBassPulse_ *= std::exp(-dt / 110.0f);
  }
  float delta = partyHue_ - partyShownHue_;
  if (delta > 0.5f) delta -= 1.0f;
  else if (delta < -0.5f) delta += 1.0f;
  const float k = 1.0f - std::exp(-dt / 90.0f);
  partyShownHue_ = std::fmod(partyShownHue_ + delta * k, 1.0f);
  if (partyShownHue_ < 0.0f) partyShownHue_ += 1.0f;
}

void EngineHost::partyPlayerColor(float out[3]) const {
  PartyRgb base = rgbFromHex(teamColors_[0] & 0xffffffu);
  out[0] = base.r; out[1] = base.g; out[2] = base.b;
  if (!partyMode_ || !partyActive_) return;
  float h, s, v;
  rgbToHsv(base, &h, &s, &v);
  h = std::fmod(h + partyShownHue_, 1.0f);
  if (h < 0.0f) h += 1.0f;
  const float flash = clampf(partyBassPulse_ * (0.7f + 0.5f * clampf(partyBass_, 0.0f, 1.0f)), 0.0f, 1.0f);
  s = std::min(1.0f, s + flash * 0.40f);
  v = std::min(1.0f, v + flash * 0.26f);
  PartyRgb rgb = hsvToRgb(h, s, v);
  std::vector<PartyRgb> avoid;
  avoid.push_back(rgbFromHex(teamColors_[1] & 0xffffffu));
  for (int i = 2; i < 4; ++i) avoid.push_back(rgbFromHex(teamColors_[i] & 0xffffffu));
  rgb = avoidCloseHues(rgb, avoid);
  out[0] = rgb.r; out[1] = rgb.g; out[2] = rgb.b;
}

void EngineHost::applyTeamColorsToGame() {
  if (!game_) return;
  ie::Team* playerTeam = game_->selected ? game_->selected->team : nullptr;
  if (!playerTeam) {
    auto it = game_->teams.find("team1");
    if (it != game_->teams.end()) playerTeam = it->second.get();
  }
  if (!playerTeam) return;
  const PartyRgb enemyRgb = rgbFromHex(teamColors_[1] & 0xffffffu);
  float partyRgb[3] = {0, 0, 0};
  partyPlayerColor(partyRgb);
  auto explicitColor = [&](const std::string& name, bool* found) -> PartyRgb {
    *found = true;
    if (name == "team1") return rgbFromHex(teamColors_[0] & 0xffffffu);
    if (name == "team2") return rgbFromHex(teamColors_[1] & 0xffffffu);
    if (name == "team3") return rgbFromHex(teamColors_[2] & 0xffffffu);
    if (name == "team4") return rgbFromHex(teamColors_[3] & 0xffffffu);
    *found = false;
    return enemyRgb;
  };
  for (auto& kv : game_->teams) {
    ie::Team* team = kv.second.get();
    if (team->name == "ambient") continue;
    PartyRgb target{enemyRgb.r, enemyRgb.g, enemyRgb.b};
    bool found = false;
    if (team == playerTeam && partyMode_) {
      target = PartyRgb{partyRgb[0], partyRgb[1], partyRgb[2]};
    } else {
      target = explicitColor(team->name, &found);
      if (!found) target = enemyRgb;
    }
    team->color.x = target.r;
    team->color.y = target.g;
    team->color.z = target.b;
  }
}

std::array<uint8_t, 3> EngineHost::menuAccent() const {
  if (partyMode_ && partyActive_) {
    float pc[3];
    partyPlayerColor(pc);
    return {static_cast<uint8_t>(clampf(pc[0], 0.0f, 1.0f) * 255.0f),
            static_cast<uint8_t>(clampf(pc[1], 0.0f, 1.0f) * 255.0f),
            static_cast<uint8_t>(clampf(pc[2], 0.0f, 1.0f) * 255.0f)};
  }
  const uint32_t c = teamColors_[0];
  return {static_cast<uint8_t>((c >> 16) & 0xff),
          static_cast<uint8_t>((c >> 8) & 0xff),
          static_cast<uint8_t>(c & 0xff)};
}

int EngineHost::modelLodIndex(const ie::ModelData* md, float dist) const {
  if (!md) return 0;
  auto it = modelLodCount_.find(md->name);
  const int n = it == modelLodCount_.end() ? 1 : std::max(1, it->second);
  const float view = std::max(1.0f, renderDistance_);
  int j = static_cast<int>(std::floor((3.0f * dist) / view + static_cast<float>(detail_)));
  return std::max(0, std::min(n - 1, j));
}

std::string EngineHost::solidModelName(const ie::ModelData* md, float dist) const {
  if (!md) return std::string();
  const int j = modelLodIndex(md, dist);
  if (j == 0) return md->name;
  return md->name + "_lod" + std::to_string(j);
}

std::string EngineHost::colorModelName(const ie::ModelData* md) const {
  if (!md) return std::string();
  auto it = modelColorVariant_.find(md->name);
  return it == modelColorVariant_.end() ? md->name : it->second;
}

float EngineHost::distanceFade(float dist) const {
  return clampf((renderDistance_ - dist) / 32.0f, 0.0f, 1.0f);
}

int EngineHost::smokeLimit() const {
  return qualityLevel_ <= 0 ? 420 : (qualityLevel_ == 1 ? 300 : 180);
}

void EngineHost::computeFramePercentiles() {
  if (frameSamplesMs_.empty()) {
    p50Ms_ = p95Ms_ = p99Ms_ = 0.0f;
    return;
  }
  std::vector<float> sorted = frameSamplesMs_;
  std::sort(sorted.begin(), sorted.end());
  auto pick = [&](float q) {
    const size_t idx = static_cast<size_t>(std::min<double>(sorted.size() - 1,
        std::max<double>(0, std::round(q * (sorted.size() - 1)))));
    return sorted[idx];
  };
  p50Ms_ = pick(0.50f);
  p95Ms_ = pick(0.95f);
  p99Ms_ = pick(0.99f);
}

void EngineHost::updateDynamicQuality() {
  if (frameSamplesMs_.empty()) return;
  const float targetFps = static_cast<float>(std::max(15, profile_.targetFps > 0 ? profile_.targetFps : 60));
  const float budget = 1000.0f / targetFps;
  if (thermalStatus_ >= 3) {
    if (qualityLevel_ < 2) {
      qualityLevel_ = 2;
      slowWindows_ = fastWindows_ = 0;
      LOGI("dynamic quality downshift -> level 2 (thermal=%d p95=%.1fms)", thermalStatus_, p95Ms_);
    }
    return;
  }
  const bool pressure = p95Ms_ > budget * 1.5f || thermalStatus_ >= 2;
  const bool headroom = p95Ms_ > 0.0f && p95Ms_ < budget * 1.1f && thermalStatus_ <= 1;
  if (pressure) {
    ++slowWindows_;
    fastWindows_ = 0;
  } else if (headroom) {
    ++fastWindows_;
    slowWindows_ = 0;
  } else {
    slowWindows_ = fastWindows_ = 0;
  }
  if (slowWindows_ >= 2 && qualityLevel_ < 2) {
    ++qualityLevel_;
    slowWindows_ = fastWindows_ = 0;
    LOGI("dynamic quality downshift -> level %d (p50=%.1f p95=%.1f p99=%.1f thermal=%d target=%d)",
         qualityLevel_, p50Ms_, p95Ms_, p99Ms_, thermalStatus_, static_cast<int>(targetFps));
  } else if (fastWindows_ >= 6 && qualityLevel_ > 0) {
    --qualityLevel_;
    slowWindows_ = fastWindows_ = 0;
    LOGI("dynamic quality upshift -> level %d (p50=%.1f p95=%.1f p99=%.1f thermal=%d target=%d)",
         qualityLevel_, p50Ms_, p95Ms_, p99Ms_, thermalStatus_, static_cast<int>(targetFps));
  }
}

bool EngineHost::initRenderer(ANativeWindow* window, std::string* err) {
  if (!renderer_.init(window, &assets_, err)) return false;
  window_ = window;
  deviceInfo = renderer_.deviceInfo();
  preloadRendererAssets();
  return true;
}

void EngineHost::preloadRendererAssets() {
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
  modelColorVariant_.clear();
  modelLodCount_.clear();
  {
    // Web RC loads each model's solid LODs (detail count from gameplay.json)
    // and its optional _color variant. Models are separate JSON files here:
    // <base>_lodN.json for solid LODs, <base>_color.json for the color pass.
    std::set<std::string> bases;
    for (const std::string& alias : models_.aliases()) {
      const ie::ModelData* md = models_.get(alias);
      if (md) bases.insert(md->name);
    }
    for (const std::string& base : bases) {
      const bool hasBaseFile = assets_.exists("assets/models/" + base + ".json");
      const bool hasColorFile = assets_.exists("assets/models/" + base + "_color.json");
      int want = 1;
      auto dit = modelDetailCfg_.find(base);
      if (dit != modelDetailCfg_.end()) want = dit->second;
      int count = 0;
      if (hasBaseFile) {
        for (int i = 0; i < want; ++i) {
          const std::string name = i == 0 ? base : base + "_lod" + std::to_string(i);
          if (i > 0 && !assets_.exists("assets/models/" + name + ".json")) break;
          if (!renderer_.hasModel(name)) renderer_.preloadModel(name, nullptr);
          if (renderer_.hasModel(name)) ++count;
        }
        if (hasColorFile) {
          const std::string cname = base + "_color";
          if (!renderer_.hasModel(cname)) renderer_.preloadModel(cname, nullptr);
          if (renderer_.hasModel(cname)) modelColorVariant_[base] = cname;
        }
      } else if (renderer_.hasModel(base)) {
        // Base has only Base_color.json, which loadModel("Base") resolves to.
        count = 1;
      }
      modelLodCount_[base] = std::max(1, count);
    }
  }
  renderer_.preloadTexture("assets/textures/_hexagon.png");
  renderer_.preloadTexture("assets/textures/_flare1.png");
  renderer_.preloadTexture("assets/textures/_flare2.png");
}

void EngineHost::recoverDeviceLost() {
  if (deviceRecoveryInProgress_) return;
  deviceRecoveryInProgress_ = true;
  LOGI("Vulkan device lost: rebuilding renderer (CPU game state preserved, level=%s screen=%d)",
       levelKey_.c_str(), static_cast<int>(screen_));
  const double start = nowSeconds();
  renderer_.shutdown();
  if (!window_) {
    LOGI("Vulkan device recovery deferred: no surface window");
    deviceRecoveryInProgress_ = false;
    return;
  }
  std::string err;
  if (!initRenderer(window_, &err)) {
    LOGE("Vulkan device recovery failed: %s", err.c_str());
    renderer_.shutdown();
    deviceRecoveryInProgress_ = false;
    return;
  }
  renderer_.setHudImage(hudImage_);
  ++deviceRecoveryCount_;
  deviceRecoveryInProgress_ = false;
  LOGI("Vulkan device recovered in %.1f ms (recovery #%d, models=%zu, scale=%.2f)",
       (nowSeconds() - start) * 1000.0, deviceRecoveryCount_, models_.aliases().size(),
       renderer_.renderScale());
}

EngineHost::~EngineHost() { shutdown(); }

bool EngineHost::init(AAssetManager* mgr, ANativeWindow* window, std::string* err) {
  assets_ = AssetLoader(mgr);
  initUiFonts(&assets_);
  loadSettings();
  loadScores();
  std::string graphicsText;
  if (assets_.readText("config/graphics.json", &graphicsText)) {
    try {
      ie::Json g = ie::Json::parse(graphicsText);
      const ie::Json& sky = g["skyHsb"];
      for (const auto& kv : sky.fields()) {
        const auto& arr = kv.second.items();
        if (arr.size() == 3) {
          skyHsbTable_[kv.first] = {static_cast<float>(arr[0].asNumber(0)),
                                    static_cast<float>(arr[1].asNumber(1)),
                                    static_cast<float>(arr[2].asNumber(1))};
        }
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
      for (const ie::Json& m : g["models"].items()) {
        FlareCfg cfg;
        auto readFlares = [](const ie::Json& arr, std::vector<ie::Vec3>* out) {
          for (const ie::Json& f : arr.items()) {
            const auto& it = f.items();
            if (it.size() == 3) {
              out->push_back(ie::v3(static_cast<float>(it[0].asNumber(0)),
                                    static_cast<float>(it[1].asNumber(0)),
                                    static_cast<float>(it[2].asNumber(0))));
            }
          }
        };
        readFlares(m["engineFlares"], &cfg.engine);
        readFlares(m["colorFlares"], &cfg.color);
        const std::string mname = m["name"].asString();
        flares_[mname] = cfg;
        const int det = std::max(1, std::min(4, m["detail"].asInt(1)));
        modelDetailCfg_[mname] = det;
        const std::string dir = m["directory"].asString();
        const size_t slash = dir.find_last_of('/');
        const std::string base = slash == std::string::npos ? dir : dir.substr(slash + 1);
        if (!base.empty()) modelDetailCfg_[base] = det;
      }
      for (const ie::Json& v : g["voices"].items()) {
        const std::string field = v["field"].asString();
        if (!field.empty()) {
          voiceFiles_[field] = v["file"].asString();
          voiceTexts_[field] = v["text"].asString();
        }
      }
    } catch (const std::exception& e) {
      LOGE("gameplay config parse: %s", e.what());
    }
  }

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

  if (!initRenderer(window, err)) return false;

  std::string profilesText;
  if (assets_.readText("config/device-profiles.json", &profilesText)) {
    std::vector<ie::rhi::QualityProfile> profiles;
    std::string perr;
    if (ie::loadDeviceProfiles(profilesText, &profiles, &perr)) {
      profile_ = ie::selectQualityProfile(profiles, renderer_.capabilities(), 16.0f);
      LOGI("quality profile: %s (renderScale %.2f, fps %d)", profile_.name.c_str(), profile_.renderScale,
           profile_.targetFps);
    }
  }

  hudImage_.width = 1024;
  hudImage_.height = 512;
  hudImage_.rgba.assign(static_cast<size_t>(hudImage_.width) * hudImage_.height * 4, 0);

  // Optional performance overlay (debug builds / adb system property).
  {
    const std::string ov = systemProp("debug.ie.overlay");
    debugOverlay_ = !ov.empty() && ov != "0" && ov != "off" && ov != "false" && ov != "none";
  }
  // Optional one-shot automation hook: finish the launched level as a win
  // after the countdown (exercises real score saving, Nostr publish and ghost
  // save-on-win without driving a whole Time Trial by hand).
  const std::string finishProp = systemProp("debug.ie.finish");
  debugFinish_ = !finishProp.empty() && finishProp != "0" && finishProp != "off" &&
                 finishProp != "false" && finishProp != "none";
  // Optional deterministic visual-capture mode (adb system property):
  // freezes simulation/backdrop time and opens a named scene so visual-gate
  // screenshots stay reproducible across emulator runs.
  const std::string cap = systemProp("debug.ie.capture");
  if (!cap.empty() && cap != "0" && cap != "off" && cap != "false" && cap != "none") {
    captureMode_ = cap;
    captureFrozen_ = true;
  }
  // Optional direct-launch for testing/automation.
  const std::string prop = systemProp("debug.ie.level");
  if (captureMode_ == "menu") {
    startBackgroundMenu();
  } else if (captureMode_ == "settings") {
    startBackgroundMenu();
    enterScreen(UiScreen::Settings);
  } else if (captureMode_ == "briefing-tt-easy-01") {
    startBackgroundMenu();
    openBriefing("tt-easy-01");
  } else if (captureMode_ == "game-ctf-easy") {
    startLevel("ctf-easy", false);
  } else if (!prop.empty() && levels_.get(prop)) {
    startLevel(prop, false);
  } else {
    startBackgroundMenu();
  }
  input_.throttle = 0.0f;
  // Debug/automation hook for result screens (mirrors debug.ie.level).
  const std::string resProp = systemProp("debug.ie.result");
  if (!resProp.empty() && resProp != "none" && resProp != "off" && resProp != "0") {
    startLevel("background", true);
    if (resProp == "gold" || resProp == "silver" || resProp == "bronze") {
      resultWon_ = true; resultDraw_ = false;
      resultReward_ = resProp == "gold" ? "Gold" : resProp == "silver" ? "Silver" : "Bronze";
      resultMessage_.clear();
    } else if (resProp == "win" || resProp == "victory") {
      resultWon_ = true; resultDraw_ = false; resultReward_ = "Victory"; resultMessage_.clear();
    } else if (resProp == "draw") {
      resultWon_ = false; resultDraw_ = true; resultReward_ = "Draw"; resultMessage_.clear();
    } else {
      resultWon_ = false; resultDraw_ = false; resultReward_ = "Defeat";
      resultMessage_ = "Your team lost!";
    }
    screen_ = UiScreen::Result;
    paintResult();
  } else {
    paintHud();
    if (inMenu()) paintMenu();
  }
  initialized_ = true;
  renderer_.setHudImage(hudImage_);
  ieAudioSetMusicVolume(musicVolume_);
  ieAudioStartMusic();
  LOGI("engine host ready: level=%s, models=%zu, screen=%d", levelKey_.c_str(), models_.aliases().size(),
       static_cast<int>(screen_));
  return true;
}

void EngineHost::loadSettings() {
  if (dataDir_.empty()) return;
  FILE* f = std::fopen((dataDir_ + "/ie_settings.txt").c_str(), "r");
  if (!f) return;
  char line[512];
  auto parseColor = [](const char* v) -> uint32_t {
    if (!v) return 0;
    if (v[0] == '#') ++v;
    return static_cast<uint32_t>(std::strtoul(v, nullptr, 16)) & 0xffffffu;
  };
  while (std::fgets(line, sizeof(line), f)) {
    char* eq = std::strchr(line, '=');
    if (!eq) continue;
    *eq = '\0';
    std::string key = line;
    std::string val = eq + 1;
    while (!val.empty() && (val.back() == '\n' || val.back() == '\r')) val.pop_back();
    if (key == "username" && !val.empty()) username_ = val.substr(0, 12);
    else if (key == "distance") { distance_ = std::max(128.0f, std::min(512.0f, std::strtof(val.c_str(), nullptr))); renderDistance_ = distance_; }
    else if (key == "detail") detailLevel_ = std::max(0, std::min(4, std::atoi(val.c_str())));
    else if (key == "musicVolume") { musicVolume_ = std::max(0.0f, std::min(1.0f, std::strtof(val.c_str(), nullptr))); }
    else if (key == "dwellTime") { dwellTime_ = std::max(0.5f, std::min(5.0f, std::strtof(val.c_str(), nullptr))); }
    else if (key == "partyMode") partyMode_ = val == "1";
    else if (key == "axisX") axisX_ = val == "1";
    else if (key == "axisY") axisY_ = val == "1";
    else if (key == "showMs") showMs_ = val == "1";
    else if (key == "billboards") billboards_ = val == "1";
    else if (key == "zoomBlur") zoomBlur_ = val == "1";
    else if (key == "aimbot" && !val.empty()) {
      for (const auto& p : kAimbotPresets) if (val == p.id) aimbotId_ = val;
    }
    else if (key == "team1Color") teamColors_[0] = parseColor(val.c_str());
    else if (key == "team2Color") teamColors_[1] = parseColor(val.c_str());
    else if (key == "team3Color") teamColors_[2] = parseColor(val.c_str());
    else if (key == "team4Color") teamColors_[3] = parseColor(val.c_str());
  }
  std::fclose(f);
  detail_ = detailLevel_;
}

void EngineHost::saveSettings() {
  if (dataDir_.empty()) return;
  FILE* f = std::fopen((dataDir_ + "/ie_settings.txt").c_str(), "w");
  if (!f) return;
  ieandroid::setUsername(username_);
  std::fprintf(f, "username=%s\n", username_.c_str());
  std::fprintf(f, "distance=%.0f\n", distance_);
  std::fprintf(f, "detail=%d\n", detailLevel_);
  std::fprintf(f, "musicVolume=%.2f\n", musicVolume_);
  std::fprintf(f, "dwellTime=%.1f\n", dwellTime_);
  std::fprintf(f, "partyMode=%d\n", partyMode_ ? 1 : 0);
  std::fprintf(f, "axisX=%d\n", axisX_ ? 1 : 0);
  std::fprintf(f, "axisY=%d\n", axisY_ ? 1 : 0);
  std::fprintf(f, "showMs=%d\n", showMs_ ? 1 : 0);
  std::fprintf(f, "billboards=%d\n", billboards_ ? 1 : 0);
  std::fprintf(f, "zoomBlur=%d\n", zoomBlur_ ? 1 : 0);
  std::fprintf(f, "aimbot=%s\n", aimbotId_.c_str());
  std::fprintf(f, "team1Color=#%06x\n", teamColors_[0] & 0xffffffu);
  std::fprintf(f, "team2Color=#%06x\n", teamColors_[1] & 0xffffffu);
  std::fprintf(f, "team3Color=#%06x\n", teamColors_[2] & 0xffffffu);
  std::fprintf(f, "team4Color=#%06x\n", teamColors_[3] & 0xffffffu);
  std::fclose(f);
}

void EngineHost::shutdown() {
  renderer_.shutdown();
  window_ = nullptr;
  game_.reset();
  initialized_ = false;
}

void EngineHost::setWindow(ANativeWindow* window) {
  if (!window) {
    loseWindow();
    return;
  }
  if (!initialized_) {
    LOGE("setWindow ignored: engine host is not initialized");
    return;
  }
  if (!renderer_.deviceReady() || renderer_.deviceLost()) {
    // A previous device-loss recovery failed or loss occurred before this
    // window attach; retry against the new/current surface.
    LOGI("setWindow: renderer device not ready, attempting rebuild");
    window_ = window;
    std::string err;
    if (!initRenderer(window, &err)) {
      LOGE("renderer rebuild failed: %s", err.c_str());
      renderer_.shutdown();
      return;
    }
    renderer_.setHudImage(hudImage_);
    LOGI("renderer rebuilt on window attach (models=%zu, scale=%.2f)", models_.aliases().size(),
         renderer_.renderScale());
    return;
  }
  window_ = window;
  if (renderer_.hasWindow()) renderer_.loseWindow();
  std::string err;
  if (!renderer_.setWindow(window, &err)) LOGE("renderer setWindow failed: %s", err.c_str());
}

void EngineHost::loseWindow() {
  window_ = nullptr;
  renderer_.loseWindow();
}

void EngineHost::setScreenSize(float w, float h) {
  screenW_ = std::max(1.0f, w);
  screenH_ = std::max(1.0f, h);
}

bool EngineHost::inMenu() const {
  switch (screen_) {
    case UiScreen::MainMenu:
    case UiScreen::SinglePlayer:
    case UiScreen::ModeCTF:
    case UiScreen::ModeTT:
    case UiScreen::ModeTracks:
    case UiScreen::ModeKOTS:
    case UiScreen::ModeSURV:
    case UiScreen::Briefing:
    case UiScreen::Settings:
    case UiScreen::About:
    case UiScreen::Message:
    case UiScreen::Hangar:
    case UiScreen::Social:
    case UiScreen::Shop:
    case UiScreen::Multiplayer:
    case UiScreen::Room:
      return true;
    default:
      return false;
  }
}

void EngineHost::startLevel(const std::string& key, bool menuBackground) {
  const ie::Level* level = levels_.get(key);
  if (!level) return;
  if (!menuBackground && !applyHostRoster_ && mpHost_ && !mpHostingMatch_) {
    // Starting a regular match closes a hosted waiting room (Web endSession).
    ieandroid::mpLeave();
    mpHost_ = false;
    mpInRoom_ = false;
    clearMpRoomLocal();
  }
  levelKey_ = key;
  levelTitle_ = level->name;
  game_ = std::make_unique<ie::Game>(&models_, seed_);
  game_->playerDistance = renderDistance_;
  game_->axisX = false;
  game_->axisY = false;
  // Apply Briefing roster edits (removed bots, retagged teams, added bots and
  // per-bot AI brains) to the shared simulation level, mirroring Web
  // agents.applyRoster + instance.start. Only when starting from Briefing.
  const bool applyRoster = !menuBackground && (screen_ == UiScreen::Briefing || applyHostRoster_) &&
                           briefingLevel_ == key && !briefingRoster_.empty();
  ie::Level effectiveLevel;
  const ie::Level* levelToCreate = level;
  if (applyRoster) {
    effectiveLevel = *level;
    effectiveLevel.objects.clear();
    effectiveLevel.actions.clear();
    std::map<std::string, std::string> teamBaseName;
    for (const auto& o : level->objects) {
      if (o.type == "spaceShip" || o.type == "spaceShipRespawn") {
        const BriefingEntry* re = nullptr;
        for (const auto& e : briefingRoster_) {
          if (!e.added && e.name == o.name) { re = &e; break; }
        }
        if (!re) continue;  // removed from roster
        ie::LevelObject copy = o;
        if (!re->team.empty()) copy.team = re->team;
        effectiveLevel.objects.push_back(copy);
      } else {
        ie::LevelObject copy = o;
        if (copy.type == "base" && copy.name.empty()) {
          copy.name = "__base_" + copy.team;
          teamBaseName[copy.team] = copy.name;
        }
        effectiveLevel.objects.push_back(copy);
      }
    }
    for (const auto& o : effectiveLevel.objects) {
      if (o.type == "base" && !o.name.empty()) teamBaseName[o.team] = o.name;
    }
    for (const auto& e : briefingRoster_) {
      if (!e.added) continue;
      ie::LevelObject o;
      o.team = e.team.empty() ? "team1" : e.team;
      // Web spawnAddedBots builds P.SS1R (respawnable) ships.
      o.type = "spaceShipRespawn";
      o.model = e.model.empty() ? "Fighter3" : e.model;
      o.position = "";
      o.name = e.name;
      o.life = e.life.empty() ? "100|100|100" : e.life;
      effectiveLevel.objects.push_back(o);
    }
    for (const auto& e : briefingRoster_) {
      if (e.you) {
        effectiveLevel.actions.push_back({"HILocal", e.name, ""});
        continue;
      }
      if (e.aiAction.empty()) continue;
      std::string action = e.aiAction;
      std::string to;
      if (action == "AIBodyGuard") {
        auto it = teamBaseName.find(e.team);
        if (it != teamBaseName.end()) to = it->second;
        else action = "AIGoRandomOffensive";
      } else if (action == "AISpawnKiller") {
        for (const auto& kv : teamBaseName) {
          if (kv.first != e.team) { to = kv.second; break; }
        }
        if (to.empty()) action = "AIGoRandomOffensive";
      }
      effectiveLevel.actions.push_back({action, e.name, to});
    }
    levelToCreate = &effectiveLevel;
    LOGI("roster applied: %zu entries, %zu objects, %zu actions", briefingRoster_.size(),
         effectiveLevel.objects.size(), effectiveLevel.actions.size());
  }
  if (!game_->create(*levelToCreate)) {
    LOGE("Game::create failed for %s", key.c_str());
    game_.reset();
    return;
  }
  applyAimbotToGame();
  ghostRecords_.clear();
  bestGhostRecords_.clear();
  ghostCursor_ = 0;
  if (!menuBackground && !level->importGhost.empty()) loadGhost(level->importGhost);
  if (!game_->selected) {
    for (ie::Abstract3D* o : game_->map.live) {
      if (auto* s = dynamic_cast<ie::SpaceShip*>(o)) { game_->selected = s; break; }
    }
  }
  auto it = skyHsbTable_.find(game_->map.skyName);
  if (it != skyHsbTable_.end()) {
    for (int i = 0; i < 3; ++i) {
      skyHsb_[i] = it->second[i];  // local camera HSB copy is applied via render
    }
  }
  // Keep a copy for renderer setCamera (uses member below via local in render)
  clouds_.clear();
  smoke_.clear();
  explosions_.clear();
  fragments_.clear();
  loadLevelDecor(key);
  accumulator_ = 0.0;
  gameFrozen_ = false;
  screen_ = menuBackground ? UiScreen::MainMenu : UiScreen::Game;
  pressedRegion_.clear();
  hoverRegion_.clear();
  statusMessage_.clear();
  statusTimer_ = 0.0;
  shipSmokeAccum_ = 0.0f;
  missileSmokeAccum_ = 0.0f;
  touchStickVisible_ = false;
  input_.throttle = 0.0f;
  input_.steerX = input_.steerY = 0.0f;
  input_.fire = input_.homing = input_.nitro = false;
  // Reset the overlay immediately.
  if (initialized_) {
    if (inMenu()) paintMenu();
    else paintHud();
    renderer_.setHudImage(hudImage_);
  }
}

void EngineHost::startBackgroundMenu() {
  startLevel("background", true);
  screen_ = UiScreen::MainMenu;
  if (initialized_) {
    paintMenu();
    renderer_.setHudImage(hudImage_);
  }
}

bool EngineHost::loadRosterForLevel(const std::string& levelKey) {
  const ie::Level* level = levels_.get(levelKey);
  if (!level) return false;
  briefingLevel_ = levelKey;
  briefingText_.clear();
  briefingRoster_.clear();
  briefingSave_.clear();
  briefingScoreType_.clear();
  briefingFilterTeam_.clear();
  std::string text;
  if (assets_.readText("assets/levels/" + level->file, &text)) {
    try {
      ie::Json root = ie::Json::parse(text);
      const std::string menuText = root["menuText"].asString();
      if (!menuText.empty()) briefingText_ = menuText;
      briefingSave_ = root["description"]["save"].asString();
      briefingScoreType_ = root["description"]["type"].asString();
      if (briefingSave_.empty()) briefingSave_ = root["scoreBoard"]["save"].asString();
      if (briefingScoreType_.empty()) briefingScoreType_ = root["scoreBoard"]["type"].asString();
      const std::string cam = root["camara"]["value"].asString();
      const std::string playerName = cam.empty() ? "HS1" : cam;
      std::map<std::string, std::string> actionByShip;
      for (const ie::Json& a : root["actions"].items()) {
        const std::string from = a["from"].asString();
        const std::string name = a["name"].asString();
        if (!from.empty() && !name.empty()) actionByShip[from] = name;
      }
      std::string playerTeam = "team1", playerModel = "Fighter3", playerLife = "100|100|100";
      std::vector<BriefingEntry> bots;
      for (const ie::Json& o : root["objects"].items()) {
        const std::string type = o["type"].asString();
        if (type != "spaceShip" && type != "spaceShipRespawn") continue;
        const std::string name = o["name"].asString();
        if (name.empty()) continue;
        const std::string team = o["team"].asString();
        const std::string model = o["model"].asString();
        const std::string life = o["life"].asString();
        if (name == playerName) {
          if (!team.empty()) playerTeam = team;
          if (!model.empty()) playerModel = model;
          if (!life.empty()) playerLife = life;
          continue;
        }
        std::string ai = actionByShip.count(name) ? actionByShip[name] : "";
        if (ai.empty() || ai == "HILocal") ai = "AIGoRandomOffensive";
        if (ai == "AITimeTrial") ai = "AIGoRandomOffensive";
        BriefingEntry e;
        e.name = name;
        e.team = team.empty() ? "team1" : team;
        e.aiAction = ai;
        e.aiLabel = botAiLabelFor(ai.c_str());
        e.model = model.empty() ? "Fighter3" : model;
        e.life = life.empty() ? "100|100|100" : life;
        e.you = false;
        e.removable = true;
        e.added = false;
        bots.push_back(e);
      }
      BriefingEntry player;
      player.name = playerName;
      player.team = playerTeam;
      player.aiLabel = "";
      player.aiAction = "";
      player.model = playerModel;
      player.life = playerLife;
      player.you = true;
      player.removable = false;
      player.added = false;
      briefingRoster_.push_back(player);
      for (const BriefingEntry& e : bots) briefingRoster_.push_back(e);
    } catch (...) {}
  }
  if (briefingRoster_.empty()) {
    briefingRoster_.push_back(BriefingEntry{"HS1", "team1", "", "", "Fighter3", "100|100|100", true, false, false});
  }
  return true;
}

void EngineHost::openBriefing(const std::string& levelKey) {
  const ie::Level* level = levels_.get(levelKey);
  if (!level) return;
  if (!game_ || game_->gameType != ie::GameType::BACK || levelKey_ != "background") {
    startLevel("background", true);
  }
  if (!loadRosterForLevel(levelKey)) return;
  briefingFilterTeam_ = "team1";
  briefingScroll_ = 0;
  enterScreen(UiScreen::Briefing);
}

void EngineHost::loadLevelDecor(const std::string& key) {
  const ie::Level* level = levels_.get(key);
  if (!level) return;
  std::string text;
  if (!assets_.readText("assets/levels/" + level->file, &text)) return;
  ie::Json root;
  try { root = ie::Json::parse(text); } catch (...) { return; }
  uint32_t s = 0x9e3779b9u ^ static_cast<uint32_t>(key.size() * 2654435761u);
  auto rnd = [&]() {
    s = s * 1664525u + 1013904223u;
    return static_cast<float>(static_cast<double>(s) / 4294967296.0);
  };
  const float half = level->size * 0.5f;
  const float border = 20.0f;
  auto randomPos = [&]() {
    auto c = [&]() { return static_cast<float>(std::floor(rnd() * (half - border) * 2 + 1)) - (half - border); };
    return ie::v3(c(), c(), c());
  };
  for (const ie::Json& o : root["objects"].items()) {
    if (o["type"].asString() != "cloud") continue;
    const int amount = o["amount"].isNumber() ? o["amount"].asInt() : 1;
    for (int i = 0; i < amount; ++i) {
      CloudBillboard c;
      c.pos = randomPos();
      c.variant = static_cast<int>(rnd() * 7) % 7;
      if (c.variant < 0) c.variant = 0;
      clouds_.push_back(c);
    }
  }
}

void EngineHost::enterScreen(UiScreen screen) {
  if (netJoining_ && screen != UiScreen::Multiplayer) stopNetGame(false);
  gazeTarget_.clear();
  gazeDwell_ = 0.0f;
  gazeCooldown_ = 0.0f;
  gazeProgress_ = 0.0f;
  if (screen == UiScreen::Settings) colorPickerIndex_ = -1;
  if (screen == UiScreen::Settings && screen_ != UiScreen::Settings) {
    if (screen_ != UiScreen::Paused) settingsReturn_ = UiScreen::MainMenu;
    bkUsername_ = username_;
    bkDistance_ = distance_;
    bkDetailLevel_ = detailLevel_;
    bkMusicVolume_ = musicVolume_;
    bkDwellTime_ = dwellTime_;
    bkPartyMode_ = partyMode_;
    bkAxisX_ = axisX_;
    bkAxisY_ = axisY_;
    bkShowMs_ = showMs_;
    bkBillboards_ = billboards_;
    bkZoomBlur_ = zoomBlur_;
    for (int i = 0; i < 4; ++i) bkTeamColors_[i] = teamColors_[i];
  }
  if (screen == UiScreen::Room && screen_ != UiScreen::Room) {
    mpRosterFilter_ = "team1";
    roomPickKind_ = 0;
    roomPickIndex_ = 0;
    roomRosterScroll_ = 0;
    roomChatScroll_ = 0;
  }
  if (screen == UiScreen::Multiplayer && screen_ != UiScreen::Multiplayer) {
    lobbyScroll_ = 0;
  }
  screen_ = screen;
  activeSlider_.clear();
  pressedRegion_.clear();
  statusMessage_.clear();
  statusTimer_ = 0.0;
  if (inMenu()) {
    // Keep the background scene from the Background level.
    if (initialized_) {
      paintMenu();
      renderer_.setHudImage(hudImage_);
    }
  }
}

bool EngineHost::activateRegion(const std::string& id) {
  if (id.empty()) return false;
  ieAudioPlay("button", 0.7f, 0.0f);
  if (id == "back") { goBackScreen(); return true; }
  if (id == "pause:resume") {
    screen_ = UiScreen::Game; gameFrozen_ = false;
    paintHud(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "pause:settings") {
    settingsReturn_ = UiScreen::Paused;
    gameFrozen_ = true;
    enterScreen(UiScreen::Settings);
    return true;
  }
  if (id == "pause:leave") {
    gameFrozen_ = false;
    if (mpHostingMatch_) {
      endHostMatch(false, true);
      startBackgroundMenu();
      enterScreen(UiScreen::Multiplayer);
      ieandroid::lobbyRefresh();
      return true;
    }
    if (netActive_ || netJoining_) {
      stopNetGame(true);
      startBackgroundMenu();
      enterScreen(UiScreen::Multiplayer);
      ieandroid::lobbyRefresh();
      return true;
    }
    const std::string lv = levelKey_;
    screen_ = UiScreen::MainMenu;
    if (!lv.empty() && lv != "background" && levels_.get(lv)) openBriefing(lv);
    else startBackgroundMenu();
    return true;
  }
  if (id == "mode-toggle") { teamsMode_ = !teamsMode_; paintMenu(); renderer_.setHudImage(hudImage_); return true; }
  if (id == "toggle:showMs") { showMs_ = !showMs_; paintMenu(); renderer_.setHudImage(hudImage_); return true; }
  if (id == "toggle:billboards") { billboards_ = !billboards_; paintMenu(); renderer_.setHudImage(hudImage_); return true; }
  if (id == "toggle:zoomBlur") { zoomBlur_ = !zoomBlur_; paintMenu(); renderer_.setHudImage(hudImage_); return true; }
  if (id.rfind("crumb:", 0) == 0) {
    const int n = std::atoi(id.c_str() + 6);
    if (screen_ == UiScreen::Settings) {
      // Preserve unsaved-settings rollback / pause-return semantics.
      if (n == 0) goBackScreen();
      return true;
    }
    if (screen_ == UiScreen::Result || screen_ == UiScreen::Paused) {
      if (n == 0) goBackScreen();
      return true;
    }
    // Web clickable trail: each crumb jumps straight to its route screen.
    UiScreen target = UiScreen::MainMenu;
    if (n == 0) {
      target = UiScreen::MainMenu;
    } else if (screen_ == UiScreen::Shop && n == 1) {
      target = UiScreen::Hangar;
    } else if (screen_ == UiScreen::ModeTracks && n == 1) {
      target = UiScreen::SinglePlayer;
    } else if (screen_ == UiScreen::ModeTracks && n == 2) {
      target = UiScreen::ModeTT;
    } else if (screen_ == UiScreen::Briefing) {
      if (n == 1) target = UiScreen::SinglePlayer;
      else if (n == 2) {
        if (briefingLevel_.rfind("ctf-", 0) == 0) target = UiScreen::ModeCTF;
        else if (briefingLevel_.rfind("tt-", 0) == 0) target = UiScreen::ModeTT;
        else if (briefingLevel_.rfind("kots-", 0) == 0) target = UiScreen::ModeKOTS;
        else if (briefingLevel_.rfind("surv-", 0) == 0) target = UiScreen::ModeSURV;
        else target = UiScreen::SinglePlayer;
      } else if (n == 3) {
        if (briefingLevel_.rfind("tt-", 0) == 0) {
          if (briefingLevel_.rfind("tt-easy", 0) == 0) trackDiff_ = "easy";
          else if (briefingLevel_.rfind("tt-normal", 0) == 0) trackDiff_ = "normal";
          else trackDiff_ = "hard";
          target = UiScreen::ModeTracks;
        } else {
          target = UiScreen::SinglePlayer;
        }
      }
    } else if (n == 1 && (screen_ == UiScreen::ModeCTF || screen_ == UiScreen::ModeTT ||
                          screen_ == UiScreen::ModeKOTS || screen_ == UiScreen::ModeSURV)) {
      target = UiScreen::SinglePlayer;
    }
    enterScreen(target);
    return true;
  }
  if (id == "/single-player") { enterScreen(UiScreen::SinglePlayer); return true; }
  if (id == "/ctf") { enterScreen(UiScreen::ModeCTF); return true; }
  if (id == "/tt") { enterScreen(UiScreen::ModeTT); return true; }
  if (id == "/kots") { enterScreen(UiScreen::ModeKOTS); return true; }
  if (id == "/survival") { enterScreen(UiScreen::ModeSURV); return true; }
  if (id == "/settings") { enterScreen(UiScreen::Settings); return true; }
  if (id == "/about") { enterScreen(UiScreen::About); return true; }
  if (id == "/tt/easy" || id == "/tt/normal" || id == "/tt/hard") {
    trackDiff_ = id.substr(4);
    enterScreen(UiScreen::ModeTracks);
    return true;
  }
  if (id.rfind("/briefing/", 0) == 0) {
    openBriefing(id.substr(10));
    return true;
  }
  if (id.rfind("options-tab:", 0) == 0) {
    settingsTab_ = id == "options-tab:controls" ? 1 : 0;
    paintMenu();
    renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "save") {
    saveSettings();
    if (settingsReturn_ == UiScreen::Paused) {
      settingsReturn_ = UiScreen::MainMenu;
      gameFrozen_ = true;
      screen_ = UiScreen::Paused;
      paintPause();
      renderer_.setHudImage(hudImage_);
    } else {
      screen_ = UiScreen::MainMenu;
      enterScreen(UiScreen::MainMenu);
    }
    return true;
  }
  if (id == "row:showMs") { showMs_ = !showMs_; paintMenu(); renderer_.setHudImage(hudImage_); return true; }
  if (id == "row:billboards") { billboards_ = !billboards_; paintMenu(); renderer_.setHudImage(hudImage_); return true; }
  if (id == "row:zoomBlur") { zoomBlur_ = !zoomBlur_; paintMenu(); renderer_.setHudImage(hudImage_); return true; }
  if (id == "row:partyMode") { partyMode_ = !partyMode_; paintMenu(); renderer_.setHudImage(hudImage_); return true; }
  if (id == "row:axisX") { axisX_ = !axisX_; paintMenu(); renderer_.setHudImage(hudImage_); return true; }
  if (id == "row:axisY") { axisY_ = !axisY_; paintMenu(); renderer_.setHudImage(hudImage_); return true; }
  if (id == "row:distance") {
    static const float kDist[] = {128, 160, 192, 256, 384, 512};
    int cur = 0;
    for (int i = 0; i < 6; ++i) if (std::fabs(distance_ - kDist[i]) < 1) cur = i;
    distance_ = kDist[(cur + 1) % 6];
    renderDistance_ = distance_;
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "row:detail") { detailLevel_ = (detailLevel_ + 1) % 5; detail_ = detailLevel_; paintMenu(); renderer_.setHudImage(hudImage_); return true; }
  if (id == "row:musicVolume") {
    musicVolume_ = std::fmod(musicVolume_ + 0.1f, 1.05f);
    if (musicVolume_ > 1.0f) musicVolume_ = 0.0f;
    musicVolume_ = std::round(musicVolume_ * 100.0f) / 100.0f;
    ieAudioSetMusicVolume(musicVolume_);
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "row:dwellTime") { paintMenu(); renderer_.setHudImage(hudImage_); return true; }
  if (id.rfind("row:team", 0) == 0 && id.size() >= 11 && id.substr(4, 4) == "team") {
    const int idx = std::atoi(id.c_str() + 8) - 1;
    if (idx >= 0 && idx < 4) {
      colorPickerIndex_ = idx;
      paintMenu(); renderer_.setHudImage(hudImage_);
    }
    return true;
  }
  if (id == "color:backdrop" || id == "color:close") {
    colorPickerIndex_ = -1;
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id.rfind("color:", 0) == 0) {
    const size_t sep = id.find(':', 6);
    if (sep != std::string::npos) {
      const int idx = std::atoi(id.substr(6, sep - 6).c_str());
      const std::string hex = id.substr(sep + 1);
      const uint32_t val = static_cast<uint32_t>(std::strtoul(hex.c_str(), nullptr, 16)) & 0xffffffu;
      if (idx >= 0 && idx < 4) teamColors_[idx] = val;
      colorPickerIndex_ = -1;
      paintMenu(); renderer_.setHudImage(hudImage_);
    }
    return true;
  }
  if (id == "row:clear") {
    username_ = "Infinity Fan";
    distance_ = 192; renderDistance_ = 192;
    detailLevel_ = 2; detail_ = 2;
    musicVolume_ = 0.5f; dwellTime_ = 2.0f; partyMode_ = false;
    aimbotId_ = "rookie";
    ieAudioSetMusicVolume(musicVolume_);
    axisX_ = axisY_ = false;
    showMs_ = true; billboards_ = true; zoomBlur_ = true;
    const uint32_t defs[4] = {0x40e0d0u, 0xff0000u, 0x4dd9ffu, 0xff8ce6u};
    for (int i = 0; i < 4; ++i) teamColors_[i] = defs[i];
    localScores_.clear();
    ghostRecords_.clear(); bestGhostRecords_.clear(); ghostCursor_ = 0;
    if (!dataDir_.empty()) {
      std::remove((dataDir_ + "/ie_scores.txt").c_str());
      // Wipe every saved ghost/save file in the app data dir (Web clears
      // .ie3d/.svg/.ghs saves; Android stores ghosts here).
      if (DIR* dir = opendir(dataDir_.c_str())) {
        while (dirent* ent = readdir(dir)) {
          const std::string name = ent->d_name;
          if (name.size() > 4 && name.substr(name.size() - 4) == ".ghs") {
            std::remove((dataDir_ + "/" + name).c_str());
          }
        }
        closedir(dir);
      }
    }
    ieandroid::resetMusicFile();
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "briefing:start") { startLevel(briefingLevel_, false); return true; }
  if (id == "briefing:add") {
    int n = 1;
    std::string name = "BOT1";
    for (;;) {
      bool taken = false;
      for (const auto& e : briefingRoster_) if (e.name == name) { taken = true; break; }
      if (!taken) break;
      ++n;
      name = "BOT" + std::to_string(n);
    }
    BriefingEntry e;
    e.name = name;
    e.team = "team1";
    e.aiLabel = "Skirmisher";
    e.aiAction = "AIGoRandomOffensive";
    e.model = "Fighter3";
    e.life = "100|100|100";
    e.you = false;
    e.removable = true;
    e.added = true;
    briefingRoster_.push_back(e);
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id.rfind("roster-filter:", 0) == 0) {
    const std::string f = id.substr(14);
    briefingFilterTeam_ = f == "all" ? std::string() : f;
    briefingScroll_ = 0;
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id.rfind("briefing-team:", 0) == 0) {
    const int idx = std::atoi(id.c_str() + 14);
    if (idx >= 0 && idx < static_cast<int>(briefingRoster_.size())) {
      static const char* kTeams[] = {"team1", "team2", "team3", "team4"};
      auto& team = briefingRoster_[static_cast<size_t>(idx)].team;
      int cur = 0;
      for (int i = 0; i < 4; ++i) if (team == kTeams[i]) cur = i;
      team = kTeams[(cur + 1) % 4];
      paintMenu(); renderer_.setHudImage(hudImage_);
    }
    return true;
  }
  if (id.rfind("briefing-ai:", 0) == 0) {
    const int idx = std::atoi(id.c_str() + 13);
    if (idx >= 0 && idx < static_cast<int>(briefingRoster_.size())) {
      auto& e = briefingRoster_[static_cast<size_t>(idx)];
      if (!e.you) {
        int cur = 0;
        for (int i = 0; i < kBotAiCount; ++i) if (e.aiAction == kBotAiIds[i]) cur = i;
        const int next = (cur + 1) % kBotAiCount;
        e.aiAction = kBotAiIds[next];
        e.aiLabel = kBotAiLabels[next];
        paintMenu(); renderer_.setHudImage(hudImage_);
      }
    }
    return true;
  }
  if (id.rfind("briefing-remove:", 0) == 0) {
    const int idx = std::atoi(id.c_str() + 16);
    if (idx >= 0 && idx < static_cast<int>(briefingRoster_.size()) && briefingRoster_[idx].removable) {
      briefingRoster_.erase(briefingRoster_.begin() + idx);
      paintMenu(); renderer_.setHudImage(hudImage_);
    }
    return true;
  }
  if (id.rfind("/level/", 0) == 0) {
    startLevel(id.substr(7), false);
    return true;
  }
  if (id == "/hangar") {
    enterScreen(UiScreen::Hangar);
    ieandroid::walletRefresh();
    return true;
  }
  if (id == "/social") {
    enterScreen(UiScreen::Social);
    ieandroid::socialRefresh();
    ieandroid::walletRefresh();
    refreshServiceState();
    return true;
  }
  if (id == "/shop") {
    enterScreen(UiScreen::Shop);
    ieandroid::walletRefresh();
    refreshServiceState();
    return true;
  }
  if (id == "/multiplayer") {
    enterScreen(UiScreen::Multiplayer);
    ieandroid::lobbyRefresh();
    refreshServiceState();
    return true;
  }
  if (id == "aimbot" || id == "row:aimbot") {
    cycleAimbot();
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "refresh-wallet") { ieandroid::walletRefresh(); return true; }
  if (id == "refresh-social") { ieandroid::socialRefresh(); return true; }
  if (id == "relays-config") {
    beginPrompt("relays", "Nostr relays (comma-separated ws:// or wss://)", relaysCsv_, 300);
    return true;
  }
  if (id == "wallet-receive") {
    beginPrompt("wallet-amount", "Invoice amount (sats)", "1000", 12);
    return true;
  }
  if (id == "lobby-refresh") { ieandroid::lobbyRefresh(); return true; }
  if (id == "lobby-age") {
    static const int kAges[] = {1, 3, 6, 12, 24};
    int cur = 0;
    for (int i = 0; i < 5; ++i) if (mpMaxAgeHours_ == kAges[i]) cur = i;
    mpMaxAgeHours_ = kAges[(cur + 1) % 5];
    ieandroid::mpSetMaxAge(mpMaxAgeHours_);
    ieandroid::lobbyRefresh();
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id.rfind("room-join:", 0) == 0) {
    const std::string key = id.substr(10);
    bool found = false, locked = false;
    for (const auto& r : lobbyRooms_) {
      if (r.key == key) { found = true; locked = r.protectedRoom; break; }
    }
    if (found) {
      if (locked) { pendingRoomKey_ = key; beginPrompt("room-password", "Room password", "", 80); }
      else beginMpJoin(key, "");
    }
    return true;
  }
  if (id.rfind("room-team:", 0) == 0) {
    const int idx = std::atoi(id.substr(10).c_str());
    if ((mpHost_ || idx == mpMeIndex_) && idx >= 0 && idx < static_cast<int>(mpPlayers_.size())) {
      roomPickKind_ = 1;
      roomPickIndex_ = idx;
      paintMenu();
      renderer_.setHudImage(hudImage_);
    }
    return true;
  }
  if (id == "room-pick-cancel") {
    roomPickKind_ = 0;
    roomPickIndex_ = 0;
    paintMenu();
    renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "room-filter:all" || id.rfind("room-filter:", 0) == 0) {
    mpRosterFilter_ = id == "room-filter:all" ? std::string() : id.substr(12);
    roomRosterScroll_ = 0;
    paintMenu();
    renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id.rfind("room-opt:", 0) == 0) {
    // room-opt:<kind>:<botOrPlayerIndex>:<optionIndex>
    const size_t k1 = id.find(':', 9);
    const size_t k2 = k1 == std::string::npos ? std::string::npos : id.find(':', k1 + 1);
    if (k1 != std::string::npos && k2 != std::string::npos) {
      const int kind = std::atoi(id.substr(9, k1 - 9).c_str());
      const int idx = std::atoi(id.substr(k1 + 1, k2 - (k1 + 1)).c_str());
      const int opt = std::atoi(id.substr(k2 + 1).c_str());
      if (kind == 1 && idx >= 0 && idx < static_cast<int>(mpPlayers_.size())) {
        std::string value;
        if (opt > 0 && opt - 1 < static_cast<int>(mpTeams_.size())) value = mpTeams_[static_cast<size_t>(opt - 1)];
        if (mpHost_) ieandroid::mpHostSetTeam(idx, value);
        else ieandroid::mpSetTeam(value);
      } else if (kind == 2) {
        int cur = 0;
        for (auto& e : briefingRoster_) {
          if (e.you) continue;
          if (cur++ == idx) {
            if (opt >= 0 && opt < static_cast<int>(mpTeams_.size())) e.team = mpTeams_[static_cast<size_t>(opt)];
            break;
          }
        }
        syncHostBots();
      } else if (kind == 3) {
        int cur = 0;
        for (auto& e : briefingRoster_) {
          if (e.you) continue;
          if (cur++ == idx) {
            if (opt >= 0 && opt < kBotAiCount) {
              e.aiAction = kBotAiIds[opt];
              e.aiLabel = kBotAiLabels[opt];
            }
            break;
          }
        }
        syncHostBots();
      }
    }
    roomPickKind_ = 0;
    roomPickIndex_ = 0;
    refreshServiceState();
    paintMenu();
    renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id.rfind("room-kick:", 0) == 0) {
    if (mpHost_) ieandroid::mpHostKick(std::atoi(id.substr(10).c_str()));
    return true;
  }
  if (id == "room-bot-add" && mpHost_) {
    if (!loadRosterForLevel(mpRoomLevel_.empty() ? mpCreateLevel_ : mpRoomLevel_)) return true;
    int n = 1; std::string name = "BOT1";
    for (;;) {
      bool taken = false;
      for (const auto& e : briefingRoster_) if (e.name == name) { taken = true; break; }
      if (!taken) break;
      ++n; name = "BOT" + std::to_string(n);
    }
    BriefingEntry e;
    e.name = name;
    e.team = mpTeams_.empty() ? "team1" : mpTeams_[0];
    e.aiLabel = "Skirmisher";
    e.aiAction = "AIGoRandomOffensive";
    e.model = "Fighter3"; e.life = "100|100|100";
    e.you = false; e.removable = true; e.added = true;
    briefingRoster_.push_back(e);
    syncHostBots(); paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id.rfind("room-bot-team:", 0) == 0 && mpHost_) {
    roomPickKind_ = 2;
    roomPickIndex_ = std::atoi(id.substr(14).c_str());
    paintMenu();
    renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id.rfind("room-bot-ai:", 0) == 0 && mpHost_) {
    roomPickKind_ = 3;
    roomPickIndex_ = std::atoi(id.substr(12).c_str());
    paintMenu();
    renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id.rfind("room-bot-remove:", 0) == 0 && mpHost_) {
    const int idx = std::atoi(id.substr(16).c_str());
    int curIdx = 0;
    for (auto it = briefingRoster_.begin(); it != briefingRoster_.end(); ++it) {
      if (it->you) continue;
      if (curIdx++ == idx) { briefingRoster_.erase(it); break; }
    }
    syncHostBots(); paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "room-play") { startHostMatch(); return true; }
  if (id == "room-bet") {
    if (mpHost_) ieandroid::mpHostCycleBet();
    else ieandroid::mpToggleBet();
    return true;
  }
  if (id == "room-mic") { ieandroid::mpSetMic(!mpMicOn_); return true; }
  if (id == "room-chat") { startPromptForRegion("room-chat"); return true; }
  if (id == "room-level") {
    static const char* kLevels[] = {"ctf-easy", "ctf-normal", "ctf-hard", "tt-easy-01", "kots-teams-easy", "surv-teams-easy"};
    int cur = 0;
    for (int i = 0; i < 6; ++i) if (mpCreateLevel_ == kLevels[i]) cur = i;
    mpCreateLevel_ = kLevels[(cur + 1) % 6];
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "room-max") {
    mpCreateMax_ = mpCreateMax_ == 4 ? 8 : (mpCreateMax_ == 8 ? 16 : 4);
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "room-pass") {
    startPromptForRegion("room-pass");
    return true;
  }
  if (id == "room-create") { beginHostRoom(); return true; }
  if (id == "row:music") { ieandroid::pickMusicFile(); return true; }
  if (id == "row:music-reset") { ieandroid::resetMusicFile(); return true; }
  if (id == "vr-toggle") {
    vrEnabled_ = !vrEnabled_;
    vrBaseYaw_ = vrRawYaw_; vrBasePitch_ = vrRawPitch_; vrBaseRoll_ = vrRawRoll_;
    vrDragYaw_ = vrDragPitch_ = 0.0f;
    if (inMenu()) { paintMenu(); renderer_.setHudImage(hudImage_); }
    else if (screen_ == UiScreen::Paused) { paintPause(); renderer_.setHudImage(hudImage_); }
    return true;
  }
  if (id == "fs") return true;
  if (id == "wallet-connect") {
    if (nwcUriInput_.empty()) beginPrompt("nwc-uri-connect", "NWC URI (nostr+walletconnect://...)", "", 400);
    else ieandroid::walletConnect(nwcUriInput_);
    return true;
  }
  if (id == "wallet-disconnect") {
    ieandroid::walletDisconnect();
    nwcUriInput_.clear();
    return true;
  }
  if (id == "identity-copy:npub") {
    ieandroid::copyNpub();
    identityStatus_ = "npub copied";
    ieandroid::setIdentityStatus(identityStatus_);
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "identity-copy:nsec") {
    ieandroid::copyNsec();
    identityStatus_ = "nsec copied";
    ieandroid::setIdentityStatus(identityStatus_);
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "identity-reveal") {
    identityRevealed_ = !identityRevealed_;
    if (identityRevealed_) identityNsecCache_ = ieandroid::identityNsec();
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "identity-import") {
    identityRevealed_ = false;
    if (ieandroid::importIdentity(identityInput_)) {
      identityInput_.clear();
      identityStatus_ = "identity imported";
    } else {
      identityStatus_ = "invalid nsec or hex key";
    }
    refreshServiceState();
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "social-send") {
    ieandroid::socialSend(socialTo_, socialBody_);
    socialBody_.clear();
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id.rfind("buy:", 0) == 0) {
    const std::string item = id.substr(4);
    if (!aimbotOwned(item)) ieandroid::shopPurchase(item);
    else shopStatus_ = item + " already owned";
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "net-level") {
    static const char* kLevels[] = {"ctf-easy", "ctf-normal", "ctf-hard", "tt-easy-01", "kots-teams-easy", "surv-teams-easy"};
    int cur = 0;
    for (int i = 0; i < 6; ++i) if (netLevel_ == kLevels[i]) cur = i;
    netLevel_ = kLevels[(cur + 1) % 6];
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "net-join") {
    startNetGame();
    return true;
  }
  if (id.rfind("room-del:", 0) == 0 && id.size() > 9) {
    const std::string key = id.substr(9);
    const size_t sep = key.find(':');
    if (sep != std::string::npos) {
      if (mpHost_ && key == mpHostPubkey_ + ":" + mpRoomId_) {
        ieandroid::mpLeave();
        mpInRoom_ = false;
        mpHost_ = false;
        mpHostingMatch_ = false;
        clearMpRoomLocal();
      }
      ieandroid::lobbyDeleteRoom(key.substr(0, sep), key.substr(sep + 1));
    }
    return true;
  }
  if (id == "room-return") {
    if (mpHost_) {
      mpInRoom_ = true;
      enterScreen(UiScreen::Room);
      refreshServiceState();
      paintMenu();
      renderer_.setHudImage(hudImage_);
    }
    return true;
  }
  if (id == "row:username" || id == "nwc-uri" || id == "identity-nsec" || id == "social-to" || id == "social-body" || id == "net-url") {
    startPromptForRegion(id);
    return true;
  }
  return false;
}

void EngineHost::goBackScreen() {
  switch (screen_) {
    case UiScreen::MainMenu: break;
    case UiScreen::Settings: {
      if (settingsReturn_ == UiScreen::Paused) {
        const bool wasPause = true;
        (void)wasPause;
        username_ = bkUsername_;
        distance_ = bkDistance_; renderDistance_ = bkDistance_;
        detailLevel_ = bkDetailLevel_; detail_ = bkDetailLevel_;
        musicVolume_ = bkMusicVolume_; dwellTime_ = bkDwellTime_; partyMode_ = bkPartyMode_;
        axisX_ = bkAxisX_; axisY_ = bkAxisY_;
        showMs_ = bkShowMs_; billboards_ = bkBillboards_; zoomBlur_ = bkZoomBlur_;
        for (int i = 0; i < 4; ++i) teamColors_[i] = bkTeamColors_[i];
        settingsReturn_ = UiScreen::MainMenu;
        gameFrozen_ = true;
        screen_ = UiScreen::Paused;
        paintPause();
        renderer_.setHudImage(hudImage_);
        break;
      }
      username_ = bkUsername_;
      distance_ = bkDistance_;
      renderDistance_ = bkDistance_;
      detailLevel_ = bkDetailLevel_;
      detail_ = bkDetailLevel_;
      musicVolume_ = bkMusicVolume_;
      dwellTime_ = bkDwellTime_;
      partyMode_ = bkPartyMode_;
      axisX_ = bkAxisX_;
      axisY_ = bkAxisY_;
      showMs_ = bkShowMs_;
      billboards_ = bkBillboards_;
      zoomBlur_ = bkZoomBlur_;
      for (int i = 0; i < 4; ++i) teamColors_[i] = bkTeamColors_[i];
      enterScreen(UiScreen::MainMenu);
      break;
    }
    case UiScreen::SinglePlayer:
    case UiScreen::About:
    case UiScreen::Hangar:
    case UiScreen::Social:
    case UiScreen::Shop:
    case UiScreen::Multiplayer:
      enterScreen(UiScreen::MainMenu);
      break;
    case UiScreen::Briefing: {
      if (briefingLevel_.rfind("ctf-", 0) == 0) screen_ = UiScreen::ModeCTF;
      else if (briefingLevel_.rfind("tt-", 0) == 0) screen_ = UiScreen::ModeTracks;
      else if (briefingLevel_.rfind("kots-", 0) == 0) screen_ = UiScreen::ModeKOTS;
      else if (briefingLevel_.rfind("surv-", 0) == 0) screen_ = UiScreen::ModeSURV;
      else screen_ = UiScreen::SinglePlayer;
      enterScreen(screen_);
      break;
    }
    case UiScreen::ModeCTF:
    case UiScreen::ModeTT:
    case UiScreen::ModeKOTS:
    case UiScreen::ModeSURV:
      enterScreen(UiScreen::SinglePlayer);
      break;
    case UiScreen::ModeTracks:
      enterScreen(UiScreen::ModeTT);
      break;
    case UiScreen::Message:
      enterScreen(returnScreen_);
      break;
    case UiScreen::Room:
      leaveMpRoom();
      break;
    case UiScreen::Game:
      screen_ = UiScreen::Paused;
      paintPause();
      renderer_.setHudImage(hudImage_);
      break;
    case UiScreen::Paused:
      screen_ = UiScreen::Game;
      gameFrozen_ = false;
      paintHud();
      renderer_.setHudImage(hudImage_);
      break;
    case UiScreen::Result:
      screen_ = UiScreen::MainMenu;
      enterScreen(UiScreen::MainMenu);
      break;
  }
}

bool EngineHost::handleBack() {
  if (screen_ == UiScreen::Room && roomPickKind_ != 0) {
    roomPickKind_ = 0;
    roomPickIndex_ = 0;
    paintMenu();
    renderer_.setHudImage(hudImage_);
    return true;
  }
  if (colorPickerIndex_ >= 0) {
    colorPickerIndex_ = -1;
    paintMenu();
    renderer_.setHudImage(hudImage_);
    return true;
  }
  if (screen_ == UiScreen::MainMenu) return false;
  goBackScreen();
  return true;
}

bool EngineHost::onPointerEvent(float x, float y, int phase) {
  if (screen_ == UiScreen::Game) {
    float logicalH = 1280.0f * screenH_ / std::max(1.0f, screenW_);
    float dx = 0.0f, dy = 0.0f;
    if (stereoVr()) {
      logicalH *= 2.0f;
      const float ew = std::max(1.0f, screenW_ * 0.5f);
      const float ex = x >= ew ? x - ew : x;
      dx = clampf(ex, 0.0f, ew - 1.0f) * 1280.0f / ew;
      dy = clampf(y, 0.0f, std::max(1.0f, screenH_ - 1.0f)) * logicalH / std::max(1.0f, screenH_);
    } else {
      dx = x * 1280.0f / std::max(1.0f, screenW_);
      dy = y * logicalH / std::max(1.0f, screenH_);
    }
    if (mpPaused_ || mpReconnecting_) {
      if (phase == 0) {
        const bool hitDrop = netDropActive_ && mpHost_ && dx >= netDropX_ && dx <= netDropX_ + netDropW_ &&
                             dy >= netDropY_ && dy <= netDropY_ + netDropH_;
        pressedRegion_ = hitDrop ? "net-drop" : "net-pause";
      } else if (phase == 2) {
        if (pressedRegion_ == "net-drop" && netDropActive_ && dx >= netDropX_ &&
            dx <= netDropX_ + netDropW_ && dy >= netDropY_ && dy <= netDropY_ + netDropH_) {
          ieandroid::mpHostDropMissing();
        }
        pressedRegion_.clear();
      } else if (phase == 1) {
        pressedRegion_.clear();
      }
      return true;
    }
    // Game chrome buttons: 40px tiles at top=56, right=8 (back, VR, fullscreen).
    const float size = 40.0f, gap = 6.0f, y0 = 56.0f;
    const float startX = 1280.0f - 8.0f - (size * 3 + gap * 2);
    const bool chrome = dx >= startX && dx <= startX + size * 3 + gap * 2 &&
                        dy >= y0 && dy <= y0 + size;
    if (!chrome) {
      if (vrEnabled_) {
        const float logicalW = 1280.0f;
        const float lh = logicalH;
        // Leave the flight controls (left stick area + right throttle/buttons)
        // to the HUD; the upper scene strip drives VR drag-look and tap
        // re-centre, matching Web's vr.ts dragLook/calibrateVr fallback.
        if (dy <= lh * 0.42f) {
          if (phase == 0) {
            vrDownOnScene_ = true;
            vrDownX_ = dx; vrDownY_ = dy;
            vrLastX_ = dx; vrLastY_ = dy;
          } else if (phase == 1 && vrDownOnScene_) {
            vrDragYaw_ = clampf(vrDragYaw_ + (dx - vrLastX_) * 0.25f, -180.0f, 180.0f);
            vrDragPitch_ = clampf(vrDragPitch_ - (dy - vrLastY_) * 0.25f, -80.0f, 80.0f);
            vrLastX_ = dx; vrLastY_ = dy;
          } else if (phase == 2 && vrDownOnScene_) {
            vrDownOnScene_ = false;
            const float moved = std::hypot(dx - vrDownX_, dy - vrDownY_);
            if (moved < 12.0f) {
              vrBaseYaw_ = vrRawYaw_; vrBasePitch_ = vrRawPitch_; vrBaseRoll_ = vrRawRoll_;
              vrDragYaw_ = vrDragPitch_ = 0.0f;
              gazeDwell_ = 0.0f; gazeProgress_ = 0.0f; gazeTarget_.clear();
            }
          }
          (void)logicalW;
          return true;
        }
        vrDownOnScene_ = false;
      }
      return false;
    }
    if (phase == 0) {
      if (dx <= startX + size) pressedRegion_ = "game-back";
      else if (dx <= startX + size * 2 + gap) pressedRegion_ = "vr-toggle";
      else pressedRegion_.clear();
    }
    if (phase == 2) {
      if (pressedRegion_ == "game-back" && dx <= startX + size) {
        pressedRegion_.clear();
        goBackScreen();  // pause
      } else if (pressedRegion_ == "vr-toggle") {
        vrEnabled_ = !vrEnabled_;
        vrBaseYaw_ = vrRawYaw_; vrBasePitch_ = vrRawPitch_; vrBaseRoll_ = vrRawRoll_;
        vrDragYaw_ = vrDragPitch_ = 0.0f;
      }
      pressedRegion_.clear();
      return true;
    }
    return true;
  }
  if (screen_ != UiScreen::Paused && screen_ != UiScreen::Result && !inMenu()) return false;
  // Design-space mapping (menus use 1280x720 letterboxed; pause/result too).
  float logicalW = 1280.0f, logicalH = 720.0f;
  if (screen_ == UiScreen::Paused || screen_ == UiScreen::Result) {
    // painted with fit fit; same design coords
  }
  const float s = std::min(screenW_ / logicalW, screenH_ / logicalH);
  const float ox = (screenW_ - logicalW * s) * 0.5f;
  const float oy = (screenH_ - logicalH * s) * 0.5f;
  const float dx = (x - ox) / std::max(0.0001f, s);
  const float dy = (y - oy) / std::max(0.0001f, s);
  auto hit = [&]() -> std::string {
    for (auto it = regions_.rbegin(); it != regions_.rend(); ++it) {
      if (dx >= it->x && dy >= it->y && dx <= it->x + it->w && dy <= it->y + it->h) return it->id;
    }
    return "";
  };
  if (phase == 3) {
    const std::string h = hit();
    if (h != hoverRegion_) {
      hoverRegion_ = h;
      if (screen_ == UiScreen::Paused) paintPause();
      else if (screen_ == UiScreen::Result) paintResult();
      else paintMenu();
      renderer_.setHudImage(hudImage_);
    }
    return true;
  }
  if (phase == 0) {
    hoverRegion_.clear();
    pointerDownX_ = dx; pointerDownY_ = dy;
    pressedRegion_ = hit();
    pointerDragged_ = false;
    pointerStartScroll_ = briefingScroll_;
    scrollDragTarget_ = 0;
    if (screen_ == UiScreen::Briefing && dx < 552.0f && dy > 100.0f) {
      scrollDragTarget_ = 1;
    } else if (screen_ == UiScreen::Room && roomPickKind_ == 0 && colorPickerIndex_ < 0) {
      if (dx >= roomRosterX_ && dx <= roomRosterX_ + roomRosterW_ && dy >= roomRosterY_ &&
          dy <= roomRosterY_ + roomRosterH_) {
        scrollDragTarget_ = 2;
        pointerStartScroll_ = roomRosterScroll_;
      } else if (dx >= roomChatX_ && dx <= roomChatX_ + roomChatW_ && dy >= roomChatY_ &&
                 dy <= roomChatY_ + roomChatH_) {
        scrollDragTarget_ = 3;
        pointerStartScroll_ = roomChatScroll_;
      }
    } else if (screen_ == UiScreen::Multiplayer && dx >= lobbyListX_ &&
               dx <= lobbyListX_ + lobbyListW_ && dy >= lobbyListY_ &&
               dy <= lobbyListY_ + lobbyListH_) {
      scrollDragTarget_ = 4;
      pointerStartScroll_ = lobbyScroll_;
    }
    if (screen_ == UiScreen::Settings && colorPickerIndex_ < 0 &&
        (pressedRegion_ == "row:distance" || pressedRegion_ == "row:detail" ||
         pressedRegion_ == "row:musicVolume" || pressedRegion_ == "row:dwellTime")) {
      activeSlider_ = pressedRegion_;
      updateSliderFromX(activeSlider_, dx);
      return true;
    }
    activeSlider_.clear();
    return true;
  }
  if (phase == 1) {
    if (!activeSlider_.empty()) {
      updateSliderFromX(activeSlider_, dx);
      return true;
    }
    if (scrollDragTarget_ != 0) {
      const float dyTotal = pointerDownY_ - dy;
      if (std::fabs(dyTotal) > 10.0f) {
        pointerDragged_ = true;
        pressedRegion_.clear();
        bool changed = false;
        if (scrollDragTarget_ == 1) {
          const int next = std::max(0, std::min(briefingMaxScroll_,
              pointerStartScroll_ + static_cast<int>(std::lround(dyTotal / 48.0f))));
          if (next != briefingScroll_) { briefingScroll_ = next; changed = true; }
        } else if (scrollDragTarget_ == 2) {
          const int next = std::max(0, std::min(roomRosterMaxScroll_,
              pointerStartScroll_ + static_cast<int>(std::lround(dyTotal))));
          if (next != roomRosterScroll_) { roomRosterScroll_ = next; changed = true; }
        } else if (scrollDragTarget_ == 3) {
          // Chat is bottom-anchored: dragging down reveals older lines.
          const int next = std::max(0, std::min(roomChatMaxScroll_,
              pointerStartScroll_ + static_cast<int>(std::lround(-dyTotal / 18.0f))));
          if (next != roomChatScroll_) { roomChatScroll_ = next; changed = true; }
        } else if (scrollDragTarget_ == 4) {
          const int next = std::max(0, std::min(lobbyMaxScroll_,
              pointerStartScroll_ + static_cast<int>(std::lround(dyTotal))));
          if (next != lobbyScroll_) { lobbyScroll_ = next; changed = true; }
        }
        if (changed) {
          paintMenu();
          renderer_.setHudImage(hudImage_);
        }
      }
    }
    return true;
  }
  if (phase == 2) {
    scrollDragTarget_ = 0;
    if (!activeSlider_.empty()) {
      activeSlider_.clear();
      pressedRegion_.clear();
      pointerDragged_ = false;
      return true;
    }
    if (pointerDragged_) {
      pointerDragged_ = false;
      pressedRegion_.clear();
      return true;
    }
    const std::string up = hit();
    if (!pressedRegion_.empty() && up == pressedRegion_ && activateRegion(up)) {
      pressedRegion_.clear();
      return true;
    }
    pressedRegion_.clear();
    return true;
  }
  return true;
}

bool EngineHost::isPointOverUI(float, float) const { return !(screen_ == UiScreen::Game); }

const ImageData* EngineHost::cpuImage(const std::string& file, bool flipY) {
  const std::string key = file;
  auto tried = cpuImageTried_.find(key);
  if (tried != cpuImageTried_.end()) return tried->second ? &cpuImages_[key] : nullptr;
  ImageData img;
  bool ok = assets_.loadImage("assets/textures/" + file, &img, flipY) && img.width > 0;
  cpuImageTried_[key] = ok;
  if (ok) cpuImages_[key] = std::move(img);
  return ok ? &cpuImages_[key] : nullptr;
}

// ============================================================================
// Native platform services: Nostr identity/social, NWC wallet, shop, Hangar
// aimbot, local scores, text prompts, gamepad/gyro state and VR camera.
const EngineHost::AimbotPreset* EngineHost::currentAimbot() const {
  for (const auto& p : kAimbotPresets) if (aimbotId_ == p.id) return &p;
  return &kAimbotPresets[0];
}

bool EngineHost::aimbotOwned(const std::string& id) const {
  for (const auto& p : kAimbotPresets) {
    if (id == p.id) {
      if (!p.shop) return true;
      return std::find(ownedItems_.begin(), ownedItems_.end(), id) != ownedItems_.end();
    }
  }
  return false;
}

void EngineHost::applyAimbotToGame() {
  if (!game_) return;
  const AimbotPreset* p = currentAimbot();
  game_->aimbotEnabled = true;
  game_->aimbotAngle = p->angle;
  game_->aimbotDistance = p->distance;
  game_->aimbotThreshold = p->threshold;
  game_->aimbotAssist = p->assist;
}

void EngineHost::cycleAimbot() {
  std::vector<const AimbotPreset*> avail;
  for (const auto& p : kAimbotPresets) if (aimbotOwned(p.id)) avail.push_back(&p);
  if (avail.empty()) return;
  int cur = 0;
  for (size_t i = 0; i < avail.size(); ++i) if (aimbotId_ == avail[i]->id) cur = static_cast<int>(i);
  aimbotId_ = avail[(cur + 1) % avail.size()]->id;
  applyAimbotToGame();
  saveSettings();
}

void EngineHost::updateSliderFromX(const std::string& id, float lx) {
  if (id.empty()) return;
  // Settings left panel slider track: tx = valueRight(532) - 240 - 74 = 218,
  // width 240 logical (matches drawSliderRow).
  const float tx = 218.0f, tw = 240.0f;
  const float frac = clampf((lx - tx) / tw, 0.0f, 1.0f);
  if (id == "row:distance") {
    const float v = std::round(128.0f + frac * (512.0f - 128.0f));
    distance_ = clampf(v, 128.0f, 512.0f);
    renderDistance_ = distance_;
  } else if (id == "row:detail") {
    detailLevel_ = std::max(0, std::min(4, static_cast<int>(std::lround(frac * 4.0f))));
    detail_ = detailLevel_;
  } else if (id == "row:musicVolume") {
    musicVolume_ = clampf(std::round(frac * 20.0f) / 20.0f, 0.0f, 1.0f);
    ieAudioSetMusicVolume(musicVolume_);
  } else if (id == "row:dwellTime") {
    dwellTime_ = clampf(std::round((0.5f + frac * 4.5f) * 10.0f) / 10.0f, 0.5f, 5.0f);
  } else {
    return;
  }
  paintMenu();
  renderer_.setHudImage(hudImage_);
}

void EngineHost::loadScores() {
  localScores_.clear();
  if (dataDir_.empty()) return;
  std::ifstream in(dataDir_ + "/ie_scores.txt");
  if (!in) return;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    std::vector<std::string> cols;
    size_t start = 0;
    while (true) {
      size_t tab = line.find('\t', start);
      cols.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
      if (tab == std::string::npos) break;
      start = tab + 1;
    }
    if (cols.size() < 8) continue;
    LocalScoreRun r;
    r.type = cols[0]; r.save = cols[1]; r.name = cols[2];
    r.points = std::atoi(cols[3].c_str());
    r.timeMs = std::atoi(cols[4].c_str());
    r.score = std::atoi(cols[5].c_str());
    r.control = cols[6] == "1";
    r.at = std::atoll(cols[7].c_str());
    localScores_.push_back(r);
  }
}

void EngineHost::addLocalScore(const std::string& type, const std::string& save, const std::string& name,
                               int points, int timeMs, int score, bool control, long long atOverride) {
  if (save.empty()) return;
  LocalScoreRun nr;
  nr.type = type; nr.save = save; nr.name = replaceAllTabs(name);
  nr.points = points; nr.timeMs = timeMs; nr.score = score; nr.control = control;
  nr.at = atOverride > 0 ? atOverride : static_cast<long long>(std::time(nullptr));
  localScores_.push_back(nr);
}

void EngineHost::pruneLocalScores() {
  // Group entries into match runs by (type, save, match Unix second) and keep
  // the best 10 runs per board using Web GameScore.hashCode ordering. Entries
  // from one match share the timestamp assigned in saveScoreAndPublish.
  struct Group {
    long long at = 0;
    std::vector<LocalScoreRun> entries;
    long long order = 0;
    long long key = 0;
  };
  std::map<std::pair<std::string, std::string>, std::vector<Group>> boards;
  for (const LocalScoreRun& r : localScores_) {
    auto& groups = boards[{r.type, r.save}];
    Group* g = nullptr;
    if (r.at > 0) {
      for (Group& cand : groups) if (cand.at == r.at) { g = &cand; break; }
    }
    if (!g) {
      groups.push_back(Group{});
      g = &groups.back();
      g->at = r.at > 0 ? r.at : -1;
    }
    g->entries.push_back(r);
  }
  std::vector<LocalScoreRun> kept;
  for (auto& board : boards) {
    auto& groups = board.second;
    for (Group& g : groups) {
      const std::string& type = board.first.first;
      if (type == "CTF") {
        long long total = 0;
        for (const LocalScoreRun& e : g.entries) total += e.control ? -e.points : e.points;
        g.key = total;
      } else if (type == "KOTS" || type == "SURV") {
        long long best = 0;
        for (const LocalScoreRun& e : g.entries) if (e.control) best = e.score;
        g.key = -best;
      } else {
        long long total = 0;
        for (const LocalScoreRun& e : g.entries) total = std::max(total, static_cast<long long>(e.timeMs) + 1);
        g.key = total;
      }
    }
    std::stable_sort(groups.begin(), groups.end(), [](const Group& a, const Group& b) {
      return a.key < b.key;
    });
    const size_t keep = groups.size() > 10 ? 10 : groups.size();
    for (size_t i = 0; i < keep; ++i) {
      for (const LocalScoreRun& e : groups[i].entries) kept.push_back(e);
    }
  }
  localScores_ = std::move(kept);
  if (dataDir_.empty()) return;
  FILE* f = std::fopen((dataDir_ + "/ie_scores.txt").c_str(), "w");
  if (!f) return;
  for (const LocalScoreRun& r : localScores_) {
    std::fprintf(f, "%s\t%s\t%s\t%d\t%d\t%d\t%d\t%lld\n", r.type.c_str(), r.save.c_str(), r.name.c_str(),
                 r.points, r.timeMs, r.score, r.control ? 1 : 0, r.at);
  }
  std::fclose(f);
}

void EngineHost::saveScoreAndPublish() {
  if (!game_ || !game_->resultWon) return;
  if (game_->gameType == ie::GameType::BACK) return;
  const char* type = game_->gameType == ie::GameType::CTF ? "CTF"
                   : game_->gameType == ie::GameType::TT ? "TT"
                   : game_->gameType == ie::GameType::KOTS ? "KOTS" : "SURV";
  if (!game_->selected || !game_->selected->team) return;
  const long long matchAt = static_cast<long long>(std::time(nullptr));
  for (const auto& kv : game_->teams) {
    const ie::Team* t = kv.second.get();
    if (t->objects.empty()) continue;
    const bool control = t == game_->selected->team;
    const std::string name = control ? (username_.empty() ? std::string("Infinity Fan") : username_) : teamDisplayName(t->name);
    const int points = static_cast<int>(std::lround(t->points));
    const int timeMs = static_cast<int>(std::lround(t->timeMs));
    const int score = game_->gameType == ie::GameType::KOTS ? static_cast<int>(std::lround(t->hillMs))
                    : game_->gameType == ie::GameType::SURV ? static_cast<int>(std::lround(t->kills)) : 0;
    addLocalScore(type, game_->savefile, name, points, timeMs, score, control, matchAt);
    if (control) ieandroid::publishScore(type, game_->savefile, name, points, timeMs, score);
  }
  pruneLocalScores();
}

namespace {
std::string ghostBaseName(const std::string& file) {
  size_t slash = file.find_last_of("/\\");
  std::string base = slash == std::string::npos ? file : file.substr(slash + 1);
  if (base.empty()) base = "ghost.ghs";
  return base;
}
}  // namespace

void EngineHost::loadGhost(const std::string& file) {
  bestGhostRecords_.clear();
  ghostCursor_ = 0;
  if (dataDir_.empty() || file.empty()) return;
  const std::string path = dataDir_ + "/" + ghostBaseName(file);
  std::ifstream in(path, std::ios::binary);
  if (!in) return;
  std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (bytes.size() < ie::proto::HEADER_SIZE) return;
  try {
    const ie::proto::DecodedFrame df = ie::proto::decodeFrame(bytes.data(), bytes.size());
    if (df.type != 9) return;  // MsgType.GhostData
    if (df.payload.size() < 2) return;
    const size_t nameLen = static_cast<size_t>(df.payload[0] | (df.payload[1] << 8));
    const size_t start = 2 + nameLen;
    if (df.payload.size() < start) return;
    const size_t recordBytes = df.payload.size() - start;
    const size_t count = recordBytes / 32;
    bestGhostRecords_.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      float f[8];
      std::memcpy(f, df.payload.data() + start + i * 32, sizeof(f));
      GhostRecord r;
      r.timeMs = f[0] * 1000.0f;
      r.pos = ie::v3(f[1], f[2], f[3]);
      r.rot = ie::Quat{f[4], f[5], f[6], f[7]};
      bestGhostRecords_.push_back(r);
    }
    LOGI("ghost loaded: %s (%zu records)", file.c_str(), bestGhostRecords_.size());
  } catch (const std::exception& e) {
    LOGI("ghost load failed: %s", e.what());
  }
}

bool EngineHost::saveGhost(const std::string& file) {
  if (dataDir_.empty() || ghostRecords_.empty()) return false;
  const std::string name = ghostBaseName(file);
  std::vector<uint8_t> payload;
  const uint16_t nl = static_cast<uint16_t>(std::min<size_t>(name.size(), 65535));
  payload.push_back(static_cast<uint8_t>(nl & 0xff));
  payload.push_back(static_cast<uint8_t>((nl >> 8) & 0xff));
  payload.insert(payload.end(), name.begin(), name.begin() + nl);
  for (const GhostRecord& r : ghostRecords_) {
    const float f[8] = {r.timeMs / 1000.0f, r.pos.x, r.pos.y, r.pos.z,
                        r.rot.x, r.rot.y, r.rot.z, r.rot.w};
    const size_t off = payload.size();
    payload.resize(off + sizeof(f));
    std::memcpy(payload.data() + off, f, sizeof(f));
  }
  try {
    const auto framed = ie::proto::encodeFrame(9, payload.data(), payload.size(), true);
    FILE* out = std::fopen((dataDir_ + "/" + name).c_str(), "wb");
    if (!out) return false;
    const size_t wrote = std::fwrite(framed.data(), 1, framed.size(), out);
    std::fclose(out);
    if (wrote == framed.size()) {
      LOGI("ghost saved: %s (%zu records)", name.c_str(), ghostRecords_.size());
      return true;
    }
  } catch (const std::exception& e) {
    LOGE("ghost save failed: %s", e.what());
  }
  return false;
}

void EngineHost::captureGhost() {
  if (!game_ || netActive_ || game_->gameType == ie::GameType::BACK) return;
  ie::SpaceObject* sel = game_->selected;
  if (!sel || !sel->active) return;
  GhostRecord r;
  r.pos = sel->pos;
  r.rot = sel->rot;
  r.timeMs = sel->team ? sel->team->timeMs : 0.0f;
  ghostRecords_.push_back(r);
  if (ghostRecords_.size() > 30000) ghostRecords_.erase(ghostRecords_.begin());
}

void EngineHost::drawGhost() {
  if (netActive_ || bestGhostRecords_.empty() || !game_ || !game_->selected) return;
  const ie::SpaceObject* sel = game_->selected;
  if (!sel->model) return;
  const float time = sel->team ? sel->team->timeMs : 0.0f;
  while (ghostCursor_ + 1 < bestGhostRecords_.size() &&
         bestGhostRecords_[ghostCursor_ + 1].timeMs < time) {
    ++ghostCursor_;
  }
  if (ghostCursor_ >= bestGhostRecords_.size()) return;
  const GhostRecord& gr = bestGhostRecords_[ghostCursor_];
  if (gr.timeMs > time + 1500.0f) return;
  const float dx = gr.pos.x - lastCam_.pos[0], dy = gr.pos.y - lastCam_.pos[1],
              dz = gr.pos.z - lastCam_.pos[2];
  const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
  const float fade = distanceFade(dist);
  if (fade <= 0.001f) return;
  DrawModelParams p{};
  mat4Compose(p.world, gr.pos, gr.rot, sel->scale);
  p.emissive[0] = 0.2f; p.emissive[1] = 0.2f; p.emissive[2] = 0.2f;
  p.alpha = 0.5f * fade;
  p.light = true;
  p.mode = 1;
  const std::string lodName = solidModelName(sel->model, dist);
  if (renderer_.hasModel(lodName)) renderer_.drawModel(lodName, p);
}

void EngineHost::refreshServiceState() {
  const std::string js = ieandroid::servicesStatusJson();
  if (js.empty() || js == "{}") return;
  try {
    const ie::Json j = ie::Json::parse(js);
    auto s = [&](const char* key, std::string* out) {
      const ie::Json& v = j[key];
      if (v.isString()) *out = v.asString();
    };
    s("identityNpub", &identityNpub_);
    s("identityPubkey", &identityPubkey_);
    s("identityStatus", &identityStatus_);
    s("walletStatus", &walletStatus_);
    s("walletLud16", &walletLud16_);
    s("shopStatus", &shopStatus_);
    s("shopSeller", &shopSeller_);
    s("socialStatus", &socialStatus_);
    s("lobbyStatus", &lobbyStatus_);
    s("relayStatus", &relayStatus_);
    s("relays", &relaysCsv_);
    const ie::Json& maxAge = j["mpMaxAgeHours"];
    if (maxAge.isNumber()) mpMaxAgeHours_ = std::max(1, maxAge.asInt(6));
    s("invoice", &walletInvoice_);
    s("musicName", &musicName_);
    const ie::Json& hcm = j["hasCustomMusic"];
    if (hcm.isBool()) hasCustomMusic_ = hcm.asBool();
    const ie::Json& wc = j["walletConnected"];
    if (wc.isBool()) walletConnected_ = wc.asBool();
    const ie::Json& sats = j["sats"];
    if (sats.isNumber()) walletSats_ = static_cast<long long>(sats.asNumber(-1));
    ownedItems_.clear();
    for (const ie::Json& it : j["ownedItems"].items()) if (it.isString()) ownedItems_.push_back(it.asString());
    highScores_.clear();
    for (const ie::Json& it : j["highScores"].items()) {
      ServiceHighScore h;
      h.type = it["type"].asString(); h.label = it["label"].asString(); h.name = it["name"].asString();
      h.owner = it["owner"].asString(); h.value = it["value"].asString();
      highScores_.push_back(h);
    }
    inbox_.clear();
    for (const ie::Json& it : j["inbox"].items()) {
      ServiceInboxMessage m;
      m.id = it["id"].asString(); m.from = it["from"].asString(); m.shortKey = it["short"].asString();
      m.text = it["text"].asString(); m.created = static_cast<long long>(it["created"].asNumber(0));
      inbox_.push_back(m);
    }
    lobbyRooms_.clear();
    for (const ie::Json& it : j["rooms"].items()) {
      ServiceRoom r;
      r.key = it["key"].asString(); r.id = it["id"].asString(); r.hostPubkey = it["hostPubkey"].asString();
      r.host = it["host"].asString(); r.game = it["game"].asString(); r.type = it["type"].asString();
      r.title = it["title"].asString();
      r.players = it["players"].asInt(1); r.maxPlayers = it["max"].asInt(8);
      r.created = static_cast<long long>(it["created"].asNumber(0));
      r.srv = it["srv"].asBool(false); r.protectedRoom = it["protected"].asBool(false);
      lobbyRooms_.push_back(r);
    }

    // Native WebRTC room session snapshot (from Kotlin MpClient).
    const bool mpActive = j["mpActive"].asBool(false);
    if (j.has("mpPhase")) {
      mpPhase_ = j["mpPhase"].asString();
      mpStatus_ = j["mpStatus"].asString();
      mpError_ = j["mpError"].asString();
      mpConnected_ = j["mpConnected"].asBool(false);
      mpSrv_ = j["mpSrv"].asBool(false);
      mpHost_ = j["mpIsHost"].asBool(false);
      mpPaused_ = j["mpPaused"].asBool(false);
      mpPausedBy_ = j["mpPausedBy"].asString();
      mpStartCounter_ = j["mpStartCounter"].asInt(0);
      mpMicOn_ = j["mpMicOn"].asBool(false);
      mpMicLevel_ = static_cast<float>(j["mpMicLevel"].asNumber(0));
      const ie::Json& room = j["mpRoom"];
      if (room.isObject()) {
        mpRoomId_ = room["id"].asString();
        mpHostPubkey_ = room["hostPubkey"].asString();
        mpRoomLevel_ = room["level"].asString();
        mpRoomTitle_ = room["title"].asString();
        mpProtected_ = room["protected"].asBool(false);
        mpMaxPlayers_ = room["maxPlayers"].asInt(8);
        mpMeIndex_ = room["meIndex"].asInt(0);
        mpBetAmount_ = room["betAmount"].asInt(0);
        mpBetAccepted_ = room["betAccepted"].asBool(false);
        mpBetError_ = room["betError"].asString();
        mpSettlement_ = room["settlement"].asString();
        mpTeams_.clear();
        for (const ie::Json& t : room["teams"].items()) if (t.isString()) mpTeams_.push_back(t.asString());
        mpPlayers_.clear();
        for (const ie::Json& it : room["players"].items()) {
          ServiceRoomPlayer pl;
          pl.name = it["name"].asString(); pl.pubkey = it["pubkey"].asString();
          pl.team = it["team"].asString(); pl.lud16 = it["lud16"].asString();
          pl.mic = it["mic"].asBool(false); pl.host = it["host"].asBool(false);
          pl.betAccepted = it["betAccepted"].asBool(false);
          mpPlayers_.push_back(pl);
        }
        mpBots_.clear();
        for (const ie::Json& it : room["bots"].items()) {
          ServiceRoomBot b;
          b.name = it["name"].asString(); b.team = it["team"].asString(); b.ai = it["ai"].asString();
          mpBots_.push_back(b);
        }
        mpChat_.clear();
        for (const ie::Json& it : room["chat"].items()) {
          ServiceRoomChat c;
          c.from = it["from"].asString(); c.text = it["text"].asString();
          c.system = it["system"].asBool(false);
          c.at = static_cast<long long>(it["at"].asNumber(0));
          mpChat_.push_back(c);
        }
      }
    }

    if (mpActive) {
      // While a room session drives the match, netOpen mirrors its data
      // channel; the dedicated-server path uses the WebSocket flag below.
      if (netJoining_ || netActive_) netOpen_ = mpConnected_;
      else netOpen_ = false;
      if (!netActive_ && (netJoining_ || mpInRoom_)) {
        if (!mpError_.empty()) netError_ = mpError_;
        else if (netJoining_ && mpConnected_) netError_.clear();
      }
    } else {
      const ie::Json& no = j["netOpen"];
      if (no.isBool()) {
        if (!no.asBool() && netOpen_) netOpen_ = false;
        else if (no.asBool()) netOpen_ = true;
      } else if (netJoining_) {
        netOpen_ = false;
      }
      if (!netActive_) {
        const std::string ne = j["netError"].asString();
        if (!ne.empty()) netError_ = ne;
        else if (netJoining_ && netOpen_) netError_.clear();
        const std::string st = j["netStatus"].asString();
        if (!st.empty() && st != "idle") netStatus_ = st;
      }
    }
    if (identityRevealed_) identityNsecCache_ = ieandroid::identityNsec();
  } catch (const std::exception& e) {
    LOGE("services status parse: %s", e.what());
  }
}

void EngineHost::beginPrompt(const std::string& action, const std::string& title,
                             const std::string& initial, int maxLen) {
  promptAction_ = action;
  promptPending_ = true;
  ieandroid::promptText(title, initial, maxLen);
}

void EngineHost::startPromptForRegion(const std::string& id) {
  if (id == "row:username") beginPrompt("username", "Username", username_, 12);
  else if (id == "nwc-uri") beginPrompt("nwc-uri", "NWC URI (nostr+walletconnect://...)", nwcUriInput_, 400);
  else if (id == "identity-nsec") beginPrompt("identity-input", "Import nsec or hex", identityInput_, 80);
  else if (id == "social-to") beginPrompt("social-to", "Message to (npub or hex)", socialTo_, 80);
  else if (id == "social-body") beginPrompt("social-body", "Message", socialBody_, 200);
  else if (id == "net-url") beginPrompt("net-url", "Game server URL", netUrl_, 200);
  else if (id == "room-chat") beginPrompt("room-chat", "Chat message", "", 200);
  else if (id == "room-pass") beginPrompt("room-pass", "Room password (empty for open)", "", 80);
}

void EngineHost::pollPromptResult() {
  if (!promptPending_) return;
  std::string value;
  if (!ieandroid::takePromptResult(&value)) return;
  promptPending_ = false;
  applyPromptResult(value);
}

void EngineHost::applyPromptResult(const std::string& value) {
  if (value != std::string("\x01", 1)) {
    if (promptAction_ == "username") { username_ = value.substr(0, 12); ieandroid::setUsername(username_); }
    else if (promptAction_ == "nwc-uri") nwcUriInput_ = value;
    else if (promptAction_ == "room-password") {
      const std::string key = pendingRoomKey_;
      pendingRoomKey_.clear();
      if (!key.empty()) beginMpJoin(key, value.substr(0, 80));
    }
    else if (promptAction_ == "room-chat") {
      if (!value.empty()) ieandroid::mpSendChat(value);
    }
    else if (promptAction_ == "room-pass") {
      mpCreatePassword_ = value.substr(0, 80);
    }
    else if (promptAction_ == "nwc-uri-connect") { nwcUriInput_ = value; ieandroid::walletConnect(value); }
    else if (promptAction_ == "identity-input") {
      identityInput_ = value;
      identityRevealed_ = false;
      if (ieandroid::importIdentity(value)) {
        identityStatus_ = "identity imported";
        identityInput_.clear();
      } else {
        identityStatus_ = "invalid nsec or hex key";
      }
      refreshServiceState();
    }
    else if (promptAction_ == "social-to") socialTo_ = value.substr(0, 80);
    else if (promptAction_ == "social-body") socialBody_ = value.substr(0, 200);
    else if (promptAction_ == "net-url") netUrl_ = value;
    else if (promptAction_ == "relays") {
      relaysCsv_ = value;
      if (!ieandroid::setRelays(value)) socialStatus_ = "invalid relay list (use ws:// or wss://)";
      else socialStatus_ = "relays updated";
      refreshServiceState();
    } else if (promptAction_ == "wallet-amount") {
      const int amount = std::atoi(value.c_str());
      if (amount > 0) ieandroid::walletMakeInvoice(amount);
      else walletStatus_ = "enter a positive amount";
    }
  }
  if (inMenu()) { paintMenu(); renderer_.setHudImage(hudImage_); }
}

void EngineHost::setGamepadState(float lx, float ly, float rx, float ry, float rt, int buttons,
                                 float hatX, float hatY) {
  const int prev = padButtons_.load();
  if ((buttons & (1 << 3)) && !(prev & (1 << 3))) padPauseLatch_.store(true);
  padLx_.store(lx); padLy_.store(ly); padRx_.store(rx); padRy_.store(ry); padRt_.store(rt);
  padButtons_.store(buttons); padHatX_.store(hatX); padHatY_.store(hatY);
  padActive_ = std::fabs(lx) > 0.05f || std::fabs(ly) > 0.05f || rt > 0.05f || buttons != 0;
}

void EngineHost::setOrientation(float yaw, float pitch, float roll, bool tracking) {
  vrRawYaw_ = yaw; vrRawPitch_ = pitch; vrRawRoll_ = roll; vrTracking_ = tracking;
}

bool EngineHost::currentVrLook(float* yawOut, float* pitchOut, float* rollOut) const {
  *yawOut = *pitchOut = *rollOut = 0.0f;
  if (!vrEnabled_) return false;
  auto wrap = [](float d) {
    d = std::fmod(d + 540.0f, 360.0f);
    if (d < 0) d += 360.0f;
    return d - 180.0f;
  };
  if (vrTracking_) {
    *yawOut = wrap(vrRawYaw_ - vrBaseYaw_);
    *pitchOut = clampf(vrRawPitch_ - vrBasePitch_, -80.0f, 80.0f);
    *rollOut = clampf(vrRawRoll_ - vrBaseRoll_, -90.0f, 90.0f);
    return true;
  }
  *yawOut = clampf(vrDragYaw_, -180.0f, 180.0f);
  *pitchOut = clampf(vrDragPitch_, -80.0f, 80.0f);
  *rollOut = 0.0f;
  return std::fabs(*yawOut) > 0.01f || std::fabs(*pitchOut) > 0.01f;
}

void EngineHost::updateGaze(float dtSeconds) {
  if (!(vrEnabled_ && inMenu() && !promptPending_)) {
    gazeVisible_ = false;
    gazeTarget_.clear();
    gazeDwell_ = 0.0f;
    gazeCooldown_ = 0.0f;
    gazeProgress_ = 0.0f;
    return;
  }
  float yaw = 0.0f, pitch = 0.0f, roll = 0.0f;
  if (!currentVrLook(&yaw, &pitch, &roll)) {
    gazeVisible_ = false;
    gazeTarget_.clear();
    gazeDwell_ = 0.0f;
    gazeProgress_ = 0.0f;
    return;
  }
  gazeVisible_ = true;
  // Web GazeCursor.pxPerDeg: fov pi/4; logical design height 720 -> 360/tan(pi/8)
  // logical pixels per radian, converted to degrees.
  const float ppd = (360.0f / std::tan(kPi / 8.0f)) * (kPi / 180.0f);
  const float dx = 640.0f + yaw * ppd;
  const float dy = 360.0f - pitch * ppd;
  gazeX_ = clampf(dx, 6.0f, 1274.0f);
  gazeY_ = clampf(dy, 6.0f, 714.0f);
  if (gazeCooldown_ > 0.0f) {
    gazeCooldown_ -= dtSeconds;
    gazeProgress_ = 0.0f;
    return;
  }
  std::string hitId;
  for (auto it = regions_.rbegin(); it != regions_.rend(); ++it) {
    if (gazeX_ >= it->x && gazeY_ >= it->y && gazeX_ <= it->x + it->w && gazeY_ <= it->y + it->h) {
      hitId = it->id;
      break;
    }
  }
  if (hitId != gazeTarget_) {
    gazeTarget_ = hitId;
    gazeDwell_ = 0.0f;
  }
  if (hitId.empty()) {
    gazeProgress_ = 0.0f;
    return;
  }
  gazeDwell_ += dtSeconds;
  gazeProgress_ = clampf(gazeDwell_ / std::max(0.5f, dwellTime_), 0.0f, 1.0f);
  if (gazeProgress_ >= 1.0f) {
    gazeProgress_ = 0.0f;
    gazeDwell_ = 0.0f;
    gazeCooldown_ = 0.4f;
    gazeTarget_.clear();
    activateRegion(hitId);
  }
}

void EngineHost::updateVrCamera(RenderCamera* cam) {
  if (!vrEnabled_) { vrLastYaw_ = vrLastPitch_ = vrLastRoll_ = 0.0f; return; }
  float yaw = 0.0f, pitch = 0.0f, roll = 0.0f;
  const bool tracked = currentVrLook(&yaw, &pitch, &roll);
  vrLastYaw_ = yaw; vrLastPitch_ = pitch; vrLastRoll_ = roll;
  if (!tracked) return;
  if (std::fabs(yaw) < 0.01f && std::fabs(pitch) < 0.01f && std::fabs(roll) < 0.01f) return;
  const float rad = kPi / 180.0f;
  ie::Vec3 pos = ie::v3(cam->pos[0], cam->pos[1], cam->pos[2]);
  ie::Vec3 fwd = ie::vnormalize(ie::v3(-cam->view[2], -cam->view[6], -cam->view[10]));
  ie::Vec3 up = ie::vnormalize(ie::v3(cam->view[1], cam->view[5], cam->view[9]));
  ie::Vec3 right = ie::vnormalize(ie::v3(cam->view[0], cam->view[4], cam->view[8]));
  auto rotAxis = [&](const ie::Vec3& v, const ie::Vec3& axis, float ang) {
    const float c = std::cos(ang), s = std::sin(ang);
    return ie::vadd(ie::vadd(ie::vscale(v, c), ie::vscale(ie::vcross(axis, v), s)),
                    ie::vscale(axis, ie::vdot(axis, v) * (1.0f - c)));
  };
  if (std::fabs(yaw) > 0.001f) { fwd = rotAxis(fwd, up, yaw * rad); right = rotAxis(right, up, yaw * rad); }
  if (std::fabs(pitch) > 0.001f) { fwd = rotAxis(fwd, right, pitch * rad); up = rotAxis(up, right, pitch * rad); }
  if (std::fabs(roll) > 0.001f) { right = rotAxis(right, fwd, roll * rad); up = rotAxis(up, fwd, roll * rad); }
  const ie::Vec3 center = ie::vadd(pos, ie::vscale(fwd, 100.0f));
  const float p[3] = {pos.x, pos.y, pos.z};
  const float c[3] = {center.x, center.y, center.z};
  const float u[3] = {up.x, up.y, up.z};
  mat4LookAt(cam->view, p, c, u);
}

// ============================================================================
// Native WebRTC room session glue: EngineHost keeps the waiting-room UI and
// match handoff while Kotlin MpClient owns Nostr/WebRTC signalling/state.
void EngineHost::clearMpRoomLocal() {
  mpConnected_ = false;
  mpSrv_ = false;
  mpHost_ = false;
  mpPaused_ = false;
  mpPausedBy_.clear();
  mpReconnecting_ = false;
  mpMicOn_ = false;
  mpMicLevel_ = 0.0f;
  mpProtected_ = false;
  mpBetAccepted_ = false;
  mpStartCounter_ = 0;
  mpMeIndex_ = 0;
  mpMaxPlayers_ = 8;
  mpBetAmount_ = 0;
  mpBetError_.clear();
  mpSettlement_.clear();
  mpRoomTitle_.clear();
  mpRoomLevel_.clear();
  mpRoomId_.clear();
  mpHostPubkey_.clear();
  mpTeams_.clear();
  mpPlayers_.clear();
  mpBots_.clear();
  mpChat_.clear();
  mpStatus_.clear();
  mpError_.clear();
  mpPhase_.clear();
}

void EngineHost::beginMpJoin(const std::string& key, const std::string& password) {
  if (netActive_ || netJoining_) stopNetGame(false);
  ieandroid::mpLeave();
  mpInRoom_ = true;
  mpMatchStarted_ = false;
  clearMpRoomLocal();
  mpPhase_ = "connecting";
  mpStatus_ = "connecting\xE2\x80\xA6";
  pendingRoomKey_.clear();
  ieandroid::setUsername(username_);
  enterScreen(UiScreen::Room);
  if (!ieandroid::mpJoin(key, password)) {
    mpError_ = "room is no longer listed";
    mpPhase_ = "error";
    mpStatus_.clear();
  } else {
    refreshServiceState();
  }
  paintMenu();
  renderer_.setHudImage(hudImage_);
  LOGI("mp: joining room %s", key.c_str());
}

void EngineHost::leaveMpRoom() {
  if (mpHost_ && mpPhase_ == "waiting" && !mpHostingMatch_ && !netActive_ && !netJoining_) {
    // Back from a hosted waiting room keeps the room, roster, chat and peer
    // connections alive; the lobby shows RETURN TO ROOM (Web rejoinRoom).
    mpInRoom_ = false;
    enterScreen(UiScreen::Multiplayer);
    ieandroid::lobbyRefresh();
    paintMenu();
    renderer_.setHudImage(hudImage_);
    LOGI("mp host: room kept alive, returning to lobby");
    return;
  }
  if (netActive_ || netJoining_ || netOpen_) {
    stopNetGame(true);
  } else {
    ieandroid::mpLeave();
  }
  mpInRoom_ = false;
  mpMatchStarted_ = false;
  mpHost_ = false;
  clearMpRoomLocal();
  enterScreen(UiScreen::Multiplayer);
  ieandroid::lobbyRefresh();
  paintMenu();
  renderer_.setHudImage(hudImage_);
}

void EngineHost::syncHostBots() {
  std::vector<ie::Json> arr;
  for (const auto& e : briefingRoster_) {
    if (e.you) continue;
    ie::Json o = ie::Json::object();
    o.set("name", ie::Json(e.name));
    o.set("team", ie::Json(e.team));
    o.set("ai", ie::Json(e.aiAction.empty() ? "AIGoRandomOffensive" : e.aiAction));
    arr.push_back(std::move(o));
  }
  ie::Json root(std::move(arr));
  ieandroid::mpHostSetBots(root.dump());
}

void EngineHost::beginHostRoom() {
  if (netActive_ || netJoining_) stopNetGame(false);
  ieandroid::mpLeave();
  const ie::Level* lv = levels_.get(mpCreateLevel_);
  if (!lv) { statusMessage_ = "unknown level"; return; }
  const std::string title = lv->name.empty() ? lv->key : lv->name;
  const std::string type = lv->type.empty() ? "CTF" : lv->type;
  std::vector<std::string> teams;
  for (const auto& o : lv->objects) {
    if (o.team.empty() || o.team == "ambient") continue;
    if (std::find(teams.begin(), teams.end(), o.team) == teams.end()) teams.push_back(o.team);
  }
  if (teams.empty()) teams.push_back("team1");
  std::string teamsCsv;
  for (size_t i = 0; i < teams.size(); ++i) {
    if (i) teamsCsv += ",";
    teamsCsv += teams[i];
  }
  mpInRoom_ = true;
  mpMatchStarted_ = false;
  mpHostingMatch_ = false;
  clearMpRoomLocal();
  mpHost_ = true;
  mpConnected_ = true;
  mpPhase_ = "connecting";
  mpStatus_ = "publishing room\xE2\x80\xA6";
  mpRoomLevel_ = lv->key;
  mpRoomTitle_ = title;
  mpProtected_ = !mpCreatePassword_.empty();
  mpMaxPlayers_ = mpCreateMax_;
  mpTeams_.clear();
  for (const auto& t : teams) mpTeams_.push_back(t);
  pendingRoomKey_.clear();
  loadRosterForLevel(mpCreateLevel_);
  std::vector<ie::Json> botArr;
  for (const auto& e : briefingRoster_) {
    if (e.you) continue;
    ie::Json bo = ie::Json::object();
    bo.set("name", ie::Json(e.name));
    bo.set("team", ie::Json(e.team));
    bo.set("ai", ie::Json(e.aiAction.empty() ? "AIGoRandomOffensive" : e.aiAction));
    botArr.push_back(std::move(bo));
  }
  ie::Json botsRoot(std::move(botArr));
  ieandroid::setUsername(username_);
  enterScreen(UiScreen::Room);
  if (!ieandroid::mpHostCreate(mpCreateLevel_, title, type, mpCreateMax_, mpCreatePassword_, teamsCsv,
                               botsRoot.dump())) {
    mpError_ = "could not create the room";
    mpPhase_ = "error";
  }
  refreshServiceState();
  paintMenu();
  renderer_.setHudImage(hudImage_);
  LOGI("mp host: creating room level=%s max=%d protected=%d", mpCreateLevel_.c_str(), mpCreateMax_,
       mpCreatePassword_.empty() ? 0 : 1);
}

void EngineHost::hostSendFrame(const std::string& pubkey, uint16_t type,
                               const std::vector<uint8_t>& payload) {
  const std::vector<uint8_t> frame = ie::proto::encodeFrame(type, payload.data(), payload.size(), true);
  ieandroid::mpHostSend(pubkey, frame);
}

void EngineHost::hostSendError(const std::string& pubkey, const std::string& message) {
  ie::proto::Writer w;
  w.str(message);
  hostSendFrame(pubkey, ie::proto::Error, std::vector<uint8_t>(w.data().begin(), w.data().end()));
}

void EngineHost::hostReleaseShip(HostGuest& g) {
  ie::SpaceShip* ship = g.ship;
  if (!ship) return;
  ship->intelligence.reset();
  if (!g.spawned && g.savedIntelligence) {
    ship->intelligence = std::move(g.savedIntelligence);
    ship->isPlayer = false;
  } else if (g.spawned && ship->team) {
    auto& objs = ship->team->objects;
    objs.erase(std::remove(objs.begin(), objs.end(), ship), objs.end());
    if (game_) game_->map.removeObject(ship);
  }
  g.ship = nullptr;
  g.savedIntelligence.reset();
  g.view.ship = nullptr;
}

void EngineHost::hostHandleJoin(HostGuest& g, const std::vector<uint8_t>& payload) {
  if (!game_ || !hostStream_) return;
  if (g.joined) {
    if (!g.needsRejoin) { hostSendError(g.pubkey, "already joined"); return; }
    // Reconnected guest: keep its ship, clear input history and send a fresh
    // Scene + full snapshot baseline (Web HostSession.reattachGuest).
    g.needsRejoin = false;
    g.input = ie::PlayerInput{};
    g.inputNitro = false;
    g.lastInputMs = hostNowMs();
    if (!g.ship) {
      g.joined = false;
    } else {
      hostStream_->bindPlayer(g.view, g.ship);
      hostSendFrame(g.pubkey, ie::proto::Scene, hostStream_->scene(g.view));
      hostSendFrame(g.pubkey, ie::proto::Snapshot, hostStream_->snapshot(g.view));
      ie::TickEvents empty;
      const std::vector<uint8_t> ev = hostStream_->events(g.view, empty);
      if (!ev.empty()) hostSendFrame(g.pubkey, ie::proto::Events, ev);
      hostSendFrame(g.pubkey, ie::proto::Hud, hostStream_->hud(g.view));
      LOGI("mp host: guest %s (%s) reconnected as ship %u", g.pubkey.c_str(), g.name.c_str(),
           g.view.shipId);
      return;
    }
  }
  ie::proto::Reader r(payload.data(), payload.size());
  std::string levelKey;
  uint8_t flags = 0;
  float distance = 0;
  uint8_t axisXb = 0, axisYb = 0;
  try {
    levelKey = r.str();
    flags = r.u8();
    distance = r.f32();
    axisXb = r.u8();
    axisYb = r.u8();
  } catch (...) {
    hostSendError(g.pubkey, "bad Join frame");
    return;
  }
  (void)flags; (void)distance;
  if (!levelKey.empty() && levelKey != game_->levelKey) {
    hostSendError(g.pubkey, "room is playing " + game_->levelKey);
    return;
  }
  std::string teamName = g.team;
  for (const auto& pl : mpPlayers_) {
    if (pl.pubkey == g.pubkey) { teamName = pl.team; break; }
  }
  if (teamName.empty()) teamName = mpTeams_.empty() ? "team1" : mpTeams_[0];
  ie::Team* team = game_->team(teamName);
  if (!team) team = game_->team("team1");
  if (!team && game_->selected) team = game_->selected->team;
  if (!team && !game_->teams.empty()) team = game_->teams.begin()->second.get();
  if (!team) { hostSendError(g.pubkey, "no team available"); return; }

  std::vector<ie::SpaceShip*> taken;
  for (const auto& kv : hostGuests_) if (kv.second.ship) taken.push_back(kv.second.ship);
  auto isTaken = [&](ie::SpaceShip* s) {
    return std::find(taken.begin(), taken.end(), s) != taken.end();
  };
  ie::SpaceShip* ship = nullptr;
  for (ie::SpaceObject* obj : team->objects) {
    auto* cand = dynamic_cast<ie::SpaceShip*>(obj);
    if (!cand || !cand->active || cand->isPlayer || cand == game_->selected || isTaken(cand)) continue;
    if (!cand->intelligence) continue;
    g.savedIntelligence = std::move(cand->intelligence);
    cand->intelligence = ie::makeHILocal(*game_, cand, &g.input, axisXb != 0, axisYb != 0);
    cand->isPlayer = true;
    ship = cand;
    g.spawned = false;
    break;
  }
  if (!ship) {
    ie::SpaceShip* host = game_->selected;
    if (!host) { hostSendError(g.pubkey, "no ship available"); return; }
    ie::Vec3 pos = ie::vadd(host->pos, ie::vadd(ie::vscale(host->side, 14.0f),
                                                ie::vscale(host->dir, -6.0f)));
    pos.y += 2;
    if (team->base) {
      pos = team->base->pos;
      pos.x += 24.0f;
      pos.y += 6.0f;
    }
    std::unique_ptr<ie::Life> life;
    if (auto* l3 = dynamic_cast<ie::Life3*>(host->life.get())) {
      life = std::make_unique<ie::Life3>(l3->maxLeft(), l3->maxCenter(), l3->maxRight());
    } else if (auto* l1 = dynamic_cast<ie::Life1*>(host->life.get())) {
      life = std::make_unique<ie::Life1>(l1->maxCenter());
    } else {
      life = std::make_unique<ie::Life1>(100);
    }
    auto* created = new ie::SpaceShip(host->physics, *game_, team, pos, host->model,
                                      std::move(life), host->shieldModel);
    game_->own(created);
    created->rot = host->rot;
    created->isPlayer = true;
    created->intelligence = ie::makeHILocal(*game_, created, &g.input, axisXb != 0, axisYb != 0);
    created->update();
    ship = created;
    g.spawned = true;
  }
  if (!ship) { hostSendError(g.pubkey, "no ship available"); return; }
  g.ship = ship;
  g.joined = true;
  g.lastInputMs = hostNowMs();
  g.inputNitro = false;
  hostStream_->bindPlayer(g.view, ship);
  hostSendFrame(g.pubkey, ie::proto::Scene, hostStream_->scene(g.view));
  hostSendFrame(g.pubkey, ie::proto::Snapshot, hostStream_->snapshot(g.view));
  ie::TickEvents empty;
  const std::vector<uint8_t> ev = hostStream_->events(g.view, empty);
  if (!ev.empty()) hostSendFrame(g.pubkey, ie::proto::Events, ev);
  hostSendFrame(g.pubkey, ie::proto::Hud, hostStream_->hud(g.view));
  LOGI("mp host: guest %s (%s) joined as ship %u", g.pubkey.c_str(), g.name.c_str(), g.view.shipId);
}

void EngineHost::processHostFrames() {
  if (!mpHostingMatch_ || !game_ || !hostStream_) return;
  const int64_t now = hostNowMs();
  // Kotlin host-session control events (mid-match link suspend/reconnect).
  for (int evGuard = 0; evGuard < 32; ++evGuard) {
    std::string evJson;
    if (!ieandroid::mpHostPollEvent(&evJson)) break;
    try {
      const ie::Json j = ie::Json::parse(evJson);
      const std::string ev = j["event"].asString();
      const std::string pub = j["pubkey"].asString();
      auto it = hostGuests_.find(pub);
      if (it == hostGuests_.end()) continue;
      if (ev == "suspended") {
        it->second.needsRejoin = true;
        it->second.input = ie::PlayerInput{};
        it->second.inputNitro = false;
        LOGI("mp host: guest %s suspended (match paused)", pub.c_str());
      } else if (ev == "dropped") {
        hostReleaseShip(it->second);
        hostGuests_.erase(it);
        LOGI("mp host: guest %s dropped", pub.c_str());
      }
    } catch (const std::exception& e) {
      LOGE("mp host event parse: %s", e.what());
    }
  }
  for (auto& kv : hostGuests_) {
    HostGuest& g = kv.second;
    if (!g.joined || !g.ship) continue;
    if (now - g.lastInputMs > 1200) g.input = ie::PlayerInput{};
    if (g.inputNitro && g.ship->active) g.ship->launchNitro(1000.0f / 30.0f);
  }
  std::string js;
  int guard = 0;
  while (guard++ < 128 && ieandroid::mpHostPollFrame(&js)) {
    try {
      const ie::Json j = ie::Json::parse(js);
      const std::string from = j["from"].asString();
      if (from.empty()) continue;
      std::vector<uint8_t> bytes;
      if (!decodeBase64(j["data"].asString(), &bytes) || bytes.size() < ie::proto::HEADER_SIZE) continue;
      ie::proto::DecodedFrame df = ie::proto::decodeFrame(bytes.data(), bytes.size());
      auto it = hostGuests_.find(from);
      if (it == hostGuests_.end()) {
        HostGuest g;
        g.pubkey = from;
        g.name = from.substr(0, 8);
        g.team = mpTeams_.empty() ? "team1" : mpTeams_[0];
        for (const auto& pl : mpPlayers_) {
          if (pl.pubkey == from) { g.name = pl.name; g.team = pl.team; break; }
        }
        it = hostGuests_.emplace(from, std::move(g)).first;
      }
      HostGuest& g = it->second;
      switch (df.type) {
        case ie::proto::Join:
          hostHandleJoin(g, df.payload);
          break;
        case ie::proto::Input: {
          if (!g.joined) break;
          ie::proto::Reader r(df.payload.data(), df.payload.size());
          g.input.stickX = r.f32();
          g.input.stickY = r.f32();
          g.input.throttle = r.f32();
          const uint8_t bits = r.u8();
          g.input.fire = (bits & 0x01) != 0;
          g.input.homing = (bits & 0x02) != 0;
          g.input.nitro = (bits & 0x04) != 0;
          g.inputNitro = g.input.nitro;
          g.lastInputMs = now;
          break;
        }
        case ie::proto::Ping: {
          ie::proto::Reader r(df.payload.data(), df.payload.size());
          const uint32_t echo = r.u32();
          ie::proto::Writer w;
          w.u32(echo);
          w.u32(static_cast<uint32_t>(now & 0xffffffff));
          hostSendFrame(from, ie::proto::Pong,
                        std::vector<uint8_t>(w.data().begin(), w.data().end()));
          break;
        }
        case ie::proto::Leave: {
          hostReleaseShip(g);
          hostGuests_.erase(it);
          return;
        }
        default: break;
      }
    } catch (const std::exception& e) {
      LOGI("mp host frame error: %s", e.what());
    }
  }
}

void EngineHost::hostStreamStep() {
  if (!mpHostingMatch_ || !hostStream_ || !game_) return;
  for (auto& kv : hostGuests_) {
    HostGuest& g = kv.second;
    if (!g.joined) continue;
    hostSendFrame(g.pubkey, ie::proto::Snapshot, hostStream_->snapshot(g.view));
    const std::vector<uint8_t> ev = hostStream_->events(g.view, hostTickEvents_);
    if (!ev.empty()) hostSendFrame(g.pubkey, ie::proto::Events, ev);
    hostSendFrame(g.pubkey, ie::proto::Hud, hostStream_->hud(g.view));
  }
  hostTickEvents_ = ie::TickEvents{};
  if (game_->finished && !mpHostResultSent_) {
    mpHostResultSent_ = true;
    const std::vector<uint8_t> res = hostStream_->result();
    for (auto& kv : hostGuests_) {
      if (kv.second.joined) hostSendFrame(kv.second.pubkey, ie::proto::Result, res);
    }
  }
  hostStream_->advanceTick();
}

void EngineHost::endHostMatch(bool sendResult, bool closeRoom) {
  if (!mpHostingMatch_) return;
  if (sendResult && hostStream_ && !mpHostResultSent_) {
    mpHostResultSent_ = true;
    const std::vector<uint8_t> res = hostStream_->result();
    for (auto& kv : hostGuests_) {
      if (kv.second.joined) hostSendFrame(kv.second.pubkey, ie::proto::Result, res);
    }
  }
  if (game_) game_->hooks = nullptr;
  hostStream_.reset();
  hostGuests_.clear();
  hostHooks_ = ie::PlayerHooks{};
  hostTickEvents_ = ie::TickEvents{};
  mpHostingMatch_ = false;
  mpMatchStarted_ = false;
  if (closeRoom) {
    ieandroid::mpLeave();
    mpInRoom_ = false;
    mpConnected_ = false;
  }
  LOGI("mp host: match ended");
}

void EngineHost::startHostMatch() {
  if (!mpInRoom_ || !mpHost_ || mpHostingMatch_) return;
  if (!ieandroid::mpHostStart()) {
    refreshServiceState();
    paintMenu();
    renderer_.setHudImage(hudImage_);
    return;
  }
  std::string lvl = mpRoomLevel_.empty() ? mpCreateLevel_ : mpRoomLevel_;
  if (!levels_.get(lvl)) lvl = netLevel_;
  mpInRoom_ = false;
  mpMatchStarted_ = true;
  applyHostRoster_ = true;
  briefingLevel_ = lvl;
  startLevel(lvl, false);
  applyHostRoster_ = false;
  if (!game_) { endHostMatch(false, true); return; }
  if (!mpPlayers_.empty() && game_->selected) {
    std::string hostTeam;
    for (const auto& pl : mpPlayers_) if (pl.host) { hostTeam = pl.team; break; }
    if (hostTeam.empty()) hostTeam = mpTeams_.empty() ? "team1" : mpTeams_[0];
    ie::Team* team = game_->team(hostTeam);
    ie::SpaceShip* ship = game_->selected;
    if (team && ship->team && team != ship->team) {
      auto& oldObjs = ship->team->objects;
      oldObjs.erase(std::remove(oldObjs.begin(), oldObjs.end(), ship), oldObjs.end());
      ship->team = team;
      team->objects.push_back(ship);
      if (team->base) {
        ship->pos = team->base->pos;
        ship->pos.x += 24.0f;
        ship->pos.y += 6.0f;
        ship->vel = ie::v3(0, 0, 0);
        ship->update();
      }
    }
  }
  hostGuests_.clear();
  hostTickEvents_ = ie::TickEvents{};
  mpHostResultSent_ = false;
  hostStream_ = std::make_unique<ie::MatchStream>(*game_, &models_);
  auto findGuest = [this](const ie::SpaceObject* ship) -> HostGuest* {
    if (!ship) return nullptr;
    for (auto& kv : hostGuests_) if (kv.second.ship == ship) return &kv.second;
    return nullptr;
  };
  hostHooks_.shipSfx = [this, findGuest](ie::SpaceObject* ship, const std::string& name,
                                         float volume, float pan) {
    if (HostGuest* g = findGuest(ship)) {
      g->view.sfx.push_back(ie::SfxEvent{name, volume, pan});
    } else if (game_ && ship == game_->selected) {
      game_->sfx.push_back(ie::SfxEvent{name, volume, pan});
    }
  };
  hostHooks_.shipNotification = [this, findGuest](ie::SpaceObject* ship, const std::string& field) {
    if (HostGuest* g = findGuest(ship)) g->view.voices.push_back(field);
    else if (game_ && (ship == game_->selected || !game_->selected)) game_->setNotification(field);
  };
  hostHooks_.explosionSfx = [this, findGuest](ie::SpaceObject* obj) {
    if (!game_) return;
    auto emit = [&](ie::SpaceShip* viewer, ie::PlayerView* view, bool local) {
      if (!viewer || viewer == obj || !viewer->active) return;
      const ie::Vec3 v = ie::vsub(obj->pos, viewer->pos);
      const float dist = ie::vlen(v) == 0 ? 1.0f : ie::vlen(v);
      const float vol = clampf(1.0f - dist / std::max(1.0f, game_->playerDistance), 0.0f, 1.0f);
      if (vol <= 0) return;
      const char* name = dynamic_cast<ie::Ark*>(obj) ? "addonSound"
                          : dist < game_->playerDistance / 2 ? "closeExplosion"
                                                              : "farExplosion";
      const float pan = clampf(-8.0f * (viewer->side.x * v.x + viewer->side.y * v.y +
                                        viewer->side.z * v.z) / dist, -1.0f, 1.0f);
      if (local) game_->sfx.push_back(ie::SfxEvent{name, vol, pan});
      else if (view) view->sfx.push_back(ie::SfxEvent{name, vol, pan});
    };
    if (dynamic_cast<ie::Ark*>(obj) && game_->selected == obj) {
      game_->sfx.push_back(ie::SfxEvent{"addonSound", 1.0f, 0.0f});
    }
    emit(game_->selected, nullptr, true);
    for (auto& kv : hostGuests_) {
      HostGuest& g = kv.second;
      if (g.joined) emit(g.ship, &g.view, false);
    }
  };
  game_->hooks = &hostHooks_;
  mpHostingMatch_ = true;
  LOGI("mp host: match started level=%s", lvl.c_str());
}

void EngineHost::handleMpRoomTick() {
  if (!mpInRoom_) return;
  if (!mpConnected_ || mpMatchStarted_) return;
  if (!(mpPhase_ == "playing" || mpSrv_)) return;
  if (netJoining_ || netActive_ || netSceneReady_) return;
  // Guest follow-the-host PLAY (or dedicated-server immediate join): the
  // data channel is already open and authenticated; just send Join and wait
  // for the host's Scene frame.
  mpMatchStarted_ = true;
  if (!mpRoomLevel_.empty()) netLevel_ = mpRoomLevel_;
  netJoining_ = true;
  netJoinSent_ = false;
  netOpen_ = true;
  netOpenSeen_ = false;
  netSceneReady_ = false;
  netFinished_ = false;
  netResultShown_ = false;
  netError_.clear();
  netStatus_ = "joining\xE2\x80\xA6";
  netRttMs_ = -1;
  netPingSentAt_ = -1.0;
  netJoinTimer_ = 0.0;
  netInputTimer_ = 0.0;
  netPingTimer_ = 0.0;
  netPingId_ = 1;
  LOGI("mp: match starting level=%s", netLevel_.c_str());
}

// ============================================================================
// Native multiplayer client for the shared C++17 authoritative server. The
// Kotlin adapter only carries the WebSocket binary frames; protocol decoding,
// the synthetic render world, HUD mapping and input encoding live here so the
// wire format stays the shared docs/protocol.md contract.
void EngineHost::netSendJoin() {
  ie::proto::Writer w;
  w.str(netLevel_);
  w.u8(0);  // flags: no smart AI
  w.f32(renderDistance_);
  w.u8(axisX_ ? 1 : 0);
  w.u8(axisY_ ? 1 : 0);
  const auto frame = ie::proto::encodeFrame(ie::proto::Join, w.data().data(), w.size(), false);
  ieandroid::netSend(frame);
}

void EngineHost::netSendInput() {
  float sx = input_.steerX, sy = input_.steerY, thr = input_.throttle;
  bool fire = input_.fire, homing = input_.homing, nitro = input_.nitro;
  auto padAxis = [](float v) {
    const float dz = 0.15f;
    const float a = std::fabs(v) < dz ? 0.0f : (std::fabs(v) - dz) / (1.0f - dz);
    return v < 0 ? -a : a;
  };
  const float plx = padAxis(padLx_.load()), ply = padAxis(padLy_.load());
  const float prt = padRt_.load();
  const int pb = padButtons_.load();
  if (std::fabs(plx) > 0.0f) sx = plx;
  if (std::fabs(ply) > 0.0f) sy = ply;
  if (std::fabs(padHatX_.load()) > 0.5f) sx = padHatX_.load() > 0 ? 1.0f : -1.0f;
  if (std::fabs(padHatY_.load()) > 0.5f) sy = padHatY_.load() > 0 ? 1.0f : -1.0f;
  if (prt > 0.05f) thr = prt;
  if (pb & (1 << 0)) fire = true;
  if (pb & (1 << 1)) homing = true;
  if (pb & (1 << 2)) nitro = true;
  if (screen_ != UiScreen::Game || gameFrozen_) { sx = sy = thr = 0.0f; fire = homing = nitro = false; }
  ie::proto::Writer w;
  w.f32(sx); w.f32(sy); w.f32(thr);
  uint8_t bits = 0;
  if (fire) bits |= 0x01;
  if (homing) bits |= 0x02;
  if (nitro) bits |= 0x04;
  w.u8(bits);
  const auto frame = ie::proto::encodeFrame(ie::proto::Input, w.data().data(), w.size(), false);
  ieandroid::netSend(frame);
  // Keep the plume/engine visual in sync for the locally flown ship.
  if (game_ && game_->selected) {
    auto* ship = dynamic_cast<ie::SpaceShip*>(game_->selected);
    if (ship) ship->accel = ie::vscale(ship->dir, ship->physics->accelMax * thr);
  }
}

bool EngineHost::startNetGame() {
  if (netActive_ || netJoining_) return false;
  if (netUrl_.empty()) {
    netError_ = "enter a game server URL first";
    paintMenu(); renderer_.setHudImage(hudImage_);
    return false;
  }
  netJoining_ = true;
  netJoinSent_ = false;
  netOpenSeen_ = false;
  netOpen_ = false;
  netSceneReady_ = false;
  netResultShown_ = false;
  netFinished_ = false;
  netError_.clear();
  netStatus_ = "connecting\xE2\x80\xA6";
  netRttMs_ = -1;
  netPingSentAt_ = -1.0;
  netJoinTimer_ = 0.0;
  netInputTimer_ = 0.0;
  netPingTimer_ = 0.0;
  netPingId_ = 1;
  ieandroid::netConnect(netUrl_);
  paintMenu(); renderer_.setHudImage(hudImage_);
  LOGI("net: connecting to %s level=%s", netUrl_.c_str(), netLevel_.c_str());
  return true;
}

void EngineHost::stopNetGame(bool sendLeave) {
  if (sendLeave) {
    const auto frame = ie::proto::encodeFrame(ie::proto::Leave, nullptr, 0, false);
    ieandroid::netSend(frame);
  }
  ieandroid::netDisconnect();
  netActive_ = false;
  netJoining_ = false;
  netJoinSent_ = false;
  netOpen_ = false;
  netOpenSeen_ = false;
  netSceneReady_ = false;
  netFinished_ = false;
  mpReconnecting_ = false;
  netObjects_.clear();
  netTeams_.clear();
  netModelAliases_.clear();
  netHudValid_ = false;
  netLifeBars_.clear();
  netShipPct_.clear();
  netHasOutside_ = netHasRespawn_ = false;
  netMissileWarn_ = netLockOn_ = false;
  netStatus_ = "idle";
  mpInRoom_ = false;
  mpMatchStarted_ = false;
}

void EngineHost::netApplyScene(const std::vector<uint8_t>& payload) {
  ie::proto::Reader r(payload.data(), payload.size());
  const uint8_t gameType = r.u8();
  const std::string levelKey = r.str();
  const std::string title = r.str();
  const std::string text = r.str();
  const float mapSize = r.f32();
  const std::string sky = r.str();
  const float matchTimeMs = r.f32();
  netPlayerId_ = r.u32();

  auto g = std::make_unique<ie::Game>(&models_, seed_);
  g->playerDistance = renderDistance_;
  g->gameType = static_cast<ie::GameType>(gameType <= 4 ? gameType : 2);
  g->levelKey = levelKey;
  g->levelTitle = title;
  g->levelText = text;
  g->matchTimeMs = matchTimeMs;
  if (const ie::Level* lv = levels_.get(levelKey)) g->savefile = lv->save;
  if (g->savefile.empty()) g->savefile = levelKey;
  g->map = ie::GameMap(sky.empty() ? "Sky1" : sky, mapSize);
  netHalf_ = mapSize * 0.5f;

  netModelAliases_.clear();
  const uint16_t modelCount = r.u16();
  for (uint16_t i = 0; i < modelCount; ++i) netModelAliases_.push_back(r.str());

  netTeams_.clear();
  struct TeamRec { std::string name; ie::Vec3 color; uint8_t mask; ie::Team* team; };
  std::vector<TeamRec> recs;
  const uint8_t teamCount = r.u8();
  for (uint8_t i = 0; i < teamCount; ++i) {
    TeamRec tr;
    tr.name = r.str();
    tr.color = ie::v3(r.f32(), r.f32(), r.f32());
    tr.mask = r.u8();
    auto ptr = std::make_unique<ie::Team>(tr.name, tr.color);
    tr.team = ptr.get();
    g->teams[tr.name] = std::move(ptr);
    recs.push_back(tr);
    netTeams_.push_back(tr.team);
  }
  for (size_t i = 0; i < recs.size(); ++i) {
    ie::Team* a = recs[i].team;
    for (size_t j = 0; j < recs.size(); ++j) {
      if (i == j) continue;
      if (recs[i].mask & (1u << j)) a->enemys.push_back(recs[j].team);
      else a->allies.push_back(recs[j].team);
    }
  }

  const uint16_t decorCount = r.u16();
  for (uint16_t i = 0; i < decorCount; ++i) {
    const float x = r.f32(), y = r.f32(), z = r.f32(), sc = r.f32();
    auto* d = new ie::Decor(ie::v3(x, y, z), sc);
    g->own(d);
    g->map.live.push_back(d);
  }
  if (r.u8() != 0) {
    g->map.hasSun = true;
    g->map.sunPos = ie::v3(r.f32(), r.f32(), r.f32());
    g->map.sunRadius = r.f32();
  }
  if (r.u8() != 0) {
    g->map.hasRegion = true;
    g->map.regionPos = ie::v3(r.f32(), r.f32(), r.f32());
    g->map.regionRadius = r.f32();
  }
  // Trailing v1 extension: procedural cloud billboards from the shared
  // simulation's visual RNG (browser-hosted/Web WASM matches send them).
  clouds_.clear();
  if (r.remaining() >= 2) {
    const uint16_t cloudCount = r.u16();
    for (uint16_t i = 0; i < cloudCount; ++i) {
      const uint8_t variant = r.u8();
      CloudBillboard c;
      c.variant = variant;
      c.pos = ie::v3(r.f32(), r.f32(), r.f32());
      c.size = r.f32();
      c.alpha = r.f32();
      clouds_.push_back(c);
    }
  }

  game_ = std::move(g);
  netObjects_.clear();
  netHudValid_ = false;
  netLifeBars_.clear();
  netShipPct_.clear();
  netCountdown_ = 0;
  netMatchLeft_ = -1.0f;
  netSelectedId_ = netPlayerId_;
  netFinished_ = false;
  smoke_.clear();
  explosions_.clear();
  fragments_.clear();
  netSmokeTimer_ = 0.0;
  netInputTimer_ = 0.0;
  netPingTimer_ = 0.0;
  netSceneReady_ = true;
  netJoining_ = false;
  netJoinSent_ = false;
  netActive_ = true;
  mpReconnecting_ = false;
  netOpenSeen_ = true;
  netError_.clear();
  netStatus_ = "playing";
  screen_ = UiScreen::Game;
  gameFrozen_ = false;
  pressedRegion_.clear();
  paintHud();
  renderer_.setHudImage(hudImage_);
  LOGI("net: scene ready level=%s teams=%zu models=%zu player=%u", levelKey.c_str(), netTeams_.size(),
       netModelAliases_.size(), netPlayerId_);
}

void EngineHost::netApplySnapshot(const std::vector<uint8_t>& payload) {
  if (!game_) return;
  ie::proto::Reader r(payload.data(), payload.size());
  netTick_ = r.u32();
  struct SpawnRec {
    uint32_t id = 0; uint8_t kind = 0, state = 0; uint16_t modelIdx = 0xffff, teamIdx = 0xffff;
    ie::Vec3 pos; ie::Quat rot; float scale = 1.0f;
  };
  auto readXf = [&](ie::Vec3* pos, ie::Quat* rot, float* scale) {
    const uint16_t qs = r.u16();
    pos->x = ie::proto::dequantPos(r.i16(), netHalf_);
    pos->y = ie::proto::dequantPos(r.i16(), netHalf_);
    pos->z = ie::proto::dequantPos(r.i16(), netHalf_);
    rot->x = ie::proto::dequantRot(r.i16());
    rot->y = ie::proto::dequantRot(r.i16());
    rot->z = ie::proto::dequantRot(r.i16());
    rot->w = ie::proto::dequantRot(r.i16());
    *scale = qs / 256.0f;
  };
  auto applyXf = [](ie::Abstract3D* obj, const ie::Vec3& pos, const ie::Quat& rot, float scale) {
    if (auto* o = dynamic_cast<ie::Object3D*>(obj)) {
      o->pos = pos; o->rot = rot; o->scale = scale; o->update();
    } else if (auto* d = dynamic_cast<ie::Decor*>(obj)) {
      d->pos = pos; d->scale = scale; d->update();
    }
  };
  auto spawnObject = [&](const SpawnRec& sp) -> ie::Abstract3D* {
    auto existing = netObjects_.find(sp.id);
    if (existing != netObjects_.end() && existing->second) {
      ie::Abstract3D* obj = existing->second;
      applyXf(obj, sp.pos, sp.rot, sp.scale);
      if (!obj->active) {
        obj->destroyed = false;
        game_->map.insertObject(obj);
        applyXf(obj, sp.pos, sp.rot, sp.scale);
      }
      return obj;
    }
    const ie::ModelData* model = sp.modelIdx < netModelAliases_.size()
                                     ? models_.get(netModelAliases_[sp.modelIdx]) : nullptr;
    ie::Team* team = sp.teamIdx < netTeams_.size() ? netTeams_[sp.teamIdx]
                    : (netTeams_.empty() ? nullptr : netTeams_[0]);
    ie::Abstract3D* obj = nullptr;
    switch (sp.kind) {
      case ie::proto::WKindShip: {
        if (!team) return nullptr;
        auto* ship = new ie::SpaceShip(&ie::physicsPreset((sp.state & 1) ? "SS1R" : "SS1"), *game_, team,
                                       sp.pos, model, std::make_unique<ie::Life3>(100, 100, 100), nullptr);
        game_->own(ship);
        ship->rot = sp.rot; ship->scale = 1.0f; ship->update();
        if (sp.id == netPlayerId_) { ship->isPlayer = true; game_->selected = ship; }
        obj = ship;
        break;
      }
      case ie::proto::WKindAsteroid: {
        if (!team) return nullptr;
        auto* ast = new ie::Asteroid(game_->map, team, sp.pos, model, std::make_unique<ie::Life1>(100));
        game_->own(ast);
        ast->rot = sp.rot; ast->scale = sp.scale; ast->update();
        obj = ast;
        break;
      }
      case ie::proto::WKindAddon: {
        if (!team) return nullptr;
        ie::Vec3 col = ie::v3(1, 0, 0);
        if (sp.state == 1) col = ie::v3(0.2f, 1, 0.2f);
        else if (sp.state == 2) col = ie::v3(1, 0.55f, 0);
        else if (sp.state == 3) col = ie::v3(0.4f, 0.6f, 1);
        auto* addon = new ie::Addon(*game_, team, sp.pos, model, col, static_cast<ie::AddonKind>(sp.state & 3),
                                    game_->map);
        game_->own(addon);
        addon->rot = sp.rot; addon->scale = sp.scale; addon->update();
        obj = addon;
        break;
      }
      case ie::proto::WKindBase: {
        if (!team) return nullptr;
        auto* base = new ie::Base(game_->map, team, sp.pos, model, sp.scale);
        game_->own(base);
        base->rot = sp.rot; base->scale = sp.scale; base->update();
        obj = base;
        break;
      }
      case ie::proto::WKindFlag: {
        if (!team || !team->base) return nullptr;
        auto* flag = new ie::Flag(*game_, *team->base, model);
        game_->own(flag);
        flag->rot = sp.rot; flag->scale = sp.scale; flag->update();
        obj = flag;
        break;
      }
      case ie::proto::WKindBullet:
      case ie::proto::WKindMissile: {
        if (!team) return nullptr;
        ie::SpaceObject* launcher = game_->selected;
        if (!launcher) {
          for (const auto& kv : netObjects_) {
            if (auto* so = dynamic_cast<ie::SpaceObject*>(kv.second)) { launcher = so; break; }
          }
        }
        if (!launcher) return nullptr;
        ie::Bullet* b = nullptr;
        if (sp.kind == ie::proto::WKindMissile) {
          b = new ie::HomingMissile(*game_, model, launcher, sp.pos, 2000);
        } else {
          const ie::Quat rq = sp.rot;
          b = new ie::Bullet(*game_, model, launcher, sp.pos, ie::dirFromQuat(ie::qnormalize(rq)));
        }
        game_->own(b);
        b->team = team; b->pos = sp.pos; b->rot = sp.rot; b->scale = sp.scale; b->update();
        obj = b;
        break;
      }
      case ie::proto::WKindArk: {
        if (!team) return nullptr;
        auto* ark = new ie::Ark(game_->map, team, sp.pos, model);
        game_->own(ark);
        ark->rot = sp.rot; ark->scale = sp.scale; ark->update();
        obj = ark;
        break;
      }
      case ie::proto::WKindBillboard: {
        auto* dec = new ie::Decor(sp.pos, sp.scale);
        game_->own(dec);
        game_->map.live.push_back(dec);
        obj = dec;
        break;
      }
      default: break;
    }
    if (obj) {
      obj->id = static_cast<int>(sp.id);
      obj->active = true;
      netObjects_[sp.id] = obj;
    }
    return obj;
  };

  const uint16_t spawnCount = r.u16();
  std::vector<SpawnRec> spawns(spawnCount);
  for (uint16_t i = 0; i < spawnCount; ++i) {
    SpawnRec& sp = spawns[i];
    sp.id = r.u32(); sp.kind = r.u8(); sp.state = r.u8();
    sp.modelIdx = r.u16(); sp.teamIdx = r.u16();
    readXf(&sp.pos, &sp.rot, &sp.scale);
  }
  // Bases must exist before flags bind to them; everything else spawns first.
  for (const SpawnRec& sp : spawns) if (sp.kind != ie::proto::WKindFlag) spawnObject(sp);
  for (const SpawnRec& sp : spawns) if (sp.kind == ie::proto::WKindFlag) spawnObject(sp);

  const uint16_t poseCount = r.u16();
  for (uint16_t i = 0; i < poseCount; ++i) {
    const uint32_t id = r.u32();
    ie::Vec3 pos; ie::Quat rot; float scale = 1.0f;
    readXf(&pos, &rot, &scale);
    auto it = netObjects_.find(id);
    if (it != netObjects_.end() && it->second && it->second->active) applyXf(it->second, pos, rot, scale);
  }
  const uint16_t removalCount = r.u16();
  for (uint16_t i = 0; i < removalCount; ++i) {
    const uint32_t id = r.u32();
    auto it = netObjects_.find(id);
    if (it != netObjects_.end() && it->second && it->second->active) {
      if (it->second == game_->selected) { /* keep selected pointer for respawn camera */ }
      game_->map.removeObject(it->second);
      it->second->destroyed = true;
    }
  }
}

void EngineHost::netApplyEvents(const std::vector<uint8_t>& payload) {
  if (!game_) return;
  ie::proto::Reader r(payload.data(), payload.size());
  static const char* kSfx[] = {"button", "missileSound", "bulletSound", "hitSound",
                               "addonSound", "farExplosion", "closeExplosion", "absorbSound"};
  static const char* kVoice[] = {"welcome", "youLost", "objectiveCompleted", "criticalDamage",
                                 "incomingHomingMissile", "leavingFieldOfBattle", "missileIncoming",
                                 "newEnemyWave", "youWereTeleported", "ourFlagWasStolen", "targetAquired",
                                 "teleported", "warning", "ourTeamHasTheFlag", "enemyTeamHasTheFlag",
                                 "ourTeamRecoveredTheFlag", "enemyTeamRecoveredTheFlag"};
  const uint16_t count = r.u16();
  for (uint16_t i = 0; i < count; ++i) {
    const uint8_t type = r.u8();
    if (type == ie::proto::EvSound) {
      const uint8_t id = r.u8(); const uint8_t vol = r.u8(); const int8_t pan = r.i8();
      if (id < sizeof(kSfx) / sizeof(kSfx[0])) ieAudioPlay(kSfx[id], vol / 255.0f, pan / 127.0f);
    } else if (type == ie::proto::EvVoice) {
      const uint8_t id = r.u8();
      if (id < sizeof(kVoice) / sizeof(kVoice[0])) {
        const std::string field = kVoice[id];
        auto fit = voiceFiles_.find(field);
        if (fit != voiceFiles_.end() && !fit->second.empty()) ieAudioPlay(fit->second, 1.0f, 0.0f);
        auto tit = voiceTexts_.find(field);
        if (tit != voiceTexts_.end()) {
          game_->notificationText = tit->second;
          game_->notificationTime = 3000.0f;
        }
      }
    } else if (type == ie::proto::EvExplosion) {
      const float x = ie::proto::dequantPos(r.i16(), netHalf_);
      const float y = ie::proto::dequantPos(r.i16(), netHalf_);
      const float z = ie::proto::dequantPos(r.i16(), netHalf_);
      const float scale = r.f32();
      const uint16_t life = r.u16();
      const uint8_t smoke = r.u8(); (void)r.u8(); (void)r.u16(); (void)r.u32();
      ExplosionFx fx;
      fx.pos = ie::v3(x, y, z); fx.scale = scale; fx.life = life > 0 ? life : 650.0f;
      explosions_.push_back(fx);
      const int smokeN = std::min<int>(smoke > 0 ? smoke : std::max(2, static_cast<int>(std::lround(2 + scale * 2))), 24);
      for (int k = 0; k < smokeN && smoke_.size() < 420; ++k) {
        const float a = nextFxRandom() * 2.0f * kPi;
        const float b = (nextFxRandom() - 0.5f) * kPi;
        const float dx = std::cos(a) * std::cos(b), dy = std::sin(b), dz = std::sin(a) * std::cos(b);
        const float off = scale * 0.45f;
        const float vel = scale * (1.2f + nextFxRandom() * 2.4f);
        spawnSmoke(x + dx * off, y + dy * off, z + dz * off, dx * vel, dy * vel, dz * vel,
                   scale * 0.3f, scale * (1.1f + nextFxRandom() * 1.2f),
                   900.0f + nextFxRandom() * 500.0f, 0.95f, 0.8f);
      }
    } else break;
  }
}

void EngineHost::netApplyHud(const std::vector<uint8_t>& payload) {
  if (!game_) return;
  ie::proto::Reader r(payload.data(), payload.size());
  (void)r.u32();  // tick
  netMatchLeft_ = r.f32();
  netCountdown_ = r.u8();
  netDeathCause_ = r.str();
  const uint8_t lifeCount = r.u8();
  netLifeBars_.clear();
  for (uint8_t i = 0; i < lifeCount; ++i) {
    const float v = r.f32(), m = r.f32();
    netLifeBars_.push_back({v, m});
  }
  netHasOutside_ = r.u8() != 0;
  if (netHasOutside_) { netOutsideLeft_ = r.f32(); netOutsideTotal_ = r.f32(); }
  netHasRespawn_ = r.u8() != 0;
  if (netHasRespawn_) { netRespawnLeft_ = r.f32(); netRespawnTotal_ = r.f32(); }
  netSpeed_ = r.f32();
  netMissileWarn_ = r.u8() != 0;
  netLockOn_ = r.u8() != 0;
  netHomings_ = r.u8();
  netNitroPct_ = r.u8();
  const uint8_t teamCount = r.u8();
  for (uint8_t i = 0; i < teamCount; ++i) {
    const std::string name = r.str();
    const float points = r.f32(), kills = r.f32(), hillMs = r.f32(), timeMs = r.f32();
    auto it = game_->teams.find(name);
    if (it != game_->teams.end()) {
      it->second->points = points;
      it->second->kills = kills;
      it->second->hillMs = hillMs;
      it->second->timeMs = timeMs;
    }
  }
  const uint8_t shipCount = r.u8();
  netShipPct_.clear();
  for (uint8_t i = 0; i < shipCount; ++i) {
    const uint32_t id = r.u32(); const uint8_t pct = r.u8();
    netShipPct_[id] = pct;
  }
  netSelectedId_ = r.u32();
  (void)r.u8();  // finished
  netHudValid_ = true;
  if (auto* ship = dynamic_cast<ie::SpaceShip*>(game_->selected)) {
    ship->homings = netHomings_;
    ship->nitro = netNitroPct_ / 100.0f * 3000.0f;
  }
}

void EngineHost::netApplyResult(const std::vector<uint8_t>& payload) {
  ie::proto::Reader r(payload.data(), payload.size());
  resultWon_ = r.u8() != 0;
  resultReward_ = r.str();
  resultMessage_ = r.str();
  resultDraw_ = resultReward_ == "Draw";
  netResultShown_ = true;
  netFinished_ = true;
  stopNetGame(false);
  startLevel("background", true);
  screen_ = UiScreen::Result;
  paintResult();
  renderer_.setHudImage(hudImage_);
}

void EngineHost::updateNet(float dtSeconds) {
  if (dtSeconds < 0) dtSeconds = 0;
  if (dtSeconds > 0.1f) dtSeconds = 0.1f;
  if (!mpPaused_) gameTime_ += dtSeconds;
  auto showConnectionLost = [&]() {
    mpReconnecting_ = false;
    resultWon_ = false; resultDraw_ = false; resultReward_ = "Defeat";
    resultMessage_ = "Connection lost";
    stopNetGame(false);
    startLevel("background", true);
    screen_ = UiScreen::Result;
    paintResult();
    renderer_.setHudImage(hudImage_);
  };
  std::vector<uint8_t> frame;
  int guard = 0;
  while (guard++ < 40 && ieandroid::netPollFrame(&frame)) {
    if (frame.size() < ie::proto::HEADER_SIZE) continue;
    try {
      const ie::proto::DecodedFrame df = ie::proto::decodeFrame(frame.data(), frame.size());
      switch (df.type) {
        case ie::proto::Scene: netApplyScene(df.payload); break;
        case ie::proto::Snapshot: if (netActive_) netApplySnapshot(df.payload); break;
        case ie::proto::Events: if (netActive_) netApplyEvents(df.payload); break;
        case ie::proto::Hud: if (netActive_) netApplyHud(df.payload); break;
        case ie::proto::Pong: {
          ie::proto::Reader pr(df.payload.data(), df.payload.size());
          (void)pr.u32(); (void)pr.u32();
          if (netPingSentAt_ > 0.0) {
            const double rtt = (nowSeconds() - netPingSentAt_) * 1000.0;
            netRttMs_ = static_cast<int>(std::max(0.0, std::min(9999.0, rtt)));
            netPingSentAt_ = -1.0;
          }
          break;
        }
        case ie::proto::Result: netApplyResult(df.payload); return;
        case ie::proto::Error: {
          ie::proto::Reader er(df.payload.data(), df.payload.size());
          const std::string msg = er.str();
          if (netJoining_) {
            netError_ = msg;
            netStatus_ = "error";
            ieandroid::netDisconnect();
            netJoining_ = false;
            netJoinSent_ = false;
            netOpen_ = false;
            paintMenu();
            renderer_.setHudImage(hudImage_);
          } else if (netActive_) {
            resultWon_ = false; resultDraw_ = false; resultReward_ = "Defeat";
            resultMessage_ = msg.empty() ? "Server error" : msg;
            stopNetGame(false);
            startLevel("background", true);
            screen_ = UiScreen::Result;
            paintResult();
            renderer_.setHudImage(hudImage_);
            return;
          }
          break;
        }
        default: break;
      }
    } catch (const std::exception& e) {
      netError_ = std::string("protocol error: ") + e.what();
    }
  }
  if (mpReconnecting_ && mpPhase_ == "error") {
    LOGI("mp guest: reconnect failed: %s", mpError_.c_str());
    showConnectionLost();
    return;
  }
  if (netJoining_) {
    netJoinTimer_ += dtSeconds;
    if (netOpen_) {
      if (!netJoinSent_) {
        netSendJoin();
        netJoinSent_ = true;
        netStatus_ = "joining\xE2\x80\xA6";
        netJoinTimer_ = 0.0;
      } else if (netJoinTimer_ > 15.0) {
        if (mpReconnecting_) {
          showConnectionLost();
          return;
        }
        netError_ = "timeout waiting for the Scene frame";
        netStatus_ = "error";
        ieandroid::netDisconnect();
        netJoining_ = false;
        netJoinSent_ = false;
        netOpen_ = false;
        paintMenu();
        renderer_.setHudImage(hudImage_);
      }
    } else if (!netError_.empty()) {
      if (mpReconnecting_) {
        showConnectionLost();
        return;
      }
      netStatus_ = "error";
      ieandroid::netDisconnect();
      netJoining_ = false;
      netJoinSent_ = false;
      paintMenu();
      renderer_.setHudImage(hudImage_);
    }
    return;
  }
  if (!netActive_) return;
  if (netOpen_) netOpenSeen_ = true;
  if (netOpenSeen_ && !netOpen_ && screen_ != UiScreen::Result) {
    if (!mpHost_ && !mpSrv_ && mpInRoom_ && mpPhase_ == "playing" && !mpReconnecting_ && !netFinished_) {
      // Browser-hosted room guest: the host froze the match waiting for us.
      // Re-run the room join here (Web GameCanvas.reconnectMatch) instead of
      // taking the 'Connection lost' defeat.
      mpReconnecting_ = true;
      netJoining_ = true;
      netJoinSent_ = false;
      netOpen_ = false;
      netOpenSeen_ = false;
      netSceneReady_ = false;
      netFinished_ = false;
      netResultShown_ = false;
      netError_.clear();
      netStatus_ = "reconnecting\xE2\x80\xA6";
      netJoinTimer_ = 0.0;
      netPingSentAt_ = -1.0;
      netRttMs_ = -1;
      if (ieandroid::mpReconnectGuest()) LOGI("mp guest: reconnecting to room");
      else showConnectionLost();
      return;
    }
    if (!netFinished_) {
      showConnectionLost();
      return;
    }
  }
  if (!netActive_) return;
  if (mpPaused_ && !mpReconnecting_) return;
  updateEffects(dtSeconds * 1000.0f);
  if (game_) {
    if (game_->notificationTime > 0) game_->notificationTime -= dtSeconds * 1000.0f;
    // Engine smoke trails for the synthetic ships (client-side, same as local).
    netSmokeTimer_ += dtSeconds;
    const float netSmokeStep = qualityLevel_ <= 0 ? 0.055f : (qualityLevel_ == 1 ? 0.085f : 0.12f);
    if (billboards_ && netSmokeTimer_ >= netSmokeStep && screen_ == UiScreen::Game) {
      netSmokeTimer_ = 0.0;
      for (ie::Abstract3D* obj : game_->map.live) {
        auto* ship = dynamic_cast<ie::SpaceShip*>(obj);
        if (!ship || !ship->active || smoke_.size() >= 360) continue;
        const float speed = ie::vlen(ship->vel);
        if (speed < 1.0f) continue;
        const float frac = std::min(1.0f, speed / std::max(1.0f, ship->physics->velMax));
        const float jitter = (nextFxRandom() - 0.5f) * 0.5f;
        const ie::Vec3 pos = ie::v3(
            ship->lastPos.x - ship->dir.x * 0.9f + ship->side.x * jitter,
            ship->lastPos.y - ship->dir.y * 0.9f + ship->side.y * jitter,
            ship->lastPos.z - ship->dir.z * 0.9f + ship->side.z * jitter);
        spawnSmoke(pos.x, pos.y, pos.z, ship->vel.x * 0.05f, ship->vel.y * 0.05f, ship->vel.z * 0.05f,
                   0.35f, 2.3f + 1.5f * frac, 1600.0f, frac, 0.6f);
      }
    }
  }
  if (screen_ == UiScreen::Paused) {
    netInputTimer_ += dtSeconds;
    if (netInputTimer_ >= 0.25) { netInputTimer_ = 0.0; netSendInput(); }
  } else if (screen_ == UiScreen::Game) {
    netInputTimer_ += dtSeconds;
    if (netInputTimer_ >= 1.0 / 30.0) { netInputTimer_ = 0.0; netSendInput(); }
    netPingTimer_ += dtSeconds;
    if (netPingTimer_ >= 2.0) {
      netPingTimer_ = 0.0;
      ie::proto::Writer w; w.u32(netPingId_++);
      const auto f = ie::proto::encodeFrame(ie::proto::Ping, w.data().data(), w.size(), false);
      netPingSentAt_ = nowSeconds();
      ieandroid::netSend(f);
    }
  }
}

// ============================================================================
void EngineHost::tick(float dtSeconds) {
  if (!game_) return;
  if (captureFrozen_) dtSeconds = 0.0f;
  updateParty(dtSeconds * 1000.0f);
  applyTeamColorsToGame();
  if (statusTimer_ > 0) {
    statusTimer_ -= dtSeconds;
    if (statusTimer_ <= 0) statusMessage_.clear();
  }
  if (vrEnabled_) updateGaze(dtSeconds);
  // Gamepad Start button: toggle pause/resume. The latch is set on the Java
  // thread when Start transitions down, so even a very short press between
  // two native ticks is never lost.
  if (padPauseLatch_.exchange(false)) {
    if (screen_ == UiScreen::Game) {
      goBackScreen();
      return;
    }
    if (screen_ == UiScreen::Paused) {
      screen_ = UiScreen::Game;
      gameFrozen_ = false;
      paintHud();
      renderer_.setHudImage(hudImage_);
      return;
    }
  }
  if (screen_ == UiScreen::Room) {
    handleMpRoomTick();
    if (netActive_ || netJoining_) {
      updateNet(dtSeconds);
      applyTeamColorsToGame();
    } else {
      gameTime_ += dtSeconds;
    }
    return;
  }
  if (netActive_ || netJoining_) {
    updateNet(dtSeconds);
    applyTeamColorsToGame();
    return;
  }
  if (screen_ == UiScreen::Paused || gameFrozen_) return;
  if (mpHostingMatch_ && mpPaused_) {
    // Network pause: a guest dropped mid-match; freeze the shared simulation
    // while keeping host frames/events flowing so reconnect/drop works.
    processHostFrames();
    accumulator_ = 0.0;
    return;
  }
  if (mpHostingMatch_) processHostFrames();
  if (screen_ == UiScreen::Game) {
    auto padAxis = [](float v) {
      const float dz = 0.15f;
      const float a = std::fabs(v) < dz ? 0.0f : (std::fabs(v) - dz) / (1.0f - dz);
      return v < 0 ? -a : a;
    };
    float sx = input_.steerX, sy = input_.steerY, thr = input_.throttle;
    bool fire = input_.fire, homing = input_.homing, nitro = input_.nitro;
    const float plx = padAxis(padLx_.load()), ply = padAxis(padLy_.load());
    const float prt = padRt_.load();
    const int pb = padButtons_.load();
    if (std::fabs(plx) > 0.0f) sx = plx;
    if (std::fabs(ply) > 0.0f) sy = ply;
    if (std::fabs(padHatX_.load()) > 0.5f) sx = padHatX_.load() > 0 ? 1.0f : -1.0f;
    if (std::fabs(padHatY_.load()) > 0.5f) sy = padHatY_.load() > 0 ? 1.0f : -1.0f;
    if (prt > 0.05f) thr = prt;
    if (pb & (1 << 0)) fire = true;
    if (pb & (1 << 1)) homing = true;
    if (pb & (1 << 2)) nitro = true;
    game_->input.stickX = sx;
    game_->input.stickY = sy;
    game_->input.throttle = thr;
    game_->input.fire = fire;
    game_->input.homing = homing;
    game_->input.nitro = nitro;
    game_->axisX = axisX_;
    game_->axisY = axisY_;
  }
  if (dtSeconds < 0) dtSeconds = 0;
  if (dtSeconds > 0.1f) dtSeconds = 0.1f;
  accumulator_ += dtSeconds;
  const double step = 1.0 / 30.0;
  int steps = 0;
  bool finishedNow = false;
  while (accumulator_ >= step && steps < 4) {
    const bool hostStep = mpHostingMatch_ && hostStream_ != nullptr;
    if (hostStep) processHostFrames();
    game_->update(static_cast<float>(step * 1000.0));
    if (game_ && game_->gameType == ie::GameType::BACK && screen_ != UiScreen::Game)
      spinBackdropObjects(*game_, static_cast<float>(step * 1000.0));
    if (hostStep) {
      hostTickEvents_.voices = game_->voices;
      hostTickEvents_.sfx = game_->sfx;
      hostTickEvents_.explosions = game_->explosions;
    }
    if (screen_ == UiScreen::Game) {
      if (debugFinish_ && game_ && !game_->finished && game_->gameType != ie::GameType::BACK &&
          game_->startCountdownMs <= 0.0f && ghostRecords_.size() >= 180) {
        debugFinish_ = false;
        game_->resultSet = true;
        game_->resultWon = true;
        game_->resultReward = "Gold";
        game_->resultMessage.clear();
        game_->finished = true;
        LOGI("debug.ie.finish: forcing victory on level=%s (ghost records=%zu)", levelKey_.c_str(),
             ghostRecords_.size());
      }
      if (game_->finished && game_->resultSet) {
        if (hostStep) hostStreamStep();
        finishedNow = true;
        break;
      }
      captureGhost();
      consumeGameEvents();
    }
    if (hostStep) hostStreamStep();
    accumulator_ -= step;
    ++steps;
  }
  if (finishedNow) {
    if (mpHostingMatch_) {
      ieandroid::mpHostSettle(game_->resultWon, game_->resultReward == "Draw");
      endHostMatch(true, true);
    }
    resultWon_ = game_->resultWon;
    resultReward_ = game_->resultReward;
    resultMessage_ = game_->resultMessage;
    resultDraw_ = resultReward_ == "Draw";
    saveScoreAndPublish();
    if (resultWon_ && !ghostRecords_.empty()) {
      if (const ie::Level* lv = levels_.get(levelKey_)) {
        if (!lv->importGhost.empty()) saveGhost(lv->importGhost);
      }
    }
    // Web hands over to the result route, whose backdrop is the menu scene.
    startLevel("background", true);
    screen_ = UiScreen::Result;
    paintResult();
    renderer_.setHudImage(hudImage_);
    return;
  }
  applyTeamColorsToGame();
  gameTime_ += dtSeconds;
  if (screen_ == UiScreen::Game) {
    const float dtMs = dtSeconds * 1000.0f;
    updateEffects(dtMs);
    // Ship engine smoke trails.
    shipSmokeAccum_ += dtSeconds;
    missileSmokeAccum_ += dtSeconds;
    const float smokeStep = qualityLevel_ <= 0 ? 0.055f : (qualityLevel_ == 1 ? 0.085f : 0.12f);
    if (billboards_ && shipSmokeAccum_ >= smokeStep) {
      shipSmokeAccum_ = 0.0f;
      Frustum fr{};
      float vp[16];
      mat4Mul(vp, lastCam_.proj, lastCam_.view);
      extractFrustum(vp, &fr);
      for (ie::Abstract3D* obj : game_->map.live) {
        auto* ship = dynamic_cast<ie::SpaceShip*>(obj);
        if (!ship || !ship->active || smoke_.size() >= 360) continue;
        const float speed = ie::vlen(ship->vel);
        if (speed < 1.0f) continue;
        if (!sphereVisible(fr, ship->sx, ship->sy, ship->sz, ship->sradius)) continue;
        const float speedFrac = std::min(1.0f, speed / std::max(1.0f, ship->physics->velMax));
        const float jitter = (nextFxRandom() - 0.5f) * 0.5f;
        const ie::Vec3 pos = ie::v3(
            ship->lastPos.x - ship->dir.x * 0.9f + ship->side.x * jitter - ship->up.x * 0.12f,
            ship->lastPos.y - ship->dir.y * 0.9f + ship->side.y * jitter - ship->up.y * 0.12f,
            ship->lastPos.z - ship->dir.z * 0.9f + ship->side.z * jitter - ship->up.z * 0.12f);
        spawnSmoke(pos.x, pos.y, pos.z, ship->vel.x * 0.05f, ship->vel.y * 0.05f, ship->vel.z * 0.05f,
                   0.35f, 2.3f + 1.5f * speedFrac, 1600.0f, speedFrac, 0.6f);
        if (!smoke_.empty() && ship->team) {
          smoke_.back().tint[0] = ship->team->color.x;
          smoke_.back().tint[1] = ship->team->color.y;
          smoke_.back().tint[2] = ship->team->color.z;
        }
      }
    }
    if (billboards_ && missileSmokeAccum_ >= smokeStep) {
      missileSmokeAccum_ = 0.0f;
      for (ie::Abstract3D* obj : game_->map.live) {
        auto* m = dynamic_cast<ie::HomingMissile*>(obj);
        if (!m || !m->active || smoke_.size() >= 360) continue;
        spawnSmoke(m->pos.x - m->dir.x * 3.0f, m->pos.y - m->dir.y * 3.0f, m->pos.z - m->dir.z * 3.0f,
                   m->vel.x * 0.05f, m->vel.y * 0.05f, m->vel.z * 0.05f,
                   0.2f, 1.3f, 1100.0f, 0.9f, 0.6f);
      }
    }
  } else if (inMenu()) {
    // Menu background updates as a BACK scene.
  }
}


float EngineHost::nextFxRandom() {
  fxSeed_ = fxSeed_ * 1664525u + 1013904223u;
  return static_cast<float>(static_cast<double>(fxSeed_) / 4294967296.0);
}

void EngineHost::spawnSmoke(float x, float y, float z, float vx, float vy, float vz,
                            float size0, float size1, float life, float alpha, float turbulence) {
  if (static_cast<int>(smoke_.size()) >= smokeLimit()) return;
  SmokeParticle p;
  p.pos = ie::v3(x, y, z);
  p.vel = ie::v3(vx, vy, vz);
  p.size0 = size0;
  p.size1 = size1;
  p.life = life;
  p.alpha0 = alpha;
  p.turbulence = turbulence;
  p.seed = (nextFxRandom() * 1000.0f) / 37.0f;
  smoke_.push_back(p);
}

void EngineHost::consumeGameEvents() {
  if (!game_) return;
  for (const ie::ExplosionEvent& ev : game_->explosions) {
    ExplosionFx fx;
    fx.pos = ev.pos;
    fx.scale = ev.scale;
    fx.life = ev.life > 0 ? ev.life : 650.0f;
    explosions_.push_back(fx);
    if (ev.debris > 0 && ev.debrisModel) {
      const int n = std::min(ev.debris, 16);
      for (int i = 0; i < n && fragments_.size() < 128; ++i) {
        const float r1 = nextFxRandom() * 2.0f - 1.0f;
        const float r2 = nextFxRandom() * 2.0f - 1.0f;
        const float r3 = nextFxRandom() * 2.0f - 1.0f;
        const float l = std::sqrt(r1 * r1 + r2 * r2 + r3 * r3) + 1e-6f;
        FragmentFx ff;
        ff.pos = ev.pos;
        const float speed = ev.scale * (6.0f + nextFxRandom() * 8.0f);
        ff.vel = ie::v3((r1 / l) * speed, (r2 / l) * speed, (r3 / l) * speed);
        ff.model = ev.debrisModel;
        ff.scale = ev.scale * (0.18f + nextFxRandom() * 0.22f);
        ff.life = 700.0f + nextFxRandom() * 500.0f;
        fragments_.push_back(ff);
      }
    }
    int count = ev.smoke > 0 ? ev.smoke : std::max(2, static_cast<int>(std::lround(2 + ev.scale * 2)));
    count = std::min(count, 24);
    for (int i = 0; i < count && smoke_.size() < 420; ++i) {
      const float a = nextFxRandom() * 2.0f * kPi;
      const float b = (nextFxRandom() - 0.5f) * kPi;
      const float dx = std::cos(a) * std::cos(b);
      const float dy = std::sin(b);
      const float dz = std::sin(a) * std::cos(b);
      const float off = ev.scale * 0.45f;
      const float vel = ev.scale * (1.2f + nextFxRandom() * 2.4f);
      spawnSmoke(ev.pos.x + dx * off, ev.pos.y + dy * off, ev.pos.z + dz * off,
                 dx * vel, dy * vel, dz * vel,
                 ev.scale * 0.3f, ev.scale * (1.1f + nextFxRandom() * 1.2f),
                 900.0f + nextFxRandom() * 500.0f, 0.95f, 0.8f);
    }
  }
  for (const std::string& field : game_->voices) {
    auto fit = voiceFiles_.find(field);
    if (fit != voiceFiles_.end() && !fit->second.empty()) {
      ieAudioPlay(fit->second, 1.0f, 0.0f);
    }
    auto tit = voiceTexts_.find(field);
    if (tit != voiceTexts_.end() && !tit->second.empty()) {
      game_->notificationText = tit->second;
      game_->notificationTime = 3000.0f;
    }
  }
  for (const ie::SfxEvent& ev : game_->sfx) {
    if (!ev.name.empty()) ieAudioPlay(ev.name, clampf(ev.volume, 0.0f, 1.0f), clampf(ev.pan, -1.0f, 1.0f));
  }
  game_->explosions.clear();
  game_->sfx.clear();
  game_->voices.clear();
}

void EngineHost::updateEffects(float dtMs) {
  const float dt = dtMs / 1000.0f;
  for (SmokeParticle& p : smoke_) {
    p.elapsed += dtMs;
    p.pos = ie::vadd(p.pos, ie::vscale(p.vel, dt));
    p.vel = ie::vscale(p.vel, std::max(0.0f, 1.0f - 2.2f * dt));
    p.vel.y += 0.9f * dt;
  }
  smoke_.erase(std::remove_if(smoke_.begin(), smoke_.end(),
                              [](const SmokeParticle& p) { return p.elapsed >= p.life; }),
               smoke_.end());
  for (ExplosionFx& fx : explosions_) fx.elapsed += dtMs;
  explosions_.erase(std::remove_if(explosions_.begin(), explosions_.end(),
                                   [](const ExplosionFx& fx) { return fx.elapsed >= fx.life; }),
                    explosions_.end());
  // Debris fragments: Web Fragment uses P.FRAG (velMax 30, model friction 1)
  // with a random linear velocity and no rotation.
  for (FragmentFx& f : fragments_) {
    f.elapsed += dtMs;
    f.vel = ie::vscale(f.vel, std::max(0.0f, 1.0f - dt));
    const float vmax = 30.0f;
    const float vl = ie::vlen(f.vel);
    if (vl > vmax) f.vel = ie::vscale(f.vel, vmax / vl);
    f.pos = ie::vadd(f.pos, ie::vscale(f.vel, dt));
  }
  fragments_.erase(std::remove_if(fragments_.begin(), fragments_.end(),
                                  [](const FragmentFx& f) { return f.elapsed >= f.life; }),
                   fragments_.end());
}

void EngineHost::computeCamera(RenderCamera* cam, uint32_t w, uint32_t h) {
  float pos[3], center[3], up[3];
  if (game_ && game_->selected && (game_->selected->active || netActive_)) {
    const ie::SpaceObject* o = game_->selected;
    const ie::Quat local = ie::ypr(0.0f, kPi / 16.0f, 0.0f);
    const ie::Quat q = ie::qmul(o->rot, local);
    const ie::Vec3 dir = ie::dirFromQuat(q);
    pos[0] = o->pos.x - dir.x * 6.0f;
    pos[1] = o->pos.y - dir.y * 6.0f;
    pos[2] = o->pos.z - dir.z * 6.0f;
    center[0] = o->pos.x + o->dir.x * renderDistance_;
    center[1] = o->pos.y + o->dir.y * renderDistance_;
    center[2] = o->pos.z + o->dir.z * renderDistance_;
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
    pos[0] = 0; pos[1] = 3; pos[2] = -6;
    center[0] = 0; center[1] = 1; center[2] = 0;
    up[0] = 0; up[1] = 1; up[2] = 0;
  }
  mat4LookAt(cam->view, pos, center, up);
  const float aspect = static_cast<float>(w) / static_cast<float>(std::max(1u, h));
  mat4PerspectiveVulkan(cam->proj, kPi / 4.0f, aspect, 0.1f, renderDistance_);
  cam->pos[0] = pos[0]; cam->pos[1] = pos[1]; cam->pos[2] = pos[2];
}

void EngineHost::drawShipAlpha(ie::SpaceShip* ship, const float camDir[3]) {
  if (!ship) return;
  if (ship->shield > 0 && ship->pos.x == ship->pos.x) {
    const float dist = ie::vlen(ie::vsub(ship->pos, ie::v3(lastCam_.pos[0], lastCam_.pos[1], lastCam_.pos[2])));
    const float fade = clampf((renderDistance_ - dist) / 32.0f, 0.0f, 1.0f);
    const float a = clampf(ship->shield / 10.0f, 0.0f, 1.0f) * fade;
    if (a > 0.01f) {
      DrawModelParams p{};
      mat4Compose(p.world, ship->pos, ship->rot, 0.12f);
      if (ship->team) {
        p.emissive[0] = ship->team->color.x; p.emissive[1] = ship->team->color.y; p.emissive[2] = ship->team->color.z;
      }
      p.alpha = a; p.light = true; p.mode = 2;
      renderer_.drawModel("Base", p);
    }
  }
  if (ship->model && billboards_) {
    const std::string& mname = ship->model->name;
    auto fit = flares_.find(mname);
    const float r = ship->model->radius > 0 ? ship->model->radius : ship->sradius;
    const float accelFrac = clampf(ie::vlen(ship->accel) / std::max(1.0f, ship->physics->accelMax), 0.0f, 1.0f);
    const float facing = camDir[0] * ship->dir.x + camDir[1] * ship->dir.y + camDir[2] * ship->dir.z;
    const float thrust = clampf(facing * accelFrac, 0.0f, 1.0f);
    const float level = accelFrac;
    const float teamColor[3] = {ship->team ? ship->team->color.x : 0.25f,
                                ship->team ? ship->team->color.y : 0.88f,
                                ship->team ? ship->team->color.z : 0.82f};
    if (fit != flares_.end()) {
      float shipRot[16], rotX[16];
      mat4FromQuat(shipRot, ship->rot);
      mat4RotX(rotX, -kPi * 0.5f);
      for (size_t i = 0; i < fit->second.engine.size(); ++i) {
        const ie::Vec3 vr = ie::vtransformQuat(fit->second.engine[i], ship->rot);
        const float nx = ship->pos.x + r * vr.x;
        const float ny = ship->pos.y + r * vr.y;
        const float nz = ship->pos.z + r * vr.z;
        const float length = 0.7f + 1.5f * (0.3f + 0.7f * level);
        const float radius = 0.16f;
        float T[16], S[16], tmp1[16], tmp2[16];
        mat4Translate(T, nx, ny, nz);
        mat4Scale(S, radius, length, radius);
        mat4Mul(tmp1, T, shipRot);
        mat4Mul(tmp2, tmp1, rotX);
        float local[16]; mat4Mul(local, tmp2, S);
        const float plumeColor[3] = {1.0f, 0.62f, 0.2f};
        renderer_.drawPlume(local, plumeColor, 0.8f * thrust + 0.1f * level);
        const float core = 0.09f + 0.04f * level;
        float gm[16], gs[16];
        mat4Translate(gm, nx, ny, nz);
        mat4Scale(gs, core, core, core);
        float gw[16]; mat4Mul(gw, gm, gs);
        const float coreCol[3] = {0.75f, 0.88f, 1.0f};
        renderer_.drawGlow(gw, coreCol, 0.3f + 0.3f * thrust, 2.2f);
        const float halo = core * 2.2f;
        mat4Scale(gs, halo, halo, halo);
        mat4Mul(gw, gm, gs);
        renderer_.drawGlow(gw, teamColor, 0.15f + 0.25f * thrust, 2.2f);
      }
      for (size_t i = 0; i < fit->second.color.size(); ++i) {
        const ie::Vec3 vr = ie::vtransformQuat(fit->second.color[i], ship->rot);
        const float px = ship->pos.x + r * vr.x;
        const float py = ship->pos.y + r * vr.y;
        const float pz = ship->pos.z + r * vr.z;
        const float pulse = (1.0f + std::sin(gameTime_ * 6.0f + static_cast<float>(i) * 1.7f)) * 0.5f;
        const float s = 0.28f + 0.1f * pulse;
        float m[16], sc[16];
        mat4Translate(m, px, py, pz);
        mat4Scale(sc, s, s, s);
        float w[16]; mat4Mul(w, m, sc);
        renderer_.drawGlow(w, teamColor, 0.65f + 0.35f * pulse, 2.2f);
      }
    }
    if (ship->glow > 0) {
      const float percent = std::sin(kPi * ship->glow);
      const float s = 1.5f + 0.6f * (1.0f - ship->glow);
      float m[16], sc[16];
      mat4Translate(m, ship->pos.x, ship->pos.y, ship->pos.z);
      mat4Scale(sc, s, s, s);
      float w[16]; mat4Mul(w, m, sc);
      const float c[3] = {ship->glowColor.x, ship->glowColor.y, ship->glowColor.z};
      renderer_.drawGlow(w, c, std::max(0.0f, percent), 2.2f);
    }
  }
}

void EngineHost::drawShipsOverlay() {
  if (!game_ || !renderer_.hasWindow()) return;
  Frustum fr{};
  float vp[16];
  mat4Mul(vp, lastCam_.proj, lastCam_.view);
  extractFrustum(vp, &fr);
  std::vector<ie::SpaceShip*> ships;
  ships.reserve(16);
  for (ie::Abstract3D* obj : game_->map.live) {
    if (!obj || !obj->active || obj->destroyed) continue;
    auto* ship = dynamic_cast<ie::SpaceShip*>(obj);
    if (!ship) continue;
    if (!sphereVisible(fr, ship->sx, ship->sy, ship->sz, ship->sradius)) continue;
    ships.push_back(ship);
  }
  if (ships.empty()) return;
  if (!sharpOverlayLogged_) {
    sharpOverlayLogged_ = true;
    LOGI("sharp ship overlay active: %zu ships (zoom blur)", ships.size());
  }
  const float camX = lastCam_.pos[0], camY = lastCam_.pos[1], camZ = lastCam_.pos[2];
  auto distTo = [&](const ie::Vec3& p) {
    const float dx = p.x - camX, dy = p.y - camY, dz = p.z - camZ;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
  };
  // Web GameInstance.drawShipsSharp: solidDraw then alphaDraw for every ship,
  // into a cleared-depth overlay so ships stay sharp over the zoom-blurred
  // world/composite (no world depth test).
  for (ie::SpaceShip* ship : ships) {
    if (!ship->model) continue;
    const float dist = distTo(ship->pos);
    const float fade = distanceFade(dist);
    if (fade <= 0.001f) continue;
    const std::string name = solidModelName(ship->model, dist);
    if (!renderer_.hasModel(name)) continue;
    DrawModelParams p{};
    mat4Compose(p.world, ship->pos, ship->rot, ship->scale);
    p.emissive[0] = ship->color.x; p.emissive[1] = ship->color.y; p.emissive[2] = ship->color.z;
    if ((ship->isPlayer || ship == game_->selected) && partyActive_ && ship->team) {
      const float k = std::min(1.0f, 0.62f + 0.18f * partyEnergy_ + 0.16f * partyBassPulse_);
      const float tc[3] = {ship->team->color.x, ship->team->color.y, ship->team->color.z};
      p.tint[0] = 1.0f + (tc[0] - 1.0f) * k;
      p.tint[1] = 1.0f + (tc[1] - 1.0f) * k;
      p.tint[2] = 1.0f + (tc[2] - 1.0f) * k;
    }
    p.alpha = ship->alpha * fade;
    p.light = true;
    p.mode = p.alpha < 0.999f ? 1 : 0;
    renderer_.drawModel(name, p);
  }
  float camDir[3] = {-lastCam_.view[2], -lastCam_.view[6], -lastCam_.view[10]};
  const float cdl = std::sqrt(camDir[0] * camDir[0] + camDir[1] * camDir[1] + camDir[2] * camDir[2]) + 1e-8f;
  camDir[0] /= cdl; camDir[1] /= cdl; camDir[2] /= cdl;
  for (ie::SpaceShip* ship : ships) drawShipAlpha(ship, camDir);
}

void EngineHost::renderScene() {
  if (!game_) return;
  renderer_.drawSky("Sky1");
  Frustum fr{};
  float vp[16];
  mat4Mul(vp, lastCam_.proj, lastCam_.view);
  extractFrustum(vp, &fr);

  const float camX = lastCam_.pos[0], camY = lastCam_.pos[1], camZ = lastCam_.pos[2];
  auto distTo = [&](const ie::Vec3& p) {
    const float dx = p.x - camX, dy = p.y - camY, dz = p.z - camZ;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
  };

  std::vector<ie::Abstract3D*> visible;
  visible.reserve(256);
  for (ie::Abstract3D* obj : game_->map.live) {
    if (!obj || !obj->active || obj->destroyed) continue;
    if (!sphereVisible(fr, obj->sx, obj->sy, obj->sz, obj->sradius)) continue;
    visible.push_back(obj);
  }
  std::sort(visible.begin(), visible.end(), [](ie::Abstract3D* a, ie::Abstract3D* b) {
    const float da = a->sx * a->sx + a->sy * a->sy + a->sz * a->sz;
    const float db = b->sx * b->sx + b->sy * b->sy + b->sz * b->sz;
    return db < da;  // far-to-near from origin (Web ObjectDistanceComparer)
  });

  lastVisible_ = static_cast<int>(visible.size());
  lastCulled_ = std::max(0, static_cast<int>(game_->map.live.size()) - lastVisible_);
  lodCounts_ = {0, 0, 0, 0};

  // Opaque pass.
  for (ie::Abstract3D* obj : visible) {
    if (dynamic_cast<ie::Decor*>(obj) || dynamic_cast<ie::Base*>(obj)) continue;
    if (auto* ark = dynamic_cast<ie::Ark*>(obj)) {
      if (ark->alpha < 0.999f) continue;
    }
    auto* o = dynamic_cast<ie::Object3D*>(obj);
    if (!o || !o->model) continue;
    const float dist = distTo(o->pos);
    const float fade = distanceFade(dist);
    if (fade <= 0.001f) continue;
    const int lodIdx = modelLodIndex(o->model, dist);
    if (lodIdx >= 0 && lodIdx < 4) ++lodCounts_[static_cast<size_t>(lodIdx)];
    const std::string name = solidModelName(o->model, dist);
    if (!renderer_.hasModel(name)) continue;
    DrawModelParams p{};
    mat4Compose(p.world, o->pos, o->rot, o->scale);
    if (dynamic_cast<ie::HomingMissile*>(o)) {
      p.emissive[0] = 0.2f; p.emissive[1] = 0.2f; p.emissive[2] = 0.2f;
    } else if (dynamic_cast<ie::Bullet*>(o)) {
      const PartyRgb ec = partyActive_ ? partyHueShift(PartyRgb{1.0f, 0.55f, 0.0f}, partyShownHue_)
                                        : PartyRgb{1.0f, 0.55f, 0.0f};
      p.emissive[0] = ec.r; p.emissive[1] = ec.g; p.emissive[2] = ec.b;
    } else if (dynamic_cast<ie::Flag*>(o)) {
      p.emissive[0] = 0.2f; p.emissive[1] = 0.2f; p.emissive[2] = 0.2f;
    } else {
      p.emissive[0] = o->color.x; p.emissive[1] = o->color.y; p.emissive[2] = o->color.z;
    }
    if (auto* ship = dynamic_cast<ie::SpaceShip*>(o)) {
      if ((ship->isPlayer || ship == game_->selected) && partyActive_ && ship->team) {
        const float k = std::min(1.0f, 0.62f + 0.18f * partyEnergy_ + 0.16f * partyBassPulse_);
        const float tc[3] = {ship->team->color.x, ship->team->color.y, ship->team->color.z};
        p.tint[0] = 1.0f + (tc[0] - 1.0f) * k;
        p.tint[1] = 1.0f + (tc[1] - 1.0f) * k;
        p.tint[2] = 1.0f + (tc[2] - 1.0f) * k;
      }
    } else if (dynamic_cast<ie::Asteroid*>(o) && partyActive_) {
      p.hue = partyShownHue_ * 360.0f;
    }
    p.alpha = o->alpha * fade;
    p.light = true;
    p.mode = p.alpha < 0.999f ? 1 : 0;
    renderer_.drawModel(name, p);
  }

  // Transparent models, flare/glow shells.
  float camDir[3] = {-lastCam_.view[2], -lastCam_.view[6], -lastCam_.view[10]};
  const float cdl = std::sqrt(camDir[0] * camDir[0] + camDir[1] * camDir[1] + camDir[2] * camDir[2]) + 1e-8f;
  camDir[0] /= cdl; camDir[1] /= cdl; camDir[2] /= cdl;
  static const float kWhite[3] = {1, 1, 1};
  for (ie::Abstract3D* obj : visible) {
    if (auto* base = dynamic_cast<ie::Base*>(obj)) {
      if (!base->model) continue;
      const float fade = distanceFade(distTo(base->pos));
      if (fade <= 0.001f) continue;
      DrawModelParams p{};
      mat4Compose(p.world, base->pos, base->rot, base->scale);
      if (base->team) {
        p.emissive[0] = base->team->color.x; p.emissive[1] = base->team->color.y; p.emissive[2] = base->team->color.z;
      }
      p.alpha = base->alpha * fade;
      p.light = true;
      p.mode = 2;
      renderer_.drawModel("Base", p);
      continue;
    }
    if (auto* ark = dynamic_cast<ie::Ark*>(obj)) {
      if (ark->alpha < 0.999f && ark->model) {
        const float dist = distTo(ark->pos);
        const float fade = distanceFade(dist);
        if (fade <= 0.001f) continue;
        DrawModelParams p{};
        mat4Compose(p.world, ark->pos, ark->rot, ark->scale);
        p.emissive[0] = ark->color.x; p.emissive[1] = ark->color.y; p.emissive[2] = ark->color.z;
        p.alpha = ark->alpha * fade;
        p.light = true;
        p.mode = 1;
        const std::string name = solidModelName(ark->model, dist);
        if (renderer_.hasModel(name)) renderer_.drawModel(name, p);
      }
      continue;
    }
    auto* o = dynamic_cast<ie::Object3D*>(obj);
    if (!o || !o->model) continue;
    if (auto* addon = dynamic_cast<ie::Addon*>(obj)) {
      if (billboards_) {
        float m[16], s[16];
        mat4Translate(m, addon->pos.x, addon->pos.y, addon->pos.z);
        mat4Scale(s, 2.4f, 2.4f, 2.4f);
        float w[16]; mat4Mul(w, m, s);
        const float c[3] = {addon->glowColor.x, addon->glowColor.y, addon->glowColor.z};
        renderer_.drawGlow(w, c, 0.75f, 2.2f);
      }
    } else if (auto* flag = dynamic_cast<ie::Flag*>(obj)) {
      if (flag->model) {
        const float fade = distanceFade(distTo(flag->pos));
        const std::string cname = colorModelName(flag->model);
        if (fade > 0.001f && cname != flag->model->name && renderer_.hasModel(cname)) {
          DrawModelParams p{};
          mat4Compose(p.world, flag->pos, flag->rot, flag->scale);
          if (flag->team) {
            p.emissive[0] = flag->team->color.x;
            p.emissive[1] = flag->team->color.y;
            p.emissive[2] = flag->team->color.z;
          }
          // Web draws Flag_color at alpha 0.2 twice (front then back culling);
          // the double-sided lit_blend_nocull pipeline approximates that pass.
          p.alpha = 0.2f * fade;
          p.light = true;
          p.mode = 2;
          renderer_.drawModel(cname, p);
        }
        if (flag->team && billboards_ && fade > 0.001f) {
          float m[16], s[16];
          const float sc = flag->sradius * 0.8f;
          mat4Translate(m, flag->pos.x, flag->pos.y, flag->pos.z);
          mat4Scale(s, sc, sc, sc);
          float w[16]; mat4Mul(w, m, s);
          renderer_.drawGlow(w, kWhite, 0.85f * fade, 2.2f);
        }
      }
    } else if (auto* ship = dynamic_cast<ie::SpaceShip*>(obj)) {
      drawShipAlpha(ship, camDir);
    } else if (auto* missile = dynamic_cast<ie::HomingMissile*>(o)) {
      if (billboards_) {
        const float r = missile->model->radius > 0 ? missile->model->radius : 1.0f;
        float m[16], sc[16];
        mat4Translate(m, missile->pos.x - missile->dir.x * r, missile->pos.y - missile->dir.y * r,
                      missile->pos.z - missile->dir.z * r);
        mat4Scale(sc, 0.6f, 0.6f, 0.6f);
        float w[16]; mat4Mul(w, m, sc);
        const PartyRgb mc = partyActive_ ? partyHueShift(PartyRgb{1.0f, 0.62f, 0.2f}, partyShownHue_)
                                          : PartyRgb{1.0f, 0.62f, 0.2f};
        const float c[3] = {mc.r, mc.g, mc.b};
        renderer_.drawGlow(w, c, 0.9f, 2.2f);
      }
    } else if (auto* bullet = dynamic_cast<ie::Bullet*>(o)) {
      if (billboards_) {
        float m[16], sc[16];
        mat4Translate(m, bullet->pos.x, bullet->pos.y, bullet->pos.z);
        mat4Scale(sc, 0.55f, 0.55f, 0.55f);
        float w[16]; mat4Mul(w, m, sc);
        const PartyRgb bc = partyActive_ ? partyHueShift(PartyRgb{1.0f, 1.0f, 0.35f}, partyShownHue_)
                                          : PartyRgb{1.0f, 1.0f, 0.35f};
        const float c[3] = {bc.r, bc.g, bc.b};
        renderer_.drawGlow(w, c, 0.85f, 2.2f);
      }
    }
  }

  // Explosion debris fragments (Web Fragment.alphaDraw: solid + color LOD
  // with 1 -> 0 alpha over the fragment lifetime, linear velocity).
  for (const FragmentFx& f : fragments_) {
    if (!f.model) continue;
    const float dist = distTo(f.pos);
    const float fade = distanceFade(dist);
    const float a = (1.0f - clampf(f.elapsed / std::max(1.0f, f.life), 0.0f, 1.0f)) * fade;
    if (a <= 0.001f) continue;
    const std::string solidName = solidModelName(f.model, dist);
    if (renderer_.hasModel(solidName)) {
      DrawModelParams p{};
      mat4Compose(p.world, f.pos, ie::Quat{}, f.scale);
      p.emissive[0] = 0.2f; p.emissive[1] = 0.2f; p.emissive[2] = 0.2f;
      p.alpha = a;
      p.light = true;
      p.mode = 1;
      renderer_.drawModel(solidName, p);
    }
    const std::string cname = colorModelName(f.model);
    if (cname != f.model->name && renderer_.hasModel(cname)) {
      DrawModelParams p{};
      mat4Compose(p.world, f.pos, ie::Quat{}, f.scale);
      p.emissive[0] = 0.2f; p.emissive[1] = 0.2f; p.emissive[2] = 0.2f;
      p.alpha = a;
      p.light = true;
      p.mode = 1;
      renderer_.drawModel(cname, p);
    }
  }

  // Best-run Time Trial ghost (Web drawGhost: 50% alpha, same ship model).
  drawGhost();

  // King of the System sun + scoring region.
  const float skyRadius = models_.get("Sky1") && models_.get("Sky1")->radius > 0 ? models_.get("Sky1")->radius : 1.0f;
  if (game_->map.hasSun) {
    const float s = game_->map.sunRadius / skyRadius;
    float m[16], sc[16];
    mat4Translate(m, game_->map.sunPos.x, game_->map.sunPos.y, game_->map.sunPos.z);
    mat4Scale(sc, s, s, s);
    float w[16]; mat4Mul(w, m, sc);
    const float col[3] = {1.0f, 0.95f, 0.78f};
    renderer_.drawUnlitModel("Sky1", "", w, col, 1.0f);
    const float scales[3] = {1.5f, 2.6f, 4.2f};
    const float cols[3][3] = {{1.0f, 0.86f, 0.5f}, {1.0f, 0.62f, 0.24f}, {1.0f, 0.44f, 0.14f}};
    const float ints[3] = {1.0f, 0.6f, 0.32f};
    for (int i = 0; i < 3; ++i) {
      mat4Scale(sc, s * scales[i], s * scales[i], s * scales[i]);
      mat4Mul(w, m, sc);
      renderer_.drawGlow(w, cols[i], ints[i], 1.6f);
    }
  }
  if (game_->map.hasRegion) {
    const float s = game_->map.regionRadius / skyRadius;
    float m[16], sc[16];
    mat4Translate(m, game_->map.regionPos.x, game_->map.regionPos.y, game_->map.regionPos.z);
    mat4Scale(sc, s, s, s);
    float w[16]; mat4Mul(w, m, sc);
    const float col[3] = {0.5f, 1.0f, 0.6f};
    renderer_.drawUnlitModel("Sky1", "assets/textures/_hexagon.png", w, col, 0.18f);
  }

  // Arena walls (hexagon grid; only when close to a face).
  {
    const float mult = game_->map.size * 0.5f;
    const float cp[3] = {lastCam_.pos[0], lastCam_.pos[1], lastCam_.pos[2]};
    struct Face { float dif; float c[4][3]; };
    Face faces[6] = {
      {cp[1] + mult, {{-mult, -mult, -mult}, {mult, -mult, -mult}, {mult, -mult, mult}, {-mult, -mult, mult}}},
      {-cp[1] + mult, {{-mult, mult, -mult}, {mult, mult, -mult}, {mult, mult, mult}, {-mult, mult, mult}}},
      {cp[0] + mult, {{-mult, -mult, -mult}, {-mult, mult, -mult}, {-mult, mult, mult}, {-mult, -mult, mult}}},
      {-cp[0] + mult, {{mult, -mult, -mult}, {mult, mult, -mult}, {mult, mult, mult}, {mult, -mult, mult}}},
      {cp[2] + mult, {{-mult, -mult, -mult}, {-mult, mult, -mult}, {mult, mult, -mult}, {mult, -mult, -mult}}},
      {-cp[2] + mult, {{-mult, -mult, mult}, {-mult, mult, mult}, {mult, mult, mult}, {mult, -mult, mult}}},
    };
    for (const Face& f : faces) {
      if (f.dif >= 64.0f) continue;
      const float a = clampf(1.0f - f.dif / 64.0f, 0.0f, 1.0f) * 0.1f;
      if (a <= 0.001f) continue;
      renderer_.drawWallQuad(f.c, mult, "assets/textures/_hexagon.png", kWhite, a);
    }
  }

  // Billboards: additive cloud sprites + miniStar sprites.
  if (billboards_) {
    const float cx = lastCam_.pos[0], cy = lastCam_.pos[1], cz = lastCam_.pos[2];
    for (const CloudBillboard& c : clouds_) {
      const float dist = std::sqrt((c.pos.x - cx) * (c.pos.x - cx) + (c.pos.y - cy) * (c.pos.y - cy) +
                                   (c.pos.z - cz) * (c.pos.z - cz));
      const float a = c.alpha * clampf((renderDistance_ - dist) / 32.0f, 0.0f, 1.0f);
      if (a <= 0.001f) continue;
      if (!sphereVisible(fr, c.pos.x, c.pos.y, c.pos.z, c.size)) continue;
      const std::string key = "__cloud" + std::to_string(c.variant);
      renderer_.drawBillboard(key, c.pos.x, c.pos.y, c.pos.z, c.size, kWhite, a);
    }
    for (ie::Abstract3D* obj : game_->map.live) {
      auto* d = dynamic_cast<ie::Decor*>(obj);
      if (!d || !d->active) continue;
      if (!sphereVisible(fr, d->sx, d->sy, d->sz, 2.0f)) continue;
      const float dist = std::sqrt((d->pos.x - cx) * (d->pos.x - cx) + (d->pos.y - cy) * (d->pos.y - cy) +
                                   (d->pos.z - cz) * (d->pos.z - cz));
      const float a = clampf((renderDistance_ - dist) / 32.0f, 0.0f, 1.0f);
      if (a <= 0.001f) continue;
      const float size = std::min(2.0f, std::max(0.0f, dist) * 0.006f);
      renderer_.drawBillboard("assets/textures/_flare1.png", d->pos.x, d->pos.y, d->pos.z, size, kWhite, a);
    }
  }

  // Explosion glow shells.
  for (const ExplosionFx& fx : explosions_) {
    const float t = clampf(fx.elapsed / std::max(1.0f, fx.life), 0.0f, 1.0f);
    const float ease = 1.0f - (1.0f - t) * (1.0f - t);
    const float fade = (1.0f - t) * (1.0f - t);
    const float r = fx.scale * (0.8f + 1.5f * ease);
    auto shell = [&](float mult, const float col[3], float a) {
      float m[16], sc[16];
      mat4Translate(m, fx.pos.x, fx.pos.y, fx.pos.z);
      const float s = r * mult;
      mat4Scale(sc, s, s, s);
      float w[16]; mat4Mul(w, m, sc);
      renderer_.drawGlow(w, col, a, 1.0f);
    };
    const float coreCol[3] = {1.0f, 0.95f, 0.85f};
    const float bodyCol[3] = {1.0f, 0.62f, 0.24f};
    const float haloCol[3] = {0.85f, 0.32f, 0.1f};
    shell(0.5f, coreCol, 1.25f * fade);
    shell(0.95f, bodyCol, 1.1f * fade);
    shell(1.5f, haloCol, 0.55f * fade);
  }

  // Perlin smoke particles.
  for (const SmokeParticle& p : smoke_) {
    const float age = clampf(p.elapsed / std::max(1.0f, p.life), 0.0f, 1.0f);
    const float ease = 1.0f - (1.0f - age) * (1.0f - age);
    const float size = p.size0 + (p.size1 - p.size0) * ease;
    renderer_.drawSmoke(p.pos.x, p.pos.y, p.pos.z, size, p.alpha0, p.seed, age, p.turbulence, p.tint);
  }
}

void EngineHost::renderMenusScene() {
  // Same scene renderer; camera is fixed by render() for menus.
  renderScene();
}

std::vector<float> EngineHost::projectToCanvas(const ie::Vec3& p, bool* behind) const {
  float vp[16];
  mat4Mul(vp, lastCam_.proj, lastCam_.view);
  const float x = vp[0] * p.x + vp[4] * p.y + vp[8] * p.z + vp[12];
  const float y = vp[1] * p.x + vp[5] * p.y + vp[9] * p.z + vp[13];
  const float w = vp[3] * p.x + vp[7] * p.y + vp[11] * p.z + vp[15];
  if (behind) *behind = w <= 0.0001f;
  if (std::fabs(w) < 1e-5f) return {-99999.0f, -99999.0f};
  const float lw = 1280.0f;
  const float lh = 1280.0f * screenH_ / std::max(1.0f, screenW_) * (stereoVr() ? 2.0f : 1.0f);
  // Vulkan's projection already negates clip Y (NDC y=-1 is screen top), so
  // the top-left pixel coordinate is directly ndc*0.5+0.5 (the old 1-ndc
  // formula mirrored aim/markers/zoom centres vertically).
  return {(x / w * 0.5f + 0.5f) * lw, (y / w * 0.5f + 0.5f) * lh};
}

void EngineHost::applyPendingMemoryTrim() {
  const int level = memoryTrimLevel_.exchange(0);
  if (level <= 0) return;
  const size_t images = cpuImages_.size();
  const size_t glyphs = gGlyphCache.size();
  cpuImages_.clear();
  cpuImageTried_.clear();
  gGlyphCache.clear();
  const size_t gpuTextures = renderer_.trimTextureCache();
  LOGI("memory trim level=%d: cleared %zu cached images, %zu cached glyphs, %zu GPU textures", level,
       images, glyphs, gpuTextures);
}

void EngineHost::render() {
  applyPendingMemoryTrim();
  if (!initialized_ || !game_ || !renderer_.hasWindow()) return;
  RenderCamera cam{};
  const bool menuBackdrop = game_ && game_->gameType == ie::GameType::BACK &&
                            (inMenu() || screen_ == UiScreen::Result);
  if (menuBackdrop) {
    float pos[3] = {0, 3, -6};
    float center[3] = {0, 1, 0};
    float up[3] = {0, 1, 0};
    mat4LookAt(cam.view, pos, center, up);
    const float aspect = screenW_ / std::max(1.0f, screenH_);
    mat4PerspectiveVulkan(cam.proj, kPi / 4.0f, aspect, 0.1f, renderDistance_);
    cam.pos[0] = pos[0]; cam.pos[1] = pos[1]; cam.pos[2] = pos[2];
  } else {
    computeCamera(&cam, static_cast<uint32_t>(std::max(1.0f, screenW_)),
                  static_cast<uint32_t>(std::max(1.0f, screenH_)));
    if (vrEnabled_) updateVrCamera(&cam);
  }
  if (stereoVr()) {
    // Per-eye aspect (half-width viewport) for the stereo fallback.
    mat4PerspectiveVulkan(cam.proj, kPi / 4.0f,
                          (screenW_ * 0.5f) / std::max(1.0f, screenH_), 0.1f, renderDistance_);
  }
  lastCam_ = cam;
  float renderSkyHsb[3] = {skyHsb_[0], skyHsb_[1], skyHsb_[2]};
  float skyContrast = 1.0f;
  if (partyActive_) {
    const float bassLevel = clampf(std::max(partyBass_, partyBassPulse_), 0.0f, 1.0f);
    renderSkyHsb[0] = skyHsb_[0] +
                      std::sin(partyShownHue_ * 2.0f * kPi) * 26.0f +
                      std::sin(clampf(partyBassPulse_, 0.0f, 1.0f) * kPi * 0.5f) * 12.0f;
    renderSkyHsb[2] = std::min(1.6f, skyHsb_[2] *
                      (1.0f + partyEnergy_ * 0.30f + bassLevel * 0.55f));
    skyContrast = 1.0f + partyEnergy_ * 0.45f + partyPulse_ * 0.20f + bassLevel * 0.15f;
  }
  renderer_.setSkyContrast(skyContrast);
  renderer_.setCamera(cam, renderSkyHsb, 0.1f, renderDistance_);
  renderer_.setTime(gameTime_);
  // Web post-chain present options (lens flare + speed zoom blur; flat focus
  // veil is disabled in Web's renderer, so focusStrength stays 0).
  VulkanRenderer::PostSettings ps{};
  ps.flare = billboards_ && qualityLevel_ < 2 ? (qualityLevel_ == 1 ? 0.30f : 0.45f) : 0.0f;
  ps.zoomSamples = qualityLevel_ <= 0 ? 16 : (qualityLevel_ == 1 ? 10 : 6);
  if (game_ && screen_ == UiScreen::Game && zoomBlur_ && game_->selected && game_->selected->active) {
    const ie::SpaceObject* sel = game_->selected;
    const float speed = ie::vlen(sel->vel);
    const float cap = std::max(1e-3f, sel->physics && sel->physics->velMax > 0 ? sel->physics->velMax : 1.0f);
    const float f = std::min(1.2f, speed / cap);
    if (f > 0.02f && speed > 1e-3f) {
      ps.zoom = f * 0.10f * (qualityLevel_ >= 2 ? 0.65f : 1.0f);
      const ie::Vec3 farPoint = ie::v3(lastCam_.pos[0] + (sel->vel.x / speed) * 1000.0f,
                                       lastCam_.pos[1] + (sel->vel.y / speed) * 1000.0f,
                                       lastCam_.pos[2] + (sel->vel.z / speed) * 1000.0f);
      const auto zp = projectToCanvas(farPoint);
      const float logicalH = 1280.0f * screenH_ / std::max(1.0f, screenW_) * (stereoVr() ? 2.0f : 1.0f);
      ps.zoomCenterX = zp[0] / 1280.0f;
      ps.zoomCenterY = zp[1] / std::max(1.0f, logicalH);
    }
  }
  ps.hasFocus = false;
  ps.focusStrength = 0.0f;
  if (renderer_.deviceLost()) {
    recoverDeviceLost();
    return;
  }
  const bool sharpOverlay = screen_ == UiScreen::Game && ps.zoom > 0.0f;
  if (!sharpOverlay) sharpOverlayLogged_ = false;
  renderer_.setSwapInterval(static_cast<float>(targetFrameInterval()));
  renderer_.setPostSettings(ps);
  renderer_.setUiOverlayMode(screen_ != UiScreen::Game);
  {
    float dynScale = profile_.renderScale > 0 ? profile_.renderScale : 1.0f;
    if (screen_ == UiScreen::Game) {
      if (qualityLevel_ == 1) dynScale *= 0.85f;
      else if (qualityLevel_ >= 2) dynScale *= 0.70f;
    }
    renderer_.setRenderScale(dynScale);
  }
  if (!renderer_.beginFrame()) {
    if (renderer_.deviceLost()) recoverDeviceLost();
    return;
  }
  if (stereoVr()) {
    // Stereo split-view VR (Web GameCanvas gyro fallback): two eye cameras
    // ±0.25 world units along the camera right axis, composited side by side
    // into the swapchain image in one frame, with per-eye HUD quads.
    const ie::Vec3 basePos = ie::v3(cam.pos[0], cam.pos[1], cam.pos[2]);
    const ie::Vec3 right = ie::vnormalize(ie::v3(cam.view[0], cam.view[4], cam.view[8]));
    const ie::Vec3 fwd = ie::vnormalize(ie::v3(-cam.view[2], -cam.view[6], -cam.view[10]));
    const ie::Vec3 up = ie::vnormalize(ie::v3(cam.view[1], cam.view[5], cam.view[9]));
    for (int eye = 0; eye < 2; ++eye) {
      if (eye == 1 && !renderer_.beginStereoEye()) break;
      const float sign = eye == 0 ? -1.0f : 1.0f;
      const ie::Vec3 ep = ie::vadd(basePos, ie::vscale(right, 0.25f * sign));
      const ie::Vec3 ec = ie::vadd(ep, ie::vscale(fwd, 100.0f));
      RenderCamera eyeCam = cam;
      const float p[3] = {ep.x, ep.y, ep.z};
      const float c[3] = {ec.x, ec.y, ec.z};
      const float u[3] = {up.x, up.y, up.z};
      mat4LookAt(eyeCam.view, p, c, u);
      eyeCam.pos[0] = ep.x; eyeCam.pos[1] = ep.y; eyeCam.pos[2] = ep.z;
      lastCam_ = eyeCam;
      renderer_.setCamera(eyeCam, renderSkyHsb, 0.1f, renderDistance_);
      renderer_.setTime(gameTime_);
      renderScene();
      renderer_.flushEffects();
      renderer_.endStereoEye(eye, eye == 1, [this, sharpOverlay](float vx, float vy, float vw, float vh) {
        if (!sharpOverlay) return;
        if (!renderer_.beginSharpOverlay(vx, vy, vw, vh)) return;
        drawShipsOverlay();
        renderer_.endSharpOverlay();
      });
    }
    ++frameCount_;
    return;
  }
  renderScene();
  renderer_.flushEffects();
  renderer_.endFrame([this, sharpOverlay](float vx, float vy, float vw, float vh) {
    if (!sharpOverlay) return;
    if (!renderer_.beginSharpOverlay(vx, vy, vw, vh)) return;
    drawShipsOverlay();
    renderer_.endSharpOverlay();
  });
  ++frameCount_;
}

void EngineHost::renderIfReady(float dtSeconds) {
  const double workStart = nowSeconds();
  tick(dtSeconds);
  if (dtSeconds > 0) {
    const float frameMs = std::min(200.0f, dtSeconds * 1000.0f);
    smoothedFrameMs_ = smoothedFrameMs_ * 0.9f + frameMs * 0.1f;
    frameSamplesMs_.push_back(frameMs);
    if (frameSamplesMs_.size() > 128) frameSamplesMs_.erase(frameSamplesMs_.begin());
    const float inst = 1.0f / dtSeconds;
    fps_ = fps_ <= 0 ? inst : fps_ * 0.9f + inst * 0.1f;
  }
  hudTimer_ += dtSeconds;
  logTimer_ += dtSeconds;
  servicePollTimer_ += dtSeconds;
  if (servicePollTimer_ >= 0.2) {
    servicePollTimer_ = 0.0;
    if (promptPending_) pollPromptResult();
    refreshServiceState();
  }
  if (hudTimer_ >= ((screen_ == UiScreen::Game || (vrEnabled_ && inMenu())) ? 0.05 : 0.25)) {
    hudTimer_ = 0.0;
    if (screen_ == UiScreen::Game) paintHud();
    else if (screen_ == UiScreen::Paused) paintPause();
    else if (screen_ == UiScreen::Result) paintResult();
    else paintMenu();
    renderer_.setHudImage(hudImage_);
  }
  if (logTimer_ >= 3.0) {
    logTimer_ = 0.0;
    computeFramePercentiles();
    updateDynamicQuality();
    const std::string ov = systemProp("debug.ie.overlay");
    debugOverlay_ = !ov.empty() && ov != "0" && ov != "off" && ov != "false" && ov != "none";
    // Process RSS (MB) from /proc/self/status for the debug metrics line.
    rssMb_ = 0.0f;
    {
      std::ifstream st("/proc/self/status");
      std::string line;
      while (std::getline(st, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
          char unit[16] = {0};
          long kb = 0;
          if (std::sscanf(line.c_str(), "VmRSS: %ld %15s", &kb, unit) >= 1) {
            rssMb_ = static_cast<float>(kb) / 1024.0f;
          }
          break;
        }
      }
    }
    if (!deviceLossHookTriggered_ && systemProp("debug.ie.simulate-loss") == "1") {
      deviceLossHookTriggered_ = true;
      LOGI("debug.ie.simulate-loss: injecting simulated VK_ERROR_DEVICE_LOST");
      renderer_.simulateDeviceLost();
    }
    const VulkanRenderer::Stats& gs = renderer_.stats();
    const float gpuMs = gs.gpuTimeMs;
    lastUploadKb_ = static_cast<uint32_t>((gs.uploadBytes - lastUploadBytes_) / 1024ull);
    lastUploadBytes_ = gs.uploadBytes;
    LOGI("fps=%.1f frame=%.2fms p50=%.2fms p95=%.2fms p99=%.2fms work=%.2fms gpu=%.2fms passes=sky:%.2f/scene:%.2f/bb:%.2f/post:%.2f draws=%llu tris=%llu pipes=%llu vis=%d cull=%d lod=%d/%d/%d/%d mem=%.1fMB vram=%.1f/%.1fMB blocks=%llu up=%uKB rtt=%dms q=%d scale=%.2f thermal=%d screen=%d",
         fps_, smoothedFrameMs_, p50Ms_, p95Ms_, p99Ms_, workEmaMs_, gpuMs,
         gs.gpuSkyMs, gs.gpuSceneMs, gs.gpuBillboardsMs, gs.gpuPostMs,
         static_cast<unsigned long long>(lastDraws_),
         static_cast<unsigned long long>(lastTris_),
         static_cast<unsigned long long>(lastPipes_),
         lastVisible_, lastCulled_,
         lodCounts_[0], lodCounts_[1], lodCounts_[2], lodCounts_[3],
         rssMb_,
         static_cast<double>(gs.gpuMemoryUsedBytes) / (1024.0 * 1024.0),
         static_cast<double>(gs.gpuMemoryAllocatedBytes) / (1024.0 * 1024.0),
         static_cast<unsigned long long>(gs.gpuMemoryBlocks),
         lastUploadKb_,
         netRttMs_, qualityLevel_, renderer_.renderScale(), thermalStatus_, static_cast<int>(screen_));
  }
  render();
  if (!captureMode_.empty() && !captureLogged_) {
    captureLogged_ = true;
    LOGI("visual capture ready: %s", captureMode_.c_str());
  }
  lastDraws_ = renderer_.stats().draws;
  lastTris_ = renderer_.stats().triangles;
  lastPipes_ = renderer_.stats().pipelineSwitches;
  const double workMs = (nowSeconds() - workStart) * 1000.0;
  workEmaMs_ = workEmaMs_ <= 0.0f ? static_cast<float>(workMs)
                                  : workEmaMs_ * 0.9f + static_cast<float>(workMs) * 0.1f;
}

// ============================================================================
// HUD painting (matches the Web hud3d overlay layout)
void EngineHost::paintHud() {
  if (hudImage_.rgba.empty()) return;
  applyTeamColorsToGame();
  std::fill(hudImage_.rgba.begin(), hudImage_.rgba.end(), static_cast<uint8_t>(0));
  const float W = 1280.0f;
  const float H = 1280.0f * screenH_ / std::max(1.0f, screenW_) * (stereoVr() ? 2.0f : 1.0f);
  Painter p(hudImage_, W, H, false);
  p.setFamily(1);
  computeCamera(&lastCam_, static_cast<uint32_t>(std::max(1.0f, screenW_)),
                static_cast<uint32_t>(std::max(1.0f, screenH_)));
  if (vrEnabled_ && screen_ == UiScreen::Game) updateVrCamera(&lastCam_);
  if (stereoVr()) {
    mat4PerspectiveVulkan(lastCam_.proj, kPi / 4.0f,
                          (screenW_ * 0.5f) / std::max(1.0f, screenH_), 0.1f, renderDistance_);
  }
  Frustum fr{};
  float vp[16];
  mat4Mul(vp, lastCam_.proj, lastCam_.view);
  extractFrustum(vp, &fr);

  auto drawImageFile = [&](const std::string& file, float x, float y, float w, float h, uint8_t a = 255,
                           const float* tint = nullptr, const float* border = nullptr) -> bool {
    const ImageData* img = cpuImage(file, false);
    if (!img) return false;
    p.drawImage(*img, x, y, w, h, a, tint, border);
    return true;
  };

  ie::SpaceObject* sel = game_ ? game_->selected : nullptr;
  float accent[3] = {64 / 255.0f, 224 / 255.0f, 208 / 255.0f};
  if (sel && sel->team) {
    accent[0] = sel->team->color.x; accent[1] = sel->team->color.y; accent[2] = sel->team->color.z;
  }
  auto acc8 = [&](float mul = 1.0f) {
    return std::array<uint8_t, 3>{
        static_cast<uint8_t>(clampf(accent[0] * mul, 0, 1) * 255),
        static_cast<uint8_t>(clampf(accent[1] * mul, 0, 1) * 255),
        static_cast<uint8_t>(clampf(accent[2] * mul, 0, 1) * 255)};
  };
  const auto accent8 = acc8(1.0f);
  const float padY = 64.0f;
  bool hudLockOn = false;
  bool hudAimbot = false;
  if (auto* ps = dynamic_cast<ie::SpaceShip*>(sel)) {
    if (!netActive_) hudAimbot = ps->aimbotActive;
  }

  // ---- score text
  std::string score;
  if (game_) {
    switch (game_->gameType) {
      case ie::GameType::CTF: {
        std::string control;
        std::string others;
        for (const auto& kv : game_->teams) {
          const ie::Team* t = kv.second.get();
          if (t->objects.empty() || !sel) continue;
          if (t == sel->team) {
            char buf[32]; std::snprintf(buf, sizeof(buf), "%.0f", t->points);
            control = buf + control;
          } else {
            char buf[32]; std::snprintf(buf, sizeof(buf), " : %.0f", t->points);
            others += buf;
          }
        }
        score = control + others;
        break;
      }
      case ie::GameType::KOTS: {
        int ours = sel && sel->team ? static_cast<int>(std::lround(sel->team->hillMs)) : 0;
        int best = 0; bool have = false;
        if (sel && sel->team) {
          for (ie::Team* e : sel->team->enemys) {
            if (!have || e->hillMs > best) { best = static_cast<int>(std::lround(e->hillMs)); have = true; }
          }
        }
        score = formatClockMs(static_cast<float>(ours)) + " : " + (have ? formatClockMs(static_cast<float>(best)) : "-");
        break;
      }
      case ie::GameType::SURV: {
        int ours = sel && sel->team ? static_cast<int>(sel->team->kills) : 0;
        int best = 0; bool have = false;
        if (sel && sel->team) {
          for (ie::Team* e : sel->team->enemys) {
            if (!have || e->kills > best) { best = static_cast<int>(e->kills); have = true; }
          }
        }
        score = std::to_string(ours) + " : " + (have ? std::to_string(best) : "-");
        break;
      }
      case ie::GameType::TT: {
        if (sel && sel->team) score = formatTimeMs(sel->team->timeMs);
        break;
      }
      default: break;
    }
  }
  if (!score.empty()) p.text(score, W / 2, padY + 28, 30, 255, 255, 255, 255, 1, true);

  // ---- match clock
  if (game_ && sel && sel->team && ((netActive_ && netHudValid_ && netMatchLeft_ >= 0.0f) || game_->matchTimeMs > 0)) {
    const float left = netActive_ && netHudValid_
        ? std::max(0.0f, netMatchLeft_)
        : std::max(0.0f, game_->matchTimeMs - sel->team->timeMs);
    const std::string clock = formatClockMs(left);
    if (left <= 30000.0f) p.text(clock, W / 2, padY + 52, 22, 255, 204, 85, 255, 1, true, false);
    else p.text(clock, W / 2, padY + 52, 22, accent8[0], accent8[1], accent8[2], 255, 1, true, false);
  }
  if (hudAimbot) {
    p.text("AIMBOT", W / 2, padY + 74, 16, accent8[0], accent8[1], accent8[2], 255, 1, true, true);
  }

  // ---- speed + life bars
  float speed = 0.0f;
  if (netActive_ && netHudValid_) speed = netSpeed_;
  else if (sel) speed = ie::vlen(sel->vel);
  p.text("SPD " + std::to_string(static_cast<int>(std::lround(speed))), W / 2 - 150, padY + 8 - 13, 24,
         255, 255, 255, 235, 2, true);
  if (sel && (sel->life || (netActive_ && !netLifeBars_.empty()))) {
    auto lifeColor = [](float value, float max) -> std::array<uint8_t, 3> {
      const float ratio = max <= 0 ? 0 : clampf(value / max, 0.0f, 1.0f);
      const float r = (((1.0f * (1 - ratio) + 0.2f * ratio) / 2.0f) * 0.7f * 255.0f);
      const float gg = (((0.27f * (1 - ratio) + 0.8f * ratio) / 2.0f) * 0.7f * 255.0f);
      const float b = (((0.0f * (1 - ratio) + 0.2f * ratio) / 2.0f) * 0.7f * 255.0f);
      return {static_cast<uint8_t>(r), static_cast<uint8_t>(gg), static_cast<uint8_t>(b)};
    };
    const float y = padY + 8;
    const float hh = 12;
    if (netActive_ && netHudValid_ && !netLifeBars_.empty()) {
      const int n = static_cast<int>(netLifeBars_.size());
      if (n >= 3) {
        for (int i = 0; i < 3; ++i) {
          const float x = W / 2 - 117 + i * 80;
          const float w = 72;
          const float val = netLifeBars_[i].first, mx = netLifeBars_[i].second;
          p.fillRect(x - 4, y - 4, w + 8, hh + 8, 0, 0, 0, 128);
          const float frac = mx > 0 ? clampf(val / mx, 0.0f, 1.0f) : 0.0f;
          const auto c = lifeColor(val, mx);
          p.fillRect(x, y, w * frac, hh, c[0], c[1], c[2], 255);
        }
      } else {
        const float x = W / 2 - 75, w = 150;
        const float val = netLifeBars_[0].first, mx = netLifeBars_[0].second;
        p.fillRect(x - 4, y - 4, w + 8, hh + 8, 0, 0, 0, 128);
        const float frac = mx > 0 ? clampf(val / mx, 0.0f, 1.0f) : 0.0f;
        const auto c = lifeColor(val, mx);
        p.fillRect(x, y, w * frac, hh, c[0], c[1], c[2], 255);
      }
    } else if (auto* l3 = dynamic_cast<ie::Life3*>(sel->life.get())) {
      const float vals[3] = {l3->left(), l3->center(), l3->right()};
      const float maxs[3] = {l3->maxLeft(), l3->maxCenter(), l3->maxRight()};
      for (int i = 0; i < 3; ++i) {
        const float x = W / 2 - 117 + i * 80;
        const float w = 72;
        p.fillRect(x - 4, y - 4, w + 8, hh + 8, 0, 0, 0, 128);
        const float frac = maxs[i] > 0 ? clampf(vals[i] / maxs[i], 0.0f, 1.0f) : 0.0f;
        const auto c = lifeColor(vals[i], maxs[i]);
        p.fillRect(x, y, w * frac, hh, c[0], c[1], c[2], 255);
      }
    } else if (sel->life) {
      const float x = W / 2 - 75, w = 150;
      p.fillRect(x - 4, y - 4, w + 8, hh + 8, 0, 0, 0, 128);
      const float frac = clampf(sel->life->total() / 100.0f, 0.0f, 1.0f);
      const auto c = lifeColor(sel->life->total(), 100.0f);
      p.fillRect(x, y, w * frac, hh, c[0], c[1], c[2], 255);
    }
  }

  // ---- aim crosshair
  if (sel) {
    const ie::Vec3 aimPos = ie::v3(sel->pos.x + sel->dir.x * renderDistance_,
                                   sel->pos.y + sel->dir.y * renderDistance_,
                                   sel->pos.z + sel->dir.z * renderDistance_);
    const auto pp = projectToCanvas(aimPos);
    float ax = pp[0], ay = pp[1];
    const float margin = 34.0f;
    ax = clampf(ax, margin, W - margin);
    ay = clampf(ay, margin, H - margin);
    lastAimX_ = ax; lastAimY_ = ay;
    drawImageFile("_aim.png", ax - 16, ay - 16, 32, 32);
    if (netActive_ && netHudValid_) {
      hudLockOn = netLockOn_;
    } else if (game_ && sel->team) {
      const float cosCone = std::cos(0.175f);
      std::vector<ie::OctItem*> found;
      game_->map.octree->sphereSelectInteractive(sel->sx, sel->sy, sel->sz, 256.0f, found);
      for (ie::OctItem* it : found) {
        auto* ship = dynamic_cast<ie::SpaceShip*>(it);
        if (!ship || !ship->active || ship == sel) continue;
        bool enemyShip = false;
        for (const ie::Team* e : sel->team->enemys) if (e == ship->team) { enemyShip = true; break; }
        if (!enemyShip) continue;
        const float dx = ship->sx - sel->sx, dy = ship->sy - sel->sy, dz = ship->sz - sel->sz;
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz) || 1.0f;
        if ((dx * sel->dir.x + dy * sel->dir.y + dz * sel->dir.z) / d > cosCone) { hudLockOn = true; break; }
      }
    }
    if (hudLockOn) {
      const ImageData* aim = cpuImage("_aim.png", false);
      if (aim) {
        const float red[3] = {1.0f, 0.3f, 0.24f};
        p.drawImage(*aim, ax - 21.6f, ay - 21.6f, 43.2f, 43.2f, 255, red);
      }
    }
  }

  // ---- target / objective markers
  std::vector<PointerMark> marks;
  if (sel && sel->team) {
    const float cameraDir[3] = {
        -(lastCam_.view[2] - 0.0f), -(lastCam_.view[6]), -(lastCam_.view[10])};
    float cdl = std::sqrt(cameraDir[0] * cameraDir[0] + cameraDir[1] * cameraDir[1] + cameraDir[2] * cameraDir[2]);
    const float camDir[3] = {cameraDir[0] / cdl, cameraDir[1] / cdl, cameraDir[2] / cdl};
    auto clampPoint = [&](float px, float py, float hx, float hy) -> std::pair<float, float> {
      const float minx = hx, miny = hy;
      const float maxx = W - hx, maxy = H - hy;
      if (maxx <= minx || maxy <= miny) return {px, py};
      const float dimx = maxx - minx, dimy = maxy - miny;
      const float midx = (minx + maxx) * 0.5f, midy = (miny + maxy) * 0.5f;
      float vx = px - midx, vy = py - midy;
      const float l = std::sqrt(vx * vx + vy * vy) || 1.0f;
      vx /= l; vy /= l;
      const float vyx = (vy == 0 ? 0 : (vx / std::fabs(vy)) * (dimy / 2));
      const float vyy = (vy == 0 ? 0 : (vy / std::fabs(vy)) * (dimy / 2));
      const float vxx = (vx == 0 ? 0 : (vx / std::fabs(vx)) * (dimx / 2));
      const float vyx2 = (vx == 0 ? 0 : (vy / std::fabs(vx)) * (dimx / 2));
      const bool useX = std::fabs(vyx2) < dimy / 2;
      return {midx + (useX ? vxx : vyx), midy + (useX ? vyx2 : vyy)};
    };
    auto iconForModel = [&](const ie::ModelData* md) -> std::string {
      if (!md) return "";
      const std::string file = md->name + "_icon.png";
      return cpuImage(file, false) ? file : "";
    };
    auto isEnemyTeam = [&](const ie::Team* t) -> bool {
      if (!t || !sel->team) return false;
      for (const ie::Team* e : sel->team->enemys) if (e == t) return true;
      return false;
    };
    auto pushPointer = [&](ie::SpaceObject* obj, bool enemy) {
      if (!obj) return;
      const bool inFr = sphereVisible(fr, obj->sx, obj->sy, obj->sz, obj->sradius);
      if (inFr) {
        if (auto* ship = dynamic_cast<ie::SpaceShip*>(obj)) {
          const auto pp = projectToCanvas(ship->pos);
          PointerMark m;
          m.x = pp[0]; m.y = pp[1]; m.w = m.h = 40; m.over = false; m.enemy = enemy;
          const std::string icon = iconForModel(ship->model);
          m.icon = icon.empty() ? "_over.png" : icon;
          if (ship->team) { m.color[0] = ship->team->color.x; m.color[1] = ship->team->color.y; m.color[2] = ship->team->color.z; }
          int pctVal = static_cast<int>(std::floor(ship->lifePercentage() * 100.0f));
          if (netActive_ && netHudValid_) {
            auto pit = netShipPct_.find(static_cast<uint32_t>(ship->id));
            if (pit != netShipPct_.end()) pctVal = pit->second;
          }
          m.label = std::to_string(pctVal) + "%";
          marks.push_back(m);
          return;
        }
        if (dynamic_cast<ie::Ark*>(obj)) return;
      }
      ie::Vec3 target = obj->pos;
      const ie::Vec3 toObj = ie::vsub(target, ie::v3(lastCam_.pos[0], lastCam_.pos[1], lastCam_.pos[2]));
      if (toObj.x * camDir[0] + toObj.y * camDir[1] + toObj.z * camDir[2] < 0) {
        const float nx = fr.planes[5][0], ny = fr.planes[5][1], nz = fr.planes[5][2];
        const float d = target.x * nx + target.y * ny + target.z * nz;
        target.x -= 2 * d * nx; target.y -= 2 * d * ny; target.z -= 2 * d * nz;
      }
      const auto pp = projectToCanvas(target);
      float sx = pp[0], sy = pp[1];
      const std::string icon = iconForModel(obj->model);
      float iw = 32, ih = 32;
      if (!icon.empty()) {
        const ImageData* im = cpuImage(icon, false);
        if (im) { iw = static_cast<float>(im->width); ih = static_cast<float>(im->height); }
      }
      if (!sphereVisible(fr, obj->sx, obj->sy, obj->sz, obj->sradius)) {
        auto cl = clampPoint(sx, sy, iw / 2, ih / 2);
        sx = cl.first; sy = cl.second;
      }
      const float halfW = W / 2, halfH = H / 2;
      float vx = sx - halfW, vy = sy - halfH;
      const float rate = halfW / halfH;
      if (vx * vx + rate * rate * vy * vy > halfW * halfW) {
        vx /= halfW; vy /= halfH;
        const float l = std::sqrt(vx * vx + vy * vy) || 1.0f;
        vx = (vx / l) * halfW; vy = (vy / l) * halfH;
      }
      vx = clampf(vx, -halfW, halfW); vy = clampf(vy, -halfH, halfH);
      PointerMark m;
      m.x = halfW + vx; m.y = halfH + vy; m.w = iw; m.h = ih; m.icon = icon; m.enemy = enemy;
      if (obj->team) { m.color[0] = obj->team->color.x; m.color[1] = obj->team->color.y; m.color[2] = obj->team->color.z; }
      marks.push_back(m);
    };
    {
      std::vector<ie::OctItem*> found;
      game_->map.octree->sphereSelectInteractive(sel->sx, sel->sy, sel->sz, 256.0f, found);
      for (ie::OctItem* item : found) {
        auto* o = dynamic_cast<ie::SpaceObject*>(item);
        if (!o || !o->active) continue;
        if (isEnemyTeam(o->team) && !dynamic_cast<ie::Base*>(o)) pushPointer(o, true);
      }
    }
    for (ie::Team* t : sel->team->allies) {
      for (ie::SpaceObject* ob : t->objects) {
        if (ob != sel && ob->active) pushPointer(ob, false);
      }
    }
    if (!game_->map.path.empty()) pushPointer(game_->map.path[0], false);
    for (ie::Team* t : sel->team->enemys) {
      if (t->base) pushPointer(t->base, true);
      if (t->flag && t->flag->getOwner() != sel) pushPointer(t->flag, true);
    }
    if (game_->map.hasRegion) {
      const ie::Vec3 rp = game_->map.regionPos;
      const ie::Vec3 toObj = ie::vsub(rp, ie::v3(lastCam_.pos[0], lastCam_.pos[1], lastCam_.pos[2]));
      ie::Vec3 target = rp;
      if (toObj.x * camDir[0] + toObj.y * camDir[1] + toObj.z * camDir[2] < 0) {
        const float nx = fr.planes[5][0], ny = fr.planes[5][1], nz = fr.planes[5][2];
        const float d = target.x * nx + target.y * ny + target.z * nz;
        target.x -= 2 * d * nx; target.y -= 2 * d * ny; target.z -= 2 * d * nz;
      }
      const auto pp = projectToCanvas(target);
      float sx = pp[0], sy = pp[1];
      auto cl = clampPoint(sx, sy, 24, 24);
      sx = cl.first; sy = cl.second;
      const float halfW = W / 2, halfH = H / 2;
      float vx = sx - halfW, vy = sy - halfH;
      const float rate = halfW / halfH;
      if (vx * vx + rate * rate * vy * vy > halfW * halfW) {
        vx /= halfW; vy /= halfH;
        const float l = std::sqrt(vx * vx + vy * vy) || 1.0f;
        vx = (vx / l) * halfW; vy = (vy / l) * halfH;
      }
      PointerMark m;
      m.x = halfW + clampf(vx, -halfW, halfW); m.y = halfH + clampf(vy, -halfH, halfH);
      m.w = 48; m.h = 48; m.icon = "_kots.png"; m.enemy = false;
      m.color[0] = 0.55f; m.color[1] = 1.0f; m.color[2] = 0.65f;
      marks.push_back(m);
    }
  }
  for (const PointerMark& m : marks) {
    const float iw = m.over ? 48 : m.w;
    const float ih = m.over ? 48 : m.h;
    const std::string icon = m.icon;
    const ImageData* im = icon.empty() ? nullptr : cpuImage(icon, false);
    const float border[3] = {1.0f - m.color[0], 1.0f - m.color[1], 1.0f - m.color[2]};
    if (im) {
      p.drawImage(*im, m.x - iw / 2, m.y - ih / 2, iw, ih, 255, m.color, m.enemy ? border : nullptr);
    } else {
      const float s = m.over ? 18 : 12;
      p.fillRect(m.x - s, m.y - 2, s * 2, 4, static_cast<uint8_t>(m.color[0] * 255),
                 static_cast<uint8_t>(m.color[1] * 255), static_cast<uint8_t>(m.color[2] * 255), 255);
      p.fillRect(m.x - 2, m.y - s, 4, s * 2, static_cast<uint8_t>(m.color[0] * 255),
                 static_cast<uint8_t>(m.color[1] * 255), static_cast<uint8_t>(m.color[2] * 255), 255);
    }
    if (!m.label.empty()) {
      p.text(m.label, m.x, m.y + std::max(ih * 0.5f, 24.0f) + 4, 17, 255, 255, 255, 255, 1, true, false);
    }
  }

  // ---- notification / timers / countdown / missile warning
  if (game_ && !game_->notificationText.empty() && game_->notificationTime > 0) {
    p.text(game_->notificationText, W / 2, padY + 88, 24, 255, 255, 255, 255, 1, true, false);
  }
  if (game_ && sel) {
    float timerLeft = -1, timerTotal = 1;
    bool outside = false;
    if (netActive_ && netHudValid_) {
      if (netHasOutside_) { timerLeft = std::max(0.0f, netOutsideLeft_); timerTotal = netOutsideTotal_; outside = true; }
      else if (netHasRespawn_) { timerLeft = std::max(0.0f, netRespawnLeft_); timerTotal = netRespawnTotal_; }
    } else {
      for (const auto& t : game_->map.outsideObjects) {
        if (t.obj == sel) { timerLeft = std::max(0.0f, t.max - t.elapsed); timerTotal = t.max; outside = true; break; }
      }
      if (timerLeft < 0) {
        for (const auto& t : game_->map.respawned) {
          if (t.obj == sel) { timerLeft = std::max(0.0f, t.max - t.elapsed); timerTotal = t.max; break; }
        }
      }
    }
    if (timerLeft >= 0) {
      const float bw = 300, bh = 110, bx = W / 2 - bw / 2, by = H * 0.3f;
      p.fillRect(bx, by, bw, bh, 0, 0, 0, 115);
      p.strokeRect(bx, by, bw, bh, outside ? 255 : accent8[0], outside ? 122 : accent8[1],
                   outside ? 82 : accent8[2], 200);
      p.text(outside ? "Leaving the field of battle" : "Waiting to respawn", W / 2, by + 8, 18,
             outside ? 255 : accent8[0], outside ? 176 : accent8[1], outside ? 160 : accent8[2], 255, 1, true, false);
      const int secs = static_cast<int>(std::ceil(timerLeft / 1000.0f));
      p.text(std::to_string(secs) + "s", W / 2, by + 34, 44, outside ? 255 : accent8[0],
             outside ? 122 : accent8[1], outside ? 82 : accent8[2], 255, 1, true);
      const float frac = timerTotal > 0 ? clampf(timerLeft / timerTotal, 0, 1) : 0;
      p.fillRect(bx + 12, by + bh - 16, bw - 24, 5, 255, 255, 255, 46);
      p.fillRect(bx + 12, by + bh - 16, (bw - 24) * frac, 5, outside ? 255 : accent8[0],
                 outside ? 122 : accent8[1], outside ? 82 : accent8[2], 255);
      if (!outside) {
        const std::string cause = netActive_ ? netDeathCause_ : (game_ ? game_->deathCause : std::string());
        if (!cause.empty()) p.text(cause, W / 2, by + 64, 14, 255, 255, 255, 217, 1, true, false);
      }
    }
  }
  if (game_ && ((netActive_ && netHudValid_ && netCountdown_ > 0) ||
                (!netActive_ && game_->startCountdownMs > 0))) {
    const int n = netActive_ ? netCountdown_
                             : static_cast<int>(std::ceil(game_->startCountdownMs / 1000.0f));
    p.text(std::to_string(n), W / 2, H * 0.36f, 120, accent8[0], accent8[1], accent8[2], 255, 1, true);
    p.text("READY IN", W / 2, H * 0.36f - 52, 30, accent8[0], accent8[1], accent8[2], 255, 1, true);
  }

  // ---- missile lock warning
  {
    bool missileWarn = false;
    if (netActive_ && netHudValid_) {
      missileWarn = netMissileWarn_;
    } else if (game_ && sel) {
      for (ie::Abstract3D* obj : game_->map.live) {
        auto* m = dynamic_cast<ie::HomingMissile*>(obj);
        if (m && m->active && m->intelligence && m->intelligence->lockedTarget() == sel) {
          missileWarn = true;
          break;
        }
      }
    }
    if (missileWarn && std::fmod(gameTime_, 0.7f) < 0.45f) {
      p.text("MISSILE LOCK", W / 2, padY + 104, 30, 255, 77, 61, 255, 1, true, true);
    }
  }

  // ---- touch controls (right side)
  {
    const int homings = sel ? (dynamic_cast<ie::SpaceShip*>(sel) ? dynamic_cast<ie::SpaceShip*>(sel)->homings : 0) : 0;
    float nitroPct = 0;
    if (auto* ship = dynamic_cast<ie::SpaceShip*>(sel)) {
      nitroPct = clampf(ship->nitro / 3000.0f, 0.0f, 1.0f) * 100.0f;
    }
    const float bw = 96.0f;
    const float bx = W - 96 - 128;
    struct Btn { const char* glyph; std::string count; bool dim; };
    Btn items[3] = {
        {"_fireButton.png", "", false},
        {"_fireButtonHM.png", std::to_string(homings), homings == 0},
        {"_nitro.png", std::to_string(static_cast<int>(nitroPct)), nitroPct <= 0.0f},
    };
    for (int i = 0; i < 3; ++i) {
      const float y = H - (96 + 32) * (i + 1);
      const uint8_t alpha = items[i].dim ? 51 : 255;
      drawImageFile("_accelAnalog.png", bx, y, bw, bw, alpha);
      drawImageFile(items[i].glyph, bx, y, bw, bw, alpha);
      if (!items[i].count.empty()) {
        p.text(items[i].count, bx + bw / 2, y + bw * 0.34f, 18, accent8[0], accent8[1], accent8[2], 255, 1, true, false);
      }
    }
    p.fillRect(W - 96 + 40, H - 400 + 48, 16, 400 - 96, 255, 255, 255, 51);
    const float acel = clampf(input_.throttle, 0.0f, 1.0f);
    const float ky = (H - 400 + 48 + (400 - 96) * (1 - acel) - 48);
    drawImageFile("_accelAnalog.png", W - 96, ky, 96, 96);
    if (touchStickVisible_ && !stereoVr()) {
      drawImageFile("_backAnalog.png", touchStickBackX_, touchStickBackY_, 256, 256);
      drawImageFile("_stickAnalog.png", touchStickKnobX_, touchStickKnobY_, 96, 96);
    }
  }

  // ---- DOM game chrome (back / VR / fullscreen), top right (top 56, 40px tiles)
  {
    const float size = 40.0f, gap = 6.0f, y = 56.0f;
    const float startX = W - 8.0f - (size * 3 + gap * 2);
    // DOM game-chrome styling (drawn straight over the final composite HUD):
    // background rgba(0,0,0,0.35), 1px border rgba(accent,0.35), opaque icons.
    const uint8_t iconA = 255;
    for (int i = 0; i < 3; ++i) {
      const float x = startX + i * (size + gap);
      if (i == 1 && vrEnabled_) p.fillRect(x, y, size, size, accent8[0], accent8[1], accent8[2], 60);
      else p.fillRect(x, y, size, size, 0, 0, 0, 89);
      p.strokeRect(x, y, size, size, accent8[0], accent8[1], accent8[2], vrEnabled_ && i == 1 ? 200 : 89);
      const float cx = x + size / 2, cy = y + size / 2;
      // SVG viewBox 24 -> 20px glyph => 0.833 px per unit.
      const float u = 20.0f / 24.0f;
      if (i == 0) {
        // M14 5 L7 12 L14 19 (chevron)
        const float ox = cx - 12.0f * u, oy = cy - 12.0f * u;
        p.drawLine(ox + 14 * u, oy + 5 * u, ox + 7 * u, oy + 12 * u, 2 * u,
                   accent8[0], accent8[1], accent8[2], iconA);
        p.drawLine(ox + 7 * u, oy + 12 * u, ox + 14 * u, oy + 19 * u, 2 * u,
                   accent8[0], accent8[1], accent8[2], iconA);
      } else if (i == 1) {
        // VR goggles: two rounded rects + bridge
        const float ox = cx - 12.0f * u, oy = cy - 12.0f * u;
        auto rectOutline = [&](float rx, float ry, float rw, float rh) {
          p.fillRect(ox + rx, oy + ry, rw, 1.8f * u, accent8[0], accent8[1], accent8[2], iconA);
          p.fillRect(ox + rx, oy + ry + rh - 1.8f * u, rw, 1.8f * u, accent8[0], accent8[1], accent8[2], iconA);
          p.fillRect(ox + rx, oy + ry, 1.8f * u, rh, accent8[0], accent8[1], accent8[2], iconA);
          p.fillRect(ox + rx + rw - 1.8f * u, oy + ry, 1.8f * u, rh, accent8[0], accent8[1], accent8[2], iconA);
        };
        rectOutline(3.5f, 8.0f, 7.0f, 8.0f);
        rectOutline(13.5f, 8.0f, 7.0f, 8.0f);
        p.fillRect(ox + 10.5f * u, oy + 11.1f * u, 3.0f * u, 1.8f * u,
                   accent8[0], accent8[1], accent8[2], iconA);
      } else {
        // Fullscreen: four corner brackets (M4 9V4h5 ...)
        const float ox = cx - 12.0f * u, oy = cy - 12.0f * u;
        auto corner = [&](float x0, float y0, float dx, float dy) {
          p.drawLine(ox + x0 * u, oy + (y0 + dy * 5) * u, ox + x0 * u, oy + y0 * u, 2 * u,
                     accent8[0], accent8[1], accent8[2], iconA);
          p.drawLine(ox + x0 * u, oy + y0 * u, ox + (x0 + dx * 5) * u, oy + y0 * u, 2 * u,
                     accent8[0], accent8[1], accent8[2], iconA);
        };
        corner(4, 4, 1, 1);
        corner(20, 4, -1, 1);
        corner(4, 20, 1, -1);
        corner(20, 20, -1, -1);
      }
    }
  }

  if (showMs_ && smoothedFrameMs_ > 0) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f ms", smoothedFrameMs_);
    p.text(buf, W / 2, H - padY - 20, 16, 255, 255, 255, 153, 1, true, false);
  }
  netDropActive_ = false;
  if (mpPaused_ || mpReconnecting_) {
    const std::string title = mpReconnecting_
        ? std::string("Reconnecting\xE2\x80\xA6")
        : (mpPausedBy_.empty() ? std::string("Reconnecting\xE2\x80\xA6")
                               : "Waiting for " + mpPausedBy_);
    const float bw = 480.0f, bh = 148.0f;
    const float bx = W * 0.5f - bw * 0.5f;
    const float by = H * 0.30f;
    p.fillRect(bx, by, bw, bh, 0, 0, 0, 168);
    p.strokeRect(bx, by, bw, bh, accent8[0], accent8[1], accent8[2], 170);
    p.text(title.substr(0, 60), W * 0.5f, by + 22, 24, 255, 255, 255, 255, 1, true, true);
    p.text("The match is paused until the link is back.", W * 0.5f, by + 56, 14,
           255, 255, 255, 200, 1, true, false);
    if (mpHost_ && !mpPausedBy_.empty()) {
      const float bw2 = 280.0f, bh2 = 42.0f;
      const float bx2 = W * 0.5f - bw2 * 0.5f, by2 = by + 88.0f;
      p.fillRect(bx2, by2, bw2, bh2, 10, 14, 22, 220);
      p.strokeRect(bx2, by2, bw2, bh2, accent8[0], accent8[1], accent8[2], 190);
      p.text("Drop player & resume", W * 0.5f, by2 + 10, 16,
             accent8[0], accent8[1], accent8[2], 255, 1, true, true);
      netDropActive_ = true;
      netDropX_ = bx2; netDropY_ = by2; netDropW_ = bw2; netDropH_ = bh2;
    }
  }
  if (debugOverlay_) {
    char l1[128], l2[128], l3[128], l4[128], l5[128], l6[160], l7[160];
    const VulkanRenderer::Stats& gs = renderer_.stats();
    const float gpuMs = gs.gpuTimeMs;
    std::snprintf(l1, sizeof(l1), "q=%d th=%d fps=%.1f frame=%.1f work=%.1f gpu=%.1fms",
                  qualityLevel_, thermalStatus_, fps_, smoothedFrameMs_, workEmaMs_, gpuMs);
    std::snprintf(l2, sizeof(l2), "p50=%.1f p95=%.1f p99=%.1f ms", p50Ms_, p95Ms_, p99Ms_);
    std::snprintf(l3, sizeof(l3), "draws=%llu tris=%llu pipes=%llu",
                  static_cast<unsigned long long>(lastDraws_),
                  static_cast<unsigned long long>(lastTris_),
                  static_cast<unsigned long long>(lastPipes_));
    std::snprintf(l4, sizeof(l4), "vis=%d cull=%d lod=%d/%d/%d/%d mem=%.0fMB",
                  lastVisible_, lastCulled_, lodCounts_[0], lodCounts_[1], lodCounts_[2], lodCounts_[3], rssMb_);
    std::snprintf(l5, sizeof(l5), "screen=%d rtt=%dms scale=%.2f", static_cast<int>(screen_), netRttMs_,
                  renderer_.renderScale());
    std::snprintf(l6, sizeof(l6), "passes sky=%.1f scene=%.1f bb=%.1f post=%.1fms",
                  gs.gpuSkyMs, gs.gpuSceneMs, gs.gpuBillboardsMs, gs.gpuPostMs);
    std::snprintf(l7, sizeof(l7), "vram=%.1f/%.1fMB blk=%llu up=%uKB",
                  static_cast<double>(gs.gpuMemoryUsedBytes) / (1024.0 * 1024.0),
                  static_cast<double>(gs.gpuMemoryAllocatedBytes) / (1024.0 * 1024.0),
                  static_cast<unsigned long long>(gs.gpuMemoryBlocks), lastUploadKb_);
    const float bx = 10.0f, by = 30.0f, bw = 374.0f, bh = 124.0f;
    p.fillRect(bx, by, bw, bh, 0, 0, 0, 160);
    p.strokeRect(bx, by, bw, bh, accent8[0], accent8[1], accent8[2], 110);
    const char* lines[7] = {l1, l2, l3, l4, l5, l6, l7};
    for (int i = 0; i < 7; ++i) {
      p.text(lines[i], bx + 8, by + 7 + i * 16, 12, 190, 255, 220, 235, 0, false, false);
    }
  }
  lastLockOn_ = hudLockOn;
}

// ============================================================================
// Menu / pause / result painting
void EngineHost::resetRegions() { regions_.clear(); }
void EngineHost::addRegion(const std::string& id, float x, float y, float w, float h) {
  UiRegion r;
  r.id = id; r.x = x; r.y = y; r.w = w; r.h = h;
  regions_.push_back(r);
}

void EngineHost::paintMenu() {
  if (hudImage_.rgba.empty()) return;
  std::fill(hudImage_.rgba.begin(), hudImage_.rgba.end(), static_cast<uint8_t>(0));
  Painter p(hudImage_, 1280.0f, 720.0f, true);
  p.fillAll(4, 8, 14, 107);  // menu dim over the 3D background
  resetRegions();
  const auto accentArr = menuAccent();
  const uint8_t* accent = accentArr.data();
  auto imgFile = [&](const std::string& file) -> const ImageData* { return cpuImage(file, false); };
  auto drawIcon = [&](const std::string& file, float x, float y, float w, float h, uint8_t a = 255) {
    if (const ImageData* im = imgFile(file)) p.drawImage(*im, x, y, w, h, a);
    else p.fillRect(x, y, w, h, 30, 40, 50, 180);
  };
  auto textMid = [&](const std::string& str, float x, float yCenter, float size, uint8_t r, uint8_t g,
                     uint8_t b, uint8_t a = 255, int align = 0, bool shadow = false, bool bold = true) {
    return p.text(str, x, yCenter - size * 0.5f, size, r, g, b, a, align, shadow, bold);
  };
  auto teamColorOf = [&](const std::string& team) -> std::array<uint8_t, 3> {
    int idx = 0;
    if (team == "team2") idx = 1;
    else if (team == "team3") idx = 2;
    else if (team == "team4") idx = 3;
    const uint32_t c = teamColors_[idx];
    return {static_cast<uint8_t>((c >> 16) & 0xff),
            static_cast<uint8_t>((c >> 8) & 0xff),
            static_cast<uint8_t>(c & 0xff)};
  };
  auto teamNameOf = [](const std::string& team) -> std::string {
    if (team.rfind("team", 0) == 0 && team.size() > 4) return "Team " + team.substr(4);
    return team.empty() ? std::string("Team 1") : team;
  };
  auto paintChrome = [&](const std::string& primaryLabel, const std::string& primaryId) {
    // Right action column (1/8 of 1280).
    const float x0 = 1120.0f;
    p.fillRect(x0, 0, 160, 720, 6, 10, 16, 140);
    p.fillRect(x0, 0, 1.2f, 720, 255, 255, 255, 26);
    textMid("ACTIONS", x0 + 12, 14, 11, accent[0], accent[1], accent[2], 140, 0, false, true);
    auto box = [&](float x, float y, float s) {
      p.fillRect(x, y, s, s, 10, 14, 22, 153);
      p.strokeRect(x, y, s, s, accent[0], accent[1], accent[2], 61);
    };
    // Fullscreen (x = 1280 - 60 = 1220, y = 22, size 44).
    box(1220, 22, 44);
    {
      const float cx = 1242, cy = 44, q = 11, arm = 6;
      auto bar = [&](float x, float y, float w, float h) {
        p.fillRect(x, y, w, h, accent[0], accent[1], accent[2], 230);
      };
      bar(cx - q, cy - q, arm, 2); bar(cx - q, cy - q, 2, arm);
      bar(cx + q - arm, cy - q, arm, 2); bar(cx + q - 2, cy - q, 2, arm);
      bar(cx - q, cy + q - 2, arm, 2); bar(cx - q, cy + q - arm, 2, arm);
      bar(cx + q - arm, cy + q - 2, arm, 2); bar(cx + q - 2, cy + q - arm, 2, arm);
    }
    addRegion("fs", 1220, 22, 44, 44);
    // VR goggles (x = 1168, y = 22, size 44).
    box(1168, 22, 44);
    if (vrEnabled_) p.strokeRect(1168, 22, 44, 44, accent[0], accent[1], accent[2], 220);
    {
      const float lx = 1168 + 8.4f, ly = 22 + 14.5f, lensW = 11.4f, h = 15.0f;
      p.strokeRect(lx, ly, lensW, h, accent[0], accent[1], accent[2], 210);
      p.strokeRect(lx + 27.3f - lensW, ly, lensW, h, accent[0], accent[1], accent[2], 210);
      p.fillRect(lx + lensW, ly + h / 2 - 1, 27.3f - lensW * 2, 2, accent[0], accent[1], accent[2], 210);
    }
    addRegion("vr-toggle", 1168, 22, 44, 44);
    // Primary tile (160x160) at the top of the stack.
    if (!primaryLabel.empty()) {
      p.fillRect(x0, 74, 160, 160, accent[0], accent[1], accent[2], 36);
      p.strokeRect(x0, 74, 160, 160, accent[0], accent[1], accent[2], 191);
      textMid(primaryLabel, x0 + 80, 74 + 80 + 1, 18, accent[0], accent[1], accent[2], 255, 1, false, true);
      addRegion(primaryId, x0, 74, 160, 160);
    }
    // Back tile (160x160 at bottom right).
    p.fillRect(x0, 560, 160, 160, 10, 14, 22, 184);
    p.strokeRect(x0, 560, 160, 160, accent[0], accent[1], accent[2], 71);
    textMid("back", x0 + 80, 560 + 80 + 1, 16, accent[0], accent[1], accent[2], 255, 1, false, true);
    addRegion("back", x0, 560, 160, 160);
  };

  std::vector<std::string> crumbs;
  switch (screen_) {
    case UiScreen::MainMenu: crumbs = {"MAIN MENU"}; break;
    case UiScreen::SinglePlayer: crumbs = {"MAIN MENU", "SINGLE PLAYER"}; break;
    case UiScreen::ModeCTF: crumbs = {"MAIN MENU", "SINGLE PLAYER", "CAPTURE THE FLAG"}; break;
    case UiScreen::ModeTT: crumbs = {"MAIN MENU", "SINGLE PLAYER", "TIME TRIAL"}; break;
    case UiScreen::ModeTracks: {
      const char* cap = trackDiff_ == "normal" ? "LEO" : trackDiff_ == "hard" ? "DRACO" : "PEGASUS";
      crumbs = {"MAIN MENU", "SINGLE PLAYER", "TIME TRIAL", cap};
      break;
    }
    case UiScreen::ModeKOTS: crumbs = {"MAIN MENU", "SINGLE PLAYER", "KING OF THE SYSTEM"}; break;
    case UiScreen::ModeSURV: crumbs = {"MAIN MENU", "SINGLE PLAYER", "SURVIVAL"}; break;
    case UiScreen::Briefing: {
      crumbs = {"MAIN MENU", "SINGLE PLAYER"};
      if (briefingLevel_.rfind("ctf-", 0) == 0) {
        crumbs.push_back("CAPTURE THE FLAG");
      } else if (briefingLevel_.rfind("tt-", 0) == 0) {
        crumbs.push_back("TIME TRIAL");
        const size_t p1 = briefingLevel_.find('-');
        const size_t p2 = briefingLevel_.find('-', p1 + 1);
        std::string diff = p1 != std::string::npos ? briefingLevel_.substr(p1 + 1, p2 - p1 - 1) : "";
        if (diff == "easy") crumbs.push_back("EASY");
        else if (diff == "normal") crumbs.push_back("LEO");
        else if (diff == "hard") crumbs.push_back("DRACO");
      } else if (briefingLevel_.rfind("kots-", 0) == 0) {
        crumbs.push_back("KING OF THE SYSTEM");
      } else if (briefingLevel_.rfind("surv-", 0) == 0) {
        crumbs.push_back("SURVIVAL");
      }
      crumbs.push_back("BRIEFING");
      break;
    }
    case UiScreen::Settings:
      if (settingsReturn_ == UiScreen::Paused) crumbs = {"PAUSED", "SETTINGS"};
      else crumbs = {"MAIN MENU", "SETTINGS"};
      break;
    case UiScreen::About: crumbs = {"MAIN MENU", "ABOUT"}; break;
    case UiScreen::Message: crumbs = {"MAIN MENU", messageTitle_}; break;
    case UiScreen::Hangar: crumbs = {"MAIN MENU", "HANGAR"}; break;
    case UiScreen::Social: crumbs = {"MAIN MENU", "SOCIAL"}; break;
    case UiScreen::Shop: crumbs = {"MAIN MENU", "HANGAR", "SHOP"}; break;
    case UiScreen::Multiplayer: crumbs = {"MAIN MENU", "MULTIPLAYER"}; break;
    case UiScreen::Room: crumbs = {"MAIN MENU", "MULTIPLAYER", mpRoomTitle_.empty() ? "ROOM" : mpRoomTitle_}; break;
    default: crumbs = {"MAIN MENU"}; break;
  }

  // One maximised content rectangle (left of the action column).
  p.fillRect(0, 0, 1120, 720, 8, 12, 20, 163);
  p.strokeRect(0, 0, 1120, 720, 255, 255, 255, 30);
  // Navbar band inside the content rectangle.
  p.fillRect(0, 0, 1120, 48, 4, 8, 14, 107);
  p.fillRect(0, 48, 1120, 1.2f, 255, 255, 255, 26);
  // Path crumbs (current one underlined) + right-aligned balance readout.
  {
    const char* sep = "  \xE2\x80\xBA  ";
    const float sepW = p.measureText(sep, 14);
    float x = 24.0f;
    for (size_t i = 0; i < crumbs.size(); ++i) {
      const bool current = i + 1 == crumbs.size();
      const float w = p.measureText(crumbs[i], 14);
      const uint8_t ca = current ? 255 : 184;
      textMid(crumbs[i], x, 24, 14, accent[0], accent[1], accent[2], ca, 0, false, true);
      if (current) {
        p.fillRect(x, 35, w, 1.5f, accent[0], accent[1], accent[2], 230);
      } else {
        addRegion("crumb:" + std::to_string(i), x - 4, 13, w + 8, 22);
        textMid(sep, x + w, 24, 14, 255, 255, 255, 82, 0, false, true);
      }
      x += w + (current ? 0.0f : sepW);
    }
    textMid(satsLabel(walletSats_), 1120 - 24, 24, 13, accent[0], accent[1], accent[2], 255, 2, false, true);
  }

  struct IconDef { std::string id, label, file; };
  auto paintIconGrid = [&](const std::vector<IconDef>& icons, float colX, float colY, float colW, float colH,
                           bool heading, float yStartIn) {
    float y = yStartIn;
    if (heading) y += 34;
    const int perRow = icons.size() <= 3 ? static_cast<int>(icons.size()) : static_cast<int>(std::ceil(icons.size() / 2.0));
    const float cellW = (colW - 40) / std::max(1, perRow);
    const float iconSize = std::min(160.0f, cellW * 0.92f);
    const int rows = static_cast<int>(std::ceil(static_cast<double>(icons.size()) / std::max(1, perRow)));
    const float rowStep = iconSize + 52.0f;
    const float startY = heading ? y : colY + (colH - rows * rowStep) * 0.5f;
    for (size_t i = 0; i < icons.size(); ++i) {
      const int row = static_cast<int>(i) / perRow;
      const int colIdx = static_cast<int>(i) % perRow;
      const float cx = colX + 20 + cellW * colIdx + cellW * 0.5f;
      const float cy = startY + row * rowStep + iconSize * 0.5f;
      drawIcon(icons[i].file, cx - iconSize / 2, cy - iconSize / 2, iconSize, iconSize);
      textMid(icons[i].label, cx, cy + iconSize / 2 + 18, 14, accent[0], accent[1], accent[2], 230, 1, false, true);
      addRegion(icons[i].id, cx - iconSize / 2, cy - iconSize / 2, iconSize, iconSize + 34);
    }
  };
  auto paintButton = [&](const std::string& id, const std::string& label, float x, float y, float w, float h) {
    const ImageData* plate = imgFile("_menubtn.png");
    if (plate) p.drawImage(*plate, x, y, w, h, 235);
    else p.fillRect(x, y, w, h, 10, 14, 22, 184);
    p.strokeRect(x, y, w, h, accent[0], accent[1], accent[2], 77);
    textMid(label, x + w / 2, y + h / 2 + 1, 17, 4, 8, 14, 184, 1, false, true);
    textMid(label, x + w / 2, y + h / 2, 17, accent[0], accent[1], accent[2], 255, 1, false, true);
    addRegion(id, x, y, w, h);
  };
  auto drawSliderRow = [&](float xLabel, float yC, float xRight, float w, const std::string& label,
                           float value, float minV, float maxV, const std::string& valueText,
                           const std::string& rowId, float fs) {
    textMid(label, xLabel, yC, fs, 255, 255, 255, 184, 0, false, false);
    const float tw = 240, tx = xRight - tw - 74, ty = yC - 3;
    p.fillRect(tx, ty, tw, 6, 255, 255, 255, 41);
    const float frac = maxV > minV ? clampf((value - minV) / (maxV - minV), 0.0f, 1.0f) : 0.0f;
    const float kx = tx + tw * frac;
    p.fillRect(tx, ty, kx - tx, 6, accent[0], accent[1], accent[2], 255);
    p.fillCircle(kx, ty + 3, 8, accent[0], accent[1], accent[2], 255);
    textMid(valueText, xRight, yC, std::max(13.0f, fs - 1), accent[0], accent[1], accent[2], 255, 2, false, false);
    addRegion(rowId, tx - 8, ty - 14, tw + 16, 32);
  };
  auto drawCheckRow = [&](float xLabel, float yC, float xRight, const std::string& label, bool on,
                          const std::string& rowId, float fs, float boxSize) {
    textMid(label, xLabel, yC, fs, 255, 255, 255, 184, 0, false, false);
    const float bx = xRight - boxSize, by = yC - boxSize * 0.5f;
    p.strokeRect(bx, by, boxSize, boxSize, accent[0], accent[1], accent[2], 140);
    if (on) p.fillCircle(bx + boxSize / 2, by + boxSize / 2, (boxSize - 8) * 0.5f,
                         accent[0], accent[1], accent[2], 255);
    addRegion(rowId, bx - 10, yC - 16, boxSize + 20, 32);
  };

  const float panelY = 56, panelH = 664;
  std::string primaryLabel, primaryId;
  switch (screen_) {
    case UiScreen::MainMenu:
      paintIconGrid({
        {"/single-player", "SINGLE PLAYER", "_singlePlayer.png"},
        {"/multiplayer", "MULTIPLAYER", "_multiPlayer.png"},
        {"/social", "SOCIAL", "_multiPlayer.png"},
        {"/hangar", "HANGAR", "Fighter3_icon.png"},
        {"/settings", "SETTINGS", "_optionsIcon.png"},
        {"/about", "ABOUT", "_about.png"},
      }, 0, panelY, 1120, panelH, false, panelY + 22);
      break;
    case UiScreen::SinglePlayer:
      paintIconGrid({
        {"/ctf", "CAPTURE THE FLAG", "_ctf.png"},
        {"/tt", "TIME TRIAL", "_timeTrial.png"},
        {"/kots", "KING OF THE SYSTEM", "_kots.png"},
        {"/survival", "SURVIVAL", "_survival.png"},
      }, 0, panelY, 1120, panelH, false, panelY + 22);
      break;
    case UiScreen::ModeCTF:
      paintIconGrid({
        {"/briefing/ctf-easy", "PEGASUS", "_easy.png"},
        {"/briefing/ctf-normal", "LEO", "_normal.png"},
        {"/briefing/ctf-hard", "DRACO", "_hard.png"},
      }, 0, panelY, 1120, panelH, false, panelY + 22);
      break;
    case UiScreen::ModeTT:
      paintIconGrid({
        {"/tt/easy", "PEGASUS", "_easy.png"},
        {"/tt/normal", "LEO", "_normal.png"},
        {"/tt/hard", "DRACO", "_hard.png"},
      }, 0, panelY, 1120, panelH, false, panelY + 22);
      break;
    case UiScreen::ModeTracks: {
      std::vector<IconDef> btns;
      if (trackDiff_ == "hard") {
        btns.push_back({"/briefing/tt-hard-01", "Demo Track", ""});
      } else if (trackDiff_ == "normal") {
        for (int i = 1; i <= 4; ++i) {
          char l[32]; std::snprintf(l, sizeof(l), "Track %02d", i);
          btns.push_back({"/briefing/tt-normal-0" + std::to_string(i), l, ""});
        }
      } else {
        for (int i = 1; i <= 5; ++i) {
          char l[32]; std::snprintf(l, sizeof(l), "Track %02d", i);
          btns.push_back({"/briefing/tt-easy-0" + std::to_string(i), l, ""});
        }
      }
      float y = panelY + 22;
      for (const auto& b : btns) {
        paintButton(b.id, b.label, 24, y, 504, 46);
        y += 46 + 12;
      }
      const char* wm = trackDiff_ == "normal" ? "_normal.png" : trackDiff_ == "hard" ? "_hard.png" : "_easy.png";
      if (const ImageData* im = imgFile(wm)) {
        p.drawImage(*im, 568 + 276 - 150, panelY + 332 - 150, 300, 300, 46);
      }
      break;
    }
    case UiScreen::ModeKOTS:
    case UiScreen::ModeSURV: {
      const bool kots = screen_ == UiScreen::ModeKOTS;
      const std::string base = kots ? "kots" : "surv";
      const std::string mode = teamsMode_ ? "teams" : "solo";
      const std::string prefix = "/briefing/" + base + "-" + mode + "-";
      const std::vector<IconDef> icons = {
          {prefix + "easy", "PEGASUS", "_easy.png"},
          {prefix + "normal", "LEO", "_normal.png"},
          {prefix + "hard", "DRACO", "_hard.png"},
      };
      paintIconGrid(icons, 0, panelY, 1120, panelH, false, panelY + 22);
      // The TEAMS / SOLO button sits below the icon block at y = 500.
      paintButton("mode-toggle", teamsMode_ ? "TEAMS" : "SOLO", 24, 500, 1072, 46);
      break;
    }
    case UiScreen::Briefing: {
      primaryLabel = "start";
      primaryId = "briefing:start";
      const float colY = 56, colH = 664;
      const float leftX = 0, leftW = 552, rightX = 568, rightW = 552;
      // Left panel: roster.
      const int totalEntries = static_cast<int>(briefingRoster_.size());
      std::vector<int> visibleIdx;
      std::vector<std::string> teams;
      for (int i = 0; i < totalEntries; ++i) {
        const auto& e = briefingRoster_[static_cast<size_t>(i)];
        if (std::find(teams.begin(), teams.end(), e.team) == teams.end()) teams.push_back(e.team);
      }
      std::sort(teams.begin(), teams.end());
      if (!briefingFilterTeam_.empty() &&
          std::find(teams.begin(), teams.end(), briefingFilterTeam_) == teams.end()) {
        briefingFilterTeam_.clear();
      }
      for (int i = 0; i < totalEntries; ++i) {
        const auto& e = briefingRoster_[static_cast<size_t>(i)];
        if (briefingFilterTeam_.empty() || e.team == briefingFilterTeam_) visibleIdx.push_back(i);
      }
      textMid("ROSTER \xE2\x80\xA2 " + std::to_string(visibleIdx.size()) + "/" + std::to_string(totalEntries),
              leftX + 20, colY + 22 + 4, 19, 255, 255, 255, 255, 0, false, true);
      // Team filter chips (ALL + teams present).
      {
        float fx = leftX + 20;
        const float fy = colY + 22 + 34 - 6;  // 106
        auto chip = [&](const std::string& id, const std::string& label, const std::array<uint8_t, 3>& c,
                        bool active) {
          const float w = p.measureText(label, 11) + 18;
          p.fillRect(fx, fy, w, 20, active ? c[0] : 10, active ? c[1] : 14, active ? c[2] : 22,
                     active ? 77 : 184);
          p.strokeRect(fx, fy, w, 20, c[0], c[1], c[2], active ? 230 : 90);
          textMid(label, fx + w / 2, fy + 10 + 1, 11, active ? c[0] : 255, active ? c[1] : 255,
                  active ? c[2] : 255, active ? 255 : 179, 1, false, true);
          addRegion(id, fx, fy, w, 20);
          fx += w + 6;
        };
        chip("roster-filter:all", "ALL", {accent[0], accent[1], accent[2]}, briefingFilterTeam_.empty());
        for (const auto& t : teams) {
          const auto c = teamColorOf(t);
          chip("roster-filter:" + t, teamNameOf(t), c, briefingFilterTeam_ == t);
        }
      }
      const int rowCount = std::max(1, static_cast<int>(visibleIdx.size()) + 1);
      const float available = colH - 46 - 34;
      const float rowH = std::max(34.0f, std::min(56.0f, available / rowCount));
      const float fs = std::max(14.0f, std::min(18.0f, rowH * 0.31f));
      const float rowStartY = colY + 22 + 34 + 26;  // 138
      const float labelX = leftX + 20;
      const float valueRight = leftX + leftW - 20;
      // Scroll clamp: one Add Bot row + visible rows must fit inside the panel.
      const float bottomLimit = colY + colH - 4;
      const float listBottom = rowStartY + (rowCount - 1) * rowH + rowH * 0.5f;
      const int maxScroll = listBottom > bottomLimit
                                ? static_cast<int>(std::ceil((listBottom - bottomLimit) / rowH))
                                : 0;
      briefingMaxScroll_ = std::max(0, maxScroll);
      briefingScroll_ = std::max(0, std::min(briefingScroll_, briefingMaxScroll_));
      int drawnRows = 0;
      for (size_t vi = 0; vi < visibleIdx.size(); ++vi) {
        const int origIdx = visibleIdx[vi];
        const BriefingEntry& e = briefingRoster_[static_cast<size_t>(origIdx)];
        const int rowPos = static_cast<int>(vi) - briefingScroll_;
        if (rowPos < 0) continue;
        const float rowY = rowStartY + rowPos * rowH;
        const float rowTop = rowY - rowH * 0.5f;
        if (rowTop >= bottomLimit) continue;
        ++drawnRows;
        const float rowHgt = rowH - 6;
        const float midY = rowY;
        const auto tc = teamColorOf(e.team);
        if (e.you) {
          p.fillRect(labelX - 10, rowTop, valueRight - labelX + 14, rowHgt,
                     accent[0], accent[1], accent[2], 26);
        }
        // Team-coloured stripe on the row's left edge.
        p.fillRect(labelX - 10, rowTop, 3, rowHgt, tc[0], tc[1], tc[2], 230);
        const float chipW = 122, gap = 8;
        const float chipH = std::max(24.0f, rowHgt - 8);
        float right = valueRight;
        if (e.removable) {
          const float rx = right - 24;
          p.fillRect(rx, rowTop, 24, rowHgt, 70, 18, 18, 107);
          p.strokeRect(rx, rowTop, 24, rowHgt, 255, 122, 82, 128);
          textMid("\xC3\x97", rx + 12, midY + 1, 15, 255, 176, 160, 255, 1, false, true);
          addRegion("briefing-remove:" + std::to_string(origIdx), rx, rowTop, 24, rowHgt);
          right -= 24 + gap;
        }
        // TEAM chip.
        {
          const float cx = right - chipW;
          const float chH = std::max(24.0f, rowHgt - 8);
          const float cy = midY - chH * 0.5f;
          const float chipFont = std::max(12.0f, fs - 2.0f);
          p.fillRect(cx, cy, chipW, chH, 10, 14, 22, 184);
          p.strokeRect(cx, cy, chipW, chH, tc[0], tc[1], tc[2], 77);
          textMid("TEAM: " + teamNameOf(e.team), cx + chipFont * 0.6f, cy + chH * 0.5f + 1, chipFont,
                  tc[0], tc[1], tc[2], 255, 0, false, true);
          textMid("\xE2\x96\xBE", cx + chipW - chipFont * 0.6f, cy + chH * 0.5f + 1, chipFont,
                  tc[0], tc[1], tc[2], 255, 2, false, true);
          addRegion("briefing-team:" + std::to_string(origIdx), cx, cy, chipW, chH);
          right -= chipW + gap;
        }
        if (!e.aiLabel.empty()) {
          const float cx = right - chipW;
          const float chH = std::max(24.0f, rowHgt - 8);
          const float cy = midY - chH * 0.5f;
          const float chipFont = std::max(12.0f, fs - 2.0f);
          p.fillRect(cx, cy, chipW, chH, 10, 14, 22, 184);
          p.strokeRect(cx, cy, chipW, chH, accent[0], accent[1], accent[2], 77);
          textMid("AI: " + e.aiLabel, cx + chipFont * 0.6f, cy + chH * 0.5f + 1, chipFont,
                  accent[0], accent[1], accent[2], 255, 0, false, true);
          textMid("\xE2\x96\xBE", cx + chipW - chipFont * 0.6f, cy + chH * 0.5f + 1, chipFont,
                  accent[0], accent[1], accent[2], 255, 2, false, true);
          addRegion("briefing-ai:" + std::to_string(origIdx), cx, cy, chipW, chH);
          right -= chipW + gap;
        }
        // Name + YOU badge.
        textMid(e.name, labelX, midY + 1, fs, tc[0], tc[1], tc[2], 255, 0, false, true);
        if (e.you) {
          const float nameW = p.measureText(e.name, fs);
          const float bx = labelX + nameW + 8;
          const float bw = p.measureText("YOU", 10) + 12;
          p.fillRect(bx, midY - 8, bw, 16, tc[0], tc[1], tc[2], 217);
          textMid("YOU", bx + 6, midY + 1, 10, 10, 14, 22, 255, 0, false, true);
        }
      }
      // Add Bot button (scrolls with the list and is clipped to the panel).
      {
        const float bh = std::max(32.0f, std::min(44.0f, rowH - 10));
        const float bw = leftW - 48;
        const float bx = leftX + 24;
        const int addPos = static_cast<int>(visibleIdx.size()) - briefingScroll_;
        const float addRowY = rowStartY + addPos * rowH;
        const float by = addRowY - bh * 0.5f;
        if (by + bh <= bottomLimit + 2) {
          p.fillRect(bx, by, bw, bh, 10, 14, 22, 184);
          p.strokeRect(bx, by, bw, bh, accent[0], accent[1], accent[2], 71);
          textMid("Add Bot", bx + bw / 2, addRowY + 1, std::max(13.0f, fs - 1), accent[0], accent[1], accent[2],
                  255, 1, false, true);
          addRegion("briefing:add", bx, by, bw, bh);
        }
      }
      (void)drawnRows;
      // Right panel: mission + high scores + footer.
      textMid("MISSION", rightX + 20, colY + 22 + 4, 19, 255, 255, 255, 255, 0, false, true);
      {
        float ly = colY + 22 + 34;
        const float maxW = rightW - 40;
        std::string text = briefingText_.empty() ? "No briefing text." : briefingText_;
        std::string line;
        size_t pos = 0;
        auto flush = [&]() {
          if (line.empty()) return;
          textMid(line, rightX + 20, ly, 14, 255, 255, 255, 255, 0, false, false);
          ly += 14 * 1.45f;
          line.clear();
        };
        while (pos <= text.size()) {
          size_t next = text.find(' ', pos);
          if (next == std::string::npos) next = text.size();
          std::string word = text.substr(pos, next - pos);
          std::string candidate = line.empty() ? word : line + " " + word;
          if (p.measureText(candidate, 14, false) > maxW && !line.empty()) {
            flush();
            line = word;
          } else {
            line = candidate;
          }
          if (next == text.size()) break;
          pos = next + 1;
        }
        flush();
        ly += 16;
        textMid("HIGH SCORES", rightX + 20, ly, 14, 255, 255, 255, 204, 0, false, false);
        ly += 14 * 1.5f + 2;  // Web paintLines advance + next line gapBefore 2
        // Web loadScores + GameScore.toVisual: per-match runs grouped by the
        // shared match timestamp, best-first per mode, top 10 rows.
        std::map<long long, std::vector<const LocalScoreRun*>> grouped;
        long long fallbackAt = -1;
        for (const LocalScoreRun& r : localScores_) {
          if (!briefingSave_.empty() && r.save != briefingSave_) continue;
          if (!briefingScoreType_.empty() && r.type != briefingScoreType_) continue;
          const long long key = r.at > 0 ? r.at : fallbackAt--;
          grouped[key].push_back(&r);
        }
        struct BriefingGroup {
          std::vector<const LocalScoreRun*> entries;
          long long key = 0;
        };
        std::vector<BriefingGroup> groups;
        for (auto& kv : grouped) {
          bool hasControl = false;
          for (const LocalScoreRun* e : kv.second) if (e->control) { hasControl = true; break; }
          if (!hasControl) continue;
          BriefingGroup g;
          g.entries = kv.second;
          const std::string& type = g.entries.front()->type;
          if (type == "CTF") {
            long long total = 0;
            for (const LocalScoreRun* e : g.entries) total += e->control ? -e->points : e->points;
            g.key = total;
          } else if (type == "KOTS" || type == "SURV") {
            long long best = 0;
            for (const LocalScoreRun* e : g.entries) if (e->control) best = e->score;
            g.key = -best;
          } else {
            long long total = 0;
            for (const LocalScoreRun* e : g.entries) total = std::max(total, static_cast<long long>(e->timeMs) + 1);
            g.key = total;
          }
          groups.push_back(std::move(g));
        }
        std::stable_sort(groups.begin(), groups.end(), [](const BriefingGroup& a, const BriefingGroup& b) {
          return a.key < b.key;
        });
        std::vector<std::string> rows;
        for (const BriefingGroup& g : groups) {
          if (rows.size() >= 10) break;
          const std::string& type = g.entries.front()->type;
          if (type == "TT") {
            const LocalScoreRun* own = nullptr;
            for (const LocalScoreRun* e : g.entries) if (e->control) { own = e; break; }
            if (!own) continue;
            char buf[160];
            std::snprintf(buf, sizeof(buf), "%s - %s", own->name.c_str(),
                          formatTimeMs(static_cast<float>(own->timeMs)).c_str());
            rows.push_back(buf);
          } else if (type == "CTF") {
            std::string ret, name;
            for (const LocalScoreRun* e : g.entries) {
              if (e->control) {
                ret = std::to_string(e->points) + ret;
                name = e->name;
              }
            }
            for (const LocalScoreRun* e : g.entries) {
              if (!e->control) ret += " : " + std::to_string(e->points);
            }
            rows.push_back(name.empty() ? ret : name + " - " + ret);
          } else if (type == "KOTS" || type == "SURV") {
            const LocalScoreRun* ours = nullptr;
            const LocalScoreRun* theirs = nullptr;
            for (const LocalScoreRun* e : g.entries) {
              if (e->control) ours = e;
              else if (!theirs || e->score > theirs->score) theirs = e;
            }
            if (!ours) continue;
            auto fmt = [&](int value) {
              return type == "KOTS" ? formatClockMs(static_cast<float>(value)) : std::to_string(value);
            };
            rows.push_back((ours->name.empty() ? std::string("You") : ours->name) + " - " + fmt(ours->score) +
                           " (" + (theirs ? fmt(theirs->score) : std::string("-")) + ")");
          } else {
            const LocalScoreRun* own = g.entries.front();
            for (const LocalScoreRun* e : g.entries) if (e->control) { own = e; break; }
            char buf[160];
            std::snprintf(buf, sizeof(buf), "%s - %d", own->name.c_str(), own->score);
            rows.push_back(buf);
          }
        }
        if (rows.empty()) {
          textMid("no scores yet", rightX + 20, ly, 12, 255, 255, 255, 115, 0, false, false);
        } else {
          for (size_t i = 0; i < rows.size() && i < 10; ++i) {
            textMid(rows[i], rightX + 20, ly, 12, 255, 255, 255, 184, 0, false, false);
            ly += 12 * 1.45f + 2;
          }
        }
      }
      if (briefingLevel_.rfind("tt-", 0) == 0) {
        textMid("beat the clock, collect the gates", rightX + 20, colY + colH - 20, 13, 255, 255, 255,
                128, 0, false, false);
      }
      break;
    }
    case UiScreen::Settings: {
      primaryLabel = "save";
      primaryId = "save";
      // Tabs: GENERAL / CONTROLS at y=56, h=32.
      {
        float tx = 0;
        struct Tab { const char* label; int id; };
        Tab tabs[2] = {{"GENERAL", 0}, {"CONTROLS", 1}};
        for (const Tab& t : tabs) {
          const float tw = std::max(150.0f, p.measureText(t.label, 15) + 52);
          const bool active = settingsTab_ == t.id;
          p.fillRect(tx, panelY, tw, 32, active ? accent[0] : 10, active ? accent[1] : 14,
                     active ? accent[2] : 22, active ? 61 : 140);
          p.strokeRect(tx, panelY, tw, 32, active ? accent[0] : 255, active ? accent[1] : 255,
                       active ? accent[2] : 255, active ? 230 : 46);
          textMid(t.label, tx + tw / 2, panelY + 16 + 1, 15, active ? accent[0] : 255,
                  active ? accent[1] : 255, active ? accent[2] : 255, active ? 255 : 166, 1, false, true);
          addRegion(t.id == 0 ? "options-tab:settings" : "options-tab:controls", tx, panelY, tw, 32);
          tx += tw + 8;
        }
      }
      const float colY = panelY + 44;  // 100
      const float colH = panelH - 44;  // 620
      const float leftX = 0, leftW = 552, rightX = 568, rightW = 552;
      if (settingsTab_ == 0) {
        textMid("SETTINGS", leftX + 20, colY + 22 + 4, 19, 255, 255, 255, 255, 0, false, true);
        const int rowsN = 12;
        const float available = colH - 46 - 34 - 26;
        const float rowH = std::max(34.0f, std::min(56.0f, available / rowsN));
        const float fs = std::max(14.0f, std::min(18.0f, rowH * 0.31f));
        const float labelX = leftX + 20, valueRight = leftX + leftW - 20;
        float y = colY + 22 + 34;
        auto hexStr = [](uint32_t c) {
          char buf[16];
          std::snprintf(buf, sizeof(buf), "#%06x", c & 0xffffffu);
          return std::string(buf);
        };
        auto rgbOf = [](uint32_t c, uint8_t& r, uint8_t& g, uint8_t& b) {
          r = static_cast<uint8_t>((c >> 16) & 0xff);
          g = static_cast<uint8_t>((c >> 8) & 0xff);
          b = static_cast<uint8_t>(c & 0xff);
        };
        // Username text row.
        textMid("Username", labelX, y, fs, 255, 255, 255, 184, 0, false, false);
        {
          const float w = 280, h = std::max(28.0f, std::min(38.0f, rowH - 10));
          const float bx = valueRight - w, by = y - h / 2;
          p.fillRect(bx, by, w, h, 0, 0, 0, 115);
          p.strokeRect(bx, by, w, h, 255, 255, 255, 64);
          textMid(username_, bx + 8, y, std::max(15.0f, fs), accent[0], accent[1], accent[2], 255, 0, false, false);
          addRegion("row:username", bx, by, w, h);
        }
        y += rowH;
        // Colour rows.
        const char* colorLabels[4] = {"Team 1 Colour (you)", "Team 2 Colour", "Team 3 Colour", "Team 4 Colour"};
        for (int i = 0; i < 4; ++i) {
          textMid(colorLabels[i], labelX, y, fs, 255, 255, 255, 184, 0, false, false);
          const float sw = 28, sh = std::max(16.0f, std::min(22.0f, rowH * 0.4f));
          const float sx = valueRight - sw, sy = y - sh / 2;
          uint8_t cr, cg, cb; rgbOf(teamColors_[i], cr, cg, cb);
          p.fillRect(sx, sy, sw, sh, cr, cg, cb, 255);
          p.strokeRect(sx, sy, sw, sh, 255, 255, 255, 166);
          textMid(hexStr(teamColors_[i]), sx - 9, y, 12, accent[0], accent[1], accent[2], 184, 2, false, false);
          addRegion("row:team" + std::to_string(i + 1) + "Color", labelX, y - 16, valueRight - labelX, 32);
          y += rowH;
        }
        // Sliders.
        drawSliderRow(labelX, y, valueRight, leftW, "Draw Distance", distance_, 128, 512,
                      std::to_string(static_cast<int>(std::lround(distance_))), "row:distance", fs);
        y += rowH;
        {
          static const char* kDetails[5] = {"Very High", "High", "Normal", "Low", "Very Low"};
          const int di = std::max(0, std::min(4, detailLevel_));
          drawSliderRow(labelX, y, valueRight, leftW, "3D Detail", static_cast<float>(detailLevel_), 0, 4,
                        kDetails[di], "row:detail", fs);
        }
        y += rowH;
        drawSliderRow(labelX, y, valueRight, leftW, "Music Volume", musicVolume_, 0, 1,
                      std::to_string(static_cast<int>(std::lround(musicVolume_ * 100))) + "%",
                      "row:musicVolume", fs);
        y += rowH;
        // Checks.
        const float boxSize = std::max(18.0f, std::min(24.0f, rowH * 0.42f));
        drawCheckRow(labelX, y, valueRight, "Special Effects", billboards_, "row:billboards", fs, boxSize);
        y += rowH;
        drawCheckRow(labelX, y, valueRight, "Speed Blur", zoomBlur_, "row:zoomBlur", fs, boxSize);
        y += rowH;
        drawCheckRow(labelX, y, valueRight, "Frame Time (ms)", showMs_, "row:showMs", fs, boxSize);
        y += rowH;
        drawCheckRow(labelX, y, valueRight, "Party Mode (music colour)", partyMode_, "row:partyMode", fs, boxSize);
        y += rowH;
        // Right DATA panel.
        textMid("DATA", rightX + 20, colY + 22 + 4, 19, 255, 255, 255, 255, 0, false, true);
        {
          const float availableR = colH - 46 - 34 - 26;
          const float rowHR = std::max(34.0f, std::min(56.0f, availableR / (hasCustomMusic_ ? 4.0f : 3.0f)));
          const float fsR = std::max(14.0f, std::min(18.0f, rowHR * 0.31f));
          float ry = colY + 22 + 34;
          auto buttonRow = [&](const std::string& label, const std::string& id) {
            const float bh = std::max(32.0f, std::min(44.0f, rowHR - 10));
            const float bw = rightW - 48;
            const float bx = rightX + 24, by = ry - bh / 2;
            p.fillRect(bx, by, bw, bh, 10, 14, 22, 184);
            p.strokeRect(bx, by, bw, bh, accent[0], accent[1], accent[2], 71);
            textMid(label, bx + bw / 2, ry + 1, std::max(13.0f, fsR - 1), accent[0], accent[1], accent[2],
                    255, 1, false, true);
            addRegion(id, bx, by, bw, bh);
            ry += rowHR + 6;
          };
          buttonRow("Music File  \xC2\xB7  " + (musicName_.empty() ? std::string("Default soundtrack") : musicName_), "row:music");
          if (hasCustomMusic_) buttonRow("Reset Music", "row:music-reset");
          buttonRow("Clear All", "row:clear");
          textMid("scores, settings, ghost data and the music file", rightX + 20, ry, 13, 255, 255, 255,
                  128, 0, false, false);
        }
        textMid("Esc = back (unsaved changes are reverted)", rightX + 20, colY + colH - 20, 13, 255, 255,
                255, 128, 0, false, false);
      } else {
        // CONTROLS tab.
        textMid("CONTROLS", leftX + 20, colY + 22 + 4, 19, 255, 255, 255, 255, 0, false, true);
        const int rowsN = 3;
        const float available = colH - 46 - 34 - 26;
        const float rowH = std::max(34.0f, std::min(56.0f, available / rowsN));
        const float fs = std::max(14.0f, std::min(18.0f, rowH * 0.31f));
        const float labelX = leftX + 20, valueRight = leftX + leftW - 20;
        float y = colY + 22 + 34;
        // VR Dwell Time slider (0.5..5 s, persisted like Web Options.dwellTime).
        drawSliderRow(labelX, y, valueRight, leftW, "VR Dwell Time", dwellTime_, 0.5f, 5.0f, oneDecimal(dwellTime_), "row:dwellTime", fs);
        y += rowH;
        drawCheckRow(labelX, y, valueRight, "Invert X axis", axisX_, "row:axisX", fs,
                     std::max(18.0f, std::min(24.0f, rowH * 0.42f)));
        y += rowH;
        drawCheckRow(labelX, y, valueRight, "Invert Y axis", axisY_, "row:axisY", fs,
                     std::max(18.0f, std::min(24.0f, rowH * 0.42f)));
        y += rowH;
        // Right reference panel.
        textMid("KEYBOARD & GAMEPAD", rightX + 20, colY + 22 + 4, 19, 255, 255, 255, 255, 0, false, true);
        const float lx = rightX + 20, rx = rightX + rightW - 20;
        float ly = colY + 22 + 34;
        auto heading = [&](const char* text, float gapBefore) {
          ly += gapBefore;
          textMid(text, lx, ly, 14, 255, 255, 255, 184, 0, false, false);
          ly += 19;
        };
        auto line = [&](const char* l, const char* r) {
          textMid(l, lx, ly, 13, 255, 255, 255, 184, 0, false, false);
          textMid(r, rx, ly, 13, 255, 255, 255, 255, 2, false, false);
          ly += 19;
        };
        heading("KEYBOARD", 2);
        line("Thrust", "C");
        line("Turn / pitch", "W A S D or arrows");
        line("Fire cannon", "Space");
        line("Homing missile", "M");
        line("Nitro", "Shift or N");
        line("Back", "Esc or Backspace");
        heading("GAMEPAD", 14);
        line("Steer", "Left stick");
        line("Thrust", "RT (or A)");
        line("Fire cannon", "A");
        line("Homing missile", "B");
        line("Nitro", "X");
        line("Pause", "Start");
        heading("VR MODE", 14);
        line("Look around", "Move / rotate the device");
        line("Re-centre", "Tap the scene");
        line("Input", "Gamepad, keyboard or touch");
      }
      break;
    }
    case UiScreen::Hangar: {
      primaryLabel = "refresh";
      primaryId = "refresh-wallet";
      const float colY = 56, colH = 664;
      const float leftX = 0, leftW = 552, rightX = 568, rightW = 552;
      const AimbotPreset* ab = currentAimbot();
      auto rowButton = [&](const std::string& id, const std::string& label, const std::string& value,
                           float x, float y, float w, float h) {
        p.fillRect(x, y, w, h, 10, 14, 22, 184);
        p.strokeRect(x, y, w, h, accent[0], accent[1], accent[2], 71);
        textMid(label, x + 12, y + h / 2 + 1, 15, accent[0], accent[1], accent[2], 255, 0, false, true);
        if (!value.empty()) textMid(value, x + w - 12, y + h / 2 + 1, 13, 255, 255, 255, 184, 2, false, false);
        addRegion(id, x, y, w, h);
      };
      // Left: ship portrait, wallet balance, aimbot panel, links.
      drawIcon("Fighter3_icon.png", leftX + leftW * 0.5f - 72, colY + 30, 144, 144);
      textMid("FIGHTER 3", leftX + leftW * 0.5f, colY + 190, 22, accent[0], accent[1], accent[2], 255, 1, false, true);
      textMid("multi-role interceptor", leftX + leftW * 0.5f, colY + 214, 13, 255, 255, 255, 153, 1, false, false);
      textMid(satsLabel(walletSats_) + (walletConnected_ ? " \xC2\xB7 Lightning linked" : " \xC2\xB7 no wallet linked"),
              leftX + leftW * 0.5f, colY + 242, 12, 255, 255, 255, 184, 1, false, false);
      float ly = colY + 270;
      textMid("AIMBOT", leftX + leftW * 0.5f, ly, 15, 255, 255, 255, 235, 1, false, true);
      ly += 22;
      const float lx = leftX + 20, rx = leftX + leftW - 20;
      auto statLine = [&](const char* l, const std::string& r) {
        textMid(l, lx, ly, 14, 255, 255, 255, 184, 0, false, false);
        textMid(r, rx, ly, 14, 255, 255, 255, 255, 2, false, false);
        ly += 22;
      };
      char buf[64];
      statLine("Preset", ab->label);
      std::snprintf(buf, sizeof(buf), "%.0f\xC2\xB0", std::acos(static_cast<double>(ab->angle)) * 180.0 / kPi);
      statLine("Aim cone", buf);
      std::snprintf(buf, sizeof(buf), "%.0f u", ab->distance);
      statLine("Range", buf);
      std::snprintf(buf, sizeof(buf), "\xE2\x89\xA4 %.0f%%", ab->threshold * 100.0f);
      statLine("Engage stick", buf);
      std::snprintf(buf, sizeof(buf), "%.0f%%", ab->assist * 100.0f);
      statLine("Assist", buf);
      int unlocked = 0;
      for (const auto& ap : kAimbotPresets) if (aimbotOwned(ap.id)) ++unlocked;
      statLine("Unlocked", std::to_string(unlocked) + " presets");
      float by = colY + 446;
      rowButton("aimbot", "Aimbot preset", ab->label, lx, by, leftW - 40, 42); by += 50;
      rowButton("/shop", "Shop", satsLabel(walletSats_), lx, by, leftW - 40, 42); by += 50;
      rowButton("/social", "Social", "identity & messages", lx, by, leftW - 40, 42);
      // Right: ship stats.
      textMid("SHIP", rightX + 20, colY + 22 + 4, 19, 255, 255, 255, 255, 0, false, true);
      float ry = colY + 22 + 34;
      const char* stats[][2] = {
          {"Hull", "100 | 100 | 100"},
          {"Top speed", "64 u/s"},
          {"Thrust", "128 u/s\xC2\xB2"},
          {"Turn rate", "2.9\xC2\xB0 / frame"},
          {"Cannon", "2 mounts, 200 ms cycle"},
          {"Homing missiles", "2 carried, 2 per pickup"},
          {"Nitro", "3 s burn at 7.5\xC3\x97 thrust"},
          {"Shield", "absorbs 10 hits"},
          {"Repair", "restores the full hull"},
      };
      for (const auto& st : stats) {
        textMid(st[0], rightX + 20, ry, 14, 255, 255, 255, 184, 0, false, false);
        textMid(st[1], rightX + rightW - 20, ry, 14, 255, 255, 255, 255, 2, false, false);
        ry += 30;
      }
      ry += 12;
      textMid("Keyboard, gamepad and VR controls live under", rightX + 20, ry, 12, 255, 255, 255, 128, 0, false, false);
      textMid("SETTINGS > CONTROLS.", rightX + 20, ry + 18, 12, 255, 255, 255, 128, 0, false, false);
      break;
    }
    case UiScreen::Social: {
      primaryLabel = "refresh";
      primaryId = "refresh-social";
      const float colY = 56, colH = 664;
      const float leftX = 0, leftW = 552, rightX = 568, rightW = 552;
      auto rowButton = [&](const std::string& id, const std::string& label, const std::string& value,
                           float x, float y, float w, float h) {
        p.fillRect(x, y, w, h, 10, 14, 22, 184);
        p.strokeRect(x, y, w, h, accent[0], accent[1], accent[2], 71);
        textMid(label, x + 12, y + h / 2 + 1, 14, accent[0], accent[1], accent[2], 255, 0, false, true);
        if (!value.empty()) textMid(value, x + w - 12, y + h / 2 + 1, 12, 255, 255, 255, 184, 2, false, false);
        addRegion(id, x, y, w, h);
      };
      // Left: high scores + wallet.
      textMid("HIGH SCORES", leftX + 20, colY + 22 + 4, 19, 255, 255, 255, 255, 0, false, true);
      float ly = colY + 22 + 34;
      if (highScores_.empty()) {
        textMid("no scores on Nostr yet — press refresh", leftX + 20, ly, 12, 255, 255, 255, 128, 0, false, false);
        ly += 22;
      } else {
        for (const auto& h : highScores_) {
          textMid(h.label, leftX + 20, ly, 13, 255, 255, 255, 217, 0, false, true);
          ly += 18;
          textMid(h.value, leftX + 20, ly, 13, 255, 255, 255, 184, 0, false, false);
          textMid(h.name.empty() ? shortNpubOf(h.owner) : h.name, leftX + leftW - 20, ly, 13, 255, 255, 255, 184, 2, false, false);
          ly += 22;
        }
      }
      ly += 10;
      textMid("LIGHTNING WALLET (NIP-47)", leftX + 20, ly, 13, 255, 255, 255, 184, 0, false, false);
      ly += 20;
      const std::string wline = !walletStatus_.empty() ? walletStatus_
          : (walletConnected_ ? satsLabel(walletSats_) + " \xC2\xB7 linked" : "no wallet linked");
      textMid(wline, leftX + 20, ly, 12, 255, 255, 255, 153, 0, false, false);
      ly += 22;
      const std::string uriShown = nwcUriInput_.empty() ? "tap to enter NWC URI" : nwcUriInput_.substr(0, 40);
      rowButton("nwc-uri", "NWC URI", uriShown, leftX + 20, ly, leftW - 40, 40); ly += 48;
      rowButton("wallet-connect", "Link wallet", walletConnected_ ? satsLabel(walletSats_) : "not linked",
                leftX + 20, ly, leftW - 40, 40); ly += 48;
      if (walletConnected_) {
        rowButton("wallet-disconnect", "Unlink wallet", "", leftX + 20, ly, leftW - 40, 40); ly += 48;
      }
      rowButton("wallet-receive", "Create receive invoice", walletConnected_ ? "amount in sats" : "link a wallet first",
                leftX + 20, ly, leftW - 40, 40); ly += 48;
      rowButton("relays-config", "Nostr relays", relaysCsv_.empty() ? "defaults" : relaysCsv_.substr(0, 26),
                leftX + 20, ly, leftW - 40, 40); ly += 48;
      if (!socialStatus_.empty()) {
        textMid(socialStatus_.substr(0, 48), leftX + 20, ly, 12, 255, 212, 121, 255, 0, false, false);
        ly += 18;
      }
      if (!walletInvoice_.empty()) {
        textMid("invoice copied: " + walletInvoice_.substr(0, 32) + "\xE2\x80\xA6", leftX + 20, ly, 11, 170, 235, 210, 230, 0, false, false);
      }

      // Right: identity + inbox + composer.
      textMid("NOSTR IDENTITY", rightX + 20, colY + 22 + 4, 19, 255, 255, 255, 255, 0, false, true);
      float ry = colY + 22 + 34;
      auto lineL = [&](const std::string& text, uint8_t a, float fs = 12) {
        textMid(text, rightX + 20, ry, fs, 255, 255, 255, a, 0, false, false);
        ry += fs + 8;
      };
      lineL("npub (public key)", 128, 11);
      const std::string npubStr = identityNpub_.empty() ? "(no identity yet)" : identityNpub_;
      lineL(npubStr.substr(0, 42), 204);
      if (npubStr.size() > 42) lineL(npubStr.substr(42), 204);
      lineL("nsec (secret key — keep private)", 128, 11);
      lineL(identityRevealed_ ? (identityNsecCache_.empty() ? "—" : identityNsecCache_) : "••••••••••••••••••••", 204);
      lineL(satsLabel(walletSats_) + (walletConnected_ ? " \xC2\xB7 Lightning linked" : " \xC2\xB7 no wallet linked"), 153);
      // copy / reveal buttons row
      const float bw3 = (rightW - 40 - 16) / 3.0f;
      rowButton("identity-copy:npub", "Copy npub", "", rightX + 20, ry, bw3, 34);
      rowButton("identity-copy:nsec", "Copy nsec", "", rightX + 20 + bw3 + 8, ry, bw3, 34);
      rowButton("identity-reveal", identityRevealed_ ? "Hide nsec" : "Reveal nsec", "", rightX + 20 + (bw3 + 8) * 2, ry, bw3, 34);
      ry += 42;
      const std::string impShown = identityInput_.empty() ? "tap to enter nsec or hex" : identityInput_.substr(0, 34);
      rowButton("identity-nsec", "Import identity", impShown, rightX + 20, ry, rightW - 40, 36); ry += 42;
      if (!identityStatus_.empty()) { lineL(identityStatus_.substr(0, 56), 255); }
      lineL("MESSAGES", 184, 13);
      if (!inbox_.empty()) {
        for (size_t i = 0; i < inbox_.size() && i < 2; ++i) {
          const auto& m = inbox_[i];
          const std::string from = m.shortKey.empty() ? shortNpubOf(m.from) : m.shortKey;
          textMid(from, rightX + 20, ry, 11, 255, 255, 255, 153, 0, false, false);
          ry += 15;
          std::string txt = m.text.substr(0, 54);
          textMid(txt, rightX + 20, ry, 12, 255, 255, 255, 230, 0, false, false);
          ry += 18;
        }
      } else {
        lineL("no messages yet", 128, 12);
      }
      if (ry > 600) ry = 600;
      rowButton("social-to", "Message to (npub or hex)", socialTo_.empty() ? "tap to enter" : socialTo_.substr(0, 24),
                rightX + 20, ry, rightW - 40, 34); ry += 40;
      rowButton("social-body", "Message", socialBody_.empty() ? "tap to type" : socialBody_.substr(0, 34),
                rightX + 20, ry, rightW - 40, 34); ry += 40;
      rowButton("social-send", "Send message", "", rightX + 20, ry, rightW - 40, 34);
      break;
    }
    case UiScreen::Shop: {
      primaryLabel = "refresh";
      primaryId = "refresh-wallet";
      const float colY = 56, colH = 664;
      const float leftX = 0, leftW = 552, rightX = 568, rightW = 552;
      auto rowButton = [&](const std::string& id, const std::string& label, const std::string& value,
                           float x, float y, float w, float h) {
        p.fillRect(x, y, w, h, 10, 14, 22, 184);
        p.strokeRect(x, y, w, h, accent[0], accent[1], accent[2], 71);
        textMid(label, x + 12, y + h / 2 + 1, 15, accent[0], accent[1], accent[2], 255, 0, false, true);
        if (!value.empty()) textMid(value, x + w - 12, y + h / 2 + 1, 13, 255, 255, 255, 184, 2, false, false);
        addRegion(id, x, y, w, h);
      };
      textMid("ITEMS", leftX + 20, colY + 22 + 4, 19, 255, 255, 255, 255, 0, false, true);
      float ly = colY + 22 + 34;
      textMid("Balance: " + satsLabel(walletSats_), leftX + 20, ly, 14, 255, 255, 255, 255, 0, false, false); ly += 20;
      textMid(walletConnected_ ? ("paying " + (shopSeller_.empty() ? std::string("no seller configured") : shopSeller_) + " over Lightning")
                               : "link a Lightning wallet on the Social page to buy",
              leftX + 20, ly, 12, 255, 255, 255, 153, 0, false, false); ly += 18;
      if (!shopStatus_.empty()) { textMid(shopStatus_.substr(0, 52), leftX + 20, ly, 12, 255, 212, 121, 255, 0, false, false); ly += 18; }
      ly += 8;
      struct ShopItem { const char* id; const char* label; int price; const char* blurb; const char* preset; };
      const ShopItem items[] = {
          {"sniper", "Sniper", 300, "Widens the aim cone and range beyond Ace.", "sniper"},
          {"oracle", "Oracle", 750, "Longer reach and a softer stick gate than Sniper.", "oracle"},
          {"deadeye", "Deadeye", 1500, "The strongest assist in the game. Barely steer.", "deadeye"},
      };
      for (const ShopItem& it : items) {
        const bool has = std::find(ownedItems_.begin(), ownedItems_.end(), it.id) != ownedItems_.end();
        rowButton(std::string("buy:") + it.id, it.label, has ? "OWNED" : (std::to_string(it.price) + " sats"),
                  leftX + 20, ly, leftW - 40, 38);
        ly += 44;
        textMid(has ? "Preset unlocked." : std::string(it.blurb), leftX + 20, ly, 12, 255, 255, 255, 153, 0, false, false);
        ly += 24;
      }
      // Right: details
      textMid("DETAILS", rightX + 20, colY + 22 + 4, 19, 255, 255, 255, 255, 0, false, true);
      float ry = colY + 22 + 34;
      auto wrapLine = [&](const std::string& text, float x, float maxW, float fs, uint8_t a, float& y) {
        std::string line;
        size_t pos = 0;
        while (pos <= text.size()) {
          size_t next = text.find(' ', pos);
          if (next == std::string::npos) next = text.size();
          std::string word = text.substr(pos, next - pos);
          std::string cand = line.empty() ? word : line + " " + word;
          if (p.measureText(cand, fs, false) > maxW && !line.empty()) {
            textMid(line, x, y, fs, 255, 255, 255, a, 0, false, false);
            y += fs * 1.5f;
            line = word;
          } else line = cand;
          if (next == text.size()) break;
          pos = next + 1;
        }
        if (!line.empty()) { textMid(line, x, y, fs, 255, 255, 255, a, 0, false, false); y += fs * 1.5f; }
      };
      wrapLine("Buy premium aimbot presets with satoshis over Lightning. The shop asks the seller for a BOLT-11 invoice and pays it with the wallet linked to your npub; once the payment settles the preset unlocks in the hangar.",
               rightX + 20, rightW - 40, 13, 184, ry);
      ry += 10;
      for (const ShopItem& it : items) {
        float ang = 0.7f, dist = 192, assist = 0.9f;
        for (const auto& ap : kAimbotPresets) if (std::string(ap.id) == it.preset) { ang = ap.angle; dist = ap.distance; assist = ap.assist; }
        std::string upper = it.id;
        for (char& ch : upper) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        textMid(upper, rightX + 20, ry, 14, 255, 255, 255, 255, 0, false, true);
        ry += 22;
        char buf[64];
        textMid("Price", rightX + 20, ry, 13, 255, 255, 255, 184, 0, false, false);
        textMid(std::to_string(it.price) + " sats", rightX + rightW - 20, ry, 13, 255, 255, 255, 255, 2, false, false); ry += 20;
        std::snprintf(buf, sizeof(buf), "%.0f\xC2\xB0", std::acos(static_cast<double>(ang)) * 180.0 / kPi);
        textMid("Aim cone", rightX + 20, ry, 13, 255, 255, 255, 184, 0, false, false);
        textMid(buf, rightX + rightW - 20, ry, 13, 255, 255, 255, 255, 2, false, false); ry += 20;
        std::snprintf(buf, sizeof(buf), "%.0f u", dist);
        textMid("Range", rightX + 20, ry, 13, 255, 255, 255, 184, 0, false, false);
        textMid(buf, rightX + rightW - 20, ry, 13, 255, 255, 255, 255, 2, false, false); ry += 20;
        std::snprintf(buf, sizeof(buf), "%.0f%%", assist * 100.0f);
        textMid("Assist", rightX + 20, ry, 13, 255, 255, 255, 184, 0, false, false);
        textMid(buf, rightX + rightW - 20, ry, 13, 255, 255, 255, 255, 2, false, false); ry += 28;
      }
      break;
    }
    case UiScreen::Multiplayer: {
      primaryLabel = "refresh";
      primaryId = "lobby-refresh";
      const float colY = 56, colH = 664;
      const float leftX = 0, leftW = 552, rightX = 568, rightW = 552;
      auto rowButton = [&](const std::string& id, const std::string& label, const std::string& value,
                           float x, float y, float w, float h) {
        p.fillRect(x, y, w, h, 10, 14, 22, 184);
        p.strokeRect(x, y, w, h, accent[0], accent[1], accent[2], 71);
        textMid(label, x + 12, y + h / 2 + 1, 14, accent[0], accent[1], accent[2], 255, 0, false, true);
        if (!value.empty()) textMid(value, x + w - 12, y + h / 2 + 1, 12, 255, 255, 255, 184, 2, false, false);
        addRegion(id, x, y, w, h);
      };
      textMid("DIRECT GAME SERVER", leftX + 20, colY + 22 + 4, 19, 255, 255, 255, 255, 0, false, true);
      float ly = colY + 22 + 34;
      rowButton("net-url", "Server URL", netUrl_.empty() ? "ws://host:8091/game" : netUrl_.substr(0, 34),
                leftX + 20, ly, leftW - 40, 40); ly += 48;
      rowButton("net-level", "Level", netLevel_, leftX + 20, ly, leftW - 40, 40); ly += 48;
      rowButton("net-join", "Join authoritative server", "CONNECT", leftX + 20, ly, leftW - 40, 44); ly += 56;
      if (!netStatus_.empty()) {
        textMid("Status: " + netStatus_, leftX + 20, ly, 13, 255, 255, 255, 204, 0, false, false); ly += 20;
      }
      if (!netError_.empty()) {
        textMid(netError_.substr(0, 54), leftX + 20, ly, 12, 255, 212, 121, 255, 0, false, false); ly += 20;
      }
      ly += 6;
      textMid("Native multiplayer joins the shared C++17 authoritative", leftX + 20, ly, 12, 255, 255, 255, 153, 0, false, false); ly += 18;
      textMid("server over the binary WebSocket game protocol (30 Hz", leftX + 20, ly, 12, 255, 255, 255, 153, 0, false, false); ly += 18;
      textMid("snapshots, Hud, Events, Result). On the Android emulator", leftX + 20, ly, 12, 255, 255, 255, 153, 0, false, false); ly += 18;
      textMid("use ws://10.0.2.2:8091/game; on a device use your host IP.", leftX + 20, ly, 12, 255, 255, 255, 153, 0, false, false); ly += 22;
      textMid("Public Nostr rooms on the right join over native WebRTC", leftX + 20, ly, 12, 255, 255, 255, 153, 0, false, false); ly += 18;
      textMid("(libdatachannel + mbedTLS): waiting room, chat, voice, bets.", leftX + 20, ly, 12, 255, 255, 255, 153, 0, false, false);
      ly += 30;
      textMid("CREATE WEBRTC ROOM", leftX + 20, ly, 15, accent[0], accent[1], accent[2], 255, 0, false, true);
      ly += 20;
      rowButton("room-level", "Level", mpCreateLevel_, leftX + 20, ly, leftW - 40, 34); ly += 40;
      rowButton("room-max", "Room size", std::to_string(mpCreateMax_) + " pilots", leftX + 20, ly, leftW - 40, 34); ly += 40;
      rowButton("room-pass", "Password", mpCreatePassword_.empty() ? "open room" : "protected (tap to change)",
                leftX + 20, ly, leftW - 40, 34); ly += 40;
      rowButton("room-create", "Host on this device", "CREATE ROOM", leftX + 20, ly, leftW - 40, 38); ly += 44;
      if (mpHost_ && mpPhase_ == "waiting" && !mpHostingMatch_) {
        rowButton("room-return", "Return to hosted room",
                  mpRoomTitle_.empty() ? "ACTIVE" : mpRoomTitle_.substr(0, 24),
                  leftX + 20, ly, leftW - 40, 36);
        ly += 40;
      }
      rowButton("lobby-age", "Listed rooms", "younger than " + std::to_string(mpMaxAgeHours_) + "h",
                leftX + 20, ly, leftW - 40, 34);
      ly += 38;
      auto ageLabel = [](long long created) -> std::string {
        const long long now = static_cast<long long>(std::time(nullptr));
        const long long diff = std::max(0LL, now - created);
        if (diff < 60) return "just now";
        if (diff < 3600) return std::to_string(diff / 60) + "m";
        if (diff < 86400) return std::to_string(diff / 3600) + "h";
        return std::to_string(diff / 86400) + "d";
      };
      // Right: public rooms from Nostr.
      textMid("PUBLIC ROOMS", rightX + 20, colY + 22 + 4, 19, 255, 255, 255, 255, 0, false, true);
      float ry = colY + 22 + 34;
      textMid(lobbyStatus_.empty() ? relayStatus_ : lobbyStatus_.substr(0, 44), rightX + 20, ry, 12, 255, 255, 255, 153, 0, false, false);
      ry += 22;
      const float listTop = ry;
      const float listBottom = 704.0f;
      const float listH = std::max(60.0f, listBottom - listTop);
      lobbyListX_ = rightX + 8.0f;
      lobbyListY_ = listTop;
      lobbyListW_ = rightW - 16.0f;
      lobbyListH_ = listH;
      if (lobbyRooms_.empty()) {
        lobbyScroll_ = 0;
        lobbyMaxScroll_ = 0;
        textMid("no public rooms in this window", rightX + 20, ry, 13, 255, 255, 255, 128, 0, false, false);
      } else {
        const float rowH = 60.0f;
        const float padTop = 12.0f;
        const int total = static_cast<int>(padTop + lobbyRooms_.size() * rowH);
        lobbyMaxScroll_ = std::max(0, total - static_cast<int>(listH));
        lobbyScroll_ = std::max(0, std::min(lobbyScroll_, lobbyMaxScroll_));
        p.setClip(lobbyListX_, lobbyListY_, lobbyListW_, lobbyListH_);
        int shown = 0;
        for (const ServiceRoom& r : lobbyRooms_) {
          const float top = listTop + padTop + static_cast<float>(shown) * rowH - static_cast<float>(lobbyScroll_);
          if (top + rowH >= listTop && top <= listBottom) {
            float yy = top;
            const bool own = !identityPubkey_.empty() && r.hostPubkey == identityPubkey_;
            std::string tag = r.type.empty() ? "GAME" : r.type;
            if (r.srv) tag += " \xC2\xB7 SERVER";
            if (own) tag += " \xC2\xB7 YOURS";
            if (r.protectedRoom) tag += " \xC2\xB7 LOCKED";
            textMid(tag, rightX + 20, yy, 11, 255, 200, 120, 235, 0, false, true);
            yy += 16;
            textMid(r.title.substr(0, 36), rightX + 20, yy, 15, 255, 255, 255, 255, 0, false, true);
            if (own) {
              p.fillRect(rightX + rightW - 80, yy - 14, 60, 28, 70, 18, 18, 120);
              p.strokeRect(rightX + rightW - 80, yy - 14, 60, 28, 255, 122, 82, 150);
              textMid("DELETE", rightX + rightW - 50, yy, 11, 255, 176, 160, 255, 1, false, true);
              addRegion("room-del:" + r.key, rightX + rightW - 80, yy - 14, 60, 28);
            } else {
              p.fillRect(rightX + rightW - 80, yy - 14, 60, 28, 18, 54, 58, 160);
              p.strokeRect(rightX + rightW - 80, yy - 14, 60, 28, accent[0], accent[1], accent[2], 150);
              textMid(r.protectedRoom ? "LOCK" : "JOIN", rightX + rightW - 50, yy, 11, accent[0], accent[1], accent[2], 255, 1, false, true);
              addRegion("room-join:" + r.key, rightX + rightW - 80, yy - 14, 60, 28);
            }
            yy += 20;
            char sub[128];
            std::snprintf(sub, sizeof(sub), "%s \xC2\xB7 %d/%d pilots \xC2\xB7 %s",
                          r.host.substr(0, 20).c_str(), r.players, r.maxPlayers, ageLabel(r.created).c_str());
            textMid(sub, rightX + 20, yy, 12, 255, 255, 255, 153, 0, false, false);
          }
          ++shown;
        }
        p.clearClip();
        if (lobbyMaxScroll_ > 0) {
          const float sx = rightX + rightW - 6.0f;
          p.fillRect(sx, listTop, 3, listH, 255, 255, 255, 30);
          const float frac = listH / static_cast<float>(listH + lobbyMaxScroll_);
          const float knobH = std::max(24.0f, listH * frac);
          const float knobY = listTop + (listH - knobH) *
              (static_cast<float>(lobbyScroll_) / static_cast<float>(lobbyMaxScroll_));
          p.fillRect(sx, knobY, 3, knobH, 255, 255, 255, 90);
        }
      }
      break;
    }
    case UiScreen::Room: {
      if (mpHost_) {
        primaryLabel = mpPhase_ == "playing" ? "STARTING" : "PLAY";
        primaryId = "room-play";
      } else {
        primaryLabel = (mpPhase_ == "playing" && !mpSrv_) ? "STARTING" : "";
        primaryId = "";
      }
      const float colY = 56, colH = 664;
      const float leftX = 14, leftW = 520, rightX = 560, rightW = 546;
      // Header.
      const std::string heading = (mpProtected_ ? "LOCKED ROOM" : "ROOM");
      textMid(heading + (mpRoomTitle_.empty() ? "" : "  \xC2\xB7  " + mpRoomTitle_.substr(0, 30)),
              leftX + 10, colY + 22, 18, 255, 255, 255, 255, 0, false, true);
      textMid(mpRoomLevel_, leftX + leftW, colY + 22, 13, accent[0], accent[1], accent[2], 230, 2, false, true);
      std::string stat = !mpError_.empty() ? mpError_ : (!mpStatus_.empty() ? mpStatus_ : "waiting");
      if (!mpPaused_ || mpPausedBy_.empty()) stat += "";
      else stat += "  (paused: " + mpPausedBy_ + ")";
      textMid(stat.substr(0, 88), leftX + 10, colY + 44, 12,
              mpError_.empty() ? uint8_t(200) : uint8_t(255),
              mpError_.empty() ? uint8_t(230) : uint8_t(160),
              mpError_.empty() ? uint8_t(240) : uint8_t(120), 230, 0, false, false);

      // Players list.
      p.fillRect(leftX, colY + 58, leftW, 360, 8, 13, 22, 150);
      p.strokeRect(leftX, colY + 58, leftW, 360, accent[0], accent[1], accent[2], 55);
      textMid("PLAYERS  " + std::to_string(mpPlayers_.size()) + "/" + std::to_string(mpMaxPlayers_),
              leftX + 14, colY + 78, 13, 255, 255, 255, 220, 0, false, true);
      // Host + ADD BOT stays fixed in the panel header (Web roomui: reachable
      // even when the roster scrolls).
      if (mpHost_) {
        p.fillRect(leftX + leftW - 104, colY + 64, 90, 22, 10, 18, 24, 190);
        p.strokeRect(leftX + leftW - 104, colY + 64, 90, 22, accent[0], accent[1], accent[2], 110);
        textMid("+ ADD BOT", leftX + leftW - 59, colY + 75, 10, accent[0], accent[1], accent[2], 240, 1, false, true);
        addRegion("room-bot-add", leftX + leftW - 104, colY + 64, 90, 22);
      }
      std::vector<std::string> roomTeamsPresent;
      for (const auto& pl : mpPlayers_) {
        const std::string t = pl.team.empty() ? "team1" : pl.team;
        if (std::find(roomTeamsPresent.begin(), roomTeamsPresent.end(), t) == roomTeamsPresent.end())
          roomTeamsPresent.push_back(t);
      }
      for (const auto& b : mpBots_) {
        const std::string t = b.team.empty() ? "team1" : b.team;
        if (std::find(roomTeamsPresent.begin(), roomTeamsPresent.end(), t) == roomTeamsPresent.end())
          roomTeamsPresent.push_back(t);
      }
      std::sort(roomTeamsPresent.begin(), roomTeamsPresent.end());
      if (!mpRosterFilter_.empty() &&
          std::find(roomTeamsPresent.begin(), roomTeamsPresent.end(), mpRosterFilter_) == roomTeamsPresent.end()) {
        mpRosterFilter_.clear();
      }
      {
        float fx = leftX + 116;
        const float fy = colY + 68;
        auto chip = [&](const std::string& id, const std::string& label,
                        const std::array<uint8_t, 3>& c, bool active) {
          const float w = p.measureText(label, 10) + 14;
          if (fx + w > leftX + leftW - 8) return;
          p.fillRect(fx, fy, w, 18, active ? c[0] : 10, active ? c[1] : 14, active ? c[2] : 22,
                     active ? 80 : 170);
          p.strokeRect(fx, fy, w, 18, c[0], c[1], c[2], active ? 220 : 80);
          textMid(label, fx + w / 2, fy + 9 + 1, 10, active ? c[0] : 255, active ? c[1] : 255,
                  active ? c[2] : 255, active ? 255 : 170, 1, false, true);
          addRegion(id, fx, fy, w, 18);
          fx += w + 4;
        };
        chip("room-filter:all", "ALL", {accent[0], accent[1], accent[2]}, mpRosterFilter_.empty());
        for (const auto& t : roomTeamsPresent) {
          const auto c = teamColorOf(t);
          chip("room-filter:" + t, teamNameOf(t), c, mpRosterFilter_ == t);
        }
      }
      // Roster viewport (players then bots then empty slots), clipped and
      // scrollable like Web RoomUi.paintPlayers.
      const float viewTop = colY + 94.0f;
      const float viewBottom = colY + 404.0f;
      const float viewH = viewBottom - viewTop;
      roomRosterX_ = leftX + 4.0f;
      roomRosterY_ = viewTop;
      roomRosterW_ = leftW - 8.0f;
      roomRosterH_ = viewH;
      std::vector<size_t> visPlayers, visBots;
      for (size_t i = 0; i < mpPlayers_.size(); ++i) {
        const std::string pt = mpPlayers_[i].team.empty() ? "team1" : mpPlayers_[i].team;
        if (mpRosterFilter_.empty() || pt == mpRosterFilter_) visPlayers.push_back(i);
      }
      for (size_t i = 0; i < mpBots_.size(); ++i) {
        const std::string bt = mpBots_[i].team.empty() ? "team1" : mpBots_[i].team;
        if (mpRosterFilter_.empty() || bt == mpRosterFilter_) visBots.push_back(i);
      }
      const bool showBotsSection = (!mpBots_.empty() && !visBots.empty()) || mpHost_;
      const int emptySlots = mpRosterFilter_.empty()
          ? std::max(0, std::min(6, mpMaxPlayers_ - static_cast<int>(mpPlayers_.size()))) : 0;
      const float emptyRowH = 28.0f;
      int totalRosterH = 14 + static_cast<int>(visPlayers.size()) * 38;
      if (!mpPlayers_.empty() && visPlayers.empty()) totalRosterH += 22;
      if (mpPlayers_.empty()) totalRosterH += 24;
      if (showBotsSection) totalRosterH += 20 + static_cast<int>(visBots.size()) * 20;
      totalRosterH += static_cast<int>(emptySlots * emptyRowH);
      roomRosterMaxScroll_ = std::max(0, totalRosterH - static_cast<int>(viewH));
      roomRosterScroll_ = std::max(0, std::min(roomRosterScroll_, roomRosterMaxScroll_));
      p.setClip(roomRosterX_, roomRosterY_, roomRosterW_, roomRosterH_);
      float py = viewTop + 14.0f - static_cast<float>(roomRosterScroll_);
      if (mpPlayers_.empty()) {
        if (py + 24 > viewTop && py < viewBottom) {
          textMid(mpError_.empty() ? "connecting to room\xE2\x80\xA6" : "no roster",
                  leftX + 14, py + 6, 13, 255, 255, 255, 150, 0, false, false);
        }
        py += 24;
      }
      for (size_t vi = 0; vi < visPlayers.size(); ++vi) {
        const size_t i = visPlayers[vi];
        const auto& pl = mpPlayers_[i];
        const bool visible = py + 38 > viewTop && py < viewBottom;
        const bool fullyVisible = py >= viewTop && py + 38 <= viewBottom;
        if (visible) {
          const bool me = static_cast<int>(i) == mpMeIndex_;
          if (me) {
            p.fillRect(leftX + 6, py - 14, leftW - 12, 34, accent[0], accent[1], accent[2], 26);
            p.strokeRect(leftX + 6, py - 14, leftW - 12, 34, accent[0], accent[1], accent[2], 90);
          }
          std::string nm = pl.name.substr(0, 16);
          if (pl.host) nm += "  [HOST]";
          if (pl.mic) nm += "  [MIC]";
          if (pl.betAccepted && mpBetAmount_ > 0) nm += "  [BET]";
          textMid(nm, leftX + 16, py, 14, 255, 255, 255, me ? 255 : 220, 0, false, true);
          std::string teamLabel = pl.team.empty() ? "auto" : pl.team;
          const bool canPickTeam = mpHost_ || me;
          const float chipX = leftX + leftW - (mpHost_ && !pl.host ? 166.0f : 116.0f);
          if (canPickTeam) {
            p.fillRect(chipX, py - 12, 104, 24, 10, 14, 22, 210);
            p.strokeRect(chipX, py - 12, 104, 24, accent[0], accent[1], accent[2], 130);
            textMid(teamLabel + "  \xE2\x96\xBE", chipX + 52, py, 12, accent[0], accent[1], accent[2], 255, 1, false, true);
            if (fullyVisible) addRegion("room-team:" + std::to_string(i), chipX, py - 12, 104, 24);
          } else {
            textMid(teamLabel, leftX + leftW - 14, py, 12, 255, 255, 255, 170, 2, false, false);
          }
          if (mpHost_ && !pl.host) {
            const float kx = leftX + leftW - 58;
            p.fillRect(kx, py - 12, 46, 24, 64, 18, 18, 140);
            p.strokeRect(kx, py - 12, 46, 24, 255, 122, 82, 150);
            textMid("KICK", kx + 23, py, 10, 255, 176, 160, 255, 1, false, true);
            if (fullyVisible) addRegion("room-kick:" + std::to_string(i), kx, py - 12, 46, 24);
          }
        }
        py += 38;
      }
      if (!mpPlayers_.empty() && visPlayers.empty()) {
        if (py + 22 > viewTop && py < viewBottom)
          textMid("no pilots on this team", leftX + 16, py, 12, 255, 255, 255, 130, 0, false, false);
        py += 22;
      }
      // Bots (host edits the same roster the match applies on PLAY).
      if (showBotsSection) {
        py += 2;
        if (py + 18 > viewTop && py < viewBottom)
          textMid("BOTS", leftX + 14, py + 4, 11, 255, 255, 255, 150, 0, false, true);
        py += 18;
        for (size_t bi = 0; bi < visBots.size(); ++bi) {
          const size_t i = visBots[bi];
          const auto& bot = mpBots_[i];
          const bool visible = py + 20 > viewTop && py < viewBottom;
          const bool fullyVisible = py >= viewTop && py + 20 <= viewBottom;
          if (visible) {
            const std::string aiLabel = botAiLabelFor(bot.ai.c_str());
            textMid(bot.name.substr(0, 12), leftX + 18, py, 11, 255, 255, 255, 190, 0, false, true);
            if (mpHost_) {
              const float teamX = leftX + 108, aiX = leftX + 190, aiW = leftW - 190 - 76;
              p.fillRect(teamX, py - 9, 76, 18, 10, 14, 22, 190);
              p.strokeRect(teamX, py - 9, 76, 18, accent[0], accent[1], accent[2], 90);
              textMid(bot.team.empty() ? "team1" : bot.team, teamX + 38, py, 10, accent[0], accent[1], accent[2], 230, 1, false, true);
              if (fullyVisible) addRegion("room-bot-team:" + std::to_string(i), teamX, py - 9, 76, 18);
              p.fillRect(aiX, py - 9, aiW, 18, 10, 14, 22, 190);
              p.strokeRect(aiX, py - 9, aiW, 18, accent[0], accent[1], accent[2], 90);
              textMid(aiLabel.substr(0, 18), aiX + aiW * 0.5f, py, 10, accent[0], accent[1], accent[2], 230, 1, false, true);
              if (fullyVisible) addRegion("room-bot-ai:" + std::to_string(i), aiX, py - 9, aiW, 18);
              const float rx = leftX + leftW - 34;
              p.fillRect(rx, py - 9, 24, 18, 64, 18, 18, 150);
              p.strokeRect(rx, py - 9, 24, 18, 255, 122, 82, 140);
              textMid("\xC3\x97", rx + 12, py, 11, 255, 176, 160, 255, 1, false, true);
              if (fullyVisible) addRegion("room-bot-remove:" + std::to_string(i), rx, py - 9, 24, 18);
            } else {
              char line[128];
              std::snprintf(line, sizeof(line), "\xC2\xB7 %s \xC2\xB7 %s",
                            bot.team.empty() ? "team1" : bot.team.c_str(),
                            aiLabel.empty() ? "Skirmisher" : aiLabel.c_str());
              textMid(line, leftX + 106, py, 11, 255, 255, 255, 160, 0, false, false);
            }
          }
          py += 20;
        }
      }
      for (int e = 0; e < emptySlots; ++e) {
        if (py + emptyRowH > viewTop && py < viewBottom)
          textMid("waiting for a pilot\xE2\x80\xA6", leftX + 22, py + 4, 12, 255, 255, 255, 60, 0, false, false);
        py += emptyRowH;
      }
      p.clearClip();
      if (roomRosterMaxScroll_ > 0) {
        const float sx = leftX + leftW - 8.0f;
        p.fillRect(sx, viewTop, 3, viewH, 255, 255, 255, 30);
        const float frac = viewH / static_cast<float>(viewH + roomRosterMaxScroll_);
        const float knobH = std::max(22.0f, viewH * frac);
        const float knobY = viewTop + (viewH - knobH) *
            (static_cast<float>(roomRosterScroll_) / static_cast<float>(roomRosterMaxScroll_));
        p.fillRect(sx, knobY, 3, knobH, 255, 255, 255, 90);
      }
      textMid(mpHost_
                  ? (roomRosterMaxScroll_ > 0
                         ? "AI/team pickers + \xC3\x97 manage the roster; scroll for more"
                         : "AI/team pickers + \xC3\x97 manage the roster")
                  : "your team can be changed on your own row",
              leftX + 14, colY + 410, 11, 255, 255, 255, 115, 0, false, false);
      // Bet control.
      {
        const float by = colY + colH - 68;
        std::string bl = mpBetAmount_ > 0 ? ("BET \xC2\xB7 " + std::to_string(mpBetAmount_) + " sats") : "BET \xC2\xB7 OFF";
        if (!mpHost_) {
          bl = mpBetAmount_ <= 0 ? "NO BET" : (mpBetAccepted_ ? "BET ACCEPTED" : "ACCEPT BET");
        }
        p.fillRect(leftX + 10, by, leftW - 20, 32, 10, 14, 22, 200);
        p.strokeRect(leftX + 10, by, leftW - 20, 32, accent[0], accent[1], accent[2], 120);
        textMid(bl, leftX + leftW * 0.5f, by + 16, 13, accent[0], accent[1], accent[2], 255, 1, false, true);
        addRegion("room-bet", leftX + 10, by, leftW - 20, 32);
        const std::string hint = !mpBetError_.empty() ? mpBetError_
            : (mpHost_ ? "host sets the bet stake" : (mpBetAmount_ > 0 ? "tap to accept the stakes" : "host may set a bet"));
        textMid(hint.substr(0, 64), leftX + 14, by - 14, 11,
                mpBetError_.empty() ? uint8_t(255) : uint8_t(255),
                mpBetError_.empty() ? uint8_t(255) : uint8_t(140),
                mpBetError_.empty() ? uint8_t(255) : uint8_t(110), 170, 0, false, false);
      }
      // Chat panel.
      p.fillRect(rightX, colY + 58, rightW, 520, 8, 13, 22, 150);
      p.strokeRect(rightX, colY + 58, rightW, 520, accent[0], accent[1], accent[2], 55);
      textMid("CHAT", rightX + 14, colY + 78, 13, 255, 255, 255, 220, 0, false, true);
      const float logTop = colY + 96.0f;
      const float logBottom = colY + 558.0f;
      roomChatX_ = rightX + 8.0f;
      roomChatY_ = logTop;
      roomChatW_ = rightW - 16.0f;
      roomChatH_ = logBottom - logTop;
      // Build wrapped lines from the history, then show the tail that fits;
      // dragging down scrolls back through older messages like Web RoomUi.
      std::vector<std::pair<std::string, bool>> lines;
      for (const auto& c : mpChat_) {
        std::string full = c.system ? c.text : (c.from + ": " + c.text);
        std::string cur;
        for (size_t k = 0; k < full.size(); ++k) {
          char ch = full[k];
          cur.push_back(ch == '\n' ? ' ' : ch);
          if (cur.size() >= 62) { lines.push_back({cur, c.system}); cur.clear(); }
        }
        if (!cur.empty()) lines.push_back({cur, c.system});
        if (lines.size() > 200) lines.erase(lines.begin(), lines.begin() + (lines.size() - 200));
      }
      const float lineH = 18.0f;
      const int fits = std::max(1, static_cast<int>((roomChatH_ - 8.0f) / lineH));
      const int totalLines = static_cast<int>(lines.size());
      roomChatMaxScroll_ = std::max(0, totalLines - fits);
      roomChatScroll_ = std::max(0, std::min(roomChatScroll_, roomChatMaxScroll_));
      const int first = std::max(0, totalLines - fits - roomChatScroll_);
      p.setClip(roomChatX_, roomChatY_, roomChatW_, roomChatH_);
      float cy = logTop + 6.0f;
      for (int i = first; i < std::min(totalLines, first + fits); ++i) {
        const auto& ln = lines[static_cast<size_t>(i)];
        textMid(ln.first, rightX + 16, cy, 12, 255, 255, 255, ln.second ? uint8_t(120) : uint8_t(225), 0, false, !ln.second);
        cy += lineH;
      }
      if (lines.empty()) {
        textMid("room chat is shared with every pilot", rightX + 16, logTop + 6, 12, 255, 255, 255, 120, 0, false, false);
      }
      p.clearClip();
      if (roomChatMaxScroll_ > 0) {
        const float sx = rightX + rightW - 8.0f;
        p.fillRect(sx, logTop, 3, roomChatH_, 255, 255, 255, 35);
        const float frac = static_cast<float>(fits) / static_cast<float>(totalLines);
        const float knobH = std::max(22.0f, roomChatH_ * frac);
        const float t = 1.0f - static_cast<float>(roomChatScroll_) / static_cast<float>(roomChatMaxScroll_);
        const float knobY = logTop + (roomChatH_ - knobH) * t;
        p.fillRect(sx, knobY, 3, knobH, 255, 255, 255, 95);
      }
      // Chat send + mic controls.
      {
        const float sy = colY + colH - 82;
        p.fillRect(rightX + 8, sy, 210, 34, 10, 14, 22, 200);
        p.strokeRect(rightX + 8, sy, 210, 34, accent[0], accent[1], accent[2], 120);
        textMid("SEND MESSAGE", rightX + 113, sy + 17, 13, accent[0], accent[1], accent[2], 255, 1, false, true);
        addRegion("room-chat", rightX + 8, sy, 210, 34);
        const float my = colY + colH - 40;
        p.fillRect(rightX + 8, my, 150, 30, mpMicOn_ ? 22 : 10, mpMicOn_ ? 60 : 14, mpMicOn_ ? 56 : 22, 200);
        p.strokeRect(rightX + 8, my, 150, 30, accent[0], accent[1], accent[2], 130);
        textMid(mpMicOn_ ? "MIC ON" : "MIC OFF", rightX + 83, my + 15, 12, accent[0], accent[1], accent[2], 255, 1, false, true);
        addRegion("room-mic", rightX + 8, my, 150, 30);
        const float mx = rightX + 174, mw = rightW - 190;
        p.fillRect(mx, my + 9, mw, 8, 255, 255, 255, 36);
        const float lvl = std::max(0.0f, std::min(1.0f, mpMicLevel_));
        if (mpMicOn_ && lvl > 0.001f) p.fillRect(mx, my + 9, mw * lvl, 8, accent[0], accent[1], accent[2], 230);
        textMid(mpMicOn_ ? "voice live (WebRTC PCM)" : "tap to talk", mx, my + 26, 10, 255, 255, 255, 150, 0, false, false);
      }
      break;
    }
    case UiScreen::About: {
      // Mirrors screens.ts aboutMenu + paintLines (panel y=56, pad 22).
      struct Line { const char* text; uint8_t r, g, b, a; float size; };
      const Line lines[] = {
          {"Infinity Edge (1.0.1)", 50, 205, 50, 255, 20},
          {"", 0, 0, 0, 0, 10},
          {"=== GRAPHICS ===", 255, 255, 0, 255, 16},
          {"Goncalo Rocha", 255, 255, 255, 255, 13},
          {"Nikhil Bhatt", 255, 255, 255, 255, 13},
          {"Henrique Rocha", 255, 255, 255, 153, 13},
          {"", 0, 0, 0, 0, 10},
          {"=== SOUNDS ===", 255, 255, 0, 255, 16},
          {"Ricardo Abreu", 255, 255, 255, 255, 13},
          {"", 0, 0, 0, 0, 10},
          {"=== PROGRAMMERS ===", 255, 255, 0, 255, 16},
          {"Henrique Rocha", 255, 255, 255, 255, 13},
          {"Nikhil Bhatt", 255, 255, 255, 153, 13},
          {"", 0, 0, 0, 0, 10},
          {"=== SPECIAL THANKS ===", 255, 255, 0, 255, 16},
          {"Microsoft @ Lisbon Experience", 255, 255, 255, 255, 13},
          {"", 0, 0, 0, 0, 10},
          {"native migration: Kotlin, NDK C++17, Vulkan, shared core", 255, 255, 255, 115, 12},
      };
      float y = panelY + 22;  // 78
      for (const Line& l : lines) {
        if (l.text[0] != '\0') {
          textMid(l.text, 560, y, l.size, l.r, l.g, l.b, l.a, 1, false, false);
        }
        y += l.size * 1.5f;
      }
      break;
    }
    case UiScreen::Message: {
      textMid(messageTitle_, 560, 150, 26, 255, 255, 255, 255, 1, false, true);
      std::string body = messageBody_, line;
      float y = 220;
      size_t pos = 0;
      while (pos <= body.size()) {
        size_t next = body.find(' ', pos);
        if (next == std::string::npos) next = body.size();
        std::string word = body.substr(pos, next - pos);
        if (!line.empty() && p.measureText(line + " " + word, 15, false) > 760) {
          textMid(line, 560, y, 15, 230, 235, 240, 230, 1, false, false);
          y += 26;
          line.clear();
        }
        if (!line.empty()) line += " ";
        line += word;
        if (next == body.size()) break;
        pos = next + 1;
      }
      if (!line.empty()) textMid(line, 560, y, 15, 230, 235, 240, 230, 1, false, false);
      break;
    }
    default: break;
  }
  paintChrome(primaryLabel, primaryId);

  // Room roster picker dropdown (Web RoomUi.paintPickDropdown): floats over
  // the room content and lets the host/guest pick a player team, bot team or
  // bot AI brain directly instead of cycling.
  if (screen_ == UiScreen::Room && roomPickKind_ != 0) {
    std::vector<std::string> optVals, optLabels;
    if (roomPickKind_ == 1) {
      optVals.push_back("");
      optLabels.push_back("auto");
      for (const auto& t : mpTeams_) { optVals.push_back(t); optLabels.push_back(teamNameOf(t)); }
    } else if (roomPickKind_ == 2) {
      for (const auto& t : mpTeams_) { optVals.push_back(t); optLabels.push_back(teamNameOf(t)); }
    } else if (roomPickKind_ == 3) {
      for (int i = 0; i < kBotAiCount; ++i) { optVals.push_back(kBotAiIds[i]); optLabels.push_back(kBotAiLabels[i]); }
    }
    if (!optVals.empty()) {
      const std::string anchorId = roomPickKind_ == 1
          ? "room-team:" + std::to_string(roomPickIndex_)
          : roomPickKind_ == 2 ? "room-bot-team:" + std::to_string(roomPickIndex_)
                               : "room-bot-ai:" + std::to_string(roomPickIndex_);
      UiRegion anchor{};
      bool haveAnchor = false;
      for (const auto& r : regions_) if (r.id == anchorId) { anchor = r; haveAnchor = true; break; }
      const float rowH = 26.0f;
      float w = 180.0f;
      for (const auto& lab : optLabels) w = std::max(w, p.measureText(lab, 13) + 36.0f);
      const float h = static_cast<float>(optVals.size()) * rowH + 8.0f;
      float x = haveAnchor ? anchor.x : 200.0f;
      float y = haveAnchor ? anchor.y + anchor.h + 2.0f : 220.0f;
      if (x + w > 1120.0f) x = 1120.0f - w;
      if (x < 4.0f) x = 4.0f;
      if (y + h > 712.0f) y = std::max(4.0f, (haveAnchor ? anchor.y : 220.0f) - h - 2.0f);
      p.fillRect(0, 0, 1280, 720, 0, 0, 0, 70);
      addRegion("room-pick-cancel", 0, 0, 1280, 720);
      p.fillRect(x, y, w, h, 7, 13, 21, 248);
      p.strokeRect(x, y, w, h, accent[0], accent[1], accent[2], 170);
      std::string cur;
      if (roomPickKind_ == 1 && roomPickIndex_ >= 0 && roomPickIndex_ < static_cast<int>(mpPlayers_.size()))
        cur = mpPlayers_[static_cast<size_t>(roomPickIndex_)].team;
      else if (roomPickKind_ == 2 && roomPickIndex_ >= 0 && roomPickIndex_ < static_cast<int>(mpBots_.size()))
        cur = mpBots_[static_cast<size_t>(roomPickIndex_)].team;
      else if (roomPickKind_ == 3 && roomPickIndex_ >= 0 && roomPickIndex_ < static_cast<int>(mpBots_.size()))
        cur = mpBots_[static_cast<size_t>(roomPickIndex_)].ai;
      for (size_t i = 0; i < optVals.size(); ++i) {
        const float ry = y + 4.0f + static_cast<float>(i) * rowH;
        const bool selected = optVals[i] == cur;
        if (selected) p.fillRect(x + 4, ry, w - 8, rowH, accent[0], accent[1], accent[2], 40);
        textMid(optLabels[i], x + 14, ry + rowH * 0.5f + 1, 13,
                selected ? accent[0] : 255, selected ? accent[1] : 255, selected ? accent[2] : 255,
                selected ? 255 : 220, 0, false, selected);
        addRegion("room-opt:" + std::to_string(roomPickKind_) + ":" + std::to_string(roomPickIndex_) +
                      ":" + std::to_string(i), x, ry, w, rowH);
      }
    }
  }

  // Team colour palette modal (Web MenuUi.paintColorPicker).
  if (colorPickerIndex_ >= 0 && colorPickerIndex_ < 4) {
    static const uint32_t kPalette[36] = {
        0xffffffu, 0xd9d9d9u, 0xa6a6a6u, 0x737373u, 0x404040u, 0x000000u,
        0xff0000u, 0xff8000u, 0xffd000u, 0xbfff00u, 0x40ff40u, 0x40e0d0u,
        0x00ffffu, 0x008cffu, 0x0000ffu, 0x8000ffu, 0xff00ffu, 0xff0080u,
        0xff6666u, 0xffb366u, 0xffff66u, 0xb3ff66u, 0x66ffb3u, 0x66ffffu,
        0x66b3ffu, 0x6666ffu, 0xb366ffu, 0xff66ffu, 0xff66b3u, 0xc0c0c0u,
        0x800000u, 0x804000u, 0x808000u, 0x408000u, 0x008040u, 0x004080u,
    };
    p.fillRect(0, 0, 1280, 720, 0, 0, 0, 158);
    addRegion("color:backdrop", 0, 0, 1280, 720);
    const float w = 520.0f, h = 440.0f, x = (1280.0f - w) * 0.5f, y = (720.0f - h) * 0.5f;
    p.fillRect(x, y, w, h, 7, 13, 21, 247);
    p.strokeRect(x, y, w, h, accent[0], accent[1], accent[2], 128);
    static const char* kLabels[4] = {"TEAM 1 COLOUR (YOU)", "TEAM 2 COLOUR", "TEAM 3 COLOUR", "TEAM 4 COLOUR"};
    textMid(kLabels[colorPickerIndex_], x + 26, y + 36, 20, 255, 255, 255, 255, 0, false, true);
    textMid("choose a colour swatch", x + 26, y + 59, 13, 255, 255, 255, 140, 0, false, false);
    {
      const float cbx = x + w - 42, cby = y + 18, cbs = 24;
      p.drawLine(cbx + 6, cby + 6, cbx + cbs - 6, cby + cbs - 6, 2, 255, 255, 255, 200);
      p.drawLine(cbx + cbs - 6, cby + 6, cbx + 6, cby + cbs - 6, 2, 255, 255, 255, 200);
      addRegion("color:close", cbx, cby, cbs, cbs);
    }
    const int cols = 6; const float sw = 48, gap = 8;
    const float gridW = cols * sw + (cols - 1) * gap;
    const float gx = x + (w - gridW) * 0.5f, gy = y + 84;
    const uint32_t selected = teamColors_[colorPickerIndex_] & 0xffffffu;
    for (int i = 0; i < 36; ++i) {
      const uint32_t col = kPalette[i];
      const float cx = gx + (i % cols) * (sw + gap);
      const float cy = gy + (i / cols) * (sw + gap);
      p.fillRect(cx, cy, sw, sw, (col >> 16) & 0xff, (col >> 8) & 0xff, col & 0xff, 255);
      if (col == selected) p.strokeRect(cx, cy, sw, sw, 255, 255, 255, 235);
      else p.strokeRect(cx, cy, sw, sw, 255, 255, 255, 56);
      if (col == selected) {
        p.fillCircle(cx + sw * 0.5f, cy + sw * 0.5f, 6, 0, 0, 0, 170);
        p.fillCircle(cx + sw * 0.5f, cy + sw * 0.5f, 2.5f, 255, 255, 255, 255);
      }
      char hex[16];
      std::snprintf(hex, sizeof(hex), "%06x", col);
      addRegion(std::string("color:") + std::to_string(colorPickerIndex_) + ":" + hex, cx, cy, sw, sw);
    }
    textMid("click outside to cancel", x + w * 0.5f, y + h - 20, 12, 255, 255, 255, 115, 1, false, false);
  }

  // Pointer/gaze hover highlight (Web MenuUi hover styles) over the active
  // region: mouse hover events use hoverRegion_, VR gaze uses gazeTarget_.
  {
    const std::string& target = gazeVisible_ && !gazeTarget_.empty() ? gazeTarget_ : hoverRegion_;
    if (!target.empty()) {
      for (auto it = regions_.rbegin(); it != regions_.rend(); ++it) {
        if (it->id != target) continue;
        p.fillRect(it->x, it->y, it->w, it->h, accent[0], accent[1], accent[2], 34);
        p.strokeRect(it->x, it->y, it->w, it->h, accent[0], accent[1], accent[2], 170);
        break;
      }
    }
  }

  // VR gaze cursor + dwell ring (Web GazeCursor.vue): sweeps the menu with
  // head yaw/pitch and activates the hovered region after dwellTime_ seconds.
  if (gazeVisible_) {
    p.fillCircle(gazeX_, gazeY_, 11, 0, 0, 0, 150);
    if (const ImageData* aim = cpuImage("_aim.png", false)) {
      p.drawImage(*aim, gazeX_ - 9, gazeY_ - 9, 18, 18);
    } else {
      p.fillCircle(gazeX_, gazeY_, 4, accent[0], accent[1], accent[2], 255);
    }
    const float rad = 12.0f;
    const int segs = 24;
    const int lit = static_cast<int>(std::ceil(gazeProgress_ * segs));
    for (int i = 0; i < segs; ++i) {
      const float a0 = (static_cast<float>(i) - 0.5f) * (2.0f * kPi / segs) - kPi * 0.5f;
      const float a1 = (static_cast<float>(i) + 0.5f) * (2.0f * kPi / segs) - kPi * 0.5f;
      const bool on = i < lit;
      p.drawLine(gazeX_ + std::cos(a0) * rad, gazeY_ + std::sin(a0) * rad,
                 gazeX_ + std::cos(a1) * rad, gazeY_ + std::sin(a1) * rad,
                 on ? 2.5f : 1.0f,
                 on ? accent[0] : 255, on ? accent[1] : 255, on ? accent[2] : 255, on ? 230 : 70);
    }
  }
}

void EngineHost::paintSettings() { paintMenu(); }
void EngineHost::paintAbout() { paintMenu(); }

void EngineHost::paintPause() {
  if (hudImage_.rgba.empty()) return;
  std::fill(hudImage_.rgba.begin(), hudImage_.rgba.end(), static_cast<uint8_t>(0));
  Painter p(hudImage_, 1280.0f, 720.0f, true);
  p.fillAll(4, 8, 14, 107);
  resetRegions();
  const auto accentArr = menuAccent();
  const uint8_t* accent = accentArr.data();
  auto textMid = [&](const std::string& str, float x, float yCenter, float size, uint8_t r, uint8_t g,
                     uint8_t b, uint8_t a, int align, bool bold) {
    return p.text(str, x, yCenter - size * 0.5f, size, r, g, b, a, align, false, bold);
  };
  // Content shell + navbar crumb PAUSED.
  p.fillRect(0, 0, 1120, 720, 8, 12, 20, 163);
  p.strokeRect(0, 0, 1120, 720, 255, 255, 255, 30);
  p.fillRect(0, 0, 1120, 48, 4, 8, 14, 107);
  p.fillRect(0, 48, 1120, 1.2f, 255, 255, 255, 26);
  {
    const float w = p.measureText("PAUSED", 14);
    textMid("PAUSED", 24, 24, 14, accent[0], accent[1], accent[2], 255, 0, true);
    p.fillRect(24, 35, w, 1.5f, accent[0], accent[1], accent[2], 230);
    textMid("s \xE2\x80\x94", 1120 - 24, 24, 13, accent[0], accent[1], accent[2], 255, 2, true);
  }
  // Single wide panel: heading + wrapped sentence.
  textMid("MATCH PAUSED", 20, 56 + 22 + 4, 19, 255, 255, 255, 255, 0, true);
  {
    const std::string text = "The simulation is frozen. Use the actions column to resume, change settings or leave the match.";
    const float maxW = 1120 - 40;
    float ly = 56 + 22 + 34;  // 112
    std::string line;
    size_t pos = 0;
    auto flush = [&]() {
      if (line.empty()) return;
      textMid(line, 20, ly, 14, 255, 255, 255, 255, 0, false);
      ly += 14 * 1.5f;
      line.clear();
    };
    while (pos <= text.size()) {
      size_t next = text.find(' ', pos);
      if (next == std::string::npos) next = text.size();
      std::string word = text.substr(pos, next - pos);
      std::string candidate = line.empty() ? word : line + " " + word;
      if (p.measureText(candidate, 14, false) > maxW && !line.empty()) {
        flush();
        line = word;
      } else {
        line = candidate;
      }
      if (next == text.size()) break;
      pos = next + 1;
    }
    flush();
  }
  // Action column: resume (primary) / settings / leave match (back).
  const float x0 = 1120;
  p.fillRect(x0, 0, 160, 720, 6, 10, 16, 140);
  p.fillRect(x0, 0, 1.2f, 720, 255, 255, 255, 26);
  textMid("ACTIONS", x0 + 12, 14, 11, accent[0], accent[1], accent[2], 140, 0, true);
  auto box = [&](float x, float y, float s) {
    p.fillRect(x, y, s, s, 10, 14, 22, 153);
    p.strokeRect(x, y, s, s, accent[0], accent[1], accent[2], 61);
  };
  box(1220, 22, 44);
  {
    const float cx = 1242, cy = 44, q = 11, arm = 6;
    auto bar = [&](float x, float y, float w, float h) {
      p.fillRect(x, y, w, h, accent[0], accent[1], accent[2], 230);
    };
    bar(cx - q, cy - q, arm, 2); bar(cx - q, cy - q, 2, arm);
    bar(cx + q - arm, cy - q, arm, 2); bar(cx + q - 2, cy - q, 2, arm);
    bar(cx - q, cy + q - 2, arm, 2); bar(cx - q, cy + q - arm, 2, arm);
    bar(cx + q - arm, cy + q - 2, arm, 2); bar(cx + q - 2, cy + q - arm, 2, arm);
  }
  addRegion("fs", 1220, 22, 44, 44);
  box(1168, 22, 44);
  {
    const float lx = 1168 + 8.4f, ly = 22 + 14.5f, lensW = 11.4f, h = 15.0f;
    p.strokeRect(lx, ly, lensW, h, accent[0], accent[1], accent[2], 210);
    p.strokeRect(lx + 27.3f - lensW, ly, lensW, h, accent[0], accent[1], accent[2], 210);
    p.fillRect(lx + lensW, ly + h / 2 - 1, 27.3f - lensW * 2, 2, accent[0], accent[1], accent[2], 210);
  }
  addRegion("vr-toggle", 1168, 22, 44, 44);
  // Primary resume tile.
  p.fillRect(x0, 74, 160, 160, accent[0], accent[1], accent[2], 36);
  p.strokeRect(x0, 74, 160, 160, accent[0], accent[1], accent[2], 191);
  textMid("resume", x0 + 80, 74 + 80 + 1, 18, accent[0], accent[1], accent[2], 255, 1, true);
  addRegion("pause:resume", x0, 74, 160, 160);
  // Action tile: settings.
  p.fillRect(x0, 234, 160, 160, 10, 14, 22, 184);
  p.strokeRect(x0, 234, 160, 160, accent[0], accent[1], accent[2], 61);
  textMid("settings", x0 + 80, 234 + 80 + 1, 16, accent[0], accent[1], accent[2], 255, 1, true);
  addRegion("pause:settings", x0, 234, 160, 160);
  // Back tile: leave match.
  p.fillRect(x0, 560, 160, 160, 10, 14, 22, 184);
  p.strokeRect(x0, 560, 160, 160, accent[0], accent[1], accent[2], 71);
  textMid("leave match", x0 + 80, 560 + 80 + 1, 16, accent[0], accent[1], accent[2], 255, 1, true);
  addRegion("pause:leave", x0, 560, 160, 160);
  if (!hoverRegion_.empty()) {
    for (auto it = regions_.rbegin(); it != regions_.rend(); ++it) {
      if (it->id != hoverRegion_) continue;
      p.fillRect(it->x, it->y, it->w, it->h, accent[0], accent[1], accent[2], 34);
      p.strokeRect(it->x, it->y, it->w, it->h, accent[0], accent[1], accent[2], 170);
      break;
    }
  }
}

void EngineHost::paintResult() {
  if (hudImage_.rgba.empty()) return;
  std::fill(hudImage_.rgba.begin(), hudImage_.rgba.end(), static_cast<uint8_t>(0));
  Painter p(hudImage_, 1280.0f, 720.0f, true);
  p.fillAll(4, 8, 14, 107);
  resetRegions();
  const auto accentArr = menuAccent();
  const uint8_t* accent = accentArr.data();
  auto textMid = [&](const std::string& str, float x, float yCenter, float size, uint8_t r, uint8_t g,
                     uint8_t b, uint8_t a, int align, bool bold) {
    return p.text(str, x, yCenter - size * 0.5f, size, r, g, b, a, align, false, bold);
  };
  const std::string title = resultDraw_ ? "DRAW" : (resultWon_ ? "VICTORY" : "DEFEAT");
  p.fillRect(0, 0, 1120, 720, 8, 12, 20, 163);
  p.strokeRect(0, 0, 1120, 720, 255, 255, 255, 30);
  p.fillRect(0, 0, 1120, 48, 4, 8, 14, 107);
  p.fillRect(0, 48, 1120, 1.2f, 255, 255, 255, 26);
  {
    const float sepW = p.measureText("  \xE2\x80\xBA  ", 14);
    const float w1 = p.measureText("MAIN MENU", 14);
    const float w2 = p.measureText(title, 14);
    textMid("MAIN MENU", 24, 24, 14, accent[0], accent[1], accent[2], 184, 0, true);
    addRegion("crumb:0", 20, 13, w1 + 8, 22);
    textMid("  \xE2\x80\xBA  ", 24 + w1, 24, 14, 255, 255, 255, 82, 0, true);
    const float x2 = 24 + w1 + sepW;
    textMid(title, x2, 24, 14, accent[0], accent[1], accent[2], 255, 0, true);
    p.fillRect(x2, 35, w2, 1.5f, accent[0], accent[1], accent[2], 230);
    textMid("s \xE2\x80\x94", 1120 - 24, 24, 13, accent[0], accent[1], accent[2], 255, 2, true);
  }
  const bool medal = resultReward_ == "Gold" || resultReward_ == "Silver" || resultReward_ == "Bronze";
  const float colY = 56, colH = 664;
  const float leftW = medal ? 552 : 1120;
  const float leftCx = 0 + leftW * 0.5f;
  float y = colY + 22;  // 78
  if (resultDraw_) {
    textMid("The match is a draw.", leftCx, y, 20, 255, 255, 255, 255, 1, false);
    y += 20 * 1.5f;
    if (!resultMessage_.empty()) {
      y += 10;
      textMid(resultMessage_, leftCx, y, 17, 255, 255, 255, 255, 1, false);
    }
  } else if (resultWon_) {
    textMid("Congratulations " + username_ + "!", leftCx, y, 20, 255, 255, 255, 255, 1, false);
    y += 20 * 1.5f;
    if (!resultMessage_.empty()) {
      y += 10;
      textMid(resultMessage_, leftCx, y, 17, 255, 255, 255, 255, 1, false);
    }
  } else if (!resultMessage_.empty()) {
    y += 10;
    textMid(resultMessage_, leftCx, y, 17, 255, 255, 255, 255, 1, false);
  }
  if (medal) {
    const std::string file = resultReward_ == "Gold" ? "_gold.png" : resultReward_ == "Silver" ? "_silver.png" : "_bronze.png";
    if (const ImageData* im = cpuImage(file, false)) {
      const float cx = 568 + 276, cy = colY + colH * 0.5f;
      p.drawImage(*im, cx - 80, cy - 80, 160, 160, 255);
    }
  }
  const float x0 = 1120;
  p.fillRect(x0, 0, 160, 720, 6, 10, 16, 140);
  p.fillRect(x0, 0, 1.2f, 720, 255, 255, 255, 26);
  textMid("ACTIONS", x0 + 12, 14, 11, accent[0], accent[1], accent[2], 140, 0, true);
  auto box = [&](float x, float yy, float sz) {
    p.fillRect(x, yy, sz, sz, 10, 14, 22, 153);
    p.strokeRect(x, yy, sz, sz, accent[0], accent[1], accent[2], 61);
  };
  box(1220, 22, 44);
  {
    const float cx = 1242, cy = 44, q = 11, arm = 6;
    auto bar = [&](float x, float yy, float w, float h) {
      p.fillRect(x, yy, w, h, accent[0], accent[1], accent[2], 230);
    };
    bar(cx - q, cy - q, arm, 2); bar(cx - q, cy - q, 2, arm);
    bar(cx + q - arm, cy - q, arm, 2); bar(cx + q - 2, cy - q, 2, arm);
    bar(cx - q, cy + q - 2, arm, 2); bar(cx - q, cy + q - arm, 2, arm);
    bar(cx + q - arm, cy + q - 2, arm, 2); bar(cx + q - 2, cy + q - arm, 2, arm);
  }
  addRegion("fs", 1220, 22, 44, 44);
  box(1168, 22, 44);
  {
    const float lx = 1168 + 8.4f, ly = 22 + 14.5f, lensW = 11.4f, h = 15.0f;
    p.strokeRect(lx, ly, lensW, h, accent[0], accent[1], accent[2], 210);
    p.strokeRect(lx + 27.3f - lensW, ly, lensW, h, accent[0], accent[1], accent[2], 210);
    p.fillRect(lx + lensW, ly + h / 2 - 1, 27.3f - lensW * 2, 2, accent[0], accent[1], accent[2], 210);
  }
  addRegion("vr-toggle", 1168, 22, 44, 44);
  p.fillRect(x0, 560, 160, 160, 10, 14, 22, 184);
  p.strokeRect(x0, 560, 160, 160, accent[0], accent[1], accent[2], 71);
  textMid("back", x0 + 80, 560 + 80 + 1, 16, accent[0], accent[1], accent[2], 255, 1, true);
  addRegion("back", x0, 560, 160, 160);
  if (!hoverRegion_.empty()) {
    for (auto it = regions_.rbegin(); it != regions_.rend(); ++it) {
      if (it->id != hoverRegion_) continue;
      p.fillRect(it->x, it->y, it->w, it->h, accent[0], accent[1], accent[2], 34);
      p.strokeRect(it->x, it->y, it->w, it->h, accent[0], accent[1], accent[2], 170);
      break;
    }
  }
}

void EngineHost::uploadHud(int, int) {}

std::string EngineHost::summary() const {
  std::string s;
  s += "Level: " + levelKey_ + " (" + levelTitle_ + ")\n";
  s += "Simulation: shared C++17 ie::Game\n";
  s += "Quality profile: " + (profile_.name.empty() ? std::string("default") : profile_.name) +
       "  dynamic level: " + std::to_string(qualityLevel_) +
       "  thermal: " + std::to_string(thermalStatus_) + "\n";
  s += "Device: " + deviceInfo + "\n";
  s += "Frames: " + std::to_string(frameCount_) + "  FPS: " + std::to_string(static_cast<int>(fps_)) +
       "  frame ms: " + std::to_string(smoothedFrameMs_) +
       "  p50/p95/p99: " + std::to_string(p50Ms_) + "/" + std::to_string(p95Ms_) + "/" + std::to_string(p99Ms_) + "\n";
  const VulkanRenderer::Stats& gs = renderer_.stats();
  s += "Draws last frame: " + std::to_string(lastDraws_) +
       "  triangles: " + std::to_string(lastTris_) +
       "  pipeline switches: " + std::to_string(lastPipes_) + "  RSS MB: " + std::to_string(rssMb_) + "\n";
  s += "GPU memory used/allocated MB: " + std::to_string(static_cast<double>(gs.gpuMemoryUsedBytes) / (1024.0 * 1024.0)) +
       "/" + std::to_string(static_cast<double>(gs.gpuMemoryAllocatedBytes) / (1024.0 * 1024.0)) +
       "  blocks: " + std::to_string(gs.gpuMemoryBlocks) +
       "  buffer MB: " + std::to_string(static_cast<double>(gs.gpuBufferBytes) / (1024.0 * 1024.0)) +
       "  image MB: " + std::to_string(static_cast<double>(gs.gpuImageBytes) / (1024.0 * 1024.0)) +
       "  uploaded KB: " + std::to_string(gs.uploadBytes / 1024) + "\n";
  return s;
}
