#ifndef CONFIG_H
#define CONFIG_H

#include <sys/stat.h>

/*
 * The virtual audio device name is read from SNAPCAST_SOURCE_CHANNEL_NAME_FILE
 * at startup. The Makefile bakes in the absolute path via
 * -DSNAPCAST_SOURCE_CHANNEL_NAME_FILE.
 */
#ifndef SNAPCAST_SOURCE_CHANNEL_NAME_FILE
#define SNAPCAST_SOURCE_CHANNEL_NAME_FILE "snapcast_source_channel_name"
#endif

/* TCP socket that sox writes to and snapserver reads from */
#define TCP_IP "raspberrypi.local"
#define TCP_PORT 4953
#define SOX_LOG "/tmp/sox.log"
#define PID_FILE "/tmp/snapcast_source_watch_channel.pid"
#define APP_LOG "/tmp/snapcast_source_watch_channel.log"
#define SOX "/opt/homebrew/bin/sox"
#define SOCAT "/opt/homebrew/bin/socat"

/* Owner read+write, group and others read-only */
extern const mode_t FILE_PERMISSIONS;

/* Name of the virtual device to watch — loaded from file, defaults to
 * BlackHole 2ch */
extern char watch_device[256];

/* sox audio format parameters — overridable via CLI */
extern int sox_buffer;
extern int sox_bits;
extern int sox_rate;
extern int sox_channels;
extern char sox_encoding[64];

/* Reads watch_device from SNAPCAST_SOURCE_CHANNEL_NAME_FILE, falling back
 * to "BlackHole 2ch" if the file is missing or empty. */
void load_watch_device(void);

#endif /* CONFIG_H */
