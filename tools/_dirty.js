const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'15000000',10);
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
  let st=0;
  for(let k=0;k<STEPS;k++){ st=ex.cpu_step(); if(st!==0) break; }
  console.log('fb_dirty export present: '+(typeof ex.fb_dirty==='function'));
  console.log('fb_dirty after boot = '+(ex.fb_dirty?ex.fb_dirty():'n/a'));
  /* simulate 40 idle frames: the counter must NOT move if the guest is idle */
  const d0=ex.fb_dirty?ex.fb_dirty():-1;
  for(let i=0;i<2000000;i++){ ex.cpu_step(); }   /* guest idles in read_line_quiet */
  const d1=ex.fb_dirty?ex.fb_dirty():-1;
  console.log('after 2M idle steps: delta = '+(d1-d0));
  console.log('  => 0 means the blit can be skipped while idle');
})();
