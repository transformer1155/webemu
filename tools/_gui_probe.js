/* Full login -> GUI probe: boots, logs in as root/admin via the PS/2 path,
 * runs long enough for the desktop to paint, then dumps the framebuffer.
 * Usage: node tools/_gui_probe.js [user] [pass] [outDir]
 * Defaults: root / admin / tools */
const path = require('path');
const WEBEMU = process.env.NEXOS_WEBEMU || path.resolve(__dirname, '..');
const fs = require('fs');

const SC = {
  a:0x1E,b:0x30,c:0x2E,d:0x20,e:0x12,f:0x21,g:0x22,h:0x23,i:0x17,j:0x24,k:0x25,l:0x26,
  m:0x32,n:0x31,o:0x18,p:0x19,q:0x10,r:0x13,s:0x1F,t:0x14,u:0x16,v:0x2F,w:0x11,x:0x2D,
  y:0x15,z:0x2C,'0':0x0B,'1':0x02,'2':0x03,'3':0x04,'4':0x05,'5':0x06,'6':0x07,'7':0x08,
  '8':0x09,'9':0x0A,Enter:0x1C,
};

(async () => {
  const user = process.argv[2] || 'root';
  const pass = process.argv[3] || 'admin';
  const outDir = process.argv[4] || (WEBEMU + '/tools');
  const wasmBuf = fs.readFileSync(WEBEMU + '/emu.wasm');
  const imgBuf = fs.readFileSync(process.env.NEXOS_IMG || (WEBEMU + '/os_v2.img'));
  const { instance } = await WebAssembly.instantiate(wasmBuf, {});
  const ex = instance.exports;

  const diskOff = (ex.__data_end.value + 0xFFFF) & ~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(imgBuf, diskOff);
  ex.emu_load_image(diskOff, imgBuf.length);
  ex.emu_init();
  const dv = new DataView(ex.memory.buffer);
  const ramBase = ex.ram_base();
  for (let i = 0; i < 512; i++)
    dv.setUint8(ramBase + 0x7C00 + i, dv.getUint8(diskOff + i));

  let serial = '';
  const drain = () => { let c; while ((c = ex.dev_serial_pop()) >= 0) serial += String.fromCharCode(c); };
  const run = (n) => { for (let k = 0; k < n; k++) { const h = ex.emu_run(20000); drain(); if (h) return h; } return 0; };
  const type = (s) => { for (const ch of s) { const sc = SC[ch]; if (sc !== undefined) { ex.emu_key_push(sc); run(4); } } };

  for (let k = 0; k < 80000; k++) { if (run(1)) break; if (/Security Login/i.test(serial)) break; }
  console.log('[1] at login, serial=' + serial.length + ' B');
  type(user); run(10); ex.emu_key_push(SC.Enter); run(40);
  const afterUser = serial.slice(-120);
  console.log('[2] typed user "' + user + '" -> tail: ' + JSON.stringify(afterUser.slice(-60)));
  type(pass); run(10); ex.emu_key_push(SC.Enter); run(300);
  console.log('[3] typed password, serial=' + serial.length + ' B');
  const afterPass = serial.slice(-600);
  console.log('[4] tail after password:\n' + afterPass);

  console.log('[4b] typing "gui" to enter the graphical desktop...');
  type('gui'); run(10); ex.emu_key_push(SC.Enter); run(400);

  const t0 = Date.now();
  run(60000);   // 1.2e9 instructions for the desktop to load and paint
  console.log('[5] GUI run done in ' + (Date.now() - t0) + 'ms, eip=0x' + ex.emu_get_eip().toString(16) +
              ' mode=' + ex.cpu_mode());

  const w = ex.fb_w(), h = ex.fb_h(), total = w * h;
  const u = new Uint32Array(ex.memory.buffer, ex.fb_base(), total);
  const rgb = Buffer.alloc(total * 3);
  let colored = 0, white = 0, black = 0;
  for (let i = 0; i < total; i++) {
    const v = u[i] >>> 0;
    const b = v & 0xFF, g = (v >>> 8) & 0xFF, r = (v >>> 16) & 0xFF;
    rgb[i * 3] = r; rgb[i * 3 + 1] = g; rgb[i * 3 + 2] = b;
    if (v === 0) black++;
    else if ((v & 0xFFFFFF) === 0xFFFFFF && (v >>> 24) === 0) white++;
    else colored++;
  }
  console.log('[6] fb: black=' + black + ' white=' + white + ' colored=' + colored);
  const ppm = outDir + '/_gui_screen.ppm';
  fs.writeFileSync(ppm, 'P6\n' + w + ' ' + h + '\n255\n');
  fs.appendFileSync(ppm, rgb);
  console.log('[7] dumped ' + ppm);
  console.log('[8] serial tail:\n' + serial.slice(-500));
})();