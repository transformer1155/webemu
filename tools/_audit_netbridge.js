#!/usr/bin/env node
/* ==========================================================================
 * _audit_netbridge.js - reproducible evidence for the netbridge.js audit
 * --------------------------------------------------------------------------
 * WHY THIS EXISTS
 *   "I ran 5/5" is not evidence; a script someone else can run is.  This one
 *   re-derives the security bypass from the SHIPPED netbridge.js (not from a
 *   copy of the logic) and asserts both directions:
 *
 *     D1  blockedHosts must be enforced on the absolute-URL branch too
 *         - the bypass case must be BLOCKED
 *         - the ordinary Host-header case must stay BLOCKED
 *         - legitimate requests must stay ALLOWED   (no over-blocking)
 *
 *   It loads the real source, strips the ES-module-free class out with a tiny
 *   shim, and calls the real methods.  No browser, no wasm, no VM.
 *
 * RUN
 *   node webemu/tools/_audit_netbridge.js
 *   exit 0 = all PASS | exit 1 = a regression was introduced | exit 3 = CANNOT VERIFY
 *   (0/1/3 follows the project convention that 'unable to check' must never read as 'pass')
 * ==========================================================================*/
'use strict';
const fs = require('fs');
const path = require('path');

// NETBRIDGE_SRC exists so the "cannot verify" path can be exercised WITHOUT touching
// the shipped file (renaming it to test was a bad idea: a crash mid-test would leave
// the only copy hidden).
const SRC = process.env.NETBRIDGE_SRC || path.join(__dirname, '..', 'js', 'netbridge.js');
if (!fs.existsSync(SRC)) {
  console.error('[netbridge audit] CANNOT VERIFY: shipped source not found at ' + SRC);
  process.exit(3);            // 3 = cannot verify; never silently equal to PASS
}
let src;
try {
  src = fs.readFileSync(SRC, 'utf8');
} catch (e) {
  console.error('[netbridge audit] CANNOT VERIFY: cannot read ' + SRC + ' -- ' + e.message);
  process.exit(3);
}

/* The module ends with `if (typeof module !== 'undefined') module.exports = ...`,
 * so we can require it directly once we provide the few browser globals it
 * touches at load time.  fetch/performance are only used inside methods we
 * do not call here. */
global.fetch = global.fetch || (() => Promise.reject(new Error('no fetch in audit')));
global.performance = global.performance || { now: () => Date.now() };
global.TextEncoder = global.TextEncoder || require('util').TextEncoder;
global.TextDecoder = global.TextDecoder || require('util').TextDecoder;

let NexosNetBridge;
try {
  ({ NexosNetBridge } = require(SRC));
} catch (e) {
  console.error('[netbridge audit] CANNOT VERIFY: could not load ' + SRC + ' -- ' + e.message);
  process.exit(3);
}
if (typeof NexosNetBridge !== 'function') {
  console.error('[netbridge audit] CANNOT VERIFY: module does not export NexosNetBridge');
  process.exit(3);
}

let pass = 0, fail = 0;
function T(name, cond, detail) {
  if (cond) { pass++; console.log('  PASS  ' + name + (detail ? '   ' + detail : '')); }
  else { fail++; console.log('  FAIL  ' + name + (detail ? '   ' + detail : '')); }
}

/* Build a bridge with a stubbed transport so we can observe the DECISION
 * without any fetch actually leaving the process. */
function makeBridge(blocked) {
  const b = new NexosNetBridge({});
  for (const h of blocked) b.blockedHosts.add(h);
  b.deliver = () => {};                    // do not touch wasm memory
  b.seen = [];
  b.finishHttp = function (conn, status, body, host) {
    this.seen.push({ status, host, body: String(body) });
  };
  return b;
}

/* Drive handleHttpRequest far enough to reach the URL decision, and capture
 * what it would have fetched by replacing fetch with a recorder. */
async function decide(bridge, reqText) {
  let fetched = null;
  const savedFetch = global.fetch;
  global.fetch = async (url, opts) => {
    fetched = url;
    return { status: 200, ok: true, arrayBuffer: async () => new ArrayBuffer(0) };
  };
  try {
    const conn = { guestPort: 40000, localPort: 80, seq: 1, ack: 1, state: 'established', buf: '' };
    await bridge.handleHttpRequest(conn, reqText);
  } finally {
    global.fetch = savedFetch;
  }
  const blockedResp = bridge.seen.find(s => s.status === 403);
  return { fetched, blocked: !!blockedResp };
}

const R = (s) => s.replace(/\n/g, '\r\n');

(async () => {
  console.log('[netbridge audit] source: ' + SRC);
  console.log('                 bytes : ' + Buffer.byteLength(src, 'utf8'));
  console.log('');

  console.log('[D1] absolute-URL must clear the same policy as Host');
  {
    const b = makeBridge(['evil.com']);
    const r = await decide(b, R('GET https://evil.com/secret HTTP/1.1\nHost: allowed.example\n\n'));
    T('bypass case is BLOCKED (was the vulnerability)', r.blocked === true && r.fetched === null,
      'blocked=' + r.blocked + ' fetched=' + r.fetched);
  }
  {
    const b = makeBridge(['evil.com']);
    const r = await decide(b, R('GET /x HTTP/1.1\nHost: evil.com\n\n'));
    T('ordinary Host-header case still BLOCKED', r.blocked === true, 'blocked=' + r.blocked);
  }
  {
    const b = makeBridge(['evil.com']);
    const r = await decide(b, R('GET /x HTTP/1.1\nHost: good.example\n\n'));
    T('legitimate relative request still ALLOWED (no over-blocking)',
      r.blocked === false && r.fetched === 'https://good.example/x', 'fetched=' + r.fetched);
  }
  {
    const b = makeBridge(['evil.com']);
    const r = await decide(b, R('GET http://evil.com/a HTTP/1.1\nHost: good.example\n\n'));
    T('absolute http:// bypass is BLOCKED too', r.blocked === true && r.fetched === null,
      'blocked=' + r.blocked + ' fetched=' + r.fetched);
  }
  {
    const b = makeBridge(['evil.com']);
    const r = await decide(b, R('GET https://good.example/ok HTTP/1.1\nHost: good.example\n\n'));
    T('legitimate absolute URL still ALLOWED',
      r.blocked === false && r.fetched === 'https://good.example/ok', 'fetched=' + r.fetched);
  }

  console.log('');
  console.log('[D5] a retransmitted SYN must not destroy an established connection');
  {
    const b = makeBridge([]);
    const segs = [];
    b.sendTcp = (sport, dport, seq, ack, flags, payload) =>
      segs.push({ seq, ack, flags, len: payload ? payload.length : 0 });

    const SYN = 0x02, ACK = 0x10, PSH = 0x08;
    const mk = (sp, dp, seq, ack, flags, payload) => {
      const pay = payload ? new TextEncoder().encode(payload) : null;
      const tcp = new Uint8Array(20 + (pay ? pay.length : 0));
      tcp[0] = (sp >> 8) & 255; tcp[1] = sp & 255;
      tcp[2] = (dp >> 8) & 255; tcp[3] = dp & 255;
      tcp[4] = (seq >>> 24) & 255; tcp[5] = (seq >>> 16) & 255;
      tcp[6] = (seq >>> 8) & 255; tcp[7] = seq & 255;
      tcp[8] = (ack >>> 24) & 255; tcp[9] = (ack >>> 16) & 255;
      tcp[10] = (ack >>> 8) & 255; tcp[11] = ack & 255;
      tcp[12] = 0x50; tcp[13] = flags;
      if (pay) tcp.set(pay, 20);
      const ip = new Uint8Array(20 + tcp.length);
      ip[0] = 0x45; ip[9] = 6;
      ip.set([10, 0, 2, 15], 12); ip.set([10, 0, 2, 2], 16);
      ip.set(tcp, 20);
      return ip;
    };

    const KEY = '40000:80';
    const REQ = 'GET / HTTP/1.1\r\nHost: x\r\n\r\n';

    b.handleTcp(mk(40000, 80, 1000, 0, SYN, null));
    const c1 = b.tcp.get(KEY);
    const firstSynAckSeq = segs[0].seq;
    const seqAfterSyn = c1.seq;

    b.handleTcp(mk(40000, 80, 1001, seqAfterSyn, ACK | PSH, REQ));
    const bufBefore = b.tcp.get(KEY).buf;

    // the guest did not see our SYN/ACK and retransmits SYN with the SAME ISN
    b.handleTcp(mk(40000, 80, 1000, 0, SYN, null));
    const c2 = b.tcp.get(KEY);

    T('retransmitted SYN keeps the SAME connection object', c1 === c2, 'same=' + (c1 === c2));
    T('retransmitted SYN does NOT discard the buffered request',
      c2.buf === bufBefore && bufBefore.length > 0,
      'len=' + c2.buf.length + ' (was ' + bufBefore.length + ')');
    T('retransmitted SYN does NOT reset our send sequence', c2.seq === seqAfterSyn,
      'seq=' + c2.seq + ' (was ' + seqAfterSyn + ')');
    T('retransmitted SYN does NOT re-arm started (no duplicate fetch)', c2.started === true,
      'started=' + c2.started);
    const reAck = segs[segs.length - 1];
    T('re-SYN/ACK reuses the original seq and does not advance again',
      reAck.flags === 0x12 && reAck.seq === firstSynAckSeq,
      'flags=' + reAck.flags.toString(16) + ' seq=' + reAck.seq + ' (orig ' + firstSynAckSeq + ')');
  }

  console.log('');
  console.log('[D6] the DNS question parser must start after UDP(8) + DNS(12) headers');
  {
    const b = makeBridge([]);
    b.deliver = () => {};
    const captured = {};
    b.resolveDns = (n) => { captured.name = n; return Promise.resolve(null); };
    const ob = b.buildDnsResponse.bind(b);
    b.buildDnsResponse = (q, ip) => { captured.qlen = q.length; captured.q = q; return ob(q, ip); };

    const dns = (name, id) => {
      const q = [(id >> 8) & 255, id & 255, 0x01, 0x00, 0x00, 0x01, 0, 0, 0, 0, 0, 0];
      for (const L of name.split('.')) { q.push(L.length); for (const c of L) q.push(c.charCodeAt(0)); }
      q.push(0, 0x00, 0x01, 0x00, 0x01);
      return new Uint8Array(q);
    };
    const wrap = (d, sport) => {
      const u = new Uint8Array(8 + d.length);
      u[0] = (sport >> 8) & 255; u[1] = sport & 255; u[2] = 0; u[3] = 53;
      u[4] = (u.length >> 8) & 255; u[5] = u.length & 255;
      u.set(d, 8);
      const ip = new Uint8Array(20 + u.length);
      ip[0] = 0x45; ip[9] = 17;
      ip.set([10, 0, 2, 15], 12); ip.set([10, 0, 2, 3], 16);
      ip.set(u, 20);
      return ip;
    };

    // the guest's own builder: net.cpp dns_build_query() -> QDCOUNT=1 at DNS bytes 4..5
    const pkt = wrap(dns('example.com', 0xABCD), 40000);
    b.handleUdp(pkt);
    // handleUdp resolves through .then(), so the capture lands on a later microtask;
    // asserting synchronously here would read undefined and fake a failure.
    await new Promise((r) => setTimeout(r, 0));

    T('a standard query yields the REAL name (was always "" before D6)',
      captured.name === 'example.com', 'name=' + JSON.stringify(captured.name));
    T('the parser does not trip over the QDCOUNT bytes',
      captured.name !== '' && captured.name.indexOf('.') > 0, 'name=' + JSON.stringify(captured.name));
    T('the response echoes the WHOLE DNS message (header+question), not a truncated slice',
      captured.qlen === pkt.length - 20 - 8, 'qlen=' + captured.qlen + ' expected=' + (pkt.length - 28));
    T('the echoed question keeps the original transaction ID',
      !!captured.q && captured.q[0] === 0xAB && captured.q[1] === 0xCD,
      'id=' + (captured.q ? captured.q[0].toString(16) + captured.q[1].toString(16) : 'n/a'));
  }

  console.log('');
  console.log('[D2/D3] failed lookup must answer NXDOMAIN, not NOERROR+1 answer');
  {
    const b = makeBridge([]);
    const q = new Uint8Array(12 + 6);
    q.set([0xAB, 0xCD, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0], 0);
    q.set([3, 102, 111, 111, 0], 12);
    const ok = b.buildDnsResponse(q, [1, 2, 3, 4]);
    T('success path: RCODE=0 and ANCOUNT=1',
      ok[3] === 0x80 && ((ok[6] << 8) | ok[7]) === 1,
      'rcode=' + (ok[3] & 0x0F) + ' ancount=' + ((ok[6] << 8) | ok[7]));
    const nx = b.buildDnsResponse(q, null);
    T('failure path: RCODE=3 (NXDOMAIN) and ANCOUNT=0',
      (nx[3] & 0x0F) === 3 && ((nx[6] << 8) | nx[7]) === 0,
      'rcode=' + (nx[3] & 0x0F) + ' ancount=' + ((nx[6] << 8) | nx[7]));
    T('failure path echoes the question (ID preserved)',
      nx[0] === 0xAB && nx[1] === 0xCD, 'id=' + nx[0].toString(16) + nx[1].toString(16));
    T('the silent gateway fallback is gone from the source',
      !/ip4 \|\| \[10, 0, 2, 2\]/.test(src));
  }

  console.log('');
  console.log('==================================================');
  console.log(' RESULT: ' + pass + ' passed, ' + fail + ' failed');
  console.log('==================================================');
  process.exit(fail ? 1 : 0);
})();
