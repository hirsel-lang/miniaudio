// Browser device target for hirsel.ai/miniaudio: the same counters, partial
// accept and refusals as the native device (c/device.c), on an AudioWorklet.
//
// The mixer renders on the main thread (or in a compute module) into
// `pushPlayback`. Accepted frames enter a staging ring of `ringFrames` frames,
// allocated once, and move to the worklet in transferable blocks from a fixed
// pool. No SharedArrayBuffer is used. The worklet drains 128-frame quanta,
// outputs silence and counts underrun frames when it starves, and sends each
// drained block back. Frames are the only bound: queued frames (staged plus
// sent and not yet played) never exceed `ringFrames`, and a short pool only
// delays a block, never drops frames. The AudioContext runs at 48 kHz, so the
// browser resamples only at the device boundary. The browser owns the
// microphone permission, device latency and context lifetime, and they show
// up as `state`, `captureState` and events.

export const SAMPLE_RATE = 48000;
const CODES = { BadArg: -1, AllocFail: -2, BackendError: -3, InvalidState: -4, OutOfRange: -5 };

export class DeviceError extends Error {
  // `kind` is a miniaudio Error name, or `PermissionDenied` (browser only).
  constructor(kind, detail) { super(detail ? `${kind}: ${detail}` : kind); this.kind = kind; this.code = CODES[kind]; }
}

const MODES = ['Playback', 'Capture', 'Duplex'];

function f32(pcm, channels) {
  if (pcm instanceof Float32Array) {
    if (pcm.length % channels) throw new DeviceError('BadArg');
    return pcm;
  }
  if (!(pcm instanceof Uint8Array) || pcm.length % (4 * channels)) throw new DeviceError('BadArg');
  if (pcm.byteOffset % 4) throw new DeviceError('BadArg', 'PCM bytes must be 4-byte aligned');
  return new Float32Array(pcm.buffer, pcm.byteOffset, pcm.length / 4);
}

export async function openDevice({ mode, channels, ringFrames, blockFrames = 960,
  workletUrl = new URL('./worklet.js', import.meta.url), gestureTarget = globalThis }) {
  if (!MODES.includes(mode) || (channels !== 1 && channels !== 2) || !(ringFrames >= 64 && ringFrames <= 0x7fffffff)
    || !(Number.isInteger(blockFrames) && blockFrames >= 1 && blockFrames <= ringFrames))
    throw new DeviceError('BadArg');
  let ctx;
  try {
    ctx = new AudioContext({ sampleRate: SAMPLE_RATE, latencyHint: 'interactive' });
    await ctx.audioWorklet.addModule(workletUrl);
  } catch (e) {
    ctx?.close();
    throw new DeviceError('BackendError', e.message);
  }
  const device = new Device(ctx, mode, channels, ringFrames, blockFrames, gestureTarget);
  if (mode !== 'Playback') {
    try {
      await device.attachMicrophone();
    } catch (e) {
      if (mode === 'Capture') { await device.close(); throw e; }
    }
  }
  return device;
}

class Device extends EventTarget {
  constructor(ctx, mode, channels, ringFrames, blockFrames, gestureTarget) {
    super();
    this.ctx = ctx;
    this.mode = mode;
    this.channels = channels;
    this.ringFrames = ringFrames;
    this.blockFrames = blockFrames;
    this.gestureTarget = gestureTarget;
    this.running = false;
    this.closed = false;
    this.captureState = mode === 'Playback' ? 'none' : 'pending';
    this.captureError = null;
    this.tracks = [];
    this.source = null;
    const slots = Math.ceil(ringFrames / blockFrames) + 2;
    this.slots = slots;
    const blockBytes = blockFrames * channels * 4;
    // Playback: staging ring and free blocks.
    this.stage = new Float32Array(ringFrames * channels);
    this.stageRead = 0;
    this.staged = 0;
    this.freePlay = Array.from({ length: slots }, () => new ArrayBuffer(blockBytes));
    this.accepted = 0;
    this.playbackOverruns = 0;
    // Capture: filled blocks waiting for pullCapture.
    this.filled = [];
    this.readAt = 0;
    this.captureUnderruns = 0;
    this.snap = [0, 0, 0];
    this.node = new AudioWorkletNode(ctx, 'miniaudio-device', {
      numberOfInputs: mode === 'Playback' ? 0 : 1,
      // A capture-only node has no output, so the graph pulls it without a destination.
      numberOfOutputs: mode === 'Capture' ? 0 : 1,
      outputChannelCount: mode === 'Capture' ? [] : [channels],
      channelCount: channels,
      channelCountMode: 'explicit',
      channelInterpretation: 'speakers',
      processorOptions: { mode, channels, slots, blockFrames },
    });
    this.node.port.onmessage = (e) => this.message(e.data);
    if (mode !== 'Capture') this.node.connect(ctx.destination);
    if (mode !== 'Playback')
      for (let i = 0; i < slots; i++) { const buf = new ArrayBuffer(blockBytes); this.node.port.postMessage({ t: 'cap', buf }, [buf]); }
    this.gesture = () => { if (this.running && !this.closed) this.ctx.resume(); };
    ctx.addEventListener('statechange', () => this.dispatchEvent(new Event('statechange')));
    if ('onsinkchange' in ctx) ctx.addEventListener('sinkchange', () => this.dispatchEvent(new Event('devicechange')));
    this.onDevices = () => this.dispatchEvent(new Event('devicechange'));
    navigator.mediaDevices?.addEventListener?.('devicechange', this.onDevices);
  }

  // Asks for the microphone with browser processing off. Only Capture and
  // Duplex devices call this; a Playback device never touches getUserMedia.
  async attachMicrophone() {
    let stream;
    try {
      stream = await navigator.mediaDevices.getUserMedia({ audio: {
        channelCount: this.channels, sampleRate: SAMPLE_RATE,
        echoCancellation: false, noiseSuppression: false, autoGainControl: false } });
    } catch (e) {
      this.captureError = e.name;
      this.captureState = e.name === 'NotAllowedError' ? 'denied' : 'unavailable';
      this.dispatchEvent(new Event('capturechange'));
      throw new DeviceError(this.captureState === 'denied' ? 'PermissionDenied' : 'BackendError', e.name);
    }
    if (this.closed) { for (const t of stream.getTracks()) t.stop(); throw new DeviceError('InvalidState'); }
    this.tracks = stream.getAudioTracks();
    for (const t of this.tracks) {
      t.addEventListener('ended', () => { this.captureState = 'ended'; this.dispatchEvent(new Event('capturechange')); });
      t.addEventListener('mute', () => { this.captureState = 'muted'; this.dispatchEvent(new Event('capturechange')); });
      t.addEventListener('unmute', () => { this.captureState = 'live'; this.dispatchEvent(new Event('capturechange')); });
    }
    this.source = this.ctx.createMediaStreamSource(stream);
    this.source.connect(this.node);
    this.captureState = 'live';
    this.dispatchEvent(new Event('capturechange'));
  }

  message(m) {
    this.snap = m.s;
    if (m.t === 'ret') { this.freePlay.push(m.buf); this.flush(); }
    else if (m.t === 'cap') this.filled.push(new Float32Array(m.buf));
  }

  check() { if (this.closed) throw new DeviceError('InvalidState'); }

  // Device state: `running`, `suspended` (started but the browser has not
  // resumed the context: autoplay policy or an interruption), `stopped`, or `closed`.
  get state() {
    if (this.closed) return 'closed';
    if (!this.running) return 'stopped';
    return this.ctx.state === 'running' ? 'running' : 'suspended';
  }

  start() {
    this.check();
    this.running = true;
    this.ctx.resume().catch(() => {});
    if (this.ctx.state !== 'running') {
      for (const ev of ['pointerdown', 'keydown', 'touchend']) this.gestureTarget.addEventListener?.(ev, this.gesture);
      queueMicrotask(() => { if (this.ctx.state !== 'running') this.dispatchEvent(new Event('autoplay')); });
    }
  }

  stop() {
    this.check();
    this.running = false;
    return this.ctx.suspend();
  }

  async close() {
    if (this.closed) return;
    this.closed = true;
    this.running = false;
    for (const ev of ['pointerdown', 'keydown', 'touchend']) this.gestureTarget.removeEventListener?.(ev, this.gesture);
    navigator.mediaDevices?.removeEventListener?.('devicechange', this.onDevices);
    for (const t of this.tracks) t.stop();
    this.source?.disconnect();
    this.node.port.postMessage({ t: 'close' });
    this.node.port.close();
    this.node.disconnect();
    await this.ctx.close();
    this.dispatchEvent(new Event('statechange'));
  }

  // Frames queued toward the device, from the latest worklet snapshot: frames
  // accepted minus frames the device has played (callback frames minus underruns).
  queued() { return this.accepted - (this.snap[2] - this.snap[0]); }

  capacity() { return this.ringFrames - this.queued(); }

  // Accepts up to the free ring capacity and drops the rest, counting dropped
  // frames as playback overruns. Returns the frames accepted.
  pushPlayback(pcm) {
    this.check();
    if (this.mode === 'Capture') throw new DeviceError('InvalidState');
    const src = f32(pcm, this.channels), ch = this.channels;
    const n = src.length / ch;
    const got = Math.min(n, this.capacity());
    let at = (this.stageRead + this.staged) % this.ringFrames, done = 0;
    while (done < got) {
      const run = Math.min(got - done, this.ringFrames - at);
      this.stage.set(src.subarray(done * ch, (done + run) * ch), at * ch);
      done += run; at = (at + run) % this.ringFrames;
    }
    this.staged += got;
    this.accepted += got;
    this.playbackOverruns += n - got;
    this.flush();
    return got;
  }

  // Lends a free transport block for the caller to fill in place (for example
  // with an Opus decode). Returns null when every block is in flight.
  borrowPlayback() {
    this.check();
    if (this.mode === 'Capture') throw new DeviceError('InvalidState');
    const buf = this.freePlay.pop();
    return buf ? new Float32Array(buf) : null;
  }

  // Queues the first `frames` frames of a borrowed block, with pushPlayback's
  // capacity rule, and returns the block to the device. When nothing is staged
  // ahead of it, the block itself goes to the worklet without a copy.
  submitPlayback(block, frames) {
    this.check();
    if (!(block instanceof Float32Array) || block.length !== this.blockFrames * this.channels || frames > this.blockFrames || frames < 0)
      throw new DeviceError('BadArg');
    const got = Math.min(frames, this.capacity());
    if (this.staged === 0 && got > 0) {
      this.accepted += got;
      this.playbackOverruns += frames - got;
      this.node.port.postMessage({ t: 'play', buf: block.buffer, frames: got }, [block.buffer]);
      return got;
    }
    const accepted = this.pushPlayback(block.subarray(0, frames * this.channels));
    this.freePlay.push(block.buffer);
    this.flush();
    return accepted;
  }

  flush() {
    const ch = this.channels;
    while (this.staged && this.freePlay.length) {
      const buf = this.freePlay.pop(), block = new Float32Array(buf);
      const frames = Math.min(this.staged, this.blockFrames);
      let done = 0;
      while (done < frames) {
        const run = Math.min(frames - done, this.ringFrames - this.stageRead);
        block.set(this.stage.subarray(this.stageRead * ch, (this.stageRead + run) * ch), done * ch);
        done += run; this.stageRead = (this.stageRead + run) % this.ringFrames;
      }
      this.staged -= frames;
      this.node.port.postMessage({ t: 'play', buf, frames }, [buf]);
    }
  }

  // Copies captured frames into `pcm` and returns how many it filled; a short
  // pull adds the missing frames to capture underruns.
  pullCapture(pcm) {
    this.check();
    if (this.mode === 'Playback') throw new DeviceError('InvalidState');
    if (this.captureState === 'denied') throw new DeviceError('PermissionDenied');
    const dst = f32(pcm, this.channels), ch = this.channels;
    const n = dst.length / ch;
    let got = 0;
    while (got < n && this.filled.length) {
      const b = this.filled[0];
      const run = Math.min(n - got, this.blockFrames - this.readAt);
      dst.set(b.subarray(this.readAt * ch, (this.readAt + run) * ch), got * ch);
      got += run; this.readAt += run;
      if (this.readAt === this.blockFrames) {
        this.filled.shift();
        this.readAt = 0;
        this.node.port.postMessage({ t: 'cap', buf: b.buffer }, [b.buffer]);
      }
    }
    this.captureUnderruns += n - got;
    return got;
  }

  stats() {
    this.check();
    return { playback_overruns: this.playbackOverruns, playback_underruns: this.snap[0],
      capture_overruns: this.snap[1], capture_underruns: this.captureUnderruns, callback_frames_total: this.snap[2] };
  }

  latency() { return { sampleRate: this.ctx.sampleRate, baseLatency: this.ctx.baseLatency, outputLatency: this.ctx.outputLatency }; }

  // Free playback blocks held by the main thread, out of `slots`.
  freeBlocks() { return this.freePlay.length; }
}
