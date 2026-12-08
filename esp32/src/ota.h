// Firmware updates over Wi-Fi, through the relay, with automatic rollback.
//
// `python manage.py esp release` (PC) builds the firmware, signs it with the
// Ed25519 key in ~/.mail-board/firmware-signing.key and uploads it with a
// manifest to <relay>/fw/. The board checks the manifest 3 minutes after
// starting, then every 6 hours, and at once on /update (Discord) or OTA (USB).
// It installs a version only if it is newer than its own, the manifest is
// signed by the key compiled in as FW_SIGN_PK (checked before downloading),
// and the downloaded image matches the signed SHA-256 and size.
//
// A freshly installed firmware is on probation: it must reach Gmail (idle) and
// the relay within 10 minutes, or it is marked bad and the bootloader goes back
// to the previous one (a crash before then does the same). A version that was
// rolled back is never tried again; publish a newer one.
#pragma once
#include <string>

namespace ota {

// At boot, after relay::begin(): notes whether this firmware is on probation,
// and reports an update that was rolled back.
void begin();

// Main loop: confirms the new firmware once healthy (Gmail idle and the relay
// reachable), or rolls back after 10 minutes without that.
void tick(bool healthy);

// Ask for a check now. seq: the Discord /update event to answer (0 = USB).
void requestCheck(long seq);

// Relay task, between polls: runs a check when one is due. May restart the board.
void relayTick();

// A new firmware not yet confirmed: a restart now would count against it (rollback).
bool onProbation();

// ,"ota":{"pending":bool,"note":"..."} for STATUS
std::string statusFields();

}  // namespace ota
