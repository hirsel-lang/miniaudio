/* Isolated miniaudio implementation translation unit.
 *
 * Backends enabled:
 * - Always: MA_ENABLE_NULL (deterministic headless/CI null backend).
 * - When HMA_ENABLE_DEVICE_BACKENDS=1 (post-6379 L1 system-library link):
 *   - Linux: MA_ENABLE_PULSEAUDIO (serves both PulseAudio and PipeWire via
 *     pipewire-pulse; miniaudio 0.11.26 has no native PipeWire backend).
 *   - macOS: MA_ENABLE_COREAUDIO.
 *
 * Backends turned OFF:
 * - WASAPI, DirectSound, WinMM, ALSA, JACK, sndio, audio(4), OSS, AAudio,
 *   OpenSL, WebAudio, Custom.
 *
 * Modules turned OFF:
 * - MA_NO_DECODING, MA_NO_ENCODING, MA_NO_GENERATION, MA_NO_RESOURCE_MANAGER,
 *   MA_NO_ENGINE.
 *
 * Runtime linking turned OFF:
 * - MA_NO_RUNTIME_LINKING (FFI-3 forbids dlopen/dlsym).
 */
#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_NO_RUNTIME_LINKING
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_ENGINE
#define MA_ENABLE_NULL

#ifdef HMA_ENABLE_DEVICE_BACKENDS
#if defined(__APPLE__)
#define MA_ENABLE_COREAUDIO
#elif defined(__linux__)
#define MA_ENABLE_PULSEAUDIO
#endif
#endif

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"
