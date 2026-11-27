const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'30000000',10);
/* Count EXACTLY how many times the costly leaf functions run. */
const F={
  clear_body:0x4c739,     /* fb_console_clear byte loop */
  render:0x4c789,         /* fb_console_render entry */
  draw_cell:0x356ca,      /* fb_draw_cell pixel writes */
  put_pixel:0x3564e,      /* fb_put_pixel */
};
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
    if(e===F.clear_body) c.clear_body=(c.clear_body||0)+1;
    else if(e===F.render) c.render=(c.render||0)+1;
    else if(e===F.draw_cell) c.draw_cell=(c.draw_cell||0)+1;
    else if(e===F.put_pixel) c.put_pixel=(c.put_pixel||0)+1;
    st=ex.cpu_step(); if(st!==0) break;
  }
  console.log('steps='+st);
  console.log('fb_console_clear byte-loop iterations = '+(c.clear_body||0));
  console.log('fb_console_render calls          = '+(c.render||0));
  console.log('fb_draw_cell calls               = '+(c.draw_cell||0));
  console.log('fb_put_pixel calls               = '+(c.put_pixel||0));
})();
