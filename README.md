# `hirsel.ai/miniaudio`

Native `miniaudio` 48 kHz audio device bridge, 3D spatial mixer, MIT Media Lab KEMAR HRTF convolver, and occlusion/reverb DSP hooks for Hirsel, shipped as FFI-3 prefixed static archives (`hma_*`) for `x86_64-unknown-linux-gnu` and `aarch64-apple-darwin`.

## Upstream sources & licenses

- **miniaudio:** `mackron/miniaudio` tag `0.11.26` (commit `877ea4a7c2601c7b0f2a44e83dfac42e6470fea6`), vendored under `vendor/miniaudio/` with its license (`MIT-0` / `Unlicense`).
- **MIT Media Lab KEMAR HRTF:** Bill Gardner and Keith Martin, MIT Media Lab (May 1994), `compact.tar.Z` (`https://sound.media.mit.edu/resources/KEMAR/compact.tar.Z`), generated into `c/kemar_hrtf_table.h` via `scripts/gen_kemar_table.py`, with its license terms in `vendor/kemar/LICENSE`.

## Backends & FFI-3 constraints

- **Kept:**
  - `MA_ENABLE_NULL` (always enabled; deterministic headless/CI backend).
  - With `--device-backends` (`-DHMA_ENABLE_DEVICE_BACKENDS=1`, awaiting Compiler 6379 L1 system-library stubs): `MA_ENABLE_PULSEAUDIO` on Linux (serves PulseAudio and PipeWire via `pipewire-pulse`; miniaudio 0.11.26 has no native PipeWire backend) and `MA_ENABLE_COREAUDIO` on macOS.
- **Turned off:**
  - Backends: WASAPI, DirectSound, WinMM, ALSA, JACK, sndio, audio(4), OSS, AAudio, OpenSL, WebAudio, Custom.
  - Modules: `MA_NO_DECODING`, `MA_NO_ENCODING`, `MA_NO_GENERATION`, `MA_NO_RESOURCE_MANAGER`, `MA_NO_ENGINE`.
  - Runtime dynamic loading: `MA_NO_RUNTIME_LINKING` (FFI-3 forbids `dlopen`/`dlsym`).
- **Zero Hirsel callbacks:** The miniaudio `dataCallback` runs strictly inside the C archive, touching only archive-owned `ma_pcm_rb` SPSC rings and atomics. Hirsel pushes playback PCM and pulls capture PCM synchronously.

## Native threads in the shipped archives

`device_create` starts miniaudio's null-device timer and device worker. The timer
handles lifecycle operations through miniaudio events and a semaphore. The worker
waits on device events and runs `hma_audio_callback` with miniaudio's buffers.
The worker and foreign calls share archive-owned single-producer, single-consumer
PCM rings and atomic counters. The callback never touches a Hirsel loan.
`device_destroy` calls `ma_device_uninit`, which joins both threads before the
wrapper frees the rings and device.

## Testing

```sh
hirsel fmt --check .
hirsel check . --frozen
hirsel audit . --frozen
hirsel test . --locked --grant Foreign=hirsel.ai/miniaudio@1/miniaudio/Audio
```
