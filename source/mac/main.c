/*
 * snapcast_source_watch_channel.c
 *
 * Watches for macOS audio output device changes via CoreAudio.
 * When the default output switches to the configured virtual device
 * (BlackHole), starts sox to stream audio to tcp clients.
 * When switching away, stops processes cleanly.
 */

#include "logging.h"
#include "config.h"
#include "coreaudio.h"
#include "dialog.h"
#include "stream.h"
#include "watchdog.h"
#include "process_utils.h"

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ── Sample rate handling ────────────────────────────────────────────────── */

/*
 * sox reads watch_device's sample rate once, when it opens the device. If
 * the rate changes while sox runs (Audio MIDI Setup, or an app that switches
 * it), sox keeps converting from the old rate: the stream reaches the Pi at
 * the wrong pitch (48k read as 44.1k = 8% flat) and snapcast has to drop
 * audio to keep up. So the device is pinned to sox_rate before sox starts
 * (no conversion at all), and sox is restarted whenever the rate changes
 * underneath it.
 */
static const AudioObjectPropertyAddress nominal_rate_addr = {
    kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal,
    kAudioObjectPropertyElementMain};

/* Device whose rate we listen to, and its rate when sox was started */
static AudioDeviceID rate_device = kAudioObjectUnknown;
static Float64 stream_rate = 0;

/* Set by rate_listener() (a CoreAudio thread), handled on the run loop */
static volatile sig_atomic_t rate_changed = 0;

static OSStatus rate_listener(AudioObjectID object, UInt32 num_addresses,
                              const AudioObjectPropertyAddress *addresses,
                              void *client_data) {
  rate_changed = 1;
  return noErr;
}

/*
 * Starts listening to device's sample rate and pins it to sox_rate, so sox
 * reads it at the stream's own rate and never has to convert.
 */
static void prepare_device_rate(AudioDeviceID device) {
  if (device == kAudioObjectUnknown)
    return;

  if (device != rate_device) {
    if (rate_device != kAudioObjectUnknown)
      AudioObjectRemovePropertyListener(rate_device, &nominal_rate_addr,
                                        rate_listener, NULL);
    if (AudioObjectAddPropertyListener(device, &nominal_rate_addr,
                                       rate_listener, NULL) == noErr)
      rate_device = device;
  }

  Float64 target = (Float64)sox_rate;
  Float64 before = get_device_sample_rate(device);
  if (before == target)
    return;

  if (set_device_sample_rate(device, target) == noErr) {
    /* Applied asynchronously: wait up to ~200 ms for it to take effect */
    for (int i = 0; i < 20 && get_device_sample_rate(device) != target; i++)
      usleep(10000);
  }

  Float64 after = get_device_sample_rate(device);
  if (after == target)
    printf("%s %s sample rate set to %.0f Hz (was %.0f Hz)\n", PFX_LOC,
           watch_device, target, before);
  else
    printf("%s Could not set %s to %.0f Hz; sox will convert from %.0f Hz\n",
           PFX_WARN, watch_device, target, after);
  fflush(stdout);
}

/*
 * Called every 0.1 seconds by a CFRunLoopTimer. Restarts sox if the watched
 * device's rate changed since sox opened it, so sox picks up the new rate.
 * Does not re-pin: a rate the user chose deliberately is respected, and sox
 * then converts from it correctly.
 */
static void check_rate_change(CFRunLoopTimerRef timer, void *info) {
  if (!rate_changed)
    return;
  rate_changed = 0;
  if (!streaming || rate_device == kAudioObjectUnknown)
    return;

  Float64 rate = get_device_sample_rate(rate_device);
  if (rate == 0 || rate == stream_rate)
    return; /* our own pin, or nothing actually changed */

  printf("%s %s sample rate changed %.0f -> %.0f Hz -- restarting stream\n",
         PFX_WARN, watch_device, stream_rate, rate);
  fflush(stdout);
  stop_stream();
  stream_rate = rate;
  start_stream();
}

/* ── Device change handling ──────────────────────────────────────────────── */

/*
 * Called on startup and on every audio device change.
 * Starts the stream when BlackHole is selected, stops it otherwise.
 */
static void on_device_change(void) {
  LOG_V("%s Detected audio device change, checking default output device...\n",
        PFX_DIM);

  /* Current default output device name */
  char *name = get_output_device_name();
  if (!name) {
    LOG_V("%s Failed to get output device name\n", PFX_WARN);
    return;
  }

  if (strcmp(name, watch_device) == 0) {
    printf("%s Output -> %s%s%s\n", PFX_SNAP, CLR_CYAN, name, CLR_RESET);
    /* Fresh attempt: clear any failure streak from a previous session so
     * the fallback threshold doesn't fire immediately off stale state. */
    failing_since = 0;
    fallback_triggered = 0;
    /* Pin the device to the stream rate before sox opens it */
    AudioDeviceID device = get_output_device_id();
    prepare_device_rate(device);
    if (sox_pid <= 0)
      stream_rate = get_device_sample_rate(device);
    start_stream();
  } else {
    printf("%s Output -> %s%s%s\n", PFX_LOC, CLR_YELLOW, name, CLR_RESET);
    /* Remember this as the device to fall back to next time the stream
     * can't reach anyone for AUDIO_FALLBACK_THRESHOLD_SECONDS. Skipped if
     * this change was caused by our own fallback switch (previous_device_id
     * already matches), so we don't overwrite it with nothing useful. */
    AudioDeviceID id = get_output_device_id();
    if (id != kAudioObjectUnknown && id != previous_device_id) {
      previous_device_id = id;
      snprintf(previous_device_name, sizeof(previous_device_name), "%s", name);
    }
    stop_stream();
    /* A deliberate stop should always start fresh next time, not inherit
     * backoff accumulated from a prior failure storm. */
    restart_backoff_seconds = RESTART_BACKOFF_MIN_SECONDS;
    next_restart_allowed_at = 0;
    failing_since = 0;
    fallback_triggered = 0;
  }
  free(name);
}

/*
 * CoreAudio calls this function whenever the default output device changes.
 * The signature is required by AudioObjectAddPropertyListener.
 */
static OSStatus device_listener(AudioObjectID object, UInt32 num_addresses,
                                const AudioObjectPropertyAddress *addresses,
                                void *client_data) {
  on_device_change();
  return noErr;
}

/* ── Signal handlers ─────────────────────────────────────────────────────── */

/*
 * Reap any child that has exited and clear its PID so start_stream
 * knows the slot is free. Without this, crashed children become zombies
 * and the stale PID blocks restarting the stream.
 */
static void handle_sigchld(int sig) {
  pid_t pid;
  while ((pid = waitpid(-1, NULL, WNOHANG)) > 0) {
    if (pid == sox_pid)
      sox_pid = -1;
  }
  /* Signal the run loop to restart if a child died unexpectedly */
  if (streaming) {
    child_died_at = time(NULL);
    restart_needed = 1;
  }
}

static void handle_signal(int sig) {
  stop_stream();
  exit(0);
}

/* ── Entry point ─────────────────────────────────────────────────────────── */

int main(int argc, char **argv) {
  init_logging();

  /* Parse command-line flags */
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
      verbose = 1;
    } else if (strcmp(argv[i], "--buffer") == 0 && i + 1 < argc) {
      sox_buffer = atoi(argv[++i]);
    } else if (strcmp(argv[i], "--bits") == 0 && i + 1 < argc) {
      sox_bits = atoi(argv[++i]);
    } else if (strcmp(argv[i], "--rate") == 0 && i + 1 < argc) {
      sox_rate = atoi(argv[++i]);
    } else if (strcmp(argv[i], "--channels") == 0 && i + 1 < argc) {
      sox_channels = atoi(argv[++i]);
    } else if (strcmp(argv[i], "--encoding") == 0 && i + 1 < argc) {
      snprintf(sox_encoding, sizeof(sox_encoding), "%s", argv[++i]);
    }
  }

  /* Clean up child processes on Ctrl+C or when the LaunchAgent stops us */
  signal(SIGINT, handle_signal);
  signal(SIGTERM, handle_signal);
  signal(SIGCHLD, handle_sigchld);

  load_watch_device();
  use_color = isatty(STDOUT_FILENO);

  LOG_V("%s Starting (pid=%d)\n", PFX_DIM, getpid());
  LOG_V("%s Watching: \"%s%s%s\"\n", PFX_DIM, CLR_CYAN, watch_device,
        CLR_RESET);
  LOG_V("%s Config: \n", PFX_DIM);

  /* Kill any previous snapstream instance and register our own PID */
  acquire_pid_file();

  /* Kill any leftover sox/snapserver processes from a previous run */
  kill_existing();

  /* Default fallback target to the built-in speakers in case we're
   * starting up already on watch_device (the common case) -- without
   * this, previous_device_id would stay unknown until the user happens to
   * switch away and back once, and the fallback would never trigger. This
   * gets overridden below by on_device_change() if it turns out we're NOT
   * already on watch_device, preferring whatever's actually in use. */
  AudioDeviceID builtin = find_builtin_output_device();
  if (builtin != kAudioObjectUnknown) {
    previous_device_id = builtin;
    char *builtin_name = get_device_name(builtin);
    if (builtin_name) {
      snprintf(previous_device_name, sizeof(previous_device_name), "%s",
               builtin_name);
      free(builtin_name);
    }
  }

  /* Handle the current device state immediately on startup */
  on_device_change();

  /* Register a listener so CoreAudio notifies us of future device changes */
  AudioObjectPropertyAddress addr = {kAudioHardwarePropertyDefaultOutputDevice,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
  AudioObjectAddPropertyListener(kAudioObjectSystemObject, &addr,
                                 device_listener, NULL);

  /* Poll every 100ms to check if a child died and restart if needed. This is
   * necessary because we can't call fork/exec from the SIGCHLD handler. */
  CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
      NULL, CFAbsoluteTimeGetCurrent() + 0.1, 0.1, 0, 0, check_restart, NULL);
  CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopDefaultMode);
  CFRelease(timer);

  /* Same cadence for sample rate changes on the watched device, handled on
   * the run loop like check_restart (the listener itself only sets a flag). */
  CFRunLoopTimerRef rate_timer = CFRunLoopTimerCreate(
      NULL, CFAbsoluteTimeGetCurrent() + 0.1, 0.1, 0, 0, check_rate_change,
      NULL);
  CFRunLoopAddTimer(CFRunLoopGetCurrent(), rate_timer, kCFRunLoopDefaultMode);
  CFRelease(rate_timer);

  /* Run the event loop forever — CoreAudio delivers events through this */
  CFRunLoopRun();
  return 0;
}
