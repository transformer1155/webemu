const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
const IS_IMG=0x11026, RD=0x7681e;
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
  let st=0, nIsImg=0, nRd=0, samples=[], lastRdRet=null;
  for(let k=0;k<STEPS;k++){
    const e=ex.cpu_eip();
    if(e===IS_IMG){ nIsImg++; if(samples.length<10){
      if(ex.memory.buffer.byteLength!==len){ dv=new DataView(ex.memory.buffer); len=ex.memory.buffer.byteLength; }
      const p=ex.dbg_reg(0);   /* arg in EAX (fastcall-ish inlining) */
      const nm=[]; for(let i=0;i<16;i++) nm.push(dv.getUint8(MB+p+i));
      samples.push({call:nIsImg, ptr:'0x'+p.toString(16), name:String.fromCharCode(...nm).replace(/\u0000/g,'')});
    }}
    if(e===RD) nRd++;
    st=ex.cpu_step(); if(st!==0) break;
  }
  console.log('drv_name_is_image calls='+nIsImg+'   Sfs::rd calls='+nRd);
  samples.forEach(s=>console.log('  '+JSON.stringify(s)));
})();
