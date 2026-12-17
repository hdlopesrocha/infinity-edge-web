// Platform adapter boundaries shared by Web and Android.
#pragma once

#include <cstdint>
#include <string>

namespace ie {

/** Common input actions produced by every input adapter (touch, keyboard,
 * gamepad, VR controller). Gameplay only reads these fields. */
struct InputState {
  float steerX = 0;      // -1..1 (stick x)
  float steerY = 0;      // -1..1 (stick y)
  float throttle = 0;    // 0..1
  bool fire = false;
  bool homing = false;
  bool nitro = false;
  bool pause = false;
  bool back = false;
  bool fullscreen = false;
  bool axisX = false;    // invert flags from options
  bool axisY = false;
};

class IInputAdapter {
 public:
  virtual ~IInputAdapter() = default;
  virtual void poll(InputState* out) = 0;
};

class IStorage {
 public:
  virtual ~IStorage() = default;
  virtual bool read(const std::string& key, std::string* out) = 0;
  virtual bool write(const std::string& key, const std::string& value) = 0;
  virtual bool erase(const std::string& key) = 0;
};

/** Secret storage: Web adapter documents localStorage limits; Android uses
 * Android Keystore-backed encryption (never plaintext shared prefs). */
class ISecureStorage {
 public:
  virtual ~ISecureStorage() = default;
  virtual bool readSecret(const std::string& key, std::string* out) = 0;
  virtual bool writeSecret(const std::string& key, const std::string& value) = 0;
  virtual bool eraseSecret(const std::string& key) = 0;
};

/** Platform audio output; events use shared SFX/voice names from
 * shared/config/audio.json. */
class IAudioSink {
 public:
  virtual ~IAudioSink() = default;
  virtual void playSfx(const std::string& name, float volume, float pan) = 0;
  virtual void playVoice(const std::string& field) = 0;
  virtual void setMusicVolume(float volume) = 0;
  virtual void pause() = 0;
  virtual void resume() = 0;
};

}  // namespace ie
