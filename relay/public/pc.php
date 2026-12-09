<?php
// Public endpoint; the code lives outside the web root (see relay/README.md).
// The PC's call server collects the alerts the board left (call.php) and phones the owner.
require (getenv('RELAY_HOME', true) ?: dirname(__DIR__, 2) . '/relay-app') . '/lib.php';
relay\handle_pc();
