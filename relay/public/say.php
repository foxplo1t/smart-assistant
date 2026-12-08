<?php
// Public endpoint; the code lives outside the web root (see relay/README.md).
// The spoken audio is kept for a few hours in ./audio/ (random names) for the Echo to fetch.
require (getenv('RELAY_HOME', true) ?: dirname(__DIR__, 2) . '/relay-app') . '/lib.php';
relay\handle_say(__DIR__);
