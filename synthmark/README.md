# SynthMark for Hirsel

This local benchmark runs the two-oscillator synthesizer through a ready
stereo stream and a prepared sound graph. Only the harness owns a clock and
stdout. The synthesis and graph render functions are checked `noalloc`.
The laws compare block partitions, run both functions under `bound bytes 0`,
check samples from the independent reference, test score rules and exercise
graph publication between tasks.

From the repository root on a Linux benchmark host, run the following.

```sh
hirsel test synthmark --all --frozen --rerun --grant Tasks
hirsel build synthmark --release --frozen -o synthmark.app
./synthmark.app voice
./synthmark.app latency
./synthmark.app jitter
./synthmark.app utilization
hirsel prof run synthmark --release --out utilization.hprof -- utilization
hirsel prof top utilization.hprof --limit 10
```

## Fixed comparison

Use a local clone of [Google SynthMark](https://github.com/google/synthmark)
containing commit `9f41b3fa054a54fc3fcc1343f3edbc552d01f7b7`. Run on a quiet
x86-64 Linux host with Bash, Git, GNU make, g++, Python 3 and Hirsel.
Pick a permitted CPU number and a new output directory.

```sh
taskset -c 3 synthmark/compare.sh /path/to/synthmark ./comparison
```

The script verifies the source archive, builds the stock Linux Makefile
target with its default optimization level and builds a separate PCM
observer at `-O3 -ffp-contract=off`. The latter retains IEEE evaluation order.
The build isolates a conflicting libc scheduler type name and downgrades a
GCC maybe-uninitialized diagnostic for the upstream table constructor.
No reference file is edited. Each arm runs separately with the inherited
CPU affinity. Each mark uses six seconds at 48 kHz, 240 frames per burst,
two primed bursts, a normal thread, no FIFO scheduling and no note delay.
The stock command uses `-a0 -f0 -d0 -b240 -B2 -r48000 -s6 -n8 -p50`.
The Hirsel arm includes the graph and stream handoff in its timed call.
The two implementations have different runtimes and scheduling overhead.

| Command | Stock option | Score |
| --- | --- | --- |
| voice | -tv | Fractional voice capacity at 50% duty. Adapt once per beat up to 1,024 voices. Require at least four stable measurements in the 25–75% band. |
| latency | -tl -N16 -ms | Maximum empty frames rounded up to bursts, minimum one burst. |
| jitter | -tj -N16 -ms | Maximum empty frames. Report 100 µs wake, render and delivery bins after the first callback. |
| utilization | -tu | Last beat's active time excluding its last render, divided by elapsed time between first and last entries, at eight voices. |

A beat has 40 bursts on and 60 off. The changing load switches between
eight and sixteen voices every five beats. The virtual sink starts counting
underruns after five consecutive good writes. Results describe this virtual
sink. Physical latency needs loopback. Listening quality is unmeasured.

## Differential test

`./synthmark.app tape` writes 1,200 records to stdout. Each contains little-endian
u32 voice count and gate followed by 240 interleaved stereo f32 frames.
The observer calls the original ChangingVoiceHarness and captures its outputs.
The suite checks every note edge, voice count and sample against this
deterministic switching workload. It reports the first differing burst or
frame and channel. Empty output, changed reference digest, failed commands
or missing scores fail the suite. All logs and both tapes stay in the output
directory. VoiceMark adapts to measured CPU load, so its schedule varies.

The port follows the pinned source's positive-frequency phase branch and
holds the first amplitude value for each eight-frame vector, even across
irregular call boundaries. See [notices](../NOTICES.md) and the
[Apache license](LICENSE.apache-2.0) for attribution and terms.
