const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'120000000',10);
const CODES={r:0x13,o:0x18,t:0x14,ENTER:0x1C};
(async()=>{
  const wasm=fs.readFileSync(WEBEMU+'/emu.wasm'), img=fs.readFileSync(IMG);
  const {instance}=await WebAssembly.instantiate(wasm,{});
  const ex=instance.exports;
  const MB=ex.ram_base();
  const diskOff=((ex.heap_base?ex.heap_base():ex.fb_base()+4*1024*1024)+0xFFFF)&~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(img,diskOff);
  if(ex.set_disk) ex.set_disk(diskOff,img.length);
  let dv=new DataView(ex.memory.buffer);
  for(let i=0;i<512;i++) dv.setUint8(MB+0x7C00+i,dv.getUint8(diskOff+i));
  ex.cpu_reset(); ex.boot_at(0,0x7C00);
  let st=0;
  for(let k=0;k<STEPS;k++){ st=ex.cpu_step(); if(st!==0) break; }
  const ser=()=>{let o='',c;while((c=ex.dev_serial_pop())>=0) o+=String.fromCharCode(c);return o;};
  ser();
  const type=(codes)=>{ for(const c of codes){ ex.emu_key_push(c);
      for(let k=0;k<400000;k++){ st=ex.cpu_step(); if(st!==0) break; } } };
  /* "root" then ENTER */
  type([CODES.r,CODES.o,CODES.o,CODES.t]);
  type([CODES.ENTER]);
  /* then run a LOT more steps, printing progress */
  const marks=[];
  for(let seg=0; seg<8; seg++){
    for(let k=0;k<8000000;k++){ st=ex.cpu_step(); if(st!==0) break; }
    const e=ex.cpu_eip();
    const out=ser();
    marks.push({seg, eip:'0x'+e.toString(16), serial:out.slice(-120)});
    if(out.includes('>')) break;
  }
  marks.forEach(m=>console.log(JSON.stringify(m)));
  console.log('FINAL eip=0x'+ex.cpu_eip().toString(16));
  console.log('PENDING keys='+(ex.emu_key_pending?ex.emu_key_pending():'?'));
})();
