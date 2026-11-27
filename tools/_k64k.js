const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'30000000',10);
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
  let st=0, ser='';
  for(let k=0;k<STEPS;k++){
    st=ex.cpu_step(); if(st!==0) break;
    if((k&0x3FFFF)===0){
      let c,o=''; while((c=ex.dev_serial_pop())>=0) o+=String.fromCharCode(c);
      ser+=o;
      if(ser.includes('login:')) break;      /* login = definitively past the branch */
    }
  }
  console.log('steps='+st+'  cpu_mode='+(ex.cpu_mode?ex.cpu_mode():'n/a')+'  (2=long mode)');
  const keys=['auto-switching to 64-bit','switch refused','64-bit kernel','long mode','LM support','handoff'];
  for(const kk of keys){
    const i=ser.indexOf(kk);
    console.log('  contains "'+kk+'": '+(i>=0?'YES at '+i:'no'));
  }
  const i=ser.indexOf('[K] boot: 0x5021');
  console.log('--- serial after 0x5021 line, filtered to K]/64/LM lines ---');
  ser.split('\n').filter(l=>/0x5021|64-bit|long mode|LM|handoff|switch/i.test(l)).forEach(l=>console.log('  '+l));
})();
