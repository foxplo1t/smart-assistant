<?php
/*
 * Discord relay for the email board: shared code.
 *
 * Lives OUTSIDE the web root (/home/container/relay-app/ on the hosting),
 * next to config.php and the data/ folder. The three public endpoints in
 * www/relay/ only include this file and call one handle_* function.
 *
 *   board  --signed POST-->  send.php     -> embed in the owner's channel (or DM), with buttons
 *   Discord --signed POST--> discord.php  -> button press / slash command queued
 *   board  --signed POST-->  poll.php     <- queued presses (held open up to 25 s)
 *   Cron module, every minute: cron.php   -> "board offline" warning, slash commands
 *
 * The relay holds no mail access and no Claude key: only the bot token,
 * Discord's public key and the board's shared secret.
 */
declare(strict_types=1);

namespace relay;

const VERSION = '0.5.2';
const COMMANDS_VERSION = 4;   // bump when the slash-command list changes
const MAX_QUEUE = 200;        // events waiting for the board
const POLL_BATCH = 3;         // events per poll reply: each carries Discord's signed body (a few KB)
const MAX_SKEW = 300;         // seconds a signed request stays valid
const ONLINE_WITHIN = 90;     // board counts as online if seen this recently
const SLASH_COMMANDS = [
    ['name' => 'pause', 'description' => 'Pause AI work on new mail (sorting and drafts)'],
    ['name' => 'resume', 'description' => 'Resume AI work on new mail'],
    ['name' => 'status', 'description' => 'Is the email board online?'],
    ['name' => 'tidy', 'description' => 'Remove duplicate reply drafts from Gmail Drafts (keeps the newest per conversation)'],
    ['name' => 'update', 'description' => 'Check for a signed firmware update for the board now'],
    ['name' => 'briefing', 'description' => "Send today's morning briefing now (calendar, weather, overnight email)"],
];

// ---- output ----------------------------------------------------------------

function reply(int $code, array $data): never
{
    if (PHP_SAPI === 'cli') {
        echo json_encode($data, JSON_UNESCAPED_SLASHES | JSON_UNESCAPED_UNICODE), "\n";
        exit($code >= 400 ? 1 : 0);
    }
    http_response_code($code);
    header('Content-Type: application/json; charset=utf-8');
    header('Cache-Control: no-store');
    echo json_encode($data, JSON_UNESCAPED_SLASHES | JSON_UNESCAPED_UNICODE);
    exit;
}

function fail(int $code, string $msg): never
{
    if (PHP_SAPI === 'cli') {
        fwrite(STDERR, '[' . date('c') . "] relay: $msg\n");
        exit(1);
    }
    reply($code, ['ok' => false, 'error' => $msg]);
}

// ---- config ----------------------------------------------------------------

function config(): array
{
    static $cfg = null;
    if ($cfg !== null) {
        return $cfg;
    }
    $file = __DIR__ . '/config.php';
    $loaded = is_file($file) ? require $file : null;
    if (!is_array($loaded)) {
        fail(500, 'relay is not configured');
    }
    $loaded += [
        'discord_api' => 'https://discord.com/api/v10',
        'poll_wait' => 25,
        'offline_after' => 600,
        'data_dir' => __DIR__ . '/data',
        'channel_id' => '',       // post here instead of a DM to the owner
        'gravatar' => 'https://www.gravatar.com/avatar',
    ];
    $ok = is_string($loaded['board_secret'] ?? null) && strlen($loaded['board_secret']) >= 32
        && is_string($loaded['bot_token'] ?? null) && $loaded['bot_token'] !== ''
        && preg_match('/^[0-9a-f]{64}$/', (string)($loaded['discord_public_key'] ?? ''))
        && preg_match('/^\d{5,25}$/', (string)($loaded['owner_user_id'] ?? ''))
        && preg_match('/^\d{5,25}$/', (string)($loaded['application_id'] ?? ''))
        && preg_match('/^(\d{5,25})?$/', (string)$loaded['channel_id']);
    if (!$ok) {
        fail(500, 'relay is not configured');
    }
    return $cfg = $loaded;
}

// ---- state: one JSON file, guarded by a lock file, replaced atomically -----

function default_state(): array
{
    return [
        'seq' => 0,               // last event number handed out
        'queue' => [],            // events not yet acknowledged by the board
        'last_seen' => 0,         // last authenticated contact from the board
        'warned' => false,        // "board offline" DM already sent
        'dm_channel' => null,     // DM channel with the owner
        'dm_owner' => null,       // which owner dm_channel was opened for
        'sent' => [],             // board message id => [msg, at]  (retries don't double-post)
        'nonces' => [],           // board signatures already used => at
        'interactions' => [],     // Discord interaction ids already handled => at
        'avatars' => [],          // sha256(sender address) => [url, at]: picture lookups, kept a week
        'commands_version' => 0,
        'alerts' => [],           // alerts waiting for the PC to phone about (call.php -> pc.php)
        'pc_seen' => 0,           // last time the PC's call server collected them
    ];
}

function with_state(callable $fn, bool $write = true): mixed
{
    $dir = config()['data_dir'];
    if (!is_dir($dir) && !@mkdir($dir, 0700, true) && !is_dir($dir)) {
        fail(500, 'cannot create the data folder');
    }
    $lock = fopen("$dir/state.lock", 'c');
    if ($lock === false || !flock($lock, $write ? LOCK_EX : LOCK_SH)) {
        fail(500, 'cannot lock the state');
    }
    try {
        $raw = @file_get_contents("$dir/state.json");
        $state = is_string($raw) ? json_decode($raw, true) : null;
        $state = (is_array($state) ? $state : []) + default_state();
        $result = $fn($state);
        if ($write) {
            $tmp = "$dir/state.json.tmp";
            if (file_put_contents($tmp, json_encode($state, JSON_UNESCAPED_SLASHES)) === false || !rename($tmp, "$dir/state.json")) {
                fail(500, 'cannot save the state');
            }
        }
        return $result;
    } finally {
        flock($lock, LOCK_UN);
        fclose($lock);
    }
}

function prune(array &$s, int $now): void
{
    $s['sent'] = array_filter($s['sent'], fn($v) => is_array($v) && $now - (int)($v['at'] ?? 0) < 3 * 86400);
    $s['nonces'] = array_filter($s['nonces'], fn($at) => $now - (int)$at < 2 * MAX_SKEW);
    $s['interactions'] = array_filter($s['interactions'], fn($at) => $now - (int)$at < 86400);
    $s['avatars'] = array_filter($s['avatars'] ?? [], fn($v) => is_array($v) && $now - (int)($v['at'] ?? 0) < 7 * 86400);
}

// ---- text ------------------------------------------------------------------

/** Valid UTF-8; no control characters except newlines, no bidi overrides (used to disguise text). */
function clean(string $s): string
{
    if (!preg_match('//u', $s)) {
        $s = htmlspecialchars_decode(htmlspecialchars($s, ENT_QUOTES | ENT_SUBSTITUTE, 'UTF-8'), ENT_QUOTES);
    }
    return (string)preg_replace('/[\x00-\x09\x0B-\x1F\x7F\x{202A}-\x{202E}\x{2066}-\x{2069}]/u', '', str_replace("\r", '', $s));
}

function one_line(string $s): string
{
    return trim((string)preg_replace('/\s+/u', ' ', clean($s)));
}

/** Cut to at most $max characters (not bytes). */
function cut(string $s, int $max): string
{
    if (preg_match('/^.{0,' . $max . '}/us', $s, $m) && strlen($m[0]) < strlen($s)) {
        return rtrim($m[0]) . '…';
    }
    return $s;
}

/**
 * Escape Discord markdown so text taken from an email shows literally:
 * no fake bold, no masked [links](...), no <@mentions>, no headings.
 */
function esc(string $s): string
{
    return (string)preg_replace('/([\\\\*_~`|>#\[\]()<@:\-])/u', '\\\\$1', $s);
}

const COLORS = ['red' => 0xED4245, 'blue' => 0x5865F2, 'green' => 0x57F287, 'orange' => 0xFAA61A, 'grey' => 0x99AAB5,
                'teal' => 0x1ABC9C];

/** An https address Discord can link to (titles, link buttons), or ''. */
function link_url(mixed $u): string
{
    $u = is_string($u) ? trim($u) : '';
    return strlen($u) <= 512 && preg_match('~^https://[A-Za-z0-9.\-]+(/[^\s<>"]*)?$~', $u) ? $u : '';
}
const EMAIL = '/^[^\s@<>(),;:"\[\]\\\\]{1,64}@[A-Za-z0-9.\-]{1,190}\.[A-Za-z0-9\-]{2,63}$/';

/** Default color from the message id: u = urgent alert, s = summary, b = budget, w = watchdog. */
function color_for(string $id, mixed $asked): int
{
    if (is_string($asked) && isset(COLORS[$asked])) {
        return COLORS[$asked];
    }
    return match ($id[0] ?? '') {
        'u' => COLORS['red'],
        's' => COLORS['blue'],
        'b', 'w' => COLORS['orange'],
        default => COLORS['grey'],
    };
}

/**
 * Board message -> one Discord embed. The description and field values, which
 * carry text from emails, are escaped for markdown. The title, field names and
 * author line are shown as they are: the board fills them with its own fixed
 * words or a name/address, and mentions inside embeds never ping anyone.
 * Returns [] if there is nothing to show.
 */
function embed(array $d, string $id = ''): array
{
    $e = [];
    $title = one_line(is_string($d['title'] ?? null) ? $d['title'] : '');
    if ($title !== '') {
        $e['title'] = cut($title, 250);
        if (($url = link_url($d['url'] ?? null)) !== '') {
            $e['url'] = $url;  // the title opens it
        }
    }
    $desc = '';
    foreach (is_array($d['lines'] ?? null) ? $d['lines'] : [] as $line) {
        if (is_string($line) && ($line = one_line($line)) !== '') {
            $desc .= esc(cut($line, 400)) . "\n";
        }
    }
    // "quote": multi-line text (a reply draft), kept line by line as a block quote.
    if (is_string($d['quote'] ?? null) && trim($d['quote']) !== '') {
        $q = '';
        foreach (explode("\n", trim(clean($d['quote']))) as $line) {
            $line = trim(str_replace("\t", ' ', $line));
            $q .= '> ' . ($line === '' ? "\u{200B}" : esc(cut($line, 1000))) . "\n";
        }
        $desc = rtrim($desc);
        $desc .= ($desc === '' ? '' : "\n") . $q;
    }
    $desc = rtrim($desc);
    // Discord allows 4096 characters; stop at a line break when possible.
    if (preg_match('/^.{0,3900}/us', $desc, $m) && strlen($m[0]) < strlen($desc)) {
        $cutAt = strrpos($m[0], "\n");
        $desc = ($cutAt !== false && $cutAt > 200 ? substr($m[0], 0, $cutAt) : $m[0]) . "\n…";
    }
    if ($desc !== '') {
        $e['description'] = $desc;
    }
    $fields = [];
    foreach (is_array($d['fields'] ?? null) ? array_slice($d['fields'], 0, 10) : [] as $f) {
        $name = is_array($f) ? one_line((string)($f['name'] ?? '')) : '';
        $value = is_array($f) ? one_line((string)($f['value'] ?? '')) : '';
        if ($name !== '' && $value !== '') {
            $fields[] = ['name' => cut($name, 250), 'value' => cut(esc($value), 1000), 'inline' => false];
        }
    }
    if ($fields) {
        $e['fields'] = $fields;
    }
    if (!$e) {
        return [];
    }
    $sender = is_array($d['sender'] ?? null) ? $d['sender'] : [];
    $email = strtolower(trim((string)($sender['email'] ?? '')));
    if (preg_match(EMAIL, $email)) {
        $name = one_line((string)($sender['name'] ?? ''));
        $author = ['name' => cut($name !== '' && $name !== $email ? "$name · $email" : $email, 250)];
        if (($icon = avatar_url($email)) !== null) {
            $author['icon_url'] = $icon;
        }
        $e['author'] = $author;
    } elseif (is_array($d['source'] ?? null) && ($name = one_line((string)($d['source']['name'] ?? ''))) !== '') {
        // Where it came from when it isn't an email (a website): the top line, linked.
        $e['author'] = ['name' => cut($name, 250)];
        if (($url = link_url($d['source']['url'] ?? null)) !== '') {
            $e['author']['url'] = $url;
        }
    }
    $e['color'] = color_for($id, $d['color'] ?? null);
    // When it happened (a post's publication time), else now.
    $when = is_string($d['time'] ?? null) && preg_match('/^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$/', $d['time'])
        ? strtotime($d['time']) : false;
    $e['timestamp'] = gmdate('Y-m-d\TH:i:s\Z', $when !== false && $when <= time() + 300 ? $when : time());
    return $e;
}

/**
 * The sender's picture: their Gravatar if they have one, else their mail
 * domain's logo (Google's favicon service). Gravatar only sees a SHA-256 hash
 * of the address and Google only the domain; Discord fetches the image.
 */
function avatar_url(string $email): ?string
{
    $hash = hash('sha256', $email);
    $cached = with_state(fn(array &$s) => $s['avatars'][$hash]['url'] ?? null, false);
    if (is_string($cached)) {
        return $cached;
    }
    $base = rtrim((string)config()['gravatar'], '/');
    $gravatar = "$base/$hash?s=128&d=404";
    [$status] = http_request('HEAD', $gravatar, ['User-Agent: email-board-relay/' . VERSION], null, 4);
    $domain = substr($email, strrpos($email, '@') + 1);
    $url = $status === 200 ? "$base/$hash?s=128"
        : 'https://www.google.com/s2/favicons?sz=128&domain=' . rawurlencode($domain);
    if ($status === 200 || $status === 404) {  // a real answer: remember it for a week
        with_state(function (array &$s) use ($hash, $url) {
            $s['avatars'][$hash] = ['url' => $url, 'at' => time()];
        });
    }
    return $url;
}

const BUTTON_ID = '/^[a-z]{1,12}:[A-Za-z0-9_.:\-]{1,80}$/';

/** Board buttons -> one Discord action row (max 5). */
function components(mixed $buttons): array
{
    if ($buttons === null || $buttons === []) {
        return [];
    }
    if (!is_array($buttons) || !array_is_list($buttons) || count($buttons) > 5) {
        fail(400, 'buttons must be a list of at most 5');
    }
    $styles = ['primary' => 1, 'secondary' => 2, 'success' => 3, 'danger' => 4];
    $row = [];
    foreach ($buttons as $b) {
        $id = is_array($b) ? (string)($b['id'] ?? '') : '';
        $label = is_array($b) ? cut(one_line((string)($b['label'] ?? '')), 80) : '';
        if (is_array($b) && isset($b['url'])) {  // a link button: opens the address, nothing comes back
            if (($url = link_url($b['url'])) === '' || $label === '') {
                fail(400, 'bad link button');
            }
            $row[] = ['type' => 2, 'style' => 5, 'label' => $label, 'url' => $url];
            continue;
        }
        if (!preg_match(BUTTON_ID, $id) || $label === '') {
            fail(400, 'bad button');
        }
        $row[] = ['type' => 2, 'style' => $styles[$b['style'] ?? 'secondary'] ?? 2, 'label' => $label, 'custom_id' => $id];
    }
    return [['type' => 1, 'components' => $row]];
}

function ago(int $seconds): string
{
    if ($seconds < 90) {
        return "$seconds s";
    }
    if ($seconds < 5400) {
        return intdiv($seconds, 60) . ' min';
    }
    if ($seconds < 172800) {
        return intdiv($seconds, 3600) . ' h';
    }
    return intdiv($seconds, 86400) . ' days';
}

// ---- Discord REST ------------------------------------------------------------

/** @return array{0:int,1:mixed} HTTP status (0 = network error) and decoded JSON body. */
function discord(string $method, string $path, ?array $json = null): array
{
    $cfg = config();
    $url = rtrim($cfg['discord_api'], '/') . $path;
    $body = $json === null ? null : json_encode($json, JSON_UNESCAPED_SLASHES | JSON_UNESCAPED_UNICODE);
    $headers = [
        'Authorization: Bot ' . $cfg['bot_token'],
        'User-Agent: DiscordBot (email-board-relay, ' . VERSION . ')',
        'Accept: application/json',
    ];
    if ($body !== null) {
        $headers[] = 'Content-Type: application/json';
    }
    for ($attempt = 0; ; $attempt++) {
        [$status, $raw] = http_request($method, $url, $headers, $body);
        $data = is_string($raw) && $raw !== '' ? json_decode($raw, true) : null;
        if ($status === 429 && $attempt === 0) {
            $wait = (float)($data['retry_after'] ?? 1);
            if ($wait <= 5) {
                usleep((int)(max(0.1, $wait) * 1e6));
                continue;
            }
        }
        if ($status < 200 || $status >= 300) {
            error_log("relay: Discord $method " . preg_replace('/\d{6,}/', '…', $path) . " -> $status");
        }
        return [$status, $data];
    }
}

/** @return array{0:int,1:?string} */
function http_request(string $method, string $url, array $headers, ?string $body, int $timeout = 20): array
{
    if (function_exists('curl_init')) {
        $ch = curl_init($url);
        curl_setopt_array($ch, [
            CURLOPT_CUSTOMREQUEST => $method,
            CURLOPT_RETURNTRANSFER => true,
            CURLOPT_HTTPHEADER => $headers,
            CURLOPT_CONNECTTIMEOUT => min(10, $timeout),
            CURLOPT_TIMEOUT => $timeout,
            CURLOPT_NOBODY => $method === 'HEAD',
        ]);
        if ($body !== null) {
            curl_setopt($ch, CURLOPT_POSTFIELDS, $body);
        }
        $raw = curl_exec($ch);
        $status = (int)curl_getinfo($ch, CURLINFO_RESPONSE_CODE);
        return [$raw === false ? 0 : $status, $raw === false ? null : (string)$raw];
    }
    $ctx = stream_context_create(['http' => [
        'method' => $method,
        'header' => implode("\r\n", $headers),
        'content' => $body ?? '',
        'ignore_errors' => true,
        'timeout' => $timeout,
    ]]);
    $raw = @file_get_contents($url, false, $ctx);
    $status = 0;
    foreach ($http_response_header ?? [] as $h) {
        if (preg_match('#^HTTP/\S+\s+(\d{3})#', $h, $m)) {
            $status = (int)$m[1];  // the last status line wins (after redirects)
        }
    }
    return [$raw === false ? 0 : $status, $raw === false ? null : $raw];
}

function dm_channel(): ?string
{
    $owner = (string)config()['owner_user_id'];
    // The cached channel is only valid for the owner it was opened with.
    [$ch, $for] = with_state(fn(array &$s) => [$s['dm_channel'], $s['dm_owner'] ?? null], false);
    if (is_string($ch) && $ch !== '' && $for === $owner) {
        return $ch;
    }
    [$status, $j] = discord('POST', '/users/@me/channels', ['recipient_id' => $owner]);
    if ($status !== 200 || !isset($j['id'])) {
        return null;
    }
    $id = (string)$j['id'];
    with_state(function (array &$s) use ($id, $owner) {
        $s['dm_channel'] = $id;
        $s['dm_owner'] = $owner;
    });
    return $id;
}

/**
 * Post to the owner's channel (config channel_id), or as a DM when none is set.
 * The message mentions the owner outside the embed, and only the owner gets pinged.
 */
function post(array $embed, array $components = [], ?string &$usedChannel = null, bool $silent = false): ?string
{
    $cfg = config();
    $owner = (string)$cfg['owner_user_id'];
    $ch = (string)$cfg['channel_id'] !== '' ? (string)$cfg['channel_id'] : dm_channel();
    if ($ch === null) {
        return null;
    }
    $usedChannel = $ch;
    $payload = $silent
        // No mention and SUPPRESS_NOTIFICATIONS (1 << 12): it shows up, but nothing pings.
        ? ['embeds' => [$embed], 'allowed_mentions' => ['parse' => []], 'flags' => 4096]
        : ['content' => "<@$owner>", 'embeds' => [$embed], 'allowed_mentions' => ['users' => [$owner]]];
    if ($components) {
        $payload['components'] = $components;
    }
    [$status, $j] = discord('POST', "/channels/$ch/messages", $payload);
    if ($status === 404 && (string)$cfg['channel_id'] === '') {
        with_state(function (array &$s) { $s['dm_channel'] = null; });  // DM channel gone: look it up again next time
    }
    return $status === 200 && isset($j['id']) ? (string)$j['id'] : null;
}

/** A notice from the relay itself (fixed text). */
function notice(string $title, string $text, string $color): ?string
{
    return post(['title' => $title, 'description' => $text, 'color' => COLORS[$color],
        'timestamp' => gmdate('Y-m-d\TH:i:s\Z')]);
}

// ---- board requests ----------------------------------------------------------

/**
 * Authenticate a request from the board and return its JSON body.
 * Signature: hex HMAC-SHA256(secret, "<unix time>\n<nonce>\n<endpoint>\n<body>")
 * in X-Board-Sig; the time in X-Board-Time; a fresh random nonce (32 hex
 * chars) in X-Board-Nonce. Each signature works once.
 */
function board_request(string $endpoint): array
{
    if (($_SERVER['REQUEST_METHOD'] ?? '') !== 'POST') {
        fail(405, 'POST only');
    }
    $body = (string)file_get_contents('php://input', false, null, 0, 65536);
    $ts = (string)($_SERVER['HTTP_X_BOARD_TIME'] ?? '');
    $nonce = strtolower((string)($_SERVER['HTTP_X_BOARD_NONCE'] ?? ''));
    $sig = strtolower((string)($_SERVER['HTTP_X_BOARD_SIG'] ?? ''));
    if (!preg_match('/^\d{9,11}$/', $ts) || !preg_match('/^[0-9a-f]{32}$/', $nonce) || !preg_match('/^[0-9a-f]{64}$/', $sig)) {
        fail(401, 'unauthorized');
    }
    $expected = hash_hmac('sha256', "$ts\n$nonce\n$endpoint\n$body", config()['board_secret']);
    if (!hash_equals($expected, $sig)) {
        fail(401, 'unauthorized');
    }
    $now = time();
    if (abs($now - (int)$ts) > MAX_SKEW) {
        fail(401, 'clock out of sync');
    }
    $data = json_decode($body, true);
    if (!is_array($data)) {
        fail(400, 'body must be a JSON object');
    }
    $probe = !empty($data['probe']);  // a check from the PC: doesn't count as the board checking in
    $fresh = with_state(function (array &$s) use ($sig, $now, $probe) {
        if (isset($s['nonces'][$sig])) {
            return false;
        }
        $s['nonces'][$sig] = $now;
        if (!$probe) {
            $s['last_seen'] = $now;
        }
        return true;
    });
    if (!$fresh) {
        fail(401, 'request already used');
    }
    return $data;
}

/**
 * send.php: {"id": "...", "title": "...", "lines": ["..."], "buttons": [{"id","label","style"}],
 *            optional "sender": {"name","email"}, "fields": [{"name","value"}], "color": "red|blue|green|orange|grey",
 *            "quote": "multi-line text", "silent": true (no ping; used for the summaries)}
 */
function handle_send(): never
{
    $d = board_request('send');
    $id = (string)($d['id'] ?? '');
    if (!preg_match('/^[A-Za-z0-9_.:\-]{1,64}$/', $id)) {
        fail(400, 'bad id');
    }
    if (!empty($d['edit'])) {
        handle_edit($id, $d);
    }
    if (!embed(['title' => $d['title'] ?? null, 'lines' => $d['lines'] ?? null, 'fields' => $d['fields'] ?? null,
        'quote' => $d['quote'] ?? null])) {
        fail(400, 'empty message');
    }
    $components = components($d['buttons'] ?? null);
    $prev = with_state(fn(array &$s) => $s['sent'][$id] ?? null, false);
    if (is_array($prev)) {
        reply(200, ['ok' => true, 'duplicate' => true, 'msg' => $prev['msg']]);
    }
    $ch = null;
    $msg = post(embed($d, $id), $components, $ch, !empty($d['silent']));
    if ($msg === null) {
        fail(502, 'Discord did not take the message; try again later');
    }
    // Messages with buttons may be edited later (buttons removed, "Sent"...): keep what they said.
    $keep = $components ? array_intersect_key($d, array_flip(EDITABLE)) : null;
    with_state(function (array &$s) use ($id, $msg, $ch, $keep) {
        $s['sent'][$id] = ['msg' => $msg, 'at' => time(), 'ch' => $ch] + ($keep !== null ? ['d' => $keep] : []);
    });
    reply(200, ['ok' => true, 'msg' => $msg]);
}

const EDITABLE = ['title', 'lines', 'fields', 'color', 'quote', 'sender', 'buttons', 'url', 'source', 'time'];

/**
 * send.php with "edit": true: change a message sent earlier under the same id.
 * Keys given replace the old ones; buttons default to none. A message the
 * relay no longer knows (older than 3 days) is skipped with ok.
 */
function handle_edit(string $id, array $d): never
{
    $prev = with_state(fn(array &$s) => $s['sent'][$id] ?? null, false);
    if (!is_array($prev) || empty($prev['ch']) || !is_array($prev['d'] ?? null)) {
        reply(200, ['ok' => true, 'gone' => true]);
    }
    $m = $prev['d'];
    foreach (EDITABLE as $k) {
        if (array_key_exists($k, $d)) {
            $m[$k] = $d[$k];
        }
    }
    if (!array_key_exists('buttons', $d)) {
        $m['buttons'] = [];
    }
    $components = components($m['buttons']);
    $e = embed($m, $id);
    if (!$e) {
        fail(400, 'empty message');
    }
    [$status] = discord('PATCH', "/channels/{$prev['ch']}/messages/{$prev['msg']}",
        ['embeds' => [$e], 'components' => $components]);
    if ($status === 404) {
        reply(200, ['ok' => true, 'gone' => true]);
    }
    if ($status !== 200) {
        fail(502, 'Discord did not take the edit; try again later');
    }
    with_state(function (array &$s) use ($id, $m) {
        if (isset($s['sent'][$id])) {
            $s['sent'][$id]['d'] = $m;
        }
    });
    reply(200, ['ok' => true, 'edited' => true]);
}

/** poll.php: {"ack": <last seq handled>, "wait": <seconds, optional>} -> {"events": [...]} */
function handle_poll(): never
{
    $d = board_request('poll');
    $cfg = config();
    if (!empty($d['probe'])) {
        [$seen, $queued] = with_state(fn(array &$s) => [(int)$s['last_seen'], count($s['queue'])], false);
        reply(200, ['ok' => true, 'probe' => true, 'version' => VERSION, 'board_last_seen' => $seen, 'queued' => $queued,
            'sodium' => function_exists('sodium_crypto_sign_verify_detached'), 'now' => time()]);
    }
    $ack = (int)($d['ack'] ?? 0);
    $wait = max(0, min((int)$cfg['poll_wait'], (int)($d['wait'] ?? $cfg['poll_wait'])));
    set_time_limit($wait + 30);
    with_state(function (array &$s) use ($ack) {
        // An ack above our own counter means this relay's state was reset since the
        // board last polled: it refers to nothing here, so it must not hide new events.
        if ($ack > (int)$s['seq']) {
            return;
        }
        $s['queue'] = array_values(array_filter($s['queue'], fn($e) => (int)$e['seq'] > $ack));
    });
    $end = microtime(true) + $wait;
    while (true) {
        $events = with_state(fn(array &$s) => array_slice($s['queue'], 0, POLL_BATCH), false);
        if ($events || microtime(true) >= $end) {
            break;
        }
        usleep(400000);
    }
    with_state(function (array &$s) { $s['last_seen'] = time(); });
    reply(200, ['ok' => true, 'events' => $events, 'now' => time()]);
}

// ---- Discord interactions ------------------------------------------------------

function ephemeral(string $text): never
{
    reply(200, ['type' => 4, 'data' => ['content' => $text, 'flags' => 64, 'allowed_mentions' => ['parse' => []]]]);
}

function board_note(): string
{
    $seen = (int)with_state(fn(array &$s) => $s['last_seen'], false);
    $age = time() - $seen;
    if ($seen === 0) {
        return 'The board hasn\'t connected yet; it will get this when it does.';
    }
    return $age <= ONLINE_WITHIN ? 'The board will pick it up in a few seconds.'
        : 'The board was last seen ' . ago($age) . ' ago; it will get this when it\'s back.';
}

/** Queue an event for the board. Returns false if this interaction was already handled. */
function enqueue(string $interactionId, array $event): bool
{
    // Discord's signed original: the board checks the signature itself, so a
    // relay that was taken over can't make up presses.
    $event += $GLOBALS['signed'] ?? [];
    return with_state(function (array &$s) use ($interactionId, $event) {
        $now = time();
        if (isset($s['interactions'][$interactionId])) {
            return false;
        }
        $s['interactions'][$interactionId] = $now;
        $event['seq'] = ++$s['seq'];
        $event['at'] = $now;
        $s['queue'][] = $event;
        if (count($s['queue']) > MAX_QUEUE) {
            $s['queue'] = array_slice($s['queue'], -MAX_QUEUE);
        }
        prune($s, $now);
        return true;
    });
}

/** Find a component by custom_id anywhere in a component tree. */
function find_component(mixed $tree, string $customId): ?array
{
    if (!is_array($tree)) {
        return null;
    }
    if (($tree['custom_id'] ?? null) === $customId) {
        return $tree;
    }
    foreach ($tree as $child) {
        if (is_array($child) && ($found = find_component($child, $customId)) !== null) {
            return $found;
        }
    }
    return null;
}

/** discord.php: Discord's Interactions Endpoint. */
function handle_discord(): never
{
    $cfg = config();
    if (($_SERVER['REQUEST_METHOD'] ?? '') !== 'POST') {
        fail(405, 'POST only');
    }
    if (!function_exists('sodium_crypto_sign_verify_detached')) {
        fail(500, 'PHP sodium extension is missing');
    }
    $body = (string)file_get_contents('php://input', false, null, 0, 262144);
    $sig = strtolower((string)($_SERVER['HTTP_X_SIGNATURE_ED25519'] ?? ''));
    $ts = (string)($_SERVER['HTTP_X_SIGNATURE_TIMESTAMP'] ?? '');
    if (!preg_match('/^[0-9a-f]{128}$/', $sig) || !preg_match('/^\d{9,11}$/', $ts)
        || !sodium_crypto_sign_verify_detached(hex2bin($sig), $ts . $body, hex2bin($cfg['discord_public_key']))) {
        fail(401, 'invalid request signature');
    }
    if (abs(time() - (int)$ts) > MAX_SKEW) {
        fail(401, 'stale request');
    }
    $i = json_decode($body, true);
    if (!is_array($i)) {
        fail(400, 'bad json');
    }
    $GLOBALS['signed'] = ['raw' => base64_encode($body), 'sig' => $sig, 'ts' => $ts];
    $type = (int)($i['type'] ?? 0);
    if ($type === 1) {
        reply(200, ['type' => 1]);  // PING from Discord when the endpoint is registered
    }
    if ((string)($i['application_id'] ?? '') !== (string)$cfg['application_id']) {
        fail(401, 'wrong application');
    }
    $user = (string)($i['member']['user']['id'] ?? $i['user']['id'] ?? '');
    if ($user !== (string)$cfg['owner_user_id']) {
        ephemeral('This bot only takes orders from its owner.');
    }
    $iid = (string)($i['id'] ?? '');
    if (!preg_match('/^\d{5,25}$/', $iid)) {
        fail(400, 'bad interaction');
    }
    $data = is_array($i['data'] ?? null) ? $i['data'] : [];

    if ($type === 2) {  // slash command
        $name = (string)($data['name'] ?? '');
        if ($name === 'status') {
            $seen = (int)with_state(fn(array &$s) => $s['last_seen'], false);
            $age = time() - $seen;
            ephemeral($seen === 0 ? 'The email board hasn\'t connected yet.'
                : ($age <= ONLINE_WITHIN ? 'The email board is online.' : 'The email board is offline; last seen ' . ago($age) . ' ago.'));
        }
        if (!in_array($name, ['pause', 'resume', 'tidy', 'update', 'briefing'], true)) {
            ephemeral('Unknown command.');
        }
        if (!enqueue($iid, ['type' => 'command', 'name' => $name])) {
            ephemeral('Already received.');
        }
        $said = ['pause' => 'Pausing AI work. ', 'resume' => 'Resuming AI work. ', 'tidy' => 'Tidying Gmail Drafts. ',
                 'update' => 'Checking for a firmware update. ', 'briefing' => 'Putting your briefing together. '];
        ephemeral($said[$name] . board_note());
    }

    if ($type === 3) {  // button
        $cid = (string)($data['custom_id'] ?? '');
        if (!preg_match(BUTTON_ID, $cid)) {
            ephemeral('Unknown button.');
        }
        if (str_starts_with($cid, 'ask:')) {
            // Open a text box; its answer arrives as a modal submit (type 5).
            $label = (string)(find_component($i['message']['components'] ?? null, $cid)['label'] ?? 'Your text');
            // A reply draft: the context is optional; left empty, the draft is written from the email alone.
            $draft = str_starts_with($cid, 'ask:draft:');
            $box = ['type' => 4, 'custom_id' => 'text', 'style' => 2, 'max_length' => 2000];
            $box += $draft
                ? ['label' => 'Context (optional)', 'required' => false,
                   'placeholder' => 'What to say, facts to include, tone. Leave empty to draft from the email alone.']
                : ['label' => 'Text', 'min_length' => 1, 'required' => true];
            reply(200, ['type' => 9, 'data' => [
                'custom_id' => $cid,
                'title' => cut(one_line($label), 40),
                'components' => [['type' => 1, 'components' => [$box]]],
            ]]);
        }
        if (!enqueue($iid, ['type' => 'button', 'id' => $cid, 'msg' => (string)($i['message']['id'] ?? '')])) {
            ephemeral('Already received.');
        }
        ephemeral('Got it. ' . board_note());
    }

    if ($type === 5) {  // text box submitted
        $cid = (string)($data['custom_id'] ?? '');
        $text = (string)(find_component($data['components'] ?? null, 'text')['value'] ?? '');
        if (!preg_match(BUTTON_ID, $cid) || (trim($text) === '' && !str_starts_with($cid, 'ask:draft:'))) {
            ephemeral('Nothing to send.');
        }
        if (!enqueue($iid, ['type' => 'text', 'id' => $cid, 'text' => cut(clean($text), 2000)])) {
            ephemeral('Already received.');
        }
        ephemeral('Sent. ' . board_note());
    }

    fail(400, 'unsupported interaction');
}

// ---- cron --------------------------------------------------------------------

function register_commands(): bool
{
    $cmds = array_map(fn($c) => $c + ['type' => 1, 'contexts' => [0, 1], 'integration_types' => [0]], SLASH_COMMANDS);
    [$status] = discord('PUT', '/applications/' . config()['application_id'] . '/commands', $cmds);
    if ($status !== 200) {
        return false;
    }
    with_state(function (array &$s) { $s['commands_version'] = COMMANDS_VERSION; });
    return true;
}

/** cron.php, every minute: offline watchdog, slash-command registration, cleanup. */
function run_cron(): void
{
    $cfg = config();
    $now = time();
    [$seen, $warned, $cmdVersion] = with_state(fn(array &$s) => [(int)$s['last_seen'], (bool)$s['warned'], (int)$s['commands_version']], false);
    $log = fn(string $m) => print('[' . date('c') . "] $m\n");

    if ($cmdVersion !== COMMANDS_VERSION) {
        $log(register_commands() ? 'slash commands registered' : 'slash command registration failed; will retry');
    }
    $age = $now - $seen;
    if ($seen > 0 && !$warned && $age > (int)$cfg['offline_after']) {
        if (notice('The email board is offline', 'Last seen ' . ago($age) . ' ago. New mail isn\'t being sorted until it\'s back.', 'orange')) {
            with_state(function (array &$s) { $s['warned'] = true; });
            $log('sent offline warning');
        }
    } elseif ($warned && $age <= ONLINE_WITHIN) {
        if (notice('The email board is back online', 'New mail is being sorted again.', 'green')) {
            with_state(function (array &$s) { $s['warned'] = false; });
            $log('sent back-online notice');
        }
    }
    with_state(function (array &$s) use ($now) { prune($s, $now); });
}

// ---- the Echo: Greek speech (Azure) played through Voice Monkey -------------------

const SAY_MAX_AGE = 600;        // seconds: an announcement older than this isn't said any more
const AUDIO_KEEP = 3 * 3600;    // seconds the audio files stay for the Echo to fetch
const SAY_PARTS_MAX = 12;
const SAY_TEXT_MAX = 2500;      // bytes of text in one announcement

/** The SSML for Azure: each part in its own voice (Greek or English). Null if there is nothing to say. */
function ssml(mixed $parts, array $cfg): ?string
{
    if (!is_array($parts)) {
        return null;
    }
    $voices = ['el' => (string)($cfg['voice_el'] ?? 'el-GR-AthinaNeural'), 'en' => (string)($cfg['voice_en'] ?? 'en-US-JennyNeural')];
    $out = '';
    $total = 0;
    foreach (array_slice($parts, 0, SAY_PARTS_MAX) as $p) {
        if (!is_array($p)) {
            continue;
        }
        $lang = ($p['lang'] ?? 'el') === 'en' ? 'en' : 'el';
        $text = trim(one_line(clean((string)($p['text'] ?? ''))));
        if ($text === '') {
            continue;
        }
        $text = cut($text, max(0, SAY_TEXT_MAX - $total));
        $total += strlen($text);
        $xml = htmlspecialchars($text, ENT_XML1 | ENT_QUOTES, 'UTF-8');
        $out .= '<voice name="' . htmlspecialchars($voices[$lang], ENT_XML1 | ENT_QUOTES, 'UTF-8') . '">' . $xml
            . '<break time="300ms"/></voice>';
        if ($total >= SAY_TEXT_MAX) {
            break;
        }
    }
    if ($out === '') {
        return null;
    }
    return '<speak version="1.0" xmlns="http://www.w3.org/2001/10/synthesis" xml:lang="el-GR">' . $out . '</speak>';
}

/**
 * say.php: {"id": "...", "made": unix time, "alarm": bool, "parts": [{"lang": "el|en", "text": "..."}]}
 * Azure turns the text into an MP3 (Greek and English voices), kept in www/relay/audio/ under a random
 * name; Voice Monkey plays it on the Echo. Always 200 once the board is verified, with ok/error, so a
 * failed announcement never holds up the board's queue.
 */
function handle_say(string $publicDir): never
{
    $d = board_request('say');
    $cfg = config();
    foreach (['voicemonkey_token', 'voicemonkey_device', 'azure_key', 'azure_region'] as $k) {
        if (trim((string)($cfg[$k] ?? '')) === '') {
            reply(200, ['ok' => false, 'error' => "the relay has no $k yet (add it to .env, then: python manage.py relay upload)"]);
        }
    }
    if (time() - (int)($d['made'] ?? 0) > SAY_MAX_AGE) {
        reply(200, ['ok' => false, 'error' => 'too old to say now']);
    }
    $music = trim((string)($cfg['voicemonkey_music'] ?? ''));
    if (!empty($d['music'])) {
        // After the wake-up briefing: fire the Voice Monkey trigger whose Alexa Routine plays the music.
        if ($music === '') {
            reply(200, ['ok' => false, 'error' => 'the relay has no voicemonkey_music trigger (VOICEMONKEY_MUSIC_TRIGGER in .env)']);
        }
        [$code, $raw] = http_request('POST', (string)($cfg['voicemonkey_trigger_url'] ?? 'https://api-v3.voicemonkey.io/trigger'), [
            'Content-Type: application/json',
            'User-Agent: mail-board-relay',
        ], json_encode(['token' => $cfg['voicemonkey_token'], 'device' => $music]), 20);
        $ans = is_string($raw) ? json_decode($raw, true) : null;
        if ($code !== 200 || !is_array($ans) || empty($ans['success'])) {
            $err = is_array($ans) ? (string)($ans['error'] ?? '') : '';
            reply(200, ['ok' => false, 'error' => cut("Voice Monkey trigger answered HTTP $code" . ($err !== '' ? " ($err)" : ''), 160)]);
        }
        reply(200, ['ok' => true, 'music' => true]);
    }
    $ssml = ssml($d['parts'] ?? null, $cfg);
    if ($ssml === null) {
        reply(200, ['ok' => false, 'error' => 'nothing to say']);
    }
    $region = strtolower((string)$cfg['azure_region']);
    if (!preg_match('/^[a-z0-9]{3,30}$/', $region)) {
        reply(200, ['ok' => false, 'error' => 'the Azure region doesn\'t look right']);
    }

    // Old audio goes first.
    $dir = $publicDir . '/audio';
    if (!is_dir($dir)) {
        @mkdir($dir, 0755, true);
    }
    foreach (glob($dir . '/*.mp3') ?: [] as $f) {
        if (filemtime($f) < time() - AUDIO_KEEP) {
            @unlink($f);
        }
    }

    // 48 kbit/s, 24 kHz MP3: what Alexa plays.
    $ttsUrl = (string)($cfg['azure_url'] ?? "https://$region.tts.speech.microsoft.com/cognitiveservices/v1");
    [$code, $mp3] = http_request('POST', $ttsUrl, [
        'Ocp-Apim-Subscription-Key: ' . $cfg['azure_key'],
        'Content-Type: application/ssml+xml',
        'X-Microsoft-OutputFormat: audio-24khz-48kbitrate-mono-mp3',
        'User-Agent: mail-board-relay',
    ], $ssml, 30);
    if ($code !== 200 || $mp3 === null || strlen($mp3) < 200) {
        reply(200, ['ok' => false, 'error' => "Azure speech answered HTTP $code"]);
    }
    // The wake-up alarm: the long alarm sound (public/alarm.mp3, same MP3 format) right before
    // the briefing, in one file. MP3 frames simply follow each other.
    $alarm = !empty($d['alarm']);
    $alarmFile = $publicDir . '/alarm.mp3';
    $alarmSound = $alarm && is_file($alarmFile);
    if ($alarmSound) {
        $mp3 = (string)file_get_contents($alarmFile) . $mp3;
    }
    $seconds = (int)ceil(strlen($mp3) * 8 / 48000);  // 48 kbit/s
    $name = bin2hex(random_bytes(16)) . '.mp3';
    if (@file_put_contents("$dir/$name", $mp3) === false) {
        reply(200, ['ok' => false, 'error' => 'couldn\'t save the audio on the hosting']);
    }
    $base = rtrim((string)($cfg['public_url'] ?? ''), '/');
    if ($base === '') {
        $host = (string)($_SERVER['HTTP_HOST'] ?? '');
        if (!preg_match('/^[A-Za-z0-9.\-]{1,190}(:\d{1,5})?$/', $host)) {
            reply(200, ['ok' => false, 'error' => 'unknown host name; set public_url in config.php']);
        }
        $base = 'https://' . $host . rtrim(strtr(dirname((string)($_SERVER['SCRIPT_NAME'] ?? '/')), '\\', '/'), '/');
    }

    $vm = [
        'token' => $cfg['voicemonkey_token'],
        'device' => $cfg['voicemonkey_device'],
        'audio' => "$base/audio/$name",
        'no_bg' => true,
    ];
    if ($alarm && (!$alarmSound || trim((string)($cfg['alarm_chime'] ?? '')) !== '')) {
        $vm['chime'] = (string)($cfg['alarm_chime'] ?? 'soundbank://soundlibrary/alarms/air_horns/air_horn_01');
    }
    [$code, $raw] = http_request('POST', (string)($cfg['voicemonkey_url'] ?? 'https://api-v3.voicemonkey.io/announce'), [
        'Content-Type: application/json',
        'User-Agent: mail-board-relay',
    ], json_encode($vm), 20);
    $ans = is_string($raw) ? json_decode($raw, true) : null;
    if ($code !== 200 || !is_array($ans) || empty($ans['success'])) {
        $err = is_array($ans) ? (string)($ans['error'] ?? '') : '';
        reply(200, ['ok' => false, 'error' => cut("Voice Monkey answered HTTP $code" . ($err !== '' ? " ($err)" : ''), 160)]);
    }
    $out = ['ok' => true, 'bytes' => strlen($mp3), 'seconds' => $seconds];
    if ($alarm && !empty($d['first']) && $music !== '') {
        $out['music_after'] = $seconds + 4;  // the board fires the music once this has played
    }
    reply(200, $out);
}

// ---- call.php / pc.php: a phone call from the PC for an alert that can't wait --------

const ALERT_MAX_AGE = 600;   // seconds: an alert older than this isn't phoned about any more
const PC_FRESH = 90;         // the PC's call server counts as on if it checked in this recently

/**
 * call.php (board): {"made": unix time, "text": "what to say"}. The relay places no call and
 * holds no telephony key: it keeps the alert for the PC's call server, which collects it
 * (pc.php) and phones the owner. ok = the PC is on to make the call.
 */
function handle_call(): never
{
    $d = board_request('call');
    $now = time();
    $made = (int)($d['made'] ?? 0);
    if ($now - $made > ALERT_MAX_AGE) {
        reply(200, ['ok' => false, 'error' => 'too old to call about now']);
    }
    $text = cut(one_line((string)($d['text'] ?? '')), 300);
    if (trim($text) === '') {
        reply(200, ['ok' => false, 'error' => 'nothing to say']);
    }
    $pcSeen = with_state(function (array &$s) use ($now, $made, $text) {
        $s['alerts'] = array_values(array_filter($s['alerts'] ?? [], fn($a) => $now - (int)$a['made'] < ALERT_MAX_AGE));
        if (count($s['alerts']) >= 5) {
            array_shift($s['alerts']);
        }
        $s['alerts'][] = ['id' => bin2hex(random_bytes(8)), 'made' => $made, 'text' => $text];
        return (int)($s['pc_seen'] ?? 0);
    });
    if ($now - $pcSeen >= PC_FRESH) {
        reply(200, ['ok' => false, 'queued' => true,
                    'error' => 'the PC is off (its call server isn\'t running), so no phone call; it calls if it starts within 10 minutes']);
    }
    reply(200, ['ok' => true, 'queued' => true]);
}

/** pc.php (the PC's call server, signed with the same secret, "probe": true): collect the waiting alerts. */
function handle_pc(): never
{
    board_request('pc');
    $now = time();
    $alerts = with_state(function (array &$s) use ($now) {
        $s['pc_seen'] = $now;
        $out = array_values(array_filter($s['alerts'] ?? [], fn($a) => $now - (int)$a['made'] < ALERT_MAX_AGE));
        $s['alerts'] = [];
        return $out;
    });
    reply(200, ['ok' => true, 'alerts' => $alerts]);
}
