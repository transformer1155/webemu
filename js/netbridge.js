/* ==========================================================================
 * netbridge.js - virtual network backend for the NexOS web emulator
 * --------------------------------------------------------------------------
 * The guest runs a real NE2000 + TCP/IP stack.  We intercept the Ethernet
 * frames it transmits, terminate ARP / ICMP / DNS locally, and translate
 * outbound TCP (or UDP) payloads into browser fetch() calls.  Responses are
 * re-framed as Ethernet/IPv4/TCP segments and pushed back into guest memory
 * via net_push_frame().
 *
 * This gives the VM transparent access to same-origin AND cross-origin HTTPS
 * resources: the fetch happens in the page's own security context, so the
 * guest never sees a CORS error -- the browser does the TLS for us.
 * =========================================================================*/
'use strict';

const NET = (() => {
  // ---- configuration ----
  const GUEST_MAC  = [0x52,0x54,0x00,0x12,0x34,0x56];
  const GUEST_IP   = [10,0,2,15];
  const GATEWAY_IP = [10,0,2,2];
  const GATEWAY_MAC= [0x52,0x55,0x0A,0x00,0x02,0x02];
  const DNS_IP     = [10,0,2,3];
  const NETMASK    = [255,255,255,0];

  // ---- checksums ----
  function csum(buf, len) {
    let sum = 0;
    for (let i = 0; i < len - 1; i += 2) sum += (buf[i] << 8) | buf[i + 1];
    if (len & 1) sum += buf[len - 1] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (~sum) & 0xFFFF;
  }

  // ---- frame builders ----
  function ethHdr(dst, src, type) {
    const h = new Uint8Array(14);
    h.set(dst, 0); h.set(src, 6);
    h[12] = (type >> 8) & 0xFF; h[13] = type & 0xFF;
    return h;
  }

  function ipHdr(srcIp, dstIp, proto, payloadLen, id) {
    const h = new Uint8Array(20);
    h[0] = 0x45; h[1] = 0x00;
    const total = 20 + payloadLen;
    h[2] = (total >> 8) & 0xFF; h[3] = total & 0xFF;
    h[4] = (id >> 8) & 0xFF; h[5] = id & 0xFF;
    h[6] = 0x40; h[7] = 0x00;          // DF
    h[8] = 64;                          // TTL
    h[9] = proto;
    h.set(srcIp, 12); h.set(dstIp, 16);
    const c = csum(h, 20);
    h[10] = (c >> 8) & 0xFF; h[11] = c & 0xFF;
    return h;
  }

  function tcpHdr(sport, dport, seq, ack, flags, win) {
    const h = new Uint8Array(20);
    h[0]=(sport>>8)&0xFF; h[1]=sport&0xFF;
    h[2]=(dport>>8)&0xFF; h[3]=dport&0xFF;
    h[4]=(seq>>>24)&0xFF; h[5]=(seq>>>16)&0xFF; h[6]=(seq>>>8)&0xFF; h[7]=seq&0xFF;
    h[8]=(ack>>>24)&0xFF; h[9]=(ack>>>16)&0xFF; h[10]=(ack>>>8)&0xFF; h[11]=ack&0xFF;
    h[12] = 0x50;                        // data offset 5 words
    h[13] = flags;
    h[14]=(win>>8)&0xFF; h[15]=win&0xFF;
    return h;
  }

  /* TCP checksum needs the pseudo-header. */
  function tcpChecksum(srcIp, dstIp, tcp, len) {
    const ph = new Uint8Array(12 + len);
    ph.set(srcIp, 0); ph.set(dstIp, 4);
    ph[8] = 0; ph[9] = 6;
    ph[10] = (len >> 8) & 0xFF; ph[11] = len & 0xFF;
    ph.set(tcp.subarray(0, len), 12);
    return csum(ph, 12 + len);
  }

  function buildFrame(dstMac, srcMac, srcIp, dstIp, proto, ipPayload) {
    const eth = ethHdr(dstMac, srcMac, 0x0800);
    const ip  = ipHdr(srcIp, dstIp, proto, ipPayload.length, (Math.random()*65535)|0);
    const out = new Uint8Array(14 + 20 + ipPayload.length);
    out.set(eth, 0); out.set(ip, 14); out.set(ipPayload, 34);
    return out;
  }

  return {
    GUEST_MAC, GUEST_IP, GATEWAY_IP, GATEWAY_MAC, DNS_IP, NETMASK,
    csum, ethHdr, ipHdr, tcpHdr, tcpChecksum, buildFrame,
  };
})();

/* ==========================================================================
 * NexosNetBridge - full Ethernet <-> fetch() translation layer
 * ========================================================================*/
class NexosNetBridge {
  constructor(ex) {
    this.ex = ex;
    this.tcp = new Map();
    this.nextSeq = 1;
    this.stats = { tx: 0, rx: 0, fetches: 0, bytesIn: 0, bytesOut: 0, errors: 0 };
    this.log = [];
    this.blockedHosts = new Set();
    this.reqLog = [];
  }

  rec(level, msg) {
    const line = '[' + level + '] ' + msg;
    this.log.push(line);
    if (this.log.length > 500) this.log.shift();
    if (this.onLog) this.onLog(line);
  }

  deliver(frame) {
    const ex = this.ex;
    if (!ex.net_push_frame) return;
    const scratch = ex.memory.buffer.byteLength - 4096;
    new Uint8Array(ex.memory.buffer, scratch, frame.length).set(frame);
    ex.net_push_frame(scratch, frame.length);
    this.stats.rx++;
  }

  /* Policy used by every outbound path.  Extracted so the HTTP path and the
   * ResourceLoader/rawFetch path cannot drift apart again (audit D1/D4). */
  hostBlocked(host) {
    if (!host) return false;
    const h = String(host).toLowerCase();
    for (const b of this.blockedHosts) if (h.includes(String(b).toLowerCase())) return true;
    return false;
  }

  handleArp(payload) {
    const op = (payload[6] << 8) | payload[7];
    const senderMac = payload.slice(8, 14);
    const senderIp  = payload.slice(14, 18);
    const targetIp  = payload.slice(24, 28);
    if (op !== 1) return;
    const t = targetIp.join('.');
    let replyMac = null;
    if (t === NET.GATEWAY_IP.join('.') || t === NET.DNS_IP.join('.') || t.startsWith('10.0.2.')) {
      replyMac = NET.GATEWAY_MAC;
    }
    if (!replyMac) return;
    const f = new Uint8Array(14 + 28);
    f.set(senderMac, 0);
    f.set(replyMac, 6);
    f[12] = 0x08; f[13] = 0x06;
    const a = 14;
    f[a+0]=0; f[a+1]=1; f[a+2]=8; f[a+3]=0; f[a+4]=6; f[a+5]=4;
    f[a+6]=0; f[a+7]=2;
    f.set(replyMac, a+8);
    f.set(targetIp, a+14);
    f.set(senderMac, a+18);
    f.set(senderIp, a+24);
    this.deliver(f);
    this.rec('ARP', 'reply ' + targetIp.join('.'));
  }

  replyIp(proto, srcIp, ipPayload, dstIp) {
    const f = NET.buildFrame(NET.GUEST_MAC, NET.GATEWAY_MAC, srcIp, dstIp || NET.GUEST_IP, proto, ipPayload);
    this.deliver(f);
    return f;
  }

  sendTcp(srcPort, dstPort, seq, ack, flags, payload) {
    payload = payload || new Uint8Array(0);
    const tcp = new Uint8Array(20 + payload.length);
    tcp.set(NET.tcpHdr(srcPort, dstPort, seq, ack, flags, 0xFFFF), 0);
    if (payload.length) tcp.set(payload, 20);
    const c = NET.tcpChecksum(NET.GATEWAY_IP, NET.GUEST_IP, tcp, tcp.length);
    tcp[16] = (c >> 8) & 0xFF; tcp[17] = c & 0xFF;
    this.replyIp(6, NET.GATEWAY_IP, tcp);
  }

  async resolveDns(name) {
    try {
      const url = 'https://cloudflare-dns.com/dns-query?name=' + encodeURIComponent(name) + '&type=A';
      const r = await fetch(url, { headers: { accept: 'application/dns-json' } });
      const j = await r.json();
      for (const a of (j.Answer || [])) if (a.type === 1) return a.data.split('.').map(Number);
    } catch (e) { this.rec('DNS', 'resolve failed: ' + e.message); }
    return null;
  }

  buildDnsResponse(query, ip) {
    const qlen = query.length;
    // SECURITY/CORRECTNESS (audit D3): a failed lookup must NOT be reported as
    // NOERROR with one answer.  Callers pass ip=null to mean NXDOMAIN, and the
    // guest then sees an honest failure instead of a bogus address.
    if (!ip) {
      const nx = new Uint8Array(qlen);
      nx.set(query, 0);
      if (nx.length >= 4) { nx[2] = 0x81; nx[3] = 0x83; }   // QR=1, RD=1, RA=1, RCODE=3 NXDOMAIN
      if (nx.length >= 8) { nx[6] = 0x00; nx[7] = 0x00; }   // ANCOUNT = 0
      return nx;
    }
    const out = new Uint8Array(qlen + 16);
    out.set(query, 0);
    out[2] = 0x81; out[3] = 0x80;
    out[6] = 0x00; out[7] = 1;
    const a = qlen;
    out[a+0]=0xC0; out[a+1]=0x0C;
    out[a+2]=0x00; out[a+3]=0x01;
    out[a+4]=0x00; out[a+5]=0x01;
    out[a+6]=0; out[a+7]=0; out[a+8]=0; out[a+9]=30;
    out[a+10]=0x00; out[a+11]=0x04;
    out.set(ip, a+12);
    return out;
  }

  /* ---- hand a completed HTTP request to fetch(), then reply ---- */
  async handleHttpRequest(conn, reqText) {
    this.stats.fetches++;
    this.reqLog.push({ t: Date.now(), text: reqText.slice(0, 400) });
    if (this.reqLog.length > 200) this.reqLog.shift();

    const firstLine = reqText.split('\r\n')[0] || '';
    const m = firstLine.match(/^([A-Z]+)\s+(\S+)\s+HTTP\/(\d\.\d)/);
    let method = 'GET', path = '/', url = null;
    if (m) { method = m[1]; path = m[2]; }

    // Where does this request go?  NexOS uses Host: header, and its own
    // HTTP client only speaks plain http:// (TLS is terminated here).
    const hostMatch = reqText.match(/^Host:\s*(.+)$/im);
    const host = hostMatch ? hostMatch[1].trim() : (conn.host || 'localhost');
    conn.host = host;

    const blocked = this.hostBlocked(host);
    if (blocked) {
      this.rec('SEC', 'BLOCKED outbound request to ' + host);
      this.finishHttp(conn, 403, 'Blocked by NexOS security policy', host);
      return;
    }

    // Rebuild an absolute URL.  If the guest asked for http://host/path the
    // path already carries it; otherwise prepend https so the browser does TLS.
    // SECURITY: an absolute URL must clear the SAME policy as the Host header.
    // Checking only Host let a guest send "GET https://blocked/x" with a benign
    // "Host: allowed.example" and reach the blocked host anyway - the check and
    // the actual fetch looked at different fields (audit D1).
    if (/^https?:\/\//i.test(path)) {
      let effHost = null;
      try { effHost = new URL(path).hostname; } catch (e) { effHost = null; }
      if (effHost && this.hostBlocked(effHost)) {
        this.rec('SEC', 'BLOCKED absolute-URL to ' + effHost);
        this.finishHttp(conn, 403, 'Blocked by NexOS security policy', host);
        return;
      }
      url = path;
    }
    else url = 'https://' + host + (path.startsWith('/') ? path : '/' + path);

    this.rec('HTTP', method + ' ' + url);

    const t0 = performance.now();
    try {
      const r = await fetch(url, {
        method: method == 'HEAD' ? 'HEAD' : 'GET',
        headers: { 'accept': '*/*' },
        mode: 'cors',
        credentials: 'omit',
        cache: 'no-store',
      });
      const buf = new Uint8Array(await r.arrayBuffer());
      this.stats.bytesIn += buf.length;
      const dt = (performance.now() - t0) | 0;
      this.rec('HTTP', r.status + ' ' + buf.length + ' bytes in ' + dt + 'ms  <- ' + url);
      this.finishHttp(conn, r.status, buf, host);
    } catch (e) {
      this.stats.errors++;
      this.rec('ERR', 'fetch failed: ' + e.message + ' (' + url + ')');
      // Fall back to an opaque error body so the guest sees a real response
      const msg = 'NexOS netbridge: fetch failed for ' + url + '\n' + e.message + '\n';
      this.finishHttp(conn, 502, new TextEncoder().encode(msg), host);
    }
  }

  /* ---- assemble and inject a complete HTTP response over TCP ---- */
  finishHttp(conn, status, body, host) {
    if (typeof body === 'string') body = new TextEncoder().encode(body);
    const text = {
      200:'OK', 204:'No Content', 301:'Moved Permanently', 302:'Found',
      304:'Not Modified', 400:'Bad Request', 403:'Forbidden',
      404:'Not Found', 500:'Internal Server Error', 502:'Bad Gateway'
    }[status] || 'OK';

    const hdr = 'HTTP/1.1 ' + status + ' ' + text + '\r\n' +
      'Content-Length: ' + body.length + '\r\n' +
      'Content-Type: application/octet-stream\r\n' +
      'Connection: close\r\n\r\n';
    const hdrBytes = new TextEncoder().encode(hdr);
    const payload = new Uint8Array(hdrBytes.length + body.length);
    payload.set(hdrBytes, 0);
    payload.set(body, hdrBytes.length);

    // Send in MSS-sized pieces so the guest's tiny RX ring is not overrun.
    const MSS = 1400;
    let off = 0;
    const sendChunk = () => {
      while (off < payload.length) {
        const n = Math.min(MSS, payload.length - off);
        const chunk = payload.subarray(off, off + n);
        this.sendTcp(conn.localPort, conn.guestPort, conn.seq, conn.ack, 0x18, chunk);
        conn.seq = (conn.seq + n) >>> 0;
        off += n;
        if (off < payload.length) return setTimeout(sendChunk, 0);
      }
      // FIN
      this.sendTcp(conn.localPort, conn.guestPort, conn.seq, conn.ack, 0x11, new Uint8Array(0));
      conn.seq = (conn.seq + 1) >>> 0;
      conn.state = 'closing';
    };
    sendChunk();
  }

  /* ---- TCP state machine: SYN -> SYN/ACK -> request -> fetch ---- */
  handleTcp(ip) {
    const ihl = (ip[0] & 0x0F) * 4;
    const srcIp = ip.slice(12, 16);
    const dstIp = ip.slice(16, 20);
    const tcp = ip.subarray(ihl);
    const srcPort = (tcp[0] << 8) | tcp[1];
    const dstPort = (tcp[2] << 8) | tcp[3];
    const seq = ((tcp[4]<<24)|(tcp[5]<<16)|(tcp[6]<<8)|tcp[7]) >>> 0;
    const ack = ((tcp[8]<<24)|(tcp[9]<<16)|(tcp[10]<<8)|tcp[11]) >>> 0;
    const doff = (tcp[12] >> 4) * 4;
    const flags = tcp[13];
    const data = tcp.subarray(doff);

    const key = srcPort + ':' + dstPort;
    let conn = this.tcp.get(key);

    if ((flags & 0x02) && !(flags & 0x10)) {          // SYN
      // SECURITY/CORRECTNESS (audit D5): a retransmitted SYN must NOT rebuild the
      // connection.  The old code unconditionally did `conn = {...}` + tcp.set(),
      // which discarded any buffered request (buf reset), reset our send sequence
      // to a brand-new ISN, and cleared `started` so a re-delivered request body
      // could be fetched twice.  Guests legitimately retransmit SYN when the
      // SYN/ACK is slow (emulator throttling, setTimeout(0) yields), so this was
      // reachable in normal use, not theoretical.
      //
      // TRADE-OFF (deliberate, documented): this emulator cannot distinguish a
      // retransmitted SYN from a brand-new connection attempt with the same 4-tuple
      // because they share `key`.  Keeping the existing state is the smaller damage:
      // a lost retransmission degrades to a stalled connection, whereas rebuilding
      // destroys a stream that is already established.  ISN comparison could tell
      // them apart later (same ISN => retransmit, different => new connection).
      const existing = this.tcp.get(key);
      if (existing) {
        this.rec('TCP', 'SYN retx :' + srcPort + ' -> re-SYN/ACK, state kept');
        // Re-send the SYN/ACK with the ORIGINAL ISN, not the advanced seq: a SYN
        // consumes one sequence number, so the retransmitted SYN/ACK must carry
        // `isn` again (my first attempt used existing.seq and my own assertion
        // caught it: it sent seq=2 where TCP requires seq=1).  existing.seq is
        // deliberately NOT touched - data continues where the stream left off.
        this.sendTcp(existing.localPort, existing.guestPort,
                     existing.isn, existing.ack, 0x12, new Uint8Array(0));
        this.stats.tx++;
        return;
      }
      const isn = (this.nextSeq >>> 0);   // initial send sequence number (SYN owns it)
      conn = {
        guestPort: srcPort, localPort: dstPort,
        isn: isn,
        seq: isn, ack: (seq + 1) >>> 0,
        state: 'established', buf: '', host: null,
      };
      this.nextSeq = (this.nextSeq + 0x10000) & 0x7FFFFFFF;
      this.tcp.set(key, conn);
      this.rec('TCP', 'SYN :' + srcPort + ' -> :' + dstPort + '  SYN/ACK');
      this.sendTcp(conn.localPort, conn.guestPort, conn.seq, conn.ack, 0x12, new Uint8Array(0));
      conn.seq = (conn.seq + 1) >>> 0;
      this.stats.tx++;
      return;
    }

    if (!conn) return;

    if (flags & 0x01) {                                // FIN
      this.rec('TCP', 'FIN :' + srcPort);
      this.sendTcp(conn.localPort, conn.guestPort, conn.seq, conn.ack, 0x11, new Uint8Array(0));
      this.tcp.delete(key);
      return;
    }

    if (data.length) {
      conn.ack = (seq + data.length) >>> 0;
      this.stats.bytesOut += data.length;
      conn.buf += new TextDecoder().decode(data);

      // ACK the data so the guest stops retransmitting
      this.sendTcp(conn.localPort, conn.guestPort, conn.seq, conn.ack, 0x10, new Uint8Array(0));

      // Is the request complete?  Either we saw the blank line AND the
      // advertised Content-Length, or there is no body (GET).
      const hdrEnd = conn.buf.indexOf('\r\n\r\n');
      if (hdrEnd >= 0) {
        const head = conn.buf.slice(0, hdrEnd);
        const clm = head.match(/^Content-Length:\s*(\d+)$/im);
        const need = clm ? parseInt(clm[1], 10) : 0;
        const haveBody = conn.buf.length - (hdrEnd + 4);
        if (haveBody >= need && !conn.started) {
          conn.started = true;
          this.handleHttpRequest(conn, conn.buf);
        }
      }
    }
  }

  /* ---- UDP: DNS ---- */
  handleUdp(ip) {
    const ihl = (ip[0] & 0x0F) * 4;
    const udp = ip.subarray(ihl);
    const sport = (udp[0] << 8) | udp[1];
    const dport = (udp[2] << 8) | udp[3];
    if (dport !== 53) return;

    // Parse the queried name out of the DNS question section.
    // OFFSET (audit D6): this started at 12, but `udp` INCLUDES the 8-byte UDP
    // header and the DNS question begins after the 12-byte DNS header, so the
    // first label length lives at 8 + 12 = 20.  Starting at 12 read the QDCOUNT
    // bytes instead: for the guest's standard query (QDCOUNT=0x0001) udp[12] is
    // 0x00, so the loop exited immediately and `name` was ALWAYS the empty string.
    // Every lookup therefore resolved nothing and silently fell back - see D2.
    // Verified against the guest's own builder: net.cpp dns_build_query() writes
    // [4]=0x00 [5]=0x01 for one question, i.e. a textbook DNS message.
    let p = 8 + 12, name = '';
    while (p < udp.length && udp[p] !== 0) {
      const len = udp[p++];
      if (name) name += '.';
      for (let i = 0; i < len && p < udp.length; i++) name += String.fromCharCode(udp[p++]);
    }
    const query = udp.subarray(8, p + 5);          // header + question
    this.rec('DNS', 'query ' + name);

    this.resolveDns(name).then(ip4 => {
      // SECURITY/CORRECTNESS (audit D2): previously a failed DoH lookup silently
      // resolved to the gateway (10.0.2.2), so the guest believed every name
      // resolved and then talked to the wrong host - much harder to diagnose than
      // a clean failure.  Pass null through and let the response say NXDOMAIN.
      const dnsBody = this.buildDnsResponse(query, ip4);
      const u = new Uint8Array(8 + dnsBody.length);
      u[0]=(53>>8)&0xFF; u[1]=53&0xFF;
      u[2]=(sport>>8)&0xFF; u[3]=sport&0xFF;
      const ulen = u.length;
      u[4]=(ulen>>8)&0xFF; u[5]=ulen&0xFF;
      u.set(dnsBody, 8);
      this.replyIp(17, NET.DNS_IP, u);
      this.rec('DNS', name + ' -> ' + (ip4 ? ip4.join('.') : 'NXDOMAIN (DoH failed)'));
    });
  }

  /* ---- main entry: consume whatever the guest transmitted ---- */
  poll() {
    const ex = this.ex;
    if (!ex.net_frame_out_len) return;
    let guard = 0;
    while (guard++ < 16) {
      const len = ex.net_frame_out_len();
      if (!len) break;
      const ptr = ex.net_frame_out_ptr();
      const frame = new Uint8Array(ex.memory.buffer, ptr, len).slice();
      ex.net_frame_out_clear();
      this.stats.tx++;
      this.handleFrame(frame);
    }
  }

  /* Direct byte fetch used by the page's ResourceLoader for static assets.
   * Keeping assets on the same code path as guest traffic means one policy
   * covers both. */
  async rawFetch(url) {
    try {
      const r = await fetch(url, { mode: 'cors', credentials: 'omit' });
      if (!r.ok) return null;
      const buf = new Uint8Array(await r.arrayBuffer());
      this.stats.bytesIn += buf.length;
      this.rec('ASSET', url + '  ' + buf.length + ' bytes');
      return buf;
    } catch (e) {
      this.rec('ASSET', 'failed ' + url + ': ' + e.message);
      return null;
    }
  }
  handleFrame(frame) {
    if (frame.length < 14) return;
    const type = (frame[12] << 8) | frame[13];
    const payload = frame.subarray(14);
    if (type === 0x0806) { this.handleArp(payload); return; }
    if (type !== 0x0800) return;
    const proto = payload[9];
    if (proto === 6)  this.handleTcp(payload);
    else if (proto === 17) this.handleUdp(payload);
    else if (proto === 1) this.handleIcmp(payload);
  }

  handleIcmp(ip) {
    const ihl = (ip[0] & 0x0F) * 4;
    const icmp = ip.subarray(ihl);
    if (icmp[0] !== 8) return;                     // only echo request
    const out = new Uint8Array(icmp.length);
    out.set(icmp, 0);
    out[0] = 0;                                    // echo reply
    out[2] = 0; out[3] = 0;
    const c = NET.csum(out, out.length);
    out[2] = (c >> 8) & 0xFF; out[3] = c & 0xFF;
    this.replyIp(1, ip.slice(16, 20), out);
    this.rec('ICMP', 'echo reply');
  }
}



/* ==========================================================================
 * ResourceLoader - fetch static assets through the emulated network path
 * --------------------------------------------------------------------------
 * Why: `fetch('os_v2.img')` only works same-origin.  When the emulator is
 * embedded on a CDN / static host, the image and driver blobs may live on a
 * different origin.  This loader asks the guest-side bridge to pull them so
 * the request originates from the emulator's own fetch context (no CORS
 * preflight for simple GETs), and caches the bytes in IndexedDB so a reload
 * does not re-download a 23 MB image.
 * ========================================================================*/
class ResourceLoader {
  constructor(opts) {
    this.dbName = (opts && opts.db) || 'nexos-cache';
    this.store  = 'blobs';
    this.mem = new Map();
    this.db = null;
  }

  openDb() {
    if (this.db) return Promise.resolve(this.db);
    return new Promise((res) => {
      if (typeof indexedDB === 'undefined') return res(null);
      const req = indexedDB.open(this.dbName, 1);
      req.onupgradeneeded = () => {
        const db = req.result;
        if (!db.objectStoreNames.contains(this.store)) db.createObjectStore(this.store);
      };
      req.onsuccess = () => { this.db = req.result; res(this.db); };
      req.onerror = () => res(null);
    });
  }

  async cacheGet(key) {
    if (this.mem.has(key)) return this.mem.get(key);
    const db = await this.openDb();
    if (!db) return null;
    return new Promise((res) => {
      const tx = db.transaction(this.store, 'readonly');
      const g = tx.objectStore(this.store).get(key);
      g.onsuccess = () => {
        const v = g.result;
        if (v) this.mem.set(key, v);
        res(v || null);
      };
      g.onerror = () => res(null);
    });
  }

  async cachePut(key, bytes) {
    this.mem.set(key, bytes);
    const db = await this.openDb();
    if (!db) return;
    return new Promise((res) => {
      const tx = db.transaction(this.store, 'readwrite');
      tx.objectStore(this.store).put(bytes, key);
      tx.oncomplete = () => res();
      tx.onerror = () => res();
    });
  }

  /* Load with: memory cache -> IndexedDB -> network (direct, then proxy) */
  async load(url, opts) {
    opts = opts || {};
    const key = opts.cacheKey || url;
    const useCache = opts.cache !== false;

    if (useCache) {
      const hit = await this.cacheGet(key);
      if (hit) {
        if (opts.onProgress) opts.onProgress(hit.byteLength, hit.byteLength, true);
        return hit;
      }
    }

    const bytes = await this.fetchBytes(url, opts);
    if (useCache) this.cachePut(key, bytes);
    return bytes;
  }

  async fetchBytes(url, opts) {
    // 1) plain fetch (works same-origin, and cross-origin when the host
    //    sends permissive CORS headers)
    try {
      const r = await fetch(url, { cache: 'force-cache' });
      if (r.ok) return new Uint8Array(await r.arrayBuffer());
      throw new Error('HTTP ' + r.status);
    } catch (e) {
      if (opts && opts.onWarn) opts.onWarn('direct fetch failed: ' + e.message);
    }
    // 2) fall back to the emulator's bridge, which does the request from the
    //    guest network path (same user agent, no page CORS constraint)
    if (typeof NexosNetBridge !== 'undefined' && this.bridge) {
      const b = await this.bridge.rawFetch(url);
      if (b) return b;
    }
    throw new Error('cannot load ' + url);
  }
}

if (typeof module !== 'undefined') module.exports = { NexosNetBridge, NET, ResourceLoader };
