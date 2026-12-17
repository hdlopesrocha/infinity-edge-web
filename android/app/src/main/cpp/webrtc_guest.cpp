// JNI bridge to libdatachannel + mbedTLS for native WebRTC multiplayer.
//
// libdatachannel callbacks run on its own threads, so they are serialized as
// JSON events into a queue polled by Kotlin (no JNI calls from RTC threads).
// Each peer handle is independent, which lets the same bridge serve both guest
// join (host-offered browser rooms) and native hosting (one peer per guest).
#include <jni.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "rtc/rtc.hpp"

namespace {

struct PeerEntry {
  std::shared_ptr<rtc::PeerConnection> pc;
  std::shared_ptr<rtc::DataChannel> dc;
  bool closed = false;
};

std::mutex gMutex;
std::map<jlong, std::shared_ptr<PeerEntry>> gPeers;
std::deque<std::string> gEvents;
jlong gNextPeer = 1;

std::string jsonEscape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 16);
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          static const char kHex[] = "0123456789abcdef";
          out += "\\u00";
          out.push_back(kHex[(c >> 4) & 0xf]);
          out.push_back(kHex[c & 0xf]);
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  return out;
}

std::string base64Encode(const uint8_t* data, size_t len) {
  static const char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  size_t i = 0;
  while (i + 3 <= len) {
    const uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                       (static_cast<uint32_t>(data[i + 1]) << 8) | data[i + 2];
    out.push_back(kTable[(v >> 18) & 63]);
    out.push_back(kTable[(v >> 12) & 63]);
    out.push_back(kTable[(v >> 6) & 63]);
    out.push_back(kTable[v & 63]);
    i += 3;
  }
  if (i < len) {
    const uint32_t v = static_cast<uint32_t>(data[i]) << 16;
    const bool two = i + 1 < len;
    const uint32_t vv = two ? (v | (static_cast<uint32_t>(data[i + 1]) << 8)) : v;
    out.push_back(kTable[(vv >> 18) & 63]);
    out.push_back(kTable[(vv >> 12) & 63]);
    out.push_back(two ? kTable[(vv >> 6) & 63] : '=');
    out.push_back('=');
  }
  return out;
}

std::string makeEvent(jlong id, const char* type, const std::string& extraJson = "") {
  std::ostringstream os;
  os << "{\"id\":" << id << ",\"type\":\"" << type << "\"";
  if (!extraJson.empty()) os << "," << extraJson;
  os << "}";
  return os.str();
}

void queueEvent(const std::string& evt) {
  std::lock_guard<std::mutex> lock(gMutex);
  gEvents.push_back(evt);
  if (gEvents.size() > 512) gEvents.pop_front();
}

void queueError(jlong id, const std::string& message) {
  queueEvent(makeEvent(id, "error", "\"message\":\"" + jsonEscape(message) + "\""));
}

const char* stateName(rtc::PeerConnection::State s) {
  switch (s) {
    case rtc::PeerConnection::State::New: return "new";
    case rtc::PeerConnection::State::Connecting: return "connecting";
    case rtc::PeerConnection::State::Connected: return "connected";
    case rtc::PeerConnection::State::Disconnected: return "disconnected";
    case rtc::PeerConnection::State::Failed: return "failed";
    case rtc::PeerConnection::State::Closed: return "closed";
    default: return "unknown";
  }
}

void attachChannel(jlong id, const std::shared_ptr<rtc::DataChannel>& channel) {
  if (!channel) return;
  const std::string label = channel->label();
  queueEvent(makeEvent(id, "dataChannel", "\"label\":\"" + jsonEscape(label) + "\""));
  channel->onOpen([id, label]() {
    queueEvent(makeEvent(id, "open", "\"label\":\"" + jsonEscape(label) + "\""));
  });
  channel->onClosed([id, label]() {
    queueEvent(makeEvent(id, "closed", "\"label\":\"" + jsonEscape(label) + "\""));
  });
  channel->onError([id, label](const std::string& err) {
    queueEvent(makeEvent(id, "channelError",
                         "\"label\":\"" + jsonEscape(label) + "\",\"message\":\"" +
                             jsonEscape(err) + "\""));
  });
  auto emitMessage = [id](const uint8_t* data, size_t len, bool binary) {
    queueEvent(makeEvent(id, "message",
                         std::string("\"binary\":") + (binary ? "true" : "false") +
                             ",\"data\":\"" + base64Encode(data, len) + "\""));
  };
  channel->onMessage([emitMessage](rtc::message_variant data) {
    if (std::holds_alternative<rtc::binary>(data)) {
      const auto& b = std::get<rtc::binary>(data);
      emitMessage(reinterpret_cast<const uint8_t*>(b.data()), b.size(), true);
    } else {
      const auto& s = std::get<std::string>(data);
      emitMessage(reinterpret_cast<const uint8_t*>(s.data()), s.size(), false);
    }
  });
}

std::shared_ptr<PeerEntry> getPeer(jlong id) {
  std::lock_guard<std::mutex> lock(gMutex);
  auto it = gPeers.find(id);
  return it == gPeers.end() ? nullptr : it->second;
}

std::string jstr(JNIEnv* env, jstring s) {
  if (!s) return {};
  const char* p = env->GetStringUTFChars(s, nullptr);
  std::string out = p ? p : "";
  if (p) env->ReleaseStringUTFChars(s, p);
  return out;
}

}  // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_infinityedge_game_WebRtcNative_nativeVersion(JNIEnv* env, jobject) {
  static const std::string kVersion = []() {
    std::ostringstream os;
    os << "libdatachannel " << RTC_VERSION << " / mbedTLS";
    return os.str();
  }();
  return env->NewStringUTF(kVersion.c_str());
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_infinityedge_game_WebRtcNative_nativeCreatePeer(JNIEnv* env, jobject, jstring iceCsv) {
  try {
    static std::once_flag initFlag;
    std::call_once(initFlag, []() { rtc::InitLogger(rtc::LogLevel::Warning); });
    rtc::Configuration config;
    const std::string servers = jstr(env, iceCsv);
    size_t start = 0;
    while (start <= servers.size()) {
      const size_t comma = servers.find(',', start);
      const std::string item = servers.substr(
          start, comma == std::string::npos ? std::string::npos : comma - start);
      if (!item.empty()) config.iceServers.emplace_back(item);
      if (comma == std::string::npos) break;
      start = comma + 1;
    }
    auto entry = std::make_shared<PeerEntry>();
    entry->pc = std::make_shared<rtc::PeerConnection>(config);
    jlong id = 0;
    {
      std::lock_guard<std::mutex> lock(gMutex);
      id = gNextPeer++;
      gPeers[id] = entry;
    }
    auto pc = entry->pc;
    pc->onLocalDescription([id](rtc::Description description) {
      const std::string sdp = std::string(description);
      queueEvent(makeEvent(id, "localDescription",
                           "\"descriptionType\":\"" +
                               jsonEscape(std::string(description.typeString())) +
                               "\",\"sdp\":\"" + jsonEscape(sdp) + "\""));
    });
    pc->onLocalCandidate([id](rtc::Candidate candidate) {
      std::string mid;
      try { mid = candidate.mid(); } catch (...) {}
      queueEvent(makeEvent(id, "localCandidate",
                           "\"candidate\":\"" + jsonEscape(candidate.candidate()) +
                               "\",\"mid\":\"" + jsonEscape(mid) + "\""));
    });
    pc->onStateChange([id](rtc::PeerConnection::State state) {
      queueEvent(makeEvent(id, "state", "\"state\":\"" +
                                              std::string(stateName(state)) + "\""));
    });
    pc->onGatheringStateChange([id](rtc::PeerConnection::GatheringState state) {
      const char* name = state == rtc::PeerConnection::GatheringState::Complete
                             ? "complete"
                             : state == rtc::PeerConnection::GatheringState::InProgress
                                   ? "inProgress"
                                   : "new";
      queueEvent(makeEvent(id, "gathering", "\"state\":\"" + std::string(name) + "\""));
    });
    pc->onDataChannel([id](std::shared_ptr<rtc::DataChannel> channel) {
      std::shared_ptr<PeerEntry> e;
      {
        std::lock_guard<std::mutex> lock(gMutex);
        auto it = gPeers.find(id);
        if (it != gPeers.end()) {
          e = it->second;
          e->dc = channel;
        }
      }
      attachChannel(id, channel);
    });
    return id;
  } catch (const std::exception& ex) {
    queueError(0, ex.what());
    return 0;
  }
}

extern "C" JNIEXPORT void JNICALL
Java_com_infinityedge_game_WebRtcNative_nativeClosePeer(JNIEnv*, jobject, jlong id) {
  std::shared_ptr<PeerEntry> entry;
  {
    std::lock_guard<std::mutex> lock(gMutex);
    auto it = gPeers.find(id);
    if (it == gPeers.end()) return;
    entry = it->second;
    gPeers.erase(it);
  }
  if (entry->closed) return;
  entry->closed = true;
  try {
    if (entry->dc) entry->dc->close();
  } catch (...) {}
  try {
    if (entry->pc) entry->pc->close();
  } catch (...) {}
  queueEvent(makeEvent(id, "closed", "\"label\":\"peer\""));
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_infinityedge_game_WebRtcNative_nativeSetRemoteDescription(
    JNIEnv* env, jobject, jlong id, jstring type, jstring sdp) {
  auto entry = getPeer(id);
  if (!entry || !entry->pc) return JNI_FALSE;
  try {
    const std::string t = jstr(env, type);
    const std::string body = jstr(env, sdp);
    entry->pc->setRemoteDescription(rtc::Description(body, t));
    return JNI_TRUE;
  } catch (const std::exception& ex) {
    queueError(id, ex.what());
    return JNI_FALSE;
  }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_infinityedge_game_WebRtcNative_nativeAddRemoteCandidate(
    JNIEnv* env, jobject, jlong id, jstring candidate, jstring mid) {
  auto entry = getPeer(id);
  if (!entry || !entry->pc) return JNI_FALSE;
  try {
    std::string cand = jstr(env, candidate);
    if (cand.empty()) return JNI_FALSE;
    const std::string m = jstr(env, mid);
    entry->pc->addRemoteCandidate(m.empty() ? rtc::Candidate(cand) : rtc::Candidate(cand, m));
    return JNI_TRUE;
  } catch (const std::exception& ex) {
    // A bad/late candidate must not kill the call.
    queueError(id, ex.what());
    return JNI_FALSE;
  }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_infinityedge_game_WebRtcNative_nativeCreateDataChannel(
    JNIEnv* env, jobject, jlong id, jstring label) {
  auto entry = getPeer(id);
  if (!entry || !entry->pc) return JNI_FALSE;
  try {
    auto channel = entry->pc->createDataChannel(jstr(env, label));
    {
      std::lock_guard<std::mutex> lock(gMutex);
      entry->dc = channel;
    }
    attachChannel(id, channel);
    return JNI_TRUE;
  } catch (const std::exception& ex) {
    queueError(id, ex.what());
    return JNI_FALSE;
  }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_infinityedge_game_WebRtcNative_nativeSend(
    JNIEnv* env, jobject, jlong id, jbyteArray data) {
  auto entry = getPeer(id);
  if (!entry || !entry->dc || !data) return JNI_FALSE;
  const jsize len = env->GetArrayLength(data);
  if (len <= 0) return JNI_FALSE;
  std::vector<uint8_t> bytes(static_cast<size_t>(len));
  env->GetByteArrayRegion(data, 0, len, reinterpret_cast<jbyte*>(bytes.data()));
  try {
    if (!entry->dc->isOpen()) return JNI_FALSE;
    return entry->dc->send(reinterpret_cast<const rtc::byte*>(bytes.data()), bytes.size())
               ? JNI_TRUE
               : JNI_FALSE;
  } catch (const std::exception& ex) {
    queueError(id, ex.what());
    return JNI_FALSE;
  }
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_infinityedge_game_WebRtcNative_nativePollEvent(JNIEnv* env, jobject) {
  std::string evt;
  {
    std::lock_guard<std::mutex> lock(gMutex);
    if (gEvents.empty()) return nullptr;
    evt = std::move(gEvents.front());
    gEvents.pop_front();
  }
  return env->NewStringUTF(evt.c_str());
}
