#pragma once

#include <cstdint>
#include <string>
#include <vector>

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

}  // namespace ieandroid
