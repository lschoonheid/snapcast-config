#ifndef COREAUDIO_H
#define COREAUDIO_H

#include <CoreAudio/CoreAudio.h>

/* Returns the AudioDeviceID of the current default output device, or
 * kAudioObjectUnknown on failure. */
AudioDeviceID get_output_device_id(void);

/* Returns the human-readable name of the given device as a heap string.
 * Caller must free(). Returns NULL on failure. */
char *get_device_name(AudioDeviceID device_id);

/* Returns the name of the current default output device as a heap string.
 * Caller must free(). Returns NULL on failure. */
char *get_output_device_name(void);

/* Sets the system default output device. Used to fall back to the user's
 * previous device when nobody appears to be listening on the outgoing
 * stream (see AUDIO_FALLBACK_THRESHOLD_SECONDS in dialog.h). */
OSStatus set_output_device(AudioDeviceID device_id);

/* Returns 1 if device_id is currently among the system's known audio
 * devices, 0 otherwise. A remembered "previous device" (e.g. Bluetooth
 * headphones) may have been disconnected in the time since it was
 * recorded -- macOS itself never falls back to a device that's no longer
 * present, so neither should we; see find_builtin_output_device() for
 * the guaranteed-present fallback used when this returns 0. */
int is_device_available(AudioDeviceID device_id);

/* Finds the built-in audio output device (the Mac's own speakers/headphone
 * jack). Used as the fallback target when we've never observed a switch
 * away from watch_device this run -- e.g. it was already the default
 * output when the service started, which is the common case since users
 * typically leave it on watch_device rather than toggling it each time.
 * Returns kAudioObjectUnknown if none is found. */
AudioDeviceID find_builtin_output_device(void);

/* Returns the nominal sample rate of device_id in Hz, or 0 on failure. */
Float64 get_device_sample_rate(AudioDeviceID device_id);

/* Sets the nominal sample rate of device_id in Hz. CoreAudio applies the
 * change asynchronously, so re-read it with get_device_sample_rate(). */
OSStatus set_device_sample_rate(AudioDeviceID device_id, Float64 rate);

#endif /* COREAUDIO_H */
