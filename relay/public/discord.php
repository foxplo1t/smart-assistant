<?php
// Public endpoint; the code lives outside the web root (see relay/README.md).
require (getenv('RELAY_HOME', true) ?: dirname(__DIR__, 2) . '/relay-app') . '/lib.php';
relay\handle_discord();
