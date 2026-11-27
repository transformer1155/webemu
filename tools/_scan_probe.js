const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
/* Call nexos_fs_drv_count / nexos_fs_drv_name directly?  Can't from JS.
 * Instead: watch whether g_fsbuf ever receives a directory sector DURING the
 * driver scan window, i.e. after VFS mounted.  Compare: count() says 3 but
 * name(0) returns NULL -> name() sees a different directory.
 * Cheap discriminator: dump the Sfs object right when the scan line prints. */
(async()=>{
  const wasm=fs.readFileSync(WEBEMU+'/emu.wasm'), img=fs.readFileSync(IMG);
  const {instance}=await WebAssembly.instantiate(wasm,{});
  const ex=instance.exports;
  const MB=ex.ram_base();
  const diskOff=((ex.heap_base?ex.heap_base():ex.fb_base()+4*1024*1024)+0xFFFF)&~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(img,diskOff);
  if(ex.set_disk) ex.set_disk(diskOff,img.length);
  let dv=new DataView(ex.memory.buffer), len=ex.memory.buffer.byteLength;
  for(let i=0;i<512;i++) dv.setUint8(MB+0x7C00+i,dv.getUint8(diskOff+i));
  ex.cpu_reset(); ex.boot_at(0,0x7C00);
  let st=0, sawScan=false, dumped=false, serOut='';
  for(let k=0;k<STEPS;k++){
    st=ex.cpu_step(); if(st!==0) break;
    if(k%200000===0){
      let c; let chunk='';
      while((c=ex.dev_serial_pop())>=0) chunk+=String.fromCharCode(c);
      serOut+=chunk;
      if(!sawScan && serOut.indexOf('[DRIVER] scan:')>=0){
        sawScan=true;
        if(!dumped){
          dumped=true;
          if(ex.memory.buffer.byteLength!==len){ dv=new DataView(ex.memory.buffer); len=ex.memory.buffer.byteLength; }
          const SO=0x15a060;
          console.log('AT SCAN: Sfs.ram_mode='+dv.getUint8(MB+SO+0x20)+
                      ' delta='+dv.getInt32(MB+SO+8,true)+
                      ' mounted='+dv.getUint8(MB+SO+0));
          /* g_fsbuf content: is it a directory sector right now? */
          const b=[]; for(let i=0;i<32;i++) b.push(dv.getUint8(MB+0x15e360+i));
          console.log('AT SCAN: g_fsbuf[0..31]='+b.map(x=>x.toString(16).padStart(2,'0')).join(' '));
          console.log('AT SCAN: as text=' + JSON.stringify(String.fromCharCode(...b)));
        }
      }
    }
  }
  console.log('scan line seen: '+sawScan);
})();
