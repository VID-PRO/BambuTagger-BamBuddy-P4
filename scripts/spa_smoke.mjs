#!/usr/bin/env node
// Headless-Chrome smoke test for the built Bambuddy SPA against a running
// simulator/firmware API. Uses only Node built-ins (WebSocket + fetch) and the
// Chrome DevTools Protocol; no npm dependencies.
//
// Usage:
//   node scripts/spa_smoke.mjs [--base http://127.0.0.1:8080] [--user admin]
//        [--password Admin123!] [--routes /,/queue,...] [--settle-ms 1800]
//        [--chrome /path/to/chrome] [--json]
// Exit code 0 when every route rendered non-empty and no /api response >= 400
// or JS runtime/console error was seen.
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { spawn } from 'node:child_process';

export const DEFAULT_ROUTES = [
  '/login', '/', '/inventory', '/archives', '/queue', '/projects', '/files',
  '/files/trash', '/model-sources', '/profiles', '/maintenance', '/stats',
  '/finance', '/notifications', '/settings', '/settings?tab=buddysearch',
  '/printer-locations', '/system',
];

function parseArgs(argv) {
  const opts = {
    base: 'http://127.0.0.1:8080', user: 'admin', password: 'Admin123!',
    routes: DEFAULT_ROUTES, settleMs: 1800, chrome: '', json: false,
  };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    const next = () => argv[++i];
    if (a === '--base') opts.base = next();
    else if (a === '--user') opts.user = next();
    else if (a === '--password') opts.password = next();
    else if (a === '--routes') opts.routes = next().split(',').map(s => s.trim()).filter(Boolean);
    else if (a === '--settle-ms') opts.settleMs = Number(next()) || 1800;
    else if (a === '--chrome') opts.chrome = next();
    else if (a === '--json') opts.json = true;
    else if (a === '--help' || a === '-h') {
      console.log('Usage: node scripts/spa_smoke.mjs [--base URL] [--user U] [--password P] ' +
                  '[--routes /,/queue] [--settle-ms N] [--chrome PATH] [--json]');
      process.exit(0);
    } else throw new Error(`unknown argument: ${a}`);
  }
  opts.base = opts.base.replace(/\/+$/, '');
  return opts;
}

function findChrome(explicit) {
  if (explicit) {
    if (!fs.existsSync(explicit)) throw new Error(`Chrome not found: ${explicit}`);
    return explicit;
  }
  const candidates = [
    process.env.CHROME_PATH,
    'C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe',
    'C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe',
    'C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe',
    'C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe',
    '/usr/bin/google-chrome', '/usr/bin/google-chrome-stable', '/usr/bin/chromium',
    '/usr/bin/chromium-browser',
    '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
  ].filter(Boolean);
  for (const candidate of candidates) {
    if (fs.existsSync(candidate)) return candidate;
  }
  throw new Error('Chrome/Chromium not found; pass --chrome or set CHROME_PATH');
}

function freePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.unref();
    srv.on('error', reject);
    srv.listen(0, '127.0.0.1', () => {
      const { port } = srv.address();
      srv.close(() => resolve(port));
    });
  });
}

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

class CDP {
  constructor(wsUrl) {
    this.ws = new WebSocket(wsUrl);
    this.nextId = 1;
    this.pending = new Map();
    this.handlers = new Set();
    this.ws.addEventListener('message', (ev) => {
      const msg = JSON.parse(ev.data);
      if (msg.id && this.pending.has(msg.id)) {
        const { resolve, reject } = this.pending.get(msg.id);
        this.pending.delete(msg.id);
        if (msg.error) reject(new Error(JSON.stringify(msg.error)));
        else resolve(msg.result);
      } else if (msg.method) {
        for (const h of this.handlers) h(msg);
      }
    });
  }
  async open() {
    await new Promise((resolve, reject) => {
      this.ws.addEventListener('open', resolve, { once: true });
      this.ws.addEventListener('error', reject, { once: true });
    });
  }
  send(method, params = {}) {
    const id = this.nextId++;
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject });
      this.ws.send(JSON.stringify({ id, method, params }));
    });
  }
  on(handler) { this.handlers.add(handler); return () => this.handlers.delete(handler); }
  close() { try { this.ws.close(); } catch { /* ignore */ } }
}

async function waitForCdp(port, timeoutMs = 15000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    try {
      const res = await fetch(`http://127.0.0.1:${port}/json/version`);
      if (res.ok) return await res.json();
    } catch { /* not ready */ }
    await sleep(150);
  }
  throw new Error('Chrome DevTools endpoint did not become ready');
}

async function login(base, user, password) {
  const res = await fetch(`${base}/api/v1/auth/login`, {
    method: 'POST', headers: { 'content-type': 'application/json' },
    body: JSON.stringify({ username: user, password }),
  });
  const body = await res.json().catch(() => ({}));
  if (!res.ok || !body.access_token) {
    throw new Error(`login failed (${res.status}): ${JSON.stringify(body)}`);
  }
  return body.access_token;
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  const chromePath = findChrome(opts.chrome);
  const token = await login(opts.base, opts.user, opts.password);
  const port = await freePort();
  const userDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bambuddy-spa-smoke-'));
  const chrome = spawn(chromePath, [
    '--headless=new', '--disable-gpu', '--no-sandbox', '--no-first-run',
    '--disable-extensions', '--hide-scrollbars', '--mute-audio',
    `--remote-debugging-port=${port}`, '--remote-allow-origins=*',
    `--user-data-dir=${userDir}`, 'about:blank',
  ], { stdio: 'ignore' });
  let cdp;
  try {
    await waitForCdp(port);
    const target = await (await fetch(
      `http://127.0.0.1:${port}/json/new?about:blank`, { method: 'PUT' })).json();
    cdp = new CDP(target.webSocketDebuggerUrl);
    await cdp.open();
    await cdp.send('Page.enable');
    await cdp.send('Runtime.enable');
    await cdp.send('Network.enable');
    await cdp.send('Log.enable');

    const reports = [];
    let failed = false;
    for (const route of opts.routes) {
      const failures = [];
      const exceptions = [];
      const requests = new Map();
      let inflight = 0;
      const off = cdp.on((msg) => {
        if (msg.method === 'Network.requestWillBeSent') {
          inflight += 1;
          requests.set(msg.params.requestId, {
            method: msg.params.request.method, url: msg.params.request.url,
          });
        } else if (msg.method === 'Network.loadingFinished'
                   || msg.method === 'Network.loadingFailed') {
          inflight = Math.max(0, inflight - 1);
        } else if (msg.method === 'Network.responseReceived') {
          const r = msg.params.response;
          if (r.status >= 400) {
            const q = requests.get(msg.params.requestId) || { method: '?', url: r.url };
            failures.push(`${q.method} ${r.status} ${q.url.replace(opts.base, '')}`);
          }
        } else if (msg.method === 'Runtime.exceptionThrown') {
          const d = msg.params.exceptionDetails;
          exceptions.push(d.exception?.description || d.text || 'exception');
        } else if (msg.method === 'Log.entryAdded' && msg.params.entry.level === 'error') {
          exceptions.push(`log: ${msg.params.entry.text}`);
        } else if (msg.method === 'Runtime.consoleAPICalled' && msg.params.type === 'error') {
          const text = msg.params.args.map(a => a.value ?? a.description ?? '').join(' ');
          if (!text.startsWith('Failed to load resource:')) exceptions.push(`console: ${text}`);
        }
      });
      // /login is visited without a session token first; authenticated routes use ?token=
      const withToken = route !== '/login';
      const separator = route.includes('?') ? '&' : '?';
      const url = `${opts.base}${route}${withToken ? `${separator}token=${token}` : ''}`;
      await cdp.send('Page.navigate', { url });
      // Wait until React mounted something readable (covers slow first loads).
      let text = '';
      let rootChildren = 0;
      const readyDeadline = Date.now() + 7000;
      while (Date.now() < readyDeadline) {
        try {
          const res = await cdp.send('Runtime.evaluate', {
            expression: 'JSON.stringify({text: document.body ? document.body.innerText : "", ' +
                        'root: document.getElementById("root")?.children.length || 0})',
            returnByValue: true,
          });
          const info = JSON.parse(res.result?.value || '{}');
          text = String(info.text || '');
          rootChildren = Number(info.root || 0);
          if (rootChildren > 0 && text.trim().length >= 10) break;
        } catch { /* evaluate can fail during navigation */ }
        await sleep(150);
      }
      if (opts.settleMs > 0) await sleep(opts.settleMs);
      // Wait briefly until in-flight requests drain (for longer page queries).
      const deadline = Date.now() + 4000;
      while (inflight > 0 && Date.now() < deadline) await sleep(100);
      try {
        const res = await cdp.send('Runtime.evaluate', {
          expression: 'JSON.stringify({text: document.body ? document.body.innerText : "", ' +
                      'root: document.getElementById("root")?.children.length || 0})',
          returnByValue: true,
        });
        const info = JSON.parse(res.result?.value || '{}');
        text = String(info.text || '');
        rootChildren = Number(info.root || 0);
      } catch { /* evaluate can fail during navigation */ }
      off();
      const flat = text.replace(/\s+/g, ' ').trim();
      if (rootChildren === 0 || flat.length < 10) {
        failures.push('empty page render');
      }
      if (!opts.json && (failures.length || exceptions.length)) {
        failed = true;
        console.error(`FAIL ${route}`);
        for (const f of failures) console.error(`  http ${f}`);
        for (const e of exceptions) console.error(`  js   ${e}`);
      } else if (!opts.json) {
        console.log(`ok   ${route} (${flat.length} chars)`);
      }
      reports.push({ route, ok: failures.length === 0 && exceptions.length === 0,
                     failures, exceptions, textHead: flat.slice(0, 120) });
      if (failures.length || exceptions.length) failed = true;
    }
    if (opts.json) console.log(JSON.stringify(reports, null, 2));
    else console.log(`SPA smoke: ${reports.filter(r => r.ok).length}/${reports.length} routes OK`);
    process.exitCode = failed ? 1 : 0;
  } finally {
    cdp?.close();
    chrome.kill();
    await sleep(200);
    try { fs.rmSync(userDir, { recursive: true, force: true }); } catch { /* ignore */ }
  }
}

main().catch((err) => {
  console.error(`SPA smoke failed: ${err.message}`);
  process.exit(1);
});
