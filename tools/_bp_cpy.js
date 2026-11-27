const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
const AFTER_RD = 0x76baa;   /* immediately after call Sfs::rd returned */
const BEFORE_CPY = 0x76bc5; /* the memcpy_ call site */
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
  const dump=(a,n)=>{const b=[];for(let i=0;i<n;i++)b.push(dv.getUint8(MB+a+i));return b.map(x=>x.toString(16).padStart(2,'0')).join(' ');};
  const ev=[];
  let mode=0, st=0;
  for(let k=0;k<STEPS;k++){
    if(mode===0) ex.emu_set_break_pc(AFTER_RD); else ex.emu_set_break_pc(BEFORE_CPY);
    const before=ex.cpu_eip();
    st=ex.cpu_step(); if(st!==0) break;
    const now=ex.cpu_eip();
    if(before===AFTER_RD || now===AFTER_RD){
      dv=new DataView(ex.memory.buffer);
      const ebp=ex.dbg_reg(5), edi=ex.dbg_reg(7), eax=ex.dbg_reg(0);
      if(ev.length<6) ev.push({tag:'after_rd', eax, ebp:'0x'+ebp.toString(16),
        renamed: dump(0x15e360,16), at212: dump(0x15e360+212,8), idx_edi:'0x'+edi.toString(16)});
      mode=1;
    } else if(before===BEFORE_CPY || now===BEFORE_CPY){
      dv=new DataView(ex.memory.buffer);
      const edx=ex.dbg_reg(2), eax=ex.dbg_reg(0), ecx=ex.dbg_reg(1), edi=ex.dbg_reg(7);
      if(ev.length<12) ev.push({tag:'before_cpy', src_edx:'0x'+edx.toString(16),
        dst_eax:'0x'+eax.toString(16), n_ecx:ecx, src_bytes: dump(edx,32), idx_edi:'0x'+edi.toString(16)});
      mode=0;
    }
  }
  ev.forEach((e,i)=>console.log('#'+i+' '+JSON.stringify(e)));
})();
