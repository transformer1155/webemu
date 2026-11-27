const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
const CMP_PC=0x76bea, JGE_PC=0x76bed;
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
  const ev=[]; let st=0, prev=null;
  for(let k=0;k<STEPS;k++){
    const e=ex.cpu_eip();
    if((e===JGE_PC||e===CMP_PC) && ev.length<16){
      if(ex.memory.buffer.byteLength!==len){ dv=new DataView(ex.memory.buffer); len=ex.memory.buffer.byteLength; }
      const edi=ex.dbg_reg(7), ebp=ex.dbg_reg(5);
      const mem = (ebp>0x1000&&ebp<0x20000000)? dv.getUint32(MB+ebp-0x40,true) : null;
      ev.push({pc:'0x'+e.toString(16), edi, mem_at_ebp_m40:mem, ebp:'0x'+ebp.toString(16),
               cmp_result: mem===null?null:(edi-mem)});
    }
    st=ex.cpu_step(); if(st!==0) break;
  }
  console.log('samples: '+ev.length);
  ev.forEach((x,i)=>console.log(' #'+i+' '+JSON.stringify(x)));
})();
