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

  // guest must init the NIC first so pstart/curr are set
  // build init program: CR=STA|PAGE0 (0x02), PSTART=0x46, PSTOP=0x80, BNRY=0x46
  const init=[
    0xBA,0x01,0x03, 0xB0,0x46, 0xEE,   // PSTART
    0xBA,0x02,0x03, 0xB0,0x80, 0xEE,   // PSTOP
    0xBA,0x03,0x03, 0xB0,0x46, 0xEE,   // BNRY
    0xBA,0x00,0x03, 0xB0,0x02, 0xEE,   // CR = STA|PAGE0
    0xF4
  ];
  for(let i=0;i<init.length;i++) dv.setUint8(MB+i,init[i]);
  ex.cpu_reset(); ex.boot_at(0,0);
  for(let k=0;k<60;k++){ if(ex.cpu_step()!==0) break; }

  // deliver ARP via bridge (this writes into ring at curr=0x47)
  const arp=new Uint8Array(28);
  arp.set([0,1,8,0,6,4],0); arp[6]=0; arp[7]=1;
  arp.set([0x52,0x54,0,0x12,0x34,0x56],8);
  arp.set([10,0,2,15],14); arp.set([10,0,2,2],24);
  bridge.handleArp(arp);

  // guest reads the frame: CR=STA|RD0|PAGE0 = 0x02|0x08 = 0x0A
  const rd=[
    0xBA,0x00,0x03, 0xB0,0x0A, 0xEE,   // CR = STA|PAGE0|RD0  (remote READ)
    0xBA,0x08,0x03, 0xB0,0x00, 0xEE,   // RSAR0 = 0
    0xBA,0x09,0x03, 0xB0,0x47, 0xEE,   // RSAR1 = 0x47 (curr page)
    0xBA,0x0A,0x03, 0xB0,0x40, 0xEE,   // RBCR0 = 64
    0xBA,0x0B,0x03, 0xB0,0x00, 0xEE,   // RBCR1 = 0
    0xBA,0x10,0x03,                    // mov dx,0x310 (DATA)
    0xEC, 0xA2,0x00,0x01,              // in al,dx ; mov [0x100],al
    0xEC, 0xA2,0x01,0x01,              // in al,dx ; mov [0x101],al
    0xEC, 0xA2,0x02,0x01,
    0xEC, 0xA2,0x03,0x01,
    0xEC, 0xA2,0x04,0x01,
    0xEC, 0xA2,0x05,0x01,
    0xF4
  ];
  for(let i=0;i<rd.length;i++) dv.setUint8(MB+0x40+i,rd[i]);
  ex.cpu_reset(); ex.boot_at(0,0x40);
  for(let k=0;k<80;k++){ if(ex.cpu_step()!==0) break; }
  const bytes=[0,1,2,3,4,5].map(i=>dv.getUint8(MB+0x100+i));
  console.log('guest read 6 bytes from RX ring:');
  console.log('  '+bytes.map(b=>'0x'+b.toString(16).padStart(2,'0')).join(' '));
  console.log('  NE2000 rx header = status,next_page,len_lo,len_hi');
  console.log('  status=0x'+bytes[0].toString(16)+' (0x01 = packet OK)');
  console.log('  '+(bytes[0]===1?'PASS: guest can read the inbound frame':(anyFail=true,'FAIL')));
process.exit(anyFail ? 1 : 0);   // machine-readable verdict for verify_all
})();
