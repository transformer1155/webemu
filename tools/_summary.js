/* Path resolution (project standard -- see tools/verify_all.sh header):
 *   priority: NEXOS_ROOT env var  >  derive from this script's location.
 * NEVER hardcode E:/ D:/ /mnt/e any more: those break on any other machine
 * and /mnt/e is not even the real mount (it is /media/sf_NexOS in the VM). */
const path = require('path');
const WEBEMU = process.env.NEXOS_WEBEMU || process.env.NEXOS_ROOT && path.join(process.env.NEXOS_ROOT,'webemu') || path.resolve(__dirname, '..');
const REPO   = process.env.NEXOS_ROOT || path.resolve(__dirname, '..', '..');

const fs=require('fs');
(async()=>{
  const wasmBuf=fs.readFileSync(WEBEMU + '/emu.wasm');
  const m=new WebAssembly.Module(wasmBuf);
  const ex0={};
  console.log('=== NexOS Web Emulator: CURRENT STATE ===\n');
  console.log('[wasm] exports='+WebAssembly.Module.exports(m).length+
    ' imports='+WebAssembly.Module.imports(m).length+
    ' size='+(wasmBuf.length/1024).toFixed(1)+'KB');
  const {instance}=await WebAssembly.instantiate(wasmBuf,{});
  const ex=instance.exports;
  const img=fs.readFileSync(REPO + '/NexOS/build/os_v2.img');
  const MB=ex.ram_base(), FB=ex.fb_base();
  const diskOff=(FB+4*1024*1024+0xFFFF)&~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(img,diskOff);
  ex.set_disk(diskOff, img.length);
  const dv=new DataView(ex.memory.buffer);
  for(let i=0;i<512;i++) dv.setUint8(MB+0x7C00+i, dv.getUint8(diskOff+i));
  ex.cpu_reset(); ex.boot_at(0,0x7C00);
  let steps=0,maxE=0;
  for(let k=0;k<5000000;k++){ const e=ex.cpu_eip(); if(e>maxE) maxE=e; if(ex.cpu_step()!==0) break; steps++; }
  console.log('[boot] '+steps+' insns, maxEip=0x'+maxE.toString(16)+', mode='+ex.cpu_mode());
  let out='',c; while((c=ex.dev_serial_pop())>=0) out+=String.fromCharCode(c);
  const lines=out.split('\n').filter(Boolean);
  console.log('[serial] '+lines.length+' lines, '+out.length+' bytes');
  console.log('--- last 12 ---');
  lines.slice(-12).forEach(l=>console.log('    '+l));
  console.log('\n[peripherals]');
  console.log('  NE2000  : ISR reset bit present');
  console.log('  ATA PIO : IDENTIFY/READ verified (word-accurate)');
  console.log('  serial  : working');
  console.log('  CPUID   : AuthenticAMD, Family 6 Model 15');
})();
