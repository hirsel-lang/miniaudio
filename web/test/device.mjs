// Device e2e in headless Chrome with a real running AudioContext and Chrome's
// fake microphone fed from a known tone. Usage: node device.mjs <tape.wasm> <tape.native>
import { readFileSync, writeFileSync, mkdtempSync, rmSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { tmpdir } from 'node:os';
import { fileURLToPath } from 'node:url';
import { serve, launch, page } from './cdp.mjs';

const [wasmPath, nativePath] = process.argv.slice(2);
const web = join(dirname(fileURLToPath(import.meta.url)), '..');
const work = mkdtempSync(join(process.env.TMPDIR || tmpdir(), 'ma-device-'));
let failed = false;
const check = (ok, what, detail = '') => { console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${detail ? ' — ' + detail : ''}`); if (!ok) failed = true; };

// 1 s of 750 Hz at half scale, 48 kHz mono s16: a whole number of cycles, so the loop seam is clean.
function toneWav(file) {
  const n = 48000, data = Buffer.alloc(44 + n * 2);
  data.write('RIFF', 0); data.writeUInt32LE(36 + n * 2, 4); data.write('WAVEfmt ', 8);
  data.writeUInt32LE(16, 16); data.writeUInt16LE(1, 20); data.writeUInt16LE(1, 22);
  data.writeUInt32LE(48000, 24); data.writeUInt32LE(96000, 28); data.writeUInt16LE(2, 32); data.writeUInt16LE(16, 34);
  data.write('data', 36); data.writeUInt32LE(n * 2, 40);
  for (let i = 0; i < n; i++) data.writeInt16LE(Math.round(16383 * Math.sin((2 * Math.PI * 750 * i) / 48000)), 44 + 2 * i);
  writeFileSync(file, data);
}

// Native tape PCM: each 7712-byte block is 960 stereo f32 frames, then 8 f32 Doppler values.
const nat = readFileSync(nativePath);
const tapePcm = Buffer.concat(Array.from({ length: 48 }, (_, k) => nat.subarray(k * 7712, k * 7712 + 7680)));

// Removes all-zero stereo frames (underrun silence) and compares the remainder.
function audible(b) {
  const f = new Float32Array(b.buffer, b.byteOffset, b.length / 4), keep = [];
  for (let i = 0; i < f.length; i += 2) if (f[i] !== 0 || f[i + 1] !== 0) keep.push(f[i], f[i + 1]);
  return Buffer.from(new Float32Array(keep).buffer);
}

const wav = join(work, 'tone.wav');
toneWav(wav);
const { server, origin } = await serve({ '/web/': web, '/art/': dirname(wasmPath) });
const media = ['--use-fake-device-for-media-stream', `--use-file-for-fake-audio-capture=${wav}`];
async function session(flags, permission, body) {
  const chrome = await launch([...flags, ...media]);
  try {
    if (permission) await chrome.browser.send('Browser.setPermission', { permission: { name: 'microphone' }, setting: permission, origin });
    const p = await page(chrome.browser, `${origin}/web/test/blank.html`);
    const run = (name) => p.evaluate(`import('/web/test/page.js').then((m) => m.${name}())`);
    await body(run, p, chrome);
    if (p.logs.length) console.log('page logs:', p.logs.join('\n'));
    return chrome.version.product;
  } finally { await chrome.close(); }
}

try {
  const product = await session(['--autoplay-policy=no-user-gesture-required'], 'granted', async (run) => {
    const pb = await run('playback');
    console.log('playback', JSON.stringify({ ...pb, out: undefined }));
    const out = Buffer.from(pb.out, 'base64');
    check(audible(out).equals(tapePcm), 'mixer compute -> device -> worklet output equals native tape PCM byte for byte',
      `${tapePcm.length} B`);
    check(pb.short === 0 && pb.drained.playback_overruns === 0, 'pushing the stats-derived refill is always fully accepted (0 overruns)');
    check(pb.drained.callback_frames_total - pb.drained.playback_underruns === pb.accepted, 'frames - underruns == accepted at drain',
      `${pb.drained.callback_frames_total} - ${pb.drained.playback_underruns} vs ${pb.accepted}`);
    const starvedFrames = pb.starved.callback_frames_total - pb.drained.callback_frames_total;
    check(starvedFrames > 0 && pb.starved.playback_underruns - pb.drained.playback_underruns === starvedFrames,
      'starvation: every callback frame after drain is an underrun frame', `${starvedFrames} frames`);
    const f = new Float32Array(out.buffer, out.byteOffset, out.length / 4);
    check(f.subarray(f.length - 4800).every((v) => v === 0), 'starved output is silence');
    check(pb.free === pb.slots, 'every transport block back at the main thread after drain', `${pb.free}/${pb.slots}`);
    check(pb.gumCalls === 0, 'playback-only open never calls getUserMedia');
    check(pb.latency.sampleRate === 48000, 'context runs at 48 kHz', JSON.stringify(pb.latency));

    const bw = await run('borrow');
    console.log('borrow', JSON.stringify({ ...bw, out: undefined }));
    check(audible(Buffer.from(bw.out, 'base64')).equals(tapePcm), 'borrowed blocks filled in place play the same bytes');
    check(bw.short === 0 && bw.stats.playback_overruns === 0 && bw.free === bw.slots, 'borrow/submit: no drops, every block returned', `${bw.free}/${bw.slots}`);

    const bd = await run('bounded');
    console.log('bounded', JSON.stringify(bd));
    check(bd.got.join() === '1,7,100,892,0' && bd.overruns === 2113 - 1000, 'stopped device accepts exactly ring_frames across odd pushes, overruns count the rest');
    check(bd.odd === 'BadArg' && bd.capture === 'InvalidState', 'partial-frame push is BadArg; pull on playback is InvalidState');

    const cp = await run('capture');
    console.log('capture', JSON.stringify(cp));
    check(cp.gum === 1 && cp.tracks.every((t) => t[1] === false && t[2] === false && t[3] === false), 'capture asks for the mic once with processing off');
    check(cp.stats.callback_frames_total > 0 && cp.blocks >= 20, 'capture-only node is pulled and delivers blocks', `${cp.blocks} blocks`);
    check(cp.peak > 0.3 && Math.abs(cp.hz - 750) < 3, 'captured fixture tone is 750 Hz', `${cp.hz.toFixed(2)} Hz peak ${cp.peak.toFixed(3)}`);

    const cl = await run('close');
    console.log('close', JSON.stringify(cl));
    check(cl.live === 'live' && cl.tracks.every((t) => t === 'ended') && cl.context === 'closed' && cl.state === 'closed', 'close ends mic tracks and the context');
    check([cl.push, cl.pull, cl.stats, cl.start].every((k) => k === 'InvalidState'), 'calls after close are InvalidState');
  });
  console.log(`chrome ${product}`);

  await session(['--autoplay-policy=no-user-gesture-required'], 'denied', async (run) => {
    const dn = await run('denied');
    console.log('denied', JSON.stringify(dn));
    check(dn.capture === 'PermissionDenied: NotAllowedError', 'denied mic: capture open refused as PermissionDenied (NotAllowedError)');
    check(dn.captureState === 'denied' && dn.pull === 'PermissionDenied', 'denied mic: duplex reports capture denied');
    check(dn.duplexState === 'running' && dn.stats.callback_frames_total > 0 && dn.pushed === 4800, 'denied mic: duplex playback keeps running');
  });

  await session(['--autoplay-policy=document-user-activation-required'], null, async (run, p) => {
    const before = await run('autoplayOpen');
    console.log('autoplay before gesture', JSON.stringify(before));
    check(before.state === 'suspended' && before.frames === 0 && before.autoplay === 1, 'autoplay policy: started device reports suspended, no callbacks');
    for (const type of ['mousePressed', 'mouseReleased'])
      await p.send('Input.dispatchMouseEvent', { type, x: 5, y: 5, button: 'left', clickCount: 1 });
    const after = await run('autoplayAfterGesture');
    console.log('autoplay after gesture', JSON.stringify(after));
    check(after.state === 'running' && after.frames > 0, 'user gesture resumes the device');
  });
} finally {
  server.close();
  rmSync(work, { recursive: true, force: true });
}
process.exitCode = failed ? 1 : 0;
