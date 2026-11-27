const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
const COUNT=0x1bc97, NAME=0x1bcfb;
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
  const ev=[]; let st=0, nCount=0, nName=0;
  for(let k=0;k<STEPS;k++){
    const e=ex.cpu_eip();
    if(e===COUNT || e===NAME){
      if(ex.memory.buffer.byteLength!==len){ dv=new DataView(ex.memory.buffer); len=ex.memory.buffer.byteLength; }
      if(e===COUNT) nCount++; else nName++;
      if(ev.length<14){
        const arg = e===NAME ? dv.getUint32(MB+ex.dbg_reg(4)+4,true) : null;  /* [esp+4] = first arg */
        ev.push({fn:e===COUNT?'count':'name', arg, ret_eax:'pending'});
      }
    }
    const before=e;
    st=ex.cpu_step(); if(st!==0) break;
    /* after stepping off the hook, record its return value */
    if((before===COUNT||before===NAME) && ev.length){
      const last=ev[ev.length-1];
      if(last.ret_eax==='pending') last.ret_eax=ex.dbg_reg(0);
    }
  }
  console.log('count() calls='+nCount+'  name() calls='+nName);
  ev.forEach((x,i)=>console.log(' #'+i+' '+JSON.stringify(x)));
})();
