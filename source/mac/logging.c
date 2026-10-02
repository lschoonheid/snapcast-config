#include "logging.h"
#include "config.h"

#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int verbose = 0;
int use_color = 0;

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
void init_logging(void) {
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
