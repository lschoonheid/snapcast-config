#!/bin/bash

FIFO="/tmp/snapfifo"
SOX_LOG="/tmp/sox.log"
SNAPSERVER_LOG="/tmp/snapserver.log"

# Ensure FIFO exists
[ -p "$FIFO" ] || mkfifo "$FIFO"

# Cleanup any running instances
pkill -f "sox .*BlackHole"
pkill snapserver

restart_stream() {
    echo "Launching Snapserver..." >> "$SNAPSERVER_LOG"
    /opt/homebrew/bin/snapserver >> "$SNAPSERVER_LOG" 2>&1 &
    SNAPSERVER_PID=$!

    echo "Launching SoX..." >> "$SOX_LOG"
    /opt/homebrew/bin/sox --buffer 2048 --multi-threaded  -t coreaudio "BlackHole 2ch" \
        -b 32 -r 48000 -L -c 2 -e signed-integer -t raw - > "$FIFO" 2>> "$SOX_LOG" &
    SOX_PID=$!

    echo "[stream] Started with PIDs: SoX=$SOX_PID, Snapserver=$SNAPSERVER_PID"
}

kill_stream() {
    kill $SNAPSERVER_PID 2>/dev/null
    kill $SOX_PID 2>/dev/null
    sleep 1
}

# Monitor function that checks for "buffer overrun" in log
monitor_log() {
    tail -Fn0 "$SOX_LOG" | \
    while read line; do
        echo "$line" | grep -q "buffer overrun"
        if [ $? -eq 0 ]; then
            echo "[monitor] Buffer overrun detected. Restarting..." >> "$SOX_LOG"
            kill_stream
            restart_stream
        fi
    done
}

# Start the stream and monitor
restart_stream
# Not monitoring because SoX recovers by itself now
# monitor_log
tail -Fn0 "$SNAPSERVER_LOG"
