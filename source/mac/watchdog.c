#include "watchdog.h"

#include "config.h"
#include "coreaudio.h"
#include "dialog.h"
#include "logging.h"
#include "stream.h"

#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/* Restart backoff: without this, a child that keeps dying immediately (e.g.
 * the Pi is unreachable) gets restarted every 100ms by the poll timer,
 * spamming logs and hammering the network. Backoff grows 1s -> 2s -> ... up
 * to 10s on each restart that doesn't outlive its own backoff, and resets to
 * 1s once a restart does outlive it, since that means the problem cleared. */
#define RESTART_BACKOFF_MAX_SECONDS 10.0

/* How long a child must survive before we consider the connection healthy
 * again. Deliberately a FIXED value, not restart_backoff_seconds itself:
 * backoff starts at just 1 second, and on a network where the failure mode
 * is slow (e.g. raspberrypi.local can't resolve via mDNS at all on a
 * different subnet, so every attempt spends a second or more just failing
 * DNS before dying) every attempt would "survive" that 1s backoff despite
 * never actually connecting -- perpetually resetting backoff to the
 * minimum and, worse, zeroing failing_since every time so it can never
 * accumulate toward AUDIO_FALLBACK_THRESHOLD_SECONDS at all. A fixed,
 * meaningfully larger bar avoids a slow-to-fail (but still failing)
 * attempt being mistaken for a healthy one.
 *
 * Must stay well above SOCAT_INACTIVITY_TIMEOUT_SECONDS: if the TCP connect
 * itself succeeds but then goes silent (e.g. routed somewhere that
 * acknowledges the SYN but never actually reaches the Pi), socat survives
 * almost exactly that long before dying, every single cycle. A threshold
 * equal to or below that timeout misreads that still-dead connection as
 * "recovered" every time, for the same reason a too-short fixed value does
 * above -- just with a ~10s cycle instead of a ~1s one. (Observed in
 * production both ways: constant "next backoff 1s" with no growth and the
 * dialog never triggering -- first off a sub-second mDNS failure, then
 * again, after raising this value to exactly 10s, off socat's own 10s
 * inactivity kill.) */
#define RECOVERY_STABLE_SECONDS (SOCAT_INACTIVITY_TIMEOUT_SECONDS + 10.0)

double restart_backoff_seconds = RESTART_BACKOFF_MIN_SECONDS;

/* Set by handle_sigchld() at the moment a child actually dies - distinct
 * from when check_restart() gets around to processing it, which can be
 * delayed by the backoff gate below. Comparing against that gated "now"
 * instead of this would measure how long we waited in backoff, not how
 * long the child survived, and would spuriously look like every attempt
 * "outlived" its backoff. */
volatile time_t child_died_at = 0;
CFAbsoluteTime next_restart_allowed_at = 0;

/* If the connection keeps failing/dying for this many consecutive seconds
 * (e.g. nobody is reachable on the other end), fall back to whatever output
 * device was active before switching to watch_device, so the user isn't
 * left with audio silently routed into a dead connection. */
AudioDeviceID previous_device_id = kAudioObjectUnknown;
char previous_device_name[256] = "";
/* When the current failure streak began (stream_started_at of the first
 * attempt in the streak that didn't recover), or 0 if not currently failing. */
time_t failing_since = 0;
int fallback_triggered = 0;

/*
 * Called every 0.1 seconds by a CFRunLoopTimer.
 * Restarts the stream if a child died unexpectedly, gated by a backoff so a
 * child that keeps dying immediately (e.g. the Pi is unreachable) doesn't
 * get restarted on every tick.
 * Runs on the run loop (not in the signal handler) so fork/exec are safe.
 */
void check_restart(CFRunLoopTimerRef timer, void *info) {
  if (!restart_needed)
    return;

  CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
  if (now < next_restart_allowed_at)
    return; /* still backing off; restart_needed stays set, retry next tick */

  restart_needed = 0;

  /* If the last attempt outlived its own backoff, the problem cleared --
   * reset to the minimum. Otherwise it died quickly again -- back off
   * further. Uses child_died_at (set at the moment it actually died), not
   * `now` (only read once the backoff gate above has already elapsed) --
   * otherwise this would measure how long we waited in backoff, not how
   * long the child survived, and would spuriously look "recovered" every
   * time. */
  if (child_died_at - stream_started_at >= (time_t)RECOVERY_STABLE_SECONDS) {
    restart_backoff_seconds = RESTART_BACKOFF_MIN_SECONDS;
    failing_since = 0;
  } else {
    restart_backoff_seconds *= 2;
    if (restart_backoff_seconds > RESTART_BACKOFF_MAX_SECONDS)
      restart_backoff_seconds = RESTART_BACKOFF_MAX_SECONDS;
    if (failing_since == 0)
      failing_since = stream_started_at; /* mark when this streak began */
  }
  next_restart_allowed_at = now + restart_backoff_seconds;

  printf("%s Child exited unexpectedly -- restarting (next backoff %.0fs)\n",
         PFX_WARN, restart_backoff_seconds);
  fflush(stdout);
  stop_stream();

  if (!fallback_triggered && failing_since != 0 &&
      previous_device_id != kAudioObjectUnknown &&
      time(NULL) - failing_since >= AUDIO_FALLBACK_THRESHOLD_SECONDS) {
    /* Wall-clock "now", not child_died_at: a child that dies near-instantly
     * (e.g. ECONNREFUSED/EHOSTUNREACH) has ~0 lifetime every attempt, so
     * child_died_at - failing_since would stay ~0 forever regardless of how
     * much real time passes waiting out the backoff between attempts. */
    fallback_triggered = 1;

    /* The remembered device (e.g. Bluetooth headphones) may have been
     * disconnected since we recorded it -- resolve to the guaranteed-present
     * built-in output in that case, same as macOS itself would never park
     * you on a device that's no longer there. */
    AudioDeviceID target_id = previous_device_id;
    char target_name[256];
    snprintf(target_name, sizeof(target_name), "%s", previous_device_name);
    if (!is_device_available(target_id)) {
      AudioDeviceID builtin = find_builtin_output_device();
      if (builtin != kAudioObjectUnknown) {
        target_id = builtin;
        char *builtin_name = get_device_name(builtin);
        if (builtin_name) {
          snprintf(target_name, sizeof(target_name), "%s", builtin_name);
          free(builtin_name);
        }
      }
    }

    /* If nothing is valid to fall back to at all (previous device gone and
     * no built-in output found either), there's nothing useful to ask
     * about -- just keep retrying below without bothering the user. */
    if (target_id != kAudioObjectUnknown) {
      printf("%s No successful connection for %ds -- asking whether to fall "
             "back to \"%s\"\n",
             PFX_WARN, AUDIO_FALLBACK_THRESHOLD_SECONDS, target_name);
      fflush(stdout);

      if (confirm_fallback_dialog(target_name)) {
        printf("%s Falling back to \"%s\"\n", PFX_WARN, target_name);
        fflush(stdout);
        set_output_device(target_id);
        /* device_listener fires for this change and calls on_device_change(),
         * which calls stop_stream() again (harmless no-op, already stopped
         * above). Don't start_stream() here too -- we just gave up. */
        return;
      }

      printf("%s Staying on \"%s\" -- will ask again if it keeps failing\n",
             PFX_WARN, watch_device);
      fflush(stdout);
    }

    /* Declined, or nothing to offer: restart the failure clock so we don't
     * immediately re-ask/re-check next tick, but keep retrying the stream
     * as normal below. */
    failing_since = 0;
    fallback_triggered = 0;
  }

  start_stream();
}
