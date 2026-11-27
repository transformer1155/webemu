const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
/* Sfs::rd is a WEAK symbol; get its address from the ELF the guest is running. */
(async()=>{
  const wasm=fs.readFileSync(WEBEMU+'/emu.wasm'), img=fs.readFileSync(IMG);
  const {instance}=await WebAssembly.instantiate(wasm,{});
  const ex=instance.exports;
  const MB=ex.ram_base();
  const diskOff=((ex.heap_base?ex.heap_base():ex.fb_base()+4*1024*1024)+0xFFFF)&~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(img,diskOff);
  if(ex.set_disk) ex.set_disk(diskOff,img.length);
  let dv=new DataView(ex.memory.buffer), len=ex.memory.buffer.byteLength;
  for(let i=0;i<512;i++) dv.setUint8(MB+0x7C00+i,dv.getUint8(diskOff+i));
  ex.cpu_reset(); ex.boot_at(0,0x7C00);
  let st=0;
  /* sample every 500k steps: who is rip inside right before/at scan? */
  const seen=new Map();
  for(let k=0;k<STEPS;k++){
    st=ex.cpu_step(); if(st!==0) break;
    if(k>1_500_000 && k<2_500_000 && k%50000===0){
      const e=ex.cpu_eip();
      seen.set('0x'+e.toString(16), (seen.get('0x'+e.toString(16))||0)+1);
    }
  }
  console.log('sample of eips in 1.5M..2.5M window:');
  [...seen.entries()].sort((a,b)=>b[1]-a[1]).slice(0,12).forEach(([k,v])=>console.log('  '+k+' x'+v));
})();
