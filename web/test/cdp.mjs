// Minimal Chrome DevTools Protocol driver: launch, serve a directory, evaluate.
import { spawn } from 'node:child_process';
import { createServer } from 'node:http';
import { mkdtempSync, readFileSync, rmSync, existsSync, statSync } from 'node:fs';
import { join, extname, resolve } from 'node:path';
import { tmpdir } from 'node:os';

const CHROME = process.env.CHROME || `${process.env.HOME}/.local/share/hirsel-browser/current/chrome`;
const TYPES = { '.html': 'text/html', '.js': 'text/javascript', '.mjs': 'text/javascript',
  '.wasm': 'application/wasm', '.json': 'application/json', '.wav': 'audio/wav' };

export function serve(roots) {
  // roots: { '/prefix/': '/abs/dir' }
  const server = createServer((req, res) => {
    const url = decodeURIComponent(new URL(req.url, 'http://x').pathname);
    for (const [prefix, dir] of Object.entries(roots)) {
      if (!url.startsWith(prefix)) continue;
      const file = resolve(dir, '.' + url.slice(prefix.length - 1));
      if (!file.startsWith(resolve(dir)) || !existsSync(file) || statSync(file).isDirectory()) break;
      res.writeHead(200, { 'content-type': TYPES[extname(file)] || 'application/octet-stream',
        'cache-control': 'no-store' });
      res.end(readFileSync(file));
      return;
    }
    res.writeHead(404); res.end();
  });
  return new Promise((ok) => server.listen(0, '127.0.0.1', () => ok({ server, origin: `http://127.0.0.1:${server.address().port}` })));
}

export async function launch(extraFlags = []) {
  const profile = mkdtempSync(join(process.env.TMPDIR || tmpdir(), 'cdp-'));
  const proc = spawn(CHROME, ['--headless=new', '--remote-debugging-port=0', `--user-data-dir=${profile}`,
    '--no-first-run', '--no-default-browser-check', ...extraFlags, 'about:blank'], { stdio: ['ignore', 'ignore', 'pipe'] });
  let stderr = '';
  proc.stderr.on('data', (d) => { stderr += d; });
  const wsUrl = await new Promise((ok, fail) => {
    const t = setTimeout(() => fail(Error('chrome did not start: ' + stderr.slice(-2000))), 20000);
    const check = () => {
      const m = stderr.match(/DevTools listening on (ws:\/\/\S+)/);
      if (m) { clearTimeout(t); ok(m[1]); } else setTimeout(check, 50);
    };
    check();
  });
  const browser = await connect(wsUrl);
  const version = await browser.send('Browser.getVersion');
  const close = async () => {
    try { await browser.send('Browser.close'); } catch {}
    await new Promise((ok) => { if (proc.exitCode !== null) ok(); else proc.once('exit', ok); });
    rmSync(profile, { recursive: true, force: true });
  };
  return { browser, version, close, proc };
}

async function connect(url) {
  const ws = new WebSocket(url);
  await new Promise((ok, fail) => { ws.onopen = ok; ws.onerror = fail; });
  let id = 0;
  const pending = new Map();
  const listeners = [];
  ws.onmessage = (ev) => {
    const msg = JSON.parse(ev.data);
    if (msg.id && pending.has(msg.id)) {
      const { ok, fail } = pending.get(msg.id); pending.delete(msg.id);
      msg.error ? fail(Error(JSON.stringify(msg.error))) : ok(msg.result);
    } else for (const l of listeners) l(msg);
  };
  const send = (method, params = {}, sessionId) => new Promise((ok, fail) => {
    const mid = ++id; pending.set(mid, { ok, fail });
    ws.send(JSON.stringify({ id: mid, method, params, ...(sessionId ? { sessionId } : {}) }));
  });
  return { send, on: (f) => listeners.push(f) };
}

// Open a page target and return an evaluator bound to its session.
export async function page(browser, url) {
  const { targetId } = await browser.send('Target.createTarget', { url: 'about:blank' });
  const { sessionId } = await browser.send('Target.attachToTarget', { targetId, flatten: true });
  const logs = [];
  browser.on((m) => {
    if (m.sessionId !== sessionId) return;
    if (m.method === 'Runtime.consoleAPICalled') logs.push(m.params.args.map((a) => a.value ?? a.description).join(' '));
    if (m.method === 'Runtime.exceptionThrown') logs.push('EXCEPTION ' + JSON.stringify(m.params.exceptionDetails).slice(0, 2000));
  });
  await browser.send('Runtime.enable', {}, sessionId);
  await browser.send('Page.enable', {}, sessionId);
  await browser.send('Page.navigate', { url }, sessionId);
  const evaluate = async (expression) => {
    const r = await browser.send('Runtime.evaluate', { expression, awaitPromise: true, returnByValue: true }, sessionId);
    if (r.exceptionDetails) throw Error('page: ' + (r.exceptionDetails.exception?.description || JSON.stringify(r.exceptionDetails)));
    return r.result.value;
  };
  for (let i = 0; i < 200; i++) {
    try { if (await evaluate('document.readyState') === 'complete') break; } catch {}
    await new Promise((ok) => setTimeout(ok, 50));
  }
  return { sessionId, evaluate, logs, send: (m, p) => browser.send(m, p, sessionId), targetId };
}
