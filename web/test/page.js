// Device scenarios, run in Chrome by device.mjs.
import { openDevice, DeviceError } from '/web/device.js';
import { computeModule } from '/web/parity/compute.js';

const sleep = (ms) => new Promise((ok) => setTimeout(ok, ms));
const b64 = (u8) => { let s = ''; for (let i = 0; i < u8.length; i += 0x8000) s += String.fromCharCode(...u8.subarray(i, i + 0x8000)); return btoa(s); };
const kind = async (p) => { try { await p; return 'resolved'; } catch (e) { return e instanceof DeviceError ? e.kind + (e.message.includes(':') ? e.message.slice(e.message.indexOf(':')) : '') : 'threw ' + e; } };
const syncKind = (f) => { try { f(); return 'returned'; } catch (e) { return e instanceof DeviceError ? e.kind : 'threw ' + e; } };

// Counts getUserMedia calls so a playback-only open can prove it made none.
let gumCalls = 0;
const gum = navigator.mediaDevices.getUserMedia.bind(navigator.mediaDevices);
navigator.mediaDevices.getUserMedia = (c) => { gumCalls++; return gum(c); };

async function tap(dev, frames) {
  await dev.ctx.audioWorklet.addModule('/web/test/tap.js');
  const node = new AudioWorkletNode(dev.ctx, 'miniaudio-test-tap', { numberOfInputs: 1, numberOfOutputs: 0,
    channelCount: dev.channels, channelCountMode: 'explicit', channelInterpretation: 'discrete',
    processorOptions: { channels: dev.channels, frames } });
  dev.node.connect(node);
  return () => new Promise((ok) => { node.port.onmessage = (e) => ok(new Float32Array(e.data.buf)); node.port.postMessage(0); });
}

// The tape's PCM, rendered by the mixer compute module in this page.
async function tape() {
  const m = await computeModule(await (await fetch('/art/tape.wasm')).arrayBuffer());
  m.call('init');
  const pcm = new Float32Array(48 * 960 * 2);
  for (let i = 0; i < 48; i++) pcm.set(new Float32Array(m.bytesResult('block').slice(0, 7680).buffer), i * 1920);
  m.close();
  return pcm;
}

// Feeds `pcm` with the consumer's refill rule (miniaudio stats only) until it
// is all accepted, using `push(frames, at) -> accepted`.
async function pump(dev, total, push) {
  let at = 0, short = 0;
  const target = dev.ringFrames;
  while (at < total) {
    const s = dev.stats();
    const consumed = s.callback_frames_total - Math.min(s.callback_frames_total, s.playback_underruns);
    const refill = target - Math.min(target, at - Math.min(at, consumed));
    const want = Math.min(refill, total - at);
    if (want > 0) { const got = push(want, at); if (got !== want) short++; at += got; }
    await sleep(5);
  }
  return short;
}

async function drain(dev) {
  for (let i = 0; i < 400 && dev.queued() > 0; i++) await sleep(10);
  await sleep(100);
}

export async function playback() {
  const pcm = await tape();
  const dev = await openDevice({ mode: 'Playback', channels: 2, ringFrames: 8192 });
  const record = await tap(dev, 48000 * 6);
  dev.start();
  const short = await pump(dev, pcm.length / 2, (n, at) => dev.pushPlayback(pcm.subarray(at * 2, (at + n) * 2)));
  await drain(dev);
  const drained = dev.stats();
  await sleep(200);
  const starved = dev.stats();
  const out = await record();
  const latency = dev.latency(), slots = dev.slots, free = dev.freeBlocks();
  await dev.close();
  return { out: b64(new Uint8Array(out.buffer)), accepted: dev.accepted, short, drained, starved, latency, slots, free, gumCalls };
}

// Borrowed blocks filled in place by the mixer and submitted: same output as
// pushPlayback, and every block comes back.
export async function borrow() {
  const pcm = await tape();
  const dev = await openDevice({ mode: 'Playback', channels: 2, ringFrames: 8192 });
  const record = await tap(dev, 48000 * 6);
  dev.start();
  let waited = 0, short = 0;
  for (let at = 0; at < pcm.length / 2;) {
    const block = dev.borrowPlayback();
    if (!block || dev.capacity() < 960) { if (block) dev.submitPlayback(block, 0); waited++; await sleep(5); continue; }
    block.set(pcm.subarray(at * 2, (at + 960) * 2));
    const got = dev.submitPlayback(block, 960);
    if (got !== 960) short++;
    at += got;
  }
  await drain(dev);
  const s = dev.stats();
  const out = await record();
  const free = dev.freeBlocks(), slots = dev.slots;
  await dev.close();
  return { out: b64(new Uint8Array(out.buffer)), accepted: dev.accepted, short, waited, stats: s, slots, free };
}

// Frames are the only bound: a stopped device takes exactly ring_frames.
export async function bounded() {
  const dev = await openDevice({ mode: 'Playback', channels: 2, ringFrames: 1000 });
  const sizes = [1, 7, 100, 2000, 5];
  const got = sizes.map((n) => dev.pushPlayback(new Float32Array(n * 2).fill(0.25)));
  const s = dev.stats();
  const odd = syncKind(() => dev.pushPlayback(new Float32Array(3)));
  const capture = syncKind(() => dev.pullCapture(new Float32Array(2)));
  await dev.close();
  return { got, overruns: s.playback_overruns, slots: dev.slots, odd, capture };
}

// Tone frequency from crossings with hysteresis (±0.1), so low-level dither in
// the fake source cannot add crossings.
function frequency(x) {
  let peak = 0;
  for (const v of x) peak = Math.max(peak, Math.abs(v));
  let crossings = 0, high = null;
  for (const v of x) {
    if (v > 0.1 && high !== true) { if (high === false) crossings++; high = true; }
    else if (v < -0.1 && high !== false) { if (high === true) crossings++; high = false; }
  }
  return { peak, hz: (crossings / 2) * (48000 / x.length) };
}

export async function capture() {
  const before = gumCalls;
  const dev = await openDevice({ mode: 'Capture', channels: 1, ringFrames: 8192 });
  dev.start();
  const got = [], frame = new Float32Array(960);
  let pulled = 0;
  for (let i = 0; i < 60; i++) {
    await sleep(20);
    let n;
    while ((n = dev.pullCapture(frame)) === 960) { got.push(frame.slice()); pulled += n; }
    pulled += n;
  }
  const s = dev.stats();
  const tracks = dev.tracks.map((t) => [t.readyState, t.getSettings().echoCancellation, t.getSettings().autoGainControl, t.getSettings().noiseSuppression]);
  await dev.close();
  const tail = new Float32Array(got.slice(-25).flatMap((f) => Array.from(f)));
  return { gum: gumCalls - before, blocks: got.length, pulled, stats: s, tracks, ...frequency(tail), state: dev.state };
}

export async function close() {
  const dev = await openDevice({ mode: 'Duplex', channels: 1, ringFrames: 8192 });
  dev.start();
  await sleep(200);
  const live = dev.captureState;
  await dev.close();
  return { live, tracks: dev.tracks.map((t) => t.readyState), context: dev.ctx.state, state: dev.state,
    push: syncKind(() => dev.pushPlayback(new Float32Array(2))), pull: syncKind(() => dev.pullCapture(new Float32Array(1))),
    stats: syncKind(() => dev.stats()), start: syncKind(() => dev.start()) };
}

export async function denied() {
  const capture = await kind(openDevice({ mode: 'Capture', channels: 1, ringFrames: 8192 }));
  const dev = await openDevice({ mode: 'Duplex', channels: 1, ringFrames: 8192 });
  dev.start();
  const pushed = dev.pushPlayback(new Float32Array(4800 * 1).fill(0.1));
  await sleep(300);
  const s = dev.stats();
  const r = { capture, duplexState: dev.state, captureState: dev.captureState, captureError: dev.captureError,
    pull: syncKind(() => dev.pullCapture(new Float32Array(960))), pushed, stats: s };
  await dev.close();
  return r;
}

export async function autoplayOpen() {
  const dev = await openDevice({ mode: 'Playback', channels: 2, ringFrames: 8192 });
  window.dev = dev;
  let autoplay = 0;
  dev.addEventListener('autoplay', () => autoplay++);
  dev.start();
  await sleep(400);
  return { state: dev.state, context: dev.ctx.state, frames: dev.stats().callback_frames_total, autoplay };
}

export async function autoplayAfterGesture() {
  await sleep(300);
  const r = { state: window.dev.state, frames: window.dev.stats().callback_frames_total };
  await window.dev.close();
  return r;
}
