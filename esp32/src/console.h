// USB command line between the board and the PC.
//
// PC -> board, one command per line:
//   PING                      -> {"evt":"pong","fw":"..."}
//   STATUS                    -> {"evt":"status",...}
//   SET <key> <base64 value>  -> {"evt":"ok","cmd":"set","key":"..."}   (value never echoed)
//   CLEAR                     -> wipes settings and mail position
//   RECONNECT                 -> reconnect Wi-Fi and Gmail with the current settings
//   INBOX                     -> the last sorted emails as inbox_item events, then inbox_end
//   MUTED                     -> {"evt":"muted","list":[...]}
//   MUTE <base64 address>     -> ok (no reconnect needed)
//   UNMUTE <base64 address>   -> ok, or error if it wasn't muted
//   DRAFT <uid> [<base64 notes>] -> ok now; later {"evt":"draft","uid":..,"ok":..,...} once
//                                Sonnet's reply is saved in Gmail Drafts (or why not)
//   REBOOT
// Board -> PC: one JSON object per line ({"evt":...}); emit() is safe from any task. Anything else on the line
// (boot messages from the chip) is not JSON and the PC ignores it.
#pragma once
#include <string>

namespace console {

void begin();
void poll();
void emit(const std::string& json);
void log(const std::string& msg);
void error(const char* where, const std::string& msg);

// Set when settings change or the PC asks to reconnect; cleared by main.
extern volatile bool reconnectRequested;

using StatusFn = std::string (*)();
void setStatusProvider(StatusFn fn);

using ActionFn = void (*)();
void setInboxProvider(ActionFn fn);

}  // namespace console
