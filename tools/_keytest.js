const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'120000000',10);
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
  let st=0, i;
  for(let k=0;k<STEPS;k++){ st=ex.cpu_step(); if(st!==0) break; }
  /* NOW push keystrokes: 'r','o','o','t',ENTER  (root login, no password) */
  const push = (b)=>ex.dev_serial_push(b);
  const ser=()=>{let o='',c;while((c=ex.dev_serial_pop())>=0) o+=String.fromCharCode(c);return o;};
  let out=ser();
  console.log('BEFORE-KEY serial tail: '+JSON.stringify(out.slice(-60)));
  console.log('key_pending export present: '+(typeof ex.emu_key_pending==='function'));
  /* try both key APIs */
  const codes=[0x1E,0x18,0x18,0x14,0x1C];  /* r,o,o,t,enter (set-1 make codes) */
  for(const c of codes){
    if(typeof ex.emu_key_push==='function') ex.emu_key_push(c);
    else push(c);
    for(let k=0;k<300000;k++){ st=ex.cpu_step(); if(st!==0) break; }
  }
  out=ser();
  console.log('AFTER-KEY serial: '+JSON.stringify(out.slice(-200)));
  console.log('final eip=0x'+ex.cpu_eip().toString(16));
})();
