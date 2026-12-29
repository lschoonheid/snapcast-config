#include "coreaudio.h"

#include <CoreFoundation/CoreFoundation.h>
#include <stdlib.h>

/* ── CoreAudio helpers ───────────────────────────────────────────────────── */

/*
 * Returns the AudioDeviceID of the current default output device, or
 * kAudioObjectUnknown on failure.
 */
AudioDeviceID get_output_device_id(void) {
  AudioObjectPropertyAddress addr = {kAudioHardwarePropertyDefaultOutputDevice,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
  AudioDeviceID device_id = kAudioObjectUnknown;
  UInt32 size = sizeof(device_id);
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL,
                                 &size, &device_id) != noErr)
    return kAudioObjectUnknown;
  return device_id;
}

/*
 * Returns the human-readable name of the given device as a heap string.
 * Caller must free(). Returns NULL on failure.
 */
char *get_device_name(AudioDeviceID device_id) {
  AudioObjectPropertyAddress name_addr = {
      kAudioDevicePropertyDeviceNameCFString, kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain};
  CFStringRef name_ref = NULL;
  UInt32 size = sizeof(CFStringRef);
  if (AudioObjectGetPropertyData(device_id, &name_addr, 0, NULL, &size,
                                 &name_ref) != noErr)
    return NULL;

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
 * Returns the name of the current default output device as a heap string.
 * Caller must free(). Returns NULL on failure.
 */
char *get_output_device_name(void) {
  AudioDeviceID device_id = get_output_device_id();
  if (device_id == kAudioObjectUnknown)
    return NULL;
  return get_device_name(device_id);
}

/*
 * Sets the system default output device. Used to fall back to the user's
 * previous device when nobody appears to be listening on the outgoing
 * stream (see AUDIO_FALLBACK_THRESHOLD_SECONDS).
 */
OSStatus set_output_device(AudioDeviceID device_id) {
  AudioObjectPropertyAddress addr = {kAudioHardwarePropertyDefaultOutputDevice,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
  return AudioObjectSetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL,
                                     sizeof(device_id), &device_id);
}

/*
 * Returns the nominal sample rate of device_id in Hz, or 0 on failure.
 */
Float64 get_device_sample_rate(AudioDeviceID device_id) {
  AudioObjectPropertyAddress addr = {kAudioDevicePropertyNominalSampleRate,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
  Float64 rate = 0;
  UInt32 size = sizeof(rate);
  if (AudioObjectGetPropertyData(device_id, &addr, 0, NULL, &size, &rate) !=
      noErr)
    return 0;
  return rate;
}

/*
 * Sets the nominal sample rate of device_id in Hz. Asynchronous: callers
 * re-read the rate to see whether it took effect.
 */
OSStatus set_device_sample_rate(AudioDeviceID device_id, Float64 rate) {
  AudioObjectPropertyAddress addr = {kAudioDevicePropertyNominalSampleRate,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
  return AudioObjectSetPropertyData(device_id, &addr, 0, NULL, sizeof(rate),
                                    &rate);
}

/*
 * Returns 1 if device_id is currently among the system's known audio
 * devices, 0 otherwise. A remembered "previous device" (e.g. Bluetooth
 * headphones) may have been disconnected in the time since we recorded
 * it -- macOS itself never falls back to a device that's no longer
 * present, so neither should we; see find_builtin_output_device() for
 * the guaranteed-present fallback used when this returns 0.
 */
int is_device_available(AudioDeviceID device_id) {
  AudioObjectPropertyAddress devs_addr = {kAudioHardwarePropertyDevices,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain};
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &devs_addr, 0,
                                     NULL, &size) != noErr)
    return 0;
  int count = size / sizeof(AudioDeviceID);
  AudioDeviceID *devs = malloc(size);
  if (!devs)
    return 0;
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &devs_addr, 0, NULL,
                                 &size, devs) != noErr) {
    free(devs);
    return 0;
  }
  int found = 0;
  for (int i = 0; i < count; i++) {
    if (devs[i] == device_id) {
      found = 1;
      break;
    }
  }
  free(devs);
  return found;
}

/*
 * Finds the built-in audio output device (the Mac's own speakers/headphone
 * jack). Used as the fallback target when we've never observed a switch
 * away from watch_device this run -- e.g. it was already the default
 * output when the service started, which is the common case since users
 * typically leave it on watch_device rather than toggling it each time.
 * Returns kAudioObjectUnknown if none is found.
 */
AudioDeviceID find_builtin_output_device(void) {
  AudioObjectPropertyAddress devs_addr = {kAudioHardwarePropertyDevices,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain};
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &devs_addr, 0,
                                     NULL, &size) != noErr)
    return kAudioObjectUnknown;

  int count = size / sizeof(AudioDeviceID);
  AudioDeviceID *devs = malloc(size);
  if (!devs)
    return kAudioObjectUnknown;
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &devs_addr, 0, NULL,
                                 &size, devs) != noErr) {
    free(devs);
    return kAudioObjectUnknown;
  }

  AudioDeviceID result = kAudioObjectUnknown;
  for (int i = 0; i < count; i++) {
    AudioObjectPropertyAddress transport_addr = {
        kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    UInt32 transport = 0;
    UInt32 tsize = sizeof(transport);
    if (AudioObjectGetPropertyData(devs[i], &transport_addr, 0, NULL, &tsize,
                                   &transport) != noErr)
      continue;
    if (transport != kAudioDeviceTransportTypeBuiltIn)
      continue;

    /* Must actually have output streams, not just be a built-in mic */
    AudioObjectPropertyAddress stream_addr = {kAudioDevicePropertyStreams,
                                              kAudioDevicePropertyScopeOutput,
                                              kAudioObjectPropertyElementMain};
    UInt32 stream_size = 0;
    if (AudioObjectGetPropertyDataSize(devs[i], &stream_addr, 0, NULL,
                                       &stream_size) == noErr &&
        stream_size > 0) {
      result = devs[i];
      break;
    }
  }
  free(devs);
  return result;
}
