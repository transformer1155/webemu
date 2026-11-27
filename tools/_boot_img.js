/* Headless boot with an EXPLICIT image path + configurable step budget.
 * Usage: node tools/_boot_img.js <image-path> <steps> [watchLba...]
 */
const path = require('path');
const fs = require('fs');
const WEBEMU = process.env.NEXOS_WEBEMU || path.resolve(__dirname, '..');
const IMG = process.argv[2];
const STEPS = parseInt(process.argv[3] || '20000000', 10);
(async () => {
  const wasm = fs.readFileSync(WEBEMU + '/emu.wasm');
  const img = fs.readFileSync(IMG);
  const { instance } = await WebAssembly.instantiate(wasm, {});
  const ex = instance.exports;
  const dv0 = () => new DataView(ex.memory.buffer);
  const MB = ex.ram_base(), FB = ex.fb_base();
  const diskOff = ((ex.heap_base ? ex.heap_base() : (FB + 4 * 1024 * 1024)) + 0xFFFF) & ~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(img, diskOff);
  if (ex.set_disk) ex.set_disk(diskOff, img.length);
  else { ex.set_disk_base(diskOff); if (ex.set_disk_size) ex.set_disk_size(img.length); }
  let dv = dv0();
  for (let i = 0; i < 512; i++) dv.setUint8(MB + 0x7C00 + i, dv.getUint8(diskOff + i));
  ex.cpu_reset(); ex.boot_at(0, 0x7C00);
  let st = 0, steps = 0, maxE = 0;
  for (let k = 0; k < STEPS; k++) {
    const e = ex.cpu_eip(); if (e > maxE) maxE = e;
    st = ex.cpu_step(); steps++;
    if (st !== 0) break;
  }
  console.log('steps=' + steps + ' st=' + st + ' maxEip=0x' + maxE.toString(16) + ' final=0x' + ex.cpu_eip().toString(16));
  if (ex.emu_ata_stats) {
    const oob = ex.emu_ata_stats(0);
    console.log('ata: oob=' + oob + ' sectors=' + (ex.emu_ata_stats ? ex.emu_ata_stats(1) : '?'));
  }
  if (ex.emu_drv_lba) {
    console.log('drv_lba: 9486=' + ex.emu_drv_lba(0) + ' 12858=' + ex.emu_drv_lba(1) + ' 12862=' + ex.emu_drv_lba(2));
  }
  let out = '', c;
  while ((c = ex.dev_serial_pop()) >= 0) out += String.fromCharCode(c);
  console.log('=== SERIAL (' + out.length + ' bytes) ===');
  console.log(out);
  /* marker census - the part that decides whether the boot moved */
  const marks = ['[K3] terminal init', '[K-VBE]', '[HEAP] Initialised', '[VFS] mounted', '[DRIVER] scan', '[ELF] read', 'bad ELF ident', 'scan complete', 'login:'];
  for (const m of marks) {
    let n = 0, i = 0;
    while ((i = out.indexOf(m, i)) >= 0) { n++; i++; }
    console.log('MARK ' + JSON.stringify(m) + ' = ' + n);
  }
})();
