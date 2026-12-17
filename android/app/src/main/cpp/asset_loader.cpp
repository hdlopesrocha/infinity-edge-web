#include "asset_loader.h"

#include <android/log.h>
#include <cstring>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "stb_image.h"

#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "InfinityEdge", __VA_ARGS__)

bool AssetLoader::readBinary(const std::string& path, std::vector<uint8_t>* out) const {
  if (!mgr_ || !out) return false;
  AAsset* asset = AAssetManager_open(mgr_, path.c_str(), AASSET_MODE_BUFFER);
  if (!asset) return false;
  const off64_t len = AAsset_getLength64(asset);
  if (len < 0 || len > (64ll << 20)) {
    AAsset_close(asset);
    return false;
  }
  out->resize(static_cast<size_t>(len));
  if (len > 0) {
    const int read = AAsset_read(asset, out->data(), static_cast<size_t>(len));
    if (read != len) {
      AAsset_close(asset);
      out->clear();
      return false;
    }
  }
  AAsset_close(asset);
  return true;
}

bool AssetLoader::readText(const std::string& path, std::string* out) const {
  std::vector<uint8_t> bytes;
  if (!readBinary(path, &bytes)) return false;
  out->assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  return true;
}

bool AssetLoader::exists(const std::string& path) const {
  if (!mgr_) return false;
  AAsset* asset = AAssetManager_open(mgr_, path.c_str(), AASSET_MODE_BUFFER);
  if (!asset) return false;
  AAsset_close(asset);
  return true;
}

bool AssetLoader::loadImage(const std::string& path, ImageData* out, bool flipY) const {
  std::vector<uint8_t> bytes;
  if (!readBinary(path, &bytes) || bytes.empty()) return false;
  int w = 0, h = 0, comp = 0;
  stbi_uc* pixels = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &comp, 4);
  if (!pixels) {
    LOGE("image decode failed: %s (%s)", path.c_str(), stbi_failure_reason());
    return false;
  }
  out->width = w;
  out->height = h;
  out->rgba.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
  const size_t row = static_cast<size_t>(w) * 4;
  if (flipY) {
    for (int y = 0; y < h; ++y) {
      std::memcpy(out->rgba.data() + static_cast<size_t>(y) * row,
                  pixels + static_cast<size_t>(h - 1 - y) * row, row);
    }
  } else {
    std::memcpy(out->rgba.data(), pixels, row * static_cast<size_t>(h));
  }
  stbi_image_free(pixels);
  return true;
}
