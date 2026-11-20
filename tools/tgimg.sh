#!/usr/bin/env bash
# Send an image to a Telegram chat via the Bot API directly.
# Needed because `hermes send --to telegram:... "MEDIA:path"` currently reports
# success (with a message_id) but the photo never lands -- only text does.
#   usage: tools/tgimg.sh <file> [caption] [chat_id]
set -euo pipefail
file="$1"; caption="${2:-}"; chat="${3:-8636214214}"
tok=$(grep -h '^TELEGRAM_BOT_TOKEN=' /home/hermes/.hermes/.env | cut -d= -f2- | tr -d '"' | head -1)
[ -n "$tok" ] || { echo "no TELEGRAM_BOT_TOKEN in ~/.hermes/.env" >&2; exit 1; }
curl -sS -F "chat_id=$chat" -F "caption=$caption" -F "photo=@$file" \
  "https://api.telegram.org/bot$tok/sendPhoto" \
  | python3 -c 'import json,sys; d=json.load(sys.stdin); print("sent", d["result"]["message_id"]) if d.get("ok") else sys.exit("failed: "+str(d.get("description")))'
