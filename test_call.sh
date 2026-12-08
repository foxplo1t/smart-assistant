#!/usr/bin/env bash
# Place a real test call: ./test_call.sh "This is a test, say anything"
cd "$(dirname "$0")" && exec ./.venv/Scripts/python.exe manage.py test "$@"
