/* Long-mode trace: run until EIP reaches kernel64 (0x100000), then single-step
 * with a ring history.  When EIP falls back below 0x100000 (a bad jump), print
 * the last instructions that ran, with their raw bytes and registers. */
const path = require('path');
const fs = require('fs');
const WEBEMU = process.env.NEXOS_WEBEMU || path.resolve(__dirname, '..');
const IMG = process.env.NEXOS_IMG || (WEBEMU + '/os_v2.img');

(async () => {
  const { instance } = await WebAssembly.instantiate(fs.readFileSync(WEBEMU + '/emu.wasm'), {});
  const ex = instance.exports;
  const imgBuf = fs.readFileSync(IMG);
  const diskOff = (ex.__data_end.value + 0xFFFF) & ~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(imgBuf, diskOff);
  ex.emu_load_image(diskOff, imgBuf.length);
  ex.emu_init();
  const dv = new DataView(ex.memory.buffer);
  const rb = ex.ram_base();
  for (let i = 0; i < 512; i++) dv.setUint8(rb + 0x7C00 + i, dv.getUint8(diskOff + i));

  let serial = '';
  const drain = () => { let c; while ((c = ex.dev_serial_pop()) >= 0) serial += String.fromCharCode(c); };

  // reach the 64-bit kernel
  ex.emu_set_break_pc(0x100000);
  let halted = 0;
  for (let k = 0; k < 20000; k++) { halted = ex.emu_run(20000); drain(); if (halted) break; }
  console.log('break status=' + halted + ' eip=0x' + ex.emu_get_eip().toString(16) +
              ' mode=' + ex.cpu_mode());
  if (halted === 0) { console.log('did not reach 0x100000'); return; }

  const hist = [];
  const readBytes = (addr) => {
    try {
      let s = '';
      for (let i = 0; i < 8; i++) s += dv.getUint8(rb + (addr + i)).toString(16).padStart(2, '0') + ' ';
      return s;
    } catch (e) { return '??'; }
  };
  for (let i = 0; i < 3000000; i++) {
    const rip = ex.emu_get_eip();
    hist.push({ rip, rax: ex.dbg_reg64(0, 0), rdx: ex.dbg_reg64(2, 0), rsp: ex.dbg_reg64(4, 0),
                rbp: ex.dbg_reg64(5, 0), rsi: ex.dbg_reg64(6, 0), rdi: ex.dbg_reg64(7, 0) });
    if (hist.length > 60) hist.shift();
    if (i > 8 && rip < 0x100000) {
      console.log('\n*** DIVERGED: rip fell to 0x' + rip.toString(16) + ' at step ' + i);
      for (const h of hist) {
        console.log('  0x' + h.rip.toString(16).padStart(6, '0') + '  [' + readBytes(h.rip) + '] ' +
                    'rax=' + h.rax.toString(16) + ' rdx=' + h.rdx.toString(16) +
                    ' rsi=' + h.rsi.toString(16) + ' rdi=' + h.rdi.toString(16) +
                    ' rsp=' + h.rsp.toString(16) + ' rbp=' + h.rbp.toString(16));
      }
      break;
    }
    const st = ex.cpu_step();
    if (st) { console.log('cpu_step returned ' + st + ' at rip=0x' + ex.emu_get_eip().toString(16)); break; }
  }
  console.log('\nserial tail:\n' + serial.slice(-400));
})();