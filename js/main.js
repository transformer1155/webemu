/* ==========================================================================
 * main.js - NexOS Web Emulator front-end
 * --------------------------------------------------------------------------
 * Drives emu.wasm (freestanding x86 interpreter, zero imports).
 *
 * Responsibilities
 *   1. fetch os_v2.img and place it in wasm memory AFTER all static data
 *      (__data_end), so it cannot be clobbered by device state / stack.
 *   2. instantiate the emulator, hand it the disk, reset the CPU at 0000:7C00.
 *   3. time-slice execution with requestAnimationFrame (~8ms per frame) so the
 *      browser main thread never blocks.
 *   4. blit the guest framebuffer into <canvas>.
 *   5. stream COM1 output into <pre> and forward typed input to the guest.
 * =========================================================================*/
'use strict';

const canvas = document.getElementById('screen');
const ctx = canvas.getContext('2d', { alpha: false });
const serialPre = document.getElementById('serial');
const inputEl = document.getElementById('input');
const stEl = document.getElementById('st');
const modeEl = document.getElementById('mode');
const ipsEl = document.getElementById('ips');

let ex = null;
let bridge = null;              // wasm exports
let dataView = null;        // fresh DataView (must be refetched after growth)
let fbImageData = null;
let running = false;
let serialText = '';

/* ---- utilities --------------------------------------------------------- */
function setStatus(text, cls) {
  stEl.textContent = text;
  stEl.className = 'stat ' + (cls || '');
}

function appendSerial(text) {
  serialText += text;
  // keep the DOM bounded
  if (serialText.length > 120000) serialText = serialText.slice(-90000);
  serialPre.textContent = serialText;
  serialPre.scrollTop = serialPre.scrollHeight;
}

function drainSerial() {
  if (!ex.dev_serial_pop) return;
  let out = '';
  let ch;
  // bound the per-frame drain so a chatty guest cannot starve rendering
  for (let i = 0; i < 4096; i++) {
    ch = ex.dev_serial_pop();
    if (ch < 0) break;
    out += String.fromCharCode(ch);
  }
  if (out) appendSerial(out);
}

/* ---- framebuffer ------------------------------------------------------- */
function fitCanvas() {
  if (!canvas.width || !canvas.height) return;
  const wrap = canvas.parentElement;
  if (!wrap) return;
  const dpr = window.devicePixelRatio || 1;
  const availW = Math.max(1, wrap.clientWidth - 16);
  const availH = Math.max(1, wrap.clientHeight - 16);
  const fit = Math.min(availW / canvas.width, availH / canvas.height);
  let devScale = fit * dpr;
  if (devScale >= 1) devScale = Math.floor(devScale);
  canvas.style.width = (canvas.width * devScale / dpr) + 'px';
  canvas.style.height = (canvas.height * devScale / dpr) + 'px';
}

function initCanvas() {
  const w = ex.fb_w();
  const h = ex.fb_h();
  canvas.width = w;
  canvas.height = h;
  fbImageData = ctx.createImageData(w, h);
  // opaque alpha
  const d = fbImageData.data;
  for (let i = 3; i < d.length; i += 4) d[i] = 255;
  fitCanvas();
}

function blitFramebuffer() {
  if (!fbImageData || !ex.dev_get_fb) return;
  const fbPtr = ex.dev_get_fb();
  const w = ex.fb_w(), h = ex.fb_h();
  const bpp = ex.dev_get_fb_bpp ? ex.dev_get_fb_bpp() : 32;
  const px = fbImageData.data;

  // Re-fetch the view every frame: wasm memory may have grown (detached buffer)
  const bytesPerPixel = bpp >= 24 ? 4 : (bpp > 8 ? 2 : 1);
  const src = new Uint8Array(ex.memory.buffer, fbPtr, w * h * bytesPerPixel);

  if (bytesPerPixel === 4) {
    // NexOS renders BGRX / BGR32.
    // One 32-bit store per pixel instead of three 8-bit stores.  Verified
    // byte-for-byte equivalent to the per-byte loop (40 real frames + synthetic
    // patterns covering every byte value); 49.6% faster on identical pixels,
    // measured interleaved A/B at the same wasm sha.
    //
    // Two documented assumptions:
    //   * host little-endianness - ImageData is a byte array and a Uint32Array
    //     view is read in host byte order (all mainstream browsers are LE);
    //   * the alpha byte is already 255 - initCanvas() pre-fills it once and a
    //     full-screen opaque framebuffer never changes it.  If transparent
    //     compositing is ever needed, use the alpha-preserving form instead:
    //       dst32[i] = (dst32[i] & 0xFF000000) | swap
    //     which measured ~42% faster than the per-byte loop (vs 49.6% here).
    const src32 = new Uint32Array(ex.memory.buffer, fbPtr, w * h);
    const dst32 = new Uint32Array(px.buffer, px.byteOffset, w * h);
    for (let i = 0; i < w * h; i++) {
      const v = src32[i];
      dst32[i] = (0xFF000000 | ((v >>> 16) & 0xFF) | (v & 0xFF00) | ((v & 0xFF) << 16)) >>> 0;
    }
  } else if (bytesPerPixel === 2) {
    for (let i = 0, s = 0, d = 0; i < w * h; i++, s += 2, d += 4) {
      const v = src[s] | (src[s + 1] << 8);
      const r = (v >> 11) & 0x1F, g = (v >> 5) & 0x3F, b = v & 0x1F;
      px[d]     = (r << 3) | (r >> 2);
      px[d + 1] = (g << 2) | (g >> 4);
      px[d + 2] = (b << 3) | (b >> 2);
    }
  } else {
    for (let i = 0, s = 0, d = 0; i < w * h; i++, s++, d += 4) {
      px[d] = px[d + 1] = px[d + 2] = src[s];
    }
  }
  ctx.putImageData(fbImageData, 0, 0);
}

/* ---- main loop --------------------------------------------------------- */
let lastT = 0, insnAccum = 0;
let fbDirtySeen = -1;   /* last ex.fb_dirty() value we painted; -1 forces the first blit */

function frame(now) {
  if (!running) return;
  const t0 = performance.now();

  // Time-slice: run until the per-frame budget is exhausted.
  let halted = 0;
  while (performance.now() - t0 < 8) {
    halted = ex.emu_run(20000);
    insnAccum += 20000;
    if (halted !== 0) break;
  }

  drainSerial();
  if (bridge) bridge.poll();

  /* Only copy pixels when the guest actually drew something.
   * blitFramebuffer costs 5.40 ms per call at 1024x768 (786,432 pixels,
   * measured), and the loop below runs up to ~60 times a second, so the
   * unconditional copy burned 32% of every 16.7 ms frame reproducing bytes
   * that had not changed.  ex.fb_dirty() is bumped by the emulator on every
   * store that lands in the framebuffer window; comparing it against the value
   * we last painted skips the copy entirely while the guest is idle (e.g.
   * waiting at login, or sleeping between input events).
   *
   * fb_dirty is optional: if the loaded wasm predates this export we fall
   * back to always copying, which is the old behaviour. */
  const dirtyNow = ex.fb_dirty ? ex.fb_dirty() : -1;
  if (!ex.fb_dirty || dirtyNow !== fbDirtySeen) {
    fbDirtySeen = dirtyNow;
    blitFramebuffer();
  }

  if (halted !== 0) {
    running = false;
    setStatus('halted', 'warn');
    inputEl.disabled = false;
    appendSerial('\n[emulator] guest halted (op=' + (halted >>> 0) + ')\n');
    return;
  }

  // stats
  if (now - lastT > 500) {
    const ips = Math.round((insnAccum * 1000) / (now - lastT));
    ipsEl.textContent = (ips / 1e6).toFixed(2) + ' M insn/s';
    const modes = ['real16', 'prot32', 'long64'];
    modeEl.textContent = 'mode: ' + (modes[ex.cpu_mode()] || ex.cpu_mode());
    lastT = now;
    insnAccum = 0;
  }
  requestAnimationFrame(frame);
}

/* True ONLY for failure shapes that mean "the delivery failed", not "our logic
   failed": fetch() rejects with a TypeError carrying a network-ish message.
   Anything else (a bad export name, our own bug) must keep its own identity,
   otherwise the message misleads whoever has to debug it. */
function isFetchLikeError(e) {
  if (!(e instanceof TypeError)) return false;
  var m = (e && e.message) ? String(e.message) : "";
  return /fetch|network|cors|load failed|failed to load/i.test(m);
}

/* ---- boot -------------------------------------------------------------- */
async function boot() {
  try {
    setStatus('loading wasm...', 'warn');
    const wasmBuf = await fetch('emu.wasm', { cache: 'no-store' }).then(r => {
      if (!r.ok) throw new Error('emu.wasm: HTTP ' + r.status);
      return r.arrayBuffer();
    });
    const { instance } = await WebAssembly.instantiate(wasmBuf, {});
    ex = instance.exports;

    setStatus('loading disk image...', 'warn');
    const imgBuf = await fetch('os_v2.img', { cache: 'no-store' }).then(r => {
      if (!r.ok) throw new Error('os_v2.img: HTTP ' + r.status);
      return r.arrayBuffer();
    });
    const img = new Uint8Array(imgBuf);

    // Place the disk AFTER all static data (__data_end) so guest RAM, the LFB
    // shadow and the device state cannot overwrite it.
    const dataEnd = ex.__data_end.value;
    const diskOff = (dataEnd + 0xFFFF) & ~0xFFFF;
    const need = diskOff + img.length;
    if (need > ex.memory.buffer.byteLength) {
      throw new Error('not enough wasm memory: need ' +
        (need / 1048576).toFixed(1) + ' MB, have ' +
        (ex.memory.buffer.byteLength / 1048576).toFixed(1) + ' MB');
    }
    new Uint8Array(ex.memory.buffer).set(img, diskOff);

    // Register the disk and reset the machine
    ex.emu_load_image(diskOff, img.length);
    ex.emu_init();

    // BIOS: copy boot sector (LBA 0) to 0000:7C00
    dataView = new DataView(ex.memory.buffer);
    const ramBase = ex.ram_base();   // EXPORT FIX: was a call to an export that emu.wasm does not have
    for (let i = 0; i < 512; i++) {
      dataView.setUint8(ramBase + 0x7C00 + i, dataView.getUint8(diskOff + i));
    }

    // ---- virtual network: bridge guest Ethernet frames to fetch() ----
    if (typeof NexosNetBridge !== 'undefined') {
      bridge = new NexosNetBridge(ex);
      bridge.onLog = (line) => appendSerial(line + '\n');
      window.__nexosBridge = bridge;   // expose for the desktop UI / demos
      appendSerial('[net] NE2000 bridge attached (ARP/DNS/TCP -> fetch)\n');
    } else {
      appendSerial('[net] netbridge.js not loaded - guest has no network\n');
    }

    initCanvas();
    setStatus('running', 'ok');
    appendSerial('[emulator] disk ' + (img.length / 1048576).toFixed(1) +
                 ' MB @ wasm 0x' + diskOff.toString(16) +
                 ' | fb ' + ex.fb_w() + 'x' + ex.fb_h() + '\n');

    running = true;
    lastT = performance.now();
    requestAnimationFrame(frame);
  } catch (e) {
    // Separate "delivery failed" (fetch/CORS) from "we threw".  Printing the
    // fetch hint for EVERY failure once disguised a plain bad-export-name error
    // as a network problem, which hid a boot-blocking bug.  Classification only:
    // control flow and the console.error are unchanged.
    setStatus('error', 'err');
    appendSerial('[emulator] boot failed: ' + e.name + ': ' + e.message + '\n');
    // NB: must NOT be named "frame" -- that shadows the global frame()
    // function that boot() schedules via requestAnimationFrame at its end.
    var frameLine = (e && e.stack) ? String(e.stack).split(String.fromCharCode(10))[1] : "";
    if (frameLine) appendSerial("  " + frameLine.replace(/^\s+/, "") + "\n");
    if (isFetchLikeError(e)) {
      appendSerial('\nIf this is a fetch/CORS error, serve over HTTP:\n' +
        '  python -m http.server 8000\n  then open http://localhost:8000/\n');
    }
    console.error(e);
  }
}

/* ---- serial + PS2 keyboard input --------------------------------------- */
function sendChar(code) {
  if (!ex || !ex.dev_serial_push) return;
  ex.dev_serial_push(code & 0xFF);
}

const SCAN = {
  Escape: 0x01, Digit1: 0x02, Digit2: 0x03, Digit3: 0x04, Digit4: 0x05,
  Digit5: 0x06, Digit6: 0x07, Digit7: 0x08, Digit8: 0x09, Digit9: 0x0A,
  Digit0: 0x0B, Minus: 0x0C, Equal: 0x0D, Backspace: 0x0E, Tab: 0x0F,
  KeyQ: 0x10, KeyW: 0x11, KeyE: 0x12, KeyR: 0x13, KeyT: 0x14, KeyY: 0x15,
  KeyU: 0x16, KeyI: 0x17, KeyO: 0x18, KeyP: 0x19, BracketLeft: 0x1A,
  BracketRight: 0x1B, Enter: 0x1C, ControlLeft: 0x1D, KeyA: 0x1E,
  KeyS: 0x1F, KeyD: 0x20, KeyF: 0x21, KeyG: 0x22, KeyH: 0x23, KeyJ: 0x24,
  KeyK: 0x25, KeyL: 0x26, Semicolon: 0x27, Quote: 0x28, Backquote: 0x29,
  ShiftLeft: 0x2A, Backslash: 0x2B, KeyZ: 0x2C, KeyX: 0x2D, KeyC: 0x2E,
  KeyV: 0x2F, KeyB: 0x30, KeyN: 0x31, KeyM: 0x32, Comma: 0x33,
  Period: 0x34, Slash: 0x35, ShiftRight: 0x36, AltLeft: 0x38, Space: 0x39,
  CapsLock: 0x3A, F1: 0x3B, F2: 0x3C, F3: 0x3D, F4: 0x3E, F5: 0x3F,
  F6: 0x40, F7: 0x41, F8: 0x42, F9: 0x43, F10: 0x44, NumLock: 0x45,
  NumpadMultiply: 0x37, Numpad7: 0x47, Numpad8: 0x48, Numpad9: 0x49,
  NumpadSubtract: 0x4A, Numpad4: 0x4B, Numpad5: 0x4C, Numpad6: 0x4D,
  NumpadAdd: 0x4E, Numpad1: 0x4F, Numpad2: 0x50, Numpad3: 0x51,
  Numpad0: 0x52, NumpadDecimal: 0x53,
};
const SCAN_E0 = {
  ControlRight: 0x1D, AltRight: 0x38, NumpadEnter: 0x1C, Home: 0x47,
  ArrowUp: 0x48, PageUp: 0x49, ArrowLeft: 0x4B, ArrowRight: 0x4D,
  End: 0x4F, ArrowDown: 0x50, PageDown: 0x51, Insert: 0x52, Delete: 0x53,
};

function pushScancode(ev, down) {
  if (!down) return false;
  if (!ex || !ex.emu_key_push) return false;
  let sc = SCAN[ev.code], ext = 0;
  if (sc === undefined && SCAN_E0[ev.code] !== undefined) {
    sc = SCAN_E0[ev.code];
    ext = 0xE0;
  }
  if (sc === undefined) return false;
  if (ext) ex.emu_key_push(ext);
  ex.emu_key_push(sc);
  return true;
}

inputEl.addEventListener('keydown', (ev) => {
  pushScancode(ev, true);
  if (ev.key === 'Enter') {
    sendChar(13);
    appendSerial('\n> ' + inputEl.value + '\n');
    inputEl.value = '';
    ev.preventDefault();
  }
});
inputEl.addEventListener('keyup', (ev) => pushScancode(ev, false));

document.addEventListener('keydown', (ev) => {
  if (ev.target === inputEl) return;
  if (pushScancode(ev, true)) ev.preventDefault();
});
document.addEventListener('keyup', (ev) => {
  if (ev.target === inputEl) return;
  pushScancode(ev, false);
});

const btnFull = document.getElementById('btnFull');
const btnSide = document.getElementById('btnSide');
const sideEl = document.getElementById('side');

if (btnFull) {
  btnFull.addEventListener('click', () => {
    if (!document.fullscreenElement) {
      document.documentElement.requestFullscreen().catch(() => {});
    } else {
      document.exitFullscreen().catch(() => {});
    }
  });
}
if (btnSide && sideEl) {
  btnSide.addEventListener('click', () => {
    sideEl.classList.toggle('collapsed');
    btnSide.textContent = sideEl.classList.contains('collapsed') ? '显示串口' : '隐藏串口';
    fitCanvas();
  });
}
document.addEventListener('fullscreenchange', fitCanvas);

window.addEventListener('load', boot);
window.addEventListener('resize', fitCanvas);
