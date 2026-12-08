// Encryption at rest for what the board keeps in flash: the settings (Gmail app
// password, API key, relay secret...), the about-me notes, and the lists of
// drafts and senders.
//
// The key is never stored anywhere readable. A random 256-bit key is burned once
// into one of the chip's eFuse key blocks with purpose HMAC_UP and read
// protection (python manage.py esp vault). Software can't read it back; it can
// only ask the chip's HMAC unit to use it. At boot the board derives
// K = HMAC(key, "mail-board vault v1") and seals each value with
// XSalsa20-Poly1305 (libsodium secretbox) under K and a random nonce.
//
// A dump of the flash (esptool read_flash) then shows only sealed values.
// Without a burned key everything works as before, unencrypted ("no_key").
// Values stored before the key existed are still read (plain text passes
// through open()); they're sealed the next time they're saved.
#pragma once
#include <string>

namespace vault {

// Find the key and self-test. Call first in setup(), before any settings are read.
void begin();

// "on": sealing with the chip's key; "no_key": no HMAC_UP key burned yet (values
// stay plain); "broken": a key is there but the HMAC unit or the self-test failed
// (values stay plain, and sealed ones can't be read).
const char* state();
bool on();

// Sealed values start with this marker: "\x01" + "V1:" + base64(nonce | box).
bool isSealed(const std::string& stored);

// The value as it should be stored: sealed when on(), unchanged otherwise.
std::string seal(const std::string& plain);

// The stored value as plain text. Plain (never sealed) values pass through.
// False if it is sealed and can't be opened (no key, wrong key, damaged).
bool open(const std::string& stored, std::string& plain);

}  // namespace vault
