// WebAssembly bridge for the shared C++ simulation/protocol core (`ie_core`).
// Build-time: compiled by tools/wasm-build.mjs with Emscripten; the Web app
// cannot include this on Android/server (they link ie_core directly).
#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ai.h"
#include "json.h"
#include "match.h"
#include "proto.h"
#include "sim.h"

namespace {

struct HostGuest {
  int id = 0;
  std::string pubkey;
  std::string name;
  std::string team;
  bool joined = false;
  bool needsRejoin = false;
  bool spawned = false;
  ie::SpaceShip* ship = nullptr;
  std::unique_ptr<ie::Command> savedIntelligence;
  ie::PlayerInput input;
  bool axisX = false;
  bool axisY = false;
  double lastInputMs = 0;
  bool inputNitro = false;
  ie::PlayerView view;
  std::deque<std::vector<uint8_t>> outbox;
};

ie::ModelTable gModels;
ie::LevelTable gLevels;
bool gTablesLoaded = false;
std::string gError;
std::map<std::string, std::string> gLevelTexts;

std::unique_ptr<ie::Game> gGame;
std::unique_ptr<ie::MatchStream> gStream;
ie::PlayerView gView;
ie::TickEvents gTickEvents;
uint32_t gSeed = 123456789u;
bool gResultSent = false;
float gConfiguredCountdownMs = 5000.0f;
bool gConfiguredAimbotEnabled = true;
float gConfiguredAimbotAngle = 0.7f;
float gConfiguredAimbotDistance = 192.0f;
float gConfiguredAimbotThreshold = 0.55f;
float gConfiguredAimbotAssist = 0.9f;
std::string gConfiguredHostTeam;

// Multi-client (browser-hosted room) state: guests share gGame/gStream with
// the local host view; every guest gets its own PlayerView + outbox.
std::map<int, HostGuest> gHostGuests;
int gNextGuestId = 1;
ie::PlayerHooks gHostHooks;
ie::TickEvents gHostTickEvents;
bool gHostResultSent = false;
std::map<int, std::vector<uint8_t>> gGuestPollBuffers;
std::string gHostDebugJson;

std::deque<std::vector<uint8_t>> gOutbox;
std::vector<uint8_t> gPollBuffer;
float gSnapshot[16] = {};
float gProbe[8] = {};

void setError(const std::string& msg) { gError = msg; }

void queueFrame(uint16_t type, const std::vector<uint8_t>& payload) {
  gOutbox.push_back(ie::proto::encodeFrame(type, payload.data(), payload.size(), false));
}

void queueError(const std::string& message) {
  ie::proto::Writer w;
  w.str(message);
  const std::vector<uint8_t> payload(w.data().begin(), w.data().end());
  queueFrame(ie::proto::Error, payload);
}

HostGuest* hostGuestForShip(ie::SpaceObject* ship) {
  if (!ship) return nullptr;
  for (auto& kv : gHostGuests) {
    if (kv.second.ship == ship) return &kv.second;
  }
  return nullptr;
}

void queueGuestFrame(HostGuest& g, uint16_t type, const std::vector<uint8_t>& payload) {
  g.outbox.push_back(ie::proto::encodeFrame(type, payload.data(), payload.size(), true));
}

void queueGuestError(HostGuest& g, const std::string& message) {
  ie::proto::Writer w;
  w.str(message);
  const std::vector<uint8_t> payload(w.data().begin(), w.data().end());
  queueGuestFrame(g, ie::proto::Error, payload);
}

void sendHostEvents() {
  if (!gStream) return;
  const std::vector<uint8_t> payload = gStream->events(gView, gTickEvents);
  if (!payload.empty()) queueFrame(ie::proto::Events, payload);
  gTickEvents = ie::TickEvents{};
}

void installHostHooks() {
  if (!gGame) return;
  gHostHooks = ie::PlayerHooks{};
  gHostHooks.shipSfx = [](ie::SpaceObject* ship, const std::string& name, float volume, float pan) {
    HostGuest* g = hostGuestForShip(ship);
    if (g) {
      g->view.sfx.push_back(ie::SfxEvent{name, volume, pan});
      return;
    }
    if (gGame && ship == gGame->selected) gView.sfx.push_back(ie::SfxEvent{name, volume, pan});
  };
  gHostHooks.shipNotification = [](ie::SpaceObject* ship, const std::string& field) {
    HostGuest* g = hostGuestForShip(ship);
    if (g) {
      g->view.voices.push_back(field);
      return;
    }
    if (gGame && (ship == gGame->selected || !gGame->selected)) gView.voices.push_back(field);
  };
  gHostHooks.explosionSfx = [](ie::SpaceObject* obj) {
    if (!gGame || !obj) return;
    auto emit = [&](ie::SpaceShip* viewer, ie::PlayerView* view, bool local) {
      if (viewer && static_cast<ie::SpaceObject*>(viewer) == obj) return;
      if (!viewer) {
        if (dynamic_cast<ie::Ark*>(obj)) {
          if (local) gView.sfx.push_back(ie::SfxEvent{"addonSound", 1.0f, 0.0f});
          else if (view) view->sfx.push_back(ie::SfxEvent{"addonSound", 1.0f, 0.0f});
        }
        return;
      }
      const ie::Vec3 v = ie::vsub(obj->pos, viewer->pos);
      const float dist = ie::vlen(v) == 0 ? 1.0f : ie::vlen(v);
      const float vol = ie::clampf(1.0f - dist / std::max(1.0f, gGame->playerDistance), 0.0f, 1.0f);
      if (vol <= 0) return;
      const float pan = ie::clampf(-8.0f * (viewer->side.x * v.x + viewer->side.y * v.y +
                                            viewer->side.z * v.z) / dist, -1.0f, 1.0f);
      const char* name = dynamic_cast<ie::Ark*>(obj) ? "addonSound"
                          : dist < gGame->playerDistance / 2 ? "closeExplosion"
                                                              : "farExplosion";
      if (local) gView.sfx.push_back(ie::SfxEvent{name, vol, pan});
      else if (view) view->sfx.push_back(ie::SfxEvent{name, vol, pan});
    };
    emit(gGame->selected, nullptr, true);
    for (auto& kv : gHostGuests) {
      HostGuest& g = kv.second;
      if (g.joined && g.ship) emit(g.ship, &g.view, false);
    }
  };
  gGame->hooks = &gHostHooks;
}

void moveHostToTeam(const std::string& teamName);

bool applySessionOptions(const std::string& levelKey, float countdownMs, float distance, bool axisX, bool axisY,
                         bool smartAI, bool aimbotEnabled, float aimbotAngle, float aimbotDistance,
                         float aimbotThreshold, float aimbotAssist) {
  const ie::Level* level = gLevels.get(levelKey);
  if (!level) {
    setError("unknown level: " + levelKey);
    return false;
  }
  gGame = std::make_unique<ie::Game>(&gModels, gSeed);
  gGame->playerDistance = distance;
  gGame->axisX = axisX;
  gGame->axisY = axisY;
  gGame->smartAI = smartAI;
  gGame->aimbotEnabled = aimbotEnabled;
  gGame->aimbotAngle = aimbotAngle;
  gGame->aimbotDistance = aimbotDistance;
  gGame->aimbotThreshold = aimbotThreshold;
  gGame->aimbotAssist = aimbotAssist;
  if (!gGame->create(*level)) {
    gGame.reset();
    setError("cannot create level: " + levelKey);
    return false;
  }
  if (!gConfiguredHostTeam.empty()) moveHostToTeam(gConfiguredHostTeam);
  gGame->startCountdownMs = countdownMs;
  gStream = std::make_unique<ie::MatchStream>(*gGame, &gModels);
  gView = ie::PlayerView{};
  gStream->bindPlayer(gView, gGame->selected);
  gTickEvents = ie::TickEvents{};
  gHostTickEvents = ie::TickEvents{};
  gHostGuests.clear();
  gNextGuestId = 1;
  gHostResultSent = false;
  gGuestPollBuffers.clear();
  gResultSent = false;
  gOutbox.clear();
  installHostHooks();
  return true;
}

void hostReleaseShip(HostGuest& g) {
  ie::SpaceShip* ship = g.ship;
  if (!ship) return;
  ship->intelligence.reset();
  if (!g.spawned && g.savedIntelligence) {
    ship->intelligence = std::move(g.savedIntelligence);
    ship->isPlayer = false;
  } else if (g.spawned) {
    if (ship->team) {
      auto& objs = ship->team->objects;
      objs.erase(std::remove(objs.begin(), objs.end(), ship), objs.end());
    }
    if (gGame) gGame->map.removeObject(ship);
  }
  g.ship = nullptr;
  g.savedIntelligence.reset();
  g.view.ship = nullptr;
}

void hostReleaseAllGuests() {
  for (auto& kv : gHostGuests) hostReleaseShip(kv.second);
  gHostGuests.clear();
  gGuestPollBuffers.clear();
}

void hostSendBaseline(HostGuest& g) {
  if (!gStream || !g.ship) return;
  gStream->bindPlayer(g.view, g.ship);
  queueGuestFrame(g, ie::proto::Scene, gStream->scene(g.view));
  queueGuestFrame(g, ie::proto::Snapshot, gStream->snapshot(g.view));
  ie::TickEvents empty;
  const std::vector<uint8_t> ev = gStream->events(g.view, empty);
  if (!ev.empty()) queueGuestFrame(g, ie::proto::Events, ev);
  queueGuestFrame(g, ie::proto::Hud, gStream->hud(g.view));
}

void hostHandleJoin(HostGuest& g, ie::proto::Reader& r, double nowMs) {
  if (!gGame || !gStream) return;
  if (g.joined) {
    if (!g.needsRejoin) {
      queueGuestError(g, "already joined");
      return;
    }
    g.needsRejoin = false;
    g.input = ie::PlayerInput{};
    g.inputNitro = false;
    g.lastInputMs = nowMs;
    if (g.ship) {
      hostSendBaseline(g);
      return;
    }
    g.joined = false;
  }
  std::string levelKey;
  uint8_t flags = 0;
  float distance = 0;
  uint8_t axisX = 0;
  uint8_t axisY = 0;
  try {
    levelKey = r.str();
    flags = r.u8();
    distance = r.f32();
    axisX = r.u8();
    axisY = r.u8();
  } catch (...) {
    queueGuestError(g, "bad Join frame");
    return;
  }
  (void)flags; (void)distance;
  if (!levelKey.empty() && levelKey != gGame->levelKey) {
    queueGuestError(g, "room is playing " + gGame->levelKey);
    return;
  }
  std::string teamName = g.team;
  if (teamName.empty()) teamName = "team1";
  ie::Team* team = gGame->team(teamName);
  if (!team) team = gGame->team("team1");
  if (!team && gGame->selected) team = gGame->selected->team;
  if (!team && !gGame->teams.empty()) team = gGame->teams.begin()->second.get();
  if (!team) {
    queueGuestError(g, "no team available");
    return;
  }
  g.axisX = axisX != 0;
  g.axisY = axisY != 0;
  std::vector<ie::SpaceShip*> taken;
  for (auto& kv : gHostGuests) {
    if (kv.second.ship) taken.push_back(kv.second.ship);
  }
  auto isTaken = [&](ie::SpaceShip* s) {
    return std::find(taken.begin(), taken.end(), s) != taken.end();
  };
  ie::SpaceShip* ship = nullptr;
  for (ie::SpaceObject* obj : team->objects) {
    auto* cand = dynamic_cast<ie::SpaceShip*>(obj);
    if (!cand || !cand->active || cand->isPlayer || cand == gGame->selected || isTaken(cand)) continue;
    if (!cand->intelligence) continue;
    g.savedIntelligence = std::move(cand->intelligence);
    cand->intelligence = ie::makeHILocal(*gGame, cand, &g.input, g.axisX, g.axisY);
    cand->isPlayer = true;
    ship = cand;
    g.spawned = false;
    break;
  }
  if (!ship) {
    ie::SpaceShip* host = gGame->selected;
    if (!host) {
      queueGuestError(g, "no ship available");
      return;
    }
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
    auto* created = gGame->own(new ie::SpaceShip(host->physics, *gGame, team, pos, host->model,
                                                std::move(life), host->shieldModel));
    created->rot = host->rot;
    created->isPlayer = true;
    created->intelligence = ie::makeHILocal(*gGame, created, &g.input, g.axisX, g.axisY);
    created->update();
    ship = created;
    g.spawned = true;
  }
  if (!ship) {
    queueGuestError(g, "no ship available");
    return;
  }
  g.ship = ship;
  g.joined = true;
  g.lastInputMs = nowMs;
  g.inputNitro = false;
  hostSendBaseline(g);
}

void hostGuestMessage(HostGuest& g, const uint8_t* data, size_t len, double nowMs, int* status) {
  ie::proto::DecodedFrame frame;
  try {
    frame = ie::proto::decodeFrame(data, len);
  } catch (const std::exception& e) {
    queueGuestError(g, std::string("bad frame: ") + e.what());
    if (status) *status = 0;
    return;
  }
  ie::proto::Reader r(frame.payload.data(), frame.payload.size());
  try {
    switch (frame.type) {
      case ie::proto::Join:
        hostHandleJoin(g, r, nowMs);
        break;
      case ie::proto::Input: {
        if (!g.joined) break;
        g.input.stickX = r.f32();
        g.input.stickY = r.f32();
        g.input.throttle = r.f32();
        const uint8_t bits = r.u8();
        g.input.fire = (bits & 0x01) != 0;
        g.input.homing = (bits & 0x02) != 0;
        g.input.nitro = (bits & 0x04) != 0;
        g.inputNitro = g.input.nitro;
        g.lastInputMs = nowMs;
        break;
      }
      case ie::proto::Ping: {
        const uint32_t echo = r.u32();
        ie::proto::Writer w;
        w.u32(echo);
        w.u32(static_cast<uint32_t>(nowMs));
        const std::vector<uint8_t> payload(w.data().begin(), w.data().end());
        queueGuestFrame(g, ie::proto::Pong, payload);
        break;
      }
      case ie::proto::Leave:
        hostReleaseShip(g);
        g.joined = false;
        break;
      default:
        break;
    }
  } catch (const std::exception& e) {
    queueGuestError(g, e.what());
    if (status) *status = 0;
  }
}

void moveHostToTeam(const std::string& teamName) {
  if (!gGame || !gGame->selected) return;
  ie::Team* team = gGame->team(teamName);
  ie::SpaceShip* ship = gGame->selected;
  if (!team || !ship->team || team == ship->team) return;
  auto& oldObjs = ship->team->objects;
  oldObjs.erase(std::remove(oldObjs.begin(), oldObjs.end(), ship), oldObjs.end());
  ship->team = team;
  team->objects.push_back(ship);
  if (team->base) {
    ie::Base* base = team->base;
    const float radius = base->sradius * 4;
    std::vector<ie::SpaceShip*> others;
    for (ie::SpaceObject* o : team->objects) {
      auto* s = dynamic_cast<ie::SpaceShip*>(o);
      if (s && s->active && s != ship) others.push_back(s);
    }
    const int count = static_cast<int>(others.size()) + 1;
    ie::Vec3 best = base->pos;
    float bestNearest = -1;
    const float golden = 2.39996322972865332223f;
    for (int i = 0; i < count; i++) {
      const float y = 1.0f - ((static_cast<float>(i) + 0.5f) * 2.0f) / static_cast<float>(count);
      const float ring = std::sqrt(std::max(0.0f, 1.0f - y * y));
      const float angle = static_cast<float>(i) * golden;
      ie::Vec3 p = ie::vadd(base->pos, ie::v3(std::cos(angle) * ring * radius, y * radius,
                                             std::sin(angle) * ring * radius));
      float nearest = 1e30f;
      for (ie::SpaceShip* s : others) nearest = std::min(nearest, ie::vlen(ie::vsub(s->pos, p)));
      if (nearest > bestNearest) {
        bestNearest = nearest;
        best = p;
      }
    }
    ship->pos = best;
    ship->vel = ie::Vec3{};
    ship->markPrev();
    ship->update();
    gGame->map.refreshObject(ship);
  }
}

void tickSession(double nowMs) {
  if (!gGame || !gStream) return;
  if (!gView.sceneSent) {
    queueFrame(ie::proto::Scene, gStream->scene(gView));
    queueFrame(ie::proto::Snapshot, gStream->snapshot(gView));
    gStream->drainEvents(&gTickEvents);
    sendHostEvents();
    queueFrame(ie::proto::Hud, gStream->hud(gView));
    gStream->advanceTick();
    return;
  }
  // Hosted rooms: idle guest input release + held nitro before the step.
  for (auto& kv : gHostGuests) {
    HostGuest& g = kv.second;
    if (!g.joined || !g.ship) continue;
    if (g.lastInputMs > 0 && nowMs - g.lastInputMs > 1200.0) g.input = ie::PlayerInput{};
    if (g.inputNitro && g.ship->active) g.ship->launchNitro(1000.0f / 30.0f);
  }
  gGame->update(1000.0f / 30.0f);
  gStream->drainEvents(&gHostTickEvents);
  // Local host view frames.
  queueFrame(ie::proto::Snapshot, gStream->snapshot(gView));
  {
    const std::vector<uint8_t> ev = gStream->events(gView, gHostTickEvents);
    if (!ev.empty()) queueFrame(ie::proto::Events, ev);
  }
  queueFrame(ie::proto::Hud, gStream->hud(gView));
  // Guest views.
  for (auto& kv : gHostGuests) {
    HostGuest& g = kv.second;
    if (!g.joined) continue;
    queueGuestFrame(g, ie::proto::Snapshot, gStream->snapshot(g.view));
    {
      const std::vector<uint8_t> ev = gStream->events(g.view, gHostTickEvents);
      if (!ev.empty()) queueGuestFrame(g, ie::proto::Events, ev);
    }
    queueGuestFrame(g, ie::proto::Hud, gStream->hud(g.view));
  }
  gHostTickEvents = ie::TickEvents{};
  if (gGame->finished && !gResultSent) {
    queueFrame(ie::proto::Result, gStream->result());
    gResultSent = true;
  }
  if (gGame->finished && !gHostResultSent) {
    const std::vector<uint8_t> res = gStream->result();
    for (auto& kv : gHostGuests) {
      if (kv.second.joined) queueGuestFrame(kv.second, ie::proto::Result, res);
    }
    gHostResultSent = true;
  }
  gStream->advanceTick();
}

bool handleMessage(const uint8_t* data, size_t len, double nowMs) {
  ie::proto::DecodedFrame frame;
  try {
    frame = ie::proto::decodeFrame(data, len);
  } catch (const std::exception& e) {
    const std::string msg = std::string("bad frame: ") + e.what();
    setError(msg);
    queueError(msg);
    return false;
  }
  ie::proto::Reader r(frame.payload.data(), frame.payload.size());
  try {
    switch (frame.type) {
      case ie::proto::Join: {
        if (gGame) {
          const std::string msg = "already joined";
          setError(msg);
          queueError(msg);
          return false;
        }
        const std::string levelKey = r.str();
        const uint8_t flags = r.u8();
        const float distance = r.f32();
        const bool axisX = r.u8() != 0;
        const bool axisY = r.u8() != 0;
        if (!applySessionOptions(levelKey, gConfiguredCountdownMs, distance, axisX, axisY,
                                 (flags & ie::proto::JOIN_SMART_AI) != 0, gConfiguredAimbotEnabled,
                                 gConfiguredAimbotAngle,
                                 gConfiguredAimbotDistance > 0 ? gConfiguredAimbotDistance : distance,
                                 gConfiguredAimbotThreshold, gConfiguredAimbotAssist)) {
          queueError(gError);
          return false;
        }
        return true;
      }
      case ie::proto::Input: {
        if (!gGame) return true;
        gGame->input.stickX = r.f32();
        gGame->input.stickY = r.f32();
        gGame->input.throttle = r.f32();
        const uint8_t bits = r.u8();
        gGame->input.fire = (bits & 0x01) != 0;
        gGame->input.homing = (bits & 0x02) != 0;
        gGame->input.nitro = (bits & 0x04) != 0;
        return true;
      }
      case ie::proto::Ping: {
        const uint32_t id = r.u32();
        ie::proto::Writer w;
        w.u32(id);
        w.u32(static_cast<uint32_t>(nowMs));
        queueFrame(ie::proto::Pong, std::vector<uint8_t>(w.data().begin(), w.data().end()));
        return true;
      }
      case ie::proto::Leave:
        gHostGuests.clear();
        gGuestPollBuffers.clear();
        gGame.reset();
        gStream.reset();
        gView = ie::PlayerView{};
        return true;
      default:
        return true;
    }
  } catch (const std::exception& e) {
    setError(e.what());
    queueError(e.what());
    return false;
  }
}

}  // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE const char* ie_wasm_last_error() { return gError.c_str(); }

EMSCRIPTEN_KEEPALIVE int ie_wasm_init(const char* simJson, const char* levelBundleJson) {
  gError.clear();
  gModels = ie::ModelTable{};
  gLevels = ie::LevelTable{};
  gLevelTexts.clear();
  gGame.reset();
  gStream.reset();
  gHostGuests.clear();
  gGuestPollBuffers.clear();
  gOutbox.clear();
  gResultSent = false;
  gHostResultSent = false;
  std::string err;
  if (!gModels.loadFromText(simJson ? simJson : "", &err)) {
    setError("models: " + err);
    return 0;
  }
  ie::Json bundle;
  try {
    bundle = ie::Json::parse(levelBundleJson ? levelBundleJson : "{}");
  } catch (const std::exception& e) {
    setError(std::string("levels bundle: ") + e.what());
    return 0;
  }
  for (const auto& kv : bundle.fields()) {
    if (!kv.second.isString()) continue;
    gLevelTexts[kv.first] = kv.second.asString();
  }
  if (!gLevels.loadFromReader([&](const std::string& file, std::string* out) {
        auto it = gLevelTexts.find(file);
        if (it == gLevelTexts.end()) return false;
        *out = it->second;
        return true;
      }, &err)) {
    setError("levels: " + err);
    return 0;
  }
  gTablesLoaded = true;
  return 1;
}

/** Replace a level (e.g. the briefing-roster effective level from agents.applyRoster). */
EMSCRIPTEN_KEEPALIVE int ie_wasm_set_level_override(const char* levelKey, const char* levelJson) {
  if (!gTablesLoaded) { setError("wasm tables not loaded"); return 0; }
  gError.clear();
  std::string err;
  if (!gLevels.put(levelKey ? levelKey : "", "", levelJson ? levelJson : "{}", &err)) {
    setError("level override: " + err);
    return 0;
  }
  return 1;
}

/** Presentation team colors (host colour prefs before guests join). */
EMSCRIPTEN_KEEPALIVE void ie_wasm_set_team_color(const char* teamName, float r, float g, float b) {
  if (!gGame || !teamName) return;
  ie::Team* team = gGame->team(teamName);
  if (!team) return;
  team->color = ie::v3(r, g, b);
}

/** Create a game for direct simulation API (no wire framing). */
EMSCRIPTEN_KEEPALIVE int ie_wasm_game_create(const char* levelKey, uint32_t seed, float countdownMs,
                                            float distance, int axisX, int axisY, int smartAI) {
  if (!gTablesLoaded) { setError("wasm tables not loaded"); return 0; }
  gError.clear();
  gSeed = seed;
  gStream.reset();
  gOutbox.clear();
  applySessionOptions(levelKey ? levelKey : "", countdownMs, distance, axisX != 0, axisY != 0, smartAI != 0,
                      true, 0.7f, distance, 0.55f, 0.9f);
  return gGame ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE void ie_wasm_set_input(float stickX, float stickY, float throttle, int fire, int homing,
                                             int nitro) {
  if (!gGame) return;
  gGame->input.stickX = stickX;
  gGame->input.stickY = stickY;
  gGame->input.throttle = throttle;
  gGame->input.fire = fire != 0;
  gGame->input.homing = homing != 0;
  gGame->input.nitro = nitro != 0;
}

EMSCRIPTEN_KEEPALIVE void ie_wasm_step(float dtMs) {
  if (gGame) gGame->update(dtMs);
}

/** Selected ship snapshot: pos[3], vel[3], rot[4], team1.timeMs, pathRemaining, objects, finished,
 *  resultSet, resultWon = 16 floats. */
EMSCRIPTEN_KEEPALIVE const float* ie_wasm_selected_snapshot() {
  if (!gGame || !gGame->selected) return nullptr;
  ie::SpaceShip* s = gGame->selected;
  gSnapshot[0] = s->pos.x; gSnapshot[1] = s->pos.y; gSnapshot[2] = s->pos.z;
  gSnapshot[3] = s->vel.x; gSnapshot[4] = s->vel.y; gSnapshot[5] = s->vel.z;
  gSnapshot[6] = s->rot.x; gSnapshot[7] = s->rot.y; gSnapshot[8] = s->rot.z; gSnapshot[9] = s->rot.w;
  const ie::Team* t1 = gGame->team("team1");
  gSnapshot[10] = t1 ? t1->timeMs : 0.0f;
  gSnapshot[11] = static_cast<float>(gGame->map.path.size());
  gSnapshot[12] = static_cast<float>(gGame->objects.size());
  gSnapshot[13] = gGame->finished ? 1.0f : 0.0f;
  gSnapshot[14] = gGame->resultSet ? 1.0f : 0.0f;
  gSnapshot[15] = gGame->resultWon ? 1.0f : 0.0f;
  return gSnapshot;
}

/** Named probe snapshot: pos[3], rot[4] = 7 floats; null when missing. */
EMSCRIPTEN_KEEPALIVE const float* ie_wasm_probe_snapshot(const char* name) {
  if (!gGame) return nullptr;
  ie::SpaceObject* o = gGame->object(name ? name : "");
  if (!o) return nullptr;
  gProbe[0] = o->pos.x; gProbe[1] = o->pos.y; gProbe[2] = o->pos.z;
  gProbe[3] = o->rot.x; gProbe[4] = o->rot.y; gProbe[5] = o->rot.z; gProbe[6] = o->rot.w;
  return gProbe;
}

/** Begin a authoritative local session (Join creates the game). */
EMSCRIPTEN_KEEPALIVE void ie_wasm_session_reset(uint32_t seed) {
  gGame.reset();
  gStream.reset();
  gView = ie::PlayerView{};
  gTickEvents = ie::TickEvents{};
  gHostTickEvents = ie::TickEvents{};
  gHostGuests.clear();
  gGuestPollBuffers.clear();
  gOutbox.clear();
  gPollBuffer.clear();
  gResultSent = false;
  gHostResultSent = false;
  gSeed = seed;
  gError.clear();
}

EMSCRIPTEN_KEEPALIVE void ie_wasm_session_configure_team(const char* team) {
  gConfiguredHostTeam = team ? team : "";
}

EMSCRIPTEN_KEEPALIVE void ie_wasm_session_configure(uint32_t seed, float countdownMs, int aimbotEnabled,
                                                     float aimbotAngle, float aimbotDistance,
                                                     float aimbotThreshold, float aimbotAssist) {
  gSeed = seed;
  gConfiguredCountdownMs = countdownMs;
  gConfiguredAimbotEnabled = aimbotEnabled != 0;
  gConfiguredAimbotAngle = aimbotAngle;
  gConfiguredAimbotDistance = aimbotDistance;
  gConfiguredAimbotThreshold = aimbotThreshold;
  gConfiguredAimbotAssist = aimbotAssist;
}

EMSCRIPTEN_KEEPALIVE int ie_wasm_session_joined() { return gGame && gStream ? 1 : 0; }

EMSCRIPTEN_KEEPALIVE int ie_wasm_session_message(const uint8_t* data, int len, double nowMs) {
  if (!data || len <= 0) return 0;
  return handleMessage(data, static_cast<size_t>(len), nowMs) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE void ie_wasm_session_tick(double nowMs) { tickSession(nowMs); }

/** Pop the next queued outbound host wire frame. Returns pointer valid until next poll; sets *len. */
EMSCRIPTEN_KEEPALIVE const uint8_t* ie_wasm_poll_frame(int* outLen) {
  if (gOutbox.empty()) {
    if (outLen) *outLen = 0;
    return nullptr;
  }
  gPollBuffer = std::move(gOutbox.front());
  gOutbox.pop_front();
  if (outLen) *outLen = static_cast<int>(gPollBuffer.size());
  return gPollBuffer.data();
}

// ---------------------------------------------------------------- WASM host
EMSCRIPTEN_KEEPALIVE int ie_wasm_host_add_guest(const char* pubkey, const char* name, const char* team) {
  if (!gGame) return 0;
  const int id = gNextGuestId++;
  HostGuest g;
  g.id = id;
  g.pubkey = pubkey ? pubkey : "";
  g.name = name ? name : "";
  g.team = team ? team : "";
  gHostGuests.emplace(id, std::move(g));
  return id;
}

EMSCRIPTEN_KEEPALIVE void ie_wasm_host_remove_guest(int id) {
  auto it = gHostGuests.find(id);
  if (it == gHostGuests.end()) return;
  hostReleaseShip(it->second);
  gHostGuests.erase(it);
  gGuestPollBuffers.erase(id);
}

EMSCRIPTEN_KEEPALIVE void ie_wasm_host_set_guest_team(int id, const char* team) {
  auto it = gHostGuests.find(id);
  if (it == gHostGuests.end() || it->second.joined) return;
  it->second.team = team ? team : "";
}

EMSCRIPTEN_KEEPALIVE void ie_wasm_host_set_host_team(const char* team) {
  if (team) moveHostToTeam(team);
}

EMSCRIPTEN_KEEPALIVE void ie_wasm_host_suspend_guest(int id) {
  auto it = gHostGuests.find(id);
  if (it == gHostGuests.end()) return;
  it->second.needsRejoin = true;
  it->second.input = ie::PlayerInput{};
  it->second.inputNitro = false;
}

EMSCRIPTEN_KEEPALIVE void ie_wasm_host_reattach_guest(int id) {
  auto it = gHostGuests.find(id);
  if (it == gHostGuests.end()) return;
  it->second.needsRejoin = true;
  it->second.input = ie::PlayerInput{};
  it->second.inputNitro = false;
  it->second.lastInputMs = 0;
}

EMSCRIPTEN_KEEPALIVE int ie_wasm_host_guest_frame(int id, const uint8_t* data, int len, double nowMs) {
  if (!data || len <= 0) return 0;
  auto it = gHostGuests.find(id);
  if (it == gHostGuests.end()) return 0;
  int status = 1;
  hostGuestMessage(it->second, data, static_cast<size_t>(len), nowMs, &status);
  return status;
}

EMSCRIPTEN_KEEPALIVE const uint8_t* ie_wasm_host_poll_guest_frame(int id, int* outLen) {
  auto it = gHostGuests.find(id);
  if (it == gHostGuests.end() || it->second.outbox.empty()) {
    if (outLen) *outLen = 0;
    return nullptr;
  }
  auto& buf = gGuestPollBuffers[id];
  buf = std::move(it->second.outbox.front());
  it->second.outbox.pop_front();
  if (outLen) *outLen = static_cast<int>(buf.size());
  return buf.data();
}

EMSCRIPTEN_KEEPALIVE int ie_wasm_host_guest_count() { return static_cast<int>(gHostGuests.size()); }

EMSCRIPTEN_KEEPALIVE int ie_wasm_host_finished() { return gGame && gGame->finished ? 1 : 0; }

EMSCRIPTEN_KEEPALIVE const char* ie_wasm_host_debug_json(double nowMs) {
  std::vector<ie::Json> arr;
  for (auto& kv : gHostGuests) {
    HostGuest& g = kv.second;
    ie::Json o = ie::Json::object();
    o.set("id", ie::Json(static_cast<double>(g.id)));
    o.set("name", ie::Json(g.name));
    o.set("joined", ie::Json(g.joined));
    o.set("shipId", ie::Json(static_cast<double>(g.view.shipId)));
    o.set("throttle", ie::Json(static_cast<double>(g.input.throttle)));
    o.set("stickX", ie::Json(static_cast<double>(g.input.stickX)));
    o.set("stickY", ie::Json(static_cast<double>(g.input.stickY)));
    o.set("fire", ie::Json(g.input.fire));
    o.set("active", ie::Json(g.ship ? g.ship->active : false));
    o.set("speed", ie::Json(g.ship ? static_cast<double>(std::hypot(g.ship->vel.x, g.ship->vel.y, g.ship->vel.z)) : 0.0));
    std::vector<ie::Json> pos;
    pos.emplace_back(static_cast<double>(g.ship ? g.ship->pos.x : 0.0f));
    pos.emplace_back(static_cast<double>(g.ship ? g.ship->pos.y : 0.0f));
    pos.emplace_back(static_cast<double>(g.ship ? g.ship->pos.z : 0.0f));
    o.set("pos", ie::Json(std::move(pos)));
    o.set("sinceInput", ie::Json(g.lastInputMs > 0 ? std::max(0.0, nowMs - g.lastInputMs) : 0.0));
    arr.push_back(std::move(o));
  }
  gHostDebugJson = ie::Json(std::move(arr)).dump();
  return gHostDebugJson.c_str();
}

}  // extern "C"
