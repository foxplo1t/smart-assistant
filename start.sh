#!/usr/bin/env bash
# Start server + cloudflared tunnel + a new window running `claude`.
# Usage: ./start.sh [--no-claude] [PROJECT_DIR]   (default project dir: where you run it)
set -e
CALLER_DIR="$(pwd -W 2>/dev/null || pwd)"
cd "$(dirname "$0")"
args=(); dir=""
for a in "$@"; do if [ "$a" = "--no-claude" ]; then args+=("$a"); else dir="$a"; fi; done
[ -z "$dir" ] && dir="$CALLER_DIR"
[ -d "$dir" ] && dir="$(cd "$dir" && (pwd -W 2>/dev/null || pwd))"
exec ./.venv/Scripts/python.exe manage.py start "${args[@]}" "$dir"
