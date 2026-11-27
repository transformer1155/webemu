/* Path resolution (project standard -- see tools/verify_all.sh header):
 *   priority: NEXOS_ROOT env var  >  derive from this script's location.
 * NEVER hardcode E:/ D:/ /mnt/e any more: those break on any other machine
 * and /mnt/e is not even the real mount (it is /media/sf_NexOS in the VM). */
const path = require('path');
const WEBEMU = process.env.NEXOS_WEBEMU || process.env.NEXOS_ROOT && path.join(process.env.NEXOS_ROOT,'webemu') || path.resolve(__dirname, '..');
const REPO   = process.env.NEXOS_ROOT || path.resolve(__dirname, '..', '..');

const fs=require('fs');
(async()=>{
  const wasm=fs.readFileSync(WEBEMU + '/emu.wasm');
  const img=fs.readFileSync(REPO + '/NexOS/build/os_v2.img');
  const {instance}=await WebAssembly.instantiate(wasm,{});
  const ex=instance.exports;
  const MB=ex.ram_base(), FB=ex.fb_base();
  const diskOff=((ex.heap_base?ex.heap_base():(FB+4*1024*1024))+0xFFFF)&~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(img,diskOff);
  if(ex.set_disk) ex.set_disk(diskOff, img.length);
  else { ex.set_disk_base(diskOff); if(ex.set_disk_size) ex.set_disk_size(img.length); }
  const dv=new DataView(ex.memory.buffer);
  for(let i=0;i<512;i++) dv.setUint8(MB+0x7C00+i, dv.getUint8(diskOff+i));
  ex.cpu_reset(); ex.boot_at(0,0x7C00);
  let st=0,steps=0,maxE=0;
  for(let k=0;k<5000000;k++){
    const e=ex.cpu_eip(); if(e>maxE) maxE=e;
    st=ex.cpu_step(); steps++;
    if(st!==0) break;
  }
  console.log('steps='+steps+' st='+st+' maxEip=0x'+maxE.toString(16)+' final=0x'+ex.cpu_eip().toString(16));
  let out='',c; while((c=ex.dev_serial_pop())>=0) out+=String.fromCharCode(c);
  console.log('=== SERIAL ('+out.length+' bytes) ===');
  console.log(out);
})();
