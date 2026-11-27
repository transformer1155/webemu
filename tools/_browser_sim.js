/* Path resolution (project standard -- see tools/verify_all.sh header):
 *   priority: NEXOS_ROOT env var  >  derive from this script's location.
 * NEVER hardcode E:/ D:/ /mnt/e any more: those break on any other machine
 * and /mnt/e is not even the real mount (it is /media/sf_NexOS in the VM). */
const path = require('path');
const WEBEMU = process.env.NEXOS_WEBEMU || process.env.NEXOS_ROOT && path.join(process.env.NEXOS_ROOT,'webemu') || path.resolve(__dirname, '..');
const REPO   = process.env.NEXOS_ROOT || path.resolve(__dirname, '..', '..');

const fs=require('fs');
(async()=>{
  console.log('=== simulating js/main.js ===');
  const wasmBuf=fs.readFileSync(WEBEMU + '/emu.wasm');
  const imgBuf=fs.readFileSync(WEBEMU + '/os_v2.img');
  const {instance}=await WebAssembly.instantiate(wasmBuf,{});
  const ex=instance.exports;

  const dataEnd=ex.__data_end.value;
  const diskOff=(dataEnd+0xFFFF)&~0xFFFF;
  if(diskOff+imgBuf.length > ex.memory.buffer.byteLength){
    console.log('ERROR: not enough memory'); return;
  }
  new Uint8Array(ex.memory.buffer).set(imgBuf,diskOff);
  ex.emu_load_image(diskOff, imgBuf.length);
  ex.emu_init();

  const dv=new DataView(ex.memory.buffer);
  const ramBase=ex.ram_base();
  for(let i=0;i<512;i++) dv.setUint8(ramBase+0x7C00+i, dv.getUint8(diskOff+i));
  console.log('fb:', ex.fb_w()+'x'+ex.fb_h(), ' disk@0x'+diskOff.toString(16));

  // one 8ms frame budget
  const t0=Date.now();
  let halted=0, total=0;
  while(Date.now()-t0<8){ halted=ex.emu_run(20000); total+=20000; if(halted!==0) break; }
  console.log('frame 1: ran ~'+total+' insns in '+(Date.now()-t0)+'ms halted='+halted);
  console.log('eip=0x'+ex.emu_get_eip().toString(16)+' mode='+ex.cpu_mode());

  let out='',c; while((c=ex.dev_serial_pop())>=0) out+=String.fromCharCode(c);
  console.log('=== SERIAL ('+out.length+' bytes) ===');
  console.log(out);

  // framebuffer check
  const fb=ex.fb_base();
  const u32=new Uint32Array(ex.memory.buffer,fb,ex.fb_w()*ex.fb_h());
  let nz=0; for(let i=0;i<u32.length;i+=499) if(u32[i]) nz++;
  console.log('fb non-zero samples: '+nz+' / '+Math.ceil(u32.length/499));
  console.log('\n=== READY FOR BROWSER ===');
})();
