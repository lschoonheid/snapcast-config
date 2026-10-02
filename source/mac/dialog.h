#ifndef DIALOG_H
#define DIALOG_H

#include <CoreAudio/CoreAudio.h>

/* If the connection keeps failing/dying for this many consecutive seconds
 * (e.g. nobody is reachable on the other end), the watchdog asks (via
 * confirm_fallback_dialog) whether to fall back to whatever output device
 * was active before switching to watch_device, so the user isn't left with
 * audio silently routed into a dead connection. Shared with watchdog.c,
 * which owns the actual timing/decision logic -- this header just owns the
 * dialog's own behavior and text. */
#define AUDIO_FALLBACK_THRESHOLD_SECONDS 30

/* Escapes backslashes and double quotes for embedding in an AppleScript
 * string literal, truncating safely if `out` is too small. */
void escape_applescript(const char *in, char *out, size_t out_size);

/*
 * Asks via a macOS alert dialog whether to switch audio output back to
 * `device_name`. Blocks (up to DIALOG_TIMEOUT_SECONDS) for the answer --
 * acceptable here since the stream is already stopped and there's nothing
 * else for the run loop to do in the meantime. Unlike Notification Center
 * banners, a plain AppleScript dialog isn't gated by any TCC-style
 * permission, so it works reliably even from a background LaunchAgent.
 *
 * Returns 1 to switch (either "Switch" was clicked, or nobody answered in
 * time -- defaults to switching rather than leaving the Mac silently
 * stuck with no sound at all), 0 if "Keep Trying" was explicitly clicked.
 */
int confirm_fallback_dialog(const char *device_name);

#endif /* DIALOG_H */
