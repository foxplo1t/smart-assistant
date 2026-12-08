#include "ota.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <Update.h>
#include <WiFiClientSecure.h>
#include <sodium.h>

#include <mutex>
#include <vector>

#include "certs.h"
#include "console.h"
#include "crash.h"
#include "esp_ota_ops.h"
#include "mime.h"
#include "relay_link.h"
#include "relay_proto.h"
#include "sha256.h"

#ifndef FW_SIGN_PK
#define FW_SIGN_PK ""
#endif

namespace ota {

static const uint32_t FIRST_CHECK_MS = 3UL * 60 * 1000;
static const uint32_t EVERY_MS = 6UL * 3600 * 1000;
static const uint32_t CONFIRM_WITHIN_MS = 10UL * 60 * 1000;
static const uint32_t STALL_MS = 30000;  // no bytes for this long: give up the download
static const char* NS = "ota";

static std::mutex mu;  // guards note, wanted, wantedSeq
static std::string note = "not checked yet";
static bool wanted = false;
static long wantedSeq = 0;
static bool pending = false;  // this firmware was just installed and isn't confirmed yet
static bool checkedOnce = false;
static uint32_t lastCheck = 0;

static void setNote(const std::string& n) {
  std::lock_guard<std::mutex> l(mu);
  note = n;
}

static std::string pref(const char* key) {
  Preferences p;
  if (!p.begin(NS, true)) return "";
  std::string v = p.getString(key, "").c_str();
  p.end();
  return v;
}

bool onProbation() { return pending; }

void begin() {
  esp_ota_img_states_t st;
  const esp_partition_t* run = esp_ota_get_running_partition();
  pending = run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
  std::string to = pref("to"), from = pref("from");
  if (!to.empty() && to != FW_VERSION) {
    // We tried to install `to`, but this is still (or again) the old firmware: it was rolled back.
    Preferences p;
    if (p.begin(NS, false)) {
      p.putString("bad", to.c_str());
      p.remove("to");
      p.remove("from");
      p.end();
    }
    setNote("the update to " + to + " was rolled back");
    console::error("ota", "the update to " + to + " didn't work, so the board went back to " FW_VERSION);
    relay::notify("ob" + to, "Update rolled back",
                  {"Firmware " + to + " didn't get Gmail and Discord working (or crashed), so the board went back to " FW_VERSION ".",
                   "It won't try " + to + " again. Fix it and publish a newer version."},
                  {}, {"", "", "orange", {}});
  }
  if (pending) {
    setNote("new firmware " FW_VERSION " on probation: confirming once Gmail and Discord work");
    console::log("running freshly installed firmware " FW_VERSION "; confirming once Gmail and Discord work");
  }
}

void tick(bool healthy) {
  if (!pending) return;
#ifdef OTA_ROLLBACK_TEST
  // Only in a test build (PLATFORMIO_BUILD_FLAGS=-DOTA_ROLLBACK_TEST): a broken release
  // that never works and crashes after a minute, to prove the rollback.
  healthy = false;
  if (millis() > 60000) abort();
#endif
  if (healthy) {
    esp_ota_mark_app_valid_cancel_rollback();
    pending = false;
    std::string from = pref("from");
    Preferences p;
    if (p.begin(NS, false)) {
      p.remove("to");
      p.remove("from");
      p.end();
    }
    setNote(std::string("updated to " FW_VERSION) + (from.empty() ? std::string() : " from " + from));
    console::emit("{\"evt\":\"ota\",\"state\":\"confirmed\",\"fw\":\"" FW_VERSION "\",\"from\":\"" + mime::jsonEscape(from) + "\"}");
    relay::notify("ou" FW_VERSION, "Board updated",
                  {"Now running firmware " FW_VERSION + (from.empty() ? std::string() : " (was " + from + ")") +
                   ". Gmail and Discord work, so it's kept."},
                  {}, {"", "", "green", {}});
  } else if (millis() > CONFIRM_WITHIN_MS) {
    console::error("ota", "the new firmware didn't reach Gmail and Discord within 10 minutes; going back to the previous one");
    delay(300);
    esp_ota_mark_app_invalid_rollback_and_reboot();
  }
}

void requestCheck(long seq) {
  std::lock_guard<std::mutex> l(mu);
  wanted = true;
  if (seq > 0) wantedSeq = seq;
}

std::string statusFields() {
  std::lock_guard<std::mutex> l(mu);
  return std::string(",\"ota\":{\"pending\":") + (pending ? "true" : "false") + ",\"note\":\"" + mime::jsonEscape(note) +
         "\",\"signed\":" + (strlen(FW_SIGN_PK) == 64 ? "true" : "false") + "}";
}

static int get(HTTPClient& http, WiFiClientSecure& tls, const std::string& url) {
  http.setConnectTimeout(15000);
  http.setTimeout(30000);
  if (!http.begin(tls, url.c_str())) return -1;
  return http.GET();
}

// One check. True when a new firmware was written and the board should restart.
static bool check(std::string& out) {
  std::vector<unsigned char> pk(32), sig(64);
  std::string pkHex = FW_SIGN_PK, raw;
  if (pkHex.size() != 64 || !relayproto::hexDecode(pkHex, raw, 32))
    return out = "updates are off: this firmware has no signing key", false;
  memcpy(pk.data(), raw.data(), 32);
  std::string base = relay::baseUrl();
  if (base.compare(0, 8, "https://") != 0) return out = "updates need an https relay address", false;

  WiFiClientSecure tls;
  tls.setCACert(TRUSTED_ROOTS);
  tls.setHandshakeTimeout(20);
  HTTPClient http;
  int code = get(http, tls, base + "/fw/manifest.json");
  if (code == 404) {
    http.end();
    return out = "no firmware published yet", false;
  }
  if (code != 200 || http.getSize() > 4096) {
    http.end();
    return out = "couldn't read the update manifest (" + std::to_string(code) + ")", false;
  }
  std::string body = http.getString().c_str();
  http.end();

  relayproto::Manifest m;
  std::string why;
  if (!relayproto::parseManifest(body, m, why)) return out = why, false;
  if (relayproto::compareVersions(m.version, FW_VERSION) <= 0) return out = "up to date (" FW_VERSION ")", false;
  if (m.version == pref("bad")) return out = m.version + " was rolled back before; waiting for a newer version", false;
  std::string msg = relayproto::manifestMessage(m);
  if (!relayproto::hexDecode(m.sigHex, raw, 64)) return out = "bad signature encoding", false;
  memcpy(sig.data(), raw.data(), 64);
  if (crypto_sign_verify_detached(sig.data(), (const unsigned char*)msg.data(), msg.size(), pk.data()) != 0) {
    console::error("ota", "the update manifest for " + m.version + " is NOT signed by your key; ignored");
    return out = m.version + " is not signed by your key: ignored", false;
  }

  crash::doing("downloading firmware " + m.version);
  console::log("downloading firmware " + m.version + " (" + std::to_string(m.size) + " bytes)");
  code = get(http, tls, base + relayproto::firmwarePath(m.version));
  if (code != 200 || http.getSize() != m.size) {
    http.end();
    return out = "couldn't download " + m.version + " (" + std::to_string(code) + ")", false;
  }
  if (!Update.begin((size_t)m.size, U_FLASH)) {
    http.end();
    return out = std::string("no room for the update: ") + Update.errorString(), false;
  }
  crypto_hash_sha256_state h;
  crypto_hash_sha256_init(&h);
  std::vector<uint8_t> buf(4096);
  auto* s = http.getStreamPtr();
  long got = 0;
  uint32_t lastData = millis();
  bool ok = true;
  while (got < m.size) {
    size_t want = (size_t)std::min<long>((long)buf.size(), m.size - got);
    int n = s->available() ? s->read(buf.data(), want) : 0;
    if (n > 0) {
      crypto_hash_sha256_update(&h, buf.data(), (unsigned long long)n);
      if (Update.write(buf.data(), (size_t)n) != (size_t)n) {
        out = std::string("writing the update failed: ") + Update.errorString();
        ok = false;
        break;
      }
      got += n;
      lastData = millis();
    } else if (!s->connected() || millis() - lastData > STALL_MS) {
      out = "the download stopped at " + std::to_string(got) + " of " + std::to_string(m.size) + " bytes";
      ok = false;
      break;
    } else {
      delay(5);
    }
  }
  http.end();
  unsigned char digest[crypto_hash_sha256_BYTES];
  crypto_hash_sha256_final(&h, digest);
  if (ok && crypto::toHex(std::string((const char*)digest, sizeof(digest))) != m.sha256hex) {
    out = "the download doesn't match the signed checksum";
    ok = false;
  }
  if (!ok) {
    Update.abort();
    return false;
  }
  if (!Update.end()) return out = std::string("the update didn't finish: ") + Update.errorString(), false;
  Preferences p;
  if (p.begin(NS, false)) {
    p.putString("to", m.version.c_str());
    p.putString("from", FW_VERSION);
    p.end();
  }
  out = "installed " + m.version + "; restarting";
  return true;
}

void relayTick() {
  bool asked;
  long seq;
  {
    std::lock_guard<std::mutex> l(mu);
    asked = wanted;
    seq = wantedSeq;
  }
  bool due = asked || (!checkedOnce && millis() > FIRST_CHECK_MS) || (checkedOnce && millis() - lastCheck > EVERY_MS);
  if (!due) return;
  {
    std::lock_guard<std::mutex> l(mu);
    wanted = false;
    wantedSeq = 0;
  }
  checkedOnce = true;
  lastCheck = millis();
  std::string out;
  bool installed = false;
  if (pending) out = "this firmware is still on probation; checking again later";
  else installed = check(out);
  setNote(out);
  console::emit("{\"evt\":\"ota\",\"state\":\"" + std::string(installed ? "installed" : "checked") + "\",\"note\":\"" +
                mime::jsonEscape(out) + "\"}");
  if (asked && seq > 0 && !installed)
    relay::notify("o" + std::to_string(seq), "Firmware update", {out}, {}, {"", "", "grey", {}});
  if (installed) {
    delay(500);
    ESP.restart();
  }
}

}  // namespace ota
