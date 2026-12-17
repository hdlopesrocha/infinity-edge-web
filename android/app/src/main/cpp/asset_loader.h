#pragma once

#include <android/asset_manager.h>
#include <cstdint>
#include <string>
#include <vector>

struct ImageData {
  int width = 0;
  int height = 0;
  std::vector<uint8_t> rgba;
};

/** Reads packaged shared assets (assets/assets, assets/config, assets/shaders)
 *  from the Android APK without extracting them to internal storage. */
class AssetLoader {
 public:
  explicit AssetLoader(AAssetManager* mgr) : mgr_(mgr) {}

  bool readText(const std::string& path, std::string* out) const;
  bool readBinary(const std::string& path, std::vector<uint8_t>* out) const;
  bool loadImage(const std::string& path, ImageData* out, bool flipY = true) const;
  bool exists(const std::string& path) const;

 private:
  AAssetManager* mgr_;
};
