const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
const CALL_RD = 0x76c03;   /* call Sfs::rd  (data sector) in Sfs::read */
const CALL_RD_DIR = 0x76ba5; /* call Sfs::rd (dir sector) */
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
  const ev=[]; let st=0;
  for(let k=0;k<STEPS;k++){
    const e=ex.cpu_eip();
    if(e===CALL_RD || e===CALL_RD_DIR){
      /* EAX holds the lba argument at the call site (pushes happen inside) */
      const eax=ex.dbg_reg(0), edi=ex.dbg_reg(7), ebp=ex.dbg_reg(5);
      dv=new DataView(ex.memory.buffer);
      if(ev.length<20) ev.push({pc:'0x'+e.toString(16), lba_arg:eax,
        i:edi, ebp:'0x'+ebp.toString(16)});
    }
    st=ex.cpu_step(); if(st!==0) break;
  }
  console.log('call sites hit: '+ev.length);
  ev.forEach((x,i)=>console.log(' #'+i+' '+JSON.stringify(x)));
})();
