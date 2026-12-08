<?php
// Copy to config.php (same folder, outside the web root) and fill in.
// `python manage.py relay config` writes config.php for you from .env.
return [
    'board_secret' => '',        // 64 random hex chars, shared with the board
    'bot_token' => '',           // Discord developer portal > Bot > Reset Token
    'discord_public_key' => '',  // Discord developer portal > General Information > Public Key
    'application_id' => '',      // Discord developer portal > General Information > Application ID
    'owner_user_id' => '',       // your Discord user ID (Developer Mode > right-click yourself > Copy User ID)
    // Optional:
    // 'channel_id' => '',       // post in this server channel instead of DMs (DISCORD_CHANNEL_ID in .env)
    // 'poll_wait' => 25,        // seconds poll.php waits for a button press
    // 'offline_after' => 600,   // seconds of silence before the "board offline" DM
];
