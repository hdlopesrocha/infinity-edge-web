#include "ie/config_loader.hpp"

#include "json.h"

namespace ie {

bool loadDeviceProfiles(const std::string& jsonText, std::vector<rhi::QualityProfile>* out,
                        std::string* err) {
  if (!out) return false;
  out->clear();
  Json root;
  try {
    root = Json::parse(jsonText);
  } catch (const std::exception& e) {
    if (err) *err = std::string("device-profiles: ") + e.what();
    return false;
  }
  if (root["version"].asInt(0) != 1) {
    if (err) *err = "device-profiles: unsupported version";
    return false;
  }
  const Json& profiles = root["profiles"];
  if (!profiles.isObject()) {
    if (err) *err = "device-profiles: missing profiles";
    return false;
  }
  for (const auto& kv : profiles.fields()) {
    const Json& p = kv.second;
    rhi::QualityProfile q;
    q.name = kv.first;
    q.renderScale = static_cast<float>(p["renderScale"].asNumber(q.renderScale));
    q.targetFps = p["targetFps"].asInt(q.targetFps);
    q.msaa = p["msaa"].asInt(q.msaa);
    q.motionBlur = p["motionBlur"].asBool(q.motionBlur);
    q.lensFlare = p["lensFlare"].asBool(q.lensFlare);
    q.focusVeil = p["focusVeil"].asBool(q.focusVeil);
    q.shadowResolution = p["shadowResolution"].asInt(q.shadowResolution);
    q.shadowDistance = static_cast<float>(p["shadowDistance"].asNumber(q.shadowDistance));
    q.lodDistanceScale = static_cast<float>(p["lodDistanceScale"].asNumber(q.lodDistanceScale));
    q.particleScale = static_cast<float>(p["particleScale"].asNumber(q.particleScale));
    q.postQuality = p["postQuality"].asString(q.postQuality);
    q.textureBudgetMb = p["textureBudgetMb"].asInt(q.textureBudgetMb);
    q.drawDistanceScale = static_cast<float>(p["drawDistanceScale"].asNumber(q.drawDistanceScale));
    out->push_back(q);
  }
  if (out->empty()) {
    if (err) *err = "device-profiles: no profiles";
    return false;
  }
  return true;
}

rhi::QualityProfile selectQualityProfile(const std::vector<rhi::QualityProfile>& profiles,
                                         const rhi::Capabilities& caps,
                                         float measuredFrameMs) {
  // Start from capabilities: float targets + decent limits + ~4 GiB budget.
  int score = 0;
  if (caps.formats.rg16f) score += 2;
  if (caps.formats.rgba16f) score += 1;
  if (caps.compute && caps.indirectDraw) score += 2;
  if (caps.maxTexture2D >= 8192) score += 2;
  else if (caps.maxTexture2D >= 4096) score += 1;
  if (caps.deviceMemoryBudgetBytes >= (4ull << 30)) score += 2;
  else if (caps.deviceMemoryBudgetBytes >= (2ull << 30)) score += 1;
  if (caps.formats.astc4x4) score += 1;

  std::string want = "low";
  if (score >= 9) want = "ultra";
  else if (score >= 6) want = "high";
  else if (score >= 3) want = "medium";

  // Down-shift under sustained slow frames (> ~24 fps => >42 ms).
  if (measuredFrameMs > 42.0f && want != "low") {
    if (want == "ultra") want = "high";
    else if (want == "high") want = "medium";
    else want = "low";
  }
  for (const auto& p : profiles) {
    if (p.name == want) return p;
  }
  return profiles.empty() ? rhi::QualityProfile{} : profiles.front();
}

}  // namespace ie
