const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2];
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
  /* measure the exact per-frame blit cost in JS, replicating main.js */
  const w=ex.fb_w(), h=ex.fb_h(), fbPtr=ex.dev_get_fb();
  const px = new Uint8ClampedArray(w*h*4);
  const src32 = new Uint32Array(ex.memory.buffer, fbPtr, w*h);
  const dst32 = new Uint32Array(px.buffer, 0, w*h);
  const t0=Date.now();
  for(let f=0;f<10;f++){
    for (let i = 0; i < w*h; i++) {
      const v = src32[i];
      dst32[i] = (0xFF000000 | ((v >>> 16) & 0xFF) | (v & 0xFF00) | ((v & 0xFF) << 16)) >>> 0;
    }
  }
  const t1=Date.now();
  console.log('fb '+w+'x'+h+' = '+(w*h)+' pixels');
  console.log('blit swap-loop: '+((t1-t0)/10).toFixed(2)+' ms per frame (10 frames)');
  console.log('=> at 16.7ms frame budget this alone eats '+(((t1-t0)/10)/16.7*100).toFixed(1)+'%');
})();
