#ifndef STREAM_H
#define STREAM_H

#include <signal.h>
#include <sys/types.h>
#include <time.h>

/* PID of the sox child process so we can stop it later. Shared with
 * handle_sigchld() in main.c, which clears this when sox exits. */
extern pid_t sox_pid;

/* Whether the stream is supposed to be running right now. Shared with
 * handle_sigchld() (main.c) and check_restart() (watchdog.c), which only
 * treat a child's exit as unexpected while this is true. */
extern volatile sig_atomic_t streaming;

/* Set by handle_sigchld() (main.c) when a child dies unexpectedly; cleared
 * by check_restart() (watchdog.c) once it's processed the restart. */
extern volatile sig_atomic_t restart_needed;

/* When start_stream() last forked sox/socat. Read by check_restart()
 * (watchdog.c) to measure how long an attempt actually survived. */
extern time_t stream_started_at;

/* How long socat will sit "connected" but silent before giving up (see
 * stream.c). watchdog.c's recovery threshold must stay meaningfully larger
 * than this, or a connection that's actually still dead -- just taking the
 * full inactivity timeout to die, rather than failing the connect() outright
 * -- gets misclassified as having "recovered". */
#define SOCAT_INACTIVITY_TIMEOUT_SECONDS 10

/*
 * Create and truncate log files before each stream start.
 * Truncating keeps /tmp logs from growing unboundedly across restarts.
 */
void ensure_files(void);

/*
 * Fork and exec sox as a child process.
 * sox captures audio from BlackHole 2ch and writes raw PCM to the TCP socket.
 * snapserver reads from the TCP socket and streams it to Snapcast clients.
 */
pid_t spawn_sox(void);

/* Start sox (and socat), in that order */
void start_stream(void);

/* Stop the child process and wait for it to fully exit */
void stop_stream(void);

#endif /* STREAM_H */
