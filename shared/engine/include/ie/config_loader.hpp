// Shared config loader for the native engine (uses the shared JSON parser).
#pragma once

#include <string>
#include <vector>

#include "rhi.hpp"

namespace ie {

/** Loads quality profiles from shared/config/device-profiles.json. */
bool loadDeviceProfiles(const std::string& jsonText, std::vector<rhi::QualityProfile>* out,
                        std::string* err);

/** Chooses a profile from capability data + optional measured frame time. */
rhi::QualityProfile selectQualityProfile(const std::vector<rhi::QualityProfile>& profiles,
                                         const rhi::Capabilities& caps,
                                         float measuredFrameMs);

}  // namespace ie
