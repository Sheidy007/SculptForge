#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Run inside an authorized adb shell. No root, network, or app-private file reads.
# Each command is independent; the opted-in provider owns the live socket.
set -eu
uri=content://org.sculptforge.app.adbbridge
send() {
    [ "$#" -eq 1 ] || { echo "send requires one JSON argument" >&2; exit 2; }
    arg=$(printf '%s' "$1" | base64 | tr -d '\r\n')
    reply=$(content call --uri "$uri" --method send --arg "$arg")
    printf '%s\n' "$reply"
    case "$reply" in *status=queued*) ;; *) exit 1 ;; esac
}
case "${1:-}" in
    status|open|close|poll)
        content call --uri "$uri" --method "$1" ;;
    hello)
        send '{"hello":"sculptforge-live","v":1,"client":"Android MCP"}' ;;
    send)
        shift; send "$@" ;;
    recv)
        content read --uri "$uri/reply" ;;
    png)
        content read --uri "$uri/image" ;;
    *)
        echo "usage: sf-adb-live.sh status|open|hello|send JSON|poll|recv|png|close" >&2
        exit 2 ;;
esac
