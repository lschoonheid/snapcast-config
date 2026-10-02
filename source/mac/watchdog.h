#ifndef WATCHDOG_H
#define WATCHDOG_H

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <time.h>

/* Set by handle_sigchld() (main.c) at the moment a child actually dies --
 * distinct from when check_restart() gets around to processing it, which
 * can be delayed by the backoff gate. Comparing against a later "now"
 * instead of this would measure how long we waited in backoff, not how
 * long the child survived, and would spuriously look like every attempt
 * "outlived" its backoff. */
extern volatile time_t child_died_at;

/* Gates how soon check_restart() is willing to process the next
 * restart_needed signal (exponential backoff). */
extern CFAbsoluteTime next_restart_allowed_at;

/* Exponential backoff applied between restart attempts by check_restart().
 * Reset directly to the minimum by on_device_change() (main.c) on any
 * deliberate device switch, so a fresh attempt doesn't inherit backoff
 * accumulated from an old failure streak. */
#define RESTART_BACKOFF_MIN_SECONDS 1.0
extern double restart_backoff_seconds;

/* The device to fall back to if the connection keeps failing (see
 * AUDIO_FALLBACK_THRESHOLD_SECONDS in dialog.h) -- whatever was active
 * before switching to watch_device. Set by on_device_change() (main.c) on
 * every switch away, and seeded at startup to the built-in output in case
 * we start up already on watch_device. */
extern AudioDeviceID previous_device_id;
extern char previous_device_name[256];

/* When the current failure streak began (stream_started_at of the first
 * attempt in the streak that didn't recover), or 0 if not currently
 * failing. Reset by on_device_change() (main.c) on any device transition. */
extern time_t failing_since;

/* Whether the fallback dialog has already been shown for the current
 * failure streak, so it isn't re-asked every tick. Reset alongside
 * failing_since. */
extern int fallback_triggered;

/*
 * Called every 0.1 seconds by a CFRunLoopTimer.
 * Restarts the stream if a child died unexpectedly, gated by a backoff so a
 * child that keeps dying immediately (e.g. the Pi is unreachable) doesn't
 * get restarted on every tick. Once a failure streak passes
 * AUDIO_FALLBACK_THRESHOLD_SECONDS, asks (via confirm_fallback_dialog)
 * whether to fall back to previous_device_id instead of continuing to
 * retry.
 * Runs on the run loop (not in the signal handler) so fork/exec are safe.
 */
void check_restart(CFRunLoopTimerRef timer, void *info);

#endif /* WATCHDOG_H */
