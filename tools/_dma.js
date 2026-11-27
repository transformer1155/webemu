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
  const bridge=new NexosNetBridge(ex);

  // init NIC: PSTART=0x46,PSTOP=0x80,BNRY=0x46,CR=0x02
  const init=[0xBA,0x01,0x03,0xB0,0x46,0xEE, 0xBA,0x02,0x03,0xB0,0x80,0xEE,
              0xBA,0x03,0x03,0xB0,0x46,0xEE, 0xBA,0x00,0x03,0xB0,0x02,0xEE, 0xF4];
  for(let i=0;i<init.length;i++) dv.setUint8(MB+i,init[i]);
  ex.cpu_reset(); ex.boot_at(0,0);
  for(let k=0;k<60;k++){ if(ex.cpu_step()!==0) break; }

  // deliver
  const arp=new Uint8Array(28);
  arp.set([0,1,8,0,6,4],0); arp[6]=0; arp[7]=1;
  arp.set([0x52,0x54,0,0x12,0x34,0x56],8);
  arp.set([10,0,2,15],14); arp.set([10,0,2,2],24);
  bridge.handleArp(arp);

  // CRITICAL: read NIC ring memory directly. The ring lives in g_nic_mem,
  // a STATIC array inside wasm. We must find its address.
  // net_frame_out_ptr is g_out_frame; the ring is separate. Use a probe:
  // write via DATA port then read back through DATA port (round-trip test)
  // Program: CR=STA|RD1|PAGE0 = 0x1A (write mode), RSAR=0x4700, RBCR=8,
  //          write 8 known bytes, then CR=0x0A (read), RSAR same, read back
  const prog=[
    0xBA,0x00,0x03, 0xB0,0x02, 0xEE,        // CR = STA (page0)
    0xBA,0x08,0x03, 0xB0,0x00, 0xEE,        // RSAR0=0
    0xBA,0x09,0x03, 0xB0,0x42, 0xEE,        // RSAR1=0x42 (page 0x42)
    0xBA,0x0A,0x03, 0xB0,0x08, 0xEE,        // RBCR0=8
    0xBA,0x0B,0x03, 0xB0,0x00, 0xEE,        // RBCR1=0
    0xBA,0x00,0x03, 0xB0,0x1A, 0xEE,        // CR = STA|RD1 (remote WRITE)
    0xBA,0x10,0x03,                         // mov dx, DATA
    0xB0,0x11, 0xEE,  0xB0,0x22, 0xEE,  0xB0,0x33, 0xEE,  0xB0,0x44, 0xEE,
    // now read back
    0xBA,0x00,0x03, 0xB0,0x0A, 0xEE,        // CR = STA|RD0 (remote READ)
    0xBA,0x08,0x03, 0xB0,0x00, 0xEE,        // RSAR0=0
    0xBA,0x09,0x03, 0xB0,0x42, 0xEE,        // RSAR1=0x42
    0xBA,0x0A,0x03, 0xB0,0x04, 0xEE,        // RBCR0=4
    0xBA,0x10,0x03,
    0xEC, 0xA2,0x00,0x01,
    0xEC, 0xA2,0x01,0x01,
    0xEC, 0xA2,0x02,0x01,
    0xEC, 0xA2,0x03,0x01,
    0xF4
  ];
  for(let i=0;i<prog.length;i++) dv.setUint8(MB+i,prog[i]);
  ex.cpu_reset(); ex.boot_at(0,0);
  for(let k=0;k<200;k++){ if(ex.cpu_step()!==0) break; }
  const got=[0,1,2,3].map(i=>dv.getUint8(MB+0x100+i));
  console.log('DATA port round-trip (write 11 22 33 44, read back):');
  console.log('  '+got.map(b=>'0x'+b.toString(16).padStart(2,'0')).join(' '));
  console.log('  '+(got[0]===0x11&&got[1]===0x22?'PASS: remote DMA read/write works':(anyFail=true,'FAIL')));
process.exit(anyFail ? 1 : 0);   // machine-readable verdict for verify_all
})();
