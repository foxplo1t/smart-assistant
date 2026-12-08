# Discord relay (on the hosting)

The email board can't talk to Discord safely by itself, and the hosting ("Website II",
nginx + PHP 8.3, no SSH) can't keep a bot running. So the relay is three PHP pages plus a
cron job. None of them runs all the time.

| Piece | Where on the hosting | What it does |
|---|---|---|
| `public/send.php` | `/home/container/www/relay/send.php` | The board posts an alert; it goes to your channel (or DMs) as an embed with buttons |
| `public/discord.php` | `/home/container/www/relay/discord.php` | Discord's Interactions Endpoint: button presses, `/pause` `/resume` `/status`, text boxes |
| `public/poll.php` | `/home/container/www/relay/poll.php` | The board picks up your presses (held open up to 25 s) |
| `app/lib.php`, `app/cron.php` | `/home/container/relay-app/` | The actual code, **outside** the web root |
| `config.php` (generated) | `/home/container/relay-app/config.php` | Bot token, Discord public key, IDs, board secret. Never commit it |
| `data/` (created by itself) | `/home/container/relay-app/data/` | The queue and the board's last check-in |

The relay never sees your mail or your Claude key. Everything the board sends is escaped, so
text from an email can't turn into links, mentions or formatting. Only your Discord user ID
can press the buttons.

## Setup

### 1. The Discord app (discord.com/developers/applications)
1. Create an application, e.g. "Mail board". Under **General Information**, copy the
   **Application ID** and the **Public Key**.
2. Under **Bot**, use **Reset Token** and copy the token. Leave the privileged intents off;
   none are needed.
3. Under **Installation**, keep Guild Install and add the scopes `bot` and
   `applications.commands`. Open the install link and add the bot to a private server
   that has just you in it. The bot can only DM people it shares a server with.
4. In Discord, go to User Settings → Advanced → turn on **Developer Mode**. Right-click
   your own name → **Copy User ID**. (Not the server's ID: right-clicking the server icon gives
   a different number. The owner of the app is usually the right account.)

Put the four values into the project's `.env` yourself:

```
DISCORD_BOT_TOKEN=...
DISCORD_PUBLIC_KEY=...
DISCORD_APP_ID=...
DISCORD_USER_ID=...
```

Optional: to get the messages in a server channel instead of DMs, add `DISCORD_CHANNEL_ID`
(right-click the channel → **Copy Channel ID**). The bot must be in that server and allowed to
view the channel, send messages and embed links. Everyone who can see the channel sees the
alerts, but only `DISCORD_USER_ID` can press the buttons.

### 2. The HTTPS address (Cloudflare)
Discord only accepts an `https://` address with a valid certificate.
1. In the Cloudflare dashboard, go to **Zero Trust → Networks → Tunnels → Create a tunnel**
   (type Cloudflared). Give it any name.
2. Add a **public hostname**: subdomain `relay`, domain `intzirtzis.xyz`, service
   **HTTP** `localhost:25601`.
3. Copy the tunnel token. In the GaleniusNodes panel, open Website II → Startup and paste
   it into the Cloudflared token field. Turn **Cloudflared** on.

### 3. Upload
**Automatic (set up 2026-12-04):** `python manage.py relay upload` copies the five code files and a
freshly built `config.php` over SFTP, and adds the cron line to `/home/container/crontab` if it's
missing. It uses the SSH key `~/.ssh/galenius_relay_ed25519` (added in the panel under Account →
SSH Keys) and `RELAY_SFTP_USER` from `.env`. `config.php` is built in a temp folder and deleted
right after the upload. Run it again after any change to the relay code.

**By hand**, if the key is ever removed:
1. On the PC, run `python manage.py relay config`. It writes `relay/build/config.php`
   from `.env` and creates `RELAY_BOARD_SECRET` in `.env` if it's missing.
2. With SFTP (panel → Files → Connect) or the panel's file manager:
   - Upload `relay/public/*.php` to `www/relay/`.
   - Upload `relay/app/lib.php` and `relay/app/cron.php` to `relay-app/` (next to `www`,
     **not** inside it).
   - Upload `relay/build/config.php` to `relay-app/`. Then delete the local
     `relay/build/config.php`.

### 4. Cron
In the panel, turn the **Cron** module on. Then add this line to `/home/container/crontab` (the panel creates it) and restart
the server:

```
* * * * * php /home/container/relay-app/cron.php >> /home/container/logs/relay-cron.log 2>&1
```

The first run registers `/pause`, `/resume` and `/status` with Discord.

### 5. Connect Discord to the relay
Back in the developer portal, under **General Information**, set the **Interactions
Endpoint URL** to:

```
https://relay.intzirtzis.xyz/relay/discord.php
```

Discord tests the address when you save it. If it saves, the signature check works.

### 6. Check
Run `python manage.py relay check`. It confirms that the relay is reachable, that the board
secret matches, and that PHP's `sodium` extension is present.

## The board's side of the protocol

Every board request is a `POST` with a JSON body and these headers:

```
X-Board-Time:  <unix seconds>              (must be within 5 min of the relay's clock)
X-Board-Nonce: <32 random hex chars>       (new every request)
X-Board-Sig:   hex HMAC-SHA256(secret, "<time>\n<nonce>\n<endpoint>\n<body>")
```

Here `<endpoint>` is `send` or `poll`. A signature works only once.

- **`send.php`** takes `{"id", "title", "lines": [...], "buttons": [{"id", "label", "style"}]}`, plus optional
  `"sender": {"name", "email"}`, `"fields": [{"name", "value"}]` and `"color"` (`red`, `blue`, `green`, `orange`, `grey`).
  - Each message is one embed. A plain message with `<@owner>` comes before it, and only the owner can be pinged.
    With `"silent": true` (relay 0.4.1+; the summaries) there's no mention and the message carries Discord's
    "suppress notifications" flag, so it shows up without pinging.
  - `sender` becomes the author line. Its picture is the sender's Gravatar if they have one, and otherwise their
    mail domain's logo (Google's favicon service). Gravatar only gets a SHA-256 hash of the address, and Google only
    gets the domain. Each lookup is remembered for a week.
  - `id` is unique per message: a retry with the same id doesn't post twice.
  - There can be at most 5 buttons. Their ids look like `draft:1234` (the board's ids: `draft:<uid>`, `ask:draft:<uid>`, `mute:<uid>`, `unmute:<uid>`, `send:<token>`, `skip:<token>` or `skip:<n|u|x><uid>`).
  - An id that starts with `ask:` opens a text box when pressed.
  - The relay answers `200 {"ok":true,"msg":...}`. It answers `502` if Discord is down, and the board should retry later.
  - With `"edit": true` it changes the message sent earlier under the same `id` instead (new title, lines, buttons
    or none, colour; `"quote": ""` drops the original quote). The relay keeps what each message with buttons said,
    so an edit only needs the parts that change; buttons left out are removed. An unknown or deleted
    message gets `200 {"ok":true,"gone":true}`, so the board doesn't retry it.
- **`poll.php`** takes `{"ack": <last seq handled>, "wait": <seconds>}`. It returns
  `{"events": [...]}`, where each event is one of:
  - `{"seq","type":"button","id","msg"}`
  - `{"seq","type":"text","id","text"}`
  - `{"seq","type":"command","name":"pause"|"resume"|"tidy"|"update"|"briefing"}`

  Each event also carries `raw` (Discord's request body, base64), `sig` and `ts` (Discord's
  Ed25519 signature headers). The board (0.4.3+) checks that signature with Discord's public key
  and acts only on what the signed body says, so a relay that was taken over can't make up
  presses. At most 3 events come back per poll.

  Events come back until they're acknowledged. An `ack` above the relay's own counter (its state
  was reset) is ignored. `{"probe": true}` only reports status and
  doesn't count as the board checking in.

## Firmware updates (`fw/`)
`python manage.py esp release` uploads `www/relay/fw/firmware-<version>.bin` and then `www/relay/fw/manifest.json` (`version`, `size`, `sha256`, `sig`). The relay only serves them as static files; it holds no key and can't make an update the board accepts, since the board checks the Ed25519 signature against the key built into its firmware. `/update` in Discord asks the board to check now (handled by the board; the relay just queues it like `/tidy`). `/briefing` (relay 0.4.3, commands version 4) works the same way: the board sends the morning briefing at once.

## Tests

`python tests/sim_relay_test.py` runs these exact files with PHP on the PC, against a fake
board and a fake Discord.

## Things learned while setting it up
- Cloudflare's Browser Integrity Check blocks Python's default `Python-urllib` User-Agent
  (error 1010), so `relay_link.py` sends its own. The board's `ESP32HTTPClient` and Discord's
  own requests get through.
- `DISCORD_USER_ID` must be a person's ID. A server ID makes every DM fail with Discord error
  50033 "Invalid Recipient(s)" (logged in `logs/php_errors.log` as `/users/@me/channels -> 400`).
