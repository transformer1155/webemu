const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'25000000',10);
/* Sample eip INSIDE the K-VBE..K3 window (step 524288..22544384) and bucket by
 * exact 256-byte granularity so the address can be mapped to a symbol. */
(async()=>{
  const wasm=fs.readFileSync(WEBEMU+'/emu.wasm'), img=fs.readFileSync(IMG);
  const {instance}=await WebAssembly.instantiate(wasm,{});
  const ex=instance.exports;
  const MB=ex.ram_base();
  const diskOff=((ex.heap_base?ex.heap_base():ex.fb_base()+4*1024*1024)+0xFFFF)&~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(img,diskOff);
  if(ex.set_disk) ex.set_disk(diskOff,img.length);
  let dv=new DataView(ex.memory.buffer);
  for(let i=0;i<512;i++) dv.setUint8(MB+0x7C00+i,dv.getUint8(diskOff+i));
  ex.cpu_reset(); ex.boot_at(0,0x7C00);
  const b=new Map(); let st=0;
  for(let k=0;k<STEPS;k++){
    st=ex.cpu_step(); if(st!==0) break;
    if(k>1_000_000 && k<22_000_000) { const e=ex.cpu_eip(); const key=e>>8<<8; b.set(key,(b.get(key)||0)+1); }
  }
  const top=[...b.entries()].sort((x,y)=>y[1]-x[1]).slice(0,12);
  console.log('steps='+st+'  distinct 256B blocks sampled='+b.size);
  top.forEach(([a,n])=>console.log('  0x'+a.toString(16)+'  hits='+n));
})();
