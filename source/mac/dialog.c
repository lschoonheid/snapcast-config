#include "dialog.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * Escapes backslashes and double quotes for embedding in an AppleScript
 * string literal, truncating safely if `out` is too small.
 */
void escape_applescript(const char *in, char *out, size_t out_size) {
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
int confirm_fallback_dialog(const char *device_name) {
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
