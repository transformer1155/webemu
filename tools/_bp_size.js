const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
const BP = 0x76bca;   /* mov -0x24(%ebp),%eax  == load fent.size in Sfs::read */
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
  ex.emu_set_break_pc(BP);
  const hits=[];
  let st=0;
  for(let k=0;k<STEPS;k++){
    st=ex.cpu_step();
    if(st!==0) break;
    if(ex.cpu_eip()===BP){
      if(hits.length<12){
        /* ebp-relative: read the fent struct from the stack */
        const ebp=ex.dbg_reg(5), esp=ex.dbg_reg(4);
        const ebx=ex.dbg_reg(3), esi=ex.dbg_reg(6), edi=ex.dbg_reg(7);
        dv=new DataView(ex.memory.buffer);
        const ok = ebp>0x1000 && ebp<MB+0x1000000;
        const sz  = ok? dv.getUint32(MB+ebp-0x24,true):0;
        const sta = ok? dv.getUint32(MB+ebp-0x20,true):0;
        const nm  = [];
        if(ok) for(let i=0;i<20;i++) nm.push(dv.getUint8(MB+ebp-0x38+i));
        hits.push({ebp:'0x'+ebp.toString(16), buf_arg:ebx, size:sz, start:sta,
                   name:String.fromCharCode(...nm).replace(/\u0000/g,'')});
      }
      ex.emu_set_break_pc(0);   /* disarm */
    }
  }
  console.log('breakpoint 0x76bca hits captured: '+hits.length);
  hits.forEach((h,i)=>console.log(' #'+i+' ebp='+h.ebp+' bufsize='+h.buf_arg+
     ' fent.size='+h.size+' fent.start_lba='+h.start+' name='+JSON.stringify(h.name)));
})();
