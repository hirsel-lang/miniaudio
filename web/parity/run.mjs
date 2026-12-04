// Mixer parity: the freestanding wasm32 compute build of the shared mixer and
// spatial code, run in Chrome, must produce byte-identical blocks to the native
// build of the same tape. Usage: node run.mjs <tape.wasm> <tape.native>
import { readFileSync } from 'node:fs';
import { createHash } from 'node:crypto';
import { dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { serve, launch, page } from '../test/cdp.mjs';

const [wasmPath, nativePath] = process.argv.slice(2);
const here = dirname(fileURLToPath(import.meta.url));
const native = readFileSync(nativePath);
const { server, origin } = await serve({ '/parity/': here, '/art/': dirname(wasmPath) });
const chrome = await launch();
try {
  const p = await page(chrome.browser, `${origin}/parity/blank.html`);
  const out = await p.evaluate(`(async () => {
    const { computeModule } = await import('/parity/compute.js');
    const bytes = await (await fetch('/art/${wasmPath.split('/').pop()}')).arrayBuffer();
    const m = await computeModule(bytes);
    m.call('init');
    const pages = [m.pages()];
    const blocks = [];
    for (let i = 0; i < 48; i++) { blocks.push(m.bytesResult('block')); pages.push(m.pages()); }
    m.close();
    const all = new Uint8Array(blocks.reduce((n, b) => n + b.length, 0));
    let o = 0; for (const b of blocks) { all.set(b, o); o += b.length; }
    let s = ''; for (let i = 0; i < all.length; i += 0x8000) s += String.fromCharCode(...all.subarray(i, i + 0x8000));
    return { b64: btoa(s), pages: [...new Set(pages)] };
  })()`);
  const got = Buffer.from(out.b64, 'base64');
  const sha = (b) => createHash('sha256').update(b).digest('hex');
  let first = -1;
  for (let i = 0; i < Math.max(got.length, native.length); i++) if (got[i] !== native[i]) { first = i; break; }
  console.log(JSON.stringify({ chrome: chrome.version.product, bytes: got.length, native: native.length,
    sha_chrome: sha(got), sha_native: sha(native), memory_pages: out.pages,
    first_diff: first, first_diff_block: first < 0 ? null : Math.floor(first / 7712) }));
  if (first >= 0) process.exitCode = 1;
} finally {
  await chrome.close();
  server.close();
}
