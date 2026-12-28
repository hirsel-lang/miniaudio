# Third-Party Notices

The packages `hirsel.ai/miniaudio` and `hirsel.ai/sound` use the MIT License in [LICENSE](LICENSE).

## MIT Media Lab KEMAR HRTF Dataset

The HRTF impulse-response tables in `sound/kemar.hirsel` are derived from the MIT Media Lab KEMAR dummy-head microphone compact measurement set (`compact.tar.Z`).

- **Authors:** Bill Gardner and Keith Martin, MIT Media Lab Machine Listening Group (May 1994), *HRTF Measurements of a KEMAR Dummy-Head Microphone*
- **Source:** https://sound.media.mit.edu/resources/KEMAR/compact.tar.Z
- **Copyright & Terms:** Copyright 1994 by the MIT Media Laboratory. Provided free with no restrictions on use, provided the authors are cited when the data is used in any research or commercial application.
- **Full notice:** [vendor/kemar/LICENSE](vendor/kemar/LICENSE)

## Host System Audio Interfaces

No third-party audio library source code is vendored in this repository. The toolchain links the requested system services dynamically.

- **Linux (`x86_64-unknown-linux-gnu`):** The PipeWire service uses `libpipewire-0.3` (PipeWire is distributed under the MIT License).
- **macOS (`aarch64-apple-darwin`):** The HAL service uses the system `CoreAudio` and `CoreFoundation` frameworks.
- **Windows (`x86_64-pc-windows-msvc`):** The WASAPI service uses the system libraries `ole32.dll` and `avrt.dll`.

## SynthMark

The [benchmark](synthmark/README.md) adapts Google SynthMark at
[9f41b3fa054a54fc3fcc1343f3edbc552d01f7b7](https://github.com/google/synthmark/tree/9f41b3fa054a54fc3fcc1343f3edbc552d01f7b7).
Copyright (C) 2016, 2018 The Android Open Source Project.
The port of the synth, virtual audio sink, timing and score calculations in
`synthmark/` is under the [Apache License 2.0](synthmark/LICENSE.apache-2.0).
The C++ observer builds separately against the checkout supplied to the
comparison script. Neither library depends on it.
