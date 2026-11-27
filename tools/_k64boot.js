const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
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
  /* Force 0x5021 = 1 BEFORE boot: this is the documented boot flag that makes
   * a plain boot go straight into the 64-bit kernel. */
  dv.setUint8(MB+0x5021, 1);
  ex.cpu_reset(); ex.boot_at(0,0x7C00);
  let st=0, ser='', last=0;
  for(let k=0;k<STEPS;k++){
    st=ex.cpu_step(); if(st!==0) break;
    if((k&0x3FFFF)===0){
      let c,o=''; while((c=ex.dev_serial_pop())>=0) o+=String.fromCharCode(c);
      ser+=o;
      if(ser.includes('auto-switching') && !last) last=k;
      if(k>0 && ser.length && k%4000000===0){ /* progress tick */ }
    }
    if(ser.includes('login:')||ser.includes('64-bit kernel')) break;
  }
  console.log('steps='+st+'  mode='+(ex.cpu_mode?ex.cpu_mode():'?'));
  console.log('final eip=0x'+ex.cpu_eip().toString(16));
  console.log('--- serial (last 700) ---');
  console.log(ser.slice(-700));
})();
