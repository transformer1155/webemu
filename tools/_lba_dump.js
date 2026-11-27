const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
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
  console.log('exports: ' + Object.keys(ex).filter(n=>/lba|ata|drv|movsb/i.test(n)).join(', '));
  if(ex.emu_ata_lba_count) console.log('ata_lba_count=' + ex.emu_ata_lba_count());
  if(ex.emu_ata_lba){
    const n = ex.emu_ata_lba_count ? ex.emu_ata_lba_count() : 64;
    const m = Math.min(n, 400);
    const arr=[];
    for(let i=0;i<m;i++) arr.push(ex.emu_ata_lba(i));
    const uniq=[...new Set(arr)].sort((a,b)=>a-b);
    console.log('unique LBA read (' + uniq.length + '): ' + uniq.join(' '));
    const near = arr.filter(v=>v>9000 && v<10000);
    console.log('LBAs in 9000..10000: ' + (near.length? [...new Set(near)].join(' ') : 'NONE'));
  }
})();
