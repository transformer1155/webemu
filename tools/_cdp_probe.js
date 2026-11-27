#!/usr/bin/env node
/* ============================================================================
 * _cdp_probe.js - verify that webemu's BROWSER path is actually alive.
 * ----------------------------------------------------------------------------
 * WHY THIS EXISTS
 *   --dump-dom is unusable for index.html: it dumps when the load event fires,
 *   but boot() is asynchronous (fetch wasm + a 23 MB image, then run frames), so
 *   you get an EMPTY DOM.  An empty DOM is easily misread as "nothing rendered"
 *   or "it works but prints nothing".  The tool's timing did not match the
 *   object under test, so it produced a misleading empty result.
 *   This probe instead drives a real Chrome over the DevTools Protocol and reads
 *   #st / #serial after real time has passed.
 *
 * USAGE
 *   node tools/_cdp_probe.js                       # liveness: expect status=running
 *   node tools/_cdp_probe.js --seconds 20
 *   node tools/_cdp_probe.js --eval "expr"         # evaluate in the page, print JSON
 *   node tools/_cdp_probe.js --eval-file f.js
 *   exit 0 = alive (or eval ok) / 1 = not alive / 2 = could not drive the browser
 * ==========================================================================*/
'use strict';
const fs = require('fs'), path = require('path'), http = require('http'), cp = require('child_process'), crypto = require('crypto');

const args = process.argv.slice(2);
function opt(name, dflt) { const i = args.indexOf('--' + name); return i >= 0 ? args[i + 1] : dflt; }
const ROOT = path.resolve(__dirname, '..');
const PORT = parseInt(opt('port', '8791'), 10);
let   DBG  = parseInt(opt('dbg', String(PORT + 100)), 10);
// Never attach to a debugger port that something else already owns.  A foreign
// Chromium (an Electron app, or a leftover browser) answers CDP happily, and we
// would then read the WRONG page and report a confident but meaningless result.
async function portSilent(p) {
  try { await fetch('http://127.0.0.1:' + p + '/json/version'); return false; } catch (e) { return true; }
}
async function pickFreePort(start) {
  let p = start;
  for (let i = 0; i < 50; i++) { if (await portSilent(p)) return p; p++; }
  return start;
}
const SECS = parseInt(opt('seconds', '20'), 10);
const URLQ = opt('url', '/index.html');
let EVAL = opt('eval', null);
let EVALF = opt('eval-file', null);
if (!EVAL && EVALF) EVAL = fs.readFileSync(EVALF, 'utf8');

function findChrome() {
  const cands = [ process.env.CHROME,
    'C:/Program Files/Google/Chrome/Application/chrome.exe',
    'C:/Program Files (x86)/Google/Chrome/Application/chrome.exe',
    'C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe',
    'C:/Program Files/Microsoft/Edge/Application/msedge.exe',
    '/usr/bin/google-chrome', '/usr/bin/chromium' ];
  for (const c of cands) { if (c && fs.existsSync(c)) return c; }
  return null;
}
// ---- image identity -------------------------------------------------------
// Report which disk image this run will hand to the page.  Derived from our own
// root rather than accepted as an argument: a caller-supplied value would just
// add a new way to be wrong.  Printed unconditionally, before anything can exit,
// so a failed run still says which image it was about to use.
const SEP = String.fromCharCode(92);
function normP(s) { return s.split(SEP).join("/"); }
function imageInfo() {
  const p = path.join(ROOT, "os_v2.img");
  try {
    const st = fs.statSync(p);
    const b = fs.readFileSync(p);
    return { path: normP(p), size: st.size, mtime: st.mtime.toISOString(),
             sha: crypto.createHash("sha256").update(b).digest("hex").slice(0, 16) };
  } catch (e) {
    return { path: normP(p), size: 0, mtime: "-", sha: "-" };
  }
}
const IMAGE = imageInfo();
let servedImg = null;   // sha/size of the bytes actually served for os_v2.img
console.log("IMAGE path=" + IMAGE.path + " size=" + IMAGE.size + " mtime=" + IMAGE.mtime + " sha256=" + IMAGE.sha);
function checkServedImage() {
  if (servedImg && servedImg.sha !== IMAGE.sha) {
    console.log("IMAGE_WARN served bytes differ from the file on disk: served_sha256=" + servedImg.sha +
                " size=" + servedImg.size + " (disk sha256=" + IMAGE.sha + ") -- the image changed during the run");
  }
}
const TYPES = { '.html':'text/html; charset=utf-8', '.js':'text/javascript', '.wasm':'application/wasm',
  '.img':'application/octet-stream', '.css':'text/css', '.png':'image/png', '.json':'application/json' };
function serve() {
  return new Promise(res => {
    const s = http.createServer((q, r) => {
      let p = decodeURIComponent(q.url.split('?')[0]); if (p === '/') p = '/index.html';
      const f = path.join(ROOT, p);
      if (!f.startsWith(ROOT)) { r.writeHead(403); r.end('no'); return; }
      fs.readFile(f, (e, b) => {
        if (e) { r.writeHead(404); r.end('not found'); return; }
        if (path.basename(f) === 'os_v2.img') {
          servedImg = { sha: crypto.createHash('sha256').update(b).digest('hex').slice(0, 16), size: b.length };
        }
        r.writeHead(200, { 'Content-Type': TYPES[path.extname(f)] || 'application/octet-stream', 'Content-Length': b.length });
        r.end(b);
      });
    });
    s.listen(PORT, '127.0.0.1', () => res(s));
  });
}
const wait = ms => new Promise(r => setTimeout(r, ms));

(async () => {
  const chrome = findChrome();
  if (!chrome) { console.log('NO_BROWSER (set CHROME=/path/to/chrome)'); process.exit(2); }
  DBG = await pickFreePort(DBG);
  const server = await serve();
  const udd = path.join(require('os').tmpdir(), '_cdp_probe_profile');
  const ch = cp.spawn(chrome, ['--headless=new', '--disable-gpu', '--no-first-run', '--no-default-browser-check',
    '--user-data-dir=' + udd, '--remote-debugging-port=' + DBG, 'http://127.0.0.1:' + PORT + URLQ], { stdio: 'ignore' });
  const cleanup = () => { try { ch.kill(); } catch (e) {} try { server.close(); } catch (e) {} };
  try {
    let wsUrl = null, sawForeign = false;
    for (let i = 0; i < 60 && !wsUrl; i++) {
      await wait(500);
      try { const j = await (await fetch('http://127.0.0.1:' + DBG + '/json/list')).json();
            const want = 'http://127.0.0.1:' + PORT;
            const pg = j.find(t => t.type === 'page' && t.webSocketDebuggerUrl && String(t.url || '').indexOf(want) === 0);
            if (pg) wsUrl = pg.webSocketDebuggerUrl;
            else if (j.some(t => t.type === 'page')) sawForeign = true; } catch (e) {}
    }
    if (!wsUrl) {
      // Distinguish "no browser at all" from "a browser answered but it is not
      // showing our page" -- both mean we cannot verify anything (exit 2), but
      // the diagnosis differs and the caller should be able to see which.
      console.log(sawForeign ? 'WRONG_TARGET (a browser answered but not our page)' : 'NO_CDP_TARGET');
      cleanup(); process.exit(2);
    }
    const sock = new WebSocket(wsUrl); let id = 0; const pending = new Map();
    sock.onmessage = ev => { const m = JSON.parse(ev.data); if (m.id && pending.has(m.id)) { pending.get(m.id)(m); pending.delete(m.id); } };
    await new Promise(r => { sock.onopen = r; });
    const send = (method, params) => new Promise(r => { const i = ++id; pending.set(i, r); sock.send(JSON.stringify({ id: i, method, params })); });
    const evaluate = async (expr, awaitPromise) => {
      const r = await send('Runtime.evaluate', { expression: expr, returnByValue: true, awaitPromise: !!awaitPromise });
      if (r.error) return { __cdpError: r.error };
      const res = r.result && r.result.result ? r.result.result : null;
      if (r.result && r.result.exceptionDetails) return { __exception: r.result.exceptionDetails.text };
      return res ? res.value : null;
    };
    await wait(1500);
    if (EVAL) {
      const v = await evaluate(EVAL, true);
      console.log('EVAL_RESULT ' + JSON.stringify(v));
      checkServedImage();
      sock.close(); cleanup();
      process.exit(v && v.__exception ? 1 : 0);
    }
    const mid = Math.max(1, SECS - 8);
    await wait(mid * 1000);
    const st  = await evaluate("document.getElementById('st') ? document.getElementById('st').textContent : null");
    const ser = await evaluate("document.getElementById('serial') ? document.getElementById('serial').textContent : null");
    const s = ser ? String(ser) : '';
    console.log('LIVENESS status=' + JSON.stringify(st) + ' serial_bytes=' + s.length);
    console.log('SERIAL_HEAD ' + JSON.stringify(s.slice(0, 220)));
    console.log('SERIAL_TAIL ' + JSON.stringify(s.slice(-220)));
    const ok = (st === 'running') && s.length > 0;
    checkServedImage();
    console.log('LIVENESS ' + (ok ? 'OK' : 'FAIL'));
    sock.close(); cleanup();
    process.exit(ok ? 0 : 1);
  } catch (e) {
    console.log('PROBE_ERROR ' + e.message);
    cleanup();
    process.exit(2);
  }
})();
