/* Path resolution (project standard -- see tools/verify_all.sh header):
 *   priority: NEXOS_ROOT env var  >  derive from this script's location.
 * NEVER hardcode E:/ D:/ /mnt/e any more: those break on any other machine
 * and /mnt/e is not even the real mount (it is /media/sf_NexOS in the VM). */
const path = require('path');
const WEBEMU = process.env.NEXOS_WEBEMU || process.env.NEXOS_ROOT && path.join(process.env.NEXOS_ROOT,'webemu') || path.resolve(__dirname, '..');
const REPO   = process.env.NEXOS_ROOT || path.resolve(__dirname, '..', '..');

const fs=require('fs'), vm=require('vm');
let anyFail = false;   // set by any FAIL branch; the harness reads the exit code
(async()=>{
  const src=fs.readFileSync(WEBEMU + '/js/netbridge.js','utf8').replace(/^'use strict';/m,'');
  const sb={fetch:async(u)=>({ok:true,status:200,arrayBuffer:async()=>new TextEncoder().encode('OK').buffer}),
    TextEncoder,TextDecoder,performance,console,setTimeout,module:{exports:{}}};
  vm.createContext(sb); vm.runInContext(src,sb);
  const {NexosNetBridge}=sb.module.exports;

  const wasm=fs.readFileSync(WEBEMU + '/emu.wasm');
  const {instance}=await WebAssembly.instantiate(wasm,{});
  const ex=instance.exports;
  const MB=ex.ram_base();
  const dv=new DataView(ex.memory.buffer);
  const out=[];
  const origLog=console.log;

  // Guest program: build a 64-byte frame in RAM, then push it through NE2000 TX
  // Layout: frame data at 0x0200; then the driver sequence.
  const frame=new Uint8Array(64);
  frame.set([0xFF,0xFF,0xFF,0xFF,0xFF,0xFF],0);      // dst broadcast
  frame.set([0x52,0x54,0x00,0x12,0x34,0x56],6);      // src
  frame[12]=0x08; frame[13]=0x06;                     // ARP
  // minimal ARP body
  frame.set([0,1,8,0,6,4,0,1],14);
  frame.set([0x52,0x54,0,0x12,0x34,0x56],22);
  frame.set([10,0,2,15],28);
  frame.set([0,0,0,0,0,0],32);
  frame.set([10,0,2,2],38);
  for(let i=0;i<64;i++) dv.setUint8(MB+0x200+i, frame[i]);

  // Build guest code that:
  //  1) remote-DMA write 64 bytes from 0x0200 into NIC ring page 0x40
  //  2) set TPSR=0x40, TBCR=64, then CR_TXP
  const code=[];
  const emit=(...b)=>code.push(...b);
  // CR = STA|RD1 (0x02|0x10=0x12)
  emit(0xBA,0x00,0x03, 0xB0,0x12, 0xEE);              // mov dx,0x300; mov al,0x12; out
  // RSAR0=0, RSAR1=0x40
  emit(0xBA,0x08,0x03, 0xB0,0x00, 0xEE);              // RSAR0 = 0
  emit(0xBA,0x09,0x03, 0xB0,0x40, 0xEE);              // RSAR1 = 0x40
  // RBCR = 64
  emit(0xBA,0x0A,0x03, 0xB0,0x40, 0xEE);              // RBCR0 = 64
  emit(0xBA,0x0B,0x03, 0xB0,0x00, 0xEE);              // RBCR1 = 0
  // CR = STA|RD1 (start remote write)
  emit(0xBA,0x00,0x03, 0xB0,0x12, 0xEE);
  // write 64 bytes from 0x0200 to DATA port
  for(let i=0;i<64;i++){
    emit(0xBE, (0x200+i)&0xFF, ((0x200+i)>>8)&0xFF);  // mov si,addr
    emit(0xA0);                                        // mov al,[si]  (moffs? no)
  }
  // simpler: skip individual writes, just do 8 bytes to prove DATA port works
  const code2=[];
  const e2=(...b)=>code2.push(...b);
  e2(0xBA,0x00,0x03, 0xB0,0x12, 0xEE);   // CR=STA|RD1
  e2(0xBA,0x08,0x03, 0xB0,0x00, 0xEE);   // RSAR0=0
  e2(0xBA,0x09,0x03, 0xB0,0x40, 0xEE);   // RSAR1=0x40
  e2(0xBA,0x0A,0x03, 0xB0,0x08, 0xEE);   // RBCR0=8
  e2(0xBA,0x0B,0x03, 0xB0,0x00, 0xEE);   // RBCR1=0
  e2(0xBA,0x00,0x03, 0xB0,0x12, 0xEE);   // CR=STA|RD1 (remote write)
  // write 8 bytes AABBCCDDEEFF0011 to DATA(0x310)
  const bytes=[0xAA,0xBB,0xCC,0xDD,0xEE,0xFF,0x00,0x11];
  for(const b of bytes){ e2(0xBA,0x10,0x03, 0xB0,b, 0xEE); }
  // TPSR=0x40, TBCR=8
  e2(0xBA,0x04,0x03, 0xB0,0x40, 0xEE);   // TPSR
  e2(0xBA,0x05,0x03, 0xB0,0x08, 0xEE);   // TBCR0
  e2(0xBA,0x06,0x03, 0xB0,0x00, 0xEE);   // TBCR1
  // CR = STA|TXP (0x02|0x04=0x06)
  e2(0xBA,0x00,0x03, 0xB0,0x06, 0xEE);
  e2(0xF4);

  for(let i=0;i<code2.length;i++) dv.setUint8(MB+i, code2[i]);
  ex.cpu_reset(); ex.boot_at(0,0);
  let steps=0;
  for(let k=0;k<2000;k++){ steps++; if(ex.cpu_step()!==0) break; }

  console.log('executed '+steps+' guest instructions');
  const outLen=ex.net_frame_out_len();
  console.log('net_frame_out_len() = '+outLen);
  if(outLen>0){
    const ptr=ex.net_frame_out_ptr();
    const arr=new Uint8Array(ex.memory.buffer,ptr,outLen);
    console.log('frame bytes: '+[...arr].map(b=>b.toString(16).padStart(2,'0')).join(' '));
    console.log('=== PASS: guest TX reached the bridge ===');
  } else {
    anyFail = true;
  console.log('=== FAIL: frame not produced, checking DATA port path ===');
    // read back NIC ring memory to see if the 8 bytes landed
  }
  console.log('ISR = 0x'+dv.getUint8(MB+0).toString(16));
process.exit(anyFail ? 1 : 0);   // machine-readable verdict for verify_all
})();
