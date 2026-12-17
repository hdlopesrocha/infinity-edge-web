#include "engine_host.h"

#include <android/log.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "ie/config_loader.hpp"
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

void ieAudioPlay(const std::string& name, float volume, float pan);
void ieAudioSetMusicVolume(float volume);
void ieAudioStartMusic();
void ieAudioPause(bool paused);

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
};

struct PointerMark {
  float x = 0, y = 0, w = 32, h = 32;
  std::string icon;
  bool over = false;
  bool enemy = false;
  float color[3] = {1, 1, 1};
  std::string label;
};

}  // namespace

// ============================================================================
EngineHost::EngineHost() : assets_(nullptr) {}
EngineHost::~EngineHost() { shutdown(); }

bool EngineHost::init(AAssetManager* mgr, ANativeWindow* window, std::string* err) {
  assets_ = AssetLoader(mgr);
  initUiFonts(&assets_);
  loadSettings();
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
        flares_[m["name"].asString()] = cfg;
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

  if (!renderer_.init(window, &assets_, err)) return false;
  deviceInfo = renderer_.deviceInfo();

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
  renderer_.preloadTexture("assets/textures/_hexagon.png");
  renderer_.preloadTexture("assets/textures/_flare1.png");
  renderer_.preloadTexture("assets/textures/_flare2.png");

  hudImage_.width = 1024;
  hudImage_.height = 512;
  hudImage_.rgba.assign(static_cast<size_t>(hudImage_.width) * hudImage_.height * 4, 0);

  // Optional direct-launch for testing/automation.
  const std::string prop = systemProp("debug.ie.level");
  if (!prop.empty() && levels_.get(prop)) {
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
    else if (key == "partyMode") partyMode_ = val == "1";
    else if (key == "axisX") axisX_ = val == "1";
    else if (key == "axisY") axisY_ = val == "1";
    else if (key == "showMs") showMs_ = val == "1";
    else if (key == "billboards") billboards_ = val == "1";
    else if (key == "zoomBlur") zoomBlur_ = val == "1";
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
  std::fprintf(f, "username=%s\n", username_.c_str());
  std::fprintf(f, "distance=%.0f\n", distance_);
  std::fprintf(f, "detail=%d\n", detailLevel_);
  std::fprintf(f, "musicVolume=%.2f\n", musicVolume_);
  std::fprintf(f, "partyMode=%d\n", partyMode_ ? 1 : 0);
  std::fprintf(f, "axisX=%d\n", axisX_ ? 1 : 0);
  std::fprintf(f, "axisY=%d\n", axisY_ ? 1 : 0);
  std::fprintf(f, "showMs=%d\n", showMs_ ? 1 : 0);
  std::fprintf(f, "billboards=%d\n", billboards_ ? 1 : 0);
  std::fprintf(f, "zoomBlur=%d\n", zoomBlur_ ? 1 : 0);
  std::fprintf(f, "team1Color=#%06x\n", teamColors_[0] & 0xffffffu);
  std::fprintf(f, "team2Color=#%06x\n", teamColors_[1] & 0xffffffu);
  std::fprintf(f, "team3Color=#%06x\n", teamColors_[2] & 0xffffffu);
  std::fprintf(f, "team4Color=#%06x\n", teamColors_[3] & 0xffffffu);
  std::fclose(f);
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
  if (renderer_.hasWindow()) renderer_.loseWindow();
  std::string err;
  if (!renderer_.setWindow(window, &err)) LOGE("renderer setWindow failed: %s", err.c_str());
}

void EngineHost::loseWindow() { renderer_.loseWindow(); }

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
      return true;
    default:
      return false;
  }
}

void EngineHost::startLevel(const std::string& key, bool menuBackground) {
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
  loadLevelDecor(key);
  accumulator_ = 0.0;
  gameFrozen_ = false;
  screen_ = menuBackground ? UiScreen::MainMenu : UiScreen::Game;
  pressedRegion_.clear();
  statusMessage_.clear();
  statusTimer_ = 0.0;
  shipSmokeAccum_ = 0.0f;
  missileSmokeAccum_ = 0.0f;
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

void EngineHost::openBriefing(const std::string& levelKey) {
  const ie::Level* level = levels_.get(levelKey);
  if (!level) return;
  // Briefing screens always sit over the menu backdrop scene (Web routes them
  // to the Background level); leaving a match must restore it.
  if (!game_ || game_->gameType != ie::GameType::BACK || levelKey_ != "background") {
    startLevel("background", true);
  }
  briefingLevel_ = levelKey;
  briefingText_.clear();
  briefingRoster_.clear();
  briefingFilter_ = 0;
  std::string text;
  if (assets_.readText("assets/levels/" + level->file, &text)) {
    try {
      ie::Json root = ie::Json::parse(text);
      const std::string menuText = root["menuText"].asString();
      if (!menuText.empty()) briefingText_ = menuText;
      const std::string cam = root["camara"]["value"].asString();
      // Player marker always uses team1 in the single-player roster.
      briefingRoster_.push_back(BriefingEntry{cam.empty() ? "HS1" : cam, "team1", "", true, false});
      // Bots = remaining non-ambient ships with a matching level action.
      auto aiLabelFor = [](const std::string& action) -> std::string {
        if (action == "AIBodyGuard") return "Escort";
        if (action == "AIFlagCap") return "Flag Runner";
        if (action == "AIFlagProt") return "Flag Guard";
        if (action == "AISpawnKiller") return "Base Raider";
        if (action == "AIGoRandomOffensive") return "Skirmisher";
        if (action == "AIGoRandom") return "Skirmisher";
        return action.empty() ? "Skirmisher" : action;
      };
      for (const ie::Json& o : root["objects"].items()) {
        const std::string type = o["type"].asString();
        if (type != "spaceShip" && type != "spaceShipRespawn") continue;
        const std::string name = o["name"].asString();
        if (name.empty() || name == (cam.empty() ? "HS1" : cam)) continue;
        const std::string team = o["team"].asString();
        std::string ai = "Random";
        for (const ie::Json& a : root["actions"].items()) {
          if (a["from"].asString() == name) { ai = aiLabelFor(a["name"].asString()); break; }
        }
        briefingRoster_.push_back(BriefingEntry{name, team, ai, false, true});
      }
    } catch (...) {}
  }
  if (briefingRoster_.empty()) briefingRoster_.push_back(BriefingEntry{"HS1", "team1", "", true, false});
  briefingFilter_ = 1;  // Web briefing defaults to the player's team filter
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
  if (screen == UiScreen::Settings && screen_ != UiScreen::Settings) {
    if (screen_ != UiScreen::Paused) settingsReturn_ = UiScreen::MainMenu;
    bkUsername_ = username_;
    bkDistance_ = distance_;
    bkDetailLevel_ = detailLevel_;
    bkMusicVolume_ = musicVolume_;
    bkPartyMode_ = partyMode_;
    bkAxisX_ = axisX_;
    bkAxisY_ = axisY_;
    bkShowMs_ = showMs_;
    bkBillboards_ = billboards_;
    bkZoomBlur_ = zoomBlur_;
    for (int i = 0; i < 4; ++i) bkTeamColors_[i] = teamColors_[i];
  }
  screen_ = screen;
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
    if (n == 0) { goBackScreen(); return true; }
    for (int i = 0; i < n; ++i) goBackScreen();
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
  if (id.rfind("row:team", 0) == 0 && id.size() >= 12 && id.substr(8, 4) == "team") {
    const int idx = std::atoi(id.c_str() + 12) - 1;
    static const uint32_t kPalette[] = {0x40e0d0u, 0xff0000u, 0x4dd9ffu, 0xff8ce6u,
                                        0x32cd32u, 0xffff00u, 0xffffffu, 0xff8c00u,
                                        0x8a2be2u, 0xff69b4u, 0x00bfffu, 0x7fffd4u};
    if (idx >= 0 && idx < 4) {
      int cur = 0;
      for (int i = 0; i < 12; ++i) if (kPalette[i] == teamColors_[idx]) cur = i;
      teamColors_[idx] = kPalette[(cur + 1) % 12];
      paintMenu(); renderer_.setHudImage(hudImage_);
    }
    return true;
  }
  if (id == "row:music" || id == "row:music-reset") { paintMenu(); renderer_.setHudImage(hudImage_); return true; }
  if (id == "row:clear") {
    username_ = "Infinity Fan";
    distance_ = 192; renderDistance_ = 192;
    detailLevel_ = 2; detail_ = 2;
    musicVolume_ = 0.5f; partyMode_ = false;
    ieAudioSetMusicVolume(musicVolume_);
    axisX_ = axisY_ = false;
    showMs_ = true; billboards_ = true; zoomBlur_ = true;
    const uint32_t defs[4] = {0x40e0d0u, 0xff0000u, 0x4dd9ffu, 0xff8ce6u};
    for (int i = 0; i < 4; ++i) teamColors_[i] = defs[i];
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id == "briefing:start") { startLevel(briefingLevel_, false); return true; }
  if (id == "briefing:add") {
    briefingRoster_.push_back(BriefingEntry{"Bot" + std::to_string(briefingRoster_.size()),
                                             "team1", "Skirmisher", false, true});
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id.rfind("briefing-filter:", 0) == 0) {
    briefingFilter_ = std::atoi(id.c_str() + 16);
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id.rfind("roster-filter:", 0) == 0) {
    const std::string f = id.substr(14);
    briefingFilter_ = f == "team1" ? 1 : f == "team2" ? 2 : 0;
    briefingScroll_ = 0;
    paintMenu(); renderer_.setHudImage(hudImage_);
    return true;
  }
  if (id.rfind("briefing-team:", 0) == 0) {
    const int idx = std::atoi(id.c_str() + 14);
    if (idx >= 0 && idx < static_cast<int>(briefingRoster_.size())) {
      briefingRoster_[static_cast<size_t>(idx)].team =
          briefingRoster_[static_cast<size_t>(idx)].team == "team1" ? "team2" : "team1";
      paintMenu(); renderer_.setHudImage(hudImage_);
    }
    return true;
  }
  if (id.rfind("briefing-ai:", 0) == 0) return true;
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
  if (id == "/multiplayer" || id == "/social" || id == "/hangar") {
    returnScreen_ = UiScreen::MainMenu;
    messageTitle_ = id == "/multiplayer" ? "MULTIPLAYER" : id == "/social" ? "SOCIAL" : "HANGAR";
    messageBody_ = id == "/multiplayer"
        ? "Online rooms (Nostr + WebRTC) are still being ported to the native client. Use the Web version for now."
        : id == "/social"
            ? "Social profile and wallet features are still being ported to the native client. Use the Web version for now."
            : "Hangar / aimbot configuration is still being ported. Use the Web version for now.";
    enterScreen(UiScreen::Message);
    return true;
  }
  if (id == "fs" || id == "vr-toggle") return true;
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
        musicVolume_ = bkMusicVolume_; partyMode_ = bkPartyMode_;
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
  if (screen_ == UiScreen::MainMenu) return false;
  goBackScreen();
  return true;
}

bool EngineHost::onPointerEvent(float x, float y, int phase) {
  if (screen_ == UiScreen::Game) {
    const float logicalH = 1280.0f * screenH_ / screenW_;
    const float sx = 1280.0f / screenW_, sy = logicalH / screenH_;
    const float dx = x * sx, dy = y * sy;
    // Game chrome buttons: 40px tiles at top=56, right=8 (back, VR, fullscreen).
    const float size = 40.0f, gap = 6.0f, y0 = 56.0f;
    const float startX = 1280.0f - 8.0f - (size * 3 + gap * 2);
    const bool chrome = dx >= startX && dx <= startX + size * 3 + gap * 2 &&
                        dy >= y0 && dy <= y0 + size;
    if (!chrome) return false;
    if (phase == 0) {
      if (dx <= startX + size) pressedRegion_ = "game-back";
      else pressedRegion_.clear();
    }
    if (phase == 2) {
      if (pressedRegion_ == "game-back" && dx <= startX + size) {
        pressedRegion_.clear();
        goBackScreen();  // pause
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
  if (phase == 0) {
    pointerDownX_ = dx; pointerDownY_ = dy;
    pressedRegion_ = hit();
    pointerDragged_ = false;
    pointerStartScroll_ = briefingScroll_;
    return true;
  }
  if (phase == 1) {
    if (screen_ == UiScreen::Briefing && dx < 552.0f && dy > 100.0f) {
      const float dyTotal = pointerDownY_ - dy;
      if (std::fabs(dyTotal) > 10.0f) {
        pointerDragged_ = true;
        pressedRegion_.clear();
        const float rowH = 48.0f;
        const int next = std::max(0, std::min(briefingMaxScroll_,
                                              pointerStartScroll_ + static_cast<int>(std::lround(dyTotal / rowH))));
        if (next != briefingScroll_) {
          briefingScroll_ = next;
          paintMenu();
          renderer_.setHudImage(hudImage_);
        }
      }
    }
    return true;
  }
  if (phase == 2) {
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
void EngineHost::tick(float dtSeconds) {
  if (!game_) return;
  if (statusTimer_ > 0) {
    statusTimer_ -= dtSeconds;
    if (statusTimer_ <= 0) statusMessage_.clear();
  }
  if (screen_ == UiScreen::Paused || gameFrozen_) return;
  if (screen_ == UiScreen::Game) {
    game_->input.stickX = input_.steerX;
    game_->input.stickY = input_.steerY;
    game_->input.throttle = input_.throttle;
    game_->input.fire = input_.fire;
    game_->input.homing = input_.homing;
    game_->input.nitro = input_.nitro;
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
    game_->update(static_cast<float>(step * 1000.0));
    if (game_ && game_->gameType == ie::GameType::BACK && screen_ != UiScreen::Game)
      spinBackdropObjects(*game_, static_cast<float>(step * 1000.0));
    if (screen_ == UiScreen::Game) {
      consumeGameEvents();
      if (game_->finished && game_->resultSet) { finishedNow = true; break; }
    }
    accumulator_ -= step;
    ++steps;
  }
  if (finishedNow) {
    resultWon_ = game_->resultWon;
    resultReward_ = game_->resultReward;
    resultMessage_ = game_->resultMessage;
    resultDraw_ = resultReward_ == "Draw";
    // Web hands over to the result route, whose backdrop is the menu scene.
    startLevel("background", true);
    screen_ = UiScreen::Result;
    paintResult();
    renderer_.setHudImage(hudImage_);
    return;
  }
  gameTime_ += dtSeconds;
  if (screen_ == UiScreen::Game) {
    const float dtMs = dtSeconds * 1000.0f;
    updateEffects(dtMs);
    // Ship engine smoke trails.
    shipSmokeAccum_ += dtSeconds;
    missileSmokeAccum_ += dtSeconds;
    if (shipSmokeAccum_ >= 0.055f) {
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
    if (missileSmokeAccum_ >= 0.055f) {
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
}

void EngineHost::computeCamera(RenderCamera* cam, uint32_t w, uint32_t h) {
  float pos[3], center[3], up[3];
  if (game_ && game_->selected && game_->selected->active) {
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

void EngineHost::renderScene() {
  if (!game_) return;
  renderer_.drawSky("Sky1");
  Frustum fr{};
  float vp[16];
  mat4Mul(vp, lastCam_.proj, lastCam_.view);
  extractFrustum(vp, &fr);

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

  // Opaque pass.
  for (ie::Abstract3D* obj : visible) {
    if (dynamic_cast<ie::Decor*>(obj) || dynamic_cast<ie::Base*>(obj)) continue;
    if (auto* ark = dynamic_cast<ie::Ark*>(obj)) {
      if (ark->alpha < 0.999f) continue;
    }
    auto* o = dynamic_cast<ie::Object3D*>(obj);
    if (!o || !o->model) continue;
    const std::string& name = o->model->name;
    if (!renderer_.hasModel(name)) continue;
    DrawModelParams p{};
    mat4Compose(p.world, o->pos, o->rot, o->scale);
    if (dynamic_cast<ie::HomingMissile*>(o)) {
      p.emissive[0] = 0.2f; p.emissive[1] = 0.2f; p.emissive[2] = 0.2f;
    } else if (dynamic_cast<ie::Bullet*>(o)) {
      p.emissive[0] = 1.0f; p.emissive[1] = 0.55f; p.emissive[2] = 0.0f;
    } else if (dynamic_cast<ie::Flag*>(o)) {
      p.emissive[0] = 0.2f; p.emissive[1] = 0.2f; p.emissive[2] = 0.2f;
    } else {
      p.emissive[0] = o->color.x; p.emissive[1] = o->color.y; p.emissive[2] = o->color.z;
    }
    p.alpha = o->alpha;
    p.light = true;
    p.mode = o->alpha < 0.999f ? 1 : 0;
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
      DrawModelParams p{};
      mat4Compose(p.world, base->pos, base->rot, base->scale);
      if (base->team) {
        p.emissive[0] = base->team->color.x; p.emissive[1] = base->team->color.y; p.emissive[2] = base->team->color.z;
      }
      p.alpha = base->alpha;
      p.light = true;
      p.mode = 2;
      renderer_.drawModel("Base", p);
      continue;
    }
    if (auto* ark = dynamic_cast<ie::Ark*>(obj)) {
      if (ark->alpha < 0.999f && ark->model) {
        DrawModelParams p{};
        mat4Compose(p.world, ark->pos, ark->rot, ark->scale);
        p.emissive[0] = ark->color.x; p.emissive[1] = ark->color.y; p.emissive[2] = ark->color.z;
        p.alpha = ark->alpha;
        p.light = true;
        p.mode = 1;
        renderer_.drawModel("Ark", p);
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
      if (flag->team && billboards_) {
        float m[16], s[16];
        const float sc = flag->sradius * 0.8f;
        mat4Translate(m, flag->pos.x, flag->pos.y, flag->pos.z);
        mat4Scale(s, sc, sc, sc);
        float w[16]; mat4Mul(w, m, s);
        renderer_.drawGlow(w, kWhite, 0.85f, 2.2f);
      }
    } else if (auto* ship = dynamic_cast<ie::SpaceShip*>(obj)) {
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
    } else if (auto* missile = dynamic_cast<ie::HomingMissile*>(o)) {
      if (billboards_) {
        const float r = missile->model->radius > 0 ? missile->model->radius : 1.0f;
        float m[16], sc[16];
        mat4Translate(m, missile->pos.x - missile->dir.x * r, missile->pos.y - missile->dir.y * r,
                      missile->pos.z - missile->dir.z * r);
        mat4Scale(sc, 0.6f, 0.6f, 0.6f);
        float w[16]; mat4Mul(w, m, sc);
        const float c[3] = {1.0f, 0.62f, 0.2f};
        renderer_.drawGlow(w, c, 0.9f, 2.2f);
      }
    } else if (auto* bullet = dynamic_cast<ie::Bullet*>(o)) {
      if (billboards_) {
        float m[16], sc[16];
        mat4Translate(m, bullet->pos.x, bullet->pos.y, bullet->pos.z);
        mat4Scale(sc, 0.55f, 0.55f, 0.55f);
        float w[16]; mat4Mul(w, m, sc);
        const float c[3] = {1.0f, 1.0f, 0.35f};
        renderer_.drawGlow(w, c, 0.85f, 2.2f);
      }
    }
  }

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
  const float lh = 1280.0f * screenH_ / std::max(1.0f, screenW_);
  // Vulkan's projection already negates clip Y (NDC y=-1 is screen top), so
  // the top-left pixel coordinate is directly ndc*0.5+0.5 (the old 1-ndc
  // formula mirrored aim/markers/zoom centres vertically).
  return {(x / w * 0.5f + 0.5f) * lw, (y / w * 0.5f + 0.5f) * lh};
}

void EngineHost::render() {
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
  }
  lastCam_ = cam;
  renderer_.setCamera(cam, skyHsb_, 0.1f, renderDistance_);
  renderer_.setTime(gameTime_);
  // Web post-chain present options (lens flare + speed zoom blur; flat focus
  // veil is disabled in Web's renderer, so focusStrength stays 0).
  VulkanRenderer::PostSettings ps{};
  ps.flare = billboards_ ? 0.45f : 0.0f;
  if (game_ && screen_ == UiScreen::Game && zoomBlur_ && game_->selected && game_->selected->active) {
    const ie::SpaceObject* sel = game_->selected;
    const float speed = ie::vlen(sel->vel);
    const float cap = std::max(1e-3f, sel->physics && sel->physics->velMax > 0 ? sel->physics->velMax : 1.0f);
    const float f = std::min(1.2f, speed / cap);
    if (f > 0.02f && speed > 1e-3f) {
      ps.zoom = f * 0.10f;
      const ie::Vec3 farPoint = ie::v3(lastCam_.pos[0] + (sel->vel.x / speed) * 1000.0f,
                                       lastCam_.pos[1] + (sel->vel.y / speed) * 1000.0f,
                                       lastCam_.pos[2] + (sel->vel.z / speed) * 1000.0f);
      const auto zp = projectToCanvas(farPoint);
      const float logicalH = 1280.0f * screenH_ / std::max(1.0f, screenW_);
      ps.zoomCenterX = zp[0] / 1280.0f;
      ps.zoomCenterY = zp[1] / std::max(1.0f, logicalH);
    }
  }
  ps.hasFocus = false;
  ps.focusStrength = 0.0f;
  renderer_.setPostSettings(ps);
  renderer_.setUiOverlayMode(screen_ != UiScreen::Game);
  if (!renderer_.beginFrame()) return;
  renderScene();
  renderer_.flushEffects();
  renderer_.endFrame();
  ++frameCount_;
}

void EngineHost::renderIfReady(float dtSeconds) {
  tick(dtSeconds);
  if (dtSeconds > 0) {
    smoothedFrameMs_ = smoothedFrameMs_ * 0.9f + std::min(200.0f, dtSeconds * 1000.0f) * 0.1f;
    const float inst = 1.0f / dtSeconds;
    fps_ = fps_ <= 0 ? inst : fps_ * 0.9f + inst * 0.1f;
  }
  hudTimer_ += dtSeconds;
  logTimer_ += dtSeconds;
  if (hudTimer_ >= (screen_ == UiScreen::Game ? 0.05 : 0.25)) {
    hudTimer_ = 0.0;
    if (screen_ == UiScreen::Game) paintHud();
    else if (screen_ == UiScreen::Paused) paintPause();
    else if (screen_ == UiScreen::Result) paintResult();
    else paintMenu();
    renderer_.setHudImage(hudImage_);
  }
  if (logTimer_ >= 3.0) {
    logTimer_ = 0.0;
    LOGI("fps=%.1f cpu=%.2fms draws=%llu tris=%llu frame=%llu screen=%d", fps_, smoothedFrameMs_,
         static_cast<unsigned long long>(renderer_.stats().draws),
         static_cast<unsigned long long>(renderer_.stats().triangles),
         static_cast<unsigned long long>(frameCount_), static_cast<int>(screen_));
  }
  render();
}

// ============================================================================
// HUD painting (matches the Web hud3d overlay layout)
void EngineHost::paintHud() {
  if (hudImage_.rgba.empty()) return;
  std::fill(hudImage_.rgba.begin(), hudImage_.rgba.end(), static_cast<uint8_t>(0));
  const float W = 1280.0f;
  const float H = 1280.0f * screenH_ / std::max(1.0f, screenW_);
  Painter p(hudImage_, W, H, false);
  p.setFamily(1);
  computeCamera(&lastCam_, static_cast<uint32_t>(std::max(1.0f, screenW_)),
                static_cast<uint32_t>(std::max(1.0f, screenH_)));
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
  if (game_ && sel && sel->team && game_->matchTimeMs > 0) {
    const float left = std::max(0.0f, game_->matchTimeMs - sel->team->timeMs);
    const std::string clock = formatClockMs(left);
    if (left <= 30000.0f) p.text(clock, W / 2, padY + 52, 22, 255, 204, 85, 255, 1, true, false);
    else p.text(clock, W / 2, padY + 52, 22, accent8[0], accent8[1], accent8[2], 255, 1, true, false);
  }

  // ---- speed + life bars
  float speed = 0.0f;
  if (sel) speed = ie::vlen(sel->vel);
  p.text("SPD " + std::to_string(static_cast<int>(std::lround(speed))), W / 2 - 150, padY + 8 - 13, 24,
         255, 255, 255, 235, 2, true);
  if (sel && sel->life) {
    auto lifeColor = [](float value, float max) -> std::array<uint8_t, 3> {
      const float ratio = max <= 0 ? 0 : clampf(value / max, 0.0f, 1.0f);
      const float r = (((1.0f * (1 - ratio) + 0.2f * ratio) / 2.0f) * 0.7f * 255.0f);
      const float gg = (((0.27f * (1 - ratio) + 0.8f * ratio) / 2.0f) * 0.7f * 255.0f);
      const float b = (((0.0f * (1 - ratio) + 0.2f * ratio) / 2.0f) * 0.7f * 255.0f);
      return {static_cast<uint8_t>(r), static_cast<uint8_t>(gg), static_cast<uint8_t>(b)};
    };
    const float y = padY + 8;
    const float hh = 12;
    if (auto* l3 = dynamic_cast<ie::Life3*>(sel->life.get())) {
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
    } else {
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
          m.label = std::to_string(static_cast<int>(std::floor(ship->lifePercentage() * 100.0f))) + "%";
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
    for (const auto& t : game_->map.outsideObjects) {
      if (t.obj == sel) { timerLeft = std::max(0.0f, t.max - t.elapsed); timerTotal = t.max; outside = true; break; }
    }
    if (timerLeft < 0) {
      for (const auto& t : game_->map.respawned) {
        if (t.obj == sel) { timerLeft = std::max(0.0f, t.max - t.elapsed); timerTotal = t.max; break; }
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
    }
  }
  if (game_ && game_->startCountdownMs > 0) {
    const int n = static_cast<int>(std::ceil(game_->startCountdownMs / 1000.0f));
    p.text(std::to_string(n), W / 2, H * 0.36f, 120, accent8[0], accent8[1], accent8[2], 255, 1, true);
    p.text("READY IN", W / 2, H * 0.36f - 52, 30, accent8[0], accent8[1], accent8[2], 255, 1, true);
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
      p.fillRect(x, y, size, size, 0, 0, 0, 89);
      p.strokeRect(x, y, size, size, accent8[0], accent8[1], accent8[2], 89);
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
  lastLockOn_ = false;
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
  const uint8_t accent[3] = {64, 224, 208};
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
    if (team == "team2") return {255, 0, 0};
    if (team == "team3") return {77, 217, 255};
    if (team == "team4") return {255, 140, 230};
    return {64, 224, 208};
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
    case UiScreen::Settings: crumbs = {"MAIN MENU", "SETTINGS"}; break;
    case UiScreen::About: crumbs = {"MAIN MENU", "ABOUT"}; break;
    case UiScreen::Message: crumbs = {"MAIN MENU", messageTitle_}; break;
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
    textMid("s \xE2\x80\x94", 1120 - 24, 24, 13, accent[0], accent[1], accent[2], 255, 2, false, true);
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
        const bool show = briefingFilter_ == 0 || (briefingFilter_ == 1 && e.team == "team1") ||
                          (briefingFilter_ == 2 && e.team == "team2");
        if (show) visibleIdx.push_back(i);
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
        chip("roster-filter:all", "ALL", {accent[0], accent[1], accent[2]}, briefingFilter_ == 0);
        for (size_t i = 0; i < teams.size() && i < 2; ++i) {
          const auto c = teamColorOf(teams[i]);
          chip("roster-filter:" + teams[i], teamNameOf(teams[i]), c,
               briefingFilter_ == static_cast<int>(i) + 1);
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
        textMid("no scores yet", rightX + 20, ly, 12, 255, 255, 255, 115, 0, false, false);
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
          const float rowHR = std::max(34.0f, std::min(56.0f, availableR / 3.0f));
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
          buttonRow("Music File  \xC2\xB7  Default soundtrack", "row:music");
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
        // VR Dwell Time slider (0.5..5 s, static 1.0 s default display).
        drawSliderRow(labelX, y, valueRight, leftW, "VR Dwell Time", 1.0f, 0.5f, 5.0f, "1.0 s", "row:dwellTime", fs);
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
}

void EngineHost::paintSettings() { paintMenu(); }
void EngineHost::paintAbout() { paintMenu(); }

void EngineHost::paintPause() {
  if (hudImage_.rgba.empty()) return;
  std::fill(hudImage_.rgba.begin(), hudImage_.rgba.end(), static_cast<uint8_t>(0));
  Painter p(hudImage_, 1280.0f, 720.0f, true);
  p.fillAll(4, 8, 14, 107);
  resetRegions();
  const uint8_t accent[3] = {64, 224, 208};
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
}

void EngineHost::paintResult() {
  if (hudImage_.rgba.empty()) return;
  std::fill(hudImage_.rgba.begin(), hudImage_.rgba.end(), static_cast<uint8_t>(0));
  Painter p(hudImage_, 1280.0f, 720.0f, true);
  p.fillAll(4, 8, 14, 107);
  resetRegions();
  const uint8_t accent[3] = {64, 224, 208};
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
}

void EngineHost::uploadHud(int, int) {}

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
