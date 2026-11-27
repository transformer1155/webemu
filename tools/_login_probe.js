/* Verifies the PS/2 keyboard path end-to-end: boot to the login prompt, then
 * inject set-1 scancodes for "root<Enter>" the same way js/main.js does, and
 * watch the serial output for the kernel's response. */
const path = require('path');
const WEBEMU = process.env.NEXOS_WEBEMU || path.resolve(__dirname, '..');
const fs = require('fs');

const KEYS = { r: 0x13, o: 0x18, t: 0x14, Enter: 0x1C };

(async () => {
  const wasmBuf = fs.readFileSync(WEBEMU + '/emu.wasm');
  const imgBuf = fs.readFileSync(WEBEMU + '/os_v2.img');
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

  console.log('booting to login...');
  for (let k = 0; k < 60000; k++) {
    if (run(1)) break;
    if (/Security Login/i.test(serial)) break;
  }
  console.log('reached login, serial=' + serial.length + ' B, eip=0x' + ex.emu_get_eip().toString(16));
  console.log('i8042 status reads before typing: ' + ex.emu_i8042_reads(0) + ' data reads: ' + ex.emu_i8042_reads(1));
  const before = serial.length;

  const type = (name) => {
    const sc = KEYS[name];
    ex.emu_key_push(sc);
    run(3);
    ex.emu_key_push(sc | 0x80);
    run(3);
  };
  console.log('typing "root" + Enter via emu_key_push...');
  for (const k of ['r', 'o', 'o', 't', 'Enter']) type(k);

  run(20000);
  const delta = serial.slice(before);
  console.log('keyboard pending after: ' + ex.emu_key_pending());
  console.log('i8042 status reads after: ' + ex.emu_i8042_reads(0) + ' data reads: ' + ex.emu_i8042_reads(1));
  console.log('serial delta (' + delta.length + ' B):\n' + JSON.stringify(delta));
  console.log('serial tail:\n' + serial.slice(-200));
})();