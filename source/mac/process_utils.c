#include "process_utils.h"

#include "config.h"
#include "logging.h"

#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * Run killall -9 with the given process name, waiting for it to finish.
 * Returns immediately if fork fails; killall's exit code is ignored.
 */
void killall_wait(const char *name) {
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
void pkill_wait(const char *flag, const char *pattern) {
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
void kill_existing(void) {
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
void acquire_pid_file(void) {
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
