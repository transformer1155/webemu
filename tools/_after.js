const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'15000000',10);
const F={clear_body:0x4c739, draw_cell:0x355c9, put_pixel:0x3564e};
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
  const c={}; let st=0;
  for(let k=0;k<STEPS;k++){
    const e=ex.cpu_eip();
    if(e===F.clear_body) c.clear=(c.clear||0)+1;
    else if(e===F.draw_cell) c.cell=(c.cell||0)+1;
    else if(e===F.put_pixel) c.px=(c.px||0)+1;
    st=ex.cpu_step(); if(st!==0) break;
  }
  console.log('steps='+st);
  console.log('clear-loop iterations = '+(c.clear||0)+'   (was 15001365)');
  console.log('fb_draw_cell          = '+(c.cell||0));
  console.log('fb_put_pixel          = '+(c.px||0));
})();
