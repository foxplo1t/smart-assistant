#!/usr/bin/env bash
# Stop the server, tunnel and the call-me claude window.
cd "$(dirname "$0")" && exec ./.venv/Scripts/python.exe manage.py stop
