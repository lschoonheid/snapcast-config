/*
 * watch_channel.c
 *
 * Watches for macOS audio output device changes via CoreAudio.
 * When the output switches to BlackHole 2ch, starts the Snapcast
 * stream (snapserver + sox). When switching away, stops it.
 */

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>

/* The virtual audio device that routes audio into Snapcast */
#define BLACKHOLE_DEVICE  "BlackHole 2ch"
#undef BLACKHOLE_DEVICE
#define SNAPCAST_CHANNEL_NAME_FILE "snapcast_channel_name"

static char blackhole_device_name[256] = "BlackHole 2ch";

static void load_blackhole_device_name(void) {
    FILE *fp = fopen(SNAPCAST_CHANNEL_NAME_FILE, "r");
    if (!fp) return;

    if (fgets(blackhole_device_name, sizeof(blackhole_device_name), fp)) {
        blackhole_device_name[strcspn(blackhole_device_name, "\r\n")] = '\0';
        if (blackhole_device_name[0] == '\0')
            snprintf(blackhole_device_name, sizeof(blackhole_device_name), "%s", "BlackHole 2ch");
    }

    fclose(fp);
}

#define BLACKHOLE_DEVICE (blackhole_device_name)

__attribute__((constructor))
static void init_blackhole_device_name(void) {
    load_blackhole_device_name();
}

/* FIFO pipe that sox writes to and snapserver reads from */
#define FIFO              "/tmp/snapfifo"

#define SOX_LOG           "/tmp/sox.log"
#define SNAPSERVER_LOG    "/tmp/snapserver.log"
#define SNAPSERVER        "/opt/homebrew/bin/snapserver"
#define SOX               "/opt/homebrew/bin/sox"

/* Path to snapserver config — can be overridden at compile time via -DSNAPSERVER_CONF=... */
#ifndef SNAPSERVER_CONF
#define SNAPSERVER_CONF   "/opt/homebrew/etc/snapserver.conf"
#endif

/* Owner read+write, group and others read-only */
static const mode_t FILE_PERMISSIONS = 0644;

/* PIDs of the child processes so we can stop them later */
static pid_t sox_pid        = -1;
static pid_t snapserver_pid = -1;

/*
 * Ask CoreAudio for the name of the current default output device.
 * Returns a heap-allocated string — caller must free() it.
 * Returns NULL on failure.
 */
static char *get_default_output_device_name(void) {
    /* Step 1: get the device ID of the default output device */
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioDeviceID device_id;
    UInt32 size = sizeof(device_id);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, &device_id) != noErr)
        return NULL;

    /* Step 2: get the human-readable name of that device */
    AudioObjectPropertyAddress name_addr = {
        kAudioDevicePropertyDeviceNameCFString,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    CFStringRef name_ref = NULL;
    size = sizeof(name_ref);
    if (AudioObjectGetPropertyData(device_id, &name_addr, 0, NULL, &size, &name_ref) != noErr)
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

/*
 * Create the FIFO and log files if they don't already exist.
 * Must be called before starting the stream.
 */
static void ensure_files(void) {
    struct stat st;

    /* mkfifo creates a named pipe — sox writes to it, snapserver reads from it */
    if (stat(FIFO, &st) != 0)
        mkfifo(FIFO, FILE_PERMISSIONS);

    /* Create empty log files so sox/snapserver can open them for appending */
    int fd;
    if (stat(SOX_LOG, &st) != 0) {
        fd = open(SOX_LOG, O_CREAT | O_WRONLY, FILE_PERMISSIONS);
        if (fd >= 0) close(fd);
    }
    if (stat(SNAPSERVER_LOG, &st) != 0) {
        fd = open(SNAPSERVER_LOG, O_CREAT | O_WRONLY, FILE_PERMISSIONS);
        if (fd >= 0) close(fd);
    }
}

/*
 * Fork and exec snapserver as a child process.
 * Redirects its stdout and stderr to the snapserver log file.
 * Returns the child PID.
 */
static pid_t spawn_snapserver(void) {
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork (snapserver)");
        return -1;
    }
    if (pid == 0) {
        /* Child process: put in its own process group so killpg covers librespot too */
        setpgid(0, 0);
        /* redirect output to log, then exec snapserver */
        int fd = open(SNAPSERVER_LOG, O_WRONLY | O_APPEND | O_CREAT, FILE_PERMISSIONS);
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        close(fd);
        char *argv[] = { SNAPSERVER, "--config", SNAPSERVER_CONF, NULL };
        execv(SNAPSERVER, argv);
        _exit(1); /* only reached if execv fails */
    }
    return pid;
}

/*
 * Fork and exec sox as a child process.
 * sox captures audio from BlackHole 2ch and writes raw PCM to the FIFO.
 * snapserver reads from the FIFO and streams it to Snapcast clients.
 *
 * Opening the FIFO for writing blocks until snapserver opens it for reading —
 * this naturally synchronises the two processes.
 */
static pid_t spawn_sox(void) {
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork (sox)");
        return -1;
    }
    if (pid == 0) {
        /* Child process: wire stdout → FIFO, stderr → log, then exec sox */
        int fifo_fd = open(FIFO, O_WRONLY); /* blocks until snapserver is ready */
        dup2(fifo_fd, STDOUT_FILENO);
        close(fifo_fd);

        int log_fd = open(SOX_LOG, O_WRONLY | O_APPEND | O_CREAT, FILE_PERMISSIONS);
        dup2(log_fd, STDERR_FILENO);
        close(log_fd);

        char *argv[] = {
            SOX,
            "--buffer", "2048", "--multi-threaded",
            "-t", "coreaudio", BLACKHOLE_DEVICE, /* input: configured virtual device */
            "-b", "32", "-r", "48000", "-L", "-c", "2", "-e", "signed-integer",
            "-t", "raw", "-",                    /* output: raw PCM to stdout (→ FIFO) */
            NULL
        };
        execv(SOX, argv);
        _exit(1);
    }
    return pid;
}

/* Start snapserver and sox, in that order */
static void start_stream(void) {
    if (snapserver_pid > 0 || sox_pid > 0) {
        printf("[snapcast] Stream already running, skipping start\n");
        fflush(stdout);
        return;
    }
    ensure_files();
    snapserver_pid = spawn_snapserver();
    sox_pid        = spawn_sox();
    printf("[snapcast] Stream started (sox pid=%d, snapserver pid=%d)\n", sox_pid, snapserver_pid);
    fflush(stdout);
}

/* Stop both child processes if they are running */
static void stop_stream(void) {
    if (sox_pid <= 0 && snapserver_pid <= 0) return;
    if (sox_pid > 0)        { kill(sox_pid, SIGKILL);        sox_pid = -1; }
    if (snapserver_pid > 0) { killpg(snapserver_pid, SIGTERM); snapserver_pid = -1; }
    printf("[local]    Stream stopped\n");
    fflush(stdout);
}

/*
 * Called on startup and on every audio device change.
 * Starts the stream when BlackHole is selected, stops it otherwise.
 */
static void on_device_change(void) {
    char *name = get_default_output_device_name();
    if (!name) return;

    if (strcmp(name, BLACKHOLE_DEVICE) == 0) {
        printf("[snapcast] Output switched to: %s\n", name);
        start_stream();
    } else {
        printf("[local]    Output switched to: %s\n", name);
        stop_stream();
    }
    free(name);
}

/*
 * CoreAudio calls this function whenever the default output device changes.
 * The signature is required by AudioObjectAddPropertyListener.
 */
static OSStatus device_listener(
    AudioObjectID object,
    UInt32 num_addresses,
    const AudioObjectPropertyAddress *addresses,
    void *client_data
) {
    on_device_change();
    return noErr;
}

/*
 * Reap any child that has exited and clear its PID so start_stream
 * knows the slot is free. Without this, crashed children become zombies
 * and the stale PID blocks restarting the stream.
 */
static void handle_sigchld(int sig) {
    pid_t pid;
    while ((pid = waitpid(-1, NULL, WNOHANG)) > 0) {
        if (pid == sox_pid)        sox_pid = -1;
        if (pid == snapserver_pid) snapserver_pid = -1;
    }
}

/* On SIGINT/SIGTERM: stop the stream cleanly before exiting */
static void handle_signal(int sig) {
    stop_stream();
    exit(0);
}

int main(void) {
    /* Clean up child processes on Ctrl+C or when the LaunchAgent stops us */
    signal(SIGINT,   handle_signal);
    signal(SIGTERM,  handle_signal);
    signal(SIGCHLD,  handle_sigchld);

    printf("SNAPSERVER_CONF: %s\n", SNAPSERVER_CONF);
    fflush(stdout);

    /* Handle the current device state immediately on startup */
    on_device_change();

    /* Register a listener so CoreAudio notifies us of future device changes */
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioObjectAddPropertyListener(kAudioObjectSystemObject, &addr, device_listener, NULL);

    /* Run the event loop forever — CoreAudio delivers events through this */
    CFRunLoopRun();
    return 0;
}
