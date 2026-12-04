// Compute ABI v2 host for a Hirsel wasm32 compute module. Results are copied
// inside their begin/run/release lifetime; views are re-derived after each call
// because memory.grow detaches earlier ArrayBuffers.
export async function computeModule(bytes) {
  const { module, instance } = await WebAssembly.instantiate(bytes, {});
  if (WebAssembly.Module.imports(module).length) throw Error('compute module has imports');
  const desc = JSON.parse(new TextDecoder().decode(
    WebAssembly.Module.customSections(module, 'hirsel.compute.v2')[0])).descriptor;
  const ids = new Map(desc.entries.map((row) => [row.path.at(-1), row.id]));
  const e = instance.exports;
  const control = () => new Uint32Array(e.memory.buffer, e.hc_control(), 10);
  function call(name, input = new Uint8Array()) {
    let status = e.hc_begin(ids.get(name), input.length, 120000000n, 24000000000n, 0n, 0n);
    if (status) throw Error(`${name} begin ${status}`);
    try {
      new Uint8Array(e.memory.buffer, control()[2], input.length).set(input);
      status = e.hc_run();
      const c = control();
      if (status) throw Error(`${name} run ${status} detail ${c[6]}/${c[7]}`);
      return new Uint8Array(e.memory.buffer, c[4], c[5]).slice();
    } finally {
      e.hc_release();
    }
  }
  // A Frame-encoded Bytes result is a u32 little-endian length then the bytes.
  function bytesResult(name, input) {
    const r = call(name, input);
    const n = new DataView(r.buffer).getUint32(0, true);
    if (n + 4 !== r.length) throw Error(`${name} Bytes frame ${n} in ${r.length}`);
    return r.subarray(4);
  }
  return { call, bytesResult, pages: () => e.memory.buffer.byteLength >>> 16, close: () => e.hc_close() };
}
