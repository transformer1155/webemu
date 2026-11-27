const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
const P = { 0x1bc97:'count_entry', 0x1bcca:'count_rd', 0x1bd34:'name_rd',
            0x1bd3c:'name_cmpb', 0x1bd46:'name_iscall', 0x1bd4f:'name_idxcmp',
            0x1bd6a:'name_found', 0x1bd68:'name_fail' };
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
  const cnt={}; let st=0;
  for(let k=0;k<STEPS;k++){
    const e=ex.cpu_eip();
    const nm=P[e];
    if(nm) cnt[nm]=(cnt[nm]||0)+1;
    st=ex.cpu_step(); if(st!==0) break;
  }
  console.log(JSON.stringify(cnt,null,1));
})();
