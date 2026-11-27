const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
const S = { g_ata_rd_fail:0x001679ac, g_ata_rd_fail_lba:0x0009ee3c,
            g_ata_rd_fail_stage:0x001679a8, g_ata_last_status:0x001679a4 };
(async()=>{
  const wasm=fs.readFileSync(WEBEMU+'/emu.wasm'), img=fs.readFileSync(IMG);
  const {instance}=await WebAssembly.instantiate(wasm,{});
  const ex=instance.exports;
  const MB=ex.ram_base(), FB=ex.fb_base();
  const diskOff=((ex.heap_base?ex.heap_base():(FB+4*1024*1024))+0xFFFF)&~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(img,diskOff);
  if(ex.set_disk) ex.set_disk(diskOff,img.length);
  let dv=new DataView(ex.memory.buffer);
  for(let i=0;i<512;i++) dv.setUint8(MB+0x7C00+i,dv.getUint8(diskOff+i));
  ex.cpu_reset(); ex.boot_at(0,0x7C00);
  let st=0;
  for(let k=0;k<STEPS;k++){ st=ex.cpu_step(); if(st!==0) break; }
  dv=new DataView(ex.memory.buffer);
  /* FIX: guest physical address A lives at wasm offset MB + A */
  const rd=(a)=>dv.getUint32(MB+a,true);
  console.log('ram_base=0x'+MB.toString(16)+'  fb_base=0x'+FB.toString(16));
  for(const k in S){
    const v=rd(S[k]);
    console.log('  '+k.padEnd(22)+' @0x'+S[k].toString(16)+' = '+v+'  (0x'+v.toString(16)+')');
  }
  if(ex.emu_ata_lba_count){
    const n=ex.emu_ata_lba_count(), m=Math.min(n,400), arr=[];
    for(let i=0;i<m;i++) arr.push(ex.emu_ata_lba(i));
    const uniq=[...new Set(arr)].sort((a,b)=>a-b);
    console.log('ATA reads total='+n+' unique='+uniq.length);
    console.log('  '+uniq.join(' '));
  }
})();
