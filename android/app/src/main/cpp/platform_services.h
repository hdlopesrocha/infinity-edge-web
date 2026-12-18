#pragma once

#include <cstdint>
#include <jni.h>
#include <string>
#include <vector>

/** Latest party-mode music levels pushed from Android AudioEngine (0..1). */
void ieAudioMusicLevels(float* energy, float* bass);

/** JNIEnv for the current thread + global MainActivity jobject for Android
 *  Game SDK calls (SwappyVk_initAndGetRefreshCycleDuration). False until
 *  MainActivity.nativeInitAudio has run. */
bool ieSwappyJni(JNIEnv** env, jobject* activity);

/** JNI bridge to the Kotlin GameServices layer (Nostr identity, NIP-04 DMs,
 *  score profiles, NWC wallet, LNURL shop, relay rooms, WebSocket game
 *  transport, Android text prompts and clipboard). All calls are safe from the
 *  native render thread; the JVM is attached lazily. */
namespace ieandroid {

std::string servicesStatusJson();
std::string identityNsec();
bool importIdentity(const std::string& input);
bool copyNpub();
bool copyNsec();
bool walletConnect(const std::string& uri);
void walletDisconnect();
void walletRefresh();
void walletMakeInvoice(int amountSats);
void shopPurchase(const std::string& itemId);
void shopClearOwnership();
void socialRefresh();
void socialSend(const std::string& to, const std::string& body);
void publishScore(const std::string& type, const std::string& save, const std::string& name,
                  int points, int timeMs, int score);
void lobbyDeleteRoom(const std::string& hostPubkey, const std::string& id);
void lobbyRefresh();
void mpSetMaxAge(int hours);
bool mpHostPollEvent(std::string* outJson);
void mpHostDropMissing();
bool mpReconnectGuest();
std::string relaysText();
bool setRelays(const std::string& csv);
void pickMusicFile();
void resetMusicFile();
void promptText(const std::string& title, const std::string& initial, int maxLength);
/** Returns true and writes *out when a prompt result is ready (cancel is "\x01"). */
bool takePromptResult(std::string* out);
void setIdentityStatus(const std::string& text);

void netConnect(const std::string& url);
void netDisconnect();
bool netSend(const std::vector<uint8_t>& bytes);
bool netPollFrame(std::vector<uint8_t>* out);

// Native WebRTC room session (browser/dedicated rooms via Nostr signalling).
bool mpJoin(const std::string& roomKey, const std::string& password);
void mpLeave();
void mpSendChat(const std::string& text);
void mpSetTeam(const std::string& team);
void mpSetMic(bool on);
void mpToggleBet();
bool mpHostCreate(const std::string& level, const std::string& title, const std::string& type,
                  int maxPlayers, const std::string& password, const std::string& teamsCsv,
                  const std::string& botsJson);
void mpHostSetBots(const std::string& json);
bool mpHostStart();
void mpHostCycleBet();
void mpHostSetTeam(int index, const std::string& team);
void mpHostKick(int index);
void mpHostSettle(bool won, bool draw);
bool mpHostSend(const std::string& pubkey, const std::vector<uint8_t>& bytes);
bool mpHostPollFrame(std::string* outJson);
void setUsername(const std::string& name);

}  // namespace ieandroid
