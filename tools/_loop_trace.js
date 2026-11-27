const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
/* Count every instruction in the Sfs::read loop body so we can see exactly
 * where control leaves, instead of guessing a single address. */
const A = { 0x76bea:'cond', 0x76bf3:'body_push', 0x76c03:'call_rd', 0x76c0b:'after_rd', 0x76c38:'ret_path' };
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
  const cnt={}; const samples=[];
  let st=0;
  for(let k=0;k<STEPS;k++){
    const e=ex.cpu_eip();
    const nm=A[e];
    if(nm){
      cnt[nm]=(cnt[nm]||0)+1;
      if(samples.length<14){
        if(ex.memory.buffer.byteLength!==len){ dv=new DataView(ex.memory.buffer); len=ex.memory.buffer.byteLength; }
        samples.push({at:nm, pc:'0x'+e.toString(16), eax:ex.dbg_reg(0), ebx:ex.dbg_reg(3),
                      ecx:ex.dbg_reg(1), edi:ex.dbg_reg(7),
                      rem:(function(){const b=ex.dbg_reg(5);return dv.getUint32(MB+b-0x3c,true);})()});
      }
    }
    st=ex.cpu_step(); if(st!==0) break;
  }
  console.log('counts: '+JSON.stringify(cnt));
  samples.forEach((s,i)=>console.log(' #'+i+' '+JSON.stringify(s)));
})();
