const path=require('path'), fs=require('fs');
const WEBEMU=process.env.NEXOS_WEBEMU||path.resolve(__dirname,'..');
const IMG=process.argv[2], STEPS=parseInt(process.argv[3]||'40000000',10);
(async()=>{
  const wasm=fs.readFileSync(WEBEMU+'/emu.wasm'), img=fs.readFileSync(IMG);
  const {instance}=await WebAssembly.instantiate(wasm,{});
  const ex=instance.exports;
  const MB=ex.ram_base(), FB=ex.fb_base();
  const diskOff=((ex.heap_base?ex.heap_base():(FB+4*1024*1024))+0xFFFF)&~0xFFFF;
  new Uint8Array(ex.memory.buffer).set(img,diskOff);
  if(ex.set_disk) ex.set_disk(diskOff,img.length);
  let dv=new DataView(ex.memory.buffer);
  for(let i=0;i<512;i++) dv.setUint8(MB+0x7C00+i,dv.getUint8(diskOff+i));
  /* Arm BEFORE boot: watch for the on-disk size value 48448 (0xBD40) in ANY
   * byte order and ANY store width.  If the dir entry really reaches guest
   * RAM, this must fire. */
  if(ex.emu_watch_bytes) ex.emu_watch_bytes(0xBD40);
  ex.cpu_reset(); ex.boot_at(0,0x7C00);
  let st=0;
  for(let k=0;k<STEPS;k++){ st=ex.cpu_step(); if(st!==0) break; }
  dv=new DataView(ex.memory.buffer);
  if(ex.emu_bpat_stat){
    console.log('pattern 0xBD40 (size=48448, LE) : hits=' + ex.emu_bpat_stat(0) +
                ' firstAddr=0x' + ex.emu_bpat_stat(1).toString(16) +
                ' insn=0x' + ex.emu_bpat_stat(2).toString(16));
  }
  /* sample g_fsbuf (0x15e360) current content */
  const fsbufOff = MB + 0x15e360;
  const b = [];
  for(let i=0;i<32;i++) b.push(dv.getUint8(fsbufOff+i));
  console.log('g_fsbuf[0..31] @0x15e360 = ' + b.map(x=>x.toString(16).padStart(2,'0')).join(' '));
  console.log('  as text = ' + JSON.stringify(String.fromCharCode(...b)));
  /* sample the fent stack area is not possible (stack is per-call); instead
   * report the SFS object's ram_mode/delta/ram_base at 0x15a060 */
  const SO = MB + 0x15a060;
  console.log('Sfs obj @0x15a060: mounted=' + dv.getUint8(SO+0) +
              ' delta=' + dv.getInt32(SO+8,true) +
              ' ram_mode=' + dv.getUint8(SO+0x20) +
              ' ram_base=0x' + dv.getUint32(SO+0x24,true).toString(16));
})();
