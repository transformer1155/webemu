const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'150000000',10);
/* Measure WHERE the steps go: sample eip every N steps and bucket by function range. */
const MARKS=[
  [0x10000,0x110000,'.text (kernel code)'],
];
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
  /* milestone timings */
  const t0=Date.now();
  const ms=[]; let st=0; let lastSerLen=0, sawLoginAt=null, sawDriverAt=null, sawVfsAt=null;
  let serAcc='';
  const buckets=new Map();
  for(let k=0;k<STEPS;k++){
    const e=ex.cpu_eip();
    st=ex.cpu_step(); if(st!==0) break;
    if((k&0xFFFFF)===0){  /* every ~1M steps */
      let c,o=''; while((c=ex.dev_serial_pop())>=0) o+=String.fromCharCode(c);
      serAcc+=o;
      if(!sawVfsAt && serAcc.includes('[VFS] mounted')) sawVfsAt=k;
      if(!sawDriverAt && serAcc.includes('scan complete')) sawDriverAt=k;
      if(!sawLoginAt && serAcc.includes('Security Login')) sawLoginAt=k;
      if(sawLoginAt) break;
    }
    if(k>10_000_000){  /* bucket the post-10M phase */
      const key = (e>>12)<<12;   /* 4KB page granularity */
      buckets.set(key,(buckets.get(key)||0)+1);
    }
  }
  const el=Date.now()-t0;
  console.log('steps='+st+' elapsed_ms='+el);
  console.log('VFS mounted at step '+(sawVfsAt===null?'NOT REACHED':sawVfsAt));
  console.log('driver scan complete at step '+(sawDriverAt===null?'NOT REACHED':sawDriverAt));
  console.log('login banner at step '+(sawLoginAt===null?'NOT REACHED':sawLoginAt));
  const top=[...buckets.entries()].sort((a,b)=>b[1]-a[1]).slice(0,10);
  console.log('hot pages after 10M steps:');
  top.forEach(([pg,n])=>console.log('  page 0x'+pg.toString(16)+'  samples='+n));
})();
