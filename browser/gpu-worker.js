// SPDX-License-Identifier: Apache-2.0
import {createGPU} from "./rv-gpu.js";

let mail, heap, token, config, gpu;
let last=0, outputMs=0;
function notify(state, text) {
    if (text) {
        const dest=new Uint8Array(mail.buffer,16);
        const encoded = new TextEncoder().encode(text).subarray(0,dest.length);
        dest.set(encoded);
        mail[3]=encoded.length;
    }
    Atomics.store(mail,0,state);
    Atomics.notify(mail,0);
}
function invertTotals(stripe) {
    mail[1]=stripe.byteOffset;
    mail[2]=stripe.byteLength/32;
    notify(2);
    if (Atomics.wait(mail,0,2,30000)==="timed-out") throw Error("inverse timeout");
}
async function post(endpoint, body) {
    const res=await fetch(endpoint,{method:"POST",headers:{"X-Run":token},body});
    if(!res.ok) throw Error("sink status "+res.status);
    await res.text();
}
onmessage = async ({data}) => {
    if(data.init) {
        ({mail,heap,token,config}=data);
        return;
    }
    try {
        const [a,na,b,nb,c,nc]=data.args;
        const x=heap.subarray(a,a+na), y=heap.subarray(b,b+nb), z=heap.subarray(c,c+nc);
        switch(data.op) {
            case 0: gpu=await createGPU(config.k,x,heap,config.ntt); break;
            case 1: await gpu.push(x,false); break;
            case 2: await gpu.finishCommit(x); break;
            case 3: await gpu.push(x,true); break;
            case 4: await gpu.invert(x,invertTotals); break;
            case 5: await gpu.resetTests(); break;
            case 6: await gpu.test(x,y,z); break;
            case 7: await gpu.finishTests(x); break;
            case 8: await gpu.gather(x,new Uint32Array(heap.buffer,b,nb/4),z); break;
            case 9: {
                const t=performance.now();
                await post("/proof",new Uint8Array(x));
                outputMs+=performance.now()-t;
                break;
            }
            case 10: {
                await gpu.close();
                notify(1,JSON.stringify({name:gpu.adapter,...gpu.stats,outputMs}));
                return;
            }
            case 11: await gpu.nextFamily(); break;
            default: throw Error("invalid worker command");
        }
        const now=performance.now();
        if([0,2,5,7].includes(data.op) || now-last>45000) {
            last=now;
            await post("/event",JSON.stringify({running:gpu.adapter,op:data.op,calls:gpu.stats.calls,
                ntt:gpu.stats.ntt,nttDispatches:gpu.stats.nttDispatches,openingPrefix:gpu.stats.openingPrefix,
                liveGPUBytes:gpu.stats.gpuBufferBytes,cacheHits:gpu.stats.cacheHits}));
        }
        notify(1);
    } catch(e) {
        notify(-1,String(e)+" "+e.stack);
    }
};
