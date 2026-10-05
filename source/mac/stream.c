#include "stream.h"

#include "config.h"
#include "logging.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* If the TCP connection goes silently dead (e.g. VPN drops it without
 * closing), neither sox nor socat exit on their own, so the SIGCHLD-based
 * watchdog never fires. socat's -T flag exits the process after this many
 * seconds of total inactivity, turning a silent stall into a child exit
 * that the existing watchdog picks up. Declared in stream.h since
 * watchdog.c's recovery threshold needs to stay in sync with it. */

/* PIDs of the child processes so we can stop them later */
pid_t sox_pid = -1;

volatile sig_atomic_t streaming = 0;
volatile sig_atomic_t restart_needed = 0;

time_t stream_started_at = 0;

/*
 * Create and truncate log files before each stream start.
 * Truncating keeps /tmp logs from growing unboundedly across restarts.
 */
void ensure_files(void) {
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
pid_t spawn_sox(void) {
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
void start_stream(void) {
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
void stop_stream(void) {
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
