#ifndef LOGGING_H
#define LOGGING_H

#include <stdio.h>

extern int verbose;
extern int use_color;

#define CLR_RESET (use_color ? "\033[0m" : "")
#define CLR_GREEN (use_color ? "\033[32m" : "")
#define CLR_YELLOW (use_color ? "\033[33m" : "")
#define CLR_CYAN (use_color ? "\033[36m" : "")

#define PFX_SNAP                                                              \
  (use_color ? "\033[1;36m[tcp-snapcast]\033[0m" : "[tcp-snapcast]")
#define PFX_LOC (use_color ? "\033[1;33m[local]   \033[0m" : "[local]   ")
#define PFX_WARN                                                              \
  (use_color ? "\033[1;31m[tcp-snapcast]\033[0m" : "[tcp-snapcast]")
#define PFX_DIM (use_color ? "\033[2m[tcp-snapcast]\033[0m" : "[tcp-snapcast]")

#define LOG_V(...)                                                            \
  do {                                                                        \
    if (verbose) {                                                           \
      printf(__VA_ARGS__);                                                   \
      fflush(stdout);                                                        \
    }                                                                        \
  } while (0)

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
void init_logging(void);

#endif /* LOGGING_H */
