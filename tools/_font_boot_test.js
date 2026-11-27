/* Boots the emulator exactly like js/main.js does, runs until the guest
 * reaches the login prompt, then dumps the framebuffer to a grayscale PNG
 * so the on-screen text can be inspected visually.  Functional test for the
 * 8x16 font rendering in fb_putc. */
const path = require('path');
const WEBEMU = process.env.NEXOS_WEBEMU || path.resolve(__dirname, '..');
const fs = require('fs');

(async () => {
  const wasmBuf = fs.readFileSync(WEBEMU + '/emu.wasm');
  const imgBuf = fs.readFileSync(WEBEMU + '/os_v2.img');
  const { instance } = await WebAssembly.instantiate(wasmBuf, {});
  const ex = instance.exports;

  const dataEnd = ex.__data_end.value;
  const diskOff = (dataEnd + 0xFFFF) & ~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(imgBuf, diskOff);
  ex.emu_load_image(diskOff, imgBuf.length);
  ex.emu_init();

  const dv = new DataView(ex.memory.buffer);
  const ramBase = ex.ram_base();
  for (let i = 0; i < 512; i++)
    dv.setUint8(ramBase + 0x7C00 + i, dv.getUint8(diskOff + i));

  const w = ex.fb_w(), h = ex.fb_h();
  console.log('fb: ' + w + 'x' + h + '  disk@0x' + diskOff.toString(16));

  const total = w * h;
  const u32 = () => new Uint32Array(ex.memory.buffer, ex.fb_base(), total);
  const pngOut = WEBEMU + '/tools/_fb_preview.pgm';
  let serial = '';
  let halted = 0, ran = 0;
  for (let k = 0; k < 40000; k++) {
    halted = ex.emu_run(20000);
    ran += 20000;
    let c;
    while ((c = ex.dev_serial_pop()) >= 0) serial += String.fromCharCode(c);
    if (serial.includes('login:')) break;
    if (halted !== 0) break;
  }
  console.log('ran ~' + ran + ' insns, halted=' + halted +
              ', serial=' + serial.length + ' bytes');
  console.log('serial tail:\n' + serial.slice(-300));

  // dump framebuffer as binary PGM (grayscale, viewable by PIL / GIMP)
  const u = u32();
  const gray = Buffer.alloc(total);
  let lit = 0;
  for (let i = 0; i < total; i++) {
    const v = u[i] & 0xFF;
    gray[i] = v;
    if (v > 0x40) lit++;
  }
  fs.writeFileSync(pngOut, 'P5\n' + w + ' ' + h + '\n255\n');
  fs.appendFileSync(pngOut, gray);
  console.log('fb lit pixels: ' + lit + ' / ' + total);
  console.log('wrote ' + pngOut);
})();