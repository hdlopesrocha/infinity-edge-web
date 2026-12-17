// Shared C++ core tests: config loader, device profile selection, physics
// preset parity with shared/config/physics.json, and asset-directory loaders.
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "ie/config_loader.hpp"
#include "sim.h"

using namespace ie;

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static std::string readFile(const std::string& path) {
  std::ifstream f(path);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

int main(int argc, char** argv) {
  const std::string root = argc > 1 ? argv[1] : ".";
  std::string text = readFile(root + "/shared/config/device-profiles.json");
  CHECK(!text.empty());
  std::vector<rhi::QualityProfile> profiles;
  std::string err;
  CHECK(loadDeviceProfiles(text, &profiles, &err));
  CHECK(profiles.size() == 4);
  bool hasLow = false, hasUltra = false;
  for (const auto& p : profiles) {
    if (p.name == "low") {
      hasLow = true;
      CHECK(p.renderScale < 1.0f);
      CHECK(p.targetFps == 30);
      CHECK(!p.motionBlur);
    }
    if (p.name == "ultra") {
      hasUltra = true;
      CHECK(p.msaa == 4);
      CHECK(p.motionBlur);
    }
  }
  CHECK(hasLow && hasUltra);

  rhi::Capabilities low{};
  low.formats.rg16f = false;
  low.formats.rgba16f = false;
  low.compute = false;
  low.indirectDraw = false;
  low.maxTexture2D = 2048;
  low.deviceMemoryBudgetBytes = 512ull << 20;
  rhi::QualityProfile picked = selectQualityProfile(profiles, low, 16.0f);
  CHECK(picked.name == "low");

  rhi::Capabilities high{};
  high.formats.rg16f = true;
  high.formats.rgba16f = true;
  high.formats.astc4x4 = true;
  high.compute = true;
  high.indirectDraw = true;
  high.maxTexture2D = 8192;
  high.deviceMemoryBudgetBytes = 8ull << 30;
  picked = selectQualityProfile(profiles, high, 16.0f);
  CHECK(picked.name == "ultra");
  // Sustained slow frame down-shifts one tier.
  picked = selectQualityProfile(profiles, high, 50.0f);
  CHECK(picked.name == "high");

  // Physics presets in C++ must match shared/config/physics.json.
  ie::Json phys = ie::Json::parse(readFile(root + "/shared/config/physics.json"));
  struct Case { const char* name; float accel; float vel; float angular; bool respawn; bool collector; };
  const Case cases[] = {
      {"SSTT", 128, 32, 0.1f, false, true},
      {"SS1", 128, 64, 0.05f, false, true},
      {"SS1R", 128, 64, 0.05f, true, true},
      {"FRAG", 0, 30, 0, false, false},
      {"STATIC", 0, 0, 0, false, false},
      {"ISTATIC", 0, 0, 0, false, false},
      {"BULLET", 1024, 256, 0, false, false},
      {"MISSILE", 512, 1024, 0.1f, false, false},
      {"EMPTY", 0, 0, 0, false, false},
  };
  for (const Case& c : cases) {
    const Physics& p = physicsPreset(c.name);
    CHECK(std::fabs(p.accelMax - c.accel) < 1e-4f);
    CHECK(std::fabs(p.velMax - c.vel) < 1e-4f);
    CHECK(std::fabs(p.maxAngular - c.angular) < 1e-4f);
    CHECK(p.reSpawns == c.respawn);
    CHECK(p.collector == c.collector);
    const ie::Json& j = phys["presets"][c.name];
    CHECK(std::fabs(j["accelMax"].asNumber(-1) - c.accel) < 1e-4);
    CHECK(std::fabs(j["velMax"].asNumber(-1) - c.vel) < 1e-4);
  }

  // Asset-directory loaders: SIM.json in memory + level reader callback.
  ModelTable models;
  CHECK(models.loadFromText(readFile(root + "/shared/assets/models/SIM.json"), &err));
  CHECK(models.aliases().size() == 16);
  CHECK(models.get("Fighter3") != nullptr);
  LevelTable levels;
  CHECK(levels.loadFromReader([&](const std::string& file, std::string* out) {
    *out = readFile(root + "/shared/assets/levels/" + file);
    return !out->empty();
  }, &err));
  CHECK(levels.get("ctf-easy") != nullptr);
  CHECK(levels.keys().size() == 26);
  if (failures > 0) {
    std::printf("test_config: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("test_config: ok\n");
  return 0;
}
