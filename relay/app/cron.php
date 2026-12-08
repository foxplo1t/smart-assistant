<?php
// Run every minute by the hosting's Cron module:
// * * * * * php /home/container/relay-app/cron.php >> /home/container/logs/relay-cron.log 2>&1
if (PHP_SAPI !== 'cli') {
    exit;
}
require __DIR__ . '/lib.php';
relay\run_cron();
