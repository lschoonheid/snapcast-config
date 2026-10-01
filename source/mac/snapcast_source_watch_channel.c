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
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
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
#define SOX "/opt/homebrew/bin/sox"

/* If the TCP connection goes silently dead (e.g. VPN drops it without
 * closing), a write() to it can block forever, so the relay would never
 * notice and the SIGCHLD-based watchdog would never fire. SO_SNDTIMEO makes
 * a stalled write() fail after this many seconds instead of blocking
 * forever, so the relay can exit and the watchdog picks it up. */
#define RELAY_SEND_TIMEOUT_SECONDS 10

/* Owner read+write, group and others read-only */
static const mode_t FILE_PERMISSIONS = 0644;

/* Name of the virtual device to watch — loaded from file, defaults to BlackHole
 * 2ch */
static char watch_device[256] = "BlackHole 2ch";

/* sox audio format parameters — overridable via CLI */
// Lower buffer size means TCP connection stability is more important; if tcp
// server is not reading fast enough the relay will block and sox will drop
// audio frames, causing stuttering. Higher buffer size means more latency but
// more stability. 1024 ~10 ms
static int sox_buffer = 4096;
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
static pid_t relay_pid = -1;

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

/* ── CoreAudio helpers ───────────────────────────────────────────────────── */

/*
 * Returns the name of the current default output device as a heap string.
 * Caller must free(). Returns NULL on failure.
 */
static char *get_output_device_name(void) {
  AudioObjectPropertyAddress addr = {kAudioHardwarePropertyDefaultOutputDevice,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
  AudioDeviceID device_id;
  UInt32 size = sizeof(device_id);
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL,
                                 &size, &device_id) != noErr)
    return NULL;

  /* Step 2: get the human-readable name of that device */
  AudioObjectPropertyAddress name_addr = {
      kAudioDevicePropertyDeviceNameCFString, kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain};
  CFStringRef name_ref = NULL;
  size = sizeof(CFStringRef);
  if (AudioObjectGetPropertyData(device_id, &name_addr, 0, NULL, &size,
                                 &name_ref) != noErr)
    return NULL;

  /* Step 3: convert the CoreFoundation string to a plain C string */
  char *name = malloc(256);
  if (!CFStringGetCString(name_ref, name, 256, kCFStringEncodingUTF8)) {
    free(name);
    CFRelease(name_ref);
    return NULL;
  }
  CFRelease(name_ref);
  return name;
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
 * Fork and exec sox as a child process, writing raw PCM to pipe_write_fd.
 * sox captures audio from BlackHole 2ch; the relay (spawn_relay) forwards
 * pipe_read_fd's bytes to the TCP socket that snapserver reads from.
 */
static pid_t spawn_sox(int pipe_read_fd, int pipe_write_fd) {
  LOG_V("%s Spawning: %s (device: \"%s\")\n", PFX_DIM, SOX, watch_device);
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

    close(pipe_read_fd); /* unused inherited read end */
    dup2(pipe_write_fd, STDOUT_FILENO);
    close(pipe_write_fd);

    char buf_buffer[16], buf_bits[8], buf_rate[12], buf_channels[8];
    snprintf(buf_buffer, sizeof(buf_buffer), "%d", sox_buffer);
    snprintf(buf_bits, sizeof(buf_bits), "%d", sox_bits);
    snprintf(buf_rate, sizeof(buf_rate), "%d", sox_rate);
    snprintf(buf_channels, sizeof(buf_channels), "%d", sox_channels);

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

/*
 * Resolves host:port to IPv4 only (skipping any IPv6/AAAA address mDNS also
 * hands back, which can otherwise stall or fail on networks without working
 * IPv6 routing to the Pi) and returns a connected, TCP_NODELAY socket, or -1.
 */
static int connect_tcp_ipv4(const char *host, int port) {
  char port_str[8];
  snprintf(port_str, sizeof(port_str), "%d", port);

  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;

  struct addrinfo *res;
  int gai_err = getaddrinfo(host, port_str, &hints, &res);
  if (gai_err != 0) {
    fprintf(stderr, "getaddrinfo(%s): %s\n", host, gai_strerror(gai_err));
    return -1;
  }

  int fd = -1;
  for (struct addrinfo *rp = res; rp != NULL; rp = rp->ai_next) {
    fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
    if (fd < 0)
      continue;
    if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0)
      break;
    close(fd);
    fd = -1;
  }
  freeaddrinfo(res);

  if (fd < 0) {
    perror("connect (relay)");
    return -1;
  }

  /* Disables Nagle's algorithm so small PCM writes are sent immediately
   * instead of being coalesced, which otherwise adds tens of ms of latency. */
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

  struct timeval tv;
  tv.tv_sec = RELAY_SEND_TIMEOUT_SECONDS;
  tv.tv_usec = 0;
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  return fd;
}

/*
 * Runs in a forked child that never execv()s, so it keeps running as the
 * same signed binary as the main watcher - unlike an external socat process,
 * which macOS's Local Network Privacy silently blocks when a VPN is active,
 * since socat is unsigned/unentitled and launchd never prompts for it.
 * Forwards raw PCM from pipe_read_fd to the TCP socket. Exits on any read or
 * write failure (including a SO_SNDTIMEO timeout on a stalled connection),
 * which the parent's SIGCHLD handler picks up.
 */
static void run_relay(int pipe_read_fd) {
  int sock_fd = connect_tcp_ipv4(TCP_IP, TCP_PORT);
  if (sock_fd < 0)
    _exit(1);

  char buf[65536];
  for (;;) {
    ssize_t n = read(pipe_read_fd, buf, sizeof(buf));
    if (n == 0)
      _exit(0); /* sox closed its end (exited) - nothing left to relay */
    if (n < 0) {
      perror("read (relay<-pipe)");
      _exit(1);
    }

    ssize_t written = 0;
    while (written < n) {
      ssize_t w = write(sock_fd, buf + written, n - written);
      if (w < 0) {
        perror("write (relay->tcp)");
        _exit(1);
      }
      written += w;
    }
  }
}

static pid_t spawn_relay(int pipe_read_fd, int pipe_write_fd) {
  pid_t pid = fork();
  if (pid < 0) {
    perror("fork (relay)");
    return -1;
  }
  if (pid == 0) {
    close(pipe_write_fd); /* unused inherited write end; without this,
                             read() in run_relay would never see EOF */
    /* Reset to default disposition: this child never forks its own
     * children and shouldn't act on signals meant for the main watcher. */
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGCHLD, SIG_DFL);
    run_relay(pipe_read_fd);
    _exit(1); /* run_relay always exits itself; unreachable */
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

  int pipefd[2];
  if (pipe(pipefd) < 0) {
    perror("pipe");
    return;
  }

  /* Arm streaming/restart_needed *before* forking: if a child dies
   * immediately, SIGCHLD can arrive before spawn_sox()/spawn_relay() even
   * return. Setting these first means handle_sigchld() always sees
   * streaming=1 and never gets its restart_needed=1 clobbered by a later
   * assignment here. */
  streaming = 1;
  restart_needed = 0;
  stream_started_at = time(NULL);
  relay_pid = spawn_relay(pipefd[0], pipefd[1]);
  sox_pid = spawn_sox(pipefd[0], pipefd[1]);
  close(pipefd[0]);
  close(pipefd[1]);

  printf("%s %sStream started%s (sox=%d, relay=%d)\n", PFX_SNAP, CLR_GREEN,
         CLR_RESET, sox_pid, relay_pid);
  fflush(stdout);
}

/* Stop both child processes and wait for them to fully exit */
static void stop_stream(void) {
  streaming = 0;
  restart_needed = 0;
  if (sox_pid <= 0 && relay_pid <= 0)
    return;

  pid_t wait_sox = sox_pid;
  pid_t wait_relay = relay_pid;

  if (sox_pid > 0) {
    LOG_V("%s SIGKILL -> sox (pid=%d)\n", PFX_DIM, sox_pid);
    kill(sox_pid, SIGKILL);
    sox_pid = -1;
  }
  if (relay_pid > 0) {
    LOG_V("%s SIGKILL -> relay (pid=%d)\n", PFX_DIM, relay_pid);
    kill(relay_pid, SIGKILL);
    relay_pid = -1;
  }

  /* Wait for both to exit before returning so start_stream doesn't race */
  if (wait_sox > 0) {
    waitpid(wait_sox, NULL, 0);
    LOG_V("%s sox exited\n", PFX_DIM);
  }
  if (wait_relay > 0) {
    waitpid(wait_relay, NULL, 0);
    LOG_V("%s relay exited\n", PFX_DIM);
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
    start_stream();
  } else {
    printf("%s Output -> %s%s%s\n", PFX_LOC, CLR_YELLOW, name, CLR_RESET);
    stop_stream();
    /* A deliberate stop should always start fresh next time, not inherit
     * backoff accumulated from a prior failure storm. */
    restart_backoff_seconds = RESTART_BACKOFF_MIN_SECONDS;
    next_restart_allowed_at = 0;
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
    if (pid == relay_pid)
      relay_pid = -1;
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
   * reset to the minimum. Otherwise it died quickly again -- back off further.
   * Uses child_died_at (set at the moment it actually died), not `now`
   * (which is only read once the backoff gate above has already elapsed) --
   * otherwise this would measure how long we waited in backoff, not how
   * long the child survived, and would spuriously look "recovered" every time.
   */
  if ((double)(child_died_at - stream_started_at) >= restart_backoff_seconds) {
    restart_backoff_seconds = RESTART_BACKOFF_MIN_SECONDS;
  } else {
    restart_backoff_seconds *= 2;
    if (restart_backoff_seconds > RESTART_BACKOFF_MAX_SECONDS)
      restart_backoff_seconds = RESTART_BACKOFF_MAX_SECONDS;
  }
  next_restart_allowed_at = now + restart_backoff_seconds;

  printf("%s Child exited unexpectedly -- restarting (next backoff %.0fs)\n",
         PFX_WARN, restart_backoff_seconds);
  fflush(stdout);
  stop_stream();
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
  /* socat is no longer spawned by this binary, but clean up any leftover
   * from a previous build that still used it. */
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

/* ── Entry point ─────────────────────────────────────────────────────────── */

int main(int argc, char **argv) {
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
