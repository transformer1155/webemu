const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'30000000',10);
/* The auto-switch branch prints "[K] boot: auto-switching to 64-bit kernel".
 * Find the exact code address of that branch by scanning the serial milestones
 * AND counting eip at the two candidate branch sites. */
const CAND={ 0x7682b:'do_switch64_entry_candidate' };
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
  let st=0, ser='', seen=false;
  for(let k=0;k<STEPS;k++){
    st=ex.cpu_step(); if(st!==0) break;
    if((k&0x3FFFF)===0){
      let c,o=''; while((c=ex.dev_serial_pop())>=0) o+=String.fromCharCode(c);
      ser+=o;
      if(!seen && ser.includes('[K] boot: 0x5021 set')) { console.log('0x5021 set line seen at step '+k); seen=true; }
      if(ser.includes('Shell ready')) { console.log('reached Shell ready at step '+k); break; }
    }
  }
  console.log('total steps='+st);
  console.log('mode='+(ex.cpu_mode?ex.cpu_mode():'n/a'));
  /* dump the serial segment between the 0x5021 line and the shell */
  const i = ser.indexOf('[K] boot: 0x5021 set');
  console.log('--- serial from 0x5021 line onward (400 chars) ---');
  console.log(ser.slice(i, i+400).replace(/\n/g,'\\n'));
})();
