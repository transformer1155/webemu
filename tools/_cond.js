const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
const P_SIZE = 0x76bca;  /* mov -0x24(%ebp),%eax : load fent.size */
const P_COND = 0x76bea;  /* cmp -0x40(%ebp),%edi : loop condition */
(async()=>{
  const wasm=fs.readFileSync(WEBEMU+'/emu.wasm'), img=fs.readFileSync(IMG);
  const {instance}=await WebAssembly.instantiate(wasm,{});
  const ex=instance.exports;
  const MB=ex.ram_base();
  const diskOff=((ex.heap_base?ex.heap_base():ex.fb_base()+4*1024*1024)+0xFFFF)&~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(img,diskOff);
  if(ex.set_disk) ex.set_disk(diskOff,img.length);
  let dv=new DataView(ex.memory.buffer);
  let lastLen=ex.memory.buffer.byteLength;
  for(let i=0;i<512;i++) dv.setUint8(MB+0x7C00+i,dv.getUint8(diskOff+i));
  ex.cpu_reset(); ex.boot_at(0,0x7C00);
  const ev=[]; let st=0;
  for(let k=0;k<STEPS;k++){
    const e=ex.cpu_eip();
    if(e===P_SIZE || e===P_COND){
      /* FRESH view every sample: wasm memory may have grown and detached the old one */
      if(ex.memory.buffer.byteLength!==lastLen){ dv=new DataView(ex.memory.buffer); lastLen=ex.memory.buffer.byteLength; }
      const ebp=ex.dbg_reg(5), edi=ex.dbg_reg(7), ebx=ex.dbg_reg(3);
      const g=(off)=>dv.getUint32(MB+off,true);
      if(ev.length<10){
        if(e===P_SIZE){
          ev.push({pc:'size', ebp:'0x'+ebp.toString(16), bufsize:ebx,
                   fent_size: g(ebp-0x24), start_lba: g(ebp-0x20)});
        } else {
          ev.push({pc:'cond', i:edi, sectors: g(ebp-0x40), remaining: ebx});
        }
      }
    }
    st=ex.cpu_step(); if(st!==0) break;
  }
  console.log('samples: '+ev.length+'  memGrew='+(lastLen!==ex.memory.buffer.byteLength));
  ev.forEach((x,i)=>console.log(' #'+i+' '+JSON.stringify(x)));
})();
