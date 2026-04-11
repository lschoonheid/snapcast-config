/*
 * snapstream.c
 *
 * Watches for macOS audio output device changes via CoreAudio.
 * When the default output switches to the configured virtual device
 * (BlackHole), starts snapserver and sox to stream audio to Snapcast clients.
 * When switching away, stops both processes cleanly.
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
#include <unistd.h>

/* ── Logging ─────────────────────────────────────────────────────────────── */

static int verbose = 0;
static int use_color = 0;

#define CLR_RESET (use_color ? "\033[0m" : "")
#define CLR_GREEN (use_color ? "\033[32m" : "")
#define CLR_YELLOW (use_color ? "\033[33m" : "")
#define CLR_CYAN (use_color ? "\033[36m" : "")

#define PFX_SNAP (use_color ? "\033[1;36m[snapcast]\033[0m" : "[snapcast]")
#define PFX_LOC (use_color ? "\033[1;33m[local]   \033[0m" : "[local]   ")
#define PFX_WARN (use_color ? "\033[1;31m[snapcast]\033[0m" : "[snapcast]")
#define PFX_DIM (use_color ? "\033[2m[snapcast]\033[0m" : "[snapcast]")

#define LOG_V(...)                                                             \
  do {                                                                         \
    if (verbose) {                                                             \
      printf(__VA_ARGS__);                                                     \
      fflush(stdout);                                                          \
    }                                                                          \
  } while (0)

/* ── Configuration ───────────────────────────────────────────────────────── */

/*
 * The virtual audio device name is read from SNAPCAST_CHANNEL_NAME_FILE at
 * startup. The Makefile bakes in the absolute path via
 * -DSNAPCAST_CHANNEL_NAME_FILE.
 */
#ifndef SNAPCAST_CHANNEL_NAME_FILE
#define SNAPCAST_CHANNEL_NAME_FILE "snapcast_channel_name"
#endif

/* Path to snapserver config — can be overridden at compile time via
 * -DSNAPSERVER_CONF=... */
#ifndef SNAPSERVER_CONF
#define SNAPSERVER_CONF "/opt/homebrew/etc/snapserver.conf"
#endif

#define SNAPCAST_STREAM_NAME "Macbook"
#define SOX_LOG "/tmp/sox.log"
#define SNAPSERVER_LOG "/tmp/snapserver.log"
#define SNAPSERVER_RUNTIME_CONF "/tmp/snapserver_runtime.conf"
#define PID_FILE "/tmp/snapstream.pid"
#define SNAPSERVER "/opt/homebrew/bin/snapserver"
#define SOX "/opt/homebrew/bin/sox"

/* Owner read+write, group and others read-only */
static const mode_t FILE_PERMISSIONS = 0644;

/* Name of the virtual device to watch — loaded from file, defaults to BlackHole
 * 2ch */
static char watch_device[256] = "BlackHole 2ch";

/* sox audio format parameters — overridable via CLI */
static int sox_buffer = 2048;
static int sox_bits = 32;
static int sox_rate = 48000;
static int sox_channels = 2;
static char sox_encoding[64] = "signed-integer";

static void load_watch_device(void) {
  FILE *fp = fopen(SNAPCAST_CHANNEL_NAME_FILE, "r");
  if (!fp) {
    LOG_V("%s Could not open %s, using default: \"%s\"\n", PFX_DIM,
          SNAPCAST_CHANNEL_NAME_FILE, watch_device);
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
static pid_t snapserver_pid = -1;

/* Anonymous pipe connecting sox (write end) to snapserver (read end) */
static int pipe_read_fd = -1;
static int pipe_write_fd = -1;

static volatile sig_atomic_t streaming = 0;
static volatile sig_atomic_t restart_needed = 0;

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

/* Truncate log files before each stream start to keep /tmp from growing. */
static void truncate_logs(void) {
  int fd;
  fd = open(SOX_LOG, O_CREAT | O_WRONLY | O_TRUNC, FILE_PERMISSIONS);
  if (fd >= 0)
    close(fd);
  fd = open(SNAPSERVER_LOG, O_CREAT | O_WRONLY | O_TRUNC, FILE_PERMISSIONS);
  if (fd >= 0)
    close(fd);
  LOG_V("%s Truncated logs: %s, %s\n", PFX_DIM, SOX_LOG, SNAPSERVER_LOG);
}

/*
 * Write a runtime snapserver conf to SNAPSERVER_RUNTIME_CONF.
 * Copies SNAPSERVER_CONF line-by-line, injecting the pipe source URI
 * immediately after the [stream] header so it appears alongside librespot.
 * snapserver doesn't support a --stream CLI flag, so we must write the fd
 * path (which is only known after pipe()) into the conf at startup.
 */
static void write_runtime_conf(void) {
  char pipe_line[512];
  snprintf(pipe_line, sizeof(pipe_line),
           "source = pipe:///dev/fd/%d?name=%s&sampleformat=%d:%d:%d&codec=pcm&buffer=%d\n",
           pipe_read_fd, SNAPCAST_STREAM_NAME, sox_rate, sox_bits, sox_channels,
           sox_buffer);

  FILE *out = fopen(SNAPSERVER_RUNTIME_CONF, "w");
  if (!out) { perror("fopen (runtime conf)"); return; }

  FILE *base = fopen(SNAPSERVER_CONF, "r");
  int injected = 0;
  if (base) {
    char line[1024];
    while (fgets(line, sizeof(line), base)) {
      fputs(line, out);
      /* Insert pipe source right after [stream] so it joins the section */
      if (!injected && strncmp(line, "[stream]", 8) == 0) {
        fputs(pipe_line, out);
        injected = 1;
      }
    }
    fclose(base);
  }
  if (!injected) {
    /* Base conf had no [stream] section — prepend one */
    fprintf(out, "[stream]\n%s\n", pipe_line);
  }

  fclose(out);
  LOG_V("%s Wrote runtime conf: %s\n", PFX_DIM, SNAPSERVER_RUNTIME_CONF);
}

/*
 * Fork and exec snapserver using the runtime conf.
 * The runtime conf includes the pipe source with the correct /dev/fd/<N> path.
 */
static pid_t spawn_snapserver(void) {
  write_runtime_conf();

  LOG_V("%s Spawning: %s --config %s\n", PFX_DIM, SNAPSERVER,
        SNAPSERVER_RUNTIME_CONF);
  pid_t pid = fork();
  if (pid < 0) {
    perror("fork (snapserver)");
    LOG_V("%s Failed to fork snapserver process\n", PFX_WARN);
    return -1;
  }
  if (pid == 0) {
    setpgid(0, 0); /* own process group so killpg also covers librespot */

    /* Close the write end — snapserver must not hold it or EOF never arrives */
    close(pipe_write_fd);

    int fd =
        open(SNAPSERVER_LOG, O_WRONLY | O_APPEND | O_CREAT, FILE_PERMISSIONS);
    dup2(fd, STDOUT_FILENO);
    dup2(fd, STDERR_FILENO);
    close(fd);

    char *args[] = {SNAPSERVER, "--config", SNAPSERVER_RUNTIME_CONF, NULL};
    execv(SNAPSERVER, args);

    perror("execv (snapserver)");
    _exit(1);
  }
  return pid;
}

/*
 * Fork and exec sox as a child process.
 * sox captures audio from the CoreAudio device and writes raw PCM to the
 * write end of the anonymous pipe, which snapserver reads on the other end.
 */
static pid_t spawn_sox(void) {
  LOG_V("%s Spawning: %s -> pipe (device: \"%s\")\n", PFX_DIM, SOX,
        watch_device);
  pid_t pid = fork();
  if (pid < 0) {
    perror("fork (sox)");
    return -1;
  }
  if (pid == 0) {
    /* Close the read end — sox only needs to write */
    close(pipe_read_fd);
    dup2(pipe_write_fd, STDOUT_FILENO);
    close(pipe_write_fd);

    int log_fd = open(SOX_LOG, O_WRONLY | O_APPEND | O_CREAT, FILE_PERMISSIONS);
    dup2(log_fd, STDERR_FILENO);
    close(log_fd);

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

/* Start snapserver and sox, in that order */
static void start_stream(void) {
  if (snapserver_pid > 0 || sox_pid > 0) {
    LOG_V("%s Stream already running, skipping start\n", PFX_DIM);
    return;
  }
  int fds[2];
  if (pipe(fds) < 0) {
    perror("pipe");
    return;
  }
  pipe_read_fd = fds[0];
  pipe_write_fd = fds[1];

  truncate_logs();
  snapserver_pid = spawn_snapserver();
  sox_pid = spawn_sox();

  /* Parent no longer needs either end — only the children do */
  close(pipe_read_fd);  pipe_read_fd = -1;
  close(pipe_write_fd); pipe_write_fd = -1;

  streaming = 1;
  restart_needed = 0;
  printf("%s %sStream started%s (sox=%d, snapserver=%d)\n", PFX_SNAP, CLR_GREEN,
         CLR_RESET, sox_pid, snapserver_pid);
  fflush(stdout);
}

/* Stop both child processes and wait for them to fully exit */
static void stop_stream(void) {
  streaming = 0;
  restart_needed = 0;

  /* Close any pipe fds still open in the parent (edge case: stop before both children forked) */
  if (pipe_read_fd >= 0)  { close(pipe_read_fd);  pipe_read_fd = -1; }
  if (pipe_write_fd >= 0) { close(pipe_write_fd); pipe_write_fd = -1; }

  if (sox_pid <= 0 && snapserver_pid <= 0)
    return;

  pid_t wait_sox = sox_pid;
  pid_t wait_snapserver = snapserver_pid;

  if (sox_pid > 0) {
    LOG_V("%s SIGKILL -> sox (pid=%d)\n", PFX_DIM, sox_pid);
    kill(sox_pid, SIGKILL);
    sox_pid = -1;
  }
  if (snapserver_pid > 0) {
    LOG_V("%s SIGKILL -> snapserver group (pgid=%d)\n", PFX_DIM,
          snapserver_pid);
    killpg(snapserver_pid, SIGKILL);
    snapserver_pid = -1;
  }

  /* Wait for both to exit before returning so start_stream doesn't race */
  if (wait_sox > 0) {
    waitpid(wait_sox, NULL, 0);
    LOG_V("%s sox exited\n", PFX_DIM);
  }
  if (wait_snapserver > 0) {
    waitpid(wait_snapserver, NULL, 0);
    LOG_V("%s snapserver exited\n", PFX_DIM);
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
    if (pid == snapserver_pid)
      snapserver_pid = -1;
  }
  /* Signal the run loop to restart if a child died unexpectedly */
  if (streaming)
    restart_needed = 1;
}

static void handle_signal(int sig) {
  stop_stream();
  exit(0);
}

/* ── Restart watchdog ────────────────────────────────────────────────────── */

/*
 * Called every second by a CFRunLoopTimer.
 * Restarts the stream if a child died unexpectedly.
 * Runs on the run loop (not in the signal handler) so fork/exec are safe.
 */
static void check_restart(CFRunLoopTimerRef timer, void *info) {
  if (!restart_needed)
    return;
  restart_needed = 0;
  printf("%s Child exited unexpectedly -- restarting\n", PFX_WARN);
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
  LOG_V("%s Killing any stale snapserver/sox processes\n", PFX_DIM);
  killall_wait("snapserver");
  pkill_wait("-f", "sox.*coreaudio");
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
  LOG_V("%s Config: %s\n", PFX_DIM, SNAPSERVER_CONF);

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
