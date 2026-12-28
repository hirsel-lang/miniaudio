# hirsel.ai/sound

## Shared audio contract

Use these value shapes across the audio packages. Only the producer needs to
import sound (dependency name `sound`, module `sound`, authority `[]`).
Times of arrival are monotonic nanoseconds on one machine. They are never
sample positions. A frame contains all channels at one instant.

```hirsel
pub type Format { rate: u64, channels: u64 }
pub type Frames { epoch: u64, first: u64, count: u64 }
pub type Ready: cross { slot: u64, span: Frames, format: Format, offset: u64, pcm: Bytes }
pub type Publication { epoch: u64, first: u64, generation: u64 }
pub type Action = Start | Stop | Mute(bool) | Gain(target: f32, frames: u64) | Pan(target: f32, frames: u64)
pub type Event { epoch: u64, frame: u64, slot: u64, action: Action }
```

All ranges are half open. Offsets and lengths are **frames**, including in
caller-owned storage. PCM is interleaved little-endian IEEE f32. Sample
`(i, c)` begins at byte `4 * ((offset + i) * format.channels + c)`.
A ready window covers [first, first + count) in the output epoch. Supply
windows ordered by slot then first frame, without overlap in a slot. Missing
stream samples are zero. The same window may straddle many render calls.
Each route or rate change starts a fresh epoch. Convert to the renderer's
48 kHz rate before delivery. Inputs are mono or stereo, spatial inputs mono,
output stereo. Provide finite samples and controls.

### Playout and codec boundary

Keep this interface on the playout side. A packet carries its own
`arrival_ns: u64`. Playout supplies a preallocated destination and the exact
writable range to a bounded decoder. It alone timestamps the resulting
window and passes ready PCM to the producer. No packet, codec, arrival clock
or network state enters sound.

```hirsel
type Destination { format: Format, offset: u64, capacity: u64 }
type Decoder[S, E] {
    decode: fn(mut S, Bytes, Destination, mut Bytes) -> Result[u64, E],
    conceal: fn(mut S, Destination, mut Bytes) -> Result[u64, E],
    recover: fn(mut S, Bytes, Destination, mut Bytes) -> Result[u64, E],
    reset: fn(mut S) -> Result[(), E],
    max_packet_bytes: u64,
    max_frames: u64,
    max_steps: u64,
}
```

Each call writes only within the destination and returns frames written.
Recover receives the following packet. Reset discards decoder history.
Declare worst-case work per call for the stated bounds. The codec adapter
and its error type belong to the playout caller.

### Publication and ordering

Prepare a complete plan off the render path. Transfer exclusive ownership
at a block boundary matching `(epoch, first)`, in increasing generation
order. Keep the displaced plan for retirement outside render. A new plan
starts silent. An existing plan advances contiguously from its publication
frame. To seek with history, replay from the publication or a matching
saved state. Blocks can start at any frame and have any length that fits.
Deliver just the events in that range in nondecreasing frame order.
Ties execute in list order before the sample. Start retriggers from the
beginning. Stop cuts source input, allowing DSP tails to ring. A zero-length
ramp applies immediately. An N-frame ramp takes its first step on the event
sample and reaches its target on sample N. Pan ranges from -1 to +1 and
attenuates the opposite channel linearly. Center leaves both unchanged.

## Rendering

In a dependent package use `sound` as the qualified module name.
For example, to start a mono clip at sample 127 of a 240-frame block,
supply a nonempty mono buffer and at least 1,920 writable output bytes.

```hirsel
fn cue(take pcm: Bytes, mut dst: Bytes) -> Result[u64, sound.Error] {
    let source = sound.Input(
        format: sound.Format(rate: 48000, channels: 1),
        source: Clip(pcm: take pcm, looping: false),
        spatial: false,
    )
    let mut plan = sound.prepare(
        sound.Publication(epoch: 1, first: 0, generation: 1),
        sound.create_mixer(1)?, [take source], 1, 0,
    )?
    let events: List[sound.Event] = [
        sound.Event(epoch: 1, frame: 127, slot: 0, action: Start),
    ]
    let ready: List[sound.Ready] = []
    let frames = sound.Frames(epoch: 1, first: 0, count: 240)
    sound.render(mut plan, frames, events, ready, mut dst, 0)
}
```

For continuous output, keep the plan and prepare the lists outside the hot
call. The final two preparation arguments bound events and ready windows
per call. Provide one input per mixer slot (1 to 4,096). A clip plays once
or wraps at its exact frame count. A `Stream` reads absolute frames while
playing. Only `Start` enables playback. Set spatial slots active with
`set_voice_flags` on a fresh mixer before preparation. Configure the
listener, attenuation, occlusion and reverb there too. Preparation resolves
KEMAR coefficients. A spatial voice keeps its filter history across stops
and starts. The reverb sees the summed stereo mix. No limiter is applied.
Rendering works in blocks of at most 480 frames, cut shorter at events and
to the shortest feedback delay. The cuts do not change the output.

`render` returns the number of frames overwritten. `OutOfRange` means a
capacity or render range overflow. `BadArg` covers malformed windows,
formats, controls, order, epoch and cursor mismatches. Refusal leaves the
plan and destination unchanged. Supply gain ≥ 0. Read `cursor(plan)` for the
next frame. `publish` returns the active plan, the unused plan and an
acceptance flag. Generation must increase even when epoch increases.
A plan is `send` within one unit. Individual inputs and ready windows can
also cross units. Transport and retirement belong outside the hot call.

## Partitioned convolution and FOA

`fft.create` (also named `fft.partitioned`) accepts a little-endian f32 mono
impulse response and a power-of-two partition size from 1 through 256. It
precomputes one zero-padded spectrum per partition. `fft.process_block` accepts
any block up to that partition size and writes the same number of frames with
no allocation. The state retains history across calls. `fft.direct` is the
allocation-free time-domain oracle used by the differential law.

`ambisonics` uses ACN channel order with SN3D normalization and interleaved
`W, Y, Z, X` frames. `ambisonics.encode` maps azimuth and elevation in degrees
to one FOA sample. `ambisonics.rotation` and `ambisonics.rotate` apply an
orthogonal soundfield rotation, with W invariant. `ambisonics.encode_block` and
`ambisonics.decode_block` process preallocated blocks with no allocation.
Decoding supports stereo, quad and a binaural pair of virtual speakers.

## Verification

Run from the repository root.

```sh
hirsel check sound --frozen
hirsel audit sound --frozen
hirsel test sound --all --frozen --rerun
web/parity/run.sh
```

`render` is checked `noalloc` (which excludes foreign calls) and has no
`waits` effect. The package uses only the toolchain standard library with
empty authority. The tests run without grants and exercise rendering under
`bound bytes 0`. The partition law compares a single render with fixed
128, 240, 256, 960 and irregular blocks. The browser check compares the
lower-level spatial mixer with its native build. Neither measures deadlines.

The HRTF data are from Bill Gardner and Keith Martin, MIT Media Lab,
*HRTF Measurements of a KEMAR Dummy-Head Microphone*, May 1994.
See [notices](../NOTICES.md) and [terms](../vendor/kemar/LICENSE).

## Prepared stereo graphs

Call `route` on a fresh plan, or give a `Build` request to `build` on a
worker. Both prepare the whole schedule, delay storage and reusable scratch
before publication. The existing `render` call evaluates that schedule
between the per-slot controls and the master reverb. Without a graph it
sums the slots in order as before.

```hirsel
fn align(take plan: sound.Plan) -> Result[sound.Plan, sound.Error] {
    let nodes: List[sound.Node] = [
        Tap(0),
        Processing(input: 0, frames: 96),
        Parallel(a: 0, b: 1),
    ]
    sound.route(take plan, nodes, 2, sound.GraphBounds(scratch_pairs: 2, delay_pairs: 192))
}
```

Here both copies of a unit impulse arrive together 96 frames later. The
delay pool holds 96 stereo pairs for processing and 96 for compensation.
Node references are zero-based and can point forward or backward.

| Node | Behavior |
| --- | --- |
| Tap | Read a slot once per frame after spatial processing, gain and pan. Repeated taps share its sample. |
| Scale | Multiply both channels by a finite gain. |
| Processing | Delay by the given frames and add them to the path's processing latency. |
| Parallel | Sum related paths after delaying the earlier one by the difference in processing latency. |
| Acoustic | Delay intentionally. Parallel preserves this offset. |
| Bus | Sum unrelated paths immediately and start a new alignment group at zero latency. |
| Feedback | Read at least one frame of history and write the current input after the frame is complete. Start a new alignment group. |

All nodes process stereo f32 at 48 kHz. Fan-in is at most two. Preparation
rejects more than 1,024 nodes, unreachable nodes, bad references and cycles
that remain after removing feedback writes. Invalid graphs return `BadArg`.
The supplied bounds cover live scratch pairs and total delay pairs, including
compensation. The latter has a hard ceiling of 16,777,216. Exceeding storage
returns `OutOfRange`. A `Scale` that only one `Bus` reads needs no
scratch pair of its own, nor does a `Tap` that only one `Bus` or `Scale`
reads. A scratch pair stores one stereo block of up to
480 frames, about 4 KiB. These counts exclude the original plan, one
block per voice tapped more than once, one spare block, operation
descriptors and preparation workspace. `graph_cost` reports
the allocated pairs and output processing latency. It does not bound the
wall-clock time of a call.

On a control task spawn `sound.build` with a `sound.Build`, then hand the
completed candidate to the producer. Call `publish` at its boundary and
send the unused owner to a worker running `sound.retire`. Joins and task
creation belong outside render. Publication replaces the whole plan,
including history. The caller schedules gain ramps for audible transitions.
The [worker law](../synthmark/tests.hirsel) exercises ownership and retirement.

## Device-clocked producer

Prepare a plan and call `producer(take plan, clock, policy(capacity))` off the
render thread. The plan and dated events always use 48 kHz frames. The
device clock counts **output** frames including silence, starting at zero
for a fresh epoch. Give its route identifier, sample rate, period in frames,
cumulative callback frames, cumulative missing frames (`underruns`) and
monotonic observation time in nanoseconds. Size the playback ring for at
least the configured minimum number of periods. The producer allocates its
own scratch, event storage and trace ring during preparation.

1. Call `observe` with each new snapshot before admitting controls. Frame
   counters and time must advance monotonically within the epoch. Changing
   the period changes the target immediately. A route or rate change needs
   a fresh device, new epoch and higher plan generation. `restart` returns
   the selected producer, the unused producer for retirement and a flag.
2. Use `enqueue` for dated events. Allow two extra event slots per voice in
   `prepare` for note-off (`Stop`) and `Mute(true)`. Stop cuts source input.
   Mute silences a track while its transport and ramps keep advancing.
   Equal-frame gain or pan updates on a slot coalesce. A full normal queue
   rejects ordinary writes. Under pressure an earlier stop or mute wins
   over later restarts or unmutes. Late commands move to the next writable
   frame. Inspect `queue` for rejection and late counts.
3. Call `produce` with valid ready windows and 1,920 writable bytes until
   it returns `None`, subject to a bounded service budget. Submit exactly
   the first `block.output_frames * 8` bytes before continuing. A partial
   submission invalidates the run. A discard block advances the timeline
   across time already lost to silence and must never be submitted.
   The 240-frame maximum is 5 ms at 48 kHz. For 8–192 kHz device clocks
   other than 48 kHz a causal linear interpolator carries rational phase
   and history across calls. It provides no anti-alias filtering.
4. Call `record` after each block with measured render and submit durations.
   The default policy starts at four periods, grows one per observation
   containing loss up to eight, and sheds one after 256 stable periods down
   to two. The ring capacity always caps the target. Existing queued audio
   drains normally when the target shrinks.

`trace` indexes up to 256 default rows, oldest first. Each row reports the
pre-render queue depth and its duration, device observation, missing frames,
glitch run, stage times and whether work exceeded the block duration.
`estimated_ns` projects the first queued frame of this block from the
snapshot. `onset` is the first Start in the block. Its projected device
frame accounts for interpolation. `onset_observed_ns` is the first retained
observation past it. These are scheduling signals. Silence in the source,
effects and hardware buffering can change the audible onset.

Traces contain no PCM. To simulate a schedule, start with the same plan,
policy and initial clock. Reapply observations and events in order, including
observations without a refill. Call `replay` for each row with matching ready
windows, an external reference block and scratch. Schedule differences
return an error. A sample difference returns the first device frame,
zero-based channel and both IEEE bit patterns. Use synthetic fixtures only.

See [sound_output](../sound_output/README.md) for native task ownership.
