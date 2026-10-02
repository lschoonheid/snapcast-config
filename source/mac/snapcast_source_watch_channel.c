/*
 * snapcast_source_watch_channel.c
 *
 * Watches for macOS audio output device changes via CoreAudio.
 * When the default output switches to the configured virtual device
 * (BlackHole), starts sox to stream audio to tcp clients.
 * When switching away, stops processes cleanly.
 */

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ── Logging ─────────────────────────────────────────────────────────────── */

static int verbose = 0;
static int use_color = 0;

#define CLR_RESET (use_color ? "\033[0m" : "")
#define CLR_GREEN (use_color ? "\033[32m" : "")
#define CLR_YELLOW (use_color ? "\033[33m" : "")
#define CLR_CYAN (use_color ? "\033[36m" : "")

#define PFX_SNAP                                                               \
  (use_color ? "\033[1;36m[tcp-snapcast]\033[0m" : "[tcp-snapcast]")
#define PFX_LOC (use_color ? "\033[1;33m[local]   \033[0m" : "[local]   ")
#define PFX_WARN                                                               \
  (use_color ? "\033[1;31m[tcp-snapcast]\033[0m" : "[tcp-snapcast]")
#define PFX_DIM (use_color ? "\033[2m[tcp-snapcast]\033[0m" : "[tcp-snapcast]")

#define LOG_V(...)                                                             \
  do {                                                                         \
    if (verbose) {                                                             \
      printf(__VA_ARGS__);                                                     \
      fflush(stdout);                                                          \
    }                                                                          \
  } while (0)

/* ── Configuration ───────────────────────────────────────────────────────── */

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

/* If the TCP connection goes silently dead (e.g. VPN drops it without
 * closing), neither sox nor socat exit on their own, so the SIGCHLD-based
 * watchdog never fires. socat's -T flag exits the process after this many
 * seconds of total inactivity, turning a silent stall into a child exit
 * that the existing watchdog picks up. */
#define SOCAT_INACTIVITY_TIMEOUT_SECONDS 10

/* Owner read+write, group and others read-only */
static const mode_t FILE_PERMISSIONS = 0644;

/* Name of the virtual device to watch — loaded from file, defaults to BlackHole
 * 2ch */
static char watch_device[256] = "BlackHole 2ch";

/* sox audio format parameters — overridable via CLI */
// Lower buffer size means TCP connection stability is more important; if tcp
// server is not reading fast enough socat will block and sox will drop audio
// frames, causing stuttering. Higher buffer size means more latency but more
// stability. 1024 ~10 ms
static int sox_buffer = 1024;
static int sox_bits = 32;
static int sox_rate = 44100;
static int sox_channels = 2;
static char sox_encoding[64] = "signed-integer";

static void load_watch_device(void) {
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

/* ── State ───────────────────────────────────────────────────────────────── */

/* PIDs of the child processes so we can stop them later */
static pid_t sox_pid = -1;

static volatile sig_atomic_t streaming = 0;
static volatile sig_atomic_t restart_needed = 0;

/* Restart backoff: without this, a child that keeps dying immediately (e.g.
 * the Pi is unreachable) gets restarted every 100ms by the poll timer,
 * spamming logs and hammering the network. Backoff grows 1s -> 2s -> ... up
 * to 10s on each restart that doesn't outlive its own backoff, and resets to
 * 1s once a restart does outlive it, since that means the problem cleared. */
#define RESTART_BACKOFF_MIN_SECONDS 1.0
#define RESTART_BACKOFF_MAX_SECONDS 10.0
static double restart_backoff_seconds = RESTART_BACKOFF_MIN_SECONDS;
static time_t stream_started_at = 0;
/* Set by handle_sigchld() at the moment a child actually dies - distinct
 * from when check_restart() gets around to processing it, which can be
 * delayed by the backoff gate below. Comparing against that gated "now"
 * instead of this would measure how long we waited in backoff, not how
 * long the child survived, and would spuriously look like every attempt
 * "outlived" its backoff. */
static volatile time_t child_died_at = 0;
static CFAbsoluteTime next_restart_allowed_at = 0;

/* If the connection keeps failing/dying for this many consecutive seconds
 * (e.g. nobody is reachable on the other end), fall back to whatever output
 * device was active before switching to watch_device, so the user isn't
 * left with audio silently routed into a dead connection. */
#define AUDIO_FALLBACK_THRESHOLD_SECONDS 30
static AudioDeviceID previous_device_id = kAudioObjectUnknown;
static char previous_device_name[256] = "";
/* When the current failure streak began (stream_started_at of the first
 * attempt in the streak that didn't recover), or 0 if not currently failing. */
static time_t failing_since = 0;
static int fallback_triggered = 0;

/* ── CoreAudio helpers ───────────────────────────────────────────────────── */

/*
 * Returns the AudioDeviceID of the current default output device, or
 * kAudioObjectUnknown on failure.
 */
static AudioDeviceID get_output_device_id(void) {
  AudioObjectPropertyAddress addr = {kAudioHardwarePropertyDefaultOutputDevice,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
  AudioDeviceID device_id = kAudioObjectUnknown;
  UInt32 size = sizeof(device_id);
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL,
                                 &size, &device_id) != noErr)
    return kAudioObjectUnknown;
  return device_id;
}

/*
 * Returns the human-readable name of the given device as a heap string.
 * Caller must free(). Returns NULL on failure.
 */
static char *get_device_name(AudioDeviceID device_id) {
  AudioObjectPropertyAddress name_addr = {
      kAudioDevicePropertyDeviceNameCFString, kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain};
  CFStringRef name_ref = NULL;
  UInt32 size = sizeof(CFStringRef);
  if (AudioObjectGetPropertyData(device_id, &name_addr, 0, NULL, &size,
                                 &name_ref) != noErr)
    return NULL;

  char *name = malloc(256);
  if (!CFStringGetCString(name_ref, name, 256, kCFStringEncodingUTF8)) {
    free(name);
    CFRelease(name_ref);
    return NULL;
  }
  CFRelease(name_ref);
  return name;
}

/*
 * Returns the name of the current default output device as a heap string.
 * Caller must free(). Returns NULL on failure.
 */
static char *get_output_device_name(void) {
  AudioDeviceID device_id = get_output_device_id();
  if (device_id == kAudioObjectUnknown)
    return NULL;
  return get_device_name(device_id);
}

/*
 * Sets the system default output device. Used to fall back to the user's
 * previous device when nobody appears to be listening on the outgoing
 * stream (see AUDIO_FALLBACK_THRESHOLD_SECONDS).
 */
static OSStatus set_output_device(AudioDeviceID device_id) {
  AudioObjectPropertyAddress addr = {kAudioHardwarePropertyDefaultOutputDevice,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
  return AudioObjectSetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL,
                                     sizeof(device_id), &device_id);
}

/*
 * Returns 1 if device_id is currently among the system's known audio
 * devices, 0 otherwise. A remembered "previous device" (e.g. Bluetooth
 * headphones) may have been disconnected in the time since we recorded
 * it -- macOS itself never falls back to a device that's no longer
 * present, so neither should we; see find_builtin_output_device() for
 * the guaranteed-present fallback used when this returns 0.
 */
static int is_device_available(AudioDeviceID device_id) {
  AudioObjectPropertyAddress devs_addr = {kAudioHardwarePropertyDevices,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain};
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &devs_addr, 0,
                                     NULL, &size) != noErr)
    return 0;
  int count = size / sizeof(AudioDeviceID);
  AudioDeviceID *devs = malloc(size);
  if (!devs)
    return 0;
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &devs_addr, 0, NULL,
                                 &size, devs) != noErr) {
    free(devs);
    return 0;
  }
  int found = 0;
  for (int i = 0; i < count; i++) {
    if (devs[i] == device_id) {
      found = 1;
      break;
    }
  }
  free(devs);
  return found;
}

/*
 * Finds the built-in audio output device (the Mac's own speakers/headphone
 * jack). Used as the fallback target when we've never observed a switch
 * away from watch_device this run -- e.g. it was already the default
 * output when the service started, which is the common case since users
 * typically leave it on watch_device rather than toggling it each time.
 * Returns kAudioObjectUnknown if none is found.
 */
static AudioDeviceID find_builtin_output_device(void) {
  AudioObjectPropertyAddress devs_addr = {kAudioHardwarePropertyDevices,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain};
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &devs_addr, 0,
                                     NULL, &size) != noErr)
    return kAudioObjectUnknown;

  int count = size / sizeof(AudioDeviceID);
  AudioDeviceID *devs = malloc(size);
  if (!devs)
    return kAudioObjectUnknown;
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &devs_addr, 0, NULL,
                                 &size, devs) != noErr) {
    free(devs);
    return kAudioObjectUnknown;
  }

  AudioDeviceID result = kAudioObjectUnknown;
  for (int i = 0; i < count; i++) {
    AudioObjectPropertyAddress transport_addr = {
        kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    UInt32 transport = 0;
    UInt32 tsize = sizeof(transport);
    if (AudioObjectGetPropertyData(devs[i], &transport_addr, 0, NULL, &tsize,
                                   &transport) != noErr)
      continue;
    if (transport != kAudioDeviceTransportTypeBuiltIn)
      continue;

    /* Must actually have output streams, not just be a built-in mic */
    AudioObjectPropertyAddress stream_addr = {kAudioDevicePropertyStreams,
                                              kAudioDevicePropertyScopeOutput,
                                              kAudioObjectPropertyElementMain};
    UInt32 stream_size = 0;
    if (AudioObjectGetPropertyDataSize(devs[i], &stream_addr, 0, NULL,
                                       &stream_size) == noErr &&
        stream_size > 0) {
      result = devs[i];
      break;
    }
  }
  free(devs);
  return result;
}

/*
 * Escapes backslashes and double quotes for embedding in an AppleScript
 * string literal, truncating safely if `out` is too small.
 */
static void escape_applescript(const char *in, char *out, size_t out_size) {
  size_t j = 0;
  for (size_t i = 0; in[i] != '\0' && j + 2 < out_size; i++) {
    if (in[i] == '"' || in[i] == '\\')
      out[j++] = '\\';
    out[j++] = in[i];
  }
  out[j] = '\0';
}

/* Auto-dismiss so an ignored dialog can't sit on screen forever */
#define DIALOG_TIMEOUT_SECONDS 15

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
static int confirm_fallback_dialog(const char *device_name) {
  char message[512];
  snprintf(message, sizeof(message),
           "Snapcast couldn't reach the server for %ds. Switch audio "
           "output back to \"%s\"?",
           AUDIO_FALLBACK_THRESHOLD_SECONDS, device_name);

  char escaped[1024];
  escape_applescript(message, escaped, sizeof(escaped));

  char script[1200];
  snprintf(script, sizeof(script),
           "display dialog \"%s\" with title \"Snapcast\" buttons "
           "{\"Keep Trying\", \"Switch\"} default button \"Switch\" "
           "giving up after %d",
           escaped, DIALOG_TIMEOUT_SECONDS);

  int pipefd[2];
  if (pipe(pipefd) < 0) {
    perror("pipe (dialog)");
    return 1; /* can't ask -- default to switching */
  }

  pid_t pid = fork();
  if (pid < 0) {
    perror("fork (dialog)");
    close(pipefd[0]);
    close(pipefd[1]);
    return 1;
  }
  if (pid == 0) {
    close(pipefd[0]);
    dup2(pipefd[1], STDOUT_FILENO);
    close(pipefd[1]);
    char *args[] = {"/usr/bin/osascript", "-e", script, NULL};
    execv("/usr/bin/osascript", args);
    perror("execv (osascript)");
    _exit(1);
  }
  close(pipefd[1]);

  char output[256] = "";
  size_t total = 0;
  ssize_t n;
  while (total < sizeof(output) - 1 &&
         (n = read(pipefd[0], output + total, sizeof(output) - 1 - total)) >
             0) {
    total += n;
  }
  output[total] = '\0';
  close(pipefd[0]);
  /* May race harmlessly with handle_sigchld()'s own opportunistic reap of
   * this same pid; whichever gets there first succeeds, the other just
   * gets ECHILD. Either way this doesn't block indefinitely. */
  waitpid(pid, NULL, 0);

  /* "gave up:true" means the timeout elapsed with no click -- button
   * returned comes back empty in that case even with a default button
   * set (verified empirically), so it must be checked separately rather
   * than assumed to reflect the default. */
  if (strstr(output, "gave up:true") != NULL)
    return 1;
  return strstr(output, "button returned:Switch") != NULL;
}

/* ── Stream management ───────────────────────────────────────────────────── */

/*
 * Create and truncate log files before each stream start.
 * Truncating keeps /tmp logs from growing unboundedly across restarts.
 */
static void ensure_files(void) {
  /* Truncate logs so each session starts fresh */
  int fd;
  fd = open(SOX_LOG, O_CREAT | O_WRONLY | O_TRUNC, FILE_PERMISSIONS);
  if (fd >= 0)
    close(fd);

  LOG_V("%s Truncated logs: %s\n", PFX_DIM, SOX_LOG);
}

/*
 * Fork and exec sox as a child process.
 * sox captures audio from BlackHole 2ch and writes raw PCM to the TCP socket.
 * snapserver reads from the TCP socket and streams it to Snapcast clients.
 */
static pid_t spawn_sox(void) {
  LOG_V("%s Spawning: %s -> %s:%d  (device: \"%s\")\n", PFX_DIM, SOX, TCP_IP,
        TCP_PORT, watch_device);
  pid_t pid = fork();
  if (pid < 0) {
    perror("fork (sox)");
    return -1;
  }
  if (pid == 0) {
    /* Open SoX log for writing and redirect stderr there */
    int log_fd = open(SOX_LOG, O_WRONLY | O_APPEND | O_CREAT, FILE_PERMISSIONS);
    dup2(log_fd, STDERR_FILENO);
    close(log_fd);

    char buf_buffer[16], buf_bits[8], buf_rate[12], buf_channels[8];
    snprintf(buf_buffer, sizeof(buf_buffer), "%d", sox_buffer);
    snprintf(buf_bits, sizeof(buf_bits), "%d", sox_bits);
    snprintf(buf_rate, sizeof(buf_rate), "%d", sox_rate);
    snprintf(buf_channels, sizeof(buf_channels), "%d", sox_channels);

    /* Set up a pipe so sox stdout feeds into socat stdin */
    int pipefd[2];
    if (pipe(pipefd) < 0) {
      perror("pipe");
      _exit(1);
    }

    /* nodelay=1 disables Nagle's algorithm (TCP_NODELAY) so small PCM writes
     * are sent immediately instead of being coalesced, which plain nc does
     * not offer and which otherwise adds tens of ms of latency. */
    /* TCP4 forces IPv4 resolution of the hostname, skipping any IPv6
     * (AAAA) address mDNS also hands back, which can otherwise stall or
     * fail on networks without working IPv6 routing to the Pi. */
    char tcp_addr[128];
    snprintf(tcp_addr, sizeof(tcp_addr), "TCP4:%s:%d,nodelay=1", TCP_IP,
             TCP_PORT);
    char timeout_arg[16];
    snprintf(timeout_arg, sizeof(timeout_arg), "-T%d",
             SOCAT_INACTIVITY_TIMEOUT_SECONDS);
    char *socat_args[] = {SOCAT, "-u", timeout_arg, "-", tcp_addr, NULL};

    pid_t socat_pid = fork();
    if (socat_pid < 0) {
      perror("fork (socat)");
      _exit(1);
    }
    if (socat_pid == 0) {
      dup2(pipefd[0], STDIN_FILENO);
      close(pipefd[0]);
      close(pipefd[1]);
      execv(SOCAT, socat_args);
      perror("execv (socat)");
      _exit(1);
    }

    dup2(pipefd[1], STDOUT_FILENO);
    close(pipefd[0]);
    close(pipefd[1]);

    char *args[] = {SOX,      "--buffer",   buf_buffer,   "--multi-threaded",
                    "-t",     "coreaudio",  watch_device, "-b",
                    buf_bits, "-r",         buf_rate,     "-L",
                    "-c",     buf_channels, "-e",         sox_encoding,
                    "-t",     "raw",        "-",          NULL};
    execv(SOX, args);

    // If execv returns, it means it failed
    perror("execv (sox)");
    LOG_V("%s Failed to exec sox: %s\n", PFX_WARN, SOX);

    _exit(1);
  }
  return pid;
}

/* Start snapserver and sox, in that order */
static void start_stream(void) {
  if (sox_pid > 0) {
    LOG_V("%s Stream already running, skipping start\n", PFX_DIM);
    return;
  }
  ensure_files();
  /* Arm streaming/restart_needed *before* forking: if sox dies immediately,
   * SIGCHLD can arrive before spawn_sox() even returns. Setting these first
   * means handle_sigchld() always sees streaming=1 and never gets its
   * restart_needed=1 clobbered by a later assignment here. */
  streaming = 1;
  restart_needed = 0;
  stream_started_at = time(NULL);
  sox_pid = spawn_sox();
  printf("%s %sStream started%s (sox=%d)\n", PFX_SNAP, CLR_GREEN, CLR_RESET,
         sox_pid);
  fflush(stdout);
}

/* Stop both child processes and wait for them to fully exit */
static void stop_stream(void) {
  streaming = 0;
  restart_needed = 0;
  if (sox_pid <= 0)
    return;

  pid_t wait_sox = sox_pid;

  if (sox_pid > 0) {
    LOG_V("%s SIGKILL -> sox (pid=%d)\n", PFX_DIM, sox_pid);
    kill(sox_pid, SIGKILL);
    sox_pid = -1;
  }

  /* Wait for both to exit before returning so start_stream doesn't race */
  if (wait_sox > 0) {
    waitpid(wait_sox, NULL, 0);
    LOG_V("%s sox exited\n", PFX_DIM);
  }

  printf("%s Stream stopped\n", PFX_LOC);
  fflush(stdout);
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

/* ── Restart watchdog ────────────────────────────────────────────────────── */

/*
 * Called every 0.1 seconds by a CFRunLoopTimer.
 * Restarts the stream if a child died unexpectedly, gated by a backoff so a
 * child that keeps dying immediately (e.g. the Pi is unreachable) doesn't
 * get restarted on every tick.
 * Runs on the run loop (not in the signal handler) so fork/exec are safe.
 */
static void check_restart(CFRunLoopTimerRef timer, void *info) {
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
  if (child_died_at - stream_started_at >= (time_t)restart_backoff_seconds) {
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

/* ── Single-instance enforcement ─────────────────────────────────────────── */

/*
 * Run killall -9 with the given process name, waiting for it to finish.
 * Returns immediately if fork fails; killall's exit code is ignored.
 */
static void killall_wait(const char *name) {
  pid_t pid = fork();
  if (pid == 0) {
    execlp("killall", "killall", "-9", name, (char *)NULL);
    _exit(0);
  }
  if (pid > 0)
    waitpid(pid, NULL, 0);
}

/*
 * Run pkill with the given flag and pattern, waiting for it to finish.
 * Returns immediately if fork fails; pkill's exit code is ignored.
 */
static void pkill_wait(const char *flag, const char *pattern) {
  pid_t pid = fork();
  if (pid == 0) {
    execlp("pkill", "pkill", flag, pattern, (char *)NULL);
    _exit(0);
  }
  if (pid > 0)
    waitpid(pid, NULL, 0);
}

/*
 * Kill any stale sox/snapserver processes left over from a previous run.
 * Called once at startup before we take ownership of the stream.
 */
static void kill_existing(void) {
  LOG_V("%s Killing any stale sox/socat processes\n", PFX_DIM);
  killall_wait("sox");
  pkill_wait("-f", "sox.*coreaudio");
  pkill_wait("-f", "socat.*" TCP_IP);
  /* Brief pause to let processes fully exit before we start new ones */
  usleep(200000);
  LOG_V("%s Done\n", PFX_DIM);
}

/*
 * Write our PID to the PID file so the next instance can find and kill us.
 * If a previous instance is still running, kill it first.
 */
static void acquire_pid_file(void) {
  FILE *fp = fopen(PID_FILE, "r");
  if (fp) {
    pid_t old_pid = 0;
    fscanf(fp, "%d", &old_pid);
    fclose(fp);
    if (old_pid > 0 && kill(old_pid, 0) == 0) {
      printf("%s Killing previous instance (pid=%d)\n", PFX_WARN, old_pid);
      fflush(stdout);
      kill(old_pid, SIGTERM);
    }
  }
  fp = fopen(PID_FILE, "w");
  if (fp) {
    fprintf(fp, "%d\n", getpid());
    LOG_V("%s Acquired PID file (pid=%d)\n", PFX_DIM, getpid());
    fclose(fp);
  }
}

/*
 * By default this process relies on the LaunchAgent plist's
 * StandardOutPath/StandardErrorPath to capture printf() output. That
 * mechanism does not work once launched via `open` (LaunchServices-launched
 * processes don't inherit the invoking process's redirected file
 * descriptors the way a plain fork/exec child would), so instead we open
 * our own log file directly and dup2 it over stdout/stderr -- the same
 * approach already used for sox's own SOX_LOG. This makes logging work
 * identically regardless of launch mechanism (raw launchd
 * ProgramArguments, `open`/LaunchServices, or an interactive terminal).
 *
 * If stdout is already a terminal (interactive run from a shell), leave it
 * alone so colors/live scrollback keep working.
 */
static void init_logging(void) {
  if (isatty(STDOUT_FILENO))
    return;

  int fd = open(APP_LOG, O_WRONLY | O_CREAT | O_APPEND, FILE_PERMISSIONS);
  if (fd < 0)
    return; /* fall back to whatever fds we inherited */

  dup2(fd, STDOUT_FILENO);
  dup2(fd, STDERR_FILENO);
  if (fd > STDERR_FILENO)
    close(fd);

  setvbuf(stdout, NULL, _IOLBF, 0); /* line-buffered so log lines appear promptly */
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

  /* Run the event loop forever — CoreAudio delivers events through this */
  CFRunLoopRun();
  return 0;
}
