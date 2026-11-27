const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
const CMP_IDX=0x1bd4f;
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
  let st=0, shown=0;
  for(let k=0;k<STEPS;k++){
    const e=ex.cpu_eip();
    if(e===CMP_IDX && shown<8){
      if(ex.memory.buffer.byteLength!==len){ dv=new DataView(ex.memory.buffer); len=ex.memory.buffer.byteLength; }
      const esi=ex.dbg_reg(6), ebp=ex.dbg_reg(5);
      const arg = dv.getUint32(MB+ebp+8,true);
      shown++;
      console.log('at cmp: seen(ESI)='+esi+'  arg([ebp+8])='+arg+'  equal='+(esi===arg));
    }
    st=ex.cpu_step(); if(st!==0) break;
  }
})();
