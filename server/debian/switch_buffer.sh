set -eo pipefail

if [ "$1" = "low_latency" ]; then
    sudo cp $(dirname "$0")/conf/snapserver_low_latency.conf /etc/snapserver.conf
    echo "Switched to low latency configuration"
    echo "low_latency" > $(dirname "$0")/latency_mode
elif [ "$1" = "super_low_latency" ]; then
    sudo cp $(dirname "$0")/conf/snapserver_super_low_latency.conf /etc/snapserver.conf
    echo "Switched to super low latency configuration"
    echo "super_low_latency" > $(dirname "$0")/latency_mode
elif [ "$1" = "ultra_low_latency" ]; then
    sudo cp $(dirname "$0")/conf/snapserver_ultra_low_latency.conf /etc/snapserver.conf
    echo "Switched to ultra low latency configuration"
    echo "ultra_low_latency" > $(dirname "$0")/latency_mode
elif [ "$1" = "stable_sync" ]; then
    sudo cp $(dirname "$0")/conf/snapserver_stable_sync.conf /etc/snapserver.conf
    echo "Switched to stable sync configuration"
    echo "stable_sync" > $(dirname "$0")/latency_mode
else
    echo "Usage: $0 {low_latency|super_low_latency|ultra_low_latency|stable_sync}"
    exit 1
fi

# restart the snapserver service to apply the new configuration
sudo systemctl restart snapserver