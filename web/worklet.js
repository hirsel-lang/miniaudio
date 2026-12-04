// AudioWorklet side of the miniaudio browser device (see device.js).
//
// process() drains 128-frame quanta from transferred playback blocks, writes
// silence and counts underrun frames when the queue is empty, and fills
// transferred capture blocks, counting dropped frames as capture overruns.
// The sample path allocates nothing. Messages are the only allocation: one per
// returned block and one stats message every STATS_QUANTA quanta.

const STATS_QUANTA = 8;

class MiniaudioDevice extends AudioWorkletProcessor {
  constructor(options) {
    super();
    const o = options.processorOptions;
    this.channels = o.channels;
    this.playback = o.mode !== 'Capture';
    this.capture = o.mode !== 'Playback';
    this.countCapture = o.mode === 'Capture';
    this.slots = o.slots;
    // Playback queue: a fixed ring of slots, each holding one transferred block.
    this.play = Array.from({ length: this.slots }, () => ({ data: null, frames: 0, at: 0 }));
    this.playHead = 0;
    this.playCount = 0;
    this.rets = new Array(this.slots).fill(null);
    this.retCount = 0;
    // Free capture blocks handed over by the main thread.
    this.free = Array.from({ length: this.slots }, () => ({ data: null }));
    this.freeHead = 0;
    this.freeCount = 0;
    this.fill = null;
    this.fillAt = 0;
    this.blockFrames = o.blockFrames;
    this.underruns = 0;
    this.overruns = 0;
    this.frames = 0;
    this.quanta = 0;
    this.closed = false;
    this.port.onmessage = (e) => this.message(e.data);
  }

  message(m) {
    if (m.t === 'play') {
      const s = this.play[(this.playHead + this.playCount) % this.slots];
      s.data = new Float32Array(m.buf); s.frames = m.frames; s.at = 0;
      this.playCount++;
    } else if (m.t === 'cap') {
      this.free[(this.freeHead + this.freeCount) % this.slots].data = new Float32Array(m.buf);
      this.freeCount++;
    } else if (m.t === 'close') {
      this.closed = true;
      this.port.close();
    }
  }

  snapshot() { return [this.underruns, this.overruns, this.frames]; }

  process(inputs, outputs) {
    if (this.closed) return false;
    const ch = this.channels;
    if (this.playback) {
      const out = outputs[0];
      const n = out[0].length;
      let i = 0;
      while (i < n && this.playCount) {
        const s = this.play[this.playHead];
        const take = Math.min(n - i, s.frames - s.at);
        const d = s.data;
        for (let c = 0; c < ch; c++) {
          const o = out[c];
          for (let k = 0, src = s.at * ch + c; k < take; k++, src += ch) o[i + k] = d[src];
        }
        i += take; s.at += take;
        if (s.at === s.frames) {
          const buf = d.buffer;
          s.data = null;
          this.playHead = (this.playHead + 1) % this.slots;
          this.playCount--;
          this.rets[this.retCount++] = buf;
        }
      }
      for (let c = 0; c < ch; c++) out[c].fill(0, i);
      this.underruns += n - i;
      this.frames += n;
      // Returned blocks carry the counters as of the end of this quantum.
      for (let r = 0; r < this.retCount; r++) {
        const buf = this.rets[r];
        this.rets[r] = null;
        this.port.postMessage({ t: 'ret', buf, s: this.snapshot() }, [buf]);
      }
      this.retCount = 0;
    }
    if (this.capture) {
      const input = inputs[0];
      if (input && input.length) {
        const n = input[0].length;
        let i = 0;
        while (i < n) {
          if (!this.fill) {
            if (!this.freeCount) { this.overruns += n - i; break; }
            this.fill = this.free[this.freeHead].data;
            this.free[this.freeHead].data = null;
            this.freeHead = (this.freeHead + 1) % this.slots;
            this.freeCount--;
            this.fillAt = 0;
          }
          const take = Math.min(n - i, this.blockFrames - this.fillAt);
          const d = this.fill;
          for (let c = 0; c < ch; c++) {
            const src = input[Math.min(c, input.length - 1)];
            for (let k = 0, dst = this.fillAt * ch + c; k < take; k++, dst += ch) d[dst] = src[i + k];
          }
          i += take; this.fillAt += take;
          if (this.fillAt === this.blockFrames) {
            const buf = d.buffer;
            this.fill = null;
            this.port.postMessage({ t: 'cap', buf, frames: this.blockFrames, s: this.snapshot() }, [buf]);
          }
        }
        if (this.countCapture) this.frames += n;
      }
    }
    if (++this.quanta % STATS_QUANTA === 0) this.port.postMessage({ t: 'stat', s: this.snapshot() });
    return true;
  }
}

registerProcessor('miniaudio-device', MiniaudioDevice);
