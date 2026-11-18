#!/usr/bin/env bash
set -eo pipefail

HOST="${SNAPCAST_HOST:-localhost}"
PORT="${SNAPCAST_PORT:-1705}"

usage() {
    echo "Usage: $0 list"
    echo "       $0 <stream_id> [target]"
    echo
    echo "Switches Snapcast's active source live, without restarting snapserver."
    echo "<target> can be a group id, a client id, a client hostname, or a client's"
    echo "friendly name (as shown by 'list') -- clients resolve to their group."
    echo "With no target, <stream_id> is applied to every group."
    exit 1
}

command -v jq &>/dev/null || { echo "jq is required: sudo apt-get install -y jq" >&2; exit 1; }
command -v nc &>/dev/null || { echo "nc (netcat-openbsd) is required: sudo apt-get install -y netcat-openbsd" >&2; exit 1; }

rpc() {
    printf '%s\n' "$1" | nc -q1 "$HOST" "$PORT"
}

STATUS="$(rpc '{"id":1,"jsonrpc":"2.0","method":"Server.GetStatus"}')"

if [ -z "${1:-}" ] || [ "$1" = "list" ]; then
    if [ "${2:-}" = "--json" ]; then
        echo "$STATUS" | jq '{
            streams: [.result.server.streams[].id],
            groups: [.result.server.groups[] | {
                id, name, stream_id,
                clients: [.clients[]? | {id, host: .host.name, name: .config.name, connected}]
            }]
        }'
        exit 0
    fi

    echo "Streams:"
    echo "$STATUS" | jq -r '.result.server.streams[] | "  \(.id)"'
    echo
    echo "Groups:"
    echo "$STATUS" | jq -r '.result.server.groups[] |
        "  \(.id)  (name: \(.name // "-"), current stream: \(.stream_id))" as $g |
        [$g] + [.clients[]? | "      client: \(.id)  host: \(.host.name)  name: \(.config.name // "-")"] | .[]'
    [ "${1:-}" = "list" ] && exit 0
    usage
fi

STREAM_ID="$1"
TARGET="${2:-}"

if ! echo "$STATUS" | jq -e --arg s "$STREAM_ID" '.result.server.streams[] | select(.id == $s)' >/dev/null; then
    echo "Unknown stream '$STREAM_ID'. Run '$0 list' to see available streams." >&2
    exit 1
fi

resolve_group() {
    local target="$1"
    local gid
    gid="$(echo "$STATUS" | jq -r --arg t "$target" \
        '.result.server.groups[] | select(.id == $t) | .id' | head -n1)"
    if [ -n "$gid" ]; then
        echo "$gid"
        return
    fi
    # A hostname/name can match several clients (stale entries from earlier
    # MACs/reinstalls each keep their own group), so prefer a connected one
    echo "$STATUS" | jq -r --arg t "$target" \
        '[.result.server.groups[] as $g
          | $g.clients[]?
          | select(.id == $t or .host.name == $t or .config.name == $t)
          | {gid: $g.id, connected}]
         | sort_by(.connected | not) | .[0].gid // empty'
}

if [ -n "$TARGET" ]; then
    GID="$(resolve_group "$TARGET")"
    if [ -z "$GID" ]; then
        echo "No group or client matching '$TARGET'. Run '$0 list' to see ids/names." >&2
        exit 1
    fi
    GROUP_IDS=("$GID")
else
    mapfile -t GROUP_IDS < <(echo "$STATUS" | jq -r '.result.server.groups[].id')
fi

for gid in "${GROUP_IDS[@]}"; do
    REQ="$(jq -nc --arg id "$gid" --arg sid "$STREAM_ID" \
        '{id:1,jsonrpc:"2.0",method:"Group.SetStream",params:{id:$id,stream_id:$sid}}')"
    RESP="$(rpc "$REQ")"
    if echo "$RESP" | jq -e '.error' >/dev/null 2>&1; then
        echo "Group $gid -> $STREAM_ID failed: $(echo "$RESP" | jq -c '.error')" >&2
    else
        echo "Group $gid -> $STREAM_ID"
    fi
done
