const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'20000000',10);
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
  console.log('BEFORE boot: 0x5021=' + dv.getUint8(MB+0x5021) + '  0x500D(vbe_ok)=' + dv.getUint8(MB+0x500D) + '  0x500E(mode_set)=' + dv.getUint8(MB+0x500E));
  ex.cpu_reset(); ex.boot_at(0,0x7C00);
  let st=0, ser='';
  for(let k=0;k<STEPS;k++){
    st=ex.cpu_step(); if(st!==0) break;
    if((k&0x3FFFF)===0){
      let c,o=''; while((c=ex.dev_serial_pop())>=0) o+=String.fromCharCode(c);
      ser+=o;
      if(ser.includes('auto-switching 64')||ser.includes('auto-switching to 64')) break;
      if(ser.includes('Security Login')) break;
    }
  }
  dv=new DataView(ex.memory.buffer);
  console.log('AFTER  boot: 0x5021=' + dv.getUint8(MB+0x5021) + '  0x500D=' + dv.getUint8(MB+0x500D) + '  0x500E=' + dv.getUint8(MB+0x500E));
  console.log('has auto-switch line  : ' + ser.includes('auto-switching'));
  console.log('has 0x5021-set line   : ' + ser.includes('0x5021 set -> auto-switch'));
  console.log('has VBE available line: ' + ser.includes('[K-VBE] VBE info available'));
  console.log('has login banner      : ' + ser.includes('Security Login'));
  console.log('mode export           : ' + (ex.cpu_mode?ex.cpu_mode():'n/a'));
})();
