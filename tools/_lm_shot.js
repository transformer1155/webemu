/* Long-mode screenshot probe: runs the 64-bit image in stages and dumps the
 * framebuffer to PPM after each stage, so we can see what the kernel actually
 * paints (boot_beacon fill, splash, desktop) instead of only reading serial. */
const fs = require('fs');
const WEBEMU = process.env.NEXOS_WEBEMU || (__dirname + '/..');
const IMG = process.env.NEXOS_IMG || (WEBEMU + '/os_v2.img');

(async () => {
  const { instance } = await WebAssembly.instantiate(fs.readFileSync(WEBEMU + '/emu.wasm'), {});
  const ex = instance.exports;
  const imgBuf = fs.readFileSync(IMG);
  const diskOff = (ex.__data_end.value + 0xFFFF) & ~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(imgBuf, diskOff);
  ex.emu_load_image(diskOff, imgBuf.length);
  ex.emu_init();
  const dv = new DataView(ex.memory.buffer), rb = ex.ram_base();
  for (let i = 0; i < 512; i++) dv.setUint8(rb + 0x7C00 + i, dv.getUint8(diskOff + i));

  const w = ex.fb_w(), h = ex.fb_h(), total = w * h;
  let serial = '';
  const drain = () => { let c, s = ''; while ((c = ex.dev_serial_pop()) >= 0) s += String.fromCharCode(c); if (s) serial = (serial + s).slice(-4000); };

  const shot = (tag) => {
    const u = new Uint32Array(ex.memory.buffer, ex.fb_base(), total);
    const rgb = Buffer.alloc(total * 3);
    const hist = new Map();
    for (let i = 0; i < total; i++) {
      const v = u[i] >>> 0;
      rgb[i * 3] = (v >>> 16) & 0xFF;
      rgb[i * 3 + 1] = (v >>> 8) & 0xFF;
      rgb[i * 3 + 2] = v & 0xFF;
      if (v !== 0) { const k = v & 0xF0F0F0; hist.set(k, (hist.get(k) || 0) + 1); }
    }
    const top = [...hist.entries()].sort((a, b) => b[1] - a[1]).slice(0, 4)
      .map(([k, n]) => '0x' + k.toString(16) + 'x' + n).join(',');
    const f = WEBEMU + '/tools/_shot_' + tag + '.ppm';
    fs.writeFileSync(f, 'P6\n' + w + ' ' + h + '\n255\n');
    fs.appendFileSync(f, rgb);
    console.log('[' + tag + '] eip=0x' + ex.emu_get_eip().toString(16) + ' mode=' + ex.dbg_lm(5) +
                ' nonzeroTopColors=' + (top || '(all black)') + '  -> ' + f);
  };

  const stages = [4000, 20000, 40000, 60000, 80000];   // in units of 20k insns
  let k = 0;
  for (const s of stages) {
    const target = s * 20000 / 20000;
    while (k < target) { ex.emu_run(20000); drain(); k++; }
    shot('s' + s);
  }
  const comp = serial.replace(/(.)\1{30,}/g, m => '<' + m[0] + 'x' + m.length + '>');
  console.log('serial tail:\n' + comp.slice(-1200));
})();