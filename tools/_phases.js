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
  const t0=Date.now();
  const phases=[]; let st=0, ser='';
  const MIL=[
    ['K-VBE','[K-VBE]'], ['K3','[K3] terminal init'], ['K4 mouse','[K4] mouse init'],
    ['K6 fs','[K6] filesystem init'], ['K7 mm','[K7] memory'], ['K8 net','[K8] Initializing network'],
    ['VFS','[VFS] mounted'], ['DRIVER','scan complete'], ['FBCON','[FBCON]'],
    ['LOGIN','Security Login'],
  ];
  const seen={};
  for(let k=0;k<STEPS;k++){
    st=ex.cpu_step(); if(st!==0) break;
    if((k&0x7FFFF)===0){
      let c,o=''; while((c=ex.dev_serial_pop())>=0) o+=String.fromCharCode(c);
      ser+=o;
      if(o){ for(const [nm,txt] of MIL){ if(!seen[nm] && ser.includes(txt)) seen[nm]=k; } }
      if(seen['LOGIN']) break;
    }
  }
  const el=Date.now()-t0;
  console.log('total steps='+st+'  elapsed_ms='+el);
  let prev=0;
  for(const [nm] of MIL){
    if(seen[nm]!==undefined){ console.log('  '+nm.padEnd(12)+' at step '+String(seen[nm]).padStart(10)+'  (+'+(seen[nm]-prev)+')'); prev=seen[nm]; }
  }
})();
