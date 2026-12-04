// Test-only recording tap: copies each input quantum, interleaved, into a
// preallocated buffer and hands it over on request.
class Tap extends AudioWorkletProcessor {
  constructor(options) {
    super();
    this.channels = options.processorOptions.channels;
    this.buf = new Float32Array(options.processorOptions.frames * this.channels);
    this.frames = 0;
    this.port.onmessage = () => {
      const out = this.buf.slice(0, this.frames * this.channels);
      this.port.postMessage({ frames: this.frames, buf: out.buffer }, [out.buffer]);
    };
  }
  process(inputs) {
    const input = inputs[0];
    if (!input.length) return true;
    const n = input[0].length, ch = this.channels;
    if ((this.frames + n) * ch > this.buf.length) return true;
    for (let c = 0; c < ch; c++) {
      const src = input[Math.min(c, input.length - 1)];
      for (let k = 0, d = this.frames * ch + c; k < n; k++, d += ch) this.buf[d] = src[k];
    }
    this.frames += n;
    return true;
  }
}
registerProcessor('miniaudio-test-tap', Tap);
