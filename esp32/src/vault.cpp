#include "vault.h"

#include <sodium.h>
#include <string.h>

#include "esp_efuse.h"
#include "esp_hmac.h"

namespace vault {

static const char MARK[] = "\x01V1:";
static const size_t MARK_LEN = 4;
static const char* LABEL = "mail-board vault v1";

static unsigned char key[crypto_secretbox_KEYBYTES];
static const char* st = "no_key";

const char* state() { return st; }
bool on() { return strcmp(st, "on") == 0; }

bool isSealed(const std::string& stored) { return stored.compare(0, MARK_LEN, MARK) == 0; }

static std::string sealWith(const std::string& plain) {
  std::string bin(crypto_secretbox_NONCEBYTES + crypto_secretbox_MACBYTES + plain.size(), '\0');
  unsigned char* b = (unsigned char*)&bin[0];
  randombytes_buf(b, crypto_secretbox_NONCEBYTES);
  crypto_secretbox_easy(b + crypto_secretbox_NONCEBYTES, (const unsigned char*)plain.data(), plain.size(), b, key);
  std::string out(sodium_base64_ENCODED_LEN(bin.size(), sodium_base64_VARIANT_ORIGINAL), '\0');
  sodium_bin2base64(&out[0], out.size(), b, bin.size(), sodium_base64_VARIANT_ORIGINAL);
  out.resize(strlen(out.c_str()));
  return std::string(MARK) + out;
}

static bool openWith(const std::string& stored, std::string& plain) {
  std::string b64 = stored.substr(MARK_LEN);
  std::string bin(b64.size(), '\0');
  size_t len = 0;
  if (sodium_base642bin((unsigned char*)&bin[0], bin.size(), b64.c_str(), b64.size(), nullptr, &len, nullptr,
                        sodium_base64_VARIANT_ORIGINAL) != 0 ||
      len < crypto_secretbox_NONCEBYTES + crypto_secretbox_MACBYTES)
    return false;
  const unsigned char* b = (const unsigned char*)bin.data();
  std::string out(len - crypto_secretbox_NONCEBYTES - crypto_secretbox_MACBYTES, '\0');
  if (crypto_secretbox_open_easy((unsigned char*)&out[0], b + crypto_secretbox_NONCEBYTES,
                                 len - crypto_secretbox_NONCEBYTES, b, key) != 0)
    return false;
  plain.swap(out);
  return true;
}

void begin() {
  if (sodium_init() < 0) {
    st = "broken";
    return;
  }
  esp_efuse_block_t block;
  if (!esp_efuse_find_purpose(ESP_EFUSE_KEY_PURPOSE_HMAC_UP, &block)) {
    st = "no_key";
    return;
  }
  hmac_key_id_t id = (hmac_key_id_t)(HMAC_KEY0 + (block - EFUSE_BLK_KEY0));
  if (esp_hmac_calculate(id, LABEL, strlen(LABEL), key) != ESP_OK) {
    sodium_memzero(key, sizeof(key));
    st = "broken";
    return;
  }
  // Self-test: a round trip, and a damaged box must be refused.
  std::string s = sealWith("vault self-test"), back;
  bool ok = openWith(s, back) && back == "vault self-test";
  s[s.size() - 3] = s[s.size() - 3] == 'A' ? 'B' : 'A';
  ok = ok && !openWith(s, back);
  st = ok ? "on" : "broken";
  if (!ok) sodium_memzero(key, sizeof(key));
}

std::string seal(const std::string& plain) { return on() ? sealWith(plain) : plain; }

bool open(const std::string& stored, std::string& plain) {
  if (!isSealed(stored)) {
    plain = stored;
    return true;
  }
  return on() && openWith(stored, plain);
}

}  // namespace vault
