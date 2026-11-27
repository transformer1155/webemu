const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
const FOUND=0x1bd6a, RET=0x1bd73;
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
    if(e===FOUND && shown<6){
      if(ex.memory.buffer.byteLength!==len){ dv=new DataView(ex.memory.buffer); len=ex.memory.buffer.byteLength; }
      const edx=ex.dbg_reg(2), ebx=ex.dbg_reg(3);
      let nm='(null)';
      if(edx>0x1000){ const a=[]; for(let i=0;i<16;i++) a.push(dv.getUint8(MB+edx+i));
        nm=String.fromCharCode(...a).replace(/\u0000/g,''); }
      shown++;
      console.log('FOUND: EDX(return)=0x'+edx.toString(16)+' EBX=0x'+ebx.toString(16)+' name='+JSON.stringify(nm));
    }
    st=ex.cpu_step(); if(st!==0) break;
  }
})();
