set -eo pipefail

if command -v snapclient &>/dev/null; then
    echo "Snapclient is already installed, skipping."
else
    # Install snapclient on Debian-based systems (e.g. Raspberry Pi OS)
    sudo apt-get update && sudo apt-get install -y curl git
    wget https://github.com/snapcast/snapcast/releases/download/v0.35.0/snapclient_0.35.0-1_arm64_trixie_with-pipewire.deb
    sudo apt install -y ./snapclient_0.35.0-1_arm64_trixie_with-pipewire.deb 
    rm snapclient_0.35.0-1_arm64_trixie_with-pipewire.deb # Remove the downloaded .deb file
fi

# move the config file to the correct location
sudo cp $(dirname "$0")/conf/snapclient.conf /etc/default/snapclient
echo "Copied $(dirname "$0")/conf/snapclient.conf to /etc/default/snapclient"


# restart the snapclient service to apply the new configuration
sudo systemctl restart snapclient