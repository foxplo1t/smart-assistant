#include "profile.h"

#include <FS.h>
#include <LittleFS.h>

#include <mutex>

#include <sodium.h>

#include "sha256.h"
#include "vault.h"

namespace profile {

static const char* PATH = "/profile.md";
static const char* TMP = "/profile.tmp";
static std::mutex mu;
static bool mounted = false;
static std::string pending;  // the upload in progress (RAM; at most MAX_BYTES)
static size_t expected = 0;
static bool uploading = false;

void begin() {
  std::lock_guard<std::mutex> l(mu);
  mounted = LittleFS.begin(true);  // formats the partition the first time
}

static const size_t STORED_MAX = MAX_BYTES * 4 / 3 + 128;  // sealed: base64 plus nonce and tag

std::string load() {
  std::lock_guard<std::mutex> l(mu);
  if (!mounted || !LittleFS.exists(PATH)) return "";
  File f = LittleFS.open(PATH, "r");
  if (!f) return "";
  size_t n = std::min<size_t>(f.size(), STORED_MAX);
  std::string s(n, '\0');
  size_t got = n ? f.read((uint8_t*)&s[0], n) : 0;
  f.close();
  s.resize(got);
  std::string plain;
  if (!vault::open(s, plain)) return "";  // sealed with a key this board can't use
  if (plain.size() > MAX_BYTES) plain.resize(MAX_BYTES);
  return plain;
}

size_t size() { return load().size(); }

bool uploadBegin(size_t bytes, std::string& why) {
  std::lock_guard<std::mutex> l(mu);
  if (!mounted) {
    why = "the board's file system isn't available";
    return false;
  }
  if (bytes == 0 || bytes > MAX_BYTES) {
    why = "the file must be 1 to " + std::to_string(MAX_BYTES) + " bytes";
    return false;
  }
  pending.clear();
  pending.reserve(bytes);
  expected = bytes;
  uploading = true;
  return true;
}

bool uploadChunk(const std::string& bytes, std::string& why) {
  std::lock_guard<std::mutex> l(mu);
  if (!uploading) {
    why = "no upload in progress";
    return false;
  }
  if (pending.size() + bytes.size() > expected) {
    uploading = false;
    pending.clear();
    why = "more data than announced";
    return false;
  }
  pending += bytes;
  return true;
}

bool uploadEnd(const std::string& sha256hex, std::string& why) {
  std::lock_guard<std::mutex> l(mu);
  if (!uploading) {
    why = "no upload in progress";
    return false;
  }
  uploading = false;
  std::string data;
  data.swap(pending);
  if (data.size() != expected) {
    why = "the file arrived incomplete";
    return false;
  }
  if (crypto::toHex(crypto::sha256(data)) != sha256hex) {
    why = "the file arrived damaged (checksum mismatch)";
    return false;
  }
  File f = LittleFS.open(TMP, "w");
  if (!f) {
    why = "couldn't write to flash";
    return false;
  }
  std::string stored = vault::seal(data);
  sodium_memzero(&data[0], data.size());
  bool ok = f.write((const uint8_t*)stored.data(), stored.size()) == stored.size();
  f.close();
  if (!ok) {
    LittleFS.remove(TMP);
    why = "couldn't write to flash (full?)";
    return false;
  }
  LittleFS.remove(PATH);
  if (!LittleFS.rename(TMP, PATH)) {
    why = "couldn't save the file";
    return false;
  }
  return true;
}

bool clear() {
  std::lock_guard<std::mutex> l(mu);
  pending.clear();
  uploading = false;
  return !mounted || !LittleFS.exists(PATH) || LittleFS.remove(PATH);
}

}  // namespace profile
