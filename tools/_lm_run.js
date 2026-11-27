/* Bounded long-mode run: executes N instructions, samples EIP periodically,
 * keeps only the tail of the serial stream (the kernel on a broken long-mode
 * path can spew gigabytes of '0').  Reports where it stalls. */
const fs = require('fs');
const WEBEMU = process.env.NEXOS_WEBEMU || __dirname + '/..';
const IMG = process.env.NEXOS_IMG || (WEBEMU + '/os_v2.img');
const TOTAL = Number(process.env.LM_INSNS || 800000000);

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

  let serialTail = '', serialLen = 0, eipSame = 0, lastEip = -1;
  const drain = () => {
    let c, s = '';
    while ((c = ex.dev_serial_pop()) >= 0) s += String.fromCharCode(c);
    if (s) { serialLen += s.length; serialTail = (serialTail + s).slice(-3000); }
  };
  const step = TOTAL / 20000;
  for (let k = 0; k < step; k++) {
    ex.emu_run(20000); drain();
    if (k % 250 === 0) {
      const e = ex.emu_get_eip();
      if (e === lastEip) eipSame++; else { eipSame = 0; lastEip = e; }
      console.log('n=' + ((k + 1) * 20000) + ' eip=0x' + e.toString(16) +
                  ' mode=' + ex.dbg_lm(5) + ' serial=' + serialLen + (eipSame >= 3 ? '  <-- STUCK' : ''));
      if (eipSame >= 8) break;
    }
  }
  console.log('final eip=0x' + ex.emu_get_eip().toString(16) + ' mode=' + ex.dbg_lm(5) +
              ' g_cs64=' + ex.dbg_lm(0));
  // strip runs of identical chars so a '0' flood does not hide the real log
  const compressed = serialTail.replace(/(.)\1{20,}/g, m => '<' + m[0] + ' x' + m.length + '>');
  console.log('serial(%d) tail compressed:\n%s', serialLen, compressed.slice(-1500));
})();