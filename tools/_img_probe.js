/* Compare candidate images: how far each boots, and what the framebuffer
 * looks like.  Usage: node tools/_img_probe.js <path-to-img> [maxInsns] */
const fs = require('fs');
const path = require('path');

(async () => {
  const imgPath = process.argv[2];
  const maxInsns = Number(process.argv[3] || 250000000);
  const WEBEMU = process.env.NEXOS_WEBEMU || path.resolve(__dirname, '..');
  const wasmBuf = fs.readFileSync(WEBEMU + '/emu.wasm');
  const imgBuf = fs.readFileSync(imgPath);
  const { instance } = await WebAssembly.instantiate(wasmBuf, {});
  const ex = instance.exports;

  const dataEnd = ex.__data_end.value;
  const diskOff = (dataEnd + 0xFFFF) & ~0xFFFF;
  const need = diskOff + imgBuf.length;
  if (need > ex.memory.buffer.byteLength) {
    console.log('NOT ENOUGH MEMORY: need ' + (need / 1048576).toFixed(1) + 'MB have ' +
                (ex.memory.buffer.byteLength / 1048576).toFixed(1) + 'MB');
    return;
  }
  new Uint8Array(ex.memory.buffer).set(imgBuf, diskOff);
  ex.emu_load_image(diskOff, imgBuf.length);
  ex.emu_init();
  const dv = new DataView(ex.memory.buffer);
  const ramBase = ex.ram_base();
  for (let i = 0; i < 512; i++)
    dv.setUint8(ramBase + 0x7C00 + i, dv.getUint8(diskOff + i));

  const w = ex.fb_w(), h = ex.fb_h(), total = w * h;
  let serial = '', halted = 0, ran = 0, lastEip = 0;
  let steps = 0;
  const t0 = Date.now();
  while (ran < maxInsns) {
    halted = ex.emu_run(20000);
    ran += 20000;
    let c; while ((c = ex.dev_serial_pop()) >= 0) serial += String.fromCharCode(c);
    if (serial.includes('login:')) break;
    if (halted !== 0) break;
    if (++steps % 5000 === 0) {
      const e = ex.emu_get_eip();
      if (e === lastEip) { console.log('  stuck at eip=0x' + e.toString(16) + ' after ' + ran + ' insns'); break; }
      lastEip = e;
    }
  }
  const u = new Uint32Array(ex.memory.buffer, ex.fb_base(), total);
  let colored = 0, white = 0;
  for (let i = 0; i < total; i++) {
    const v = u[i] >>> 0;
    if (v === 0xFFFFFFFF || v === 0x00FFFFFF) white++;
    else if (v !== 0) colored++;
  }
  console.log('img=' + path.basename(imgPath) + ' (' + imgBuf.length + ' B)');
  console.log('ran=' + ran + ' halted=' + halted + ' eip=0x' + ex.emu_get_eip().toString(16) +
              ' mode=' + ex.cpu_mode() + ' (' + (Date.now() - t0) + 'ms)');
  console.log('fb white=' + white + ' colored=' + colored);
  console.log('serial=' + serial.length + ' bytes, login=' + /security login|login:/i.test(serial));
  const dumpTo = process.argv[4];
  if (dumpTo) {
    const gray = Buffer.alloc(total);
    for (let i = 0; i < total; i++) gray[i] = u[i] & 0xFF;
    fs.writeFileSync(dumpTo, 'P5\n' + w + ' ' + h + '\n255\n');
    fs.appendFileSync(dumpTo, gray);
    console.log('dumped framebuffer to ' + dumpTo);
  }

  console.log('serial tail:\n' + serial.slice(-350));
})();