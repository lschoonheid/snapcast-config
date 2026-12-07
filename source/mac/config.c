#include "config.h"
#include "logging.h"
#include <stdio.h>
#include <string.h>

/* Owner read+write, group and others read-only */
const mode_t FILE_PERMISSIONS = 0644;

/* Name of the virtual device to watch — loaded from file, defaults to BlackHole
 * 2ch */
char watch_device[256] = "BlackHole 2ch";

/* sox audio format parameters — overridable via CLI */
// Lower buffer size means TCP connection stability is more important; if tcp
// server is not reading fast enough socat will block and sox will drop audio
// frames, causing stuttering. Higher buffer size means more latency but more
// stability. 1024 ~10 ms
int sox_buffer = 1024;
int sox_bits = 32;
int sox_rate = 48000;
int sox_channels = 2;
char sox_encoding[64] = "signed-integer";

void load_watch_device(void) {
  FILE *fp = fopen(SNAPCAST_SOURCE_CHANNEL_NAME_FILE, "r");
  if (!fp) {
    LOG_V("%s Could not open %s, using default: \"%s\"\n", PFX_DIM,
          SNAPCAST_SOURCE_CHANNEL_NAME_FILE, watch_device);
    return;
  }
  if (fgets(watch_device, sizeof(watch_device), fp)) {
    watch_device[strcspn(watch_device, "\r\n")] = '\0';
    if (watch_device[0] == '\0')
      snprintf(watch_device, sizeof(watch_device), "BlackHole 2ch");
  }
  fclose(fp);
}
