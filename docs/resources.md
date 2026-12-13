# Resource use on the board

What the mail board (ESP32-C6) uses: RAM, flash storage, task stacks, network data, power and the outside services' quotas. The money side is in [cost.md](cost.md).

Figures marked **measured** come from the firmware build (`riscv32-esp-elf-size` on `firmware.elf`) or from the running board (`python manage.py esp status`) on firmware 0.9.19, 10 December 2026. Figures marked **estimate** are worked out from the code's limits and timers, and say how.

## The chip

| | |
|---|---|
| Chip | ESP32-C6 (QFN40, revision 0.2), one 160 MHz RISC-V core for the program |
| RAM | 512 KB of main SRAM, no PSRAM; 16 KB of low-power SRAM |
| Flash | 16 MB, external |
| Radio | 2.4 GHz Wi-Fi 6, used as a station on the home network |
| Power | USB, 5 V |

## RAM

### Where the 512 KB goes (measured)

| Part | Size | What it is |
|---|---|---|
| Code in RAM (`.iram0.text`) | 74.5 KB | Interrupt handlers, Wi-Fi and flash routines that must run from RAM |
| Initialized data (`.dram0.data`) | 18.6 KB | Global variables with a starting value |
| Zeroed data (`.dram0.bss`) | 31.9 KB | Global variables, Wi-Fi and TLS driver state |
| Kept across restarts (`.rtc_noinit`) | 252 bytes | Why the last planned restart happened, the department-site back-off, the last sign of the phone |
| Everything allocated while running | about 215 KB | Task stacks (46 KB for the four tasks above plus the system's own), the two open TLS connections (about 80 KB), and the Wi-Fi, TCP/IP and FreeRTOS buffers |
| **Free heap when idle** | **171 to 173 KB** | With Gmail's IMAP connection open and the relay link open |
| Largest free block when idle | 112 to 131 KB | The biggest single piece the program can ask for |

### Tasks and their stacks (measured)

| Task | Stack | Never used (low-water mark) | Runs |
|---|---|---|---|
| Main loop (`loopTask`) | 20 KB | 15.4 KB | Gmail: IMAP IDLE, fetching, sorting, drafts, sending |
| Relay (`relay`) | 16 KB | 9.0 KB | Discord link, briefing, calendar, Echo, school checks, department site, updates, planned restarts |
| Wi-Fi watch (`guard`) | 6 KB | not reported | Listens for DHCP requests from new devices |
| Home (`home`) | 4 KB | not reported | Looks for the phone on the Wi-Fi every minute |

The main loop's stack was raised from the default 8 KB to 20 KB after it overflowed in firmware 0.4.2.

### Memory used by each job

Each TLS connection takes about 40 KB of heap while it is open (two 16 KB record buffers plus the session). The board keeps at most two open at once: Gmail's, plus one of Claude, the relay, iCloud or the department site. Every reply has a byte cap, so a large or hostile answer is refused instead of filling the heap.

| Job | Reply cap | Typical size | Notes |
|---|---|---|---|
| One email from Gmail | 32 KB per literal, 64 KB per response | 5 to 15 KB | Only the first 8 KB of the text part is fetched; 6 KB of clean text goes to Haiku |
| A Claude answer | 256 KB | 1 to 5 KB | Streamed into one buffer sized once |
| One iCloud calendar (15 days) | 96 KB | 10 to 25 KB | Time-zone blocks are dropped as the reply arrives, which halves it |
| Calendar for a school check (120 days) | 64 KB | about 23 KB | |
| Department post list | 48 KB | 14 KB | 8 posts, title and excerpt |
| One department post | 64 KB | 5 to 30 KB | |
| Exam schedule | 64 KB | 34.5 KB | 65 exams in December 2026; picked out of a 129 KB web page as it arrives |
| About-me notes | 24 KB | 11.6 KB | Read from flash only while a draft is being written |
| Schedule note for drafts | 3 KB | 1 to 3 KB | Kept in RAM |
| Calendar events in RAM | 15 days | 25 events | Refreshed every 2 hours |

Measured while the exam schedule was being read (firmware 0.9.19): 118 KB free, largest block 78 KB. Before 0.9.19 the reply grew in steps next to the site's TLS session and ran out of memory even with 143 KB free, because each step needed a new block while the old one was still held. It now sets aside 48 KB in one piece before the connection opens.

### Fragmentation and planned restarts

Without virtual memory the heap cannot be compacted, so after many hours of TLS connections the largest free block shrinks. The board handles this with planned restarts:

- Work that runs out of memory is put back in the queue (up to three tries), the queue is sealed into flash, and the board restarts at the next quiet moment.
- A nightly restart between 04:00 and 05:00 after 20 hours of uptime keeps fragmentation from building up.
- Never within 10 minutes of starting, during a firmware probation, while mail is being drafted or sent, while Discord messages are waiting, during the wake-up alarm, or from 90 minutes before to 75 minutes after the wake-up time.
- `esp status` shows the free heap, the largest block, and the reason when the current boot was a planned restart.

## Flash (16 MB)

### Partitions (measured)

| Partition | Size | In use | Holds |
|---|---|---|---|
| Bootloader and partition table | 36 KB | | |
| `nvs` | 20 KB | a few KB | Settings and small state, sealed with the chip's eFuse key (below) |
| `otadata` | 8 KB | | Which app slot to boot |
| `app0` | 6.25 MB | 1.92 MB (31%) | Firmware 0.9.19: 2,017,648 bytes |
| `app1` | 6.25 MB | 1.92 MB (31%) | The other slot: an update is written here, the old version stays for rollback |
| `spiffs` (LittleFS) | 3.38 MB | well under 200 KB (estimate) | Files, below |
| `coredump` | 64 KB | | A crash dump, if one happens |

Of the firmware image, 1.43 MB is code run from flash and 0.39 MB is constant data (certificates, prompts, the timezone and Greek tables).

### What is kept in NVS

| Namespace | Contents |
|---|---|
| `cfg` | Wi-Fi, Gmail, iCloud, API and relay settings, sealed |
| `mail` | The reply drafts the Send button can still send (up to 20), sealed |
| `relay` | Address of each recent sender for "Mute sender" (up to 60), sealed; last digest slot |
| `budget` | Today's AI spend |
| `brief` | The day of the last briefing |
| `ota` | Update in progress, version it came from, a version that was rolled back |
| `guard` | Known and watched device addresses (64 and 8 at most) |
| `sys` | Boot counter |

### Files in LittleFS

| File | Size | Contents |
|---|---|---|
| `/profile.md` | up to 32 KB (24 KB of text, sealed) | About-me notes for drafts |
| `/news.json` | up to 16 KB | Department posts seen (40), exams proposed, the newest change handled |
| `/sc<id>.dat` | up to 32 KB each, 20 kept | Calendar proposals, for the Apply, Skip and Undo buttons |
| `/scqueue.dat` | up to 64 KB, for a moment | The waiting school checks across a planned restart; read once and deleted |

Flash wear is low: the largest regular writer is the AI meter (one small NVS write per model call, about 20 a day) and the news state (once per department-site poll that finds something).

## Network

**Estimate**, from the timers in the code and the sizes measured above. The home Wi-Fi has no data limit, so this costs nothing.

| Traffic | How often | Per day |
|---|---|---|
| Discord relay long poll | Every 20 seconds, kept alive, about 1 KB each | 4.3 MB |
| Gmail IMAP IDLE | Renewed every 10 minutes, plus each new email (5 to 15 KB) | 0.3 MB |
| Extra Gmail accounts (if set up) | Every 5 minutes, a short session each | 0.6 MB |
| iCloud calendar | Every 2 hours, 3 calendars | 0.6 MB |
| Department post list | Every 30 minutes, 14 KB | 0.7 MB |
| Exam schedule page | Every 6 hours, 129 KB | 0.5 MB |
| TLS handshakes | About 130 new connections, 5 to 7 KB each | 0.8 MB |
| Claude API | About 20 calls, 5 to 40 KB each | 0.4 MB |
| Phone search (ARP) and Wi-Fi watch | Every minute, a few packets | under 0.1 MB |
| Firmware update check | Every 6 hours, under 4 KB; an update is 2 MB | under 0.1 MB |
| **Total** | | **about 9 MB a day, 270 MB a month** |

## Power

**Estimate (recalculated 13 December 2026)**: 0.4 to 0.5 W at the wall, around the clock. It has not been measured with a USB power meter; the parts below come from the ESP32-C6 datasheet and typical figures for the other parts.

| Part | Draw | Why |
|---|---|---|
| ESP32-C6, CPU | about 25 mA at 3.3 V | The CPU runs at 160 MHz and is never put into light sleep (the Arduino core is built without power management), so it idles awake |
| ESP32-C6, Wi-Fi | about 10 to 20 mA on average | Connected with the default modem sleep: the radio wakes for each beacon. It's busier than an idle device: the relay long-poll (a request every 20 s), Gmail IDLE renewed every 10 min, two more mailboxes checked every 5 min, the phone presence check every minute, the Wi-Fi watch sweep every 10 min, the calendar every 2 h, firmware checks every 6 h, and a TLS handshake for most of them |
| Voltage regulator | none of its own | A linear regulator: the board draws the same current at 5 V as the chip at 3.3 V, so the chip's 35 to 45 mA cost 0.18 to 0.23 W at 5 V |
| USB-to-serial chip (CH343) and power LED | about 10 to 15 mA at 5 V | Always on |
| USB charger | 0.05 to 0.1 W | Its own loss, at roughly 75% efficiency on such a small load |
| **Total** | **0.4 to 0.5 W** | |

| | Per day | Per month | Per year |
|---|---|---|---|
| Energy | 10 to 12 Wh | 0.30 to 0.37 kWh | 3.5 to 4.4 kWh |
| Cost at €0.18 per kWh | €0.002 | €0.06 | €0.65 to €0.80 |

Ways to lower it, none worth doing at this size: 80 MHz instead of 160 MHz would save about 0.03 W (€0.05 a year) but double every TLS handshake; light sleep between network events would need an ESP-IDF build with power management and would make the board slower to answer Discord buttons and the PC link; a longer relay poll would delay alerts.

A desktop PC left on for the same work would use about 50 to 100 W, 100 to 200 times more.

### The PC

The PC only matters for the phone calls, which happen while Claude Code runs on it, so it is on anyway; nothing here keeps it on. Around a call the call-me server used to load Whisper (1.6 GB of memory and a few seconds of all cores) at every call. Since Azure Speech reads the replies, Whisper is loaded only if Azure can't be reached, and unloaded after 15 minutes without calls. The server and the Cloudflare tunnel otherwise idle at well under 1% of the CPU.

## Outside quotas

| Service | Limit | Use |
|---|---|---|
| Claude API | $0.50 a day in firmware (at most $15.50 a month), and the workspace's monthly limit in the Console | About $0.05 a day ([cost.md](cost.md)) |
| Azure Speech free tier | 500,000 characters a month | About 100,000 |
| Voice Monkey free plan | 200 requests a month | About 120 to 200: close to the limit ([cost.md](cost.md#voice-monkeys-free-limit)) |
| Gmail IMAP | 15 simultaneous connections per account, IDLE up to 29 minutes | 1 connection; IDLE renewed every 10 minutes |
| Discord interactions | 3 seconds to acknowledge a press | The relay acknowledges at once; the board acts within about 20 seconds |
