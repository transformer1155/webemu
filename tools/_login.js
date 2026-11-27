const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'120000000',10);
/* set-1 make codes: r=0x13 o=0x18 o=0x18 t=0x14 ENTER=0x1C */
const CODES={r:0x13,o:0x18,t:0x14,'\n':0x1C};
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
  for(const ch of 'root\n'){
    ex.emu_key_push(CODES[ch]);
    for(let k=0;k<400000;k++){ st=ex.cpu_step(); if(st!==0) break; }
  }
  /* let it run a bit for the shell prompt */
  for(let k=0;k<3000000;k++){ st=ex.cpu_step(); if(st!==0) break; }
  console.log('AFTER root+ENTER:');
  console.log(ser());
})();
