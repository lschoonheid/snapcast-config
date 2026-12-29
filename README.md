# snapcast-config

My setup for whole-house synchronized audio with [Snapcast](https://github.com/snapcast/snapcast).
A Raspberry Pi runs `snapserver` and takes audio from three sources:

- **Mac system audio**, sent over TCP by a small CoreAudio watcher
- **AirPlay 2**, through [Shairport Sync](https://github.com/mikebrady/shairport-sync)
- **Spotify Connect (lossless)**, through Spotify's Soloist receiver and PipeWire

Raspberry Pi `snapclient`s play the audio in sync.

The repo is shared as a reference. The configs are tuned for my hardware and network, so read them and adjust them before you install anything (see [Things to adjust](#things-to-adjust)).

## Architecture

```
 macOS (source)                         Raspberry Pi (server)                    Raspberry Pi(s) (client)
┌──────────────────────────┐          ┌──────────────────────────────┐          ┌──────────────────┐
│ Output → BlackHole 2ch   │          │ snapserver                   │          │ snapclient       │
│ SnapcastSourceWatcher    │  TCP     │  ├ tcp://:4953   "Macbook"   │  :1704   │  → ALSA soundcard│
│  sox (coreaudio) → socat ├─────────►│  ├ pipe          "Soloist"   ├─────────►│                  │
└──────────────────────────┘ :4953    │  └ airplay       "AirPlay"   │          └──────────────────┘
                                      │                              │
 iPhone / Mac ── AirPlay 2 ──────────►│ shairport-sync (+ nqptp)     │
 Spotify app ── Spotify Connect ─────►│ soloist → PipeWire → FIFO    │
                                      └──────────────────────────────┘
```

Every stream is 48 kHz, 2-channel PCM: 32-bit for the Mac and Soloist, 16-bit for AirPlay.

## Repository layout

| Path | Runs on | Purpose |
| --- | --- | --- |
| [`source/mac/`](source/mac) | macOS | **SnapcastSourceWatcher**: streams system audio to the Pi whenever BlackHole is the output device |
| [`server/debian/`](server/debian) | Raspberry Pi OS (Trixie, arm64) | Installs snapserver, Shairport Sync, nqptp and Soloist; has the snapserver configs and helper scripts |
| [`client/`](client) | Raspberry Pi OS (Trixie, arm64) | Installs snapclient and its config |
| [`server/mac/`](server/mac) | macOS | Alternative: run snapserver on the Mac itself (older setup) |

## Requirements

- **Server and clients:** Raspberry Pi OS / Debian **Trixie, arm64**. The install scripts download the `snapserver`/`snapclient` 0.35.0 `trixie_with-pipewire` `.deb`s.
- **macOS source:** Apple Silicon Mac with [Homebrew](https://brew.sh/). Binaries are expected under `/opt/homebrew/bin`. The Brewfile installs `sox`, `socat` and the `blackhole-2ch` cask.
- **Spotify (optional):** a Soloist API key from [developer.spotify.com](https://developer.spotify.com).

## Server (Raspberry Pi)

My Pi also runs [tvhub](https://github.com/lschoonheid/tvhub). Its `bootstrap.sh` sets up the whole Pi (this server, the client and tvhub) with one command, see the tvhub README. To install only the snapcast server:

```bash
git clone https://github.com/lschoonheid/snapcast-config.git
cd snapcast-config/server/debian
./install_debian.sh        # run as your normal user, not with sudo
```

The script can be run again safely. Each step skips work that is already done. It:

1. Installs `snapserver` 0.35.0 from the upstream release `.deb` (checksum verified).
2. Builds and installs **nqptp** (1.2.9) and **Shairport Sync** (5.9, AirPlay 2) from source, pinned to those tags. The standalone `shairport-sync` service is disabled because snapserver starts its own instance.
3. Copies the current latency profile (default `low_latency`, see [Latency profiles](#latency-profiles)) to `/etc/snapserver.conf` and `conf/shairport-sync.conf` to `/etc/shairport-sync.conf`.
4. Sets up **Soloist** as user services:
   - Installs PipeWire if it is missing (Raspberry Pi OS Lite).
   - PipeWire drop-ins in `~/.config/pipewire/pipewire.conf.d/` fix the graph at 48 kHz and add a `snapcast_soloist` sink that writes S32LE PCM to `/tmp/snapfifo-soloist`.
   - `~/.config/pipewire/client.conf.d/10-resample-quality.conf` sets PipeWire's resampler to quality 14 for the 44.1 to 48 kHz conversion. The default (4) rolls off above 17 kHz: -3.7 dB at 18 to 19 kHz, measured on this Pi.
   - `soloist.service` runs the receiver ("Pipo") against that sink at unity gain (`--initial-volume 100 --volume-normalization off`). Keep the Spotify app's volume at maximum and set the level in snapcast.
   - `soloist-update.timer` fetches a new build every Monday. Soloist builds expire 90 days after they are built.
   - Linger is enabled so the user services run without anyone logged in.
5. Restarts nqptp and snapserver.

To enable Spotify, pass the key to the installer (`SOLOIST_API_KEY=... ./install_debian.sh`), or put it in `~/.config/soloist/env` yourself (the file is created with mode `600`):

```bash
SOLOIST_API_KEY=your-key-here
```

```bash
systemctl --user restart soloist.service
```

The service stays inactive until the key is set, so it won't crash-loop.

### Latency profiles

`switch_buffer.sh` swaps `/etc/snapserver.conf` for one of these profiles and restarts snapserver. The current profile is written to `server/debian/latency_mode`.

| Profile | `buffer` (ms) | Notes |
| --- | --- | --- |
| `stable_sync` | 1000 | Snapcast default; most robust |
| `low_latency` | 100 | Default on a fresh install; a re-run keeps the current profile (or set `LATENCY_MODE`) |
| `super_low_latency` | 75 | Occasional dropouts on a Pi |
| `ultra_low_latency` | 50 | Only holds up on a Pi for a short time |

```bash
./switch_buffer.sh super_low_latency
```

### Switching sources

`switch_source.sh` changes the stream a group plays through the snapserver JSON-RPC API (port 1705), without restarting snapserver:

```bash
./switch_source.sh list                  # streams, groups and clients
./switch_source.sh list --json           # same, as JSON
./switch_source.sh Soloist               # every group → Soloist
./switch_source.sh AirPlay livingroom    # one group, by group id, client id, hostname or name
```

`SNAPCAST_HOST` and `SNAPCAST_PORT` override the default `localhost:1705`. The script needs `jq` and `netcat-openbsd`, which the installer adds.

The snapweb UI is served at `http://raspberrypi.local:1780`.

## Client (Raspberry Pi)

```bash
cd snapcast-config/client
./install_debian.sh
```

This installs `snapclient` 0.35.0, copies this Pi's config to `/etc/default/snapclient` and restarts the service. Each Pi has its own soundcard, so the installer picks the config by hostname:

| File | Host |
| --- | --- |
| `conf/snapclient.raspberrypi.conf` | TV Pi: plays into `music_out`, the loopback that tvhub creates (install tvhub first; bootstrap.sh does) |
| `conf/snapclient.pikeuken.conf` | Kitchen Pi: 3.5 mm headphone jack |
| `conf/snapclient.conf` | Any other host: ALSA `default` |

For a new Pi, copy `conf/snapclient.conf` to `conf/snapclient.<hostname>.conf` and set `--soundcard` (and optionally `--player alsa:buffer_time=...`). `snapclient --list` shows the devices. The installer refuses a config whose soundcard the Pi doesn't have, and keeps the previous file as `/etc/default/snapclient.bak`.

## macOS source: SnapcastSourceWatcher

A small C program that runs as a LaunchAgent and watches the default output device through CoreAudio:

- When the output is **BlackHole 2ch**, it starts `sox` (capturing from BlackHole) piped into `socat`, which sends raw 48 kHz/32-bit PCM to `raspberrypi.local:4953` over IPv4 with `TCP_NODELAY`.
- When you switch to any other output, the stream stops.
- If the stream dies, it restarts with exponential backoff (1 s up to 10 s). `socat` exits after 10 s of inactivity, so a connection that has silently died gets noticed.
- If the server stays unreachable for **30 s**, a dialog offers to switch output back to the previous device. If nobody answers within 15 s, it switches.

It is packaged as an ad-hoc-signed `.app` bundle, so macOS can grant it microphone access (needed to read from BlackHole) and local network access. This keeps working when a VPN is active.

```bash
cd snapcast-config/source/mac
./install_mac.sh     # brew bundle + make install
```

`make install` compiles the binary, assembles and signs `SnapcastSourceWatcher.app`, stops any running instance and loads `~/Library/LaunchAgents/com.snapcast_source.watch_channel.plist`. Approve the microphone and local network prompts the first time it runs.

To use it, set the Mac's sound output to **BlackHole 2ch**. To stop streaming, switch back to your speakers.

When streaming starts, the watcher sets BlackHole to the stream rate (48 kHz by default), so sox reads it without converting. sox only reads the device rate when it starts, so if the rate changes later (Audio MIDI Setup, or an app), the watcher restarts sox. Without that restart the stream reaches the Pi at the wrong pitch and snapcast drops audio to keep up.

| | |
| --- | --- |
| Uninstall | `./uninstall.sh` (or `make uninstall`) |
| Restart | `make install` |
| App log | `/tmp/snapcast_source_watch_channel.log` |
| sox log | `/tmp/sox.log` |
| Device to watch | `snapcast_source_channel_name` (default `BlackHole 2ch`) |
| Server host/port | `TCP_IP` / `TCP_PORT` in `config.h` |

The binary takes `-v/--verbose`, `--buffer`, `--bits`, `--rate`, `--channels` and `--encoding` to override the sox defaults (1024 / 32 / 48000 / 2 / `signed-integer`).

## Alternative: snapserver on the Mac (`server/mac/`)

The earlier setup, which doesn't need a Pi as the server. `snapstream.c` watches for BlackHole in the same way, then runs `snapserver` locally with `server/mac/snapserver.conf` and has `sox` write into `/tmp/snapfifo`. The config also defines a librespot source.

```bash
cd snapcast-config/server/mac
./install_mac.sh     # brew bundle (sox, snapcast, blackhole-2ch) + make install
```

Logs go to `/tmp/watch_channel.log`, `/tmp/snapserver.log` and `/tmp/sox.log`.

## Things to adjust

These values are specific to my setup:

| Setting | Where |
| --- | --- |
| Server hostname `raspberrypi.local` | `source/mac/config.h`, `[http] host` in `server/debian/conf/*.conf` |
| Client soundcard and buffer, per host | `client/conf/snapclient.<hostname>.conf` |
| AirPlay name (`PiPlay`) | `devicename=` in `server/debian/conf/*.conf` |
| Shairport ALSA device (`hw:Adapter`) | `server/debian/conf/shairport-sync.conf` |
| Spotify device name and volume | `server/debian/soloist/soloist.service` |
| librespot cache path | `server/mac/snapserver.conf` |
| snapcast version / architecture | `SNAP_VERSION`, `SNAP_DEB_SHA256` / `.deb` names in both `install_debian.sh` scripts |
| nqptp / Shairport Sync versions | `NQPTP_VERSION`, `SHAIRPORT_VERSION` in `server/debian/install_debian.sh` |
| PipeWire resampler quality | `server/debian/soloist/10-resample-quality.conf` |
