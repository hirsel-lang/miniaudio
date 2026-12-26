# hirsel.ai/sound_output

A dedicated playback task for [sound producers](../sound/README.md#device-clocked-producer)
using [miniaudio](../README.md). Pass a `miniaudio.Context` to `open_output`. The playback task uses Clock,
Tasks and the miniaudio Audio foreign grant. Linux discovery uses Net before launch. The device package
retains its own grant boundary and sound stays grant-free.

Create a 48 kHz stereo producer with a healthy initial period estimate,
for example 256 frames for the null device, and a ring capacity of at least
64 frames and at least two periods with the default policy. Queue initial
events and pass the producer plus a complete ready-window list to
`open_output`. Select a device target and set `use_null` for headless tests.

- `launch` takes the output, primes the ring, starts the device and returns a
  handle. `started` provides its initial clock. Give an independent input
  task an `input_port` so it can submit events while presentation is blocked.
- `post` uses nonblocking mailboxes for 128 ordinary and 32 urgent commands.
  Stop and mute-on use the urgent mailbox. `supply` transfers a complete
  snapshot of ready windows through a separate two-entry mailbox. Handle
  full and closed errors at the sender. A successful send means queued for
  validation. Invalid snapshots leave the prior snapshot active. Missing
  stream frames render as silence. The worker takes one snapshot per pass.
- `shutdown` uses a dedicated signal and joins the worker. On success it
  returns the stopped device, final device statistics and producer at its
  last service observation. Inspect traces and close the returned device.
  On device loss or partial submission, rebuild the output in a fresh epoch.

For manual driving, call `prime` once, `service` regularly and `finish` to
stop. Each service takes one device snapshot and processes up to 32 blocks.
The task waits outside rendering for at most a quarter of the observed period
or 2 ms, whichever is smaller. Consumption and loss drive refill.

The native API exposes cumulative callback and missing frames at 48 kHz.
The worker timestamps the stats read with the monotonic clock. It infers
period from positive callback deltas, adopting smaller values immediately
and larger ones after three matching observations since a read can span
multiple callbacks. The route identifier comes from the caller. Hardware
format negotiation and physical output latency are outside this measurement.

Run the two null-device laws from the repository root.

```sh
hirsel test sound_output --all --frozen -j 1 --grant Tasks --grant Clock --grant Foreign=hirsel.ai/miniaudio@1/miniaudio/Audio
```
