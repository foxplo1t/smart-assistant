<?php
// Public endpoint; the code lives outside the web root (see relay/README.md).
// The board leaves an alert here for the PC's call server to phone about (no call is placed here).
require (getenv('RELAY_HOME', true) ?: dirname(__DIR__, 2) . '/relay-app') . '/lib.php';
relay\handle_call();
