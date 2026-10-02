#ifndef PROCESS_UTILS_H
#define PROCESS_UTILS_H

/*
 * Run killall -9 with the given process name, waiting for it to finish.
 * Returns immediately if fork fails; killall's exit code is ignored.
 */
void killall_wait(const char *name);

/*
 * Run pkill with the given flag and pattern, waiting for it to finish.
 * Returns immediately if fork fails; pkill's exit code is ignored.
 */
void pkill_wait(const char *flag, const char *pattern);

/*
 * Kill any stale sox/snapserver processes left over from a previous run.
 * Called once at startup before we take ownership of the stream.
 */
void kill_existing(void);

/*
 * Write our PID to the PID file so the next instance can find and kill us.
 * If a previous instance is still running, kill it first.
 */
void acquire_pid_file(void);

#endif /* PROCESS_UTILS_H */
