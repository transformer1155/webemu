const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
const MOV_EBX=0x1bd18, CMPB=0x1bd3c, ADD=0x1bd57, MOV2=0x1bd52;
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
  const cnt={}; let st=0, first=[];
  for(let k=0;k<STEPS;k++){
    const e=ex.cpu_eip();
    if(e===MOV_EBX||e===CMPB||e===ADD||e===MOV2){
      const n=['mov','cmpb','add','mov2'][[MOV_EBX,CMPB,ADD,MOV2].indexOf(e)];
      cnt[n]=(cnt[n]||0)+1;
      if(first.length<12 && e===CMPB) first.push('cmpb@ebx=0x'+ex.dbg_reg(3).toString(16));
      if(first.length<12 && e===MOV_EBX) first.push('mov@ebx=0x'+ex.dbg_reg(3).toString(16));
    }
    st=ex.cpu_step(); if(st!==0) break;
  }
  console.log('counts: '+JSON.stringify(cnt));
  first.forEach(x=>console.log('  '+x));
})();
