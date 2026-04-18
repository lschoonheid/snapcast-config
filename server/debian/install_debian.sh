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

if command -v nqptp &>/dev/null; then
    echo "nqptp is already installed, skipping."
else
    # Install nqptp on Debian-based systems (e.g. Raspberry Pi OS)
    sudo apt-get update && sudo apt-get install -y build-essential git autoconf automake libtool \
    libpopt-dev libconfig-dev libasound2-dev avahi-daemon libavahi-client-dev libssl-dev libsoxr-dev \
    libplist-dev libsodium-dev uuid-dev libgcrypt-dev xxd libplist-utils \
    libavutil-dev libavcodec-dev libavformat-dev libexpat1-dev

    # Trixie and onward:
    sudo apt install --no-install-recommends systemd-dev

    # Install nqptp
    git clone https://github.com/mikebrady/nqptp.git
    cd nqptp
    autoreconf -fi 
    ./configure --with-systemd-startup
    make
    make install
    sudo systemctl enable nqptp

    sudo systemctl start nqptp
    # Remove the cloned repository after installation
    cd .. && rm -rf nqptp
fi

if command -v shairport-sync &>/dev/null; then
    echo "Shairport Sync is already installed, skipping."
else
    # Install nqptp on Debian-based systems (e.g. Raspberry Pi OS)
    sudo apt-get update && sudo apt-get install -y build-essential git autoconf automake libtool \
    libpopt-dev libconfig-dev libasound2-dev avahi-daemon libavahi-client-dev libssl-dev libsoxr-dev \
    libplist-dev libsodium-dev uuid-dev libgcrypt-dev xxd libplist-utils \
    libavutil-dev libavcodec-dev libavformat-dev libexpat1-dev
    
    # Install shairport-sync
    git clone https://github.com/mikebrady/shairport-sync.git
    cd shairport-sync
    autoreconf -fi # about 1.5 minutes on a Raspberry Pi B
    ./configure --sysconfdir=/etc --with-alsa \
        --with-soxr --with-avahi --with-ssl=openssl --with-systemd-startup --with-airplay-2 --with-pipe --with-metadata --with-expat --with-stdout
    make # just over 7 minutes on a Raspberry Pi B
    sudo make install
    cd .. && rm -rf shairport-sync # Remove the cloned repository after installation
fi

# move the config file to the correct location
sudo mkdir -p /etc/snapserver
sudo cp $(dirname "$0")/conf/snapserver_low_latency.conf /etc/snapserver.conf
echo "Copied $(dirname "$0")/conf/snapserver_low_latency.conf to /etc/snapserver.conf"

sudo mkdir -p /etc/shairport-sync
sudo cp $(dirname "$0")/conf/shairport-sync.conf /etc/shairport-sync.conf
echo "Copied $(dirname "$0")/conf/shairport-sync.conf  to /etc/shairport-sync.conf"

# Add log latency mode to file
echo "low_latency" > $(dirname "$0")/latency_mode

# restart the snapserver service to apply the new configuration
sudo systemctl restart nqptp
sudo systemctl disable shairport-sync # Disable service: keep capability but snapcast will be default method of playback
sudo systemctl restart snapserver

# Add permissions
chmod +x $(dirname "$0")/switch_buffer.sh
sudo mkdir -p /var/cache/librespot
sudo chown snapserver:snapserver /var/cache/librespot