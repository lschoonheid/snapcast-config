set -eo pipefail

if command -v snapserver &>/dev/null; then
    echo "Snapclient is already installed, skipping."
else
    # Install snapserver on Debian-based systems (e.g. Raspberry Pi OS)
    sudo apt-get update && sudo apt-get install -y curl git
    wget https://github.com/snapcast/snapcast/releases/download/v0.35.0/snapserver_0.35.0-1_arm64_trixie_with-pipewire.deb
    sudo apt install -y ./snapserver_0.35.0-1_arm64_trixie_with-pipewire.deb 
    rm snapserver_0.35.0-1_arm64_trixie_with-pipewire.deb # Remove the downloaded .deb file
fi

# move the config file to the correct location
sudo mkdir -p /etc/snapserver
sudo cp $(dirname "$0")/conf/snapserver_low_latency.conf /etc/snapserver.conf
echo "Copied $(dirname "$0")/conf/snapserver_low_latency.conf to /etc/snapserver.conf"

# Add log latency mode to file
echo "low_latency" > $(dirname "$0")/latency_mode

# restart the snapserver service to apply the new configuration
sudo systemctl restart snapserver

# Add permissions
chmod +x $(dirname "$0")/switch_buffer.sh
sudo mkdir -p /var/cache/librespot
sudo chown snapserver:snapserver /var/cache/librespot