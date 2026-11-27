/* Path resolution (project standard -- see tools/verify_all.sh header):
 *   priority: NEXOS_ROOT env var  >  derive from this script's location.
 * NEVER hardcode E:/ D:/ /mnt/e any more: those break on any other machine
 * and /mnt/e is not even the real mount (it is /media/sf_NexOS in the VM). */
const path = require('path');
const WEBEMU = process.env.NEXOS_WEBEMU || process.env.NEXOS_ROOT && path.join(process.env.NEXOS_ROOT,'webemu') || path.resolve(__dirname, '..');
const REPO   = process.env.NEXOS_ROOT || path.resolve(__dirname, '..', '..');

const fs=require('fs');
const vm=require('vm');
let anyFail = false;   // set by any FAIL branch; the harness reads the exit code
const src=fs.readFileSync(WEBEMU + '/js/netbridge.js','utf8').replace(/^'use strict';/m,'');
const sandbox={
  fetch: async(url)=>({ status:200, arrayBuffer: async()=>new TextEncoder().encode('HELLO from '+url).buffer }),
  TextEncoder, TextDecoder, performance, console, setTimeout,
  module:{exports:{}}
};
vm.createContext(sandbox);
vm.runInContext(src, sandbox);
const {NexosNetBridge, NET}=sandbox.module.exports;
console.log('NET loaded:', typeof NET, ' bridge:', typeof NexosNetBridge);

const framesIn=[];
let outQueue=[];
const ex={
  memory:{buffer:new ArrayBuffer(1024*1024)},
  net_push_frame:(ptr,len)=>{ framesIn.push(len); return 0; },
  net_frame_out_len:()=>outQueue.length?outQueue[0].length:0,
  net_frame_out_ptr:()=>0,
  net_frame_out_clear:()=>{ outQueue.shift(); },
};
const b=new NexosNetBridge(ex);
b.onLog=(l)=>console.log('   '+l);

console.log('\n=== TEST 1: ARP request for gateway 10.0.2.2 ===');
const arp=new Uint8Array(28);
arp.set([0,1,8,0,6,4],0);
arp[6]=0; arp[7]=1;
arp.set([0x52,0x54,0,0x12,0x34,0x56],8);
arp.set([10,0,2,15],14);
arp.set([10,0,2,2],24);
const before=framesIn.length;
b.handleArp(arp);
console.log('   -> reply frames: '+(framesIn.length-before)+' '+(framesIn.length>before?'PASS: ARP reply frame arrived':(anyFail=true,'FAIL')));

console.log('\n=== TEST 2: TCP SYN -> SYN/ACK ===');
const ipPkt=new Uint8Array(40);
ipPkt[0]=0x45; ipPkt[9]=6;
ipPkt.set([10,0,2,15],12); ipPkt.set([10,0,2,2],16);
const tcp=ipPkt.subarray(20);
tcp[0]=0x04;tcp[1]=0xD2; tcp[2]=0x00;tcp[3]=0x50;
tcp[12]=0x50; tcp[13]=0x02;
const b2=framesIn.length;
b.handleTcp(ipPkt);
console.log('   -> frames: '+(framesIn.length-b2)+' '+(framesIn.length>b2?'PASS: frames delivered to guest queue':(anyFail=true,'FAIL')));
console.log('   tcp state keys:', [...b.tcp.keys()]);

console.log('\n=== TEST 3: HTTP GET over the established conn ===');
const body=new TextEncoder().encode('GET / HTTP/1.1\r\nHost: example.com\r\n\r\n');
const ip3=new Uint8Array(20+20+body.length);
ip3[0]=0x45; ip3[9]=6;
ip3.set([10,0,2,15],12); ip3.set([10,0,2,2],16);
const t3=ip3.subarray(20);
t3[0]=0x04;t3[1]=0xD2; t3[2]=0x00;t3[3]=0x50;
t3[12]=0x50; t3[13]=0x18;
t3.set(body,20);
b.handleTcp(ip3);
setTimeout(()=>{
  console.log('   fetches:', b.stats.fetches, (b.stats.fetches>0?'PASS: HTTP fetch triggered':(anyFail=true,'FAIL')));
  console.log('   bytesOut:', b.stats.bytesOut);
  console.log('   total frames delivered:', framesIn.length);
  console.log('\n=== SUMMARY ===');
  console.log('ARP:', framesIn.length>0?'OK':'no');
  console.log('TCP handshake:', b.tcp.size>0?'OK':'no');
  console.log('fetch triggered:', b.stats.fetches>0?'OK':'no');
  process.exit(anyFail ? 1 : 0);   // must run INSIDE the timeout callback
},200);
